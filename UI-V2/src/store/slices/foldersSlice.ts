import type { Folder, RemoteDirectoryBrowseResult, RemoteDirectoryListing, WorkspaceFolderRecoveryPreview } from '../../types/session'
import type { MemoryEntry, MemoryEntryDraft, MemoryLocationFailure, MemoryScope, MemoryScanCandidate } from '../../types/memory'
import type { MarkdownStoreConflictAction, MarkdownStoreDraft, MarkdownStoreEntry, MarkdownStoreImportCandidate, MarkdownStoreImportResult } from '../../types/markdownStore'
import { boundedRead, sendWhenRemoteStopSettles, sendToCEF, isCefContext, createRequestId } from '../../ipc/cefBridge'
import { pendingRequestIdsByKey } from '../push/pushBuffers'
import {
  clearPendingRequest,
  isLatestPendingRequest,
  rememberPendingRequest,
} from '../cpp/reconcile'
import type { ComputePool, ComputePoolUsage, CppFolder, CppPendingDeletion, HostAdmissionSettings, HostAdmissionUsage, PullRequestWatch, ShellAction, TimerNotice } from '../cpp/types'
import { DEFAULT_HOST_ADMISSION } from '../cpp/sanitizers'
import { EMPTY_HOST_LOAD, type ExecutionHostLoad } from '../../types/hostLoad'
import { DEFAULT_PROVIDER_ID } from '../../utils/providerMetadata'
import type { ZustandSet, ZustandGet } from '../storeTypes'
import { deleteSessionsFromState } from './sessionsSlice'
import { discardPendingPushesForChats } from '../push/pushBuffers'
import { removeChatsFromGrid } from '../../utils/chatGridStorage'
import { removeComposerDrafts } from '../../utils/composerDraftStorage'
import { failureDetail, reportAppFailure, reportDeletionRejections, type DeletionRejection } from '../../utils/appFailure'

let folderCounter = 10
/** The newest Skills library listing; one it superseded resolves with it. */
let latestMarkdownStoreRefresh: Promise<boolean> = Promise.resolve(true)

function makeId(prefix: string, counter: number) {
  return `${prefix}-${counter}`
}

export function createFoldersSlice(set: ZustandSet, get: ZustandGet) {
  // Each opening owns its candidate read; a reply for a closed or reopened chooser is ignored.
  let memoryScanReadGeneration = 0
  async function deleteWorkspaceFolders(ids: string[], action: 'deleteFolder' | 'deleteFolders'): Promise<boolean> {
    set({ workspaceDeletionError: '' })
    const folderIds = new Set(ids.map((id) => id.trim()))
    if (folderIds.size === 0 || folderIds.has('')) {
      set({ workspaceDeletionError: 'Choose at least one workspace to delete.' })
      return false
    }
    const snapshot = get()
    if (isCefContext() && [...folderIds].some((id) => !snapshot.folders.some((folder) => folder.id === id))) {
      set({ workspaceDeletionError: 'A selected workspace no longer exists. Select the remaining workspaces again.' })
      return false
    }
    let deletedFolderIds = folderIds
    let refused = false
    let selectedChatId: string | null | undefined
    let confirmedChatIds: string[] = []
    if (isCefContext()) {
      const response = await sendWhenRemoteStopSettles<{ deletedChatIds?: string[]; deletedFolderIds?: string[]; rejected?: DeletionRejection[]; selectedChatId?: string | null }>({
        action,
        payload: action === 'deleteFolder' ? { folderId: [...folderIds][0] } : { folderIds: [...folderIds] },
        requestId: createRequestId(action),
      })
      if (!response.ok) {
        set({ workspaceDeletionError: response.error || 'The workspaces could not be deleted.' })
        return false
      }
      selectedChatId = response.data?.selectedChatId
      // Workspaces refused by their safeguards stay; the rest of the selection is deleted.
      const confirmedFolderIds = response.data?.deletedFolderIds
      if (Array.isArray(confirmedFolderIds)) deletedFolderIds = new Set(confirmedFolderIds.filter((id) => typeof id === 'string').map((id) => id.trim()))
      refused = reportDeletionRejections(response.data?.rejected, (id) => snapshot.folders.find((folder) => folder.id === id)?.name, 'workspaces', folderIds.size)
      // The native transaction also deletes hidden goal iterations and agent transcripts.
      confirmedChatIds = response.data?.deletedChatIds ?? []
    }
    const deletedSessionIds = new Set([...snapshot.sessions.filter((session) => session.folderId && deletedFolderIds.has(session.folderId)).map((session) => session.id), ...confirmedChatIds])
    discardPendingPushesForChats(deletedSessionIds)
    set((state) => ({
      ...deleteSessionsFromState(state, deletedSessionIds, selectedChatId),
      folders: state.folders.filter((folder) => !deletedFolderIds.has(folder.id)),
    }))
    removeChatsFromGrid(deletedSessionIds)
    removeComposerDrafts(deletedSessionIds)
    return !refused
  }

  // Opening and refreshing share ownership: only the latest visible-library request may apply.
  async function loadMemoryLibrary(scope: Pick<MemoryScope, 'scopeType' | 'folderId'>, fallbackError: string): Promise<boolean> {
    const requestKey = 'listMemoryEntries:visible'
    const list = async (localOnly: boolean): Promise<{ applied: boolean; remoteWorkspaceCount: number }> => {
      const requestId = createRequestId('listMemoryEntries')
      rememberPendingRequest(requestKey, requestId)
      const response = await sendToCEF<{ scope?: MemoryScope; entries?: MemoryEntry[]; failures?: MemoryLocationFailure[]; remoteWorkspaceCount?: number }>({
        action: 'listMemoryEntries',
        payload: { scopeType: scope.scopeType, folderId: scope.folderId, ...(localOnly ? { localOnly } : {}), requestId },
        requestId,
      })
      const stale = { applied: false, remoteWorkspaceCount: 0 }
      if (!isLatestPendingRequest(requestKey, response.requestId)) return stale
      clearPendingRequest(requestKey, response.requestId)
      const data = response.data
      if (!response.ok || !data?.scope) {
        set({ memoryLibraryLoading: false, memoryLibraryRemoteLoading: false, memoryLibraryError: response.error ?? fallbackError })
        return stale
      }
      const remoteWorkspaceCount = localOnly ? data.remoteWorkspaceCount ?? 0 : 0
      const entries = data.entries ?? []
      const loadedScope = data.scope
      set((state) => ({
        memoryLibraryScope: loadedScope,
        // SSH memories already shown stay in place until their hosts have answered again.
        memoryLibraryEntries: remoteWorkspaceCount > 0 ? [...entries, ...state.memoryLibraryEntries.filter((entry) => entry.id.startsWith('remote:'))] : entries,
        memoryLibraryFailures: remoteWorkspaceCount > 0 ? [...(data.failures ?? []), ...state.memoryLibraryFailures.filter((failure) => !(data.failures ?? []).some((next) => next.folderId === failure.folderId))] : data.failures ?? [],
        memoryLibraryRemoteLoading: remoteWorkspaceCount > 0,
        memoryLibraryLoading: false,
        memoryLibraryError: '',
      }))
      return { applied: true, remoteWorkspaceCount }
    }
    const { applied, remoteWorkspaceCount } = await list(scope.scopeType === 'all')
    // SSH hosts can take a while to answer, so this computer's memories are usable meanwhile.
    if (remoteWorkspaceCount > 0) void list(false)
    return applied
  }

  return {
    markdownStoreDirectory: '',
    memoryLibraryScope: null as MemoryScope | null,
    memoryLibraryEntries: [] as MemoryEntry[],
    memoryLibraryLoading: false,
    memoryLibraryError: '',
    memoryLibraryFailures: [] as MemoryLocationFailure[],
    memoryLibraryRemoteLoading: false,
    isMemoryScanModalOpen: false,
    memoryScanCandidates: [] as MemoryScanCandidate[],
    selectedMemoryScanChatIds: [] as string[],
    memoryScanLoading: false,
    memoryScanLoadError: '',
    memoryScanRunning: false,
    memoryScanError: '',
    isMarkdownStoreOpen: false,
    markdownStoreEntries: [] as MarkdownStoreEntry[],
    markdownStoreLoading: false,
    markdownStoreError: '',
    markdownStoreAttachedBySessionId: {} as Record<string, MarkdownStoreEntry[]>,
    shellActions: [] as ShellAction[],
    computePools: [] as ComputePool[],
    computePoolUsage: {} as ComputePoolUsage,
    hostAdmission: { ...DEFAULT_HOST_ADMISSION } as HostAdmissionSettings,
    hostAdmissionUsage: {} as HostAdmissionUsage,
    executionHostLoad: EMPTY_HOST_LOAD as ExecutionHostLoad,
    prWatches: [] as PullRequestWatch[],
    timerNotices: [] as TimerNotice[],
    shellActionNotification: '',
    pendingDeletion: null as CppPendingDeletion | null,
    workspaceFolderRecoveryError: '',
    workspaceDeletionError: '',

    addFolder: (name: string, _parentId: string | null, directory: string, executionHostId = 'local') => {
      if (isCefContext()) {
        return sendToCEF<CppFolder>({ action: 'createFolder', payload: { title: name, directory, executionHostId } }).then((resp) => {
          if (!resp.ok || !resp.data?.id) {
            if (!resp.ok) console.error('[CEF] createFolder failed:', resp.error)
            return false
          }

          set((state) => {
            if (state.folders.some((folder) => folder.id === resp.data!.id)) {
              return {}
            }

            const createdFolder: Folder = {
              id: resp.data!.id,
              name: resp.data!.title,
              parentId: null,
              directory: resp.data!.directory ?? '',
              executionHostId: resp.data!.executionHostId || 'local',
              isExpanded: !resp.data!.collapsed,
              createdAt: new Date(),
            }

            return {
              folders: [...state.folders, createdFolder],
            }
          })
          return true
        })
      }

      folderCounter++
      const folder: Folder = {
        id: makeId('f', folderCounter),
        name,
        parentId: null,
        directory,
        executionHostId,
        isExpanded: true,
        createdAt: new Date(),
      }
      set((state) => ({ folders: [...state.folders, folder] }))
      return Promise.resolve(true)
    },

    toggleFolder: (id: string) => {
      if (isCefContext()) {
        const currentFolder = get().folders.find((folder) => folder.id === id)
        if (!currentFolder) {
          return
        }

        const requestKey = `toggleFolder:${id}`
        const requestId = createRequestId('toggleFolder')
        rememberPendingRequest(requestKey, requestId)
        const previousExpanded = currentFolder.isExpanded
        set((state) => ({
          folders: state.folders.map((f) =>
            f.id === id ? { ...f, isExpanded: !f.isExpanded } : f
          ),
        }))
        sendToCEF({ action: 'toggleFolder', payload: { folderId: id }, requestId }).then((resp) => {
          if (resp.ok) {
            clearPendingRequest(requestKey, resp.requestId)
            return
          }

          if (!isLatestPendingRequest(requestKey, resp.requestId)) {
            return
          }

          set((state) => ({
            folders: state.folders.map((f) =>
              f.id === id ? { ...f, isExpanded: previousExpanded } : f
            ),
          }))
          pendingRequestIdsByKey.delete(requestKey)
        })
        return
      }

      set((state) => ({
        folders: state.folders.map((f) =>
          f.id === id ? { ...f, isExpanded: !f.isExpanded } : f
        ),
      }))
    },

    reorderFolders: async (folderIds: string[]): Promise<boolean> => {
      const previous = get().folders
      const byId = new Map(previous.map((folder) => [folder.id, folder]))
      const seen = new Set<string>()
      const ordered = folderIds.filter((id) => byId.has(id) && !seen.has(id) && (seen.add(id), true))
      ordered.push(...previous.filter((folder) => !seen.has(folder.id)).map((folder) => folder.id))
      const expected = previous.map((folder) => folder.id)
      if (JSON.stringify(expected) === JSON.stringify(ordered)) return true
      return get().applyOrganizationChange({ kind: 'folderOrder', expected, replacement: ordered })
    },

    rescanFolderChats: async (id: string): Promise<boolean> => {
      if (!isCefContext()) return true
      const response = await sendToCEF<{ success?: boolean; partial?: boolean; reviewStartupImports?: boolean }>({
        action: 'rescanFolderChats',
        payload: { folderId: id },
        requestId: createRequestId('rescanFolderChats'),
      })
      if (response.ok && response.data?.reviewStartupImports) get().openStartupNativeImportReview(id)
      return response.ok && (response.data?.success !== false || response.data?.partial === true)
    },

    previewUnsortedWorkspaceFolders: async (): Promise<WorkspaceFolderRecoveryPreview | null> => {
      if (!isCefContext()) {
        set({ workspaceFolderRecoveryError: 'Workspace recovery is available in the desktop app.' })
        return null
      }
      set({ workspaceFolderRecoveryError: '' })
      const response = await sendToCEF<WorkspaceFolderRecoveryPreview>({ action: 'previewUnsortedWorkspaceFolders' })
      if (!response.ok || !response.data) {
        set({ workspaceFolderRecoveryError: response.error ?? 'Could not inspect Unsorted chats.' })
        return null
      }
      return response.data
    },

    rebuildUnsortedWorkspaceFolders: async (): Promise<boolean> => {
      if (!isCefContext()) {
        set({ workspaceFolderRecoveryError: 'Workspace recovery is available in the desktop app.' })
        return false
      }
      set({ workspaceFolderRecoveryError: '' })
      const response = await sendToCEF({ action: 'rebuildUnsortedWorkspaceFolders' })
      if (!response.ok) {
        set({ workspaceFolderRecoveryError: response.error ?? 'Could not rebuild workspace folders.' })
        return false
      }
      return true
    },

    renameFolder: async (id: string, name: string, directory: string): Promise<boolean> => {
      if (isCefContext()) {
        const previousFolder = get().folders.find((folder) => folder.id === id)
        if (!previousFolder) {
          return false
        }

        const requestKey = `renameFolder:${id}`
        const requestId = createRequestId('renameFolder')
        rememberPendingRequest(requestKey, requestId)
        set((state) => ({
          folders: state.folders.map((folder) =>
            folder.id === id ? { ...folder, name, directory } : folder
          ),
        }))
        const response = await sendToCEF({ action: 'renameFolder', payload: { folderId: id, title: name, directory }, requestId })
        if (response.ok) {
          clearPendingRequest(requestKey, response.requestId)
          return true
        }

        if (isLatestPendingRequest(requestKey, response.requestId)) {
          set((state) => ({
            folders: state.folders.map((folder) => (folder.id === id ? {
              ...folder,
              name: folder.name === name ? previousFolder.name : folder.name,
              directory: folder.directory === directory ? previousFolder.directory : folder.directory,
            } : folder)),
          }))
          pendingRequestIdsByKey.delete(requestKey)
        }
        return false
      }

      set((state) => ({
        folders: state.folders.map((f) => (f.id === id ? { ...f, name, directory } : f)),
      }))
      return true
    },

    deleteFolder: (id: string) => deleteWorkspaceFolders([id], 'deleteFolder'),
    deleteFolders: (ids: string[]) => deleteWorkspaceFolders(ids, 'deleteFolders'),

    retryPendingDeletion: async () => {
      const pending = get().pendingDeletion
      if (!pending || pending.retrying || !isCefContext()) return
      const response = await sendToCEF({ action: 'retryPendingDeletion', payload: {} })
      // A try that ran reports its outcome through pushed state.
      if (!response.ok) reportAppFailure('Could not try again to remove the deleted items.', failureDetail(response.error))
    },

    browseFolderDirectory: async (currentValue: string) => {
      if (!isCefContext()) {
        return null
      }

      const response = await sendToCEF<{ selectedPath?: string }>({
        action: 'browseFolderDirectory',
        payload: { currentValue },
      })

      const selectedPath = response.ok ? response.data?.selectedPath?.trim() ?? '' : ''
      return selectedPath.length > 0 ? selectedPath : null
    },

    listRemoteDirectories: async (executionHostId: string, directory: string): Promise<RemoteDirectoryBrowseResult> => {
      if (!isCefContext()) {
        return { ok: false, error: 'Remote directory browsing requires the desktop app.' }
      }

      const response = await sendToCEF<RemoteDirectoryListing>({
        action: 'listRemoteDirectories',
        payload: { executionHostId, directory },
      })
      if (!response.ok || !response.data) {
        return { ok: false, error: response.error ?? 'The remote directory could not be listed.' }
      }
      const resultDirectory = typeof response.data.directory === 'string' ? response.data.directory.trim() : ''
      const parentDirectory = typeof response.data.parentDirectory === 'string' ? response.data.parentDirectory.trim() : ''
      const directories = Array.isArray(response.data.directories)
        ? response.data.directories.flatMap((entry) => {
          const name = typeof entry?.name === 'string' ? entry.name.trim() : ''
          const path = typeof entry?.path === 'string' ? entry.path.trim() : ''
          return name && path ? [{ name, path }] : []
        })
        : []
      if (!resultDirectory) return { ok: false, error: 'The remote helper returned an invalid directory listing.' }
      return { ok: true, listing: { directory: resultDirectory, parentDirectory, directories, truncated: response.data.truncated === true } }
    },

    browseMarkdownStoreDirectory: async (currentValue: string) => {
      if (!isCefContext()) {
        return null
      }

      const response = await sendToCEF<{ selectedPath?: string }>({
        action: 'browseMarkdownStoreDirectory',
        payload: { currentValue },
      })

      if (!response.ok) {
        set({ markdownStoreError: response.error ?? 'Failed to choose Skills directory.' })
        return null
      }
      set({ markdownStoreError: '' })
      const selectedPath = response.data?.selectedPath?.trim() ?? ''
      return selectedPath.length > 0 ? selectedPath : null
    },

    setMarkdownStoreDirectory: async (directory: string) => {
      const trimmed = directory.trim()
      if (isCefContext()) {
        const response = await sendToCEF<{ directory?: string }>({
          action: 'setMarkdownStoreDirectory',
          payload: { directory: trimmed },
        })
        if (!response.ok) {
          set({ markdownStoreError: response.error ?? 'Failed to save Skills directory.' })
          return false
        }
        set({
          markdownStoreDirectory: response.data?.directory ?? trimmed,
          markdownStoreError: '',
        })
        return true
      }

      set({ markdownStoreDirectory: trimmed, markdownStoreError: '' })
      return true
    },

    setShellActions: async (actions: ShellAction[]) => {
      if (isCefContext()) {
        const response = await sendToCEF({ action: 'setShellActions', payload: { actions } })
        if (!response.ok) {
          set({ shellActionNotification: response.error ?? 'Failed to save shell actions.' })
          return false
        }
      }
      set({ shellActions: actions, shellActionNotification: 'Shell action configuration saved.' })
      return true
    },

    setComputePools: async (computePools: ComputePool[]) => {
      if (isCefContext()) {
        const response = await sendToCEF({ action: 'setComputePools', payload: { computePools } })
        if (!response.ok) {
          reportAppFailure('Could not save compute pools.', response.error ?? 'Try again.')
          return false
        }
      }
      set({ computePools })
      return true
    },

    setHostAdmission: async (hostAdmission: HostAdmissionSettings): Promise<string> => {
      if (isCefContext()) {
        const response = await sendToCEF({ action: 'setHostAdmission', payload: { hostAdmission } })
        // The page shows a failed save beside the form and keeps the draft.
        if (!response.ok) return response.error || 'Host limits could not be saved. Try again.'
      }
      set({ hostAdmission })
      return ''
    },

    runHeldWorkAnyway: async (chatId: string) => {
      if (!isCefContext()) return false
      const response = await sendToCEF({ action: 'runHeldWorkAnyway', payload: { chatId } })
      if (!response.ok) {
        reportAppFailure('Could not run anyway.', response.error ?? 'Try again.')
        return false
      }
      return true
    },

    applyShellActions: async () => {
      if (isCefContext()) {
        const response = await sendToCEF({ action: 'applyShellActions' })
        if (!response.ok) {
          set({ shellActionNotification: response.error ?? 'Failed to apply shell actions.' })
          return false
        }
      }
      set({ shellActionNotification: 'Shell actions applied successfully.' })
      return true
    },

    dismissShellActionNotification: async () => {
      set({ shellActionNotification: '' })
      if (isCefContext()) {
        await sendToCEF({ action: 'dismissShellActionNotification' })
      }
    },

    openMarkdownStore: async () => {
      set({ isMarkdownStoreOpen: true, markdownStoreLoading: true, markdownStoreError: '' })
      return get().refreshMarkdownStore()
    },

    closeMarkdownStore: () => set({
      isMarkdownStoreOpen: false,
      markdownStoreLoading: false,
      markdownStoreError: '',
    }),

    clearMarkdownStoreError: () => set({ markdownStoreError: '' }),

    refreshMarkdownStore: () => {
      const list = async (): Promise<boolean> => {
        if (isCefContext()) {
          const requestKey = 'listMarkdownStoreEntries'
          const requestId = createRequestId(requestKey)
          rememberPendingRequest(requestKey, requestId)
          const response = await sendToCEF<{ directory?: string; entries?: MarkdownStoreEntry[] }>({
            action: 'listMarkdownStoreEntries',
            payload: { requestId },
            requestId,
          })
          // Superseded is not a failure; the newer refresh owns loading and error state, and this one ends with it, so
          // a caller that waited (a send resolving an inline skill) goes on with the library that refresh loaded.
          if (!isLatestPendingRequest(requestKey, response.requestId)) return latestMarkdownStoreRefresh === refresh ? true : latestMarkdownStoreRefresh
          clearPendingRequest(requestKey, response.requestId)
          if (!response.ok) {
            set({
              markdownStoreLoading: false,
              markdownStoreError: response.error ?? 'Failed to load Skills.',
            })
            return false
          }
          set({
            markdownStoreDirectory: response.data?.directory ?? get().markdownStoreDirectory,
            markdownStoreEntries: response.data?.entries ?? [],
            markdownStoreLoading: false,
            markdownStoreError: '',
          })
          return true
        }

        set({ markdownStoreLoading: false, markdownStoreError: '' })
        return true
      }
      const refresh = list()
      latestMarkdownStoreRefresh = refresh
      return refresh
    },

    createMarkdownStoreEntry: async (draft: MarkdownStoreDraft) => {
      if (isCefContext()) {
        const response = await sendToCEF<MarkdownStoreEntry>({
          action: 'createMarkdownStoreEntry',
          payload: draft,
        })
        if (!response.ok) {
          set({ markdownStoreError: response.error ?? 'Failed to publish skill.' })
          return false
        }
        return get().refreshMarkdownStore()
      }

      const synthetic: MarkdownStoreEntry = {
        id: `${draft.title || Date.now()}.uam`,
        title: draft.title,
        maker: draft.maker,
        review: draft.review,
        dateCreated: new Date().toISOString(),
        dateUpdated: new Date().toISOString(),
        preview: draft.body,
        body: draft.body,
        favorite: false,
        sourceProvider: '',
        sourcePath: '',
        commandName: draft.title.toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/^-|-$/g, '') || 'skill',
        group: draft.group,
        filePath: `${get().markdownStoreDirectory}/${draft.title || Date.now()}.uam`,
      }
      set((state) => ({ markdownStoreEntries: [...state.markdownStoreEntries, synthetic] }))
      return true
    },

    updateMarkdownStoreEntry: async (entry: MarkdownStoreEntry, draft: MarkdownStoreDraft) => {
      if (isCefContext()) {
        const response = await sendToCEF<MarkdownStoreEntry>({
          action: 'updateMarkdownStoreEntry',
          payload: { filePath: entry.filePath, ...draft },
        })
        if (!response.ok) {
          set({ markdownStoreError: response.error ?? 'Failed to save skill.' })
          return false
        }
        return get().refreshMarkdownStore()
      }
      set((state) => ({
        markdownStoreEntries: state.markdownStoreEntries.map((candidate) => candidate.filePath === entry.filePath
          ? { ...candidate, ...draft, preview: draft.body, dateUpdated: new Date().toISOString() }
          : candidate),
      }))
      return true
    },

    setMarkdownStoreFavorite: async (entry: MarkdownStoreEntry, favorite: boolean) => {
      set((state) => ({
        markdownStoreEntries: state.markdownStoreEntries.map((candidate) => candidate.filePath === entry.filePath ? { ...candidate, favorite } : candidate),
      }))
      if (isCefContext()) {
        const response = await sendToCEF<MarkdownStoreEntry>({
          action: 'setMarkdownStoreFavorite',
          payload: { filePath: entry.filePath, favorite },
        })
        if (!response.ok) {
          set((state) => ({
            markdownStoreEntries: state.markdownStoreEntries.map((candidate) => candidate.filePath === entry.filePath ? { ...candidate, favorite: entry.favorite ?? false } : candidate),
            markdownStoreError: response.error ?? 'Failed to update skill favorite.',
          }))
          return false
        }
        if (response.data) set((state) => ({
          markdownStoreEntries: state.markdownStoreEntries.map((candidate) => candidate.filePath === entry.filePath ? response.data! : candidate),
          markdownStoreError: '',
        }))
      }
      return true
    },

    browseMarkdownStoreImport: async (kind: 'file' | 'folder') => {
      if (!isCefContext()) return null
      const response = await sendToCEF<{ selectedPath?: string }>({ action: 'browseMarkdownStoreImport', payload: { kind } })
      const selected = response.ok ? response.data?.selectedPath?.trim() ?? '' : ''
      if (!response.ok) set({ markdownStoreError: response.error ?? 'Failed to choose import source.' })
      return selected || null
    },

    previewMarkdownStoreImports: async (options: { includeProviders?: boolean; paths?: string[] }) => {
      if (!isCefContext()) return [] as MarkdownStoreImportCandidate[]
      const response = await sendToCEF<{ candidates?: MarkdownStoreImportCandidate[] }>({ action: 'previewMarkdownStoreImports', payload: options })
      if (!response.ok) {
        set({ markdownStoreError: response.error ?? 'Failed to preview skill imports.' })
        return []
      }
      set({ markdownStoreError: '' })
      return response.data?.candidates ?? []
    },

    importMarkdownStoreEntries: async (imports: Array<{ sourceProvider: string; sourcePath: string; conflictAction: MarkdownStoreConflictAction }>) => {
      if (!isCefContext()) return [] as MarkdownStoreImportResult[]
      const response = await sendToCEF<{ results?: MarkdownStoreImportResult[] }>({ action: 'importMarkdownStoreEntries', payload: { imports } })
      if (!response.ok) {
        set({ markdownStoreError: response.error ?? 'Failed to import skills.' })
        return []
      }
      await get().refreshMarkdownStore()
      return response.data?.results ?? []
    },

    revealMarkdownStoreEntry: async (entry: MarkdownStoreEntry) => {
      if (isCefContext()) {
        const response = await sendToCEF({
          action: 'revealMarkdownStoreEntry',
          payload: { filePath: entry.filePath },
        })
        if (!response.ok) {
          set({ markdownStoreError: response.error ?? 'Failed to reveal skill.' })
          return false
        }
      }
      return true
    },

    editMarkdownStoreEntry: async (entry: MarkdownStoreEntry) => {
      if (isCefContext()) {
        const response = await sendToCEF({
          action: 'editMarkdownStoreEntry',
          payload: { filePath: entry.filePath },
        })
        if (!response.ok) {
          set({ markdownStoreError: response.error ?? 'Failed to open skill for editing.' })
          return false
        }
      }
      return true
    },

    attachMarkdownStoreEntry: (sessionId: string, entry: MarkdownStoreEntry) => set((state) => {
      const current = state.markdownStoreAttachedBySessionId[sessionId] ?? []
      if (current.some((candidate) => candidate.filePath === entry.filePath)) {
        return state
      }
      return {
        markdownStoreAttachedBySessionId: {
          ...state.markdownStoreAttachedBySessionId,
          // Each attachment occurrence has its own identity, even when reusing a catalog entry.
          [sessionId]: [...current, { ...entry }],
        },
      }
    }),

    detachMarkdownStoreEntry: (sessionId: string, filePath: string) => set((state) => ({
      markdownStoreAttachedBySessionId: {
        ...state.markdownStoreAttachedBySessionId,
        [sessionId]: (state.markdownStoreAttachedBySessionId[sessionId] ?? []).filter((entry) => entry.filePath !== filePath),
      },
    })),

    openAllMemoryLibrary: async () => {
      set({
        memoryLibraryScope: { scopeType: 'all', folderId: '', label: 'All memory', rootPath: '' },
        memoryLibraryEntries: [],
        memoryLibraryLoading: true,
        memoryLibraryError: '',
        memoryLibraryFailures: [],
        memoryLibraryRemoteLoading: false,
      })

      if (isCefContext()) {
        return loadMemoryLibrary({ scopeType: 'all', folderId: '' }, 'Failed to load memory.')
      }

      set({
        memoryLibraryScope: {
          scopeType: 'all',
          folderId: '',
          label: 'All memory',
          rootPath: 'Global and project memory roots',
          rootCount: 0,
        },
        memoryLibraryEntries: [],
        memoryLibraryLoading: false,
        memoryLibraryError: '',
      })
      return true
    },

    openGlobalMemoryLibrary: async () => {
      set({
        memoryLibraryScope: { scopeType: 'global', folderId: '', label: 'Global memory', rootPath: '' },
        memoryLibraryEntries: [],
        memoryLibraryLoading: true,
        memoryLibraryError: '',
        memoryLibraryFailures: [],
        memoryLibraryRemoteLoading: false,
      })

      if (isCefContext()) {
        return loadMemoryLibrary({ scopeType: 'global', folderId: '' }, 'Failed to load global memory.')
      }

      set({
        memoryLibraryScope: {
          scopeType: 'global',
          folderId: '',
          label: 'Global memory',
          rootPath: '/tmp/uam-memory',
        },
        memoryLibraryEntries: [],
        memoryLibraryLoading: false,
        memoryLibraryError: '',
      })
      return true
    },

    openFolderMemoryLibrary: async (folderId: string) => {
      const folder = get().folders.find((candidate) => candidate.id === folderId)
      set({
        memoryLibraryScope: {
          scopeType: 'folder', folderId, label: folder?.name ?? folderId,
          rootPath: folder?.directory ? `${folder.directory}/.UAM` : '',
        },
        memoryLibraryEntries: [],
        memoryLibraryLoading: true,
        memoryLibraryError: '',
        memoryLibraryFailures: [],
        memoryLibraryRemoteLoading: false,
      })

      if (isCefContext()) {
        return loadMemoryLibrary({ scopeType: 'folder', folderId }, 'Failed to load project memory.')
      }

      if (!folder) {
        set({
          memoryLibraryLoading: false,
          memoryLibraryError: `Folder not found: ${folderId}`,
        })
        return false
      }

      set({
        memoryLibraryScope: {
          scopeType: 'folder',
          folderId,
          label: folder.name,
          rootPath: `${folder.directory}/.UAM`,
        },
        memoryLibraryEntries: [],
        memoryLibraryLoading: false,
        memoryLibraryError: '',
      })
      return true
    },

    closeMemoryLibrary: () => {
      for (const key of pendingRequestIdsByKey.keys()) {
        if (key.startsWith('listMemoryEntries:')) pendingRequestIdsByKey.delete(key)
      }
      set({memoryLibraryScope: null, memoryLibraryEntries: [], memoryLibraryLoading: false, memoryLibraryError: '', memoryLibraryFailures: [], memoryLibraryRemoteLoading: false})
    },

    refreshMemoryLibrary: async () => {
      const scope = get().memoryLibraryScope
      if (!scope) {
        return false
      }

      set({ memoryLibraryLoading: true, memoryLibraryError: '' })

      if (isCefContext()) {
        return loadMemoryLibrary(scope, 'Failed to refresh memory library.')
      }

      set({ memoryLibraryLoading: false })
      return true
    },

    createMemoryEntry: async (draft: MemoryEntryDraft) => {
      const scope = get().memoryLibraryScope
      if (!scope) {
        return false
      }

      if (isCefContext()) {
        const payload: Record<string, string> = {
          scopeType: scope.scopeType,
          folderId: scope.folderId,
          category: draft.category,
          title: draft.title,
          memory: draft.memory,
          evidence: draft.evidence,
          confidence: draft.confidence,
          sourceChatId: draft.sourceChatId,
        }

        if (scope.scopeType === 'all') {
          payload.targetScopeType = draft.targetScopeType ?? 'global'
          payload.targetFolderId = draft.targetFolderId ?? ''
        }

        const response = await sendToCEF({
          action: 'createMemoryEntry',
          payload,
        })

        if (!response.ok) {
          set({ memoryLibraryError: response.error ?? 'Failed to create memory entry.' })
          return false
        }

        // Creation already succeeded; a refresh failure must not invite a duplicate save.
        await get().refreshMemoryLibrary()
        return true
      }

      const syntheticEntry: MemoryEntry = {
        id: `memory-${Date.now()}.md`,
        title: draft.title,
        category: draft.category,
        scope: (scope.scopeType === 'global' || (scope.scopeType === 'all' && draft.targetScopeType === 'global')) ? 'global' : 'local',
        confidence: draft.confidence,
        sourceChatId: draft.sourceChatId,
        lastObserved: new Date().toISOString(),
        occurrenceCount: 1,
        preview: draft.memory,
        filePath: `${scope.rootPath}/${draft.category}/${draft.title}.md`,
        scopeType: scope.scopeType === 'all' ? (draft.targetScopeType ?? 'global') : (scope.scopeType === 'global' ? 'global' : 'folder'),
        folderId: scope.scopeType === 'all' ? draft.targetFolderId : scope.folderId,
        scopeLabel: scope.scopeType === 'all' && draft.targetScopeType === 'folder'
          ? (get().folders.find((folder) => folder.id === draft.targetFolderId)?.name ?? 'Project memory')
          : scope.label,
        rootPath: scope.rootPath,
      }
      set((state) => ({
        memoryLibraryEntries: [...state.memoryLibraryEntries, syntheticEntry],
        memoryLibraryError: '',
      }))
      return true
    },

    deleteMemoryEntry: async (entryId: string) => {
      const scope = get().memoryLibraryScope
      if (!scope) {
        return false
      }

      if (isCefContext()) {
        const response = await sendToCEF({
          action: 'deleteMemoryEntry',
          payload: {
            scopeType: scope.scopeType,
            folderId: scope.folderId,
            entryId,
          },
        })

        if (!response.ok) {
          set({ memoryLibraryError: response.error ?? 'Failed to delete memory entry.' })
          return false
        }
        // The list must match what was deleted even while an SSH host has not answered the refresh.
        set((state) => ({ memoryLibraryEntries: state.memoryLibraryEntries.filter((entry) => entry.id !== entryId) }))

        return get().refreshMemoryLibrary()
      }

      set((state) => ({
        memoryLibraryEntries: state.memoryLibraryEntries.filter((entry) => entry.id !== entryId),
      }))
      return true
    },

    deleteMemoryEntries: async (entryIds: string[]) => {
      const scope = get().memoryLibraryScope
      const uniqueEntryIds = Array.from(new Set(entryIds.filter((entryId) => entryId.trim().length > 0)))
      if (!scope || uniqueEntryIds.length === 0) {
        return false
      }

      if (isCefContext()) {
        for (const entryId of uniqueEntryIds) {
          const response = await sendToCEF({
            action: 'deleteMemoryEntry',
            payload: {
              scopeType: scope.scopeType,
              folderId: scope.folderId,
              entryId,
            },
          })

          if (!response.ok) {
            set({ memoryLibraryError: response.error ?? 'Failed to delete memory entries.' })
            await get().refreshMemoryLibrary()
            return false
          }
          set((state) => ({ memoryLibraryEntries: state.memoryLibraryEntries.filter((entry) => entry.id !== entryId) }))
        }

        return get().refreshMemoryLibrary()
      }

      set((state) => ({
        memoryLibraryEntries: state.memoryLibraryEntries.filter((entry) => !uniqueEntryIds.includes(entry.id)),
        memoryLibraryError: '',
      }))
      return true
    },

    openMemoryRoot: async () => {
      const scope = get().memoryLibraryScope
      if (!scope) {
        return false
      }

      if (isCefContext()) {
        const response = await sendToCEF({
          action: 'openMemoryRoot',
          payload: { scopeType: scope.scopeType, folderId: scope.folderId },
        })
        if (!response.ok) {
          set({ memoryLibraryError: response.error ?? 'Failed to open memory root.' })
          return false
        }
      }

      return true
    },

    revealMemoryEntry: async (entryId: string) => {
      const scope = get().memoryLibraryScope
      if (!scope) {
        return false
      }

      if (isCefContext()) {
        const response = await sendToCEF({
          action: 'revealMemoryEntry',
          payload: { scopeType: scope.scopeType, folderId: scope.folderId, entryId },
        })
        if (!response.ok) {
          set({ memoryLibraryError: response.error ?? 'Failed to reveal memory file.' })
          return false
        }
      }

      return true
    },

    // Full text for the detail view; callers keep the list preview when this fails.
    readMemoryEntry: (request: Pick<MemoryScope, 'scopeType' | 'folderId'> & { entryId: string }) =>
      sendToCEF<{ content: string }>({
        action: 'readMemoryEntry',
        payload: { scopeType: request.scopeType, folderId: request.folderId, entryId: request.entryId },
      }),

    openMemoryScanModal: async () => {
      const generation = ++memoryScanReadGeneration
      set({
        isMemoryScanModalOpen: true,
        memoryScanLoading: true,
        memoryScanLoadError: '',
        memoryScanError: '',
        memoryScanCandidates: [],
        selectedMemoryScanChatIds: [],
      })

      if (isCefContext()) {
        const response = await boundedRead(sendToCEF<{ candidates?: MemoryScanCandidate[] }>({
          action: 'listMemoryScanCandidates',
        }), 'Eligible chats did not load in time.')
        if (generation !== memoryScanReadGeneration) return false
        if (!response.ok) {
          set({
            memoryScanLoading: false,
            memoryScanLoadError: response.error ?? 'Failed to load chats for memory scan.',
          })
          return false
        }

        const candidates = response.data?.candidates ?? []
        set({
          memoryScanCandidates: candidates,
          selectedMemoryScanChatIds: candidates.map((candidate) => candidate.chatId),
          memoryScanLoading: false,
          memoryScanError: '',
        })
        return true
      }

      const sessions = get().sessions
        .filter((session) => (session.memoryLevel ?? ((session.memoryEnabled ?? true) ? 'strict' : 'off')) !== 'off' && (get().messages[session.id]?.length ?? 0) > 0)
        .map((session) => ({
          chatId: session.id,
          title: session.name,
          folderId: session.folderId ?? '',
          folderTitle: session.folderId ? (get().folders.find((folder) => folder.id === session.folderId)?.name ?? '') : '',
          providerId: session.providerId ?? DEFAULT_PROVIDER_ID,
          messageCount: get().messages[session.id]?.length ?? 0,
          memoryEnabled: session.memoryEnabled ?? true,
          memoryLevel: session.memoryLevel ?? ((session.memoryEnabled ?? true) ? 'strict' : 'off'),
          memoryLastProcessedAt: session.memoryLastProcessedAt ?? '',
          alreadyFullyProcessed: false,
        }))
      set({
        memoryScanCandidates: sessions,
        selectedMemoryScanChatIds: sessions.map((candidate) => candidate.chatId),
        memoryScanLoading: false,
        memoryScanError: '',
      })
      return true
    },

    closeMemoryScanModal: () => { memoryScanReadGeneration += 1; set({
      isMemoryScanModalOpen: false,
      memoryScanCandidates: [],
      selectedMemoryScanChatIds: [],
      memoryScanLoading: false,
      memoryScanLoadError: '',
      memoryScanRunning: false,
      memoryScanError: '',
    }) },

    toggleMemoryScanChat: (chatId: string) => set((state) => ({
      selectedMemoryScanChatIds: state.selectedMemoryScanChatIds.includes(chatId)
        ? state.selectedMemoryScanChatIds.filter((id) => id !== chatId)
        : [...state.selectedMemoryScanChatIds, chatId],
    })),

    selectAllMemoryScanChats: () => set((state) => ({
      selectedMemoryScanChatIds: state.memoryScanCandidates.map((candidate) => candidate.chatId),
    })),

    selectNoMemoryScanChats: () => set({ selectedMemoryScanChatIds: [] }),

    startMemoryScan: async () => {
      const selectedChatIds = get().selectedMemoryScanChatIds
      if (selectedChatIds.length === 0) {
        set({ memoryScanError: 'Select at least one chat to scan.' })
        return false
      }

      set({ memoryScanRunning: true, memoryScanError: '' })

      if (isCefContext()) {
        const response = await sendToCEF<{ queuedCount?: number }>({
          action: 'scanCurrentChats',
          payload: { chatIds: selectedChatIds },
        })

        if (!response.ok) {
          set({
            memoryScanRunning: false,
            memoryScanError: response.error ?? 'Failed to queue memory scan.',
          })
          return false
        }

        set({
          isMemoryScanModalOpen: false,
          memoryScanRunning: false,
          memoryScanCandidates: [],
          selectedMemoryScanChatIds: [],
          memoryScanError: '',
        })
        return true
      }

      set({
        isMemoryScanModalOpen: false,
        memoryScanRunning: false,
        memoryScanCandidates: [],
        selectedMemoryScanChatIds: [],
        memoryScanError: '',
      })
      return true
    },
  }
}
