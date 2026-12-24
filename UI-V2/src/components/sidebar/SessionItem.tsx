import { returnToSubagentParent, subagentRouteFor, subscribeSubagentNavigation, subagentNavigationRevision, hasNativeSubagentLineage, subagentParentFor } from '../../utils/subagentNavigation'
import { SnoozeMenu } from './SnoozeMenu'
import { RowSubmenu } from './RowSubmenu'
import { startNewChatInFolder } from './startNewChatInFolder'
import { isCefContext, sendToCEF } from '../../ipc/cefBridge'
import { useState, useRef, useEffect, useLayoutEffect, useMemo, useSyncExternalStore, memo, useContext } from 'react'
import type { FocusEvent as ReactFocusEvent, KeyboardEvent as ReactKeyboardEvent, MouseEvent as ReactMouseEvent, RefObject } from 'react'
import { ChatSortContext, type ChatSortList } from './sortableDrag'
import { automationStartPending, subscribeOutgoingAttempts } from '../../utils/outgoingMessagePresentation'
import {
  Pin, MoreHorizontal, Pencil, Trash2, HelpCircle, ClipboardList, Brain,
  ShieldCheck, SquareChevronRight, FileText, TriangleAlert, CircleAlert, Check,
  Folder as FolderIcon, GitBranch, Monitor, Server, CircleDashed, CircleCheck,
  MessageCircleQuestion, ShieldQuestion, Copy, RefreshCw, MessageSquarePlus, AlarmClockOff, Clock, SmilePlus, Bot, Eye,
} from 'lucide-react'
import { useVcsFollowKey } from '../shared/VcsFollowChoice'
import { useAppStore, type AcpAttentionKind } from '../../store/useAppStore'
import { useShallow } from 'zustand/react/shallow'
import { shallow } from 'zustand/shallow'
import type { Session, Folder } from '../../types/session'
import type { AppState } from '../../store/storeTypes'
import { sessionById } from '../../utils/sessionIndex'
import { useListedSessions } from '../../hooks/useListedSessions'
import { IconButton, MenuItem, Presence, ViewportMenu } from '../ui'
import { DeleteConfirmDialog, chatDeleteFailure, relatedBranchContents } from './DeleteConfirmDialog'
import { ProviderLogo } from '../shared/ProviderLogo'
import {
  chatGridLeaves,
  chatPaneColors,
  activateExistingChatPane,
  readChatGridLayout,
  subscribeChatGridLayout,
} from '../../utils/chatGridStorage'
import { GEMINI_CLI_PROVIDER_ID, providerShortName } from '../../utils/providerMetadata'
import { preferredFamilyChat } from '../../utils/branchPreferenceStorage'
import { CollectionMenuItems } from './CollectionMenuItems'
import { GeminiChildBrowser } from './GeminiChildBrowser'
import { GEMINI_ENABLED } from '../../config/buildFeatures'
import { ChatSelectionContext, CopyDetailItems, MenuDivider, SingleOnlyMenuItem, markChatsDone, setChatsPinned, wakeChats, type CopyDetail } from './bulkActions'
import { runForEach, type BulkTarget } from '../../utils/runForEach'
import { displayedChatStatus, type DisplayedChatStatus } from './chatSearch'
import { CustomIcon, useCustomIconPicker } from '../shared/CustomIcon'
import { resolveCustomIcon } from '../../types/customIcon'
import { failureDetail, reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { sidebarIconPaint } from './sidebarIconPaint'
import { ATTENTION_LABELS, chatRowStatusText } from './chatRowStatus'
import type { CustomIcon as CustomIconValue } from '../../types/customIcon'
import { SSH_ENABLED } from '../../config/buildFeatures'
import { formatElapsed } from '../../utils/elapsed'
import { useNow } from '../../hooks/useNow'

/** Sidebar rows are one dense line, so they drop seconds from one minute on; the chat shows the same time with seconds. */
function WorkingDuration({ startedAtMs }: { startedAtMs: number }) {
  const now = useNow(true)
  return <span className="tabular-nums">{formatElapsed(now - startedAtMs, { seconds: 'under-minute' })}</span>
}

const branchCache = new Map<string, string>()

/** An SVN working copy's sidebar label: its repository path without `^/`, decoded (`branches/feature a`); '' when unknown. */
export function svnSidebarBranch(location: string | undefined): string {
  if (!location?.startsWith('^/')) return ''
  const path = location.slice(2)
  try { return decodeURIComponent(path) } catch { return path }
}

/** Cache branches by workspace scope; discard replies from a prior scope or refresh. */
function useActivityBranch(session: Session | null | undefined, row: RefObject<HTMLDivElement>): string {
  const sessionId = session?.id
  const isolatedBranch = session?.workspaceBranchName
  const importedReadOnly = session?.importedReadOnly === true
  const scope = sessionId ? JSON.stringify([sessionId, session?.executionHostId ?? 'local', session?.workspaceDirectory ?? '', session?.workspaceWorktreeDirectory ?? '', session?.folderId ?? '']) : ''
  const refresh = (session?.interactionAt ?? session?.updatedAt)?.getTime() ?? 0
  const vcsFollowKey = useVcsFollowKey()
  const [branch, setBranch] = useState(() => ({ scope, name: branchCache.get(scope) || '' }))
  const [visible, setVisible] = useState(() => typeof IntersectionObserver === 'undefined')
  useEffect(() => {
    if (!sessionId || isolatedBranch || importedReadOnly || typeof IntersectionObserver === 'undefined' || !row.current) return
    // Offscreen activity cards must not fill the serial VCS queue at startup.
    const observer = new IntersectionObserver((entries) => {
      setVisible(entries.some((entry) => entry.isIntersecting))
    }, { rootMargin: '100px' })
    observer.observe(row.current)
    return () => observer.disconnect()
  }, [sessionId, isolatedBranch, importedReadOnly, row])
  useEffect(() => {
    if (!visible || !sessionId || isolatedBranch || importedReadOnly) return
    let cancelled = false
    void useAppStore.getState().getVcsCommitStatus(sessionId, 'git', { includeLineStats: false, contextOnly: true, requestId: `sidebar-branch:${scope}:${refresh}` }).then((status) => {
      if (cancelled) return
      // SVN shows where its working copy is switched to (`branches/x`, `trunk`), Git its checked-out branch.
      const next = !status?.available ? '' : status.activeVcsType === 'svn' ? svnSidebarBranch(status.svnLocation) : status.branchOrRevision || ''
      branchCache.set(scope, next)
      setBranch({ scope, name: next })
    })
    return () => { cancelled = true }
  }, [scope, refresh, sessionId, isolatedBranch, importedReadOnly, visible, vcsFollowKey])
  return importedReadOnly ? '' : isolatedBranch || (branch.scope === scope ? branch.name : '')
}

type ActivityStatus = { label: string; color: string; Icon: typeof CircleCheck }

const AUTOMATION_HELD_STATUS: ActivityStatus = { label: 'Waiting for approval', color: 'var(--warning)', Icon: ShieldQuestion }
/** Shown between wakes while a pull request watch keeps the chat in Active Chats. */
const WATCHING_STATUS: ActivityStatus = { label: 'Watching PR', color: 'var(--info)', Icon: Eye }

/** T3-style at-a-glance label for a card that is not running. */
export function activityStatusLabel(status: DisplayedChatStatus): ActivityStatus | null {
  if (status?.type === 'attention') {
    if (status.kind === 'error') return { label: 'Failed', color: 'var(--error)', Icon: CircleAlert }
    if (status.kind === 'permission' || status.kind === 'command' || status.kind === 'file') return { label: 'Approval', color: 'var(--warning)', Icon: ShieldQuestion }
    return { label: 'Input', color: 'var(--accent)', Icon: MessageCircleQuestion }
  }
  if (status?.type === 'done') return { label: 'Done', color: 'var(--success)', Icon: CircleCheck }
  return null
}

export function formatActivityAge(date: Date | null | undefined, nowMs = Date.now()): string {
  if (!date || Number.isNaN(date.getTime())) return ''
  const minutes = Math.max(0, Math.floor((nowMs - date.getTime()) / 60000))
  if (minutes < 1) return 'now'
  if (minutes < 60) return `${minutes}m`
  const hours = Math.floor(minutes / 60)
  if (hours < 24) return `${hours}h`
  return `${Math.floor(hours / 24)}d`
}

function formatSidebarTime(date: Date | null): string {
  if (!date || Number.isNaN(date.getTime())) {
    return ''
  }

  const now = new Date()
  const isSameDay = date.toDateString() === now.toDateString()
  if (isSameDay) {
    return date.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' })
  }

  const yesterday = new Date(now)
  yesterday.setDate(now.getDate() - 1)
  if (date.toDateString() === yesterday.toDateString()) {
    return 'Yesterday'
  }

  return date.toLocaleDateString([], {
    month: 'short',
    day: 'numeric',
  })
}

function formatSidebarTimeTitle(date: Date | null): string {
  if (!date || Number.isNaN(date.getTime())) {
    return 'Last opened time unavailable'
  }

  return `Last opened ${date.toLocaleString([], {
    month: 'short',
    day: 'numeric',
    year: 'numeric',
    hour: '2-digit',
    minute: '2-digit',
  })}`
}

function sidebarPathName(path: string): string {
  const segments = path.replace(/\\/g, '/').replace(/\/+$/, '').split('/').filter(Boolean)
  return segments[segments.length - 1] ?? ''
}

function workspacePathIdentity(path: string): string {
  const normalized = path.replace(/\\/g, '/').replace(/\/+$/, '')
  return /^[a-z]:/i.test(normalized) ? normalized.toLowerCase() : normalized
}

interface SessionItemProps {
  sessionId: string
  session?: Session
  familySessionIds?: string[]
  /** `multi` while the row is one of several selected rows. */
  selected?: boolean | 'multi'
  activityLayout?: boolean
  /** Activity card context: workspace folder, its icon and the machine it runs on. */
  activityFolderName?: string
  activityFolderIcon?: CustomIconValue
  activityHostLabel?: string
  activityHostRemote?: boolean
  /** Reports the resolved selected chat to a phone-local navigation owner. */
  onSessionOpen?: (sessionId: string) => void
  onSessionClick?: (sessionId: string, event: ReactMouseEvent<HTMLDivElement>) => boolean
  /** Verified native subagent child: same row, robot glyph instead of the provider/custom icon. */
  subagentRow?: boolean
  /** Pinned or Active row the user can reorder by drag or Arrow Up/Down; other rows keep their time order. */
  sortList?: ChatSortList
}


export function sidebarStatusIcon(kind: AcpAttentionKind, size = 12) {
  const props = { size, 'aria-hidden': true } as const
  switch (kind) {
    case 'question': return <HelpCircle {...props} />
    case 'plan': return <ClipboardList {...props} />
    case 'memory': return <Brain {...props} />
    case 'permission': return <ShieldCheck {...props} />
    case 'command': return <SquareChevronRight {...props} />
    case 'file': return <FileText {...props} />
    case 'error': return <TriangleAlert {...props} />
    default: return <CircleAlert {...props} />
  }
}

/** Wake time for a snoozed row: clock only today, weekday added for later days. */
function formatWakeTime(untilMs: number): string {
  const wake = new Date(untilMs)
  const time = wake.toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' })
  return wake.toDateString() === new Date().toDateString() ? time : `${wake.toLocaleDateString([], { weekday: 'short' })} ${time}`
}

/** Hover/focus dwell before a row warms its chat history (#624). */
const PREFETCH_INTENT_MS = 150

const HOVER_FADE = 'transition-opacity duration-100 group-hover:opacity-0 group-focus-within:opacity-0'

const workspaceKey = (hostId: string, directory: string) => `${hostId}\0${workspacePathIdentity(directory)}`
const workspaceNameIndexes = new WeakMap<Folder[], Map<string, string>>()
function workspaceNames(folders: Folder[]): Map<string, string> {
  let names = workspaceNameIndexes.get(folders)
  if (!names) {
    names = new Map()
    for (const folder of folders) {
      const key = workspaceKey(folder.executionHostId || 'local', folder.directory)
      if (!names.has(key)) names.set(key, folder.name)
    }
    workspaceNameIndexes.set(folders, names)
  }
  return names
}

const EMPTY_ROW_SUMMARY = {
  name: '',
  attentionRevision: undefined as Session['attentionRevision'],
  automationHeld: false,
  snoozedUntilMs: 0,
  lastOpenedAt: null as Date | null,
  isPinned: false,
  providerId: undefined as Session['providerId'],
  customIcon: undefined as Session['customIcon'],
  folderId: null as string | null,
  workspaceDirectory: '',
  worktreeDirectory: '',
  sourceDirectory: '',
  branchName: '',
  executionHostId: 'local',
  importedReadOnly: false,
}
const rowSummaries = new WeakMap<Session, typeof EMPTY_ROW_SUMMARY>()
/** What a row shows of its chat, worked out once per chat object: every row asks on every store update. */
function rowSummary(session: Session | undefined) {
  if (!session) return EMPTY_ROW_SUMMARY
  let summary = rowSummaries.get(session)
  if (!summary) {
    summary = {
      name: session.name,
      attentionRevision: session.attentionRevision,
      automationHeld: Boolean(session.automationPendingPrompt),
      snoozedUntilMs: session.snoozedUntilMs ?? 0,
      lastOpenedAt: session.lastOpenedAt ?? session.updatedAt ?? null,
      isPinned: session.isPinned ?? false,
      providerId: session.providerId,
      customIcon: session.customIcon,
      folderId: session.folderId,
      workspaceDirectory: session.workspaceDirectory ?? '',
      worktreeDirectory: session.workspaceWorktreeDirectory ?? '',
      sourceDirectory: session.workspaceSourceDirectory ?? '',
      branchName: session.workspaceBranchName ?? '',
      executionHostId: session.executionHostId || 'local',
      importedReadOnly: session.importedReadOnly === true,
    }
    rowSummaries.set(session, summary)
  }
  return summary
}

/** What a row reads from the store, through one subscription: an update that leaves `inputs` alone costs the row a comparison.
 * Anything it reads outside the store must re-render it, which reads it again. */
function useRow<T extends object>(inputs: (state: AppState) => unknown[], read: (state: AppState) => T): T {
  const kept = useRef<T>()
  let seen: unknown[] | undefined
  return useAppStore((state) => {
    const next = inputs(state)
    if (!seen || !shallow(seen, next)) {
      const value = read(state)
      if (!shallow(kept.current, value)) kept.current = value
      seen = next
    }
    return kept.current!
  })
}

export const SessionItem = memo(function SessionItem({ sessionId, session, familySessionIds: providedFamilySessionIds, selected = false, activityLayout = false, activityFolderName, activityFolderIcon, activityHostLabel, activityHostRemote = false, onSessionClick, onSessionOpen, subagentRow = false, sortList }: SessionItemProps) {
  useSyncExternalStore(subscribeSubagentNavigation, subagentNavigationRevision)
  const familySessionIds = useListedSessions((sessions) => providedFamilySessionIds ?? sessions
    .filter((candidate) => candidate.id === sessionId || (!subagentParentFor(candidate, sessions) && (candidate.branchRootChatId || candidate.parentChatId || candidate.id) === sessionId))
    .map((candidate) => candidate.id), [providedFamilySessionIds, sessionId])
  // Re-renders when the attempt changes; the row below also follows native's pending prompts.
  useSyncExternalStore(subscribeOutgoingAttempts, () => { const state = useAppStore.getState(); const chat = session ?? sessionById(state.sessions, sessionId); return chat ? automationStartPending(chat, state.acpBindingBySessionId[sessionId]?.pendingDirectPrompts) : false })
  const sessionSummary = useRow((state) => {
    const chat = session ?? sessionById(state.sessions, sessionId)
    const activeId = state.activeSessionId
    // A row's selection follows the pane layout while its family is open, and a subagent's follows its parent.
    const followsList = familySessionIds.includes(activeId ?? '') || Boolean(chat && (hasNativeSubagentLineage(chat) || chat.subagentParentChatId === activeId))
    return [chat, activeId, state.folders, state.prWatches, state.showProviderIconsInSidebar, state.showWorktreePathInSidebar, activityLayout ? sessionById(state.sessions, sessionId) : null,
      followsList ? state.sessions : null, followsList ? readChatGridLayout().activeLeafId : null,
      state.acpBindingBySessionId[sessionId], ...familySessionIds.flatMap((id) => [state.acpBindingBySessionId[id], state.cliBindingBySessionId[id]])]
  }, (state) => {
    const chat = session ?? sessionById(state.sessions, sessionId)
    const summary = rowSummary(chat)
    const activeId = state.activeSessionId
    const acpBindings = familySessionIds.map((id) => state.acpBindingBySessionId[id])
    // Verified native lineage, not only the catalogue's prop, decides the robot icon on every sidebar path.
    const lineageSubagent = Boolean(chat && hasNativeSubagentLineage(chat))
    const isActive = familySessionIds.includes(activeId ?? '')
    let selection = { childSelected: false, isSelectedChat: false, hasNavigationRoute: false }
    if (activeId === sessionId || isActive || lineageSubagent || (chat && chat.subagentParentChatId === activeId)) {
      const navigationParent = chat && subagentParentFor(chat, state.sessions)
      const route = chat && subagentRouteFor(readChatGridLayout().activeLeafId, navigationParent || chat)
      const childSelected = (navigationParent?.id === activeId || activeId === sessionId) && route?.kind === 'native' && route.chatId === sessionId
      selection = { childSelected, isSelectedChat: childSelected || (activeId === sessionId && !route), hasNavigationRoute: Boolean(route) }
    }
    let status = summary.automationHeld ? null : displayedChatStatus(familySessionIds.map((id) => state.cliBindingBySessionId[id]), acpBindings)
    if (!summary.automationHeld && chat && automationStartPending(chat, state.acpBindingBySessionId[sessionId]?.pendingDirectPrompts) && (!status || status.type === 'done')) status = { type: 'processing' }
    const starts = !activityLayout ? [] : acpBindings.flatMap((binding) => binding?.processing && binding.processingStartedAtMs ? [binding.processingStartedAtMs] : [])
    return {
      ...summary, ...selection, lineageSubagent, isActive,
      sourceFolderName: summary.sourceDirectory ? workspaceNames(state.folders).get(workspaceKey(summary.executionHostId, summary.sourceDirectory)) ?? '' : '',
      showProviderIcon: state.showProviderIconsInSidebar,
      showWorktreePath: state.showWorktreePathInSidebar,
      lifecycle: status ? status.type === 'attention' ? `attention:${status.kind}` as const : status.type : null,
      workingStartedAtMs: starts.length > 0 ? Math.min(...starts) : null,
      // A streaming reply does not refresh the `session` the sidebar passes, so a card that shows its age reads the time itself.
      updatedAtMs: activityLayout && status?.type !== 'processing' ? (sessionById(state.sessions, sessionId) ?? session)?.updatedAt?.getTime() : undefined,
      watchingPullRequest: state.prWatches.some((watch) => watch.watching && familySessionIds.includes(watch.chatId)),
    }
  })
  const { lineageSubagent, sourceFolderName, showProviderIcon, showWorktreePath, isActive, childSelected, isSelectedChat, hasNavigationRoute,
    lifecycle, workingStartedAtMs, updatedAtMs, watchingPullRequest } = sessionSummary
  const lifecycleStatus = useMemo<DisplayedChatStatus>(() => !lifecycle ? null
    : lifecycle === 'processing' || lifecycle === 'done' ? { type: lifecycle } : { type: 'attention', kind: lifecycle.slice('attention:'.length) as AcpAttentionKind }, [lifecycle])
  const isSubagentRow = subagentRow || lineageSubagent
  const sourceWorkspaceName = sourceFolderName || sidebarPathName(sessionSummary.sourceDirectory) || activityFolderName || 'Unsorted'
  const worktreeName = sessionSummary.branchName.trim() || sidebarPathName(sessionSummary.worktreeDirectory)
  const sessionName = sessionSummary.name
  const sessionLastOpenedAt = sessionSummary.lastOpenedAt
  const isPinned = sessionSummary.isPinned
  const selectChat = () => {
    const current = useAppStore.getState()
    const { setActiveSession } = current
    const child = current.sessions.find(candidate => candidate.id === sessionId)
    const parent = child && subagentParentFor(child, current.sessions)
    if (parent) { setActiveSession(sessionId); onSessionOpen?.(sessionId); return }
    returnToSubagentParent(sessionId)
    if (sessionSummary.attentionRevision) void useAppStore.getState().acknowledgeChatAttention(sessionId, sessionSummary.attentionRevision)
    const state = useAppStore.getState()
    const sessions = state.sessions
    const clickedSession = session ?? sessions.find((candidate) => candidate.id === sessionId)
    const branchRootId = clickedSession?.branchRootChatId || clickedSession?.parentChatId || clickedSession?.id
    if (clickedSession && branchRootId === sessionId) {
      const activeFamilyChatId = state.activeSessionId !== sessionId && familySessionIds.includes(state.activeSessionId ?? '')
        ? state.activeSessionId
        : null
      const rememberedChatId = preferredFamilyChat(branchRootId, familySessionIds)
      let preferredChatId = rememberedChatId ?? activeFamilyChatId
      if (activityLayout) {
        const familyActivity = familySessionIds.map((id) => ({ id, status: displayedChatStatus(
          [state.cliBindingBySessionId[id]], [state.acpBindingBySessionId[id]]
        ) }))
        const status = familyActivity.find((candidate) => candidate.status?.type === 'attention')?.status ??
          familyActivity.find((candidate) => candidate.status?.type === 'processing')?.status
        if (status) {
          const matchingIds = familyActivity.filter((candidate) => candidate.status?.type === status.type &&
            (status.type !== 'attention' || (candidate.status.type === 'attention' && candidate.status.kind === status.kind)) &&
            sessions.some((chat) => chat.id === candidate.id)).map((candidate) => candidate.id)
          // Open the branch supplying the family status without moving a conversation while it is being read.
          preferredChatId = [state.activeSessionId, rememberedChatId, ...matchingIds].find((id) => id && matchingIds.includes(id)) ?? preferredChatId
        }
      }
      const preferredChat = preferredChatId ? sessions.find((candidate) => candidate.id === preferredChatId) : undefined
      let deepestChat: Session | undefined = preferredChat
      if (!deepestChat) {
        const familyIds = familySessionIds.length > 0 ? new Set(familySessionIds) : undefined
        const family = new Map<string, Session>()
        for (const candidate of sessions) {
          if (familyIds ? familyIds.has(candidate.id) : (candidate.branchRootChatId || candidate.parentChatId || candidate.id) === branchRootId) family.set(candidate.id, candidate)
        }
        const depths = new Map<string, number>([[branchRootId, 0]])
        const depth = (chat: Session): number => {
          const path: string[] = []
          const visited = new Set<string>()
          let current: Session | undefined = chat
          while (current && !depths.has(current.id) && !visited.has(current.id)) {
            visited.add(current.id)
            path.push(current.id)
            current = current.parentChatId ? family.get(current.parentChatId) : undefined
          }
          let value = current ? depths.get(current.id) ?? -1 : -1
          for (let index = path.length - 1; index >= 0; index--) {
            if (value >= 0) value++
            depths.set(path[index], value)
          }
          return depths.get(chat.id) ?? -1
        }
        const compareDepth = (a: Session, b: Session) =>
          depth(a) - depth(b) ||
          (a.messageCount ?? 0) - (b.messageCount ?? 0) ||
          (a.updatedAt?.getTime() ?? 0) - (b.updatedAt?.getTime() ?? 0) ||
          b.id.localeCompare(a.id)
        for (const candidate of family.values()) {
          if (!deepestChat || compareDepth(candidate, deepestChat) > 0) {
            deepestChat = candidate
          }
        }
      }
      const chatId = deepestChat?.id ?? sessionId
      activateExistingChatPane(chatId)
      setActiveSession(chatId)
      onSessionOpen?.(chatId)
      return
    }
    activateExistingChatPane(sessionId)
    setActiveSession(sessionId)
    onSessionOpen?.(sessionId)
  }
  const deleteSessions = useAppStore((s) => s.deleteSessions)

  const [editing, setEditing] = useState(false)
  const [editValue, setEditValue] = useState(sessionName)
  const [gridLayout, setGridLayout] = useState(readChatGridLayout)
  // Context/overflow menu anchored to a viewport position (cursor or button).
  const [menuPos, setMenuPos] = useState<{ x: number; y: number } | null>(null)
  // Only an open menu shows these, so a closed one looks nothing up. Its workspace opens the same New chat dialog as the
  // workspace header, which preselects its host.
  const { canReuseWorktree, workspaceFolderId, nativeSessionId } = useAppStore(useShallow((state) => {
    const source = menuPos ? sessionById(state.sessions, sessionId) : undefined
    const folderId = source?.folderId
    return {
      canReuseWorktree: Boolean(source && !source.importedReadOnly && source.workspaceIsolationKind === 'gitWorktree' && source.workspaceWorktreeDirectory && source.folderId && (source.executionHostId || 'local') === 'local'),
      workspaceFolderId: folderId && state.folders.some((folder) => folder.id === folderId) ? folderId : null,
      nativeSessionId: menuPos ? state.acpBindingBySessionId[sessionId]?.sessionId ?? '' : '',
    }
  }))
  // Resting row text (wake time, age, status) gives way whenever the hover actions show, so they never overlap.
  const restingFade = menuPos ? 'transition-opacity duration-100 opacity-0' : HOVER_FADE
  // Rows of the multi-selection the open menu acts on; empty while the menu targets only this row.
  const [menuSelectionIds, setMenuSelectionIds] = useState<string[]>([])
  const chatSelection = useContext(ChatSelectionContext)
  const chatSort = useContext(ChatSortContext)
  const sortable = Boolean(sortList && chatSort) && !editing
  const selectionIds = () => {
    const ids = selected && chatSelection ? chatSelection.selectedIds() : []
    return ids.length > 1 ? ids : []
  }
  const selectionTargets = (ids: string[]) => {
    const sessions = useAppStore.getState().sessions
    return ids.flatMap((id) => { const chat = sessions.find((candidate) => candidate.id === id); return chat ? [{ id, label: chat.name }] : [] })
  }
  // Hover actions on a row of a multi-selection apply to the whole selection, like its menu.
  const setPinnedFromRow = (pinned: boolean) => {
    const ids = selectionIds()
    if (ids.length > 0) void setChatsPinned(ids, pinned)
    else void useAppStore.getState().setSessionPinned(sessionId, pinned)
  }
  const multiSelected = selected === 'multi'
  const openMenu = (point: { x: number; y: number }) => {
    setMenuSelectionIds(selectionIds())
    setMenuPos(point)
  }
  const [snoozePos, setSnoozePos] = useState<{ x: number; y: number } | null>(null)
  const [snoozeTargets, setSnoozeTargets] = useState<BulkTarget[]>([])
  const snoozeRef = useRef<HTMLDivElement>(null)
  const snoozedUntilMs = sessionSummary.snoozedUntilMs
  const isSnoozed = snoozedUntilMs > Date.now()
  const [confirmDelete, setConfirmDelete] = useState(false)
  const confirmDeleteRef = useRef(confirmDelete)
  confirmDeleteRef.current = confirmDelete
  const [childBrowserOpen, setChildBrowserOpen] = useState(false)
  const canBrowseGeminiChildren = GEMINI_ENABLED && sessionSummary.providerId === GEMINI_CLI_PROVIDER_ID && !sessionSummary.importedReadOnly && !isSubagentRow && isCefContext()
  const [deleting, setDeleting] = useState(false)
  const [deleteError, setDeleteError] = useState('')
  const iconPicker = useCustomIconPicker()
  const chatIcon = resolveCustomIcon(sessionSummary.customIcon)
  const workspacePath = sessionSummary.worktreeDirectory || sessionSummary.workspaceDirectory
  const branchName = sessionSummary.branchName.trim()
  const copyItems: CopyDetail[] = [
    { label: 'Chat name', value: sessionName },
    { label: 'Chat ID', value: sessionId },
    ...(workspacePath ? [{ label: 'Workspace path', value: workspacePath }] : []),
    ...(branchName ? [{ label: 'Branch', value: branchName }] : []),
    ...(nativeSessionId ? [{ label: 'Native session ID', value: nativeSessionId }] : []),
  ]
  const [generatingTitle, setGeneratingTitle] = useState(false)
  const [cancellingTitle, setCancellingTitle] = useState(false)
  const titleRequestPending = useRef(false)
  const titleCancelled = useRef(false)
  const regenerateTitle = async () => {
    if (titleRequestPending.current) return
    if (!isCefContext()) { reportAppNotice('Title generation is available in the desktop app.', 'info'); return }
    titleRequestPending.current = true
    titleCancelled.current = false
    setGeneratingTitle(true)
    try {
      const response = await sendToCEF<{ chatId: string; title: string }>({ action: 'regenerateChatTitle', payload: { chatId: sessionId } }, false)
      if (!response.ok) throw new Error(response.error || '')
      if (response.data?.chatId !== sessionId || typeof response.data.title !== 'string' || !response.data.title.trim() || new TextEncoder().encode(response.data.title).length > 240 || /[\x00-\x1f\x7f]/.test(response.data.title)) throw new Error('The title worker returned an invalid response.')
      // The native state push owns the rename, including concurrent-change checks.
      reportAppNotice('Chat title updated.', 'success')
    } catch (error) {
      // A cancel the user asked for is not a failure.
      if (titleCancelled.current) reportAppNotice('Title generation cancelled.', 'info')
      else reportAppFailure('Could not generate a title.', failureDetail(error, 'Try again.'))
    } finally {
      titleRequestPending.current = false
      setGeneratingTitle(false)
      setCancellingTitle(false)
    }
  }
  const cancelTitle = async () => {
    if (cancellingTitle) return
    setCancellingTitle(true)
    try {
      // Set before the request: the generation's own "cancelled" reply can arrive before this one.
      titleCancelled.current = true
      const response = await sendToCEF({ action: 'cancelChatTitle', payload: { chatId: sessionId } }, false)
      if (!response.ok) throw new Error(response.error || '')
    } catch (error) {
      titleCancelled.current = false
      setCancellingTitle(false)
      reportAppFailure('Could not cancel title generation.', failureDetail(error, 'Try again.'))
    }
  }
  const showMenu = menuPos !== null
  const inputRef = useRef<HTMLInputElement>(null)
  const menuRef = useRef<HTMLDivElement>(null)
  const rowRef = useRef<HTMLDivElement>(null)
  // The visual row around the chat's one interactive element and its sibling action buttons.
  const frameRef = useRef<HTMLDivElement>(null)
  // Hover or focus intent warms a cold chat's history; a quick pass across the list starts nothing.
  const prefetchTimer = useRef<ReturnType<typeof setTimeout>>(undefined)
  const schedulePrefetch = () => {
    clearTimeout(prefetchTimer.current)
    prefetchTimer.current = setTimeout(() => useAppStore.getState().prefetchSessionMessages(sessionId), PREFETCH_INTENT_MS)
  }
  const cancelPrefetch = () => clearTimeout(prefetchTimer.current)
  useEffect(() => cancelPrefetch, [])
  // Pointer and keyboard intent share one dwell: leaving with the pointer keeps it while the row holds focus,
  // and focus moving between the row's own controls neither restarts nor cancels it.
  const crossesRow = (event: ReactFocusEvent<HTMLDivElement>) =>
    !(event.relatedTarget instanceof Node) || !event.currentTarget.contains(event.relatedTarget)
  const menuReturnFocusRef = useRef<HTMLElement | null>(null)
  const activityDate = updatedAtMs === undefined ? sessionLastOpenedAt : new Date(updatedAtMs)
  const lastOpenedLabel = activityLayout ? '' : formatSidebarTime(sessionLastOpenedAt)
  const activityBranch = useActivityBranch(activityLayout ? session : null, rowRef)
  const activityWorktree = activityLayout ? sessionSummary.worktreeDirectory.trim() : ''
  // Attention outranks the watch; a finished turn does not, because the chat is still waiting on its pull request.
  const activityStatus = !activityLayout ? null : sessionSummary.automationHeld ? AUTOMATION_HELD_STATUS
    : watchingPullRequest && lifecycleStatus?.type !== 'attention' ? WATCHING_STATUS : activityStatusLabel(lifecycleStatus)
  // The row's name carries what its icons and colours show: status, snooze and bulk selection.
  const rowLabel = [
    `Open chat ${sessionName}`,
    chatRowStatusText(lifecycleStatus, { automationHeld: sessionSummary.automationHeld, watchingPullRequest: activityLayout && watchingPullRequest }),
    !activityLayout && isSnoozed ? `snoozed until ${formatWakeTime(snoozedUntilMs)}` : '',
    selected ? 'selected for bulk actions' : '',
  ].filter(Boolean).join(', ')
  const lastOpenedTitle = activityLayout ? '' : formatSidebarTimeTitle(sessionLastOpenedAt)
  const gridLeaves = chatGridLeaves(gridLayout.root)
  const paneIndexes = gridLeaves.flatMap((leaf, index) => familySessionIds.includes(leaf.sessionId) ? [index] : [])
  const paneNumbers = paneIndexes.map((index) => index + 1)
  const paneLabel = paneNumbers.length === 1
    ? `Shown in pane ${paneNumbers[0]}`
    : `Shown in panes ${paneNumbers.slice(0, -1).join(', ')} and ${paneNumbers[paneNumbers.length - 1]}`

  useEffect(() => {
    if (editing && inputRef.current) {
      inputRef.current.focus()
      inputRef.current.select()
    }
  }, [editing])

  // Rows consume only pane count and family indexes; other layout changes need no render.
  useLayoutEffect(() => {
    const refresh = (layout: ReturnType<typeof readChatGridLayout>) => setGridLayout((previous) => {
      const oldLeaves = chatGridLeaves(previous.root)
      const nextLeaves = chatGridLeaves(layout.root)
      const indexes = (leaves: typeof oldLeaves) => leaves.flatMap((leaf, index) => familySessionIds.includes(leaf.sessionId) ? [index] : [])
      return oldLeaves.length === nextLeaves.length && shallow(indexes(oldLeaves), indexes(nextLeaves)) ? previous : layout
    })
    refresh(readChatGridLayout())
    return subscribeChatGridLayout(refresh)
  }, [familySessionIds])

  // Close context menu on outside click
  useEffect(() => {
    if (!showMenu) return
    menuRef.current?.querySelector<HTMLButtonElement>('button:not([aria-disabled="true"])')?.focus()
    const handler = (e: MouseEvent) => {
      if (e.target instanceof Element && e.target.closest('[data-viewport-menu]')) return
      if (menuRef.current && !menuRef.current.contains(e.target as Node)) {
        setMenuPos(null)
      }
    }
    const onKey = (e: KeyboardEvent) => {
      if (e.key !== 'Escape') return
      setMenuPos(null)
      menuReturnFocusRef.current?.focus()
    }
    document.addEventListener('mousedown', handler)
    document.addEventListener('keydown', onKey)
    return () => {
      document.removeEventListener('mousedown', handler)
      document.removeEventListener('keydown', onKey)
    }
  }, [showMenu])

  // Snooze popover closes on outside click or Escape, like the row menu.
  useEffect(() => {
    if (!snoozePos) return
    snoozeRef.current?.querySelector<HTMLButtonElement>('button')?.focus()
    const handler = (e: MouseEvent) => {
      if (e.target instanceof Element && e.target.closest('[data-viewport-menu]')) return
      if (snoozeRef.current && !snoozeRef.current.contains(e.target as Node)) setSnoozePos(null)
    }
    const onKey = (e: KeyboardEvent) => { if (e.key === 'Escape') setSnoozePos(null) }
    document.addEventListener('mousedown', handler)
    document.addEventListener('keydown', onKey)
    return () => {
      document.removeEventListener('mousedown', handler)
      document.removeEventListener('keydown', onKey)
    }
  }, [snoozePos])

  // The title may change while the field is open (Regenerate title, a rename on the phone), so an untouched field is
  // recognised by the title it opened with, and leaving it never writes that older title back.
  const renameStartRef = useRef(sessionName)
  const beginRename = () => { renameStartRef.current = sessionName; setEditValue(sessionName); setEditing(true) }
  const commitRename = () => {
    const trimmed = editValue.trim()
    if (trimmed && trimmed !== renameStartRef.current.trim() && trimmed !== sessionName) useAppStore.getState().renameSession(sessionId, trimmed)
    setEditing(false)
  }

  const confirmSessionDelete = async () => {
    if (deleting) return
    setDeleting(true)
    setDeleteError('')
    try {
      // deleteSessions reports a refusal as a notification too, so it also reaches a user who closed the dialog.
      if (!await deleteSessions(familySessionIds)) setDeleteError(chatDeleteFailure(1))
      else if (confirmDeleteRef.current) {
        setConfirmDelete(false)
        rowRef.current?.focus()
      }
    } catch {
      setDeleteError(chatDeleteFailure(1))
    } finally {
      setDeleting(false)
    }
  }

  // The chat's one interactive element: it opens the chat and owns the row's keyboard shortcuts. Its action
  // buttons are siblings inside the visual row, never descendants, and it drops its role while renaming.
  const openProps = {
    ref: rowRef,
    role: editing ? undefined : 'button',
    tabIndex: editing ? undefined : 0,
    'aria-current': isSelectedChat ? 'page' as const : undefined,
    'aria-label': editing ? undefined : rowLabel,
    'data-testid': `session-row-${sessionId}`,
    'data-session-id': sessionId,
    'data-selected': Boolean(selected),
    'aria-keyshortcuts': sortable ? 'ArrowUp ArrowDown' : undefined,
    onKeyDown: (event: ReactKeyboardEvent<HTMLDivElement>) => {
      if (event.target !== event.currentTarget || editing) return
      if (sortable && (event.key === 'ArrowUp' || event.key === 'ArrowDown') && !event.shiftKey && !event.altKey && !event.metaKey && !event.ctrlKey) {
        event.preventDefault()
        chatSort!.move(sortList!, sessionId, event.key === 'ArrowUp' ? -1 : 1)
      } else if (event.key === 'Enter' || event.key === ' ') {
        event.preventDefault()
        selectChat()
      } else if (event.key === 'Delete' || (event.key === 'Backspace' && (event.metaKey || event.ctrlKey))) {
        event.preventDefault()
        if (selectionIds().length > 0) { chatSelection?.deleteSelected(); return }
        setDeleteError('')
        setConfirmDelete(true)
      } else if (event.key === 'F2') {
        event.preventDefault()
        // Rename is single-chat only; it never silently renames one row of a multi-selection.
        if (selectionIds().length > 0) return
        beginRename()
      } else if (event.key === 'ContextMenu' || (event.shiftKey && event.key === 'F10')) {
        event.preventDefault()
        const rect = (frameRef.current ?? event.currentTarget).getBoundingClientRect()
        menuReturnFocusRef.current = event.currentTarget
        openMenu({ x: rect.left + 16, y: rect.bottom })
      }
    },
  }

  return (
    <div
      className="relative group"
      data-sort-id={sortList && chatSort ? sessionId : undefined}
      // A sortable row drags by pointer (sortableDrag.ts), which also opens it in a pane; other rows keep the native drag.
      draggable={!editing && !sortable}
      onPointerDown={sortable ? (event) => chatSort!.start(sortList!, sessionId, event) : undefined}
      onDragStart={(event) => {
        event.dataTransfer.effectAllowed = 'copy'
        event.dataTransfer.setData('text/x-uam-chat-id', sessionId)
        event.stopPropagation()
      }}
    >
      <div
        ref={frameRef}
        className={`uam-sb-row relative flex ${activityLayout ? 'gap-2 px-2.5 py-1.5' : 'min-h-[26px] gap-1.5 px-2.5 py-1'} items-center rounded-md mx-1 cursor-pointer${selected || childSelected || (isActive && !hasNavigationRoute) ? ' uam-sb-row--selected' : ''}${selected ? ' uam-selected-item' : ''}`}
        style={{
          // Running activity rows recede a touch so chats that need the user stand out.
          opacity: activityLayout && lifecycleStatus?.type === 'processing' && !isActive ? 0.95 : undefined,
          // Hover, active and bulk-selected backgrounds come from sidebar.css / .uam-selected-item so they share one box.
        }}
        onPointerEnter={schedulePrefetch}
        onPointerLeave={(event) => { if (!event.currentTarget.contains(document.activeElement)) cancelPrefetch() }}
        onFocus={(event) => { if (crossesRow(event)) schedulePrefetch() }}
        onBlur={(event) => { if (crossesRow(event) && !event.currentTarget.matches(':hover')) cancelPrefetch() }}
        // Pointer conveniences for the whole visual row; the keyboard reaches the same actions through the row's button.
        onClick={(event) => {
          if (editing || onSessionClick?.(sessionId, event)) return
          selectChat()
        }}
        onDoubleClick={() => {
          if (editing) return
          beginRename()
        }}
        onContextMenu={(e) => {
          // The rename field keeps its own text menu.
          if (editing) return
          e.preventDefault()
          menuReturnFocusRef.current = rowRef.current
          openMenu({ x: e.clientX, y: e.clientY })
        }}
      >
        {activityLayout && !editing ? (<>
          <div {...openProps} className="uam-sb-row__open uam-sb-activity flex min-w-0 flex-1 flex-col gap-0.5">
            <div className="flex min-w-0 items-center gap-2 [&>img]:h-4">
              <CustomIcon icon={sessionSummary.customIcon} fallback={null} />
              <span className="block min-w-0 flex-1 truncate text-[13px] leading-5" style={{ color: isActive || selected ? 'var(--text)' : 'var(--text-2)' }}>{sessionName}</span>
              {lifecycleStatus?.type === 'processing' ? (
                <span className="inline-flex shrink-0 items-center gap-1 text-[11px] font-medium tabular-nums" style={{ color: 'var(--info)' }}>
                  <CircleDashed size={12} className="uam-working-ring shrink-0" aria-hidden />
                  <span>Working</span>
                  {workingStartedAtMs !== null && <span aria-hidden><WorkingDuration startedAtMs={workingStartedAtMs} /></span>}
                </span>
              ) : activityStatus ? (
                // Done and Snooze (siblings below) overlay the status/time on hover so the row never reflows.
                <span className={`inline-flex shrink-0 items-center gap-1 text-[11px] font-medium transition-opacity duration-100${sessionSummary.automationHeld ? '' : ' group-hover:opacity-0 group-focus-within:opacity-0'}`} style={{ color: activityStatus.color }}>
                  <activityStatus.Icon size={12} className="shrink-0" aria-hidden />
                  <span>{activityStatus.label}</span>
                </span>
              ) : (
                <span className="shrink-0 text-[11px] tabular-nums transition-opacity duration-100 group-hover:opacity-0 group-focus-within:opacity-0" style={{ color: 'var(--text-3)' }} title={`Updated ${activityDate?.toLocaleString() ?? ''}`}>{formatActivityAge(activityDate)}</span>
              )}
            </div>
            <div className="flex min-w-0 items-center gap-1.5 text-[11px] leading-4" style={{ color: 'var(--text-3)' }}>
              <span className="flex min-w-0 flex-1 items-center gap-1" title={activityWorktree || undefined}>
                <CustomIcon icon={activityFolderIcon} fallback={<FolderIcon size={12} aria-hidden />} />
                <span className="truncate">{activityWorktree ? sourceWorkspaceName : activityFolderName || 'Unsorted'}</span>
                {activityWorktree && <><GitBranch size={11} className="shrink-0" aria-hidden /><span className="truncate">{worktreeName}</span></>}
                {!activityWorktree && activityBranch && <><GitBranch size={11} className="shrink-0" aria-hidden /><span className="truncate" title={activityBranch}>{activityBranch}</span></>}
              </span>
              <span role="img" aria-label={activityHostLabel || (SSH_ENABLED && activityHostRemote ? 'Remote host' : 'This computer')} title={activityHostLabel} className="inline-flex shrink-0">
                {activityHostRemote ? <Server size={12} aria-hidden /> : <Monitor size={12} aria-hidden />}
              </span>
              {sessionSummary.providerId && (
                <span role="img" aria-label={`Provider: ${providerShortName(undefined, sessionSummary.providerId)}`} title={providerShortName(undefined, sessionSummary.providerId)} className="inline-flex shrink-0">
                  <ProviderLogo providerId={sessionSummary.providerId} size={12} />
                </span>
              )}
            </div>
          </div>
          {lifecycleStatus?.type !== 'processing' && !sessionSummary.automationHeld && (
            // Lines up with the title line's status cell, which it covers while the row is hovered or focused.
            <span data-testid={`session-actions-${sessionId}`} className="absolute right-2.5 top-1.5 inline-flex h-5 shrink-0 items-center gap-0.5 opacity-0 pointer-events-none transition-opacity duration-100 group-hover:opacity-100 group-hover:pointer-events-auto group-focus-within:opacity-100 group-focus-within:pointer-events-auto">
              {/* ui: raw button kept — inline-styled text action with its own colours; Button would restyle it. uam-sb-target gives it a 24px hit area. */}
              <button
                type="button"
                aria-label={multiSelected ? 'Mark selected chats done' : `Mark ${sessionName} done`}
                className="uam-sb-target inline-flex shrink-0 items-center gap-1 rounded px-1 hover:bg-[var(--sidebar-item-hover)]"
                style={{ color: 'var(--text-2)', background: 'transparent', border: 'none', cursor: 'pointer', fontSize: 'var(--fs-xs)', lineHeight: 1.4 }}
                onClick={(e) => {
                  e.stopPropagation()
                  const ids = selectionIds()
                  if (ids.length > 0) { void markChatsDone(ids); return }
                  if (sessionSummary.attentionRevision) void useAppStore.getState().acknowledgeChatAttention(sessionId, sessionSummary.attentionRevision)
                  void useAppStore.getState().setChatSettled(sessionId, true)
                }}
                onDoubleClick={(e) => e.stopPropagation()}
              >
                <Check size={12} aria-hidden />
                Done
              </button>
              <IconButton
                size="sm"
                label={multiSelected ? 'Snooze selected chats' : `Snooze ${sessionName}`}
                tooltip={multiSelected ? 'Snooze selected chats' : 'Snooze'}
                icon={<Clock size={12} aria-hidden />}
                aria-haspopup="menu"
                aria-expanded={snoozePos !== null}
                onClick={(e) => {
                  e.stopPropagation()
                  if (snoozePos) { setSnoozePos(null); return }
                  const r = e.currentTarget.getBoundingClientRect()
                  setSnoozeTargets(selectionTargets(selectionIds()))
                  setSnoozePos({ x: r.right, y: r.bottom + 4 })
                }}
                onDoubleClick={(e) => e.stopPropagation()}
              />
            </span>
          )}
        </>) : (<>
        {selected && (
          <span role="img" aria-label="Selected for bulk actions" className="inline-flex shrink-0" style={{ color: 'var(--accent)' }}>
            <Check size={12} aria-hidden />
          </span>
        )}
        {gridLeaves.length > 1 && paneIndexes.length > 0 && (
          <span role="img" aria-label={paneLabel} className="inline-flex shrink-0 items-center gap-0.5">
            {paneIndexes.map((paneIndex) => (
              <span
                key={paneIndex}
                data-testid="pane-indicator"
                className="h-1.5 w-1.5 rounded-full"
                style={{ background: chatPaneColors[paneIndex] }}
              />
            ))}
          </span>
        )}
        {!editing && isSubagentRow && (
          <span role="img" aria-label="Subagent" className="inline-flex shrink-0"><Bot size={16} aria-hidden /></span>
        )}
        {!editing && !isSubagentRow && (chatIcon || (showProviderIcon && sessionSummary.providerId)) && (
          // The chat's own icon replaces the provider glyph; the glyph stays the fallback.
          <span role="img" aria-label={chatIcon ? 'Chat icon' : `Provider: ${providerShortName(undefined, sessionSummary.providerId)}`} title={chatIcon ? undefined : providerShortName(undefined, sessionSummary.providerId)} className="inline-flex shrink-0">
            <CustomIcon icon={sessionSummary.customIcon} fallback={<ProviderLogo providerId={sessionSummary.providerId} size={16} />} />
          </span>
        )}
        {!editing && isPinned && (
          // Keeps the 12px pin's place in the row; the 24px hit area overlaps only the gaps either side. It is a
          // pointer shortcut out of the Tab order, since the row's pin chip and menu cover it by keyboard.
          <IconButton
            tabIndex={-1}
            size="sm"
            label={multiSelected ? 'Unpin selected chats' : `Unpin ${sessionName}`}
            tooltip={multiSelected ? 'Unpin selected chats' : 'Unpin chat'}
            icon={<Pin size={12} fill="currentColor" aria-hidden />}
            draggable={false}
            className="uam-sb-iconbtn uam-sb-iconbtn--inline"
            style={{ ...sidebarIconPaint(12), color: 'var(--accent)' }}
            onPointerDown={(event) => event.stopPropagation()}
            onMouseDown={(event) => event.stopPropagation()}
            onDragStart={(event) => { event.preventDefault(); event.stopPropagation() }}
            onDoubleClick={(event) => event.stopPropagation()}
            onClick={(event) => { event.stopPropagation(); setPinnedFromRow(false) }}
          />
        )}

        <div {...openProps} className="uam-sb-row__open flex min-w-0 flex-1 items-center gap-1.5 self-stretch">
        {/* Name or edit input */}
        {editing ? (
          <input
            ref={inputRef}
            aria-label={`Rename ${sessionName}`}
            value={editValue}
            onChange={(e) => setEditValue(e.target.value)}
            onBlur={commitRename}
            onKeyDown={(e) => {
              if (e.key === 'Enter') commitRename()
              if (e.key === 'Escape') {
                setEditValue(sessionName)
                setEditing(false)
              }
            }}
            className="flex-1 bg-transparent text-xs outline-none min-w-0"
            style={{
              color: 'var(--text)',
              borderBottom: '1px solid var(--accent)',
              fontFamily: 'inherit',
            }}
            onClick={(e) => e.stopPropagation()}
          />
        ) : (
          <div className="min-w-0 flex-1">
            <span className="block truncate text-[13px]" style={{ color: isActive || selected ? 'var(--text)' : 'var(--text-2)' }}>{sessionName}</span>
            {!activityLayout && showWorktreePath && sessionSummary.worktreeDirectory && (
              <span className="flex min-w-0 items-center gap-1 text-[10px]" title={sessionSummary.worktreeDirectory} style={{ color: 'var(--text-3)' }}>
                <span className="truncate">{sourceWorkspaceName}</span>
                <GitBranch size={11} className="shrink-0" aria-hidden />
                <span className="truncate">{worktreeName}</span>
              </span>
            )}
          </div>
        )}

        {!editing && (
          <>
            {!activityLayout && isSnoozed && (
              <span className={`inline-flex shrink-0 items-center gap-1 text-[10px] tabular-nums ${restingFade}`} style={{ color: 'var(--text-3)' }} title={`Wakes ${new Date(snoozedUntilMs).toLocaleString()}`}>
                <Clock size={11} aria-hidden />
                until {formatWakeTime(snoozedUntilMs)}
              </span>
            )}
            {!activityLayout && <div className={`ml-auto flex items-center gap-1 ${restingFade}`}>
              {lastOpenedLabel && (
                <span
                  className={`max-w-[58px] ${HOVER_FADE} truncate text-[10px] tabular-nums`}
                  title={lastOpenedTitle}
                  style={{
                    color: isActive ? 'var(--text-2)' : 'var(--text-3)',
                    lineHeight: 1,
                  }}
                >
                  {lastOpenedLabel}
                </span>
              )}
              {lifecycleStatus?.type === 'processing' && (
                <span role="img" className="session-status session-status--processing" aria-label="Agent running" title="Agent running">
                  <span />
                </span>
              )}
              {lifecycleStatus?.type === 'attention' && (
                <span className={`session-status session-status--attention session-status--${lifecycleStatus.kind}`} aria-label={ATTENTION_LABELS[lifecycleStatus.kind]} title={ATTENTION_LABELS[lifecycleStatus.kind]}>
                  {sidebarStatusIcon(lifecycleStatus.kind)}
                </span>
              )}
              {lifecycleStatus?.type === 'done' && (
                <span role="img" className="session-status session-status--idle" aria-label="Done" title="Done">
                  <CircleCheck size={12} aria-hidden style={{ color: 'var(--success)' }} />
                </span>
              )}
            </div>}
          </>
        )}
        </div>

        {!editing && !activityLayout && <div
          data-testid={`session-actions-${sessionId}`}
          // The 24px hit areas reach 2px past the chips' painted tiles, so the group sits 2px further right and the
          // more-actions tile keeps its place; the tiles themselves are now 4px apart (2px before).
          className={`absolute ${lifecycleStatus ? 'right-[28px]' : 'right-2'} flex items-center transition-opacity duration-100 ${
            menuPos
              ? 'opacity-100 pointer-events-auto'
              : 'opacity-0 pointer-events-none group-hover:opacity-100 group-hover:pointer-events-auto group-focus-within:opacity-100 group-focus-within:pointer-events-auto'
          }`}
        >
          {isSnoozed && (
            <IconButton
              size="sm"
              label={multiSelected ? 'Wake selected chats' : `Unsnooze ${sessionName}`}
              tooltip={multiSelected ? 'Wake selected chats now' : `Wake now · snoozed until ${formatWakeTime(snoozedUntilMs)}`}
              icon={<AlarmClockOff size={13} aria-hidden />}
              onClick={(e) => {
                e.stopPropagation()
                const ids = selectionIds()
                if (ids.length > 0) { void wakeChats(ids); return }
                void useAppStore.getState().setChatSnoozedUntil(sessionId, 0).then((result) => {
                  if (!result.ok) reportAppFailure(`Could not wake "${sessionName}".`, result.error || 'Wake request failed.')
                })
              }}
              onDoubleClick={(e) => e.stopPropagation()}
            />
          )}
          <IconButton
            size="sm"
            label={`${isPinned ? 'Unpin' : 'Pin'} ${multiSelected ? 'selected chats' : sessionName}`}
            tooltip={`${isPinned ? 'Unpin' : 'Pin'} ${multiSelected ? 'selected chats' : 'chat'}`}
            icon={<Pin size={13} fill={isPinned ? 'currentColor' : 'none'} aria-hidden />}
            className="uam-sb-iconbtn uam-sb-iconbtn--chip"
            style={isPinned ? { color: 'var(--accent)' } : undefined}
            onClick={(e) => {
              e.stopPropagation()
              setPinnedFromRow(!isPinned)
            }}
            onDoubleClick={(e) => e.stopPropagation()}
          />
          <IconButton
            size="sm"
            label={multiSelected ? 'More actions for selected chats' : `More actions for ${sessionName}`}
            tooltip="More actions"
            icon={<MoreHorizontal size={14} aria-hidden />}
            aria-haspopup="menu"
            aria-expanded={showMenu}
            className="uam-sb-iconbtn uam-sb-iconbtn--chip"
            onClick={(e) => {
              e.stopPropagation()
              if (menuPos) { setMenuPos(null); return }
              const r = e.currentTarget.getBoundingClientRect()
              menuReturnFocusRef.current = e.currentTarget
              openMenu({ x: r.right - 2, y: r.bottom + 2 })
            }}
            onDoubleClick={(e) => e.stopPropagation()}
          />
        </div>}
        </>)}
      </div>

      {snoozePos && (
        <ViewportMenu
          ref={snoozeRef}
          point={snoozePos}
          role="menu"
          aria-label={snoozeTargets.length > 1 ? `Snooze ${snoozeTargets.length} chats` : `Snooze ${sessionName}`}
          className="fixed z-50 rounded-md py-1 animate-fade-in"
          style={{ minWidth: 170, background: 'var(--surface-up)', border: '1px solid var(--border-bright)', boxShadow: 'var(--elev-2)' }}
        >
          <SnoozeMenu chatId={sessionId} familyIds={familySessionIds} untilMs={snoozedUntilMs} targets={snoozeTargets} />
        </ViewportMenu>
      )}

      {/* Context menu — anchored at the cursor / trigger position */}
      {menuPos && (
        <ViewportMenu
          ref={menuRef}
          point={menuPos}
          role="menu"
          aria-label={menuSelectionIds.length > 0 ? `Actions for ${menuSelectionIds.length} selected chats` : `Actions for ${sessionName}`}
          className="fixed z-50 rounded-md py-1 animate-fade-in"
          style={{
            minWidth: 170,
            background: 'var(--surface-up)',
            border: '1px solid var(--border-bright)',
            boxShadow: 'var(--elev-2)',
          }}
        >
          {menuSelectionIds.length > 0 ? (
            <ChatSelectionMenuItems
              ids={menuSelectionIds}
              onClose={() => setMenuPos(null)}
              onIcon={(targets) => iconPicker.open('chat', targets, `${targets.length} chats`)}
              onDelete={() => chatSelection?.deleteSelected()}
            />
          ) : <>
          {workspaceFolderId && <MenuItem className="uam-sb-menu-item" icon={<MessageSquarePlus size={13} aria-hidden />} label="New chat in this workspace"
            onSelect={() => { setMenuPos(null); void startNewChatInFolder(workspaceFolderId) }} />}
          <MenuItem className="uam-sb-menu-item" nativeDisabled disabled={!canReuseWorktree} icon={<MessageSquarePlus size={13} aria-hidden />} label="New chat in this worktree"
            onSelect={() => {
              const current = useAppStore.getState()
              const source = current.sessions.find((candidate) => candidate.id === sessionId)
              if (!source || source.importedReadOnly || source.workspaceIsolationKind !== 'gitWorktree' || !source.workspaceWorktreeDirectory || !source.folderId || (source.executionHostId || 'local') !== 'local') return
              setMenuPos(null)
              current.setNewChatModalOpen(true, source.folderId, { sourceChatId: source.id, expectedWorkspaceDirectory: source.workspaceWorktreeDirectory, expectedExecutionHostId: source.executionHostId || 'local' })
            }} />
          <MenuDivider />
          <MenuItem className="uam-sb-menu-item" icon={<Pencil size={13} aria-hidden />} label="Rename" shortcut="F2"
            onSelect={() => { setMenuPos(null); beginRename() }} />
          <MenuItem className="uam-sb-menu-item" nativeDisabled disabled={generatingTitle} icon={<RefreshCw size={13} aria-hidden />}
            label={generatingTitle ? 'Generating title…' : 'Regenerate title'} onSelect={() => { void regenerateTitle() }} />
          {generatingTitle && <MenuItem className="uam-sb-menu-item" nativeDisabled disabled={cancellingTitle}
            label={cancellingTitle ? 'Cancelling…' : 'Cancel title generation'} onSelect={() => { void cancelTitle() }} />}
          <MenuItem className="uam-sb-menu-item" icon={<Pin size={13} fill={isPinned ? 'currentColor' : 'none'} aria-hidden />} label={isPinned ? 'Unpin chat' : 'Pin chat'}
            onSelect={() => { setMenuPos(null); void useAppStore.getState().setSessionPinned(sessionId, !isPinned) }} />
          <MenuItem className="uam-sb-menu-item" icon={<SmilePlus size={13} aria-hidden />} label="Icon…"
            onSelect={() => { setMenuPos(null); iconPicker.open('chat', sessionId, sessionName) }} />
          {canBrowseGeminiChildren && <MenuItem className="uam-sb-menu-item" icon={<Bot size={13} aria-hidden />} label="Subagent conversations…"
            onSelect={() => { setMenuPos(null); setChildBrowserOpen(true) }} />}
          <MenuDivider />
          <RowSubmenu label="Copy" ariaLabel="Copy" icon={<Copy size={13} aria-hidden />}>
            <CopyDetailItems items={copyItems} />
          </RowSubmenu>
          {!sessionSummary.automationHeld && <RowSubmenu label="Snooze" ariaLabel={`Snooze ${sessionName}`} icon={<Clock size={13} aria-hidden />}>
            <SnoozeMenu chatId={sessionId} familyIds={familySessionIds} untilMs={sessionSummary.snoozedUntilMs} onSnoozed={() => setMenuPos(null)} />
          </RowSubmenu>}
          <CollectionMenuItems showDivider={false} type="chat" target={sessionId} label={sessionName} onAdded={() => setMenuPos(null)} />
          <MenuDivider />
          <MenuItem className="uam-sb-menu-item uam-sb-menu-item--danger" icon={<Trash2 size={13} aria-hidden />} label="Delete…" shortcut="Del"
            onSelect={() => { setMenuPos(null); setDeleteError(''); setConfirmDelete(true) }} />
          </>}
        </ViewportMenu>
      )}
      {iconPicker.dialog}
      {GEMINI_ENABLED && <Presence open={childBrowserOpen}><GeminiChildBrowser chatId={sessionId} returnFocusTo={() => rowRef.current} onClose={() => setChildBrowserOpen(false)} /></Presence>}
      <DeleteConfirmDialog
        open={confirmDelete}
        kind="chat"
        count={1}
        name={sessionName}
        contents={relatedBranchContents(1, familySessionIds.length)}
        busy={deleting}
        error={deleteError}
        returnFocusTo={() => rowRef.current}
        onCancel={() => { setConfirmDelete(false); setDeleteError('') }}
        onConfirm={() => { void confirmSessionDelete() }}
      />
    </div>
  )
})

// One bulk title run at a time; each title is a provider request.
let bulkTitleRunning = false

/** Menu for a multi-selection: each action applies to every selected chat row; single-chat actions stay visible but unavailable. */
function ChatSelectionMenuItems({ ids, onClose, onIcon, onDelete }: { ids: string[]; onClose: () => void; onIcon: (targets: BulkTarget[]) => void; onDelete: () => void }) {
  const rows = useAppStore(useShallow((state) => ids.flatMap((id) => {
    const chat = state.sessions.find((candidate) => candidate.id === id)
    return chat ? [chat] : []
  })))
  const nativeIds = useAppStore(useShallow((state) => rows.map((chat) => state.acpBindingBySessionId[chat.id]?.sessionId ?? '')))
  const targets: BulkTarget[] = rows.map((chat) => ({ id: chat.id, label: chat.name }))
  const pin = !rows.every((chat) => chat.isPinned)
  const lines = (values: string[]) => values.filter(Boolean).join('\n')
  const copyItems: CopyDetail[] = [
    { label: 'Chat names', value: lines(rows.map((chat) => chat.name)) },
    { label: 'Chat IDs', value: lines(rows.map((chat) => chat.id)) },
    { label: 'Workspace paths', value: lines(rows.map((chat) => chat.workspaceWorktreeDirectory || chat.workspaceDirectory || '')) },
    { label: 'Branches', value: lines(rows.map((chat) => chat.workspaceBranchName?.trim() ?? '')) },
    { label: 'Native session IDs', value: lines(nativeIds) },
  ].filter((item) => item.value)
  const regenerateTitles = () => {
    if (bulkTitleRunning) return
    bulkTitleRunning = true
    onClose()
    // The native state push owns each rename, including concurrent-change checks.
    void runForEach(targets, async ({ id }) => {
      if (!isCefContext()) return 'Title generation is available in the desktop app.'
      const response = await sendToCEF({ action: 'regenerateChatTitle', payload: { chatId: id } }, false)
      return response.ok ? null : response.error || 'Could not generate a title. Try again.'
    }, 'Could not regenerate titles').finally(() => { bulkTitleRunning = false })
  }
  const togglePins = () => {
    onClose()
    void setChatsPinned(ids, pin)
  }
  return <>
    <SingleOnlyMenuItem noun="chat" icon={<MessageSquarePlus size={13} aria-hidden />} label="New chat in this workspace" />
    <SingleOnlyMenuItem noun="chat" icon={<MessageSquarePlus size={13} aria-hidden />} label="New chat in this worktree" />
    <MenuDivider />
    <SingleOnlyMenuItem noun="chat" icon={<Pencil size={13} aria-hidden />} label="Rename" />
    <MenuItem className="uam-sb-menu-item" nativeDisabled disabled={bulkTitleRunning} icon={<RefreshCw size={13} aria-hidden />}
      label={bulkTitleRunning ? 'Generating titles…' : `Regenerate ${targets.length} titles`} onClick={regenerateTitles} />
    <MenuItem className="uam-sb-menu-item" icon={<Pin size={13} fill={pin ? 'none' : 'currentColor'} aria-hidden />} label={`${pin ? 'Pin' : 'Unpin'} ${targets.length} chats`} onSelect={togglePins} />
    <MenuItem className="uam-sb-menu-item" icon={<SmilePlus size={13} aria-hidden />} label={`Icon for ${targets.length} chats…`} onSelect={() => { onClose(); onIcon(targets) }} />
    <MenuDivider />
    <RowSubmenu label="Copy" ariaLabel="Copy" icon={<Copy size={13} aria-hidden />}>
      <CopyDetailItems items={copyItems} />
    </RowSubmenu>
    <RowSubmenu label="Snooze" ariaLabel={`Snooze ${targets.length} chats`} icon={<Clock size={13} aria-hidden />}>
      <SnoozeMenu chatId={ids[0]} familyIds={[]} targets={targets} onSnoozed={onClose} />
    </RowSubmenu>
    <CollectionMenuItems showDivider={false} type="chat" target={ids[0]} label={targets[0]?.label ?? ''} targets={targets} onAdded={onClose} />
    <MenuDivider />
    <MenuItem className="uam-sb-menu-item uam-sb-menu-item--danger" icon={<Trash2 size={13} aria-hidden />} label={`Delete ${targets.length} chats…`} shortcut="Del" onSelect={() => { onClose(); onDelete() }} />
  </>
}
