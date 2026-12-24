import { act, Profiler, type ReactNode } from 'react'
import { createRoot } from 'react-dom/client'
import { beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'

const { mainPanelRenderCount, sidebarRenderCount } = vi.hoisted(() => ({
  mainPanelRenderCount: { value: 0 },
  sidebarRenderCount: { value: 0 },
}))

vi.mock('./Sidebar', () => ({
  Sidebar: () => {
    sidebarRenderCount.value += 1
    const folderCount = useAppStore(state => state.folders.length)
    return <div data-testid="sidebar">Sidebar {folderCount}</div>
  },
}))

vi.mock('./MainPanel', () => ({
  MainPanel: () => {
    mainPanelRenderCount.value += 1
    const activeSessionId = useAppStore(state => state.activeSessionId)
    return <div data-testid="main-panel" data-session={activeSessionId}>Main panel<input aria-label="Chat draft" defaultValue=""/></div>
  },
}))

import { AppShell, pushStackedAlert, updateNoticeText } from './AppShell'
import { moveResourceToCollection } from '../sidebar/CollectionMenuItems'
import { FILE_MANAGER_NAME } from '../../utils/shortcuts'
import { VIEWPORT_MENU_Z_INDEX } from '../ui/ViewportMenu'
import { APP_FAILURE_EVENT, reportAppFailure, reportAppNotice, resolveAppNotice } from '../../utils/appFailure'
import { retainUnconfirmedFolderChoice, retainUnconfirmedFolderRestart } from '../settings/dataFolderSettings'
import { setInputValue } from '../../test/composerInput'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const defaultSetSettingsOpen = useAppStore.getState().setSettingsOpen
const localStorageValues = new Map<string, string>()
Object.defineProperty(window, 'localStorage', {
  configurable: true,
  value: {
    getItem: (key: string) => localStorageValues.get(key) ?? null,
    setItem: (key: string, value: string) => localStorageValues.set(key, value),
    removeItem: (key: string) => localStorageValues.delete(key),
    clear: () => localStorageValues.clear(),
  },
})

describe('AppShell', () => {
  beforeEach(() => {
    vi.restoreAllMocks()
    mainPanelRenderCount.value = 0
    sidebarRenderCount.value = 0
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: 1400 })
    window.localStorage.clear()
    useAppStore.setState({
      folders: [],
      sessions: [],
      activeSessionId: null,
      isNewChatModalOpen: false,
      isSettingsOpen: false,
      memoryLibraryScope: null,
      isMemoryScanModalOpen: false,
      isMarkdownStoreOpen: false,
      sidebarCollapsed: false,
      commitPanelOpen: false,
      sidebarWidthPx: 320,
      commitPanelWidthPx: 420,
      shellActionNotification: '',
      statusLine: '',
      pendingDeletion: null,
      appVersion: 'V4.1.0',
      updateChecksEnabled: true,
      updateLastCheckedAt: new Date().toISOString(),
      dismissedUpdateVersions: {},
      cliVersionManager: { providers: [] },
      executionHosts: [{ id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: 'macos', architecture: 'arm64', lastSeenAt: '' }],
      acpBindingBySessionId: {},
      cliBindingBySessionId: {},
    })
  })

  it('says once which unused worktrees hold work and why, and opens the page that asks', async () => {
    const question = { id: 'one', state: 's1', folder: '/data/worktrees/one', source: '/repo', branch: 'uam/one', chatId: '', changed: ['a.txt'], changedCount: 1, ignored: [], ignoredCount: 0, commits: 2, snapshot: false, shared: false, submodules: false, savedCopy: false, told: false }
    const answers: unknown[] = []
    useAppStore.setState({ updateChecksEnabled: false, worktreeCleanup: { questions: [question, { ...question, id: 'told', told: true }], saved: [] } })
    window.cefQuery = ({ request, onSuccess }) => { const { action, payload } = JSON.parse(request); if (action === 'answerWorktreeCleanup') answers.push(payload); onSuccess('{}') }
    const host = document.createElement('div'); document.body.append(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<AppShell />))
      const alerts = () => Array.from(host.querySelectorAll('[data-testid="transient-alert"]')).filter((alert) => alert.textContent?.includes('An unused worktree still holds work'))
      expect(alerts()).toHaveLength(1)
      expect(host.querySelector('[role="alertdialog"]')).toBeNull()
      expect(answers).toEqual([{ id: 'one', state: 's1', answer: 'told' }])
      act(() => useAppStore.setState({ worktreeCleanup: { questions: [{ ...question }], saved: [] } }))
      expect(alerts()).toHaveLength(1)
      expect(answers).toHaveLength(1)
      await act(async () => (host.querySelector('[data-notification-bell]') as HTMLButtonElement).click())
      const row = Array.from(host.querySelectorAll<HTMLElement>('.uam-np-row')).find((entry) => entry.textContent?.includes('An unused worktree still holds work'))!
      expect(row.textContent).toContain('one: 1 changed file, 2 commits on no other branch')
      await act(async () => row.querySelector<HTMLButtonElement>('button[aria-label="Review"]')!.click())
      expect(useAppStore.getState().isSettingsOpen).toBe(true)
    } finally {
      act(() => root.unmount()); host.remove(); delete window.cefQuery
      useAppStore.setState({ isSettingsOpen: false, requestedSettingsSection: null, worktreeCleanup: { questions: [], saved: [] } })
    }
  })

  it('names what a deletion could not remove, retries it once and withdraws the notice when it finishes', async () => {
    const message = 'Some deleted items could not be removed yet'
    const pending = { detail: 'Chat “Alpha”: /home/me/.gemini/tmp/a belongs to another user.', attempt: 1, retrying: false }
    const actions: string[] = []
    let finishRetry = () => {}
    useAppStore.setState({ updateChecksEnabled: false, pendingDeletion: pending })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<AppShell />))
      window.cefQuery = ({ request, onSuccess }) => {
        const { action } = JSON.parse(request)
        actions.push(action)
        if (action === 'retryPendingDeletion') finishRetry = () => onSuccess('{}')
        else onSuccess('{}')
      }
      const retries = () => actions.filter((action) => action === 'retryPendingDeletion')
      const toasts = () => Array.from(host.querySelectorAll('[data-testid="transient-alert"]')).filter((alert) => alert.textContent?.includes(message))
      expect(toasts()).toHaveLength(1)
      await act(async () => (host.querySelector('[data-notification-bell]') as HTMLButtonElement).click())
      const panel = host.querySelector('[data-testid="notifications-panel"]')!
      const rows = () => Array.from(panel.querySelectorAll<HTMLElement>('.uam-np-row')).filter((row) => row.textContent?.includes(message))
      const tryAgain = () => rows()[0].querySelector<HTMLButtonElement>('button[aria-label="Try again"]')!
      expect(rows()).toHaveLength(1)
      expect(rows()[0].textContent).toContain(pending.detail)

      // The whole try is one request, and a retrying flip changes neither the row nor the alert.
      await act(async () => tryAgain().click())
      expect(tryAgain().getAttribute('aria-busy')).toBe('true')
      const reported = vi.fn()
      window.addEventListener(APP_FAILURE_EVENT, reported)
      act(() => useAppStore.setState({ pendingDeletion: { ...pending, retrying: true } }))
      await act(async () => tryAgain().click())
      expect(retries()).toHaveLength(1)
      await act(async () => finishRetry())
      act(() => useAppStore.setState({ pendingDeletion: { ...pending } }))
      window.removeEventListener(APP_FAILURE_EVENT, reported)
      expect(reported).not.toHaveBeenCalled()
      expect(rows()).toHaveLength(1)

      // A dismissal covers that try only.
      await act(async () => rows()[0].querySelector<HTMLButtonElement>(`button[aria-label="Dismiss ${message}"]`)!.click())
      await vi.waitFor(() => expect(rows()).toHaveLength(0))
      act(() => useAppStore.setState({ pendingDeletion: { detail: 'Second try: still not removed.', attempt: 2, retrying: false } }))
      expect(rows()).toHaveLength(1)
      expect(rows()[0].textContent).toContain('Second try: still not removed.')

      act(() => useAppStore.setState({ pendingDeletion: { detail: 'Third try: still not removed.', attempt: 3, retrying: false } }))
      expect(rows()).toHaveLength(1)
      expect(rows()[0].textContent).toContain('Third try')

      act(() => useAppStore.setState({ pendingDeletion: null }))
      expect(rows()).toHaveLength(0)
      expect(toasts()).toHaveLength(0)
    } finally {
      act(() => root.unmount())
      host.remove()
      delete window.cefQuery
    }
  })

  it('asks about existing history only after the first-run guide is closed', async () => {
    const importsBefore = useAppStore.getState().startupNativeImports
    const actions: string[] = []
    window.cefQuery = ({ request, onSuccess }) => {
      const { action } = JSON.parse(request)
      actions.push(action)
      onSuccess(action === 'getLegacyChatImports' ? '{"sources":[{"path":"/old","chatCount":2}]}' : '{}')
    }
    useAppStore.setState({ updateChecksEnabled: false, gettingStartedPending: true, gettingStartedView: 'auto', startupNativeImports: { ...importsBefore, generation: 'scan-1', phase: 'ready', totalCount: 1 } })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<AppShell />))
      expect(document.body.querySelectorAll('[aria-modal="true"]')).toHaveLength(1)
      expect(actions).not.toContain('getLegacyChatImports')
      expect(actions).not.toContain('getStartupNativeImports')
      await act(async () => Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent === 'Skip setup')!.click())
      expect(actions).toContain('dismissGettingStarted')
      expect(actions).toContain('getStartupNativeImports')
      expect(document.body.textContent).toContain('Chat history from a previous version')
    } finally {
      act(() => root.unmount())
      host.remove()
      delete window.cefQuery
      useAppStore.setState({ gettingStartedPending: false, gettingStartedView: 'auto', startupNativeImports: importsBefore })
    }
  })

  it('asks about existing history only after the Settings page opened from the first-run guide is closed', async () => {
    const importsBefore = useAppStore.getState().startupNativeImports
    const actions: string[] = []
    window.cefQuery = ({ request, onSuccess }) => {
      const { action } = JSON.parse(request)
      actions.push(action)
      onSuccess(action === 'getLegacyChatImports' ? '{"sources":[{"path":"/old","chatCount":2}]}' : '{}')
    }
    useAppStore.setState({ updateChecksEnabled: false, gettingStartedPending: true, gettingStartedView: 'auto', startupNativeImports: { ...importsBefore, generation: 'scan-1', phase: 'ready', totalCount: 1 } })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<AppShell />))
      expect(document.body.querySelectorAll('[aria-modal="true"]')).toHaveLength(1)
      expect(actions).not.toContain('getLegacyChatImports')
      expect(actions).not.toContain('getStartupNativeImports')
      for (let step = 0; step < 4; step++) await act(async () => Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent === 'Next')!.click())
      await act(async () => document.body.querySelector<HTMLButtonElement>('[aria-label="Open Agents"]')!.click())
      expect(actions).toContain('dismissGettingStarted')
      expect(useAppStore.getState().isSettingsOpen).toBe(true)
      expect(actions).not.toContain('getStartupNativeImports')
      expect(document.body.textContent).not.toContain('Chat history from a previous version')
      await act(async () => useAppStore.getState().openStartupNativeImportReview())
      expect(actions).toContain('getStartupNativeImports')
      expect(document.body.textContent).not.toContain('Chat history from a previous version')
      await act(async () => useAppStore.getState().setSettingsOpen(false))
      expect(document.body.textContent).toContain('Chat history from a previous version')
    } finally {
      act(() => root.unmount())
      host.remove()
      delete window.cefQuery
      useAppStore.setState({ gettingStartedPending: false, gettingStartedView: 'auto', isSettingsOpen: false, requestedSettingsSection: null, startupNativeImportReviewSequence: 0, startupNativeImports: importsBefore })
    }
  })

  it('asks about existing history only after the New chat window opened from the first-run guide is closed', async () => {
    const importsBefore = useAppStore.getState().startupNativeImports
    window.cefQuery = ({ request, onSuccess }) => onSuccess(JSON.parse(request).action === 'getLegacyChatImports' ? '{"sources":[{"path":"/old","chatCount":2}]}' : '{}')
    useAppStore.setState({ updateChecksEnabled: false, gettingStartedPending: true, gettingStartedView: 'auto' })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<AppShell />))
      for (let step = 0; step < 4; step++) await act(async () => Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent === 'Next')!.click())
      await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('.uam-dialog__footer button')).find((button) => button.textContent === 'New chat')!.click())
      expect(useAppStore.getState().isNewChatModalOpen).toBe(true)
      expect(document.body.textContent).not.toContain('Chat history from a previous version')
      await act(async () => useAppStore.getState().setNewChatModalOpen(false))
      expect(document.body.textContent).toContain('Chat history from a previous version')
    } finally {
      act(() => root.unmount())
      host.remove()
      delete window.cefQuery
      useAppStore.setState({ gettingStartedPending: false, gettingStartedView: 'auto', isNewChatModalOpen: false, startupNativeImports: importsBefore })
    }
  })

  it('shows the update count and opens a full sidebar panel', async () => {
    window.localStorage.setItem('uam-update-catalog-v1', JSON.stringify({
      checkedAt: '2026-07-13T20:00:00.000Z',
      uam: { version: 'V4.2.0', url: 'https://example.test/uam' },
      providers: {
        'codex-cli': { version: '0.130.0', url: 'https://example.test/codex' },
      },
    }))
    useAppStore.setState({
      providers: [{ id: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', description: '', color: '#fff' }],
      cliVersionManager: {
        providers: [{
          providerId: 'codex-cli',
          installedVersion: '0.124.0',
          selectedVersion: '0.124.0',
          availableVersions: [{ version: '0.124.0', preferred: true }],
          preferredVersion: '0.124.0',
          status: 'verified',
          message: '',
          running: false,
          lastCommand: '',
          lastOutput: '',
        }],
      },
    })
    const host = document.createElement('div')
    const root = createRoot(host)
    await act(async () => root.render(<AppShell />))

    const button = host.querySelector('button[aria-label="2 updates available"]') as HTMLButtonElement
    expect(button).toBeTruthy()
    const updateAlert = host.querySelector('[data-testid="transient-alert"]')
    expect(host.querySelector('[data-testid="transient-alert-announcer"]')?.getAttribute('aria-live')).toBe('polite')
    expect(updateAlert?.textContent).toContain('2 updates available')
    expect(updateAlert?.textContent).toContain('0.130.0')
    expect(button.parentElement?.querySelector('span[aria-hidden]')?.textContent).toBe('1')
    act(() => button.click())
    expect(host.querySelector('[data-testid="updates-panel"]')).toBeTruthy()
    expect(host.textContent).toContain('Universal Agent Manager')
    expect(host.textContent).toContain('Codex')

    act(() => root.unmount())
  })

  it('renders edge-to-edge with side rails and without a total header bar', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)

    act(() => {
      root.render(<AppShell />)
    })

    expect(host.querySelector('.uam-app')).toBeTruthy()
    expect(host.querySelector('.uam-titlebar')).toBeNull()
    expect(host.querySelector('[aria-label="Main navigation"]')).toBeTruthy()
    expect(host.querySelector('[aria-label="Tool windows"]')).toBeTruthy()
    expect(host.querySelector('[data-testid="chat-selector-panel"]')?.classList.contains('uam-shell-panel--left')).toBe(true)
    expect(host.querySelector('.uam-window')).toBeNull()
    expect(host.querySelector('.uam-window-controls')).toBeNull()
    expect(host.querySelector('.uam-window-dot')).toBeNull()

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('keeps the rail actions wired', () => {
    const setSettingsOpen = vi.fn()
    useAppStore.setState({
      setSettingsOpen,
    })

    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)

    act(() => {
      root.render(<AppShell />)
    })

    expect(host.querySelector('button[aria-label="Memory library"]')).toBeNull()
    const settingsButton = host.querySelector('button[aria-label="Settings"]') as HTMLButtonElement

    act(() => {
      settingsButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(setSettingsOpen).toHaveBeenCalledWith(true)
    expect(Array.from(host.querySelectorAll('button')).some((button) => button.textContent === '+New Chat')).toBe(false)

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('never opens a standalone memory window outside Settings, including after closing embedded memory settings', async () => {
    const memoryModule = await import('../settings/MemoryLibraryModal')
    const memoryComponent = memoryModule.MemoryLibraryModal as unknown as { render: (props: { embedded?: boolean }, ref: unknown) => ReactNode }
    const originalRender = memoryComponent.render
    const standaloneRender = vi.fn()
    vi.spyOn(memoryComponent, 'render').mockImplementation((props, ref) => {
      if (!props.embedded) standaloneRender()
      return originalRender(props, ref)
    })
    useAppStore.setState({
      setSettingsOpen: defaultSetSettingsOpen,
      openAllMemoryLibrary: async () => {
        useAppStore.setState({ memoryLibraryScope: { scopeType: 'all', folderId: '', label: 'All memory', rootPath: '' } })
        return true
      },
      closeMemoryLibrary: () => useAppStore.setState({ memoryLibraryScope: null }),
      refreshCustomThemes: vi.fn(async () => true),
      memoryLibraryEntries: [],
      memoryLibraryLoading: false,
      memoryLibraryError: '',
      mcpServers: [],
    })
    const host = document.createElement('div'), root = createRoot(host)
    document.body.appendChild(host)
    try {
      await act(async () => {
        useAppStore.setState({ memoryLibraryScope: { scopeType: 'all', folderId: '', label: 'All memory', rootPath: '' } })
        root.render(<AppShell />)
        await import('../settings/MemoryLibraryModal')
      })
      // The Project memory popup was removed with the sidebar Memory Store button (David, 2026-10-25).
      expect(standaloneRender).not.toHaveBeenCalled()
      expect(host.querySelector('[role="dialog"]')).toBeNull()
      await act(async () => useAppStore.setState({ memoryLibraryScope: null }))
      standaloneRender.mockClear()
      await act(async () => { host.querySelector<HTMLButtonElement>('[aria-label="Settings"]')!.click(); await import('../settings/SettingsModal') })
      standaloneRender.mockClear()
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Back to chats"]')!.click())
      expect(useAppStore.getState().isSettingsOpen).toBe(false)
      expect(standaloneRender).not.toHaveBeenCalled()
      expect(host.querySelector('[role="dialog"]')).toBeNull()
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('replaces the middle with grouped Settings while retaining chat state and working rails', async () => {
    useAppStore.setState({
      setSettingsOpen: vi.fn(open => useAppStore.setState({isSettingsOpen: open})),
      refreshCustomThemes: vi.fn(async () => true),
      mcpServers: [],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => root.render(<AppShell/>))
    const draft = host.querySelector<HTMLInputElement>('[aria-label="Chat draft"]')!
    draft.value = 'Keep this draft'
    const sidebar = host.querySelector('[data-testid="sidebar"]')
    const chatRendersBeforeNavigation = mainPanelRenderCount.value
    const sidebarRendersBeforeNavigation = sidebarRenderCount.value
    const settings = host.querySelector<HTMLButtonElement>('[aria-label="Settings"]')!
    act(() => settings.click())
    act(() => settings.click())
    expect(useAppStore.getState().isSettingsOpen).toBe(false)
    await act(async () => { settings.click(); await import('../settings/SettingsModal') })
    expect(host.querySelector<HTMLElement>('[data-testid="chat-region"]')!.hidden).toBe(true)
    expect(host.querySelector('[aria-label="Settings workspace"]')).toBeTruthy()
    for (const label of ['Main navigation', 'Tool windows']) {
      expect(host.querySelector(`[aria-label="${label}"]`)!.closest('[hidden]')).toBeNull()
    }
    expect(host.querySelector('[aria-label="Settings pages"]')).toBeTruthy()
    const collapse = host.querySelector<HTMLButtonElement>('[aria-label="Collapse chat selector"]')!
    expect(collapse.disabled).toBe(true)
    act(() => collapse.click())
    expect(host.querySelector('[aria-label="Settings pages"]')).toBeTruthy()
    expect(useAppStore.getState().sidebarCollapsed).toBe(false)
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="No new alerts"]')!.click())
    expect(host.querySelector('[aria-label="Settings workspace"]')).toBeTruthy()
    expect(host.querySelector('.uam-app')!.getAttribute('data-right-panel-open')).toBe('true')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Back to chats"]')!.click())
    expect(useAppStore.getState().isSettingsOpen).toBe(false)
    expect(collapse.disabled).toBe(false)
    expect(host.querySelector<HTMLElement>('[data-testid="chat-region"]')!.hidden).toBe(false)
    expect(host.querySelector('[aria-label="Chat draft"]')).toBe(draft)
    expect(draft.value).toBe('Keep this draft')
    expect(host.querySelector('[data-testid="sidebar"]')).toBe(sidebar)
    expect(mainPanelRenderCount.value).toBe(chatRendersBeforeNavigation)
    expect(sidebarRenderCount.value).toBe(sidebarRendersBeforeNavigation)
    act(() => useAppStore.setState({ activeSessionId: 'new-selection', folders: [{ id: 'new-folder', name: 'New folder', directory: '/tmp/new-folder' }] }))
    expect(host.querySelector('[data-testid="main-panel"]')!.getAttribute('data-session')).toBe('new-selection')
    expect(host.querySelector('[data-testid="sidebar"]')!.textContent).toContain('Sidebar 1')
    act(() => root.unmount())
    host.remove()
  })

  it('retains unsaved Settings and chat drafts when visiting Usage', async () => {
    useAppStore.setState({ setSettingsOpen: vi.fn(open => useAppStore.setState({ isSettingsOpen: open })), refreshCustomThemes: vi.fn(async () => true), mcpServers: [] })
    const host = document.createElement('div'), root = createRoot(host)
    document.body.appendChild(host)
    try {
      await act(async () => root.render(<AppShell />))
      const draft = host.querySelector<HTMLInputElement>('[aria-label="Chat draft"]')!
      draft.value = 'Unsent chat'
      const settings = host.querySelector<HTMLButtonElement>('[aria-label="Settings"]')!
      await act(async () => { settings.click(); await import('../settings/SettingsModal') })
      act(() => host.querySelector<HTMLButtonElement>('[aria-label="MCP servers"]')!.click())
      act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'JSON')!.click())
      const editor = host.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!
      act(() => {
        setInputValue(editor, '[{"name":"draft"}]')
        editor.dispatchEvent(new Event('input', { bubbles: true }))
      })
      await act(async () => { host.querySelector<HTMLButtonElement>('[aria-label="Usage"]')!.click(); await import('../usage/UsagePage') })
      expect(host.querySelector<HTMLElement>('[aria-label="Settings workspace"]')!.hidden).toBe(true)
      expect(host.querySelector('[aria-label="Usage workspace"]')).toBeTruthy()
      expect(host.querySelector<HTMLButtonElement>('[aria-label="Settings"]')!.getAttribute('aria-pressed')).not.toBe('true')
      act(() => settings.click())
      expect(host.querySelector('[aria-label="Usage workspace"]')).toBeNull()
      expect(editor.value).toBe('[{"name":"draft"}]')
      expect(draft.value).toBe('Unsent chat')
      act(() => settings.click())
      expect(document.body.querySelector('[aria-label="Discard unsaved MCP changes"]')).toBeTruthy()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('keeps a pending data-folder cancellation open when the search shortcut requests navigation', async () => {
    const previousQuery = window.cefQuery
    const pending = { currentFolder: '/disposable/source', pendingFolder: '/disposable/destination',
      revision: 'app/pending', lastOperationId: '', transitionState: 'awaitingMigration',
      externalOverride: false, canChange: true, restartReady: false, message: 'Current folder remains in use.' }
    let finishCancel: (() => void) | undefined
    window.cefQuery = ({ request, onSuccess }) => {
      const message = JSON.parse(request)
      if (message.action === 'getDataFolderSettings') onSuccess(JSON.stringify(pending))
      else if (message.action === 'cancelDataFolderChoice') finishCancel = () => {
        onSuccess(JSON.stringify({ committed: true, error: '', settings: { ...pending,
          pendingFolder: '', transitionState: 'none', revision: 'app/cancelled', lastOperationId: message.payload.operationId } }))
        finishCancel = undefined
      }
      else onSuccess('{}')
    }
    useAppStore.setState({ setSettingsOpen: defaultSetSettingsOpen, isSettingsOpen: true,
      refreshCustomThemes: vi.fn(async () => true), mcpServers: [] })
    const host = document.createElement('div'), search = document.createElement('input')
    search.setAttribute('data-chat-search-input', '')
    document.body.append(host, search)
    const root = createRoot(host)
    const shortcut = () => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'k', bubbles: true,
      cancelable: true, metaKey: FILE_MANAGER_NAME === 'Finder', ctrlKey: FILE_MANAGER_NAME !== 'Finder' }))
    try {
      await act(async () => { root.render(<AppShell />); await import('../settings/SettingsModal') })
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Storage"]')!.click())
      const cancel = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Cancel folder change')!
      act(() => cancel.click())
      expect(finishCancel).toBeTypeOf('function')
      expect(cancel.disabled).toBe(true)
      act(() => { shortcut() })
      expect(useAppStore.getState().isSettingsOpen).toBe(true)
      expect(host.querySelector('[aria-label="Settings workspace"]')).toBeTruthy()
      expect(document.activeElement).not.toBe(search)
      await act(async () => { finishCancel!() })
      expect(host.textContent).not.toContain('Saved folder choice')
      act(() => { shortcut() })
      expect(useAppStore.getState().isSettingsOpen).toBe(false)
      await act(async () => { await new Promise<void>(resolve => requestAnimationFrame(() => resolve())) })
      expect(document.activeElement).toBe(search)
    } finally {
      await act(async () => { finishCancel?.(); root.unmount() })
      host.remove(); search.remove()
      window.cefQuery = previousQuery
      retainUnconfirmedFolderChoice(null); retainUnconfirmedFolderRestart(null)
      useAppStore.setState({ setSettingsOpen: defaultSetSettingsOpen, isSettingsOpen: false })
    }
  })

  it('guards the Settings rail toggle and Back with the same unsaved draft confirmation', async () => {
    const setSettingsOpen = vi.fn((open: boolean) => useAppStore.setState({isSettingsOpen:open}))
    useAppStore.setState({setSettingsOpen, refreshCustomThemes:vi.fn(async () => true), mcpServers:[]})
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => root.render(<AppShell/>))
    const settings = host.querySelector<HTMLButtonElement>('[aria-label="Settings"]')!
    await act(async () => { settings.click(); await import('../settings/SettingsModal') })
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="MCP servers"]')!.click())
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'JSON')!.click())
    const editor = host.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype,'value')!.set!.call(editor,'[{"name":"draft"}]')
      editor.dispatchEvent(new Event('input',{bubbles:true}))
    })
    setSettingsOpen.mockClear()
    act(() => settings.click())
    expect(setSettingsOpen).not.toHaveBeenCalled()
    const confirmation = document.body.querySelector('[aria-label="Discard unsaved MCP changes"]')!
    expect(confirmation).toBeTruthy()
    const buttons = confirmation.querySelectorAll<HTMLButtonElement>('button')
    buttons[buttons.length - 1].focus()
    const tab = new KeyboardEvent('keydown', {key:'Tab',bubbles:true,cancelable:true})
    act(() => buttons[buttons.length - 1].dispatchEvent(tab))
    expect(tab.defaultPrevented).toBe(true)
    expect(document.activeElement).toBe(buttons[0])
    act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Keep editing')!.click())
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Back to chats"]')!.click())
    expect(setSettingsOpen).not.toHaveBeenCalled()
    expect(editor.value).toBe('[{"name":"draft"}]')
    act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Discard changes')!.click())
    expect(setSettingsOpen).toHaveBeenCalledExactlyOnceWith(false)
    expect(host.querySelector('[aria-label="Settings workspace"]')).toBeNull()
    act(() => root.unmount())
    host.remove()
  })

  it('opens New chat from the guide in Settings with the cursor in it, and only after unsaved edits are settled', async () => {
    useAppStore.setState({ updateChecksEnabled: false, gettingStartedPending: false, gettingStartedView: 'closed', isNewChatModalOpen: false, refreshCustomThemes: vi.fn(async () => true), mcpServers: [] })
    const host = document.body.appendChild(document.createElement('div'))
    const outside = document.body.appendChild(document.createElement('input'))
    const root = createRoot(host)
    const button = (label: string, scope: ParentNode = document.body) => Array.from(scope.querySelectorAll<HTMLButtonElement>('button')).find((item) => item.textContent === label)!
    const newChatFromGuide = async () => {
      await act(async () => useAppStore.getState().openGettingStarted())
      for (let step = 0; step < 4; step++) await act(async () => button('Next').click())
      await act(async () => button('New chat', document.body.querySelector('.uam-dialog__footer')!).click())
    }
    try {
      await act(async () => root.render(<AppShell />))
      outside.focus()
      await act(async () => { useAppStore.getState().setSettingsOpen(true); await import('../settings/SettingsModal') })
      act(() => host.querySelector<HTMLButtonElement>('[aria-label="MCP servers"]')!.click())
      act(() => button('JSON', host).click())
      const editor = host.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!
      act(() => {
        Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype, 'value')!.set!.call(editor, '[{"name":"draft"}]')
        editor.dispatchEvent(new Event('input', { bubbles: true }))
      })
      await newChatFromGuide()
      expect(document.body.querySelector('[aria-label="Discard unsaved MCP changes"]')).toBeTruthy()
      expect(useAppStore.getState()).toMatchObject({ isSettingsOpen: true, isNewChatModalOpen: false })
      await act(async () => button('Discard changes').click())

      outside.focus()
      await act(async () => useAppStore.getState().setSettingsOpen(true))
      await newChatFromGuide()
      await vi.waitFor(() => expect(host.querySelector('[aria-label="Settings workspace"]')).toBeNull())
      expect(useAppStore.getState()).toMatchObject({ isSettingsOpen: false, isNewChatModalOpen: true })
      expect(document.activeElement).not.toBe(outside)
      expect(document.activeElement?.closest('[aria-modal="true"]')?.getAttribute('aria-label') ?? document.activeElement?.closest('[aria-modal="true"]')?.textContent).toContain('New chat')
    } finally {
      act(() => root.unmount())
      host.remove()
      outside.remove()
      useAppStore.setState({ gettingStartedView: 'auto', isSettingsOpen: false, isNewChatModalOpen: false })
    }
  })

  it('offers notification-specific actions for missing workspace folders', async () => {
    const browseFolderDirectory = vi.fn().mockResolvedValue('/tmp/relinked project')
    const renameFolder = vi.fn(async () => true)
    const deleteFolder = vi.fn(async () => true)
    useAppStore.setState({
      folders: [{
        id: 'missing',
        name: 'Deleted project',
        parentId: null,
        directory: '/tmp/deleted project',
        isExpanded: true,
        missing: true,
        createdAt: new Date(),
      }],
      sessions: [
        { id: 'one', name: 'One', viewMode: 'chat', folderId: 'missing', createdAt: new Date(), updatedAt: new Date() },
        { id: 'two', name: 'Two', viewMode: 'chat', folderId: 'missing', createdAt: new Date(), updatedAt: new Date() },
      ],
      browseFolderDirectory,
      renameFolder,
      deleteFolder,
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const onRender = vi.fn()
    act(() => root.render(<Profiler id="notifications" onRender={onRender}><AppShell /></Profiler>))

    const alerts = host.querySelector('button[aria-label="1 alert"]') as HTMLButtonElement
    expect(alerts).toBeTruthy()
    act(() => alerts.click())
    const panel = host.querySelector('[data-testid="notifications-panel"]')
    expect(panel).toBeTruthy()
    expect(panel?.classList.contains('uam-shell-panel--right')).toBe(true)
    expect(panel?.textContent).toContain('Workspace folder missing: Deleted project')
    expect(panel?.textContent).toContain('/tmp/deleted project')
    expect(panel?.querySelectorAll('time')).toHaveLength(1)
    onRender.mockClear()
    for (let index = 0; index < 20; index++) {
      act(() => useAppStore.setState({ cliTranscriptBySessionId: { other: { terminalId: 'other', content: String(index) } } }))
    }
    expect(onRender).not.toHaveBeenCalled()
    const relink = Array.from(panel?.querySelectorAll('button') ?? []).find((button) => button.getAttribute('aria-label') === 'Relink')
    const remove = Array.from(panel?.querySelectorAll('button') ?? []).find((button) => button.getAttribute('aria-label') === 'Remove')
    expect(relink).toBeTruthy()
    expect(remove).toBeTruthy()

    await act(async () => relink?.click())
    expect(browseFolderDirectory).toHaveBeenCalledWith('/tmp/deleted project')
    expect(renameFolder).toHaveBeenCalledWith('missing', 'Deleted project', '/tmp/relinked project')

    renameFolder.mockResolvedValueOnce(false)
    await act(async () => relink?.click())
    expect(panel?.textContent).toContain('The workspace could not be relinked.')

    await act(async () => remove?.click())
    expect(document.body.textContent).toContain('delete 2 chats')
    expect(deleteFolder).not.toHaveBeenCalled()
    const confirmRemoval = Array.from(document.querySelectorAll('button')).find((button) => button.textContent === 'Confirm removal')
    await act(async () => confirmRemoval?.click())
    expect(deleteFolder).toHaveBeenCalledWith('missing')

    act(() => useAppStore.setState((state) => ({ folders: state.folders.map((folder) => ({ ...folder, missing: false })) })))
    expect(panel?.textContent).not.toContain('Workspace folder missing: Deleted project')
    act(() => root.unmount())
    host.remove()
  })

  it('shows shell action execution feedback in notifications', () => {
    useAppStore.setState({ shellActionNotification: 'Started shell action: Review Selection' })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<AppShell />))

    const alerts = host.querySelector('button[aria-label="1 alert"]') as HTMLButtonElement
    act(() => alerts.click())
    const panel = host.querySelector('[aria-label="Notifications"]')
    expect(panel?.textContent).toContain('Started shell action: Review Selection')
    expect(panel?.querySelectorAll('time')).toHaveLength(1)
    expect(panel?.querySelector('.uam-btn')).toBeNull()

    act(() => root.unmount())
    host.remove()
  })

  it('shows backend failures in notifications', () => {
    useAppStore.setState({ statusLine: 'Failed to persist settings.' })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<AppShell />))

    act(() => (host.querySelector('button[aria-label="1 alert"]') as HTMLButtonElement).click())
    const panel = host.querySelector('[aria-label="Notifications"]')
    expect(panel?.textContent).toContain('Application status')
    expect(panel?.textContent).toContain('Failed to persist settings.')

    act(() => root.unmount())
    host.remove()
  })

  it('records ordinary notice age while closed and preserves it through reopening and dismissal', () => {
    vi.useFakeTimers()
    const firstObserved = new Date(2026, 9, 23, 9)
    vi.setSystemTime(firstObserved)
    useAppStore.setState({ updateChecksEnabled: false, statusLine: 'Settings saved.' })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<AppShell />))
      vi.setSystemTime(new Date(2026, 9, 23, 9, 2))
      act(() => (host.querySelector('[aria-label="1 alert"]') as HTMLButtonElement).click())
      const panel = () => host.querySelector('[data-testid="notifications-panel"]')!
      const time = () => panel().querySelector('time')!
      expect(time().dateTime).toBe(firstObserved.toISOString())
      expect(time().textContent).toBe('2m')
      expect(time().getAttribute('aria-label')).toBe('2m')

      act(() => useAppStore.setState({ sidebarCollapsed: true }))
      expect(time().dateTime).toBe(firstObserved.toISOString())
      act(() => (panel().querySelector('[aria-label="Close notifications"]') as HTMLButtonElement).click())
      act(() => vi.advanceTimersByTime(200))
      expect(host.querySelector('[data-testid="notifications-panel"]')).toBeNull()
      vi.setSystemTime(new Date(2026, 9, 23, 10))
      act(() => (host.querySelector('[aria-label="1 alert"]') as HTMLButtonElement).click())
      expect(time().dateTime).toBe(firstObserved.toISOString())
      expect(time().textContent).toBe('1h')

      act(() => (panel().querySelector('[aria-label="Mark all notifications as read"]') as HTMLButtonElement).click())
      act(() => vi.advanceTimersByTime(60_000))
      act(() => useAppStore.setState({ sidebarCollapsed: false }))
      expect(host.querySelector('[aria-label="No new alerts"]')).toBeTruthy()
      expect(panel().querySelector('time')).toBeNull()
      expect(useAppStore.getState().statusLine).toBe('Settings saved.')

      // The same source resolving and returning is new activity under existing dismissal rules.
      act(() => useAppStore.setState({ statusLine: '' }))
      const returnedAt = new Date()
      act(() => useAppStore.setState({ statusLine: 'Settings saved.' }))
      expect(host.querySelector('[aria-label="1 alert"]')).toBeTruthy()
      expect(time().dateTime).toBe(returnedAt.toISOString())
      expect(time().textContent).toBe('now')
    } finally {
      act(() => root.unmount())
      host.remove()
      vi.useRealTimers()
    }
  })

  it('titles a failure with its own title when the caller gives one', () => {
    vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} })
    useAppStore.setState({ updateChecksEnabled: false, statusLine: '' })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<AppShell />))
      act(() => reportAppFailure('Chat “Parser work”: A scheduled follow-up was dropped.', '', { title: 'Follow-up dropped' }))
      act(() => reportAppFailure('The chat was not renamed.', ''))
      act(() => (host.querySelector('[aria-label="2 alerts"]') as HTMLButtonElement).click())
      const panel = host.querySelector('[data-testid="notifications-panel"]')!
      expect(Array.from(panel.querySelectorAll('.uam-np-row__title span:first-child'), (title) => title.textContent).sort()).toEqual(['Follow-up dropped', 'The chat was not renamed.'])
      expect(panel.textContent).toContain('A scheduled follow-up was dropped.')
    } finally {
      act(() => root.unmount())
      host.remove()
      vi.unstubAllGlobals()
    }
  })

  it('groups dated notices newest first and refreshes across midnight without reannouncing', () => {
    vi.useFakeTimers()
    vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} })
    vi.setSystemTime(new Date(2026, 9, 23, 23, 58))
    useAppStore.setState({ updateChecksEnabled: false, statusLine: 'Settings saved.' })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<AppShell />))
      vi.setSystemTime(new Date(2026, 9, 23, 23, 59, 30))
      for (const [id, time] of [['recent', new Date(2026, 9, 23, 23, 59)], ['older', new Date(2026, 9, 22, 23, 59)]] as const) {
        act(() => window.dispatchEvent(new CustomEvent(APP_FAILURE_EVENT, { detail: { id, time: time.toISOString(), message: `${id} failure`, detail: `${id} detail` } })))
      }
      act(() => (host.querySelector('[aria-label="3 alerts"]') as HTMLButtonElement).click())
      const panel = host.querySelector('[data-testid="notifications-panel"]')!
      const groups = () => Array.from(panel.querySelectorAll('.uam-np-group'), (group) => group.textContent)
      expect(groups()).toEqual(['Today', 'Earlier'])
      expect(Array.from(panel.querySelectorAll('.uam-np-row__title span:first-child'), (title) => title.textContent)).toEqual(['recent failure', 'Application status', 'older failure'])
      const times = Array.from(panel.querySelectorAll('time'))
      expect(times.map((time) => time.dateTime)).toEqual([
        new Date(2026, 9, 23, 23, 59).toISOString(), new Date(2026, 9, 23, 23, 58).toISOString(), new Date(2026, 9, 22, 23, 59).toISOString(),
      ])
      expect(times[0].textContent).toBe('now')
      const announcer = host.querySelector('[data-testid="transient-alert-announcer"]')!
      const announcement = announcer.innerHTML
      const transcriptRenders = mainPanelRenderCount.value
      const focusedDismiss = panel.querySelector<HTMLButtonElement>('[aria-label="Dismiss recent failure"]')!
      act(() => focusedDismiss.focus())
      act(() => vi.advanceTimersByTime(60_000))
      expect(groups()).toEqual(['Earlier'])
      expect(panel.querySelector('time')?.textContent).toBe('1m')
      expect(announcer.innerHTML).toBe(announcement)
      expect(mainPanelRenderCount.value).toBe(transcriptRenders)
      expect(document.activeElement).toBe(focusedDismiss)
      expect(host.querySelector('[aria-label="3 alerts"]')).toBeTruthy()
      expect(panel.querySelectorAll('time')).toHaveLength(3)
      expect(Array.from(panel.querySelectorAll('.uam-np-row__icon'), (icon) => icon.getAttribute('data-tone'))).toEqual(['error', 'info', 'error'])
    } finally {
      act(() => root.unmount())
      host.remove()
      vi.unstubAllGlobals()
      vi.useRealTimers()
    }
  })

  it('describes the exact timestamp once for keyboard users while relative ages refresh', async () => {
    vi.useFakeTimers()
    const observedAt = new Date(2026, 9, 23, 12, 34)
    vi.setSystemTime(observedAt)
    useAppStore.setState({ updateChecksEnabled: false, statusLine: 'Settings saved.' })
    const { host, bell, cleanup } = await mountShell()
    try {
      act(() => bell().click())
      const time = host.querySelector<HTMLTimeElement>('[data-testid="notifications-panel"] time')!
      expect(time.dateTime).toBe(observedAt.toISOString())
      expect(time.tabIndex).toBe(0)
      await act(async () => { time.focus(); await Promise.resolve() })
      expect(document.activeElement).toBe(time)
      const tooltip = document.body.querySelector('[role="tooltip"]')!
      expect(tooltip.textContent).toBe(observedAt.toLocaleString())
      expect(time.getAttribute('aria-describedby')).toBe(tooltip.id)
      expect(time.getAttribute('aria-label')).toBe('now')
      const spokenTime = () => `${time.getAttribute('aria-label')} ${tooltip.textContent}`
      expect(spokenTime().split(observedAt.toLocaleString())).toHaveLength(2)
      await act(async () => { vi.advanceTimersByTime(60_000); await Promise.resolve() })
      expect(time.textContent).toBe('1m')
      expect(time.dateTime).toBe(observedAt.toISOString())
      expect(time.getAttribute('aria-label')).toBe('1m')
      expect(spokenTime().split(observedAt.toLocaleString())).toHaveLength(2)
      expect(tooltip.textContent).toBe(observedAt.toLocaleString())
      expect(document.activeElement).toBe(time)
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('timestamps cached update availability and completed provider updates at first observation', () => {
    vi.useFakeTimers()
    const observedAt = new Date(2026, 9, 23, 12)
    vi.setSystemTime(observedAt)
    window.localStorage.setItem('uam-update-catalog-v1', JSON.stringify({
      checkedAt: observedAt.toISOString(), uam: { version: 'V4.2.0', url: 'https://example.test/uam' }, providers: {},
    }))
    useAppStore.setState({
      updateChecksEnabled: false,
      providers: [{ id: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', description: '', color: '#fff' }],
      cliVersionManager: { providers: [{
        providerId: 'codex-cli', installedVersion: '0.124.0', selectedVersion: '0.124.0',
        availableVersions: [], preferredVersion: '0.124.0', status: 'verified', message: '',
        running: false, lastCommand: '', lastOutput: '', lastInstallStatus: 'succeeded',
      }] },
    })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<AppShell />))
      vi.setSystemTime(new Date(2026, 9, 23, 12, 2))
      act(() => (host.querySelector('[aria-label="2 alerts"]') as HTMLButtonElement).click())
      const panel = host.querySelector('[data-testid="notifications-panel"]')!
      expect(panel.textContent).toContain('1 update available')
      expect(panel.textContent).toContain('Codex update completed')
      expect(Array.from(panel.querySelectorAll('time'), (time) => [time.dateTime, time.textContent])).toEqual([
        [observedAt.toISOString(), '2m'], [observedAt.toISOString(), '2m'],
      ])
      act(() => useAppStore.setState((state) => ({ cliVersionManager: {
        providers: state.cliVersionManager.providers.map((provider) => ({ ...provider, lastOutput: 'Unrelated diagnostic detail' })),
      } })))
      expect(Array.from(panel.querySelectorAll('time'), (time) => time.dateTime)).toEqual([observedAt.toISOString(), observedAt.toISOString()])
    } finally {
      act(() => root.unmount())
      host.remove()
      vi.useRealTimers()
    }
  })

  it('expands a notification row from its bar or keyboard, but not from its buttons, and labels update computers', async () => {
    const longDetail = `${'unbroken'.repeat(40)} full failure detail`
    const codex = {
      providerId: 'codex-cli', installedVersion: '0.125.0', selectedVersion: '0.125.0',
      availableVersions: [], preferredVersion: '0.125.0', status: 'verified' as const, message: '',
      running: false, lastCommand: '', lastOutput: '', lastInstallStatus: 'succeeded' as const,
    }
    useAppStore.setState({
      updateChecksEnabled: false,
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: 'macos', architecture: 'arm64', lastSeenAt: '' },
        { id: 'lab', label: 'Homelab', transport: 'ssh', sshAlias: 'homelab', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'x86_64', lastSeenAt: '' },
      ],
      providers: [{ id: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', description: '', color: '#fff' }],
      cliVersionManager: { providers: [codex], remoteProviders: [{ ...codex, executionHostId: 'lab', executionHostName: 'Homelab' }] },
    })
    window.localStorage.setItem('uam-update-catalog-v1', JSON.stringify({
      checkedAt: new Date().toISOString(), uam: { version: 'V0.0.1', url: '' }, providers: { 'codex-cli': { version: '0.130.0', url: '' } },
    }))
    // jsdom has no layout: a title longer than 40 characters reports itself as cut off.
    const scrollWidth = Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'scrollWidth')
    Object.defineProperty(HTMLElement.prototype, 'scrollWidth', { configurable: true, get(this: HTMLElement) { return this.dataset.npTitle && (this.textContent ?? '').length > 40 ? 500 : 0 } })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<AppShell />))
      act(() => reportAppNotice('Short notice.', 'info'))
      act(() => reportAppNotice('A notice title that is far too long to fit on one line of the panel.', 'info'))
      act(() => reportAppFailure('Could not save.', longDetail))
      act(() => (host.querySelector('[data-notification-bell]') as HTMLButtonElement).click())
      const panel = host.querySelector('[data-testid="notifications-panel"]')!

      const recovery = vi.fn()
      act(() => reportAppNotice('Message changed. Editing paused.', 'warning', { id: 'edit-warning', detail: 'Retained context', actions: [{ label: 'Recover edit', run: recovery }] }))
      act(() => reportAppNotice('Message changed. Editing paused.', 'warning', { id: 'edit-warning', detail: 'Retained context', actions: [{ label: 'Recover edit', run: recovery }] }))
      expect(Array.from(panel.querySelectorAll('.uam-np-row')).filter(row => row.textContent?.includes('Message changed'))).toHaveLength(1)
      const recoveryButton = Array.from(panel.querySelectorAll('button')).find(button => button.getAttribute('aria-label') === 'Recover edit')!
      await act(async () => recoveryButton.click())
      expect(recovery).toHaveBeenCalledTimes(1)
      recoveryButton.focus()
      act(() => resolveAppNotice('edit-warning'))
      expect(document.activeElement).toBe(panel.querySelector('[data-notifications-heading]'))
      expect(panel.textContent).not.toContain('Message changed')

      // Each completed update names its computer instead of folding it into the title.
      const completed = Array.from(panel.querySelectorAll('.uam-np-row')).filter((row) => row.textContent?.includes('Codex update completed'))
      expect(completed.map((row) => row.querySelector('.uam-np-row__host')?.textContent).sort()).toEqual(['Homelab', 'This computer'])
      expect(panel.textContent).not.toContain('Codex · Homelab update completed')
      // Copy and dismiss still name the computer, so the two rows stay distinguishable.
      expect(completed.map((row) => row.querySelector('[aria-label^="Dismiss"]')?.getAttribute('aria-label')).sort()).toEqual(['Dismiss Codex update completed', 'Dismiss Codex · Homelab update completed'])

      const rowFor = (text: string) => Array.from(panel.querySelectorAll<HTMLElement>('.uam-np-row')).find((candidate) => candidate.textContent?.includes(text))!
      // A short notice without detail has nothing to reveal; a cut-off title does.
      expect(rowFor('Short notice.').querySelector('[role="button"]')).toBeNull()
      const cutOff = rowFor('far too long').querySelector<HTMLElement>('[aria-expanded]')!
      act(() => cutOff.click())
      expect(cutOff.getAttribute('aria-expanded')).toBe('true')

      // Available updates on two computers list each update with its computer when expanded.
      const updatesRow = rowFor('2 updates available')
      act(() => updatesRow.querySelector<HTMLElement>('[aria-expanded]')!.click())
      expect(Array.from(updatesRow.querySelectorAll('.uam-np-row__detail li'), (line) => line.textContent).sort()).toEqual(['HomelabCodex 0.130.0', 'This computerCodex 0.130.0'])

      const row = Array.from(panel.querySelectorAll<HTMLElement>('.uam-np-row')).find((candidate) => candidate.textContent?.includes('Could not save.'))!
      const toggle = row.querySelector<HTMLElement>('[aria-expanded]')!
      const detail = () => row.querySelector('.uam-np-row__detail')
      expect(toggle.getAttribute('role')).toBe('button')
      expect(toggle.tabIndex).toBe(0)
      expect(toggle.getAttribute('aria-expanded')).toBe('false')
      expect(detail()).toBeNull()

      // Clicking the bar outside the title expands; clicking again collapses.
      act(() => { row.querySelector('.uam-np-row__icon')!.dispatchEvent(new MouseEvent('click', { bubbles: true })) })
      expect(toggle.getAttribute('aria-expanded')).toBe('true')
      expect(detail()?.textContent).toContain(longDetail)
      // Clicking inside the detail (to select a word) or finishing a selection does not collapse it.
      act(() => { detail()!.dispatchEvent(new MouseEvent('click', { bubbles: true })) })
      expect(toggle.getAttribute('aria-expanded')).toBe('true')
      const getSelection = vi.spyOn(window, 'getSelection').mockReturnValue({ isCollapsed: false } as Selection)
      act(() => { row.dispatchEvent(new MouseEvent('click', { bubbles: true })) })
      expect(toggle.getAttribute('aria-expanded')).toBe('true')
      getSelection.mockRestore()
      act(() => { row.dispatchEvent(new MouseEvent('click', { bubbles: true })) })
      expect(toggle.getAttribute('aria-expanded')).toBe('false')

      // Buttons inside the row act alone.
      act(() => { row.querySelector<HTMLButtonElement>('[aria-label="Copy message"]')!.click() })
      expect(toggle.getAttribute('aria-expanded')).toBe('false')

      // Enter and Space toggle from the keyboard and keep focus on the control.
      act(() => toggle.focus())
      act(() => { toggle.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true })) })
      expect(toggle.getAttribute('aria-expanded')).toBe('true')
      act(() => { toggle.dispatchEvent(new KeyboardEvent('keydown', { key: ' ', bubbles: true })) })
      expect(toggle.getAttribute('aria-expanded')).toBe('false')
      expect(document.activeElement).toBe(toggle)
    } finally {
      act(() => root.unmount())
      host.remove()
      window.localStorage.removeItem('uam-update-catalog-v1')
      if (scrollWidth) Object.defineProperty(HTMLElement.prototype, 'scrollWidth', scrollWidth)
      else delete (HTMLElement.prototype as { scrollWidth?: number }).scrollWidth
    }
  })

  it('notifies when a remote chat disconnects and when it reconnects', async () => {
    useAppStore.setState({
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: 'macos', architecture: 'arm64', lastSeenAt: '' },
        { id: 'lab', label: 'Homelab', transport: 'ssh', sshAlias: 'homelab', runnerStatus: 'ready', runnerVersion: '4.8.0-alpha-2', platform: 'linux', architecture: 'x86_64', lastSeenAt: '' },
      ],
      sessions: [{ id: 'remote-chat', name: 'Containers', viewMode: 'chat', folderId: null, executionHostId: 'lab', createdAt: new Date(), updatedAt: new Date() }],
      acpBindingBySessionId: {
        'remote-chat': { lastError: 'Provider model unavailable.' } as ReturnType<typeof useAppStore.getState>['acpBindingBySessionId'][string],
      },
      cliBindingBySessionId: {
        'remote-chat': { terminalId: 'remote-terminal', boundChatId: 'remote-chat', running: false, lifecycleState: 'stopped', turnState: 'idle', processing: false, readySinceLastSelect: false, active: true, lastError: 'Codex app-server process exited during an active turn.' },
      },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => root.render(<AppShell />))

    expect(host.querySelector('button[aria-label="1 alert"]')).toBeTruthy()
    act(() => (host.querySelector('button[aria-label="1 alert"]') as HTMLButtonElement).click())
    expect(host.textContent).toContain('Homelab connection issue')
    expect(host.textContent).toContain('Containers: connection lost')
    expect(host.querySelectorAll('[data-testid="notifications-panel"] time')).toHaveLength(1)

    await act(async () => useAppStore.setState((state) => ({
      cliBindingBySessionId: {
        ...state.cliBindingBySessionId,
        'remote-chat': { ...state.cliBindingBySessionId['remote-chat'], running: true, lifecycleState: 'idle', lastError: '' },
      },
    })))
    expect(host.textContent).toContain('Homelab reconnected')
    expect(host.textContent).toContain('The remote connection is available again.')
    expect(host.querySelectorAll('[data-testid="notifications-panel"] time')).toHaveLength(1)

    act(() => root.unmount())
    host.remove()
  })

  it('does not rerender the shell for unrelated background runtime updates', async () => {
    useAppStore.setState({
      sessions: [{ id: 'background', name: 'Background', viewMode: 'chat', folderId: null, executionHostId: 'local', createdAt: new Date(), updatedAt: new Date() }],
      acpBindingBySessionId: {
        background: {
          sessionId: 'native-background',
          providerId: 'codex-cli',
          protocolKind: 'codex-acp',
          threadId: '',
          running: true,
          lifecycleState: 'processing',
          processing: true,
          readySinceLastSelect: false,
          processingStartedAtMs: Date.now(),
          lastError: '',
          recentStderr: '',
          lastExitCode: null,
          diagnostics: [],
          toolCalls: [],
          planEntries: [],
          availableModes: [],
          currentModeId: 'default',
          availableModels: [],
          currentModelId: '',
          turnEvents: [],
          turnUserMessageIndex: 0,
          turnAssistantMessageIndex: 1,
          turnSerial: 1,
          pendingPermission: null,
          pendingUserInput: null,
          agentInfo: null,
        },
      },
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => {
      root.render(<AppShell />)
      await Promise.resolve()
    })
    const rendersBeforeRuntimeUpdate = mainPanelRenderCount.value

    act(() => useAppStore.setState((state) => ({
      acpBindingBySessionId: {
        ...state.acpBindingBySessionId,
        background: {
          ...state.acpBindingBySessionId.background,
          turnEvents: [{ type: 'assistant_text', text: 'Streaming in the background.' }],
        },
      },
    })))

    expect(mainPanelRenderCount.value).toBe(rendersBeforeRuntimeUpdate)

    act(() => root.unmount())
    host.remove()
  })

  it('dismisses each notification and keeps it dismissed when the panel reopens', () => {
    useAppStore.setState({
      shellActionNotification: 'Shell actions applied successfully.',
      folders: [{
        id: 'missing',
        name: 'Deleted project',
        parentId: null,
        directory: '/tmp/deleted project',
        isExpanded: true,
        missing: true,
        createdAt: new Date(),
      }],
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<AppShell />))

    act(() => (host.querySelector('button[aria-label="2 alerts"]') as HTMLButtonElement).click())
    act(() => (host.querySelector(`button[aria-label="Dismiss ${FILE_MANAGER_NAME} action"]`) as HTMLButtonElement).click())
    expect(host.textContent).not.toContain('Shell actions applied successfully.')
    expect(useAppStore.getState().shellActionNotification).toBe('')
    expect(document.activeElement).toBe(host.querySelector('[data-notifications-heading]'))
    expect(host.querySelector('button[aria-label="1 alert"]')).toBeTruthy()

    act(() => (host.querySelector('button[aria-label="Dismiss Workspace folder missing: Deleted project"]') as HTMLButtonElement).click())
    expect(host.textContent).toContain('You’re all caught up')
    expect(host.querySelector('button[aria-label="No new alerts"]')).toBeTruthy()

    act(() => (host.querySelector('button[aria-label="Close notifications"]') as HTMLButtonElement).click())
    act(() => (host.querySelector('button[aria-label="No new alerts"]') as HTMLButtonElement).click())
    expect(host.textContent).toContain('You’re all caught up')
    expect(host.textContent).not.toContain('Shell actions applied successfully.')
    expect(host.textContent).not.toContain('Workspace folder missing: Deleted project')

    act(() => useAppStore.setState({ shellActionNotification: 'Shell actions applied successfully.' }))
    expect(host.querySelector('button[aria-label="1 alert"]')).toBeTruthy()
    act(() => useAppStore.setState({ folders: [{ ...useAppStore.getState().folders[0], missing: false }] }))
    act(() => useAppStore.setState({ folders: [{ ...useAppStore.getState().folders[0], missing: true }] }))
    expect(host.querySelector('button[aria-label="2 alerts"]')).toBeTruthy()

    act(() => root.unmount())
    host.remove()
  })

  it('keeps right-side tool windows mutually exclusive', async () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => root.render(<AppShell />))
    expect((host.querySelector('.uam-app') as HTMLElement).dataset.rightPanelOpen).toBe('false')

    act(() => (host.querySelector('button[aria-label="No new alerts"]') as HTMLButtonElement).click())
    expect(host.querySelector('[data-testid="notifications-panel"]')).toBeTruthy()
    expect(host.textContent).toContain('You’re all caught up')
    expect((host.querySelector('.uam-app') as HTMLElement).dataset.rightPanelOpen).toBe('true')

    act(() => (host.querySelector('button[aria-label="Check for updates"]') as HTMLButtonElement).click())
    expect(host.querySelector('[data-testid="notifications-panel"]')).toBeNull()
    expect(host.querySelector('[data-testid="updates-panel"]')?.classList.contains('uam-shell-panel--right')).toBe(true)

    await act(async () => {
      ;(host.querySelector('button[aria-label="Open Git/SVN commit panel"]') as HTMLButtonElement).click()
      await Promise.resolve()
    })
    expect(host.querySelector('[data-testid="updates-panel"]')).toBeNull()
    expect(host.querySelector('[data-testid="commit-panel"]')?.classList.contains('uam-shell-panel--right')).toBe(true)

    act(() => root.unmount())
    host.remove()
  })

  it('clamps sidebar and commit panel widths independently', () => {
    useAppStore.setState({
      sidebarWidthPx: 320,
      commitPanelWidthPx: 420,
      commitPanelOpen: true,
    })

    act(() => {
      useAppStore.getState().setSidebarWidthPx(900)
    })

    expect(useAppStore.getState().sidebarWidthPx).toBe(520)
    expect(useAppStore.getState().commitPanelWidthPx).toBe(420)

    act(() => {
      useAppStore.getState().setCommitPanelWidthPx(100)
    })

    expect(useAppStore.getState().sidebarWidthPx).toBe(520)
    expect(useAppStore.getState().commitPanelWidthPx).toBe(320)
  })

  it('temporarily hides the chat selector when both side panels would starve the chat', () => {
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: 1001 })
    useAppStore.setState({ sidebarCollapsed: false, sidebarWidthPx: 320, commitPanelOpen: true, commitPanelWidthPx: 420 })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<AppShell />))

    expect(host.querySelector('[data-testid="commit-panel"]')).toBeTruthy()
    expect(host.querySelector('[data-testid="chat-selector-panel"]')).toBeNull()

    act(() => root.unmount())
    host.remove()
  })

  it('resizes both outer panels from accessible keyboard separators', () => {
    useAppStore.setState({ commitPanelOpen: true })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<AppShell />))

    const sidebar = host.querySelector('[aria-label="Resize chat selector"]') as HTMLElement
    const commit = host.querySelector('[aria-label="Resize Git/SVN commit panel"]') as HTMLElement
    expect(sidebar.tabIndex).toBe(0)
    expect(sidebar.getAttribute('aria-valuemin')).toBe('260')
    expect(sidebar.getAttribute('aria-valuenow')).toBe('320')
    act(() => sidebar.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true })))
    expect(useAppStore.getState().sidebarWidthPx).toBe(336)
    act(() => sidebar.dispatchEvent(new KeyboardEvent('keydown', { key: 'Home', bubbles: true })))
    expect(useAppStore.getState().sidebarWidthPx).toBe(260)

    expect(commit.getAttribute('aria-valuemax')).toBe('680')
    act(() => commit.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true })))
    expect(useAppStore.getState().commitPanelWidthPx).toBe(436)
    act(() => commit.dispatchEvent(new KeyboardEvent('keydown', { key: 'End', bubbles: true })))
    expect(useAppStore.getState().commitPanelWidthPx).toBe(680)

    act(() => root.unmount())
    host.remove()
  })

  it('collapses and expands the sidebar without changing the active chat', () => {
    useAppStore.setState({
      sessions: [
        { id: 'chat-1', name: 'Chat 1', viewMode: 'chat', folderId: 'folder', createdAt: new Date(), updatedAt: new Date() },
        { id: 'chat-2', name: 'Chat 2', viewMode: 'chat', folderId: 'folder', createdAt: new Date(), updatedAt: new Date() },
      ],
      activeSessionId: 'chat-2',
    })

    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)

    act(() => {
      root.render(<AppShell />)
    })

    const collapseButton = host.querySelector('button[aria-label="Collapse chat selector"]') as HTMLButtonElement
    act(() => {
      collapseButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(useAppStore.getState().activeSessionId).toBe('chat-2')
    expect(host.querySelector('[data-testid="sidebar"]')).toBeNull()

    const expandButton = host.querySelector('button[aria-label="Expand chat selector"]') as HTMLButtonElement
    act(() => {
      expandButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(useAppStore.getState().activeSessionId).toBe('chat-2')
    expect(host.querySelector('[data-testid="sidebar"]')).toBeTruthy()

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('opens and closes the commit panel without changing the active chat', async () => {
    useAppStore.setState({
      sessions: [
        { id: 'chat-1', name: 'Chat 1', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/project', createdAt: new Date(), updatedAt: new Date() },
      ],
      activeSessionId: 'chat-1',
      getVcsCommitStatus: vi.fn().mockResolvedValue({
        available: false,
        vcsTypes: [],
        activeVcsType: 'git',
        workspaceDirectory: '/tmp/project',
        branchOrRevision: '',
        changedFiles: [],
        warning: 'No Git or SVN repository detected for this workspace.',
        error: '',
      }),
    })

    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)

    act(() => {
      root.render(<AppShell />)
    })

    const openButton = host.querySelector('button[aria-label="Open Git/SVN commit panel"]') as HTMLButtonElement
    await act(async () => {
      openButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
      await import('./VcsCommitPanel')
    })

    expect(useAppStore.getState().activeSessionId).toBe('chat-1')
    expect(host.textContent).toContain('Commit')
    expect(host.textContent).toContain('No Git or SVN repository detected for this workspace.')

    const closeButton = host.querySelector('button[aria-label="Close commit panel"]') as HTMLButtonElement
    act(() => {
      closeButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(useAppStore.getState().activeSessionId).toBe('chat-1')

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('switches the VCS panel to the newly focused chat', async () => {
    const getVcsCommitStatus = vi.fn(async (chatId: string) => ({
      available: true,
      vcsTypes: ['git' as const],
      activeVcsType: 'git' as const,
      workspaceDirectory: `/tmp/${chatId}`,
      branchOrRevision: chatId,
      changedFiles: [],
      lineStatsReady: true,
      warning: '',
      error: '',
    }))
    useAppStore.setState({
      sessions: [
        { id: 'chat-1', name: 'Chat 1', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/chat-1', createdAt: new Date(), updatedAt: new Date() },
        { id: 'chat-2', name: 'Chat 2', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/chat-2', createdAt: new Date(), updatedAt: new Date() },
      ],
      activeSessionId: 'chat-1',
      commitPanelOpen: true,
      getVcsCommitStatus,
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)

    await act(async () => {
      root.render(<AppShell />)
      await Promise.resolve()
    })
    expect(host.querySelector('[title="/tmp/chat-1"]')).toBeTruthy()

    await act(async () => {
      useAppStore.setState({ activeSessionId: 'chat-2' })
      await Promise.resolve()
    })
    expect(host.querySelector('[title="/tmp/chat-2"]')).toBeTruthy()
    expect(getVcsCommitStatus).toHaveBeenCalledWith('chat-2', 'git', expect.any(Object))

    act(() => root.unmount())
    host.remove()
  })

  it('renders commit files as checklist rows with line stats and no diff view', async () => {
    useAppStore.setState({
      sessions: [
        { id: 'chat-1', name: 'Chat 1', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/project', createdAt: new Date(), updatedAt: new Date() },
      ],
      activeSessionId: 'chat-1',
      getVcsCommitStatus: vi.fn().mockResolvedValue({
        available: true,
        vcsTypes: ['git'],
        activeVcsType: 'git',
        workspaceDirectory: '/tmp/project',
        branchOrRevision: 'main',
        changedFiles: [
          { path: 'src/app.ts', status: ' M', staged: false, additions: 12, deletions: 3, binary: false },
          { path: 'assets/logo.png', status: '??', staged: false, additions: 0, deletions: 0, binary: true },
        ],
        warning: '',
        error: '',
      }),
    })

    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)

    act(() => {
      root.render(<AppShell />)
    })

    const openButton = host.querySelector('button[aria-label="Open Git/SVN commit panel"]') as HTMLButtonElement
    await act(async () => {
      openButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
      await Promise.resolve()
    })

    expect(host.textContent).toContain('2 changed files')
    expect(host.querySelector('[title="src/app.ts"]')).toBeTruthy()
    expect(host.textContent).toContain('+12')
    expect(host.textContent).toContain('-3')
    expect(host.querySelector('[title="assets/logo.png"]')).toBeTruthy()
    expect(host.textContent).toContain('BIN')
    expect(host.textContent).not.toContain('Diff')
    expect(host.textContent).not.toContain('No diff available')
    expect(useAppStore.getState().activeSessionId).toBe('chat-1')

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('generates and commits title and description for selected files', async () => {
    const generateVcsCommitMessage = vi.fn().mockResolvedValue({
      title: 'Update commit panel',
      description: '- Refresh checklist file controls',
    })
    const commitVcsChanges = vi.fn().mockResolvedValue({
      ok: true,
      message: 'Git commit created.',
      error: '',
    })
    useAppStore.setState({
      sessions: [
        { id: 'chat-1', name: 'Chat 1', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/project', createdAt: new Date(), updatedAt: new Date() },
      ],
      activeSessionId: 'chat-1',
      getVcsCommitStatus: vi.fn().mockResolvedValue({
        available: true,
        vcsTypes: ['git'],
        activeVcsType: 'git',
        workspaceDirectory: '/tmp/project',
        branchOrRevision: 'main',
        changedFiles: [
          { path: 'src/app.ts', status: ' M', staged: false, additions: 12, deletions: 3, binary: false },
        ],
        warning: '',
        error: '',
      }),
      generateVcsCommitMessage,
      commitVcsChanges,
    })

    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)

    act(() => {
      root.render(<AppShell />)
    })

    const openButton = host.querySelector('button[aria-label="Open Git/SVN commit panel"]') as HTMLButtonElement
    await act(async () => {
      openButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
      await Promise.resolve()
    })

    const fileCheckbox = host.querySelector('button[role="checkbox"][aria-label="Select src/app.ts"]') as HTMLButtonElement
    await act(async () => {
      fileCheckbox.dispatchEvent(new MouseEvent('click', { bubbles: true }))
      await Promise.resolve()
    })

    const aiButton = host.querySelector('button[aria-label="Generate commit message"]') as HTMLButtonElement
    await act(async () => {
      aiButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
      await Promise.resolve()
    })

    expect(generateVcsCommitMessage).toHaveBeenCalledWith('chat-1', 'git', ['src/app.ts'])
    expect((host.querySelector('input[aria-label="Commit summary"]') as HTMLInputElement).value).toBe('Update commit panel')
    expect((host.querySelector('textarea[aria-label="Commit description"]') as HTMLTextAreaElement).value).toBe('- Refresh checklist file controls')

    const commitButton = Array.from(host.querySelectorAll('button')).find((button) => /^Commit \d+ files?$/.test(button.textContent ?? '')) as HTMLButtonElement
    await act(async () => {
      commitButton.dispatchEvent(new MouseEvent('click', { bubbles: true }))
      await Promise.resolve()
    })

    expect(commitVcsChanges).toHaveBeenCalledWith('chat-1', 'git', 'Update commit panel\n\n- Refresh checklist file controls', ['src/app.ts'])
    expect(useAppStore.getState().activeSessionId).toBe('chat-1')

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('does not apply a generated message after switching chats', async () => {
    let finishGeneration: (value: { title: string; description: string }) => void = () => {}
    const generateVcsCommitMessage = vi.fn(() => new Promise<{ title: string; description: string }>((resolve) => {
      finishGeneration = resolve
    }))
    useAppStore.setState({
      sessions: [
        { id: 'chat-1', name: 'Chat 1', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/one', createdAt: new Date(), updatedAt: new Date() },
        { id: 'chat-2', name: 'Chat 2', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/two', createdAt: new Date(), updatedAt: new Date() },
      ],
      activeSessionId: 'chat-1',
      commitPanelOpen: true,
      getVcsCommitStatus: vi.fn(async (chatId: string) => ({
        available: true,
        vcsTypes: ['git' as const],
        activeVcsType: 'git' as const,
        workspaceDirectory: chatId === 'chat-1' ? '/tmp/one' : '/tmp/two',
        branchOrRevision: 'main',
        changedFiles: [{
          path: chatId === 'chat-1' ? 'one.ts' : 'two.ts',
          status: ' M',
          staged: false,
          additions: 1,
          deletions: 0,
          binary: false,
        }],
        lineStatsReady: true,
        warning: '',
        error: '',
      })),
      generateVcsCommitMessage,
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => { root.render(<AppShell />); await Promise.resolve() })

    act(() => (host.querySelector('button[aria-label="Select one.ts"]') as HTMLButtonElement).click())
    act(() => (host.querySelector('button[aria-label="Generate commit message"]') as HTMLButtonElement).click())
    await act(async () => {
      useAppStore.setState({ activeSessionId: 'chat-2' })
      await Promise.resolve()
    })
    const summary = host.querySelector('input[aria-label="Commit summary"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(summary, 'Second chat draft')
      summary.dispatchEvent(new Event('input', { bubbles: true }))
    })
    await act(async () => {
      finishGeneration({ title: 'First chat suggestion', description: 'Only for chat 1' })
      await Promise.resolve()
    })

    expect(summary.value).toBe('Second chat draft')

    act(() => root.unmount())
    host.remove()
  })

  it('does not apply a completed commit to a different active chat', async () => {
    let finishCommit: (value: { ok: boolean; message: string; error: string }) => void = () => {}
    const commitVcsChanges = vi.fn(() => new Promise<{ ok: boolean; message: string; error: string }>((resolve) => {
      finishCommit = resolve
    }))
    useAppStore.setState({
      sessions: [
        { id: 'chat-1', name: 'Chat 1', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/one', createdAt: new Date(), updatedAt: new Date() },
        { id: 'chat-2', name: 'Chat 2', viewMode: 'chat', folderId: 'folder', workspaceDirectory: '/tmp/two', createdAt: new Date(), updatedAt: new Date() },
      ],
      activeSessionId: 'chat-1',
      commitPanelOpen: true,
      getVcsCommitStatus: vi.fn(async (chatId: string) => ({
        available: true,
        vcsTypes: ['git' as const],
        activeVcsType: 'git' as const,
        workspaceDirectory: chatId === 'chat-1' ? '/tmp/one' : '/tmp/two',
        branchOrRevision: 'main',
        changedFiles: [{ path: chatId === 'chat-1' ? 'one.ts' : 'two.ts', status: ' M', staged: false, additions: 1, deletions: 0, binary: false }],
        lineStatsReady: true,
        warning: '',
        error: '',
      })),
      commitVcsChanges,
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    await act(async () => { root.render(<AppShell />); await Promise.resolve() })

    act(() => (host.querySelector('button[aria-label="Select one.ts"]') as HTMLButtonElement).click())
    const summary = host.querySelector('input[aria-label="Commit summary"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(summary, 'Commit chat one')
      summary.dispatchEvent(new Event('input', { bubbles: true }))
    })
    act(() => (Array.from(host.querySelectorAll('button')).find((button) => /^Commit \d+ files?$/.test(button.textContent ?? '')) as HTMLButtonElement).click())
    await act(async () => {
      useAppStore.setState({ activeSessionId: 'chat-2' })
      finishCommit({ ok: true, message: 'Git commit created.', error: '' })
      await Promise.resolve()
    })

    expect(host.querySelector('[title="/tmp/two"]')).toBeTruthy()
    expect(host.textContent).not.toContain('Git commit created.')
    expect(host.textContent).not.toContain('Committing…')
    act(() => root.unmount())
    host.remove()
  })
  it('moves a repeated notice to the bottom of the stack with its raised count', () => {
    const notice = (id: string, message: string) => ({ id, tone: 'info' as const, message, actionLabel: 'View', action: 'notifications' as const })
    let stack = pushStackedAlert([], notice('a', 'One'))
    stack = pushStackedAlert(stack, notice('b', 'Two'))
    stack = pushStackedAlert(stack, notice('c', 'One'))
    expect(stack.map((item) => [item.id, item.message, item.count])).toEqual([['b', 'Two', 1], ['a', 'One', 2]])
  })
  it('gives a notice re-raised during its predecessor exit a distinct id', () => {
    const notice = { id: 'updates-1', tone: 'info' as const, message: 'Update ready', actionLabel: 'View', action: 'updates' as const }
    const stack = pushStackedAlert([{ ...notice, count: 1, leaving: true }], notice)
    expect(stack).toHaveLength(2)
    expect(stack[1].id).not.toBe('updates-1')
    expect(stack[1].count).toBe(1)
  })
  it('stacks distinct notices newest at the bottom, counts identical repeats and collapses overflow', async () => {
    vi.useFakeTimers()
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 768 })
    useAppStore.setState({ updateChecksEnabled: false })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    const messages = () => [...host.querySelectorAll('.uam-transient-alert-slot:not([hidden]) [aria-label="Notification message"]')].map((node) => node.firstChild?.textContent)
    try {
      await act(async () => root.render(<AppShell />))
      act(() => reportAppFailure('Subagent conversation unavailable.', 'one'))
      act(() => reportAppFailure('Subagent conversation unavailable.', 'two'))
      act(() => reportAppFailure('Subagent conversation unavailable.', 'three'))
      // Rapid identical failures stay one notice with a visible count instead of silently restarting.
      expect(messages()).toEqual(['Subagent conversation unavailable.'])
      expect(host.querySelector('[data-testid="transient-alert-count"]')?.textContent).toBe('×3')
      act(() => vi.advanceTimersByTime(4000))
      for (const n of [1, 2, 3, 4]) act(() => reportAppNotice(`Notice ${n}`))
      // 30% of 768px holds 4 rows: the toggle plus the 4 newest; the oldest collapses behind it.
      expect(messages()).toEqual(['Notice 1', 'Notice 2', 'Notice 3', 'Notice 4'])
      const toggle = () => [...host.querySelectorAll('button')].find((button) => /^Show/.test(button.textContent ?? ''))!
      expect(toggle().textContent).toBe('Show 1 more')
      act(() => toggle().click())
      expect(messages()).toEqual(['Subagent conversation unavailable.', 'Notice 1', 'Notice 2', 'Notice 3', 'Notice 4'])
      expect(toggle().getAttribute('aria-expanded')).toBe('true')
      act(() => toggle().click())
      expect(messages()).toHaveLength(4)
      // Focusing the stack's toggle holds no notice; only a hovered or focused notice holds its own countdown.
      act(() => toggle().focus())
      // The oldest expires on its own timer; the rest keep theirs.
      act(() => vi.advanceTimersByTime(1000)); act(() => vi.advanceTimersByTime(200))
      expect(messages()).toEqual(['Notice 1', 'Notice 2', 'Notice 3', 'Notice 4'])
      expect(toggle()).toBeUndefined()
      // Dismiss (button or Escape) removes only that notice.
      act(() => host.querySelectorAll<HTMLButtonElement>('[aria-label="Dismiss alert"]')[3].click())
      act(() => host.querySelector('.uam-transient-alert-slot:not([hidden]) [data-testid="transient-alert-item"]')!.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
      act(() => vi.advanceTimersByTime(200))
      expect(messages()).toEqual(['Notice 2', 'Notice 3'])
      act(() => vi.advanceTimersByTime(5200))
      expect(host.querySelector('[data-testid="transient-alert"]')).toBeNull()
    } finally { act(() => root.unmount()); host.remove(); vi.useRealTimers() }
  })

  it('keeps failed moves in notifications after the transient alert is dismissed', async () => {
    vi.useFakeTimers()
    const originalMove = useAppStore.getState().moveResourceToCollection
    useAppStore.setState({
      updateChecksEnabled: false,
      resourceCollections: [{ id: 'destination', name: 'Destination', collapsed: false, references: [] }],
      moveResourceToCollection: vi.fn().mockRejectedValueOnce(new Error('Membership changed')).mockRejectedValueOnce(new Error('Transport closed')),
    })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<AppShell />))
      expect(host.querySelector('[data-testid="transient-alert"]')).toBeNull()
      await act(async () => { await moveResourceToCollection('destination', 'workspace-folder', 'folder', 'Workspace') })
      const alert = host.querySelector('[data-testid="transient-alert"]')!
      expect(host.querySelector('[data-testid="transient-alert-announcer"]')?.getAttribute('aria-live')).toBe('polite')
      expect(alert.textContent).toContain('Could not move "Workspace".')
      act(() => (host.querySelector('[aria-label="Dismiss alert"]') as HTMLButtonElement).click())
      act(() => vi.advanceTimersByTime(200))
      expect(host.querySelector('[data-testid="transient-alert"]')).toBeNull()
      await act(async () => { await moveResourceToCollection('destination', 'workspace-folder', 'folder', 'Workspace') })
      act(() => vi.advanceTimersByTime(5000))
      act(() => vi.advanceTimersByTime(200))
      expect(host.querySelector('[data-testid="transient-alert"]')).toBeNull()
      act(() => (host.querySelector('[aria-label="2 alerts"]') as HTMLButtonElement).click())
      const panel = host.querySelector('[data-testid="notifications-panel"]')!
      expect(panel.querySelectorAll('time')).toHaveLength(2)
      expect(panel.textContent).toContain('Transport closed')
      act(() => useAppStore.setState({ statusLine: 'Another status' }))
      expect(panel.querySelectorAll('time')).toHaveLength(3)
      act(() => (panel.querySelector(`[aria-label='Dismiss Could not move "Workspace".']`) as HTMLButtonElement).click())
      expect(panel.querySelectorAll('time')).toHaveLength(2)
      act(() => (panel.querySelector('[aria-label="Close notifications"]') as HTMLButtonElement).click())
      act(() => (host.querySelector('[aria-label="2 alerts"]') as HTMLButtonElement).click())
      expect(host.querySelectorAll('[data-testid="notifications-panel"] time')).toHaveLength(2)
    } finally {
      act(() => root.unmount())
      host.remove()
      useAppStore.setState({ moveResourceToCollection: originalMove })
      vi.useRealTimers()
    }
  })

  const mountShell = async () => {
    // Real keyboard focus opens the shared Radix tooltip in this jsdom fixture.
    const observed = new Set<Element>()
    const callbacks = new Set<ResizeObserverCallback>()
    vi.stubGlobal('ResizeObserver', class {
      constructor(private callback: ResizeObserverCallback) { callbacks.add(callback) }
      observe(element: Element) { callbacks.add(this.callback); observed.add(element) }
      unobserve(element: Element) { observed.delete(element) }
      disconnect() { callbacks.delete(this.callback) }
    })
    const layoutRects = new Map<Element, DOMRect>()
    const nativeRect = HTMLElement.prototype.getBoundingClientRect
    vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockImplementation(function () {
      if (layoutRects.has(this)) return layoutRects.get(this)!
      if (this.classList.contains('uam-app')) return new DOMRect(0, 0, window.innerWidth, 800)
      if (this.classList.contains('uam-side-rail--right')) return new DOMRect(window.innerWidth - 44, 44, 44, 756)
      if (this.hasAttribute('data-notification-bell')) return new DOMRect(window.innerWidth - 37, 722, 30, 30)
      if (this.dataset.testid === 'transient-alert') {
        const width = Number.parseFloat(this.style.width) || 360
        const height = Math.min(36, Number.parseFloat(this.style.maxHeight) || 36)
        return new DOMRect(window.innerWidth - (Number.parseFloat(this.style.right) || 0) - width,
          window.innerHeight - (Number.parseFloat(this.style.bottom) || 0) - height, width, height)
      }
      if (this.closest('[data-testid="transient-alert"]') && this.tagName === 'BUTTON')
        return new DOMRect(0, 0, ['Dismiss alert', 'Copy message'].includes(this.getAttribute('aria-label') ?? '') ? 26 : 140, 26)
      return nativeRect.call(this)
    })
    // jsdom cannot tell how focus arrived; .focus() here stands for keyboard focus unless a test says otherwise.
    const focusOrigin = { keyboard: true }
    const matches = Element.prototype.matches
    vi.spyOn(Element.prototype, 'matches').mockImplementation(function (this: Element, selector: string) {
      return selector === ':focus-visible' ? focusOrigin.keyboard : matches.call(this, selector)
    })
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    await act(async () => root.render(<AppShell />))
    return {
      host,
      focusOrigin,
      alertSurface: () => host.querySelector<HTMLElement>('[data-testid="transient-alert"]'),
      bell: () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => /^(?:[0-9]+ alerts?|No new alerts)$/.test(button.getAttribute('aria-label') ?? ''))!,
      layoutRects,
      observed,
      activeObserverCount: () => callbacks.size,
      notifyResize: () => act(() => { callbacks.forEach((callback) => callback([], {} as ResizeObserver)); vi.advanceTimersByTime(20) }),
      settle: (ms: number) => act(() => { vi.advanceTimersByTime(ms) }),
      cleanup: () => { act(() => root.unmount()); host.remove(); vi.unstubAllGlobals() },
    }
  }

  it('publishes into one pre-existing empty polite announcer without repeating duplicate, rerender or closing notices', async () => {
    vi.useFakeTimers()
    const originalHeight = window.innerHeight
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 800 })
    useAppStore.setState({ updateChecksEnabled: false })
    const { host, alertSurface, settle, cleanup } = await mountShell()
    let observer: MutationObserver | undefined
    try {
      const announcer = host.querySelector<HTMLElement>('[data-testid="transient-alert-announcer"]')!
      expect(announcer).toBeTruthy()
      expect(announcer.textContent).toBe('')
      expect(announcer.getAttribute('role')).toBe('status')
      expect(announcer.getAttribute('aria-live')).toBe('polite')
      expect(announcer.getAttribute('aria-atomic')).toBe('true')
      expect(alertSurface()).toBeNull()
      const failure = { id: 'fixture-announcement-a', time: '2026-01-01T12:00:00.000Z', message: 'Private announcement fixture', detail: 'Retained detail' }
      const publish = (id = failure.id) => window.dispatchEvent(new CustomEvent(APP_FAILURE_EVENT, { detail: { ...failure, id } }))
      await act(async () => { publish(); await Promise.resolve() })
      expect(host.querySelector('[data-testid="transient-alert-announcer"]')).toBe(announcer)
      expect(announcer.textContent).toBe(`${failure.message} Saved in Notifications.`)
      expect(announcer.closest('[aria-hidden="true"]')).toBeNull()
      expect(alertSurface()!.hasAttribute('aria-live')).toBe(false)
      expect(alertSurface()!.getAttribute('role')).not.toBe('status')
      expect(alertSurface()!.querySelector('[aria-label="Notification message"]')?.textContent).toBe(failure.message)
      expect(host.querySelectorAll('[data-testid="transient-alert-announcer"]')).toHaveLength(1)
      expect(host.querySelectorAll('[role="status"][aria-live="polite"]')).toHaveLength(1)
      const firstAnnouncement = announcer.firstChild
      const changes: MutationRecord[] = []
      observer = new MutationObserver((records) => changes.push(...records))
      observer.observe(announcer, { childList: true, characterData: true, subtree: true })

      await act(async () => { publish(); useAppStore.setState({ statusLine: 'Unrelated shell rerender' }); await Promise.resolve() })
      expect(announcer.firstChild).toBe(firstAnnouncement)
      expect(changes).toEqual([])
      // Distinct actual notifications with identical words still produce a live-region child update.
      await act(async () => { publish('fixture-announcement-b'); await Promise.resolve() })
      expect(announcer.textContent).toBe(`${failure.message} Saved in Notifications.`)
      expect(announcer.firstChild).not.toBe(firstAnnouncement)
      expect(changes.length).toBeGreaterThan(0)
      changes.length = 0
      const secondAnnouncement = announcer.firstChild
      await act(async () => { alertSurface()!.querySelector<HTMLButtonElement>('[aria-label="Dismiss alert"]')!.click(); await Promise.resolve() })
      settle(200)
      await act(async () => { await Promise.resolve() })
      expect(alertSurface()).toBeNull()
      expect(host.querySelector('[data-testid="transient-alert-announcer"]')).toBe(announcer)
      expect(announcer.firstChild).toBe(secondAnnouncement)
      expect(changes).toEqual([])
    } finally {
      observer?.disconnect()
      cleanup()
      Object.defineProperty(window, 'innerHeight', { configurable: true, value: originalHeight })
      vi.useRealTimers()
    }
  })

  it('uses the same persistent announcer for a no-fit bell description without duplicate resize or panel announcements', async () => {
    vi.useFakeTimers()
    const originalWidth = window.innerWidth
    const originalHeight = window.innerHeight
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: 720 })
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 120 })
    useAppStore.setState({ updateChecksEnabled: false })
    const { host, alertSurface, bell, layoutRects, notifyResize, settle, cleanup } = await mountShell()
    let observer: MutationObserver | undefined
    try {
      const announcer = host.querySelector<HTMLElement>('[data-testid="transient-alert-announcer"]')!
      expect(announcer).toBeTruthy()
      expect(announcer.textContent).toBe('')
      const rail = host.querySelector('.uam-side-rail--right')!
      const header = document.createElement('div'); header.className = 'uam-chat-pane__header'
      host.querySelector('.uam-app')!.append(header)
      layoutRects.set(rail, new DOMRect(676, 44, 44, 76))
      layoutRects.set(bell(), new DOMRect(683, 82, 30, 30))
      layoutRects.set(header, new DOMRect(44, 44, 632, 44))
      await act(async () => { reportAppFailure('No-fit private fixture', 'Retained detail'); await Promise.resolve() })
      expect(alertSurface()!.getAttribute('aria-hidden')).toBe('true')
      expect(document.getElementById(bell().getAttribute('aria-describedby')!)).toBe(announcer)
      expect(announcer.textContent).toBe('No-fit private fixture Saved in Notifications.')
      expect(host.querySelectorAll('[role="status"][aria-live="polite"]')).toHaveLength(1)
      expect(announcer.getAttribute('aria-atomic')).toBe('true')
      expect(announcer.closest('[aria-hidden="true"]')).toBeNull()
      const announcedNode = announcer.firstChild
      const changes: MutationRecord[] = []
      observer = new MutationObserver((records) => changes.push(...records))
      observer.observe(announcer, { childList: true, characterData: true, subtree: true })
      notifyResize()
      await act(async () => { await Promise.resolve() })
      expect(announcer.firstChild).toBe(announcedNode)
      expect(changes).toEqual([])
      // Restoring usable space changes placement, not the already announced notification.
      Object.defineProperty(window, 'innerHeight', { configurable: true, value: 300 })
      layoutRects.set(rail, new DOMRect(676, 44, 44, 256))
      layoutRects.set(bell(), new DOMRect(683, 222, 30, 30))
      notifyResize()
      await act(async () => { await Promise.resolve() })
      expect(alertSurface()!.getAttribute('aria-hidden')).toBeNull()
      expect(bell().hasAttribute('aria-describedby')).toBe(false)
      expect(host.querySelector('[data-testid="transient-alert-announcer"]')).toBe(announcer)
      expect(announcer.firstChild).toBe(announcedNode)
      expect(changes).toEqual([])
      act(() => bell().click())
      settle(200)
      await act(async () => { await Promise.resolve() })
      expect(alertSurface()).toBeNull()
      expect(announcer.firstChild).toBe(announcedNode)
      expect(changes).toEqual([])
    } finally {
      observer?.disconnect()
      cleanup()
      Object.defineProperty(window, 'innerWidth', { configurable: true, value: originalWidth })
      Object.defineProperty(window, 'innerHeight', { configurable: true, value: originalHeight })
      vi.useRealTimers()
    }
  })

  it('anchors one shared alert beside the right rail and Review updates opens the updates panel', async () => {
    vi.useFakeTimers()
    window.localStorage.setItem('uam-update-catalog-v1', JSON.stringify({
      checkedAt: '2026-07-13T20:00:00.000Z',
      uam: { version: 'V4.2.0', url: 'https://example.test/uam' },
      providers: { 'codex-cli': { version: '0.130.0', url: 'https://example.test/codex' } },
    }))
    useAppStore.setState({
      providers: [{ id: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', description: '', color: '#fff' }],
      cliVersionManager: { providers: [{ providerId: 'codex-cli', installedVersion: '0.124.0', selectedVersion: '0.124.0', availableVersions: [{ version: '0.124.0', preferred: true }], preferredVersion: '0.124.0', status: 'verified', message: '', running: false, lastCommand: '', lastOutput: '' }] },
    })
    const { host, alertSurface, bell, settle, cleanup } = await mountShell()
    try {
      expect(host.querySelectorAll('[data-testid="transient-alert"]')).toHaveLength(1)
      const surface = alertSurface()!
      const announcer = host.querySelector('[data-testid="transient-alert-announcer"]')!
      expect(announcer.getAttribute('role')).toBe('status')
      expect(announcer.getAttribute('aria-live')).toBe('polite')
      expect(announcer.getAttribute('aria-atomic')).toBe('true')
      expect(surface.hasAttribute('aria-live')).toBe(false)
      expect(surface.style.right).toBe('60px')
      expect(surface.style.bottom).toBe('16px')
      expect(surface.getBoundingClientRect().bottom).toBe(window.innerHeight - 16)
      expect(surface.style.left).toBe('')
      expect(surface.getBoundingClientRect().right).toBeLessThan(bell().getBoundingClientRect().left)
      expect(surface.getAttribute('aria-hidden')).toBeNull()

      const review = Array.from(surface.querySelectorAll('button')).find((button) => button.textContent === 'Review updates')!
      act(() => review.click())
      settle(200)
      expect(host.querySelector('[data-testid="updates-panel"]')).toBeTruthy()
      expect(alertSurface()).toBeNull()

      // The update notice outlives the transient alert in the notifications panel.
      act(() => bell().click())
      expect(host.querySelector('[data-testid="notifications-panel"]')?.textContent).toContain('2 updates available')
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('holds expiry while hovered or focused and keeps focus on the bell after explicit dismissal', async () => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const { host, alertSurface, bell, settle, cleanup } = await mountShell()
    try {
      act(() => reportAppFailure('Could not save.', 'Disk full'))
      const item = () => alertSurface()!.querySelector('[data-testid="transient-alert-item"]')!
      act(() => { item().dispatchEvent(new MouseEvent('mouseover', { bubbles: true })) })
      settle(20000)
      expect(alertSurface()).toBeTruthy()
      act(() => { item().dispatchEvent(new MouseEvent('mouseout', { bubbles: true })) })
      settle(5000)
      settle(200)
      expect(alertSurface()).toBeNull()

      act(() => reportAppFailure('Could not rename.', 'Name in use'))
      const action = Array.from(alertSurface()!.querySelectorAll('button')).find((button) => button.textContent === 'View in notifications')!
      act(() => action.focus())
      settle(20000)
      expect(alertSurface()).toBeTruthy()
      expect(document.activeElement).toBe(action)

      const dismiss = alertSurface()!.querySelector<HTMLButtonElement>('[aria-label="Dismiss alert"]')!
      act(() => dismiss.focus())
      act(() => dismiss.click())
      settle(200)
      expect(alertSurface()).toBeNull()
      expect(document.activeElement).toBe(bell())

      // Neither the expired nor the dismissed alert is lost from the panel.
      expect(bell().getAttribute('aria-label')).toBe('2 alerts')
      act(() => bell().click())
      const panel = host.querySelector('[data-testid="notifications-panel"]')!
      expect(panel.querySelectorAll('time')).toHaveLength(2)
      expect(panel.textContent).toContain('Disk full')
      expect(panel.textContent).toContain('Name in use')
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('releases a notice held through Copy when the pointer leaves, and resumes with the time left', async () => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const { alertSurface, focusOrigin, settle, cleanup } = await mountShell()
    // Chromium reports a button focused by a mouse click as not :focus-visible.
    focusOrigin.keyboard = false
    try {
      act(() => reportAppFailure('Could not save.', 'Disk full'))
      const item = () => alertSurface()!.querySelector<HTMLElement>('[data-testid="transient-alert-item"]')!
      const fill = () => item().querySelector<HTMLElement>('.uam-transient-alert__countdown')!
      settle(1000)
      act(() => { item().dispatchEvent(new MouseEvent('mouseover', { bubbles: true })) })
      expect(fill().style.animationPlayState).toBe('paused')
      settle(20000)
      const copy = item().querySelector<HTMLButtonElement>('[aria-label="Copy message"]')!
      await act(async () => { copy.focus(); copy.click(); await Promise.resolve() })
      expect(document.activeElement).toBe(copy)
      expect(item().dataset.held).toBe('true')

      act(() => { item().dispatchEvent(new MouseEvent('mouseout', { bubbles: true })) })
      expect(item().dataset.held).toBeUndefined()
      expect(fill().style.animationPlayState).toBe('running')
      settle(3900)
      expect(item().dataset.state).toBe('open')
      settle(200)
      expect(alertSurface()?.querySelector('[data-testid="transient-alert-item"]')?.getAttribute('data-state') ?? 'closed').toBe('closed')
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('holds a mouse-focused notice once a key is pressed inside it', async () => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const { alertSurface, focusOrigin, settle, cleanup } = await mountShell()
    focusOrigin.keyboard = false
    try {
      act(() => reportAppFailure('Could not save.', 'Disk full'))
      const item = () => alertSurface()!.querySelector<HTMLElement>('[data-testid="transient-alert-item"]')!
      const copy = item().querySelector<HTMLButtonElement>('[aria-label="Copy message"]')!
      act(() => copy.focus())
      expect(item().dataset.held).toBeUndefined()
      act(() => { copy.dispatchEvent(new KeyboardEvent('keydown', { key: 'c', metaKey: true, bubbles: true })) })
      expect(item().dataset.held).toBeUndefined()
      act(() => { copy.dispatchEvent(new KeyboardEvent('keydown', { key: 'Shift', bubbles: true })) })
      expect(item().dataset.held).toBe('true')
      settle(20000)
      expect(item().dataset.state).toBe('open')
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('keeps holding a keyboard-focused notice after the pointer leaves until focus moves away', async () => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const { alertSurface, settle, cleanup } = await mountShell()
    try {
      act(() => reportAppFailure('Could not save.', 'Disk full'))
      const item = () => alertSurface()!.querySelector<HTMLElement>('[data-testid="transient-alert-item"]')!
      settle(1000)
      act(() => { item().dispatchEvent(new MouseEvent('mouseover', { bubbles: true })) })
      const copy = item().querySelector<HTMLButtonElement>('[aria-label="Copy message"]')!
      act(() => copy.focus())
      act(() => { item().dispatchEvent(new MouseEvent('mouseout', { bubbles: true })) })
      settle(20000)
      expect(item().dataset.held).toBe('true')
      act(() => copy.blur())
      expect(item().dataset.held).toBeUndefined()
      settle(3900)
      expect(item().dataset.state).toBe('open')
      settle(200)
      expect(alertSurface()?.querySelector('[data-testid="transient-alert-item"]')?.getAttribute('data-state') ?? 'closed').toBe('closed')
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('shows a revealed collapsed notice at the time already used rather than replaying its fill', async () => {
    vi.useFakeTimers()
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 768 })
    useAppStore.setState({ updateChecksEnabled: false })
    const { alertSurface, settle, cleanup } = await mountShell()
    // jsdom has no Web Animations; the first fill is the one that collapses.
    const fills = new Map<Element, { currentTime: number | null }>()
    Object.defineProperty(Element.prototype, 'getAnimations', { configurable: true, value(this: Element) {
      if (!this.classList.contains('uam-transient-alert__countdown')) return []
      if (!fills.has(this)) fills.set(this, { currentTime: 0 })
      return [fills.get(this)]
    } })
    try {
      for (const n of [1, 2, 3, 4, 5]) act(() => reportAppNotice(`Notice ${n}`))
      const oldest = alertSurface()!.querySelector<HTMLElement>('.uam-transient-alert-slot[hidden] .uam-transient-alert__countdown')!
      settle(2000)
      act(() => alertSurface()!.querySelector<HTMLButtonElement>(':scope > button[aria-expanded]')!.click())
      expect(alertSurface()!.querySelector('.uam-transient-alert-slot[hidden]')).toBeNull()
      expect(fills.get(oldest)?.currentTime).toBe(2000)
    } finally {
      delete (Element.prototype as { getAnimations?: unknown }).getAnimations
      cleanup()
      vi.useRealTimers()
    }
  })

  it('pauses only the hovered or focused notice while the others keep counting down', async () => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const { alertSurface, settle, cleanup } = await mountShell()
    const items = () => [...alertSurface()?.querySelectorAll<HTMLElement>('[data-testid="transient-alert-item"]') ?? []]
    const messages = () => items().map((item) => item.querySelector('[aria-label="Notification message"]')?.firstChild?.textContent)
    try {
      act(() => reportAppFailure('First failure.', 'one'))
      act(() => reportAppFailure('Second failure.', 'two'))
      act(() => { items()[0].dispatchEvent(new MouseEvent('mouseover', { bubbles: true })) })
      expect(items()[0].dataset.held).toBe('true')
      expect(items()[1].dataset.held).toBeUndefined()
      expect((items()[1].querySelector('.uam-transient-alert__countdown') as HTMLElement).style.animationPlayState).toBe('running')
      settle(5200)
      expect(messages()).toEqual(['First failure.'])
      act(() => { items()[0].dispatchEvent(new MouseEvent('mouseout', { bubbles: true })) })

      act(() => reportAppFailure('Third failure.', 'three'))
      const focusTarget = items()[1].querySelector<HTMLElement>('[aria-label="Notification message"]')!
      act(() => focusTarget.focus())
      settle(5200)
      expect(messages()).toEqual(['Third failure.'])
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('keeps a hovered notice held when an identical repeat remounts it', async () => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const { alertSurface, settle, cleanup } = await mountShell()
    const item = () => alertSurface()!.querySelector<HTMLElement>('[data-testid="transient-alert-item"]')!
    try {
      act(() => reportAppFailure('Repeated failure.', 'one'))
      act(() => { item().dispatchEvent(new MouseEvent('mouseover', { bubbles: true })) })
      act(() => reportAppFailure('Repeated failure.', 'two'))
      expect(alertSurface()!.querySelector('[data-testid="transient-alert-count"]')?.textContent).toBe('×2')
      expect(item().dataset.held).toBe('true')
      settle(20000)
      expect(alertSurface()).toBeTruthy()
      act(() => { item().dispatchEvent(new MouseEvent('mouseout', { bubbles: true })) })
      settle(5200)
      expect(alertSurface()).toBeNull()
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('never holds a collapsed notice, even while it keeps focus', async () => {
    vi.useFakeTimers()
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 768 })
    useAppStore.setState({ updateChecksEnabled: false })
    const { alertSurface, settle, cleanup } = await mountShell()
    const messages = () => [...alertSurface()?.querySelectorAll('.uam-transient-alert-slot:not([hidden]) [aria-label="Notification message"]') ?? []].map((node) => node.firstChild?.textContent)
    try {
      act(() => reportAppFailure('Focused failure.', 'one'))
      act(() => alertSurface()!.querySelector<HTMLElement>('[aria-label="Notification message"]')!.focus())
      settle(1000)
      for (const n of [1, 2, 3, 4]) act(() => reportAppNotice(`Notice ${n}`))
      // 30% of 768px holds 4 rows; the focused oldest notice collapses and its countdown resumes.
      expect(messages()).toEqual(['Notice 1', 'Notice 2', 'Notice 3', 'Notice 4'])
      // Focus leaves the now-hidden notice for the toggle that reveals it.
      expect(document.activeElement?.textContent).toBe('Show 1 more')
      expect(alertSurface()!.querySelector<HTMLElement>('.uam-transient-alert-slot[hidden] [data-testid="transient-alert-item"]')!.dataset.held).toBeUndefined()
      // Focus paused it with its full 5 seconds left; once collapsed it counts down again and expires on its own.
      settle(4800)
      expect(alertSurface()!.querySelector('.uam-transient-alert-slot[hidden]')).not.toBeNull()
      settle(400); settle(200)
      expect([...alertSurface()?.querySelectorAll('[aria-label="Notification message"]') ?? []].map((node) => node.firstChild?.textContent)).not.toContain('Focused failure.')
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it('counts a multi-line notice at its content height, even while its slot is still sliding in, when deciding how many fit', async () => {
    vi.useFakeTimers()
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 768 })
    useAppStore.setState({ updateChecksEnabled: false })
    // The slot stays 0 tall, as during its 0fr slide-in; only the notice's content height is known.
    const offsetHeight = vi.spyOn(HTMLElement.prototype, 'offsetHeight', 'get').mockReturnValue(0)
    const scrollHeight = vi.spyOn(HTMLElement.prototype, 'scrollHeight', 'get').mockImplementation(function (this: HTMLElement) {
      return this.dataset.testid === 'transient-alert-item' ? (this.textContent?.includes('Tall') ? 118 : 30) : 0
    })
    const { alertSurface, cleanup } = await mountShell()
    const toggle = () => [...alertSurface()!.querySelectorAll('button')].find((button) => /^Show/.test(button.textContent ?? ''))
    try {
      act(() => reportAppNotice('Tall notice\nsecond line\nthird line'))
      for (const n of [1, 2, 3]) act(() => reportAppNotice(`Notice ${n}`))
      // Four single-line rows would fit; the tall one takes the room of three, so it collapses behind the toggle.
      expect(toggle()?.textContent).toBe('Show 1 more')
    } finally {
      cleanup()
      offsetHeight.mockRestore()
      scrollHeight.mockRestore()
      vi.useRealTimers()
    }
  })

  it('copies the full notice text from the toast and the bell panel', async () => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const writeText = vi.fn().mockResolvedValue(undefined)
    Object.defineProperty(navigator, 'clipboard', { configurable: true, value: { writeText } })
    const { host, alertSurface, bell, cleanup } = await mountShell()
    try {
      act(() => reportAppNotice('Saved.', 'success'))
      expect(alertSurface()!.querySelector('[aria-label="Copy message"]')).toBeNull()
      act(() => reportAppFailure('Chat history did not load.', 'Disk read failed'))
      const copy = alertSurface()!.querySelectorAll<HTMLButtonElement>('[aria-label="Copy message"]')
      expect(copy).toHaveLength(1)
      await act(async () => copy[0].click())
      expect(writeText).toHaveBeenLastCalledWith('Chat history did not load.\nDisk read failed')

      act(() => bell().click())
      const panelCopy = host.querySelector('[data-testid="notifications-panel"]')!.querySelectorAll<HTMLButtonElement>('[aria-label="Copy message"]')
      expect(panelCopy).toHaveLength(1)
      await act(async () => panelCopy[0].click())
      expect(writeText).toHaveBeenLastCalledWith('Chat history did not load.\nDisk read failed')
    } finally {
      cleanup()
      Reflect.deleteProperty(navigator, 'clipboard')
      vi.useRealTimers()
    }
  })

  it('writes update notice copy for one update and lists several', () => {
    const update = (name: string, latestVersion: string) => ({ id: name, name, currentVersion: '1', latestVersion, url: '', installable: true })
    expect(updateNoticeText([update('Codex', '0.130.0')])).toBe('Update available: Codex 0.130.0')
    expect(updateNoticeText([update('Gaming AI Desktop SSH helper', '5.0.0 · helper protocol 3'), update('Homelab Main PC SSH helper', '5.0.0 · helper protocol 3')]))
      .toBe('2 updates available\nGaming AI Desktop SSH helper 5.0.0\nHomelab Main PC SSH helper 5.0.0')
    expect(updateNoticeText(['A', 'B', 'C', 'D', 'E'].map((name) => update(name, '2.0.0'))))
      .toBe('5 updates available\nA 2.0.0\nB 2.0.0\nC 2.0.0\nand 2 more')
     expect(updateNoticeText([{ ...update('Homelab SSH helper', '5.0.0 · helper protocol 3'), latestDisplay: '5.0.0-alpha-13 · helper protocol 3' }]))
      .toBe('Update available: Homelab SSH helper 5.0.0-alpha-13')
  })

  // The bottom right corner is the preferred place, on top of the message box: see docs/ui/notifications.md.
  it('stays at the GUI bottom edge as composers grow and permits covering Send while keeping the rail alignment', async () => {
    vi.useFakeTimers()
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: 1280 })
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 800 })
    useAppStore.setState({ updateChecksEnabled: false })
    const fixture = await mountShell()
    const { host, alertSurface, layoutRects, notifyResize, cleanup } = fixture
    const dock = document.createElement('div'); dock.className = 'uam-composer-dock'
    const other = document.createElement('div'); other.className = 'uam-composer-dock'
    const left = document.createElement('div'); left.className = 'uam-composer-dock'
    host.querySelector('.uam-app')!.append(dock, other, left)
    layoutRects.set(dock, new DOMRect(44, 612.85, 1192, 187.15))
    layoutRects.set(other, new DOMRect(900, 500, 336, 300))
    layoutRects.set(left, new DOMRect(44, 100, 400, 700))
    try {
      act(() => reportAppFailure('A private layout failure', 'Retained detail'))
      const surface = alertSurface()!
      const send = new DOMRect(1068, 750, 32, 32)
      const rect = surface.getBoundingClientRect()
      expect(surface.getAttribute('aria-hidden')).toBeNull()
      expect(surface.style.bottom).toBe('16px')
      expect(rect.bottom).toBe(784)
      expect(rect.right).toBe(1220)
      expect(rect.width).toBe(360)
      // The model picker and other menus open over a notice, never under it.
      expect(Number(surface.style.zIndex)).toBeLessThan(VIEWPORT_MENU_Z_INDEX)
      expect(Math.min(rect.right, send.right) - Math.max(rect.left, send.left)).toBeGreaterThan(0)
      expect(Math.min(rect.bottom, send.bottom) - Math.max(rect.top, send.top)).toBeGreaterThan(0)
      expect(fixture.observed.has(dock)).toBe(false)
      layoutRects.set(other, new DOMRect(900, 350, 336, 450))
      layoutRects.set(dock, new DOMRect(44, 492.85, 1192, 307.15))
      notifyResize()
      expect(surface.getBoundingClientRect()).toEqual(rect)
      // Horizontal placement still follows the real rail at a narrower viewport.
      Object.defineProperty(window, 'innerWidth', { configurable: true, value: 480 })
      notifyResize()
      expect(surface.getBoundingClientRect().right).toBe(420)
      expect(surface.getBoundingClientRect().width).toBe(360)
      expect(surface.getBoundingClientRect().bottom).toBe(784)
    } finally {
      cleanup()
      expect(fixture.activeObserverCount()).toBe(0)
      vi.useRealTimers()
    }
  })

  it('keeps bottom and horizontal position fixed throughout first-send form FLIP transitions', async () => {
    vi.useFakeTimers()
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: 1280 })
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 800 })
    useAppStore.setState({ updateChecksEnabled: false })
    const { host, alertSurface, layoutRects, notifyResize, cleanup } = await mountShell()
    const dock = document.createElement('div'); dock.className = 'uam-composer-dock'
    const form = document.createElement('form'); dock.append(form)
    host.querySelector('.uam-app')!.append(dock)
    layoutRects.set(dock, new DOMRect(44, 612.85, 1192, 187.15))
    layoutRects.set(form, new DOMRect(172, 703, 936, 85))
    const transition = (type: string) => {
      const event = new Event(type, { bubbles: true })
      Object.defineProperty(event, 'propertyName', { value: 'transform' })
      act(() => form.dispatchEvent(event))
    }
    try {
      act(() => reportAppFailure('Notice during the first turn', 'Retained detail'))
      const surface = alertSurface()!
      const initial = surface.getBoundingClientRect()
      expect(initial.bottom).toBe(784)
      expect(initial.right).toBe(1220)
      for (const top of [250, 500, 703]) {
        layoutRects.set(form, new DOMRect(172, top, 936, 85))
        transition(top === 250 ? 'transitionrun' : top === 703 ? 'transitionend' : 'transitioncancel')
        notifyResize()
        expect(surface.style.bottom).toBe('16px')
        expect(surface.getBoundingClientRect()).toEqual(initial)
      }
    } finally { cleanup(); vi.useRealTimers() }
  })

  it('bounds bottom-edge long messages and uses the retained bell when the viewport cannot fit accessible actions', async () => {
    vi.useFakeTimers()
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: 720 })
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 300 })
    useAppStore.setState({ updateChecksEnabled: false })
    const { host, alertSurface, bell, layoutRects, notifyResize, settle, cleanup } = await mountShell()
    const rail = host.querySelector('.uam-side-rail--right')!
    const dock = document.createElement('div'); dock.className = 'uam-composer-dock'
    const header = document.createElement('div'); header.className = 'uam-chat-pane__header'
    host.querySelector('.uam-app')!.append(dock, header)
    layoutRects.set(rail, new DOMRect(676, 44, 44, 256))
    layoutRects.set(bell(), new DOMRect(683, 222, 30, 30))
    layoutRects.set(dock, new DOMRect(44, 180, 632, 120))
    layoutRects.set(header, new DOMRect(44, 44, 632, 44))
    try {
      const message = 'Long notification '.repeat(100)
      act(() => reportAppFailure(message, 'Long notification detail retained'))
      const surface = alertSurface()!
      const text = surface.querySelector<HTMLElement>('[aria-label="Notification message"]')!
      expect(surface.getAttribute('aria-hidden')).toBeNull()
      expect(surface.style.bottom).toBe('16px')
      expect(surface.getBoundingClientRect().bottom).toBe(284)
      expect(surface.getBoundingClientRect().top).toBeGreaterThanOrEqual(96)
      // The stack (and so one long notice) is capped at 30% of the 300px window, less padding.
      expect(Number.parseFloat(text.style.maxHeight)).toBe(54)
      expect(text.style.overflowY).toBe('auto')
      expect(text.tabIndex).toBe(0)
      expect(text.textContent).toBe(message.trim())
      expect([...surface.querySelectorAll('button')].every(button => !button.disabled)).toBe(true)
      act(() => text.focus())
      settle(9000)
      expect(document.activeElement).toBe(text)
      expect(alertSurface()).toBe(surface)
      // Composer growth cannot hide or lift a bottom-edge notification.
      layoutRects.set(dock, new DOMRect(44, 110, 632, 190))
      notifyResize()
      expect(surface.getAttribute('aria-hidden')).toBeNull()
      expect(surface.getBoundingClientRect().bottom).toBe(284)
      expect(document.activeElement).toBe(text)
      // An actually short viewport leaves insufficient room below the header for accessible actions.
      Object.defineProperty(window, 'innerHeight', { configurable: true, value: 120 })
      layoutRects.set(rail, new DOMRect(676, 44, 44, 76))
      layoutRects.set(bell(), new DOMRect(683, 82, 30, 30))
      notifyResize()
      expect(surface.getAttribute('aria-hidden')).toBe('true')
      expect(surface.style.visibility).toBe('hidden')
      expect(document.activeElement).toBe(bell())
      const description = document.getElementById(bell().getAttribute('aria-describedby')!)!
      expect(description.getAttribute('aria-live')).toBe('polite')
      expect(description.textContent).toContain('Saved in Notifications')
      expect(description.textContent).toContain(message)
      expect(bell().getAttribute('aria-label')).toBe('1 alert')
      // A narrow viewport cannot squeeze both actions and a readable message into the available width.
      Object.defineProperty(window, 'innerHeight', { configurable: true, value: 300 })
      for (const width of [320, 240]) {
        Object.defineProperty(window, 'innerWidth', { configurable: true, value: width })
        layoutRects.set(rail, new DOMRect(width - 44, 44, 44, 256))
        layoutRects.set(bell(), new DOMRect(width - 37, 222, 30, 30))
        notifyResize()
        expect(surface.getAttribute('aria-hidden')).toBe('true')
        expect(surface.style.bottom).toBe('16px')
        expect(bell().getAttribute('aria-label')).toBe('1 alert')
      }
      Object.defineProperty(window, 'innerWidth', { configurable: true, value: 720 })
      layoutRects.set(rail, new DOMRect(676, 44, 44, 256))
      layoutRects.set(bell(), new DOMRect(683, 222, 30, 30))
      notifyResize()
      expect(surface.getAttribute('aria-hidden')).toBeNull()
      expect(surface.getBoundingClientRect().bottom).toBe(284)
      expect(bell().hasAttribute('aria-describedby')).toBe(false)
      act(() => bell().click()); settle(200)
      expect(alertSurface()).toBeNull()
      expect(host.querySelector('[data-testid="notifications-panel"]')?.textContent).toContain('Long notification detail retained')
    } finally { cleanup(); vi.useRealTimers() }
  })

  it('never shows the transient alert over an open right-side panel and keeps the message in the bell', async () => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const { host, alertSurface, bell, settle, cleanup } = await mountShell()
    try {
      act(() => reportAppFailure('Could not save.', 'Disk full'))
      expect(alertSurface()).toBeTruthy()
      act(() => bell().click())
      settle(200)
      expect(alertSurface()).toBeNull()

      act(() => reportAppFailure('Could not rename.', 'Name in use'))
      settle(200)
      expect(alertSurface()).toBeNull()
      const panel = host.querySelector('[data-testid="notifications-panel"]')!
      expect(panel.querySelectorAll('time')).toHaveLength(2)
      expect(panel.textContent).toContain('Name in use')

      act(() => (host.querySelector('button[aria-label="Check for updates"]') as HTMLButtonElement).click())
      act(() => reportAppFailure('Could not move.', 'Transport closed'))
      settle(200)
      expect(host.querySelector('[data-testid="updates-panel"]')).toBeTruthy()
      expect(alertSurface()).toBeNull()

      // The suppressed failure is not erased: it is an unread bell entry and appears in the panel.
      expect(bell().getAttribute('aria-label')).toBe('3 alerts')
      act(() => bell().click())
      expect(host.querySelector('[data-testid="notifications-panel"]')?.textContent).toContain('Transport closed')
      act(() => bell().click())
      settle(200)

      // The commit panel is also a right-side panel the alert must not cover.
      act(() => useAppStore.setState({ commitPanelOpen: true }))
      act(() => reportAppFailure('Could not copy.', 'Clipboard denied'))
      settle(200)
      expect(alertSurface()).toBeNull()
      expect(bell().getAttribute('aria-label')).toBe('4 alerts')
      act(() => useAppStore.setState({ commitPanelOpen: false }))
      settle(200)
      expect(alertSurface()).toBeNull()
    } finally {
      cleanup()
      vi.useRealTimers()
    }
  })

  it.each(['notifications', 'updates', 'commit'] as const)('announces each retained failure once while the %s panel suppresses the popup', async (panelKind) => {
    vi.useFakeTimers()
    useAppStore.setState({ updateChecksEnabled: false })
    const { host, alertSurface, bell, settle, cleanup } = await mountShell()
    let observer: MutationObserver | undefined
    try {
      const announcer = host.querySelector<HTMLElement>('[data-testid="transient-alert-announcer"]')!
      expect(announcer).toBeTruthy()
      expect(announcer.textContent).toBe('')
      expect(announcer.getAttribute('role')).toBe('status')
      expect(announcer.getAttribute('aria-live')).toBe('polite')
      expect(announcer.getAttribute('aria-atomic')).toBe('true')
      const announcementUpdates: string[] = []
      observer = new MutationObserver(() => announcementUpdates.push(announcer.textContent ?? ''))
      observer.observe(announcer, { childList: true, characterData: true, subtree: true })
      const panelToggle = panelKind === 'notifications' ? bell() : host.querySelector<HTMLButtonElement>(
        panelKind === 'updates' ? '[aria-label="Check for updates"]' : '[aria-label="Open Git/SVN commit panel"]',
      )!
      expect(panelToggle).toBeTruthy()
      await act(async () => { panelToggle.click(); await Promise.resolve() })
      settle(200)
      await act(async () => { await Promise.resolve() })
      expect(host.querySelector(`[data-testid="${panelKind}-panel"]`)?.getAttribute('data-state')).toBe('open')
      expect(announcementUpdates).toEqual([])
      const failures = [1, 2].map(index => ({ message: `${panelKind} panel failure ${index}.`, detail: `Retained ${panelKind} detail ${index}.` }))
      const expectedAnnouncements: string[] = []
      for (const [index, failure] of failures.entries()) {
        await act(async () => { reportAppFailure(failure.message, failure.detail); await Promise.resolve() })
        settle(200)
        await act(async () => { await Promise.resolve() })
        expect(alertSurface()).toBeNull()
        expect(host.querySelector(`[data-testid="${panelKind}-panel"]`)?.getAttribute('data-state')).toBe('open')
        expect(bell().getAttribute('aria-label')).toBe(`${index + 1} alert${index === 0 ? '' : 's'}`)
        if (panelKind === 'notifications') {
          const panel = host.querySelector('[data-testid="notifications-panel"]')!
          expect(panel.querySelectorAll('time')).toHaveLength(index + 1)
          expect(panel.textContent).toContain(failure.message)
          expect(panel.textContent).toContain(failure.detail)
        }
        expect(host.querySelector('[data-testid="transient-alert-announcer"]')).toBe(announcer)
        expect(host.querySelectorAll('[data-testid="transient-alert-announcer"]')).toHaveLength(1)
        expect(announcer.closest('[aria-hidden="true"]')).toBeNull()
        const expectedAnnouncement = `${failure.message} Saved in Notifications.`
        expectedAnnouncements.push(expectedAnnouncement)
        expect(announcer.textContent).toBe(expectedAnnouncement)
        expect(announcementUpdates).toEqual(expectedAnnouncements)
      }
      const lastAnnouncement = announcer.firstChild
      await act(async () => { panelToggle.click(); await Promise.resolve() })
      settle(200)
      await act(async () => { await Promise.resolve() })
      expect(host.querySelector('.uam-app')?.getAttribute('data-right-panel-open')).toBe('false')
      expect(alertSurface()).toBeNull()
      expect(host.querySelector('[data-testid="transient-alert-announcer"]')).toBe(announcer)
      expect(announcer.firstChild).toBe(lastAnnouncement)
      expect(announcementUpdates).toEqual(expectedAnnouncements)
      expect(bell().getAttribute('aria-label')).toBe('2 alerts')
      await act(async () => { bell().click(); await Promise.resolve() })
      settle(200)
      await act(async () => { await Promise.resolve() })
      const retainedPanel = host.querySelector('[data-testid="notifications-panel"]')!
      expect(retainedPanel.querySelectorAll('time')).toHaveLength(2)
      for (const failure of failures) {
        expect(retainedPanel.textContent).toContain(failure.message)
        expect(retainedPanel.textContent).toContain(failure.detail)
      }
      expect(alertSurface()).toBeNull()
      expect(announcer.firstChild).toBe(lastAnnouncement)
      expect(announcementUpdates).toEqual(expectedAnnouncements)
    } finally {
      observer?.disconnect()
      cleanup()
      vi.useRealTimers()
    }
  })

  it('navigates to attention chats while leaving modal and consumed key events owned', async () => {
    const select = vi.fn()
    const previousSelect = useAppStore.getState().setActiveSession
    useAppStore.setState({
      sessions: ['busy', 'attention'].map((id) => ({ id, name: id, folderId: null, viewMode: 'chat' as const, createdAt: new Date(), updatedAt: new Date() })),
      activeSessionId: 'busy',
      acpBindingBySessionId: { busy: { processing: true }, attention: { attentionKind: 'permission' } },
      setActiveSession: select,
    })
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<AppShell />))
      const dispatch = () => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'J', ctrlKey: true, shiftKey: true, bubbles: true, cancelable: true }))
      act(dispatch)
      expect(select).toHaveBeenCalledExactlyOnceWith('attention')
      select.mockClear()
      const modal = document.createElement('div')
      modal.setAttribute('aria-modal', 'true')
      document.body.appendChild(modal)
      act(dispatch)
      expect(select).not.toHaveBeenCalled()
      modal.remove()
      const consumed = new KeyboardEvent('keydown', { key: 'J', ctrlKey: true, shiftKey: true, cancelable: true })
      consumed.preventDefault()
      act(() => window.dispatchEvent(consumed))
      expect(select).not.toHaveBeenCalled()
    } finally {
      act(() => root.unmount())
      host.remove()
      useAppStore.setState({ setActiveSession: previousSelect })
    }
  })

  it('focuses the active pane input only for its exact shortcut and respects modal ownership', async () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      await act(async () => root.render(<AppShell />))
      const panes = document.createElement('div')
      panes.innerHTML = '<div class="uam-chat-pane" data-focused="false"><div class="uam-composer-input" contenteditable="true" tabindex="0">Other</div></div><div class="uam-chat-pane" data-focused="true"><div class="uam-composer-input" contenteditable="true" tabindex="0">Draft</div></div>'
      host.appendChild(panes)
      const input = panes.querySelectorAll('.uam-composer-input')[1]
      const key = () => new KeyboardEvent('keydown', { key: 'L', ctrlKey: true, shiftKey: true, bubbles: true, cancelable: true })
      const event = key()
      act(() => host.dispatchEvent(event))
      expect(document.activeElement).toBe(input)
      expect(event.defaultPrevented).toBe(true)
      const modal = document.createElement('input')
      modal.setAttribute('aria-modal', 'true'); host.appendChild(modal); modal.focus()
      const blocked = key()
      act(() => modal.dispatchEvent(blocked))
      expect(document.activeElement).toBe(modal)
      expect(blocked.defaultPrevented).toBe(false)
      expect(input.textContent).toBe('Draft')
    } finally { act(() => root.unmount()); host.remove() }
  })

})
