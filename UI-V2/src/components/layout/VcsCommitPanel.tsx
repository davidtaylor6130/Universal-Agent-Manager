import { useCallback, useEffect, useId, useMemo, useRef, useState, type ReactNode } from 'react'
import { ArrowDownToLine, CheckCircle2, ChevronRight, Circle, ExternalLink, FileCheck2, FolderGit2, FolderOpen, GitBranch, GitCommitHorizontal, GitMerge, Globe, History, LoaderCircle, MessageSquareDiff, PanelRightClose, RotateCw, Sparkles, TriangleAlert, Undo2, Download } from 'lucide-react'
import { useAppStore, type VcsChangedFile, type VcsCommitStatus, type VcsType } from '../../store/useAppStore'
import type { VcsOpenInAction, VcsResolveChoice, VcsUpdateResult } from '../../store/cpp/types'
import { createRequestId, sendToCEF } from '../../ipc/cefBridge'
import { Button, ConfirmDialog, IconButton, MenuItem, MenuSelect, Presence, RowButton, SectionHeader, Tab, Tabs, Tooltip, ViewportMenu, usePresence } from '../ui'
import { RepositoryDiffDialog } from '../shared/RepositoryDiffDialog'
import { RecordedChatEdits } from './RecordedChatEdits'
import { VcsHistory } from './VcsHistory'
import { CODEX_ENABLED } from '../../config/buildFeatures'
import '../shared/review.css'

/** Stacked add/remove bar; width is relative to the largest change in the list. */
function ChangeBar({ additions, deletions, max }: { additions: number; deletions: number; max: number }) {
  return <span className="uam-rv-bar" aria-hidden>
    <span className="uam-rv-bar__fill" style={{ width: `${((additions + deletions) / max) * 100}%` }}>
      <span className="uam-rv-bar__add" style={{ flexGrow: additions }} />
      <span className="uam-rv-bar__del" style={{ flexGrow: deletions }} />
    </span>
  </span>
}

function emptyStatus(workspaceDirectory = ''): VcsCommitStatus {
  return {
    available: false,
    vcsTypes: [],
    activeVcsType: 'git',
    workspaceDirectory,
    branchOrRevision: '',
    changedFiles: [],
    lineStatsReady: true,
    warning: 'No Git or SVN repository detected for this workspace.',
    error: '',
  }
}

function statusColor(status: string) {
  const code = status.trim().charAt(0)
  return code === 'A' || code === '?' ? 'var(--success)' : code === 'D' ? 'var(--error)' : code === 'R' ? 'var(--info)' : 'var(--warning)'
}

/** SVN marks a conflict in the item (first), property (second) or tree (seventh) status column; Git codes never mean one. */
export function svnConflict(vcsType: VcsType, status: string): { content: boolean; tree: boolean } | null {
  if (vcsType !== 'svn') return null
  const content = status.charAt(0) === 'C' || status.charAt(1) === 'C'
  const tree = status.charAt(6) === 'C'
  return content || tree ? { content, tree } : null
}

/** Git's porcelain codes for a path the merge left unmerged. */
const GIT_UNMERGED = new Set(['DD', 'AU', 'UD', 'UA', 'DU', 'AA', 'UU'])

/** The branch merge dialog: choosing a branch to merge into the current one, or confirming an abort of the merge in progress. */
type MergeDialog = { chatId: string; mode: 'merge' | 'abort'; branches: string[]; loading: boolean; branch: string; busy: boolean; error: string }

/** A row that must be resolved before it can be committed: an SVN conflict, or a path a Git merge left unmerged. */
function rowConflict(vcsType: VcsType, status: string): { content: boolean; tree: boolean } | null {
  return vcsType === 'git' ? (GIT_UNMERGED.has(status.trim()) ? { content: true, tree: false } : null) : svnConflict(vcsType, status)
}

const GIT_CONFLICT_TOOLTIP = 'Git could not merge this file. Resolve the conflict and stage it (git add), then commit the merge, or abort the merge.'

const CONFLICT_TOOLTIP = 'SVN could not merge the update into your changes here. Resolve the conflict before committing; the copies SVN left beside it (.mine, .rN, .prej) are hidden and cannot be committed.'

type ConflictKind = 'text' | 'property' | 'tree'

/** A text conflict (first column) takes whole-file wording; a property-only one (second) and a tree conflict (seventh) their own. */
function conflictKind(conflict: { content: boolean; tree: boolean }, status: string): ConflictKind {
  return status.charAt(0) === 'C' ? 'text' : conflict.content ? 'property' : 'tree'
}

/** What each `svn resolve --accept` choice does, worded per conflict kind for its menu line and confirmation. A tree conflict accepts only `working`. */
const RESOLVE_CHOICES: { accept: VcsResolveChoice; label: string; tone: 'primary' | 'danger'; icon: ReactNode; detail: Record<ConflictKind, string>; confirm: Record<ConflictKind, string> }[] = [
  {
    accept: 'working', label: 'Mark resolved', tone: 'primary', icon: <FileCheck2 size={14} aria-hidden />,
    detail: { text: 'Keep the file as it is now', property: 'Keep the properties as they are now', tree: 'Keep the working copy as it is now' },
    confirm: {
      text: 'Keeps the file exactly as it is now and marks the conflict resolved. Remove any conflict markers (<<<<<<<) first, or they will be committed.',
      property: 'Keeps the properties exactly as they are now and marks the conflict resolved. Check the rejected changes in the .prej file first.',
      tree: 'Keeps the working copy exactly as it is now and marks the tree conflict resolved. Check that the files are where you want them first.',
    },
  },
  {
    accept: 'theirs-full', label: 'Use the repository version', tone: 'danger', icon: <Download size={14} aria-hidden />,
    detail: { text: 'Discards your local changes to this file', property: 'Discards your local property changes', tree: '' },
    confirm: {
      text: 'Replaces the whole file with the version from the repository. Your local changes to this file are lost.',
      property: 'Takes the properties from the repository. Your local property changes are lost.',
      tree: '',
    },
  },
  {
    accept: 'mine-full', label: 'Keep my version', tone: 'danger', icon: <Undo2 size={14} aria-hidden />,
    detail: { text: 'Discards the incoming changes to this file', property: 'Discards the incoming property changes', tree: '' },
    confirm: {
      text: 'Keeps your local version of the whole file and discards the incoming changes to it. Committing this file afterwards undoes them in the repository.',
      property: 'Keeps your local properties and discards the incoming property changes. Committing afterwards undoes them in the repository.',
      tree: '',
    },
  },
]

/** Resolve menu for one conflicted row; the panel owns the confirmation so it outlives the menu. */
function ConflictActions({ file, kind, disabledReason, onChoose }: { file: VcsChangedFile; kind: ConflictKind; disabledReason: string; onChoose: (accept: VcsResolveChoice) => void }) {
  const [open, setOpen] = useState(false)
  const triggerRef = useRef<HTMLButtonElement>(null)
  const presence = usePresence(open)
  const name = file.path.split(/[\\/]/).pop() || file.path
  const menuId = useId()
  const choices = kind === 'tree' ? RESOLVE_CHOICES.filter((choice) => choice.accept === 'working') : RESOLVE_CHOICES
  return <>
    <IconButton
      ref={triggerRef}
      icon={<GitMerge size={14} aria-hidden />}
      label={`Resolve conflict in ${name}`}
      size="sm"
      disabled={Boolean(disabledReason)}
      disabledReason={disabledReason || undefined}
      aria-haspopup="menu"
      aria-expanded={open}
      aria-controls={open ? menuId : undefined}
      onClick={() => setOpen((value) => !value)}
    />
    {presence.mounted && (
      <ViewportMenu
        anchorRef={triggerRef}
        align="end"
        id={menuId}
        role="menu"
        aria-label={`Resolve conflict in ${name}`}
        data-state={presence.closing ? 'closed' : 'open'}
        onRequestClose={() => setOpen(false)}
        // The same raised surface as the other menus, so its items never draw over the rows below.
        className="rounded-md p-1"
        style={{ minWidth: 240, background: 'var(--surface)', border: '1px solid var(--border-bright)', boxShadow: 'var(--elev-3)' }}
      >
        {choices.map((choice) => (
          <MenuItem
            key={choice.accept}
            icon={choice.icon}
            label={choice.label}
            detail={choice.detail[kind]}
            detailLayout="stacked"
            danger={choice.tone === 'danger'}
            // Focus goes back to the trigger first, so the confirmation returns there rather than to the closed menu.
            onSelect={() => { setOpen(false); triggerRef.current?.focus(); onChoose(choice.accept) }}
          />
        ))}
      </ViewportMenu>
    )}
  </>
}

/** Splits a web address for display without its scheme: `head` (host and leading path) gives way first with an ellipsis at
 * the measured width, so `tail` (the last path segment, or the last two when short, such as `branches/feature`) stays visible. */
export function splitUrlForDisplay(url: string): { head: string; tail: string } {
  let host = url
  let segments: string[] = []
  try {
    const parsed = new URL(url)
    host = parsed.host
    segments = parsed.pathname.split('/').filter(Boolean)
  } catch {
    return { head: url, tail: '' }
  }
  if (segments.length === 0) return { head: host, tail: '' }
  const take = segments.length >= 2 && segments.slice(-2).join('/').length <= 32 ? 2 : 1
  const kept = segments.slice(0, -take)
  return { head: `${[host, ...kept].join('/')}/`, tail: segments.slice(-take).join('/') }
}

/** The browser action's address: on one line the head shrinks to an ellipsis and the tail keeps its width; when the tail cannot
 * fit beside a short head it moves to a second line, and it wraps within itself only when it alone is wider than the menu. */
function OpenInAddress({ url }: { url: string }) {
  const { head, tail } = splitUrlForDisplay(url)
  return <span className="flex min-w-0 flex-wrap font-mono" title={url}>
    <span className="truncate" style={{ flex: '1 1 8ch', maxWidth: 'max-content' }}>{head}</span>
    {tail && <span style={{ flex: '0 0 auto', maxWidth: '100%', whiteSpace: 'normal', overflowWrap: 'anywhere' }}>{tail}</span>}
  </span>
}

/** "Open in" menu: the system's actions are read when it opens. The web page goes through the page's external-link route
 * (http and https only) and the folder through the existing open-workspace route, which refuses SSH workspaces itself. */
function OpenInActions({ chatId, vcsType, onError }: { chatId: string; vcsType: VcsType; onError: (message: string) => void }) {
  const getVcsOpenIn = useAppStore((s) => s.getVcsOpenIn)
  const openSessionWorkspace = useAppStore((s) => s.openSessionWorkspace)
  const [open, setOpen] = useState(false)
  const [actions, setActions] = useState<VcsOpenInAction[] | null>(null)
  // The menu opens leftwards from the button, so it may use only the panel's width to the button's left.
  const [maxWidth, setMaxWidth] = useState(420)
  const latestRequestRef = useRef(0)
  const triggerRef = useRef<HTMLButtonElement>(null)
  const presence = usePresence(open)
  const menuId = useId()
  const toggle = () => {
    if (open) { setOpen(false); return }
    const request = ++latestRequestRef.current
    const button = triggerRef.current?.getBoundingClientRect()
    const panel = triggerRef.current?.closest('aside')?.getBoundingClientRect()
    setMaxWidth(button && panel && panel.width > 0 ? Math.max(160, Math.min(420, button.right - panel.left - 8)) : 420)
    setActions(null)
    setOpen(true)
    getVcsOpenIn(chatId, vcsType).then(
      (read) => { if (latestRequestRef.current === request) setActions(read) },
      (error: unknown) => {
        if (latestRequestRef.current !== request) return
        setOpen(false)
        onError(error instanceof Error && error.message ? error.message : 'Failed to read where this repository can be opened.')
      })
  }
  const choose = (action: VcsOpenInAction) => {
    setOpen(false)
    triggerRef.current?.focus()
    if (action.id === 'browser') window.open(action.url, '_blank', 'noopener')
    else void openSessionWorkspace(chatId).then((ok) => { if (!ok) onError('Failed to open the workspace folder.') })
  }
  return <>
    <IconButton
      ref={triggerRef}
      icon={<ExternalLink size={16} aria-hidden />}
      label="Open in"
      tooltipSide="bottom"
      aria-haspopup="menu"
      aria-expanded={open}
      aria-controls={open ? menuId : undefined}
      onClick={toggle}
    />
    {presence.mounted && (
      <ViewportMenu
        anchorRef={triggerRef}
        align="end"
        id={menuId}
        role="menu"
        aria-label="Open in"
        aria-busy={actions === null || undefined}
        data-state={presence.closing ? 'closed' : 'open'}
        onRequestClose={() => setOpen(false)}
        className="rounded-md p-1"
        style={{ minWidth: Math.min(220, maxWidth), maxWidth, background: 'var(--surface)', border: '1px solid var(--border-bright)', boxShadow: 'var(--elev-3)' }}
      >
        {actions === null
          ? <MenuItem icon={<LoaderCircle size={14} aria-hidden className="animate-spin motion-reduce:animate-none" />} label="Reading the repository…" disabled />
          : actions.map((action) => (
            <MenuItem
              key={action.id}
              icon={action.id === 'browser' ? <Globe size={14} aria-hidden /> : <FolderOpen size={14} aria-hidden />}
              label={action.label}
              detail={action.id === 'browser' ? <OpenInAddress url={action.url} /> : action.disabledReason || undefined}
              detailLayout="stacked"
              disabled={Boolean(action.disabledReason)}
              disabledReason={action.disabledReason || undefined}
              onSelect={() => choose(action)}
            />
          ))}
      </ViewportMenu>
    )}
  </>
}

/** Updates still running, by chat: the panel is per selected chat, but an update outlives a switch to another chat. */
const updatesInFlight = new Map<string, { requestId: string; vcsType: VcsType; result: Promise<VcsUpdateResult> }>()

export function VcsCommitPanel() {
  const gitEnabled = useAppStore((s) => s.gitEnabled)
  const svnEnabled = useAppStore((s) => s.svnEnabled)
  const activeSessionId = useAppStore((s) => s.activeSessionId)
  const session = useAppStore((s) => s.sessions.find((candidate) => candidate.id === s.activeSessionId) ?? null)
  const getVcsCommitStatus = useAppStore((s) => s.getVcsCommitStatus)
  const commitVcsChanges = useAppStore((s) => s.commitVcsChanges)
  const generateVcsCommitMessage = useAppStore((s) => s.generateVcsCommitMessage)
  const setCommitPanelOpen = useAppStore((s) => s.setCommitPanelOpen)
  const getVcsFileDiff = useAppStore((s) => s.getVcsFileDiff)
  const updateVcsWorkspace = useAppStore((s) => s.updateVcsWorkspace)
  const resolveVcsConflict = useAppStore((s) => s.resolveVcsConflict)
  const mergeVcsBranch = useAppStore((s) => s.mergeVcsBranch)
  // The same runtime work native refuses a merge for: a structured turn in flight or waiting on the person, or a running CLI terminal.
  const chatWorking = useAppStore((s) => {
    if (!s.activeSessionId) return false
    const acp = s.acpBindingBySessionId[s.activeSessionId]
    const cli = s.cliBindingBySessionId[s.activeSessionId]
    return Boolean(acp && (acp.processing || (acp.backgroundTaskCount ?? 0) > 0 || ['starting', 'processing', 'waitingPermission', 'waitingUserInput'].includes(acp.lifecycleState ?? ''))) || Boolean(cli?.running)
  })
  const cancelVcsRequest = useAppStore((s) => s.cancelVcsRequest)
  const [diffSelection, setDiffSelection] = useState<{ file: VcsChangedFile; chatId: string; workspaceDirectory: string | undefined; workspaceWorktreeDirectory: string | undefined; executionHostId: string | undefined } | null>(null)
  const [reviewScope, setReviewScope] = useState<'workspace' | 'recorded' | 'history'>('workspace')
  const [status, setStatus] = useState<VcsCommitStatus>(() => emptyStatus(session?.workspaceDirectory ?? ''))
  const [selectedVcsType, setSelectedVcsType] = useState<VcsType>('git')
  const [selectedFiles, setSelectedFiles] = useState<string[]>([])
  const [title, setTitle] = useState('')
  const [description, setDescription] = useState('')
  const [loading, setLoading] = useState(false)
  const [committing, setCommitting] = useState(false)
  const [generating, setGenerating] = useState(false)
  const [notice, setNotice] = useState('')
  const [noticeTone, setNoticeTone] = useState<'success' | 'warning' | 'error'>('error')
  // Extra lines under the notice, one each, such as externals an update could not reach.
  const [noticeLines, setNoticeLines] = useState<string[]>([])
  const [resolving, setResolving] = useState<{ chatId: string; path: string; kind: ConflictKind; accept: VcsResolveChoice; busy: boolean; error: string } | null>(null)
  const latestResolveRequestRef = useRef(0)
  const [updating, setUpdating] = useState(false)
  const [merge, setMerge] = useState<MergeDialog | null>(null)
  const latestMergeRequestRef = useRef(0)
  const mergePickerId = useId()
  // Bumped after an update so History reloads against the new working-copy revision.
  const [historyEpoch, setHistoryEpoch] = useState(0)
  const latestUpdateRequestRef = useRef(0)
  const updateRequestIdRef = useRef('')
  const [commitOutput, setCommitOutput] = useState('')
  const latestStatusRequestRef = useRef('')
  const latestGenerateRequestRef = useRef(0)
  const latestCommitRequestRef = useRef(0)
  const draftRevisionRef = useRef(0)

  useEffect(() => {
    latestStatusRequestRef.current = ''
    latestGenerateRequestRef.current += 1
    latestCommitRequestRef.current += 1
    latestUpdateRequestRef.current += 1
    updateRequestIdRef.current = ''
    setUpdating(false)
    draftRevisionRef.current += 1
    setStatus(emptyStatus(session?.workspaceDirectory ?? ''))
    setDiffSelection(null)
    setSelectedFiles([])
    setTitle('')
    setDescription('')
    setNotice('')
    setNoticeLines([])
    latestResolveRequestRef.current += 1
    setResolving(null)
    latestMergeRequestRef.current += 1
    setMerge(null)
    setCommitOutput('')
    setLoading(false)
    setGenerating(false)
    setCommitting(false)
  }, [activeSessionId, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId])

  useEffect(() => {
    latestStatusRequestRef.current = ''
    latestGenerateRequestRef.current += 1
    setStatus(emptyStatus(session?.workspaceDirectory ?? ''))
    setDiffSelection(null)
    setLoading(false)
    setGenerating(false)
  }, [gitEnabled, svnEnabled])

  const refresh = useCallback(async (vcsType = selectedVcsType, includeLineStats = false) => {
    if (!activeSessionId) {
      setStatus(emptyStatus())
      return
    }
    const requestKey = `${activeSessionId}:${vcsType}:${Date.now()}`
    latestStatusRequestRef.current = requestKey
    setLoading(true)
    const next = await getVcsCommitStatus(activeSessionId, vcsType, { includeLineStats, requestId: requestKey })
    if (latestStatusRequestRef.current !== requestKey) return
    setLoading(false)
    const effective = next ?? emptyStatus(session?.workspaceDirectory ?? '')
    setStatus(effective)
    setSelectedVcsType(effective.activeVcsType)
    setSelectedFiles((current) => current.filter((file) => effective.changedFiles.some((changed) => changed.path === file && !rowConflict(effective.activeVcsType, changed.status))))
    if (!includeLineStats && effective.available && effective.changedFiles.length > 0 && !effective.lineStatsReady) {
      const detailed = await getVcsCommitStatus(activeSessionId, effective.activeVcsType, {
        includeLineStats: true,
        requestId: `${requestKey}:stats`,
      })
      if (latestStatusRequestRef.current !== requestKey) return
      if (detailed) {
        setStatus(detailed)
        setSelectedFiles((current) => current.filter((file) => detailed.changedFiles.some((changed) => changed.path === file)))
      }
    }
  }, [activeSessionId, getVcsCommitStatus, selectedVcsType, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId, gitEnabled, svnEnabled])

  useEffect(() => {
    void refresh()
  }, [refresh])

  const commitMessage = [title.trim(), description.trim()].filter(Boolean).join('\n\n')
  const systemEnabled = selectedVcsType === 'git' ? gitEnabled : svnEnabled
  const commitDisabled = !systemEnabled || committing || updating || !status.available || selectedFiles.length === 0 || title.trim().length === 0
  const generateDisabled = !systemEnabled || generating || !status.available || selectedFiles.length === 0
  const selectedFileSet = useMemo(() => new Set(selectedFiles), [selectedFiles])
  // A conflicted path cannot be committed until it is resolved, so it is never selected.
  const selectableFiles = useMemo(() => status.changedFiles.filter((file) => !rowConflict(status.activeVcsType, file.status)), [status.changedFiles, status.activeVcsType])
  const allSelected = selectableFiles.length > 0 && selectableFiles.every((file) => selectedFileSet.has(file.path))
  const lineStatsReady = status.lineStatsReady !== false
  const maxChange = Math.max(1, ...status.changedFiles.map((file) => file.additions + file.deletions))

  const toggleFile = (path: string) => {
    setSelectedFiles((current) =>
      current.includes(path) ? current.filter((candidate) => candidate !== path) : [...current, path]
    )
  }

  const toggleAllFiles = () => {
    setSelectedFiles(allSelected ? [] : selectableFiles.map((file) => file.path))
  }

  const generateMessage = async () => {
    if (!activeSessionId || generateDisabled) return
    const sourceSessionId = activeSessionId
    const request = ++latestGenerateRequestRef.current
    const draftRevision = draftRevisionRef.current
    setGenerating(true)
    setNotice('')
    setNoticeLines([])
    const suggestion = await generateVcsCommitMessage(sourceSessionId, selectedVcsType, selectedFiles)
    if (latestGenerateRequestRef.current !== request || useAppStore.getState().activeSessionId !== sourceSessionId) return
    setGenerating(false)
    if (!suggestion) {
      setNoticeTone('error')
      setNotice('Failed to generate a commit message.')
      return
    }
    if (draftRevisionRef.current === draftRevision) {
      draftRevisionRef.current += 1
      setTitle(suggestion.title)
      setDescription(suggestion.description)
    }
  }

  const commit = async () => {
    if (!activeSessionId || commitDisabled) return
    const sourceSessionId = activeSessionId
    const request = ++latestCommitRequestRef.current
    const draftRevision = draftRevisionRef.current
    setCommitting(true)
    setNotice('')
    setNoticeLines([])
    const result = await commitVcsChanges(sourceSessionId, selectedVcsType, commitMessage, selectedFiles)
    if (latestCommitRequestRef.current !== request || useAppStore.getState().activeSessionId !== sourceSessionId) return
    setCommitting(false)
    if (!result.ok) {
      setNoticeTone('error')
      setNotice(result.error || 'Failed to commit changes.')
      return
    }
    if (draftRevisionRef.current === draftRevision) {
      draftRevisionRef.current += 1
      setTitle('')
      setDescription('')
    }
    setSelectedFiles([])
    setNoticeTone('success')
    setNotice('Commit created.')
    setCommitOutput(result.message || '')
    setHistoryEpoch((epoch) => epoch + 1)
    await refresh(selectedVcsType, true)
  }

  const capabilities = status.available ? status.capabilities ?? [] : []
  // A local snapshot is a hidden Git copy: commits stay in it, while history and update read and update the SVN working copy it came from.
  const snapshot = status.localSnapshot
  const snapshotSvn = snapshot?.sourceKind === 'svn' ? snapshot : undefined
  const sourceVcsType: VcsType = snapshotSvn ? 'svn' : selectedVcsType
  const sourceCapabilities = snapshotSvn ? snapshotSvn.sourceCapabilities : capabilities
  const sourceEnabled = snapshotSvn ? svnEnabled : systemEnabled
  const historyAvailable = sourceEnabled && sourceCapabilities.includes('history')
  const updateAvailable = sourceEnabled && sourceCapabilities.includes('update')
  const snapshotSourceName = snapshot?.sourceDirectory.split(/[\\/]/).filter(Boolean).pop() || 'the source folder'
  // A scope the current workspace cannot show falls back to the workspace list instead of an empty panel.
  const scope = (reviewScope === 'history' && !historyAvailable) || (reviewScope === 'recorded' && !CODEX_ENABLED) ? 'workspace' : reviewScope
  const revisionPrefix = selectedVcsType === 'svn' ? 'r' : ''
  // svnversion reports `3:5` when the working copy's items sit at different revisions.
  const mixedRevision = status.activeVcsType === 'svn' && /^\d+:\d+$/.test(status.branchOrRevision)
  const shownRevision = status.activeVcsType === 'svn' && /^\d/.test(status.branchOrRevision) ? `r${status.branchOrRevision}` : status.branchOrRevision
  const resolveAvailable = systemEnabled && capabilities.includes('resolve')
  const openInAvailable = sourceEnabled && sourceCapabilities.includes('openIn')
  // A local snapshot's hidden copy has no branches of its source to merge; native refuses it too.
  const mergeAvailable = systemEnabled && !snapshot && capabilities.includes('merge')
  // A merge stays in progress after its conflicts are staged, until it is committed whole or aborted.
  const mergeInProgress = mergeAvailable && status.activeVcsType === 'git' && status.mergeInProgress === true
  const unmergedCount = status.changedFiles.filter((file) => rowConflict(status.activeVcsType, file.status)).length
  const currentBranch = status.activeVcsType === 'git' && !status.detachedHead ? status.branchOrRevision : ''
  // Untracked files never block a merge; every other change does, as native checks again before merging.
  const uncommittedChanges = status.changedFiles.some((file) => file.status.trim() !== '??' && file.status.trim() !== '?')
  const mergeBlockedReason = chatWorking ? "Stop the chat's agent before merging."
    : updating ? 'Wait for the update to finish.'
    : committing ? 'Wait for the commit to finish.'
    : status.activeVcsType === 'git' && status.detachedHead ? 'This checkout is not on a branch (detached HEAD). Switch to a branch before merging.'
    : uncommittedChanges ? 'Commit or discard the uncommitted changes before merging.'
    : ''

  /** Shows an update's progress and outcome while its chat stays selected; switching away and back picks it up again. */
  const followUpdate = useCallback(async (sourceSessionId: string, vcsType: VcsType, running: { requestId: string; vcsType: VcsType; result: Promise<VcsUpdateResult> }) => {
    const request = ++latestUpdateRequestRef.current
    updateRequestIdRef.current = running.requestId
    setUpdating(true)
    const result = await running.result
    if (latestUpdateRequestRef.current !== request || useAppStore.getState().activeSessionId !== sourceSessionId) return
    updateRequestIdRef.current = ''
    setUpdating(false)
    setCommitOutput(result.output)
    if (!result.ok) {
      setNoticeTone('error')
      setNotice(result.error || 'Failed to update the working copy.')
      setNoticeLines([])
    } else {
      const warnings = result.warnings ?? []
      setNoticeTone(result.conflicts || warnings.length > 0 ? 'warning' : 'success')
      const reached = result.revision ? ` to ${vcsType === 'svn' ? 'r' : ''}${result.revision}` : ''
      setNotice(result.conflicts ? `Updated${reached} with conflicts. Resolve them before committing.` : `Updated${reached}.`)
      setNoticeLines(warnings)
    }
    setHistoryEpoch((epoch) => epoch + 1)
    await refresh(vcsType, true)
  }, [refresh])

  useEffect(() => {
    const running = activeSessionId ? updatesInFlight.get(activeSessionId) : undefined
    if (running && activeSessionId) void followUpdate(activeSessionId, running.vcsType, running)
    // Only on arriving at a chat; followUpdate itself changes with every refresh.
  }, [activeSessionId]) // eslint-disable-line react-hooks/exhaustive-deps

  const update = async () => {
    if (!activeSessionId || updating || committing) return
    const sourceSessionId = activeSessionId
    const requestId = `vcs-update:${sourceSessionId}:${Date.now()}`
    const running = { requestId, vcsType: sourceVcsType, result: updateVcsWorkspace(sourceSessionId, sourceVcsType, requestId) }
    updatesInFlight.set(sourceSessionId, running)
    void running.result.finally(() => { if (updatesInFlight.get(sourceSessionId) === running) updatesInFlight.delete(sourceSessionId) })
    setNotice('')
    setNoticeLines([])
    await followUpdate(sourceSessionId, sourceVcsType, running)
  }

  const resolveChoice = resolving ? RESOLVE_CHOICES.find((choice) => choice.accept === resolving.accept) : undefined
  const findRow = (path: string) => [...document.querySelectorAll<HTMLElement>('[data-vcs-row]')].find((row) => row.dataset.vcsRow === path)
  const confirmResolve = async () => {
    if (!resolving || resolving.busy || resolving.chatId !== activeSessionId) return
    const target = resolving
    const request = ++latestResolveRequestRef.current
    setResolving({ ...target, busy: true, error: '' })
    const result = await resolveVcsConflict(target.chatId, selectedVcsType, target.path, target.accept)
    if (useAppStore.getState().activeSessionId !== target.chatId) return
    // A result for a dialog since replaced must not close or fill the current one, but a success still changed the list.
    if (latestResolveRequestRef.current !== request) {
      if (result.ok) await refresh(selectedVcsType, true)
      return
    }
    if (!result.ok) {
      setResolving({ ...target, busy: false, error: result.error || 'Failed to resolve the conflict.' })
      return
    }
    setResolving(null)
    setNoticeTone('success')
    setNotice(`Marked ${target.path} resolved.`)
    setNoticeLines([])
    setCommitOutput(result.output)
    await refresh(selectedVcsType, true)
    // The row's resolve button is gone once the conflict is; keep the user's place on the row itself.
    if (!document.activeElement || document.activeElement === document.body) findRow(target.path)?.focus()
  }

  const openMerge = (mode: MergeDialog['mode']) => {
    if (!activeSessionId || merge) return
    const chatId = activeSessionId
    const request = ++latestMergeRequestRef.current
    setMerge({ chatId, mode, branches: [], loading: mode === 'merge', branch: '', busy: false, error: '' })
    if (mode !== 'merge') return
    void sendToCEF<{ branches?: { name: string; current?: boolean; remote?: boolean }[] }>({ action: 'listChatBranches', payload: { chatId }, requestId: createRequestId('merge-branches') }).then((response) => {
      if (latestMergeRequestRef.current !== request) return
      const branches = response.ok ? (response.data?.branches ?? []).filter((branch) => !branch.current && !branch.remote && branch.name !== currentBranch).map((branch) => branch.name) : []
      setMerge((open) => open && open.chatId === chatId ? { ...open, loading: false, branches, error: response.ok ? '' : response.error || 'Branches could not be listed.' } : open)
    })
  }

  const confirmMerge = async () => {
    if (!merge || merge.busy || merge.loading || merge.chatId !== activeSessionId || (merge.mode === 'merge' && !merge.branch)) return
    const target = merge
    const request = ++latestMergeRequestRef.current
    setMerge({ ...target, busy: true, error: '' })
    const result = await mergeVcsBranch(target.chatId, 'git', target.mode === 'abort' ? { abort: true } : { branch: target.branch })
    if (latestMergeRequestRef.current !== request || useAppStore.getState().activeSessionId !== target.chatId) {
      if (result.ok) await refresh(selectedVcsType, true)
      return
    }
    if (!result.ok) {
      setMerge({ ...target, busy: false, error: result.error || (target.mode === 'abort' ? 'Failed to abort the merge.' : 'Failed to merge the branch.') })
      return
    }
    setMerge(null)
    setCommitOutput(result.output)
    // Git's abort keeps edits that were never staged, so those files are named rather than claiming a full restore.
    const remaining = target.mode === 'abort' ? result.remainingFiles ?? [] : []
    setNoticeTone(result.conflicts || remaining.length > 0 ? 'warning' : 'success')
    setNotice(target.mode === 'abort'
      ? remaining.length > 0
        ? `Merge aborted. Git kept the unstaged edits made during the merge in ${remaining.length} file${remaining.length === 1 ? '' : 's'}; discard them to return to the commit before the merge.`
        : 'Merge aborted. The workspace is back as it was before the merge.'
      : result.conflicts ? `Merging ${target.branch} stopped with conflicts. Resolve them and commit, or abort the merge.`
      : `Merged ${target.branch} into ${currentBranch || 'the current branch'}. Nothing was pushed.`)
    setNoticeLines(result.conflicts ? result.conflictedFiles : remaining)
    setHistoryEpoch((epoch) => epoch + 1)
    await refresh(selectedVcsType, true)
  }

  /** Commits the merge in progress whole, with the summary and description when given, else Git's own merge message. */
  const commitMerge = async () => {
    if (!activeSessionId || committing || unmergedCount > 0) return
    const sourceSessionId = activeSessionId
    const request = ++latestCommitRequestRef.current
    const draftRevision = draftRevisionRef.current
    setCommitting(true)
    setNotice('')
    setNoticeLines([])
    const result = await mergeVcsBranch(sourceSessionId, 'git', { commit: true, message: title.trim() ? commitMessage : '' })
    if (latestCommitRequestRef.current !== request || useAppStore.getState().activeSessionId !== sourceSessionId) return
    setCommitting(false)
    setCommitOutput(result.output)
    if (!result.ok) {
      setNoticeTone('error')
      setNotice(result.error || 'Failed to commit the merge.')
      return
    }
    if (draftRevisionRef.current === draftRevision) {
      draftRevisionRef.current += 1
      setTitle('')
      setDescription('')
    }
    setNoticeTone('success')
    setNotice(`Merge committed${result.revision ? ` as ${result.revision}` : ''}. Nothing was pushed.`)
    setHistoryEpoch((epoch) => epoch + 1)
    await refresh(selectedVcsType, true)
  }

  const shownTone = notice ? noticeTone : status.error ? 'error' : 'warning'

  return (
    <aside aria-label="Commit" className="uam-rv-panel flex min-h-0 flex-1 flex-col overflow-hidden" style={{ borderLeft: '1px solid var(--border)' }}>
      <div className="uam-rv-panel__header">
        <div className="min-w-0 flex-1">
          <div className="uam-rv-title">Commit</div>
          <div className="truncate text-xs" title={status.workspaceDirectory} style={{ color: 'var(--text-3)' }}>{status.workspaceDirectory.split(/[\\/]/).filter(Boolean).pop() || 'No workspace selected'}</div>
        </div>
        {openInAvailable && activeSessionId && <OpenInActions
          key={JSON.stringify([activeSessionId, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId, sourceVcsType])}
          chatId={activeSessionId}
          vcsType={sourceVcsType}
          onError={(message) => { setNoticeTone('error'); setNotice(message); setNoticeLines([]) }}
        />}
        <IconButton
          icon={<RotateCw size={16} />}
          label="Refresh VCS status"
          disabled={loading || updating || committing}
          onClick={() => { void refresh(selectedVcsType, true) }}
        />
        <IconButton
          icon={<PanelRightClose size={16} aria-hidden />}
          label="Close commit panel"
          tooltip="Hide panel"
          tooltipSide="bottom"
          onClick={() => setCommitPanelOpen(false)}
        />
      </div>

      {/* Recorded chat edits are Codex receipts; builds without Codex keep only the workspace scope. */}
      {(CODEX_ENABLED || historyAvailable) && <div className="shrink-0 px-3" style={{ borderBottom: '1px solid var(--border)' }}>
        <Tabs aria-label="Change review scope" variant="underline" className="uam-rv-scopes" value={scope} onChange={(next) => { setReviewScope(next); setDiffSelection(null) }}>
          <Tab value="workspace" icon={<FolderGit2 size={14} aria-hidden />}>Workspace</Tab>
          {CODEX_ENABLED && <Tab value="recorded" icon={<MessageSquareDiff size={14} aria-hidden />}>Recorded chat edits</Tab>}
          {historyAvailable && <Tab value="history" icon={<History size={14} aria-hidden />}>{snapshotSvn ? 'SVN history' : 'History'}</Tab>}
        </Tabs>
      </div>}
      {scope === 'history' && activeSessionId ? (
        <VcsHistory
          key={JSON.stringify([activeSessionId, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId, sourceVcsType, historyEpoch])}
          chatId={activeSessionId}
          vcsType={sourceVcsType}
          compareOrigin={sourceCapabilities.includes('originComparison')}
        />
      ) : CODEX_ENABLED && scope === 'recorded' ? (
        /* The constant comes first so builds without Codex drop RecordedChatEdits from the bundle. */
        activeSessionId && session ? (
          <RecordedChatEdits
            key={JSON.stringify([activeSessionId, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId, gitEnabled, svnEnabled])}
            chatId={activeSessionId}
            workspaceDirectory={session?.workspaceDirectory}
            workspaceWorktreeDirectory={session?.workspaceWorktreeDirectory}
            executionHostId={session?.executionHostId}
          />
        ) : <p className="px-3 py-3 text-xs">Select a chat to review recorded edits.</p>
      ) : <div className="flex min-h-0 flex-1 flex-col overflow-y-auto">
        <div className="shrink-0 px-3 pt-3">
          {(status.warning || status.error || notice) && (
            /* .uam-rv-alert resets margins, so the gap to the branch row is set here. */
            <div role="status" className="uam-rv-alert flex items-start gap-2" style={{ marginBottom: 'var(--sp-3)', background: `var(--${shownTone}-dim)`, border: '1px solid var(--border)', color: 'var(--text)' }}>
              {shownTone === 'success'
                ? <CheckCircle2 size={14} aria-hidden className="mt-0.5 shrink-0" style={{ color: 'var(--success)' }} />
                : <TriangleAlert size={14} aria-hidden className="mt-0.5 shrink-0" style={{ color: `var(--${shownTone})` }} />}
              <span>
                {notice || status.error || status.warning}
                {notice && noticeLines.map((line) => <span key={line} className="block">{line}</span>)}
              </span>
            </div>
          )}
          {commitOutput && <details className="mb-3 text-xs"><summary className="cursor-pointer" style={{ color: 'var(--text-3)' }}>Command output</summary><pre className="mt-2 max-h-32 overflow-auto whitespace-pre-wrap break-words font-mono text-[11px]" style={{ color: 'var(--text-2)' }}>{commitOutput}</pre></details>}
          <div className="mb-2 flex items-center gap-2 text-xs" style={{ color: 'var(--text-2)' }}>
            {snapshot ? (
              <span className="rounded px-1.5 py-0.5 text-[10px] font-semibold" title={snapshot.sourceDirectory} style={{ background: 'var(--surface-up)', color: 'var(--text-2)' }}>Local snapshot (Git)</span>
            ) : status.vcsTypes.length > 1 ? (
              <MenuSelect
                label="VCS"
                value={selectedVcsType}
                options={status.vcsTypes.map((type) => ({ value: type, label: type.toUpperCase() }))}
                onChange={(type) => { void refresh(type as VcsType) }}
              />
            ) : (
              <span className="rounded px-1.5 py-0.5 font-mono text-[10px] font-semibold" style={{ background: 'var(--surface-up)', color: 'var(--text-2)' }}>{status.available ? status.activeVcsType.toUpperCase() : 'NONE'}</span>
            )}
            <GitBranch size={13} aria-hidden style={{ color: 'var(--text-3)' }} />
            <Tooltip label={mixedRevision ? `This working copy holds items from ${shownRevision.split(':').join(' to r')}. Update brings them all to the newest revision.` : undefined}>
              <span className="min-w-0 flex-1 truncate font-mono" style={{ color: 'var(--text)' }} tabIndex={mixedRevision ? 0 : undefined}>{shownRevision || '-'}{status.activeVcsType === 'git' && status.detachedHead ? ' (detached HEAD)' : ''}</span>
            </Tooltip>
            {updateAvailable && <Button size="sm" variant="secondary" loading={updating} disabled={committing} leadingIcon={<ArrowDownToLine size={14} />} onClick={() => { void update() }}>
              {updating ? 'Updating…' : snapshotSvn ? 'Update SVN' : 'Update'}
            </Button>}
            {updateAvailable && updating && <Button size="sm" variant="ghost" onClick={() => cancelVcsRequest(updateRequestIdRef.current)}>Stop</Button>}
            {mergeAvailable && (mergeInProgress
              ? <Button size="sm" variant="secondary" disabled={chatWorking || committing || updating || Boolean(merge)} disabledReason={chatWorking ? "Stop the chat's agent before aborting the merge." : undefined} leadingIcon={<Undo2 size={14} />} onClick={() => openMerge('abort')}>Abort merge</Button>
              : <Button size="sm" variant="secondary" disabled={Boolean(mergeBlockedReason) || loading || Boolean(merge) || !currentBranch} disabledReason={mergeBlockedReason || undefined} leadingIcon={<GitMerge size={14} />} onClick={() => openMerge('merge')}>Merge</Button>)}
          </div>
          {snapshot && <p className="mb-2 text-xs" style={{ color: 'var(--text-3)' }}>
            {snapshotSvn
              ? `Commits stay in this hidden copy. Publishing to SVN happens after you port the chat's changes back to ${snapshotSourceName}${historyAvailable || updateAvailable ? '; SVN history and Update use that working copy' : ''}.`
              : `Commits stay in this hidden copy. Port the chat's changes back to apply them to ${snapshotSourceName}.`}
          </p>}
        </div>

        <div className="mx-3 flex items-center gap-2 py-2 text-xs" style={{ borderBottom: '1px solid var(--border)', color: 'var(--text-2)' }}>
          {/* A merge commit takes every tracked change, so there is nothing to select while a merge is in progress. */}
          {!mergeInProgress && /* ui: raw button kept — role=checkbox icon toggle; IconButton adds uam-iconbtn chrome over uam-rv-check-btn */
          <button
            type="button"
            role="checkbox"
            aria-label="Select all changed files"
            aria-checked={allSelected}
            disabled={selectableFiles.length === 0}
            onClick={toggleAllFiles}
            className="uam-rv-check-btn"
          >
            {allSelected ? <CheckCircle2 size={16} aria-hidden style={{ color: 'var(--accent)' }} /> : <Circle size={16} aria-hidden />}
          </button>}
          <span className="min-w-0 flex-1 font-medium">{loading ? 'Refreshing changes' : `${status.changedFiles.length} changed file${status.changedFiles.length === 1 ? '' : 's'}`}</span>
          {(loading || (!lineStatsReady && status.changedFiles.length > 0)) && <LoaderCircle size={13} role="img" aria-label="Loading VCS status" className="animate-spin motion-reduce:animate-none" />}
          {!mergeInProgress && <span style={{ color: 'var(--text-3)' }}>{selectedFiles.length} selected</span>}
        </div>
        {/* Sized to its rows (scrolling once full) so the form stays attached directly below; the bottom padding keeps the last row's focus ring inside this clip. */}
        <div className="mx-3 min-h-16 flex-initial overflow-y-auto pb-1" data-has-conflicts={unmergedCount > 0 ? '' : undefined}>
          {status.changedFiles.length === 0 ? (
            <div className="px-3 py-6 text-center text-xs" style={{ color: 'var(--text-3)' }}>No changed files.</div>
          ) : status.changedFiles.map((file) => {
            const selected = selectedFileSet.has(file.path)
            const conflict = rowConflict(status.activeVcsType, file.status)
            const row = (
                <RowButton
                  type="button"
                  aria-label={conflict ? `Review conflict in ${file.path}` : `Review changes to ${file.path}`}
                  onClick={() => { if (activeSessionId) setDiffSelection({ file, chatId: activeSessionId, workspaceDirectory: session?.workspaceDirectory, workspaceWorktreeDirectory: session?.workspaceWorktreeDirectory, executionHostId: session?.executionHostId }) }}
                  className="uam-rv-file__open"
                  data-vcs-row={file.path}
                  data-conflict={conflict ? '' : undefined}
                  style={{ color: 'inherit' }}
                >
                  <span className="uam-rv-file__status" data-conflict={conflict ? '' : undefined} style={{ color: conflict ? 'var(--warning)' : statusColor(file.status) }}>{conflict ? 'Conflict' : file.status.trim() || 'M'}</span>
                  <span className="uam-rv-file__path" title={conflict ? undefined : file.path}>
                    <span className="uam-rv-file__name">{file.path.split('/').pop()}</span>
                    {file.path.includes('/') && <span className="uam-rv-file__dir">{file.path.slice(0, file.path.lastIndexOf('/'))}</span>}
                  </span>
                  <span className="uam-rv-file__stat">
                    {!lineStatsReady ? (
                      <span className="font-mono text-[11px]" style={{ color: 'var(--text-3)' }}>...</span>
                    ) : file.binary ? (
                      <span className="font-mono text-[11px]" style={{ color: 'var(--text-3)' }}>BIN</span>
                    ) : (
                      <span className="uam-rv-stat">
                        <ChangeBar additions={file.additions} deletions={file.deletions} max={maxChange} />
                        <span className="uam-rv-stat__add" style={{ color: 'var(--success)' }}>+{file.additions}</span>
                        <span className="uam-rv-stat__del" style={{ color: 'var(--error)' }}>-{file.deletions}</span>
                      </span>
                    )}
                  </span>
                  <ChevronRight size={13} aria-hidden className="uam-rv-file__chevron" style={{ color: 'var(--text-3)' }} />
                </RowButton>
            )
            return (
              <div key={file.path} className="uam-rv-file group" data-selected={selected} style={{ color: selected ? 'var(--text)' : 'var(--text-2)' }}>
                {!mergeInProgress && /* ui: raw button kept — role=checkbox icon toggle; IconButton adds uam-iconbtn chrome over uam-rv-check-btn */
                <button
                  type="button"
                  role="checkbox"
                  aria-checked={selected}
                  aria-label={conflict ? `Resolve the conflict in ${file.path} before selecting it` : `${selected ? 'Deselect' : 'Select'} ${file.path}`}
                  // Focusable while unavailable, so keyboard users still hear why it cannot be selected.
                  aria-disabled={conflict ? true : undefined}
                  onClick={() => { if (!conflict) toggleFile(file.path) }}
                  className="uam-rv-check-btn"
                >
                  {selected ? <CheckCircle2 size={15} aria-hidden style={{ color: 'var(--accent)' }} /> : <Circle size={15} aria-hidden style={{ color: 'var(--text-3)' }} />}
                </button>}
                {conflict ? <Tooltip label={status.activeVcsType === 'git' ? GIT_CONFLICT_TOOLTIP : CONFLICT_TOOLTIP}>{row}</Tooltip> : row}
                {conflict && resolveAvailable && activeSessionId && (
                  <ConflictActions
                    file={file}
                    kind={conflictKind(conflict, file.status)}
                    disabledReason={updating ? 'Wait for the update to finish.' : committing ? 'Wait for the commit to finish.' : resolving ? 'Finish the open resolve first.' : ''}
                    onChoose={(accept) => { latestResolveRequestRef.current += 1; setResolving({ chatId: activeSessionId, path: file.path, kind: conflictKind(conflict, file.status), accept, busy: false, error: '' }) }}
                  />
                )}
              </div>
            )
          })}
        </div>

        {/* The one heading in the panel: it is what separates the form from the list of files above it. */}
        <SectionHeader className="uam-rv-section" icon={<GitCommitHorizontal size={14} aria-hidden />} title={mergeInProgress ? 'Commit merge' : 'Commit'} description={mergeInProgress ? 'The merge commit includes every tracked change in the workspace' : snapshot ? 'Commits only the selected files to the snapshot copy' : 'Publishes only the selected files'} />
        <div className="flex flex-1 flex-col p-3">
          <div className="mb-2 flex items-center gap-2">
            <input
              className="uam-rv-field min-w-0 flex-1"
              placeholder="Summary"
              aria-label="Commit summary"
              value={title}
              onChange={(event) => { draftRevisionRef.current += 1; setTitle(event.target.value) }}
            />
            <IconButton
              icon={generating ? <LoaderCircle size={16} className="animate-spin motion-reduce:animate-none" /> : <Sparkles size={16} />}
              label="Generate commit message"
              disabled={generateDisabled}
              onClick={() => { void generateMessage() }}
            />
          </div>
          <textarea
            className="uam-rv-field mb-2 min-h-16 max-h-40 w-full flex-1 resize-none"
            placeholder="Description"
            aria-label="Commit description"
            value={description}
            onChange={(event) => { draftRevisionRef.current += 1; setDescription(event.target.value) }}
          />
          {mergeInProgress ? <>
            {/* Git refuses a commit of selected files mid-merge, so the merge is committed whole. */}
            {unmergedCount > 0 && <p className="mb-2 text-xs" style={{ color: 'var(--text-3)' }}>Resolve and stage {unmergedCount} conflicted file{unmergedCount === 1 ? '' : 's'} before committing the merge.</p>}
            <Button variant="primary" block disabled={committing || updating || unmergedCount > 0 || Boolean(merge)} leadingIcon={committing ? <LoaderCircle size={15} className="animate-spin motion-reduce:animate-none" /> : <GitMerge size={15} />} onClick={() => { void commitMerge() }}>
              {committing ? 'Committing…' : 'Commit merge'}
            </Button>
          </> : <Button variant="primary" block disabled={commitDisabled} leadingIcon={committing ? <LoaderCircle size={15} className="animate-spin motion-reduce:animate-none" /> : <GitCommitHorizontal size={15} />} onClick={() => { void commit() }}>
            {committing ? 'Committing…' : `Commit ${selectedFiles.length} file${selectedFiles.length === 1 ? '' : 's'}`}
          </Button>}
        </div>
      </div>}
      {(() => { const diffOpen = Boolean(scope === 'workspace' && diffSelection && diffSelection.chatId === activeSessionId && diffSelection.workspaceDirectory === session?.workspaceDirectory && diffSelection.workspaceWorktreeDirectory === session?.workspaceWorktreeDirectory && diffSelection.executionHostId === session?.executionHostId); return <Presence open={diffOpen}>{diffOpen && diffSelection && (
        <RepositoryDiffDialog
          chatId={diffSelection.chatId}
          file={diffSelection.file}
          vcsType={selectedVcsType}
          comparisonRef={session?.workspaceIsolationKind === 'gitWorktree' ? session.workspaceBaseRef?.trim() || undefined : undefined}
          getDiff={getVcsFileDiff}
          onClose={() => setDiffSelection(null)}
        />
      )}</Presence> })()}
      <ConfirmDialog
        open={Boolean(resolving && resolveChoice && resolving.chatId === activeSessionId)}
        title={resolveChoice ? `${resolveChoice.label}?` : 'Resolve conflict?'}
        label="Resolve conflict"
        confirmLabel={resolveChoice?.label ?? 'Resolve'}
        tone={resolveChoice?.tone ?? 'primary'}
        busy={resolving?.busy}
        error={resolving?.error || undefined}
        onConfirm={() => { void confirmResolve() }}
        onCancel={() => { if (!resolving?.busy) setResolving(null) }}
        returnFocusTo={() => (resolving ? findRow(resolving.path) : undefined)}
      >
        <span className="block font-mono text-xs" style={{ color: 'var(--text)' }}>{resolving?.path}</span>
        <span className="mt-2 block">{resolving && resolveChoice ? resolveChoice.confirm[resolving.kind] : ''}</span>
      </ConfirmDialog>
      <ConfirmDialog
        open={Boolean(merge && merge.chatId === activeSessionId)}
        title={merge?.mode === 'abort' ? 'Abort the merge?' : `Merge a branch into ${currentBranch}?`}
        confirmLabel={merge?.mode === 'abort' ? 'Abort merge' : 'Merge'}
        tone={merge?.mode === 'abort' ? 'danger' : 'primary'}
        busy={merge?.busy}
        error={merge?.error || undefined}
        confirmDisabled={merge?.mode === 'merge' && (merge.loading || !merge.branch)}
        onConfirm={() => { void confirmMerge() }}
        onCancel={() => { if (!merge?.busy) { latestMergeRequestRef.current += 1; setMerge(null) } }}
      >
        {merge?.mode === 'abort' ? (
          <span className="block">Puts the workspace back as it was before the merge. Staged conflict resolutions are lost; Git keeps edits that were never staged, and UAM lists them afterwards.</span>
        ) : (
          <>
            <span className="block">Creates a merge commit on {currentBranch} in this chat's workspace. Nothing is pushed. If files conflict, the merge stops so you or the agent can resolve them, or you can abort it.</span>
            <span className="mt-3 block">
              <label htmlFor={mergePickerId} className="mb-1 block text-xs font-medium" style={{ color: 'var(--text-2)' }}>Merge from</label>
              {merge?.loading
                ? <span style={{ color: 'var(--text-3)' }}>Loading branches…</span>
                : merge && merge.branches.length === 0 && !merge.error
                  ? <span style={{ color: 'var(--text-3)' }}>There is no other branch to merge.</span>
                  : <MenuSelect
                      id={mergePickerId}
                      label="Merge from"
                      value={merge?.branch ?? ''}
                      placeholder="Choose a branch"
                      matchTriggerWidth
                      disabled={!merge || merge.busy || merge.branches.length === 0}
                      options={(merge?.branches ?? []).map((branch) => ({ value: branch, label: branch }))}
                      onChange={(branch) => setMerge((open) => open ? { ...open, branch, error: '' } : open)}
                    />}
            </span>
          </>
        )}
      </ConfirmDialog>
    </aside>
  )
}
