import { sessionById } from '../../utils/sessionIndex'
import { Fragment, useCallback, useEffect, useId, useMemo, useRef, useState, type ReactNode, type RefObject } from 'react'
import { ArrowDownToLine, ArrowUpFromLine, Ban, CheckCircle2, ChevronRight, Circle, ExternalLink, FileCheck2, FolderGit2, FolderOpen, GitBranch, GitCommitHorizontal, GitMerge, Globe, History, LoaderCircle, MessageSquareDiff, RefreshCw, Sparkles, Undo2, Download, X } from 'lucide-react'
import { useAppStore, type VcsChangedFile, type VcsCommitStatus, type VcsType } from '../../store/useAppStore'
import type { SvnMirrorCommit, SvnMirrorState, VcsMergeSource, VcsOpenInAction, VcsResolveChoice, VcsUpdateResult } from '../../store/cpp/types'
import { createRequestId } from '../../ipc/cefBridge'
import { VcsFollowChoice, useVcsFollowKey } from '../shared/VcsFollowChoice'
import { Button, ConfirmDialog, Dialog, Disclosure, IconButton, MenuItem, MenuSelect, Notice, Presence, RowButton, SectionHeader, Tab, Tabs, Tooltip, ViewportMenu, usePresence } from '../ui'
import { CopyTextButton } from '../chat/StatusHelpers'
import { RepositoryDiffDialog } from '../shared/RepositoryDiffDialog'
import { MERGE_TRACKING_LABEL, MERGE_TRACKING_NAME, MERGE_TRACKING_PROPERTY, MERGE_TRACKING_STAT, MERGE_TRACKING_TOOLTIP, MergeTrackingMark, isSvnMergeTrackingRow } from '../shared/svnMergeTracking'
import { RecordedChatEdits } from './RecordedChatEdits'
import { VcsHistory } from './VcsHistory'
import { CODEX_ENABLED, VCS_ADAPTERS_ENABLED } from '../../config/buildFeatures'
import { firstSentence, reportAppFailure } from '../../utils/appFailure'
import { VcsSystemStoppedError } from '../../utils/vcsSystemStopped'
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

const NO_REPOSITORY_WARNING = 'No Git or SVN repository detected for this workspace.'

function emptyStatus(workspaceDirectory = ''): VcsCommitStatus {
  return {
    available: false,
    vcsTypes: [],
    activeVcsType: 'git',
    workspaceDirectory,
    branchOrRevision: '',
    changedFiles: [],
    lineStatsReady: true,
    warning: NO_REPOSITORY_WARNING,
    error: '',
  }
}

/** A stopped external system is a failure: each line's first sentence is the message, any next step the detail. */
function reportSystemNotices(lines: string[]) {
  for (const line of lines) { const { message, detail } = firstSentence(line); reportAppFailure(message, detail) }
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

const EXTERNAL_REASON = 'From svn:externals. Commit it from its own checkout.'

/** An edited or missing file external is listed in this working copy, but still belongs to another place in the repository. */
function isExternalRow(vcsType: VcsType, file: VcsChangedFile): boolean {
  return file.external === true || (vcsType === 'svn' && file.status.charAt(4) === 'X')
}

/** Files and folders named apart, such as `2 files and 1 folder`; `prefix` goes before the first noun. */
function countLabel(files: VcsChangedFile[], prefix = ''): string {
  // Git lists a nested repository with a trailing slash.
  const folders = files.filter((file) => file.folder || file.wholeFolder || file.path.endsWith('/')).length
  const parts = [[files.length - folders, 'file'], [folders, 'folder']].filter(([count], index) => count !== 0 || (index === 0 && files.length === 0))
  return parts.map(([count, noun], index) => `${count} ${index === 0 ? prefix : ''}${noun}${count === 1 ? '' : 's'}`).join(' and ')
}

/** Why each path that cannot be ticked for a commit cannot be, by path: a conflict, an SVN external, or a row SVN commits only
 * together with one of those or with something outside this workspace. */
function commitBlocks(status: VcsCommitStatus): Map<string, string> {
  const blocks = new Map<string, string>()
  const listed = new Set(status.changedFiles.map((file) => file.path))
  for (const file of status.changedFiles) {
    if (rowConflict(status.activeVcsType, file.status)) blocks.set(file.path, 'Resolve this conflict before committing.')
    else if (isExternalRow(status.activeVcsType, file)) blocks.set(file.path, EXTERNAL_REASON)
    else if (file.commitBlocked) blocks.set(file.path, file.commitBlocked)
  }
  for (let size = -1; size !== blocks.size;) {
    size = blocks.size
    for (const file of status.changedFiles) {
      const missing = blocks.has(file.path) ? undefined : file.commitWith?.find((path) => !listed.has(path) || blocks.has(path))
      if (missing !== undefined) blocks.set(file.path, `SVN commits this together with ${missing}, which cannot be committed here.`)
    }
  }
  return blocks
}

/** `path` and every row that has to be ticked with it, or, when unticking, every row that cannot stay ticked without it. */
function linkedPaths(files: VcsChangedFile[], path: string, unticking: boolean): Set<string> {
  const linked = new Set([path])
  const byPath = new Map(files.map((file) => [file.path, file]))
  const dependents = new Map<string, string[]>()
  if (unticking) for (const file of files) for (const other of file.commitWith ?? []) dependents.set(other, [...dependents.get(other) ?? [], file.path])
  // A Set also visits what is added while it is iterated.
  for (const current of linked) for (const other of (unticking ? dependents.get(current) : byPath.get(current)?.commitWith) ?? []) linked.add(other)
  return linked
}

/** The ticked paths a fresh read still lists and lets be committed, each with everything it now has to be committed with. */
function stillCommittable(paths: string[], status: VcsCommitStatus): string[] {
  const blocks = commitBlocks(status)
  const listed = new Set(status.changedFiles.map((file) => file.path))
  let kept = paths.filter((path) => listed.has(path) && !blocks.has(path))
  for (let size = -1; size !== kept.length;) {
    size = kept.length
    const ticked = new Set(kept)
    const incomplete = new Set(status.changedFiles.filter((file) => file.commitWith?.some((other) => !ticked.has(other))).map((file) => file.path))
    kept = kept.filter((path) => !incomplete.has(path))
  }
  return kept
}

/** How the commit confirmation names what happens to a folder SVN takes whole. */
function wholeFolderAction(status: string): string {
  return status.charAt(0) === 'D' ? 'deleted' : status.charAt(3) === '+' ? 'copied or moved' : 'replaced'
}

/** The branch merge dialog: choosing what to merge into the current branch, confirming an abort of the merge in progress, or
 * (SVN) confirming the merge's commit to the server. SVN offers sources with their state and requires a Preview first. */
type MergeDialog = {
  chatId: string
  vcsType: VcsType
  mode: 'merge' | 'abort' | 'commit'
  branches: string[]
  loading: boolean
  branch: string
  busy: boolean
  error: string
  target?: string
  sources?: VcsMergeSource[]
  preview?: { branch: string; revision: string; rows: { action: string; path: string }[]; conflicts: boolean; revisionsLeft: boolean }
  /** SVN: native refused this working copy before listing sources (a tag, a subfolder, unreadable merge tracking, …). */
  refused?: string
}

/** A `^/branches/x` location in the repository-path form merge dialogs use (`/branches/x`), so every title reads alike. */
function repositoryPath(location: string): string {
  return location.startsWith('^/') ? location.slice(1) : location
}

/** Where `text` names `path` as a whole path, or -1: `/branches/feature` inside `/branches/feature-2` does not count. A
 * mention ends at the text's end, a space, a colon or comma, or a sentence-ending full stop. */
export function pathMention(text: string, path: string): number {
  if (!path) return -1
  for (let at = text.indexOf(path); at >= 0; at = text.indexOf(path, at + 1)) {
    const before = at === 0 ? ' ' : text[at - 1]
    const after = text.slice(at + path.length)
    if (/[\s(]/.test(before) && (after === '' || /^[\s:,]/.test(after) || /^\.(\s|$)/.test(after))) return at
  }
  return -1
}

/** A blocked source's reason, naming its path once: native's reasons mostly name it already. The path moves to
 * the next line whole, so it reads as one name, and wraps inside itself only when it is wider than the notice. */
function BlockedSourceReason({ source }: { source: VcsMergeSource }) {
  const path = <span className="inline-block max-w-full">{source.path}</span>
  const at = pathMention(source.blocked, source.path)
  if (at < 0) return <>{path}: {source.blocked}</>
  return <>{source.blocked.slice(0, at)}{path}{source.blocked.slice(at + source.path.length)}</>
}

/** How a merge preview names a path: the working copy's root only ever changes its merge tracking. */
function previewPathLabel(path: string): string {
  return path === '.' ? '. (svn:mergeinfo)' : path
}

/** What is known about an SVN merge waiting to be committed; neither Abort merge nor Commit merge needs it after a restart. */
interface SvnMergeInProgress {
  reintegrate: boolean
  source: string
  /** Paths svn left out of the merge. */
  skipped: string[]
  /** The source has later revisions this merge stopped before, because of its conflicts. */
  revisionsLeft: boolean
  /** Its commit was refused until an update. */
  updateNeeded: boolean
  /** The commit summary and description as last shown, so leaving the chat does not lose them. */
  title: string
  description: string
  /** The summary UAM itself filled in for it; empty when the person's own was kept. */
  offeredTitle: string
}

/** Merges in progress for this app run, by working copy: chats that share one see the same merge. */
const svnMergesInProgress = new Map<string, SvnMergeInProgress>()

function workingCopyKey(executionHostId: string | undefined, directory: string): string {
  return `${executionHostId || 'local'}\n${directory}`
}

/** The revision range an `svn merge` reports (`--- Merging r3 through r5 into '.':`), as `r3:r5`; empty when it names none. */
export function svnMergedRange(output: string): string {
  const numbers = [...output.matchAll(/^--- Merging r(\d+)(?: through r(\d+))? into/gm)].flatMap((match) => [Number(match[1]), Number(match[2] ?? match[1])])
  if (numbers.length === 0) return ''
  const low = Math.min(...numbers), high = Math.max(...numbers)
  return low === high ? `r${low}` : `r${low}:r${high}`
}

function svnSourceLabel(source: VcsMergeSource): string {
  // Non-breaking spaces keep the count together when a long path wraps the label.
  const count = `${source.eligible}\u00a0revision${source.eligible === 1 ? '' : 's'}`
  return source.reintegrate ? `Reintegrate ${source.path} (${count})` : `Catch up from ${source.path} (${count})`
}

const PREVIEW_ROWS_SHOWN = 50

/** A row that must be resolved before it can be committed: an SVN conflict, or a path a Git merge left unmerged. */
function rowConflict(vcsType: VcsType, status: string): { content: boolean; tree: boolean } | null {
  return vcsType === 'git' ? (GIT_UNMERGED.has(status.trim()) ? { content: true, tree: false } : null) : svnConflict(vcsType, status)
}

const GIT_CONFLICT_TOOLTIP = 'Git could not merge this file. Resolve the conflict and stage it (git add), then commit the merge, or abort the merge.'

const CONFLICT_TOOLTIP = 'SVN could not merge the update into your changes here. Resolve the conflict before committing; the copies SVN left beside it (.mine, .rN, .prej) are hidden and cannot be committed.'

const BLOCKED_TOOLTIP = 'An update brought in an item with this name, but you already had one here that SVN did not track. Choose which version to keep before committing.'

type ConflictKind = 'text' | 'property' | 'tree' | 'blocked'

/** A text conflict (first column) takes whole-file wording; a property-only one (second) and a tree conflict (seventh) their own. */
function conflictKind(conflict: { content: boolean; tree: boolean }, { status, blocksIncoming }: VcsChangedFile): ConflictKind {
  return blocksIncoming ? 'blocked' : status.charAt(0) === 'C' ? 'text' : conflict.content ? 'property' : 'tree'
}

/** What each `svn resolve --accept` choice does, worded per conflict kind for its menu line and confirmation. A tree conflict accepts only `working`, and one where
 * an update met an untracked item only the other two: left as it is, the next commit would delete the repository's item. */
const RESOLVE_CHOICES: { accept: VcsResolveChoice; label: string; tone: 'primary' | 'danger'; icon: ReactNode; detail: Record<ConflictKind, string>; confirm: Record<ConflictKind, string> }[] = [
  {
    accept: 'working', label: 'Mark resolved', tone: 'primary', icon: <FileCheck2 size={14} aria-hidden />,
    detail: { text: 'Keep the file as it is now', property: 'Keep the properties as they are now', tree: 'Keep the working copy as it is now', blocked: '' },
    confirm: {
      text: 'Keeps the file exactly as it is now and marks the conflict resolved. Remove any conflict markers (<<<<<<<) first, or they will be committed.',
      property: 'Keeps the properties exactly as they are now and marks the conflict resolved. Check the rejected changes in the .prej file first.',
      tree: 'Keeps the working copy exactly as it is now and marks the tree conflict resolved. Check that the files are where you want them first.',
      blocked: '',
    },
  },
  {
    accept: 'theirs-full', label: 'Use the repository version', tone: 'danger', icon: <Download size={14} aria-hidden />,
    detail: { text: 'Discards your local changes to this file', property: 'Discards your local property changes', tree: '', blocked: 'Keeps yours beside it as .local' },
    confirm: {
      text: 'Replaces the whole file with the version from the repository. Your local changes to this file are lost.',
      property: 'Takes the properties from the repository. Your local property changes are lost.',
      tree: '',
      blocked: 'Puts the item from the repository here. Yours is renamed with .local at the end of its name and stays beside it, not tracked by SVN.',
    },
  },
  {
    accept: 'mine-full', label: 'Keep my version', tone: 'danger', icon: <Undo2 size={14} aria-hidden />,
    detail: { text: 'Discards the incoming changes to this file', property: 'Discards the incoming property changes', tree: '', blocked: 'As a change to the repository version' },
    confirm: {
      text: 'Keeps your local version of the whole file and discards the incoming changes to it. Committing this file afterwards undoes them in the repository.',
      property: 'Keeps your local properties and discards the incoming property changes. Committing afterwards undoes them in the repository.',
      tree: '',
      blocked: 'Keeps what you have here as a local change to the item from the repository. Nothing reaches the repository until you commit; review the difference first.',
    },
  },
]

/** Closes an open menu on a press outside it; a press on its own button is left to that button. */
function useOutsidePress(open: boolean, triggerRef: RefObject<HTMLElement>, onClose: () => void) {
  const onCloseRef = useRef(onClose)
  onCloseRef.current = onClose
  useEffect(() => {
    if (!open) return
    const onMouseDown = (event: MouseEvent) => {
      if (event.target instanceof Element && (event.target.closest('[data-viewport-menu]') || triggerRef.current?.contains(event.target))) return
      onCloseRef.current()
    }
    document.addEventListener('mousedown', onMouseDown)
    return () => document.removeEventListener('mousedown', onMouseDown)
  }, [open, triggerRef])
}

/** Red is for a choice that loses something; with an untracked item in the way, either choice keeps both versions. */
function resolveTone(choice: (typeof RESOLVE_CHOICES)[number] | undefined, kind: ConflictKind | undefined): 'primary' | 'danger' {
  return choice && kind !== 'blocked' ? choice.tone : 'primary'
}

/** Resolve menu for one conflicted row; the panel owns the confirmation so it outlives the menu. */
function ConflictActions({ file, kind, disabledReason, onChoose }: { file: VcsChangedFile; kind: ConflictKind; disabledReason: string; onChoose: (accept: VcsResolveChoice) => void }) {
  const [open, setOpen] = useState(false)
  const triggerRef = useRef<HTMLButtonElement>(null)
  const presence = usePresence(open)
  useOutsidePress(open, triggerRef, () => setOpen(false))
  const name = file.path.split(/[\\/]/).pop() || file.path
  const menuId = useId()
  const choices = RESOLVE_CHOICES.filter((choice) => choice.detail[kind])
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
        style={{ minWidth: 240 }}
      >
        {choices.map((choice) => (
          <MenuItem
            key={choice.accept}
            icon={choice.icon}
            label={choice.label}
            detail={choice.detail[kind]}
            detailLayout="stacked"
            danger={resolveTone(choice, kind) === 'danger'}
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
function OpenInActions({ chatId, vcsType, systemId: adapterId = '', onSystemFailure, onError }: { chatId: string; vcsType: VcsType; systemId?: string; onSystemFailure?: (reason: unknown) => boolean; onError: (message: string) => void }) {
  const getVcsOpenIn = useAppStore((s) => s.getVcsOpenIn)
  const openVcsSystemAction = useAppStore((s) => s.openVcsSystemAction)
  const openSessionWorkspace = useAppStore((s) => s.openSessionWorkspace)
  const [open, setOpen] = useState(false)
  const [actions, setActions] = useState<VcsOpenInAction[] | null>(null)
  // The menu opens leftwards from the button, so it may use only the panel's width to the button's left.
  const [maxWidth, setMaxWidth] = useState(420)
  const latestRequestRef = useRef(0)
  const menuRef = useRef<HTMLDivElement>(null)
  const placeholderFocusedRef = useRef(false)
  const triggerRef = useRef<HTMLButtonElement>(null)
  const presence = usePresence(open)
  useOutsidePress(open, triggerRef, () => setOpen(false))
  const menuId = useId()
  const toggle = () => {
    if (open) { setOpen(false); return }
    const request = ++latestRequestRef.current
    const button = triggerRef.current?.getBoundingClientRect()
    const panel = triggerRef.current?.closest('aside')?.getBoundingClientRect()
    setMaxWidth(button && panel && panel.width > 0 ? Math.max(160, Math.min(420, button.right - panel.left - 8)) : 420)
    setActions(null)
    setOpen(true)
    const reading = adapterId ? getVcsOpenIn(chatId, vcsType, adapterId) : getVcsOpenIn(chatId, vcsType)
    reading.then(
      (read) => {
        if (latestRequestRef.current !== request) return
        placeholderFocusedRef.current = menuRef.current?.contains(document.activeElement) ?? false
        setActions(read)
      },
      (error: unknown) => {
        const reported = onSystemFailure?.(error)
        if (latestRequestRef.current !== request) return
        setOpen(false)
        if (!reported) onError(error instanceof Error && error.message ? error.message : 'Failed to read where this repository can be opened.')
      })
  }
  // The actions replace the "Reading…" row that held focus; without this the arrow keys and Escape would stop working.
  useEffect(() => {
    if (!actions || !placeholderFocusedRef.current) return
    placeholderFocusedRef.current = false
    const items = [...menuRef.current?.querySelectorAll<HTMLElement>('[role="menuitem"]') ?? []]
    ;(items.find((item) => item.getAttribute('aria-disabled') !== 'true') ?? items[0])?.focus()
  }, [actions])
  const choose = (action: VcsOpenInAction) => {
    setOpen(false)
    triggerRef.current?.focus()
    // An external system's own file action is checked and revealed natively, never opened.
    if (VCS_ADAPTERS_ENABLED && adapterId && action.systemActionId && action.id === 'reveal') void openVcsSystemAction(chatId, adapterId, action.systemActionId).then((result) => { if (!result.ok) onError(result.error) }, onSystemFailure)
    else if (action.id === 'browser') window.open(action.url, '_blank', 'noopener')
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
        ref={menuRef}
        anchorRef={triggerRef}
        align="end"
        id={menuId}
        role="menu"
        aria-label="Open in"
        aria-busy={actions === null || undefined}
        data-state={presence.closing ? 'closed' : 'open'}
        onRequestClose={() => setOpen(false)}
        style={{ minWidth: Math.min(220, maxWidth), maxWidth }}
      >
        {actions === null
          ? <MenuItem icon={<LoaderCircle size={14} aria-hidden className="animate-spin motion-reduce:animate-none" />} label="Reading the repository…" disabled />
          : actions.map((action) => (
            <MenuItem
              key={action.systemActionId || action.id}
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

/** Files listed under each commit in the Publish dialog before the rest are summarised. */

function commitCount(count: number): string {
  return `${count} commit${count === 1 ? '' : 's'}`
}

/** `r5`, or `r5 to r7` / `r12-r14` for a range, from revision numbers in any order. */
function revisionSpan(revisions: number[], joiner: string): string {
  const low = Math.min(...revisions), high = Math.max(...revisions)
  return low === high ? `r${low}` : `r${low}${joiner}r${high}`
}

/** The person's Publish confirmation: the commits it lists are exactly the ones sent, and confirming it is the approval. */
type PublishDialog = { chatId: string; svnPath: string; commits: SvnMirrorCommit[]; changed: boolean; busy: boolean }

/** Updates still running, by chat: the panel is per selected chat, but an update outlives a switch to another chat. */
const updatesInFlight = new Map<string, { requestId: string; vcsType: VcsType; result: Promise<VcsUpdateResult> }>()

export function VcsCommitPanel() {
  const mirrorRebaseLineId = useId()
  const gitEnabled = useAppStore((s) => s.gitEnabled)
  const svnEnabled = useAppStore((s) => s.svnEnabled)
  const activeSessionId = useAppStore((s) => s.activeSessionId)
  const session = useAppStore((s) => sessionById(s.sessions, s.activeSessionId) ?? null)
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
  const getSvnMirrorState = useAppStore((s) => s.getSvnMirrorState)
  const pullSvnMirror = useAppStore((s) => s.pullSvnMirror)
  const publishSvnMirror = useAppStore((s) => s.publishSvnMirror)
  // Set only for a chat in SVN-through-Git mode; every other chat shows no SVN row.
  const [mirror, setMirror] = useState<SvnMirrorState | null>(null)
  const [mirrorAction, setMirrorAction] = useState<'pull' | 'publish' | null>(null)
  const [publish, setPublish] = useState<PublishDialog | null>(null)
  const latestMirrorStateRef = useRef(0)
  // By chat and workspace: another chat's reads never make this one's reply look old.
  const mirrorKey = JSON.stringify([activeSessionId, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId])
  const mirrorKeyRef = useRef(mirrorKey)
  mirrorKeyRef.current = mirrorKey
  const appliedMirrorStateRef = useRef(new Map<string, number>())
  const latestMirrorActionRef = useRef(0)
  // Cancel takes focus first, as in the other confirmations, so Enter never publishes by accident.
  const publishCancelRef = useRef<HTMLButtonElement>(null)
  const [diffSelection, setDiffSelection] = useState<{ file: VcsChangedFile; chatId: string; workspaceDirectory: string | undefined; workspaceWorktreeDirectory: string | undefined; executionHostId: string | undefined } | null>(null)
  const [reviewScope, setReviewScope] = useState<'workspace' | 'recorded' | 'history'>('workspace')
  const [readStatus, setStatus] = useState<VcsCommitStatus>(() => emptyStatus(session?.workspaceDirectory ?? ''))
  const [selectedVcsType, setSelectedVcsType] = useState<VcsType>('git')
  // An external system the person chose for this chat in this folder, worktree and host; any other starts on Git or SVN again.
  const [adapterChoice, setAdapterChoice] = useState({ key: '', id: '', name: '' })
  const adapterChoiceRef = useRef(adapterChoice)
  adapterChoiceRef.current = adapterChoice
  const activeAdapter = VCS_ADAPTERS_ENABLED && adapterChoice.id && adapterChoice.key === mirrorKey ? adapterChoice : undefined
  const adapterId = activeAdapter?.id ?? ''
  const adapterName = activeAdapter?.name ?? ''
  // Until the chosen system answers, the last answer is another system's: nothing in it may be shown, opened or written.
  const switchingSystem = VCS_ADAPTERS_ENABLED && adapterId !== (readStatus.adapter?.id ?? '')
  // An adapter that gave no answer is started again only when the person asks, so nothing re-reads it by itself.
  const adapterUnknownRef = useRef(false)
  adapterUnknownRef.current = Boolean(activeAdapter) && !switchingSystem && !readStatus.available
  const adapterUnansweredRef = useRef(false)
  adapterUnansweredRef.current = Boolean(activeAdapter) && (switchingSystem || !readStatus.available)
  const status = useMemo(() => switchingSystem ? { ...emptyStatus(readStatus.workspaceDirectory), warning: '', adapters: readStatus.adapters } : readStatus, [readStatus, switchingSystem])
  // Git and SVN as last detected, so the selector can switch back from an external system.
  const [systemTypes, setSystemTypes] = useState<VcsType[]>([])
  const [selectedFiles, setSelectedFiles] = useState<string[]>([])
  const [title, setTitle] = useState('')
  const [description, setDescription] = useState('')
  const [loading, setLoading] = useState(false)
  const [committing, setCommitting] = useState(false)
  const [confirmingFolders, setConfirmingFolders] = useState(false)
  const [generating, setGenerating] = useState(false)
  const [notice, setNotice] = useState('')
  const [noticeTone, setNoticeTone] = useState<'success' | 'info' | 'warning' | 'error'>('error')
  // Extra lines under the notice, one each, such as externals an update could not reach.
  const [noticeLines, setNoticeLines] = useState<ReactNode[]>([])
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
  /** The merge summary UAM filled in here, until its merge is over. */
  const offeredTitleRef = useRef('')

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
    offeredTitleRef.current = ''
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
    setConfirmingFolders(false)
    latestMirrorActionRef.current += 1
    setMirror(null)
    setMirrorAction(null)
    setPublish(null)
    // An adapter runs only after the person chooses it for the chat and folder in front of them.
    if (VCS_ADAPTERS_ENABLED) setAdapterChoice((choice) => choice.id ? { key: '', id: '', name: '' } : choice)
  }, [activeSessionId, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId])

  useEffect(() => {
    latestGenerateRequestRef.current += 1
    setGenerating(false)
    if (adapterUnknownRef.current) return
    latestStatusRequestRef.current = ''
    setStatus((previous) => ({ ...emptyStatus(session?.workspaceDirectory ?? ''), ...(VCS_ADAPTERS_ENABLED ? { adapters: previous.adapters } : {}) }))
    setDiffSelection(null)
    setLoading(false)
  }, [gitEnabled, svnEnabled])

  /** Reads the chat's SVN-through-Git state. A failed read (native refuses a second read in flight, or SVN is unreachable)
   * keeps the row as it was; only a reply that says the chat is not in this mode hides it. A newer reply wins over an older one. */
  const loadMirror = useCallback(async (): Promise<SvnMirrorState | null> => {
    const request = ++latestMirrorStateRef.current
    if (!activeSessionId) { setMirror(null); return null }
    const chatId = activeSessionId
    const key = mirrorKeyRef.current
    const next = await getSvnMirrorState(chatId)
    if (useAppStore.getState().activeSessionId !== chatId || mirrorKeyRef.current !== key) return null
    if (!next.ok) return next
    if (request < (appliedMirrorStateRef.current.get(key) ?? 0)) return null
    appliedMirrorStateRef.current.set(key, request)
    setMirror(next.mirror ? next : null)
    return next
  }, [activeSessionId, getSvnMirrorState])

  const vcsFollowKey = useVcsFollowKey()
  const refresh = useCallback(async (vcsType = selectedVcsType, includeLineStats = false, adapter = adapterId) => {
    if (!activeSessionId) {
      setStatus(emptyStatus())
      setMirror(null)
      return
    }
    // A reply for a chat the person has left calls this with that chat; the panel shows the chat they are in now.
    if (useAppStore.getState().activeSessionId !== activeSessionId) return
    void loadMirror()
    const requestKey = `${activeSessionId}:${vcsType}:${Date.now()}${adapter ? `:${adapter}` : ''}`
    latestStatusRequestRef.current = requestKey
    setLoading(true)
    const system = adapter ? { systemId: adapter } : {}
    // An adapter gives its line counts in the one read, so they are asked for at once.
    const lineStats = includeLineStats || Boolean(adapter)
    const read = () => getVcsCommitStatus(activeSessionId, vcsType, { includeLineStats: lineStats, requestId: requestKey, reportFailure: true, ...system })
    let next = await read()
    // The workspace or host changed under the read, so its answer is stale rather than a failure: read once more.
    if (next?.contextChanged && latestStatusRequestRef.current === requestKey) next = await read()
    if (latestStatusRequestRef.current !== requestKey) return
    setLoading(false)
    const folder = session?.workspaceDirectory ?? ''
    const effective = next ? { ...next, workspaceDirectory: next.workspaceDirectory || folder } : emptyStatus(folder)
    // A failed reply names no adapter; the chosen one stays shown, so the menu can still lead away from it.
    setStatus((previous) => VCS_ADAPTERS_ENABLED && adapter && !effective.adapter ? { ...effective, adapters: previous.adapters, adapter: { id: adapter, name: adapterName } } : effective)
    if (VCS_ADAPTERS_ENABLED) {
      reportSystemNotices(effective.notices ?? [])
      if (!adapter) setSystemTypes(effective.vcsTypes)
    }
    setSelectedVcsType(effective.activeVcsType)
    // Committed or reverted outside UAM: what was known about that merge no longer applies.
    if (effective.available && effective.activeVcsType === 'svn' && !effective.mergeInProgress) svnMergesInProgress.delete(workingCopyKey(session?.executionHostId, effective.workspaceDirectory))
    setSelectedFiles((current) => stillCommittable(current, effective))
    if (!lineStats && effective.available && effective.changedFiles.length > 0 && !effective.lineStatsReady) {
      const detailed = await getVcsCommitStatus(activeSessionId, effective.activeVcsType, {
        includeLineStats: true,
        requestId: `${requestKey}:stats`,
        ...system,
      })
      if (latestStatusRequestRef.current !== requestKey) return
      if (detailed) {
        setStatus(detailed)
        setSelectedFiles((current) => stillCommittable(current, detailed))
      }
    }
  }, [activeSessionId, adapterId, adapterName, getVcsCommitStatus, loadMirror, selectedVcsType, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId, gitEnabled, svnEnabled, vcsFollowKey])

  // An action that outlives its chat refreshes whichever chat is shown when it ends.
  const refreshRef = useRef(refresh)
  useEffect(() => {
    // The action ran on Git or SVN, so an adapter chosen since is read again only while it answers.
    refreshRef.current = async (...options) => { if (!adapterUnansweredRef.current) await refresh(...options) }
    if (!adapterUnknownRef.current) void refresh()
  }, [refresh])

  /** An adapter that stopped during a diff, history or Open in request is told once, and its changes and revision are unknown from
   * then on. Nothing is read again, which would start it again; a stop of a choice the person has left changes nothing here. */
  const reportAdapterStop = useCallback((reason: unknown): boolean => {
    if (!VCS_ADAPTERS_ENABLED || !(reason instanceof VcsSystemStoppedError)) return false
    reportSystemNotices(reason.message.split('\n').filter(Boolean))
    if (adapterChoiceRef.current !== adapterChoice || mirrorKeyRef.current !== adapterChoice.key) return true
    // Its capabilities stay, so the history that shows this message is not closed.
    setStatus((previous) => ({ ...emptyStatus(previous.workspaceDirectory), warning: '', error: reason.message, adapters: previous.adapters, adapter: previous.adapter, capabilities: previous.capabilities }))
    return true
  }, [adapterChoice])
  const getAdapterFileDiff = useCallback(async (chatId: string, path: string, type: VcsType, ref?: string) => {
    try { return await getVcsFileDiff(chatId, path, type, ref, adapterId) }
    catch (reason) { reportAdapterStop(reason); throw reason }
  }, [adapterId, getVcsFileDiff, reportAdapterStop])

  const commitMessage = [title.trim(), description.trim()].filter(Boolean).join('\n\n')
  // External systems are read-only in UAM: every write stays visible but greyed, with the reason.
  const readOnlySystem = Boolean(activeAdapter) && !(status.capabilities ?? []).includes('commit')
  const readOnlyReason = readOnlySystem ? 'This version-control system is read-only in UAM.' : undefined
  // A stopped or turned-off adapter says nothing about the workspace, so the panel shows its changes as unknown rather than clean.
  const changesUnknown = Boolean(activeAdapter) && !switchingSystem && !status.available
  const systemEnabled = activeAdapter ? true : selectedVcsType === 'git' ? gitEnabled : svnEnabled
  const commitDisabled = readOnlySystem || !systemEnabled || committing || updating || !status.available || selectedFiles.length === 0 || title.trim().length === 0
  const generateDisabled = readOnlySystem || !systemEnabled || generating || !status.available || selectedFiles.length === 0
  const selectedFileSet = useMemo(() => new Set(selectedFiles), [selectedFiles])
  // What a commit would refuse, such as a conflict or an external, is never selected.
  const blockedFiles = useMemo(() => commitBlocks(status), [status])
  const selectableFiles = useMemo(() => status.changedFiles.filter((file) => !blockedFiles.has(file.path)), [status.changedFiles, blockedFiles])
  // SVN publishes these with contents the list does not show, so committing them is confirmed.
  const wholeFolders = useMemo(() => {
    const folders = status.changedFiles.filter((file) => file.wholeFolder && selectedFileSet.has(file.path)).map((file) => ({ ...file, key: `${file.path.replace(/\\/g, '/')}/` }))
    return folders.filter((file) => !folders.some((outer) => outer !== file && file.key.startsWith(outer.key)))
  }, [status.changedFiles, selectedFileSet])
  // A folder dialog a refresh left empty is over; it must not come back when another folder is ticked.
  useEffect(() => { if (wholeFolders.length === 0) setConfirmingFolders(false) }, [wholeFolders])
  const counted = status.changedFiles.filter((file) => !isExternalRow(status.activeVcsType, file))
  const externalCount = status.changedFiles.length - counted.length
  const commitLabel = `Commit ${countLabel(status.changedFiles.filter((file) => selectedFileSet.has(file.path)))}`
  const allSelected = selectableFiles.length > 0 && selectableFiles.every((file) => selectedFileSet.has(file.path))
  const lineStatsReady = status.lineStatsReady !== false
  const maxChange = Math.max(1, ...status.changedFiles.map((file) => file.additions + file.deletions))

  const toggleFile = (path: string) => {
    setSelectedFiles((current) => {
      const unticking = current.includes(path)
      const linked = linkedPaths(status.changedFiles, path, unticking)
      return unticking ? current.filter((candidate) => !linked.has(candidate)) : [...new Set([...current, ...linked])]
    })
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
    setConfirmingFolders(false)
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
    await refreshRef.current(undefined, true)
  }

  const capabilities = status.available || changesUnknown ? status.capabilities ?? [] : []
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
  const mergeInProgress = mergeAvailable && status.mergeInProgress === true
  // Read-only systems have nothing to select for a commit.
  const fileSelection = !mergeInProgress && !readOnlySystem && !changesUnknown
  const workingCopy = workingCopyKey(session?.executionHostId, status.workspaceDirectory)
  const svnMerge = mergeInProgress && status.activeVcsType === 'svn' ? svnMergesInProgress.get(workingCopy) : undefined
  // Back at a waiting merge, from this chat or another on the same working copy: its message is offered again, never over typed text.
  useEffect(() => {
    if (!svnMerge || title || description) return
    draftRevisionRef.current += 1
    setTitle(svnMerge.title)
    setDescription(svnMerge.description)
    offeredTitleRef.current = svnMerge.offeredTitle
  }, [svnMerge]) // eslint-disable-line react-hooks/exhaustive-deps
  // The merge is over without its commit, such as after an abort: the summary offered for it must not reach the next one.
  // What the person typed or changed stays.
  useEffect(() => {
    if (!offeredTitleRef.current || !status.available || status.activeVcsType !== 'svn' || status.mergeInProgress) return
    if (title === offeredTitleRef.current) {
      draftRevisionRef.current += 1
      setTitle('')
    }
    offeredTitleRef.current = ''
  }, [status]) // eslint-disable-line react-hooks/exhaustive-deps
  useEffect(() => {
    if (svnMerge) Object.assign(svnMerge, { title, description })
    // A merge started before UAM restarted, or outside it: only its message is known.
    else if (mergeInProgress && status.activeVcsType === 'svn' && (title || description)) svnMergesInProgress.set(workingCopy, { reintegrate: false, source: '', skipped: [], revisionsLeft: false, updateNeeded: false, title, description, offeredTitle: '' })
  }, [title, description]) // eslint-disable-line react-hooks/exhaustive-deps
  const skippedCount = svnMerge?.skipped.length ?? 0
  // What svn:externals brings in belongs to another working copy: it neither blocks a merge nor waits to be resolved in one.
  const ownChanges = status.changedFiles.filter((file) => !file.external)
  const unmergedCount = ownChanges.filter((file) => rowConflict(status.activeVcsType, file.status)).length
  const currentBranch = status.activeVcsType === 'git' && !status.detachedHead ? status.branchOrRevision : ''
  // Untracked files never block a merge; every other change does, as native checks again before merging.
  const uncommittedChanges = ownChanges.some((file) => file.status.trim() !== '??' && file.status.trim() !== '?')
  const mergeBlockedReason = chatWorking ? "Stop the chat's agent before merging."
    : updating ? 'Wait for the update to finish.'
    : committing ? 'Wait for the commit to finish.'
    : status.activeVcsType === 'git' && status.detachedHead ? 'This checkout is not on a branch (detached HEAD). Switch to a branch before merging.'
    : mixedRevision ? `This working copy has items at different revisions (r${status.branchOrRevision}). Update it, then merge.`
    : uncommittedChanges ? (status.activeVcsType === 'svn' ? 'Commit or revert the local changes before merging.' : 'Commit or discard the uncommitted changes before merging.')
    : ''
  // Updating mid-merge would mix new revisions into the merge's uncommitted merge tracking, so native allows only the update
  // without which SVN refused to commit the merge.
  const updateBlockedReason = status.activeVcsType === 'svn' && status.mergeInProgress && !svnMerge?.updateNeeded ? 'Commit or abort the merge before updating.' : ''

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
    await refreshRef.current(vcsType, true)
  }, [])

  useEffect(() => {
    const running = activeSessionId ? updatesInFlight.get(activeSessionId) : undefined
    if (running && activeSessionId) void followUpdate(activeSessionId, running.vcsType, running)
    // Only on arriving at a chat.
  }, [activeSessionId]) // eslint-disable-line react-hooks/exhaustive-deps

  const update = async () => {
    if (!activeSessionId || updating || committing) return
    const sourceSessionId = activeSessionId
    const updatedCopy = workingCopy
    const requestId = `vcs-update:${sourceSessionId}:${Date.now()}`
    const running = { requestId, vcsType: sourceVcsType, result: updateVcsWorkspace(sourceSessionId, sourceVcsType, requestId) }
    updatesInFlight.set(sourceSessionId, running)
    void running.result.then((result) => {
      const merging = svnMergesInProgress.get(updatedCopy)
      if (result.ok && merging) merging.updateNeeded = false
    })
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
      if (result.ok) await refreshRef.current(undefined, true)
      return
    }
    if (!result.ok) {
      setResolving({ ...target, busy: false, error: result.error || 'Failed to resolve the conflict.' })
      return
    }
    setResolving(null)
    setNoticeTone('success')
    setNotice(target.kind === 'blocked' && result.output ? result.output : `Marked ${target.path} resolved.`)
    setNoticeLines([])
    setCommitOutput(result.output)
    await refreshRef.current(undefined, true)
    // The row's resolve button is gone once the conflict is; keep the user's place on the row itself.
    if (!document.activeElement || document.activeElement === document.body) findRow(target.path)?.focus()
  }

  const openMerge = (mode: MergeDialog['mode']) => {
    if (!activeSessionId || merge) return
    const chatId = activeSessionId
    const vcsType = status.activeVcsType
    const request = ++latestMergeRequestRef.current
    setMerge({ chatId, vcsType, mode, branches: [], loading: mode === 'merge', branch: '', busy: false, error: '' })
    if (mode !== 'merge') return
    if (vcsType === 'svn') {
      void mergeVcsBranch(chatId, 'svn', { sources: true }).then((result) => {
        if (latestMergeRequestRef.current !== request) return
        const sources = result.sources ?? []
        // A single source that can merge is chosen for the person; Preview is still required.
        const ready = sources.filter((source) => !source.blocked)
        setMerge((open) => open && open.chatId === chatId ? { ...open, loading: false, target: result.target, sources, branches: sources.map((source) => source.path), branch: ready.length === 1 ? ready[0].path : '', refused: result.ok ? undefined : result.error || 'What this working copy can merge from could not be read.' } : open)
      })
      return
    }
    void mergeVcsBranch(chatId, vcsType, { sources: true }).then((result) => {
      if (latestMergeRequestRef.current !== request) return
      const branches = (result.sources ?? []).map((source) => source.path).filter((branch) => branch !== currentBranch)
      setMerge((open) => open && open.chatId === chatId ? { ...open, loading: false, branches, error: result.ok ? '' : result.error || 'Branches could not be listed.' } : open)
    })
  }

  /** SVN: a dry run of the chosen source, pinning the revision Merge then uses. */
  const previewMerge = async () => {
    if (!merge || merge.busy || merge.loading || merge.vcsType !== 'svn' || !merge.branch || merge.chatId !== activeSessionId) return
    const target = merge
    const request = ++latestMergeRequestRef.current
    setMerge({ ...target, busy: true, error: '', preview: undefined })
    const result = await mergeVcsBranch(target.chatId, 'svn', { branch: target.branch, preview: true })
    if (latestMergeRequestRef.current !== request) return
    setMerge((open) => open && open.chatId === target.chatId ? {
      ...open,
      busy: false,
      error: result.ok ? '' : result.error || 'SVN could not preview this merge.',
      preview: result.ok ? { branch: target.branch, revision: result.revision, rows: result.previewed ?? [], conflicts: result.conflicts, revisionsLeft: result.revisionsLeft === true } : undefined,
    } : open)
  }

  const svnPreviewReady = (open: MergeDialog | null) => Boolean(open && open.vcsType === 'svn' && open.preview && open.preview.branch === open.branch)

  const confirmMerge = async () => {
    if (!merge || merge.busy || merge.loading || merge.chatId !== activeSessionId || (merge.mode === 'merge' && !merge.branch)) return
    if (merge.mode === 'merge' && merge.vcsType === 'svn' && !svnPreviewReady(merge)) return
    const target = merge
    const svn = target.vcsType === 'svn'
    const request = ++latestMergeRequestRef.current
    setMerge({ ...target, busy: true, error: '' })
    const mergedCopy = workingCopy
    const known = svnMergesInProgress.get(mergedCopy)
    const result = await mergeVcsBranch(target.chatId, target.vcsType,
      target.mode === 'abort' ? { abort: true }
        : target.mode === 'commit' ? { commit: true, message: commitMessage }
        : svn ? { branch: target.branch, revision: target.preview!.revision } : { branch: target.branch })
    // Remembered even when the person has moved to another chat meanwhile: the panel needs it when they return.
    const source = target.sources?.find((candidate) => candidate.path === target.branch)
    const skipped = result.skipped ?? []
    const revisionsLeft = result.revisionsLeft === true
    // The merge commit needs a message; offer the usual one, which the person can edit.
    const range = svnMergedRange(result.output)
    const mergeTitle = title.trim() ? title : `${source?.reintegrate ? 'Reintegrate' : 'Merge'} ^${target.branch}${range ? ` ${range}` : ''} into ^${target.target ?? ''}`.trim()
    if (svn && result.ok && target.mode === 'merge') svnMergesInProgress.set(mergedCopy, { reintegrate: Boolean(source?.reintegrate), source: target.branch, skipped, revisionsLeft, updateNeeded: false, title: mergeTitle, description, offeredTitle: mergeTitle === title ? '' : mergeTitle })
    else if (svn && result.ok) svnMergesInProgress.delete(mergedCopy)
    else if (result.updateNeeded) svnMergesInProgress.set(mergedCopy, { reintegrate: false, source: '', skipped: [], revisionsLeft: false, title, description, offeredTitle: '', ...known, updateNeeded: true })
    if (latestMergeRequestRef.current !== request || useAppStore.getState().activeSessionId !== target.chatId) {
      if (result.ok) await refreshRef.current(undefined, true)
      return
    }
    if (!result.ok) {
      setMerge({ ...target, busy: false, error: result.error || (target.mode === 'abort' ? 'Failed to abort the merge.' : target.mode === 'commit' ? 'Failed to commit the merge.' : 'Failed to merge the branch.') })
      return
    }
    setMerge(null)
    setCommitOutput(result.output)
    const into = svn ? target.target || 'this working copy' : currentBranch || 'the current branch'
    if (target.mode === 'merge' && svn && mergeTitle !== title) { draftRevisionRef.current += 1; setTitle(mergeTitle); offeredTitleRef.current = mergeTitle }
    if (target.mode === 'commit') { draftRevisionRef.current += 1; setTitle(''); setDescription('') }
    // Git's abort keeps edits that were never staged, so those files are named rather than claiming a full restore. SVN's names
    // the person's own files that are unversioned now, such as one in a folder the merge had added.
    const remaining = target.mode === 'abort' ? result.remainingFiles ?? [] : []
    setNoticeTone(result.conflicts || skipped.length > 0 || (remaining.length > 0 && !svn) ? 'warning' : 'success')
    setNotice(target.mode === 'abort'
      ? remaining.length > 0 && !svn
        ? `Merge aborted. Git kept the unstaged edits made during the merge in ${remaining.length} file${remaining.length === 1 ? '' : 's'}; discard them to return to the commit before the merge.`
        : `Merge aborted. ${svn ? 'The workspace is back as it was before the merge.' : 'Tracked files are back as they were before the merge.'}${remaining.length > 0 ? ' Your own files were kept and are unversioned now:' : ''}`
      : target.mode === 'commit' ? `Merge committed to SVN${result.revision ? ` as r${result.revision}` : ''}.${known?.revisionsLeft ? ` ${known.source} has later revisions left: update, then merge it again.` : known?.reintegrate ? ` ${known.source} can now be deleted, or kept for reference; UAM does not delete it.` : ''}`
      : skipped.length > 0 ? `This merge is not complete. SVN left out ${skipped.length} incoming path${skipped.length === 1 ? '' : 's'}, because something it does not track is already there. Abort the merge, move what is in the way, then merge again.`
      : revisionsLeft ? `Merging ${target.branch} stopped at conflicts, before its later revisions. Resolve them and commit, then update and merge ${target.branch} again for the rest, or abort the merge.`
      : result.conflicts ? `Merging ${target.branch} stopped with conflicts. Resolve them and commit, or abort the merge.`
      : result.upToDate ? `${into} is already up to date with ${target.branch}. Nothing was merged.`
      : svn ? `Merged ${target.branch} into ${into}. Commit the merge to record it in SVN; nothing has reached the server yet.`
      : `Merged ${target.branch} into ${into}. Nothing was pushed.`)
    setNoticeLines(skipped.length > 0 ? skipped : result.conflicts ? result.conflictedFiles : remaining)
    setHistoryEpoch((epoch) => epoch + 1)
    await refreshRef.current(undefined, true)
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
    // Git leaves a submodule's folder on its old commit, and committing that row next would undo the merged update.
    const submodules = result.remainingFiles ?? []
    setNoticeTone(submodules.length > 0 ? 'warning' : 'success')
    setNotice(`Merge committed${result.revision ? ` as ${result.revision}` : ''}. Nothing was pushed.`)
    setNoticeLines(submodules.length === 0 ? [] : [
      submodules.length === 1 ? 'This submodule does not match the merge:' : 'These submodules do not match the merge:',
      ...submodules.map((folder) => <code>{folder}</code>),
      'Before the next commit, run:',
      <span className="flex items-center gap-1"><code className="rounded-md px-1" style={{ background: 'var(--surface-up)' }}>git submodule update</code><CopyTextButton size="sm" text="git submodule update" label="Copy command" title="Copy command" /></span>,
      `If you moved ${submodules.length === 1 ? 'it' : 'one'} yourself, commit it first.`,
    ])
    setHistoryEpoch((epoch) => epoch + 1)
    await refreshRef.current(undefined, true)
  }

  /** The person's own Pull: no confirmation, since it never writes to SVN or touches the chat's branch. */
  const pullMirror = async () => {
    if (!activeSessionId || !mirror || mirrorAction) return
    const chatId = activeSessionId
    const request = ++latestMirrorActionRef.current
    setMirrorAction('pull')
    setNotice('')
    setNoticeLines([])
    const result = await pullSvnMirror(chatId, createRequestId('svn-mirror-pull'))
    if (latestMirrorActionRef.current !== request || useAppStore.getState().activeSessionId !== chatId) return
    setMirrorAction(null)
    setNoticeTone(!result.ok ? 'error' : result.warning ? 'warning' : result.imported.length === 0 ? 'info' : 'success')
    setNotice(!result.ok ? result.error || 'Failed to pull from SVN.'
      : result.imported.length === 0 ? 'SVN has no newer revisions.'
      : `Pulled ${revisionSpan(result.imported, ' to ')}.`)
    setNoticeLines(result.warning ? [result.warning] : [])
    setHistoryEpoch((epoch) => epoch + 1)
    await refreshRef.current(undefined, true)
  }

  const openPublish = () => {
    if (!activeSessionId || !mirror || mirrorAction || mirror.rebaseRequired || mirror.commits.length === 0) return
    setPublish({ chatId: activeSessionId, svnPath: mirror.svnPath, commits: mirror.commits, changed: false, busy: false })
  }

  /** Sends exactly the commits the dialog lists; when the branch moved, nothing was published and the dialog asks again. */
  const confirmPublish = async () => {
    if (!publish || publish.busy || publish.chatId !== activeSessionId || mirrorAction) return
    const target = publish
    const request = ++latestMirrorActionRef.current
    setPublish({ ...target, busy: true })
    setMirrorAction('publish')
    setNotice('')
    setNoticeLines([])
    const result = await publishSvnMirror(target.chatId, target.commits.map((commit) => commit.commit), target.svnPath)
    if (latestMirrorActionRef.current !== request || useAppStore.getState().activeSessionId !== target.chatId) return
    if (result.changed) {
      const next = await loadMirror()
      if (latestMirrorActionRef.current !== request || useAppStore.getState().activeSessionId !== target.chatId) return
      setMirrorAction(null)
      if (next && next.ok && next.mirror && !next.rebaseRequired && next.commits.length > 0) {
        setPublish({ chatId: target.chatId, svnPath: next.svnPath, commits: next.commits, changed: true, busy: false })
        return
      }
      setPublish(null)
      setNoticeTone('warning')
      setNotice(next && !next.ok ? `The branch changed, and its commits could not be read again: ${next.error}`
        : next?.rebaseRequired ? `The branch changed. Pull from SVN, then rebase onto ${next.svnPath || 'the repository root'}.`
        : 'The branch changed and has no commits left to publish.')
      setNoticeLines([])
      await refreshRef.current(undefined, true)
      return
    }
    setMirrorAction(null)
    setPublish(null)
    const revisions = result.published.map((entry) => entry.revision).filter((revision) => revision > 0)
    // A non-breaking hyphen, and word joiners around the en dash, keep a revision range on one line.
    if (!result.ok) {
      setNoticeTone('error')
      setNotice(result.error || 'Failed to publish to SVN.')
      if (result.published.length > 0) setNoticeLines([`Already in SVN: ${result.published.length} of the commits${revisions.length > 0 ? ` (${revisionSpan(revisions, '\u2060\u2013\u2060')})` : ''}.`])
    } else {
      setNoticeTone('success')
      setNotice(`Published ${commitCount(result.published.length)} to ${target.svnPath}${revisions.length > 0 ? ` (${revisionSpan(revisions, '\u2011')})` : ''}.`)
    }
    setHistoryEpoch((epoch) => epoch + 1)
    await refreshRef.current(undefined, true)
  }

  // Git and SVN as detected, then any registered external systems (local chats, opt-in build only).
  const adapterOptions = VCS_ADAPTERS_ENABLED ? (status.adapters ?? []).map((choice) => ({ value: `adapter:${choice.id}`, label: choice.name })) : []
  const shownSystemTypes = activeAdapter || switchingSystem ? systemTypes : status.vcsTypes
  const systemOptions = [
    // Where neither Git nor SVN is found, None stays a choice, so an adapter can always be left again.
    ...(adapterOptions.length && shownSystemTypes.length === 0 ? [{ value: '', label: 'None' }] : []),
    ...shownSystemTypes.map((type) => ({ value: type, label: type.toUpperCase() })),
    ...adapterOptions,
  ]
  const selectedSystem = activeAdapter ? `adapter:${activeAdapter.id}` : status.available || (switchingSystem && systemTypes.includes(selectedVcsType)) ? selectedVcsType : ''
  // Nothing is known about the workspace until its first answer arrives.
  const unread = loading && status.warning === NO_REPOSITORY_WARNING && !status.adapters?.length
  // A stopped adapter keeps its row, so the menu can always lead away from it.
  const readFailed = !activeAdapter && Boolean(status.error) && !status.available

  /** To or from an external system. The refresh effect re-reads status once; a second read here would start a stopped adapter twice. */
  const switchSystem = (choice: typeof adapterChoice, vcsType: VcsType) => {
    setAdapterChoice(choice)
    setSelectedVcsType(vcsType)
    // What was ticked, opened or said belongs to the system being left; the typed message stays.
    setSelectedFiles([])
    setNotice('')
    setNoticeLines([])
    setCommitOutput('')
    setDiffSelection(null)
    setConfirmingFolders(false)
    if (!resolving?.busy) setResolving(null)
    if (!merge?.busy) { latestMergeRequestRef.current += 1; setMerge(null) }
    if (!publish?.busy) setPublish(null)
  }

  return (
    <aside aria-label="Commit" className="uam-rv-panel flex min-h-0 flex-1 flex-col overflow-hidden" style={{ borderLeft: '1px solid var(--border)' }}>
      <div className="uam-rv-panel__header">
        <div className="min-w-0 flex-1">
          <div className="flex items-center gap-1.5 text-sm font-semibold"><GitCommitHorizontal size={16} aria-hidden />Commit</div>
          <div className="truncate text-xs" title={status.workspaceDirectory} style={{ color: 'var(--text-3)' }}>{status.workspaceDirectory.split(/[\\/]/).filter(Boolean).pop() || 'No workspace selected'}</div>
        </div>
        {openInAvailable && activeSessionId && <OpenInActions
          key={JSON.stringify([activeSessionId, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId, sourceVcsType, adapterId])}
          chatId={activeSessionId}
          vcsType={sourceVcsType}
          {...(VCS_ADAPTERS_ENABLED ? { systemId: adapterId, onSystemFailure: reportAdapterStop } : {})}
          onError={(message) => { setNoticeTone('error'); setNotice(message); setNoticeLines([]) }}
        />}
        <IconButton
          icon={<RefreshCw size={16} />}
          label="Refresh VCS status"
          disabled={loading || updating || committing}
          onClick={() => { void refresh(selectedVcsType, true) }}
        />
        <IconButton
          icon={<X size={16} aria-hidden />}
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
          key={JSON.stringify([activeSessionId, session?.workspaceDirectory, session?.workspaceWorktreeDirectory, session?.executionHostId, sourceVcsType, adapterId, historyEpoch])}
          chatId={activeSessionId}
          vcsType={sourceVcsType}
          {...(VCS_ADAPTERS_ENABLED ? { systemId: adapterId, onSystemFailure: reportAdapterStop } : {})}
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
      ) : status.conflict?.follow === '' ? (
        /* Neither system is read before the choice, so there is no list and nothing to commit. */
        <VcsFollowChoice key={activeSessionId} conflict={status.conflict} executionHostId={session?.executionHostId} inPanel />
      ) : <div className="flex min-h-0 flex-1 flex-col overflow-y-auto">
        <div className="shrink-0 px-3 pt-3">
          <VcsFollowChoice key={activeSessionId} conflict={status.conflict} executionHostId={session?.executionHostId} inPanel />
          {status.error && <Notice tone="error" title="Changes did not load" dismissible={false}
            actions={<Button size="sm" disabled={loading} onClick={() => { void refresh(selectedVcsType, true) }}>Retry</Button>}>{status.error}</Notice>}
          {notice ? <Notice tone={noticeTone} dismissible={false}>
            {notice}
            {noticeLines.map((line, index) => <span key={index} className="block">{line}</span>)}
          </Notice> : status.warning && !status.error && !unread && <Notice tone="warning" dismissible={false}>{status.warning}</Notice>}
          {commitOutput && <Disclosure className="mb-3" summary="Command output"><pre className="max-h-32 overflow-auto whitespace-pre-wrap break-words font-mono text-xs" style={{ color: 'var(--text-2)' }}>{commitOutput}</pre></Disclosure>}
          {!readFailed && <div className="mb-2 flex min-h-[26px] items-center gap-2 text-xs" style={{ color: 'var(--text-2)' }}>
            {unread ? <span aria-hidden className="uam-skeleton h-3 w-40" /> : <>
            {snapshot ? (
              <span className="rounded-sm px-1.5 py-0.5 text-xs font-semibold" title={snapshot.sourceDirectory} style={{ background: 'var(--surface-up)', color: 'var(--text-2)' }}>Local snapshot (Git)</span>
            ) : systemOptions.length > 1 ? (
              <MenuSelect
                label="VCS"
                value={selectedSystem}
                options={systemOptions}
                onChange={(value) => {
                  if (VCS_ADAPTERS_ENABLED && value.startsWith('adapter:')) {
                    if (value !== selectedSystem) switchSystem({ key: mirrorKey, id: value.slice('adapter:'.length), name: adapterOptions.find((option) => option.value === value)?.label ?? '' }, 'git')
                  } else if (adapterId) switchSystem({ key: '', id: '', name: '' }, (value || selectedVcsType) as VcsType)
                  else if (value) void refresh(value as VcsType)
                }}
              />
            ) : (
              <span className={`rounded-sm px-1.5 py-0.5 text-xs font-semibold${activeAdapter ? '' : ' font-mono'}`} style={{ background: 'var(--surface-up)', color: 'var(--text-2)' }}>{activeAdapter ? activeAdapter.name : status.available ? status.activeVcsType.toUpperCase() : 'NONE'}</span>
            )}
            <GitBranch size={13} aria-hidden style={{ color: 'var(--text-3)' }} />
            <Tooltip label={mixedRevision ? `This working copy holds items from ${shownRevision.split(':').join(' to r')}. Update brings them all to the newest revision.` : undefined}>
              <span className="min-w-0 flex-1 truncate font-mono" style={{ color: 'var(--text)' }} tabIndex={mixedRevision ? 0 : undefined}>{shownRevision || (changesUnknown ? 'Unknown' : '-')}{status.activeVcsType === 'git' && status.detachedHead ? ' (detached HEAD)' : ''}</span>
            </Tooltip>
            {updateAvailable && <Button size="sm" variant="secondary" loading={updating} disabled={committing || Boolean(updateBlockedReason)} disabledReason={updateBlockedReason || undefined} leadingIcon={<ArrowDownToLine size={14} />} onClick={() => { void update() }}>
              {updating ? 'Updating…' : snapshotSvn ? 'Update SVN' : 'Update'}
            </Button>}
            {updateAvailable && updating && <Button size="sm" variant="ghost" onClick={() => cancelVcsRequest(updateRequestIdRef.current)}>Stop</Button>}
            {mergeAvailable && (mergeInProgress
              ? <Button size="sm" variant="secondary" disabled={chatWorking || committing || updating || Boolean(merge)} disabledReason={chatWorking ? "Stop the chat's agent before aborting the merge." : undefined} leadingIcon={<Undo2 size={14} />} onClick={() => openMerge('abort')}>Abort merge</Button>
              : <Button size="sm" variant="secondary" disabled={Boolean(mergeBlockedReason) || loading || Boolean(merge) || (status.activeVcsType === 'git' && !currentBranch)} disabledReason={mergeBlockedReason || undefined} leadingIcon={<GitMerge size={14} />} onClick={() => openMerge('merge')}>Merge</Button>)}
            </>}
          </div>}
          {mirror && !activeAdapter && <div className="mb-2 flex flex-wrap items-center gap-2 text-xs" data-svn-mirror style={{ color: 'var(--text-2)' }}>
            {/* The path keeps the row's width: the buttons move below it when both do not fit, and a long path breaks only
                after a slash (a single overlong folder name breaks where it must). */}
            <span className="flex min-w-0 flex-[1_1_auto] items-center gap-2" data-svn-mirror-path>
              <span className="shrink-0 rounded-sm px-1.5 py-0.5 font-mono text-xs font-semibold" style={{ background: 'var(--surface-up)', color: 'var(--text-2)' }}>SVN</span>
              <span className="min-w-0 break-words font-mono" title={mirror.svnPath} style={{ color: 'var(--text)' }}>
                {(mirror.svnPath || '-').split('/').map((segment, index, segments) => <Fragment key={index}>{segment}{index < segments.length - 1 && <>/<wbr /></>}</Fragment>)}
                {mirror.revision > 0 && <span className="whitespace-nowrap">{` · r${mirror.revision}`}</span>}
              </span>
            </span>
            <span className="ml-auto flex shrink-0 items-center gap-2" data-svn-mirror-actions>
            <Button size="sm" variant="secondary" loading={mirrorAction === 'pull'} disabled={Boolean(mirrorAction) || updating || committing} leadingIcon={<ArrowDownToLine size={14} />} onClick={() => { void pullMirror() }}>
              {mirrorAction === 'pull' ? 'Pulling…' : 'Pull from SVN'}
            </Button>
            <Button size="sm" variant="secondary" loading={mirrorAction === 'publish'} disabled={Boolean(mirrorAction) || updating || committing || mirror.rebaseRequired || mirror.commits.length === 0 || Boolean(publish)}
              // The rebase reason is the visible line below the row, so no tooltip covers the branch row above.
              disabledReason={!mirror.rebaseRequired && mirror.commits.length === 0 ? 'No new commits to publish.' : undefined}
              aria-describedby={mirror.rebaseRequired ? mirrorRebaseLineId : undefined} leadingIcon={<ArrowUpFromLine size={14} />} onClick={openPublish}>
              {mirrorAction === 'publish' ? 'Publishing…' : 'Publish to SVN'}
            </Button>
            </span>
          </div>}
          {mirror?.rebaseRequired && !activeAdapter && <p id={mirrorRebaseLineId} className="mb-2 text-xs" data-svn-mirror-rebase style={{ color: 'var(--text-3)' }}>
            Pull from SVN, then rebase onto {mirror.svnPath || 'the repository root'}: <code className="break-words font-mono" style={{ color: 'var(--text-2)' }}>{mirror.rebaseCommand}</code>
            {mirror.rebaseCommand.includes('%') && ' (Git needs the % codes)'}
          </p>}
          {snapshot && <p className="mb-2 text-xs" style={{ color: 'var(--text-3)' }}>
            {snapshotSvn
              ? `Commits stay in this hidden copy. Publishing to SVN happens after you port the chat's changes back to ${snapshotSourceName}${historyAvailable || updateAvailable ? '; SVN history and Update use that working copy' : ''}.`
              : `Commits stay in this hidden copy. Port the chat's changes back to apply them to ${snapshotSourceName}.`}
          </p>}
        </div>

        <div className="mx-3 flex shrink-0 items-center gap-2 py-2 text-xs" style={{ borderBottom: '1px solid var(--border)', color: 'var(--text-2)' }}>
          {/* A merge commit takes every tracked change, so there is nothing to select while a merge is in progress. */}
          {fileSelection && /* ui: raw button kept — role=checkbox icon toggle; IconButton adds uam-iconbtn chrome over uam-rv-check-btn */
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
          <span className="min-w-0 flex-1 font-medium">{loading ? 'Refreshing changes' : changesUnknown ? 'Changes unknown' : readFailed ? 'Changes not read' : `${countLabel(counted, 'changed ')}${externalCount > 0 ? ` · ${externalCount} external` : ''}`}</span>
          {(loading || (!lineStatsReady && status.changedFiles.length > 0)) && <LoaderCircle size={13} role="img" aria-label="Loading VCS status" className="animate-spin motion-reduce:animate-none" />}
          {fileSelection && <span style={{ color: 'var(--text-3)' }}>{selectedFiles.length} selected</span>}
        </div>
        {/* Takes the height the form leaves and scrolls on its own; in a short window it keeps a few rows and the whole panel
            scrolls instead. The bottom padding keeps the last row's focus ring inside this clip. */}
        <div className="mx-3 min-h-32 flex-1 overflow-y-auto pb-1" data-has-conflicts={unmergedCount > 0 ? '' : undefined}>
          {status.changedFiles.length === 0 ? (
            <div className="px-3 py-6 text-center text-xs" style={{ color: 'var(--text-3)' }}>{unread || switchingSystem ? 'Loading changes…' : changesUnknown ? 'Changes are unknown until this system answers again.' : status.error ? '' : 'No changed files.'}</div>
          ) : status.changedFiles.map((file) => {
            const selected = selectedFileSet.has(file.path)
            const conflict = rowConflict(status.activeVcsType, file.status)
            const blocked = blockedFiles.get(file.path)
            // A conflict already says so in its row and has its own actions.
            const reason = conflict || mergeInProgress ? undefined : blocked
            // An uncommitted SVN merge records itself as a property change on the root; it has no lines to count.
            const mergeTracking = isSvnMergeTrackingRow(status, file.path)
            const row = (
                <RowButton
                  type="button"
                  aria-label={conflict ? `Review conflict in ${file.path}` : mergeTracking ? MERGE_TRACKING_LABEL : `Review changes to ${file.path}`}
                  onClick={() => { if (activeSessionId) setDiffSelection({ file, chatId: activeSessionId, workspaceDirectory: session?.workspaceDirectory, workspaceWorktreeDirectory: session?.workspaceWorktreeDirectory, executionHostId: session?.executionHostId }) }}
                  className="uam-rv-file__open"
                  data-vcs-row={file.path}
                  data-conflict={conflict ? '' : undefined}
                  data-merge-tracking={mergeTracking ? '' : undefined}
                  style={{ color: 'inherit' }}
                >
                  <span className="uam-rv-file__status" data-conflict={conflict ? '' : undefined} style={{ color: conflict ? 'var(--warning)' : statusColor(file.status) }}>{conflict ? 'Conflict' : mergeTracking ? <MergeTrackingMark /> : file.status.trim() || 'M'}</span>
                  <span className="uam-rv-file__path" title={conflict ? undefined : mergeTracking ? MERGE_TRACKING_TOOLTIP : file.path}>
                    <span className="uam-rv-file__name">{mergeTracking ? MERGE_TRACKING_NAME : file.path.split('/').pop()}</span>
                    {mergeTracking
                      ? <span className="uam-rv-file__dir">{MERGE_TRACKING_PROPERTY}</span>
                      : file.path.includes('/') && <span className="uam-rv-file__dir">{file.path.slice(0, file.path.lastIndexOf('/'))}</span>}
                  </span>
                  <span className="uam-rv-file__stat">
                    {mergeTracking ? (
                      <span className="text-xs" style={{ color: 'var(--text-3)' }}>{MERGE_TRACKING_STAT}</span>
                    ) : !lineStatsReady ? (
                      <span className="font-mono text-xs" style={{ color: 'var(--text-3)' }}>...</span>
                    ) : file.binary ? (
                      <span className="font-mono text-xs" style={{ color: 'var(--text-3)' }}>BIN</span>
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
              <div key={file.path} className="uam-rv-file group" data-selected={selected} data-blocked={reason ? '' : undefined} style={{ color: selected ? 'var(--text)' : 'var(--text-2)' }}>
                {fileSelection && /* ui: raw button kept — role=checkbox icon toggle; IconButton adds uam-iconbtn chrome over uam-rv-check-btn */
                <button
                  type="button"
                  role="checkbox"
                  aria-checked={selected}
                  aria-label={conflict ? `Resolve the conflict in ${file.path} before selecting it` : blocked ? `${file.path} cannot be selected. ${blocked}` : `${selected ? 'Deselect' : 'Select'} ${file.path}`}
                  // Focusable while unavailable, so keyboard users still hear why it cannot be selected.
                  aria-disabled={blocked ? true : undefined}
                  onClick={() => { if (!blocked) toggleFile(file.path) }}
                  className="uam-rv-check-btn"
                >
                  {blocked ? <Ban size={15} aria-hidden /> : selected ? <CheckCircle2 size={15} aria-hidden style={{ color: 'var(--accent)' }} /> : <Circle size={15} aria-hidden style={{ color: 'var(--text-3)' }} />}
                </button>}
                {conflict ? <Tooltip label={VCS_ADAPTERS_ENABLED && activeAdapter ? `${activeAdapter.name} reports a conflict in this file. Resolve it with that system's own tools.` : status.activeVcsType === 'git' ? GIT_CONFLICT_TOOLTIP : file.blocksIncoming ? BLOCKED_TOOLTIP : CONFLICT_TOOLTIP}>{row}</Tooltip> : row}
                {reason && <span className="uam-rv-file__reason">{reason}</span>}
                {conflict && resolveAvailable && activeSessionId && (
                  <ConflictActions
                    file={file}
                    kind={conflictKind(conflict, file)}
                    disabledReason={updating ? 'Wait for the update to finish.' : committing ? 'Wait for the commit to finish.' : resolving ? 'Finish the open resolve first.' : ''}
                    onChoose={(accept) => { latestResolveRequestRef.current += 1; setResolving({ chatId: activeSessionId, path: file.path, kind: conflictKind(conflict, file), accept, busy: false, error: '' }) }}
                  />
                )}
              </div>
            )
          })}
        </div>

        {/* The one heading in the panel: it is what separates the form from the list of files above it. */}
        <SectionHeader className="uam-rv-section" icon={<GitCommitHorizontal size={14} aria-hidden />} title={mergeInProgress ? 'Commit merge' : 'Commit'} description={mergeInProgress ? (status.activeVcsType === 'svn' ? 'The merge commit sends the whole working copy to the SVN server' : 'The merge commit includes every tracked change in the workspace') : snapshot ? 'Commits only the selected files to the snapshot copy' : 'Publishes only the selected files'} />
        <div className="shrink-0 p-3">
          <div className="mb-2 flex items-center gap-2">
            <input
              className="uam-field min-w-0 flex-1"
              placeholder="Summary"
              aria-label="Commit summary"
              value={title}
              onChange={(event) => { draftRevisionRef.current += 1; setTitle(event.target.value) }}
            />
            <IconButton
              icon={generating ? <LoaderCircle size={16} className="animate-spin motion-reduce:animate-none" /> : <Sparkles size={16} />}
              label="Generate commit message"
              disabled={generateDisabled}
              disabledReason={readOnlyReason}
              onClick={() => { void generateMessage() }}
            />
          </div>
          <textarea
            className="uam-field uam-field--area mb-2 block min-h-24 w-full"
            style={{ resize: 'none' }}
            placeholder="Description"
            aria-label="Commit description"
            value={description}
            onChange={(event) => { draftRevisionRef.current += 1; setDescription(event.target.value) }}
          />
          {mergeInProgress ? <>
            {/* Git refuses a commit of selected files mid-merge, so the merge is committed whole. */}
            {unmergedCount > 0 && <p className="mb-2 text-xs" style={{ color: 'var(--text-3)' }}>{status.activeVcsType === 'svn' ? 'Resolve' : 'Resolve and stage'} {unmergedCount} conflicted file{unmergedCount === 1 ? '' : 's'} before committing the merge.</p>}
            {skippedCount > 0 && <p className="mb-2 text-xs" style={{ color: 'var(--text-3)' }}>This merge is not complete: SVN left out {skippedCount} incoming path{skippedCount === 1 ? '' : 's'}. Abort it, move what is in the way, then merge again.</p>}
            {svnMerge?.revisionsLeft && <p className="mb-2 text-xs" style={{ color: 'var(--text-3)' }}>This merge stopped before later revisions of {svnMerge.source}. After committing it, update and merge again for the rest.</p>}
            {/* An SVN merge commit goes to the server, so it is confirmed and needs a message. */}
            <Button variant="primary" block disabled={committing || updating || unmergedCount > 0 || skippedCount > 0 || Boolean(merge) || (status.activeVcsType === 'svn' && !title.trim())} leadingIcon={committing ? <LoaderCircle size={15} className="animate-spin motion-reduce:animate-none" /> : <GitMerge size={15} />} onClick={() => { if (status.activeVcsType === 'svn') openMerge('commit'); else void commitMerge() }}>
              {committing ? 'Committing…' : 'Commit merge'}
            </Button>
          </> : <Button variant="primary" block disabled={commitDisabled} disabledReason={readOnlyReason} leadingIcon={committing ? <LoaderCircle size={15} className="animate-spin motion-reduce:animate-none" /> : <GitCommitHorizontal size={15} />} onClick={() => { if (wholeFolders.length > 0) setConfirmingFolders(true); else void commit() }}>
            {committing ? 'Committing…' : commitLabel}
          </Button>}
        </div>
      </div>}
      {(() => { const diffOpen = Boolean(scope === 'workspace' && diffSelection && diffSelection.chatId === activeSessionId && diffSelection.workspaceDirectory === session?.workspaceDirectory && diffSelection.workspaceWorktreeDirectory === session?.workspaceWorktreeDirectory && diffSelection.executionHostId === session?.executionHostId); return <Presence open={diffOpen}>{diffOpen && diffSelection && (
        <RepositoryDiffDialog
          chatId={diffSelection.chatId}
          file={diffSelection.file}
          vcsType={selectedVcsType}
          comparisonRef={session?.workspaceIsolationKind === 'gitWorktree' && !adapterId ? session.workspaceBaseRef?.trim() || undefined : undefined}
          getDiff={adapterId ? getAdapterFileDiff : getVcsFileDiff}
          onClose={() => setDiffSelection(null)}
        />
      )}</Presence> })()}
      <ConfirmDialog
        open={Boolean(resolving && resolveChoice && resolving.chatId === activeSessionId)}
        title={resolveChoice ? `${resolveChoice.label}?` : 'Resolve conflict?'}
        label="Resolve conflict"
        confirmLabel={resolveChoice?.label ?? 'Resolve'}
        tone={resolveTone(resolveChoice, resolving?.kind)}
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
        open={confirmingFolders && wholeFolders.length > 0}
        title="Commit whole folders?"
        confirmLabel={commitLabel}
        tone="primary"
        onConfirm={() => { void commit() }}
        onCancel={() => setConfirmingFolders(false)}
      >
        <span className="block">SVN commits these folders with everything inside them, including files not listed here:</span>
        <span className="mt-2 block max-h-40 overflow-y-auto font-mono text-xs" style={{ color: 'var(--text)' }}>
          {wholeFolders.map((file) => <span key={file.path} className="block break-all">{file.path} ({wholeFolderAction(file.status)})</span>)}
        </span>
        {wholeFolders.some((file) => file.status.charAt(3) === '+') && <span className="mt-2 block">Your edits inside a copied or moved folder are committed only if they are selected too.</span>}
      </ConfirmDialog>
      <ConfirmDialog
        open={Boolean(merge && merge.chatId === activeSessionId && !merge.refused)}
        title={merge?.mode === 'abort' ? 'Abort the merge?' : merge?.mode === 'commit' ? 'Commit the merge to SVN?' : merge?.vcsType === 'svn' ? `Merge into ${merge.target || 'this working copy'}?` : `Merge a branch into ${currentBranch}?`}
        confirmLabel={merge?.mode === 'abort' ? 'Abort merge' : merge?.mode === 'commit' ? 'Commit to SVN' : 'Merge branch'}
        tone={merge?.mode === 'abort' ? 'danger' : 'primary'}
        busy={merge?.busy}
        error={merge?.error || undefined}
        confirmDisabled={merge?.mode === 'merge' && (merge.loading || !merge.branch || (merge.vcsType === 'svn' && !svnPreviewReady(merge)))}
        secondaryAction={merge?.mode === 'merge' && merge.vcsType === 'svn' && merge.branch && !merge.loading ? { label: svnPreviewReady(merge) ? 'Preview again' : 'Preview', onClick: () => { void previewMerge() } } : undefined}
        onConfirm={() => { void confirmMerge() }}
        onCancel={() => { if (!merge?.busy) { latestMergeRequestRef.current += 1; setMerge(null) } }}
      >
        {merge?.mode === 'abort' ? (
          <span className="block">{merge.vcsType === 'svn'
            ? 'Puts every tracked file back as it was before the merge: conflict resolutions and other edits made to them since are lost, and files the merge added are removed. Files you made yourself are kept.'
            : 'Puts tracked files back as they were before the merge and leaves files Git does not track alone. Staged changes and edits in files still in conflict are lost; Git keeps other edits that were never staged, and UAM lists them afterwards.'}</span>
        ) : merge?.mode === 'commit' ? (
          <>
            <span className="block">Commits the whole working copy to the SVN server as one revision, recording the merge. This changes the repository for everyone.</span>
            <span className="mt-2 block font-mono text-xs" style={{ color: 'var(--text)' }}>{commitMessage}</span>
          </>
        ) : merge?.vcsType === 'svn' ? (
          <>
            <span className="block">Merges into this working copy only. Nothing reaches the server until you commit the merge. Preview shows what would change before you merge.</span>
            <span className="mt-3 block">
              <label htmlFor={mergePickerId} className="mb-1 block text-xs font-medium" style={{ color: 'var(--text-2)' }}>Merge from</label>
              {merge.loading
                ? <span style={{ color: 'var(--text-3)' }}>Reading what can be merged…</span>
                : (merge.sources ?? []).length === 0 && !merge.error
                  ? <span style={{ color: 'var(--text-3)' }}>This working copy has no origin to catch up from and no branch to bring back.</span>
                  : <MenuSelect
                      id={mergePickerId}
                      label="Merge from"
                      value={merge.branch}
                      placeholder="Choose what to merge"
                      matchTriggerWidth
                      disabled={merge.busy || (merge.sources ?? []).length === 0}
                      options={(merge.sources ?? []).map((source) => ({ value: source.path, label: svnSourceLabel(source), disabled: Boolean(source.blocked), description: source.blocked || undefined }))}
                      onChange={(branch) => setMerge((open) => open ? { ...open, branch, error: '' } : open)}
                    />}
            </span>
            {/* With nothing mergeable the closed picker would only say "Choose what to merge"; the reasons are shown here instead. */}
            {!merge.loading && (merge.sources ?? []).length > 0 && (merge.sources ?? []).every((source) => source.blocked) && (
              <span className="mt-3 block">
                <Notice tone="warning" role="status" dismissible={false} title="Nothing can be merged now">
                  {/* The first reason follows the title, as in the refusal box; each later one starts its own line. */}
                  {(merge.sources ?? []).map((source, index) => <span key={source.path} className={index > 0 ? 'block' : undefined}><BlockedSourceReason source={source} /></span>)}
                </Notice>
              </span>
            )}
            {merge.preview && merge.preview.branch === merge.branch && (
              <span className="mt-3 block text-xs" role="status">
                <span className="block" style={{ color: merge.preview.conflicts ? 'var(--warning-text)' : 'var(--text-2)' }}>
                  Preview at r{merge.preview.revision}: {merge.preview.rows.length} path{merge.preview.rows.length === 1 ? '' : 's'}{merge.preview.conflicts ? ', with conflicts to resolve after merging' : ''}.{merge.preview.revisionsLeft ? ' SVN stops at these conflicts: once they are resolved and committed, update and merge again for the later revisions.' : ''}
                </span>
                <span className="mt-1 block max-h-32 overflow-auto font-mono" style={{ color: 'var(--text)' }}>
                  {/* svn's first column is the file, the second its properties; whitespace-pre keeps both, so ` U .` stays a property change. */}
                  {merge.preview.rows.slice(0, PREVIEW_ROWS_SHOWN).map((row) => <span key={row.path} className="block"><span className="whitespace-pre">{row.action.padEnd(2)}</span> {previewPathLabel(row.path)}</span>)}
                  {merge.preview.rows.length > PREVIEW_ROWS_SHOWN && <span className="block" style={{ color: 'var(--text-3)' }}>and {merge.preview.rows.length - PREVIEW_ROWS_SHOWN} more</span>}
                </span>
              </span>
            )}
          </>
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
      {/* The person's own Publish: this list is the approval (David, 2026-12-15), so no further card follows. */}
      <Dialog
        open={Boolean(publish && publish.chatId === activeSessionId)}
        title="Publish to SVN"
        busy={publish?.busy}
        initialFocusRef={publishCancelRef}
        onClose={() => { if (!publish?.busy) setPublish(null) }}
        actions={<>
          <Button ref={publishCancelRef} size="sm" disabled={publish?.busy} onClick={() => setPublish(null)}>Cancel</Button>
          <Button size="sm" variant="primary" loading={publish?.busy} onClick={() => { void confirmPublish() }}>Publish {commitCount(publish?.commits.length ?? 0)}</Button>
        </>}
      >
        {publish?.changed && <Notice tone="warning" role="status" dismissible={false}>The branch changed; review the commits again.</Notice>}
        <p className="text-sm">Each commit becomes one SVN revision on <span className="font-mono" style={{ color: 'var(--text)' }}>{publish?.svnPath}</span>, in this order:</p>
        <ol aria-label="Commits to publish" className="grid list-decimal gap-2 pl-5 text-sm">
          {(publish?.commits ?? []).map((commit) => <li key={commit.commit}>
            <span className="block font-medium" style={{ color: 'var(--text)' }}>{commit.subject || commit.commit.slice(0, 12)}</span>
            {commit.files.length > 0 && <ul aria-label={`Files in ${commit.subject || commit.commit.slice(0, 12)}`} className="mt-1 font-mono text-xs" style={{ color: 'var(--text-2)' }}>
              {/* Every file of every commit, in full (David, 2026-12-15): the dialog body scrolls when the list is long. */}
              {commit.files.map((file) => <li key={file} className="whitespace-pre-wrap break-words">{file}</li>)}
            </ul>}
          </li>)}
        </ol>
      </Dialog>
      {/* Native refused this working copy before anything could be chosen: say why, with nothing to pick or confirm. */}
      <Dialog
        open={Boolean(merge && merge.chatId === activeSessionId && merge.refused)}
        size="sm"
        role="alertdialog"
        title={`Can't merge into ${status.svnLocation ? repositoryPath(status.svnLocation) : status.workspaceDirectory.split(/[\\/]/).filter(Boolean).pop() || 'this working copy'}`}
        closeButton={false}
        onClose={() => { latestMergeRequestRef.current += 1; setMerge(null) }}
        actions={<Button size="sm" onClick={() => { latestMergeRequestRef.current += 1; setMerge(null) }}>Close</Button>}
      >
        <Notice tone="error" dismissible={false} title="Merge is not available here">{merge?.refused}</Notice>
      </Dialog>
    </aside>
  )
}
