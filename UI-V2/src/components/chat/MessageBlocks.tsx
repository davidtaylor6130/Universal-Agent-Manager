import { sessionById } from '../../utils/sessionIndex'
import { InlineSubagentGroup } from './InlineSubagentGroup'
import { HtmlViewCard } from './HtmlViewCard'
import { groupInlineSubagents, isInlineSubagentLaunch, managedLaunchRunId } from './inlineSubagents'
// Message block renderers: thinking blocks, plan blocks, goal review,
// persisted message content, attachment list, and turn timeline.
// Extracted from ChatView.tsx (MO-3).

import { SubagentGroup, subagentState } from './SubagentGroup'
import { isManagedSubagentTool } from './managedSubagents'
import { ImageAttachmentPreview } from './ImageAttachmentPreview'
import { ContextChip, type ContextChipKind } from './ContextChip'
import { MarkdownContent, MessageSkillTokensContext } from '../markdown/Markdown'
import { memo, useEffect, useMemo, useRef, useState, type ReactNode } from 'react'
import { findSkillTokens, sameSkillPath } from '../../utils/skillTokens'
import type { MarkdownStoreEntry } from '../../types/markdownStore'
import { useAppStore } from '../../store/useAppStore'
import type {
  AcpPendingPermission,
  AcpPendingUserInput,
  AcpPlanEntry,
  AcpToolCall,
  AcpTurnEvent,
} from '../../store/useAppStore'
import type { Attachment, Message, MessageBlock } from '../../types/message'
import { Button, Notice, Tooltip } from '../ui'
import { ArrowRight, Brain, Check, ChevronRight, Circle, CircleAlert, Loader, X } from 'lucide-react'
import { ConversationWork, ConversationWorkRow, useWorkTraceDisclosure, useThoughtDisclosure, type WorkTraceDisclosureState } from './ConversationWork'
import {
  PermissionInlineCard,
  ToolCallModal,
  ToolCallInlineRows,
} from './ToolCallViews'
import { ContextMeter } from './StatusHelpers'
import { formatElapsed } from '../../utils/elapsed'
import { CODEX_ENABLED } from '../../config/buildFeatures'
import { DEFAULT_PROVIDER_ID, fallbackProviderForId, providerShortName } from '../../utils/providerMetadata'

function isCompactNativeSubagentTool(tool: AcpToolCall) {
  return tool.isSubAgent && tool.kind === 'collabAgentToolCall' &&
    !isManagedSubagentTool(tool) && !managedLaunchRunId(tool)
}

/** Native collaboration stays a tool call; its recorded children remain explicitly reachable. */
function NativeSubagentTools({ tools, sourceChatId, active = false, onSelectTool }: {
  tools: AcpToolCall[]; sourceChatId?: string; active?: boolean; onSelectTool: (id: string) => void
}) {
  const renderHistory = sourceChatId ? (child: AcpToolCall) => <SubAgentHistory sourceChatId={sourceChatId} tool={child} /> : undefined
  if (!tools.some(isCompactNativeSubagentTool)) return tools.every(tool => tool.isSubAgent)
    ? <SubagentGroup active={active} tools={tools} sourceChatId={sourceChatId} onSelectTool={onSelectTool} renderHistory={renderHistory} />
    : <ToolCallInlineRows tools={tools} onSelectTool={onSelectTool} />
  return <>{tools.map(tool => isCompactNativeSubagentTool(tool)
    ? <div key={tool.id} className="space-y-1">
        <ConversationWorkRow tool={tool} onSelectTool={onSelectTool} />
        <SubagentGroup compactNative active={active} tools={[tool]} sourceChatId={sourceChatId} onSelectTool={onSelectTool} renderHistory={renderHistory} />
      </div>
    : <NativeSubagentTools key={tool.id} tools={[tool]} sourceChatId={sourceChatId} active={active} onSelectTool={onSelectTool} />)}</>
}

function isExternalAttachmentReference(attachment: Attachment) {
  return attachment.source === 'provider_uri' ||
    Boolean((attachment.source === undefined || attachment.source === 'legacy_path') && attachment.sourceUri)
}

export function attachmentLabel(attachment: Attachment) {
  if (isExternalAttachmentReference(attachment)) return attachment.sourceUri || attachment.name
  if (attachment.source && attachment.source !== 'legacy_path') return attachment.name
  const path = attachment.path?.trim()
  return path || attachment.name
}

function SubAgentHistory(props: { sourceChatId: string; tool: AcpToolCall }) {
  if (isManagedSubagentTool(props.tool)) return <p className="text-xs text-muted">Open this run from the parent's child list to view its transcript.</p>
  return <NativeSubAgentHistory {...props} />
}

function NativeSubAgentHistory({ sourceChatId, tool }: { sourceChatId: string; tool: AcpToolCall }) {
  const [chatId, setChatId] = useState('')
  const [error, setError] = useState('')
  const [refreshAttempt, setRefreshAttempt] = useState(0)
  const [selectedToolRef, setSelectedToolRef] = useState<{ messageId: string; toolId: string } | null>(null)
  const openSubAgentSession = useAppStore((state) => state.openSubAgentSession)
  const loadSessionMessages = useAppStore((state) => state.loadSessionMessages)
  const workingDisplayMode = useAppStore((state) => state.workingDisplayMode)
  const providerId = useAppStore((state) =>
    state.sessions.find((candidate) => candidate.id === sourceChatId)?.providerId ||
    state.acpBindingBySessionId[sourceChatId]?.providerId || DEFAULT_PROVIDER_ID
  )
  const providers = useAppStore((state) => state.providers)
  const session = useAppStore((state) => sessionById(state.sessions, chatId))
  const messages = useAppStore((state) => state.messages[chatId]) ?? []
  const historyStartIndex = useAppStore((state) => state.historyStartIndexBySessionId[chatId] ?? 0)
  const selectedTool = messages.find((message) => message.id === selectedToolRef?.messageId)
    ?.toolCalls?.find((candidate) => candidate.id === selectedToolRef?.toolId)
  const isActive = subagentState(tool.status).active
  const finalRefreshPending = useRef(isActive)
  const providerName = providerShortName(
    providers.find((candidate) => candidate.id === providerId) ?? fallbackProviderForId(providerId),
    providerId
  )

  useEffect(() => {
    if (!tool.subAgentId) {
      setChatId('')
      setError('')
      return
    }
    setChatId('')
    setError('')
    let mounted = true
    void (async () => {
      try {
        const openedChatId = await openSubAgentSession(sourceChatId, tool.subAgentId!, tool.subAgentTitle, false)
        if (!mounted) return
        if (openedChatId) setChatId(openedChatId)
        else setError('Sub-agent chat history is unavailable.')
      } catch {
        if (mounted) setError('Sub-agent chat history is unavailable.')
      }
    })()
    return () => {
      mounted = false
    }
  }, [openSubAgentSession, sourceChatId, tool.subAgentId, tool.subAgentTitle, refreshAttempt])

  useEffect(() => {
    if (isActive) finalRefreshPending.current = true
    else if (chatId && tool.subAgentId && finalRefreshPending.current) {
      finalRefreshPending.current = false
      // Re-import the provider snapshot before loading the final child messages.
      let canceled = false
      void openSubAgentSession(sourceChatId, tool.subAgentId, tool.subAgentTitle, false)
        .then((openedChatId) => {
          if (canceled) return
          setError(openedChatId ? '' : 'Could not refresh the sub-agent transcript.')
          if (openedChatId) setChatId(openedChatId)
        })
        .catch(() => {
          if (!canceled) setError('Could not refresh the sub-agent transcript.')
        })
      return () => { canceled = true }
    }
  }, [chatId, isActive, openSubAgentSession, sourceChatId, tool.subAgentId, tool.subAgentTitle])

  useEffect(() => {
    if (chatId || !error || !tool.subAgentId) return
    // A child rollout may not exist yet. Retry only after the previous lookup settles.
    if (!isActive) {
      if (finalRefreshPending.current) {
        finalRefreshPending.current = false
        setRefreshAttempt((attempt) => attempt + 1)
      }
      return
    }
    const retryTimer = window.setTimeout(() => setRefreshAttempt((attempt) => attempt + 1), 5000)
    return () => window.clearTimeout(retryTimer)
  }, [chatId, error, isActive, tool.subAgentId])

  const sessionId = session?.id ?? ''
  const childSessionWasMissing = useRef(false)
  const hydratedSessionId = useRef('')
  useEffect(() => {
    if (!chatId || isActive) return
    if (!sessionId) {
      childSessionWasMissing.current = true
      return
    }
    if (!childSessionWasMissing.current || hydratedSessionId.current === sessionId) return
    childSessionWasMissing.current = false
    hydratedSessionId.current = sessionId
    let canceled = false
    void Promise.resolve(loadSessionMessages(sessionId, false))
      .then((result) => {
        if (!canceled && result === false) setError('Could not load the sub-agent transcript.')
      })
      .catch(() => {
        if (!canceled) setError('Could not load the sub-agent transcript.')
      })
    return () => { canceled = true }
  }, [isActive, loadSessionMessages, sessionId, chatId])

  useEffect(() => {
    if (!isActive || !chatId) return
    let refreshing = false
    let canceled = false
    // Native refresh exports a full transcript and may start remote provider processes.
    const refreshTimer = window.setInterval(() => {
      if (document.visibilityState === 'hidden') return
      if (refreshing) return
      refreshing = true
      void Promise.resolve()
        .then(() => loadSessionMessages(chatId, false, true))
        .then((result) => {
          if (!canceled) setError(result === false ? 'Could not refresh the sub-agent transcript.' : '')
        })
        .catch(() => {
          if (!canceled) setError('Could not refresh the sub-agent transcript.')
        })
        .finally(() => { if (!canceled) refreshing = false })
    }, 5000)
    return () => {
      canceled = true
      window.clearInterval(refreshTimer)
    }
  }, [chatId, isActive, loadSessionMessages])

  if (!tool.subAgentId) {
    return (
      <section aria-label="Provider sub-agent event" className="space-y-1 text-xs">
        <div className="font-semibold" style={{ color: 'var(--text-2)' }}>No separate transcript</div>
        <div style={{ color: 'var(--text-3)' }}>No transcript: the provider did not expose a session for this event.</div>
      </section>
    )
  }
  const errorNotice = error ? (
    <Notice key={`${refreshAttempt}:${error}`} tone="error" title="Transcript unavailable" dismissLabel="Dismiss transcript error"
      actions={<Button size="sm" onClick={() => setRefreshAttempt((attempt) => attempt + 1)}>Retry</Button>}>
      {error}
    </Notice>
  ) : null
  if (!chatId || !session) return errorNotice ?? <div role="status" className="text-xs" style={{ color: 'var(--text-3)' }}>Loading subtask transcript from {providerName}…</div>

  return (
    <section className="space-y-3" aria-label={`Subtask transcript: ${session.name}`}>
      {errorNotice}
      {selectedTool && <ToolCallModal tool={selectedTool} chatId={chatId} messageIndex={messages.findIndex((message) => message.id === selectedToolRef?.messageId) + historyStartIndex} onClose={() => setSelectedToolRef(null)} />}
      <div>
        <div className="text-xs font-semibold" style={{ color: 'var(--blue)' }}>{session.name}</div>
      </div>
      {messages.length === 0 && <div className="text-xs" style={{ color: 'var(--text-3)' }}>No messages recorded.</div>}
      {messages.map((message) => (
        <article key={message.id} className="space-y-2" style={{ borderLeft: '2px solid var(--border-bright)', paddingLeft: 10 }}>
          <div className="text-[10px] uppercase" style={{ color: 'var(--text-3)' }}>{message.role}</div>
          <PersistedMessageContent
            message={message}
            workingMode={workingDisplayMode}
            sourceChatId={chatId}
            onSelectTool={(_, toolId) => setSelectedToolRef({ messageId: message.id, toolId })}
          />
        </article>
      ))}
    </section>
  )
}

export function ThinkingBlock({
  text,
  defaultOpen = false,
  active = false,
  disclosureState,
  thoughtIndex,
}: {
  text: string
  defaultOpen?: boolean
  disclosureState?: WorkTraceDisclosureState
  thoughtIndex?: number
  active?: boolean
}) {
  const { open, toggle } = useThoughtDisclosure(disclosureState, thoughtIndex, defaultOpen)
  if (!text.trim()) return null

  return (
    <details
      aria-label="Thinking"
      data-testid="thinking-block"
      data-active={active}
      className="uam-thinking-block uam-thinking-row"
      open={open}
    >
      <summary className="uam-thinking-row__summary" onClick={(event) => { event.preventDefault(); toggle() }}>
        <Brain className="uam-thinking-row__icon" size={13} aria-hidden />
        <span className="uam-thinking-row__kind">Thoughts</span>
        <span className="uam-thinking-row__preview">{text.split('\n').find((line) => line.trim())}</span>
        <ChevronRight className="uam-thinking-row__chevron" size={13} aria-hidden />
      </summary>
      <div className="uam-thinking-row__content">
        <MarkdownContent content={text} />
      </div>
    </details>
  )
}

export type WorkingDisplayMode = 'compact' | 'verbose'

/** Saved turn durations arrive in seconds; the text is the shared elapsed format. */
export function formatWorkedDuration(seconds = 0) {
  return formatElapsed(seconds * 1000)
}

function CompactWorkingSummary({
  events,
  tools,
  active,
  workedSeconds,
  onSelectTool,
  renderSubAgentHistory,
  headerOnly = false,
  startedAt,
  expanded,
  disclosureState,
  onToggle,
}: {
  expanded?: boolean
  disclosureState?: WorkTraceDisclosureState
  onToggle?: () => void
  startedAt?: number
  headerOnly?: boolean
  events: AcpTurnEvent[]
  tools: AcpToolCall[]
  active: boolean
  workedSeconds?: number
  onSelectTool: (toolId: string) => void
  renderSubAgentHistory?: (tool: AcpToolCall) => ReactNode
}) {
  return (
    <ConversationWork
      disclosureState={disclosureState}
      startedAt={startedAt}
      headerOnly={headerOnly}
      expanded={expanded}
      onToggle={onToggle}
      events={events}
      tools={tools}
      active={active}
      duration={formatWorkedDuration(workedSeconds)}
      onSelectTool={onSelectTool}
      renderSubAgentHistory={renderSubAgentHistory}

    />
  )
}

export function planStatusLabel(status: string) {
  if (status === 'inProgress') return 'in progress'
  if (status === 'completed') return 'completed'
  if (status === 'pending') return 'pending'
  return status || 'pending'
}

export function planStatusColor(status: string) {
  if (status === 'completed') return 'var(--success)'
  if (status === 'inProgress') return 'var(--blue)'
  return 'var(--text-3)'
}

function PlanStatusIcon({ status }: { status: string }) {
  const label = planStatusLabel(status)
  const color = planStatusColor(status)
  const icon = status === 'completed' ? <Check size={14} aria-hidden /> : status === 'inProgress' ? <Loader size={14} aria-hidden /> : <Circle size={14} aria-hidden />
  return <span role="img" aria-label={label} title={label} className="mt-px shrink-0" style={{ color }}>{icon}</span>
}

export function PlanBlock({
  summary,
  entries,
  showActions = false,
  actionsDisabled = false,
  disabledTitle = CODEX_ENABLED ? 'Codex is still working.' : 'Plan action is unavailable.',
  onApprove,
  onDeny,
}: {
  summary?: string
  entries?: AcpPlanEntry[]
  showActions?: boolean
  actionsDisabled?: boolean
  disabledTitle?: string
  onApprove?: () => void
  onDeny?: () => void
}) {
  const planSummary = summary?.trim() ?? ''
  const planEntries = entries?.filter((entry) => {
    const content = entry.content.trim()
    return content && content !== planSummary
  }) ?? []
  if (!showActions || (!planSummary && planEntries.length === 0)) return null

  return (
    <section
      data-testid="plan-block"
      className="space-y-3"
      style={{
        border: '1px solid color-mix(in srgb, var(--blue) 42%, var(--border))',
        borderLeft: '4px solid var(--blue)',
        borderRadius: 6,
        background: 'color-mix(in srgb, var(--blue) 9%, var(--surface))',
        color: 'var(--text)',
        padding: 10,
      }}
    >
      <div className="flex items-center gap-2 text-[11px] font-semibold" style={{ color: 'var(--text)' }}>
        <span>Plan</span>
      </div>
      {planSummary && <MarkdownContent content={planSummary} />}
      {planEntries.length > 0 && (
        <ol className="space-y-2">
          {planEntries.map((entry, index) => (
            <li key={`${entry.content}-${index}`} className="flex gap-2 text-xs" style={{ color: 'var(--text-2)' }}>
              <PlanStatusIcon status={entry.status} />
              <div className="min-w-0 flex-1">
                <div style={{ color: 'var(--text)' }}>{entry.content}</div>
              </div>
            </li>
          ))}
        </ol>
      )}
      {showActions && (
        <div className="flex flex-wrap gap-2 pt-1">
          <Tooltip label={actionsDisabled ? disabledTitle : 'Approve plan'}>
            <Button
              size="sm"
              className="h-7 px-3 text-[11px] font-medium"
              disabled={actionsDisabled}
              // Radix tooltips don't fire on disabled buttons; native title carries the reason.
              title={actionsDisabled ? disabledTitle : undefined}
              style={{
                borderRadius: 6,
                border: '1px solid color-mix(in srgb, var(--green) 52%, var(--border-bright))',
                background: actionsDisabled ? 'var(--surface-up)' : 'color-mix(in srgb, var(--green) 16%, var(--surface-up))',
                color: actionsDisabled ? 'var(--text-3)' : 'var(--text)',
                opacity: actionsDisabled ? 0.65 : 1,
              }}
              onClick={() => {
                if (!actionsDisabled) onApprove?.()
              }}
            >
              Approve
            </Button>
          </Tooltip>
          <Tooltip label={actionsDisabled ? disabledTitle : 'Deny plan'}>
            <Button
              size="sm"
              className="h-7 px-3 text-[11px] font-medium"
              disabled={actionsDisabled}
              title={actionsDisabled ? disabledTitle : undefined}
              style={{
                borderRadius: 6,
                border: '1px solid color-mix(in srgb, var(--red) 48%, var(--border-bright))',
                background: actionsDisabled ? 'var(--surface-up)' : 'color-mix(in srgb, var(--red) 12%, var(--surface-up))',
                color: actionsDisabled ? 'var(--text-3)' : 'var(--text)',
                opacity: actionsDisabled ? 0.65 : 1,
              }}
              onClick={() => {
                if (!actionsDisabled) onDeny?.()
              }}
            >
              Deny
            </Button>
          </Tooltip>
        </div>
      )}
    </section>
  )
}

type GoalReviewDecision = {
  decision: 'complete' | 'continue' | 'blocked'
  reason: string
  nextPrompt: string
  evidence: string[]
  currentStep: string
  lastVerification: string
}

export function parseGoalReviewDecision(text: string): GoalReviewDecision | null {
  const trimmed = text.trim()
  if (!trimmed.includes('"decision"')) return null

  const first = trimmed.indexOf('{')
  const last = trimmed.lastIndexOf('}')
  if (first < 0 || last <= first) return null

  try {
    const parsed = JSON.parse(trimmed.slice(first, last + 1)) as Partial<GoalReviewDecision> & {
      progressUpdate?: { currentStep?: unknown; lastVerification?: unknown }
    }
    if (parsed.decision !== 'complete' && parsed.decision !== 'continue' && parsed.decision !== 'blocked') {
      return null
    }
    return {
      decision: parsed.decision,
      reason: typeof parsed.reason === 'string' ? parsed.reason : '',
      nextPrompt: typeof parsed.nextPrompt === 'string' ? parsed.nextPrompt : '',
      evidence: Array.isArray(parsed.evidence) ? parsed.evidence.filter((item): item is string => typeof item === 'string' && Boolean(item.trim())) : [],
      currentStep: typeof parsed.progressUpdate?.currentStep === 'string' ? parsed.progressUpdate.currentStep : '',
      lastVerification: typeof parsed.progressUpdate?.lastVerification === 'string' ? parsed.progressUpdate.lastVerification : '',
    }
  } catch {
    return null
  }
}

export function goalReviewForMessage(message: Message): GoalReviewDecision | null {
  if (message.role !== 'assistant') return null

  const contentReview = parseGoalReviewDecision(message.content)
  if (contentReview) return contentReview

  for (const block of message.blocks ?? []) {
    if (block.type !== 'assistant_text') continue
    const blockReview = parseGoalReviewDecision(block.text)
    if (blockReview) return blockReview
  }

  return null
}

export function goalReviewDecisionStyle(decision: GoalReviewDecision['decision']) {
  if (decision === 'complete') return { color: 'var(--success)', label: 'Complete', icon: <Check size={12} aria-hidden /> }
  if (decision === 'blocked') return { color: 'var(--error)', label: 'Blocked', icon: <X size={12} aria-hidden /> }
  return { color: 'var(--purple)', label: 'Continue', icon: <ArrowRight size={12} aria-hidden /> }
}

export function GoalReviewBlock({ review }: { review: GoalReviewDecision }) {
  const decision = goalReviewDecisionStyle(review.decision)

  return (
    <section
      data-testid="goal-review-block"
      aria-label="Goal review"
      className="space-y-2"
      style={{
        border: '1px solid color-mix(in srgb, var(--purple) 44%, var(--border))',
        borderLeft: '4px solid var(--purple)',
        borderRadius: 6,
        background: 'color-mix(in srgb, var(--purple) 10%, var(--surface))',
        color: 'var(--text)',
        padding: 10,
      }}
    >
      <div className="flex items-center gap-2 text-[11px] font-semibold">
        <span>Goal Review</span>
        <span
          className="ml-auto inline-flex items-center gap-1 rounded px-1.5 py-0.5 text-[10px] uppercase"
          style={{
            border: `1px solid color-mix(in srgb, ${decision.color} 48%, var(--border))`,
            color: decision.color,
            background: 'color-mix(in srgb, var(--surface-up) 70%, transparent)',
          }}
        >
          {decision.icon}
          {decision.label}
        </span>
      </div>
      {review.reason && (
        <div className="text-xs" style={{ color: 'var(--text-2)' }}>
          {review.reason}
        </div>
      )}
      {(review.currentStep || review.lastVerification || review.evidence.length > 0) && (
        <div className="space-y-1 text-xs" style={{ borderTop: '1px solid color-mix(in srgb, var(--purple) 24%, var(--border))', paddingTop: 8, color: 'var(--text-2)' }}>
          {review.currentStep && <div><span className="font-semibold">Current: </span>{review.currentStep}</div>}
          {review.lastVerification && <div><span className="font-semibold">Verified: </span>{review.lastVerification}</div>}
          {review.evidence.map((item) => <div key={item}><span className="font-semibold">Evidence: </span>{item}</div>)}
        </div>
      )}
      {review.nextPrompt && review.decision === 'continue' && (
        <div
          className="text-xs"
          style={{
            borderTop: '1px solid color-mix(in srgb, var(--purple) 24%, var(--border))',
            paddingTop: 8,
            color: 'var(--text-3)',
          }}
        >
          <span className="font-semibold" style={{ color: 'var(--text-2)' }}>Next: </span>
          {review.nextPrompt}
        </div>
      )}
    </section>
  )
}

/** Static transcript divider for an interrupted, unsent or stopped response, or a reply that began in a new provider session. */
export function InterruptedDivider({ label }: { label: string }) {
  return <div className="conversation-interrupted"><CircleAlert size={12} aria-hidden /><span>{label}</span></div>
}

export function CompactionSeparator({ summary, tokensBefore, tokensAfter, interrupted = false }: { summary: string; tokensBefore?: number; tokensAfter?: number; interrupted?: boolean }) {
  const known = (value: number | undefined): value is number => value !== undefined && Number.isSafeInteger(value) && value >= 0
  const counts = !interrupted && known(tokensBefore) && known(tokensAfter) ? `${tokensBefore.toLocaleString()} → ${tokensAfter.toLocaleString()} tokens` : undefined
  const reduction = counts && tokensBefore! > 0 && tokensAfter! <= tokensBefore! ? ` (${Math.round((1 - tokensAfter! / tokensBefore!) * 100)}% reduced)` : ''
  const remaining = counts && tokensBefore! > 0 ? tokensAfter! / tokensBefore! : undefined
  return <details className="context-compaction">
    <summary>{interrupted ? 'Context compaction interrupted' : 'Context compacted'}</summary>
    <div>
      {counts && <div className="text-xs" style={{ color: 'var(--text-3)' }}>{counts}{reduction}{remaining !== undefined && <ContextMeter ratio={remaining} />}</div>}
      {summary.trim() ? <MarkdownContent content={summary} /> : 'The provider did not include a summary.'}
    </div>
  </details>
}

/** Parse contiguous provider text together, retaining raw spacing and nontext boundaries. */
function coalesceAssistantText<T extends { type: string; text?: string }>(entries: readonly T[], preserveEmpty = false): T[] {
  const result: T[] = []
  let run: T | undefined
  const flush = () => {
    if (run && (preserveEmpty || run.text?.trim())) result.push(run)
    run = undefined
  }
  for (const entry of entries) {
    if (entry.type === 'assistant_text') {
      run = run ? { ...run, text: (run.text ?? '') + (entry.text ?? '') } : { ...entry }
    } else {
      flush()
      result.push(entry)
    }
  }
  flush()
  return result
}

export function PersistedMessageBlocksContent({
  message,
  disclosureState,
  blocks,
  onSelectTool,
  planActions,
  sourceChatId,
  workingMode = 'verbose',
  workedSeconds,
  launchesOnly = false,
}: {
  disclosureState?: WorkTraceDisclosureState
  message: Message
  blocks: MessageBlock[]
  onSelectTool: (messageId: string, toolId: string) => void
  sourceChatId?: string
  workingMode?: WorkingDisplayMode
  workedSeconds?: number
  launchesOnly?: boolean
  planActions?: {
    show: boolean
    disabled: boolean
    disabledTitle: string
    onApprove: () => void
    onDeny: () => void
  }
}) {
  const { expanded, toggle, state: traceDisclosure } = useWorkTraceDisclosure(disclosureState)
  const toolById = new Map((message.toolCalls ?? []).map((tool) => [tool.id, tool]))
  // Group recorded launches independently of read/control scope; empty text still separates groups.
  const renderedBlocks = coalesceAssistantText(blocks, true)
  const orderedBlocks = groupInlineSubagents(renderedBlocks, toolById)
  let thoughtIndex = 0
  const lastAssistantBlockIndex = renderedBlocks.reduce((latest, block, index) => block.type === 'assistant_text' && block.text.trim() ? index : latest, -1)
  const lastPlanBlockIndex = renderedBlocks.reduce((latest, block, index) => block.type === 'plan' ? index : latest, -1)

  return (
    <div className="space-y-2">
      {!launchesOnly && (
        <CompactWorkingSummary
          headerOnly
          expanded={expanded}
          disclosureState={traceDisclosure}
          onToggle={toggle}
          events={[]}
          tools={[]}
          active={false}
          workedSeconds={workedSeconds}
          onSelectTool={(toolId) => onSelectTool(message.id, toolId)}
          renderSubAgentHistory={sourceChatId ? (tool) => <SubAgentHistory sourceChatId={sourceChatId} tool={tool} /> : undefined}
        />
      )}
      <div className={workingMode === 'compact' && expanded ? 'conversation-events conversation-trace' : 'conversation-events'}>
      {orderedBlocks.map(entry => {
        const index = entry.index
        if (entry.kind === 'subagents') return <InlineSubagentGroup key={`launches-${entry.tools[0].id}`} tools={entry.tools} sourceChatId={sourceChatId}
          onSelectTool={id => onSelectTool(message.id, id)} renderNative={tools => <NativeSubagentTools tools={tools} sourceChatId={sourceChatId}
            onSelectTool={id => onSelectTool(message.id, id)} />} />
        if (launchesOnly) return null
        const block = entry.entry
        if (block.type === 'html_view') return <HtmlViewCard key={`html-view-${block.requestId}`} viewId={block.requestId} title={block.title} html={block.text} />
        if (block.type === 'context_compaction_summary') return null
        if (block.type === 'session_replaced') return <InterruptedDivider key={`session-replaced-${index}`} label={block.text} />
        if (block.type === 'context_compaction' || block.type === 'context_compaction_interrupted') return <CompactionSeparator key={`compaction-${index}`} summary={block.text} tokensBefore={block.tokensBefore} tokensAfter={block.tokensAfter} interrupted={block.type === 'context_compaction_interrupted'} />
        if (block.type === 'assistant_text') {
          if (!block.text.trim()) return null
          if (!expanded && index !== lastAssistantBlockIndex) return null
          const review = parseGoalReviewDecision(block.text)
          if (review) return <div className="conversation-trace__text" key={`block-goal-review-${index}`}><GoalReviewBlock review={review} /></div>
          return <div className="conversation-trace__text" key={`block-text-${index}`}><MarkdownContent content={block.text} chips /></div>
        }

        if (block.type === 'thought') {
          if (!block.text.trim()) return null
          const ordinal = thoughtIndex++
          if (!expanded) return null
          return workingMode === 'compact'
            ? <div className="conversation-trace__internal" key={`block-thought-${index}`}><ConversationWorkRow text={block.text} disclosureState={traceDisclosure} thoughtIndex={ordinal} onSelectTool={(toolId) => onSelectTool(message.id, toolId)} /></div>
            : <ThinkingBlock key={`block-thought-${index}`} text={block.text} disclosureState={traceDisclosure} thoughtIndex={ordinal} />
        }

        if (block.type === 'tool_call') {
          const tool = toolById.get(block.toolCallId)
          if (!tool) return <div key={`missing-tool-${block.toolCallId}-${index}`} role="status" className="conversation-trace__internal text-xs text-muted">
            Tool activity is unavailable in this stored transcript.
          </div>
          // Unclassified child activity stays at its original tool slot; it is not a new launch group.
          if (isCompactNativeSubagentTool(tool)) return <NativeSubagentTools key={`native-tool-${block.toolCallId}-${index}`}
            tools={[tool]} sourceChatId={sourceChatId} onSelectTool={id => onSelectTool(message.id, id)} />
          if (tool.isSubAgent) return <SubagentGroup key={`child-activity-${block.toolCallId}-${index}`}
            tools={[tool]} sourceChatId={sourceChatId} onSelectTool={id => onSelectTool(message.id, id)}
            renderHistory={sourceChatId ? child => <SubAgentHistory sourceChatId={sourceChatId} tool={child} /> : undefined} />
          if (!expanded) return null
          if (workingMode === 'compact') return <div className="conversation-trace__internal" key={`block-tool-${block.toolCallId}-${index}`}><ConversationWorkRow
            tool={tool}
            onSelectTool={(toolId) => onSelectTool(message.id, toolId)}
            renderSubAgentHistory={sourceChatId ? (subAgentTool) => <SubAgentHistory sourceChatId={sourceChatId} tool={subAgentTool} /> : undefined} /></div>
          return (
            <ToolCallInlineRows
              key={`block-tool-${block.toolCallId}-${index}`}
              tools={[tool]}
              onSelectTool={(toolId) => onSelectTool(message.id, toolId)}
              renderSubAgentHistory={sourceChatId ? (tool) => <SubAgentHistory sourceChatId={sourceChatId} tool={tool} /> : undefined}
            />
          )
        }

        if (block.type === 'permission_request' || block.type === 'user_input_request') {
          // Recorded (already resolved) requests are work-trace evidence; pending ones render live elsewhere.
          if (!expanded) return null
          // Permission events store no text of their own; the linked tool row already shows the action.
          if (block.type === 'permission_request' && !block.text && block.toolCallId && toolById.has(block.toolCallId)) return null
          return <div key={`recorded-request-${block.requestId}-${index}`} role="note" className="conversation-trace__text">
            <strong>{block.type === 'permission_request' ? 'Recorded permission request' : 'Recorded question'}</strong>
            <MarkdownContent content={block.text || 'Details are unavailable in this stored history.'} />
          </div>
        }

        if (block.type === 'plan') {
          return (
            <PlanBlock
              key={`block-plan-${index}`}
              summary={message.planSummary ?? ''}
              entries={message.planEntries ?? []}
              showActions={index === lastPlanBlockIndex && planActions?.show}
              actionsDisabled={planActions?.disabled}
              disabledTitle={planActions?.disabledTitle}
              onApprove={planActions?.onApprove}
              onDeny={planActions?.onDeny}
            />
          )
        }

        return null
      })}
      </div>
    </div>
  )
}

const NO_MESSAGE_SKILLS: readonly MarkdownStoreEntry[] = []
const NO_INLINE_SKILL_IDS: ReadonlySet<string> = new Set()

/** The library skills a sent user message carried, and which of its skill attachments it wrote inline as /command. */
function useInlineMessageSkills(message: Message): { skills: readonly MarkdownStoreEntry[]; inlineSkillAttachmentIds: ReadonlySet<string> } {
  const catalog = useAppStore((state) => state.markdownStoreEntries)
  const attachments = message.attachments
  const content = message.content
  const isUser = message.role === 'user'
  return useMemo(() => {
    const skillAttachments = isUser ? (attachments ?? []).filter((attachment) => attachment.type === 'markdown-store') : []
    if (skillAttachments.length === 0 || catalog.length === 0) return { skills: NO_MESSAGE_SKILLS, inlineSkillAttachmentIds: NO_INLINE_SKILL_IDS }
    const pairs = skillAttachments.flatMap((attachment) => {
      const entry = catalog.find((candidate) => sameSkillPath(candidate.filePath, attachment.path ?? attachment.id))
      return entry ? [{ attachment, entry }] : []
    })
    const skills = pairs.map(({ entry }) => entry)
    const written = new Set(findSkillTokens(content, skills).map((token) => token.entry.filePath))
    return {
      skills: skills.filter((entry) => written.has(entry.filePath)),
      inlineSkillAttachmentIds: new Set(pairs.filter(({ entry }) => written.has(entry.filePath)).map(({ attachment }) => attachment.id)),
    }
  }, [attachments, catalog, content, isUser])
}

export function PersistedMessageContent({
  message,
  disclosureState,
  onSelectTool,
  planActions,
  sourceChatId: requestedSourceChatId,
  workingMode = 'verbose',
  omitImages = false,
  launchesOnly = false,
  passive = false,
}: {
  disclosureState?: WorkTraceDisclosureState
  message: Message
  onSelectTool: (messageId: string, toolId: string) => void
  sourceChatId?: string
  /** Read-only child history: no subagent history reads, runtime refresh or attachment preview IPC, whatever chat IDs exist. */
  passive?: boolean
  omitImages?: boolean
  launchesOnly?: boolean
  workingMode?: WorkingDisplayMode
  planActions?: {
    show: boolean
    disabled: boolean
    disabledTitle: string
    onApprove: () => void
    onDeny: () => void
  }
}) {
  const { expanded, toggle, state: traceDisclosure } = useWorkTraceDisclosure(disclosureState)
  const sourceChatId = passive ? undefined : requestedSourceChatId
  const attachmentChatId = passive ? undefined : sourceChatId ?? message.sessionId
  const thoughts = message.role === 'assistant' ? message.thoughts?.trim() ?? '' : ''
  const toolCalls = message.role === 'assistant' ? message.toolCalls ?? [] : []
  const planSummary = message.role === 'assistant' ? message.planSummary ?? '' : ''
  const planEntries = message.role === 'assistant' ? message.planEntries ?? [] : []
  const blocks = message.role === 'assistant' ? message.blocks ?? [] : []
  // A partial event inventory must not erase separately retained answer, reasoning or tool records.
  // Existing assistant text blocks own their ordered prose; avoid duplicating the aggregate content alongside them.
  const hasCompactionEnvelope = blocks.some(block => block.type === 'context_compaction_summary' ||
    block.type === 'context_compaction' || block.type === 'context_compaction_interrupted')
  const orderedBlocks: MessageBlock[] = blocks.length ? [
    ...(!hasCompactionEnvelope && message.content && !blocks.some(block => (block.type === 'assistant_text' && block.text.trim()) ||
      ('text' in block && block.text === message.content)) ? [{ type: 'assistant_text' as const, text: message.content }] : []),
    ...(!hasCompactionEnvelope && thoughts && !blocks.some(block => block.type === 'thought') ? [{ type: 'thought' as const, text: thoughts }] : []),
    ...blocks,
    ...toolCalls.filter(tool => !blocks.some(block => block.type === 'tool_call' && block.toolCallId === tool.id))
      .map(tool => ({ type: 'tool_call' as const, toolCallId: tool.id })),
    ...(planSummary || planEntries.length ? blocks.some(block => block.type === 'plan') ? [] : [{ type: 'plan' as const }] : []),
  ] : toolCalls.some(tool => tool.isSubAgent || isInlineSubagentLaunch(tool)) ? [
    ...(thoughts ? [{ type: 'thought' as const, text: thoughts }] : []),
    ...toolCalls.map(tool => ({ type: 'tool_call' as const, toolCallId: tool.id })),
    ...(message.content ? [{ type: 'assistant_text' as const, text: message.content }] : []),
    ...(planSummary || planEntries.length ? [{ type: 'plan' as const }] : []),
  ] : blocks
  const imageAttachments = omitImages ? [] : (message.attachments ?? []).filter(isImageAttachment)
  const { skills, inlineSkillAttachmentIds } = useInlineMessageSkills(message)
  // A skill written inline as /command shows as a pill in the text, not again as a chip below it.
  const attachments = (message.attachments ?? []).filter((attachment) => !isImageAttachment(attachment) && !inlineSkillAttachmentIds.has(attachment.id))
  const goalReview = goalReviewForMessage(message)
  const workedSeconds = (message.processingTimeMs ?? 0) / 1000

  // Group the original event stream before filtering; collapsed traces keep launch boundaries.
  if (launchesOnly) return orderedBlocks.length > 0 ? <PersistedMessageBlocksContent
    message={message} disclosureState={traceDisclosure} blocks={orderedBlocks} onSelectTool={onSelectTool}
    sourceChatId={sourceChatId} workingMode={workingMode} workedSeconds={workedSeconds} launchesOnly
  /> : null

  if (orderedBlocks.length > 0) {
    return (
      <div className="space-y-2">
        <AttachmentList attachments={imageAttachments} chatId={attachmentChatId} nativeMessageIndex={message.nativeMessageIndex} previews={!passive} />
        <PersistedMessageBlocksContent
          message={message}
          disclosureState={traceDisclosure}
          blocks={orderedBlocks}
          onSelectTool={onSelectTool}
          planActions={planActions}
          sourceChatId={sourceChatId}
          workingMode={workingMode}
          workedSeconds={workedSeconds}
        />
        <AttachmentList attachments={attachments} chatId={attachmentChatId} nativeMessageIndex={message.nativeMessageIndex} previews={!passive} />
      </div>
    )
  }

  if (!thoughts && toolCalls.length === 0 && !planSummary.trim() && planEntries.length === 0) {
    return (
      <div className="space-y-2">
        <AttachmentList attachments={imageAttachments} chatId={attachmentChatId} nativeMessageIndex={message.nativeMessageIndex} previews={!passive} />
        {goalReview ? <GoalReviewBlock review={goalReview} /> : <MessageSkillTokensContext.Provider value={skills}><MarkdownContent content={message.content} chips={message.role === 'assistant'} /></MessageSkillTokensContext.Provider>}
        <AttachmentList attachments={attachments} chatId={attachmentChatId} nativeMessageIndex={message.nativeMessageIndex} previews={!passive} />
      </div>
    )
  }

  return (
    <div className="space-y-2">
      <AttachmentList attachments={imageAttachments} chatId={attachmentChatId} nativeMessageIndex={message.nativeMessageIndex} previews={!passive} />
      {(thoughts || toolCalls.length > 0) ? (
        <CompactWorkingSummary
          headerOnly={workingMode !== 'compact'}
          expanded={expanded}
          disclosureState={traceDisclosure}
          onToggle={toggle}
          events={[
            ...(thoughts ? [{ type: 'thought' as const, text: thoughts }] : []),
            ...toolCalls.map((tool) => ({ type: 'tool_call' as const, toolCallId: tool.id })),
          ]}
          tools={toolCalls}
          active={false}
          workedSeconds={workedSeconds}
          onSelectTool={(toolId) => onSelectTool(message.id, toolId)}
          renderSubAgentHistory={sourceChatId ? (tool) => <SubAgentHistory sourceChatId={sourceChatId} tool={tool} /> : undefined}
        />
      ) : null}
      {workingMode !== 'compact' && expanded && (
        <>
          <ThinkingBlock text={thoughts} disclosureState={traceDisclosure} />
          <ToolCallInlineRows
            tools={toolCalls}
            onSelectTool={(toolId) => onSelectTool(message.id, toolId)}
            renderSubAgentHistory={sourceChatId ? (tool) => <SubAgentHistory sourceChatId={sourceChatId} tool={tool} /> : undefined}
          />
        </>
      )}
      {message.content.trim() && (goalReview ? <GoalReviewBlock review={goalReview} /> : <MessageSkillTokensContext.Provider value={skills}><MarkdownContent content={message.content} chips={message.role === 'assistant'} /></MessageSkillTokensContext.Provider>)}
      <PlanBlock
        summary={planSummary}
        entries={planEntries}
        showActions={planActions?.show}
        actionsDisabled={planActions?.disabled}
        disabledTitle={planActions?.disabledTitle}
        onApprove={planActions?.onApprove}
        onDeny={planActions?.onDeny}
      />
      <AttachmentList attachments={attachments} chatId={attachmentChatId} nativeMessageIndex={message.nativeMessageIndex} previews={!passive} />
    </div>
  )
}

export function isImageAttachment(attachment: Attachment): boolean {
  return attachment.type === 'image' || Boolean(attachment.mimeType?.startsWith('image/'))
}

export function attachmentChipKind(attachment: Attachment): ContextChipKind {
  if (attachment.type === 'markdown-store') return 'skill'
  if (attachment.type === 'directory') return 'directory'
  return isImageAttachment(attachment) ? 'image' : 'file'
}

/** `previews={false}` renders the same chips with an explicit unavailable note and never requests preview bytes. */
export function AttachmentList({ attachments, chatId, nativeMessageIndex, previews = true }: { attachments: Attachment[]; chatId?: string; nativeMessageIndex?: number; previews?: boolean }) {
  if (attachments.length === 0) return null

  const markdownStoreAttachments = attachments.filter((attachment) => attachment.type === 'markdown-store')
  const fileAttachments = attachments.filter((attachment) => attachment.type !== 'markdown-store')

  return (
    <div className="space-y-2">
      {markdownStoreAttachments.length > 0 && (
        <div className="flex flex-wrap gap-2" aria-label="Skills context">
          {markdownStoreAttachments.map((attachment) => (
            <ContextChip key={attachment.id} kind="skill" name={attachment.name} detail={attachmentLabel(attachment)} />
          ))}
        </div>
      )}
      {fileAttachments.length > 0 && (
        <div className="flex flex-wrap gap-2" aria-label="File attachments">
          {fileAttachments.map((attachment) => {
            const external = isExternalAttachmentReference(attachment)
            const native = external || Boolean(attachment.source && attachment.source !== 'legacy_path')
            const chip = <ContextChip kind={attachmentChipKind(attachment)} name={attachment.name} detail={attachmentLabel(attachment)}
              path={native ? undefined : attachment.path} meta={native ? external ? 'External reference' : 'Recorded file' : undefined} />
            const unavailable = native ? <span className="inline-flex max-w-full flex-wrap items-center gap-2">{chip}<span className="text-xs text-muted">
              {external || attachment.source === 'native_inline_pending' ? 'Bytes unavailable' : 'Preview unavailable'}
            </span></span> : chip
            if (!previews) return <span key={attachment.id} className="inline-flex max-w-full flex-wrap items-center gap-2">{chip}
              {isImageAttachment(attachment) && <span className="text-xs text-muted">Preview unavailable (read-only)</span>}</span>
            return <ImageAttachmentPreview key={attachment.id} chatId={chatId} messageIndex={nativeMessageIndex} attachment={attachment}
              fallback={chip} unavailableFallback={unavailable} />
          })}
        </div>
      )}
    </div>
  )
}

export function stoppedResponseLabel(reason: string | undefined, interrupted?: boolean): string {
  if (reason === 'forced') return 'Forced stop'
  if (reason === 'failed') return 'Provider failed'
  if (reason === 'unknown') return 'Provider stopped'
  if (reason === 'timeout' && !interrupted) return 'Stopped after timeout'
  return interrupted ? 'Response interrupted' : ''
}

export const TurnTimelineContent = memo(function TurnTimelineContent({
  disclosureState,
  interrupted = false,
  stopReason,
  startedAt,
  events,
  tools,
  planSummary,
  planEntries,
  planActions,
  pendingPermission,
  pendingUserInput,
  waitIsStale,
  waitStaleReason,
  waitSeconds,
  onSelectTool,
  onResolvePermission,
  onCancelTurn,
  onStopRuntime,
  sourceChatId,
  active = false,
  workingMode = 'verbose',
  workedSeconds,
}: {
  disclosureState?: WorkTraceDisclosureState
  startedAt?: number
  interrupted?: boolean
  stopReason?: string
  events: AcpTurnEvent[]
  tools: AcpToolCall[]
  planSummary?: string
  planEntries?: AcpPlanEntry[]
  planActions?: {
    show: boolean
    disabled: boolean
    disabledTitle: string
    onApprove: () => void
    onDeny: () => void
  }
  pendingPermission: AcpPendingPermission | null
  pendingUserInput: AcpPendingUserInput | null
  waitIsStale?: boolean
  waitStaleReason?: string
  waitSeconds?: number
  onSelectTool: (toolId: string) => void
  onResolvePermission: (requestId: string, optionId: string) => Promise<boolean | string>
  onCancelTurn: () => void
  onStopRuntime: () => void
  sourceChatId?: string
  active?: boolean
  workingMode?: WorkingDisplayMode
  workedSeconds?: number
}) {
  const { expanded, toggle, state: traceDisclosure } = useWorkTraceDisclosure(disclosureState)
  const renderedEvents = coalesceAssistantText(events, Boolean(sourceChatId))
  const traceExpanded = active ? true : expanded
  const lastAssistantEventIndex = renderedEvents.reduce((latest, event, index) => event.type === 'assistant_text' && event.text.trim() ? index : latest, -1)
  let thoughtIndex = 0
  const activeEventIndex = active && !pendingPermission && !pendingUserInput ? renderedEvents.reduce((latest, event, index) =>
    event.type === 'context_compaction_summary' || (event.type === 'assistant_text' || event.type === 'thought') && !event.text.trim() ? latest : index, -1) : -1
  const toolById = new Map(tools.map((tool) => [tool.id, tool]))
  const launchTools = new Map([...toolById].filter(([id]) => id !== pendingPermission?.toolCallId))
  const orderedEvents = sourceChatId ? groupInlineSubagents(renderedEvents, launchTools) : renderedEvents.map((entry, index) => ({ kind: 'entry' as const, entry, index }))
  const hasPlanEvent = renderedEvents.some((event) => event.type === 'plan')
  const lastPlanEventIndex = renderedEvents.reduce((latest, event, index) => event.type === 'plan' ? index : latest, -1)
  const hasPendingPermissionEvent = Boolean(
    pendingPermission &&
      renderedEvents.some((event) => event.type === 'permission_request' && event.requestId === pendingPermission.requestId)
  )
  const hasPendingPermissionToolEvent = Boolean(
    pendingPermission &&
      renderedEvents.some((event) => event.type === 'tool_call' && event.toolCallId === pendingPermission.toolCallId)
  )

  return (
    <div className="space-y-2">
      {(
        <CompactWorkingSummary
          startedAt={startedAt}
          headerOnly
          expanded={traceExpanded}
          disclosureState={traceDisclosure}
          onToggle={toggle}
          events={[]}
          tools={[]}
          active={active}
          workedSeconds={workedSeconds}
          onSelectTool={onSelectTool}
          renderSubAgentHistory={sourceChatId ? (tool) => <SubAgentHistory sourceChatId={sourceChatId} tool={tool} /> : undefined}
        />
      )}
      <div className={workingMode === 'compact' && traceExpanded ? 'conversation-events conversation-trace' : 'conversation-events'}>
      {orderedEvents.map(entry => {
        const index = entry.index
        if (entry.kind === 'subagents') return <InlineSubagentGroup key={`launches-${entry.tools[0].id}`} tools={entry.tools} sourceChatId={sourceChatId!}
          onSelectTool={onSelectTool} renderNative={tools => <NativeSubagentTools active={active} tools={tools} sourceChatId={sourceChatId}
            onSelectTool={onSelectTool} />} />
        const event = entry.entry
        if (event.type === 'html_view') return <HtmlViewCard key={`html-view-${event.requestId}`} viewId={event.requestId} title={event.title} html={event.text} />
        if (event.type === 'context_compaction_summary') return null
        if (event.type === 'session_replaced') return <InterruptedDivider key={`session-replaced-${index}`} label={event.text} />
        if (event.type === 'context_compaction' || event.type === 'context_compaction_interrupted') return <CompactionSeparator key={`compaction-${index}`} summary={event.text} tokensBefore={event.tokensBefore} tokensAfter={event.tokensAfter} interrupted={event.type === 'context_compaction_interrupted'} />
        if (event.type === 'assistant_text') {
          if (!traceExpanded && index !== lastAssistantEventIndex) return null
          return <div className="conversation-trace__text" key={`text-${index}`}><MarkdownContent content={event.text} chips /></div>
        }

        if (event.type === 'thought') {
          if (!event.text.trim()) return null
          const ordinal = thoughtIndex++
          if (!traceExpanded) return null
          return workingMode === 'compact'
            ? <div className="conversation-trace__internal" key={`thought-${index}`} data-processing-step={index === activeEventIndex || undefined}><ConversationWorkRow text={event.text} disclosureState={traceDisclosure} thoughtIndex={ordinal} onSelectTool={onSelectTool} /></div>
            : <ThinkingBlock key={`thought-${index}`} text={event.text} active={index === activeEventIndex} disclosureState={traceDisclosure} thoughtIndex={ordinal} />
        }

        if (event.type === 'plan') {
          return (
            <PlanBlock
              key={`plan-${index}`}
              summary={planSummary}
              entries={planEntries}
              showActions={index === lastPlanEventIndex && planActions?.show}
              actionsDisabled={planActions?.disabled}
              disabledTitle={planActions?.disabledTitle}
              onApprove={planActions?.onApprove}
              onDeny={planActions?.onDeny}
            />
          )
        }

        if (event.type === 'tool_call') {
          const tool = toolById.get(event.toolCallId) ?? {
            id: event.toolCallId,
            title: event.toolCallId,
            kind: 'tool',
            status: 'pending',
            content: '',
          }
          const shouldRenderPendingPermission =
            pendingPermission &&
            !hasPendingPermissionEvent &&
            pendingPermission.toolCallId === event.toolCallId


          // A native kind/receiver can describe wait or result activity too. Preserve its
          // individual tool-slot preview without reclassifying it as a consecutive launch.
          const childActivity = sourceChatId && tool.isSubAgent && pendingPermission?.toolCallId !== event.toolCallId
            ? isCompactNativeSubagentTool(tool)
              ? <NativeSubagentTools active={active} tools={[tool]} sourceChatId={sourceChatId} onSelectTool={onSelectTool} />
              : <SubagentGroup active={active} tools={[tool]} sourceChatId={sourceChatId} onSelectTool={onSelectTool}
                  renderHistory={child => <SubAgentHistory sourceChatId={sourceChatId} tool={child} />} /> : null
          return (
            <div key={`tool-${event.toolCallId}-${index}`} className="space-y-2">
              {childActivity}
              {traceExpanded && !childActivity && <div className="conversation-trace__internal" data-processing-step={index === activeEventIndex && ['pending', 'in_progress', 'running'].includes(tool.status) || undefined}>
                {workingMode === 'compact' ? <ConversationWorkRow tool={tool} onSelectTool={onSelectTool}
                  renderSubAgentHistory={sourceChatId ? (subAgentTool) => <SubAgentHistory sourceChatId={sourceChatId} tool={subAgentTool} /> : undefined} /> : <ToolCallInlineRows
                  tools={[tool]}
                  onSelectTool={onSelectTool}
                  renderSubAgentHistory={sourceChatId ? (subAgentTool) => <SubAgentHistory sourceChatId={sourceChatId} tool={subAgentTool} /> : undefined}
                />}
              </div>}
              {shouldRenderPendingPermission && (
                <PermissionInlineCard
                  permission={pendingPermission}
                  onResolve={onResolvePermission}
                  waitIsStale={waitIsStale}
                  waitStaleReason={waitStaleReason}
                  waitSeconds={waitSeconds}
                  onCancelTurn={onCancelTurn}
                  onStopRuntime={onStopRuntime}
                />
              )}

            </div>
          )
        }

        if (event.type === 'permission_request' && pendingPermission?.requestId === event.requestId) {
          return (
            <PermissionInlineCard
              key={`permission-${event.requestId}-${index}`}
              permission={pendingPermission}
              onResolve={onResolvePermission}
              waitIsStale={waitIsStale}
              waitStaleReason={waitStaleReason}
              waitSeconds={waitSeconds}
              onCancelTurn={onCancelTurn}
              onStopRuntime={onStopRuntime}
            />
          )
        }


        return null
      })}
      </div>
      {!hasPlanEvent && ((planSummary?.trim() ?? '') || (planEntries?.length ?? 0) > 0) && (
        <PlanBlock
          summary={planSummary}
          entries={planEntries}
          showActions={planActions?.show}
          actionsDisabled={planActions?.disabled}
          disabledTitle={planActions?.disabledTitle}
          onApprove={planActions?.onApprove}
          onDeny={planActions?.onDeny}
        />
      )}
      {pendingPermission && !hasPendingPermissionEvent && !hasPendingPermissionToolEvent && (
        <PermissionInlineCard permission={pendingPermission} onResolve={onResolvePermission}
          waitIsStale={waitIsStale} waitStaleReason={waitStaleReason} waitSeconds={waitSeconds}
          onCancelTurn={onCancelTurn} onStopRuntime={onStopRuntime} />
      )}
      {stoppedResponseLabel(stopReason, interrupted) && <InterruptedDivider label={stoppedResponseLabel(stopReason, interrupted)} />}
    </div>
  )
})
