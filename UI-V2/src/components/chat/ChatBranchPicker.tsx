import { useEffect, useId, useMemo, useRef, useState, type KeyboardEvent } from 'react'
import { AlertTriangle, Check, GitBranch, GitBranchPlus, LoaderCircle, Plus, Search, Square } from 'lucide-react'
import { createRequestId, sendToCEF, type CEFResponse } from '../../ipc/cefBridge'
import type { SvnBranchContext } from '../../store/cpp/types'
import { runningSvnSwitch, startSvnSwitch, stopSvnSwitch, type SwitchBranchReply } from '../../store/svnSwitches'
import { useAppStore } from '../../store/useAppStore'
import { chatWorktreeBranches, rankBranches } from '../../utils/branchRecency'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { Badge, Button, IconButton, RowButton, SegmentedControl, Tooltip, ViewportMenu, FieldError } from '../ui'

export interface ChatBranch {
  name: string
  current: boolean
  remote?: boolean
  path?: string
  /** SVN: the folder's last-changed revision; native lists newest first. */
  revision?: string
}

function svnDisplayPath(context?: SvnBranchContext): string {
  if (context?.url === context?.repository && context) return '^/'
  return context && context.url.startsWith(`${context.repository}/`) ? `^/${context.url.slice(context.repository.length + 1)}` : ''
}

/** Where native places a new SVN branch for this working copy and the main line it can copy, from the repository's layout. */
interface SvnBranchLocations {
  branches: string
  mainLine: string
}

type SvnBranchSource = 'workingCopy' | 'mainLine'

interface ListChatBranchesResponse {
  branches: ChatBranch[]
  vcsType: 'git' | 'svn'
  svnContext?: SvnBranchContext
  /** Present only when native can create an SVN branch here. */
  svnBranchLocations?: SvnBranchLocations
  /** Listed, but this working copy cannot switch or create (another chat uses it). */
  svnSwitchRefusal?: string
}

/** A repository path as people read it: svn's URL escapes (`%20`) decoded; left as is when it is not valid escaping. */
function readableSvnPath(path: string): string {
  try { return decodeURIComponent(path) } catch { return path }
}

/** The source option's label names the layout's main line folder, so a custom layout does not read as `trunk`. */
function mainLineLabel(mainLine: string): string {
  const folder = mainLine.split('/').filter(Boolean).pop() || 'trunk'
  return `${folder === 'trunk' ? 'Trunk' : folder} HEAD`
}

/** UAM's default message for a new SVN branch; the person can edit it before creating. */
export function svnBranchMessage(name: string, source: SvnBranchSource, workingCopy: string, revision: string, mainLine: string): string {
  if (!name) return ''
  return `Create branch ${name} from ${source === 'mainLine' ? `${mainLine} at HEAD` : `${readableSvnPath(workingCopy) || 'the working copy'} r${revision}`}`
}

/** Composer branch tab that opens a branch picker. While `disabled` it stays visible and focusable (aria-disabled) and its
 * tooltip and accessible description give `disabledReason`, so a chat that cannot switch shows why instead of hiding the tab. */
export function ChatBranchPicker({ chatId, branch, pendingBranch, disabled, disabledReason, displayOnly = false, onSwitched, vcsType: initialVcsType = 'git' }: {
  chatId: string
  branch: string
  /** New branch chosen before the first message; native creates it when that message is sent. */
  pendingBranch?: string
  disabled: boolean
  disabledReason: string
  /** The chat cannot switch here at all (not merely busy): keep the display-only branch label's box and icon so the composer row does not change width. */
  displayOnly?: boolean
  onSwitched: (branch: string, vcsType?: 'git' | 'svn') => void
  vcsType?: 'git' | 'svn'
}) {
  const [open, setOpen] = useState(false)
  // Only the chat on screen takes focus; a picker in another chat (e.g. a background load) never steals it.
  const isActiveChat = useAppStore((state) => state.activeSessionId === chatId)
  const [loading, setLoading] = useState(false)
  const [loadError, setLoadError] = useState('')
  const [branches, setBranches] = useState<ChatBranch[]>([])
  const [vcsType, setVcsType] = useState<'git' | 'svn'>(initialVcsType)
  const [svnParent, setSvnParent] = useState('')
  const [svnPath, setSvnPath] = useState('')
  const [svnRevision, setSvnRevision] = useState('')
  const [svnContext, setSvnContext] = useState<SvnBranchContext | null>(null)
  const [svnSelection, setSvnSelection] = useState<ChatBranch | null>(null)
  const [svnContextError, setSvnContextError] = useState('')
  const [svnRefusal, setSvnRefusal] = useState('')
  // The popover's height cap: the larger space above or below the trigger, so placement never covers the trigger.
  const [menuMaxHeight, setMenuMaxHeight] = useState<number>()
  // Gap from the trigger to the popover, measured to the workspace tab's edge so the popover never sits on the tab.
  const [menuGap, setMenuGap] = useState(6)
  const [svnLocations, setSvnLocations] = useState<SvnBranchLocations | null>(null)
  const [svnSource, setSvnSource] = useState<SvnBranchSource>('workingCopy')
  const [svnMessage, setSvnMessage] = useState('')
  const [svnMessageEdited, setSvnMessageEdited] = useState(false)
  const requestEpoch = useRef(0)
  // A switch this chat started before it was last left is still running: show it and let it be stopped.
  const [busy, setBusy] = useState(() => initialVcsType === 'svn' && Boolean(runningSvnSwitch(chatId)))
  const busyRef = useRef(busy)
  const mountedRef = useRef(true)
  const [query, setQuery] = useState('')
  const [highlight, setHighlight] = useState(0)
  const [creating, setCreating] = useState(false)
  const [newName, setNewName] = useState('')
  const [switchError, setSwitchError] = useState('')
  const triggerRef = useRef<HTMLButtonElement>(null)
  const menuRef = useRef<HTMLDivElement>(null)
  const searchRef = useRef<HTMLInputElement>(null)
  const svnParentRef = useRef<HTMLInputElement>(null)
  const svnConfirmRef = useRef<HTMLButtonElement>(null)
  const stopRef = useRef<HTMLButtonElement>(null)
  const restoreFocusRef = useRef(false)
  const listRef = useRef<HTMLDivElement>(null)
  const listboxId = useId()
  const dialogId = useId()

  const filtered = useMemo(() => {
    const needle = query.trim().toLowerCase()
    return needle ? branches.filter((item) => item.name.toLowerCase().includes(needle)) : branches
  }, [branches, query])

  useEffect(() => {
    mountedRef.current = true
    return () => { mountedRef.current = false; ++requestEpoch.current }
  }, [])

  useEffect(() => {
    // While a switch runs its working copy cannot be read; the end of the switch reads it again.
    if (initialVcsType !== 'svn' || disabled || busy) return
    let cancelled = false
    const epoch = requestEpoch.current
    void sendToCEF<ListChatBranchesResponse>({ action: 'listChatBranches', payload: { chatId, vcsType: 'svn', svnParent: '' }, requestId: createRequestId('svn-context') }).then((response) => {
      if (cancelled || epoch !== requestEpoch.current) return
      setSvnContextError(response.ok ? '' : response.error || 'SVN folder could not be checked.')
      if (response.ok) {
        setSvnPath(svnDisplayPath(response.data?.svnContext))
        setSvnRevision(response.data?.svnContext?.revision || '')
        // The layout's branches folder (trunk is listed with it) is the folder to discover unless the person chose another.
        const layoutBranches = response.data?.svnBranchLocations?.branches
        if (layoutBranches) setSvnParent((previous) => previous || layoutBranches)
      }
    })
    return () => { cancelled = true }
  }, [chatId, initialVcsType, disabled, busy, branch])

  useEffect(() => {
    if (disabled) { setOpen(false); ++requestEpoch.current }
  }, [disabled])

  useEffect(() => {
    if (open && !loading && isActiveChat) (searchRef.current ?? svnParentRef.current)?.focus()
  }, [open, loading, vcsType, svnContext?.parent, isActiveChat])

  useEffect(() => {
    if (svnSelection && isActiveChat) svnConfirmRef.current?.focus()
  }, [svnSelection, isActiveChat])

  useEffect(() => {
    if (!open && !busy && restoreFocusRef.current) {
      restoreFocusRef.current = false
      triggerRef.current?.focus()
    }
  }, [open, busy])

  useEffect(() => {
    listRef.current?.querySelector<HTMLElement>('[aria-selected="true"]')?.scrollIntoView?.({ block: 'nearest' })
  }, [highlight])

  // The highlight starts on, and stays on, a folder that can be chosen.
  useEffect(() => {
    const current = filtered[highlight]
    if (!current || !(vcsType === 'svn' && svnRefusal && !current.current)) return
    const next = filtered.findIndex((item) => item.current || !(vcsType === 'svn' && svnRefusal))
    if (next >= 0 && next !== highlight) setHighlight(next)
  }, [filtered, highlight, vcsType, svnRefusal])

  useEffect(() => {
    if (!open) return
    const onPointerDown = (event: MouseEvent) => {
      const target = event.target as Node
      if (!menuRef.current?.contains(target) && !triggerRef.current?.contains(target)) setOpen(false)
    }
    document.addEventListener('mousedown', onPointerDown)
    return () => document.removeEventListener('mousedown', onPointerDown)
  }, [open])

  const openPicker = async (parent = svnParent) => {
    const epoch = ++requestEpoch.current
    const anchor = triggerRef.current?.getBoundingClientRect()
    const tab = triggerRef.current?.closest('.uam-composer-workspace-tab')?.getBoundingClientRect()
    const gap = 6 + Math.max(0, tab && anchor ? anchor.top - tab.top : 0)
    setMenuGap(gap)
    if (anchor) setMenuMaxHeight(Math.max(120, Math.max(anchor.top - gap, window.innerHeight - anchor.bottom) - 14))
    setOpen(true)
    setLoading(true)
    setLoadError('')
    setSwitchError('')
    setQuery('')
    setCreating(false)
    setNewName('')
    setSvnSource('workingCopy')
    setSvnMessage('')
    setSvnMessageEdited(false)
    setHighlight(0)
    setSvnSelection(null)
    setSvnContext(null)
    setSvnLocations(null)
    setBranches([])
    const response = await sendToCEF<ListChatBranchesResponse>({ action: 'listChatBranches', payload: vcsType === 'svn' ? { chatId, vcsType: 'svn', svnParent: parent.trim() } : { chatId }, requestId: createRequestId('list-branches') })
    if (epoch !== requestEpoch.current) return
    setLoading(false)
    if (!response.ok || !response.data) {
      setLoadError(response.error || 'Branches could not be loaded.')
      return
    }
    if (response.data.vcsType !== vcsType) {
      setLoadError(vcsType === 'git'
        ? 'This Git snapshot cannot switch its SVN source. Open a chat in the SVN working copy to select a repository folder.'
        : 'The repository type changed. Refresh this chat before selecting a repository folder.')
      return
    }
    // Opened before a folder was known: discover the layout's branches folder (trunk is listed with it) straight away.
    const layoutBranches = response.data.svnBranchLocations?.branches
    if (vcsType === 'svn' && !parent.trim() && layoutBranches) {
      setSvnParent(layoutBranches)
      void openPicker(layoutBranches)
      return
    }
    // Git: native newest-commit order with other chats' checked-out worktree branches last. SVN keeps native discovery
    // order, newest last-changed revision first.
    const { sessions } = useAppStore.getState()
    const folderId = sessions.find((item) => item.id === chatId)?.folderId
    setBranches(response.data.vcsType === 'git'
      ? rankBranches(response.data.branches ?? [], chatWorktreeBranches(sessions, folderId, chatId))
      : response.data.branches ?? [])
    setVcsType(response.data.vcsType)
    setSvnContext(response.data.svnContext ?? null)
    setSvnLocations(response.data.svnBranchLocations ?? null)
    setSvnRefusal(response.data.svnSwitchRefusal ?? '')
    if (response.data.vcsType === 'svn') {
      setSvnPath(svnDisplayPath(response.data.svnContext))
      setSvnRevision(response.data.svnContext?.revision || '')
    }
  }

  const switchTo = async (name: string, create = false) => {
    if (busyRef.current || disabled || (vcsType === 'svn' && (!svnContext || !svnContext.parent))) return
    // Reselecting the checked-out branch withdraws a pending one, so only skip native when nothing is pending.
    // An SVN one is asked again: native finishes a switch that stopped part way, and otherwise has nothing to do.
    if (vcsType !== 'svn' && !create && !pendingBranch && branches.find((item) => (item.path || item.name) === name)?.current) {
      closeToTrigger()
      return
    }
    const hadDialogFocus = menuRef.current?.contains(document.activeElement) ?? false
    busyRef.current = true
    setBusy(true)
    setSwitchError('')
    finishSwitch(await (vcsType === 'svn'
      ? startSvnSwitch(chatId, displayedRevision, { branch: name, svnContext }, createRequestId('switch-branch'))
      : sendToCEF<SwitchBranchReply>({
        action: 'switchChatBranch',
        payload: create ? { chatId, branch: name, create: true } : { chatId, branch: name },
        requestId: createRequestId('switch-branch'),
      })), name, hadDialogFocus)
  }

  /** Focus is still where the switch left it: nowhere, in the picker, or on the Stop that goes away with the switch. */
  const focusInPicker = () => document.activeElement === document.body || document.activeElement === stopRef.current || Boolean(menuRef.current?.contains(document.activeElement))

  const finishSwitch = (response: CEFResponse<SwitchBranchReply>, name: string, hadDialogFocus: boolean) => {
    busyRef.current = false
    if (!mountedRef.current) return
    setBusy(false)
    const focusStillInPicker = focusInPicker()
    restoreFocusRef.current = (restoreFocusRef.current && focusStillInPicker) || document.activeElement === stopRef.current
    if (!response.ok) {
      // A stopped switch may have moved the working copy, and native refuses a context read before it.
      if (vcsType === 'svn' && menuRef.current) void openPicker()
      setSwitchError(response.error || 'Branch could not be switched.')
      return
    }
    // Return keyboard users when the focused dialog disappears, while preserving
    // focus deliberately moved elsewhere during the asynchronous switch.
    restoreFocusRef.current ||= hadDialogFocus && focusStillInPicker
    setOpen(false)
    if (response.data?.pending) return
    if (vcsType === 'svn') {
      setSvnPath(svnDisplayPath(response.data?.svnContext) || name)
      setSvnRevision(response.data?.branch || '')
      onSwitched(response.data?.branch || '', 'svn')
    }
    else onSwitched(response.data?.branch || name)
  }

  useEffect(() => {
    const running = busy ? runningSvnSwitch(chatId) : undefined
    if (running) void running.reply.then((response) => finishSwitch(response, '', false))
    // Only on arriving at the chat; a switch started here is followed where it starts.
  }, []) // eslint-disable-line react-hooks/exhaustive-deps

  // The source is asked each time (working copy by default) and the commit message is UAM's editable default.
  // A working copy of the repository root cannot be copied into its own branches folder, so only the main line is offered.
  const svnRootCopy = svnPath === '^/'
  const svnEffectiveSource: SvnBranchSource = svnRootCopy ? 'mainLine' : svnSource
  const svnDefaultMessage = svnBranchMessage(newName.trim(), svnEffectiveSource, svnPath, svnContext?.revision || svnRevision, svnLocations?.mainLine || '')
  const svnMessageValue = svnMessageEdited ? svnMessage : svnDefaultMessage

  /** Each creation starts from the working-copy default, an empty name and UAM's message. */
  const resetSvnCreate = () => {
    setNewName('')
    setSvnSource('workingCopy')
    setSvnMessage('')
    setSvnMessageEdited(false)
  }

  const closeSvnCreate = () => {
    resetSvnCreate()
    setCreating(false)
  }

  const createSvnBranch = async (name: string) => {
    const message = svnMessageValue.trim()
    if (busyRef.current || disabled || !svnContext || !svnLocations || !name || !message) return
    const hadDialogFocus = menuRef.current?.contains(document.activeElement) ?? false
    busyRef.current = true
    setBusy(true)
    setSwitchError('')
    const response = await startSvnSwitch(chatId, displayedRevision, { branch: name, create: true, svnContext, svnSource: svnEffectiveSource, svnMessage: message }, createRequestId('create-svn-branch'))
    busyRef.current = false
    if (!mountedRef.current) return
    setBusy(false)
    if (!response.ok) {
      // Reported through the shared notification system; the form keeps its values so the person can adjust and retry.
      reportAppFailure(`SVN branch ${name}: ${response.error || 'It could not be created. Try again.'}`, '')
      return
    }
    restoreFocusRef.current = (hadDialogFocus && focusInPicker()) || document.activeElement === stopRef.current
    setOpen(false)
    const created = `${svnLocations.branches}/${name}`
    reportAppNotice(`Created SVN branch ${created} and switched this working copy to it.`, 'success')
    setSvnPath(svnDisplayPath(response.data?.svnContext) || created)
    setSvnRevision(response.data?.branch || '')
    onSwitched(response.data?.branch || '', 'svn')
  }

  const chooseBranch = (choice: ChatBranch) => {
    if (busyRef.current || disabled || (vcsType === 'svn' && svnRefusal && !choice.current)) return
    if (vcsType === 'svn' && svnRefusal) closeToTrigger()
    else if (vcsType === 'svn') setSvnSelection(choice)
    else void switchTo(choice.path || choice.name)
  }

  const closeToTrigger = () => {
    restoreFocusRef.current = true
    setOpen(false)
  }

  /** A folder a shared SVN working copy cannot switch to: dimmed, never highlighted, skipped by the arrow keys. */
  const isRowDisabled = (item: ChatBranch) => vcsType === 'svn' && Boolean(svnRefusal) && !item.current

  const onSearchKeyDown = (event: KeyboardEvent<HTMLInputElement>) => {
    if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
      event.preventDefault()
      const step = event.key === 'ArrowDown' ? 1 : -1
      setHighlight((current) => {
        for (let next = current + step; next >= 0 && next < filtered.length; next += step) if (!isRowDisabled(filtered[next])) return next
        return current
      })
    } else if (event.key === 'Enter') {
      event.preventDefault()
      const choice = filtered[highlight]
      if (choice) chooseBranch(choice)
    }
  }

  const canCreate = !loading && (vcsType === 'git' ? !loadError : Boolean(svnContext && svnLocations) && !svnRefusal)

  const displayedRevision = svnRevision || branch
  /** A running SVN switch or creation; Git's are over before one could stop them. */
  const svnSwitching = busy && vcsType === 'svn'
  const pendingHint = pendingBranch ? `Created from ${branch} on first send. Select ${branch} to cancel.` : ''
  const triggerTitle = vcsType === 'svn' ? [`${svnPath || 'SVN'} r${displayedRevision}`, svnContextError].filter(Boolean).join(' · ') : pendingBranch ? `${pendingBranch}, created on first send (from ${branch})` : branch

  const trigger = (
    // ui: raw button kept — inline text-style branch trigger; Button would restyle it
    <button
      ref={triggerRef}
      type="button"
      disabled={busy && !disabled}
      aria-disabled={disabled || undefined}
      aria-describedby={disabled ? `${dialogId}-disabled-reason` : undefined}
      aria-label={vcsType === 'svn' ? `Switch SVN folder, current ${svnPath ? `${svnPath} ` : ''}revision ${displayedRevision}${svnContextError ? `. ${svnContextError}` : ''}` : pendingBranch ? `Switch branch, ${pendingBranch} pending, created from ${branch} on first message` : `Switch branch, current ${branch}`}
      aria-haspopup="dialog"
      aria-expanded={open}
      aria-controls={open ? dialogId : undefined}
      onClick={() => { if (disabled) return; if (open) setOpen(false); else void openPicker() }}
      onBlur={(event) => {
        const next = event.relatedTarget as Node | null
        if (open && next && !document.getElementById(dialogId)?.contains(next) && !event.currentTarget.contains(next)) setOpen(false)
      }}
      className={displayOnly
        ? 'inline-flex min-w-0 items-center gap-1 truncate rounded-sm text-xs opacity-50'
        // Busy (disabled but switchable) keeps its padding so the row width holds, and greys like every other blocked state.
        : disabled ? 'inline-flex min-w-0 items-center gap-1 truncate rounded-sm px-1 text-xs opacity-50'
        : 'inline-flex min-w-0 items-center gap-1 truncate rounded-sm px-1 text-xs hover:bg-[var(--surface-up)] disabled:opacity-50'}
      style={{ color: 'inherit', cursor: disabled ? 'default' : 'pointer' }}
    >
      {svnSwitching ? <LoaderCircle size={12} className="animate-spin" aria-hidden /> : pendingBranch && vcsType !== 'svn' ? <GitBranchPlus size={12} aria-hidden /> : !(displayOnly && vcsType === 'svn') && <GitBranch size={12} aria-hidden />}
      <span className="truncate font-mono">{vcsType === 'svn' ? `${svnPath || 'SVN'} r${displayedRevision}` : pendingBranch || branch}</span>
    </button>
  )

  return (
    <>
      <Tooltip label={disabled ? [triggerTitle, disabledReason].filter(Boolean).join(' — ') : triggerTitle}>
        <span className="inline-flex min-w-0">{trigger}</span>
      </Tooltip>
      {disabled && <span id={`${dialogId}-disabled-reason`} hidden>{disabledReason}</span>}
      {!open && svnSwitching && <IconButton ref={stopRef} size="sm" style={{ flexShrink: 0 }} icon={<Square size={11} aria-hidden />} label="Stop switching SVN folder" onClick={() => stopSvnSwitch(chatId)} />}
      {!open && switchError && <Tooltip label={switchError}>
        <span role="alert" aria-label="Branch switch needs attention" tabIndex={0} className="ml-1 inline-flex shrink-0 rounded-sm" style={{ color: 'var(--error)', cursor: 'help' }}>
          <AlertTriangle size={14} aria-hidden />
          <span className="sr-only">{switchError}</span>
        </span>
      </Tooltip>}
      {open && (
        <ViewportMenu
          id={dialogId}
          ref={menuRef}
          anchorRef={triggerRef}
          side="top"
          gap={menuGap}
          role="dialog"
          aria-label={vcsType === 'svn' ? 'Switch SVN folder' : 'Switch branch'}
          aria-describedby={pendingBranch ? `${dialogId}-pending-hint` : undefined}
          onKeyDown={(event) => {
            if (event.key !== 'Escape') return
            if (svnSelection && !busy) { event.stopPropagation(); setSvnSelection(null); searchRef.current?.focus(); return }
            event.stopPropagation()
            closeToTrigger()
          }}
          onBlur={(event) => {
            // Tab past the last control closes the picker instead of leaving it open behind focus.
            const next = event.relatedTarget as Node | null
            if (next && !event.currentTarget.contains(next) && !triggerRef.current?.contains(next)) setOpen(false)
          }}
          style={{ width: 280, maxHeight: menuMaxHeight }}
        >
          {loading ? (
            <div className="flex items-center gap-2 px-2 py-2 text-xs" style={{ color: 'var(--text-3)' }} role="status">
              <LoaderCircle size={14} className="animate-spin" aria-hidden />
              {vcsType === 'svn' ? 'Loading SVN folders' : 'Loading branches'}
            </div>
          ) : loadError && vcsType !== 'svn' ? (
            <div className="max-h-24 overflow-y-auto px-2 py-2"><FieldError>{loadError}</FieldError></div>
          ) : (
            <>
              {vcsType === 'svn' && <div className="space-y-2 px-2 py-2 text-xs" style={{ color: 'var(--text-2)' }}>
                <label className="block">SVN repository folder
                  <input ref={svnParentRef} aria-label="SVN repository folder" placeholder="^/project/lines" value={svnParent} disabled={busy}
                    onChange={(event) => { ++requestEpoch.current; setSvnParent(event.target.value); setSvnContext(null); setBranches([]); setSvnSelection(null); setSwitchError('') }}
                    onKeyDown={(event) => { if (event.key === 'Enter' && svnParent.trim()) { event.preventDefault(); void openPicker() } }}
                    className="mt-1 w-full rounded-sm bg-transparent px-2 py-1 font-mono outline-none" style={{ border: '1px solid var(--border-bright)', color: 'var(--text)' }} />
                </label>
                <Button size="sm" variant="secondary" disabled={!svnParent.trim() || busy} onClick={() => void openPicker()}>Discover folders</Button>
                <FieldError>{loadError}</FieldError>
                {svnPath && <div className="break-all font-mono">Current: {svnPath}</div>}
                {svnRefusal && <p id={`${dialogId}-svn-refusal`} style={{ color: 'var(--text-3)' }}>{svnRefusal}</p>}
              </div>}
              {(vcsType !== 'svn' || Boolean(svnContext?.parent)) && <>
              <div className="flex items-center gap-2 px-2 py-1" style={{ borderBottom: '1px solid var(--border)' }}>
                <Search size={14} aria-hidden style={{ color: 'var(--text-3)' }} />
                <input
                  ref={searchRef}
                  type="text"
                  role="combobox"
                  aria-expanded
                  aria-controls={listboxId}
                  aria-activedescendant={filtered[highlight] ? `${listboxId}-${highlight}` : undefined}
                  aria-label={vcsType === 'svn' ? 'Search SVN folders' : 'Search branches'}
                  placeholder={vcsType === 'svn' ? 'Search SVN folders' : 'Search branches'}
                  value={query}
                  onChange={(event) => { setQuery(event.target.value); setHighlight(0); setSvnSelection(null) }}
                  onKeyDown={onSearchKeyDown}
                  className="min-w-0 flex-1 bg-transparent py-1.5 text-base outline-none"
                  style={{ color: 'var(--text)' }}
                />
              </div>
              <div ref={listRef} id={listboxId} role="listbox" aria-label={vcsType === 'svn' ? 'SVN folders' : 'Local branches'} className="overflow-y-auto" style={{ maxHeight: 240 }}>
                {filtered.length === 0 && (
                  <div className="px-2 py-2 text-xs" style={{ color: 'var(--text-3)' }}>
                    {vcsType === 'svn' ? branches.length === 0 ? 'No child directories' : 'No folders match' : branches.length === 0 ? 'No local branches' : 'No branches match'}
                  </div>
                )}
                {filtered.map((item, index) => {
                  const rowDisabled = isRowDisabled(item)
                  const active = index === highlight && !rowDisabled
                  return (
                    <RowButton
                      key={`${item.remote ? 'remote' : 'local'}:${item.name}`}
                      id={`${listboxId}-${index}`}
                      type="button"
                      role="option"
                      tabIndex={-1}
                      aria-selected={active}
                      aria-disabled={rowDisabled || undefined}
                      aria-checked={item.current}
                      aria-describedby={vcsType === 'svn' && svnRefusal && !item.current ? `${dialogId}-svn-refusal` : undefined}
                      disabled={busy || rowDisabled}
                      onMouseEnter={() => { if (!rowDisabled) setHighlight(index) }}
                      onClick={() => chooseBranch(item)}
                      className="flex w-full items-center gap-2 rounded-md px-2 py-1.5 text-left text-base transition-colors disabled:cursor-default disabled:opacity-50"
                      style={{ background: active ? 'var(--surface-up)' : 'transparent', color: 'var(--text)' }}
                    >
                      <span className="flex w-3.5 shrink-0 justify-center" aria-hidden>
                        {item.current && <Check size={14} style={{ color: 'var(--accent)' }} />}
                      </span>
                      <span className="min-w-0 flex-1 truncate font-mono text-xs">{item.name}</span>
                      {item.remote && <span className="shrink-0 text-xs" style={{ color: 'var(--text-3)' }}>remote</span>}
                      {item.revision && <Badge className="shrink-0">r{item.revision}</Badge>}
                    </RowButton>
                  )
                })}
              </div>
              </>}
              {svnSelection && <div className="animate-fade-in space-y-2 border-t px-2 py-2 text-xs" style={{ borderColor: 'var(--border)', color: 'var(--text-2)' }}>
                <p>{svnSelection.current ? 'This working copy is already on ' : 'Switch this working copy to '}<span className="break-all font-mono">{svnSelection.path || svnSelection.name}</span>{svnSelection.current ? '. Switch again to finish a switch that stopped part way.' : '? Existing local changes must be resolved first.'}</p>
                <Button ref={svnConfirmRef} size="sm" variant="secondary" loading={busy} disabled={busy || !svnContext?.parent} onClick={() => void switchTo(svnSelection.path || svnSelection.name)}>Switch folder</Button>
                <Button size="sm" variant="ghost" onClick={() => { if (busy) { stopSvnSwitch(chatId); return } setSvnSelection(null); searchRef.current?.focus() }}>{busy ? 'Stop' : 'Cancel'}</Button>
              </div>}
              {canCreate && (
                <div className="mt-1 border-t pt-1" style={{ borderColor: 'var(--border)' }}>
                  {creating && vcsType === 'svn' && svnLocations ? (
                    <div
                      className="space-y-2 px-2 py-2 text-xs"
                      style={{ color: 'var(--text-2)' }}
                      onKeyDown={(event) => { if (event.key === 'Escape' && !busy) { event.stopPropagation(); closeSvnCreate() } }}
                    >
                      <label className="block">New SVN branch name
                        <input
                          type="text"
                          autoFocus
                          placeholder="new-branch-name"
                          value={newName}
                          disabled={busy}
                          onChange={(event) => setNewName(event.target.value)}
                          onKeyDown={(event) => { if (event.key === 'Enter' && newName.trim() && svnMessageValue.trim()) { event.preventDefault(); void createSvnBranch(newName.trim()) } }}
                          className="uam-field mt-1 block w-full font-mono"
                        />
                      </label>
                      <SegmentedControl<SvnBranchSource>
                        aria-label="Copy the new branch from"
                        value={svnEffectiveSource}
                        disabled={busy}
                        onChange={setSvnSource}
                        options={[
                          { value: 'workingCopy', label: 'Working copy', disabled: svnRootCopy, tooltip: svnRootCopy ? 'The repository root cannot be copied into its own branches folder.' : `${readableSvnPath(svnPath) || 'This working copy'} at r${svnContext?.revision || svnRevision}` },
                          { value: 'mainLine', label: mainLineLabel(svnLocations.mainLine), tooltip: `${svnLocations.mainLine} at its newest revision` },
                        ]}
                      />
                      <p className="break-all" id={`${dialogId}-svn-create-hint`}>
                        Copies {svnEffectiveSource === 'mainLine' ? <span className="font-mono">{svnLocations.mainLine}</span> : <span className="font-mono">{readableSvnPath(svnPath) || 'the working copy'} r{svnContext?.revision || svnRevision}</span>} to <span className="font-mono">{svnLocations.branches}/{newName.trim() || '…'}</span> in one commit, then switches this working copy to it.
                      </p>
                      <label className="block">Commit message
                        <input
                          type="text"
                          value={svnMessageValue}
                          disabled={busy}
                          onChange={(event) => { setSvnMessageEdited(true); setSvnMessage(event.target.value) }}
                          onKeyDown={(event) => { if (event.key === 'Enter' && newName.trim() && svnMessageValue.trim()) { event.preventDefault(); void createSvnBranch(newName.trim()) } }}
                          className="uam-field mt-1 block w-full"
                        />
                      </label>
                      <div className="flex items-center gap-2">
                        <Button size="sm" variant="secondary" aria-describedby={`${dialogId}-svn-create-hint`} disabled={!newName.trim() || !svnMessageValue.trim() || busy} loading={busy} onClick={() => void createSvnBranch(newName.trim())}>Create and switch</Button>
                        <Button size="sm" variant="ghost" onClick={() => { if (busy) stopSvnSwitch(chatId); else closeSvnCreate() }}>{busy ? 'Stop' : 'Cancel'}</Button>
                      </div>
                    </div>
                  ) : creating ? (
                    <div className="flex items-center gap-2 px-1 py-1">
                      <input
                        type="text"
                        autoFocus
                        aria-label="New branch name"
                        placeholder="new-branch-name"
                        value={newName}
                        onChange={(event) => setNewName(event.target.value)}
                        onKeyDown={(event) => {
                          if (event.key === 'Enter' && newName.trim()) { event.preventDefault(); void switchTo(newName.trim(), true) }
                          if (event.key === 'Escape') { event.stopPropagation(); setCreating(false) }
                        }}
                        className="min-w-0 flex-1 rounded-sm bg-transparent px-2 py-1 font-mono text-xs outline-none"
                        style={{ border: '1px solid var(--border-bright)', color: 'var(--text)' }}
                      />
                      <Button size="sm" variant="secondary" disabled={!newName.trim() || busy} loading={busy} onClick={() => void switchTo(newName.trim(), true)}>Create</Button>
                    </div>
                  ) : (
                    <>
                      <RowButton type="button" disabled={busy} onClick={() => { if (vcsType === 'svn') resetSvnCreate(); setCreating(true) }} className="flex w-full items-center gap-2 rounded-md px-2 py-1.5 text-left text-base disabled:opacity-50" style={{ color: 'var(--text-2)' }}>
                        <Plus size={14} aria-hidden />
                        {vcsType === 'svn' ? 'Create SVN branch…' : 'Create branch from current…'}
                      </RowButton>
                      {pendingBranch && vcsType !== 'svn' && <div id={`${dialogId}-pending-hint`} className="break-words pb-1 pl-[30px] pr-2" style={{ color: 'var(--text-2)', fontSize: 'var(--fs-sm)' }}>{pendingHint}</div>}
                    </>
                  )}
                </div>
              )}
            </>
          )}
          {switchError && (
            <div className="animate-fade-in mt-1 max-h-24 overflow-y-auto px-2 py-1"><FieldError>{switchError}</FieldError></div>
          )}
        </ViewportMenu>
      )}
    </>
  )
}
