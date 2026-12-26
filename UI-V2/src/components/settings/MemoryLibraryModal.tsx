import { forwardRef, useCallback, useEffect, useImperativeHandle, useLayoutEffect, useMemo, useRef, useState, type ReactNode } from 'react'
import { SaveButton, SettingsField, SettingsLoading, SettingsLoadingRows } from './SettingsPrimitives'
import './stores.css'
import './settings-shell.css'
import { ArrowLeft, ExternalLink, FolderOpen, Globe, Plus, RefreshCw, Search, Trash2, X, type LucideIcon } from 'lucide-react'
import { useAppStore } from '../../store/useAppStore'
import { useShallow } from 'zustand/react/shallow'
import { Button, ConfirmDialog, Disclosure, EXIT_MS, IconButton, MenuSelect, Notice, Overlay, Reveal, RowButton, Swap, Tooltip, motionAllowed, scaledMs, usePresence, useOverlayState } from '../ui'
import type { MenuSelectOption } from '../ui'
import type { Folder, ExecutionHost } from '../../types/session'
import type { MemoryEntry, MemoryEntryDraft, MemoryScope } from '../../types/memory'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'

const MEMORY_CATEGORIES = [
  'Failures/AI_Failures',
  'Failures/User_Failures',
  'Lessons/AI_Lessons',
  'Lessons/User_Lessons',
] as const

const MEMORY_CONFIDENCE = ['high', 'medium', 'low'] as const
const confidenceLabel = (value: string) => value.charAt(0).toUpperCase() + value.slice(1)

// Display names only: stored category values are unchanged. Your and AI entries share one label.
const MEMORY_CATEGORY_LABELS: Record<string, { label: string; detail: string }> = {
  'Failures/AI_Failures': { label: 'Mistakes to avoid', detail: 'Noticed by AI' },
  'Failures/User_Failures': { label: 'Mistakes to avoid', detail: 'Written by you' },
  'Lessons/AI_Lessons': { label: 'Lessons', detail: 'Noticed by AI' },
  'Lessons/User_Lessons': { label: 'Lessons', detail: 'Written by you' },
}
const memoryCategoryLabel = (category: string) => MEMORY_CATEGORY_LABELS[category]?.label ?? category.replace(/_/g, ' ').replace('/', ' · ')
// List sections: categories with the same label form one section.
const MEMORY_SECTION_LABELS = [...new Set(MEMORY_CATEGORIES.map(memoryCategoryLabel))]
const CATEGORY_OPTIONS: MenuSelectOption[] = MEMORY_CATEGORIES.map((category) => ({
  value: category,
  label: memoryCategoryLabel(category),
  description: MEMORY_CATEGORY_LABELS[category].detail,
}))
const GLOBAL_LABEL = 'Global'

const memoryFolderLabel = (folder: Folder, hosts: ExecutionHost[]) => (folder.executionHostId || 'local') === 'local' ? folder.name : `${folder.name} · ${hosts.find((host) => host.id === folder.executionHostId)?.label || folder.executionHostId}`
/** "3 hours ago" / "12 Sept" — raw ISO stamps are hard to scan. */
function formatObserved(value: string): string {
  const date = new Date(value)
  if (Number.isNaN(date.getTime())) return value
  const minutes = Math.round((Date.now() - date.getTime()) / 60000)
  if (minutes < 1) return 'just now'
  if (minutes < 60) return `${minutes} min ago`
  if (minutes < 60 * 24) return `${Math.round(minutes / 60)} h ago`
  return date.toLocaleDateString([], { day: 'numeric', month: 'short', year: date.getFullYear() === new Date().getFullYear() ? undefined : 'numeric' })
}
/** Full path stays in the tooltip; the detail shows only the file name. */
const shortFileName = (filePath: string) => `~/…/${filePath.split(/[\\/]/).pop() || filePath}`

const EMPTY_DRAFT: MemoryEntryDraft = {
  category: MEMORY_CATEGORIES[2],
  title: '',
  memory: '',
  evidence: '',
  confidence: 'medium',
  sourceChatId: '',
}

interface MemoryCategoryGroup {
  label: string
  entries: MemoryEntry[]
}

interface MemoryLocationGroup {
  key: string
  label: string
  rootPath: string
  count: number
  sortIndex: number
  categories: MemoryCategoryGroup[]
  entries: MemoryEntry[]
}

function InlineMenu({
  label,
  value,
  options,
  onChange,
}: {
  label: string
  value: string
  options: MenuSelectOption[]
  onChange: (value: string) => void
}) {
  return (
    <SettingsField label={label}>
      <MenuSelect label={label} value={value} options={options} onChange={onChange} />
    </SettingsField>
  )
}

function memoryLocationKey(entry: MemoryEntry, scope: MemoryScope): string {
  if (entry.scopeType === 'global' || entry.scope === 'global') {
    return 'global'
  }

  if (entry.scopeType === 'folder' && entry.folderId) {
    return `folder:${entry.folderId}`
  }

  if (scope.scopeType === 'folder' && scope.folderId) {
    return `folder:${scope.folderId}`
  }

  const rootPath = (entry.rootPath || scope.rootPath || '').trim()
  return rootPath ? `root:${rootPath}` : `scope:${scope.scopeType}:${entry.scope || 'local'}`
}

function memoryLocationLabel(entry: MemoryEntry, scope: MemoryScope): string {
  if (entry.scopeType === 'global' || entry.scope === 'global') {
    return GLOBAL_LABEL
  }

  const scopeLabel = (entry.scopeLabel || '').trim()
  if (scopeLabel) {
    return scopeLabel
  }

  if (scope.scopeType === 'folder') {
    return scope.label
  }

  return 'Project memory'
}

function memoryLocationRootPath(entry: MemoryEntry, scope: MemoryScope): string {
  if (entry.rootPath) {
    return entry.rootPath
  }

  if (entry.scopeType === 'global' || entry.scope === 'global') {
    return 'Global memory root'
  }

  return scope.rootPath
}

function buildMemoryLocationGroups(
  entries: MemoryEntry[],
  scope: MemoryScope | null,
  folders: Folder[],
  hosts: ExecutionHost[],
): MemoryLocationGroup[] {
  if (!scope) {
    return []
  }

  const projectFolders = folders.filter((folder) => folder.directory.trim().length > 0)
  const folderOrder = new Map(projectFolders.map((folder, index) => [folder.id, index]))
  const groups = new Map<string, {
    label: string
    rootPath: string
    sortIndex: number
    entries: MemoryEntry[]
  }>()

  if (scope.scopeType === 'all' || scope.scopeType === 'global') {
    groups.set('global', { label: GLOBAL_LABEL, rootPath: scope.scopeType === 'global' ? scope.rootPath : 'Global memory root', sortIndex: -1, entries: [] })
  }
  if (scope.scopeType === 'all') {
    projectFolders.forEach((folder, index) => groups.set(`folder:${folder.id}`, {
      label: memoryFolderLabel(folder, hosts),
      rootPath: `${folder.directory.replace(/[\\/]+$/, '')}/.UAM`,
      sortIndex: index,
      entries: [],
    }))
  }

  for (const entry of entries) {
    const key = memoryLocationKey(entry, scope)
    const folderIndex = key.startsWith('folder:')
      ? folderOrder.get(key.replace(/^folder:/, ''))
      : undefined
    const sortIndex = key === 'global'
      ? -1
      : folderIndex !== undefined
        ? folderIndex
        : 10000
    const existing = groups.get(key)
    if (existing) {
      existing.entries.push(entry)
      continue
    }

    groups.set(key, {
      label: memoryLocationLabel(entry, scope),
      rootPath: memoryLocationRootPath(entry, scope),
      sortIndex,
      entries: [entry],
    })
  }

  return Array.from(groups.entries())
    .map(([key, group]) => ({
      key,
      label: group.label,
      rootPath: group.rootPath,
      count: group.entries.length,
      sortIndex: group.sortIndex,
      entries: group.entries,
      categories: MEMORY_SECTION_LABELS
        .map((label) => ({
          label,
          entries: group.entries.filter((entry) => memoryCategoryLabel(entry.category) === label),
        }))
        .filter((section) => section.entries.length > 0),
    }))
    .sort((left, right) => {
      if (left.sortIndex !== right.sortIndex) {
        return left.sortIndex - right.sortIndex
      }
      return left.label.localeCompare(right.label)
    })
}

export interface MemoryLibraryHandle { requestLeave(next: () => void): void }

// Location rows: colour follows the active state here instead of inline styles.
const LOCATION_ROW_CLASS = 'relative z-[1] flex w-full min-w-0 items-center gap-2 rounded-md px-2 py-1.5 text-left text-xs text-[var(--text-2)] transition-colors duration-[var(--dur-fast)] data-[active=true]:text-[var(--text)]'

/** One location in the rail. The root path is the tooltip, so the pane never repeats it. */
function LocationRow({ location, countUnknown, active, icon: Icon, onChoose }: { location: MemoryLocationGroup; countUnknown: boolean; active: boolean; icon: LucideIcon; onChoose: () => void }) {
  return (
    <Tooltip label={location.rootPath}>
      <RowButton
        type="button"
        data-active={active}
        aria-current={active ? 'page' : undefined}
        onClick={onChoose}
        className={LOCATION_ROW_CLASS}
      >
        <Icon size={14} aria-hidden style={{ color: active ? 'var(--accent)' : 'var(--text-3)', flexShrink: 0 }} />
        <span className="min-w-0 flex-1 truncate text-xs">{location.label}</span>
        <span className="text-xs tabular-nums" style={{ color: 'var(--text-3)' }}>{countUnknown ? <><span aria-hidden>?</span><span className="sr-only">number of memories unknown</span></> : location.count}</span>
      </RowButton>
    </Tooltip>
  )
}

export const MemoryLibraryModal = forwardRef<MemoryLibraryHandle, { embedded?: boolean }>(function MemoryLibraryModal({ embedded = false }, ref) {
  const liveScope = useAppStore((s) => s.memoryLibraryScope)
  const liveEntries = useAppStore(useShallow((s) => s.memoryLibraryEntries))
  const overlayState = useOverlayState()
  // Keep the last content on screen while the dialog animates closed.
  const lastLibrary = useRef({ scope: liveScope, entries: liveEntries })
  if (liveScope) lastLibrary.current = { scope: liveScope, entries: liveEntries }
  const closing = !liveScope && overlayState === 'closed'
  const memoryLibraryScope = closing ? lastLibrary.current.scope : liveScope
  const memoryLibraryEntries = closing ? lastLibrary.current.entries : liveEntries
  const memoryLibraryLoading = useAppStore((s) => s.memoryLibraryLoading)
  const memoryLibraryError = useAppStore((s) => s.memoryLibraryError)
  const memoryLibraryFailures = useAppStore((s) => s.memoryLibraryFailures)
  const memoryLibraryRemoteLoading = useAppStore((s) => s.memoryLibraryRemoteLoading)
  const closeMemoryLibrary = useAppStore((s) => s.closeMemoryLibrary)
  const refreshMemoryLibrary = useAppStore((s) => s.refreshMemoryLibrary)
  const createMemoryEntry = useAppStore((s) => s.createMemoryEntry)
  const deleteMemoryEntry = useAppStore((s) => s.deleteMemoryEntry)
  const deleteMemoryEntries = useAppStore((s) => s.deleteMemoryEntries)
  const openMemoryRoot = useAppStore((s) => s.openMemoryRoot)
  const revealMemoryEntry = useAppStore((s) => s.revealMemoryEntry)
  const readMemoryEntry = useAppStore((s) => s.readMemoryEntry)
  const folders = useAppStore(useShallow((s) => s.folders))
  const executionHosts = useAppStore(useShallow((s) => s.executionHosts))
  const resourceCollections = useAppStore(useShallow((s) => s.resourceCollections))
  // Strings (not tuples) so useShallow can tell when nothing changed.
  const chatTitles = useAppStore(useShallow((s) => s.sessions.map((session) => `${session.id}\u0000${session.name}`)))
  const chatTitleById = useMemo(() => new Map(chatTitles.map((entry) => {
    const split = entry.indexOf('\u0000')
    return [entry.slice(0, split), entry.slice(split + 1)] as const
  })), [chatTitles])
  const [searchQuery, setSearchQuery] = useState('')
  const [isAdding, setIsAdding] = useState(false)
  const [pendingExit, setPendingExit] = useState<(() => void) | null>(null)
  const exitPrompt = usePresence(Boolean(pendingExit))
  const formPresence = usePresence(!pendingExit)
  const lastPendingExit = useRef<(() => void) | null>(null)
  if (pendingExit) lastPendingExit.current = pendingExit
  const libraryRef = useRef<HTMLDivElement>(null)
  const openAllMemoryLibrary = useAppStore(s => s.openAllMemoryLibrary)
  useEffect(() => {
    if (!embedded) return
    void openAllMemoryLibrary()
    return () => closeMemoryLibrary()
  }, [embedded, openAllMemoryLibrary, closeMemoryLibrary])
  const [draft, setDraft] = useState<MemoryEntryDraft>(EMPTY_DRAFT)
  const [submitting, setSubmitting] = useState(false)
  const submittingRef = useRef(false)
  const [pendingDeleteEntryId, setPendingDeleteEntryId] = useState<string | null>(null)
  // Rows collapsing out before the store removes them.
  const [removingEntryIds, setRemovingEntryIds] = useState<Set<string>>(() => new Set())
  const [pendingMassDeleteEntryIds, setPendingMassDeleteEntryIds] = useState<string[] | null>(null)
  const [selectedLocationKey, setSelectedLocationKey] = useState('')
  const [viewingEntryId, setViewingEntryId] = useState<string | null>(null)
  // Full text is tagged with its entry so a late or previous response never shows under another memory.
  const [fullMemory, setFullMemory] = useState<{ entryId: string; content: string } | null>(null)
  const errorPresence = usePresence(Boolean(memoryLibraryError))
  // Confirmations and the error keep their last content mounted while they animate out.
  const lastDeleteEntry = useRef<MemoryEntry | null>(null)
  const lastMassDeleteIds = useRef<string[]>([])
  const lastError = useRef('')
  // Changing location always returns the pane to the list.
  const chooseLocation = (key: string) => { setSelectedLocationKey(key); setViewingEntryId(null) }
  const draftDirty = JSON.stringify(draft) !== JSON.stringify(EMPTY_DRAFT)
  const requestLeave = useCallback((next: () => void) => {
    if (submittingRef.current) return
    if (isAdding && draftDirty) setPendingExit(() => next)
    else next()
  }, [isAdding, draftDirty])
  useImperativeHandle(ref, () => ({requestLeave}), [requestLeave])
  useEffect(() => {
    if (!isAdding || !draftDirty) return
    const guard = (event: BeforeUnloadEvent) => {event.preventDefault(); event.returnValue = ''}
    window.addEventListener('beforeunload', guard)
    return () => window.removeEventListener('beforeunload', guard)
  }, [isAdding, draftDirty])
  const requestClose = useCallback(() => {
    if (submittingRef.current) return
    if (pendingDeleteEntryId) {
      setPendingDeleteEntryId(null)
      return
    }
    if (pendingMassDeleteEntryIds) {
      setPendingMassDeleteEntryIds(null)
      return
    }
    if (pendingExit) { setPendingExit(null); return }
    if (isAdding) { requestLeave(() => setIsAdding(false)); return }
    if (!embedded) closeMemoryLibrary()
  }, [closeMemoryLibrary, embedded, isAdding, pendingDeleteEntryId, pendingMassDeleteEntryIds, pendingExit, requestLeave])

  useEffect(() => {
    if (!memoryLibraryScope) {
      return
    }

    const handler = (event: KeyboardEvent) => {
      if (event.key === 'Escape' && !event.defaultPrevented) {
        const dialogs = document.querySelectorAll<HTMLElement>('[aria-modal="true"]')
        const top = dialogs.item(dialogs.length - 1)
        if (top && !libraryRef.current?.contains(top)) return
        if (embedded && !isAdding && !pendingExit && !pendingDeleteEntryId && !pendingMassDeleteEntryIds) return
        event.preventDefault()
        requestClose()
      }
    }

    window.addEventListener('keydown', handler)
    return () => window.removeEventListener('keydown', handler)
  }, [memoryLibraryScope, requestClose, embedded, isAdding, pendingExit, pendingDeleteEntryId, pendingMassDeleteEntryIds])

  const filteredEntries = useMemo(() => {
    const query = searchQuery.trim().toLowerCase()
    if (!query) {
      return memoryLibraryEntries
    }

    return memoryLibraryEntries.filter((entry) =>
      [
        entry.title,
        entry.category,
        entry.preview,
        entry.sourceChatId,
        entry.scopeLabel ?? '',
        entry.rootPath ?? '',
      ].some((value) => value.toLowerCase().includes(query))
    )
  }, [memoryLibraryEntries, searchQuery])

  const groupedEntries = useMemo(
    () => buildMemoryLocationGroups(filteredEntries, memoryLibraryScope, folders, executionHosts),
    [filteredEntries, folders, memoryLibraryScope, executionHosts],
  )

  // Same glide as the settings sidebar: one indicator measured against the active location.
  // ponytail: re-measures every commit (bails out when unchanged); add deps if it ever shows in a profile.
  const locationNavRef = useRef<HTMLElement>(null)
  const [locationIndicator, setLocationIndicator] = useState<{ top: number; height: number } | null>(null)
  useLayoutEffect(() => {
    const nav = locationNavRef.current
    if (!nav) return
    const measure = () => {
      const active = nav.querySelector<HTMLElement>('[data-active="true"]')
      const next = active ? { top: active.offsetTop, height: active.offsetHeight } : null
      setLocationIndicator(previous => previous?.top === next?.top && previous?.height === next?.height ? previous : next)
    }
    measure()
    if (typeof ResizeObserver === 'undefined') return
    const observer = new ResizeObserver(measure)
    observer.observe(nav)
    return () => observer.disconnect()
  })
  // Opening a memory swaps the list preview for the complete text; a failure keeps the preview.
  // Declared before the early return below so the hook order stays stable.
  const viewedId = viewingEntryId && memoryLibraryEntries.some((entry) => entry.id === viewingEntryId) ? viewingEntryId : null
  const viewedScopeType = memoryLibraryScope?.scopeType
  const viewedFolderId = memoryLibraryScope?.folderId
  useEffect(() => {
    if (!viewedId || !viewedScopeType) return
    let current = true
    void readMemoryEntry({ scopeType: viewedScopeType, folderId: viewedFolderId ?? '', entryId: viewedId }).then((response) => {
      if (!current) return
      if (response.ok && typeof response.data?.content === 'string') setFullMemory({ entryId: viewedId, content: response.data.content })
      else reportAppFailure('Could not load the full memory.', 'Try again.')
    })
    return () => { current = false }
  }, [viewedId, viewedScopeType, viewedFolderId, readMemoryEntry])
  if (!memoryLibraryScope) {
    if (!embedded) return null
    return memoryLibraryError
      ? <Notice tone="error" dismissible={false} dismissLabel="Dismiss" title="The memory library did not open"
          actions={<Button size="sm" onClick={() => void openAllMemoryLibrary()}>Retry</Button>}>{memoryLibraryError}</Notice>
      : <SettingsLoading label="Loading memory library" rows={3} />
  }

  const isAllMemory = memoryLibraryScope.scopeType === 'all'
  const memoryTitle = memoryLibraryScope.scopeType === 'global'
    ? 'Global memory'
    : isAllMemory
      ? 'All memory'
      : `${memoryLibraryScope.label} memory`
  const targetValue = draft.targetScopeType === 'folder' && draft.targetFolderId
    ? `folder:${draft.targetFolderId}`
    : 'global'
  const targetOptions: MenuSelectOption[] = [
    { value: 'global', label: 'Global memory' },
    ...folders
	  .filter((folder) => folder.directory.trim().length > 0)
      .map((folder) => ({ value: `folder:${folder.id}`, label: memoryFolderLabel(folder, executionHosts) })),
  ]
  const confidenceOptions = MEMORY_CONFIDENCE.map((confidence) => ({ value: confidence, label: confidenceLabel(confidence) }))

  // Rows slide out before the delete runs; a failed delete puts them back.
  const removeWithExit = (ids: string[], remove: () => Promise<boolean>): Promise<boolean> => {
    const run = async () => {
      const ok = await remove()
      setRemovingEntryIds((current) => { const next = new Set(current); ids.forEach((id) => next.delete(id)); return next })
      return ok
    }
    if (!motionAllowed()) return run()
    setRemovingEntryIds((current) => new Set([...current, ...ids]))
    return new Promise((resolve) => window.setTimeout(() => resolve(run()), scaledMs(EXIT_MS)))
  }

  const submitDraft = async () => {
    if (submittingRef.current || !draft.title.trim() || !draft.memory.trim()) {
      return false
    }

    submittingRef.current = true
    setSubmitting(true)
    const saveDraft: MemoryEntryDraft = {
      ...draft,
      title: draft.title.trim(),
      memory: draft.memory.trim(),
      evidence: draft.evidence.trim(),
      sourceChatId: draft.sourceChatId.trim(),
    }
    if (isAllMemory && !saveDraft.targetScopeType) {
      saveDraft.targetScopeType = 'global'
      saveDraft.targetFolderId = ''
    }
    let ok = false
    let failure = ''
    try {
      ok = await createMemoryEntry(saveDraft)
    } catch (error) {
      failure = error instanceof Error ? error.message : ''
    } finally {
      submittingRef.current = false
      setSubmitting(false)
    }

    if (!ok) {
      // A store error is already shown in the Notice above; report only failures the store did not hold.
      if (!useAppStore.getState().memoryLibraryError) reportAppFailure('Could not save memory.', failure || 'Try again.')
      return false
    }

    reportAppNotice(`Saved “${saveDraft.title}”.`, 'success')
    setDraft(EMPTY_DRAFT)
    setIsAdding(false)
    return true
  }

  const pendingDelete = memoryLibraryEntries.find((entry) => entry.id === pendingDeleteEntryId) ?? null
  if (pendingDelete) lastDeleteEntry.current = pendingDelete
  const deleteShown = pendingDelete ?? lastDeleteEntry.current
  if (pendingMassDeleteEntryIds) lastMassDeleteIds.current = pendingMassDeleteEntryIds
  const massDeleteIds = lastMassDeleteIds.current
  const pendingMassDeleteCount = massDeleteIds.length
  if (memoryLibraryError) lastError.current = memoryLibraryError
  const hasSearchQuery = searchQuery.trim().length > 0
  const requestedLocation = groupedEntries.find((location) => location.key === selectedLocationKey) ?? groupedEntries[0]
  const selectedLocation = hasSearchQuery && requestedLocation?.count === 0
    ? groupedEntries.find((location) => location.count > 0) ?? requestedLocation
    : requestedLocation
  const visibleEntryIds = selectedLocation?.entries.map((entry) => entry.id) ?? []
  const viewingEntry = viewingEntryId ? memoryLibraryEntries.find((entry) => entry.id === viewingEntryId) ?? null : null
  const groupedFolderIds = new Set(resourceCollections.flatMap((collection) => collection.references
    .filter((reference) => reference.type === 'workspace-folder')
    .map((reference) => reference.target)))
  const unassignedLocations = isAllMemory
    ? groupedEntries.filter((location) => location.key.startsWith('folder:') && !groupedFolderIds.has(location.key.slice(7)))
    : []
  const addSaveReason = !draft.title.trim()
    ? 'Add a title to save'
    : !draft.memory.trim() ? 'Add the memory text to save' : undefined
  const pendingCountLabel = `${pendingMassDeleteCount} ${pendingMassDeleteCount === 1 ? 'memory' : 'memories'}`

  // A location that could not be read, or has not answered yet, must not claim to be empty.
  const failureOf = (location?: MemoryLocationGroup) => memoryLibraryFailures.find((failure) => location?.key === (failure.scopeType === 'global' ? 'global' : `folder:${failure.folderId}`))
  const isPending = (location?: MemoryLocationGroup) => memoryLibraryRemoteLoading &&
    (folders.find((folder) => location?.key === `folder:${folder.id}`)?.executionHostId || 'local') !== 'local'
  const listNavItem = (location: MemoryLocationGroup, icon: LucideIcon) => (
    <LocationRow key={location.key} location={location} countUnknown={location.count === 0 && Boolean(failureOf(location) || isPending(location))} active={location.key === selectedLocation?.key} icon={icon} onChoose={() => chooseLocation(location.key)} />
  )

  const addForm = (
    <div role="group" aria-label="New memory" className="grid gap-3">
      {/* The unsaved-memory prompt is a step in this pane, not a second dialog. The form stays mounted under it. */}
      {exitPrompt.mounted && (
        <div role="group" aria-label="Unsaved memory" data-state={exitPrompt.closing ? 'closed' : 'open'} className="uam-memory-exit space-y-4">
          <p className="text-sm font-semibold">Save this memory before leaving?</p>
          <div className="flex justify-end gap-2"><Button autoFocus disabled={submitting} onClick={() => setPendingExit(null)}>Go back</Button><Button variant="danger" disabled={submitting} onClick={() => {const next=lastPendingExit.current; setPendingExit(null); setDraft(EMPTY_DRAFT); setIsAdding(false); next?.()}}>Discard</Button><Button variant="primary" disabled={submitting || !draft.title.trim() || !draft.memory.trim()} onClick={async () => { if(await submitDraft()) {const next = lastPendingExit.current; setPendingExit(null); next?.()} }}>Save and leave</Button></div>
        </div>
      )}
      {/* No typing while it saves: the form closes with the saved memory, so later text would be lost. */}
      <fieldset disabled={submitting} hidden={!formPresence.mounted} data-state={formPresence.closing ? 'closed' : 'open'} className="uam-memory-form m-0 grid min-w-0 gap-3 border-0 p-0">
        <SettingsField label="Title" htmlFor="memory-draft-title">
          <input
            id="memory-draft-title"
            autoFocus
            aria-label="Title"
            value={draft.title}
            onChange={(event) => {
              const value = event.currentTarget.value
              setDraft((current) => ({ ...current, title: value }))
            }}
            className="uam-field"
          />
        </SettingsField>

        <SettingsField label="Memory" htmlFor="memory-draft-memory">
          <textarea
            id="memory-draft-memory"
            value={draft.memory}
            onChange={(event) => {
              const value = event.currentTarget.value
              setDraft((current) => ({ ...current, memory: value }))
            }}
            rows={4}
            className="uam-field uam-field--area uam-memory-body"
          />
        </SettingsField>

        <div className="flex gap-2">
          {isAllMemory && (
            <div className="min-w-0 flex-1">
              <InlineMenu
                label="Save to"
                value={targetValue}
                options={targetOptions}
                onChange={(value) => {
                  if (value === 'global') {
                    setDraft((current) => ({ ...current, targetScopeType: 'global', targetFolderId: '' }))
                    return
                  }
                  const folderId = value.replace(/^folder:/, '')
                  setDraft((current) => ({ ...current, targetScopeType: 'folder', targetFolderId: folderId }))
                }}
              />
            </div>
          )}
          <div className="min-w-0 flex-1">
            <InlineMenu
              label="Category"
              value={draft.category}
              options={CATEGORY_OPTIONS}
              onChange={(value) => {
                setDraft((current) => ({ ...current, category: value }))
              }}
            />
          </div>
          <div className="min-w-0 flex-1">
            <InlineMenu
              label="Confidence"
              value={draft.confidence}
              options={confidenceOptions}
              onChange={(value) => {
                setDraft((current) => ({ ...current, confidence: value }))
              }}
            />
          </div>
        </div>

        <Disclosure summary="More details">
          <div className="grid gap-3 pt-3">
            <SettingsField label="Evidence" htmlFor="memory-draft-evidence">
              <textarea
                id="memory-draft-evidence"
                value={draft.evidence}
                onChange={(event) => {
                  const value = event.currentTarget.value
                  setDraft((current) => ({ ...current, evidence: value }))
                }}
                rows={3}
                className="uam-field uam-field--area"
              />
            </SettingsField>

            <SettingsField label="Source chat" htmlFor="memory-draft-source-chat">
              <input
                id="memory-draft-source-chat"
                value={draft.sourceChatId}
                onChange={(event) => {
                  const value = event.currentTarget.value
                  setDraft((current) => ({ ...current, sourceChatId: value }))
                }}
                className="uam-field"
              />
            </SettingsField>
          </div>
        </Disclosure>

        <div className="flex items-center justify-end gap-2">
          <Button variant="secondary" size="sm" disabled={submitting} onClick={requestClose}>Cancel</Button>
          <SaveButton
            saving={submitting}
            pendingLabel="Saving..."
            disabled={submitting || Boolean(addSaveReason)}
            disabledReason={submitting ? undefined : addSaveReason}
            onClick={() => void submitDraft()}
          >
            Save memory
          </SaveButton>
        </div>
      </fieldset>
    </div>
  )

  const detailView = viewingEntry && (
    <div key={viewingEntry.id} className="grid gap-4">
      <div className="uam-memory-detail__title">{viewingEntry.title}</div>
      <div className="flex flex-wrap gap-1.5">
        <span className="uam-chip uam-chip--sm">{memoryCategoryLabel(viewingEntry.category)}</span>
        <span className="uam-chip uam-chip--sm" data-tone={viewingEntry.confidence === 'low' ? 'danger' : undefined}>{confidenceLabel(viewingEntry.confidence)} confidence</span>
        <span className="uam-chip uam-chip--sm">{memoryLocationLabel(viewingEntry, memoryLibraryScope)}</span>
      </div>
      <p className="uam-store-markdown whitespace-pre-line">{(fullMemory?.entryId === viewingEntry.id ? fullMemory.content : viewingEntry.preview) || 'No preview available.'}</p>
      <Disclosure summary="Details">
        <dl className="grid grid-cols-[max-content_minmax(0,1fr)] items-center gap-x-4 gap-y-2 pt-3 text-xs" style={{ color: 'var(--text-3)' }}>
          <dt>Occurrences</dt><dd style={{ color: 'var(--text-2)' }}>{viewingEntry.occurrenceCount}</dd>
          {viewingEntry.sourceChatId && <><dt>Source chat</dt><dd style={{ color: 'var(--text-2)' }}>{chatTitleById.get(viewingEntry.sourceChatId) ?? viewingEntry.sourceChatId}</dd></>}
          {viewingEntry.lastObserved && <><dt>Last seen</dt><dd style={{ color: 'var(--text-2)' }} title={viewingEntry.lastObserved}>{formatObserved(viewingEntry.lastObserved)}</dd></>}
          <dt>File</dt>
          <dd className="flex min-w-0 items-center gap-2" style={{ color: 'var(--text-2)' }}>
            <Tooltip label={viewingEntry.filePath}><span className="uam-store-path min-w-0 truncate">{shortFileName(viewingEntry.filePath)}</span></Tooltip>
            <IconButton size="sm" icon={<FolderOpen size={14} />} label="Reveal in Finder" onClick={() => void revealMemoryEntry(viewingEntry.id)} />
          </dd>
        </dl>
      </Disclosure>
    </div>
  )

  const unreadableView = (
    <div className="flex h-full min-h-[200px] items-center justify-center text-center">
      <p className="text-sm" style={{ color: 'var(--text-3)' }}>The memory saved here could not be read. Nothing was deleted.</p>
    </div>
  )

  const listView = selectedLocation && (
    <div key={selectedLocation.key} className="grid gap-5">
      {selectedLocation.categories.map(({ label, entries }) => (
        <section key={`${selectedLocation.key}:${label}`}>
          <div className="mb-1 flex items-baseline justify-between gap-2 px-3">
            <div className="uam-label uam-set-section__title">{label}</div>
            <span className="text-xs tabular-nums" style={{ color: 'var(--text-3)' }}>{entries.length}</span>
          </div>
          <div className="grid">
            {entries.map((entry) => (
              <div key={entry.id} className="uam-memory-row" data-state={removingEntryIds.has(entry.id) ? 'closed' : 'open'}>
                <RowButton className="uam-memory-row__open" onClick={() => setViewingEntryId(entry.id)}>
                  <span className="uam-memory-row__title">{entry.title}</span>
                  <span className="uam-memory-row__summary">{entry.preview || 'No preview available.'}</span>
                </RowButton>
                <span className="uam-memory-row__meta" title={entry.lastObserved || undefined}>{entry.lastObserved ? formatObserved(entry.lastObserved) : ''}</span>
                <div className="uam-memory-row__actions">
                  <IconButton size="sm" icon={<ExternalLink size={14} />} label={`Reveal ${entry.title} file`} onClick={() => void revealMemoryEntry(entry.id)} />
                  <IconButton size="sm" icon={<X size={14} />} label={`Delete ${entry.title}`} onClick={() => setPendingDeleteEntryId(entry.id)} />
                </div>
              </div>
            ))}
          </div>
        </section>
      ))}
    </div>
  )

  const emptyView = (
    <div className="flex h-full min-h-[200px] flex-col items-center justify-center gap-3 text-center">
      <p className="text-sm" style={{ color: 'var(--text-3)' }}>{hasSearchQuery ? 'No memory matches this search.' : 'No memory saved here yet.'}</p>
      <Reveal open={!hasSearchQuery}><Button variant="primary" size="sm" leadingIcon={<Plus size={14} aria-hidden />} onClick={() => setIsAdding(true)}>New memory</Button></Reveal>
    </div>
  )

  const selectedFailure = failureOf(selectedLocation)
  const loadingView = memoryLibraryLoading || (isPending(selectedLocation) && !selectedFailure)
  const hasEntries = Boolean(selectedLocation && selectedLocation.entries.length > 0)
  const renderBody = (): ReactNode => {
    if (isAdding) return addForm
    if (viewingEntry) return detailView
    // A refresh keeps the shown list in place; the skeleton is only for a list not read yet.
    if (loadingView && !hasEntries) return <SettingsLoadingRows label="Loading memory library" rows={4} />
    if (!hasEntries && selectedFailure) return unreadableView
    if (!hasEntries) return memoryLibraryError ? null : emptyView
    return listView
  }
  const bodyKey = isAdding ? 'add' : viewingEntry ? `entry:${viewingEntry.id}` : !hasEntries ? (loadingView ? 'loading' : selectedFailure ? 'unreadable' : 'empty') : `list:${selectedLocation!.key}`
  const toolbarKey = isAdding ? 'add' : viewingEntry ? 'entry' : 'list'

  const toolbar = isAdding ? (
    <>
      <IconButton icon={<ArrowLeft size={15} />} label="Back" disabled={submitting} onClick={requestClose} />
      <div className="min-w-0 flex-1 truncate text-sm font-semibold" style={{ color: 'var(--text)' }}>New memory</div>
    </>
  ) : viewingEntry ? (
    <>
      <IconButton icon={<ArrowLeft size={15} />} label="Back" onClick={() => setViewingEntryId(null)} />
      <div className="flex-1" />
      <IconButton icon={<ExternalLink size={15} />} label="Open externally" onClick={() => void revealMemoryEntry(viewingEntry.id)} />
      <IconButton variant="danger" icon={<Trash2 size={15} />} label={`Delete ${viewingEntry.title}`} onClick={() => setPendingDeleteEntryId(viewingEntry.id)} />
    </>
  ) : (
    <>
      <label className="uam-field uam-search-field uam-store-search flex min-w-0 flex-1 items-center gap-2">
        <Search size={14} aria-hidden style={{ color: 'var(--text-3)' }} />
        <input
          aria-label="Search memory library"
          value={searchQuery}
          onChange={(event) => setSearchQuery(event.currentTarget.value)}
          placeholder="Search memory"
          className="min-w-0 flex-1 bg-transparent text-sm text-[var(--text)] outline-none"
        />
      </label>
      <Reveal as="span" open={!isAllMemory}><IconButton icon={<FolderOpen size={15} />} label="Open memory root" onClick={() => void openMemoryRoot()} /></Reveal>
      <IconButton icon={<RefreshCw size={15} className={memoryLibraryLoading ? 'animate-spin motion-reduce:animate-none' : undefined} />} label="Refresh memory library" aria-busy={memoryLibraryLoading || undefined} disabled={memoryLibraryLoading} disabledReason="Refreshing memory library" onClick={() => void refreshMemoryLibrary()} />
      <div className="shrink-0 uam-more-menu">
        <MenuSelect
          label="More memory actions"
          value=""
          placeholder="⋯"
          disabled={memoryLibraryLoading || visibleEntryIds.length === 0}
          options={[{ value: 'delete-all', label: hasSearchQuery ? 'Delete matches…' : 'Delete all in this location…' }]}
          onChange={() => setPendingMassDeleteEntryIds(visibleEntryIds)}
        />
      </div>
      <Button variant="primary" size="sm" leadingIcon={<Plus size={14} aria-hidden />} onClick={() => setIsAdding(true)}>New memory</Button>
    </>
  )

  const panel = (
      <div
        ref={libraryRef}
        role={embedded ? "region" : "dialog"}
        aria-modal={embedded ? undefined : true}
        aria-label={memoryTitle}
        tabIndex={-1}
        className={embedded ? "uam-set-card uam-set-card--flush flex flex-col min-h-0 h-full" : "flex w-full max-w-6xl flex-col overflow-hidden rounded-lg border border-[var(--border-bright)] bg-[var(--surface)] shadow-[var(--elev-3)] h-[min(780px,calc(100vh-2rem))]"}
        style={embedded ? { minHeight: 0 } : undefined}
      >
        {!embedded && <div
          className="flex items-center justify-between px-5 py-4"
          style={{ borderBottom: '1px solid var(--border)' }}
        >
          <div>
            <div className="text-sm font-semibold" style={{ color: 'var(--text)' }}>
              {memoryTitle}
            </div>
            <div className="text-xs mt-1" style={{ color: 'var(--text-3)' }}>
              {memoryLibraryScope.rootPath}
            </div>
          </div>
          <IconButton
            icon={<X size={16} />}
            label="Close memory library"
            onClick={requestClose}
          />
        </div>}

        <div className="grid grid-cols-[220px_minmax(0,1fr)] flex-1 min-h-0">
          <aside className="min-w-0 overflow-y-auto overflow-x-hidden p-3" style={{ borderRight: '1px solid var(--border)' }}>
            <Reveal open={groupedEntries.length > 0}>
              <nav ref={locationNavRef} aria-label="Memory locations" className="uam-settings-nav grid gap-1 min-w-0">
                {locationIndicator && <span aria-hidden className="uam-settings-nav__indicator uam-selected-item" style={{ transform: `translateY(${locationIndicator.top}px)`, height: locationIndicator.height }} />}
                {groupedEntries.filter((location) => location.key === 'global').map((location) => listNavItem(location, Globe))}
                {isAllMemory && resourceCollections.map((collection) => {
                  const locations = collection.references.flatMap((reference) => {
                    if (reference.type !== 'workspace-folder') return []
                    const location = groupedEntries.find((group) => group.key === `folder:${reference.target}`)
                    return location ? [location] : []
                  })
                  return (
                    <Reveal key={collection.id} open={locations.length > 0}>
                      <div className="mt-3">
                        <div className="uam-label uam-set-section__title uam-store-truncate px-2 py-1" title={collection.name}>{collection.name}</div>
                        <div className="grid gap-0.5">
                          {locations.map((location) => listNavItem(location, FolderOpen))}
                        </div>
                      </div>
                    </Reveal>
                  )
                })}
                <Reveal open={unassignedLocations.length > 0}>
                  <div className="mt-3">
                    <div className="uam-label uam-set-section__title px-2 py-1">Workspaces</div>
                    {unassignedLocations.map((location) => listNavItem(location, FolderOpen))}
                  </div>
                </Reveal>
              </nav>
            </Reveal>
          </aside>

          <div className="flex min-h-0 min-w-0 flex-col">
            <div className="uam-store-toolbar">
              <Swap swapKey={toolbarKey} className="h-full min-w-0 flex-1">
                <div className="flex h-full items-center gap-2">{toolbar}</div>
              </Swap>
            </div>

            <div className="flex min-h-0 flex-1 flex-col overflow-y-auto p-4">
              {errorPresence.mounted && (
                <div data-state={errorPresence.closing ? 'closed' : 'open'} className="uam-presence mb-4">
                  <Notice tone="error" dismissLabel="Dismiss memory error" onDismiss={() => useAppStore.setState({ memoryLibraryError: '' })}
                    actions={<Button size="sm" disabled={memoryLibraryLoading} onClick={() => void refreshMemoryLibrary()}>Retry</Button>}>
                    {lastError.current}
                  </Notice>
                </div>
              )}
              {memoryLibraryFailures.length > 0 && !isAdding && !viewingEntry && (
                <div className="mb-4">
                  <Notice tone="warning" dismissible={false}
                    title={memoryLibraryFailures.length === 1 ? `Memory in ${memoryLibraryFailures[0].label} could not be read.` : `Memory in ${memoryLibraryFailures.length} locations could not be read.`}
                    actions={<Button size="sm" variant="ghost" disabled={memoryLibraryLoading || memoryLibraryRemoteLoading} onClick={() => void refreshMemoryLibrary()}>Try again</Button>}
                    details={memoryLibraryFailures.map((failure) => <div key={`${failure.scopeType}:${failure.folderId}`}>{failure.label}: {failure.error}</div>)}>
                    All other memories are shown.
                  </Notice>
                </div>
              )}
              <Swap swapKey={bodyKey} className="min-h-0 flex-1">{renderBody()}</Swap>
            </div>
          </div>
        </div>

        {/* Destructive confirmations: the library is a page inside Settings, so one confirm dialog is allowed here. */}
        <ConfirmDialog
          open={Boolean(pendingDeleteEntryId)}
          title="Delete memory entry?"
          label="Delete memory entry"
          tone="danger"
          confirmLabel="Delete memory"
          onCancel={() => setPendingDeleteEntryId(null)}
          onConfirm={() => {
            const entry = deleteShown
            setPendingDeleteEntryId(null)
            if (!entry) return
            void removeWithExit([entry.id], () => deleteMemoryEntry(entry.id)).then((ok) => { if (ok) reportAppNotice(`Deleted “${entry.title}”.`, 'success') })
          }}
        >
          This permanently deletes &quot;{deleteShown?.title}&quot; and its file. This cannot be undone.
        </ConfirmDialog>
        <ConfirmDialog
          open={Boolean(pendingMassDeleteEntryIds)}
          title={hasSearchQuery ? 'Delete matching memories?' : 'Delete all memories?'}
          label={hasSearchQuery ? 'Delete matching memories' : 'Delete all memories'}
          tone="danger"
          confirmLabel={`Delete ${pendingCountLabel}`}
          onCancel={() => setPendingMassDeleteEntryIds(null)}
          onConfirm={() => {
            const count = pendingMassDeleteCount
            void deleteMemoryEntries(massDeleteIds).then((ok) => { if (ok) reportAppNotice(`Deleted ${count} ${count === 1 ? 'memory' : 'memories'}.`, 'success') })
            setPendingMassDeleteEntryIds(null)
          }}
        >
          This permanently deletes {pendingMassDeleteCount} memory {pendingMassDeleteCount === 1 ? 'entry' : 'entries'}. This cannot be undone.
        </ConfirmDialog>
      </div>
  )
  // Embedded in Settings it sits in the page; standalone it is an Overlay dialog.
  return embedded
    ? <div className="h-full min-h-0">{panel}</div>
    : <Overlay open zIndex={50} onBackdropMouseDown={requestClose}>{panel}</Overlay>
})
