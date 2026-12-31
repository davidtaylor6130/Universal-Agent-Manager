import { attachmentsEquivalent } from '../store/cpp/reconcile'
import type { ContextReference } from '../types/contextReference'
import { sanitizeContextReferences } from './contextReferences'
import { imageMarkers, isImageAttachment, placedImages, withImageOrder, withoutRanges } from './imageTokens'
import type { Attachment } from '../types/message'
import { sanitizeAttachment } from '../store/cpp/sanitizers'

/** A composer chip: a finished copy (`ready`), one still being copied, or one whose copy failed. */
export interface LocalAttachment extends Attachment {
  status: 'ready' | 'staging' | 'failed'
  error?: string
  /** Percentage copied so far, while staging. */
  progress?: number
}

export interface ChatComposerDraft {
  text: string
  attachments: Attachment[]
  references?: ContextReference[]
  /** Which image each marker in `text` stands for, copies still running included; without it they pair with `attachments`. */
  images?: DraftImage[]
}

type DraftImage = { id: string; start: number }

const chatPrefix = 'uam-chat-composer-draft-v1:'
const terminalPrefix = 'uam-terminal-steer-draft-v1:'
const chatDraftMemory = new Map<string, ChatComposerDraft>()
const chatDraftDirty = new Set<string>()
const draftListeners = new Set<(sessionId: string) => void>()

export function subscribeChatComposerDraft(listener: (sessionId: string) => void): () => void {
  draftListeners.add(listener)
  return () => { draftListeners.delete(listener) }
}

function storage(): Storage | null {
  try {
    return globalThis.localStorage ?? null
  } catch {
    return null
  }
}

function attachment(value: unknown): Attachment | null {
  if (!value || typeof value !== 'object') return null
  const item = value as Partial<Attachment>
  if (typeof item.id !== 'string' || typeof item.name !== 'string' || typeof item.type !== 'string' || typeof item.size !== 'number') return null
  const sanitized = sanitizeAttachment(item)
  if (sanitized && item.path === undefined) delete sanitized.path
  return sanitized
}

const imagePlaces = (text: string, attachments: readonly Attachment[]): DraftImage[] =>
  placedImages(text, attachments.filter(isImageAttachment)).map(({ id, start }) => ({ id, start }))

/** The draft with the markers of images that are gone cut from its text. */
function withoutDraftImages<T extends ChatComposerDraft>(draft: T, gone: (id: string) => boolean): T {
  const images = draft.images ?? imagePlaces(draft.text, draft.attachments)
  const lost = images.filter((image) => gone(image.id))
  if (lost.length === 0) return draft
  const { text, at } = withoutRanges(draft.text, imageMarkers(draft.text).filter(({ start }) => lost.some((image) => image.start === start)))
  return { ...draft, text, images: images.filter((image) => !lost.includes(image)).map(({ id, start }) => ({ id, start: at(start) })) }
}

export function readChatComposerDraft(sessionId: string): ChatComposerDraft {
	if (chatDraftDirty.has(sessionId)) return chatDraftMemory.get(sessionId) ?? { text: '', attachments: [] }
  try {
    const stored = storage()?.getItem(`${chatPrefix}${sessionId}`)
    if (stored === null || stored === undefined) return chatDraftMemory.get(sessionId) ?? { text: '', attachments: [] }
    const parsed = JSON.parse(stored) as { text?: unknown; attachments?: unknown; references?: unknown; images?: unknown }
    const references = sanitizeContextReferences(parsed.references)
    const images = Array.isArray(parsed.images)
      ? parsed.images.filter((item: Partial<DraftImage> | null): item is DraftImage => typeof item?.id === 'string' && typeof item.start === 'number') : []
    const attachments = Array.isArray(parsed.attachments) ? parsed.attachments.map(attachment).filter((item): item is Attachment => item !== null) : []
    // Only finished copies are saved, so an image whose copy ended with the app leaves the text too.
    const draft = withoutDraftImages<ChatComposerDraft>({
      ...(references.length > 0 ? { references } : {}),
      text: typeof parsed.text === 'string' ? parsed.text : '',
      attachments,
      ...(images.length > 0 ? { images } : {}),
    }, (id) => ![...attachments, ...composerAttachmentsFor(sessionId)].some((item) => item.id === id))
    chatDraftMemory.set(sessionId, draft)
    return draft
  } catch {
    return chatDraftMemory.get(sessionId) ?? { text: '', attachments: [] }
  }
}

export function writeChatComposerDraft(sessionId: string, draft: ChatComposerDraft): void {
  const references = sanitizeContextReferences(draft.references ?? readChatComposerDraft(sessionId).references)
  const images = draft.images ?? imagePlaces(draft.text, draft.attachments)
  const snapshot = { text: draft.text, attachments: [...draft.attachments], ...(references.length > 0 ? { references } : {}), ...(images.length > 0 ? { images } : {}) }
  if (!draft.text && draft.attachments.length === 0 && references.length === 0) chatDraftMemory.delete(sessionId)
  else chatDraftMemory.set(sessionId, snapshot)
  try {
    const key = `${chatPrefix}${sessionId}`
    const target = storage()
    if (!target) throw new Error('Draft persistence is unavailable.')
    if (!draft.text && draft.attachments.length === 0 && references.length === 0) target.removeItem(key)
    else target.setItem(key, JSON.stringify(snapshot))
    chatDraftDirty.delete(sessionId)
  } catch {
    chatDraftDirty.add(sessionId)
  }
  for (const listener of draftListeners) {
    try { listener(sessionId) } catch { /* Presentation cannot change the persistence outcome. */ }
  }
}

export function removeComposerDrafts(sessionIds: Iterable<string>): void {
  const ids = Array.from(sessionIds)
  for (const sessionId of ids) {
    chatDraftMemory.delete(sessionId)
    removedImages.delete(sessionId)
    if (composerAttachments.delete(sessionId)) notifyComposerAttachments()
  }
  const target = storage()
  for (const sessionId of ids) {
    try {
      if (!target) throw new Error('Draft persistence is unavailable.')
      target.removeItem(`${chatPrefix}${sessionId}`)
      chatDraftDirty.delete(sessionId)
    } catch {
      chatDraftDirty.add(sessionId)
    }
    try {
      if (!target) throw new Error('Draft persistence is unavailable.')
      target.removeItem(`${terminalPrefix}${sessionId}`)
    } catch {
      // Legacy terminal drafts are no longer read; cleanup is best effort.
    }
  }
}

// The chips of each open composer. They outlive ChatView, which unmounts on every chat or view switch, so a copy still
// running keeps its chip, its progress and its removal; the persisted draft holds finished copies only.
const composerAttachments = new Map<string, readonly LocalAttachment[]>()
const composerAttachmentListeners = new Set<() => void>()
const NO_ATTACHMENTS: readonly LocalAttachment[] = []
const notifyComposerAttachments = () => { for (const listener of [...composerAttachmentListeners]) listener() }

export function subscribeComposerAttachments(listener: () => void): () => void {
  composerAttachmentListeners.add(listener)
  return () => { composerAttachmentListeners.delete(listener) }
}

export function composerAttachmentsFor(sessionId: string): readonly LocalAttachment[] {
  return composerAttachments.get(sessionId) ?? NO_ATTACHMENTS
}

export function readyAttachments(attachments: readonly LocalAttachment[]): Attachment[] {
  return attachments.filter((item) => item.status === 'ready').map(({ status: _status, error: _error, progress: _progress, ...item }) => item)
}

/** For a composer that is mounting: finished copies follow the saved draft, unfinished and failed ones keep their chip and place. */
export function restoreComposerAttachments(sessionId: string): void {
  const saved = readChatComposerDraft(sessionId).attachments
  const kept = composerAttachmentsFor(sessionId).filter((item) => item.status !== 'ready' || saved.some((candidate) => candidate.id === item.id))
  composerAttachments.set(sessionId, [
    ...kept,
    ...saved.filter((item) => !kept.some((candidate) => candidate.id === item.id)).map((item) => ({ ...item, status: 'ready' as const })),
  ])
}

export function updateComposerAttachments(sessionId: string, update: (current: readonly LocalAttachment[]) => readonly LocalAttachment[]): void {
  const before = composerAttachmentsFor(sessionId)
  const after = update(before)
  composerAttachments.set(sessionId, after)
  // A removed copy leaves the saved draft at once, so a composer that mounts next cannot bring it back.
  const removed = before.filter((item) => item.status === 'ready' && !after.some((candidate) => candidate.id === item.id))
  const draft = removed.length > 0 ? readChatComposerDraft(sessionId) : undefined
  if (draft?.attachments.some((item) => removed.some((gone) => gone.id === item.id)))
    writeChatComposerDraft(sessionId, { ...withoutDraftImages(draft, (id) => removed.some((gone) => gone.id === id)),
      attachments: draft.attachments.filter((item) => !removed.some((gone) => gone.id === item.id)) })
  notifyComposerAttachments()
}

// Images whose chip was deleted from the text. Undo or a paste can still bring one back, so its copy is kept, and goes
// on if it was running, until the draft is sent or its composer closes.
const removedImages = new Map<string, readonly LocalAttachment[]>()

export function composerImageAvailable(sessionId: string, id: string): boolean {
  return composerAttachmentsFor(sessionId).some((item) => item.id === id) || (removedImages.get(sessionId) ?? []).some((item) => item.id === id)
}

/** Makes the chat's images match an edit of its text: `ids` are the images the text now has, `before` those it had. */
export function placeComposerImages(sessionId: string, before: readonly string[], ids: readonly string[]): void {
  const removed = removedImages.get(sessionId) ?? []
  const gone = (item: LocalAttachment) => before.includes(item.id) && !ids.includes(item.id)
  removedImages.set(sessionId, [...removed.filter((item) => !ids.includes(item.id)), ...composerAttachmentsFor(sessionId).filter(gone)])
  updateComposerAttachments(sessionId, (current) => withImageOrder([
    ...current.filter((item) => !gone(item)),
    ...removed.filter((item) => ids.includes(item.id) && !current.some((candidate) => candidate.id === item.id)),
  ], ids))
}

export const removedComposerImageIds = (sessionId: string): string[] => (removedImages.get(sessionId) ?? []).map((item) => item.id)

// Until a copy is ready its path is the file it is copied from.
const sameStagedFile = (left: LocalAttachment, right: LocalAttachment) => left.id !== right.id && left.status === 'ready' && right.status === 'ready' &&
  Boolean(left.path) && left.path === right.path

/** Whether another image of the chat, deleted ones included, uses this one's file: a copied chip shares it. */
export function stagedFileShared(sessionId: string, image: LocalAttachment): boolean {
  return [...composerAttachmentsFor(sessionId), ...(removedImages.get(sessionId) ?? [])].some((other) => sameStagedFile(image, other))
}

/** Forgets these deleted images (by default all): nothing can bring them back now. Returns those whose copy is to be dropped. */
export function takeRemovedComposerImages(sessionId: string, ids = removedComposerImageIds(sessionId)): LocalAttachment[] {
  const taken = (removedImages.get(sessionId) ?? []).filter((item) => ids.includes(item.id))
  removedImages.set(sessionId, (removedImages.get(sessionId) ?? []).filter((item) => !taken.includes(item)))
  return taken.filter((item, index) => !stagedFileShared(sessionId, item) && !taken.slice(0, index).some((other) => sameStagedFile(item, other)))
}

// How many panes show each chat's composer. The last one to close ends undo.
const openComposers = new Map<string, number>()

/** Returns the close function, which says whether it was the last composer of the chat. */
export function openChatComposer(sessionId: string): () => boolean {
  openComposers.set(sessionId, (openComposers.get(sessionId) ?? 0) + 1)
  return () => {
    const left = (openComposers.get(sessionId) ?? 1) - 1
    if (left > 0) openComposers.set(sessionId, left)
    else openComposers.delete(sessionId)
    return left <= 0
  }
}

/** Native reports how far each large copy has got; it reaches the chip whether or not its composer is mounted. */
function onAttachmentProgress(event: Event): void {
  const detail = (event as CustomEvent<{ chatId?: string; attachmentId?: string; copiedBytes?: number; totalBytes?: number }>).detail
  if (!detail?.chatId || !detail.attachmentId || !detail.totalBytes) return
  const progress = Math.min(100, Math.floor(((detail.copiedBytes ?? 0) / detail.totalBytes) * 100))
  const target = composerAttachmentsFor(detail.chatId).find((item) => item.id === detail.attachmentId)
  if (target?.status !== 'staging' || target.progress === progress) return
  updateComposerAttachments(detail.chatId, (current) => current.map((item) => item.id === detail.attachmentId ? { ...item, progress } : item))
}

export function beginStagingAttachments(sessionId: string, pending: readonly LocalAttachment[]): void {
  // Adding the same listener again is a no-op.
  window.addEventListener('uam-attachment-progress', onAttachmentProgress)
  updateComposerAttachments(sessionId, (current) => [...current, ...pending])
}

/** Swaps each chip that is still there for its finished copy, and saves those copies in the chat's draft. */
export function finishStagingAttachments(sessionId: string, staged: readonly Attachment[]): void {
  const finish = (chip: LocalAttachment): LocalAttachment => {
    const copy = staged.find((item) => item.id === chip.id)
    // The text names an image by its chip, so the chip's name stays whatever native called the copy.
    return copy ? { ...copy, ...(isImageAttachment(chip) ? { name: chip.name } : {}), status: 'ready' } : chip
  }
  removedImages.set(sessionId, (removedImages.get(sessionId) ?? []).map(finish))
  const chips = composerAttachmentsFor(sessionId)
  if (!staged.some((item) => chips.some((chip) => chip.id === item.id))) return
  updateComposerAttachments(sessionId, (current) => current.map(finish))
  const draft = readChatComposerDraft(sessionId)
  const finished = readyAttachments(composerAttachmentsFor(sessionId))
  writeChatComposerDraft(sessionId, { ...draft, images: draft.images ?? imagePlaces(draft.text, draft.attachments), attachments: withImageOrder([
    ...draft.attachments.filter((item) => !finished.some((chip) => chip.id === item.id)),
    ...finished.filter((chip) => draft.attachments.some((item) => item.id === chip.id) || staged.some((item) => item.id === chip.id)),
  ], draft.images?.map((image) => image.id) ?? []) })
}

/** Marks the chips failed. False when every one was already removed: that copy was cancelled on purpose. */
export function failStagingAttachments(sessionId: string, ids: readonly string[], error: string): boolean {
  const fail = (chip: LocalAttachment): LocalAttachment => ids.includes(chip.id) ? { ...chip, status: 'failed', error } : chip
  removedImages.set(sessionId, (removedImages.get(sessionId) ?? []).map(fail))
  if (!composerAttachmentsFor(sessionId).some((chip) => ids.includes(chip.id))) return false
  updateComposerAttachments(sessionId, (current) => current.map(fail))
  return true
}

// Successful admission owns the submitted snapshot even if its composer has remounted.
const acknowledgementListeners = new Set<(sessionId: string, createdAt: number, submitted: ChatComposerDraft) => void>()

export function withoutAcknowledgedComposerDraft(current: ChatComposerDraft, submitted: ChatComposerDraft): ChatComposerDraft {
  const attachments = current.attachments.filter((attachment) => !submitted.attachments.some((sent) => attachmentsEquivalent([attachment], [sent])))
  if (current.text === submitted.text) return { ...current, attachments, text: '', images: [] }
  // Text written after the send stays, without the images that went with it.
  return { ...withoutDraftImages(current, (id) => current.attachments.some((item) => item.id === id) && !attachments.some((item) => item.id === id)), attachments }
}

export function acknowledgeChatComposerDraft(sessionId: string, createdAt: number, submitted: ChatComposerDraft): void {
  writeChatComposerDraft(sessionId, withoutAcknowledgedComposerDraft(readChatComposerDraft(sessionId), submitted))
  for (const listener of acknowledgementListeners) listener(sessionId, createdAt, submitted)
}

export function subscribeComposerDraftAcknowledgements(listener: (sessionId: string, createdAt: number, submitted: ChatComposerDraft) => void): () => void {
  acknowledgementListeners.add(listener)
  return () => { acknowledgementListeners.delete(listener) }
}
