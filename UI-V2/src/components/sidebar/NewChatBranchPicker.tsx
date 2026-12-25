import { useEffect, useId, useRef, useState } from 'react'
import { LoaderCircle } from 'lucide-react'
import { boundedRead, sendToCEF } from '../../ipc/cefBridge'
import { sanitizeGitBaseBranch, sanitizeVcsConflict } from '../../store/cpp/sanitizers'
import { useAppStore } from '../../store/useAppStore'
import type { SvnBranchContext, VcsConflict } from '../../store/cpp/types'
import { chatWorktreeBranches, mostRecentlyUsedBranch, preferredStartingBranch, rankBranches } from '../../utils/branchRecency'
import { VcsFollowChoice, useVcsFollowKey } from '../shared/VcsFollowChoice'
import { Button, MenuSelect } from '../ui'

/** SVN listing for a workspace: its layout's branches folder plus the main line, newest last-changed revision first. */
interface SvnListing {
  context: SvnBranchContext
  branches: Array<{ name: string; path: string; current: boolean; revision: string }>
  /** Why the working copy cannot switch (another chat uses it); its other branches are greyed with this reason. */
  refusal: string
  /** Set when no branches could be listed, in place of the list. */
  note: string
}

export interface SvnStartingBranch { path: string; context: SvnBranchContext }

function svnReadablePath(context: SvnBranchContext): string {
  const relative = context.url === context.repository ? '' : context.url.startsWith(`${context.repository}/`) ? context.url.slice(context.repository.length + 1) : ''
  try { return `^/${decodeURIComponent(relative)}` } catch { return `^/${relative}` }
}

function isSvnContext(value: unknown): value is SvnBranchContext {
  if (!value || typeof value !== 'object') return false
  const record = value as Record<string, unknown>
  return ['directory', 'url', 'repository', 'uuid', 'revision', 'parent', 'repositoryRevision'].every((key) => typeof record[key] === 'string')
}

/** Native checks every file of the working copy first, which takes a while on a large one; its own limits end it sooner. */
const SVN_READ_LIMIT_MS = 300_000

/** Lists the layout's branches for a new chat in the workspace; resolves to the reason (empty when none was given) when it cannot. */
async function readSvnBranches(folderId: string): Promise<SvnListing | string> {
  type Reply = { vcsType?: string; svnContext?: unknown; svnBranchLocations?: { branches?: unknown }; branches?: unknown; svnSwitchRefusal?: unknown }
  const located = await boundedRead(sendToCEF<Reply>({ action: 'listChatBranches', payload: { folderId, vcsType: 'svn', svnParent: '' } }, false), 'Branches did not load in time.', SVN_READ_LIMIT_MS)
  if (!located.ok) return located.error ?? ''
  if (located.data?.vcsType !== 'svn' || !isSvnContext(located.data.svnContext)) return ''
  const parent = located.data.svnBranchLocations?.branches
  const base: SvnListing = { context: located.data.svnContext, branches: [], refusal: typeof located.data.svnSwitchRefusal === 'string' ? located.data.svnSwitchRefusal : '', note: '' }
  if (typeof parent !== 'string' || !parent) return { ...base, note: "Set this repository's branches folder in Settings, under SVN repository layouts, to list its branches." }
  const listed = await boundedRead(sendToCEF<Reply>({ action: 'listChatBranches', payload: { folderId, vcsType: 'svn', svnParent: parent } }, false), 'Branches did not load in time.', SVN_READ_LIMIT_MS)
  if (!listed.ok || !isSvnContext(listed.data?.svnContext) || !Array.isArray(listed.data?.branches)) return { ...base, note: listed.error || `The branches in ${parent} could not be listed.` }
  const branches = listed.data.branches.flatMap((entry) => {
    if (!entry || typeof entry !== 'object') return []
    const { name, path, current, revision } = entry as Record<string, unknown>
    return typeof name === 'string' && typeof path === 'string' && path.startsWith('^/') ? [{ name, path, current: current === true, revision: typeof revision === 'string' ? revision : '' }] : []
  })
  return { context: listed.data.svnContext, branches, refusal: typeof listed.data.svnSwitchRefusal === 'string' ? listed.data.svnSwitchRefusal : '', note: '' }
}

interface BranchContext {
  vcs: string
  currentBranch: string
  detached: boolean
  localBranches: Array<{ name: string; commit: string }>
  preferred?: string
}

function branchContext(value: unknown): BranchContext | undefined {
  if (!value || typeof value !== 'object') return undefined
  const context = value as Record<string, unknown>
  if (context.vcs === '' || context.vcs === 'svn') return { vcs: context.vcs, currentBranch: '', detached: false, localBranches: [] }
  if (context.vcs !== 'git' || typeof context.detached !== 'boolean' || typeof context.currentBranch !== 'string') return undefined
  if (context.detached) return { vcs: 'git', currentBranch: '', detached: true, localBranches: [] }
  const isCommit = (commit: unknown): commit is string => typeof commit === 'string' && /^(?:[0-9a-f]{40}|[0-9a-f]{64})$/.test(commit)
  if (!context.currentBranch || !isCommit(context.currentCommit) || !Array.isArray(context.localBranches) || context.localBranches.length > 4096) return undefined
  const branches: BranchContext['localBranches'] = []
  const seen = new Set<string>()
  for (const entry of context.localBranches) {
    if (!entry || typeof entry !== 'object') return undefined
    const { name, commit } = entry as Record<string, unknown>
    if (typeof name !== 'string' || !name || sanitizeGitBaseBranch(name) !== name || !isCommit(commit) || seen.has(name)) return undefined
    seen.add(name)
    branches.push({ name, commit })
  }
  if (!branches.some((branch) => branch.name === context.currentBranch && branch.commit === context.currentCommit)) return undefined
  return { vcs: 'git', currentBranch: context.currentBranch, detached: false, localBranches: branches }
}

/** Read-only choices; the native launch/send path owns validation and isolation. Mount per workspace. */
export function NewChatBranchPicker({ folderId, defaultBranch, value, onChange, unavailableReason = '', localFolder = false, disabled = false, svnAvailable = false, svnValue, onSvnChange, onUndecidedChange }: {
  folderId: string
  defaultBranch: string
  value: string | undefined
  onChange: (branch: string | undefined) => void
  /** Why a Git starting branch cannot be chosen here; an SVN working copy is still listed when `svnAvailable`. */
  unavailableReason?: string
  /** The folder is on this computer, so its Git and SVN files can be checked even when no Git branch is offered. */
  localFolder?: boolean
  disabled?: boolean
  /** SVN is on and the workspace was chosen explicitly, so an SVN working copy's branches can be offered. */
  svnAvailable?: boolean
  /** Chosen SVN branch path; undefined keeps the working copy where it is. */
  svnValue?: string
  onSvnChange?: (choice: SvnStartingBranch | undefined) => void
  /** Reports whether Git or SVN must be chosen before a chat can start here. Must be stable. */
  onUndecidedChange?: (undecided: boolean) => void
}) {
  const [context, setContext] = useState<BranchContext>()
  const [svn, setSvn] = useState<SvnListing>()
  const [conflict, setConflict] = useState<VcsConflict>()
  const vcsFollowKey = useVcsFollowKey()
  const undecided = conflict?.follow === ''
  useEffect(() => {
    onUndecidedChange?.(undecided)
    return () => onUndecidedChange?.(false)
  }, [undecided, onUndecidedChange])
  // Why the SVN branches could not be listed, shown while there is no list.
  const [svnFailure, setSvnFailure] = useState('')
  // Which preference picked the branch shown as preselected, for its helper line.
  const [autoReason, setAutoReason] = useState<'recent' | 'ahead'>('ahead')
  // While the SVN list is open its header carries the refusal, so the line under the field is hidden from screen readers.
  const [svnListOpen, setSvnListOpen] = useState(false)
  const [loading, setLoading] = useState(false)
  const [settled, setSettled] = useState(false)
  const [attempt, setAttempt] = useState(0)
  // Refresh appears only after a real list was shown, then stays mounted to keep keyboard focus.
  const [listed, setListed] = useState(false)
  // The branch this dialog preselected; the reason shows only while that automatic choice stands.
  const [autoPicked, setAutoPicked] = useState<string>()
  const id = useId()
  const busyRetried = useRef(false)

  useEffect(() => {
    if (unavailableReason && !svnAvailable) { setLoading(false); return }
    let cancelled = false
    let busyRetry: ReturnType<typeof setTimeout> | undefined
    setLoading(true)
    setSettled(false)
    const finishSvn = (result: SvnListing | string) => {
      if (cancelled) return
      const listing = typeof result === 'string' ? undefined : result
      setSvnFailure(typeof result === 'string' ? result : '')
      // A refresh that cannot list keeps the list already shown.
      setSvn((previous) => listing ?? previous)
      if (listing && listing.branches.length > 0) setListed(true)
      setSettled(true)
      setLoading(false)
    }
    if (unavailableReason) {
      // Git cannot offer a base here (remote, or Git or worktrees off), but an SVN working copy can still be listed.
      // The folder may still have both systems' files: then the question comes first, and only a folder that follows SVN lists it.
      const checked = localFolder ? boundedRead(sendToCEF({ action: 'getWorkspaceVcsContext', payload: { folderId } }, false), 'Branches did not load in time.').then((response) => {
        const found = response.ok ? sanitizeVcsConflict((response.data as { conflict?: unknown } | null)?.conflict) : undefined
        if (!cancelled) setConflict(found)
        return found
      }, () => undefined) : Promise.resolve(undefined)
      void checked.then((found) => {
        if (cancelled) return
        if (found?.follow === '' || found?.follow === 'git') { setSvn(undefined); finishSvn(''); return }
        return readSvnBranches(folderId).then(finishSvn, () => finishSvn(''))
      })
      return () => { cancelled = true }
    }
    // An unreadable branch list is an expected state, so it is not logged as an error.
    // A silent bridge must not hold the picker busy; a timeout keeps any list already shown.
    void boundedRead(sendToCEF({ action: 'getWorkspaceVcsContext', payload: { folderId } }, false), 'Branches did not load in time.').then((response) => {
      if (cancelled) return
      if (response.code === 429 && !busyRetried.current) {
        // Native shares four context-read slots; one silent re-read covers a momentary busy reply.
        busyRetried.current = true
        busyRetry = setTimeout(() => setAttempt((previous) => previous + 1), 1000)
        return
      }
      busyRetried.current = false
      const next = response.ok ? branchContext(response.data) : undefined
      // A folder that could not be read is not known to need a choice, so an old question must not keep blocking the dialog.
      setConflict(response.ok ? sanitizeVcsConflict((response.data as { conflict?: unknown } | null)?.conflict) : undefined)
      // An earlier choice's SVN list must not outlive a change to Git.
      if (next && next.vcs !== 'svn') setSvn(undefined)
      if (next?.vcs === 'svn' && svnAvailable) {
        setContext(next)
        void readSvnBranches(folderId).then(finishSvn, () => finishSvn(''))
        return
      }
      if (next?.vcs === 'git' && !next.detached) {
        // Native lists newest commit first; other chats' worktree branches trail and are never preferred.
        const { sessions } = useAppStore.getState()
        const worktrees = chatWorktreeBranches(sessions, folderId)
        next.localBranches = rankBranches(next.localBranches, worktrees)
        // The branch this workspace's newest chat started from wins over the furthest-ahead one while it still exists.
        const recent = mostRecentlyUsedBranch(sessions, folderId, next.localBranches, worktrees)
        next.preferred = preferredStartingBranch(next.localBranches, worktrees, defaultBranch, next.currentBranch, recent)
        setAutoReason(recent && next.preferred === recent ? 'recent' : 'ahead')
      }
      // Branch choice is optional: an unreadable result keeps any list already shown and otherwise stays quiet.
      setContext((previous) => next ?? previous)
      if (next?.vcs === 'git' && !next.detached) setListed(true)
      setSettled(true)
      setLoading(false)
    }).catch(() => {
      if (cancelled) return
      setConflict(undefined)
      setSettled(true)
      setLoading(false)
    })
    return () => { cancelled = true; clearTimeout(busyRetry) }
  }, [folderId, unavailableReason, localFolder, attempt, defaultBranch, svnAvailable, vcsFollowKey])

  const ready = !unavailableReason && !loading && context?.vcs === 'git' && !context.detached
  const attachedContext = context?.vcs === 'git' && !context.detached ? context : undefined
  const selectedValue = value === undefined ? 'default' : value === '' ? 'head' : `branch:${value}`
  // Keep the chosen policy visible while a read is pending, including the render
  // before a completed invalid result clears the parent's override. Entries that repeat
  // the default (HEAD with no configured default, or the default branch itself) are omitted.
  const options = [
    { value: 'default', label: defaultBranch ? `Use default (${defaultBranch})` : 'Use default branch' },
    ...(attachedContext ? [
      ...(defaultBranch && attachedContext.currentBranch !== defaultBranch
        ? [{ value: 'head', label: `Current branch (${attachedContext.currentBranch})`, description: 'Start from the checked-out branch.' }]
        : []),
      ...attachedContext.localBranches.filter((branch) => branch.name !== defaultBranch).map((branch) => ({ value: `branch:${branch.name}`, label: branch.name })),
    ] : []),
  ]
  if (value !== undefined && !options.some((option) => option.value === selectedValue)) {
    options.push({ value: selectedValue, label: value === '' ? (context?.detached ? 'Current branch (detached)' : 'Current branch') : value })
  }
  // Preselect the preferred branch once, on the first completed read; refreshes keep the user's choice.
  const preselected = useRef(false)
  useEffect(() => {
    if (preselected.current) return
    // Once creation has started, a later read must not change the choice or clear a creation error.
    if (disabled) { preselected.current = true; return }
    if (!ready || !attachedContext) return
    preselected.current = true
    const preferred = attachedContext.preferred
    if (value === undefined && preferred && preferred !== (defaultBranch || attachedContext.currentBranch)) {
      setAutoPicked(preferred)
      onChange(preferred)
    }
  }, [disabled, ready, attachedContext, value, defaultBranch, onChange])
  useEffect(() => {
    // While creation is in progress the submitted choice stands; a refreshed list cannot clear it.
    if (disabled || loading || unavailableReason || value === undefined || (!context && !settled)) return
    if (!ready || (value !== '' && !attachedContext?.localBranches.some((branch) => branch.name === value))) onChange(undefined)
  }, [disabled, loading, unavailableReason, value, context, settled, ready, attachedContext, onChange])
  // While creation is in progress the submitted SVN choice stands. Otherwise a refreshed list that lost it clears it, and one
  // that still has it hands over the list's own context: the switch is refused unless it names the revision last listed.
  const svnContextSent = useRef<SvnBranchContext>()
  useEffect(() => {
    if (disabled || loading || !svn || svnValue === undefined) return
    if (!svn.branches.some((branch) => branch.path === svnValue && !branch.current) || svn.refusal) onSvnChange?.(undefined)
    else if (svnContextSent.current !== svn.context) {
      svnContextSent.current = svn.context
      onSvnChange?.({ path: svnValue, context: svn.context })
    }
  }, [disabled, loading, svn, svnValue, onSvnChange])

  if (svn && svnAvailable) {
    const currentPath = svnReadablePath(svn.context)
    const svnOptions = [
      { value: 'default', label: `Keep current (${currentPath})`, description: 'Most recently used', badge: svn.branches.find((branch) => branch.current)?.revision ? `r${svn.branches.find((branch) => branch.current)!.revision}` : undefined },
      // The refusal is shown once, in the line under the picker that also describes it; rows carry only their revision.
      ...svn.branches.filter((branch) => !branch.current).map((branch) => ({
        value: `svn:${branch.path}`,
        label: branch.name,
        badge: branch.revision ? `r${branch.revision}` : undefined,
        disabled: Boolean(svn.refusal),
      })),
    ]
    const svnSelected = svnValue === undefined ? 'default' : `svn:${svnValue}`
    const svnMessage = loading ? 'Loading branches…' : svn.note || svn.refusal || (svn.branches.length
      ? 'Newest changes first. Choosing another branch switches this working copy (svn switch) when the chat is created.'
      : 'No branches are listed for this working copy.')
    return (
      <div className="space-y-1.5" aria-busy={loading || undefined}>
        <label htmlFor={`${id}-select`} className="block text-xs font-medium" style={{ color: 'var(--text-2)' }}>Starting branch</label>
        <MenuSelect
          id={`${id}-select`}
          describedBy={svnListOpen && svn.refusal ? undefined : `${id}-message`}
          label="Starting branch"
          matchTriggerWidth
          onOpenChange={setSvnListOpen}
          listMaxHeight={176}
          fitWithinDialog
          listHeader={svn.refusal || undefined}
          disabled={disabled || loading || svn.branches.length === 0}
          value={svnSelected}
          options={svnOptions}
          onChange={(next) => {
            const branch = svn.branches.find((entry) => `svn:${entry.path}` === next)
            svnContextSent.current = svn.context
            onSvnChange?.(branch ? { path: branch.path, context: svn.context } : undefined)
          }}
        />
        <div id={`${id}-message`} className="text-xs" aria-hidden={svnListOpen && svn.refusal ? true : undefined}>
          <p role="status" className="flex items-center gap-1.5" style={{ color: 'var(--text-3)' }}>
            {loading && <LoaderCircle size={12} aria-hidden className="animate-spin motion-reduce:animate-none" />}
            {svnMessage}
          </p>
        </div>
        {listed && (
          <Button
            variant="secondary"
            size="sm"
            disabled={disabled}
            aria-disabled={loading || undefined}
            aria-busy={loading || undefined}
            onClick={() => { if (!disabled && !loading) setAttempt((previous) => previous + 1) }}
          >
            {loading && attempt > 0 ? 'Refreshing branches…' : 'Refresh branches'}
          </Button>
        )}
      </div>
    )
  }

  const message = (loading ? 'Loading branches…' : unavailableReason) || (context?.vcs === 'svn'
    ? svnAvailable ? `SVN branches could not be listed; the chat starts on the working copy's current branch.${svnFailure ? ` ${svnFailure}` : ''}` : 'Enable SVN in Version Control settings to choose an SVN branch.'
    : undecided ? 'Branches are listed once you choose Git or SVN.'
    : context?.vcs === '' ? 'This workspace has no enabled Git repository.'
    : attachedContext ? "The chat's isolated worktree starts from the chosen branch."
    : 'This chat starts from the default or current branch.')

  return (
    <div className="space-y-1.5" aria-busy={loading || undefined}>
      <label htmlFor={`${id}-select`} className="block text-xs font-medium" style={{ color: 'var(--text-2)' }}>Starting branch</label>
      <MenuSelect
        id={`${id}-select`}
        describedBy={`${id}-message`}
        label="Starting branch"
        matchTriggerWidth
        disabled={disabled || !ready}
        value={selectedValue}
        options={options}
        onChange={(next) => {
          setAutoPicked(undefined)
          onChange(next === 'default' ? undefined : next === 'head' ? '' : next.slice('branch:'.length))
        }}
      />
      <div id={`${id}-message`} className="text-xs">
        <p role="status" className="flex items-center gap-1.5" style={{ color: 'var(--text-3)' }}>
          {loading && <LoaderCircle size={12} aria-hidden className="animate-spin motion-reduce:animate-none" />}
          {message}
        </p>
        {!loading && ready && value !== undefined && value === autoPicked && (
          <p style={{ color: 'var(--text-3)' }}>{autoReason === 'recent' ? 'Preselected: most recently used in this workspace.' : 'Preselected: furthest ahead (newest commit).'}</p>
        )}
      </div>
      {!unavailableReason && listed && context?.vcs === 'git' && (
        <Button
          variant="secondary"
          size="sm"
          disabled={disabled}
          aria-disabled={loading || undefined}
          aria-busy={loading || undefined}
          onClick={() => { if (!disabled && !loading) setAttempt((previous) => previous + 1) }}
        >
          {loading && attempt > 0 ? 'Refreshing branches…' : 'Refresh branches'}
        </Button>
      )}
      <VcsFollowChoice conflict={conflict} />
    </div>
  )
}
