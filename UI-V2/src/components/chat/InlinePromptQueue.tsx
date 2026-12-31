import { useLayoutEffect, useRef, useState, type ReactNode } from 'react'
import { ArrowDown, ArrowUp, CornerUpRight, GripVertical, Pencil, X } from 'lucide-react'
import type { AcpQueuedPrompt } from '../../store/cpp/types'
import type { Attachment } from '../../types/message'
import { breakLookalikes, imagesAfterTextEdit, isImageAttachment, placedImages, withImageOrder, withoutRanges, type ImagePlace } from '../../utils/imageTokens'
import { Button, IconButton, Notice, StatusDot, motionAllowed } from '../ui'
import { EXIT_MS, scaledMs } from '../ui/Overlay'
import { failureDetail, reportAppFailure } from '../../utils/appFailure'
import './InlinePromptQueue.css'

export interface UnsentPrompt {
  messageIndex: number
  text: string
  attachments: readonly Attachment[]
  retryable: boolean
  receipt?: { id: string; revision: number }
  recoveryPending?: boolean
  sending?: boolean
}

interface InlinePromptQueueProps {
  prompts: readonly AcpQueuedPrompt[]
  unsentPrompts?: readonly UnsentPrompt[]
  unsentActionsDisabled?: boolean
  unsentReceiptDeleteDisabled?: boolean
  onRetryUnsent?: (messageIndex: number) => Promise<boolean>
  onRemoveUnsent?: (messageIndex: number, receipt?: { id: string; revision: number }) => Promise<boolean>
  onEditUnsent?: (messageIndex: number, text: string) => void
  held?: boolean
  /** A notice in the transcript already offers to resume the queue, so it is not offered twice. */
  resumeElsewhere?: boolean
  onResume?: (expected: { id: string; revision: number }[]) => Promise<boolean>
  disabled?: boolean
  onEdit: (id: string, revision: number, text: string, retainedAttachmentIds?: string[]) => Promise<boolean>
  onReorder: (expected: { id: string; revision: number }[], orderedIds: string[]) => Promise<boolean>
  onSteer: (index: number, expected?: { id: string; revision: number }) => Promise<boolean>
  /** The active turn has not reached the provider, so a queued prompt has nothing to steer. */
  steerUnavailable?: boolean
  onRemove: (index: number, expected?: { id: string; revision: number }) => Promise<boolean>
}

/** Compact file pill used for attachments and Skills context on queued prompts. */
function FileChip({ name, title, trailing }: { name: string; title?: string; trailing?: ReactNode }) {
  return <span className="uam-queue-chip" title={title}>
    <span className="uam-queue-chip__name">{name}</span>
    {trailing}
  </span>
}

/** Removed rows stay visible for the exit animation; reduced motion or no matchMedia (jsdom) drops them at once. */

/** Reorder slide length: --dur-base (180 ms) scaled by Appearance > Animation speed. */
export const REORDER_MS = 180
/** Matches --ease-out-soft, which Web Animations cannot read from CSS. */
const REORDER_EASING = 'cubic-bezier(0.22, 1, 0.36, 1)'

/** Edits queue snapshots separately from the composer; native ID/revision guards own admission. */
export function InlinePromptQueue({ steerUnavailable = false, prompts, unsentPrompts = [], unsentActionsDisabled = false, unsentReceiptDeleteDisabled = unsentActionsDisabled, onRetryUnsent, onRemoveUnsent, onEditUnsent, held = false, resumeElsewhere = false, onResume, disabled = false, onEdit, onReorder, onSteer, onRemove }: InlinePromptQueueProps) {
  const [editing, setEditing] = useState<{ id: string; revision: number; text: string; images: ImagePlace[]; removedIds: string[] } | null>(null)
  // Every text of this edit with the images its markers stood for, so undo and redo bring back the same ones.
  const editHistory = useRef<{ steps: { text: string; images: ImagePlace[] }[]; at: number }>({ steps: [], at: 0 })
  const [pending, setPending] = useState(false)
  const pendingRef = useRef(false)
  const blocked = disabled || pending
  const reorderable = prompts.every((prompt) => prompt.id && prompt.revision && !prompt.prepared)
  const [leaving, setLeaving] = useState<{ prompt: AcpQueuedPrompt; index: number }[]>([])
  const previousPrompts = useRef(prompts)
  useLayoutEffect(() => {
    const before = previousPrompts.current
    previousPrompts.current = prompts
    if (!motionAllowed()) return
    const ids = new Set(prompts.map((prompt) => prompt.id))
    const removed = before.flatMap((prompt, index) => prompt.id && !ids.has(prompt.id) ? [{ prompt, index }] : [])
    if (removed.length) setLeaving((current) => [...current.filter((item) => !ids.has(item.prompt.id)), ...removed])
  }, [prompts])
  useLayoutEffect(() => {
    if (leaving.length === 0) return
    // Removed rows play --dur-exit, which follows Animation speed, so the timer scales with it.
    const timer = window.setTimeout(() => setLeaving([]), scaledMs(EXIT_MS))
    return () => window.clearTimeout(timer)
  }, [leaving])
  const rows = prompts.map((prompt, index) => ({ prompt, index, leaving: false }))
  for (const item of leaving) rows.splice(Math.min(item.index, rows.length), 0, { ...item, leaving: true })
  const [drag, setDrag] = useState<{ from: number; over: number } | null>(null)
  const canDrag = reorderable && !blocked && !held && !editing
  // FLIP: when the queue order changes (drag, drop or up/down), rows slide from their old offset to the new one.
  const listRef = useRef<HTMLDivElement>(null)
  const layoutRef = useRef<{ order: string; tops: Map<string, number> }>({ order: '', tops: new Map() })
  useLayoutEffect(() => {
    const rowEls = Array.from(listRef.current?.querySelectorAll<HTMLElement>('[data-queue-id]') ?? [])
    const order = rowEls.map((row) => row.dataset.queueId).join('\n')
    const tops = new Map(rowEls.map((row) => [row.dataset.queueId!, row.getBoundingClientRect().top]))
    const previous = layoutRef.current
    // Read the speed only when the order changed: the scale is a computed style, and this effect runs every render.
    const duration = previous.order && order !== previous.order && motionAllowed() && typeof HTMLElement.prototype.animate === 'function' ? scaledMs(REORDER_MS) : 0
    if (duration > 0) {
      for (const row of rowEls) {
        const before = previous.tops.get(row.dataset.queueId!)
        const dy = before === undefined ? 0 : before - tops.get(row.dataset.queueId!)!
        if (dy) row.animate([{ transform: `translateY(${dy}px)` }, { transform: 'translateY(0)' }], { duration, easing: REORDER_EASING })
      }
    }
    layoutRef.current = { order, tops }
  })

  /** `failure` is the one-sentence notice; `hint` (the next step) joins any cause in its detail. */
  async function run(operation: () => Promise<boolean>, failure: string, hint: string, finish?: () => void) {
    if (blocked || pendingRef.current) return
    pendingRef.current = true
    setPending(true)
    try {
      if (await operation()) finish?.()
      else reportAppFailure(failure, hint)
    } catch (error) {
      reportAppFailure(failure, failureDetail(error, hint))
    } finally {
      pendingRef.current = false
      setPending(false)
    }
  }

  function reorder(from: number, to: number) {
    const expected = prompts.map((prompt) => ({ id: prompt.id!, revision: prompt.revision! }))
    const ordered = expected.map((prompt) => prompt.id)
    const [moved] = ordered.splice(from, 1)
    ordered.splice(to, 0, moved)
    void run(() => onReorder(expected, ordered), 'The queue could not be reordered.', 'The queue may have changed. Try again.')
  }

  function move(index: number, direction: number) {
    reorder(index, index + direction)
  }

  if (prompts.length === 0 && unsentPrompts.length === 0 && !editing && leaving.length === 0) return null
  const editedPrompt = editing ? prompts.find((prompt) => prompt.id === editing.id) : undefined
  const editedPromptIndex = editedPrompt ? prompts.indexOf(editedPrompt) : -1
  const staleEdit = Boolean(editing && (!editedPrompt || editedPrompt.revision !== editing.revision))
  const markdownStoreFiles = editedPrompt?.markdownStoreFiles ?? []
  // An image the prompt wrote in its text stays only while its marker does, and the images follow the order of their markers.
  const editedImages = editedPrompt?.attachments.filter(isImageAttachment) ?? []
  const writtenImageIds = editedPrompt ? placedImages(editedPrompt.text, editedImages).map((place) => place.id) : []
  const retainedAttachments = editing && editedPrompt
    ? withImageOrder(editedPrompt.attachments.filter((attachment) => !editing.removedIds.includes(attachment.id) &&
      (!writtenImageIds.includes(attachment.id) || editing.images.some((place) => place.id === attachment.id))), editing.images.map((place) => place.id))
    : []
  const hasPromptContent = Boolean(editing?.text.trim() || retainedAttachments.length || editedPrompt?.markdownStoreFiles.length)
  const saveEdit = () => {
    if (!editing || !editedPrompt) return
    const ids = retainedAttachments.map((attachment) => attachment.id)
    const unchanged = ids.length === editedPrompt.attachments.length && ids.every((id, index) => id === editedPrompt.attachments[index].id)
    // Typed text that only reads like a marker names no image.
    const { text } = breakLookalikes(editing.text, new Set(editedImages.map((image) => image.name)), new Set(editing.images.map((place) => place.start)))
    void run(() => onEdit(editing.id, editing.revision, text, unchanged ? undefined : ids), 'The queued prompt could not be saved.', 'The queued prompt may have changed. Your edit is kept.', () => setEditing(null))
  }
  return <div className="uam-queue mb-1.5" role="group" aria-label="Queued prompt">
    {prompts.length > 0 && <span className="sr-only" role="status">{prompts.length} queued prompt{prompts.length === 1 ? '' : 's'}</span>}
    {unsentPrompts.length > 0 && <div className="uam-queue-list" role="group" aria-label="Unsent prompts">
      {unsentPrompts.map((prompt) => <div key={prompt.receipt?.id ?? prompt.messageIndex} className="uam-queue-row uam-queued-prompt" data-unsent-message-index={prompt.receipt ? undefined : prompt.messageIndex} data-unsent-receipt-id={prompt.receipt?.id}>
        <div className="uam-queue-row__main">
          <span className="uam-label uam-queue-row__label">{prompt.sending ? 'Sending' : 'Unsent'}</span>
          <span className="uam-queue-row__text">{prompt.text}</span>
          <div className="uam-queue-row__actions">
            {onEditUnsent && !prompt.receipt && <IconButton size="sm" icon={<Pencil size={13} />} label="Edit unsent message" disabled={blocked || unsentActionsDisabled || Boolean(prompt.recoveryPending) || Boolean(editing)} onClick={() => onEditUnsent(prompt.messageIndex, prompt.text)} />}
            {prompt.retryable && onRetryUnsent && <IconButton size="sm" icon={<CornerUpRight size={14} />} label="Retry message" disabled={blocked || unsentActionsDisabled || Boolean(prompt.recoveryPending) || Boolean(editing)} onClick={() => void run(() => onRetryUnsent(prompt.messageIndex), 'The unsent prompt could not be retried.', 'Your input is kept.')} />}
            {onRemoveUnsent && <IconButton size="sm" icon={<X size={14} />} label="Remove unsent prompt" disabled={blocked || (prompt.receipt ? unsentReceiptDeleteDisabled : unsentActionsDisabled) || Boolean(prompt.sending || (prompt.recoveryPending && !prompt.receipt)) || Boolean(editing)} onClick={() => void run(() => onRemoveUnsent(prompt.messageIndex, prompt.receipt), 'The unsent prompt could not be removed.', 'Your input is kept.')} />}
          </div>
        </div>
        {prompt.attachments.length > 0 && <div className="uam-queue-row__files" aria-label="Unsent prompt files">
          {prompt.attachments.map((attachment) => <FileChip key={attachment.id} name={attachment.name} title={attachment.path || attachment.name} />)}
        </div>}
      </div>)}
    </div>}
    {held && !resumeElsewhere && <div className="uam-queue-held">
      <StatusDot tone="warning" size={7} />
      <span className="uam-queue-held__copy">
        <strong>Queue held</strong>
        <span>Resume to send these queued prompts.</span>
      </span>
      <Button type="button" size="sm" variant="secondary" disabled={blocked || !onResume || !reorderable || prompts.length === 0 || Boolean(editing)} onClick={() => void run(() => onResume!(prompts.map((prompt) => ({ id: prompt.id!, revision: prompt.revision! }))), 'The queue could not be resumed.', 'The queue may have changed. Your queued prompts are kept.')}>Resume queue</Button>
    </div>}
    <div className="uam-queue-list" ref={listRef}>{rows.map(({ prompt, index, leaving: exiting }) => exiting
      ? <div key={`leaving-${prompt.id}`} className="uam-queue-row uam-queued-prompt" data-leaving="" aria-hidden>
        <div className="uam-queue-row__main"><span className="uam-queue-row__text">{prompt.text}</span></div>
      </div>
      : <div
        key={prompt.id ?? `legacy-${index}`}
        className={['uam-queue-row uam-queued-prompt', drag?.from === index && 'is-dragging', drag && drag.from !== index && drag.over === index && (drag.over > drag.from ? 'is-drop-after' : 'is-drop-before')].filter(Boolean).join(' ')}
        data-queue-id={prompt.id}
        data-held={held || undefined}
        draggable={canDrag || undefined}
        onDragStart={canDrag ? (event) => {
          event.dataTransfer.effectAllowed = 'move'
          event.dataTransfer.setData('text/plain', prompt.id!)
          setDrag({ from: index, over: index })
        } : undefined}
        onDragOver={drag ? (event) => {
          event.preventDefault()
          event.dataTransfer.dropEffect = 'move'
          if (drag.over !== index) setDrag({ ...drag, over: index })
        } : undefined}
        onDrop={drag ? (event) => {
          event.preventDefault()
          setDrag(null)
          if (drag.from !== index) reorder(drag.from, index)
        } : undefined}
        onDragEnd={() => setDrag(null)}
      >
      <div className="uam-queue-row__main">
        <span className="uam-queue-row__grip" aria-hidden title={canDrag ? 'Drag to reorder' : undefined} data-disabled={canDrag ? undefined : ''}><GripVertical size={13} /></span>
        <span className="uam-label uam-queue-row__label">Queued{prompts.length > 1 ? ` ${index + 1}` : ''}</span>
        <span className="uam-queue-row__text">{prompt.text}</span>
        <div className="uam-queue-row__actions">
          <IconButton size="sm" icon={<Pencil size={13} />} label="Edit queued prompt" disabled={blocked || !prompt.id || !prompt.revision || prompt.prepared || Boolean(editing)} onClick={() => {
            const images = placedImages(prompt.text, prompt.attachments.filter(isImageAttachment))
            editHistory.current = { steps: [{ text: prompt.text, images }], at: 0 }
            setEditing({ id: prompt.id!, revision: prompt.revision!, text: prompt.text, images, removedIds: [] })
          }} />
          <IconButton size="sm" icon={<ArrowUp size={13} />} label="Move queued prompt up" disabled={blocked || !reorderable || index === 0 || Boolean(editing)} onClick={() => move(index, -1)} />
          <IconButton size="sm" icon={<ArrowDown size={13} />} label="Move queued prompt down" disabled={blocked || !reorderable || index === prompts.length - 1 || Boolean(editing)} onClick={() => move(index, 1)} />
          <IconButton size="sm" icon={<CornerUpRight size={14} />} label="Steer with this prompt now" disabled={held || steerUnavailable || blocked || prompt.prepared || Boolean(editing)} onClick={() => void run(() => onSteer(index, prompt.id && prompt.revision ? { id: prompt.id, revision: prompt.revision } : undefined), 'The queued prompt could not be sent.', 'Try again.')} />
          <IconButton size="sm" icon={<X size={14} />} label="Remove queued prompt" disabled={blocked || prompt.prepared || Boolean(editing)} onClick={() => void run(() => onRemove(index, prompt.id && prompt.revision ? { id: prompt.id, revision: prompt.revision } : undefined), 'The queued prompt could not be removed.', 'Try again.')} />
        </div>
      </div>
      {(!editing || editing.id !== prompt.id) && (prompt.attachments.length > 0 || prompt.markdownStoreFiles.length > 0) && <div className="uam-queue-row__files" aria-label={`Queued ${index + 1} files`}>
        {prompt.attachments.map((attachment) => <FileChip key={attachment.id} name={attachment.name} title={attachment.path || attachment.name} />)}
        {prompt.markdownStoreFiles.map((filePath) => <FileChip key={filePath} name={filePath.split(/[\\/]/).pop() || filePath} title={filePath} />)}
      </div>}
    </div>)}</div>
    {editing && <div className="uam-queue-edit">
      <div className="uam-queue-edit__head">
        <span className="uam-queue-edit__badge" aria-hidden />
        <span>{editedPromptIndex >= 0 ? `Editing queued ${editedPromptIndex + 1}` : 'Editing queued prompt'}</span>
      </div>
      {retainedAttachments.length > 0 && <div className="uam-queue-row__files" aria-label="Queued prompt attachments">
        {retainedAttachments.map((attachment) => <FileChip key={attachment.id} name={attachment.name} title={attachment.path || attachment.name} trailing={<>
          <span className="uam-queue-chip__type">{attachment.type === 'directory' ? 'dir' : attachment.type}</span>
          <IconButton icon={<X size={12} aria-hidden />} label={`Remove ${attachment.name} attachment`} size="sm" className="uam-attachment-remove"
            disabled={blocked || staleEdit || editedPrompt?.prepared} onClick={() => {
            if (blocked || staleEdit || editedPrompt?.prepared || pendingRef.current) return
            setEditing((current) => {
              if (!current) return current
              const place = current.images.find((image) => image.id === attachment.id)
              // An image in the text goes with its marker.
              if (!place) return { ...current, removedIds: [...current.removedIds, attachment.id] }
              const { text, at } = withoutRanges(current.text, [place])
              return { ...current, text, images: current.images.filter((image) => image !== place).map((image) => ({ id: image.id, start: at(image.start), end: at(image.end) })) }
            })
          }} />
        </>} />)}
      </div>}
      {markdownStoreFiles.length > 0 && <div className="uam-queue-row__files" aria-label="Queued Skills context">
        {markdownStoreFiles.map((filePath) => <FileChip key={filePath} name={filePath.split(/[\\/]/).pop() || filePath} title={filePath} />)}
      </div>}
      <textarea aria-label="Edit queued prompt text" className="uam-queue-edit__input" rows={3} value={editing.text} disabled={pending} onChange={(event) => {
        const { value, selectionStart } = event.target
        const { inputType } = event.nativeEvent as InputEvent
        const history = editHistory.current
        const texts = history.steps.map((item) => item.text)
        // One undo or redo of the browser can cover several edits.
        const step = inputType === 'historyUndo' ? texts.slice(0, history.at).lastIndexOf(value)
          : inputType === 'historyRedo' ? texts.indexOf(value, history.at + 1) : -1
        const images = history.steps[step]?.images ??
          imagesAfterTextEdit(editing.text, editing.images, value, selectionStart, editedImages.filter((image) => writtenImageIds.includes(image.id)))
        editHistory.current = step >= 0 ? { ...history, at: step } : { steps: [...history.steps.slice(0, history.at + 1), { text: value, images }], at: history.at + 1 }
        setEditing({ ...editing, text: value, images })
      }} onKeyDown={(event) => {
        if (event.key === 'Escape') {
          event.preventDefault()
          event.stopPropagation()
          if (!pendingRef.current) setEditing(null)
        } else if (event.key === 'Enter' && (event.metaKey || event.ctrlKey) && !event.nativeEvent.isComposing) {
          event.preventDefault()
          event.stopPropagation()
          if (!staleEdit && !editedPrompt?.prepared && hasPromptContent) saveEdit()
        }
      }} />
      <div className="uam-queue-edit__actions">
        <Button type="button" size="sm" variant="primary" disabled={blocked || staleEdit || editedPrompt?.prepared || !hasPromptContent} onClick={saveEdit}>{pending ? 'Saving…' : 'Save'}</Button>
        <Button type="button" size="sm" variant="ghost" disabled={pending} onClick={() => setEditing(null)}>Cancel</Button>
      </div>
      {staleEdit && <Notice tone="error" dismissible={false} dismissLabel="Dismiss">Queued prompt changed. Cancel to reload it. Your edit is kept.</Notice>}
    </div>}
  </div>
}
