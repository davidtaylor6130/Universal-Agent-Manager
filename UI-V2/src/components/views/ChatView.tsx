import { sessionById } from '../../utils/sessionIndex'
import { useListedSessions } from '../../hooks/useListedSessions'
import { AutomationStartQuestion } from '../chat/AutomationStartQuestion'
import { ComputerUseHistoryDialog, describeComputerUseEntry } from '../chat/ComputerUseHistoryDialog'
import { LinkedPullRequests, WatchPullRequestDialog } from '../chat/LinkedPullRequests'
import type { AcpPromptPresentationObserver } from '../../store/storeTypes'
import { subagentParentFor, subscribeSubagentNavigation, subagentNavigationRevision } from '../../utils/subagentNavigation'
import { failureDetail, firstSentence, reportAppFailure, reportAppNotice, resolveAppNotice } from '../../utils/appFailure'
import type { AcpBinding, AcpQueuedPrompt, AcpTurnEvent, ManualCompactionAvailability, ProviderSwitchOverride } from '../../store/cpp/types'
import { attachmentsEquivalent } from '../../store/cpp/reconcile'
import { MAX_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS, messageAttachments, sanitizeManualCompaction, sanitizeNativeInputId, sanitizeOriginRequestId, sanitizeManagedOriginRunId } from '../../store/cpp/sanitizers'
import { formatContextReferences } from '../../utils/contextReferences'
import { acknowledgeComposerReferences, captureComposerReferenceSubmission, composerReferenceSubmissionIsCurrent, type ComposerReferenceSubmission } from '../../utils/composerReferenceSubmission'
import { FileInspectionProvider } from '../shared/FileInspectionProvider'
import { chatHasUnfinishedWork, providerSwitchLockReason, providerSwitchOverrideUnlocks } from '../../utils/chatWork'
import { MessageNavigationRail } from '../chat/MessageNavigationRail'
import { motionScrollBehavior } from '../../utils/motionStorage'
import { ChangedFilesTree } from '../chat/ChangedFilesTree'
import { isSvnMergeTrackingRow } from '../shared/svnMergeTracking'
import { changedLineTotals } from '../chat/changedFilesTreeModel'
import { SubagentWaitStatus, isWaitingOnSubagents } from '../chat/SubagentWaitStatus'
import { isManagedSubagentTool } from '../chat/managedSubagents'
import { isInlineSubagentLaunch } from '../chat/inlineSubagents'
import { InitialManagedSubagentGroup, InlineSubagentProvider } from '../chat/InlineSubagentGroup'
import { openSubagentView } from '../../utils/subagentNavigation'
import { InlinePromptQueue, type UnsentPrompt } from '../chat/InlinePromptQueue'
import { OutgoingRecoveryActions } from '../chat/OutgoingMessageRow'
import { ConversationTurn, type ConversationDelivery } from '../chat/ConversationTurn'
import { PersistedConversationMessage, TurnStartTime } from '../chat/PersistedConversationMessage'
import { ALWAYS_OPEN_WORK_SECTION, buildVisibleWorkSections, findWorkSectionStartIndex, dayDividerLabel, hasSubstantiveOutput, previousAssistantMessage, responseFlags, reviewAssistantLabel, turnTimestampLabel } from '../chat/conversationHistoryModel'
import { addOutgoingAttempt, automationPromptRowKey, nextOutgoingKey, outgoingScope, readOutgoingAttempts, subscribeOutgoingAttempts, updateOutgoingAttempts, type OutgoingAttempt } from '../../utils/outgoingMessagePresentation'
import { CLAUDE_ENABLED, CODEX_ENABLED, COMPUTER_USE_ENABLED, OPENCODE_ENABLED, SSH_ENABLED } from '../../config/buildFeatures'
import { assignChatToPane, readChatGridLayout } from '../../utils/chatGridStorage'
import { ClipboardEvent, DragEvent, FormEvent, KeyboardEvent, type ReactElement, type ReactNode, cloneElement, memo, useCallback, useEffect, useId, useLayoutEffect, useMemo, useRef, useState, useSyncExternalStore } from 'react'
import { createPortal, flushSync } from 'react-dom'
import { useShallow } from 'zustand/react/shallow'
import { shallow } from 'zustand/shallow'
import type { ComputerUseActionResult, ComputerUseHistoryEntry, Session } from '../../types/session'
import { VcsFollowChoice, useVcsFollowKey } from '../shared/VcsFollowChoice'
import { useAppStore, type ChatAttachmentInput, type DictationPushMessage, type VcsChangedFile, type VcsCommitStatus, type UamAgentCycleShortcut, type UamAgentSummary } from '../../store/useAppStore'
import type { Attachment, Message, MessageBranchWitness } from '../../types/message'
import type { Provider } from '../../types/provider'
import type { Goal } from '../../types/goal'
import { RemoteDirectoryBrowser } from '../sidebar/RemoteDirectoryBrowser'
import { GoalBanner } from '../shared/GoalBanner'
import { CODEX_CLI_PROVIDER_ID, DEFAULT_PROVIDER_ID, GEMINI_CLI_PROVIDER_ID, normalizeCliProviderIdAlias, fallbackProviderForId, isClaudeProvider, isCodexProvider, isOpenCodeProvider, missingCliMessage, permissionTierForProvider, providerCapabilities, providerDisabledOn, providerMetadataForId, providerShortName } from '../../utils/providerMetadata'
import { buildProviderReasoningOptions, buildCodexSpeedOptions, CODEX_SPEED_INHERIT_ID, buildModelOptions, modelOptionFor, optionsModelId, providerModeOptions, providerRuntimeLabel } from '../chat/modelOptions'
import { CompactingScene, RefreshingScene, SleepingScene } from '../chat/StatusScenes'
import { buildAcpErrorCopyText, ChatAnnouncer, ChatStatusStrip, CopyTextButton, ReplyAnnouncement, statusColor, statusLabel } from '../chat/StatusHelpers'
import { restartWithRaisedTimeout, TIMEOUT_RESTART_STEP_SECONDS, TimeoutStopNotice, type TimeoutRestartOutcome } from '../chat/TimeoutStopNotice'
import { SubAgentDisclosureProvider, WorkSectionContext, ConversationWork, type WorkTraceDisclosureState } from '../chat/ConversationWork'
import { MessageFrame, ToolCallModal, UserInputInlineCard } from '../chat/ToolCallViews'
import type { QuestionSubmitState } from '../chat/QuestionInput'
import { questionKeyFor, useQuestionMemory } from '../chat/questionMemoryStore'
import { RepositoryDiffDialog } from '../shared/RepositoryDiffDialog'
import { attachmentChipKind, AttachmentList, PersistedMessageContent, TurnTimelineContent, formatWorkedDuration, stoppedResponseLabel, attachmentLabel, goalReviewForMessage, type WorkingDisplayMode } from '../chat/MessageBlocks'
import { acpRuntimeBlocksControlChanges, PERMISSION_MODES, ComposerIcon, ComposerSendButton, ComposerToolbar, ComposerAgentSelector, permissionModeIcon, reasoningIcon, permissionModeForTier, providerConfigVariantOptions, type DictationState } from '../chat/Composer'
import { MenuItem, Notice, ViewportMenu, type NoticeTone } from '../ui'
import { CustomIcon } from '../shared/CustomIcon'
import { ChatBranchPicker } from '../chat/ChatBranchPicker'
import { runningSvnSwitch } from '../../store/svnSwitches'
import { composerWorkspaceName } from '../../utils/workspacePresentation'
import { AlertTriangle, ArrowDown, AtSign, CircleAlert, FolderGit2, CornerUpLeft, GitBranch, Brain, BookOpen, ChevronRight, CornerUpRight, Cpu, Eye, FileText, History, LoaderCircle, MessageSquare, MessageSquareDashed, MousePointer2, Paperclip, Pause, Pencil, Play, Shield, Square, Target, X } from 'lucide-react'
import { MEMORY_LEVEL_OPTIONS, memoryLevelInForce, memoryLevelLabel, type MemoryLevel } from '../../types/memory'
import { Button, ConfirmDialog, Dialog, IconButton, Reveal, RowButton, Tooltip, motionAllowed, scaledMs, usePresence } from '../ui'
import { messageMotionPhase, type MessageMotionPhase } from '../chat/messageMotion'
import '../chat/SubagentDisclosure.css'
import { isCefContext, sendToCEF, createRequestId } from '../../ipc/cefBridge'
import { setPreferredBranch } from '../../utils/branchPreferenceStorage'
import { requestChatInputFocus } from '../../utils/activeInputFocus'
import { ContextChip } from '../chat/ContextChip'
import { ComposerReferenceChips, useComposerReferences } from '../chat/ComposerContextReferences'
import { draftFileMentions } from '../../utils/fileContextReferences'
import { createComposerDraftStore, useComposerDraftSelector, type ComposerDraftSnapshot } from '../chat/composerDraftStore'
import { ComposerRichInput, composerInputEditable, insertComposerImages, setComposerInputSelection, type ComposerInputHandlers } from '../chat/ComposerRichInput'
import { mentionActionToken, replaceSlashAction, slashActionToken } from '../../utils/slashActionToken'
import { compactCommandInstructions } from '../../utils/compactCommand'
import { attachmentsInTextOrder, breakLookalikes, imageFileName, isImageAttachment, placedImages, withImageOrder, withoutImages } from '../../utils/imageTokens'
import { findSkillTokens, promptSkillEntries, retainedSkillFiles, sameSkillPath, skillCommandName, slashName } from '../../utils/skillTokens'
import { acknowledgeChatComposerDraft, beginStagingAttachments, composerAttachmentsFor, composerImageAvailable, failStagingAttachments, finishStagingAttachments, openChatComposer, placeComposerImages, readChatComposerDraft, readyAttachments as finishedAttachments, removedComposerImageIds, restoreComposerAttachments, stagedFileShared, subscribeComposerAttachments, subscribeComposerDraftAcknowledgements, takeRemovedComposerImages, updateComposerAttachments, withoutAcknowledgedComposerDraft, writeChatComposerDraft, type LocalAttachment } from '../../utils/composerDraftStorage'
import { getTopmostModal } from '../../utils/modalFocus'

// Confirmed pre-send refusals only; a replaced chat's in-flight outcome is unknown and keeps its own notice.
const UNSENT_PROMPT_NOTICE = /this prompt wasn't sent/i
const UNSENT_PROMPT_MESSAGE = "The chat's workspace or provider changed, so this prompt wasn't sent. Review the selected references, then send again."

interface ChatViewProps {
  session: Session
  accentColor?: string
  navigationKey?: string
  showSubagentLineage?: boolean
  /** Presentation only: retain transcript actions/recovery; hide the standing input and its entry points. */
  showComposer?: boolean
}

type SlashCommand = {
  id: string
  label: string
  hint: string
  icon: ReactNode
  run: () => void
  /** Picking from a typed `/` token writes this into the draft in its place (a skill's inline token). */
  insertText?: string
  groupEntries?: SlashCommand[]
  /** Listed with its reason but not selectable. */
  disabled?: boolean
}

function manualCompactionForChat(session: Session | undefined, acp: AcpBinding | undefined): ManualCompactionAvailability | undefined {
  const support = sanitizeManualCompaction(acp?.manualCompaction)
  if (!session || !acp || !support?.available || session.importedReadOnly || !acp.running || acp.lifecycleState !== 'ready'
    || acpRuntimeBlocksControlChanges(acp) || acp.compacting || acp.queueHeld || (acp.queuedPrompts?.length ?? 0) > 0
    || acp.pendingPermission || acp.pendingUserInput || support.providerId !== session.providerId || support.providerId !== acp.providerId
    || support.modelId !== (session.modelId ?? '') || support.nativeSessionId !== acp.sessionId) return undefined
  return support
}

function sameManualCompactionTarget(left: ManualCompactionAvailability, right: ManualCompactionAvailability): boolean {
  return left.providerId === right.providerId && left.modelId === right.modelId && left.nativeSessionId === right.nativeSessionId
}

type ComposerNoticeTone = NoticeTone
type SlashNotice = { message: string; tone: NoticeTone; detail?: string }
const noticeFor = (message: string, tone: NoticeTone, detail?: string): SlashNotice | null => message ? { message, tone, detail } : null
// Last chat-history failure alerted; module-level so remounting ChatView does not re-alert the same stored error.
let reportedHistoryFailure = ''
type PermissionChangeResult = { ok: boolean; cancelled?: boolean; error?: string }

function normalizePermissionChangeResult(result: boolean | PermissionChangeResult): PermissionChangeResult {
  return typeof result === 'boolean' ? { ok: result } : result
}

const INITIAL_RENDERED_MESSAGES = 200
const EMPTY_GOALS: Goal[] = []
const RENDERED_MESSAGE_BATCH_SIZE = 100
const IDLE_PALETTE_DRAFT: ComposerDraftSnapshot = { text: '', selection: { start: 0, end: 0 } }
/** Drops a removed attachment's copy in the chat's folder, unless another image of the draft uses the same file. */
function dropStagedCopy(chatId: string, attachment: LocalAttachment) {
  if (!isCefContext() || stagedFileShared(chatId, attachment)) return
  // A copy still running stops between chunks and removes what it wrote.
  if (attachment.status === 'staging') void sendToCEF({ action: 'cancelChatAttachmentStaging', payload: { attachmentId: attachment.id } }).catch(() => undefined)
  // A finished copy that was never sent is deleted; the native side keeps anything a message or queue holds.
  if (attachment.status === 'ready' && attachment.type !== 'directory' && attachment.path) void sendToCEF({ action: 'discardStagedChatAttachment', payload: { chatId, path: attachment.path } }, false).catch(() => undefined)
}

const draftHasTextSelector = (draft: ComposerDraftSnapshot) => draft.text.trim().length > 0
/** The draft while the caret is on a `/` or `@` token, which is when a palette can show; otherwise null, so plain typing skips ChatView. */
function paletteDraftSelector(draft: ComposerDraftSnapshot): ComposerDraftSnapshot | null {
  const { text, selection } = draft
  return slashActionToken(text, selection.start, selection.end) || mentionActionToken(text, selection.start, selection.end) ? draft : null
}
/** The local command the whole draft is, so Send can name it. A string, so typing a message after a leading `/skill` changes nothing here. */
function draftCommandSelector(draft: ComposerDraftSnapshot): string {
  const text = draft.text.trim()
  return compactCommandInstructions(text) !== null ? '/compact' : /^\/side(-return|-dismiss)?$/.test(text) || parseLocalCommand(text) ? text : ''
}
/** Commands UAM applies itself. The first group takes one choice; the second is only ever the whole draft. */
const LOCAL_CHOICE_COMMAND = /^\/(permission|memory|reasoning|speed|variants)(?:\s+(\S+))?$/i
const LOCAL_PLAIN_COMMAND = /^\/(model|goal|computer|attach|skills)$/i
function parseLocalCommand(text: string): { name: string; choice?: string; takesChoice: boolean } | null {
  const match = LOCAL_CHOICE_COMMAND.exec(text) ?? LOCAL_PLAIN_COMMAND.exec(text)
  return match && { name: match[1].toLowerCase(), choice: match[2], takesChoice: LOCAL_CHOICE_COMMAND.test(text) }
}
/** The choice typed after a local command: an exact id or name, else the only one it begins. */
function matchLocalChoice<T extends { id: string; name: string }>(choices: readonly T[], typed: string): T | undefined {
  const wanted = typed.toLowerCase()
  const keys = (choice: T) => [choice.id.toLowerCase(), choice.name.toLowerCase().replace(/\s+/g, '-')]
  const exact = choices.filter((choice) => keys(choice).includes(wanted))
  const matches = exact.length > 0 ? exact : choices.filter((choice) => keys(choice).some((key) => key.startsWith(wanted)))
  return matches.length === 1 ? matches[0] : undefined
}
const draftHasSlashSelector = (draft: ComposerDraftSnapshot) => draft.text.includes('/')
const SCROLL_NEAR_BOTTOM_THRESHOLD = 100

export { buildVisibleWorkSections, reviewAssistantLabel }

export function uamAgentDisplayName(id: string) {
  if (id === 'build') return 'Build'
  if (id === 'plan') return 'Plan'
  return id.split('-').filter(Boolean).map((part) => part[0].toUpperCase() + part.slice(1)).join(' ')
}

export function buildUamAgentCycle(agents: UamAgentSummary[], favoriteIds: string[]) {
  // Delegate-only agents are listed in the picker but are never a chat's own agent, so the cycle skips them.
  const selectable = new Set(agents.filter((agent) => !agent.delegateOnly).map((agent) => agent.id))
  const cycle = ['build', 'plan']
  for (const rawId of favoriteIds) {
    const id = rawId.trim().toLowerCase()
    if (selectable.has(id) && !cycle.includes(id)) cycle.push(id)
  }
  return cycle
}

export function matchesUamAgentCycleShortcut(
  shortcut: UamAgentCycleShortcut,
  event: Pick<KeyboardEvent<HTMLElement>, 'key' | 'shiftKey' | 'ctrlKey' | 'altKey' | 'metaKey'>,
) {
  if (shortcut === 'disabled' || event.key !== 'Tab' || !event.shiftKey) return false
  return event.ctrlKey === (shortcut === 'control+shift+tab') &&
    event.altKey === (shortcut === 'alt+shift+tab') &&
    event.metaKey === (shortcut === 'meta+shift+tab')
}

interface SelectedToolCallRef {
  id: string
  messageId?: string
}

interface PendingClaudePlanPrompt {
  prompt: string
  draft: string
  attachments: Attachment[]
  context: ComposerReferenceSubmission
  /** The original Send chose Steer; Plan-mode resolution keeps that action. */
  steerNow?: boolean
  /** A goal steer creates its goal only after the Plan-mode choice. */
  goal?: { objective: string; tokenBudget: number; executionOwner: 'uam' | 'provider'; sendFailure: string; disarm?: boolean }
}

const PLAN_APPROVE_PROMPT = 'Proceed with the plan.'
const PLAN_DENY_PROMPT = 'Do not proceed with this plan. Please revise it before making changes.'

/** `message` is one fixed sentence for the notice; backend text and next steps go in `detail`. */
type WorkspaceFeedback = { message: string; tone: 'success' | 'warning' | 'error'; detail?: string }

function filePathFromBrowserFile(file: File): string {
  const maybeFile = file as File & { path?: string }
  return typeof maybeFile.path === 'string' ? maybeFile.path : ''
}

// Matches the native staging limit for inline payloads, so an oversized file is refused before it is read into memory.
const MAX_INLINE_ATTACHMENT_BYTES = 25 * 1024 * 1024
// A file with a path on this computer is copied from disk in chunks, up to the native streamed limit.
const MAX_PATH_ATTACHMENT_BYTES = 4 * 1024 * 1024 * 1024
const IMAGE_FILE_NAME = /\.(png|jpe?g|gif|webp|bmp|heic|heif|tiff?)$/i

/** A file the native picker or a drop named by path; the composer never reads its bytes. */
interface NativeFileEntry { path: string; name: string; size: number }

function nativeFileEntries(data: unknown): NativeFileEntry[] {
  const files = (data as { files?: unknown } | null | undefined)?.files
  return Array.isArray(files)
    ? files.filter((file): file is NativeFileEntry => Boolean(file) && typeof file.path === 'string' && Boolean(file.path) && typeof file.name === 'string' && typeof file.size === 'number')
    : []
}

function readFileBase64(file: File): Promise<string> {
  return new Promise((resolve, reject) => {
    if (file.size > MAX_INLINE_ATTACHMENT_BYTES) { reject(new Error(isCefContext() ? `${file.name || 'Attachment'} is larger than the 25 MB limit for dropped or pasted data. Use the attach button to add a larger file from disk.` : `${file.name || 'Attachment'} is larger than the 25 MB limit.`)); return }
    const reader = new FileReader()
    reader.onload = () => {
      const result = typeof reader.result === 'string' ? reader.result : ''
      const comma = result.indexOf(',')
      const data = comma >= 0 ? result.slice(comma + 1) : ''
      // The browser hands back an empty result, without an error, for a file too large to hold as one string.
      if (!data && file.size > 0) { reject(new Error(`${file.name || 'Attachment'} could not be read, so it was not attached.`)); return }
      resolve(data)
    }
    reader.onerror = () => reject(reader.error ?? new Error('Failed to read file.'))
    reader.readAsDataURL(file)
  })
}

function joinedDictationText(base: string, finalText: string, interimText: string) {
  return [base.trimEnd(), finalText.trim(), interimText.trim()].filter(Boolean).join(' ')
}


function fileUriToPath(uri: string): string {
  if (!uri.startsWith('file://')) return uri
  try {
    return decodeURIComponent(new URL(uri).pathname)
  } catch {
    return uri.replace(/^file:\/\//, '')
  }
}

/** True when the turn has answer text and the row's content is exactly that text, in order, so the timeline can replace
 * the row without losing anything. Compaction summaries are saved in content, and the timeline shows or hides them through
 * their own events, so their text is skipped; whitespace between chunks is ignored. A streaming row gets tokens and turn
 * events on separate channels, so either may be ahead; a row whose text agrees up to that point counts. */
function contentIsExactlyTurnText(content: string, events: readonly AcpTurnEvent[], streamingRow = false) {
  let rest = content.trimStart()
  let hasAnswerText = false
  for (const event of events) {
    const answer = event.type === 'assistant_text'
    if (!answer && event.type !== 'context_compaction_summary' && event.type !== 'context_compaction_interrupted' && event.type !== 'context_compaction') continue
    const text = event.text.trim()
    if (!text) continue
    if (rest.startsWith(text)) rest = rest.slice(text.length).trimStart()
    else if (answer) return streamingRow && text.startsWith(rest)
    hasAnswerText ||= answer
  }
  return hasAnswerText && (!rest || streamingRow)
}

/** True when a turn with no answer text (only views, tools or reasoning) has a row with no text either. Replacing that row
 * loses nothing, and keeping it would show its saved view cards beside the timeline's copies (#746). */
function rowMatchesTextFreeTurn(content: string, events: readonly AcpTurnEvent[]) {
  return events.length > 0 && !events.some((event) => event.type === 'assistant_text' && event.text.trim()) && !content.trim()
}

/** Streamed text is appended to the last row while the turn's own events show it, so that row growing changes nothing on
 * screen. Once the turn ends or another row takes over, the row's latest text is read again. */
function onlyHiddenTailGrew(previous: Message[], next: Message[], acp: AcpBinding | undefined, historyStartIndex: number) {
  const last = next.length - 1
  if (last < 0 || previous.length !== next.length || !acp?.processing || !acp.turnEvents?.length) return false
  const recorded = (acp.turnAssistantMessageIndex ?? -1) - historyStartIndex
  if (recorded !== last && (recorded !== last - 1 || next[recorded]?.role !== 'assistant')) return false
  const [before, after] = [previous[last], next[last]]
  return after.role === 'assistant' && Boolean(before.isStreaming && after.isStreaming && before.content.trim()) &&
    shallow({ ...before, content: after.content }, after) && previous.every((message, index) => index === last || message === next[index])
}

function lastMessageIndexWithRole(messages: Message[], role: Message['role']) {
  for (let index = messages.length - 1; index >= 0; index -= 1) {
    if (messages[index].role === role) return index
  }
  return -1
}

function promptReferencesMessage(prompt: AcpQueuedPrompt, nativeIndex: number, message: Message) {
  return Boolean(prompt.id && Number.isSafeInteger(prompt.revision) && prompt.revision! > 0 &&
    !prompt.prepared && prompt.existingUserMessageIndex === nativeIndex && prompt.text === message.content &&
    attachmentsEquivalent(message.attachments ?? [], messageAttachments(prompt)))
}

/** Native certainty owns recovery; pending direct input stays visible without granting Retry authority.
 * Known-unsent user rows keep their transcript slot (only empty trailing output hides); queue-held and discarded rows hide. */
export function projectUnsentPrompts(messages: Message[], historyStartIndex: number, knownIndices: readonly number[], retryIndices: readonly number[], heldPrompts: readonly AcpQueuedPrompt[] = [], pendingDirectPrompts: readonly AcpQueuedPrompt[] = []) {
  const pendingIndices = new Set<number>()
  if (knownIndices.length === 0 && heldPrompts.length === 0 && pendingDirectPrompts.length === 0 && !messages.some((message) => message.acpPromptDiscarded === true)) return { prompts: [] as UnsentPrompt[], hiddenIndices: new Set<number>(), pendingIndices }
  const known = new Set(knownIndices)
  const retryable = new Set(retryIndices)
  const hiddenIndices = new Set<number>()
  const prompts: UnsentPrompt[] = []
  for (let index = 0; index < messages.length; index += 1) {
    const message = messages[index]
    const nativeIndex = historyStartIndex + index
    if (message.role !== 'user' || !message.acpPromptNotSent) continue
    let end = index + 1
    while (end < messages.length && messages[end].role !== 'user') end += 1
    if (messages.slice(index + 1, end).some((output) => output.role !== 'assistant' || hasSubstantiveOutput(output))) continue
    if (!message.acpPromptDiscarded && pendingDirectPrompts.some((prompt) => promptReferencesMessage(prompt, nativeIndex, message))) {
      pendingIndices.add(index)
      continue
    }
    const representedByQueue = heldPrompts.some((prompt) => promptReferencesMessage(prompt, nativeIndex, message))
    if (!representedByQueue && !message.acpPromptDiscarded && !known.has(nativeIndex)) continue
    const inTranscript = !representedByQueue && !message.acpPromptDiscarded
    if (inTranscript) prompts.push({ messageIndex: nativeIndex, text: message.content, attachments: message.attachments ?? [], retryable: retryable.has(nativeIndex) })
    for (let hidden = inTranscript ? index + 1 : index; hidden < end; hidden += 1) hiddenIndices.add(hidden)
  }
  return { prompts, hiddenIndices, pendingIndices }
}

const SENDING_DELIVERY: ConversationDelivery = { state: 'sending', label: 'Waiting for the provider to accept this message. It is never resent automatically.' }
const POOL_WAIT_DELIVERY: ConversationDelivery = { state: 'sending', label: 'Waiting for a compute pool slot. It is sent automatically when one frees.' }
const UNSENT_DELIVERY: ConversationDelivery = { state: 'unsent', label: 'This message was not delivered. Retry, edit or remove it; it is never resent automatically.' }
const HELD_DELIVERY: ConversationDelivery = { state: 'unsent', label: 'This message was not delivered. Edit or remove it; it is never resent automatically.' }
const ACCEPTED_DELIVERY: ConversationDelivery = { state: 'sending', label: 'UAM accepted this message and is waiting for the provider to confirm delivery. It is never resent automatically.' }
const LOCAL_UNCONFIRMED_DELIVERY: ConversationDelivery = { state: 'unconfirmed', label: 'UAM could not confirm whether this message was sent. The submitted message is retained here and is never resent automatically.' }
const attemptDelivery = (attempt: OutgoingAttempt) =>
  attempt.recordedManagedInput ? { state: 'unconfirmed' as const, label: 'This request was saved in the parent chat. Saving it does not confirm provider delivery; it is never resent automatically.' } : attempt.phase === 'rejected' ? LOCAL_UNCONFIRMED_DELIVERY : attempt.phase === 'accepted' ? ACCEPTED_DELIVERY : SENDING_DELIVERY
const AUTOMATION_WAITING_DELIVERY: ConversationDelivery = { state: 'waiting', label: 'This message has not been sent. Start the chat to send it.' }
const RECEIPT_DELIVERY: ConversationDelivery = { state: 'unconfirmed', label: 'UAM could not confirm whether this message reached the provider. Check the chat, then remove it if needed; it is never resent automatically.' }

function canRetryMessageInPlace(messages: Message[], messageIndex: number) {
  const message = messages[messageIndex]
  if (message?.role !== 'user') return false
  for (let index = messages.length - 1; index > messageIndex; index -= 1) {
    const trailing = messages[index]
    if (trailing.role !== 'assistant' || hasSubstantiveOutput(trailing)) return false
  }
  return true
}

function setRepositoryReview(sessionId: string, review: VcsCommitStatus | null) {
  useAppStore.setState((state) => {
    const repositoryReviewBySessionId = { ...state.repositoryReviewBySessionId }
    if (review) repositoryReviewBySessionId[sessionId] = review
    else delete repositoryReviewBySessionId[sessionId]
    return { repositoryReviewBySessionId }
  })
}


const EMPTY_COMPUTER_USE_HISTORY: ComputerUseHistoryEntry[] = []

function ProviderHandoffDialog({
  sourceName,
  targetName,
  blockedReason,
  versionNote,
  override = 'none',
  activeGoal = false,
  loweredPermissionNotice,
  targetManagesPermissions = false,
  extraResetItem,
  onCancel,
  onConfirm,
}: {
  sourceName: string
  targetName: string
  blockedReason?: string
  versionNote?: string
  override?: ProviderSwitchOverride
  activeGoal?: boolean
  /** Says why the switch lowers this chat's permission level to Default, when it does. */
  loweredPermissionNotice?: string
  targetManagesPermissions?: boolean
  extraResetItem?: string
  onCancel: () => void
  /** Resolves true on success, or a refusal reason to show instead of the generic failure. */
  onConfirm: () => Promise<boolean | string>
}) {
  const [switching, setSwitching] = useState(false)
  const [error, setError] = useState('')
  const uncertainDelivery = override !== 'none'

  const confirm = async () => {
    if (switching || blockedReason) return
    setSwitching(true)
    setError('')
    const result = await onConfirm()
    if (result === true) return
    setSwitching(false)
    setError(typeof result === 'string' && result ? result : 'The provider or model could not be changed. Finish any active work and try again.')
  }

  return (
    <ConfirmDialog
      open
      tone={uncertainDelivery ? 'danger' : 'primary'}
      title={`Switch this chat to ${targetName}?`}
      label={`Switch from ${sourceName} to ${targetName}`}
      confirmLabel={uncertainDelivery ? 'Switch anyway' : `Switch to ${targetName}`}
      confirmDisabled={Boolean(blockedReason)}
      busy={switching}
      error={error || undefined}
      onConfirm={() => void confirm()}
      onCancel={onCancel}
    >
      <div className="space-y-4">
        {/* First, so it is in view even when a short window makes this message scroll. */}
        {uncertainDelivery && <Notice tone="warning" role="alert" title="Delivery unconfirmed" dismissible={false}>UAM cannot confirm whether the provider received this chat's latest message. If it did, switching may run that prompt twice.{override.startsWith('stranded') && ' A held message has not been sent and will not be sent; its text stays in this chat.'}{override.endsWith('disconnected') && ' The previous provider keeps running until the host can be reached. UAM then stops it, and new messages wait for that.'}{activeGoal && ' The active goal will be blocked.'} Cancel to leave this chat unchanged.</Notice>}
        <p>UAM keeps the recorded conversation, but provider-native state cannot move between providers.</p>
        <div>
          <div className="uam-label mb-1" style={{ color: 'var(--green)' }}>Kept</div>
          <ul className="list-disc space-y-1 pl-5">
            <li>Chat messages and recorded tool results</li>
            <li>Chat title and workspace</li>
            <li>Selected UAM agent and goals</li>
            <li>{loweredPermissionNotice || targetManagesPermissions ? 'Memory setting' : 'Permission level and memory setting'}</li>
          </ul>
        </div>
        <div>
          <div className="uam-label mb-1" style={{ color: 'var(--warning-text)' }}>Reset for {targetName}</div>
          <ul className="list-disc space-y-1 pl-5">
            <li>Native session and provider-specific live tool state</li>
            <li>Model, reviewer model, reasoning, speed and small model mode, from {targetName}'s defaults</li>
            {targetManagesPermissions && !loweredPermissionNotice && <li>Permission prompts, which {targetName} answers itself</li>}
            {extraResetItem && <li>{extraResetItem}</li>}
          </ul>
        </div>
        {loweredPermissionNotice && <Notice tone="warning" title="Permission level lowered" dismissible={false}>{loweredPermissionNotice}</Notice>}
        <p className="text-xs" style={{ color: 'var(--text-3)' }}>Anything the current provider did not record in UAM will not transfer.</p>
        {blockedReason && <Notice tone="warning" role="alert" title="Cannot switch yet" dismissible={false}>{blockedReason}</Notice>}
        {versionNote && <p className="text-xs" style={{ color: 'var(--text-2)' }}>{versionNote}</p>}
      </div>
    </ConfirmDialog>
  )
}

type ParentViewportDetails = {
  subagentDisclosures?: Set<string>
  workDisclosures?: Map<string, WorkTraceDisclosureState>
  liveDisclosure?: { serial: number; state: WorkTraceDisclosureState }
  sectionChoices?: { sessionId: string; expanded: Record<string, boolean> }
  changesOpenFor?: string
}
const parentViewportVisits = new Map<string, ParentViewportDetails & { top: number; nearBottom: boolean; renderedCount: number }>()

const receiptRetryAvailable = (prompt: AcpQueuedPrompt) => prompt.retryAllowed === true || (prompt.retryAllowed !== false && Number.isSafeInteger(prompt.existingUserMessageIndex) && prompt.existingUserMessageIndex! >= 0)

interface TurnRollback { messageIndex: number; diff: string; diffKeepingCommits: string; commits: string[]; commitCount: number; undoBlocked: string; undoCommits: boolean; reachesTurnStart: boolean }

const ROLLBACK_FILES_SHOWN = 200

/** The files a rollback changes, one row each, with the total below. */
function TurnRollbackFiles({ diff }: { diff: string }) {
  const files = [...diff.matchAll(/^(\d+|-)\t(\d+|-)\t(.+)$/gm)].map(([, added, removed, path]) =>
    ({ path, binary: added === '-', additions: Number(added) || 0, deletions: Number(removed) || 0 }))
  if (files.length === 0) return <p>No files change.</p>
  const totals = changedLineTotals(files)
  const counts = (additions: number, deletions: number) => <>
    <span className="uam-rv-stat__add" style={{ color: 'var(--success)' }}>+{additions}</span>
    <span className="uam-rv-stat__del" style={{ color: 'var(--error)' }}>-{deletions}</span>
  </>
  return <div className="text-xs">
    <ul aria-label="Changed files" className="grid max-h-40 grid-cols-1 gap-1 overflow-y-auto">
      {files.slice(0, ROLLBACK_FILES_SHOWN).map((file) => {
        const cut = file.path.lastIndexOf('/')
        return <li key={file.path} className="flex items-center justify-between gap-3" title={file.path}>
          <span className="uam-rv-file__path">
            <span className="uam-rv-file__name">{file.path.slice(cut + 1)}</span>
            {cut > 0 && <>{' '}<span className="uam-rv-file__dir">{file.path.slice(0, cut)}</span></>}
          </span>{' '}
          <span className="uam-rv-stat shrink-0">{file.binary ? 'Binary' : counts(file.additions, file.deletions)}</span>
        </li>
      })}
      {files.length > ROLLBACK_FILES_SHOWN && <li>and {files.length - ROLLBACK_FILES_SHOWN} more</li>}
    </ul>
    <div className="mt-1 flex items-center justify-between gap-3 pt-1" style={{ borderTop: '1px solid var(--border)', color: 'var(--text)' }}>
      <span>{files.length} {files.length === 1 ? 'file' : 'files'} changed</span>{' '}
      <span className="uam-rv-stat">{counts(totals.additions, totals.deletions)}</span>
    </div>
  </div>
}

/** What rolling a turn back changes, and the choice about commits the agent made during it. */
function TurnRollbackDetails({ rollback, onUndoCommitsChange }: { rollback: TurnRollback; onUndoCommitsChange: (undoCommits: boolean) => void }) {
  const reasonId = useId()
  const { commits, commitCount, undoCommits, undoBlocked, diffKeepingCommits, reachesTurnStart } = rollback
  const one = commitCount === 1
  const keeping = commits.length > 0 && !undoCommits
  const kept = one ? 'the commit is kept' : 'the commits are kept'
  return <div className="grid grid-cols-1 gap-2">
    {commits.length > 0 && <>
      <p>{one ? 'The agent made a commit during this turn:' : `The agent made ${commitCount} commits during this turn:`}</p>
      <ul className="max-h-24 overflow-y-auto font-mono text-xs">{commits.map((commit) => <li key={commit} className="truncate" title={commit}>{commit}</li>)}{commitCount > commits.length && <li>and {commitCount - commits.length} more</li>}</ul>
      <label className="flex items-center gap-2" style={{ color: undoBlocked ? 'var(--text-3)' : 'var(--text)' }}>
        <input type="checkbox" className="uam-rv-check" style={{ marginTop: 0 }} checked={undoCommits} disabled={Boolean(undoBlocked)} aria-describedby={undoBlocked ? reasonId : undefined} onChange={(event) => onUndoCommitsChange(event.currentTarget.checked)} />
        {one ? 'Also undo that commit' : 'Also undo those commits'}
      </label>
      {undoBlocked && <p id={reasonId} className="text-xs">{undoBlocked} {one ? 'It stays' : 'They stay'} in this chat's branch.</p>}
    </>}
    <p>{keeping
      ? diffKeepingCommits
        ? `Only the changes this turn left uncommitted are undone; ${kept}.`
        : `This turn left no other changes, so there is nothing to roll back while ${kept}.`
      : reachesTurnStart
        ? 'This returns the isolated workspace to before this turn.'
        : 'This undoes the changes this turn left uncommitted. Commits made during it are kept.'}</p>
    {(!keeping || diffKeepingCommits) && <TurnRollbackFiles diff={keeping ? diffKeepingCommits : rollback.diff} />}
  </div>
}

/** Composer tab that enters and leaves with the shared subagent disclosure motion; reduced motion skips the exit wait. */
function ComposerTab({ open, children }: { open: boolean; children: ReactElement<{ className?: string; 'data-state'?: string }> }) {
  const { mounted, closing } = usePresence(open)
  const last = useRef(children)
  if (open) last.current = children
  if (!mounted) return null
  const tab = open ? children : last.current
  return cloneElement(tab, { className: `${tab.props.className ?? ''} uam-subagent-disclosure`, 'data-state': closing ? 'closed' : 'open' })
}

export const ChatView = memo(function ChatView({ session, accentColor, navigationKey = '', showSubagentLineage = true, showComposer: composerAllowed = true }: ChatViewProps) {
  // A held automation chat has only its question; Start hands it to the ordinary composer and transcript at once.
  const [automationStartingChatId, setAutomationStartingChatId] = useState('')
  const [automationStartError, setAutomationStartError] = useState('')
  const automationHeld = Boolean(session.automationPendingPrompt) && automationStartingChatId !== session.id
  const showComposer = composerAllowed && !automationHeld
  const sessionBirth = session.createdAt.getTime()
  const showComposerRef = useRef(showComposer)
  showComposerRef.current = showComposer
  const viewportKey = JSON.stringify([session.id, session.createdAt.getTime(), session.providerId, session.executionHostId, navigationKey])
  // Retention belongs to an explicit pane visit; standalone mounts keep their normal initial window.
  const restoredViewport = useMemo(() => navigationKey ? parentViewportVisits.get(viewportKey) : undefined, [viewportKey, navigationKey])
  const subagentDisclosures = useMemo(() => restoredViewport?.subagentDisclosures ?? new Set<string>(), [viewportKey])
  const viewportDetails = useRef<ParentViewportDetails>({})
  const slashListboxId = useId()
  const workspaceMenuId = useId()
  const goalsPopupId = useId()
  const [goalsPopupOwner, setGoalsPopupOwner] = useState<string | null>(null)
  const [goalEditing, setGoalEditing] = useState(false)
  const goalEditingRef = useRef(goalEditing); goalEditingRef.current = goalEditing
  const goalsTriggerRef = useRef<HTMLButtonElement>(null)
  const goalsPopupRef = useRef<HTMLDivElement>(null)
  const goalMutationGenerationRef = useRef(0)
  const goalMutationOwnerRef = useRef<string | null>(null)
  // Draft text and caret live in a store, not ChatView state, so a keystroke re-renders only the composer input (#1025).
  const [draftStore] = useState(() => createComposerDraftStore(readChatComposerDraft(session.id).text))
  const setDraft = draftStore.setText
  const setComposerSelection = draftStore.setSelection
  const draftHasText = useComposerDraftSelector(draftStore, draftHasTextSelector)
  // The palettes read the draft only while the caret is on a `/` or `@` token; the Send label reads only which local command it is.
  const paletteDraft = useComposerDraftSelector(draftStore, paletteDraftSelector) ?? IDLE_PALETTE_DRAFT
  const draftCommand = useComposerDraftSelector(draftStore, draftCommandSelector)
  const draftHasSlash = useComposerDraftSelector(draftStore, draftHasSlashSelector)
  const [submitting, setSubmitting] = useState(false)
  const [referenceCaptureLoading, setReferenceCaptureLoading] = useState(false)
  // The @ word the list was closed for (position and text); editing the word reopens the list.
  const [dismissedMention, setDismissedMention] = useState<string | null>(null)
  const [mentionNavigated, setMentionNavigated] = useState(false)
  const [compacting, setCompacting] = useState(false)
  const [chatHistoryRetryingIds, setChatHistoryRetryingIds] = useState<Set<string>>(() => new Set())
  const [steering, setSteering] = useState(false)
  const [dictationState, setDictationState] = useState<DictationState>('idle')
  const [dictationElapsedSeconds, setDictationElapsedSeconds] = useState(0)
  const [dictationError, setDictationError] = useState('')
  const reportedDictationError = useRef('')
  const [selectedToolCallRef, setSelectedToolCallRef] = useState<SelectedToolCallRef | null>(null)
  const [modelOpen, setModelOpen] = useState(false)
  const [workspaceMenuOpen, setWorkspaceMenuOpen] = useState(false)
  const [watchPullRequestOpen, setWatchPullRequestOpen] = useState(false)
  const [remoteMoveFolderId, setRemoteMoveFolderId] = useState('')
  const [remoteBrowseKey, setRemoteBrowseKey] = useState('')
  const [claudePlanPrompt, setClaudePlanPrompt] = useState<PendingClaudePlanPrompt | null>(null)
  const claudePlanResolvingRef = useRef<PendingClaudePlanPrompt | null>(null)
  const [workspaceFeedback, setWorkspaceFeedback] = useState<WorkspaceFeedback | null>(null)
  const [workspaceActionBusy, setWorkspaceActionBusy] = useState(false)
  const [goalError, setGoalError] = useState('')
  const [goalSubmitting, setGoalSubmitting] = useState(false)
  const [goalArmNextMessage, setGoalArmNextMessage] = useState(false)
  const [slashIndex, setSlashIndex] = useState(0)
  const [slashNotice, setSlashNotice] = useState<SlashNotice | null>(null)
  const [slashGroup, setSlashGroup] = useState('')
  const [slashGroupIndex, setSlashGroupIndex] = useState(0)
  const [permissionMenuOpen, setPermissionMenuOpen] = useState(false)
  const [confirmYolo, setConfirmYolo] = useState(false)
  // Chips live outside ChatView, so a copy still running keeps its chip when this view unmounts and comes back.
  useMemo(() => restoreComposerAttachments(session.id), [session.id])
  const sharedAttachments = useSyncExternalStore(subscribeComposerAttachments, () => composerAttachmentsFor(session.id))
  // The images of this pane's own text, in its order: panes showing one chat share the images but not the text, and
  // images of one name pair with their markers by order.
  const textImageIdsRef = useRef<string[] | null>(null)
  textImageIdsRef.current ??= readChatComposerDraft(session.id).images?.map((image) => image.id) ?? []
  const paneAttachments = useCallback((shared = composerAttachmentsFor(session.id)) => withImageOrder(shared, textImageIdsRef.current ?? []), [session.id])
  const composerAttachments = useMemo(() => paneAttachments(sharedAttachments), [paneAttachments, sharedAttachments])
  const composerImages = useMemo(() => composerAttachments.filter(isImageAttachment), [composerAttachments])
  // An image written in the text is its chip there; the row above shows the rest. A string, so typing never re-renders this view.
  const placedImageKey = useComposerDraftSelector(draftStore, ({ text }) => placedImages(text, composerImages).map((place) => place.id).join('\n'))
  const rowAttachments = useMemo(() => {
    const placed = new Set(placedImageKey.split('\n'))
    return composerAttachments.filter((attachment) => !placed.has(attachment.id))
  }, [composerAttachments, placedImageKey])
  // An image that left from outside this text (its message was sent, or another pane removed it) takes its marker along.
  const textAttachmentsRef = useRef(composerAttachments)
  const outsideEditRef = useRef(false)
  useLayoutEffect(() => {
    const before = textAttachmentsRef.current
    textAttachmentsRef.current = composerAttachments
    if (before === composerAttachments) return
    // Whoever removed the image saves the draft; this pane's text may be older than theirs.
    outsideEditRef.current = true
    setDraft((text) => withoutImages(text, before, (id) => !composerAttachments.some((attachment) => attachment.id === id)))
    outsideEditRef.current = false
  }, [composerAttachments, setDraft])
  const setComposerAttachments = useCallback((update: (current: readonly LocalAttachment[]) => readonly LocalAttachment[]) => updateComposerAttachments(session.id, update), [session.id])
  const [dismissedAcpErrorKey, setDismissedAcpErrorKey] = useState('')
  const [editingMessageIndex, setEditingMessageIndex] = useState<number | null>(null)
  const [editingMessageText, setEditingMessageText] = useState('')
  // The text as it was when editing began: a skill it wrote inline is kept only while its token stays.
  const [editingOriginalText, setEditingOriginalText] = useState('')
  const [editingMessageAttachments, setEditingMessageAttachments] = useState<Attachment[]>([])
  // As the message had them, so undo can bring back an image whose chip was deleted.
  const [editingOriginalAttachments, setEditingOriginalAttachments] = useState<Attachment[]>([])
  const [editingMessageSource, setEditingMessageSource] = useState<{ kind: 'branch'; hadMarkdownStoreAttachments?: boolean; recovered?: { message: Message; owner: Session; witness: MessageBranchWitness } } | { kind: 'unsent'; message: Message; owner: Session }>({ kind: 'branch' })
  const unsentEditInFlightRef = useRef<number | null>(null)
  const messageBranchGenerationRef = useRef(0)
  const [branchingMessageIndex, setBranchingMessageIndex] = useState<number | null>(null)
  const [messageBranchError, setMessageBranchError] = useState('')
  const [rollbackConfirmation, setRollbackConfirmation] = useState<TurnRollback | null>(null)
  const [confirmDiscardWorktree, setConfirmDiscardWorktree] = useState(false)
  // Holds the chat the confirmation was opened for, so it never carries over to another chat.
  const [forceStopConfirmFor, setForceStopConfirmFor] = useState('')
  const [forceStopBusy, setForceStopBusy] = useState(false)
  const [renderedMessageCount, setRenderedMessageCount] = useState(() => restoredViewport?.renderedCount ?? INITIAL_RENDERED_MESSAGES)
  const [olderHistoryLoading, setOlderHistoryLoading] = useState(false)
  const [selectedRepositoryFile, setSelectedRepositoryFile] = useState<VcsChangedFile | null>(null)
  const [providerHandoffTargetId, setProviderHandoffTargetId] = useState('')
  const [providerHandoffModelId, setProviderHandoffModelId] = useState<string | null>(null)
  const goalMutationInFlightRef = useRef(false)
  const appModalOpen = useAppStore((s) =>
    providerHandoffTargetId !== '' ||
    s.isNewChatModalOpen ||
    s.isSettingsOpen ||
    s.memoryLibraryScope !== null ||
    s.isMemoryScanModalOpen ||
    s.isMarkdownStoreOpen
  )

  useEffect(() => setSteering(false), [session.id])

  const composerDraftRef = useRef({ text: draftStore.get().text, attachments: [] as Attachment[] })
  composerDraftRef.current = {
    text: draftStore.get().text,
    attachments: finishedAttachments(composerAttachments),
  }
  const draftPersistTimerRef = useRef<number | undefined>(undefined)
  // A chat can be deleted while its save still waits; its draft must stay deleted with it.
  const saveComposerDraft = useCallback(() => {
    if (!useAppStore.getState().sessions.some((candidate) => candidate.id === session.id)) return
    // A copy that finished after the last render is in the chip store but not in the ref yet.
    const attachments = paneAttachments()
    writeChatComposerDraft(session.id, { ...composerDraftRef.current, attachments: finishedAttachments(attachments),
      images: placedImages(composerDraftRef.current.text, attachments.filter(isImageAttachment)).map(({ id, start }) => ({ id, start })) })
  }, [session.id, paneAttachments])
  const scheduleComposerDraftSave = useCallback(() => {
    window.clearTimeout(draftPersistTimerRef.current)
    draftPersistTimerRef.current = window.setTimeout(saveComposerDraft, 250)
  }, [saveComposerDraft])
  useEffect(() => {
    // Only this pane's own typing saves text. Chips are shared with another pane showing the chat and save themselves.
    let text = draftStore.get().text
    const unsubscribe = draftStore.subscribe(() => {
      if (draftStore.get().text === text) return
      text = draftStore.get().text
      composerDraftRef.current = { ...composerDraftRef.current, text }
      if (!outsideEditRef.current) scheduleComposerDraftSave()
    })
    return () => {
      unsubscribe()
      window.clearTimeout(draftPersistTimerRef.current)
    }
  }, [draftStore, scheduleComposerDraftSave])
  useEffect(() => {
    window.addEventListener('pagehide', saveComposerDraft)
    return () => {
      window.removeEventListener('pagehide', saveComposerDraft)
      saveComposerDraft()
    }
  }, [saveComposerDraft])
  const slashGroupButtonRefs = useRef<Record<string, HTMLSpanElement | null>>({})
  const shownMessages = useRef<Message[]>([])
  const messages = useAppStore((s) => {
    const previous = shownMessages.current
    const next = s.messages[session.id] ?? []
    if (shallow(previous, next) || onlyHiddenTailGrew(previous, next, s.acpBindingBySessionId[session.id], s.historyStartIndexBySessionId[session.id] ?? 0)) return previous
    return shownMessages.current = next
  })
  const acp = useAppStore((s) => s.acpBindingBySessionId[session.id])
  const historyStartIndex = useAppStore((s) => s.historyStartIndexBySessionId[session.id] ?? 0)
  const searchNavigation = useAppStore((s) => s.chatSearchNavigation?.chatId === session.id ? s.chatSearchNavigation : null)
  const searchNavigationRef = useRef(searchNavigation)
  searchNavigationRef.current = searchNavigation
  const storedHistoryError = useAppStore((s) => s.chatHistoryErrorBySessionId[session.id] ?? '')
  const historyRefreshFailed = useAppStore((s) => s.chatHistoryErrorWasRefreshBySessionId?.[session.id] === true) && Boolean(storedHistoryError)
  const historyPageMissing = useAppStore((s) => s.messages[session.id] === undefined)
  const historyRead = useAppStore((s) => s.chatHistoryReadBySessionId?.[session.id])
  const historyReadPending = Boolean(historyRead && historyRead.birth === session.createdAt.getTime())
  const chatHistoryError = storedHistoryError || (historyPageMissing && (session.messageCount ?? 0) > 0 && !historyReadPending && searchNavigation?.phase !== 'loading'
    ? 'Saved chat history has not loaded. Retry to refresh it.' : '')
  const outgoingScopeKey = outgoingScope(session.id, session.createdAt)
  const currentOutgoingBirth = useAppStore((state) => sessionById(state.sessions, session.id)?.createdAt.getTime())
  const readScopedAttempts = useCallback(() => readOutgoingAttempts(currentOutgoingBirth === session.createdAt.getTime() ? outgoingScopeKey : ''),
    [outgoingScopeKey, currentOutgoingBirth, session.createdAt])
  const outgoingAttempts = useSyncExternalStore(subscribeOutgoingAttempts, readScopedAttempts, readScopedAttempts)
  // A missing page is not evidence of work. Retained input stays visible without a replacement skeleton.
  const hasRetainedInput = outgoingAttempts.length > 0 || Boolean(acp?.queuedPrompts?.length ||
    acp?.pendingDirectPrompts?.length || acp?.unsentDirectPrompts?.length)
  const historyLoading = historyReadPending && messages.length === 0 && !chatHistoryError &&
    (session.messageCount ?? 0) > 0 && !hasRetainedInput
  const historyIncomplete = historyLoading || (historyPageMissing && (session.messageCount ?? 0) > 0)
  // A native refresh finishes its read before answering; show it over loaded messages once it is not instant.
  const historyRefreshing = historyReadPending && Boolean(historyRead?.refreshNative) && !historyLoading &&
    messages.length > 0 && !chatHistoryError
  const [historyRefreshShown, setHistoryRefreshShown] = useState(false)
  useEffect(() => {
    setHistoryRefreshShown(false)
    if (!historyRefreshing) return
    const timer = window.setTimeout(() => setHistoryRefreshShown(true), 400)
    return () => window.clearTimeout(timer)
  }, [historyRefreshing])
  const unsentProjection = useMemo(() => projectUnsentPrompts(messages, historyStartIndex, acp?.unsentMessageIndices ?? [], acp?.recoverableUnsentMessageIndices ?? [], acp?.queuedPrompts ?? [], acp?.pendingDirectPrompts ?? []),
    [messages, historyStartIndex, acp?.unsentMessageIndices, acp?.recoverableUnsentMessageIndices, acp?.queuedPrompts, acp?.pendingDirectPrompts])
  const unsentByLoadedIndex = useMemo(() => new Map(unsentProjection.prompts.map((prompt) => [prompt.messageIndex - historyStartIndex, prompt])),
    [unsentProjection.prompts, historyStartIndex])
  // Direct inputs with no materialized native message keep receipt id/revision identity at the transcript tail.
  const outgoingReceipts = useMemo<UnsentPrompt[]>(() => [
    ...(acp?.unsentDirectPrompts ?? []).map((prompt, index) => ({
      recoveryPending: true, messageIndex: -1 - index, text: prompt.text, attachments: messageAttachments(prompt), retryable: true,
      receipt: prompt.id && prompt.revision ? { id: prompt.id, revision: prompt.revision } : undefined,
    })),
    ...(acp?.pendingDirectPrompts ?? []).filter((prompt) => Boolean(sanitizeNativeInputId(prompt.nativeInputId)) || !messages.some((message, index) =>
      message.role === 'user' && promptReferencesMessage(prompt, historyStartIndex + index, message))).map((prompt, index) => ({
      sending: true, recoveryPending: true, messageIndex: -1 - (acp?.unsentDirectPrompts?.length ?? 0) - index,
      text: prompt.text, attachments: messageAttachments(prompt), retryable: false,
      receipt: prompt.id && prompt.revision ? { id: prompt.id, revision: prompt.revision } : undefined,
    })),
  ], [acp?.unsentDirectPrompts, acp?.pendingDirectPrompts, messages, historyStartIndex])
  // New store-correlated actions bind only one valid native input ID with their exact request origin.
  // Legacy attempts retain their existing exact-byte association below; neither path invents delivery or Retry authority.
  // Once a strong input ID is bound, later records follow that ID rather than text, index or timestamp.
  const outgoingPresentation = useMemo(() => {
    const exact = (attempt: OutgoingAttempt, text: string, attachments: Attachment[]) => text === attempt.text && attachmentsEquivalent(attachments, attempt.attachments)
    const unique = (list: OutgoingAttempt[]) => list.length === 1 ? list[0] : undefined
    const byLoadedIndex = new Map<number, OutgoingAttempt>()
    const byReceiptId = new Map<string, OutgoingAttempt>()
    const represented = new Set<string>()
    const patches = new Map<string, Partial<OutgoingAttempt>>()
    const writeCompletedKeys = new Set<string>()
    const retainedUnknownKeys = new Set<string>()
    const receiptKey = (prompt: { id?: string; revision?: number }) => JSON.stringify([prompt.id, prompt.revision])
    const directReceiptByLoadedIndex = new Map<number, { prompt: AcpQueuedPrompt; sending: boolean }>()
    const receiptNativeIndexByKey = new Map<string, number>()
    const bindNative = (attempt: OutgoingAttempt, loadedIndex: number) => {
      const message = messages[loadedIndex]
      byLoadedIndex.set(loadedIndex, attempt)
      represented.add(attempt.key)
      const binding = { kind: 'native' as const, messageId: message.id, nativeIndex: historyStartIndex + loadedIndex }
      const inputId = attempt.actionCorrelationId ? sanitizeNativeInputId(message.nativeInputId) : undefined
      const direct = directReceiptByLoadedIndex.get(loadedIndex)
      if (direct) byReceiptId.set(direct.prompt.id!, attempt)
      if (!attempt.recordedManagedInput && !direct && inputId && message.originRequestId === attempt.actionCorrelationId && message.inputWriteCompleted === true) writeCompletedKeys.add(attempt.key)
      const current = attempt.binding
      if (!attempt.materialized || current?.kind !== 'native' || current.messageId !== message.id || current.nativeIndex !== binding.nativeIndex ||
          attempt.nativeInputId !== inputId || attempt.text !== message.content || !attachmentsEquivalent(message.attachments ?? [], attempt.attachments) ||
          (attempt.recordedManagedInput && !attempt.recordedManagedInput.associated))
        patches.set(attempt.key, { binding, materialized: true, nativeInputId: inputId, text: message.content, attachments: message.attachments ?? [],
          ...(attempt.recordedManagedInput ? { recordedManagedInput: { ...attempt.recordedManagedInput, associated: true } } : {}) })
    }
    const queued = acp?.queuedPrompts ?? []
    const receipts = [...(acp?.pendingDirectPrompts ?? []), ...(acp?.unsentDirectPrompts ?? []), ...queued]
    const bindReceipt = (attempt: OutgoingAttempt, prompt: AcpQueuedPrompt) => {
      represented.add(attempt.key)
      const inputId = attempt.actionCorrelationId ? sanitizeNativeInputId(prompt.nativeInputId) : undefined
      // A real future queue entry stays in the queue; only direct receipts take over the transcript row.
      if (queued.includes(prompt)) {
        if (inputId && attempt.nativeInputId !== inputId) patches.set(attempt.key, { nativeInputId: inputId })
        return
      }
      byReceiptId.set(prompt.id!, attempt)
      const attachments = messageAttachments(prompt)
      if (!attempt.materialized || attempt.binding?.kind !== 'receipt' || attempt.binding.id !== prompt.id || attempt.nativeInputId !== inputId || attempt.text !== prompt.text || !attachmentsEquivalent(attachments, attempt.attachments))
        patches.set(attempt.key, { binding: { kind: 'receipt', id: prompt.id! }, materialized: true, nativeInputId: inputId, text: prompt.text, attachments })
    }
    type InputRecord = { id: string; origin?: string; loadedIndex?: number; prompt?: AcpQueuedPrompt }
    const recordsByInput = new Map<string, InputRecord[]>()
    const inputsByOrigin = new Map<string, Set<string>>()
    const attemptsByOrigin = new Map<string, number>()
    const addInput = (record: InputRecord) => {
      const sameInput = recordsByInput.get(record.id)
      if (sameInput) sameInput.push(record)
      else recordsByInput.set(record.id, [record])
      if (record.origin) {
        const ids = inputsByOrigin.get(record.origin) ?? new Set<string>()
        ids.add(record.id)
        inputsByOrigin.set(record.origin, ids)
      }
    }
    messages.forEach((message, loadedIndex) => {
      const id = sanitizeNativeInputId(message.nativeInputId)
      if (id) addInput({ id, origin: sanitizeOriginRequestId(message.originRequestId), loadedIndex })
    })
    receipts.forEach((prompt) => {
      const id = sanitizeNativeInputId(prompt.nativeInputId)
      if (id) addInput({ id, origin: sanitizeOriginRequestId(prompt.originRequestId), prompt })
    })
    outgoingAttempts.forEach((attempt) => {
      if (attempt.actionCorrelationId && !attempt.retired) attemptsByOrigin.set(attempt.actionCorrelationId, (attemptsByOrigin.get(attempt.actionCorrelationId) ?? 0) + 1)
    })
    // Exact producer identity selects candidates; byte/resource equality is an additional conservation guard,
    // never an alias finder. A future queue entry or conflicting/duplicate carrier keeps its own representation.
    for (const records of recordsByInput.values()) {
      const native = records.filter((record) => record.loadedIndex !== undefined)
      const direct = records.filter((record) => record.prompt && !queued.includes(record.prompt))
      if (records.length !== 2 || native.length !== 1 || direct.length !== 1) continue
      const { loadedIndex } = native[0]
      const prompt = direct[0].prompt!
      const message = messages[loadedIndex!]
      if (message.role !== 'user' || !native[0].origin || native[0].origin !== direct[0].origin ||
          !prompt.id || !Number.isSafeInteger(prompt.revision) || prompt.revision! < 1 ||
          receipts.filter((other) => receiptKey(other) === receiptKey(prompt)).length !== 1 ||
          message.content !== prompt.text || !attachmentsEquivalent(message.attachments ?? [], messageAttachments(prompt))) continue
      directReceiptByLoadedIndex.set(loadedIndex!, { prompt, sending: (acp?.pendingDirectPrompts ?? []).includes(prompt) })
      receiptNativeIndexByKey.set(receiptKey(prompt), loadedIndex!)
    }
    // Legacy receipts have no per-input ID. Only the native producer's validated raw-row reference
    // may share their representation; text, time or an index alone cannot discover an alias.
    for (const prompt of acp?.unsentDirectPrompts ?? []) {
      const nativeIndex = prompt.existingUserMessageIndex
      if (sanitizeNativeInputId(prompt.nativeInputId) || !prompt.id || !Number.isSafeInteger(prompt.revision) || prompt.revision! < 1 ||
          !prompt.referencedMessageCreatedAt || !Number.isSafeInteger(nativeIndex) || nativeIndex! < historyStartIndex ||
          receipts.filter(other => other.existingUserMessageIndex === nativeIndex).length !== 1) continue
      const loadedIndex = nativeIndex! - historyStartIndex
      const message = messages[loadedIndex]
      if (!message || sanitizeNativeInputId(message.nativeInputId) || message.role !== 'user' || !message.acpPromptNotSent || message.acpPromptDiscarded ||
          message.createdAt.getTime() !== Date.parse(prompt.referencedMessageCreatedAt) ||
          message.content !== prompt.text || !attachmentsEquivalent(message.attachments ?? [], messageAttachments(prompt))) continue
      directReceiptByLoadedIndex.set(loadedIndex, { prompt, sending: false })
      receiptNativeIndexByKey.set(receiptKey(prompt), loadedIndex)
    }
    const correlatedInput = (attempt: OutgoingAttempt): InputRecord | undefined => {
      const origin = sanitizeOriginRequestId(attempt.actionCorrelationId)
      if (!origin || attemptsByOrigin.get(origin) !== 1) return
      const ids = inputsByOrigin.get(origin)
      // First alias considers only actual producer IDs not already observed at capture. Correlation is not
      // idempotency: a reused origin on an old record cannot settle this action or veto its one fresh input.
      const eligibleIds = [...(ids ?? [])].filter((id) => !attempt.nativeInputIdsAtCapture?.has(id))
      const id = attempt.nativeInputId ?? (eligibleIds.length === 1 ? eligibleIds[0] : undefined)
      if (!id) return
      const sameInput = recordsByInput.get(id) ?? []
      if (sameInput.some((record) => record.origin !== origin)) return
      const native = sameInput.filter((record) => record.loadedIndex !== undefined)
      const queuedRecords = sameInput.filter((record) => record.prompt !== undefined)
      if (native.length > 1 || queuedRecords.length > 1) return
      if (native.length === 1) return messages[native[0].loadedIndex!].role === 'user' ? native[0] : undefined
      const record = queuedRecords[0]
      if (record?.prompt?.id && record.prompt.revision && !attempt.receiptIds.has(record.prompt.id)) return record
    }
    const unbound: OutgoingAttempt[] = []
    for (const attempt of outgoingAttempts) {
      if (attempt.actionCorrelationId !== undefined) {
        if (attempt.retired) continue
        const recorded = attempt.recordedManagedInput
        const managedRows = recorded?.managedOriginRunId
          ? messages.flatMap((message, index) => message.managedOriginRunId === recorded.managedOriginRunId ? [index] : []) : []
        const managedOwners = recorded?.managedOriginRunId ? outgoingAttempts.filter((candidate) => !candidate.retired &&
          candidate.recordedManagedInput?.managedOriginRunId === recorded.managedOriginRunId).length : 0
        const recordedIndex = recorded && managedRows.length === 1 && managedOwners === 1 && messages[managedRows[0]].role === 'user' &&
          (recorded.associated || messages[managedRows[0]] === recorded.message) ? managedRows[0] : -1
        // First association was the actual validated receipt object. The locked, scoped managed origin then
        // follows only one user record; conflicts never fall back to content, index, time or another input ID.
        const record = recorded ? undefined : correlatedInput(attempt)
        if (recordedIndex >= 0) bindNative(attempt, recordedIndex)
        else if (record?.loadedIndex !== undefined) bindNative(attempt, record.loadedIndex)
        else if (record?.prompt) bindReceipt(attempt, record.prompt)
        else if (attempt.materialized) {
          const lastIndex = attempt.binding?.kind === 'native' ? attempt.binding.nativeIndex : undefined
          const outsideLoadedWindow = lastIndex !== undefined && messages.length > 0 &&
            (lastIndex < historyStartIndex || lastIndex >= historyStartIndex + messages.length) &&
            Number.isSafeInteger(session.messageCount) && session.messageCount! > lastIndex &&
            !(attempt.nativeInputId && recordsByInput.has(attempt.nativeInputId)) &&
            !inputsByOrigin.has(attempt.actionCorrelationId) && managedRows.length === 0
          if (outsideLoadedWindow) represented.add(attempt.key)
          else retainedUnknownKeys.add(attempt.key) // Lost/conflicting identity is not proof of removal or delivery.
        }
        // Correlated actions never enter the legacy text/index/time association path below.
        continue
      }
      const binding = attempt.binding
      if (binding?.kind === 'native') {
        const loadedIndex = binding.nativeIndex - historyStartIndex
        const message = messages[loadedIndex]
        // The store's ACK placeholder (`sent-user-*`) may be replaced by the native row at the same index with the same bytes.
        if (message?.role === 'user' && (message.id === binding.messageId || (binding.messageId.startsWith('sent-user-') && exact(attempt, message.content, message.attachments ?? [])))) bindNative(attempt, loadedIndex)
        else if (loadedIndex >= 0 && loadedIndex < messages.length) patches.set(attempt.key, { binding: undefined, retired: true })
        else represented.add(attempt.key) // Bound row is outside the loaded history window.
        continue
      }
      if (binding?.kind === 'receipt') {
        const prompt = receipts.find((candidate) => candidate.id === binding.id)
        if (prompt) { bindReceipt(attempt, prompt); continue }
        patches.set(attempt.key, { binding: undefined })
      }
      if (!attempt.retired) unbound.push(attempt)
    }
    const boundIndices = new Set(byLoadedIndex.keys())
    const candidates = new Map<number, OutgoingAttempt[]>()
    for (const attempt of unbound) {
      const loadedIndex = attempt.nativeIndex - historyStartIndex
      const message = messages[loadedIndex]
      if (!boundIndices.has(loadedIndex) && message?.role === 'user' && exact(attempt, message.content, message.attachments ?? [])) candidates.set(loadedIndex, [...(candidates.get(loadedIndex) ?? []), attempt])
    }
    for (const [loadedIndex, list] of candidates) {
      const attempt = unique(list)
      if (attempt) bindNative(attempt, loadedIndex)
    }
    const boundReceipts = new Set(byReceiptId.keys())
    const isNewExact = (attempt: OutgoingAttempt, prompt: AcpQueuedPrompt) => Boolean(prompt.id) && !boundReceipts.has(prompt.id!) && !attempt.receiptIds.has(prompt.id!) && exact(attempt, prompt.text, messageAttachments(prompt))
    for (const prompt of receipts) {
      if (!prompt.id) continue
      const attempt = unique(unbound.filter((candidate) => !represented.has(candidate.key) && isNewExact(candidate, prompt)))
      if (!attempt || receipts.some((other) => other !== prompt && isNewExact(attempt, other))) continue
      bindReceipt(attempt, prompt)
    }
    return { byLoadedIndex, byReceiptId, directReceiptByLoadedIndex, receiptNativeIndexByKey, writeCompletedKeys, retainedUnknownKeys, patches,
      tail: outgoingAttempts.filter((attempt) => !represented.has(attempt.key) && (!attempt.materialized || retainedUnknownKeys.has(attempt.key)) && !attempt.retired) }
  }, [outgoingAttempts, messages, historyStartIndex, session.messageCount, acp?.pendingDirectPrompts, acp?.unsentDirectPrompts, acp?.queuedPrompts])
  useEffect(() => {
    if (outgoingPresentation.patches.size) updateOutgoingAttempts(outgoingScopeKey, outgoingPresentation.patches)
  }, [outgoingPresentation, outgoingScopeKey])
  const navigableUserMessageIndices = useMemo(() => {
    if (unsentProjection.hiddenIndices.size === 0) return session.userMessageIndices
    const indices = session.userMessageIndices ?? messages.flatMap((message, index) => message.role === 'user' ? [historyStartIndex + index] : [])
    return indices.filter((index) => {
      const loadedIndex = index - historyStartIndex
      return loadedIndex < 0 || loadedIndex >= messages.length || !unsentProjection.hiddenIndices.has(loadedIndex)
    })
  }, [messages, historyStartIndex, session.userMessageIndices, unsentProjection])
  // Mirrors MessageNavigationRail's own presence rule so the gutter exists exactly when the rail does.
  const messageNavigationVisible = Boolean(session.messagesDigest) &&
    (navigableUserMessageIndices ?? messages.filter((message) => message.role === 'user')).length > 1
  // Queue-held and discarded inputs do not turn an otherwise empty chat into history; outgoing rows do.
  const composerCentred = showComposer && historyStartIndex === 0 && messages.length === unsentProjection.hiddenIndices.size &&
    outgoingReceipts.length === 0 && outgoingPresentation.tail.length === 0 && !chatHistoryError && !historyIncomplete
  const composerFormRef = useRef<HTMLFormElement>(null)
  const composerCentredRef = useRef(composerCentred)
  const composerTopRef = useRef(0)
  const composerSessionRef = useRef(session.id)
  // FLIP: when the first message moves the composer from centred to the bottom, animate the delta from its centred top.
  // Layout is only read while centred (an empty chat), never on commits of a streaming transcript.
  useLayoutEffect(() => {
    const form = composerFormRef.current
    const wasCentred = composerCentredRef.current && composerSessionRef.current === session.id
    composerCentredRef.current = composerCentred
    composerSessionRef.current = session.id
    if (!form || !showComposer) return
    if (composerCentred) { composerTopRef.current = form.getBoundingClientRect().top; return }
    if (!wasCentred) return
    const delta = composerTopRef.current - form.getBoundingClientRect().top
    if (Math.abs(delta) < 1 || (typeof window.matchMedia === 'function' && window.matchMedia('(prefers-reduced-motion: reduce)').matches)) return
    form.style.transition = 'none'
    form.style.transform = `translateY(${delta}px)`
    void form.offsetHeight
    form.style.transition = 'transform var(--dur-base) var(--ease-out-soft)'
    form.style.transform = ''
    form.addEventListener('transitionend', () => { form.style.transition = '' }, { once: true })
  })
  const loadSessionMessages = useAppStore((s) => s.loadSessionMessages)
  const loadOlderSessionMessages = useAppStore((s) => s.loadOlderSessionMessages)
  const retryChatHistory = useCallback(async (chatId: string) => {
    setChatHistoryRetryingIds((ids) => new Set(ids).add(chatId))
    try {
      await loadSessionMessages(chatId, true)
    } finally {
      setChatHistoryRetryingIds((ids) => {
        const next = new Set(ids)
        next.delete(chatId)
        return next
      })
    }
  }, [loadSessionMessages])
  const folderDirectory = useAppStore((s) =>
    session.folderId ? s.folders.find((folder) => folder.id === session.folderId)?.directory ?? '' : ''
  )
  const workspaceDirectory = session.workspaceDirectory?.trim() || folderDirectory.trim()
  const folderIcon = useAppStore((s) => session.folderId ? s.folders.find((folder) => folder.id === session.folderId)?.customIcon : undefined)
  const workingDisplayMode = useAppStore((s) => s.workingDisplayMode)
  const cli = useAppStore((s) => s.cliBindingBySessionId[session.id])
  const providers = useAppStore((s) => s.providers)
  const providerAvailability = useAppStore((s) => s.providerAvailability)
  // The composer offers only providers enabled on this chat's computer; it keeps showing the chat's own provider.
  const composerProviders = useMemo(() => providers.filter((provider) => !providerDisabledOn(providerAvailability, provider.id, session.executionHostId || 'local')), [providers, providerAvailability, session.executionHostId])
  const cliVersionManager = useAppStore((s) => s.cliVersionManager)
  const stageChatAttachments = useAppStore((s) => s.stageChatAttachments)
  const sendAcpPrompt = useAppStore((s) => s.sendAcpPrompt)
  // Generated actions take already-formed input; user-authored sends explicitly supply their frozen references.
  const sendSubmittedPrompt = useCallback(async (chatId: string, submittedText: string, attachments?: Attachment[], steerNow?: boolean, submissionToken?: string) => {
    // Display only: an idle direct send occupies its transcript slot before ACK and keeps it after settling. It never enters
    // messages[] or ACP state; ACK records admission only, and a failed request stays visible as unconfirmed.
    const state = useAppStore.getState()
    const binding = state.acpBindingBySessionId[chatId]
    const owner = state.sessions.find((candidate) => candidate.id === chatId)
    const scope = owner ? outgoingScope(chatId, owner.createdAt) : ''
    // The same resolution the store's send makes: skills named in the authored text, never in the quoted context after it.
    const skillFiles = () => {
      const current = useAppStore.getState()
      return promptSkillEntries(submittedText, current.markdownStoreEntries, current.markdownStoreAttachedBySessionId[chatId]).map((entry) => entry.filePath)
    }
    const skillFilesAtCapture = skillFiles()
    const attempt: OutgoingAttempt | null = binding?.processing || !owner ? null : {
      key: nextOutgoingKey(), text: submittedText.trim(),
      nativeIndex: Math.max((state.historyStartIndexBySessionId[chatId] ?? 0) + (state.messages[chatId]?.length ?? 0),
        state.sessions.find((candidate) => candidate.id === chatId)?.messageCount ?? 0),
      attachments: messageAttachments({ markdownStoreFiles: skillFilesAtCapture, attachments: attachments ?? [] }),
      receiptIds: new Set([...(binding?.pendingDirectPrompts ?? []), ...(binding?.unsentDirectPrompts ?? []), ...(binding?.queuedPrompts ?? [])].flatMap((prompt) => prompt.id ? [prompt.id] : [])),
      nativeInputIdsAtCapture: new Set([
        ...(state.messages[chatId] ?? []), ...(binding?.pendingDirectPrompts ?? []), ...(binding?.unsentDirectPrompts ?? []), ...(binding?.queuedPrompts ?? []),
      ].flatMap((record) => { const id = sanitizeNativeInputId(record.nativeInputId); return id ? [id] : [] })),
      createdAt: new Date(), phase: 'pending',
    }
    if (attempt) addOutgoingAttempt(scope, attempt)
    let startedRequestId: string | undefined
    const onStarted: AcpPromptPresentationObserver = (identity) => {
      if (!attempt || startedRequestId !== undefined || identity.sessionId !== chatId ||
          identity.createdAtMs !== owner?.createdAt.getTime() || !identity.requestId || identity.requestId.length > 128) return
      startedRequestId = identity.requestId
      // Existing presentation record only; the store calls this before IPC, never from its ACK callback.
      // The send loads a skill library that was still empty first, so the row takes the skills it resolved with it.
      const sentSkillFiles = skillFiles()
      updateOutgoingAttempts(scope, new Map([[attempt.key, { actionCorrelationId: identity.requestId,
        ...(sentSkillFiles.join('\n') === skillFilesAtCapture.join('\n') ? {} : { attachments: messageAttachments({ markdownStoreFiles: sentSkillFiles, attachments: attachments ?? [] }) }) }]]))
    }
    let recordedInputObserved = false
    onStarted.onInputRecorded = (identity) => {
      const current = useAppStore.getState()
      const retained = attempt && readOutgoingAttempts(scope).find((candidate) => candidate.key === attempt.key)
      const managedOriginRunId = sanitizeManagedOriginRunId(identity.message.managedOriginRunId)
      if (!managedOriginRunId || !attempt || recordedInputObserved || retained?.retired || startedRequestId !== identity.requestId || identity.sessionId !== chatId ||
          identity.createdAtMs !== owner?.createdAt.getTime() || current.sessions.find((chat) => chat.id === chatId)?.createdAt.getTime() !== identity.createdAtMs ||
          identity.message.role !== 'user' || !current.messages[chatId]?.includes(identity.message)) return
      recordedInputObserved = true
      updateOutgoingAttempts(scope, new Map([[attempt.key, { recordedManagedInput: {
        // The guarded observer has already associated this exact projected object with this request.
        // Lock that observation now so canonical replacement need not wait for a React commit.
        message: identity.message, managedOriginRunId, associated: true,
      } }]]))
    }
    onStarted.submissionToken = submissionToken
    // Native had already admitted this submission under an earlier attempt: that attempt's row is this message,
    // so every earlier unconfirmed row of the submission retires and this attempt takes the admitted correlation.
    onStarted.onDuplicateOf = (originRequestId, earlierRequestIds) => {
      if (!attempt) return
      const sameSubmission = new Set([originRequestId, ...earlierRequestIds])
      const earlier = readOutgoingAttempts(scope).filter((candidate) => candidate.key !== attempt.key &&
        candidate.actionCorrelationId !== undefined && sameSubmission.has(candidate.actionCorrelationId))
      updateOutgoingAttempts(scope, new Map<string, Partial<OutgoingAttempt>>([
        ...earlier.map((candidate) => [candidate.key, { retired: true }] as [string, Partial<OutgoingAttempt>]),
        [attempt.key, { actionCorrelationId: originRequestId }],
      ]))
    }
    let accepted = false
    try {
      accepted = await sendAcpPrompt(chatId, submittedText, attachments, steerNow, onStarted)
    } finally {
      // Scoped outside ChatView: the outcome lands even if this view remounted or switched chats meanwhile.
      if (attempt) updateOutgoingAttempts(scope, new Map([[attempt.key, { phase: accepted ? 'accepted' : 'rejected' }]]))
    }
    return accepted
  }, [sendAcpPrompt])
  const startAutomationChat = useCallback(async () => {
    const text = session.automationPendingPrompt?.trim()
    if (!text) return
    setAutomationStartError('')
    setAutomationStartingChatId(session.id)
    const scope = outgoingScope(session.id, session.createdAt)
    const key = automationPromptRowKey(session.id)
    // The attempt reuses the held row's key, so the prompt stays in place as the ordinary sending row during the launch wait.
    const requestId = createRequestId('approveAutomationChat')
    addOutgoingAttempt(scope, { key, actionCorrelationId: requestId, text, nativeIndex: 0, attachments: [], receiptIds: new Set(), nativeInputIdsAtCapture: new Set(), createdAt: new Date(), phase: 'pending' })
    const response = await sendToCEF({ action: 'approveAutomationChat', requestId, payload: { chatId: session.id } })
    updateOutgoingAttempts(scope, new Map([[key, response.ok ? { phase: 'accepted' as const } : { retired: true }]]))
    if (response.ok) return
    setAutomationStartingChatId('')
    const error = response.error || 'Could not start this chat.'
    if (useAppStore.getState().sessions.find((chat) => chat.id === session.id)?.automationPendingPrompt) { setAutomationStartError(error); return }
    // No longer held, so the question that would show this has closed.
    reportAppFailure('Could not start this chat.', failureDetail(response.error, 'Check the chat before starting the work again.'))
  }, [session.automationPendingPrompt, session.createdAt, session.id])
  const sendCapturedComposerPrompt = useCallback(async (submission: ComposerReferenceSubmission, text: string, attachments?: Attachment[], steerNow?: boolean, submissionToken?: string) => {
    if (!composerReferenceSubmissionIsCurrent(submission)) return false
    const context = formatContextReferences(submission.references)
    const submittedText = context ? `${text}\n\n${context}` : text
    const accepted = await sendSubmittedPrompt(submission.chatId, submittedText, attachments, steerNow, submissionToken)
    if (accepted) {
      acknowledgeComposerReferences(submission)
      // A newer admitted send resolves earlier not-sent guidance, but only for the chat this view still shows.
      if (mountedRef.current && currentSessionIdRef.current === submission.chatId && composerReferenceSubmissionIsCurrent(submission)) {
        setSlashNotice((notice) => notice && UNSENT_PROMPT_NOTICE.test(notice.message) ? null : notice)
      }
    }
    return accepted
  }, [sendSubmittedPrompt])
  const sendComposerPrompt = useCallback(async (chatId: string, text: string, attachments?: Attachment[], steerNow?: boolean, submissionToken?: string) => {
    const submission = captureComposerReferenceSubmission(chatId)
    return submission ? sendCapturedComposerPrompt(submission, text, attachments, steerNow, submissionToken) : false
  }, [sendCapturedComposerPrompt])
  const getVcsCommitStatus = useAppStore((s) => s.getVcsCommitStatus)
  const getVcsFileDiff = useAppStore((s) => s.getVcsFileDiff)
  const repositoryChanges = useAppStore((s) => s.repositoryReviewBySessionId[session.id] ?? null)
  // Branch read once when the chat (or its workspace) is opened; see the composer branch effect below.
  const [composerVcsBranch, setComposerVcsBranch] = useState<{
    scope: string
    status: Pick<VcsCommitStatus, 'available' | 'activeVcsType' | 'branchOrRevision' | 'conflict'> | null
  }>({ scope: '', status: null })
  const composerBranchScope = `${session.id}\n${workspaceDirectory}\n${session.executionHostId ?? ''}`
  // The composer's own read (refreshed after a branch switch) wins over the last completed-turn snapshot.
  const composerRepository = composerVcsBranch.scope === composerBranchScope && composerVcsBranch.status
    ? composerVcsBranch.status
    : repositoryChanges?.workspaceDirectory === workspaceDirectory ? repositoryChanges : null
  const vcsFollowKey = useVcsFollowKey()
  const composerBranch = composerRepository
    ? composerRepository.available ? composerRepository.branchOrRevision : ''
    : session.workspaceBranchName ?? ''
  const composerVcsType = composerRepository?.activeVcsType ?? 'git'
  // Before the first send, a chat's chosen Git base (not the checked-out branch) is what its worktree starts from.
  const composerChosenBase = composerVcsType === 'git' && session.workspaceIsolationKind === 'pendingGitWorktree'
    && session.gitBaseBranch && session.gitBaseBranch !== composerBranch ? session.gitBaseBranch : ''
  const branchSwitching = useAppStore((s) => s.branchSwitching === true)
  const branchSwitchSystems = useAppStore((s) => s.branchSwitchSystems)
  // Why this chat's branch tab is greyed, or '' when it can switch. Native validation remains authoritative; the system's
  // own declaration (sent per system) and the chat's host and isolation decide what the tab offers. SVN selection runs on
  // the workspace's own computer (locally or through the SSH runner); Git switching is local only.
  const composerBranchSwitchReason = !branchSwitching ? 'This version of UAM cannot switch branches.'
    : branchSwitchSystems && !branchSwitchSystems.includes(composerVcsType) ? `${composerVcsType === 'svn' ? 'SVN' : 'Git'} cannot switch branches here.`
    : (session.executionHostId || 'local') !== 'local' && composerVcsType !== 'svn' ? (__UAM_FEATURE_SSH__ ? 'Branch switching is available only for chats on this computer, not on an SSH host.' : 'Branch switching is available only for chats on this computer.')
    : session.importedReadOnly ? 'Imported chats are read-only, so their branch cannot be switched.'
    : session.temporaryParentChatId ? 'Side chats keep the branch of the chat they belong to.'
    : composerVcsType === 'git' ? session.workspaceIsolationKind === 'gitWorktree' ? ''
      : session.workspaceIsolationKind === 'pendingGitWorktree' ? 'Branch switching is available once the first message creates this chat\'s worktree.'
      : 'Branch switching needs this chat\'s own worktree; create one from the workspace menu.'
    : !session.workspaceIsolationKind && !session.workspaceWorktreeDirectory ? '' : 'SVN folder switching needs the working copy itself, not an isolated copy.'
  const canSwitchComposerBranch = !composerBranchSwitchReason
  const setCommitPanelOpen = useAppStore((s) => s.setCommitPanelOpen)
  const removeQueuedAcpPrompt = useAppStore((s) => s.removeQueuedAcpPrompt)
  const retryUnsentAcpPrompt = useAppStore((s) => s.retryUnsentAcpPrompt)
  const discardUnsentMessage = useAppStore((s) => s.discardUnsentMessage)
  const editUnsentMessage = useAppStore((s) => s.editUnsentMessage)
  const resumeQueuedAcpPrompts = useAppStore((s) => s.resumeQueuedAcpPrompts)
  const steerQueuedAcpPrompt = useAppStore((s) => s.steerQueuedAcpPrompt)
  const editQueuedAcpPrompt = useAppStore((s) => s.editQueuedAcpPrompt)
  const reorderQueuedAcpPrompts = useAppStore((s) => s.reorderQueuedAcpPrompts)
  const branchFromMessage = useAppStore((s) => s.branchFromMessage)
  const setActiveSession = useAppStore((s) => s.setActiveSession)
  const branchRootChatId = session.branchRootChatId || session.parentChatId || session.id
  const branchSessions = useListedSessions((sessions) => sessions
    .filter((candidate) => (candidate.branchRootChatId || candidate.parentChatId || candidate.id) === branchRootChatId)
    .sort((a, b) => a.createdAt.getTime() - b.createdAt.getTime()), [branchRootChatId])
  const retryFailedMessage = useAppStore((s) => s.retryFailedMessage)
  const setMemorySettings = useAppStore((s) => s.setMemorySettings)
  const cancelAcpTurn = useAppStore((s) => s.cancelAcpTurn)
  const stopAcpSession = useAppStore((s) => s.stopAcpSession)
  const treatRemoteStopAsStopped = useAppStore((s) => s.treatRemoteStopAsStopped)
  const resolveAcpPermission = useAppStore((s) => s.resolveAcpPermission)
  const resolveAcpUserInput = useAppStore((s) => s.resolveAcpUserInput)
  const setSessionProvider = useAppStore((s) => s.setSessionProvider)
  const setSessionModel = useAppStore((s) => s.setSessionModel)
	const setSessionReviewerModel = useAppStore((s) => s.setSessionReviewerModel)
	const discoverProviderModels = useAppStore((s) => s.discoverProviderModels)
  const refreshDisplayedModels = useCallback(() => discoverProviderModels(session.id),
    [discoverProviderModels, session.id, session.createdAt.getTime()])
  const setSessionCodexOptions = useAppStore((s) => s.setSessionCodexOptions)
  const setAcpConfigOption = useAppStore((s) => s.setAcpConfigOption)
  const setSessionApprovalMode = useAppStore((s) => s.setSessionApprovalMode)
  const setSessionUamAgent = useAppStore((s) => s.setSessionUamAgent)
  const refreshUamAgents = useAppStore((s) => s.refreshUamAgents)
  const catalogUamAgents = useAppStore(useShallow((s) => s.uamAgentsBySessionId[session.id] ?? []))
  const favoriteUamAgentIds = useAppStore(useShallow((s) => s.favoriteUamAgentIds))
  const uamAgentCycleShortcut = useAppStore((s) => s.uamAgentCycleShortcut)
  const setSessionCommandSafetyTier = useAppStore((s) => s.setSessionCommandSafetyTier)
  const setSessionComputerUseEnabled = useAppStore((s) => s.setSessionComputerUseEnabled)
  const setSessionComputerUseControl = useAppStore((s) => s.setSessionComputerUseControl)
  const computerUseMode = COMPUTER_USE_ENABLED && Boolean(session.computerUseEnabled)
  const computerUseControlledByUam = COMPUTER_USE_ENABLED && (session.computerUseEffectiveBackend ?? 'uam') === 'uam'
  const computerUsePaused = computerUseMode && computerUseControlledByUam && session.computerUse?.state === 'paused'
  const computerUseHistory = (COMPUTER_USE_ENABLED && session.computerUse?.history) || EMPTY_COMPUTER_USE_HISTORY
  const [computerUseHistoryOpen, setComputerUseHistoryOpen] = useState(false)
  const remoteComputerUseDisabled = SSH_ENABLED && (session.executionHostId ?? 'local') !== 'local'
  const recoveryHost = useAppStore((s) => s.executionHosts.find((host) => host.id === session.executionHostId))
  const workspaceFolders = useAppStore((s) => s.folders)
  const workspaceName = useMemo(() => composerWorkspaceName(session, workspaceFolders, workspaceDirectory), [session, workspaceFolders, workspaceDirectory])
  const remoteContextKey = JSON.stringify([session.id, session.createdAt.getTime(), session.executionHostId, workspaceDirectory, recoveryHost?.sshAlias, recoveryHost?.platform, recoveryHost?.runnerDirectory, recoveryHost?.runnerVersion, recoveryHost?.runnerProtocolVersion])
  useEffect(() => { setRemoteMoveFolderId(''); setRemoteBrowseKey('') }, [remoteContextKey])
  const setSessionMemoryLevel = useAppStore((s) => s.setSessionMemoryLevel)
  const setSessionSmallModelMode = useAppStore((s) => s.setSessionSmallModelMode)
  const configuredApprovalMode = useAppStore((s) => sessionById(s.sessions, session.id)?.approvalMode)
  const configuredUamAgentId = useAppStore((s) => sessionById(s.sessions, session.id)?.uamAgentId)

  useEffect(() => {
    void refreshUamAgents(session.id)
  }, [refreshUamAgents, session.id, workspaceDirectory])

  const openSessionWorkspace = useAppStore((s) => s.openSessionWorkspace)
  const openSessionWorkspaceEditor = useAppStore((s) => s.openSessionWorkspaceEditor)
  const openSessionTerminal = useAppStore((s) => s.openSessionTerminal)
  const openSubAgentSession = useAppStore((s) => s.openSubAgentSession)
  const createChatWorktree = useAppStore((s) => s.createChatWorktree)
  const discardChatWorktreeChanges = useAppStore((s) => s.discardChatWorktreeChanges)
  const savedWorktree = useAppStore((s) => s.worktreeCleanup.saved.find((copy) => copy.chatIds.includes(session.id)))
  const [restoringWorktree, setRestoringWorktree] = useState(false)
  const restoreWorktree = async () => {
    setRestoringWorktree(true)
    const refused = await useAppStore.getState().restoreChatWorktree(session.id).catch(() => 'Try again.')
    setRestoringWorktree(false)
    if (refused) reportAppFailure('The worktree was not restored.', refused)
    else reportAppNotice('Worktree restored.', 'success')
  }
  const portChatWorktreeChanges = useAppStore((s) => s.portChatWorktreeChanges)
  const previewChatTurnRollback = useAppStore((s) => s.previewChatTurnRollback)
  const rollbackChatTurn = useAppStore((s) => s.rollbackChatTurn)
  const openMarkdownStore = useAppStore((s) => s.openMarkdownStore)
  const markdownStoreEntries = useAppStore(useShallow((s) => s.markdownStoreEntries))
  const defaultMemoryLevel = useAppStore((s) => s.memoryLevelDefault)
  const refreshMarkdownStore = useAppStore((s) => s.refreshMarkdownStore)
  const attachMarkdownStoreEntry = useAppStore((s) => s.attachMarkdownStoreEntry)
  const markdownStoreAttachments = useAppStore(useShallow((s) => s.markdownStoreAttachedBySessionId[session.id] ?? []))
  const detachMarkdownStoreEntry = useAppStore((s) => s.detachMarkdownStoreEntry)
  // Skills draw as pills, and resolve at send, by matching their `/command` against the library. Load it once as soon as
  // a sent message carries a skill or the draft or an edit holds a `/` (a restored or pasted draft never opens the `/` list).
  const transcriptHasSkills = useMemo(() => messages.some((message) => message.attachments?.some((attachment) => attachment.type === 'markdown-store')), [messages])
  const needsSkillLibrary = transcriptHasSkills || draftHasSlash || editingMessageText.includes('/')
  const requestedSkillLibraryRef = useRef(false)
  useEffect(() => {
    if (!needsSkillLibrary || requestedSkillLibraryRef.current || useAppStore.getState().markdownStoreEntries.length > 0) return
    requestedSkillLibraryRef.current = true
    void refreshMarkdownStore()
  }, [needsSkillLibrary, refreshMarkdownStore])
  // The Skills window hands a skill over here; it joins the end of the draft as its inline token.
  // One the library list does not hold yet stays a chip until it does, so it is never silently dropped.
  useEffect(() => {
    const known = markdownStoreAttachments.filter((entry) => markdownStoreEntries.some((candidate) => sameSkillPath(candidate.filePath, entry.filePath)))
    if (known.length === 0) return
    const { text } = draftStore.get()
    const tokens = known.filter((entry) => findSkillTokens(text, [entry]).length === 0).map((entry) => `/${skillCommandName(entry)}`)
    if (tokens.length > 0) {
      const next = `${text}${text && !/\s$/.test(text) ? ' ' : ''}${tokens.join(' ')} `
      draftStore.setText(next, { start: next.length, end: next.length })
    }
    for (const entry of known) detachMarkdownStoreEntry(session.id, entry.filePath)
  }, [markdownStoreAttachments, markdownStoreEntries, draftStore, detachMarkdownStoreEntry, session.id])
  const goals = useAppStore((s) => s.goalsByChatId[session.id] ?? EMPTY_GOALS)
  const activeGoalId = useAppStore((s) => s.activeGoalIdByChatId[session.id] ?? null)
  const setGoalStore = useAppStore((s) => s.setGoal)
  const featurePreference = useAppStore((s) => s.providerChatDefaults[session.providerId || acp?.providerId || DEFAULT_PROVIDER_ID]?.featurePreference === 'provider' ? 'provider' : 'uam')
  const defaultReviewerModelId = useAppStore((s) => s.providerChatDefaults[session.providerId || acp?.providerId || DEFAULT_PROVIDER_ID]?.reviewerModelId ?? '')
  const updateGoalStatus = useAppStore((s) => s.updateGoalStatus)
  const updateGoalObjective = useAppStore((s) => s.updateGoalObjective)
  const removeGoal = useAppStore((s) => s.removeGoal)
  const resumeGoal = useAppStore((s) => s.resumeGoal)
  const goalTokenBudget = useAppStore((s) => s.goalTokenBudget)
  const scrollRef = useRef<HTMLDivElement>(null)
  const bottomRef = useRef<HTMLDivElement>(null)
  const transcriptContentRef = useRef<HTMLDivElement>(null)
  // Composer floats over the transcript; its measured height pads the transcript end.
  const composerDockRef = useRef<HTMLDivElement>(null)
  const isNearBottomRef = useRef(true)
  // Where the transcript was last put or seen; only a move above it means the reader scrolled up.
  const lastScrollTopRef = useRef(0)
  const scrollFrameRef = useRef<number | null>(null)
  const showScrollToBottomRef = useRef(false)
  const [showScrollToBottom, setShowScrollToBottom] = useState(false)
  const fileInputRef = useRef<HTMLInputElement>(null)
  const attachmentDialogOpenRef = useRef(false)
  const composerInputRef = useRef<HTMLDivElement>(null)
  const modelMenuRef = useRef<HTMLDivElement>(null)
  const workspaceMenuRef = useRef<HTMLDivElement>(null)
  const dictationActiveRef = useRef(false)
  const dictationIdRef = useRef('')
  const dictationBaseDraftRef = useRef('')
  const removedBeforeSendRef = useRef<string[]>([])
  const dictationFinalTextRef = useRef('')
  const dictationInterimTextRef = useRef('')
  const dictationHadErrorRef = useRef(false)
  // Carries the Send action chosen while dictating, so it applies once dictation finishes.
  const dictationSubmitAfterStopRef = useRef<false | { steerOverride?: boolean }>(false)
  const submitDictatedPromptRef = useRef<(prompt: string, steerOverride?: boolean) => void>(() => {})
  const submitInFlightRef = useRef(false)
  // The composer submission a retry belongs to; see handleSubmit. Any draft or attachment edit retires it.
  const composerSubmissionRef = useRef<{ chatId: string; token: string } | null>(null)
  const composerAttachmentKey = composerAttachments.map((attachment) => attachment.id).join('\n')
  useEffect(() => { composerSubmissionRef.current = null }, [composerAttachmentKey, session.id])
  useEffect(() => {
    let text = draftStore.get().text
    return draftStore.subscribe(() => {
      if (draftStore.get().text === text) return
      text = draftStore.get().text
      composerSubmissionRef.current = null
    })
  }, [draftStore])
  const previousComposerIdentityRef = useRef({ id: session.id, birth: sessionBirth })
  const abandonedBirthSubmission = previousComposerIdentityRef.current.id === session.id &&
    previousComposerIdentityRef.current.birth !== sessionBirth && submitInFlightRef.current
  const compactRequestIdRef = useRef<string | null>(null)
  const currentSessionIdRef = useRef(session.id)
  const mountedRef = useRef(true)
  const composerFocusOwner = JSON.stringify([session.id, session.createdAt.getTime(), navigationKey])
  const previousComposerVisibility = useRef({ owner: composerFocusOwner, visible: showComposer })
  useLayoutEffect(() => {
    const previous = previousComposerVisibility.current
    previousComposerVisibility.current = { owner: composerFocusOwner, visible: showComposer }
    // Use only this ChatView's existing scoped ref; global focus cannot distinguish nested child panes.
    // Mounting a normal main chat (default true) does not gain autofocus.
    if (previous.owner === composerFocusOwner && !previous.visible && showComposer && currentSessionIdRef.current === session.id) {
      const input = composerInputRef.current
      if (input && composerInputEditable(input)) input.focus({ preventScroll: true })
    }
    if (!showComposer && editingMessageIndex !== null) composerInputRef.current?.focus({ preventScroll: true })
  }, [showComposer, editingMessageIndex, composerFocusOwner])

  useEffect(() => subscribeComposerDraftAcknowledgements((chatId, createdAt, submitted) => {
    if (chatId !== session.id || createdAt !== session.createdAt.getTime()) return
    // Images deleted before the send can no longer come back. Before the sent images leave the list: they may share a file.
    takeRemovedComposerImages(session.id, removedBeforeSendRef.current).forEach((image) => dropStagedCopy(session.id, image))
    const next = withoutAcknowledgedComposerDraft(composerDraftRef.current, submitted)
    // Timers and pagehide read this same ref, so they cannot restore an acknowledged draft.
    composerDraftRef.current = next
    setDraft((current) => current === submitted.text ? '' : current)
    setComposerAttachments((current) => current.filter((attachment) => !submitted.attachments.some((sent) =>
      attachmentsEquivalent([attachment], [sent]))))
  }), [session.id, session.createdAt])
  // Undo ends with the last composer of the chat, so the images deleted from its text go too.
  useEffect(() => {
    const close = openChatComposer(session.id)
    return () => {
      if (!close()) return
      const sending = submitInFlightRef.current
      takeRemovedComposerImages(session.id).forEach((image) => { if (!sending || image.status === 'staging') dropStagedCopy(session.id, image) })
    }
  }, [session.id])

  useEffect(() => {
    mountedRef.current = true
    return () => {
      mountedRef.current = false
      if (scrollFrameRef.current !== null) window.cancelAnimationFrame(scrollFrameRef.current)
    }
  }, [])

  useEffect(() => {
    previousComposerIdentityRef.current = { id: session.id, birth: sessionBirth }
    currentSessionIdRef.current = session.id
    isNearBottomRef.current = restoredViewport?.nearBottom ?? true
    showScrollToBottomRef.current = false
    setShowScrollToBottom(false)
    submitInFlightRef.current = false
    setSubmitting(false)
    setCompacting(false)
    compactRequestIdRef.current = null
    setSelectedRepositoryFile(null)
    setProviderHandoffTargetId('')
    setConfirmYolo(false)
    setRollbackConfirmation(null)
    setConfirmDiscardWorktree(false)
  }, [session.id, sessionBirth])

  const renderedCountRef = useRef(renderedMessageCount)
  renderedCountRef.current = renderedMessageCount
  useLayoutEffect(() => {
    const region = scrollRef.current
    const saved = restoredViewport
    if (region && saved) {
      region.scrollTop = saved.top
      lastScrollTopRef.current = region.scrollTop
      isNearBottomRef.current = saved.nearBottom
      // The end may have moved since, for example while the chat was with another provider.
      if (saved.nearBottom) showTranscriptEnd()
    }
    return () => {
      if (!region || !navigationKey) return
      parentViewportVisits.delete(viewportKey)
      parentViewportVisits.set(viewportKey, { ...viewportDetails.current, top: region.scrollTop, nearBottom: isNearBottomRef.current, renderedCount: renderedCountRef.current })
      if (parentViewportVisits.size > 64) parentViewportVisits.delete(parentViewportVisits.keys().next().value!)
    }
  }, [viewportKey])

  const selectedToolCall = useMemo(
    () => {
      if (!selectedToolCallRef) return null

      if (selectedToolCallRef.messageId) {
        const message = messages.find((candidate) => candidate.id === selectedToolCallRef.messageId)
        return message?.toolCalls?.find((tool) => tool.id === selectedToolCallRef.id) ?? null
      }

      return (acp?.toolCalls ?? []).find((tool) => tool.id === selectedToolCallRef.id) ?? null
    },
    [acp?.toolCalls, messages, selectedToolCallRef]
  )

  const turnEvents = useMemo(() => acp?.turnEvents ?? [], [acp?.turnEvents])
  const liveTools = useMemo(() => acp?.toolCalls ?? [], [acp?.toolCalls])
  const livePlanEntries = useMemo(() => acp?.planEntries ?? [], [acp?.planEntries])
  const selectLiveTool = useCallback((toolId: string) => setSelectedToolCallRef({ id: toolId }), [])
  const resolveLivePermission = useCallback((requestId: string, optionId: string) => resolveAcpPermission(session.id, requestId, optionId), [resolveAcpPermission, session.id])
  const cancelLiveTurn = useCallback(() => { void cancelAcpTurn(session.id) }, [cancelAcpTurn, session.id])
  const stopLiveRuntime = useCallback(() => { void stopAcpSession(session.id) }, [stopAcpSession, session.id])
  const firstTurnEvent = turnEvents.find((event) => event.type === 'assistant_text' ? event.text.length > 0 : true)
  const recordedTurnAssistantMessageIndex = acp?.turnAssistantMessageIndex === undefined || acp.turnAssistantMessageIndex < 0
    ? -1 : acp.turnAssistantMessageIndex - historyStartIndex
  const turnUserMessageIndex = acp?.turnUserMessageIndex === undefined || acp.turnUserMessageIndex < 0
    ? -1 : acp.turnUserMessageIndex - historyStartIndex
  const turnSerial = acp?.turnSerial ?? 0
  const liveWorkDisclosure = useMemo<WorkTraceDisclosureState>(() => restoredViewport?.liveDisclosure?.serial === turnSerial ? restoredViewport.liveDisclosure.state : {}, [viewportKey, turnSerial])
  const savedWorkDisclosures = useMemo(() => restoredViewport?.workDisclosures ?? new Map<string, WorkTraceDisclosureState>(), [viewportKey])
  const expandWorkTraces = useAppStore((state) => state.expandWorkTraces)
  const collapsibleWorkSections = useAppStore((state) => state.collapsibleWorkSections)
  const [sectionChoices, setSectionChoices] = useState<{ sessionId: string; expanded: Record<string, boolean> }>(() => restoredViewport?.sectionChoices ?? { sessionId: session.id, expanded: {} })
  // The chat whose changes card is open; every other chat's card starts as its header row.
  const [changesOpenFor, setChangesOpenFor] = useState(() => restoredViewport?.changesOpenFor ?? '')
  const changesPanelId = useId()
  viewportDetails.current = { subagentDisclosures, workDisclosures: savedWorkDisclosures, liveDisclosure: { serial: turnSerial, state: liveWorkDisclosure }, sectionChoices, changesOpenFor }
  const earliestRenderedMessageIndex = Math.max(0, messages.length - renderedMessageCount)
  const workSections = useMemo(
    () => buildVisibleWorkSections(messages, earliestRenderedMessageIndex),
    [earliestRenderedMessageIndex, messages]
  )
  const sectionControls = useMemo(() => {
    const controls = new Map<string, { expanded: boolean; toggle: () => void }>()
    return (id: string) => {
      if (!controls.has(id)) {
        const expanded = (sectionChoices.sessionId === session.id ? sectionChoices.expanded[id] : undefined) ?? expandWorkTraces
        controls.set(id, { expanded, toggle: () => setSectionChoices((previous) => ({ sessionId: session.id, expanded: { ...(previous.sessionId === session.id ? previous.expanded : {}), [id]: !expanded } })) })
      }
      return controls.get(id)!
    }
  }, [session.id, sectionChoices, expandWorkTraces])
  const { latestUserMessageIndex, retryInPlaceMessageIndex, latestAssistantMessageIndex } = useMemo(() => {
    const latestUserMessageIndex = lastMessageIndexWithRole(messages, 'user')
    return {
      latestUserMessageIndex,
      retryInPlaceMessageIndex: canRetryMessageInPlace(messages, latestUserMessageIndex) ? latestUserMessageIndex : -1,
      latestAssistantMessageIndex: lastMessageIndexWithRole(messages, 'assistant'),
    }
  }, [messages])
  const activeWorkMessageIndex = turnUserMessageIndex >= 0 ? turnUserMessageIndex : latestUserMessageIndex
  const activeWorkSectionFirstIndex = activeWorkMessageIndex >= 0 && activeWorkMessageIndex < messages.length
    ? workSections.get(activeWorkMessageIndex)?.firstIndex ?? findWorkSectionStartIndex(messages, activeWorkMessageIndex)
    : -1
  const activeWorkSectionId = messages[activeWorkSectionFirstIndex]?.id
  // A streaming tail repeats the recorded row when it follows that row, or was started for it after a steer row while
  // the turn's events still hold that row's text.
  const streamingTail = messages[messages.length - 1]
  const redundantStreamingMessageIndex =
    turnEvents.length > 0 &&
    streamingTail?.isStreaming &&
    recordedTurnAssistantMessageIndex < messages.length - 1 &&
    messages[recordedTurnAssistantMessageIndex]?.role === 'assistant' &&
    (recordedTurnAssistantMessageIndex === messages.length - 2 || (streamingTail.streamMessageIndex === acp?.turnAssistantMessageIndex &&
      contentIsExactlyTurnText(messages[recordedTurnAssistantMessageIndex].content, turnEvents, true)))
      ? messages.length - 1
      : -1
  // Turn events are synced into the backend's turn assistant row, so bind them there even when a later row follows, such
  // as a steer published before its events reset (#278). Native imports can replace rows without resetting the index, so
  // a non-tail row must follow the turn's user row and hold exactly the turn's text (or, for a turn with no answer text, no
  // text at all); anything else keeps the row and the separate card, and later turn output moves the index to a new row.
  const recordedTurnAssistantRowValid =
    turnUserMessageIndex >= 0 && turnUserMessageIndex < recordedTurnAssistantMessageIndex &&
    messages[turnUserMessageIndex]?.role === 'user' &&
    (contentIsExactlyTurnText(messages[recordedTurnAssistantMessageIndex]?.content ?? '', turnEvents) ||
      rowMatchesTextFreeTurn(messages[recordedTurnAssistantMessageIndex]?.content ?? '', turnEvents))
  const recordedTurnAssistantMatches =
    recordedTurnAssistantMessageIndex >= earliestRenderedMessageIndex &&
    (recordedTurnAssistantMessageIndex === messages.length - 1 || redundantStreamingMessageIndex >= 0 || recordedTurnAssistantRowValid) &&
    messages[recordedTurnAssistantMessageIndex]?.role === 'assistant'
  // A live turn whose index no longer resolves still owns the latest assistant row when that row holds its text; the
  // timeline replaces the row in place, keeping live tools and controls without a second card.
  // A steer, queued or prepared user row can follow the answer (#278); the turn's own user row still places it then.
  // While the turn runs, only priority steers may follow it: an ordinary row there may be this turn's own prompt, with
  // the stale index left on an older turn whose answer reads the same.
  const latestAssistantShown = latestAssistantMessageIndex >= earliestRenderedMessageIndex
  const latestAssistantFollowsLatestUser = latestAssistantShown && latestAssistantMessageIndex > latestUserMessageIndex
  const latestAssistantFollowsTurnUser = latestAssistantFollowsLatestUser ||
    (latestAssistantShown && latestAssistantMessageIndex > turnUserMessageIndex && messages[turnUserMessageIndex]?.role === 'user')
  const onlySteersFollowLatestAssistant = latestAssistantFollowsLatestUser ||
    (latestAssistantFollowsTurnUser && messages.slice(latestAssistantMessageIndex + 1).every((message) => message.role !== 'user' || message.prioritySteer))
  const liveTurnOwnsLatestAssistant =
    !recordedTurnAssistantMatches && Boolean(acp?.processing) &&
    historyStartIndex + messages.length >= (session.messageCount ?? 0) &&
    onlySteersFollowLatestAssistant &&
    contentIsExactlyTurnText(messages[latestAssistantMessageIndex]?.content ?? '', turnEvents, messages[latestAssistantMessageIndex]?.isStreaming)
  const turnAssistantMessageIndex = liveTurnOwnsLatestAssistant ? latestAssistantMessageIndex : recordedTurnAssistantMessageIndex
  const turnAssistantMessageMatches = recordedTurnAssistantMatches || liveTurnOwnsLatestAssistant
  const turnUserMessageMatches =
    turnUserMessageIndex >= earliestRenderedMessageIndex &&
    turnUserMessageIndex === latestUserMessageIndex &&
    messages[turnUserMessageIndex]?.role === 'user' &&
    (turnUserMessageIndex === messages.length - 1 ||
      (turnAssistantMessageMatches && turnUserMessageIndex < turnAssistantMessageIndex))
  const completedFallbackAlreadyPersisted =
    !acp?.processing &&
    latestAssistantFollowsTurnUser &&
    contentIsExactlyTurnText(messages[latestAssistantMessageIndex]?.content ?? '', turnEvents)
  // Bind only a confirmed assistant; steering can put user messages between turn rows.
  const disclosureAssistant = turnAssistantMessageMatches
    ? messages[turnAssistantMessageIndex]
    : completedFallbackAlreadyPersisted ? messages[latestAssistantMessageIndex] : undefined
  if (disclosureAssistant) savedWorkDisclosures.set(disclosureAssistant.id, liveWorkDisclosure)
  const turnClockStart = useMemo(() => acp?.processingStartedAtMs || Date.now(), [session.id, turnSerial, acp?.processingStartedAtMs, acp?.processing])
  const turnWorkedSeconds = acp?.processing
    ? Math.max(0, (Date.now() - turnClockStart) / 1000)
    : turnAssistantMessageIndex >= 0
      ? (messages[turnAssistantMessageIndex]?.processingTimeMs ?? 0) / 1000
      : undefined
  const renderTimelineAfterUser =
    turnEvents.length > 0 &&
    turnUserMessageMatches &&
    (!turnAssistantMessageMatches || firstTurnEvent?.type !== 'assistant_text')
  const renderTimelineAtAssistant =
    turnEvents.length > 0 &&
    !renderTimelineAfterUser &&
    turnAssistantMessageMatches
  const visibleMessages = useMemo(
    () => messages.slice(earliestRenderedMessageIndex),
    [earliestRenderedMessageIndex, messages]
  )

  const showTranscriptEnd = useCallback(() => {
    bottomRef.current?.scrollIntoView?.({ block: 'end' })
    if (scrollRef.current) lastScrollTopRef.current = scrollRef.current.scrollTop
  }, [])

  useEffect(() => {
    if (isNearBottomRef.current && !searchNavigation) showTranscriptEnd()
  }, [
    searchNavigation,
    messages.length,
    messages[messages.length - 1]?.content,
    messages[messages.length - 1]?.planSummary,
    messages[messages.length - 1]?.planEntries?.length,
    acp?.toolCalls.length,
    acp?.planSummary,
    acp?.planEntries.length,
    turnEvents.length,
    turnEvents[turnEvents.length - 1]?.type,
    turnEvents[turnEvents.length - 1]?.text,
    turnSerial,
    acp?.lastError,
    repositoryChanges?.changedFiles.length,
  ])

  useEffect(() => {
    const dock = composerDockRef.current
    if (typeof ResizeObserver === 'undefined' || (showComposer && !dock)) return
    // Written as a CSS variable, not React state, so composer growth never re-renders the transcript.
    let lastHeight = -1
    const observer = new ResizeObserver(() => {
      const height = dock?.offsetHeight ?? 0
      if (height !== lastHeight) {
        lastHeight = height
        dock?.parentElement?.style.setProperty('--composer-dock-h', `${height}px`)
      }
      const el = scrollRef.current
      if (el && isNearBottomRef.current && !searchNavigationRef.current) {
        el.scrollTop = el.scrollHeight
        lastScrollTopRef.current = el.scrollTop
      }
    })
    if (dock) observer.observe(dock)
    // Content and viewport changes also move the end, even when the dock height is unchanged.
    // The border box includes the space reserved for the composer, which can arrive a frame after its height is set.
    if (transcriptContentRef.current) observer.observe(transcriptContentRef.current, { box: 'border-box' })
    if (scrollRef.current) observer.observe(scrollRef.current)
    return () => observer.disconnect()
  }, [showComposer])

  const handleScroll = useCallback(() => {
    const el = scrollRef.current
    if (!el) return
    const movedUp = el.scrollTop < lastScrollTopRef.current
    lastScrollTopRef.current = el.scrollTop
    // Pause following immediately so a resize in this frame cannot override an upward scroll. Content that grew before
    // this event also leaves the end far away, but nobody scrolled, so following continues. A jump to a message has
    // already paused following, so there the distance alone decides.
    if (el.scrollHeight - el.scrollTop - el.clientHeight < SCROLL_NEAR_BOTTOM_THRESHOLD) isNearBottomRef.current = true
    else if (movedUp || searchNavigationRef.current) isNearBottomRef.current = false
	if (scrollFrameRef.current !== null) return
	scrollFrameRef.current = window.requestAnimationFrame(() => {
	  scrollFrameRef.current = null
	  const showButton = !isNearBottomRef.current
	  if (showScrollToBottomRef.current === showButton) return
	  showScrollToBottomRef.current = showButton
	  setShowScrollToBottom(showButton)
	})
  }, [])

  useEffect(() => {
    if (!searchNavigation || searchNavigation.phase !== 'ready' || searchNavigation.anchored) return
    const state = useAppStore.getState()
    if (state.activeSessionId !== session.id || state.chatSearchNavigation?.generation !== searchNavigation.generation ||
        state.chatSearchNavigation.chatId !== session.id) return
    const target = transcriptContentRef.current?.querySelector<HTMLElement>(`[data-message-index="${searchNavigation.messageIndex}"]`)
    if (!target) return
    isNearBottomRef.current = false
    // Message-rail jumps glide to the top (the rail selects the first visible message, subject to Motion); search results centre immediately.
    target.scrollIntoView?.(searchNavigation.queryRequestId.startsWith('message-rail:')
      ? { block: 'start', behavior: motionScrollBehavior() } : { block: 'center' })
    useAppStore.getState().consumeChatSearchJump(session.id, searchNavigation.generation)
  }, [searchNavigation, messages, historyStartIndex, session.id, unsentProjection])

  const scrollToBottom = useCallback(() => {
    const followLatest = () => {
      if (currentSessionIdRef.current !== session.id || useAppStore.getState().chatSearchNavigation) return
      isNearBottomRef.current = true
      showScrollToBottomRef.current = false
      setShowScrollToBottom(false)
      bottomRef.current?.scrollIntoView?.({ block: 'end', behavior: motionScrollBehavior() })
    }
    if (searchNavigationRef.current) {
      void useAppStore.getState().clearChatSearchNavigation().then(() => {
        const state = useAppStore.getState()
        const count = state.sessions.find((candidate) => candidate.id === session.id)?.messageCount
        if (state.activeSessionId === session.id && count === (state.historyStartIndexBySessionId[session.id] ?? 0) + (state.messages[session.id]?.length ?? 0)) followLatest()
      })
    } else followLatest()
  }, [session.id])

  useEffect(() => {
    if (selectedToolCallRef && !selectedToolCall) {
      setSelectedToolCallRef(null)
    }
  }, [selectedToolCall, selectedToolCallRef])

  useEffect(() => {
    setSelectedToolCallRef(null)
  }, [turnSerial])

  useEffect(() => {
    setSteering(false)
    setGoalError('')
    goalMutationGenerationRef.current += 1
    goalMutationOwnerRef.current = null
    goalMutationInFlightRef.current = false
    setGoalSubmitting(false)
    setWorkspaceFeedback(null)
    setWorkspaceActionBusy(false)
    setWorkspaceMenuOpen(false)
    setGoalArmNextMessage(false)
    setSlashNotice(noticeFor(abandonedBirthSubmission ? 'The chat was replaced. Check the earlier input before sending again.' : '', 'warning'))
    setPermissionMenuOpen(false)
    messageBranchGenerationRef.current += 1
    setEditingMessageIndex(null)
    setEditingMessageText('')
    setEditingMessageAttachments([])
    setEditingMessageSource({ kind: 'branch' })
    unsentEditInFlightRef.current = null
    setBranchingMessageIndex(null)
    setMessageBranchError('')
    setClaudePlanPrompt(null)
    setRenderedMessageCount(restoredViewport?.renderedCount ?? INITIAL_RENDERED_MESSAGES)
    setOlderHistoryLoading(false)
    setDictationState('idle')
    setDictationError('')
  }, [session.id, sessionBirth])

  useEffect(() => {
    if (!acp?.lastError && !acp?.promptActionError) setDismissedAcpErrorKey('')
  }, [acp?.lastError, acp?.promptActionError])

  useEffect(() => {
    if (dictationState !== 'listening') { setDictationElapsedSeconds(0); return }
    const startedAt = Date.now()
    const timer = window.setInterval(() => setDictationElapsedSeconds(Math.floor((Date.now() - startedAt) / 1000)), 250)
    return () => window.clearInterval(timer)
  }, [dictationState])

  useEffect(() => {
    if (session.workspaceIsolationKind !== 'gitWorktree') {
      setWorkspaceFeedback(null)
    }
  }, [session.workspaceIsolationKind])

  // Workspace success is a completed system action: it goes to the shared notifications path, not an inline banner.
  useEffect(() => {
    if (workspaceFeedback?.tone !== 'success') return
    reportAppNotice(workspaceFeedback.message, 'success', { detail: workspaceFeedback.detail })
    setWorkspaceFeedback(null)
  }, [workspaceFeedback])
  // Failures and completed actions reach the shared alert path instead of inline banners; error state is cleared once reported.
  useEffect(() => {
    if (!workspaceFeedback || workspaceFeedback.tone === 'success') return
    if (workspaceFeedback.tone === 'warning') reportAppNotice(workspaceFeedback.message, 'warning', { detail: workspaceFeedback.detail })
    else reportAppFailure(workspaceFeedback.message, workspaceFeedback.detail ?? '')
    setWorkspaceFeedback(null)
  }, [workspaceFeedback])
  useEffect(() => {
    if (!goalError) return
    reportAppFailure('The goal was not updated.', goalError)
    setGoalError('')
  }, [goalError])
  useEffect(() => {
    if (!messageBranchError) return
    reportAppFailure(editingMessageSource.kind === 'unsent' ? 'The message edit was not saved.' : 'The message branch was not created.', messageBranchError)
    setMessageBranchError('')
  }, [messageBranchError])
  // Toggling showComposer re-runs this effect; the reported ref keeps one alert per distinct dictation error.
  useEffect(() => {
    if (!dictationError) reportedDictationError.current = ''
    if (!dictationError || showComposer || reportedDictationError.current === dictationError) return
    reportedDictationError.current = dictationError
    reportAppFailure('Dictation stopped with an error.', dictationError)
  }, [dictationError, showComposer])
  // The history error lives in the store, so a remount would re-report it; alert once per distinct failure.
  useEffect(() => {
    if (!chatHistoryError) { reportedHistoryFailure = ''; return }
    const title = historyRefreshFailed ? 'Chat history did not refresh.' : 'Chat history did not load.'
    const key = `${session.id}\u0000${title}\u0000${chatHistoryError}`
    if (key === reportedHistoryFailure) return
    reportedHistoryFailure = key
    reportAppFailure(title, failureDetail(chatHistoryError, 'Use Retry at the top of the transcript to try again.'))
  }, [chatHistoryError, historyRefreshFailed, session.id])

  const runtimeBlocksControlChanges = acpRuntimeBlocksControlChanges(acp)

  useEffect(() => {
    if (runtimeBlocksControlChanges) {
      setModelOpen(false)
    }
  }, [runtimeBlocksControlChanges])

  useEffect(() => {
    const onMouseDown = (event: MouseEvent) => {
      const target = event.target
      if (!(target instanceof Node)) return
      if (target instanceof Element && target.closest('[data-viewport-menu]')) return
      if (target instanceof Element && target.closest('[aria-modal="true"]')) return
      if (!goalsTriggerRef.current?.contains(target)) setGoalsPopupOwner(null)

      if (modelOpen && modelMenuRef.current && !modelMenuRef.current.contains(target)) {
        setModelOpen(false)
      }

      if (workspaceMenuOpen && workspaceMenuRef.current && !workspaceMenuRef.current.contains(target)) {
        setWorkspaceMenuOpen(false)
      }
    }

    const onKeyDown = (event: globalThis.KeyboardEvent) => {
      if (event.key !== 'Escape' || event.defaultPrevented || getTopmostModal()) return
      setModelOpen(false)
      setWorkspaceMenuOpen(false)
      setGoalsPopupOwner(null)
      setSelectedToolCallRef(null)
    }

    document.addEventListener('mousedown', onMouseDown)
    document.addEventListener('keydown', onKeyDown)
    return () => {
      document.removeEventListener('mousedown', onMouseDown)
      document.removeEventListener('keydown', onKeyDown)
    }
  }, [modelOpen, workspaceMenuOpen])

  // Both staging paths share this prefix.
  const canStageAttachments = () => showComposerRef.current

  /** Images go into the text at the caret. While it takes no edits (dictation, or a sent message being edited) they wait in the row. */
  const writeImagesInDraft = (images: LocalAttachment[], pasted: boolean) => {
    if (images.length === 0 || (composerInputRef.current && insertComposerImages(composerInputRef.current, images, pasted))) return
    // Text already there that reads like one of their markers stays text.
    const others = paneAttachments().filter((attachment) => isImageAttachment(attachment) && !images.some((image) => image.id === attachment.id))
    const keepText = (text: string) => breakLookalikes(text, new Set(images.map((image) => image.name)), new Set(placedImages(text, others).map((place) => place.start))).text
    setDraft(keepText)
    // Dictation writes the draft anew from this text with every result.
    dictationBaseDraftRef.current = keepText(dictationBaseDraftRef.current)
  }

  /** The copy may outlive this view, so its result goes to the chat it was added to, wherever the user is now. */
  const stageInto = async (stagingSessionId: string, pending: LocalAttachment[], items: () => Promise<ChatAttachmentInput[]>, fallback: string, pasted = false) => {
    beginStagingAttachments(stagingSessionId, pending)
    if (currentSessionIdRef.current === stagingSessionId) writeImagesInDraft(pending.filter(isImageAttachment), pasted)
    const chat = () => useAppStore.getState().sessions.find((candidate) => candidate.id === stagingSessionId)
    try {
      const staged = await stageChatAttachments(stagingSessionId, await items())
      if (chat()) finishStagingAttachments(stagingSessionId, staged)
    } catch (err) {
      const message = err instanceof Error ? err.message : fallback
      const owner = chat()
      if (!owner || !failStagingAttachments(stagingSessionId, pending.map((attachment) => attachment.id), message)) return
      const shown = mountedRef.current && currentSessionIdRef.current === stagingSessionId
      // The toast never shows a notice's detail, so the reason is in the message.
      reportAppFailure(`${shown ? 'The attachment could not be added.' : `An attachment could not be added to ${owner.name || 'a chat'}.`} ${failureDetail(message) || 'Try again.'}`, '')
    }
  }

  const stageFiles = async (files: File[], nativeEntries: NativeFileEntry[] = [], pasted = false) => {
    if (!canStageAttachments()) return
    const stagingSessionId = session.id
    // A dropped File pairs with the native path of the same name and size; picked files arrive as paths only.
    const unpaired = [...nativeEntries]
    const sources = files.filter((file) => file.size > 0 || file.type || file.name).map((file) => {
      const match = unpaired.findIndex((entry) => entry.name === file.name && entry.size === file.size)
      const path = filePathFromBrowserFile(file) || (match >= 0 ? unpaired.splice(match, 1)[0].path : '')
      return { file: file as File | null, name: file.name || 'attachment', size: file.size, mimeType: file.type, path, image: file.type.startsWith('image/') }
    })
    if (files.length === 0) {
      sources.push(...nativeEntries.map((entry) => ({ file: null, name: entry.name || 'attachment', size: entry.size, mimeType: '', path: entry.path, image: IMAGE_FILE_NAME.test(entry.name) })))
    }
    if (sources.length === 0) return

    const pending = sources.map<LocalAttachment>((source) => ({
      id: `${Date.now()}-${Math.random().toString(16).slice(2)}-${source.name}`,
      // The text names an image, so its chip has the copy's name from the start.
      name: source.image ? imageFileName(source.name) : source.name,
      type: source.image ? 'image' : 'file',
      size: source.size,
      path: source.path,
      status: 'staging',
    }))
    await stageInto(stagingSessionId, pending, async () => {
      const items: ChatAttachmentInput[] = []
      for (let index = 0; index < sources.length; index += 1) {
        const source = sources[index]
        if (source.path && source.size > MAX_PATH_ATTACHMENT_BYTES) throw new Error(`${source.name} is larger than the 4 GB limit.`)
        items.push({
          id: pending[index].id,
          name: pending[index].name,
          kind: source.image ? 'image' : 'file',
          mimeType: source.mimeType,
          size: source.size,
          path: source.path,
          dataBase64: source.path || !source.file ? undefined : await readFileBase64(source.file),
        })
      }
      return items
    }, 'Failed to stage attachments.', pasted)
  }

  const stageDirectoryPaths = async (paths: string[]) => {
    if (!canStageAttachments()) return
    const stagingSessionId = session.id
    const uniquePaths = Array.from(new Set(paths.map((path) => path.trim()).filter(Boolean)))
    if (uniquePaths.length === 0) return

    const pending = uniquePaths.map<LocalAttachment>((path) => ({
      id: `${Date.now()}-${Math.random().toString(16).slice(2)}-${path}`,
      name: path.split(/[\\/]/).pop() || path,
      type: 'directory',
      size: 0,
      path,
      status: 'staging',
    }))
    await stageInto(stagingSessionId, pending, async () => pending.map((attachment) => ({
      id: attachment.id,
      name: attachment.name,
      kind: 'directory',
      path: attachment.path,
    })), 'Failed to stage directory references.')
  }

  const onComposerDrop = (event: DragEvent<HTMLDivElement>) => {
    event.preventDefault()
    const files = Array.from(event.dataTransfer.files)
    const uriList = event.dataTransfer.getData('text/uri-list')
    if (files.length === 0 && uriList.trim()) {
      const paths = uriList
        .split(/\r?\n/)
        .filter((line) => line.trim() && !line.startsWith('#'))
        .map(fileUriToPath)
      void stageDirectoryPaths(paths)
    }
    if (files.length === 0 || !isCefContext()) { void stageFiles(files); return }
    // The desktop app knows where the dropped files live, so large ones are copied from disk instead of read here.
    void sendToCEF({ action: 'takeDroppedAttachmentPaths', payload: {} })
      .then((response) => stageFiles(files, response.ok ? nativeFileEntries(response.data) : []), () => stageFiles(files))
  }

  const pickAttachmentFiles = () => {
    if (!isCefContext()) { fileInputRef.current?.click(); return }
    if (attachmentDialogOpenRef.current) return
    attachmentDialogOpenRef.current = true
    void sendToCEF({ action: 'pickChatAttachmentFiles', payload: {} }).then((response) => {
      attachmentDialogOpenRef.current = false
      if (!response.ok) { fileInputRef.current?.click(); return }
      void stageFiles([], nativeFileEntries(response.data))
    }, () => { attachmentDialogOpenRef.current = false; fileInputRef.current?.click() })
  }

  const onComposerPaste = (event: ClipboardEvent<HTMLElement>) => {
    const files = Array.from(event.clipboardData?.files ?? [])
    if (files.length === 0) return
    void stageFiles(files, [], true)
  }

  const createGoalAndSend = async (request: {
    objective: string; tokenBudget: number; executionOwner: 'uam' | 'provider'; prompt: string;
    attachments: Attachment[]; sendFailure: string; steerNow?: boolean; disarm?: boolean;
  }, planSubmission?: PendingClaudePlanPrompt) => {
    const draft = draftStore.get().text
    const submittedSessionId = session.id
    const submittedDraft = planSubmission?.draft ?? draft
    const submittedContext = planSubmission?.context ?? captureComposerReferenceSubmission(submittedSessionId)
    if (!submittedContext) { setGoalError("The chat's workspace or provider changed, so this goal wasn't sent. Review the selected references, then send again."); return }
    if (!planSubmission && request.steerNow && isClaudeProvider(currentProvider, currentProviderId) && currentModeId === 'plan') {
      const { prompt, attachments, steerNow: _steerNow, ...goal } = request
      setClaudePlanPrompt({ prompt, draft, attachments, context: submittedContext, steerNow: true, goal })
      return
    }
    const generation = ++goalMutationGenerationRef.current
    const ownsFeedback = () => mountedRef.current && currentSessionIdRef.current === submittedSessionId && goalMutationGenerationRef.current === generation &&
      useAppStore.getState().sessions.find((chat) => chat.id === submittedSessionId)?.createdAt.getTime() === submittedContext.birth
    submitInFlightRef.current = true
    removedBeforeSendRef.current = removedComposerImageIds(session.id)
    goalMutationInFlightRef.current = true
    setSubmitting(true)
    setGoalSubmitting(true)
    try {
      const result = await setGoalStore(submittedSessionId, request.objective, request.tokenBudget, request.executionOwner)
      // A pane switch alone does not cancel the first prompt; its original target/context must still match.
      const sent = result.ok ? await sendCapturedComposerPrompt(submittedContext, request.prompt, request.attachments, request.steerNow) : false
      const acknowledgedSession = useAppStore.getState().sessions.find((candidate) => candidate.id === submittedSessionId)
      if (sent && acknowledgedSession?.createdAt.getTime() === session.createdAt.getTime()) {
        acknowledgeChatComposerDraft(submittedSessionId, session.createdAt.getTime(), { text: submittedDraft, attachments: request.attachments })
      }
      if (!ownsFeedback()) return
      if (!sent) { setGoalError(result.ok ? request.sendFailure : result.error || 'Failed to create goal.'); return }
      setGoalError('')
      if (request.disarm) setGoalArmNextMessage(false)
      setDraft((current) => current === submittedDraft ? '' : current)
      setComposerAttachments((current) => current.filter((attachment) => !request.attachments.some((sentAttachment) => attachmentsEquivalent([attachment], [sentAttachment]))))
    } catch {
      if (ownsFeedback()) setGoalError('Failed to create goal.')
    } finally {
      if (ownsFeedback()) {
        submitInFlightRef.current = false
        goalMutationInFlightRef.current = false
        setSubmitting(false)
        setGoalSubmitting(false)
      }
    }
  }

  const submitGoal = async (prompt: string, steerNow: boolean) => {
    const goalMatch = prompt.match(/^\/goal\s+(.+?)(?:\s+--budget\s+(\d+))?\s*$/s)
    if (!goalMatch) return false
    const objective = goalMatch[1].trim()
    if (!objective) { setGoalError('Goal objective is required.'); return true }
    const tokenBudget = goalMatch[2] ? parseInt(goalMatch[2], 10) : goalTokenBudget
    const nativeGoalCommand = currentProvider.nativeGoalCommand?.trim() ?? ''
    const providerManaged = featurePreference === 'provider' && Boolean(nativeGoalCommand)
    await createGoalAndSend({ objective, tokenBudget, executionOwner: providerManaged ? 'provider' : 'uam',
      prompt: providerManaged ? `${nativeGoalCommand} ${objective}` : objective,
      attachments: attachmentsInTextOrder(prompt, finishedAttachments(composerAttachments)),
      sendFailure: 'Goal was created, but the first prompt failed to send.', steerNow: steerNow || undefined })
    return true
  }

  // `instructions` is the text after a typed `/compact`; only providers that accept it use it.
  const runCompact = async (commandDraft = draftStore.get().text, closePalette = false, instructions = '') => {
    if (!mountedRef.current || currentSessionIdRef.current !== session.id || submitInFlightRef.current || goalSubmitting) return
    if (!isCefContext()) {
      setSlashNotice(noticeFor('Manual compaction is unavailable without a connected native runtime.', 'warning'))
      return
    }
    const state = useAppStore.getState()
    const currentChat = state.sessions.find(chat => chat.id === session.id)
    const currentAcp = state.acpBindingBySessionId[session.id]
    const renderedTarget = manualCompactionForChat(session, acp)
    const target = manualCompactionForChat(currentChat, currentAcp)
    if (!mountedRef.current || currentSessionIdRef.current !== session.id || !renderedTarget || !target
      || !sameManualCompactionTarget(renderedTarget, target) || state.cliBindingBySessionId[session.id]?.running
      || !state.providers.some(provider => provider.id === target.providerId && provider.supportsStructured)) {
      setSlashNotice(noticeFor('Manual compaction is unavailable for this chat.', 'warning'))
      return
    }
    // Revalidate before clearing a palette token; an old option cannot erase a newer draft.
    if (closePalette) {
      if (activeSlashToken) setDraft(current => current === commandDraft ? replaceSlashAction(current, activeSlashToken, '') : current)
      setSlashIndex(0)
      setSlashGroup('')
      setPermissionMenuOpen(false)
    }
    const submittedSessionId = session.id
    const requestId = createRequestId('compactAcpSession')
    const ownsRequest = () => mountedRef.current && currentSessionIdRef.current === submittedSessionId && compactRequestIdRef.current === requestId
    const ownsFeedback = () => {
      if (!ownsRequest()) return false
      const current = useAppStore.getState()
      const chat = current.sessions.find(candidate => candidate.id === submittedSessionId)
      const binding = current.acpBindingBySessionId[submittedSessionId]
      return chat?.providerId === target.providerId && (chat?.modelId ?? '') === target.modelId
        && binding?.providerId === target.providerId && binding?.sessionId === target.nativeSessionId
    }
    compactRequestIdRef.current = requestId
    submitInFlightRef.current = true
    removedBeforeSendRef.current = removedComposerImageIds(session.id)
    setSubmitting(true)
    setCompacting(true)
    setSlashNotice(null)
    try {
      const response = await sendToCEF<{ accepted?: boolean; instructionsUsed?: boolean }>({
        action: 'compactAcpSession',
        payload: instructions ? { chatId: submittedSessionId, instructions } : { chatId: submittedSessionId },
        requestId,
      })
      if (!ownsFeedback()) return
      if (!response.ok || response.data?.accepted !== true) {
        // "failed" keeps this on the error tone; a plain message would show green.
        setSlashNotice(noticeFor('Compaction failed.', 'error', failureDetail(response.error, 'The request was not accepted.')))
        return
      }
      // Acceptance is not completion; the "Compacting context" strip and the transcript show progress.
      setDraft((current) => current === commandDraft && compactCommandInstructions(current) !== null ? '' : current)
      if (instructions && response.data?.instructionsUsed !== true) setSlashNotice(noticeFor('This provider compacts without instructions, so yours were not used.', 'info'))
    } catch {
      if (ownsFeedback()) setSlashNotice(noticeFor('Failed to request compaction.', 'error'))
    } finally {
      if (ownsRequest()) {
        compactRequestIdRef.current = null
        submitInFlightRef.current = false
        setSubmitting(false)
        setCompacting(false)
      }
    }
  }

  const submit = async (event?: FormEvent, promptOverride?: string, steerOverride?: boolean) => {
    event?.preventDefault()
    const draft = draftStore.get().text
    // While a turn runs, Send follows the saved active-turn preference unless the alternate action overrides it.
    const steerNow = steerOverride ?? (Boolean(providerAcp?.processing) && !providerAcp?.computePoolWait && useAppStore.getState().steerActiveTurnOnSend)
    if (editingMessageIndex !== null) {
      if (staleUnsentEditor) return
      if (branchingMessageIndex === null && canChangeProvider && (editingMessageText.trim() || editingMessageAttachments.length > 0)) {
        if (editingMessageSource.kind === 'unsent') await saveEditedUnsentMessage()
        else {
          const nativeIds = editingMessageAttachments.filter((attachment) => attachment.type !== 'markdown-store').map((attachment) => attachment.id)
          const skillFiles = retainedSkillFiles(editingMessageAttachments.filter((attachment) => attachment.type === 'markdown-store'),
            useAppStore.getState().markdownStoreEntries, editingOriginalText, editingMessageText)
          await createMessageBranch(editingMessageIndex, editingMessageText, nativeIds,
            editingMessageSource.hadMarkdownStoreAttachments || skillFiles.length > 0 ? skillFiles : undefined, editingMessageSource.recovered?.witness)
        }
      }
      return
    }
    // Explicit row editing above remains available; a hidden ordinary draft cannot submit.
    if (!showComposerRef.current) return
    // Text typed while a side chat is being made is meant for it, so Enter must not send it here.
    if (sideBusyRef.current) return
    const prompt = (promptOverride ?? draft).trim()
    // Typed `/compact` and `/compact <instructions>` always take the compact action, never an ordinary send.
    const compactInstructions = compactCommandInstructions(prompt)
    if (compactInstructions !== null) { await runCompact(promptOverride ?? draft, false, compactInstructions); return }
    // Enter and Send share this route, so a local command is applied either way and never reaches the provider.
    if (promptOverride !== undefined || !dictationActiveRef.current) {
      const localCommand = localCommandFor(prompt)
      if (localCommand) { runLocalCommand(localCommand); return }
    }
    if (!providerSupported || session.importedReadOnly || (!prompt && composerAttachments.length === 0) || submitInFlightRef.current || goalSubmitting || referenceCaptureLoading ||
      useAppStore.getState().sessions.find((chat) => chat.id === session.id)?.createdAt.getTime() !== session.createdAt.getTime() ||
      composerAttachments.some((attachment) => attachment.status !== 'ready')) return
	if (dictationActiveRef.current && promptOverride === undefined) {
	  await stopDictation({ steerOverride })
	  return
	}
	const readyAttachments = attachmentsInTextOrder(prompt, finishedAttachments(composerAttachments))

    if (prompt === '/side' && !session.temporaryParentChatId) { setDraft(''); await navigateSide(); return }
    if ((prompt === '/side-return' || prompt === '/side-dismiss') && session.temporaryParentChatId) { setDraft(''); await navigateSide(prompt === '/side-return' ? 'return' : 'dismiss'); return }
    // Handle /goal command
    if (prompt.startsWith('/goal ')) { await submitGoal(prompt, steerNow); return }
    const nativeGoalCommand = currentProvider.nativeGoalCommand?.trim() ?? ''
    if (nativeGoalCommand && (prompt === nativeGoalCommand || prompt.startsWith(`${nativeGoalCommand} `))) {
      const objective = prompt.slice(nativeGoalCommand.length).trim()
      if (!objective) { setGoalError('Goal objective is required.'); return }
      await createGoalAndSend({ objective, tokenBudget: goalTokenBudget, executionOwner: 'provider',
        prompt, attachments: readyAttachments, sendFailure: 'Goal was created, but the provider command failed to send.', steerNow: steerNow || undefined })
      return
    }
    if (goalArmNextMessage) {
      const providerGoalCommand = featurePreference === 'provider' ? currentProvider.nativeGoalCommand?.trim() ?? '' : ''
      await createGoalAndSend({ objective: prompt, tokenBudget: goalTokenBudget, executionOwner: providerGoalCommand ? 'provider' : 'uam',
        prompt: providerGoalCommand ? `${providerGoalCommand} ${prompt}` : prompt, attachments: readyAttachments,
        sendFailure: 'Goal was created, but the first prompt failed to send.', steerNow: steerNow || undefined, disarm: true })
      return
    }

    if (isClaudeProvider(currentProvider, currentProviderId) && currentModeId === 'plan') {
      const context = captureComposerReferenceSubmission(session.id)
      if (!context) { setSlashNotice(noticeFor(UNSENT_PROMPT_MESSAGE, 'warning')); return }
      setClaudePlanPrompt({ prompt, draft, attachments: readyAttachments, context, ...(steerNow ? { steerNow: true } : {}) })
      return
    }
    const submittedSessionId = session.id
    const submittedBirth = sessionBirth
    const ownsFeedback = () => mountedRef.current && currentSessionIdRef.current === submittedSessionId &&
      useAppStore.getState().sessions.find((chat) => chat.id === submittedSessionId)?.createdAt.getTime() === submittedBirth
    submitInFlightRef.current = true
    removedBeforeSendRef.current = removedComposerImageIds(session.id)
    setSubmitting(true)
    if (steerNow) setSteering(true)
    // Pressing Send again on the retained, unedited draft retries this submission; an edit or a new chat starts another.
    const submission = composerSubmissionRef.current?.chatId === submittedSessionId ? composerSubmissionRef.current
      : (composerSubmissionRef.current = { chatId: submittedSessionId, token: createRequestId('submission') })
    let ok = false
    try {
      ok = await (steerNow
        ? sendComposerPrompt(session.id, prompt, readyAttachments, true, submission.token)
        : sendComposerPrompt(session.id, prompt, readyAttachments, undefined, submission.token))
    } catch {
      ok = false
    }
    if (ok && composerSubmissionRef.current === submission) composerSubmissionRef.current = null
    const acknowledgedSession = useAppStore.getState().sessions.find((candidate) => candidate.id === submittedSessionId)
    if (ok && acknowledgedSession?.createdAt.getTime() === submittedBirth) {
      acknowledgeChatComposerDraft(submittedSessionId, submittedBirth, { text: draft, attachments: readyAttachments })
    }
    if (ownsFeedback()) {
      submitInFlightRef.current = false
      setSubmitting(false)
      if (steerNow) setSteering(false)
    }
    if (ok && ownsFeedback()) {
      setDraft((current) => current === draft ? '' : current)
      setComposerAttachments((current) => current.filter((attachment) => !readyAttachments.some((sentAttachment) =>
        attachmentsEquivalent([attachment], [sentAttachment]))))
    }
  }


  const pendingPermission = acp?.pendingPermission
  const pendingUserInput = acp?.pendingUserInput
  const latestAssistantMessage = latestAssistantMessageIndex >= 0 ? messages[latestAssistantMessageIndex] : undefined
  const repositoryComparisonRef = session.workspaceIsolationKind === 'gitWorktree' && session.workspaceBaseRef?.trim()
    ? session.workspaceBaseRef.trim()
    : 'chat'
  const reviewGoal = activeGoalId ? goals.find(goal => goal.id === activeGoalId) : null
  const chatWorking = chatHasUnfinishedWork(acp, cli, reviewGoal)
  useEffect(() => {
    if (chatWorking || historyIncomplete) setSelectedRepositoryFile(null)
  }, [chatWorking, historyIncomplete])
  const completedTurnKey = !chatWorking && latestAssistantMessageIndex > latestUserMessageIndex
    ? `${latestAssistantMessage?.id ?? ''}:${turnSerial}:${cli?.terminalId ?? ''}`
    : ''
  const [repositoryReviewRetry, setRepositoryReviewRetry] = useState(0)
  const repositoryContextRetryKeyRef = useRef('')
  useEffect(() => {
    let cancelled = false
    if (!completedTurnKey || !workspaceDirectory) return

    void getVcsCommitStatus(session.id, 'git', {
      includeLineStats: true,
      requestId: `chat-summary:${session.id}:${completedTurnKey}:${repositoryReviewRetry}`,
      comparisonRef: repositoryComparisonRef,
      reportFailure: true,
    }).then((status) => {
      if (cancelled) return
      // A read refused because the workspace or host changed under it is stale, not a failure: read once more per
      // completed turn, and drop a repeat silently so the race never shows as an error or loops.
      if (status?.contextChanged) {
        if (repositoryContextRetryKeyRef.current === completedTurnKey) {
          // Rows or an error from before the change would read as current; clear them rather than keep them.
          setRepositoryReview(session.id, null)
          return
        }
        repositoryContextRetryKeyRef.current = completedTurnKey
        setRepositoryReviewRetry((count) => count + 1)
        return
      }
      // Any read failure, including a lost remote connection, is shown as such, never as whole-workspace rows.
      setRepositoryReview(session.id, status?.error ? { ...status, changedFiles: [] }
        : status?.available && status.changedFiles.length > 0 ? status : null)
    })
    return () => { cancelled = true }
  }, [completedTurnKey, getVcsCommitStatus, repositoryComparisonRef, repositoryReviewRetry, session.id, workspaceDirectory])
  const repositoryBaselineMissing = repositoryChanges?.baselineUnavailable === true
  useEffect(() => {
    let cancelled = false
    if (!workspaceDirectory) return
    // One light read per chat/workspace open (no polling): feeds the composer's repository branch. An SSH chat's read
    // runs natively through its host's runner, off the UI thread, so a fresh SSH chat shows its branch too.
    void getVcsCommitStatus(session.id, 'git', { includeLineStats: false, contextOnly: true, requestId: `composer-branch:${composerBranchScope}` }).then((status) => {
      if (cancelled) return
      // Native refuses this read while the chat's SVN switch runs; the branch control stays, to show and stop it.
      const switching = status ? undefined : runningSvnSwitch(session.id)
      setComposerVcsBranch({ scope: composerBranchScope, status: switching ? { available: true, activeVcsType: 'svn', branchOrRevision: switching.revision } : status })
    })
    return () => { cancelled = true }
  }, [composerBranchScope, getVcsCommitStatus, session.id, vcsFollowKey, workspaceDirectory])
  const handleBranchSwitched = (branch: string, vcsType: 'git' | 'svn' = 'git') => {
    setComposerVcsBranch({ scope: composerBranchScope, status: { available: true, activeVcsType: vcsType, branchOrRevision: branch } })
    void getVcsCommitStatus(session.id, vcsType, { includeLineStats: false, contextOnly: true, requestId: `composer-branch:${composerBranchScope}` }).then((status) => {
      if (status?.available && status.activeVcsType === vcsType) setComposerVcsBranch({ scope: composerBranchScope, status })
    })
  }
  // Native creates a pending branch on the first send; refresh the composer's own read once it lands.
  const pendingBranchRef = useRef(session.pendingGitBranch)
  useEffect(() => {
    if (pendingBranchRef.current && !session.pendingGitBranch && session.workspaceBranchName) handleBranchSwitched(session.workspaceBranchName)
    pendingBranchRef.current = session.pendingGitBranch
  })
  const sideBusyRef = useRef(false)
  const [sideBusy, setSideBusy] = useState(false)
  // A main chat keeps at most one live side chat; reopening it is a local switch,
  // so it never re-copies the parent context through the backend.
  const liveSideChatId = useListedSessions((sessions) => session.temporaryParentChatId ? undefined : sessions.find((candidate) => candidate.temporaryParentChatId === session.id && !candidate.sideCleanupRequested)?.id, [session.id, session.temporaryParentChatId])
  const showChatInPane = (id: string) => {
    if (useAppStore.getState().activeSessionId !== session.id) return
    assignChatToPane(id, readChatGridLayout().activeLeafId)
    useAppStore.getState().setActiveSession(id)
  }
  const navigateSide = async (action: 'open' | 'return' | 'dismiss' = 'open') => {
    const focusedAtStart = document.activeElement
    const show = (id: string) => {
      // One task for the switch and the focus, so no keystroke lands in the outgoing composer in between.
      flushSync(() => showChatInPane(id))
      requestChatInputFocus(id, focusedAtStart, useAppStore.getState().activeSessionId)
    }
    if (action === 'open' && liveSideChatId) { show(liveSideChatId); return }
    if (action === 'return') { if (session.temporaryParentChatId) show(session.temporaryParentChatId); return }
    if (sideBusyRef.current) return
    const draftWasEmpty = !draftStore.get().text
    sideBusyRef.current = true
    setSideBusy(true)
    try {
      const dismiss = action === 'dismiss'
      const response = await sendToCEF<{ chatId?: string; parentChatId?: string }>({ action: dismiss ? 'dismissSideChat' : 'createSideChat', payload: { chatId: session.id }, requestId: createRequestId('side') })
      if (!response.ok) { setSlashNotice(noticeFor('Side chat could not be changed.', 'error', failureDetail(response.error))); return }
      const id = dismiss ? response.data?.parentChatId : response.data?.chatId
      // The reply can overtake the held state update that lists the new chat; an unlisted chat cannot stay selected.
      if (id && !sessionById(useAppStore.getState().sessions, id)) await new Promise<void>((resolve) => {
        const stop = useAppStore.subscribe((state) => {
          if (sessionById(state.sessions, id) || state.activeSessionId !== session.id) { stop(); resolve() }
        })
      })
      const typedMeanwhile = !dismiss && draftWasEmpty && useAppStore.getState().activeSessionId === session.id
        ? withoutImages(draftStore.get().text, composerAttachmentsFor(session.id), () => true) : ''
      if (id && typedMeanwhile) {
        writeChatComposerDraft(id, { text: typedMeanwhile, attachments: [] })
        setDraft('')
      }
      if (id) show(id)
    } finally { sideBusyRef.current = false; setSideBusy(false) }
  }
  useSyncExternalStore(subscribeSubagentNavigation, subagentNavigationRevision)
  const subagentParent = useAppStore(state => subagentParentFor(session, state.sessions))
  const startedBy = useAppStore(state => session.createdByChatId ? sessionById(state.sessions, session.createdByChatId) : undefined)
  const showSideChatControls = Boolean(session.temporaryParentChatId || liveSideChatId)
  // Keeps the tab row mounted while the Editing tab plays its exit.
  const editTabMounted = usePresence(editingMessageIndex !== null).mounted
  // A question the running turn waits on replaces the composer body; any other pending question (UAM control, or one
  // arriving while editing or without a composer) floats above the composer so it stays usable.
  const questionKey = pendingUserInput ? questionKeyFor(session, pendingUserInput) : ''
  const [answeredQuestionKey, setAnsweredQuestionKey] = useState('')
  // Both card forms share one answer state per question, so neither a lifecycle flip (permission, message edit) nor
  // leaving the chat resets it.
  const questionMemory = useQuestionMemory(session, pendingUserInput)
  useEffect(() => { if (!pendingUserInput) setAnsweredQuestionKey('') }, [pendingUserInput])
  const showQuestion = Boolean(pendingUserInput && !session.importedReadOnly)
  // An answer accepted from the floating card keeps that card's "Answers submitted" until native clears the question.
  const questionInComposer = showQuestion && questionKey !== answeredQuestionKey && !questionMemory?.accepted && showComposer && editingMessageIndex === null &&
    acp?.lifecycleState === 'waitingUserInput' && !pendingUserInput?.requestId.startsWith('uam-control:')
  const questionTabMounted = usePresence(questionInComposer).mounted
  const questionSubmitRef = useRef<(() => void) | null>(null)
  const [questionSubmitState, setQuestionSubmitState] = useState<QuestionSubmitState>('incomplete')
  const questionWasInComposer = useRef(false)
  useEffect(() => {
    if (questionInComposer) { questionWasInComposer.current = true; return }
    // Answering removes the focused question; give focus back to the restored composer.
    if (questionWasInComposer.current && (!document.activeElement || document.activeElement === document.body)) composerInputRef.current?.focus({ preventScroll: true })
  }, [questionInComposer])
  const isGitWorktree = session.workspaceIsolationKind === 'gitWorktree'
  // Agent or workspace work in progress; branch switching waits for it, independent of remote computer use.
  const agentWorkInProgress = Boolean(
    acp?.processing ||
    acp?.pendingPermission ||
    acp?.pendingUserInput ||
    (acp?.queuedPrompts?.length ?? 0) > 0 ||
    (acp?.pendingDirectPrompts?.length ?? 0) > 0 ||
    (acp?.unsentDirectPrompts?.length ?? 0) > 0 ||
    cli?.running
  )
  const workspaceActionsDisabled = remoteComputerUseDisabled || workspaceActionBusy || agentWorkInProgress
  const branchSwitchDisabled = workspaceActionBusy || agentWorkInProgress
  const branchSwitchDisabledReason = workspaceActionBusy
    ? 'Wait for the workspace operation to finish before switching branches.'
    : 'Wait for the agent to finish before switching branches.'
  const remoteMoveDisabled = workspaceActionBusy || !recoveryHost || recoveryHost.runnerStatus !== 'ready' ||
    session.importedReadOnly || Boolean(acp?.running || cli?.running || acp?.processing || acp?.pendingPermission ||
      acp?.pendingUserInput || (acp?.queuedPrompts?.length ?? 0) > 0 ||
      (acp?.pendingDirectPrompts?.length ?? 0) > 0 || (acp?.unsentDirectPrompts?.length ?? 0) > 0)
  const moveRemoteWorkspace = async () => {
    const destination = useAppStore.getState().folders.find((folder) => folder.id === remoteMoveFolderId)
    if (remoteMoveDisabled || !destination || destination.id === session.folderId || destination.executionHostId !== session.executionHostId) return
    const movingChatId = session.id
    setWorkspaceActionBusy(true)
    setWorkspaceFeedback(null)
    try {
      const response = await sendToCEF({ action: 'moveChatWorkspace', payload: { chatId: movingChatId, folderId: destination.id } })
      if (!mountedRef.current || currentSessionIdRef.current !== movingChatId) return
      setWorkspaceFeedback(response.ok
        ? { tone: 'success', message: 'Moved chat to the selected workspace.', detail: 'The next provider session uses the selected workspace.' }
        : { tone: 'error', message: 'The workspace move was not confirmed.', detail: failureDetail(response.error, 'Check this chat before retrying.') })
      if (response.ok) { setRemoteMoveFolderId(''); setWorkspaceMenuOpen(false) }
    } catch (error) {
      if (mountedRef.current && currentSessionIdRef.current === movingChatId) setWorkspaceFeedback({ tone: 'error', message: 'The workspace move was not confirmed.', detail: failureDetail(error, 'Check this chat before retrying.') })
    } finally {
      if (mountedRef.current) setWorkspaceActionBusy(false)
    }
  }
  const openWorkspace = async () => {
    if (!workspaceDirectory) return
    setWorkspaceFeedback(null)
    const ok = await openSessionWorkspace(session.id)
    setWorkspaceFeedback(ok
      ? { message: 'Opened workspace directory.', tone: 'success' }
      : { message: 'Could not open the workspace directory.', tone: 'error' })
  }
  const openWorkspaceEditor = async () => {
    if (!workspaceDirectory) return
    setWorkspaceFeedback(null)
    const ok = await openSessionWorkspaceEditor(session.id)
    setWorkspaceFeedback(ok
      ? { message: 'Opened workspace editor.', tone: 'success' }
      : { message: 'Could not open the workspace editor.', tone: 'error' })
  }
  const openWorkspaceTerminal = async () => {
    if (!workspaceDirectory) return
    setWorkspaceFeedback(null)
    const ok = await openSessionTerminal(session.id)
    setWorkspaceFeedback(ok
      ? { message: 'Opened terminal at workspace.', tone: 'success' }
      : { message: 'Could not open a terminal at the workspace.', tone: 'error' })
  }
  const openSelectedSubAgentSession = async () => {
    if (!selectedToolCall?.isSubAgent || !selectedToolCall.subAgentId || isManagedSubagentTool(selectedToolCall)) return
    const ok = await openSubAgentSession(session.id, selectedToolCall.subAgentId, selectedToolCall.subAgentTitle)
    if (ok) {
      setSelectedToolCallRef(null)
    }
  }
  const runWorkspaceAction = async (action: 'create' | 'discard' | 'port') => {
    if (workspaceActionsDisabled) return
    setWorkspaceFeedback(null)
    setWorkspaceActionBusy(true)
    const result =
      action === 'create'
        ? await createChatWorktree(session.id)
        : action === 'discard'
          ? await discardChatWorktreeChanges(session.id)
          : await portChatWorktreeChanges(session.id)
    setWorkspaceActionBusy(false)
    if (result.ok) {
      setRepositoryReview(session.id, null)
      const warning = result.status?.warning
      setWorkspaceFeedback(warning
        ? { message: 'Workspace action finished with a warning.', detail: warning, tone: 'warning' }
        : { message: result.message || (action === 'port' ? 'Applied chat changes and returned to the source workspace.' : 'Workspace action complete.'), tone: 'success' })
    } else {
      const reason = failureDetail(result.status?.error || result.message)
      // The alert shows only the message, and a refused Port back needs its reason to be put right.
      setWorkspaceFeedback(action === 'port'
        ? { message: `Port back did not finish. ${reason || 'Try again.'}`, tone: 'error' }
        : { message: 'Workspace action failed.', detail: reason, tone: 'error' })
    }
  }
  const rollbackLatestTurn = async () => {
    if (workspaceActionsDisabled || latestAssistantMessageIndex < 0) return
    setWorkspaceFeedback(null)
    setWorkspaceActionBusy(true)
    const preview = await previewChatTurnRollback(session.id, latestAssistantMessageIndex + historyStartIndex)
    if (!preview) {
      setWorkspaceActionBusy(false)
      setWorkspaceFeedback({ message: 'This turn can no longer be rolled back safely.', tone: 'error' })
      return
    }
    setWorkspaceActionBusy(false)
    setRollbackConfirmation({
      messageIndex: latestAssistantMessageIndex + historyStartIndex,
      diff: preview.diff,
      diffKeepingCommits: preview.diffKeepingCommits ?? '',
      commits: preview.commits ?? [],
      commitCount: preview.commitCount ?? preview.commits?.length ?? 0,
      undoBlocked: preview.undoCommitsBlocked ?? '',
      undoCommits: !preview.undoCommitsBlocked && useAppStore.getState().gitRollbackUndoCommits,
      reachesTurnStart: preview.reachesTurnStart ?? false,
    })
  }
  const confirmLatestTurnRollback = async () => {
    if (!rollbackConfirmation) return
    const { messageIndex, commits, undoCommits } = rollbackConfirmation
    setRollbackConfirmation(null)
    setWorkspaceActionBusy(true)
    const result = await rollbackChatTurn(session.id, messageIndex, commits.length > 0 && undoCommits)
    setWorkspaceActionBusy(false)
    if (!result) {
      setWorkspaceFeedback({ message: 'Rollback failed.', detail: 'Any later or uncommitted work was left untouched.', tone: 'error' })
      return
    }
    setRepositoryReview(session.id, null)
    setWorkspaceFeedback({ message: result.message || 'Rolled back the isolated workspace.', tone: 'success' })
  }
  const currentProviderId = session.providerId || acp?.providerId || DEFAULT_PROVIDER_ID
  const providerSupported = providers.some((candidate) => candidate.id === currentProviderId)
  const currentProvider = useMemo<Provider>(
    () =>
      providers.find((candidate) => candidate.id === currentProviderId) ?? fallbackProviderForId(currentProviderId),
    [currentProviderId, providers]
  )
  const providerAcp = acp?.providerId === currentProviderId ? acp : undefined
  const manualCompactionAvailable = Boolean(providerSupported && currentProvider.supportsStructured && !cli?.running
    && isCefContext() && manualCompactionForChat(session, providerAcp))
  const providerRuntime = cli?.running ? cli : providerAcp
  const providerVariants = useMemo(
    () => providerConfigVariantOptions(providerAcp, currentProviderId, session.providerOptionChoices),
    [providerAcp, currentProviderId, session.providerOptionChoices]
  )
  const currentProviderName = providerShortName(currentProvider, currentProviderId)
  const providerHandoffTarget = providers.find((candidate) => candidate.id === providerHandoffTargetId)
  const providerHandoffTargetName = providerHandoffTarget
    ? providerShortName(providerHandoffTarget, providerHandoffTarget.id)
    : ''
  const providerHandoffReadiness = providerHandoffTarget
    ? [...cliVersionManager.providers, ...(cliVersionManager.remoteProviders ?? [])].find((candidate) => candidate.providerId === providerHandoffTarget.id && (candidate.executionHostId || 'local') === (session.executionHostId || 'local'))
    : undefined
  // A failed or timed-out check says nothing about whether the CLI runs; native reports a confirmed-missing CLI with no checkError.
  const providerHandoffCheckFailed = providerHandoffReadiness?.status === 'unavailable' && Boolean(providerHandoffReadiness.checkError)
  const providerHandoffMissing = providerHandoffReadiness?.status === 'unavailable' && !providerHandoffCheckFailed
  const providerHandoffBlocked = providerHandoffReadiness?.status === 'checking' ||
    providerHandoffReadiness?.status === 'installing' ||
    providerHandoffReadiness?.status === 'known-incompatible' ||
    providerHandoffMissing
  const providerHandoffBlockedReason = providerHandoffMissing
    ? missingCliMessage(providerHandoffTargetName)
    : providerHandoffBlocked
      ? providerHandoffReadiness?.message || `${providerHandoffTargetName} cannot start structured chats right now.`
      : ''
  const providerHandoffVersionNote = providerHandoffCheckFailed ? `${providerHandoffReadiness?.checkError} Check Settings > CLI Version.` : ''
  // Native launches a saved Gemini level as Default while the local version is unknown; the saved level stays.
  const geminiThinkingUnverified = normalizeCliProviderIdAlias(currentProviderId) === GEMINI_CLI_PROVIDER_ID && Boolean(session.reasoningEffort) && (session.executionHostId || 'local') === 'local' &&
    Boolean(cliVersionManager.providers.find((candidate) => candidate.providerId === GEMINI_CLI_PROVIDER_ID && (candidate.executionHostId || 'local') === 'local')?.checkError)
  const errorProviderId = acp?.providerId || currentProviderId
  const errorProvider = providers.find((candidate) => candidate.id === errorProviderId) ?? fallbackProviderForId(errorProviderId)
  const currentErrorTitle = `Universal Agent Manager · ${providerShortName(errorProvider, errorProviderId)} ${providerRuntimeLabel(errorProvider, acp)} error`
  // Desktop only: the phone has no confirmation for an override that can leave a process running on the host.
  const remoteStopForceAvailable = Boolean(acp?.remoteStopForceAvailable)
  // The status line at the end of the transcript reports this wait; the refused turn's error would only repeat it.
  const waitingForLimit = acp?.lifecycleState === 'waiting_quota'
  const currentAcpError = acp?.promptActionError?.message || (waitingForLimit ? '' : acp?.lastError) || (remoteStopForceAvailable ? 'Remote stop could not be confirmed.' : '')
  const currentAcpErrorKey = acp?.promptActionError ? `${session.id}:prompt:${acp.promptActionError.id}` : currentAcpError ? `${session.id}:${currentAcpError}` : ''
  const stoppedStatusLabel = acp && !acp.running && !currentAcpError && acp.lastStopReason &&
    !messages.some((message) => message.stopReason === acp.lastStopReason)
    ? stoppedResponseLabel(acp.lastStopReason, acp.lastStopReason !== 'timeout' && acp.lastStopReason !== 'provider-update')
    : ''
  // A timeout stop is a transcript status notice with its own recovery action, not a raw composer error.
  const timeoutStop = acp?.timeoutStop && currentAcpError && !acp.promptActionError ? acp.timeoutStop : undefined
  // While the stop's cancel is still settling, the turn is not yet restartable.
  const timeoutStopShown = Boolean(timeoutStop) && !acp?.processing && currentAcpErrorKey !== dismissedAcpErrorKey
  const queueHeld = Boolean(acp?.queueHeld && acp.queuedPrompts?.length)
  const liveDividerOpen = Boolean(acp?.compacting) || isWaitingOnSubagents(acp) || waitingForLimit || Boolean(stoppedStatusLabel) || timeoutStopShown
  useEffect(() => {
    // Live dividers sit at the end of the transcript; bring them into view as a new message would.
    if (liveDividerOpen && isNearBottomRef.current) showTranscriptEnd()
  }, [liveDividerOpen])
  const slashNoticeTone: ComposerNoticeTone = slashNotice?.tone ?? 'success'
  useEffect(() => {
    if (!slashNotice) return
    // The notice is the first sentence; any further fixed wording (the next step) is its detail.
    const split = firstSentence(slashNotice.message)
    const detail = [split.detail, slashNotice.detail ?? ''].filter(Boolean).join(' ')
    if (slashNotice.tone === 'error') reportAppFailure(split.message, detail)
    else reportAppNotice(split.message, slashNotice.tone === 'warning' ? 'warning' : slashNotice.tone === 'info' ? 'info' : 'success', { detail })
  }, [slashNotice])
  const unsupportedProviderMessage = providerSupported
    ? ''
    : `${currentProviderName} is not available in this app. Switch this chat to ${providerMetadataForId(DEFAULT_PROVIDER_ID).name} to continue.`
  const canDeleteUnsentReceipt = !acp?.processing && !(acp?.pendingDirectPrompts?.length) && !acp?.pendingPermission && !acp?.pendingUserInput && !cli?.processing && cli?.turnState !== 'busy' && ['ready', 'stopped', 'error', 'waiting_quota'].includes(acp?.lifecycleState ?? 'stopped')
  const canManageUnsent = !acp?.processing && !(acp?.queuedPrompts?.length) && !(acp?.pendingDirectPrompts?.length) && !acp?.pendingPermission && !acp?.pendingUserInput && !cli?.processing && cli?.turnState !== 'busy'
  const canChangeProvider = canManageUnsent && !(acp?.unsentDirectPrompts?.length)
  const providerLockReason = providerSwitchLockReason(acp, cli)
  const editedRow = editingMessageIndex === null ? undefined : messages[editingMessageIndex - historyStartIndex]
  const anchoredEdit = editingMessageSource.kind === 'unsent' ? editingMessageSource : editingMessageSource.recovered
  const editOwnerMatches = !anchoredEdit || (anchoredEdit.owner.id === session.id &&
    anchoredEdit.owner.providerId === session.providerId && anchoredEdit.owner.executionHostId === session.executionHostId &&
    anchoredEdit.owner.createdAt.getTime() === session.createdAt.getTime())
  const staleRecoveredBranch = editingMessageSource.kind === 'branch' && editingMessageSource.recovered &&
    (!editOwnerMatches || editedRow !== editingMessageSource.recovered.message || session.messagesDigest !== editingMessageSource.recovered.witness.messagesDigest)
  const staleUnsentEditor = editingMessageIndex !== null && (Boolean(staleRecoveredBranch) || (editingMessageSource.kind === 'unsent' &&
    (!editOwnerMatches || editedRow !== editingMessageSource.message || !acp?.editableUnsentMessageIndices?.includes(editingMessageIndex) ||
      !acp?.unsentMessageIndices?.includes(editingMessageIndex))))
  // Rebinding requires the original authored identity and context, never matching text/position alone.
  const refreshedEditMatches = editOwnerMatches && anchoredEdit && editedRow?.role === 'user' &&
    Boolean(editedRow.nativeInputId) && editedRow.nativeInputId === anchoredEdit.message.nativeInputId &&
    editedRow.nativeMessageIndex === editingMessageIndex && editedRow.content === anchoredEdit.message.content &&
    editedRow.providerId === anchoredEdit.message.providerId && !editedRow.acpPromptDiscarded &&
    attachmentsEquivalent(editedRow.attachments ?? [], anchoredEdit.message.attachments ?? [])
  const canRebindUnsentEdit = staleUnsentEditor && refreshedEditMatches && canChangeProvider && !session.importedReadOnly &&
    editingMessageIndex !== null && acp?.editableUnsentMessageIndices?.includes(editingMessageIndex) &&
    acp?.unsentMessageIndices?.includes(editingMessageIndex) && editedRow?.acpPromptNotSent
  const canBranchRefreshedEdit = staleUnsentEditor && refreshedEditMatches && canChangeProvider && !session.importedReadOnly &&
    editingMessageIndex !== null && session.messagesDigest?.length === 16 && !editedRow?.acpPromptNotSent && !acp?.unsentMessageIndices?.includes(editingMessageIndex)
  const editNoticeId = useRef(`message-edit-paused-${session.id}-${Math.random().toString(36).slice(2)}`).current
  const editRecoveryAction = useRef<(() => void) | null>(null)
  editRecoveryAction.current = canRebindUnsentEdit ? () => {
    if (editedRow) { setEditingMessageSource({ kind: 'unsent', message: editedRow, owner: session }); setMessageBranchError('') }
  } : canBranchRefreshedEdit ? () => {
    if (!editedRow?.nativeInputId || !session.messagesDigest || !session.providerId) return
    setEditingMessageSource({ kind: 'branch', hadMarkdownStoreAttachments: Boolean(editedRow.attachments?.some(attachment => attachment.type === 'markdown-store')),
      recovered: { message: editedRow, owner: session, witness: { messagesDigest: session.messagesDigest,
        nativeInputId: editedRow.nativeInputId, providerId: session.providerId, executionHostId: session.executionHostId ?? 'local' } } })
    setMessageBranchError('')
  } : null
  useEffect(() => {
    if (!staleUnsentEditor || branchingMessageIndex !== null) { resolveAppNotice(editNoticeId); return }
    reportAppNotice('Message changed. Editing paused. Your edit and selected context are kept.', 'warning', {
      id: editNoticeId,
      detail: canBranchRefreshedEdit ? 'Saving in a new branch preserves the original chat.' : 'Wait for recovery, or cancel to return to your follow-up draft.',
      actions: canRebindUnsentEdit || canBranchRefreshedEdit ? [{ label: canRebindUnsentEdit ? 'Use refreshed message' : 'Edit in a new branch', run: () => { editRecoveryAction.current?.() } }] : [],
    })
  }, [staleUnsentEditor, branchingMessageIndex, canRebindUnsentEdit, canBranchRefreshedEdit, editNoticeId])
  useEffect(() => () => { editRecoveryAction.current = null; resolveAppNotice(editNoticeId) }, [editNoticeId])
  // An edit can keep only the skills the message already carried, so only those draw as pills while editing.
  const editingSkillEntries = useMemo(() => markdownStoreEntries.filter((entry) => editingMessageAttachments.some((attachment) =>
    attachment.type === 'markdown-store' && sameSkillPath(entry.filePath, attachment.path ?? attachment.id))), [markdownStoreEntries, editingMessageAttachments])
  // Skills the original text wrote inline leave with their token, so the edit row shows no chip for them.
  const inlineEditingSkillIds = useMemo(() => new Set(editingMessageAttachments.filter((attachment) => attachment.type === 'markdown-store' &&
    retainedSkillFiles([attachment], markdownStoreEntries, editingOriginalText, '').length === 0).map((attachment) => attachment.id)),
  [editingMessageAttachments, markdownStoreEntries, editingOriginalText])
  const editingImages = useMemo(() => editingMessageAttachments.filter(isImageAttachment).map((attachment) => ({ ...attachment, status: 'ready' as const })), [editingMessageAttachments])
  const placedEditingImageIds = useMemo(() => new Set(placedImages(editingMessageText, editingImages).map((place) => place.id)), [editingMessageText, editingImages])
  const canSaveEdit = !staleUnsentEditor && branchingMessageIndex === null && canChangeProvider && (editingMessageText.trim().length > 0 || editingMessageAttachments.length > 0)
  const unsentActionsDisabled = session.importedReadOnly || !canManageUnsent || branchingMessageIndex !== null || editingMessageIndex !== null
  const unsentReceiptDeleteDisabled = session.importedReadOnly || !canDeleteUnsentReceipt || branchingMessageIndex !== null || editingMessageIndex !== null
  const removeUnsent = async (index: number, receipt?: { id: string; revision: number }) => {
    if (session.importedReadOnly || (receipt ? !canDeleteUnsentReceipt : !canManageUnsent) || branchingMessageIndex !== null || editingMessageIndex !== null) return false
    const alias = receipt ? outgoingPresentation.byReceiptId.get(receipt.id) : outgoingPresentation.byLoadedIndex.get(index - historyStartIndex)
    const captured = alias && readOutgoingAttempts(outgoingScopeKey).find((attempt) => attempt.key === alias.key)
    const observed = useAppStore.getState()
    const observedMessages = observed.messages[session.id]
    const observedBinding = observed.acpBindingBySessionId[session.id]
    const removed = receipt ? await removeQueuedAcpPrompt(session.id, 0, receipt)
      : await discardUnsentMessage(session.id, index, messages[index - historyStartIndex]?.id ?? '')
    const state = useAppStore.getState()
    const current = captured && readOutgoingAttempts(outgoingScopeKey).find((attempt) => attempt.key === captured.key)
    const currentBinding = state.acpBindingBySessionId[session.id]
    const receiptChanged = receipt && [...(currentBinding?.pendingDirectPrompts ?? []), ...(currentBinding?.unsentDirectPrompts ?? []), ...(currentBinding?.queuedPrompts ?? [])]
      .some((prompt) => prompt.id === receipt.id && prompt.revision !== receipt.revision)
    const receiptLists = (binding: typeof observedBinding) => [...(binding?.pendingDirectPrompts ?? []), ...(binding?.unsentDirectPrompts ?? []), ...(binding?.queuedPrompts ?? [])]
    const withoutTargetReceipt = (binding: typeof observedBinding) => ({ ...binding,
      pendingDirectPrompts: (binding?.pendingDirectPrompts ?? []).filter((prompt) => !receipt || prompt.id !== receipt.id || prompt.revision !== receipt.revision),
      unsentDirectPrompts: (binding?.unsentDirectPrompts ?? []).filter((prompt) => !receipt || prompt.id !== receipt.id || prompt.revision !== receipt.revision),
      queuedPrompts: (binding?.queuedPrompts ?? []).filter((prompt) => !receipt || prompt.id !== receipt.id || prompt.revision !== receipt.revision),
    })
    const onlyExactReceiptRemoved = receipt && receiptLists(observedBinding).filter((prompt) => prompt.id === receipt.id && prompt.revision === receipt.revision).length === 1 &&
      !receiptLists(currentBinding).some((prompt) => prompt.id === receipt.id) &&
      JSON.stringify(withoutTargetReceipt(observedBinding)) === JSON.stringify(withoutTargetReceipt(currentBinding))
    const currentRows = state.messages[session.id]
    const observedIndex = index - historyStartIndex
    const observedRow = observedMessages?.[observedIndex]
    const currentRow = currentRows?.[observedIndex]
    const onlyExactNativeDiscarded = !receipt && captured?.binding?.kind === 'native' &&
      captured.binding.nativeIndex === index && captured.binding.messageId === observedRow?.id &&
      observedRow?.role === 'user' && observedRow.acpPromptNotSent === true && observedRow.acpPromptDiscarded !== true &&
      currentRow?.acpPromptDiscarded === true && currentRows?.length === observedMessages?.length &&
      observedMessages?.every((row, rowIndex) => rowIndex === observedIndex || currentRows?.[rowIndex] === row) &&
      [...new Set([...Object.keys(observedRow), ...Object.keys(currentRow)])].every((key) =>
        key === 'acpPromptDiscarded' || Object.is(observedRow[key as keyof Message], currentRow[key as keyof Message]))
    // The existing discard action changes exactly its captured row's discarded flag on guarded success.
    // All other row objects/fields must remain identical; neither trimming nor absence proves removal.
    // A receipt-only removal push may precede this exact guarded success. Absence alone never settles the
    // action, and every other field/carrier must remain unchanged; no push-causality or delivery inference.
    // A stale callback, remount, new birth, revised receipt or changed alias cannot settle a display record.
    if (removed === true && captured?.actionCorrelationId && current === captured && !receiptChanged && (currentRows === observedMessages || onlyExactNativeDiscarded) &&
        (currentBinding === observedBinding || onlyExactReceiptRemoved) && mountedRef.current &&
        currentSessionIdRef.current === session.id && state.sessions.find((chat) => chat.id === session.id)?.createdAt.getTime() === session.createdAt.getTime())
      updateOutgoingAttempts(outgoingScopeKey, new Map([[captured.key, { retired: true, binding: undefined }]]))
    return removed
  }
  const retryUnsentReceipt = async (receipt: { id: string; revision: number }) => {
    if (session.importedReadOnly || !canDeleteUnsentReceipt || branchingMessageIndex !== null || editingMessageIndex !== null) return false
    return retryUnsentAcpPrompt(session.id, receipt)
  }
  // Raise the turn timeout, then re-deliver the same user message in place (never a duplicate row).
  // A next turn on a running OpenCode process relaunches it so the new limit applies.
  const lastUserMessageIndex = (chatMessages: Message[]) => {
    let lastUser = chatMessages.length - 1
    while (lastUser >= 0 && chatMessages[lastUser].role !== 'user') lastUser -= 1
    return lastUser
  }
  // A loop stop usually follows output, so Restart re-runs the message in a new branch chat; the label says so.
  const loopRestartsInNewChat = timeoutStop?.kind === 'loop' && !canRetryMessageInPlace(messages, lastUserMessageIndex(messages))
  const restartLoopedTurn = async (): Promise<TimeoutRestartOutcome | undefined> => {
    const lastUser = lastUserMessageIndex(useAppStore.getState().messages[session.id] ?? [])
    if (lastUser < 0) return { tone: 'error', message: 'There is no message to restart from.' }
    await createMessageBranch(lastUser + historyStartIndex)
    return undefined
  }
  const restartTimedOutTurn = async (): Promise<TimeoutRestartOutcome | undefined> => {
    // Decide whether an in-place restart is possible before any side effect.
    const chatMessages = useAppStore.getState().messages[session.id] ?? []
    const lastUser = lastUserMessageIndex(chatMessages)
    // Messages waiting behind the stopped turn go on from it, so they are resumed instead of sending its own message again.
    const queue = acp?.queueHeld ? acp.queuedPrompts ?? [] : []
    const retryable = queue.length > 0 || (lastUser >= 0 && canRetryMessageInPlace(chatMessages, lastUser))
    // A tool-call limit stop raises that limit; any other owned timeout raises the turn timeout.
    const toolLimit = timeoutStop?.kind === 'tool'
    const previous = useAppStore.getState()[toolLimit ? 'toolCallTimeoutSeconds' : 'activeTurnInactivityTimeoutSeconds']
    const outcome = await restartWithRaisedTimeout({
      previous,
      raised: Math.min(MAX_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS, previous + TIMEOUT_RESTART_STEP_SECONDS),
      retryable,
      saveTimeout: (seconds) => setMemorySettings(toolLimit ? { toolCallTimeoutSeconds: seconds } : { activeTurnInactivityTimeoutSeconds: seconds }),
      retry: async () => queue.length === 0
        ? retryFailedMessage(session.id, lastUser + historyStartIndex)
        : resumeQueuedAcpPrompts(session.id, queue.map((prompt) => ({ id: prompt.id!, revision: prompt.revision! })))
          .then((ok) => ({ ok, error: 'The queue may have changed.' }), (error) => ({ ok: false, error: failureDetail(error) })),
      limitName: toolLimit ? 'Tool call limit' : 'Timeout',
    })
    if (outcome?.tone === 'error') return outcome
    // The turn or its queue goes on, or only a new message continues it: the notice has nothing left to offer.
    setDismissedAcpErrorKey(currentAcpErrorKey)
    if (!outcome) return undefined
    reportAppNotice(outcome.message, 'info')
    composerInputRef.current?.focus({ preventScroll: true })
    return undefined
  }
  const retryUnsent = async (index: number) => {
    if (session.importedReadOnly || !canChangeProvider || branchingMessageIndex !== null || editingMessageIndex !== null) return false
    const generation = ++messageBranchGenerationRef.current
    const ownsFeedback = () => mountedRef.current && currentSessionIdRef.current === session.id && messageBranchGenerationRef.current === generation
    setBranchingMessageIndex(index)
    setMessageBranchError('')
    try {
      const result = await retryFailedMessage(session.id, index)
      if (!result.ok) throw new Error(result.error || 'Could not retry the failed message.')
      return true
    } finally {
      if (ownsFeedback()) setBranchingMessageIndex(null)
    }
  }
  const saveEditedUnsentMessage = async () => {
    if (editingMessageSource.kind !== 'unsent' || editingMessageIndex === null || unsentEditInFlightRef.current !== null) return
    const generation = ++messageBranchGenerationRef.current
    unsentEditInFlightRef.current = generation
    const ownsFeedback = () => mountedRef.current && currentSessionIdRef.current === session.id && messageBranchGenerationRef.current === generation
    setBranchingMessageIndex(editingMessageIndex)
    setMessageBranchError('')
    try {
      const keptSkills = new Set(retainedSkillFiles(editingMessageAttachments.filter((attachment) => attachment.type === 'markdown-store'),
        useAppStore.getState().markdownStoreEntries, editingOriginalText, editingMessageText))
      const result = await editUnsentMessage(session.id, editingMessageIndex, editingMessageSource.message, editingMessageText,
        editingMessageAttachments.filter((attachment) => attachment.type !== 'markdown-store' || keptSkills.has(attachment.id)))
      if (!ownsFeedback()) return
      if (!result.ok) {
        setMessageBranchError(result.error || 'Could not save the unsent message. Your edit is kept.')
        return
      }
      setEditingMessageIndex(null)
      setEditingMessageText('')
      setEditingMessageAttachments([])
      setEditingMessageSource({ kind: 'branch' })
    } catch {
      if (ownsFeedback()) setMessageBranchError('Could not save the unsent message. Your edit is kept; check the chat before retrying.')
    } finally {
      if (unsentEditInFlightRef.current === generation) unsentEditInFlightRef.current = null
      if (ownsFeedback()) {
        setBranchingMessageIndex(null)
        window.requestAnimationFrame(() => {
          if (ownsFeedback()) composerInputRef.current?.focus()
        })
      }
    }
  }
  const createMessageBranch = useCallback(async (messageIndex: number, content?: string, retainedAttachmentIds?: string[], retainedMarkdownStoreFiles?: string[], sourceWitness?: MessageBranchWitness) => {
    const generation = ++messageBranchGenerationRef.current
    const ownsFeedback = () => mountedRef.current && currentSessionIdRef.current === session.id && messageBranchGenerationRef.current === generation
    setBranchingMessageIndex(messageIndex)
    setMessageBranchError('')
    const chatMessages = useAppStore.getState().messages[session.id] ?? []
    if (content === undefined && canRetryMessageInPlace(chatMessages, messageIndex - historyStartIndex)) {
      try {
        const result = await retryFailedMessage(session.id, messageIndex)
        if (ownsFeedback() && !result.ok) setMessageBranchError(result.error || 'Could not retry the failed message.')
      } catch {
        if (ownsFeedback()) setMessageBranchError('Could not retry the failed message. Check the chat before trying again.')
      } finally {
        if (ownsFeedback()) setBranchingMessageIndex(null)
      }
      return
    }
    let branchId: string | null = null
    let branchError = 'Could not create the message branch.'
    try {
      branchId = sourceWitness !== undefined
        ? await branchFromMessage(session.id, messageIndex, content, retainedAttachmentIds, retainedMarkdownStoreFiles, sourceWitness)
        : retainedMarkdownStoreFiles !== undefined
        ? await branchFromMessage(session.id, messageIndex, content, retainedAttachmentIds, retainedMarkdownStoreFiles)
        : retainedAttachmentIds === undefined
          ? await branchFromMessage(session.id, messageIndex, content)
          : await branchFromMessage(session.id, messageIndex, content, retainedAttachmentIds)
    } catch (error) {
      if (error instanceof Error && error.message.trim()) branchError = error.message
    }
    if (!ownsFeedback()) return
    setBranchingMessageIndex(null)
    if (!branchId) {
      setMessageBranchError(branchError)
      return
    }
    setEditingMessageIndex(null)
    setEditingMessageText('')
  }, [branchFromMessage, historyStartIndex, retryFailedMessage, session.id])
  const beginEditingMessage = useCallback((messageIndex: number, content: string) => {
    messageBranchGenerationRef.current += 1
    setBranchingMessageIndex(null)
    setEditingMessageIndex(messageIndex)
    setEditingMessageText(content)
    setEditingOriginalText(content)
    const message = useAppStore.getState().messages[session.id]?.[messageIndex - historyStartIndex]
    setEditingMessageSource({ kind: 'branch', hadMarkdownStoreAttachments: Boolean(message?.attachments?.some((attachment) => attachment.type === 'markdown-store')) })
    setEditingMessageAttachments([...(message?.attachments ?? [])])
    setEditingOriginalAttachments([...(message?.attachments ?? [])])
    setMessageBranchError('')
    composerInputRef.current?.focus()
  }, [session.id, historyStartIndex])
  const beginEditingUnsentMessage = useCallback((messageIndex: number, content: string) => {
    // Anchor the row/resources that produced this rendered action, never a newer same-ID store row.
    const message = messages[messageIndex - historyStartIndex]
    if (!message) return
    messageBranchGenerationRef.current += 1
    setBranchingMessageIndex(null)
    setEditingMessageIndex(messageIndex)
    setEditingMessageSource({ kind: 'unsent', message, owner: session })
    setEditingMessageText(content)
    setEditingOriginalText(content)
    setEditingMessageAttachments([...(message.attachments ?? [])])
    setEditingOriginalAttachments([...(message.attachments ?? [])])
    setMessageBranchError('')
    composerInputRef.current?.focus()
  }, [historyStartIndex, messages, session.id])
  const removeEditingAttachment = useCallback((id: string, markdownStore: boolean) => {
    setEditingMessageAttachments((current) => current.filter((attachment) => attachment.id !== id || (attachment.type === 'markdown-store') !== markdownStore))
  }, [])
  const cancelEditingMessage = useCallback(() => {
    messageBranchGenerationRef.current += 1
    setEditingMessageIndex(null)
    setBranchingMessageIndex(null)
  }, [])
  const [branchMotion, setBranchMotion] = useState<{ phase: MessageMotionPhase; anchor: number; sessionId: string } | null>(null)
  const branchMotionTimer = useRef(0)
  useEffect(() => () => window.clearTimeout(branchMotionTimer.current), [])
  const selectMessageBranch = useCallback((parentId: string, messageIndex: number, branchId: string, direction: 'next' | 'prev' = 'next') => {
    // Switch at once so each click steps from the branch on screen; the swipe only decorates the arriving rows.
    setPreferredBranch(parentId, messageIndex, branchId)
    setActiveSession(branchId)
    window.clearTimeout(branchMotionTimer.current)
    if (!motionAllowed()) { setBranchMotion(null); return }
    setBranchMotion({ phase: `in-${direction}`, anchor: messageIndex, sessionId: branchId })
    branchMotionTimer.current = window.setTimeout(() => setBranchMotion(null), scaledMs(180))
  }, [setActiveSession])
  const messageListRef = useRef<HTMLDivElement>(null)
  // A swipe belongs to the branch it switched to; picking another chat mid-swipe does not animate that chat.
  const activeBranchMotion = branchMotion?.sessionId === session.id ? branchMotion : null
  const messageMotion = messageMotionPhase({ branch: activeBranchMotion?.phase ?? null, editing: editingMessageIndex !== null && editingMessageSource.kind === 'branch',
    saving: branchingMessageIndex !== null && branchingMessageIndex === editingMessageIndex })
  const messageMotionAnchor = activeBranchMotion?.anchor ?? (messageMotion ? editingMessageIndex : null)
  const selectPersistedTool = useCallback((messageId: string, toolId: string) => {
    setSelectedToolCallRef({ id: toolId, messageId })
  }, [])
  const dictationActive = dictationState !== 'idle'
  const canSend = useMemo(
    () => editingMessageIndex === null && providerSupported && !session.importedReadOnly && (draftHasText || composerAttachments.length > 0) && !submitting && !goalSubmitting && !referenceCaptureLoading && !composerAttachments.some((attachment) => attachment.status !== 'ready'),
    [editingMessageIndex, providerSupported, session.importedReadOnly, draftHasText, submitting, goalSubmitting, referenceCaptureLoading, composerAttachments]
  )
  const dictationAvailable = isCefContext()
  submitDictatedPromptRef.current = (prompt, steerOverride) => {
    void submit(undefined, prompt, steerOverride)
  }

  const startDictation = async () => {
    if (!showComposerRef.current) return
    if (!dictationAvailable || dictationActiveRef.current) return
    const dictationId = createRequestId('dictation')
    dictationIdRef.current = dictationId
    dictationActiveRef.current = true
    dictationBaseDraftRef.current = draftStore.get().text
    dictationFinalTextRef.current = ''
    dictationInterimTextRef.current = ''
    dictationHadErrorRef.current = false
    dictationSubmitAfterStopRef.current = false
    setDictationError('')
    setDictationState('starting')

    const response = await sendToCEF<{ started: boolean }>({
      action: 'startDictation',
      payload: { locale: navigator.language || '', dictationId },
    })
    if (!dictationActiveRef.current || dictationIdRef.current !== dictationId) return
    if (!response.ok) {
      dictationActiveRef.current = false
      setDictationState('idle')
      setDictationError(response.error || 'Failed to start dictation.')
      return
    }
    setDictationState('listening')
  }

  async function stopDictation(submitAfterStop: false | { steerOverride?: boolean } = false) {
    if (!dictationActiveRef.current) return
	dictationSubmitAfterStopRef.current = submitAfterStop
    setDictationState('stopping')
    const dictationId = dictationIdRef.current
    const response = await sendToCEF<{ stopped: boolean }>({ action: 'stopDictation', payload: { dictationId: dictationIdRef.current } })
    if (!response.ok && dictationActiveRef.current && dictationIdRef.current === dictationId) {
	  dictationSubmitAfterStopRef.current = false
      setDictationState('listening')
      setDictationError(response.error || 'Failed to stop dictation.')
    }
  }

  function dismissDictationError() {
    const wasActive = dictationActiveRef.current
    dictationActiveRef.current = false
    dictationSubmitAfterStopRef.current = false
    setDictationState('idle')
    setDictationError('')
    if (wasActive) void sendToCEF({ action: 'stopDictation', payload: { dictationId: dictationIdRef.current } })
    window.setTimeout(() => { if (showComposerRef.current) composerInputRef.current?.focus() }, 0)
  }

  useEffect(() => {
    if (!showComposer) {
      dictationSubmitAfterStopRef.current = false
      setDictationState('idle')
      return
    }
    const onDictation = (event: Event) => {
      if (!showComposerRef.current) return
      const message = (event as CustomEvent<DictationPushMessage>).detail
      if (!dictationActiveRef.current || !message || message.type !== 'dictation' || message.dictationId !== dictationIdRef.current) return

      if (message.event === 'interim') {
        dictationInterimTextRef.current = message.text
        setDraft(joinedDictationText(dictationBaseDraftRef.current, dictationFinalTextRef.current, message.text))
        return
      }
      if (message.event === 'final') {
        dictationFinalTextRef.current = joinedDictationText(dictationFinalTextRef.current, message.text, '')
        dictationInterimTextRef.current = ''
        setDraft(joinedDictationText(dictationBaseDraftRef.current, dictationFinalTextRef.current, ''))
        return
      }
      if (message.event === 'error') {
        dictationHadErrorRef.current = true
        dictationActiveRef.current = false
        dictationSubmitAfterStopRef.current = false
        setDictationError(message.message || 'Dictation failed.')
        setDictationState('idle')
        return
      }

      const prompt = joinedDictationText(
        dictationBaseDraftRef.current,
        dictationFinalTextRef.current,
        dictationInterimTextRef.current
      )
	  const submitAfterStop = dictationSubmitAfterStopRef.current
	  dictationSubmitAfterStopRef.current = false
      dictationActiveRef.current = false
      setDictationState('idle')
      setDraft(prompt)
      if (submitAfterStop && !dictationHadErrorRef.current && prompt.trim()) {
        submitDictatedPromptRef.current(prompt, submitAfterStop ? submitAfterStop.steerOverride : undefined)
      }
    }

    window.addEventListener('uam-dictation', onDictation)
    return () => {
      window.removeEventListener('uam-dictation', onDictation)
      if (dictationActiveRef.current) {
        dictationActiveRef.current = false
        void sendToCEF({ action: 'stopDictation', payload: { dictationId: dictationIdRef.current } })
      }
    }
  }, [session.id, showComposer])
  // The persisted chat setting is the choice for the next turn. ACP can still
  // report the previous idle model until that turn begins.
  const currentModelId = session.modelId || providerAcp?.currentModelId || ''
  const currentReviewerModelId = session.reviewerModelId || defaultReviewerModelId || currentModelId
  const showUnresolvedDefaultModel = !session.modelId && !providerAcp?.currentModelId
  const currentModel = modelOptionFor(buildModelOptions(providerAcp, currentModelId, currentProvider, currentProviderId, showUnresolvedDefaultModel), currentModelId)
  const currentProviderCapabilities = useMemo(
    () => providerCapabilities(currentProviderId, currentProvider),
    [currentProvider, currentProviderId]
  )
  const currentOptionsModelId = optionsModelId(currentProviderId, session.modelId ?? '', currentModel.id)
  // The commands offer what can be chosen; a saved level the model lacks shows only in the composer's menu.
  const reasoningOptions = useMemo(() => buildProviderReasoningOptions(currentProviderId, providerAcp, currentOptionsModelId, session.reasoningEffort ?? '').filter((option) => !option.disabled),
    [currentOptionsModelId, currentProviderId, providerAcp, session.reasoningEffort])
  const serviceTierExplicit = session.serviceTierExplicit ?? (session.serviceTier ?? '') !== ''
  const speedOptions = useMemo(() => currentProviderCapabilities.hasServiceTier
    ? buildCodexSpeedOptions(providerAcp, currentOptionsModelId, session.serviceTier ?? '', currentProviderId === CODEX_CLI_PROVIDER_ID)
    : [], [currentOptionsModelId, currentProviderId, currentProviderCapabilities.hasServiceTier, providerAcp, session.serviceTier])
  const currentModeId = configuredApprovalMode || session.approvalMode || providerAcp?.currentModeId || 'default'
  const providerModes = useMemo(() => providerModeOptions(currentProviderId, providerAcp, currentModeId),
    [providerAcp?.availableModes, providerAcp?.running, providerAcp?.lifecycleState, currentModeId, currentProviderId])
  const selectableUamAgents = useMemo<UamAgentSummary[]>(() => {
    const byId = new Map(catalogUamAgents.map((agent) => [agent.id, agent]))
    if (!byId.has('build')) byId.set('build', { id: 'build', description: 'Implement changes while obeying the current UAM permission policy.', builtIn: true })
    if (!byId.has('plan')) byId.set('plan', { id: 'plan', description: 'Inspect and plan under a hard read-only workspace ceiling.', builtIn: true })
    // Chat agents first, then delegate-only agents, each alphabetical.
    return [byId.get('build')!, byId.get('plan')!, ...Array.from(byId.values())
      .filter((agent) => agent.id !== 'build' && agent.id !== 'plan')
      .sort((left, right) => Number(Boolean(left.delegateOnly)) - Number(Boolean(right.delegateOnly)) || left.id.localeCompare(right.id))]
  }, [catalogUamAgents])
  const uamAgents = useMemo(() => selectableUamAgents.map((agent) => ({
    id: agent.id,
    name: uamAgentDisplayName(agent.id),
    description: [agent.permissions, agent.description].filter(Boolean).join(' · '),
    ...(agent.delegateOnly ? { delegateOnly: true } : {}),
  })), [selectableUamAgents])
  const uamAgentCycle = useMemo(
    () => buildUamAgentCycle(selectableUamAgents, favoriteUamAgentIds),
    [favoriteUamAgentIds, selectableUamAgents],
  )
  const selectedUamAgentId = configuredUamAgentId || session.uamAgentId || 'build'
  const permissionsManagedByUam = currentProviderCapabilities.structuredPermissionControl === 'uam'
  const providerHandoffTargetCapabilities = providerHandoffTarget ? providerCapabilities(providerHandoffTarget.id, providerHandoffTarget) : null
  const providerHandoffLoweredPermissionNotice = providerHandoffTargetCapabilities
    && permissionTierForProvider(session.commandSafetyTier, currentProviderCapabilities, providerHandoffTargetCapabilities) !== (session.commandSafetyTier ?? 'off')
    ? `${providerHandoffTargetCapabilities.structuredPermissionControl === 'provider' ? providerShortName(providerHandoffTarget!, providerHandoffTarget!.id) : currentProviderName} answers its own permission prompts, so this chat's ${PERMISSION_MODES.find((mode) => mode.id === permissionModeForTier(session.commandSafetyTier ?? 'off'))?.name} level changes to Default.`
    : undefined
  useEffect(() => {
    if (!isClaudeProvider(currentProvider, currentProviderId) || currentModeId !== 'plan') {
      setClaudePlanPrompt(null)
    }
    setSlashNotice(null)
  }, [currentModeId, currentProvider, currentProviderCapabilities.structuredPermissionControl, currentProviderId])
  const permissionControlsDisabled = runtimeBlocksControlChanges && !providerAcp?.pendingPermission
  const permissionModes = useMemo(
    () => permissionsManagedByUam
      ? PERMISSION_MODES.filter((mode) => mode.id !== 'acceptEdits' || currentProviderCapabilities.hasAcceptEditsMode)
      : [{ id: 'provider', name: 'Provider managed', description: 'Respond to permission prompts in the provider interface.' }],
    [currentProviderCapabilities.hasAcceptEditsMode, permissionsManagedByUam]
  )
  const selectedPermissionModeId = permissionsManagedByUam ? permissionModeForTier(session.commandSafetyTier ?? 'off') : 'provider'
  const applyPermissionMode = async (modeId: string): Promise<PermissionChangeResult> => {
    if (!providerSupported || !currentProvider.supportsStructured || !permissionsManagedByUam || permissionControlsDisabled) return { ok: false }
    if (modeId === 'default') return normalizePermissionChangeResult(await setSessionCommandSafetyTier(session.id, 'off'))
    if (modeId === 'acceptEdits') return normalizePermissionChangeResult(await setSessionCommandSafetyTier(session.id, 'acceptEdits'))
    if (modeId === 'yolo') return normalizePermissionChangeResult(await setSessionCommandSafetyTier(session.id, 'yolo'))
    if (modeId === 'aiReview') return normalizePermissionChangeResult(await setSessionCommandSafetyTier(session.id, 'aiReview'))
    return { ok: false }
  }
  const requestPermissionMode = async (modeId: string): Promise<PermissionChangeResult> => {
    if (modeId === 'yolo' && selectedPermissionModeId !== 'yolo') {
      setConfirmYolo(true)
      return { ok: false, cancelled: true }
    }
    return applyPermissionMode(modeId)
  }
  const showPermissionResult = (result: PermissionChangeResult, fallback: string) => {
    // A refused permission change names the control; the backend reason (or the fallback) is detail.
    setSlashNotice(noticeFor(result.ok || result.cancelled ? '' : 'The permission mode was not changed.', 'error', failureDetail(result.error || fallback, 'Try again.')))
  }
  const selectPermissionMode = async (modeId: string) => {
    const mode = permissionModes.find((candidate) => candidate.id === modeId)
    if (!mode) return
    const result = await requestPermissionMode(mode.id)
    showPermissionResult(result, `Failed to change permission mode to ${mode.name}.`)
  }
  const runPermissionCommand = async (rawMode?: string) => {
    setSlashIndex(0)
    setPermissionMenuOpen(false)
    if (!providerSupported || !currentProvider.supportsStructured || !permissionsManagedByUam) {
      setSlashNotice(noticeFor(`${currentProviderName} permissions are provider-managed; respond in the provider interface.`, 'warning'))
      return
    }
    if (permissionControlsDisabled) {
      setSlashNotice(noticeFor(`${currentProviderName} is still working; permissions can be changed when the current operation stops.`, 'warning'))
      return
    }

    if (!rawMode) {
      setPermissionMenuOpen(true)
      return
    }

    const normalized = rawMode.trim().toLowerCase()
    const requested = permissionModes.find((mode) =>
      mode.id.toLowerCase() === normalized || mode.name.toLowerCase().replace(/\s+/g, '-') === normalized
    )
    if (!requested) {
      setSlashNotice(noticeFor(`Unsupported permission mode "${rawMode}". Supported: ${permissionModes.map((mode) => mode.id).join(', ')}.`, 'error'))
      return
    }

    const result = await requestPermissionMode(requested.id)
    showPermissionResult(result, `Failed to change permission mode to ${requested.name}.`)
  }
  const runCodexOptionCommand = async (kind: 'reasoning' | 'speed', rawValue?: string) => {
    setSlashIndex(0)
    if (runtimeBlocksControlChanges) {
      setSlashNotice(noticeFor(`${currentProviderName} is still working.`, 'warning'))
      return
    }
    const options = kind === 'reasoning' ? reasoningOptions : speedOptions
    const label = kind === 'reasoning' ? 'Reasoning' : 'Speed'
    if (options.length === 0) {
      setSlashNotice(noticeFor(`${label} changes are unavailable for ${currentProviderName}.`, 'warning'))
      return
    }
    if (!rawValue) {
      setDraft(`/${kind} `)
      return
    }
    const normalized = rawValue.trim().toLowerCase()
    const requested = options.find((option) =>
      (option.id || 'default').toLowerCase() === normalized ||
      option.label.toLowerCase().replace(/\s+/g, '-') === normalized
    )
    if (!requested) {
      setSlashNotice(noticeFor(`Unsupported ${kind} "${rawValue}". Supported: ${options.map((option) => option.id || 'default').join(', ')}.`, 'error'))
      return
    }
    // The slash notice names the change, so it carries the refusal reason instead of a second app-wide notice.
    let refusal = ''
    const onFailure = (reason: string) => { refusal = reason }
    const changed = kind === 'reasoning'
      ? await setSessionCodexOptions(session.id, { reasoningEffort: requested.id }, onFailure)
      : await setSessionCodexOptions(session.id, { serviceTier: requested.id === CODEX_SPEED_INHERIT_ID ? '' : requested.id, serviceTierExplicit: requested.id !== CODEX_SPEED_INHERIT_ID }, onFailure)
    if (changed) {
      setSlashNotice(noticeFor(`${label} changed to ${requested.label}.`, 'success'))
      return
    }
    // The shared toast shows only its message, so the reason goes there rather than in a "Command" detail.
    setSlashNotice(null)
    reportAppFailure(`Failed to change ${kind} to ${requested.label}. ${refusal || 'Try again.'}`, '')
  }
  const runVariantCommand = async (configId: string, value: string, label: string) => {
    setSlashIndex(0)
    if (runtimeBlocksControlChanges) {
      setSlashNotice(noticeFor(`${currentProviderName} is still working.`, 'warning'))
      return
    }
    // One notice names the change, so it carries the refusal reason.
    let refusal = ''
    const changed = await setAcpConfigOption(session.id, configId, value, (reason) => { refusal = reason })
    setSlashNotice(changed ? noticeFor(providerAcp?.running ? `${label} requested.` : `${label} will be used when ${currentProviderName} starts.`, 'success') : null)
    if (!changed) reportAppFailure(`Failed to change ${label}. ${refusal || 'Try again.'}`, '')
  }
  const supportsPlanActions = isCodexProvider(currentProvider, currentProviderId) && currentModeId === 'plan'
  const latestPlanMessageIndex = useMemo(() => supportsPlanActions ? messages.reduce((latest, message, index) => {
    const hasPlan = message.role === 'assistant' && (Boolean(message.planSummary?.trim()) || (message.planEntries?.length ?? 0) > 0)
    return hasPlan ? index : latest
  }, -1) : -1, [messages, supportsPlanActions])
  const latestPlanHasLaterUser = useMemo(
    () => latestPlanMessageIndex >= 0 && messages.slice(latestPlanMessageIndex + 1).some((message) => message.role === 'user'),
    [latestPlanMessageIndex, messages]
  )
  const canShowPlanActions = supportsPlanActions && latestPlanMessageIndex >= 0 && !latestPlanHasLaterUser
  const planActionBlockedByRuntime = runtimeBlocksControlChanges
  const planActionsDisabled = Boolean(submitting || planActionBlockedByRuntime)
  const planActionsDisabledTitle = CODEX_ENABLED && planActionBlockedByRuntime
    ? 'Codex is still working.'
    : 'Plan action is unavailable.'
  const sendPlanAction = useCallback(async (prompt: string, nextModeId: 'default' | 'plan') => {
    if (planActionsDisabled) return
    const submittedBirth = sessionBirth
    setSubmitting(true)
    const modeOk = await setSessionApprovalMode(session.id, nextModeId)
    if (modeOk) {
      await sendSubmittedPrompt(session.id, prompt)
    }
    if (mountedRef.current && currentSessionIdRef.current === session.id &&
      useAppStore.getState().sessions.find((chat) => chat.id === session.id)?.createdAt.getTime() === submittedBirth) setSubmitting(false)
  }, [planActionsDisabled, sendSubmittedPrompt, session.id, sessionBirth, setSessionApprovalMode])
  const activeGoal = activeGoalId ? goals.find((g) => g.id === activeGoalId) ?? null : null
  const displayedGoal = activeGoal ?? (goals.length > 0 ? goals[goals.length - 1] : null)
  const goalOwner = displayedGoal ? `${session.id}:${displayedGoal.id}` : ''
  const goalOwnerRef = useRef(goalOwner); goalOwnerRef.current = goalOwner
  const goalsPopupOpen = Boolean(goalOwner && goalsPopupOwner === goalOwner)
  useEffect(() => {
    setGoalsPopupOwner(null)
    setGoalEditing(false)
    if (goalMutationOwnerRef.current !== null && goalMutationOwnerRef.current !== goalOwner) {
      goalMutationGenerationRef.current += 1
      goalMutationOwnerRef.current = null
      goalMutationInFlightRef.current = false
      setGoalSubmitting(false)
      setGoalError('')
    }
  }, [goalOwner])
  // Escape cancels an in-place edit first (never while it saves, so a failed save keeps its draft); Dialog then closes the window.
  const escapeGoalEdit = useCallback(() => {
    if (!goalEditingRef.current) return false
    if (!goalMutationInFlightRef.current) setGoalEditing(false)
    return true
  }, [])
  const displayedGoalWorkerLabel = session.smallModelMode && displayedGoal?.workerModelId
    ? modelOptionFor(buildModelOptions(providerAcp, displayedGoal.workerModelId, currentProvider, currentProviderId), displayedGoal.workerModelId).label
    : ''
  const displayedGoalReviewerLabel = session.smallModelMode && displayedGoal?.reviewerModelId
    ? modelOptionFor(buildModelOptions(providerAcp, displayedGoal.reviewerModelId, currentProvider, currentProviderId), displayedGoal.reviewerModelId).label
    : ''
  const goalPaused = displayedGoal?.status === 'paused'
  const runGoalMutation = async (
    mutation: () => Promise<{ ok: boolean; error?: string }>,
    fallbackError: string,
  ) => {
    if (goalSubmitting || goalMutationInFlightRef.current) return false
    const mutationGeneration = ++goalMutationGenerationRef.current
    const owner = goalOwner
    goalMutationOwnerRef.current = owner
    const ownsFeedback = () => mountedRef.current && currentSessionIdRef.current === session.id &&
      goalMutationGenerationRef.current === mutationGeneration && goalOwnerRef.current === owner
    goalMutationInFlightRef.current = true
    setGoalError('')
    setGoalSubmitting(true)
    try {
      const result = await mutation()
      if (!result.ok && ownsFeedback()) setGoalError(result.error || fallbackError)
      return result.ok
    } catch {
      if (ownsFeedback()) setGoalError(fallbackError)
      return false
    } finally {
      if (ownsFeedback()) {
        goalMutationInFlightRef.current = false
        goalMutationOwnerRef.current = null
        setGoalSubmitting(false)
      }
    }
  }
  const handleCompleteGoal = () => {
    if (displayedGoal) {
      void runGoalMutation(
        () => updateGoalStatus(session.id, displayedGoal.id, 'complete'),
        'Failed to complete goal.',
      )
    }
  }
  const handleResumeGoal = async () => {
    if (!displayedGoal) return
    await runGoalMutation(
      () => resumeGoal(session.id, displayedGoal.id),
      'Failed to resume goal.',
    )
  }
  const handlePauseGoal = () => {
    if (displayedGoal) {
      void runGoalMutation(
        () => updateGoalStatus(session.id, displayedGoal.id, 'paused'),
        'Failed to pause goal.',
      )
    }
  }
  const handleRemoveGoal = () => {
    if (displayedGoal) {
      void runGoalMutation(
        () => removeGoal(session.id, displayedGoal.id),
        'Failed to remove goal.',
      )
    }
  }
  const handleEditGoal = async (objective: string) => {
    if (!displayedGoal || displayedGoal.executionOwner === 'provider' || displayedGoal.status === 'complete') return false
    return runGoalMutation(
      () => updateGoalObjective(session.id, displayedGoal.id, objective),
      'Failed to update goal.',
    )
  }
  const handleToggleGoal = () => {
    if (activeGoal) {
      void runGoalMutation(
        () => updateGoalStatus(session.id, activeGoal.id, 'paused'),
        'Failed to pause goal.',
      )
      return
    }
    if (displayedGoal && (displayedGoal.status === 'paused' || displayedGoal.status === 'blocked')) {
      void handleResumeGoal()
      return
    }
    setGoalArmNextMessage((value) => !value)
    setGoalError('')
  }

  const setComputerUseActive = async (active: boolean): Promise<ComputerUseActionResult> => {
    if (!COMPUTER_USE_ENABLED) return { ok: false }
    const result = await setSessionComputerUseEnabled(session.id, active)
    if (!result.ok) setSlashNotice(noticeFor('Computer use could not be changed.', 'error', failureDetail(result.error, 'Try again.')))
    return result
  }

  const toggleComputerUsePause = async () => {
    if (!COMPUTER_USE_ENABLED) return
    const result = await setSessionComputerUseControl(session.id, computerUsePaused ? 'running' : 'paused')
    // The toast shows only the message, so a refused control carries its reason there.
    if (!result.ok) reportAppFailure(`Computer use could not be ${computerUsePaused ? 'resumed' : 'paused'}. ${failureDetail(result.error) || 'Try again.'}`, '')
  }

  // Slash command palette: typing "/" at the start of an empty-ish draft opens
  // a traversable menu of UAM actions (Codex-style), filtered by what follows.
  const currentMemoryLevel: MemoryLevel = session.memoryLevel ?? ((session.memoryEnabled ?? true) ? 'strict' : 'off')
  const currentMemoryLevelInForce = memoryLevelInForce(session, defaultMemoryLevel)
  const runMemoryCommand = (level: MemoryLevel) => {
    setSlashIndex(0)
    void setSessionMemoryLevel(session.id, level)
  }
  const slashCommands = useMemo<SlashCommand[]>(
    () => {
      const favorites = markdownStoreEntries.filter((entry) => entry.favorite)
      const skillCommand = (entry: typeof favorites[number], label = skillCommandName(entry)): SlashCommand => ({
        id: `md:${entry.id}`,
        label: `/${label}`,
        hint: `${entry.title}${entry.sourceProvider ? ` · ${entry.sourceProvider}` : ''}`,
        icon: <FileText size={15} />,
        insertText: `/${skillCommandName(entry)}`,
        run: () => attachMarkdownStoreEntry(session.id, entry),
      })
      const groupName = (entry: typeof favorites[number]) => entry.group?.split('/').map((part) => part.trim()).filter(Boolean).join('/') || ''
      const groupedSkills = (entries: typeof favorites, parent = ''): SlashCommand[] => {
        const direct = entries.filter((entry) => groupName(entry) === parent)
        const children = Array.from(new Set(entries.flatMap((entry) => {
          const parts = groupName(entry).split('/').filter(Boolean)
          const parentParts = parent ? parent.split('/') : []
          return parts.length > parentParts.length && parts.slice(0, parentParts.length).join('/') === parent
            ? [parts.slice(0, parentParts.length + 1).join('/')]
            : []
        })))
        const groupSlug = slashName(parent.split('/').pop() || '', 'skills')
        return [
          ...direct.map((entry) => {
            const stem = skillCommandName(entry).replace(/-[0-9a-f]{8}$/i, '')
            return skillCommand(entry, parent && stem.startsWith(`${groupSlug}-`) ? stem.slice(groupSlug.length + 1) : stem)
          }),
          ...children.map((path) => {
            const name = path.split('/').pop()!
            const descendants = entries.filter((entry) => groupName(entry) === path || groupName(entry).startsWith(`${path}/`))
            return {
              id: `md-group:${path}`,
              label: `/${slashName(name, 'skills')}`,
              hint: `${descendants.length} skill${descendants.length === 1 ? '' : 's'}`,
              icon: <BookOpen size={15} />,
              run: () => setSlashGroup(path),
              groupEntries: groupedSkills(descendants, path),
            }
          }),
        ]
      }

      const commands: SlashCommand[] = [
        ...(!session.temporaryParentChatId ? [{ id: 'side', label: '/side', hint: liveSideChatId ? 'Resume the open side chat' : 'Open a temporary side chat', icon: <MessageSquareDashed size={15} />, run: () => void navigateSide() }] : []),
        ...(session.temporaryParentChatId ? [
          { id: 'side-return', label: '/side-return', hint: 'Back to the main chat; this side chat stays open', icon: <CornerUpLeft size={15} />, run: () => void navigateSide('return') },
          { id: 'side-dismiss', label: '/side-dismiss', hint: 'Close and discard this side chat', icon: <X size={15} />, run: () => void navigateSide('dismiss') },
        ] : []),
        ...(manualCompactionAvailable ? [{ id: 'compact', label: '/compact', hint: 'Request native context compaction', icon: <FileText size={15} />, run: () => void runCompact() }] : []),
        { id: 'model', label: '/model', hint: 'Change the model', icon: <Cpu size={15} />, run: () => setModelOpen(true) },
        ...(reasoningOptions.length > 0 ? [{ id: 'reasoning', label: '/reasoning', hint: 'Choose reasoning', icon: <Cpu size={15} />, run: () => void runCodexOptionCommand('reasoning') }] : []),
        ...(speedOptions.length > 0 ? [{ id: 'speed', label: '/speed', hint: 'Choose speed', icon: <Cpu size={15} />, run: () => void runCodexOptionCommand('speed') }] : []),
        ...(OPENCODE_ENABLED && providerVariants.length > 0 ? [{ id: 'variants', label: '/variants', hint: 'Choose OpenCode model variants', icon: <Cpu size={15} />, run: () => setDraft('/variants ') }] : []),
        { id: 'permission', label: '/permission', hint: 'Choose the permission mode', icon: <Shield size={15} />, run: () => void runPermissionCommand() },
        { id: 'goal', label: '/goal', hint: 'Use the next message as a goal', icon: <Target size={15} />, run: handleToggleGoal },
        ...(COMPUTER_USE_ENABLED ? [{ id: 'computer', label: '/computer', hint: `${computerUseMode ? 'Turn off' : 'Turn on'} computer use`, icon: <MousePointer2 size={15} />, run: () => void setComputerUseActive(!computerUseMode) }] : []),
        {
          id: 'memory',
          label: '/memory',
          hint: `Choose memory level · current: ${memoryLevelLabel(currentMemoryLevelInForce)}`,
          icon: <Brain size={15} />,
          run: () => setDraft('/memory '),
        },
        { id: 'attach', label: '/attach', hint: 'Attach files', icon: <Paperclip size={15} />, run: pickAttachmentFiles },
        { id: 'skills', label: '/skills', hint: 'Open Skills', icon: <BookOpen size={15} />, run: () => void openMarkdownStore() },
        ...groupedSkills(favorites),
      ]
      const usedLabels = new Set(commands.map((command) => command.label.toLowerCase()))
      // Any library skill's `/command` resolves to that skill at send, so a same-named provider command could never run.
      for (const entry of markdownStoreEntries) usedLabels.add(`/${skillCommandName(entry)}`)
      for (const command of providerAcp?.availableCommands ?? []) {
        const label = `/${command.name}`
        if (label.toLowerCase() === '/compact' || usedLabels.has(label.toLowerCase())) continue
        usedLabels.add(label.toLowerCase())
        commands.push({
          id: `acp:${command.name}`,
          label,
          hint: [command.description, command.inputHint].filter(Boolean).join(' · ') || 'Provider command',
          icon: <FileText size={15} />,
          run: () => setDraft(`${label}${command.inputHint ? ' ' : ''}`),
        })
      }
      return commands
    },
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [session.id, session.providerId, session.modelId, manualCompactionAvailable, providerAcp?.sessionId, providerAcp?.manualCompaction, session.temporaryParentChatId, liveSideChatId, currentMemoryLevelInForce, session.commandSafetyTier, session.reasoningEffort, session.serviceTier, session.serviceTierExplicit, session.computerUseEnabled, session.computerUseTargetId, markdownStoreEntries, providerAcp?.availableCommands, currentModeId, permissionModes, providerSupported, currentProviderName, reasoningOptions, speedOptions, providerVariants, activeGoal?.id, displayedGoal?.id, displayedGoal?.status]
  )
  const composerReferences = useComposerReferences({ chatId: session.id, ownerKey: `${session.id}:${session.createdAt.getTime()}`,
    disabled: submitting || goalSubmitting || session.importedReadOnly === true, onBusyChange: setReferenceCaptureLoading })
  // Empty while no palette applies; code that needs the live text reads draftStore instead.
  const draft = paletteDraft.text
  const composerSelection = paletteDraft.selection
  const activeSlashToken = slashActionToken(draft, composerSelection.start, composerSelection.end)
  // `@` offers context references (current branch, chat worktree or a file path); `/` stays for commands and skills.
  const typedMentionToken = activeSlashToken ? null : mentionActionToken(draft, composerSelection.start, composerSelection.end)
  const activeMentionToken = typedMentionToken && `${typedMentionToken.start}:${typedMentionToken.query}` !== dismissedMention ? typedMentionToken : null
  const mentionQuery = activeMentionToken?.query
  useEffect(() => { if (!typedMentionToken) setDismissedMention(null) }, [typedMentionToken === null])
  useEffect(() => { setMentionNavigated(false) }, [activeMentionToken?.start, mentionQuery])
  const removeMentionToken = (token: NonNullable<typeof activeMentionToken>) => {
    setDraft((current) => current.slice(token.start, token.end) === draft.slice(token.start, token.end)
      ? `${current.slice(0, token.start)}${current.slice(token.end).replace(/^ /, '')}` : current)
    setComposerSelection({ start: token.start, end: token.start })
    requestAnimationFrame(() => { if (composerInputRef.current) setComposerInputSelection(composerInputRef.current, token.start) })
  }
  const mentionMatches: SlashCommand[] = mentionQuery === undefined || !activeMentionToken ? [] : [
    ...(['branch', 'worktree'] as const).filter((kind) => kind.startsWith(mentionQuery.toLowerCase())).map((kind) => {
      const unavailable = kind === 'worktree' && !composerReferences.worktreeConfigured ? 'Needs a configured worktree for this chat'
        : composerReferences.actionsDisabled ? composerReferences.unavailableReason : ''
      return {
        id: `mention:${kind}`,
        label: `@${kind}`,
        hint: unavailable || (kind === 'branch' ? 'Quote the current branch · does not switch it' : 'Quote this chat\u2019s worktree · does not switch it'),
        icon: kind === 'branch' ? <GitBranch size={15} /> : <FolderGit2 size={15} />,
        disabled: Boolean(unavailable),
        run: () => { if (unavailable) return; removeMentionToken(activeMentionToken); composerReferences.captureRepository(kind) },
      }
    }),
    // Only path-like mentions are offered as files, so prose @handles and @Annotations stay plain text.
    ...(mentionQuery && composerReferences.pending !== mentionQuery && (activeMentionToken.quoted || /[./\\]/.test(mentionQuery)) && draftFileMentions(draft.slice(activeMentionToken.start, activeMentionToken.end))[0] === mentionQuery && !composerReferences.fileCaptured(mentionQuery) ? [{
      id: 'mention:file',
      label: activeMentionToken.quoted ? `@"${mentionQuery}"` : `@${mentionQuery}`,
      hint: composerReferences.actionsDisabled ? composerReferences.unavailableReason : 'Quote this file\u2019s current text',
      icon: <FileText size={15} />,
      disabled: composerReferences.actionsDisabled,
      // Close the list for this word so the reading/error state beside the chips stays visible.
      run: () => { if (composerReferences.actionsDisabled) return; setDismissedMention(`${activeMentionToken.start}:${activeMentionToken.query}`); composerReferences.captureFile(mentionQuery) },
    }] : []),
  ]
  const slashSubPalette = Boolean(activeSlashToken && activeSlashToken.queryStart > activeSlashToken.commandStart + 1)
  const slashQuery = activeSlashToken && !slashSubPalette ? activeSlashToken.query : null
  const permissionModeQuery = permissionMenuOpen ? '' : slashSubPalette && activeSlashToken?.command === 'permission' ? activeSlashToken.query : undefined
  const memoryLevelQuery = slashSubPalette && activeSlashToken?.command === 'memory' ? activeSlashToken.query : undefined
  const codexOptionKind = slashSubPalette && (activeSlashToken?.command === 'reasoning' || activeSlashToken?.command === 'speed') ? activeSlashToken.command : undefined
  const codexOptionQuery = codexOptionKind ? activeSlashToken?.query : undefined
  const codexOptionQueryOptions = codexOptionKind === 'reasoning' ? reasoningOptions : codexOptionKind === 'speed' ? speedOptions : []
  const variantQuery = slashSubPalette && activeSlashToken?.command === 'variants' ? activeSlashToken.query : undefined
  const variantChoices = providerVariants.flatMap((option) => option.options.map((choice) => ({ option, choice })))
  const slashMatches: SlashCommand[] = permissionModeQuery !== undefined
    ? permissionModes
        .filter((mode) => mode.id.toLowerCase().startsWith(permissionModeQuery) || mode.name.toLowerCase().replace(/\s+/g, '-').startsWith(permissionModeQuery))
        .map((mode) => ({
          id: `permission:${mode.id}`,
          label: mode.name,
          hint: `${mode.id === selectedPermissionModeId ? 'Current · ' : ''}${mode.description}`,
          icon: permissionModeIcon(mode.id, 15),
          run: () => void runPermissionCommand(mode.id),
        }))
    : memoryLevelQuery !== undefined
      ? MEMORY_LEVEL_OPTIONS
          .filter((option) => option.id.toLowerCase().startsWith(memoryLevelQuery) || option.label.toLowerCase().startsWith(memoryLevelQuery))
          .map((option) => ({
            id: `memory:${option.id}`,
            label: option.label,
            hint: `${option.id !== currentMemoryLevel ? '' : option.id === 'default' ? `Current: ${memoryLevelLabel(currentMemoryLevelInForce)} · ` : 'Current · '}${option.detail}`,
            icon: <Brain size={15} />,
            run: () => runMemoryCommand(option.id),
          }))
    : codexOptionKind !== undefined
      ? codexOptionQueryOptions
          .filter((option) =>
            (option.id || 'default').toLowerCase().startsWith(codexOptionQuery ?? '') ||
            option.label.toLowerCase().replace(/\s+/g, '-').startsWith(codexOptionQuery ?? '')
          )
          .map((option) => ({
            id: `${codexOptionKind}:${option.id || 'default'}`,
            label: option.label,
            hint: `${option.id === (codexOptionKind === 'reasoning' ? session.reasoningEffort ?? '' : serviceTierExplicit ? session.serviceTier ?? '' : CODEX_SPEED_INHERIT_ID) ? 'Current · ' : ''}${option.detail}`,
            icon: reasoningIcon(option.id, 15),
            run: () => void runCodexOptionCommand(codexOptionKind, option.id || 'default'),
          }))
    : variantQuery !== undefined
      ? variantChoices
          .filter(({ option, choice }) => [option.id, option.name, choice.value, choice.name].some((part) => part.toLowerCase().includes(variantQuery)))
          .map(({ option, choice }) => ({
            id: `variant:${option.id}:${choice.value}`,
            label: providerVariants.length > 1 ? `${option.name || option.id}: ${choice.name || choice.value}` : choice.name || choice.value,
            hint: `${choice.value === option.currentValue ? 'Current · ' : ''}${choice.description || option.description}`,
            icon: <Cpu size={15} />,
            run: () => void runVariantCommand(option.id, choice.value, `${option.name || option.id} ${choice.name || choice.value}`),
          }))
    : slashQuery !== null
      ? slashCommands.filter((command) => command.label.slice(1).toLowerCase().startsWith(slashQuery))
      : mentionMatches
  const slashOpen = showComposer && editingMessageIndex === null && !questionInComposer && !appModalOpen && slashMatches.length > 0 && (slashQuery !== null || permissionModeQuery !== undefined || memoryLevelQuery !== undefined || codexOptionKind !== undefined || variantQuery !== undefined || mentionQuery !== undefined)
  const slashPaletteVisible = showComposer && (slashQuery !== null || permissionModeQuery !== undefined || memoryLevelQuery !== undefined || codexOptionKind !== undefined || variantQuery !== undefined || mentionQuery !== undefined)
  const commandPaletteVisible = slashPaletteVisible && mentionQuery === undefined
  /** The local command a whole draft is, unless UAM does not offer it here: then a provider command or library skill of that name is sent. */
  const localCommandFor = (text: string) => {
    const command = parseLocalCommand(text)
    if (!command || slashCommands.some((candidate) => candidate.id === command.name)) return command
    if (providerAcp?.availableCommands?.some((candidate) => candidate.name.toLowerCase() === command.name)) return null
    if (markdownStoreEntries.some((entry) => skillCommandName(entry).toLowerCase() === command.name)) return null
    // These two explain why they are unavailable; any other unoffered name is ordinary text.
    return command.name === 'reasoning' || command.name === 'speed' ? command : null
  }
  const openLocalChoices = (name: string) => {
    const text = `/${name} `
    setDraft(text, { start: text.length, end: text.length })
    setSlashIndex(0)
    requestAnimationFrame(() => { if (composerInputRef.current) { composerInputRef.current.focus({ preventScroll: true }); setComposerInputSelection(composerInputRef.current, text.length) } })
  }
  const runLocalCommand = ({ name, choice, takesChoice }: NonNullable<ReturnType<typeof parseLocalCommand>>) => {
    setSlashNotice(null)
    if (!takesChoice) { setDraft(''); slashCommands.find((command) => command.id === name)?.run(); return }
    if (name === 'permission' || name === 'reasoning' || name === 'speed') {
      const isPermission = name === 'permission'
      const choices = isPermission ? permissionModes : (name === 'reasoning' ? reasoningOptions : speedOptions).map((option) => ({ id: option.id || 'default', name: option.label }))
      // Without choices to offer, the command itself says why.
      const unavailable = isPermission ? !permissionsManagedByUam || permissionControlsDisabled : choices.length === 0 || runtimeBlocksControlChanges
      if (!choice && !unavailable) { openLocalChoices(name); return }
      setDraft('')
      const value = choice && (matchLocalChoice<{ id: string; name: string }>(choices, choice)?.id ?? choice)
      void (isPermission ? runPermissionCommand(value) : runCodexOptionCommand(name, value))
      return
    }
    if (!choice) { openLocalChoices(name); return }
    if (name === 'memory') {
      const level = matchLocalChoice(MEMORY_LEVEL_OPTIONS.map((option) => ({ id: option.id, name: option.label })), choice)
      if (!level) { setSlashNotice(noticeFor(`Unsupported memory level "${choice}". Supported: ${MEMORY_LEVEL_OPTIONS.map((option) => option.id).join(', ')}.`, 'error')); return }
      setDraft('')
      runMemoryCommand(level.id)
      return
    }
    const variant = matchLocalChoice(variantChoices.map((entry) => ({ ...entry, id: entry.choice.value, name: entry.choice.name || entry.choice.value })), choice)
    if (!variant) { setSlashNotice(noticeFor(`Choose one model variant for "${choice}". Supported: ${variantChoices.map((entry) => entry.choice.value).join(', ')}.`, 'error')); return }
    setDraft('')
    void runVariantCommand(variant.option.id, variant.id, `${variant.option.name || variant.option.id} ${variant.name}`)
  }
  const draftLocalCommand = localCommandFor(draftCommand)?.name
  const localCommandLabels: Record<string, string> = {
    permission: 'Change permission mode', memory: 'Change memory level', reasoning: 'Change reasoning', speed: 'Change speed', variants: 'Change model variant',
    model: 'Choose model', attach: 'Attach files', skills: 'Open Skills', ...(COMPUTER_USE_ENABLED ? { computer: `Turn ${computerUseMode ? 'off' : 'on'} computer use` } : {}),
    goal: activeGoal ? 'Pause goal' : displayedGoal?.status === 'paused' || displayedGoal?.status === 'blocked' ? 'Resume goal' : goalArmNextMessage ? 'Cancel goal for next message' : 'Use next message as goal',
  }
  // Local commands neither queue nor steer, so Send names what the command does instead of Queue or Steer (#750).
  const commandSendLabel = editingMessageIndex !== null ? undefined
    : draftCommand === '/compact' ? 'Compact context'
    : !session.temporaryParentChatId && draftCommand === '/side' ? 'Open side chat'
    : session.temporaryParentChatId && draftCommand === '/side-return' ? 'Return to parent chat'
    : session.temporaryParentChatId && draftCommand === '/side-dismiss' ? 'Dismiss side chat'
    : draftLocalCommand ? localCommandLabels[draftLocalCommand]
    : undefined
  useEffect(() => {
    if (commandPaletteVisible && markdownStoreEntries.length === 0) {
      void refreshMarkdownStore()
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [commandPaletteVisible])
  const runSlashCommand = (command: SlashCommand) => {
    if (command.disabled) return
    if (command.id === 'compact') {
      void runCompact(draft, true)
      return
    }
    if (command.groupEntries) {
      setSlashGroup(command.id.slice('md-group:'.length))
      setSlashGroupIndex(0)
      return
    }
    if (activeSlashToken && command.insertText && !slashSubPalette) {
      // A skill stays in the sentence as its `/command` token; send resolves it, and the composer draws it as a pill.
      const replacement = `${command.insertText} `
      setDraft(replaceSlashAction(draft, activeSlashToken, replacement))
      setComposerSelection({ start: activeSlashToken.commandStart + replacement.length, end: activeSlashToken.commandStart + replacement.length })
      setSlashIndex(0)
      setSlashGroup('')
      return
    }
    if (activeSlashToken) {
      const opensSubPalette = !slashSubPalette && ['permission', 'memory', 'reasoning', 'speed', 'variants'].includes(command.id)
      const insertsProviderCommand = !slashSubPalette && command.id.startsWith('acp:')
      if (opensSubPalette || insertsProviderCommand) {
        const replacement = `${command.label}${opensSubPalette || command.id.startsWith('acp:') ? ' ' : ''}`
        setDraft(replaceSlashAction(draft, activeSlashToken, replacement))
        setComposerSelection({ start: activeSlashToken.commandStart + replacement.length, end: activeSlashToken.commandStart + replacement.length })
        setSlashIndex(0)
        return
      }
      setDraft(replaceSlashAction(draft, activeSlashToken, '', slashSubPalette))
    }
    setSlashIndex(0)
    setSlashGroup('')
    setPermissionMenuOpen(false)
    command.run()
  }
  const activeSlashGroups = slashOpen && slashGroup ? slashGroup.split('/').reduce<SlashCommand[]>((groups, _, index, parts) => {
    const path = parts.slice(0, index + 1).join('/')
    const entries = groups[groups.length - 1]?.groupEntries ?? slashCommands
    const group = entries.find((command) => command.id === `md-group:${path}`)
    if (group) groups.push(group)
    return groups
  }, []) : []
  const activeSlashGroup = activeSlashGroups[activeSlashGroups.length - 1]
  // The @ list has no active option until the user arrows into it, so Enter keeps sending the message.
  const mentionListUntouched = mentionQuery !== undefined && !mentionNavigated
  const activeSlashIndex = mentionListUntouched ? -1 : Math.min(slashIndex, slashMatches.length - 1)
  const activeSlashOptionId = !slashOpen || (mentionListUntouched && !activeSlashGroup?.groupEntries)
    ? undefined
    : activeSlashGroup?.groupEntries
      ? `${slashListboxId}-group-${activeSlashGroups.length - 1}-option-${Math.min(slashGroupIndex, activeSlashGroup.groupEntries.length - 1)}`
      : `${slashListboxId}-option-${Math.min(slashIndex, slashMatches.length - 1)}`
  const controlledSlashMenuIds = slashOpen
    ? [slashListboxId, ...activeSlashGroups.map((_, index) => `${slashListboxId}-group-${index}`)].join(' ')
    : undefined

  const onComposerKeyDown = (event: KeyboardEvent<HTMLElement>) => {
    if (!showComposerRef.current && editingMessageIndex === null) return
    if (editingMessageIndex !== null) {
      if (event.key === 'Escape') { event.preventDefault(); cancelEditingMessage() }
      else if (event.key === 'Enter' && !event.shiftKey && !event.nativeEvent.isComposing && event.nativeEvent.keyCode !== 229) { event.preventDefault(); void submit() }
      return
    }
	const nativeEvent = event.nativeEvent
	if (nativeEvent.isComposing || nativeEvent.keyCode === 229) return
	if (matchesUamAgentCycleShortcut(uamAgentCycleShortcut, event) &&
		!event.repeat &&
		!appModalOpen && !selectedToolCallRef && !modelOpen && !workspaceMenuOpen &&
		!commandPaletteVisible && !slashOpen && !permissionMenuOpen && !slashGroup) {
	  event.preventDefault()
	  const currentIndex = uamAgentCycle.indexOf(selectedUamAgentId)
	  void setSessionUamAgent(session.id, uamAgentCycle[currentIndex < 0 ? 0 : (currentIndex + 1) % uamAgentCycle.length])
	  return
	}
    if (activeSlashGroup?.groupEntries) {
      if (event.key === 'ArrowDown') {
        event.preventDefault()
        setSlashGroupIndex((i) => (i + 1) % activeSlashGroup.groupEntries!.length)
        return
      }
      if (event.key === 'ArrowUp') {
        event.preventDefault()
        setSlashGroupIndex((i) => (i - 1 + activeSlashGroup.groupEntries!.length) % activeSlashGroup.groupEntries!.length)
        return
      }
      if (event.key === 'Enter' || event.key === 'Tab') {
        event.preventDefault()
        runSlashCommand(activeSlashGroup.groupEntries[Math.min(slashGroupIndex, activeSlashGroup.groupEntries.length - 1)])
        return
      }
      if (event.key === 'ArrowLeft' || event.key === 'Escape') {
        event.preventDefault()
        setSlashGroup(event.key === 'ArrowLeft' ? slashGroup.split('/').slice(0, -1).join('/') : '')
        setSlashGroupIndex(0)
        return
      }
    }
    if (slashOpen) {
      if (event.key === 'ArrowDown') {
        event.preventDefault()
        if (mentionListUntouched) { setMentionNavigated(true); setSlashIndex(0); return }
        setSlashIndex((i) => (i + 1) % slashMatches.length)
        return
      }
      if (event.key === 'ArrowUp') {
        event.preventDefault()
        if (mentionListUntouched) { setMentionNavigated(true); setSlashIndex(slashMatches.length - 1); return }
        setSlashIndex((i) => (i - 1 + slashMatches.length) % slashMatches.length)
        return
      }
      if (event.key === 'ArrowRight') {
        const command = slashMatches[Math.min(slashIndex, slashMatches.length - 1)]
        if (command.groupEntries) {
          event.preventDefault()
          runSlashCommand(command)
          return
        }
      }
      // In the @ list, Enter still sends unless the user arrowed to an option. Tab accepts the chosen option, or the
      // first available one before arrowing; Shift+Tab and Tab on an unavailable option keep their normal focus move.
      if (mentionQuery !== undefined && event.key === 'Tab') {
        const option = mentionListUntouched ? slashMatches.find((command) => !command.disabled) : slashMatches[Math.min(slashIndex, slashMatches.length - 1)]
        if (!event.shiftKey && option && !option.disabled) {
          event.preventDefault()
          runSlashCommand(option)
          return
        }
      } else if (event.key === 'Tab' || (event.key === 'Enter' && !mentionListUntouched)) {
        event.preventDefault()
        runSlashCommand(slashMatches[Math.min(slashIndex, slashMatches.length - 1)])
        return
      }
      if (event.key === 'Escape') {
        event.preventDefault()
        // Escape closes the @ palette and leaves the typed text as it is.
        if (activeMentionToken) setDismissedMention(`${activeMentionToken.start}:${activeMentionToken.query}`)
        if (activeSlashToken) setDraft(replaceSlashAction(draft, activeSlashToken, '', slashSubPalette))
        setPermissionMenuOpen(false)
        return
      }
    }
    if (event.key === 'Enter' && !event.shiftKey) {
      event.preventDefault()
      void submit()
    }
  }

  const activePlanActions = useMemo(() => canShowPlanActions && providerSupported
    ? {
        show: true,
        disabled: planActionsDisabled,
        disabledTitle: planActionsDisabledTitle,
        onApprove: () => void sendPlanAction(PLAN_APPROVE_PROMPT, 'default'),
        onDeny: () => void sendPlanAction(PLAN_DENY_PROMPT, 'plan'),
      }
    : undefined, [canShowPlanActions, planActionsDisabled, planActionsDisabledTitle, providerSupported, sendPlanAction])
  const resolveClaudePlanPrompt = async (nextModeId: 'acceptEdits' | 'default' | 'plan') => {
    const submission = claudePlanPrompt
    if (!submission || claudePlanResolvingRef.current === submission) return
    const submittedSessionId = submission.context.chatId
    const ownsFeedback = () => mountedRef.current && currentSessionIdRef.current === submittedSessionId &&
      useAppStore.getState().sessions.find((chat) => chat.id === submittedSessionId)?.createdAt.getTime() === submission.context.birth
    const refuseStaleSubmission = () => {
      if (mountedRef.current) setClaudePlanPrompt((current) => current === submission ? null : current)
      if (ownsFeedback()) setSlashNotice(noticeFor(UNSENT_PROMPT_MESSAGE, 'warning'))
    }
    if (!composerReferenceSubmissionIsCurrent(submission.context)) {
      refuseStaleSubmission()
      return
    }
    claudePlanResolvingRef.current = submission
    submitInFlightRef.current = true
    removedBeforeSendRef.current = removedComposerImageIds(session.id)
    setSubmitting(true)
    try {
      const modeOk = nextModeId === 'plan' ? true : await setSessionApprovalMode(submittedSessionId, 'default')
      if (!modeOk) return
      if (!composerReferenceSubmissionIsCurrent(submission.context)) {
        refuseStaleSubmission()
        return
      }
      const permissionResult = nextModeId === 'acceptEdits'
        ? normalizePermissionChangeResult(await setSessionCommandSafetyTier(submittedSessionId, 'acceptEdits'))
        : { ok: true }
      if (!permissionResult.ok) {
        if (ownsFeedback() && !permissionResult.cancelled) setSlashNotice(noticeFor('The permission mode was not changed to Accept edits.', 'error', failureDetail(permissionResult.error, 'Try again.')))
        return
      }
      if (!composerReferenceSubmissionIsCurrent(submission.context)) {
        refuseStaleSubmission()
        return
      }
      const readyAttachments = submission.attachments
      if (submission.goal) {
        // Retrying would create the goal again, so failures surface in the composer as for any goal send.
        await createGoalAndSend({ ...submission.goal, prompt: submission.prompt, attachments: readyAttachments, steerNow: true }, submission)
        setClaudePlanPrompt((current) => current === submission ? null : current)
        return
      }
      const ok = await (submission.steerNow
        ? sendCapturedComposerPrompt(submission.context, submission.prompt, readyAttachments, true)
        : sendCapturedComposerPrompt(submission.context, submission.prompt, readyAttachments.length ? readyAttachments : undefined))
      const acknowledgedSession = useAppStore.getState().sessions.find((candidate) => candidate.id === submittedSessionId)
      if (ok && acknowledgedSession?.createdAt.getTime() === submission.context.birth) {
        acknowledgeChatComposerDraft(submittedSessionId, submission.context.birth, { text: submission.draft, attachments: readyAttachments })
      }
      if (!ownsFeedback()) return
      if (!ok) { setSlashNotice(noticeFor('Could not confirm the prompt. Check its saved state before retrying.', 'warning')); return }
      setDraft((current) => current === submission.draft ? '' : current)
      setComposerAttachments((current) => current.filter((attachment) => !readyAttachments.some((sentAttachment) => attachmentsEquivalent([attachment], [sentAttachment]))))
      setClaudePlanPrompt(null)
    } catch {
      if (ownsFeedback()) setSlashNotice(noticeFor('Could not confirm the prompt. Check its saved state before retrying.', 'warning'))
    } finally {
      if (claudePlanResolvingRef.current === submission) {
        if (ownsFeedback()) { submitInFlightRef.current = false; setSubmitting(false) }
        claudePlanResolvingRef.current = null
      }
    }
  }

  // Stream patches and palette keystrokes re-render ChatView; the transcript only depends on conversation state, so keep its rows.
  // Unsent actions run at click time and read the latest render through this ref.
  const unsentActionsRef = useRef({ removeUnsent, retryUnsent, retryUnsentReceipt })
  useLayoutEffect(() => { unsentActionsRef.current = { removeUnsent, retryUnsent, retryUnsentReceipt } })
  // Today/Yesterday dividers read the clock, so a new local day rebuilds the rows on the next render.
  const transcriptDay = new Date().toDateString()
  // Turn times format in local time, so a timezone change also rebuilds the rows.
  const transcriptTimezoneOffset = new Date().getTimezoneOffset()
  // formatWorkedDuration rounds to whole seconds, so rounding here keeps the label identical.
  const turnWorkedDisplaySeconds = turnWorkedSeconds === undefined ? undefined : Math.round(turnWorkedSeconds)
  const transcriptRows = useMemo(() => {
                // One keyed list: messages, unmaterialized receipts and display-only attempts share the same row shape,
                // so an attempt's alias key keeps the same outer row and article from click through ACK and native push.
                const outgoingSlot = (key: string, message: Message, delivery: ConversationDelivery, actions?: ReactNode, receiptId?: string) => (
                  <WorkSectionContext.Provider key={key} value={ALWAYS_OPEN_WORK_SECTION}>
                  <div className="space-y-1" data-outgoing-message="" data-unsent-receipt-id={receiptId}>
                    {null}{null}{null}
                    <PersistedConversationMessage message={message} hasDeliveredResponse={false} hasStoppedResponse={false} pendingDirectAdmission={false}
                      delivery={delivery} deliveryActions={actions} disclosureState={liveWorkDisclosure} index={-1}
                      assistantLabel="" sessionId={session.id} branchSessions={[]} actionsDisabled planActions={undefined}
                      workingMode={workingDisplayMode} retryInPlace={false} onBeginEdit={beginEditingMessage}
                      onCreateBranch={createMessageBranch} onSelectBranch={selectMessageBranch} onSelectTool={selectPersistedTool} />
                    {null}{null}{null}
                  </div>
                  </WorkSectionContext.Provider>
                )
                const outgoingMessage = (id: string, text: string, attachments: readonly Attachment[], createdAt = new Date(0)): Message =>
                  ({ id, sessionId: session.id, role: 'user', content: text, attachments: [...attachments], createdAt })
                const nativeRows = visibleMessages.map((message, visibleIndex) => {
                const index = earliestRenderedMessageIndex + visibleIndex
                if (index === redundantStreamingMessageIndex || unsentProjection.hiddenIndices.has(index)) return null
                const shouldRenderTimelineAtAssistant = renderTimelineAtAssistant && index === turnAssistantMessageIndex
                const shouldSkipAssistantMessage = renderTimelineAfterUser && turnAssistantMessageMatches && index === turnAssistantMessageIndex
                const { followingResponse, hasDeliveredResponse, hasStoppedResponse, receivedByProvider } = responseFlags(messages, index)
                const messageProviderId = message.providerId?.trim() || followingResponse?.providerId?.trim() || currentProviderId
                const messageProviderName = providerShortName(
                  providers.find((candidate) => candidate.id === messageProviderId),
                  messageProviderId
                )

                if (shouldSkipAssistantMessage) return null
                let disclosureState = savedWorkDisclosures.get(message.id)
                if (!disclosureState) {
                  disclosureState = {}
                  savedWorkDisclosures.set(message.id, disclosureState)
                }

                const outgoingAlias = message.role === 'user' ? outgoingPresentation.byLoadedIndex.get(index) : undefined
                // Admission/materialization/output are not write witnesses. Only this exact input's positive native
                // OS-sink write fact can settle its presentation; explicit queue/recovery authority remains above.
                const outgoingUnresolved = Boolean(outgoingAlias && !outgoingPresentation.writeCompletedKeys.has(outgoingAlias.key))
                const nativeDirectReceipt = outgoingPresentation.directReceiptByLoadedIndex.get(index)
                const section = workSections.get(index)!
                const sectionActive = Boolean(acp?.processing && section.firstIndex === activeWorkSectionFirstIndex)
                const containsSearchTarget = searchNavigation && workSections.get(searchNavigation.messageIndex - historyStartIndex)?.firstIndex === section.firstIndex
                const sectionControl = sectionActive || containsSearchTarget || !collapsibleWorkSections ? ALWAYS_OPEN_WORK_SECTION : sectionControls(section.id)
                // A sub-agent can ask here after the turn has ended; its card shows only in this section's timeline.
                const asksPermission = Boolean(pendingPermission && section.firstIndex === activeWorkSectionFirstIndex)
                const sectionCollapsed = !sectionActive && !asksPermission && !sectionControl.expanded
                const hideCollapsedMessage = sectionCollapsed && (
                  (message.role === 'user' && message.continuesTurn) ||
                  (message.role === 'assistant' && index !== section.lastAssistantIndex)
                )
                if (hideCollapsedMessage) return message.role === 'assistant' && message.toolCalls?.some(isInlineSubagentLaunch) ? (
                  <div key={message.id} data-message-index={index + historyStartIndex}>
                    <PersistedMessageContent message={message} disclosureState={disclosureState} sourceChatId={session.id}
                      workingMode={workingDisplayMode} onSelectTool={selectPersistedTool} launchesOnly />
                  </div>
                ) : null
                const firstVisibleInSection = index === Math.max(section.firstIndex, earliestRenderedMessageIndex) ||
                  (sectionCollapsed && section.firstIndex < earliestRenderedMessageIndex && index === section.lastAssistantIndex)
                const sectionStart = messages[section.firstIndex]
                const sectionResponse = messages[section.firstIndex + 1]?.role === 'assistant' ? messages[section.firstIndex + 1] : undefined
                const sectionProviderId = sectionStart.providerId?.trim() || sectionResponse?.providerId?.trim() || currentProviderId
                const sectionProviderName = providerShortName(providers.find((candidate) => candidate.id === sectionProviderId), sectionProviderId)
                // Brief turns with no tool or reasoning activity drop the "Worked" toggle; live turns always show it.
                const briefTurn = !sectionActive && !section.hasTrace && section.workedSeconds < 2
                const heading = firstVisibleInSection && (section.hasAssistant || sectionActive) && !briefTurn && !(sectionActive && acp?.computePoolWait) ? <div data-testid={sectionActive && turnEvents.length === 0 ? "turn-starting" : undefined}><ConversationWork
                  sectionHeading headerOnly active={sectionActive} startedAt={sectionActive ? turnClockStart : undefined}
                  duration={formatWorkedDuration(section.workedSeconds)} events={[]} tools={[]} collapsible={collapsibleWorkSections}
                  onSelectTool={selectLiveTool}
                /></div> : null
                const turnStart = firstVisibleInSection && sectionStart.role === 'user' && Number.isFinite(sectionStart.createdAt.getTime()) ? sectionStart : undefined
                const turnModelId = sectionStart.modelId?.trim() || sectionResponse?.modelId?.trim() || (section.firstIndex === activeWorkSectionFirstIndex ? acp?.currentModelId || session.modelId : '') || ''
                const turnIdentity = [sectionProviderName, turnModelId].filter(Boolean).join(' · ')
                const previousAssistant = turnStart ? previousAssistantMessage(messages, section.firstIndex) : undefined
                const previousProviderId = previousAssistant ? previousAssistant.providerId?.trim() || currentProviderId : ''
                const previousIdentity = previousAssistant
                  ? [providerShortName(providers.find((candidate) => candidate.id === previousProviderId), previousProviderId), previousAssistant.modelId?.trim()].filter(Boolean).join(' · ')
                  : ''
                const showTurnIdentity = Boolean(turnStart && turnIdentity && (!previousAssistant || turnIdentity !== previousIdentity))
                const priorMessage = section.firstIndex > 0 ? messages[section.firstIndex - 1] : undefined
                const dayChanged = Boolean(turnStart) && (!priorMessage || priorMessage.createdAt.toDateString() !== sectionStart.createdAt.toDateString())
                return (
                  <WorkSectionContext.Provider key={outgoingAlias?.key ?? message.id} value={sectionControl}>
                  <div className="space-y-1" data-message-index={index + historyStartIndex} data-unsent-message-index={unsentByLoadedIndex.has(index) ? index + historyStartIndex : undefined} title={turnStart ? turnTimestampLabel(turnStart.createdAt) : undefined}>
                    {dayChanged && turnStart && <div className="conversation-day-divider"><span>{dayDividerLabel(turnStart.createdAt, new Date(transcriptDay))}</span></div>}
                    {turnStart && <TurnStartTime
                      timestamp={turnStart.createdAt.getTime()}
                      timezoneOffset={turnStart.createdAt.getTimezoneOffset()}
                      identity={turnIdentity}
                      showIdentity={showTurnIdentity}
                    />}
                    {message.role !== 'user' && heading}
                    {shouldRenderTimelineAtAssistant ? (
                      <MessageFrame
                        role={message.role}
                        assistantLabel={reviewAssistantLabel(messageProviderName, message)}
                        goalReview={Boolean(goalReviewForMessage(message))}
                        streaming={Boolean(acp?.processing)}
                        actionsDisabled={session.importedReadOnly || !canChangeProvider || branchingMessageIndex !== null}
                      >
                        <TurnTimelineContent
                          disclosureState={liveWorkDisclosure}
                          key={`turn-${turnSerial}-assistant`}
                          startedAt={turnClockStart}
                          interrupted={Boolean(messages[turnAssistantMessageIndex]?.interrupted)}
                          stopReason={messages[turnAssistantMessageIndex]?.stopReason}
                          events={turnEvents}
                            tools={liveTools}
                            planSummary={acp?.planSummary ?? ''}
                            planEntries={livePlanEntries}
                            planActions={activePlanActions}
                            pendingPermission={pendingPermission ?? null}
                            pendingUserInput={pendingUserInput ?? null}
                            waitIsStale={acp?.waitIsStale}
                            waitStaleReason={acp?.waitStaleReason}
                            waitSeconds={acp?.waitSeconds}
                            onSelectTool={selectLiveTool}
                            onResolvePermission={resolveLivePermission}
                          onCancelTurn={cancelLiveTurn}
                          onStopRuntime={stopLiveRuntime}
                          sourceChatId={session.id}
                          active={Boolean(acp?.processing)}
                          workingMode={workingDisplayMode}
                          workedSeconds={turnWorkedDisplaySeconds}
                        />
                      </MessageFrame>
                    ) : (
                      <PersistedConversationMessage
                        message={message}
                        hasDeliveredResponse={hasDeliveredResponse}
                        hasStoppedResponse={hasStoppedResponse}
                        // A response still streaming is output, not a completion: it hides nothing yet.
                        receivedByProvider={receivedByProvider && !(acp?.processing && index + 1 === turnAssistantMessageIndex)}
                        pendingDirectAdmission={unsentProjection.pendingIndices.has(index) || nativeDirectReceipt?.sending === true}
                        delivery={unsentByLoadedIndex.has(index) ? (unsentByLoadedIndex.get(index)!.retryable ? UNSENT_DELIVERY : HELD_DELIVERY)
                          : nativeDirectReceipt ? (nativeDirectReceipt.sending ? SENDING_DELIVERY : RECEIPT_DELIVERY)
                          : unsentProjection.pendingIndices.has(index) ? SENDING_DELIVERY : outgoingUnresolved ? attemptDelivery(outgoingAlias!) : acp?.computePoolWait && message.acpPromptNotSent ? POOL_WAIT_DELIVERY : undefined}
                        deliveryActions={unsentByLoadedIndex.has(index) ? <OutgoingRecoveryActions
                          onEdit={() => beginEditingUnsentMessage(index + historyStartIndex, message.content)}
                          onRetry={unsentByLoadedIndex.get(index)!.retryable ? () => unsentActionsRef.current.retryUnsent(index + historyStartIndex) : undefined}
                          onRemove={() => unsentActionsRef.current.removeUnsent(index + historyStartIndex)}
                          editDisabled={unsentActionsDisabled || !acp?.editableUnsentMessageIndices?.includes(index + historyStartIndex)}
                          editDisabledReason={!acp?.editableUnsentMessageIndices?.includes(index + historyStartIndex) ? "This input cannot currently be edited locally. Check the latest chat history before editing." : undefined} retryDisabled={unsentActionsDisabled} removeDisabled={unsentActionsDisabled} />
                          : nativeDirectReceipt && !nativeDirectReceipt.sending ? <OutgoingRecoveryActions
                            retryUnavailable={!receiptRetryAvailable(nativeDirectReceipt.prompt)}
                            onRetry={receiptRetryAvailable(nativeDirectReceipt.prompt) ? () => unsentActionsRef.current.retryUnsentReceipt({ id: nativeDirectReceipt.prompt.id!, revision: nativeDirectReceipt.prompt.revision! }) : undefined}
                            retryDisabled={unsentReceiptDeleteDisabled}
                            onRemove={() => unsentActionsRef.current.removeUnsent(-1, { id: nativeDirectReceipt.prompt.id!, revision: nativeDirectReceipt.prompt.revision! })}
                            removeDisabled={unsentReceiptDeleteDisabled} /> : undefined}
                        disclosureState={disclosureState}
                        index={index + historyStartIndex}
                        assistantLabel={reviewAssistantLabel(messageProviderName, message)}
                        sessionId={session.id}
                        sessionParentChatId={session.parentChatId}
                        sessionBranchFromMessageIndex={session.branchFromMessageIndex}
                        sessionBranchMessageEdited={session.branchMessageEdited}
                        branchSessions={branchSessions}
                        actionsDisabled={session.importedReadOnly || !canChangeProvider || branchingMessageIndex !== null || unsentProjection.pendingIndices.has(index) || Boolean(nativeDirectReceipt)}
                        planActions={index === latestPlanMessageIndex ? activePlanActions : undefined}
                        workingMode={workingDisplayMode}
                        retryInPlace={index === retryInPlaceMessageIndex}
                        onBeginEdit={beginEditingMessage}
                        onCreateBranch={createMessageBranch}
                        onSelectBranch={selectMessageBranch}
                        onSelectTool={selectPersistedTool}
                      />
                    )}
                    {message.role === 'user' && message.managedOriginRunId && <InitialManagedSubagentGroup runId={message.managedOriginRunId} sourceChatId={session.id} />}
                    {message.role === 'user' && heading}
                    {renderTimelineAfterUser && index === turnUserMessageIndex && (
                      <div data-message-index={turnAssistantMessageMatches ? turnAssistantMessageIndex + historyStartIndex : undefined}>
                      <MessageFrame
                        key={`turn-${turnSerial}-after-user`}
                        role="assistant"
                        assistantLabel={reviewAssistantLabel(currentProviderName, messages[turnAssistantMessageIndex] ?? messages[turnUserMessageIndex])}
                        streaming={Boolean(acp?.processing)}
                      >
                        <TurnTimelineContent
                          disclosureState={liveWorkDisclosure}
                          key={`turn-${turnSerial}-after-user-content`}
                          startedAt={turnClockStart}
                          interrupted={Boolean(messages[turnAssistantMessageIndex]?.interrupted)}
                          stopReason={messages[turnAssistantMessageIndex]?.stopReason}
                          events={turnEvents}
                            tools={liveTools}
                            planSummary={acp?.planSummary ?? ''}
                            planEntries={livePlanEntries}
                            planActions={activePlanActions}
                            pendingPermission={pendingPermission ?? null}
                            pendingUserInput={pendingUserInput ?? null}
                            waitIsStale={acp?.waitIsStale}
                            waitStaleReason={acp?.waitStaleReason}
                            waitSeconds={acp?.waitSeconds}
                            onSelectTool={selectLiveTool}
                            onResolvePermission={resolveLivePermission}
                          onCancelTurn={cancelLiveTurn}
                          onStopRuntime={stopLiveRuntime}
                          sourceChatId={session.id}
                          active={Boolean(acp?.processing)}
                          workingMode={workingDisplayMode}
                          workedSeconds={turnWorkedDisplaySeconds}
                        />
                      </MessageFrame>
                      </div>
                    )}
                  </div>
                  </WorkSectionContext.Provider>
                )
              })
                const outgoingRows = [...outgoingReceipts.filter((prompt) => {
                  const index = prompt.receipt ? outgoingPresentation.receiptNativeIndexByKey.get(JSON.stringify([prompt.receipt.id, prompt.receipt.revision])) : undefined
                  // A bound but hidden/off-page native row cannot stand in for the direct receipt's bytes/actions.
                  return index === undefined || nativeRows[index - earliestRenderedMessageIndex] == null
                }).map((prompt) => {
                  const alias = prompt.receipt ? outgoingPresentation.byReceiptId.get(prompt.receipt.id) : undefined
                  const nativeReceipt = (acp?.unsentDirectPrompts ?? []).find(entry => entry.id === prompt.receipt?.id && entry.revision === prompt.receipt?.revision)
                  // Explicit Retry prepares the exact native receipt; nothing here infers delivery or replays on mount.
                  return { attempt: alias, node: outgoingSlot(alias?.key ?? prompt.receipt?.id ?? String(prompt.messageIndex),
                    outgoingMessage(prompt.receipt?.id ?? String(prompt.messageIndex), prompt.text, prompt.attachments, alias?.createdAt),
                    prompt.sending ? SENDING_DELIVERY : RECEIPT_DELIVERY,
                    !prompt.sending && prompt.receipt ? <OutgoingRecoveryActions
                      retryUnavailable={!nativeReceipt || !receiptRetryAvailable(nativeReceipt)}
                      onRetry={nativeReceipt && receiptRetryAvailable(nativeReceipt) ? () => unsentActionsRef.current.retryUnsentReceipt(prompt.receipt!) : undefined}
                      retryDisabled={unsentReceiptDeleteDisabled}
                      onRemove={() => unsentActionsRef.current.removeUnsent(prompt.messageIndex, prompt.receipt)} removeDisabled={unsentReceiptDeleteDisabled} /> : undefined,
                    prompt.receipt?.id) }
                }), ...outgoingPresentation.tail.map((attempt) => ({ attempt,
                  node: outgoingSlot(attempt.key, outgoingMessage(attempt.key, attempt.text, attempt.attachments, attempt.createdAt),
                    outgoingPresentation.retainedUnknownKeys.has(attempt.key) ? LOCAL_UNCONFIRMED_DELIVERY : attemptDelivery(attempt)),
                }))]
                // A discarded native row may be hidden before an action can safely retire its display alias.
                // Keep that unresolved alias rendered now, rather than unmounting it and reviving it after trim.
                // Exact receipts already rendered above keep their own precedence; this adds no recovery authority.
                const outgoingKeys = new Set(outgoingRows.flatMap(({ attempt }) => attempt ? [attempt.key] : []))
                for (const [index, attempt] of outgoingPresentation.byLoadedIndex) {
                  if (messages[index]?.acpPromptDiscarded !== true || nativeRows[index - earliestRenderedMessageIndex] != null || outgoingKeys.has(attempt.key)) continue
                  outgoingKeys.add(attempt.key)
                  outgoingRows.push({ attempt, node: outgoingSlot(attempt.key,
                    outgoingMessage(attempt.key, attempt.text, attempt.attachments, attempt.createdAt), LOCAL_UNCONFIRMED_DELIVERY) })
                }
                // Captured indices place display rows only; they never identify or confirm a native message.
                // Keep one flat keyed list so a receipt/native alias retains the same outer row and article.
                // Verbatim, not Markdown: a link label must not hide text from the person approving what will be sent.
                if (automationHeld) outgoingRows.push({ attempt: undefined, node: <div key={automationPromptRowKey(session.id)} className="space-y-1" data-outgoing-message="">
                  <ConversationTurn role="user" assistantLabel="" delivery={AUTOMATION_WAITING_DELIVERY}><p className="m-0 whitespace-pre-wrap break-words">{session.automationPendingPrompt}</p></ConversationTurn>
                </div> })
                const attemptOrder = new Map(outgoingAttempts.map((attempt, ordinal) => [attempt.key, ordinal]))
                const anchoredRows = outgoingRows.flatMap(({ attempt, node }, sourceIndex) => attempt ? [{
                  boundary: attempt.nativeIndex, ordinal: attemptOrder.get(attempt.key)!, sourceIndex, node,
                }] : []).sort((left, right) => left.boundary - right.boundary || left.ordinal - right.ordinal)
                const rows: ReactNode[] = []
                const placed = new Set<number>()
                let nextAnchor = 0
                nativeRows.forEach((row, visibleIndex) => {
                  const boundary = historyStartIndex + earliestRenderedMessageIndex + visibleIndex
                  while (nextAnchor < anchoredRows.length && anchoredRows[nextAnchor].boundary <= boundary) {
                    const anchored = anchoredRows[nextAnchor++]
                    rows.push(anchored.node)
                    placed.add(anchored.sourceIndex)
                  }
                  // Hidden/null native slots still preserve their original raw-index boundary.
                  rows.push(row)
                })
                // Cold receipts retain their fallback slots. Unreached local rows keep capture order in the remaining slots.
                const trailingRows = outgoingRows.filter((_, sourceIndex) => !placed.has(sourceIndex))
                return [...rows, ...trailingRows.map(({ attempt, node }) => attempt ? anchoredRows[nextAnchor++].node : node),
                  ...(session.automationTokenName ? [<AutomationStartQuestion key="automation-start-question" session={session} open={automationHeld} error={automationStartError} onStart={startAutomationChat} />] : [])]
  }, [acp, automationHeld, automationStartError, startAutomationChat, activePlanActions, activeWorkSectionFirstIndex, beginEditingMessage, beginEditingUnsentMessage, branchSessions, branchingMessageIndex, canChangeProvider, cancelLiveTurn, collapsibleWorkSections, createMessageBranch, currentProviderId, currentProviderName, earliestRenderedMessageIndex, historyStartIndex, latestPlanMessageIndex, livePlanEntries, liveTools, liveWorkDisclosure, messages, outgoingAttempts, outgoingPresentation, outgoingReceipts, pendingPermission, pendingUserInput, providers, redundantStreamingMessageIndex, renderTimelineAfterUser, renderTimelineAtAssistant, resolveLivePermission, retryInPlaceMessageIndex, savedWorkDisclosures, searchNavigation, sectionControls, selectLiveTool, selectMessageBranch, selectPersistedTool, session, stopLiveRuntime, turnAssistantMessageIndex, turnAssistantMessageMatches, turnClockStart, turnEvents, turnSerial, turnUserMessageIndex, turnWorkedDisplaySeconds, unsentActionsDisabled, unsentByLoadedIndex, unsentProjection, unsentReceiptDeleteDisabled, visibleMessages, transcriptDay, transcriptTimezoneOffset, workSections, workingDisplayMode])
  // The fork/edited row is marked so CSS can move or dim only the rows after it (`[data-motion-anchor] ~ *`).
  useLayoutEffect(() => {
    const list = messageListRef.current
    if (!list) return
    const target = messageMotionAnchor === null ? null : list.querySelector(`:scope > [data-message-index="${messageMotionAnchor}"]`)
    list.querySelectorAll(':scope > [data-motion-anchor]').forEach((row) => { if (row !== target) row.removeAttribute('data-motion-anchor') })
    target?.setAttribute('data-motion-anchor', '')
  }, [messageMotionAnchor, transcriptRows])

  // The memoized input calls these through a ref, so stream renders keep its props equal and skip it.
  const composerInputHandlers: ComposerInputHandlers = {
    onChange: (value, selection, images) => {
      if (editingMessageIndex !== null) {
        setEditingMessageText(value)
        if (images) {
          const kept = editingMessageAttachments.filter((attachment) => !placedEditingImageIds.has(attachment.id) || !isImageAttachment(attachment))
          setEditingMessageAttachments(withImageOrder([...kept, ...editingOriginalAttachments.filter((attachment) => isImageAttachment(attachment) &&
            images.includes(attachment.id) && !kept.some((candidate) => candidate.id === attachment.id && isImageAttachment(candidate)))], images))
        }
        return
      }
      if (images) {
        const before = placedImages(draftStore.get().text, paneAttachments().filter(isImageAttachment)).map((place) => place.id)
        textImageIdsRef.current = images
        placeComposerImages(session.id, before, images)
        textAttachmentsRef.current = paneAttachments()
        // One image can replace another of its name without changing the text, which alone would start the save.
        scheduleComposerDraftSave()
      }
      setDraft(value, selection)
      // Plain typing only reaches ChatView when one of these is open.
      if (slashGroup) setSlashGroup('')
      if (permissionMenuOpen) setPermissionMenuOpen(false)
    },
    onSelect: (selection) => {
      const text = draftStore.get().text
      if (text.includes('/') || text.includes('@')) setComposerSelection(selection)
    },
    onKeyDown: onComposerKeyDown,
    // Leaving the input closes the @ list for this word instead of leaving it drawn over the chips.
    onBlur: () => { if (activeMentionToken) setDismissedMention(`${activeMentionToken.start}:${activeMentionToken.query}`) },
    onPaste: (event) => { if (editingMessageIndex === null) onComposerPaste(event) },
    hasImage: (id) => editingMessageIndex !== null ? editingOriginalAttachments.some((attachment) => attachment.id === id) : composerImageAvailable(session.id, id),
    pasteImage: (id, elsewhere) => {
      if (editingMessageIndex !== null) return !elsewhere && editingOriginalAttachments.some((attachment) => attachment.id === id) ? id : null
      if (!elsewhere) return composerImageAvailable(session.id, id) ? id : null
      const source = composerAttachmentsFor(session.id).find((attachment) => attachment.id === id && attachment.status === 'ready')
      if (!source) return null
      const copy = { ...source, id: `${Date.now()}-${Math.random().toString(16).slice(2)}-${source.name}` }
      setComposerAttachments((current) => [...current, copy])
      return copy.id
    },
  }
  const composerInputHandlersRef = useRef(composerInputHandlers)
  composerInputHandlersRef.current = composerInputHandlers

  return (
    <FileInspectionProvider chatId={session.id}>
    <div className="relative h-full flex overflow-hidden"
      onPointerDownCapture={() => {
        const revision = session.attentionRevision
        if (revision) void useAppStore.getState().acknowledgeChatAttention(session.id, revision)
      }}
      onKeyDownCapture={() => {
        const revision = session.attentionRevision
        if (revision) void useAppStore.getState().acknowledgeChatAttention(session.id, revision)
      }}
      style={{ background: 'var(--bg)' }}>
      {providerHandoffTarget && (
        <ProviderHandoffDialog
          sourceName={currentProviderName}
          targetName={providerHandoffTargetName}
          blockedReason={providerHandoffBlockedReason}
          versionNote={providerHandoffVersionNote}
          override={acp?.providerSwitchOverride}
          activeGoal={Boolean(activeGoal)}
          loweredPermissionNotice={providerHandoffLoweredPermissionNotice}
          targetManagesPermissions={providerHandoffTargetCapabilities?.structuredPermissionControl === 'provider'}
          extraResetItem={COMPUTER_USE_ENABLED && computerUseMode ? 'Computer Use, which turns off' : undefined}
          onCancel={() => setProviderHandoffTargetId('')}
          onConfirm={async () => {
            let refusal = ''
            const changed = await setSessionProvider(session.id, providerHandoffTarget.id, (reason) => { refusal = reason }, (acp?.providerSwitchOverride ?? 'none') !== 'none')
            // That sentence directs clients with no dialog; this one is about to show the warning itself.
            if (!changed) return refusal.replace(' Accept this in the switch dialog in the desktop app.', '') || false
            // The provider has changed from here on, so a failure below must not read as a failed switch.
            if (currentSessionIdRef.current !== session.id) return true
            let modelRefusal = ''
            const modelSet = providerHandoffModelId === null || await setSessionModel(session.id, providerHandoffModelId, (reason) => { modelRefusal = reason })
            setProviderHandoffTargetId('')
            setProviderHandoffModelId(null)
            // The shared toast shows only its message, so the refusal reason stays there; the next step is detail.
            if (!modelSet) reportAppFailure(`The model was not changed, so ${providerHandoffTargetName} uses its default model.${modelRefusal ? ` ${modelRefusal}` : ''}`, 'Choose the model again from the model picker.')
            return true
          }}
        />
      )}
      {selectedToolCall && (
        <ToolCallModal
          tool={selectedToolCall}
          chatId={session.id}
          messageIndex={selectedToolCallRef?.messageId ? messages.findIndex((message) => message.id === selectedToolCallRef.messageId) + historyStartIndex : undefined}
          onClose={() => setSelectedToolCallRef(null)}
          onOpenSubAgent={selectedToolCall.isSubAgent && !isManagedSubagentTool(selectedToolCall) ? () => void openSelectedSubAgentSession() : undefined}
          accentColor={accentColor}
        />
      )}
      {!chatWorking && !historyIncomplete && selectedRepositoryFile && repositoryChanges && (
        <RepositoryDiffDialog
          chatId={session.id}
          file={selectedRepositoryFile}
          vcsType={repositoryChanges.activeVcsType}
          comparisonRef={repositoryComparisonRef}
          comparisonLabel={repositoryComparisonRef === 'chat' ? 'Since this chat began' : undefined}
          getDiff={getVcsFileDiff}
          onClose={() => setSelectedRepositoryFile(null)}
        />
      )}
      <div className="relative flex-1 flex flex-col min-w-0"
        style={showComposer ? undefined : { '--composer-dock-h': '0px' } as React.CSSProperties}>
        {showSubagentLineage && subagentParent && <nav aria-label="Subagent lineage" className="px-4 py-2 text-xs" style={{ borderBottom: '1px solid var(--border)' }}>
          <Button type="button" variant="ghost" size="sm" leadingIcon={<CornerUpLeft size={14} aria-hidden />} onClick={() => showChatInPane(subagentParent.id)}>
            Subagent of {subagentParent.name}
          </Button>
        </nav>}
        {showSubagentLineage && session.createdByChatId && <nav aria-label="Chat provenance" className="px-4 py-2 text-xs" style={{ borderBottom: '1px solid var(--border)' }}>
          {startedBy
            ? <Button type="button" size="sm" variant="ghost" leadingIcon={<CornerUpLeft size={14} aria-hidden />} onClick={() => showChatInPane(startedBy.id)}>Started by {startedBy.name}</Button>
            : <span style={{ color: 'var(--text-3)' }}>Started by a chat that is no longer available</span>}
        </nav>}
        <LinkedPullRequests chatId={session.id} />
        {COMPUTER_USE_ENABLED && <ComputerUseHistoryDialog open={computerUseHistoryOpen} history={computerUseHistory} onClose={() => setComputerUseHistoryOpen(false)} returnFocusTo={() => composerInputRef.current} />}
        <WatchPullRequestDialog chatId={session.id} open={watchPullRequestOpen} onClose={() => setWatchPullRequestOpen(false)} />
        <div className="uam-chat-viewport relative flex-1 min-h-0" data-message-navigation={messageNavigationVisible || undefined}>
          <div ref={scrollRef} className="uam-chat-transcript relative z-0 h-full overflow-auto" data-copy-surface="chat" onScroll={handleScroll}>
            <div ref={transcriptContentRef} className="uam-chat-content w-full py-4" style={{ paddingBottom: 'calc(var(--composer-dock-h, 0px) + 16px)' }}>
              {chatHistoryError && (
                <Notice tone="error" role="status" dismissible={false} title={historyRefreshFailed ? 'Chat history did not refresh' : 'Chat history did not load'} actions={
                  <Button size="sm" variant="secondary" loading={chatHistoryRetryingIds.has(session.id)} onClick={() => void retryChatHistory(session.id)}>
                    {historyRefreshFailed ? 'Reload history' : 'Retry'}
                  </Button>
                } />
              )}
              <InlineSubagentProvider key={session.id} sourceChatId={session.id} onOpenManagedRun={runId => {
                const parent = useAppStore.getState().sessions.find(candidate => candidate.id === session.id)
                if (parent) {
                  useAppStore.getState().setActiveSession(parent.id)
                  openSubagentView(parent, { kind: 'managed', runId })
                }
              }}>
              {/* One polite region per open chat, outside the busy message list: state changes only, never ticking time. */}
              <ChatAnnouncer key={session.id}>
              <ReplyAnnouncement
                working={Boolean(acp?.processing)}
                turnSerial={turnSerial}
                waitingFor={pendingPermission ? 'permission' : pendingUserInput ? 'answer' : undefined}
                failed={Boolean(currentAcpError) || acp?.lifecycleState === 'error'}
                stopReason={acp?.lastStopReason}
                // A turn with no reply (Cancel turn before any text) did not finish. Reply evidence comes from the
                // binding's own turn facts, which arrive with processing=false, before the reply row may be loaded.
                interrupted={!(latestAssistantMessageIndex > latestUserMessageIndex ||
                  (acp?.turnAssistantMessageIndex ?? -1) > (acp?.turnUserMessageIndex ?? -1) ||
                  turnEvents.some((event) => event.type === 'tool_call' || (event.type === 'assistant_text' && Boolean(event.text.trim())))) ||
                  (latestAssistantMessageIndex > latestUserMessageIndex && Boolean(latestAssistantMessage?.interrupted))}
                // The composer error alert (when it actually shows) and the stopped divider announce themselves.
                alertKey={currentAcpError && !timeoutStop && (currentAcpErrorKey !== dismissedAcpErrorKey || remoteStopForceAvailable) ? currentAcpErrorKey : ''}
                stoppedNotice={Boolean(stoppedStatusLabel)}
              />
              <SubAgentDisclosureProvider expandedTools={subagentDisclosures}>
              <div ref={messageListRef} className="uam-message-list space-y-1.5" aria-busy={historyLoading} data-message-motion={messageMotion}>
              {historyLoading && <div role="status" className="conversation-empty">
                <div className="conversation-skeleton" aria-hidden>
                  <span className="uam-skeleton conversation-skeleton__bubble" />
                  <div className="conversation-skeleton__text">
                    <span className="uam-skeleton conversation-skeleton__line" />
                    <span className="uam-skeleton conversation-skeleton__line" />
                    <span className="uam-skeleton conversation-skeleton__line conversation-skeleton__line--mid" />
                    <span className="uam-skeleton conversation-skeleton__line conversation-skeleton__line--short" />
                  </div>
                  <span className="uam-skeleton conversation-skeleton__bubble conversation-skeleton__bubble--short" />
                  <div className="conversation-skeleton__text">
                    <span className="uam-skeleton conversation-skeleton__line" />
                    <span className="uam-skeleton conversation-skeleton__line conversation-skeleton__line--short" />
                  </div>
                </div>
                <span>Loading chat history…</span>
              </div>}
              {(earliestRenderedMessageIndex > 0 || historyStartIndex > 0) && (
                <div className="flex justify-center">
                  <Button
                    variant="secondary"
                    size="sm"
                    loading={olderHistoryLoading}
                    onClick={() => {
                      if (earliestRenderedMessageIndex > 0) {
                        setRenderedMessageCount((current) => current + RENDERED_MESSAGE_BATCH_SIZE)
                      } else if (!olderHistoryLoading) {
                        setOlderHistoryLoading(true)
                        void loadOlderSessionMessages(session.id).then((loaded) => {
                          if (loaded) setRenderedMessageCount((current) => current + RENDERED_MESSAGE_BATCH_SIZE)
                        }).finally(() => {
                          setOlderHistoryLoading(false)
                        })
                      }
                    }}
                  >
                    Show earlier messages
                  </Button>
                </div>
              )}
              {transcriptRows}
              {acp?.computePoolWait && (
                <div data-testid="compute-pool-wait" role="status" className="uam-turn-starting px-4 py-2 text-xs" style={{ color: 'var(--text-3)' }}>
                  <span className="conversation-work__heading">
                    <span className="conversation-work__live" aria-hidden />
                    <span>{acp.computePoolWait.message ?? `Waiting for ${acp.computePoolWait.poolName} slot (${acp.computePoolWait.inUse}/${acp.computePoolWait.limit} in use)`}</span>
                  </span>
                  {acp.computePoolWait.runAnyway && (
                    <Button size="sm" variant="ghost" className="ml-2" onClick={() => void useAppStore.getState().runHeldWorkAnyway(session.id)}>Run anyway</Button>
                  )}
                </div>
              )}
              {acp?.processing && !acp.computePoolWait && turnEvents.length === 0 && (activeWorkMessageIndex < 0 || unsentProjection.hiddenIndices.has(activeWorkMessageIndex)) && (
                <div
                  data-testid="turn-starting"
                  className="uam-turn-starting px-4 py-2 text-xs"
                  style={{ color: 'var(--text-3)' }}
                >
                  <ConversationWork
                    headerOnly active startedAt={turnClockStart} duration="0s"
                    disclosureState={liveWorkDisclosure} events={[]} tools={[]}
                    onSelectTool={selectLiveTool}
                  />
                </div>
              )}
              {(turnEvents.length > 0 || pendingPermission || pendingUserInput) &&
                !renderTimelineAfterUser && !renderTimelineAtAssistant &&
                (!completedFallbackAlreadyPersisted || pendingPermission || pendingUserInput) && (
                <MessageFrame
                  key={`turn-${turnSerial}-fallback`}
                  role="assistant"
                  assistantLabel={reviewAssistantLabel(currentProviderName, messages[turnAssistantMessageIndex] ?? messages[turnUserMessageIndex])}
                  streaming={Boolean(acp?.processing)}
                >
                  <WorkSectionContext.Provider value={activeWorkSectionId ? ALWAYS_OPEN_WORK_SECTION : null}>
                  <TurnTimelineContent
                    disclosureState={liveWorkDisclosure}
                    key={`turn-${turnSerial}-fallback-content`}
                    startedAt={turnClockStart}
                          interrupted={Boolean(messages[turnAssistantMessageIndex]?.interrupted)}
                          stopReason={messages[turnAssistantMessageIndex]?.stopReason}
                          events={turnEvents}
                      tools={liveTools}
                      planSummary={acp?.planSummary ?? ''}
                      planEntries={livePlanEntries}
                      planActions={activePlanActions}
                      pendingPermission={pendingPermission ?? null}
                      pendingUserInput={pendingUserInput ?? null}
                      waitIsStale={acp?.waitIsStale}
                      waitStaleReason={acp?.waitStaleReason}
                      waitSeconds={acp?.waitSeconds}
                      onSelectTool={selectLiveTool}
                      onResolvePermission={resolveLivePermission}
                    onCancelTurn={cancelLiveTurn}
                    onStopRuntime={stopLiveRuntime}
                    sourceChatId={session.id}
                    active={Boolean(acp?.processing)}
                    workingMode={workingDisplayMode}
                    workedSeconds={turnWorkedSeconds}
                  />
                  </WorkSectionContext.Provider>
                </MessageFrame>
              )}
              {!chatWorking && !historyIncomplete && (repositoryChanges || (isGitWorktree && latestAssistantMessage?.checkpointSha)) && (() => {
                const files = repositoryChanges && !repositoryChanges.error ? repositoryChanges.changedFiles : []
                const totals = changedLineTotals(files)
                // Only a failed read is always open. Before the first read a worktree chat has its checkpoint to show already.
                const collapsible = files.length > 0 || !repositoryChanges
                const open = !collapsible || changesOpenFor === session.id
                // The checkpoint shows the toggle before the first read, so it stays, with its focus, when that read fails.
                const hasToggle = collapsible || Boolean(isGitWorktree && latestAssistantMessage?.checkpointSha)
                const heading = (
                  <span className="flex min-w-0 flex-wrap items-baseline gap-x-2">
                    <span>Changes from this chat</span>
                    {repositoryChanges && !repositoryChanges.error && <>
                      <span className="font-normal" style={{ color: 'var(--text-3)' }}>{files.length} changed file{files.length === 1 ? '' : 's'}</span>
                      <span className="flex gap-2 font-mono font-normal">
                        <span style={{ color: 'var(--success)' }}>+{totals.additions}</span>
                        <span style={{ color: 'var(--error)' }}>-{totals.deletions}</span>
                      </span>
                    </>}
                  </span>
                )
                return (
                <section
                  aria-label="Review changes"
                  className="uam-changes-card overflow-hidden rounded-md text-xs"
                  style={{ border: '1px solid var(--border)', background: 'var(--surface)' }}
                >
                  <div className="uam-changes-card__header">
                    {hasToggle ? (
                      <RowButton className="uam-changes-card__toggle" aria-expanded={open} aria-disabled={!collapsible || undefined} aria-controls={changesPanelId} onClick={() => { if (collapsible) setChangesOpenFor(open ? '' : session.id) }}>
                        {collapsible && <ChevronRight className="uam-tree-chevron" data-open={open} size={14} aria-hidden style={{ color: 'var(--text-3)' }} />}
                        {heading}
                      </RowButton>
                    ) : <div className="uam-changes-card__toggle">{heading}</div>}
                    <Button type="button" size="sm" variant="secondary" aria-label="Open commit panel" onClick={() => setCommitPanelOpen(true)}>
                      Open commit panel
                    </Button>
                  </div>
                  <div id={changesPanelId} className="uam-changes-card__panel" data-open={open || undefined}>
                    <Reveal open={open} className="uam-changes-card__body">
                      {repositoryChanges?.error && (repositoryBaselineMissing ? (
                        <p role="status" className="px-3 py-2" style={{ color: 'var(--text-2)' }}>Unavailable for this chat. {repositoryChanges.error}</p>
                      ) : (
                        <div className="px-3 pt-2"><Notice tone="error" title="Changes did not load" dismissible={false}
                          actions={<Button type="button" size="sm" variant="secondary" onClick={() => setRepositoryReviewRetry((count) => count + 1)}>Retry</Button>}>{repositoryChanges.error}</Notice></div>
                      ))}
                      {repositoryChanges?.warning && !repositoryChanges.error && (
                        <p role="status" className="px-3 py-2" style={{ color: 'var(--text-2)' }}>{repositoryChanges.warning}</p>
                      )}
                      {repositoryChanges && collapsible && (
                        <ChangedFilesTree
                          files={files}
                          selectedPath={selectedRepositoryFile?.path}
                          onOpenFile={setSelectedRepositoryFile}
                          mergeTrackingPath={isSvnMergeTrackingRow(repositoryChanges, '.') ? '.' : undefined}
                        />
                      )}
                      {isGitWorktree && latestAssistantMessage?.checkpointSha && (
                        <div className="uam-changes-card__footer" style={{ color: 'var(--text-2)' }}>
                          <span>This completed turn has an isolated Git checkpoint.</span>
                          <Button type="button" size="sm" variant="secondary" disabled={workspaceActionsDisabled} loading={workspaceActionBusy} onClick={() => void rollbackLatestTurn()}>
                            Roll back turn
                          </Button>
                        </div>
                      )}
                    </Reveal>
                  </div>
                </section>
                )
              })()}
              <ChatStatusStrip open={historyRefreshShown && historyRefreshing} tone="info" scene={<RefreshingScene />} title="Refreshing history" />
              <ChatStatusStrip open={Boolean(acp?.compacting)} tone="info" scene={<CompactingScene />} title="Compacting context" />
              {CLAUDE_ENABLED && <ChatStatusStrip open={waitingForLimit} tone="info" scene={<SleepingScene />} title="Waiting for Claude's five-hour limit to reset" continuesAt={acp?.limitResetsAt} />}
              <SubagentWaitStatus binding={acp} />
              <ChatStatusStrip open={Boolean(stoppedStatusLabel)} tone="warning" scene={<SleepingScene />} title={stoppedStatusLabel} timeMode="since" />
              {acp && timeoutStop && timeoutStopShown && (
                <TimeoutStopNotice
                  key={currentAcpErrorKey}
                  timeoutStop={timeoutStop}
                  onRestart={timeoutStop.kind === 'loop' ? restartLoopedTurn : restartTimedOutTurn}
                  restartLabel={loopRestartsInNewChat ? 'Continue in new chat' : 'Restart'}
                  queueHeld={queueHeld}
                  onDismiss={() => setDismissedAcpErrorKey(currentAcpErrorKey)}
                  copyAction={<CopyTextButton text={buildAcpErrorCopyText({ ...acp, lastError: currentAcpError }, currentErrorTitle)} label="Copy error" title="Copy error details" />}
                />
              )}
              </div>
              </SubAgentDisclosureProvider>
              </ChatAnnouncer>
              </InlineSubagentProvider>
            </div>
            {/* Follow the padded end so the latest output clears the floating composer. */}
            <div ref={bottomRef} />
          </div>
          {session.messagesDigest && <MessageNavigationRail key={session.id}
            userMessageIndices={navigableUserMessageIndices} startIndex={historyStartIndex} messages={messages}
            currentIndex={searchNavigation?.messageIndex ?? Math.max(0, historyStartIndex + messages.length - 1)}
            viewportRef={scrollRef} busy={searchNavigation?.phase === 'loading'}
            onNavigate={(index) => { isNearBottomRef.current = false; void useAppStore.getState().jumpToSessionMessage(session.id, index) }} />}
          {showScrollToBottom && (
            <div className="pointer-events-none absolute inset-x-0 z-10 flex justify-center" style={{ bottom: 'calc(var(--composer-dock-h, 0px) + 12px)' }}>
              <IconButton
                icon={<ArrowDown size={16} />}
                label="Scroll to bottom"
                tooltip="Jump to the latest message"
                variant="solid"
                className="pointer-events-auto shadow-md"
                onClick={scrollToBottom}
              />
            </div>
          )}
        </div>

        <div ref={showComposer ? composerDockRef : undefined} className={showComposer ? `uam-composer-dock${composerCentred ? ' uam-composer-dock--centred' : ''}` : 'contents'}>
        <Dialog open={Boolean(displayedGoal && goalsPopupOpen)} zIndex={1000} id={goalsPopupId} panelRef={goalsPopupRef} label="Chat goals" title="Goal" closeLabel="Close goal"
          onEscape={escapeGoalEdit} onClose={() => setGoalsPopupOwner(null)} finalFocus={() => goalsTriggerRef.current} onMouseDown={(event) => event.stopPropagation()}>
          {displayedGoal && <>
            <GoalBanner key={goalOwner}
              goal={displayedGoal}
              onComplete={handleCompleteGoal}
              onPause={handlePauseGoal}
			onResume={session.importedReadOnly ? undefined : () => void handleResumeGoal()}
              onRestart={session.importedReadOnly ? undefined : () => void runGoalMutation(
                () => resumeGoal(session.id, displayedGoal.id, true), 'Failed to restart goal.',
              )}
              turnRunning={Boolean(acp?.processing || cli?.processing)}
              resumePending={goalSubmitting}
              onRemove={handleRemoveGoal}
              onEdit={displayedGoal.executionOwner !== 'provider' && displayedGoal.status !== 'complete' ? handleEditGoal : undefined}
              workerModelLabel={displayedGoalWorkerLabel}
              reviewerModelLabel={displayedGoalReviewerLabel}
              attentionSource={session.attentionSource}
              editing={goalEditing}
              onEditingChange={setGoalEditing}
            />
          </>}
        </Dialog>

        {composerCentred && <div className="uam-composer-region uam-composer-centre-heading">What would you like to work on?</div>}
        <form
          ref={composerFormRef}
          onSubmit={(event) => {
            if (!questionInComposer) return submit(event)
            event.preventDefault()
            questionSubmitRef.current?.()
          }}
          className={showComposer ? "flex min-h-0 flex-col justify-end" : "contents"}
        >
            <div className={showComposer ? "uam-chat-content uam-composer-region flex flex-col p-3" : "uam-chat-content flex min-h-0 flex-col"}>
            <ConfirmDialog
              open={confirmYolo}
              title="Enable YOLO?"
              confirmLabel="Enable YOLO"
              tone="danger"
              onCancel={() => setConfirmYolo(false)}
              onConfirm={() => {
                setConfirmYolo(false)
                void applyPermissionMode('yolo').then((result) => showPermissionResult(result, 'Failed to change permission mode to YOLO.'))
              }}
            >
              YOLO automatically approves permission requests in this chat, including commands and file changes.{COMPUTER_USE_ENABLED && ' Enabling Computer Use still asks for approval.'}
            </ConfirmDialog>
            <ConfirmDialog
              open={rollbackConfirmation !== null}
              title="Roll back workspace?"
              confirmLabel="Roll back turn"
              tone="danger"
              busy={workspaceActionBusy}
              onCancel={() => setRollbackConfirmation(null)}
              confirmDisabled={rollbackConfirmation !== null && rollbackConfirmation.commits.length > 0 && !rollbackConfirmation.undoCommits && !rollbackConfirmation.diffKeepingCommits}
              onConfirm={() => void confirmLatestTurnRollback()}
            >
              {rollbackConfirmation && <TurnRollbackDetails rollback={rollbackConfirmation}
                onUndoCommitsChange={(undoCommits) => setRollbackConfirmation({ ...rollbackConfirmation, undoCommits })} />}
            </ConfirmDialog>
            <ConfirmDialog
              open={confirmDiscardWorktree}
              title="Discard this chat's worktree?"
              confirmLabel="Discard & return"
              tone="danger"
              onCancel={() => setConfirmDiscardWorktree(false)}
              onConfirm={() => { setConfirmDiscardWorktree(false); void runWorkspaceAction('discard') }}
            >
              This deletes the worktree and its branch{session.workspaceBranchName ? <> <span className="font-mono">{session.workspaceBranchName}</span></> : null}, with every uncommitted file and every commit made only there. The chat then works in its original folder again. This cannot be undone.
            </ConfirmDialog>
            {/* Scrolls when the pane is too short for every notice, so each button stays in reach above the message box. */}
            <div className="uam-composer-notices">
            {!providerSupported && (
              <Notice key={`unsupported:${currentProviderId}`} tone="warning" title="Provider unavailable" dismissLabel="Dismiss unsupported provider warning">
                {unsupportedProviderMessage}
              </Notice>
            )}
            {geminiThinkingUnverified && (
              <Notice tone="info" title="Using Default thinking" dismissLabel="Dismiss Default thinking notice">
                {currentProviderName}'s version could not be checked, so a launch now uses Default thinking instead of your saved level. Check Settings &gt; CLI Version.
              </Notice>
            )}
            {!session.importedReadOnly && <VcsFollowChoice conflict={composerRepository?.conflict} executionHostId={session.executionHostId} />}
            {savedWorktree && (
              <Notice tone="warning" title="Worktree removed, changes saved" dismissible={false}
                actions={<Button type="button" size="sm" variant="secondary" loading={restoringWorktree} onClick={() => void restoreWorktree()}>Restore worktree</Button>}>
                Restore puts the folder back with {savedWorktree.fileCount === 1 ? 'its changed file' : savedWorktree.fileCount > 0 ? `its ${savedWorktree.fileCount} changed files` : 'its commits'}. This chat cannot continue without it.
              </Notice>
            )}
            {session.importedReadOnly && (
              <Notice tone="warning" title="Imported transcript" dismissLabel="Dismiss imported transcript notice">
                This portable transcript is read-only and cannot start a provider. Create a new chat in a workspace to continue.
              </Notice>
            )}
            {/* The notice is the only place Treat as stopped is offered, so it cannot be dismissed while it is. */}
            {acp && currentAcpError && (currentAcpErrorKey !== dismissedAcpErrorKey || remoteStopForceAvailable) && !timeoutStop && (
              <Notice
                key={remoteStopForceAvailable ? 'unconfirmed-stop' : 'error'}
                tone="error"
                title={currentErrorTitle}
                dismissible={!remoteStopForceAvailable}
                dismissLabel="Dismiss composer error"
                onDismiss={() => setDismissedAcpErrorKey(currentAcpErrorKey)}
                actions={<>
                  {remoteStopForceAvailable && <Button type="button" size="sm" variant="secondary" onClick={() => setForceStopConfirmFor(session.id)}>Treat as stopped</Button>}
                  <CopyTextButton text={buildAcpErrorCopyText({ ...acp, lastError: currentAcpError }, currentErrorTitle)} label="Copy error" title="Copy error details" />
                </>}
              >
                {currentAcpError}
              </Notice>
            )}
            <ConfirmDialog
              open={remoteStopForceAvailable && forceStopConfirmFor === session.id}
              title="Treat this chat as stopped?"
              confirmLabel="Treat as stopped"
              tone="danger"
              busy={forceStopBusy}
              onCancel={() => setForceStopConfirmFor('')}
              onConfirm={() => {
                setForceStopBusy(true)
                void treatRemoteStopAsStopped(session.id).finally(() => { setForceStopBusy(false); setForceStopConfirmFor('') })
              }}
            >
              {recoveryHost?.label || 'The remote computer'} has not confirmed that this chat's process stopped, so it may still be running there{workspaceDirectory ? ` in ${workspaceDirectory}` : ''}. UAM will stop trying to reach it and will never reconnect to that turn. The transcript is kept, and your next message starts a new process.
            </ConfirmDialog>
            {CLAUDE_ENABLED && <ConfirmDialog
              open={claudePlanPrompt !== null}
              title="Claude Plan mode"
              confirmLabel="Accept edits and proceed"
              tone="primary"
              busy={submitting}
              cancelLabel="Keep planning"
              secondaryAction={{ label: 'Review each edit', onClick: () => void resolveClaudePlanPrompt('default') }}
              onCancel={() => void resolveClaudePlanPrompt('plan')}
              onDismiss={() => setClaudePlanPrompt(null)}
              onConfirm={() => void resolveClaudePlanPrompt('acceptEdits')}
            >
              Claude Plan mode is read-only. Choose how to proceed with this prompt.
              {claudePlanPrompt && claudePlanPrompt.context.references.length > 0 && <> The prompt keeps the reference snapshots selected when you pressed Send; new selections belong to your next message.</>}
            </ConfirmDialog>}
            <InlinePromptQueue key={session.id} steerUnavailable={Boolean(acp?.computePoolWait)}
              held={queueHeld} resumeElsewhere={timeoutStopShown && timeoutStop?.kind !== 'loop' && (timeoutStop?.seconds ?? 0) > 0} onResume={(expected) => resumeQueuedAcpPrompts(session.id, expected)} prompts={acp?.queuedPrompts ?? []} disabled={steering || session.importedReadOnly}
              onEdit={(id, revision, text, retainedAttachmentIds) => editQueuedAcpPrompt(session.id, id, revision, text, retainedAttachmentIds)}
              onReorder={(expected, orderedIds) => reorderQueuedAcpPrompts(session.id, expected, orderedIds)}
              onRemove={(index, expected) => expected ? removeQueuedAcpPrompt(session.id, index, expected) : removeQueuedAcpPrompt(session.id, index)}
              onSteer={async (index, expected) => {
                const submittedSessionId = session.id
                setSteering(true)
                try { return await (expected ? steerQueuedAcpPrompt(submittedSessionId, index, expected) : steerQueuedAcpPrompt(submittedSessionId, index)) }
                finally { if (currentSessionIdRef.current === submittedSessionId) setSteering(false) }
              }}
            />
            {showQuestion && !questionInComposer && questionKey !== answeredQuestionKey && pendingUserInput && (
              <UserInputInlineCard
                key={questionKey}
                memory={questionMemory}
                input={pendingUserInput}
                sessionId={session.id}
                onResolve={(requestId, answers) => resolveAcpUserInput(session.id, requestId, answers)}
                waitIsStale={acp?.waitIsStale}
                waitStaleReason={acp?.waitStaleReason}
                waitSeconds={acp?.waitSeconds}
                onCancelTurn={cancelLiveTurn}
                onStopRuntime={stopLiveRuntime}
              />
            )}
            </div>
            {(showComposer || editTabMounted || questionTabMounted) && <div className="uam-composer-tabs" data-workspace={showComposer ? 'true' : undefined}>
            {showComposer && <div className="uam-composer-workspace-tab" data-worktree={isGitWorktree || undefined}>
              <>
                <div ref={workspaceMenuRef} className="relative shrink-0">
                  <IconButton
                    size="sm"
                    disabled={!workspaceDirectory}
                    onClick={() => {
                      setWorkspaceMenuOpen((open) => !open)
                      setGoalsPopupOwner(null)
                      setModelOpen(false)
                    }}
                    icon={<CustomIcon icon={folderIcon} fallback={<ComposerIcon name="folder" size={14} />} />}
                    label={workspaceDirectory ? 'Workspace actions' : 'Workspace not selected'}
                    aria-haspopup="menu"
                    aria-expanded={workspaceMenuOpen}
                    aria-controls={workspaceMenuOpen ? workspaceMenuId : undefined}
                    tooltipSide="bottom"
                  />
                  {remoteBrowseKey === remoteContextKey && recoveryHost && (
                    <RemoteDirectoryBrowser key={remoteContextKey} host={recoveryHost} initialPath={workspaceDirectory} onCancel={() => setRemoteBrowseKey('')} onSelect={(path) => { setRemoteBrowseKey(''); void stageDirectoryPaths([path]) }} />
                  )}
                  {workspaceMenuOpen && workspaceDirectory && (
                    <ViewportMenu
                      anchorRef={workspaceMenuRef}
                      side="top"
                      id={workspaceMenuId}
                      role="menu"
                      aria-label="Workspace actions"
                      onRequestClose={() => setWorkspaceMenuOpen(false)}
                      style={{ width: 240 }}
                    >
                      <div className="truncate px-2 py-1 text-xs" style={{ color: 'var(--text-3)' }} title={workspaceDirectory}>
                        {workspaceDirectory}
                      </div>
                      {isGitWorktree && (
                        <Tooltip label={workspaceDirectory} side="right">
                          <div className="flex items-center gap-2 px-2 py-1 text-xs" style={{ color: 'var(--green)' }}>
                            <ComposerIcon name="git-tree" size={14} />
                            <span className="truncate">{session.workspaceBranchName || 'Git worktree'}</span>
                          </div>
                        </Tooltip>
                      )}
                      {remoteComputerUseDisabled ? (
                        <div className="px-2 py-2 text-xs" style={{ color: 'var(--text-2)' }}>
                          This directory lives on the remote computer. Use this chat or its CLI view for target-side work.
                          <MenuItem className="mt-2" icon={<ComposerIcon name="terminal" size={14} />} label="Open terminal" onSelect={() => { setWorkspaceMenuOpen(false); void openWorkspaceTerminal() }} />
                          <MenuItem icon={<ComposerIcon name="folder" size={14} />} label="Attach remote directory" disabled={!recoveryHost || recoveryHost.runnerStatus !== 'ready' || workspaceActionBusy} onSelect={() => { setWorkspaceMenuOpen(false); setRemoteBrowseKey(remoteContextKey) }} />
                          <label className="mt-2 grid gap-1">
                            Move this chat to
                            <select aria-label="Move chat workspace" value={remoteMoveFolderId} disabled={remoteMoveDisabled} onChange={(event) => setRemoteMoveFolderId(event.target.value)} className="px-2 py-1" style={{ background: 'var(--bg)', color: 'var(--text)', border: '1px solid var(--border)' }}>
                              <option value="">Select workspace on {recoveryHost?.label || 'this host'}</option>
                              {workspaceFolders.filter((folder) => folder.executionHostId === session.executionHostId && folder.id !== session.folderId).map((folder) => <option key={folder.id} value={folder.id}>{folder.name} · {folder.directory}</option>)}
                            </select>
                          </label>
                          <MenuItem nativeDisabled disabled={remoteMoveDisabled || !remoteMoveFolderId} aria-busy={workspaceActionBusy || undefined} className="uam-menu-select__option mt-1 w-full px-2 py-2 text-left" label={workspaceActionBusy ? 'Moving chat…' : 'Move chat'} onClick={() => void moveRemoteWorkspace()} />
                          <div className="mt-1">History and goals stay with this chat. A new provider session starts in the selected workspace.</div>
                          {Boolean(acp?.running || cli?.running) && <div className="mt-1">Stop the chat before moving its workspace.</div>}
                          <label className="mt-2 flex items-center gap-2">
                            <input type="checkbox" checked={session.remoteRecoveryEnabled ?? false} disabled={!recoveryHost?.startupEnabled || recoveryHost.startupStatus !== 'enabled'} onChange={(event) => {
                              void sendToCEF({ action: 'setChatRemoteRecovery', payload: { chatId: session.id, enabled: event.target.checked } }).then((response) => {
                                if (!response.ok) setWorkspaceFeedback({ tone: 'error', message: 'Chat recovery could not be saved.', detail: failureDetail(response.error) })
                              })
                            }} />
                            Recover this chat after host restart
                          </label>
                          {(!recoveryHost?.startupEnabled || recoveryHost.startupStatus !== 'enabled') && <div className="mt-1">Enable runner startup in SSH host settings first.</div>}
                          {session.remoteRecoveryState === 'blocked' && <div className="mt-1" role="status">Recovery blocked. Review the last turn before retrying.</div>}
                        </div>
                      ) : (
                        <>
                          <MenuItem icon={<ComposerIcon name="folder" size={14} />} label="Open workspace" onSelect={() => { setWorkspaceMenuOpen(false); void openWorkspace() }} />
                          <MenuItem icon={<ComposerIcon name="editor" size={14} />} label="Open in editor" onSelect={() => { setWorkspaceMenuOpen(false); void openWorkspaceEditor() }} />
                          <MenuItem icon={<ComposerIcon name="terminal" size={14} />} label="Open terminal" onSelect={() => { setWorkspaceMenuOpen(false); void openWorkspaceTerminal() }} />
                          <div className="my-1 border-t" style={{ borderColor: 'var(--border)' }} />
                          {!isGitWorktree ? (
                            <MenuItem icon={<ComposerIcon name="git-tree" size={14} />} label="Create worktree" disabled={workspaceActionsDisabled} onSelect={() => { setWorkspaceMenuOpen(false); void runWorkspaceAction('create') }} />
                          ) : (
                            <>
                              <MenuItem label={'Discard & return'} disabled={workspaceActionsDisabled} onSelect={() => { setWorkspaceMenuOpen(false); setConfirmDiscardWorktree(true) }} />
                              <MenuItem label={'Port back'} disabled={workspaceActionsDisabled} onSelect={() => { setWorkspaceMenuOpen(false); void runWorkspaceAction('port') }} />
                            </>
                          )}
                        </>
                      )}
                      <div className="my-1 border-t" style={{ borderColor: 'var(--border)' }} />
                      <MenuItem icon={<Eye size={14} aria-hidden />} label="Watch pull request…" onSelect={() => { setWorkspaceMenuOpen(false); setWatchPullRequestOpen(true) }} />
                    </ViewportMenu>
                  )}
                </div>
                <span className="inline-flex min-w-0 items-center gap-1 truncate text-xs" title={workspaceDirectory}>
                  <span className="uam-composer-workspace-name min-w-0 max-w-[12rem] truncate">{workspaceName}</span>
                  {(composerBranch || composerChosenBase) && (!composerChosenBase
                    ? <ChatBranchPicker key={`${composerBranchScope}:${composerVcsType}`} chatId={session.id} branch={composerBranch} vcsType={composerVcsType} disabled={!canSwitchComposerBranch || branchSwitchDisabled} displayOnly={!canSwitchComposerBranch} pendingBranch={session.pendingGitBranch} disabledReason={composerBranchSwitchReason || branchSwitchDisabledReason} onSwitched={handleBranchSwitched} />
                    : <Tooltip label={`Starts from ${composerChosenBase}.${composerBranch ? ` Local copy is on ${composerBranch}.` : ''}`}>
                      <span tabIndex={0} className="inline-flex min-w-0 items-center gap-1 truncate rounded-sm" aria-label={`Base branch ${composerChosenBase}${composerBranch ? `, local copy on ${composerBranch}` : ''}`}>
                        <GitBranch size={12} aria-hidden /><span className="truncate font-mono">{composerChosenBase}</span>
                      </span>
                    </Tooltip>)}
                  {isGitWorktree && <span className="uam-composer-workspace-tab__badge">Worktree</span>}
                </span>
              </>
            </div>}
            {/* ui: raw button kept — goal tab look (its own status and objective layout); Chip would add the uam-chip look */}
            {showComposer && displayedGoal && <div className="uam-composer-goal-tab" role="group" aria-label="Goal">
              {/* ui: raw button kept — tab body look; Chip would add the uam-chip look */}
              <button ref={goalsTriggerRef} type="button" aria-label="Goals" aria-expanded={goalsPopupOpen}
                aria-controls={goalsPopupOpen ? goalsPopupId : undefined} aria-haspopup="dialog"
                className="uam-composer-goal-tab__body" title={displayedGoal.objective}
                onClick={() => { setGoalsPopupOwner(goalsPopupOpen ? null : goalOwner); setGoalEditing(false); setWorkspaceMenuOpen(false); setModelOpen(false) }}
                onKeyDown={(event) => {
                  if (event.key === 'ArrowDown' || event.key === 'ArrowUp') { event.preventDefault(); setGoalEditing(false); setGoalsPopupOwner(goalOwner) }
                }}>
                <Target size={13} aria-hidden /><span className="uam-composer-goal-tab__objective">{displayedGoal.objective}</span>
              </button>
              {displayedGoal.executionOwner !== 'provider' && displayedGoal.status !== 'complete' && !session.importedReadOnly &&
                <IconButton size="sm" icon={<Pencil size={12} aria-hidden />} label="Edit goal" disabled={goalSubmitting} onClick={() => { setGoalEditing(true); setGoalsPopupOwner(goalOwner); setWorkspaceMenuOpen(false); setModelOpen(false) }} />}
              {displayedGoal.status === 'active' &&
                <IconButton size="sm" icon={<Square size={11} aria-hidden />} label="Stop goal" disabled={goalSubmitting} onClick={handlePauseGoal} />}
            </div>}
            <div className="uam-composer-tabs__end">
              {/* Leftmost, so the tabs beside it keep their place when Computer Use starts or ends. */}
              {COMPUTER_USE_ENABLED && <ComposerTab open={showComposer && computerUseMode && computerUseControlledByUam}>
                <div className="uam-composer-side-controls uam-composer-side-controls--neutral" role="group" aria-label="Computer use">
                  <span className="uam-composer-side-controls__pill">
                    <MousePointer2 size={12} aria-hidden />
                    <span className="truncate">{computerUsePaused ? 'Computer use paused' : 'Computer use'}</span>
                  </span>
                  <Tooltip label={computerUsePaused ? 'Resume computer use' : 'Pause computer use'}>
                    <Button type="button" size="sm" variant="ghost" className="uam-composer-pause" leadingIcon={computerUsePaused ? <Play size={12} aria-hidden /> : <Pause size={12} aria-hidden />} aria-label={computerUsePaused ? 'Resume computer use' : 'Pause computer use'} onClick={() => void toggleComputerUsePause()}>{computerUsePaused ? 'Resume' : 'Pause'}</Button>
                  </Tooltip>
                  <IconButton size="sm" icon={<History size={14} aria-hidden />} label="Computer use history" onClick={() => setComputerUseHistoryOpen(true)} />
                </div>
              </ComposerTab>}
              <ComposerTab open={questionInComposer}>
                <div className="uam-composer-side-controls" role="group" aria-label="Question">
                  <span className="uam-composer-side-controls__pill" title="The agent is waiting for your answer">
                    <MessageSquare size={12} aria-hidden />
                    Question
                  </span>
                </div>
              </ComposerTab>
              <ComposerTab open={editingMessageIndex !== null}>
                <div className="uam-composer-side-controls" role="group" aria-label="Editing message">
                  <span className="uam-composer-side-controls__pill" title={editingMessageSource.kind === 'unsent' ? 'Saving updates this unsent input' : 'Saving creates a new branch'}>
                    <Pencil size={12} aria-hidden />
                    Editing message
                  </span>
                  <IconButton size="sm" icon={<X size={14} aria-hidden />} label="Cancel edit" tooltip="Cancel edit (Esc)" disabled={branchingMessageIndex !== null} onClick={cancelEditingMessage} />
                </div>
              </ComposerTab>
              <ComposerTab open={showComposer && showSideChatControls}>{session.temporaryParentChatId ? (
                <div className="uam-composer-side-controls" role="group" aria-label="Side chat">
                  <span className="uam-composer-side-controls__pill" title="Main chat context is reference only">
                    <MessageSquareDashed size={12} aria-hidden />
                    Side chat
                  </span>
                  <IconButton size="sm" icon={<CornerUpLeft size={14} aria-hidden />} label="Return to main chat" tooltip="Back to the main chat; this side chat stays open (/side-return)" onClick={() => void navigateSide('return')} />
                  <IconButton size="sm" icon={<X size={14} aria-hidden />} label="Dismiss side chat" tooltip="Close and discard this side chat (/side-dismiss)" disabled={sideBusy} onClick={() => void navigateSide('dismiss')} />
                </div>
              ) : (
                <div className="uam-composer-side-controls">
                  <Button type="button" size="sm" variant="ghost" leadingIcon={<MessageSquareDashed size={13} aria-hidden />} title="Resume the side chat (/side)" onClick={() => void navigateSide()}>Resume side chat</Button>
                </div>
              )}</ComposerTab>
            </div>
            </div>}
            {(showComposer || editingMessageIndex !== null) && <div
              className="uam-composer-surface"
              onDragOver={(event) => event.preventDefault()}
              onDrop={onComposerDrop}
            >
            {questionInComposer && pendingUserInput && <UserInputInlineCard
              key={questionKey}
              memory={questionMemory}
              variant="composer"
              input={pendingUserInput}
              sessionId={session.id}
              onResolve={(requestId, answers) => resolveAcpUserInput(session.id, requestId, answers)}
              submitRef={questionSubmitRef}
              onSubmitStateChange={setQuestionSubmitState}
              onAnswered={() => setAnsweredQuestionKey(questionKey)}
              waitIsStale={acp?.waitIsStale}
              waitStaleReason={acp?.waitStaleReason}
              waitSeconds={acp?.waitSeconds}
              onCancelTurn={cancelLiveTurn}
              onStopRuntime={stopLiveRuntime}
            />}
            {/* The composer body stays mounted under a question so its draft, refs and menus survive; it swaps back in on answer. */}
            <div className={!questionInComposer && questionWasInComposer.current ? 'uam-swap__in' : undefined} hidden={questionInComposer}>
            {editingMessageIndex === null && <ComposerReferenceChips key={`${session.id}:${session.createdAt.getTime()}`} references={composerReferences} />}
            {editingMessageIndex === null && (markdownStoreAttachments.length > 0 || rowAttachments.length > 0) && (
              <div className="flex flex-wrap gap-2 px-3 pt-3">
                {/* Only a skill the library list has not loaded yet waits here; the rest are inline tokens in the draft. */}
                {markdownStoreAttachments.map((entry) => (
                  <ContextChip
                    key={entry.filePath}
                    kind="skill"
                    name={entry.title || entry.filePath.split(/[\\/]/).pop() || 'skill'}
                    detail={entry.filePath}
                    onRemove={() => detachMarkdownStoreEntry(session.id, entry.filePath)}
                    removeLabel={`Remove ${entry.title || 'skill'} attachment`}
                  />
                ))}
                {rowAttachments.map((attachment) => (
                  <ContextChip
                    key={attachment.id}
                    kind={attachmentChipKind(attachment)}
                    name={attachment.name}
                    detail={attachment.error || attachmentLabel(attachment)}
                    path={attachment.status === 'ready' ? attachment.path : undefined}
                    meta={attachment.status === 'staging' ? (attachment.progress === undefined ? 'copying' : `copying ${attachment.progress}%`) : undefined}
                    error={attachment.status === 'failed'}
                    onRemove={() => {
                      if (attachment.status === 'staging' || !submitInFlightRef.current) dropStagedCopy(session.id, attachment)
                      setComposerAttachments((current) => current.filter((item) => item.id !== attachment.id))
                    }}
                    removeLabel={`Remove ${attachment.name} attachment`}
                  />
                ))}
              </div>
            )}
            {slashOpen && (
                <ViewportMenu
                  anchorRef={composerInputRef}
                  side="top"
                  id={slashListboxId}
                  className="overflow-hidden"
                  style={{ width: composerInputRef.current?.getBoundingClientRect().width ?? 320, padding: 0 }}
                  role="listbox"
                  aria-label={permissionModeQuery !== undefined ? 'Permission modes' : codexOptionKind === 'reasoning' ? 'Reasoning options' : codexOptionKind === 'speed' ? 'Speed options' : OPENCODE_ENABLED && variantQuery !== undefined ? 'OpenCode variants' : mentionQuery !== undefined ? 'Context references' : 'Slash commands'}
                >
                  <div className="flex items-center gap-1.5 px-3 py-1.5 uam-label" style={{ borderBottom: '1px solid var(--border)' }}>
                    {permissionModeQuery !== undefined ? <Shield size={12} aria-hidden /> : codexOptionKind !== undefined || variantQuery !== undefined ? <Cpu size={12} aria-hidden /> : mentionQuery !== undefined ? <AtSign size={12} aria-hidden /> : <BookOpen size={12} aria-hidden />}
                    {permissionModeQuery !== undefined ? 'Permission mode' : codexOptionKind === 'reasoning' ? 'Reasoning' : codexOptionKind === 'speed' ? 'Speed' : OPENCODE_ENABLED && variantQuery !== undefined ? 'OpenCode variants' : mentionQuery !== undefined ? 'Context' : 'Commands'}
                  </div>
                  <div className="overflow-y-auto" style={{ maxHeight: 360 }}>
                  {slashMatches.map((command, index) => {
                    const active = index === activeSlashIndex
                    return (
                      // ui: raw button kept — role="option" in a listbox (aria-selected, active descendant); MenuItem is role="menuitem"
                      <button
                        key={command.id}
                        id={`${slashListboxId}-option-${index}`}
                        type="button"
                        role="option"
                        aria-selected={active}
                        aria-disabled={command.disabled || undefined}
                        aria-haspopup={command.groupEntries ? 'menu' : undefined}
                        aria-expanded={command.groupEntries ? slashGroup === command.id.slice('md-group:'.length) : undefined}
                        ref={(element) => {
                          if (active) element?.scrollIntoView?.({ block: 'nearest' })
                        }}
                        onMouseEnter={() => {
                          setSlashIndex(index)
                          if (command.id !== `md-group:${slashGroup}`) setSlashGroup('')
                        }}
                        onMouseDown={(e) => { e.preventDefault(); runSlashCommand(command) }}
                        className={`uam-slash-option uam-menu-select__option flex w-full items-start gap-2.5 px-3 py-2 text-left${active ? ' is-selected' : ''}`}
                        style={{ color: command.disabled ? 'var(--text-3)' : active ? 'var(--text)' : 'var(--text-2)', cursor: command.disabled ? 'not-allowed' : undefined }}
                      >
                        <span aria-hidden className="mt-0.5 shrink-0" style={{ color: command.disabled ? 'var(--text-3)' : active ? 'var(--accent)' : 'var(--text-2)' }}>{command.icon}</span>
                        <span className="min-w-0 flex-1">
                          <span className={permissionModeQuery === undefined && codexOptionKind === undefined && variantQuery === undefined ? 'block font-mono text-sm' : 'block text-sm'} style={{ color: command.disabled ? 'var(--text-3)' : active ? 'var(--accent)' : 'var(--text)' }}>{command.label}{command.groupEntries && <span ref={(element) => { slashGroupButtonRefs.current[command.id.slice('md-group:'.length)] = element }} data-slash-group-anchor=""><ChevronRight className="ml-1 inline" size={14} aria-hidden /></span>}</span>
                          <span className="block truncate text-xs" style={{ color: command.disabled ? 'var(--text-2)' : 'var(--text-3)' }}>{command.hint}</span>
                        </span>
                      </button>
                    )
                  })}
                  </div>
                </ViewportMenu>
            )}
            {activeSlashGroups.map((group, groupIndex) => {
              const path = group.id.slice('md-group:'.length)
              const anchor = { current: slashGroupButtonRefs.current[path] }
              if (!group.groupEntries || !anchor.current) return null
              return <ViewportMenu key={group.id} id={`${slashListboxId}-group-${groupIndex}`} anchorRef={anchor} side="right" role="menu" manageFocus={false} aria-label={`${path} skills`} style={{ width: 280 }}>
                <div className="px-2 py-1 text-xs" style={{ color: 'var(--text-3)' }}>{path}</div>
                {group.groupEntries.map((command, index) => {
                  const childPath = command.id.startsWith('md-group:') ? command.id.slice('md-group:'.length) : path
                  const active = group === activeSlashGroup && index === Math.min(slashGroupIndex, group.groupEntries!.length - 1)
                  return <MenuItem key={command.id} id={`${slashListboxId}-group-${groupIndex}-option-${index}`} aria-haspopup={command.groupEntries ? 'menu' : undefined} aria-expanded={command.groupEntries ? slashGroup === childPath : undefined} onMouseEnter={() => { setSlashGroupIndex(command.groupEntries ? 0 : index); setSlashGroup(childPath) }} onMouseDown={(event) => { event.preventDefault(); runSlashCommand(command) }} className={`uam-menu-select__option w-full${active ? ' is-selected' : ''}`} style={{ borderRadius: 'var(--r-sm)', color: active ? 'var(--text)' : 'var(--text-2)' }} icon={command.groupEntries ? <BookOpen size={15} aria-hidden /> : <FileText size={15} aria-hidden />} detailLayout="stacked" label={<span className="font-mono text-sm" style={{ color: active ? 'var(--accent)' : 'var(--text)' }}>{command.label}{command.groupEntries && <span ref={(element) => { slashGroupButtonRefs.current[childPath] = element }}><ChevronRight className="ml-1 inline" size={14} aria-hidden /></span>}</span>} detail={command.hint} />
                })}
              </ViewportMenu>
            })}
            {(dictationActive || dictationError) && (
              <div
                id={`dictation-status-${session.id}`}
                role={dictationError ? 'alert' : 'status'}
                aria-live={dictationError ? 'assertive' : 'polite'}
                data-dictation-state={dictationError ? 'error' : dictationState}
                className="flex items-center gap-2 px-3 pt-2 text-xs"
                style={{ color: dictationError ? 'var(--red)' : 'var(--accent)' }}
              >
                {dictationError && <CircleAlert size={13} aria-hidden className="shrink-0" />}
                <span className="min-w-0 flex-1">
                  {dictationError || (
                    dictationState === 'starting'
                      ? 'Starting dictation…'
                      : dictationState === 'stopping'
                        ? 'Finishing dictation…'
                        : 'Listening…'
                  )}
                </span>
                {dictationError && (
                  <IconButton
                    icon={<X size={12} />}
                    label="Dismiss dictation error"
                    size="sm"
                    onClick={dismissDictationError}
                  />
                )}
              </div>
            )}
            <div className="uam-composer-input-row">
              {showComposer && featurePreference === 'uam' && <ComposerAgentSelector
                agents={uamAgents}
                agentId={selectedUamAgentId}
                nextTurn={Boolean(providerAcp?.processing)}
                onSelectUamAgent={(agentId) => void setSessionUamAgent(session.id, agentId)}
              />}

            <ComposerRichInput
              draftStore={draftStore}
              editingText={editingMessageIndex !== null ? editingMessageText : null}
              inputRef={composerInputRef}
              handlersRef={composerInputHandlersRef}
              ariaLabel={editingMessageIndex !== null ? "Edit message" : undefined}
              placeholder={`Message ${currentProviderName} · / for commands · @ for context`}
              disabled={dictationActive || session.importedReadOnly === true || branchingMessageIndex !== null}
              ariaDescribedBy={dictationActive || dictationError ? `dictation-status-${session.id}` : undefined}
              ariaExpanded={slashOpen}
              ariaControls={controlledSlashMenuIds}
              ariaActiveDescendant={activeSlashOptionId}
              skillEntries={editingMessageIndex !== null ? editingSkillEntries : markdownStoreEntries}
              images={editingMessageIndex !== null ? editingImages : composerImages}
            />
            </div>
            {editingMessageIndex !== null && (
              <div className="flex flex-wrap items-center justify-end gap-2 px-3 pb-2">
                {editingMessageAttachments.filter((attachment) => isImageAttachment(attachment) ? !placedEditingImageIds.has(attachment.id) : !inlineEditingSkillIds.has(attachment.id)).map((attachment) => (
                  <div key={`${attachment.type === 'markdown-store' ? 'skill' : 'native'}:${attachment.id}`} className="inline-flex items-center gap-1">
                    <AttachmentList attachments={[attachment]} chatId={session.id} nativeMessageIndex={messages[editingMessageIndex - historyStartIndex]?.nativeMessageIndex} />
                    <IconButton icon={<X size={14} />} label={`Remove ${attachment.name} from edited message`} disabled={branchingMessageIndex !== null} onClick={() => removeEditingAttachment(attachment.id, attachment.type === 'markdown-store')} />
                  </div>
                ))}
                {!showComposer && <ComposerSendButton canSend={canSaveEdit} editing />}
              </div>
            )}
            </div>
            {showComposer && <>
            <input
              ref={fileInputRef}
              type="file"
              multiple
              className="hidden"
              onChange={(event) => {
                const files = Array.from(event.currentTarget.files ?? [])
                event.currentTarget.value = ''
                void stageFiles(files)
              }}
            />
            <ComposerToolbar
              draftPending={editingMessageIndex === null && draftHasText}
              acp={providerAcp}
              provider={currentProvider}
              providers={composerProviders}
              providerId={currentProviderId}
              canChangeProvider={!providerLockReason}
              providerLockReason={providerLockReason}
              providerSwitchUnlocked={providerSwitchOverrideUnlocks(acp)}
              canSend={questionInComposer ? questionSubmitState === 'ready' : editingMessageIndex !== null ? canSaveEdit : canSend}
              editing={editingMessageIndex !== null}
              sendLabel={questionInComposer ? 'Submit answers' : commandSendLabel}
              sendTitle={staleUnsentEditor ? 'Save edit paused: open Notifications for recovery, or cancel the edit.' : undefined}
              holdSend={questionInComposer}
              runtimeStatusLabel={statusLabel(providerRuntime)}
              runtimeStatusColor={statusColor(providerRuntime)}
              modelId={session.smallModelMode ? activeGoal?.workerModelId || currentModelId : currentModelId}
              pickedModelId={(session.smallModelMode && activeGoal?.workerModelId) || session.modelId || ''}
              reviewerModelId={session.smallModelMode ? activeGoal?.reviewerModelId || currentReviewerModelId : currentReviewerModelId}
              includeDefaultModel={showUnresolvedDefaultModel}
              reasoningEffort={session.reasoningEffort ?? ''}
              optionChoices={session.providerOptionChoices}
              serviceTier={session.serviceTier ?? ''}
              serviceTierExplicit={serviceTierExplicit}
              providerModeId={currentModeId}
              featurePreference={featurePreference}
              uamAgentId={selectedUamAgentId}
              uamAgentNextTurn={Boolean(providerAcp?.processing)}
              permissionModeId={selectedPermissionModeId}
              permissionsManagedByUam={permissionsManagedByUam}
              permissionControlsDisabled={permissionControlsDisabled}
              providerModes={providerModes}
              uamAgents={uamAgents}
              computerUseMode={computerUseMode}
              computerUseAwaitingTarget={computerUseMode && !session.computerUseTargetId}
              memoryLevel={currentMemoryLevel}
              memoryLevelInForce={currentMemoryLevelInForce}
              defaultMemoryLevel={defaultMemoryLevel}
              smallModelMode={session.smallModelMode ?? false}
              modelOpen={modelOpen}
              modelMenuRef={modelMenuRef}
			  onToggleModel={() => {
				if (!modelOpen && isOpenCodeProvider(currentProvider, currentProviderId) && !providerAcp?.modelsLoading && !providerAcp?.availableModels.length) {
				  void discoverProviderModels('', currentProviderId, workspaceDirectory, session.executionHostId || 'local', true)
				}
                setModelOpen((value) => !value)
                setWorkspaceMenuOpen(false)
              }}
              workspaceDirectory={workspaceDirectory}
              executionHostId={session.executionHostId || 'local'}
              onSelectProviderModel={(providerId, modelId) => {
                setModelOpen(false)
                if (providerId !== currentProviderId) {
                  setProviderHandoffModelId(modelId)
                  setProviderHandoffTargetId(providerId)
                }
              }}
              onRefreshModels={refreshDisplayedModels}
              onSelectModel={(modelId) => {
                setModelOpen(false)
                void setSessionModel(session.id, modelId)
              }}
              onSelectReviewerModel={(modelId) => void setSessionReviewerModel(session.id, modelId)}
              onSelectReasoning={(reasoningEffort) => {
                void setSessionCodexOptions(session.id, { reasoningEffort })
              }}
              onToggleUltracode={(ultracode) => void setSessionCodexOptions(session.id, { ultracode })}
              onSelectSpeed={(serviceTier) => {
                void setSessionCodexOptions(session.id, { serviceTier: serviceTier === CODEX_SPEED_INHERIT_ID ? '' : serviceTier, serviceTierExplicit: serviceTier !== CODEX_SPEED_INHERIT_ID })
              }}
              onSelectConfigOption={(configId, value) => void setAcpConfigOption(session.id, configId, value)}
              onSelectProviderMode={(modeId) => void setSessionApprovalMode(session.id, modeId)}
              onSelectUamAgent={(agentId) => void setSessionUamAgent(session.id, agentId)}
              onSelectPermissionMode={(modeId) => void selectPermissionMode(modeId)}
              onToggleComputerUseMode={() => void setComputerUseActive(!computerUseMode)}
              {...(COMPUTER_USE_ENABLED ? {
                onOpenComputerUseHistory: computerUseControlledByUam && (computerUseMode || computerUseHistory.some(describeComputerUseEntry)) ? () => setComputerUseHistoryOpen(true) : undefined,
              } : {})}
              onSelectMemoryLevel={(level) => void setSessionMemoryLevel(session.id, level)}
              onToggleSmallModelMode={() => void setSessionSmallModelMode(session.id, !(session.smallModelMode ?? false))}
              goalArmed={goalArmNextMessage}
              goalActive={Boolean(activeGoal)}
              goalPaused={Boolean(goalPaused)}
              onToggleGoal={handleToggleGoal}
              onCancelTurn={cancelLiveTurn}
              onSendAlternate={() => {
                void submit(undefined, undefined, !useAppStore.getState().steerActiveTurnOnSend)
                composerInputRef.current?.focus({ preventScroll: true })
              }}
              onAttachFile={pickAttachmentFiles}
              onOpenMarkdownStore={() => void openMarkdownStore()}
              dictationState={dictationState}
              dictationError={dictationError}
              dictationElapsedSeconds={dictationElapsedSeconds}
              dictationAvailable={dictationAvailable}
              onToggleDictation={() => {
                if (dictationActiveRef.current) void stopDictation()
                else void startDictation()
              }}
            />
            </>}
            </div>}
          </div>
        </form>
        </div>
      </div>
    </div>
    </FileInspectionProvider>
  )
})
