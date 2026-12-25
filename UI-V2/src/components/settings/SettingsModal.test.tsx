import { readFileSync } from 'node:fs'
import { act, createRef } from 'react'
import { createRoot } from 'react-dom/client'
import { beforeEach, describe, expect, it, vi } from 'vitest'
import { SettingsModal, type SettingsHandle } from './SettingsModal'
import * as cefBridge from '../../ipc/cefBridge'
import * as copySelection from '../../utils/copySelection'
import { useAppStore } from '../../store/useAppStore'
import { fallbackProviderForId } from '../../utils/providerMetadata'
import { version as packageVersion } from '../../../package.json'
import { BUILT_IN_THEME_COLORS } from '../../utils/themeStorage'
import { APP_FAILURE_EVENT, type AppFailure } from '../../utils/appFailure'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
const failures: AppFailure[] = []
window.addEventListener(APP_FAILURE_EVENT, (event) => { failures.push((event as CustomEvent<AppFailure>).detail) })
beforeEach(() => { failures.length = 0 })

describe('SettingsModal memory settings', () => {
  const originalSaveActions = { setVoiceInputSettings: useAppStore.getState().setVoiceInputSettings, setProviderAvailability: useAppStore.getState().setProviderAvailability }
  beforeEach(() => {
    vi.restoreAllMocks()
    window.cefQuery = undefined
    useAppStore.setState({
      settingsScopeHostId: '*',
      memorySettingsUnconfirmedFields: [],
	  folders: [{ id: 'project', name: 'Project', parentId: null, directory: '/tmp/project', isExpanded: true, createdAt: new Date() }],
	  providerModelCatalogs: [],
      providers: [
        {
          id: 'gemini-cli',
          name: 'Gemini CLI',
          shortName: 'Gemini',
          color: '#8ab4ff',
          description: '',
          outputMode: 'cli',
          supportsCli: true,
          supportsStructured: true,
          structuredProtocol: 'gemini-acp',
        },
        {
          id: 'codex-cli',
          name: 'Codex CLI',
          shortName: 'Codex',
          color: '#22c55e',
          description: '',
          outputMode: 'cli',
          supportsCli: true,
          supportsStructured: true,
          structuredProtocol: 'codex-app-server',
        },
      ],
      sessions: [{ id: 'chat-1', name: 'Chat', viewMode: 'chat', folderId: 'project', workspaceDirectory: '/tmp/project', createdAt: new Date(), updatedAt: new Date() }],
      activeSessionId: 'chat-1',
      favoriteUamAgentIds: ['writer', 'reviewer'],
      uamAgentCycleShortcut: 'shift+tab',
      computerUseAllowlistEnabled: false,
      computerUseEnabled: undefined,
      computerUseRevocationPending: undefined,
      computerUseSettingsError: '',
      computerUseAllowedApplications: [],
      uamAgentsBySessionId: {
        'chat-1': [
          { id: 'build', description: 'Build', builtIn: true },
          { id: 'plan', description: 'Plan', builtIn: true },
          { id: 'reviewer', description: 'Review', builtIn: false },
          { id: 'writer', description: 'Write', builtIn: false },
        ],
      },
      ...originalSaveActions,
      providerAvailability: [],
      voiceInputMode: 'system', voiceInputServerBaseUrl: 'https://api.openai.com', voiceInputServerEndpoint: '/v1/audio/transcriptions', voiceInputServerModel: 'whisper-1', voiceInputApiKeyEnv: 'OPENAI_API_KEY',
      voiceInputCapabilities: { system: { supported: true, reason: '' }, server: { supported: false, reason: 'Server capture is unavailable on this platform.' }, local: { supported: false, reason: 'Local AI is not supported.' } },
      memoryEnabledDefault: true,
      memoryLevelDefault: 'strict',
      memoryIdleDelaySeconds: 120,
      memoryRecallBudgetBytes: 4096,
      goalMaxLoopIterations: 200,
      defaultNewChatProviderId: 'codex-cli',
      providerChatDefaults: {},
      theme: 'dark',
      customThemes: [],
      workingDisplayMode: 'verbose',
      expandWorkTraces: true,
      collapsibleWorkSections: true,
      showProviderIconsInSidebar: true,
      showWorktreePathInSidebar: true,
      memoryWorkerBindings: {
        'gemini-cli': { workerProviderId: 'gemini-cli', workerModelId: '' },
      },
      cliVersionManager: {
        providers: [
          {
            providerId: 'gemini-cli',
            installedVersion: '0.38.1',
            selectedVersion: '0.38.1',
            availableVersions: [
              { version: '0.38.1', preferred: true },
              { version: '0.36.0', preferred: false },
            ],
            preferredVersion: '0.38.1',
            status: 'verified',
            message: 'Gemini CLI version is supported.',
            running: false,
            lastCommand: '',
            lastOutput: '',
          },
          {
            providerId: 'codex-cli',
            installedVersion: '0.123.0',
            selectedVersion: '0.123.0',
            availableVersions: [
              { version: '0.124.0', preferred: true },
              { version: '0.123.0', preferred: false },
            ],
            preferredVersion: '0.124.0',
            status: 'verified',
            message: 'Codex CLI version is supported.',
            running: false,
            lastCommand: '',
            lastOutput: '',
          },
        ],
      },
      memoryLastStatus: '',
      defaultEditorPresetId: 'vscode',
      editorFileAssociations: [
        {
          id: 'cpp',
          name: 'C++',
          extensions: ['.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx'],
          editorPresetId: 'vscode',
        },
      ],
      mcpServers: [],
      executionHosts: [{ id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' }],
      markdownStoreDirectory: '/tmp/markdown-store',
      markdownStoreError: '',
      isMarkdownStoreOpen: false,
      setSettingsOpen: vi.fn(),
      setMemorySettings: vi.fn(() => Promise.resolve(true)),
      setProviderChatDefaults: vi.fn(() => Promise.resolve(true)),
      setEditorSettings: vi.fn(() => Promise.resolve(true)),
      setMcpServers: vi.fn(() => Promise.resolve({ ok: true })),
      setUamAgentPreferences: vi.fn(() => Promise.resolve(true)),
      refreshUamAgents: vi.fn(() => Promise.resolve(true)),
      browseProviderAgentImport: vi.fn(() => Promise.resolve(null)),
      discoverProviderAgents: vi.fn(() => Promise.resolve(null)),
      previewProviderAgentImport: vi.fn(() => Promise.resolve(null)),
      importProviderAgent: vi.fn(() => Promise.resolve({ ok: true as const, id: 'agent', mode: 'primary', scope: 'global' as const })),
      setTheme: vi.fn(),
      refreshCustomThemes: vi.fn(() => Promise.resolve(true)),
      saveCustomTheme: vi.fn((theme) => Promise.resolve(theme)),
      deleteCustomTheme: vi.fn(() => Promise.resolve(true)),
      setWorkingDisplayMode: vi.fn(),
      setExpandWorkTraces: vi.fn(),
      setCollapsibleWorkSections: vi.fn(),
      setSidebarSettings: vi.fn(() => Promise.resolve(true)),
      refreshCliProviderVersion: vi.fn(() => Promise.resolve(true)),
      applyCliProviderVersion: vi.fn(() => Promise.resolve(true)),
      openAllMemoryLibrary: vi.fn(async () => { useAppStore.setState({memoryLibraryScope:{scopeType:'all',folderId:'',label:'All Memory',rootPath:'',rootCount:1},memoryLibraryEntries:[],memoryLibraryLoading:false,memoryLibraryError:''}); return true }),
      closeMemoryLibrary: vi.fn(() => useAppStore.setState({memoryLibraryScope:null})),
      discoverProviderModels: vi.fn(async () => true),
      refreshMarkdownStore: vi.fn(async () => true),
      memoryLibraryScope: null,
      openGlobalMemoryLibrary: vi.fn(() => Promise.resolve(true)),
      openMemoryScanModal: vi.fn(() => Promise.resolve(true)),
    })
  })

  function renderModal() {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => {
      root.render(<SettingsModal />)
    })
    return { host, root }
  }

  function openEditorsSection(host: HTMLElement) {
    const editorsSectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Editors')
    )
    expect(editorsSectionButton).toBeTruthy()

    act(() => {
      editorsSectionButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })
  }

  function openDefaultsSection(host: HTMLElement) {
    const defaultsSectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Defaults')
    )
    expect(defaultsSectionButton).toBeTruthy()
    act(() => defaultsSectionButton?.click())
  }

  it('shows exact unconfirmed settings fields as persistent warning drafts without a save or dismiss action', () => {
    useAppStore.setState({ memorySettingsUnconfirmedFields: [
      'memoryEnabledDefault', 'memoryLevelDefault', 'memoryIdleDelaySeconds', 'memoryRecallBudgetBytes',
      'goalMaxLoopIterations', 'acpSetupInactivityTimeoutSeconds', 'acpTurnOutputLimitMiB', 'activeTurnInactivityTimeoutSeconds', 'toolCallTimeoutSeconds', 'streamLoopRepeatLimit',
      'memoryWorkerBindings', 'permissionReviewerProviderId', 'permissionReviewerModelId',
    ] })
    const { host, root } = renderModal()
    try {
      const notice = host.querySelector<HTMLElement>('[data-memory-settings-unconfirmed]')!
      expect(notice.querySelector('[role="status"].uam-notice')).toBeTruthy()
      expect(notice.textContent).toContain('Unconfirmed settings changes')
      expect(notice.textContent).toContain('Displayed choices are unconfirmed drafts and may differ from the running app.')
      const fields = notice.querySelector<HTMLUListElement>('ul[aria-label="Unconfirmed settings fields"]')!
      expect(Array.from(fields.querySelectorAll('li'), (item) => item.textContent)).toEqual([
        'Default memory enabled', 'Default memory policy', 'Memory idle delay', 'Memory recall budget',
        'Goal loop limit', 'Provider setup timeout', 'Provider output limit', 'Provider turn timeout', 'Tool call limit', 'Repeated output limit', 'Memory worker selections',
        'Permission reviewer provider', 'Permission reviewer model',
      ])
      // Notice is a single bar now: the title is text, not a collapse header, so no buttons remain.
      expect(Array.from(notice.querySelectorAll('button'), (button) => button.textContent)).toEqual([])
      expect(notice.querySelector('[aria-label="Unconfirmed settings changes cannot be dismissed"]')).toBeNull()
      expect(useAppStore.getState().setMemorySettings).not.toHaveBeenCalled()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('retains the unconfirmed notice through section navigation and a normal settings reopen', () => {
    useAppStore.setState({ memorySettingsUnconfirmedFields: ['memoryIdleDelaySeconds'] })
    const first = renderModal()
    try {
      const notice = first.host.querySelector('[data-memory-settings-unconfirmed]')
      expect(notice).toBeTruthy()
      for (const section of ['Editors', 'About', 'Appearance']) {
        const button = first.host.querySelector<HTMLButtonElement>(`nav button[aria-label="${section}"]`)!
        expect(button).toBeTruthy()
        act(() => button.click())
        expect(first.host.querySelector('[data-memory-settings-unconfirmed]')).toBe(notice)
        expect(notice?.textContent).toContain('Memory idle delay')
      }
      expect(useAppStore.getState().setMemorySettings).not.toHaveBeenCalled()
    } finally { act(() => first.root.unmount()); first.host.remove() }
    const reopened = renderModal()
    try {
      expect(reopened.host.querySelector('[data-memory-settings-unconfirmed]')?.textContent).toContain('Memory idle delay')
      expect(useAppStore.getState().memorySettingsUnconfirmedFields).toEqual(['memoryIdleDelaySeconds'])
      expect(useAppStore.getState().setMemorySettings).not.toHaveBeenCalled()
    } finally { act(() => reopened.root.unmount()); reopened.host.remove() }
  })

  it('gives no settings page a column that can grow wider than the window', () => {
    const style = document.createElement('style')
    // Only the column rules: matching the whole sheet on every page is slow in jsdom.
    style.textContent = readFileSync('src/components/settings/settings-shell.css', 'utf8').split('\n').filter((line) => line.includes('grid-template-columns')).join('\n')
    document.head.appendChild(style)
    const { host, root } = renderModal()
    try {
      const pages = Array.from(host.querySelectorAll<HTMLButtonElement>('nav[aria-label="Settings pages"] button'), (button) => button.getAttribute('aria-label')!)
      expect(pages).toEqual(expect.arrayContaining(['Version control', 'Central setup', 'Agents', 'Voice input', 'Memory store']))
      // jsdom has no layout. A grid column without minmax(0, …) takes the width of its longest line.
      const growing: string[] = []
      let checked = 0
      for (const page of pages) {
        act(() => host.querySelector<HTMLButtonElement>(`nav button[aria-label="${page}"]`)!.click())
        for (const item of host.querySelectorAll<HTMLElement>('.uam-settings-page:not(.uam-settings-page--leaving) :is(.grid, .uam-set-section, .uam-set-field)')) {
          if (item.className.includes('grid-cols-')) continue
          checked += 1
          const { gridTemplateColumns } = getComputedStyle(item)
          if (gridTemplateColumns !== 'minmax(0, 1fr)') growing.push(`${page}: ${item.className}: ${gridTemplateColumns}`)
        }
      }
      expect(growing).toEqual([])
      expect(checked).toBeGreaterThan(pages.length)
    } finally { act(() => root.unmount()); host.remove(); style.remove() }
  })

  it('keeps the shared warning visible while the theme editor replaces normal section content', () => {
    useAppStore.setState({ memorySettingsUnconfirmedFields: ['memoryWorkerBindings'] })
    const { host, root } = renderModal()
    try {
      const notice = host.querySelector('[data-memory-settings-unconfirmed]')
      const addTheme = host.querySelector<HTMLButtonElement>('[aria-label="Add theme"]')!
      expect(addTheme).toBeTruthy()
      act(() => addTheme.click())
      expect(host.querySelector('[aria-label="Theme name"]')).toBeTruthy()
      expect(host.querySelector('[data-memory-settings-unconfirmed]')).toBe(notice)
      expect(notice?.textContent).toContain('Memory worker selections')
      expect(useAppStore.getState().setMemorySettings).not.toHaveBeenCalled()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('updates exact field wording and removes the warning only when metadata clears', () => {
    useAppStore.setState({ memorySettingsUnconfirmedFields: ['memoryRecallBudgetBytes'] })
    const { host, root } = renderModal()
    try {
      expect(host.querySelector('[data-memory-settings-unconfirmed]')?.textContent).toContain('Memory recall budget')
      act(() => useAppStore.setState({ memorySettingsUnconfirmedFields: ['permissionReviewerModelId'] }))
      const notice = host.querySelector('[data-memory-settings-unconfirmed]')!
      expect(notice.textContent).toContain('Permission reviewer model')
      expect(notice.textContent).not.toContain('Memory recall budget')
      act(() => useAppStore.setState({ memorySettingsUnconfirmedFields: [] }))
      expect(host.querySelector('[data-memory-settings-unconfirmed]')).toBeNull()
      expect(useAppStore.getState().setMemorySettings).not.toHaveBeenCalled()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('ignores duplicate and noncanonical metadata labels without exposing raw identifiers', () => {
    useAppStore.setState({ memorySettingsUnconfirmedFields: ['memoryWorkerBindings', 'memoryWorkerBindings', 'not-a-canonical-setting'] })
    const { host, root } = renderModal()
    try {
      const notice = host.querySelector('[data-memory-settings-unconfirmed]')!
      expect(Array.from(notice.querySelectorAll('li'), (item) => item.textContent)).toEqual(['Memory worker selections'])
      expect(notice.textContent).not.toContain('not-a-canonical-setting')
      expect(notice.textContent).not.toContain('memoryWorkerBindings')
      expect(useAppStore.getState().setMemorySettings).not.toHaveBeenCalled()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('renders older fixtures with absent unconfirmed metadata without a warning or memory action', () => {
    // Represents an older fixture that predates this UI-only metadata field.
    useAppStore.setState({ memorySettingsUnconfirmedFields: undefined as unknown as string[] })
    const { host, root } = renderModal()
    try {
      expect(host.querySelector('[data-memory-settings-unconfirmed]')).toBeNull()
      expect(useAppStore.getState().setMemorySettings).not.toHaveBeenCalled()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('keeps failed phone access actionable and offers an inline application restart', async () => {
    const actions: string[] = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request)
      actions.push(parsed.action)
      onSuccess(JSON.stringify(parsed.action === 'getCompanionSettings'
        ? { configured: true, enabled: true, state: 'failed', reason: 'The secure phone connection could not start.', desiredUrl: 'https://phone.example/companion', effectiveUrl: '', proxyRunning: false, restartRequired: true }
        : {}))
    }
    const { host, root } = renderModal()
    act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())
    await act(async () => {})
    expect(host.textContent).toContain('The secure phone connection could not start.')
    const restart = Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Restart Universal Agent Manager')
    expect(restart).toBeTruthy()
    expect((Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Show pairing code') as HTMLButtonElement | undefined)?.disabled ?? true).toBe(true)
    await act(async () => restart?.click())
    expect(actions).toContain('restartApplication')
    act(() => root.unmount()); host.remove()
  })

  it('asks before an application restart that would stop a running chat', async () => {
    const actions: string[] = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request)
      actions.push(parsed.action)
      onSuccess(JSON.stringify(parsed.action === 'getCompanionSettings'
        ? { configured: true, enabled: true, state: 'failed', reason: 'The secure phone connection could not start.', desiredUrl: 'https://phone.example/companion', effectiveUrl: '', proxyRunning: false, restartRequired: true }
        : {}))
    }
    useAppStore.setState({ acpBindingBySessionId: { 'chat-1': { processing: true } as never } })
    const { host, root } = renderModal()
    try {
      act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())
      await act(async () => {})
      await act(async () => (Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Restart Universal Agent Manager') as HTMLButtonElement).click())
      const dialog = document.querySelector<HTMLElement>('[role="alertdialog"]')!
      expect(dialog.textContent).toContain('Restart will stop 1 running chat.')
      expect(dialog.querySelector('[aria-label="Running chats"]')?.textContent).toBe('Chat')
      expect(actions).not.toContain('restartApplication')
      await act(async () => Array.from(dialog.querySelectorAll('button')).find(button => button.textContent === 'Restart')!.click())
      expect(actions.filter(action => action === 'restartApplication')).toHaveLength(1)
    } finally { useAppStore.setState({ acpBindingBySessionId: {} }); act(() => root.unmount()); host.remove() }
  })

  it('clears recovered polling errors without hiding a failed phone action', async () => {
    vi.useFakeTimers()
    let loads = 0
    let rejectRetry: (() => void) | undefined
    const failedStatus = { configured: true, enabled: true, state: 'failed', reason: 'The secure phone connection could not start.', desiredUrl: 'https://phone.example/companion', effectiveUrl: '' }
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const { action } = JSON.parse(request)
      if (action === 'getCompanionSettings' && ++loads === 1) onFailure(1, 'Temporary phone settings failure.')
      else if (action === 'getCompanionSettings') onSuccess(JSON.stringify(failedStatus))
      else if (action === 'restartCompanion') rejectRetry = () => onFailure(1, 'Phone access retry failed.')
      else onSuccess('{}')
    }
    const { host, root } = renderModal()
    try {
      act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())
      await act(async () => {})
      expect(host.querySelector('[role="alert"]')?.textContent).toContain('Temporary phone settings failure.')
      await act(async () => vi.advanceTimersByTimeAsync(1500))
      expect(host.textContent).not.toContain('Temporary phone settings failure.')
      const retry = [...host.querySelectorAll('button')].find(button => button.textContent === 'Retry phone access')!
      act(() => retry.click())
      expect(retry.textContent).toBe('Retrying…')
      expect(retry.disabled).toBe(true)
      await act(async () => rejectRetry!())
      expect(failures.at(-1)?.message).toBe('Could not update phone access.')
      expect(failures.at(-1)?.detail).toContain('Phone access retry failed.')
      expect(host.textContent).toContain('Retry phone access')
      await act(async () => vi.advanceTimersByTimeAsync(1500))
      expect(loads).toBe(3)
      expect(failures.at(-1)?.message).toBe('Could not update phone access.'); expect(failures.at(-1)?.detail).toContain('Phone access retry failed.')
      act(() => host.querySelector<HTMLButtonElement>('nav button[aria-label="Chat defaults"]')!.click())
      act(() => host.querySelector<HTMLButtonElement>('nav button[aria-label="Phone"]')!.click())
      await act(async () => {})
      expect(host.querySelector('[role="alert"]')).toBeNull()
    } finally {
      act(() => root.unmount()); host.remove(); vi.useRealTimers()
    }
  })

  it('hides a revealed QR and disables URL copying when status polling fails', async () => {
    vi.useFakeTimers()
    let failed = false
    const url = 'https://phone.example/companion'
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const { action } = JSON.parse(request)
      if (action === 'getCompanionSettings') {
        if (failed) onFailure(1, 'Phone settings connection lost.')
        else onSuccess(JSON.stringify({ configured: true, enabled: true, state: 'ready', effectiveUrl: url, desiredUrl: url }))
      } else if (action === 'getCompanionToken') onSuccess(JSON.stringify({ token: 'a'.repeat(64), url }))
      else onSuccess('{}')
    }
    const { host, root } = renderModal()
    try {
      act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())
      await act(async () => {})
      const pairing = () => [...host.querySelectorAll('button')].find(button => /^(Show|Hide) pairing code$/.test(button.textContent || ''))!
      const qr = () => [...host.querySelectorAll('svg title')].find(title => title.textContent === 'Universal Agent Manager iPhone pairing code')
      await act(async () => pairing().click())
      expect(qr()).toBeTruthy()
      expect(host.querySelector<HTMLButtonElement>('button[aria-label="Copy phone URL"]')?.disabled).toBe(false)
      failed = true
      await act(async () => vi.advanceTimersByTimeAsync(1500))
      expect(host.textContent).not.toContain('Ready to connect')
      expect(host.textContent).toContain('Phone settings connection lost.')
      expect(qr()).toBeUndefined()
      expect(pairing().disabled).toBe(true)
      expect(host.querySelector<HTMLButtonElement>('button[aria-label="Copy phone URL"]')?.disabled).toBe(true)
      failed = false
      await act(async () => vi.advanceTimersByTimeAsync(1500))
      expect(host.textContent).toContain('Ready to connect')
      expect(pairing().disabled).toBe(false)
      expect(qr()).toBeUndefined()
      expect(host.querySelector<HTMLButtonElement>('button[aria-label="Copy phone URL"]')?.disabled).toBe(false)
    } finally { act(() => root.unmount()); host.remove(); vi.useRealTimers() }
  })

  it.each(['bridge', 'clipboard'] as const)('unlocks phone controls after a rejected %s copy operation', async failure => {
    let mutations = 0
    window.cefQuery = ({ request, onSuccess }) => {
      const { action } = JSON.parse(request)
      if (action === 'getCompanionSettings') onSuccess(JSON.stringify({ configured: true, enabled: true, state: 'ready', effectiveUrl: 'https://phone.example/companion', desiredUrl: 'https://phone.example/companion' }))
      else if (action === 'getCompanionToken') onSuccess(JSON.stringify({ token: 'a'.repeat(64) }))
      else if (action === 'setCompanionEnabled') { mutations += 1; onSuccess(JSON.stringify({ configured: true, enabled: false, state: 'disabled' })) }
      else onSuccess('{}')
    }
    const { host, root } = renderModal()
    try {
      act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())
      await act(async () => {})
      let rejectCopy!: (error: Error) => void
      const rejected = new Promise<never>((_resolve, reject) => { rejectCopy = reject })
      if (failure === 'bridge') vi.spyOn(cefBridge, 'sendToCEF').mockImplementationOnce(() => rejected)
      else vi.spyOn(copySelection, 'copyTextToClipboard').mockImplementationOnce(() => rejected)
      const copyToken = host.querySelector<HTMLButtonElement>('button[aria-label="Copy token"]')!
      act(() => copyToken.click())
      await act(async () => {})
      const toggle = host.querySelector<HTMLInputElement>('input[type="checkbox"]')!
      expect(toggle.disabled).toBe(true)
      act(() => toggle.click())
      expect(mutations).toBe(0)
      await act(async () => rejectCopy(new Error('Copy fixture rejected')))
      expect(failures.at(-1)?.message).toContain('Could not copy the phone access token.')
      expect(copyToken.disabled).toBe(false)
      expect(toggle.disabled).toBe(false)
      await act(async () => toggle.click())
      expect(mutations).toBe(1)
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('offers current network addresses once beside connection recovery controls', async () => {
    let completeRepair: ((response: string) => void) | undefined
    const requests: Array<{ action: string; payload?: unknown }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request)
      requests.push(parsed)
      if (parsed.action === 'getCompanionSettings') onSuccess(JSON.stringify({ configured: true, enabled: true, state: 'failed', reason: 'Choose a current LAN address and repair.', desiredUrl: 'https://192.168.1.4/companion', effectiveUrl: '', localAddresses: ['192.168.1.5', '10.0.0.5', '192.168.1.5'] }))
      else if (parsed.action === 'repairCompanionLanAddress') completeRepair = onSuccess
      else onSuccess('{}')
    }
    const { host, root } = renderModal()
    try {
      act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())
      await act(async () => {})
      const rows = [...host.querySelectorAll('.uam-set-row')]
      const repairs = rows.filter(row => row.querySelector('.uam-set-row__title')?.textContent === 'Network address changed')
      expect(repairs).toHaveLength(1)
      const repair = repairs[0]
      const status = rows.find(row => row.querySelector('.uam-set-row__title')?.textContent === 'Connection')!
      expect(status.nextElementSibling?.contains(repair)).toBe(true) // repair row sits in its presence wrapper
      expect(host.textContent).not.toContain('LAN')
      expect(repair.querySelectorAll('button')).toHaveLength(2)
      expect(host.querySelector<HTMLDivElement>('.uam-settings-frame')?.style.margin).toBe('0px auto')
      expect(host.querySelector('button[aria-label="Copy phone URL"]')?.closest('.uam-set-row')?.textContent).toContain('Available when phone access is ready.')
      const choice = [...repair.querySelectorAll('button')].find(button => button.textContent === 'Use 10.0.0.5')!
      act(() => choice.click())
      expect(choice.textContent).toBe('Repairing…')
      expect(repair.textContent).toContain('Use 192.168.1.5')
      expect(requests.find(request => request.action === 'repairCompanionLanAddress')?.payload).toEqual({ address: '10.0.0.5' })
      await act(async () => completeRepair!(JSON.stringify({ configured: true, enabled: true, state: 'ready', desiredUrl: 'https://10.0.0.5/companion', effectiveUrl: 'https://10.0.0.5/companion', localAddresses: ['192.168.1.5', '10.0.0.5'] })))
      expect(host.textContent).toContain('Ready to connect')
      expect(host.textContent).not.toContain('Network address changed')
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('saves whether phone refreshes may show the macOS Keychain dialog', async () => {
    const payloads: unknown[] = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload?: { allowed?: boolean } }
      if (parsed.action === 'getCompanionSettings') {
        onSuccess(JSON.stringify({ configured: true, enabled: true, state: 'ready', effectiveUrl: 'https://phone.example/companion', url: 'https://phone.example/companion', allowKeychainPrompts: false, generation: 1 }))
      } else if (parsed.action === 'setCompanionKeychainPrompts') {
        payloads.push(parsed.payload)
        onSuccess(JSON.stringify({ configured: true, enabled: true, state: 'ready', effectiveUrl: 'https://phone.example/companion', url: 'https://phone.example/companion', allowKeychainPrompts: true, generation: 1 }))
      } else {
        onSuccess('{}')
      }
    }
    const { host, root } = renderModal()
    act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())
    await act(async () => {})

    const toggle = host.querySelector('input[aria-label="Allow Keychain prompts from phone"]') as HTMLInputElement
    expect(toggle).toBeTruthy()
    expect(toggle.checked).toBe(false)
    act(() => toggle.click())
    await act(async () => {})
    expect(payloads).toEqual([{ allowed: true }])
    expect((host.querySelector('input[aria-label="Allow Keychain prompts from phone"]') as HTMLInputElement).checked).toBe(true)

    act(() => root.unmount())
    host.remove()
  })

  it('hides the Keychain prompt setting where the computer reports none', async () => {
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string }
      onSuccess(parsed.action === 'getCompanionSettings' ? JSON.stringify({ configured: true, enabled: true, state: 'ready', effectiveUrl: 'https://phone.example/companion', url: 'https://phone.example/companion' }) : '{}')
    }
    const { host, root } = renderModal()
    act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())
    await act(async () => {})
    expect(host.querySelector('input[aria-label="Allow Keychain prompts from phone"]')).toBeNull()

    act(() => root.unmount())
    host.remove()
  })

  it('loads phone access settings and only requests the token when copying', async () => {
    const actions: string[] = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload?: Record<string, unknown> }
      actions.push(parsed.action)
      if (parsed.action === 'getCompanionSettings') {
        onSuccess(JSON.stringify({ configured: true, enabled: true, state: 'ready', effectiveUrl: 'https://phone.example/companion', url: 'https://phone.example/companion', restartRequired: false }))
      } else if (parsed.action === 'setCompanionEnabled') {
        expect(parsed.payload).toEqual({ enabled: false })
        onSuccess(JSON.stringify({ configured: true, enabled: false, state: 'disabled', effectiveUrl: '', url: 'https://phone.example/companion', restartRequired: false }))
      } else if (parsed.action === 'getCompanionToken') {
        // Copy token reads the current token; only a pairing code or Regenerate token issues a new one.
        expect(parsed.payload ?? {}).toEqual({})
        onSuccess(JSON.stringify({ token: 'a'.repeat(64) }))
      } else {
        onSuccess('{}')
      }
    }
    const { host, root } = renderModal()
    act(() => (host.querySelector('nav button[aria-label="Phone"]') as HTMLButtonElement).click())

    await act(async () => {})
    expect(host.textContent).toContain('https://phone.example/companion')
    expect(actions).toEqual(['getCompanionSettings'])

    const toggle = host.querySelector('input[type="checkbox"]') as HTMLInputElement
    expect(toggle).toBeTruthy()
    act(() => toggle.click())
    await act(async () => {})
    expect(actions).toEqual(['getCompanionSettings', 'setCompanionEnabled'])
    expect(host.textContent).not.toContain('Phone access token copied.')

    const copyToken = Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Copy token'))
    expect(copyToken).toBeTruthy()
    Object.assign(navigator, { clipboard: { writeText: vi.fn(() => Promise.resolve()) } })
    await act(async () => { copyToken?.click() })
    expect(actions).toEqual(['getCompanionSettings', 'setCompanionEnabled', 'getCompanionToken', 'writeClipboardText'])
    expect(host.querySelector('button[aria-label="Copy token"]')?.textContent).toBe('Copied')

    act(() => root.unmount())
    host.remove()
  })


  it('shows all six catalogue providers even when a runtime provider entry is missing', () => {
    useAppStore.setState({ providers: [fallbackProviderForId('codex-cli')] })
    const { host, root } = renderModal()
    for (const name of ['Gemini', 'Codex', 'Claude', 'OpenCode', 'Copilot', 'Antigravity']) expect(host.querySelector(`nav [aria-label="${name}"]`)).toBeTruthy()
    openProviderSection(host, 'Antigravity')
    act(() => useAppStore.setState({ providers: [{ ...fallbackProviderForId('antigravity-cli'), supportsStructured: false }] }))
    expect(host.textContent).toContain('Terminal only')
    expect(host.querySelector('[aria-label="Refresh Antigravity models"]')).toBeNull()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show Antigravity chat defaults"]')?.click())
    expect(host.textContent).toContain('Models are managed in the CLI')
    act(() => root.unmount()); host.remove()
  })

  it('keeps shared agent setup under Agent preferences and per-provider controls out of General', () => {
    const { host, root } = renderModal()
    const group = [...host.querySelectorAll('nav h2')].find(item => item.textContent === 'Agent preferences')?.parentElement
    for (const label of ['Central setup', 'Agents', 'Skills', 'Memory settings', 'Memory store', 'Shell actions']) expect(group?.querySelector(`[aria-label="${label}"]`)).toBeTruthy()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Chat defaults"]')?.click())
    expect(host.querySelector('[aria-label="Chats"]')).toBeNull()
    expect(host.textContent).toContain('Reviewer provider')
    expect(host.querySelector('[aria-label="Show Codex chat defaults"]')).toBeNull()
    act(() => root.unmount()); host.remove()
  })


  it('says the chat’s own provider reviews when no reviewer provider is chosen', () => {
    useAppStore.setState({ permissionReviewerProviderId: '', permissionReviewerModelId: '' })
    const { host, root } = renderModal()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Chat defaults"]')?.click())
    const control = host.querySelector<HTMLButtonElement>('button[title="AI permission reviewer provider"]')
    expect(control?.textContent).toContain('Same as chat')
    act(() => control!.click())
    const listbox = document.body.querySelector('[role="listbox"][aria-label="AI permission reviewer provider"]')
    expect(listbox?.textContent).toContain('asks you when it cannot review')
    expect(listbox?.textContent).not.toContain('always falls back to you')
    act(() => root.unmount()); host.remove()
  })

  it('chooses what Send does while a turn is running in Chat Defaults', () => {
    const setSteerActiveTurnOnSend = vi.fn(() => Promise.resolve(true))
    useAppStore.setState({ steerActiveTurnOnSend: false, setSteerActiveTurnOnSend })
    const { host, root } = renderModal()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Chat defaults"]')?.click())
    const control = host.querySelector<HTMLButtonElement>('[role="combobox"][aria-label="Send during a running turn"]')
    expect(control?.textContent).toContain('Queue for next turn')
    act(() => control!.click())
    act(() => [...document.querySelectorAll<HTMLElement>('[role="option"]')].find((option) => option.textContent?.includes('Steer active turn'))!.click())
    expect(setSteerActiveTurnOnSend).toHaveBeenCalledWith(true)
    act(() => root.unmount()); host.remove()
  })

  it('lists SSH routing under Connections and opens its settings page', () => {
    const { host, root } = renderModal()
    const group = [...host.querySelectorAll('nav h2')].find(item => item.textContent === 'Connections')?.parentElement
    expect(group?.querySelector('[aria-label="SSH routing"]')).toBeTruthy()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="SSH routing"]')?.click())
    expect(host.querySelector('h2.uam-settings-page-header__title')?.textContent).toBe('SSH routing')
    expect(host.querySelector('[aria-label="Automatic routing"]')).toBeTruthy()
    act(() => root.unmount()); host.remove()
  })

  it('routes provider version actions to the selected remote host and drops old install confirmation', async () => {
    const template = useAppStore.getState().cliVersionManager.providers.find(provider => provider.providerId === 'codex-cli')!
    useAppStore.setState(state => ({ executionHosts: [{ id: 'local', label: 'Local', transport: 'local' }, { id: 'ssh-lab', label: 'Lab', transport: 'ssh', sshAlias: 'lab' }], cliVersionManager: { ...state.cliVersionManager, remoteProviders: [{ ...template, executionHostId: 'ssh-lab', executionHostName: 'Lab', installedVersion: '8.0' }] } }))
    const { host, root } = renderModal()
    openProviderSection(host, 'Codex')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show Codex CLI version settings"]')?.click())
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Download Codex CLI"]')!.click())
    act(() => [...document.querySelectorAll<HTMLButtonElement>('[role="menuitem"]')].find(button => button.textContent === 'Download latest')!.click())
    expect(host.querySelector('[aria-label="Confirm CLI installation"]')).toBeTruthy()
    act(() => useAppStore.setState({ settingsScopeHostId: 'ssh-lab' }))
    expect(host.querySelector('[aria-label="Confirm CLI installation"]')).toBeNull()
    expect(host.textContent).toContain('Installed')
    expect(host.textContent).toContain('8.0')
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Refresh Codex CLI version"]')!.click())
    expect(useAppStore.getState().refreshCliProviderVersion).toHaveBeenCalledWith('codex-cli', 'ssh-lab')
    act(() => root.unmount()); host.remove()
  })

  it('keeps the overview host selection when opening a provider page', () => {
    const template = useAppStore.getState().cliVersionManager.providers.find(provider => provider.providerId === 'codex-cli')!
    useAppStore.setState(state => ({
      executionHosts: [{ id: 'local', label: 'This computer', transport: 'local' }, { id: 'ssh-lab', label: 'Lab', transport: 'ssh', sshAlias: 'lab' }],
      cliVersionManager: { ...state.cliVersionManager, remoteProviders: [{ ...template, executionHostId: 'ssh-lab', executionHostName: 'Lab', installedVersion: '8.0' }] },
    }))
    const { host, root } = renderModal()
    act(() => host.querySelector<HTMLButtonElement>('nav [aria-label="Overview"]')!.click())
    act(() => useAppStore.setState({ settingsScopeHostId: 'ssh-lab' }))
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('[aria-label="Provider connection overview"] button')).find(button => button.querySelector('.uam-prov-provider__name')?.textContent === 'Codex')!.click())
    expect(useAppStore.getState().settingsScopeHostId).toBe('ssh-lab')
    expect(host.textContent).toContain('Installed')
    expect(host.textContent).toContain('8.0')
    act(() => root.unmount()); host.remove()
  })

  it('uses the remote host label for an install confirmation without a manager host name', () => {
    const template = useAppStore.getState().cliVersionManager.providers.find(provider => provider.providerId === 'codex-cli')!
    useAppStore.setState(state => ({
      executionHosts: [{ id: 'local', label: 'This computer', transport: 'local' }, { id: 'ssh-lab', label: 'Lab', transport: 'ssh', sshAlias: 'lab' }],
      cliVersionManager: { ...state.cliVersionManager, remoteProviders: [{ ...template, executionHostId: 'ssh-lab', executionHostName: '', installedVersion: '8.0' }] },
    }))
    const { host, root } = renderModal()
    openProviderSection(host, 'Codex')
    act(() => useAppStore.setState({ settingsScopeHostId: 'ssh-lab' }))
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show Codex CLI version settings"]')?.click())
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Download Codex CLI"]')!.click())
    act(() => Array.from(document.querySelectorAll<HTMLButtonElement>('[role="menuitem"]')).find(button => button.textContent === 'Download latest')!.click())
    expect(host.querySelector('[aria-label="Confirm CLI installation"]')?.textContent).toContain('Install Codex latest on Lab using npm?')
    expect(host.querySelector('[aria-label="Confirm CLI installation"]')?.textContent).not.toContain('this computer')
    act(() => root.unmount()); host.remove()
  })

  it('reads effective provider memory defaults for the selected computer', () => {
    useAppStore.setState({ hostScopedSettings: true, settingsScopeHostId: 'ssh-lab',
      executionHosts: [{ id: 'local', label: 'This computer', transport: 'local' }, { id: 'ssh-lab', label: 'Lab', transport: 'ssh', sshAlias: 'lab' }],
      hostScopedSettingsValues: { 'ssh-lab': { defaultNewChatProviderId: 'codex-cli', providerChatDefaults: { 'codex-cli': { ...useAppStore.getState().providerChatDefaults['codex-cli'], memoryLevel: 'off' } }, mcpServers: [] } },
    })
    const { host, root } = renderModal()
    openProviderSection(host, 'Codex')
    expect(host.querySelector('[aria-label="Codex default memory level"]')?.textContent).toContain('Off')
    act(() => useAppStore.setState({ executionHosts: [{ id: 'local', label: 'This computer', transport: 'local' }] }))
    expect(host.querySelector('[aria-label="Codex default memory level"]')?.textContent).not.toContain('Off')
    act(() => root.unmount()); host.remove()
  })

  it('reports CLI action failures as app failures instead of inline notices', async () => {
    const template = useAppStore.getState().cliVersionManager.providers.find(provider => provider.providerId === 'codex-cli')!
    useAppStore.setState(state => ({
      executionHosts: [{ id: 'local', label: 'This computer', transport: 'local' }, { id: 'ssh-lab', label: 'Lab', transport: 'ssh', sshAlias: 'lab' }],
      cliVersionManager: { ...state.cliVersionManager, remoteProviders: [{ ...template, executionHostId: 'ssh-lab', executionHostName: 'Lab', installedVersion: '8.0' }] },
      refreshCliProviderVersion: vi.fn(async () => false),
    }))
    const { host, root } = renderModal()
    openProviderSection(host, 'Codex')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show Codex CLI version settings"]')?.click())
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Refresh Codex CLI version"]')!.click())
    expect(failures.at(-1)?.message).toBe('Version check could not start.')
    expect(host.textContent).not.toContain('Version check could not start.')
    act(() => root.unmount()); host.remove()
  })

  function openCliVersionSection(host: HTMLElement) {
    act(() => host.querySelector<HTMLButtonElement>('nav [aria-label="Codex"]')?.click())
  }

  function openProviderSection(host: HTMLElement, name: string) {
    act(() => host.querySelector<HTMLButtonElement>(`nav [aria-label="${name}"]`)?.click())
  }

  function openRemoteHostsSection(host: HTMLElement, hostLabel?: string) {
    const button = Array.from(host.querySelectorAll('button')).find(
      (candidate) => candidate.textContent?.includes('Remote hosts')
    )
    expect(button).toBeTruthy()
    act(() => button?.click())
    if (hostLabel) act(() => host.querySelector<HTMLButtonElement>(`button[aria-label="Open ${hostLabel}"]`)!.click())
  }

  const subPageHost = (id: string, label: string) => ({ id, label, transport: 'ssh', sshAlias: id, runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '' })

  it('moves focus to Add a host after removing the host shown on its sub-page', async () => {
    useAppStore.setState({ executionHosts: [subPageHost('host-a', 'Host A')] as never })
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string }
      if (parsed.action === 'removeRemoteHost') useAppStore.setState({ executionHosts: [] })
      onSuccess(JSON.stringify({ hosts: [] }))
    }
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host, 'Host A')
      act(() => host.querySelector<HTMLButtonElement>('section[aria-label="Host A"] button[aria-label="Remove Host A"]')!.click())
      await act(async () => { Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Remove host')!.click(); await Promise.resolve(); await Promise.resolve() })
      expect(host.querySelector('section[aria-label="Host A"]')).toBeNull()
      expect(document.activeElement?.id).toBe('remote-host-name')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('shows each helper build label and flags only a recorded label that differs from the app build', () => {
    const { appVersion, uiBuildId } = useAppStore.getState()
    useAppStore.setState({
      appVersion: 'V5.1.0',
      uiBuildId: '5.1.0-alpha-13-Darwin-20261111T000000Z',
      executionHosts: [
        { ...subPageHost('old', 'Old build'), runnerVersion: '5.1.0', runnerBuildLabel: '5.1.0-alpha-11', runnerSha256: 'a'.repeat(64), bundledRunnerSha256: 'b'.repeat(64) },
        // An identical helper binary from an older counter needs no hint.
        { ...subPageHost('rebuilt', 'Same binary'), runnerVersion: '5.1.0', runnerBuildLabel: '5.1.0-alpha-12', runnerSha256: 'b'.repeat(64), bundledRunnerSha256: 'b'.repeat(64) },
        { ...subPageHost('same', 'Same build'), runnerVersion: '5.1.0', runnerBuildLabel: '5.1.0-alpha-13' },
        { ...subPageHost('release', 'Release'), runnerVersion: '5.1.0' },
      ] as never,
    })
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host)
      expect(host.textContent).toContain('helper 5.1.0-alpha-11')
      expect(host.textContent).toContain('helper 5.1.0-alpha-12')
      expect(host.textContent).toContain('helper 5.1.0-alpha-13')
      // Records without a label (older apps, release installs) keep the plain version and no hint.
      expect(host.textContent).toMatch(/helper 5\.1\.0(?!-)/)
      expect(host.textContent!.match(/App is 5\.1\.0-alpha-13/g)).toHaveLength(1)
    } finally {
      act(() => root.unmount())
      host.remove()
      useAppStore.setState({ appVersion, uiBuildId })
    }
  })

  it('opens each configured host on its own sub-page and returns focus on Back', () => {
    useAppStore.setState({ executionHosts: [subPageHost('host-a', 'Host A'), subPageHost('host-b', 'Host B')] as never })
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host)
      // The list shows identity rows only: no inline options or disclosure.
      expect(host.textContent).not.toContain('Host options')
      expect(host.querySelector('[aria-label="Instruction file on Host A"]')).toBeNull()
      const openB = host.querySelector<HTMLButtonElement>('button[aria-label="Open Host B"]')!
      act(() => openB.click())
      const back = Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Back to hosts')!
      expect(document.activeElement).toBe(back)
      expect(host.querySelector('section[aria-label="Host B"]')).toBeTruthy()
      expect(host.querySelector('[aria-label="Instruction file on Host B"]')).toBeTruthy()
      expect(host.querySelector('[aria-label="Instruction file on Host A"]')).toBeNull()
      expect(host.querySelector('section[aria-label="Add a host"]')).toBeNull()
      act(() => back.click())
      expect(host.querySelector('[aria-label="Instruction file on Host B"]')).toBeNull()
      expect(document.activeElement).toBe(host.querySelector('button[aria-label="Open Host B"]'))
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('asks before Back discards an unsaved host options draft', () => {
    useAppStore.setState({ executionHosts: [subPageHost('host-a', 'Host A')] as never })
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host, 'Host A')
      const back = () => Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Back to hosts')!
      setNativeInputValue(host.querySelector<HTMLInputElement>('[aria-label="Instruction file on Host A"]')!, '/tmp/draft-AGENTS.md')
      act(() => back().click())
      expect(document.body.textContent).toContain('Discard host option changes?')
      act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Keep editing')!.click())
      expect(host.querySelector<HTMLInputElement>('[aria-label="Instruction file on Host A"]')?.value).toBe('/tmp/draft-AGENTS.md')
      act(() => back().click())
      act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Discard changes')!.click())
      expect(host.querySelector('[aria-label="Instruction file on Host A"]')).toBeNull()
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('blocks Back during a host task and keeps the unsaved options guard after one', async () => {
    useAppStore.setState({ executionHosts: [subPageHost('host-a', 'Host A')] as never })
    const pending: Array<{ action: string; onSuccess: (value: string) => void; onFailure: (code: number, message: string) => void }> = []
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      pending.push({ action: (JSON.parse(request) as { action: string }).action, onSuccess, onFailure })
    }
    const { host, root } = renderModal()
    const back = () => Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Back to hosts')!
    const keep = () => act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Keep editing')!.click())
    const input = () => host.querySelector<HTMLInputElement>('[aria-label="Instruction file on Host A"]')!
    try {
      openRemoteHostsSection(host, 'Host A')
      setNativeInputValue(input(), '/tmp/draft-AGENTS.md')
      await act(async () => { Array.from(input().form!.querySelectorAll('button')).find(button => button.textContent === 'Check file')!.click() })
      expect(pending.map((request) => request.action)).toContain('checkRemoteHostInstruction')
      expect(back().disabled).toBe(true)
      for (const request of pending.splice(0)) await act(async () => { request.onSuccess('{}') })
      expect(back().disabled).toBe(false)
      act(() => back().click())
      expect(document.body.textContent).toContain('Discard host option changes?')
      keep()
      // A save in flight cannot land after Discard, and a failed save keeps the guard and the draft.
      await act(async () => { (Array.from(input().form!.querySelectorAll('button')).find(button => button.type === 'submit') as HTMLButtonElement).click() })
      expect(back().disabled).toBe(true)
      for (const request of pending.splice(0)) await act(async () => { request.onFailure(500, 'Save failed') })
      expect(input().value).toBe('/tmp/draft-AGENTS.md')
      act(() => back().click())
      expect(document.body.textContent).toContain('Discard host option changes?')
      keep()
      expect(input().value).toBe('/tmp/draft-AGENTS.md')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('warns before the window closes with unsaved host options', () => {
    useAppStore.setState({ executionHosts: [subPageHost('host-a', 'Host A')] as never })
    const { host, root } = renderModal()
    const unload = () => { const event = new Event('beforeunload', { cancelable: true }); window.dispatchEvent(event); return event.defaultPrevented }
    try {
      openRemoteHostsSection(host, 'Host A')
      expect(unload()).toBe(false)
      setNativeInputValue(host.querySelector<HTMLInputElement>('[aria-label="Instruction file on Host A"]')!, '/tmp/draft-AGENTS.md')
      expect(unload()).toBe(true)
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('falls back to the list when the host on its sub-page disappears', () => {
    useAppStore.setState({ executionHosts: [subPageHost('host-a', 'Host A')] as never })
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host, 'Host A')
      act(() => useAppStore.setState({ executionHosts: [] }))
      expect(host.querySelector('section[aria-label="Add a host"]')).toBeTruthy()
      expect(document.activeElement?.id).toBe('remote-host-name')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('previews the exact SSH setup before explicitly installing the helper', async () => {
    const actions: string[] = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: { id: string; label: string; sshAlias: string } }
      actions.push(parsed.action)
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({
          host: { id: parsed.payload.id, label: parsed.payload.label, transport: 'ssh', sshAlias: parsed.payload.sshAlias, runnerStatus: 'uninstalled', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
          preview: '1. Check remote platform\n2. Copy runner',
        }))
        return
      }
      onSuccess('{}')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)

    const label = host.querySelector('input[aria-label="Remote host display name"]') as HTMLInputElement
    const alias = host.querySelector('input[aria-label="SSH config alias"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(label, 'AI desktop')
      label.dispatchEvent(new Event('input', { bubbles: true }))
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(alias, 'ai-desktop')
      alias.dispatchEvent(new Event('input', { bubbles: true }))
    })
    const preview = Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Preview setup'))
    await act(async () => { preview?.click() })

    expect(actions.filter(action => action !== 'getProviderMcpStatus')).toEqual(['previewRemoteHost'])
    expect(document.body.textContent).toContain('Install helper on AI desktop?')
    expect(document.body.textContent).toContain('Uses your existing SSH login')
    expect(document.body.textContent).toContain('Unsupported systems stop before copying')
    expect(document.body.textContent).toContain('Check remote platform')
    const install = Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))
    await act(async () => { install?.click() })
    expect(actions).toEqual(['previewRemoteHost', 'installRemoteHost'])

    act(() => root.unmount())
    host.remove()
  })

  it('reports a helper install that succeeded with a warning as a warning, not as ready', async () => {
    let installBody = ''
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: { id: string; label: string; sshAlias: string } }
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({
          host: { id: parsed.payload.id, label: parsed.payload.label, transport: 'ssh', sshAlias: parsed.payload.sshAlias, runnerStatus: 'uninstalled', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
          preview: '1. Check remote platform',
        }))
        return
      }
      onSuccess(parsed.action === 'installRemoteHost' ? installBody : '{}')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    const install = async (body: string) => {
      installBody = body
      const alias = host.querySelector('input[aria-label="SSH config alias"]') as HTMLInputElement
      await act(async () => {
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(alias, 'colima')
        alias.dispatchEvent(new Event('input', { bubbles: true }))
      })
      await act(async () => { Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Preview setup'))?.click() })
      await act(async () => { Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click() })
      await act(async () => {})
    }

    failures.length = 0
    await install(JSON.stringify({ ok: true, warning: "Helper installed. Save this host's options to confirm runner startup.\n  Startup timed out." }))
    expect(failures).toEqual([expect.objectContaining({ tone: 'warning', message: "Helper installed. Save this host's options to confirm runner startup. Startup timed out." })])
    expect(failures.some((notice) => notice.message.includes('is ready'))).toBe(false)

    failures.length = 0
    await install('{"ok":true}')
    expect(failures).toEqual([expect.objectContaining({ tone: 'success', message: 'Remote helper is ready.' })])

    act(() => root.unmount())
    host.remove()
  })

  it('dismisses the setup preview so a failed compatibility check is visible', async () => {
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const parsed = JSON.parse(request) as { action: string; payload: { id: string; label: string; sshAlias: string } }
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({
          host: { id: parsed.payload.id, label: parsed.payload.label, transport: 'ssh', sshAlias: parsed.payload.sshAlias, runnerStatus: 'uninstalled', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
          preview: '1. Check remote platform',
        }))
        return
      }
      onFailure(500, 'This UAM build does not contain a runner for linux/s390x.')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    const alias = host.querySelector('input[aria-label="SSH config alias"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(alias, 'colima')
      alias.dispatchEvent(new Event('input', { bubbles: true }))
    })
    await act(async () => {
      Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Preview setup'))?.click()
    })
    await act(async () => {
      Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click()
    })

    await act(async () => {})
    expect(document.body.textContent).not.toContain('Install helper on colima?')
    expect(failures.at(-1)?.message).toBe('Remote helper setup failed.')
    expect(failures.at(-1)?.detail).toBe('This UAM build does not contain a runner for linux/s390x.')

    act(() => root.unmount())
    host.remove()
  })

  it('closes the setup dialog on install, shows progress on the host row and still reports a later refusal', async () => {
    useAppStore.setState({
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
        { id: 'ssh-homelab', label: 'Homelab', transport: 'ssh', sshAlias: 'homelab', runnerStatus: 'ready', runnerVersion: '5.0.0', platform: 'linux', architecture: 'x64', lastSeenAt: '' },
      ],
    })
    const refusal = 'Remote CLI verification failed. (cli-verification)'
    let failInstall: (() => void) | null = null
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({ host: { ...parsed.payload, transport: 'ssh', runnerStatus: 'ready', runnerVersion: '5.0.0', platform: 'linux', architecture: 'x64', lastSeenAt: '' }, preview: '1. Check remote platform' }))
        return
      }
      if (parsed.action === 'installRemoteHost') { failInstall = () => onFailure(409, refusal); return }
      onSuccess('{}')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    await act(async () => { (host.querySelector('button[aria-label="Reinstall helper on Homelab"]') as HTMLButtonElement).click() })
    expect(document.body.textContent).toContain('Install helper on Homelab?')
    await act(async () => {
      Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click()
    })

    expect(document.body.textContent).not.toContain('Install helper on Homelab?')
    const row = host.querySelector('[aria-label="Remote host task running on Homelab"]')
    expect(row?.getAttribute('aria-busy')).toBe('true')
    expect(row?.classList.contains('uam-progress-fill')).toBe(true)
    expect(document.activeElement).toBe(host.querySelector('[data-host-open="ssh-homelab"]'))

    await act(async () => { failInstall?.() })
    expect(failures.at(-1)?.message).toBe('Remote helper setup failed.')
    expect(failures.at(-1)?.detail).toBe(refusal)
    expect(host.querySelector('[aria-label="Remote host task running on Homelab"]')).toBeNull()

    act(() => root.unmount())
    host.remove()
  })

  it('offers Stop and update when a helper reinstall is held back by work on the host', async () => {
    useAppStore.setState({
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
        { id: 'ssh-homelab', label: 'Homelab', transport: 'ssh', sshAlias: 'homelab', runnerStatus: 'ready', runnerVersion: '5.0.0', platform: 'linux', architecture: 'x64', lastSeenAt: '' },
      ],
    })
    const reason = 'A terminal for \u201cNotes\u201d is open on this host; close it before updating the helper.'
    const installs: Record<string, unknown>[] = []
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({ host: { ...parsed.payload, transport: 'ssh', runnerStatus: 'ready', runnerVersion: '5.0.0', platform: 'linux', architecture: 'x64', lastSeenAt: '' }, preview: '1. Check remote platform' }))
        return
      }
      if (parsed.action === 'installRemoteHost') {
        installs.push(parsed.payload)
        if (parsed.payload.force) onSuccess('{"ok":true}')
        else onFailure(423, reason)
        return
      }
      onSuccess('{}')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    await act(async () => { (host.querySelector('button[aria-label="Reinstall helper on Homelab"]') as HTMLButtonElement).click() })
    await act(async () => {
      Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click()
    })
    const dialog = Array.from(document.body.querySelectorAll('[role="alertdialog"]')).find((node) => node.textContent?.includes('Stop and update'))!
    expect(dialog.textContent).toContain(reason)
    expect(failures.some((failure) => failure.message === 'Remote helper setup failed.')).toBe(false)
    expect(installs).toHaveLength(1)
    expect(installs[0]).not.toHaveProperty('force')
    await act(async () => { Array.from(dialog.querySelectorAll('button')).find((button) => button.textContent === 'Stop and update')?.click() })
    expect(installs).toHaveLength(2)
    expect(installs[1]).toMatchObject({ id: 'ssh-homelab', force: true })
    expect(failures.at(-1)?.message).toBe('Remote helper is ready.')

    act(() => root.unmount())
    host.remove()
  })

  it('returns focus to the host row when a busy helper reinstall is left for later', async () => {
    useAppStore.setState({
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
        { id: 'ssh-homelab', label: 'Homelab', transport: 'ssh', sshAlias: 'homelab', runnerStatus: 'ready', runnerVersion: '5.0.0', platform: 'linux', architecture: 'x64', lastSeenAt: '' },
      ],
    })
    let refuse: (() => void) | undefined
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({ host: { ...parsed.payload, transport: 'ssh', runnerStatus: 'ready', runnerVersion: '5.0.0', platform: 'linux', architecture: 'x64', lastSeenAt: '' }, preview: '1. Check remote platform' }))
        return
      }
      if (parsed.action === 'installRemoteHost') {
        refuse = () => onFailure(423, 'A terminal for \u201cNotes\u201d is open on this host; close it before updating the helper.')
        return
      }
      onSuccess('{}')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    await act(async () => { (host.querySelector('button[aria-label="Reinstall helper on Homelab"]') as HTMLButtonElement).click() })
    await act(async () => {
      Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click()
    })
    // The control that started the install was disabled while it ran, so nothing held focus when the choice opened.
    ;(document.activeElement as HTMLElement | null)?.blur()
    await act(async () => refuse?.())
    const dialog = Array.from(document.body.querySelectorAll('[role="alertdialog"]')).find((node) => node.textContent?.includes('Stop and update'))!
    await act(async () => { Array.from(dialog.querySelectorAll('button')).find((button) => button.textContent === 'Later')?.click() })
    expect(document.activeElement).toBe(host.querySelector('[data-host-open="ssh-homelab"]'))

    act(() => root.unmount())
    host.remove()
  })

  it('returns focus to the SSH alias when a new host fails after its installing row appeared', async () => {
    const local = { id: 'local', label: 'This computer', transport: 'local' as const, sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' }
    useAppStore.setState({ executionHosts: [local] })
    let failInstall: (() => void) | null = null
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({ host: { ...parsed.payload, transport: 'ssh', runnerStatus: 'uninstalled', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' }, preview: '1. Check remote platform' }))
        return
      }
      if (parsed.action === 'installRemoteHost') { failInstall = () => onFailure(502, 'ssh: connect to host homelab port 22: Connection refused'); return }
      onSuccess('{}')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    const alias = host.querySelector('input[aria-label="SSH config alias"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(alias, 'homelab')
      alias.dispatchEvent(new Event('input', { bubbles: true }))
    })
    await act(async () => { Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Preview setup'))?.click() })
    await act(async () => { Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click() })
    expect(document.body.textContent).not.toContain('Install helper on homelab?')

    // The backend pushes the reserved row; focus follows it.
    act(() => useAppStore.setState({ executionHosts: [local, { id: 'ssh-homelab', label: 'homelab', transport: 'ssh', sshAlias: 'homelab', runnerStatus: 'installing', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' }] }))
    expect(document.activeElement).toBe(host.querySelector('[data-host-open="ssh-homelab"]'))

    // The failure arrives first, then the restore push removes the row.
    await act(async () => { failInstall?.() })
    expect(failures.at(-1)?.message).toBe('Remote helper setup failed.')
    expect(failures.at(-1)?.detail).toMatch(/Check the SSH connection and try again\.$/)
    act(() => useAppStore.setState({ executionHosts: [local] }))
    expect(document.activeElement).toBe(host.querySelector('input[aria-label="SSH config alias"]'))

    act(() => root.unmount())
    host.remove()
  })

  it('adds the SSH connection hint only to SSH-stage failures', async () => {
    const refusal = '“Homelab notes” has a turn in progress on this host. Stop it or let it finish, then update the helper. (chat-process)'
    let failureCode = 409
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const parsed = JSON.parse(request) as { action: string; payload: { id: string; label: string; sshAlias: string } }
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({
          host: { id: parsed.payload.id, label: parsed.payload.label, transport: 'ssh', sshAlias: parsed.payload.sshAlias, runnerStatus: 'ready', runnerVersion: '5.0.0', platform: 'linux', architecture: 'x64', lastSeenAt: '' },
          preview: '1. Check remote platform',
        }))
        return
      }
      onFailure(failureCode, failureCode === 409 ? refusal : 'ssh: connect to host homelab port 22: Connection refused')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    const alias = host.querySelector('input[aria-label="SSH config alias"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(alias, 'homelab')
      alias.dispatchEvent(new Event('input', { bubbles: true }))
    })
    await act(async () => {
      Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Preview setup'))?.click()
    })
    await act(async () => {
      Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click()
    })

    await act(async () => {})
    expect(failures.at(-1)?.message).toBe('Remote helper setup failed.')
    expect(failures.at(-1)?.detail).toBe(refusal)

    failureCode = 502
    await act(async () => {
      Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Preview setup'))?.click()
    })
    await act(async () => {
      Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click()
    })
    await act(async () => {})
    expect(failures.at(-1)?.detail).toBe('ssh: connect to host homelab port 22: Connection refused. Check the SSH connection and try again.')

    act(() => root.unmount())
    host.remove()
  })

  it('installs into a validated custom folder selected in the setup modal', async () => {
    let installPayload: Record<string, unknown> | null = null
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({
          host: { ...parsed.payload, transport: 'ssh', runnerStatus: 'uninstalled', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
          preview: 'Install UAM runner 4.5.7 at the recommended location\n1. Check remote platform',
        }))
        return
      }
      installPayload = parsed.payload
      onSuccess('{}')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    const alias = host.querySelector('input[aria-label="SSH config alias"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(alias, 'ai-desktop')
      alias.dispatchEvent(new Event('input', { bubbles: true }))
      Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Preview setup'))?.click()
    })
    const customChoice = Array.from(document.body.querySelectorAll<HTMLButtonElement>('button[aria-pressed]')).find((button) => button.textContent === 'Custom folder')!
    act(() => customChoice.click())
    const directory = document.body.querySelector('input[aria-label="Remote helper folder"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(directory, 'helpers/uam')
      directory.dispatchEvent(new Event('input', { bubbles: true }))
    })
    expect(document.body.textContent).toContain(`~/helpers/uam/${packageVersion}`)
    await act(async () => {
      Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install'))?.click()
    })
    expect(installPayload).toMatchObject({ runnerDirectory: 'helpers/uam' })

    act(() => root.unmount())
    host.remove()
  })

  it('blocks a custom helper folder that escapes the remote home directory', async () => {
    const actions: string[] = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      actions.push(parsed.action)
      if (parsed.action === 'previewRemoteHost') {
        onSuccess(JSON.stringify({
          host: { ...parsed.payload, transport: 'ssh', runnerStatus: 'uninstalled', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
          preview: '1. Check remote platform',
        }))
        return
      }
      onSuccess('{}')
    }
    const { host, root } = renderModal()
    openRemoteHostsSection(host)
    const alias = host.querySelector('input[aria-label="SSH config alias"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(alias, 'ai-desktop')
      alias.dispatchEvent(new Event('input', { bubbles: true }))
      Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Preview setup'))?.click()
    })
    act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button[aria-pressed]')).find((button) => button.textContent === 'Custom folder')!.click())
    const directory = document.body.querySelector('input[aria-label="Remote helper folder"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(directory, '../outside')
      directory.dispatchEvent(new Event('input', { bubbles: true }))
    })
    act(() => {
      directory.select()
      directory.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })
    const install = Array.from(document.body.querySelectorAll('button')).find((button) => button.textContent?.includes('Connect and install')) as HTMLButtonElement
    expect(install.disabled).toBe(true)
		expect(directory.value).toBe('../outside')
    expect(directory.closest('label')).toBeNull()
    expect(directory.selectionStart).toBe(0)
    expect(directory.selectionEnd).toBe('../outside'.length)
		expect(document.body.textContent).toContain('Remove the .. segment; the helper must stay under the remote home directory.')
    expect(actions.filter(action => action !== 'getProviderMcpStatus')).toEqual(['previewRemoteHost'])

    act(() => root.unmount())
    host.remove()
  })

  it('does not claim a helper was installed when removing a failed remote host', async () => {
    useAppStore.setState({
      executionHosts: [
        { id: 'local', label: 'This computer', transport: 'local', sshAlias: '', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
        { id: 'ssh-colima', label: 'Colima', transport: 'ssh', sshAlias: 'colima', runnerStatus: 'error', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' },
      ],
    })
    window.cefQuery = ({ onSuccess }) => onSuccess('{}')
    const { host, root } = renderModal()
    openRemoteHostsSection(host)

    const remove = host.querySelector('button[aria-label="Remove Colima"]') as HTMLButtonElement
    await act(async () => { remove.click() })
    await act(async () => { Array.from(document.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Remove host')!.click() })

    expect(failures.at(-1)?.message).toBe('Colima was removed from UAM.')
    expect(failures.at(-1)?.detail).toBe('Helper files on that machine were left untouched.')
    expect(host.textContent).not.toContain('The remote helper was left installed.')

    act(() => root.unmount())
    host.remove()
  })

  it.each([false, true])('saves the chosen Linux CLI elevation setting: %s', async (enabled) => {
    useAppStore.setState({ executionHosts: [{ id: 'fixture-host', label: 'Fixture host', transport: 'ssh', sshAlias: 'fixture-host', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '', cliUpdatesAsAdmin: !enabled }] })
    const requests: Array<{ action: string; payload: Record<string, unknown> }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      requests.push(JSON.parse(request))
      onSuccess('{}')
    }
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host, 'Fixture host')
      const checkbox = host.querySelector<HTMLInputElement>('[name="cliUpdatesAsAdmin"]')!
      expect(checkbox.checked).toBe(!enabled)
      await act(async () => { checkbox.click() })
      const button = Array.from(checkbox.form!.querySelectorAll('button')).find(candidate => candidate.type === 'submit')!
      await act(async () => { button.click() })
      expect(requests.find(request => request.action === 'saveRemoteHostOptions')?.payload.cliUpdatesAsAdmin).toBe(enabled)
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it.each(['default submitter', 'Check file'] as const)('owns remote host options actions for %s', async (interaction) => {
    useAppStore.setState({
      executionHosts: [{ id: 'fixture-host', label: 'Fixture host', transport: 'ssh', sshAlias: 'fixture-host', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '', instructionFile: '/tmp/AGENTS.md' }],
    })
    const requests: Array<{ action: string; payload: Record<string, unknown> }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      requests.push(parsed)
      onSuccess(JSON.stringify(parsed.action === 'checkRemoteHostInstruction' ? { bytes: 12 } : {}))
    }
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host, 'Fixture host')
      const input = host.querySelector<HTMLInputElement>('[aria-label="Instruction file on Fixture host"]')!
      setNativeInputValue(input, '/tmp/new-instructions.md')
      const form = input.form!
      requests.length = 0
      const buttons = Array.from(form.querySelectorAll('button'))
      // jsdom lacks implicit Enter submission; Chromium separately verifies this default-submitter journey.
      const button = interaction === 'default submitter'
        ? buttons.find((candidate) => candidate.type === 'submit')
        : buttons.find((candidate) => candidate.textContent === 'Check file')
      expect(button).toBeTruthy()
      await act(async () => { button!.click() })
      const actions = requests.filter((request) => ['saveRemoteHostOptions', 'checkRemoteHostInstruction'].includes(request.action)).map(({ action, payload }) => ({ action, payload }))
      expect(actions).toEqual([{
        action: interaction === 'default submitter' ? 'saveRemoteHostOptions' : 'checkRemoteHostInstruction',
        payload: interaction === 'default submitter'
          ? { id: 'fixture-host', instructionFile: '/tmp/new-instructions.md', startupEnabled: false, cliUpdatesAsAdmin: false }
          : { id: 'fixture-host', instructionFile: '/tmp/new-instructions.md' },
      }])
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('saves inline host instructions only when they change, and can switch back to the instruction file', async () => {
    const host = { id: 'fixture-host', label: 'Fixture host', transport: 'ssh', sshAlias: 'fixture-host', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '', instructionFile: '/tmp/AGENTS.md' }
    useAppStore.setState({ executionHosts: [{ ...host, instructionText: null }] })
    const requests: Array<{ action: string; payload: Record<string, unknown> }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      requests.push(parsed)
      onSuccess(JSON.stringify({}))
    }
    const setTextareaValue = (element: HTMLTextAreaElement, value: string) => {
      Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype, 'value')!.set!.call(element, value)
      element.dispatchEvent(new Event('input', { bubbles: true }))
    }
    const { host: container, root } = renderModal()
    try {
      openRemoteHostsSection(container, 'Fixture host')
      const area = container.querySelector<HTMLTextAreaElement>('textarea[aria-label="Host instructions on Fixture host"]')!
      const saveButton = () => area.form!.querySelector<HTMLButtonElement>('button[type="submit"]')!
      expect(saveButton().disabled).toBe(true)
      // Typing then clearing on a legacy host must not count as a change.
      await act(async () => setTextareaValue(area, 'x'))
      expect(saveButton().disabled).toBe(false)
      await act(async () => setTextareaValue(area, ''))
      expect(saveButton().disabled).toBe(true)
      await act(async () => setTextareaValue(area, 'Be terse.'))
      requests.length = 0
      await act(async () => { saveButton().click() })
      expect(requests.find((request) => request.action === 'saveRemoteHostOptions')?.payload).toEqual({
        id: 'fixture-host', instructionFile: '/tmp/AGENTS.md', instructionText: 'Be terse.', startupEnabled: false, cliUpdatesAsAdmin: false,
      })
    } finally {
      act(() => root.unmount())
      container.remove()
    }
  })

  it('sends null when a host with inline instructions goes back to the instruction file', async () => {
    useAppStore.setState({
      executionHosts: [{ id: 'fixture-host', label: 'Fixture host', transport: 'ssh', sshAlias: 'fixture-host', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '', instructionFile: '/tmp/AGENTS.md', instructionText: 'Be terse.' }],
    })
    const requests: Array<{ action: string; payload: Record<string, unknown> }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      requests.push(JSON.parse(request) as { action: string; payload: Record<string, unknown> })
      onSuccess(JSON.stringify({}))
    }
    const { host: container, root } = renderModal()
    try {
      openRemoteHostsSection(container, 'Fixture host')
      const area = container.querySelector<HTMLTextAreaElement>('textarea[aria-label="Host instructions on Fixture host"]')!
      expect(area.value).toBe('Be terse.')
      await act(async () => Array.from(container.querySelectorAll('button')).find((button) => button.textContent === 'Use instruction file instead')!.click())
      requests.length = 0
      await act(async () => area.form!.querySelector<HTMLButtonElement>('button[type="submit"]')!.click())
      expect(requests.find((request) => request.action === 'saveRemoteHostOptions')?.payload.instructionText).toBeNull()
    } finally {
      act(() => root.unmount())
      container.remove()
    }
  })

  it.each([
    { applied: undefined, error: undefined, expected: 'Currently off' },
    { applied: 'enabled', error: undefined, expected: 'Starts automatically' },
    { applied: 'disabled', error: undefined, expected: "Doesn't start automatically" },
    { applied: 'pending', error: undefined, expected: 'Applying…' },
    { applied: 'failed', error: 'systemd user session unavailable', expected: "Couldn't apply: systemd user session unavailable" },
  ] as const)('shows applied startup state $applied while the switch keeps the saved preference', ({ applied, error, expected }) => {
    useAppStore.setState({
      executionHosts: [{ id: 'fixture-host', label: 'Fixture host', transport: 'ssh', sshAlias: 'fixture-host', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '', startupEnabled: true, runnerStartupApplied: applied, runnerStartupError: error }],
    })
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host, 'Fixture host')
      expect(host.textContent).toContain(expected)
      expect(host.querySelector<HTMLInputElement>('[name="startupEnabled"]')?.checked).toBe(true)
      // Saved is on, so only states that are not "enabled" differ from it.
      expect(host.textContent?.includes("doesn't match what is applied")).toBe(applied === 'failed' || applied === 'disabled')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  function setNativeInputValue(input: HTMLInputElement, value: string) {
    const setter = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!
    act(() => {
      setter.call(input, value)
      input.dispatchEvent(new Event('input', { bubbles: true }))
    })
  }

  it('enables host options save only for valid changes and keeps other hosts usable while one saves', async () => {
    const twoHosts = [
      { id: 'host-a', label: 'Host A', transport: 'ssh', sshAlias: 'host-a', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '', instructionFile: '/tmp/AGENTS.md' },
      { id: 'host-b', label: 'Host B', transport: 'ssh', sshAlias: 'host-b', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '', instructionFile: '' },
    ]
    useAppStore.setState({ executionHosts: twoHosts as never })
    const requests: Array<{ action: string; payload: Record<string, unknown>; respond: () => void }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      requests.push({ ...parsed, respond: () => onSuccess(JSON.stringify({})) })
    }
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host, 'Host A')
      const saveA = () => Array.from(host.querySelector<HTMLInputElement>('[aria-label="Instruction file on Host A"]')!.form!.querySelectorAll('button')).find(b => b.type === 'submit') as HTMLButtonElement
      const inputA = host.querySelector<HTMLInputElement>('[aria-label="Instruction file on Host A"]')!
      expect(saveA().disabled).toBe(true)

      setNativeInputValue(inputA, 'relative/AGENTS.md')
      expect(saveA().disabled).toBe(true)
      expect(host.querySelector('[role="alert"]')?.textContent).toContain('absolute path')

      setNativeInputValue(inputA, '/tmp/new-AGENTS.md')
      expect(saveA().disabled).toBe(false)

      await act(async () => { saveA().click() })
      expect(requests.find(r => r.action === 'saveRemoteHostOptions')?.payload.id).toBe('host-a')
      // Only Host A shows progress and is disabled; Host B's controls stay usable.
      expect(host.querySelector('[role="progressbar"][aria-label="Remote host task running on Host A"][aria-busy="true"]')).toBeTruthy()
      expect(host.querySelector('[role="progressbar"][aria-label="Remote host task running on Host B"]')).toBeNull()
      expect(saveA().disabled).toBe(true)
      // Back waits for the save; the list then shows a task on one host without blocking the other.
      expect(Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Back to hosts')!.disabled).toBe(true)
      await act(async () => { requests.find(r => r.action === 'saveRemoteHostOptions')!.respond() })
      act(() => Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Back to hosts')!.click())
      act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Discard changes')!.click())
      await act(async () => { host.querySelector<HTMLButtonElement>('button[aria-label="Reinstall helper on Host A"]')!.click() })
      expect(host.querySelector('[role="group"][aria-label="Remote host task running on Host A"][aria-busy="true"]')).toBeTruthy()
      const reinstallB = host.querySelector<HTMLButtonElement>('button[aria-label="Reinstall helper on Host B"]')!
      expect(reinstallB.disabled).toBe(false)
      expect(host.querySelector<HTMLButtonElement>('button[aria-label="Reinstall helper on Host A"]')!.disabled).toBe(true)
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('keeps an unsaved host option draft open through a busy toggle', async () => {
    const hosts = [
      { id: 'host-a', label: 'Host A', transport: 'ssh', sshAlias: 'host-a', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: 'arm64', lastSeenAt: '', instructionFile: '/tmp/AGENTS.md' },
    ]
    useAppStore.setState({ executionHosts: hosts as never })
    const requests: Array<{ action: string; payload: Record<string, unknown>; respond: () => void }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      requests.push({ ...parsed, respond: () => onSuccess(JSON.stringify({})) })
    }
    const { host, root } = renderModal()
    try {
      openRemoteHostsSection(host, 'Host A')
      const inputA = () => host.querySelector<HTMLInputElement>('[aria-label="Instruction file on Host A"]')!
      const saveA = () => Array.from(inputA().form!.querySelectorAll('button')).find(b => b.type === 'submit') as HTMLButtonElement
      setNativeInputValue(inputA(), '/tmp/draft-AGENTS.md')

      await act(async () => { saveA().click() })
      expect(host.querySelector('[role="progressbar"][aria-label="Remote host task running on Host A"][aria-busy="true"]')).toBeTruthy()
      expect(inputA().value).toBe('/tmp/draft-AGENTS.md')

      await act(async () => { requests.find(r => r.action === 'saveRemoteHostOptions')!.respond() })
      expect(host.querySelector('[role="progressbar"]')).toBeNull()
      expect(inputA().value).toBe('/tmp/draft-AGENTS.md')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  function openMemorySettingsSection(host: HTMLElement) {
    const memorySectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Memory settings')
    )
    expect(memorySectionButton).toBeTruthy()

    act(() => {
      memorySectionButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })
  }

  function openChatDataSection(host: HTMLElement) {
    const sectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Chat data')
    )
    expect(sectionButton).toBeTruthy()
    act(() => sectionButton?.dispatchEvent(new MouseEvent('click', { bubbles: true })))
  }

  function openAgentsSection(host: HTMLElement) {
    const sectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Agents')
    )
    expect(sectionButton).toBeTruthy()
    act(() => sectionButton?.dispatchEvent(new MouseEvent('click', { bubbles: true })))
  }

  it('persists the shortcut and exact ordered agent favorites', () => {
	const { host, root } = renderModal()
	openAgentsSection(host)
	expect(host.querySelector('[aria-label="Source provider"]')).toBeTruthy()

    const moveReviewerUp = host.querySelector('button[aria-label="Move reviewer up"]') as HTMLButtonElement
    act(() => moveReviewerUp.click())
    expect(useAppStore.getState().setUamAgentPreferences).toHaveBeenCalledWith({
      favoriteUamAgentIds: ['reviewer', 'writer'],
      uamAgentCycleShortcut: 'shift+tab',
    })

    const shortcut = host.querySelector('button[aria-label="Agent cycle shortcut"]') as HTMLButtonElement
    act(() => shortcut.click())
    const controlShortcut = Array.from(document.body.querySelectorAll('[role="option"]'))
      .find((option) => option.textContent?.includes('Ctrl+Shift+Tab')) as HTMLButtonElement
    act(() => controlShortcut.click())
    expect(useAppStore.getState().setUamAgentPreferences).toHaveBeenCalledWith({
      favoriteUamAgentIds: ['writer', 'reviewer'],
      uamAgentCycleShortcut: 'control+shift+tab',
    })

    act(() => root.unmount())
    host.remove()
  })

  it('offers agent discovery and a typed path without a capability flag', async () => {
    const { host, root } = renderModal()
    openAgentsSection(host)
    expect(Array.from(host.querySelectorAll('button')).some((button) => button.textContent === 'Find agents')).toBe(true)
    expect(host.textContent).toContain('Import from a provider')
    expect(host.querySelector('input[aria-label="Native agent Markdown file"]')).not.toBeNull()
    act(() => root.unmount())
    host.remove()
  })

  it('requires preview and acknowledgement before importing provider-only fields', async () => {
    const previewProviderAgentImport = vi.fn(() => Promise.resolve({
      providerId: 'opencode-cli',
      sourcePath: '/tmp/reviewer.md',
      suggestedId: 'reviewer-native',
      description: 'Reviews changes',
      mode: 'subagent',
      securityFields: [],
      ignoredFields: ['model'],
      error: '',
      supported: true,
    }))
    const importProviderAgent = vi.fn(() => Promise.resolve({ ok: true as const, id: 'reviewer-native', mode: 'subagent', scope: 'global' as const }))
    useAppStore.setState({ previewProviderAgentImport, importProviderAgent })
    const { host, root } = renderModal()
    openAgentsSection(host)

    const path = host.querySelector('input[aria-label="Native agent Markdown file"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(path, '/tmp/reviewer.md')
      path.dispatchEvent(new Event('input', { bubbles: true }))
    })
    const preview = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Preview') as HTMLButtonElement
    await act(async () => preview.click())
    await vi.waitFor(() => expect(host.querySelector('button[aria-busy="true"]')).toBeNull())

    expect(previewProviderAgentImport).toHaveBeenCalledWith('opencode-cli', '/tmp/reviewer.md', '')
    expect(host.textContent).toContain('Provider-only fields that will be omitted: model')
    const importButton = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Import agent') as HTMLButtonElement
    expect(importButton.disabled).toBe(true)

    const acknowledge = host.querySelector('input[aria-label="Acknowledge omitted provider fields"]') as HTMLInputElement
    act(() => acknowledge.click())
    expect(importButton.disabled).toBe(false)
    await act(async () => importButton.click())
    expect(importProviderAgent).toHaveBeenCalledWith(expect.objectContaining({
      chatId: 'chat-1',
      sourcePath: '/tmp/reviewer.md',
      canonicalId: 'reviewer-native',
      workspaceAccess: 'read',
      workspaceScope: false,
      acknowledgeIgnoredFields: true,
    }))

    act(() => root.unmount())
    host.remove()
  })

  const supportedPreview = {
    providerId: 'opencode-cli', sourcePath: '/tmp/reviewer.md', suggestedId: 'reviewer-native', description: 'Reviews changes',
    mode: 'subagent', securityFields: [], ignoredFields: [], error: '', supported: true,
  }
  const storeAgent = (id: string, scope: 'global' | 'workspace', mode = 'primary') =>
    ({ id, description: `${id} description`, mode, workspaceAccess: 'read', skills: [], delegates: [], instructions: 'Do it.', builtIn: false, scope })
  /** Answers agent-store listings with `agents`; other bridge calls succeed empty. */
  const mockAgentStore = (agents: ReturnType<typeof storeAgent>[]) => vi.spyOn(cefBridge, 'sendToCEF').mockImplementation(async (request) =>
    request.action === 'listAgentDefinitions'
      ? { ok: true, data: { agents, errors: [] } as never, requestId: 'test' }
      : { ok: true, data: {} as never, requestId: 'test' })
  /** Preview and Import stay busy until their bridge calls settle (the saved-agent listing included). */
  const importSettled = () => vi.waitFor(() => expect(document.body.querySelector('button[aria-busy="true"]')).toBeNull())
  const buttonNamed = (text: string) => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === text)
  async function previewSupportedAgent(host: HTMLElement, settle = true, preview = supportedPreview) {
    useAppStore.setState({ previewProviderAgentImport: vi.fn(async () => preview) })
    openAgentsSection(host)
    const path = host.querySelector('input[aria-label="Native agent Markdown file"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(path, '/tmp/reviewer.md')
      path.dispatchEvent(new Event('input', { bubbles: true }))
    })
    await act(async () => buttonNamed('Preview')!.click())
    if (settle) await importSettled()
  }

  it('installs for all workspaces by default, even with no workspace chat open', async () => {
    mockAgentStore([])
    const importProviderAgent = vi.fn(async () => ({ ok: true as const, id: 'reviewer-native', mode: 'subagent', scope: 'global' as const }))
    useAppStore.setState({ importProviderAgent, activeSessionId: null })
    const { host, root } = renderModal()
    await previewSupportedAgent(host)

    expect(host.querySelector('button[aria-label="Install scope"]')?.textContent).toContain('All workspaces')
    expect(host.textContent).not.toContain('Open a workspace chat to import into this workspace')
    await act(async () => buttonNamed('Import agent')!.click())
    expect(importProviderAgent).toHaveBeenCalledWith(expect.objectContaining({ chatId: '', workspaceScope: false }))
    expect(importProviderAgent.mock.calls[0]).not.toContainEqual(expect.objectContaining({ replaceExisting: true }))
    act(() => root.unmount())
    host.remove()
  })

  it.each([
    ['The imported OpenCode permission policy requires read access.', 'Agent reviewer-native was not imported. The imported OpenCode permission policy requires read access.'],
    ['', 'Agent reviewer-native was not imported. Try again.'],
  ])('shows the backend reason as one plain notice line (%j)', async (error, message) => {
    mockAgentStore([])
    useAppStore.setState({ importProviderAgent: vi.fn(async () => ({ ok: false as const, error })) })
    const { host, root } = renderModal()
    await previewSupportedAgent(host)
    await act(async () => buttonNamed('Import agent')!.click())

    expect(failures.at(-1)).toMatchObject({ message, detail: '' })
    expect(failures.at(-1)?.message).not.toContain('\n')
    expect(failures.map((failure) => failure.message)).not.toContain('Import failed.')
    // The draft stays for a retry; the user is not moved away from the failed import.
    expect(host.querySelector('input[aria-label="Imported UAM agent ID"]')).not.toBeNull()
    act(() => root.unmount())
    host.remove()
  })

  it('offers Replace for an existing agent and sends replaceExisting only after confirmation', async () => {
    const send = mockAgentStore([storeAgent('reviewer-native', 'global')])
    const importProviderAgent = vi.fn(async () => ({ ok: true as const, id: 'reviewer-native', mode: 'subagent', scope: 'global' as const }))
    useAppStore.setState({ importProviderAgent })
    const { host, root } = renderModal()
    await previewSupportedAgent(host)

    expect(send).toHaveBeenCalledWith({ action: 'listAgentDefinitions', payload: { chatId: 'chat-1' } })
    expect(host.textContent).toContain('An agent named reviewer-native already exists for all workspaces. Rename it or replace it.')
    expect(buttonNamed('Import agent')).toBeUndefined()
    await act(async () => buttonNamed('Replace agent…')!.click())
    expect(importProviderAgent).not.toHaveBeenCalled()
    expect(document.body.textContent).toContain('This overwrites the saved reviewer-native agent for all workspaces.')
    await act(async () => buttonNamed('Cancel')!.click())
    expect(importProviderAgent).not.toHaveBeenCalled()

    await act(async () => buttonNamed('Replace agent…')!.click())
    await act(async () => buttonNamed('Replace agent')!.click())
    expect(importProviderAgent).toHaveBeenCalledOnce()
    expect(importProviderAgent).toHaveBeenCalledWith(expect.objectContaining({ canonicalId: 'reviewer-native', workspaceScope: false, replaceExisting: true }))
    act(() => root.unmount())
    host.remove()
  })

  it('does not offer Replace when only the other scope has that agent', async () => {
    mockAgentStore([storeAgent('reviewer-native', 'workspace')])
    const { host, root } = renderModal()
    await previewSupportedAgent(host)
    expect(buttonNamed('Import agent')).toBeTruthy()
    expect(buttonNamed('Replace agent…')).toBeUndefined()
    act(() => root.unmount())
    host.remove()
  })

  it('opens Central setup on the imported agent and highlights it there', async () => {
    mockAgentStore([storeAgent('reviewer-native', 'global', 'subagent')])
    // The target is listed only after the import, so the first listing must not offer Replace.
    let imported = false
    vi.mocked(cefBridge.sendToCEF).mockImplementation(async (request) => request.action === 'listAgentDefinitions'
      ? { ok: true, data: { agents: imported ? [storeAgent('reviewer-native', 'global', 'subagent')] : [], errors: [] } as never, requestId: 'test' }
      : { ok: true, data: {} as never, requestId: 'test' })
    useAppStore.setState({ importProviderAgent: vi.fn(async () => { imported = true; return { ok: true as const, id: 'reviewer-native', mode: 'subagent', scope: 'global' as const } }) })
    HTMLElement.prototype.scrollIntoView = vi.fn()
    const { host, root } = renderModal()
    try {
      await previewSupportedAgent(host)
      await act(async () => buttonNamed('Import agent')!.click())
      await vi.waitFor(() => expect(host.querySelector('.uam-central-agent[data-highlighted="true"]')).not.toBeNull())

      expect(failures.at(-1)).toMatchObject({ message: 'Imported reviewer-native as a delegate-only agent for all workspaces.', tone: 'success' })
      const row = host.querySelector<HTMLElement>('.uam-central-agent[data-highlighted="true"]')
      expect(row?.textContent).toContain('reviewer-native')
      expect(row?.textContent).toContain('Delegate-only')
      expect(document.activeElement?.getAttribute('aria-label')).toBe('Edit reviewer-native')
    } finally {
      act(() => root.unmount())
      host.remove()
      delete (HTMLElement.prototype as Partial<HTMLElement>).scrollIntoView
    }
  })

  it('names what a replacement would change before overwriting a saved agent', async () => {
    mockAgentStore([{ ...storeAgent('reviewer-native', 'global'), skills: ['docs'], delegates: ['writer'] }])
    const { host, root } = renderModal()
    await previewSupportedAgent(host)
    act(() => (host.querySelector('button[aria-label="Workspace access"]') as HTMLButtonElement).click())
    act(() => (Array.from(document.body.querySelectorAll('[role="option"]')).find((option) => option.textContent?.startsWith('Read and write')) as HTMLButtonElement).click())
    await act(async () => buttonNamed('Replace agent…')!.click())

    const dialog = document.body.textContent ?? ''
    expect(dialog).toContain('It becomes delegate-only, so chats can no longer select it.')
    expect(dialog).toContain('It gains write access to the workspace.')
    expect(dialog).toContain('It loses its skill.')
    expect(dialog).toContain('It loses the agents it may delegate to.')
    act(() => root.unmount())
    host.remove()
  })

  it('names a lost delegation role and lost write access when replacing', async () => {
    mockAgentStore([{ ...storeAgent('reviewer-native', 'global', 'both'), workspaceAccess: 'write' }])
    const { host, root } = renderModal()
    await previewSupportedAgent(host, true, { ...supportedPreview, mode: 'primary' })
    await act(async () => buttonNamed('Replace agent…')!.click())
    const dialog = document.body.textContent ?? ''
    expect(dialog).toContain('It changes from being a chat agent that other agents can also use to being a chat agent only.')
    expect(dialog).toContain('It loses write access to the workspace.')
    expect(dialog).not.toContain('It loses its')
    act(() => root.unmount())
    host.remove()
  })

  it('keeps the import action busy until saved agents are listed', async () => {
    let answer!: (agents: ReturnType<typeof storeAgent>[]) => void
    vi.spyOn(cefBridge, 'sendToCEF').mockImplementation((request) => request.action === 'listAgentDefinitions'
      ? new Promise((resolve) => { answer = (agents) => resolve({ ok: true, data: { agents, errors: [] } as never, requestId: 'test' }) })
      : Promise.resolve({ ok: true, data: {} as never, requestId: 'test' }))
    const { host, root } = renderModal()
    await previewSupportedAgent(host, false)
    expect(buttonNamed('Import agent')?.disabled).toBe(true)
    await act(async () => answer([storeAgent('reviewer-native', 'global')]))
    expect(buttonNamed('Import agent')).toBeUndefined()
    expect(buttonNamed('Replace agent…')?.disabled).toBe(false)
    act(() => root.unmount())
    host.remove()
  })

  it('does not move a user who left the Agents page while the import was running', async () => {
    mockAgentStore([])
    let finish!: () => void
    useAppStore.setState({ importProviderAgent: vi.fn(() => new Promise((resolve) => {
      finish = () => resolve({ ok: true as const, id: 'reviewer-native', mode: 'subagent', scope: 'global' as const })
    })) })
    const { host, root } = renderModal()
    await previewSupportedAgent(host)
    await act(async () => buttonNamed('Import agent')!.click())
    openEditorsSection(host)
    await act(async () => { await new Promise((resolve) => setTimeout(resolve, 300)) })
    await act(async () => finish())
    await act(async () => { await new Promise((resolve) => setTimeout(resolve, 300)) })

    expect(failures.at(-1)).toMatchObject({ message: 'Imported reviewer-native as a delegate-only agent for all workspaces.' })
    expect(host.textContent).not.toContain('Agent store')
    expect(host.querySelector('.uam-central-agent')).toBeNull()
    act(() => root.unmount())
    host.remove()
  })

  it('keeps delegate-only agents out of the favourite agent choices', () => {
    useAppStore.setState({
      favoriteUamAgentIds: ['helper'],
      uamAgentsBySessionId: { 'chat-1': [
        { id: 'build', description: '', builtIn: true },
        { id: 'writer', description: 'Writes', builtIn: false },
        { id: 'helper', description: 'Helps', builtIn: false, delegateOnly: true },
      ] },
    })
    const { host, root } = renderModal()
    openAgentsSection(host)
    act(() => (host.querySelector('button[aria-label="Favourite agent"]') as HTMLButtonElement).click())
    const choices = Array.from(document.body.querySelectorAll('[role="option"]')).map((option) => option.textContent)
    expect(choices.some((choice) => choice?.startsWith('writer'))).toBe(true)
    expect(choices.some((choice) => choice?.startsWith('helper'))).toBe(false)
    expect(host.textContent).toContain("Delegate-only: chats can't select it")
    act(() => root.unmount())
    host.remove()
  })

  it.each(['path', 'provider'] as const)('ignores an obsolete agent preview after the %s changes', async (changedField) => {
    type Preview = Awaited<ReturnType<ReturnType<typeof useAppStore.getState>['previewProviderAgentImport']>>
    const pending: Array<(preview: Preview) => void> = []
    const previewProviderAgentImport = vi.fn(() => new Promise<Preview>(resolve => pending.push(resolve)))
    const importProviderAgent = vi.fn(async () => ({ ok: true as const, id: 'new-agent', mode: 'subagent', scope: 'global' as const }))
    useAppStore.setState({ previewProviderAgentImport, importProviderAgent })
    const { host, root } = renderModal()
    openAgentsSection(host)
    const path = host.querySelector('input[aria-label="Native agent Markdown file"]') as HTMLInputElement
    const setPath = (value: string) => act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(path, value)
      path.dispatchEvent(new Event('input', { bubbles: true }))
    })
    setPath('/tmp/old.md')
    const previewButton = () => Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Preview') as HTMLButtonElement
    act(() => previewButton().click())
    if (changedField === 'path') setPath('/tmp/new.md')
    else {
      act(() => (host.querySelector('button[aria-label="Source provider"]') as HTMLButtonElement).click())
      const option = Array.from(document.body.querySelectorAll('[role="option"]')).find(item => item.textContent === 'GitHub Copilot CLI') as HTMLButtonElement
      act(() => option.click())
    }
    expect(previewButton().disabled).toBe(false)
    act(() => previewButton().click())
    const preview = { providerId: 'opencode-cli', sourcePath: '/tmp/old.md', suggestedId: 'old-agent', description: '', mode: 'subagent', securityFields: [], ignoredFields: [], error: '', supported: true }
    await act(async () => pending[0](preview))
    expect(host.querySelector('input[aria-label="Imported UAM agent ID"]')).toBeNull()
    expect(previewButton().disabled).toBe(true)

    await act(async () => pending[1]({
      ...preview, suggestedId: 'new-agent',
      providerId: changedField === 'provider' ? 'copilot-cli' : 'opencode-cli',
      sourcePath: changedField === 'path' ? '/tmp/new.md' : '/tmp/old.md',
    }))
    await vi.waitFor(() => expect(host.querySelector('button[aria-busy="true"]')).toBeNull())
    const importButton = Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Import agent') as HTMLButtonElement
    await act(async () => importButton.click())
    expect(importProviderAgent).toHaveBeenCalledWith(expect.objectContaining({
      canonicalId: 'new-agent',
      providerId: changedField === 'provider' ? 'copilot-cli' : 'opencode-cli',
      sourcePath: changedField === 'path' ? '/tmp/new.md' : '/tmp/old.md',
    }))
    act(() => root.unmount())
    host.remove()
  })




  it('finds native agents, previews a JSON entry and keeps a read-only source read-only', async () => {
    const discoverProviderAgents = vi.fn(async () => ({
      candidates: [
        { providerId: 'opencode-cli', id: 'reviewer', description: 'Reviews code', sourcePath: '/home/me/.config/opencode/opencode.jsonc', sourceEntry: 'reviewer', scope: 'global' as const, alreadyImported: false },
        { providerId: 'opencode-cli', id: 'builder', description: 'Builds', sourcePath: '/work/.opencode/agents/builder.md', sourceEntry: '', scope: 'workspace' as const, alreadyImported: true },
      ],
      searched: [], errors: ['/home/me/.config/opencode/agent/big.md: skipped because it is linked, empty, unreadable or larger than 256 KiB.'], unsupported: '',
    }))
    const previewProviderAgentImport = vi.fn(async () => ({
      providerId: 'opencode-cli', sourcePath: '/home/me/.config/opencode/opencode.jsonc', sourceEntry: 'reviewer', suggestedId: 'reviewer',
      description: 'Reviews code', mode: 'subagent', securityFields: [], ignoredFields: [], error: '', supported: true,
      notes: ['tools: enabled tools become ask and disabled tools become deny.', 'Workspace access: read only, because tools.edit is deny.'],
      providerBound: true, maxWorkspaceAccess: 'read' as const, suggestedWorkspaceAccess: 'read' as const,
    }))
    const importProviderAgent = vi.fn(async () => ({ ok: false as const, error: 'id: an agent named reviewer already exists.' }))
    useAppStore.setState({ discoverProviderAgents, previewProviderAgentImport, importProviderAgent })
    const { host, root } = renderModal()
    openAgentsSection(host)
    const findButton = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Find agents') as HTMLButtonElement
    await act(async () => findButton.click())
    expect(discoverProviderAgents).toHaveBeenCalledWith('opencode-cli', 'chat-1')
    expect(host.textContent).toContain('2 found')
    expect(host.textContent).toContain('Some agent files were skipped')

    act(() => (host.querySelector('button[aria-label="Native agent"]') as HTMLButtonElement).click())
    const options = Array.from(document.body.querySelectorAll('[role="option"]'))
    expect(options.map((option) => option.textContent)).toEqual(expect.arrayContaining([expect.stringContaining('builder (imported)')]))
    const reviewer = options.find((option) => option.textContent?.includes('reviewer')) as HTMLButtonElement
    await act(async () => reviewer.click())
    await vi.waitFor(() => expect(host.querySelector('button[aria-busy="true"]')).toBeNull())
    expect(previewProviderAgentImport).toHaveBeenCalledWith('opencode-cli', '/home/me/.config/opencode/opencode.jsonc', 'reviewer')
    expect(host.textContent).toContain('How this agent maps')
    expect(host.textContent).toContain('Workspace access: read only, because tools.edit is deny.')

    act(() => (host.querySelector('button[aria-label="Workspace access"]') as HTMLButtonElement).click())
    const write = Array.from(document.body.querySelectorAll('[role="option"]')).find((option) => option.textContent?.includes('Read and write')) as HTMLElement
    expect(write.getAttribute('aria-disabled') === 'true' || (write as HTMLButtonElement).disabled).toBe(true)
    act(() => document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))

    const importButton = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Import agent') as HTMLButtonElement
    await act(async () => importButton.click())
    expect(importProviderAgent).toHaveBeenCalledWith(expect.objectContaining({
      sourcePath: '/home/me/.config/opencode/opencode.jsonc', sourceEntry: 'reviewer', workspaceAccess: 'read',
    }))
    expect(failures.at(-1)?.message).toBe('Agent reviewer was not imported. id: an agent named reviewer already exists.')
    act(() => root.unmount())
    host.remove()
  })

  it('previews a newly picked agent even while an earlier preview is still loading', async () => {
    type Preview = Awaited<ReturnType<ReturnType<typeof useAppStore.getState>['previewProviderAgentImport']>>
    const discoverProviderAgents = vi.fn(async () => ({
      candidates: [
        { providerId: 'opencode-cli', id: 'first', description: '', sourcePath: '/a/first.md', sourceEntry: '', scope: 'global' as const, alreadyImported: false },
        { providerId: 'opencode-cli', id: 'second', description: '', sourcePath: '/a/second.md', sourceEntry: '', scope: 'global' as const, alreadyImported: false },
      ],
      searched: [], errors: [], unsupported: '',
    }))
    const pending: Array<(preview: Preview) => void> = []
    const previewProviderAgentImport = vi.fn(() => new Promise<Preview>(resolve => pending.push(resolve)))
    useAppStore.setState({ discoverProviderAgents, previewProviderAgentImport })
    const { host, root } = renderModal()
    openAgentsSection(host)
    await act(async () => (Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Find agents') as HTMLButtonElement).click())
    const pick = async (name: string) => {
      act(() => (host.querySelector('button[aria-label="Native agent"]') as HTMLButtonElement).click())
      await act(async () => (Array.from(document.body.querySelectorAll('[role="option"]')).find((option) => option.textContent?.startsWith(name)) as HTMLButtonElement).click())
    }
    await pick('first')
    await pick('second')
    expect(previewProviderAgentImport).toHaveBeenCalledTimes(2)
    expect(previewProviderAgentImport).toHaveBeenLastCalledWith('opencode-cli', '/a/second.md', '')
    act(() => root.unmount())
    host.remove()
  })

  it('suggests write access only when the source grants edits, and a typed path clears the JSON entry', async () => {
    const discoverProviderAgents = vi.fn(async () => ({
      candidates: [{ providerId: 'opencode-cli', id: 'writer', description: '', sourcePath: '/cfg/opencode.json', sourceEntry: 'writer', scope: 'global' as const, alreadyImported: false }],
      searched: [], errors: [], unsupported: '',
    }))
    const previewProviderAgentImport = vi.fn(async (_provider: string, sourcePath: string, sourceEntry?: string) => ({
      providerId: 'opencode-cli', sourcePath, sourceEntry, suggestedId: 'writer', description: 'Writes', mode: 'both', securityFields: [], ignoredFields: [],
      error: '', supported: true, notes: [], maxWorkspaceAccess: 'write' as const, suggestedWorkspaceAccess: 'write' as const,
    }))
    useAppStore.setState({ discoverProviderAgents, previewProviderAgentImport })
    const { host, root } = renderModal()
    openAgentsSection(host)
    await act(async () => (Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Find agents') as HTMLButtonElement).click())
    act(() => (host.querySelector('button[aria-label="Native agent"]') as HTMLButtonElement).click())
    await act(async () => (Array.from(document.body.querySelectorAll('[role="option"]')).find((option) => option.textContent?.includes('writer')) as HTMLButtonElement).click())
    expect(host.querySelector('button[aria-label="Workspace access"]')?.textContent).toContain('Read and write')

    const path = host.querySelector('input[aria-label="Native agent Markdown file"]') as HTMLInputElement
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(path, '/tmp/typed.md')
      path.dispatchEvent(new Event('input', { bubbles: true }))
    })
    await act(async () => (Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Preview') as HTMLButtonElement).click())
    expect(previewProviderAgentImport).toHaveBeenLastCalledWith('opencode-cli', '/tmp/typed.md', '')
    act(() => root.unmount())
    host.remove()
  })

  it('opens and switches sections without a forced animation or duplicate theme refresh', () => {
    const { host, root } = renderModal()
    const dialog = host.querySelector<HTMLElement>('[role="region"][aria-label="Settings"]')
    expect(dialog?.className).not.toContain('animate-slide-in')
    expect(dialog?.parentElement?.className).not.toContain('animate-fade-in')
    expect(useAppStore.getState().refreshCustomThemes).not.toHaveBeenCalled()

    openEditorsSection(host)
    expect(host.querySelector('.animate-fade-in')).toBeNull()

    act(() => root.unmount())
    host.remove()
  })

  function openMemoryStoreSection(host: HTMLElement) {
    const memoryStoreSectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Memory store')
    )
    expect(memoryStoreSectionButton).toBeTruthy()

    act(() => {
      memoryStoreSectionButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })
  }

  function openGoalLoopsSection(host: HTMLElement) {
    const button = Array.from(host.querySelectorAll('button')).find(
      (candidate) => candidate.textContent?.includes('Goal loops')
    )
    expect(button).toBeTruthy()
    act(() => button?.dispatchEvent(new MouseEvent('click', { bubbles: true })))
  }

  /** Opens the Skills folder menu, then picks one of its actions ("Choose folder…" or "Enter path…"). */
  async function folderAction(host: HTMLElement, option: string) {
    act(() => (host.querySelector('button[role="combobox"][aria-label="Change skills folder"]') as HTMLButtonElement).click())
    await act(async () => {
      Array.from(document.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((item) => item.textContent === option)!.click()
      await Promise.resolve()
      await Promise.resolve()
    })
  }

  function openMarkdownStoreSection(host: HTMLElement) {
    const button = Array.from(host.querySelectorAll('button')).find(
      (candidate) => candidate.textContent?.includes('Skills')
    )
    expect(button).toBeTruthy()
    act(() => button?.dispatchEvent(new MouseEvent('click', { bubbles: true })))
  }

  it('finds settings by control terms without changing pages and clears empty results', () => {
    const { host, root } = renderModal()
    const sectionCount = host.querySelectorAll('nav button').length
    const field = host.querySelector<HTMLInputElement>('[aria-label="Search settings"]')!
    const search = (value: string) => act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(field, value)
      field.dispatchEvent(new Event('input', {bubbles:true}))
    })
    search('  ReCoMmEnDeD  ')
    expect(Array.from(host.querySelectorAll('nav button')).map(button => button.getAttribute('aria-label'))).toEqual(['Gemini', 'Codex', 'Claude', 'OpenCode', 'Copilot', 'Antigravity'])
    expect(host.querySelector('h2')?.textContent).toBe('Providers')
    expect(host.querySelector('nav [aria-pressed="true"]')).toBeNull()
    expect(host.querySelectorAll('h2')[1]?.textContent).toBe('Appearance')
    search('extensions')
    expect(Array.from(host.querySelectorAll('nav button')).map(button => button.getAttribute('aria-label'))).toEqual(['Editors'])
    search('no-such-setting')
    expect(host.textContent).toContain('No settings found.')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Clear settings search"]')!.click())
    expect(host.querySelectorAll('nav button')).toHaveLength(sectionCount)
    act(() => root.unmount())
    host.remove()
  })

  it('offers Back to chats in the Settings page header', () => {
    const { host, root } = renderModal()
    const closeButton = host.querySelector('button[aria-label="Back to chats"]') as HTMLButtonElement

    expect(closeButton).toBeTruthy()
    expect(closeButton.textContent).toBe('Back to chats')
    expect(host.querySelector('[aria-modal="true"]')).toBeNull()
    expect(host.querySelector('h1')?.textContent).toBe('Settings')
    expect(Array.from(host.querySelectorAll('nav h2')).map(heading => heading.textContent)).toEqual(['General', 'Providers', 'Connections', 'Agent preferences', 'Security', 'Workspace', 'App'])
    const tab = new KeyboardEvent('keydown', {key: 'Tab', bubbles: true, cancelable: true})
    act(() => closeButton.dispatchEvent(tab))
    expect(tab.defaultPrevented).toBe(false)

    act(() => root.unmount())
    host.remove()
  })


  it('includes units on memory numeric settings', () => {
    const { host, root } = renderModal()
    openMemorySettingsSection(host)

    expect(host.textContent).toContain('Idle delay')
    expect(host.textContent).toContain('Recall budget')
    // The unit lives inside the field, not in the row title.
    expect(host.querySelector('[aria-label="Idle delay (seconds)"]')?.closest('.relative')?.textContent).toContain('seconds')
    expect(host.querySelector('[aria-label="Recall budget (bytes)"]')?.closest('.relative')?.textContent).toContain('bytes')

    act(() => root.unmount())
    host.remove()
  })

  it('opens the manual memory scan chooser from Memory settings', () => {
    const openMemoryScanModal = vi.fn(async () => true)
    const original = useAppStore.getState().openMemoryScanModal
    useAppStore.setState({ openMemoryScanModal })
    const { host, root } = renderModal()
    try {
      openMemorySettingsSection(host)
      const scan = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Scan chats')
      expect(scan?.disabled).toBe(false)
      act(() => scan!.click())
      expect(openMemoryScanModal).toHaveBeenCalledTimes(1)
    } finally { useAppStore.setState({ openMemoryScanModal: original }); act(() => root.unmount()); host.remove() }
  })

  it('shows a matching local alpha version in About without changing the release version', () => {
    const previous = useAppStore.getState()
    useAppStore.setState({ appVersion: 'V4.11.0', uiBuildId: '4.11.0-alpha-1-Darwin-20261002T220000Z' })
    const { host, root } = renderModal()
    act(() => (host.querySelector('button[aria-label="About"]') as HTMLButtonElement).click())
    expect(host.textContent).toContain('V4.11.0-alpha-1')
    expect(useAppStore.getState().appVersion).toBe('V4.11.0')
    act(() => useAppStore.setState({ uiBuildId: '4.9.0-alpha-18-Darwin-20261002T220000Z' }))
    expect(host.textContent).not.toContain('alpha-18')
    expect(host.textContent).toContain('V4.11.0')
    act(() => useAppStore.setState({ uiBuildId: '4.11.0-Darwin-20261002T220000Z' }))
    expect(host.textContent).not.toContain('alpha-')
    act(() => root.unmount())
    host.remove()
    useAppStore.setState({ appVersion: previous.appVersion, uiBuildId: previous.uiBuildId })
  })

  it('opens the getting started guide from About and follows its page links', () => {
    useAppStore.setState({ requestedSettingsSection: 'permission-rules', gettingStartedView: 'auto' })
    const scrolled: Array<string | null> = []
    HTMLElement.prototype.scrollIntoView = function (this: HTMLElement) { scrolled.push(this.getAttribute('aria-label')) }
    const { host, root } = renderModal()
    const active = () => host.querySelector('.uam-settings-nav-item[data-active="true"]')?.getAttribute('aria-label')
    // A link opens Settings on its page, then is used up.
    expect(active()).toBe('Permission rules')
    expect(useAppStore.getState().requestedSettingsSection).toBeNull()
    act(() => (host.querySelector('button[aria-label="About"]') as HTMLButtonElement).click())
    act(() => Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Open guide')!.click())
    expect(useAppStore.getState().gettingStartedView).toBe('open')
    // A link used while Settings is open moves it there.
    act(() => useAppStore.getState().openSettingsSection('agents'))
    expect(active()).toBe('Agents')
    expect(useAppStore.getState().requestedSettingsSection).toBeNull()
    // The page list keeps the selected page on screen.
    expect(scrolled).toEqual(['Permission rules', 'About', 'Agents'])
    delete (HTMLElement.prototype as Partial<HTMLElement>).scrollIntoView
    act(() => root.unmount())
    host.remove()
    useAppStore.setState({ gettingStartedView: 'auto' })
  })

  it('does not render native selects in settings', () => {
    const { host, root } = renderModal()

    expect(Array.from(host.querySelectorAll('select')).filter(select => !select.id.startsWith('typography-'))).toHaveLength(0)
    expect(host.textContent).toContain('Appearance')
    expect(host.textContent).toContain('Overview')
    expect(host.textContent).toContain('Memory settings')
    expect(host.textContent).toContain('Memory store')
    expect(host.textContent).toContain('About')
    expect(host.textContent).toContain('Theme')
    expect(host.textContent).not.toContain('Gemini chats')

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('marks the active settings page with a selection dash inside the nav', () => {
    const { host, root } = renderModal()
    const indicator = host.querySelector<HTMLElement>('nav .uam-settings-nav__indicator')
    expect(indicator).toBeTruthy()
    expect(indicator?.style.transform).toContain('translateY(')
    expect(host.querySelector('nav [aria-label="Appearance"][data-active="true"]')).toBeTruthy()

    act(() => root.unmount())
    host.remove()
  })

  it('changes themes from the swatch grid', () => {
    const { host, root } = renderModal()
    const lightTile = host.querySelector('[role="radio"][aria-label="Light"]') as HTMLButtonElement | null
    expect(lightTile).toBeTruthy()

    act(() => lightTile?.click())

    expect(useAppStore.getState().setTheme).toHaveBeenCalledWith('light')

    act(() => root.unmount())
    host.remove()
  })

  it('asks before leaving Chat data with unsaved cleanup changes', () => {
    const { host, root } = renderModal()
    try {
      openChatDataSection(host)
      const cleanup = () => host.querySelector<HTMLInputElement>('input[aria-label="Remove unused worktrees and setup copies"]')
      expect(cleanup()).toBeTruthy()
      act(() => cleanup()!.click())
      openAgentsSection(host)
      expect(document.body.textContent).toContain('Unsaved cleanup settings')
      expect(cleanup()).toBeTruthy()
      const discard = Array.from(document.body.querySelectorAll<HTMLButtonElement>('[aria-label="Unsaved cleanup settings"] button')).find((button) => button.textContent === 'Discard')!
      act(() => discard.click())
      expect(cleanup()).toBeNull()
      expect(host.querySelector('[aria-label="Source provider"]')).toBeTruthy()
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('toggles sidebar provider icons and worktree paths independently', () => {
    const { host, root } = renderModal()
    const providerIcons = host.querySelector<HTMLInputElement>('input[aria-label="Show provider icons in sidebar"]')
    const worktreePath = host.querySelector<HTMLInputElement>('input[aria-label="Show worktree path in sidebar"]')

    expect(providerIcons?.checked).toBe(true)
    expect(worktreePath?.checked).toBe(true)

    act(() => providerIcons?.click())
    expect(useAppStore.getState().setSidebarSettings).toHaveBeenCalledWith({
      showProviderIconsInSidebar: false,
      showWorktreePathInSidebar: true,
    })

    act(() => worktreePath?.click())
    expect(useAppStore.getState().setSidebarSettings).toHaveBeenCalledWith({
      showProviderIconsInSidebar: true,
      showWorktreePathInSidebar: false,
    })

    act(() => root.unmount())
    host.remove()
  })

  it('toggles work presentation and its default expansion independently', () => {
    const { host, root } = renderModal()
    const compactWorking = host.querySelector<HTMLInputElement>('input[aria-label="Compact working"]')

    expect(compactWorking?.checked).toBe(false)

    act(() => compactWorking?.click())
    expect(useAppStore.getState().setWorkingDisplayMode).toHaveBeenCalledWith('compact')
    const expandWorkTraces = host.querySelector<HTMLInputElement>('input[aria-label="Expand work traces"]')
    expect(expandWorkTraces?.checked).toBe(true)
    act(() => expandWorkTraces?.click())
    expect(useAppStore.getState().setExpandWorkTraces).toHaveBeenCalledWith(false)
    const collapsibleWorkSections = host.querySelector<HTMLInputElement>('input[aria-label="Allow work sections to collapse"]')
    expect(collapsibleWorkSections?.checked).toBe(true)
    act(() => collapsibleWorkSections?.click())
    expect(useAppStore.getState().setCollapsibleWorkSections).toHaveBeenCalledWith(false)
    expect(useAppStore.getState().setSidebarSettings).not.toHaveBeenCalled()

    act(() => root.unmount())
    host.remove()
  })

  it('updates the goal loop iteration cap', () => {
    const { host, root } = renderModal()

    openGoalLoopsSection(host)
    const iterations = host.querySelector<HTMLButtonElement>('button[aria-label="Maximum goal loop iterations"]')
    const outputCeiling = host.querySelector<HTMLButtonElement>('button[aria-label="Provider turn output ceiling"]')
    expect(iterations?.textContent).toContain('200')
    expect(outputCeiling?.textContent).toContain('1 GiB')
    expect(host.querySelector('select[aria-label="Provider turn output ceiling"]')).toBeNull()
    expect(host.querySelector('input[type="number"]')).toBeNull()

    act(() => iterations?.click())
    const ninetyNine = Array.from(document.querySelectorAll<HTMLButtonElement>('button[role="option"]')).find((option) => option.textContent?.trim() === '99')
    act(() => ninetyNine?.click())
    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({ goalMaxLoopIterations: 99 })

    act(() => {
      outputCeiling?.click()
    })
    const fourGiB = Array.from(document.querySelectorAll<HTMLButtonElement>('button[role="option"]')).find((option) => option.textContent?.includes('4 GiB'))
    act(() => fourGiB?.click())
    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({ acpTurnOutputLimitMiB: 4096 })

    expect(host.querySelector('output[aria-label="Provider turn timeout"]')?.textContent).toBe('30 min')
    const loopLimit = host.querySelector<HTMLButtonElement>('button[aria-label="Repeated output limit"]')
    expect(loopLimit?.textContent).toContain('20 repeats')
    act(() => loopLimit?.click())
    expect(Array.from(document.querySelectorAll<HTMLButtonElement>('button[role="option"]'), (option) => option.textContent)).toEqual(['Off', '10 repeats', '20 repeats', '50 repeats'])
    act(() => Array.from(document.querySelectorAll<HTMLButtonElement>('button[role="option"]')).find((option) => option.textContent === 'Off')?.click())
    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({ streamLoopRepeatLimit: 0 })
    act(() => (host.querySelector('button[aria-label="Increase provider turn timeout by 15 minutes"]') as HTMLButtonElement).click())
    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({ activeTurnInactivityTimeoutSeconds: 2700 })
    // The tool call limit is its own row with the same 15-minute stepper and a two-hour default.
    expect(host.querySelector('output[aria-label="Tool call limit"]')?.textContent).toBe('2 h')
    act(() => (host.querySelector('button[aria-label="Decrease tool call limit by 15 minutes"]') as HTMLButtonElement).click())
    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({ toolCallTimeoutSeconds: 6300 })

    act(() => root.unmount())
    host.remove()
  })

  it('saves the global goal token budget from the goal loops page', () => {
    const { host, root } = renderModal()

    openGoalLoopsSection(host)
    const trigger = host.querySelector<HTMLButtonElement>('button[aria-label="Goal token budget"]')
    expect(trigger).toBeTruthy()
    act(() => trigger?.click())
    const fiftyK = Array.from(document.querySelectorAll<HTMLButtonElement>('button[role="option"]')).find((option) => option.textContent?.includes('50,000'))
    act(() => fiftyK?.click())
    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({ goalTokenBudget: 50000 })
    // A budget set elsewhere (for example the companion) that is not a preset still shows as the selected value.
    act(() => useAppStore.setState({ goalTokenBudget: 75000 }))
    expect(host.querySelector('button[aria-label="Goal token budget"]')?.textContent).toContain('75,000')

    act(() => root.unmount())
    host.remove()
  })

  const saveMemorySettings = (host: HTMLElement) => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Save memory settings')!

  it('updates the default memory selectivity level', async () => {
    const { host, root } = renderModal()
    openMemorySettingsSection(host)
    const defaultLevel = host.querySelector<HTMLButtonElement>('button[aria-label="Default memory level"]')!
    expect(defaultLevel.textContent).toContain('Strict creation')
    act(() => defaultLevel.click())
    expect(Array.from(document.body.querySelectorAll('[role="option"]')).map((option) => option.querySelector('span.block')?.textContent)).toEqual(['Off', 'Read only', 'Strict creation', 'Balanced creation', 'Remember everything'])
    await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) => option.textContent?.includes('Balanced creation'))!.click())
    expect(useAppStore.getState().setMemorySettings).not.toHaveBeenCalled()
    await act(async () => saveMemorySettings(host).click())
    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({ memoryLevelDefault: 'balanced' })
    act(() => host.querySelector<HTMLButtonElement>('button[aria-label="Default memory level"]')!.click())
    await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) => option.textContent?.includes('Read only'))!.click())
    await act(async () => saveMemorySettings(host).click())
    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({ memoryLevelDefault: 'readOnly' })
    const chatPolicy = host.querySelector<HTMLButtonElement>('button[aria-label="Current chat memory policy"]')!
    act(() => chatPolicy.click())
    expect(Array.from(document.body.querySelectorAll('[role="option"]')).map((option) => option.querySelector('span.block')?.textContent)).toEqual(['Default', 'Off', 'Read only', 'Strict creation', 'Balanced creation', 'Remember everything'])
    expect(host.textContent).not.toContain('In force now')
    act(() => useAppStore.setState((state) => ({ sessions: state.sessions.map((session) => session.id === state.activeSessionId
      ? { ...session, memoryLevel: 'default' as const, memoryEnabled: false, memoryLevelInForce: 'off' as const } : session) })))
    expect(host.textContent).toContain('In force now: Off')
    // Read-only history keeps its saved level, but memory is off for it.
    act(() => useAppStore.setState((state) => ({ sessions: state.sessions.map((session) => session.id === state.activeSessionId
      ? { ...session, memoryLevel: 'strict' as const, memoryEnabled: true, memoryLevelInForce: 'off' as const } : session) })))
    expect(host.textContent).toContain('In force now: Off')
    act(() => root.unmount())
    host.remove()
  })

  it('applies a curated CLI version after an in-app confirmation', () => {
    const { host, root } = renderModal()

    openCliVersionSection(host)

    expect(host.textContent).toContain('Installed')
    expect(host.textContent).toContain('Gemini')
    expect(host.textContent).toContain('Codex')
    // Provider pages show the CLI controls flat, without a disclosure toggle.
    expect(host.querySelector('section[aria-label="CLI version"]')).toBeTruthy()
    expect(host.querySelector('button[aria-label="Show Codex CLI version settings"]')).toBeNull()

    expect(host.textContent).toContain('0.123.0')
    expect(host.querySelector('button[aria-label="Refresh Codex CLI version"]')?.textContent).toBe('')

    const download = host.querySelector<HTMLButtonElement>('[aria-label="Download Codex CLI"]')!
    act(() => download.click())
    const recommended = Array.from(document.querySelectorAll<HTMLButtonElement>('[role="menuitem"]')).find(button => button.textContent?.includes('Download recommended'))!
    expect(recommended.textContent).toContain('0.124.0')
    act(() => recommended.click())
    expect(host.textContent).toContain('Install Codex 0.124.0 on this computer using npm?')
    expect(useAppStore.getState().applyCliProviderVersion).not.toHaveBeenCalled()
    const confirmInstall = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Install version')
    act(() => confirmInstall?.click())
    expect(useAppStore.getState().applyCliProviderVersion).toHaveBeenCalledWith('codex-cli', '0.124.0')

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('disables CLI actions while a version check is running without spinning', () => {
    const providers = useAppStore.getState().cliVersionManager.providers.map((provider) =>
      provider.providerId === 'codex-cli' ? { ...provider, running: true, status: 'checking' as const } : provider
    )
    useAppStore.setState({ cliVersionManager: { providers } })
    const { host, root } = renderModal()

    openCliVersionSection(host)
    act(() => (host.querySelector('button[aria-label="Show Codex CLI version settings"]') as HTMLButtonElement | null)?.click())

    expect(host.querySelector<HTMLButtonElement>('button[aria-label="Refresh Codex CLI version"]')?.disabled).toBe(true)
    expect(host.querySelector<HTMLButtonElement>('button[aria-label="Download Codex CLI"]')?.disabled).toBe(true)
    expect(host.querySelector('.animate-spin')).toBeNull()

    act(() => root.unmount())
    host.remove()
  })

  it('shows expandable OpenCode provider groups and saves individual visibility choices', () => {
    const defaultsSetter = vi.fn().mockResolvedValue(true)
    useAppStore.setState({
      providers: [fallbackProviderForId('opencode-cli')],
      setProviderChatDefaults: defaultsSetter,
      providerModelCatalogs: [{ providerId: 'opencode-cli', workspaceDirectory: '/tmp/project', executionHostId: 'local', availableModels: [
        { id: 'openai/visible', name: 'Visible model', description: '' },
        { id: 'anthropic/sonnet', name: 'Sonnet model', description: '' },
      ], currentModelId: '', modelsLoading: false, modelRefreshError: '' }],
    })
    const { host, root } = renderModal()
    act(() => Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Chat defaults'))?.click())
    openProviderSection(host, 'OpenCode')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show OpenCode chat defaults"]')?.click())
    const section = host.querySelector('#opencode-cli-defaults-panel')!
    const visibility = Array.from(section.querySelectorAll<HTMLElement>('.uam-disclosure')).find((disclosure) => disclosure.querySelector('.uam-disclosure__label')?.textContent?.startsWith('Model visibility'))!
    expect(visibility).toBeTruthy()
    act(() => visibility.querySelector<HTMLInputElement>('input[aria-label="Show openai"]')!.click())
    expect(defaultsSetter).toHaveBeenCalledWith(expect.objectContaining({ providerChatDefaults: expect.objectContaining({ 'opencode-cli': expect.objectContaining({ hiddenProviderIds: ['openai'] }) }) }), '*')
    const model = visibility.querySelector<HTMLInputElement>('input[aria-label*="Sonnet model"]')!
    act(() => model.click())
    expect(defaultsSetter).toHaveBeenCalledWith(expect.objectContaining({ providerChatDefaults: expect.objectContaining({ 'opencode-cli': expect.objectContaining({ hiddenModelIds: ['anthropic/sonnet'] }) }) }), '*')
    expect(useAppStore.getState().providerModelCatalogs[0].availableModels).toHaveLength(2)
    act(() => root.unmount())
    host.remove()
  })

  it.each([
    { category: 'model', id: 'model', value: 'openai/discovered', discovered: true },
    { category: 'mode', id: 'mode', value: 'plan', discovered: false },
    { category: 'model', id: 'model', value: '   ', discovered: false },
  ])('reports catalog availability for valid model config choices: $category/$value', ({ category, id, value, discovered }) => {
    useAppStore.setState({
      providers: [fallbackProviderForId('opencode-cli')],
      providerModelCatalogs: [{
        providerId: 'opencode-cli', workspaceDirectory: '/tmp/project', executionHostId: 'local',
        availableModels: [], currentModelId: '', modelsLoading: false, modelRefreshError: '',
        configOptions: [{ id, category, name: 'Selection', description: '', currentValue: value, options: [{ value, name: 'Discovered model', description: '' }] }],
      }],
    })
    const { host, root } = renderModal()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Chat defaults"]')?.click())
    openProviderSection(host, 'OpenCode')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show OpenCode chat defaults"]')?.click())
    const section = host.querySelector('#opencode-cli-defaults-panel')!
    try {
      if (discovered) expect(section.querySelector('[role="img"][aria-label="Model catalog available"]')).not.toBeNull()
      else expect(section.querySelector('[role="status"]')?.textContent).toBe('Using provider defaults; refresh to discover models')
      if (discovered) expect(section.textContent).toContain('Discovered model')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })

  it('keeps provider chat defaults collapsed until toggled', async () => {
    const { host, root } = renderModal()

    const defaultsSectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Chat defaults')
    )
    expect(defaultsSectionButton).toBeTruthy()

    act(() => {
      defaultsSectionButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(host.textContent).toContain('Chat defaults')
    expect(host.textContent).toContain('Gemini')
    expect(host.textContent).toContain('Codex')
    expect(host.querySelector('button[title="Codex default permissions"]')).toBeNull()

    openProviderSection(host, 'Codex')
    // Provider pages show defaults flat, without a disclosure toggle.
    expect(host.querySelector('button[aria-label="Show Codex chat defaults"]')).toBeNull()

    expect(host.textContent).toContain('Reasoning')
    expect(host.querySelector('[aria-label="AI Permission Reviewer"]')).toBeNull()
    expect(host.querySelector('button[title="Codex default permissions"]')).toBeTruthy()
    expect(host.querySelector('#codex-cli-defaults-panel')?.className).not.toContain('animate-fade-in')
    expect(host.querySelector('select[aria-label="Codex default model"]')).toBeNull()
    const memoryLevel = host.querySelector('button[title="Codex default memory level"]') as HTMLButtonElement
    expect(memoryLevel).toBeTruthy()

    act(() => memoryLevel.click())
    expect(Array.from(document.body.querySelectorAll('[role="option"]')).map((option) => option.querySelector('span.block')?.textContent)).toEqual(['Default', 'Off', 'Read only', 'Strict creation', 'Balanced creation', 'Remember everything'])
    const openMemory = Array.from(document.body.querySelectorAll('button[role="option"]')).find((button) => button.textContent?.includes('Save every valid')) as HTMLButtonElement
    expect(openMemory).toBeTruthy()
    await act(async () => openMemory.click())
    expect(useAppStore.getState().setProviderChatDefaults).toHaveBeenCalledWith(expect.objectContaining({
      providerChatDefaults: expect.objectContaining({
        'codex-cli': expect.objectContaining({ memoryLevel: 'open', memoryEnabled: true }),
      }),
    }), '*')

    act(() => useAppStore.setState({ memoryEnabledDefault: false, memoryLevelDefault: 'off' }))
    act(() => memoryLevel.click())
    const inheritedMemory = Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((button) => button.querySelector('span.block')?.textContent === 'Default')!
    await act(async () => inheritedMemory.click())
    expect(useAppStore.getState().setProviderChatDefaults).toHaveBeenCalledWith(expect.objectContaining({ providerChatDefaults: expect.objectContaining({ 'codex-cli': expect.objectContaining({ memoryLevel: 'default', memoryEnabled: false }) }) }), '*')

    const smallModelWorkflow = host.querySelector<HTMLInputElement>('input[aria-label="Architect + worker"]')!
    expect(smallModelWorkflow).toBeTruthy()
    act(() => smallModelWorkflow.click())
    expect(useAppStore.getState().setProviderChatDefaults).toHaveBeenCalledWith(expect.objectContaining({
      providerChatDefaults: expect.objectContaining({
        'codex-cli': expect.objectContaining({ smallModelMode: true }),
      }),
    }), '*')

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('keeps model refresh outside collapse and advanced preferences available', () => {
    const { host, root } = renderModal()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Chat defaults"]')?.click())
    openProviderSection(host, 'Codex')
    const refresh = host.querySelector<HTMLButtonElement>('[aria-label="Refresh Codex models"]')!
    expect(refresh).toBeTruthy()
    expect(host.querySelector('#codex-cli-defaults-panel')).toBeTruthy()
    act(() => refresh.click())
    expect(useAppStore.getState().discoverProviderModels).toHaveBeenCalled()
    openProviderSection(host, 'Codex')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show Codex chat defaults"]')?.click())
    expect(host.querySelector('[aria-label="Codex provider usage"]')).toBeNull()
    expect(refresh.closest('#codex-cli-defaults-panel')).toBeNull()
    const advanced = Array.from(host.querySelectorAll<HTMLElement>('#codex-cli-defaults-panel .uam-disclosure')).find((disclosure) => disclosure.querySelector('.uam-disclosure__label')?.textContent === 'Advanced')!
    expect(advanced.hasAttribute('data-open')).toBe(false)
    expect(advanced.textContent).toContain('Feature preference')
    expect(advanced.textContent).toContain('Architect + worker')
    act(() => root.unmount()); host.remove()
  })

  it('changes provider chat defaults with the keyboard', async () => {
    const { host, root } = renderModal()
    const defaultsSectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Chat defaults')
    )
    act(() => defaultsSectionButton?.click())
    openProviderSection(host, 'Codex')
    act(() => host.querySelector<HTMLButtonElement>('button[aria-label="Show Codex chat defaults"]')?.click())

    const speed = host.querySelector<HTMLButtonElement>('button[title="Codex default speed"]')!
    await act(async () => {
      speed.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true }))
      await Promise.resolve()
    })

    const selected = document.body.querySelector<HTMLButtonElement>(
      '[role="listbox"][aria-label="Codex default speed"] [role="option"][aria-selected="true"]'
    )
    expect(document.activeElement).toBe(selected)
    act(() => selected?.dispatchEvent(new KeyboardEvent('keydown', { key: 'Tab', bubbles: true, cancelable: true })))
    expect(document.body.querySelector('[role="listbox"][aria-label="Codex default speed"]')).toBeNull()

    act(() => speed.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
    const reopenedSelected = document.body.querySelector<HTMLButtonElement>(
      '[role="listbox"][aria-label="Codex default speed"] [role="option"][aria-selected="true"]'
    )
    act(() => reopenedSelected?.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
    act(() => (document.activeElement as HTMLButtonElement).click())
    expect(useAppStore.getState().setProviderChatDefaults).toHaveBeenCalledWith(expect.objectContaining({
      providerChatDefaults: expect.objectContaining({
        'codex-cli': expect.objectContaining({ serviceTier: 'fast' }),
      }),
    }), '*')

    act(() => root.unmount())
    host.remove()
  })

  it('uses discovered provider models and model-specific defaults options', () => {
    useAppStore.setState((state) => ({
      providers: [
        ...state.providers,
        { id: 'copilot-cli', name: 'GitHub Copilot CLI', shortName: 'Copilot', color: '#8ab4ff', description: '', outputMode: 'cli', supportsCli: true, supportsStructured: true, structuredProtocol: 'copilot-acp' },
      ],
      sessions: [
        { ...state.sessions[0], id: 'chat-codex-catalog', providerId: 'codex-cli' },
        { ...state.sessions[0], id: 'chat-copilot-catalog', providerId: 'copilot-cli' },
      ],
      providerChatDefaults: {
        'codex-cli': { modelId: 'gpt-runtime-fast', reasoningEffort: 'ultra', serviceTier: 'flex', approvalMode: 'default', commandSafetyTier: 'off', memoryLevel: 'off', memoryEnabled: false, smallModelMode: false },
        'copilot-cli': { modelId: '', reasoningEffort: '', serviceTier: '', approvalMode: 'default', commandSafetyTier: 'off', memoryLevel: 'off', memoryEnabled: false, smallModelMode: false },
      },
      acpBindingBySessionId: {
        'chat-codex-catalog': {
          ...state.acpBindingBySessionId[state.sessions[0]?.id],
          availableModels: [{
            id: 'gpt-runtime-fast',
            name: 'Runtime Fast',
            description: 'Discovered Codex model',
            defaultReasoningEffort: 'medium',
            supportedReasoningEfforts: ['low', 'medium', 'high'],
            additionalSpeedTiers: ['fast'],
          }],
        },
        'chat-copilot-catalog': {
          ...state.acpBindingBySessionId[state.sessions[0]?.id],
          availableModels: [{
            id: 'copilot-runtime-model',
            name: 'Copilot Runtime',
            description: 'Discovered Copilot model',
            defaultReasoningEffort: 'medium',
            supportedReasoningEfforts: ['low', 'medium', 'max'],
            additionalSpeedTiers: [],
          }],
        },
      },
    }))

    const { host, root } = renderModal()
    act(() => Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('Chat defaults')
    )?.click())

    openProviderSection(host, 'Codex')
    act(() => host.querySelector<HTMLButtonElement>('button[aria-label="Show Codex chat defaults"]')?.click())
    act(() => host.querySelector<HTMLButtonElement>('button[title="Codex default speed"]')?.click())
    let listbox = document.body.querySelector<HTMLElement>('[role="listbox"][aria-label="Codex default speed"]')!
    expect(listbox.textContent).toContain('Fast')
    expect(listbox.textContent).not.toContain('Use flexible service tier')
    act(() => document.body.querySelector<HTMLElement>('[role="listbox"]')?.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))

    act(() => host.querySelector<HTMLButtonElement>('button[title="Codex default reasoning"]')?.click())
    listbox = document.body.querySelector<HTMLElement>('[role="listbox"][aria-label="Codex default reasoning"]')!
    expect(listbox.textContent).toContain('High')
    expect(listbox.textContent).not.toContain('Maximum reasoning with automatic delegation')
    act(() => document.body.querySelector<HTMLElement>('[role="listbox"]')?.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))

    openProviderSection(host, 'Copilot')
    act(() => host.querySelector<HTMLButtonElement>('button[aria-label="Show Copilot chat defaults"]')?.click())
    act(() => host.querySelector<HTMLButtonElement>('button[title="Copilot default model"]')?.click())
    listbox = document.body.querySelector<HTMLElement>('[role="listbox"][aria-label="Copilot default model"]')!
    expect(listbox.textContent).toContain('Copilot Runtime')

    act(() => root.unmount())
    host.remove()
  })

  it('refreshes cached provider models manually and surfaces refresh failures', () => {
    const discoverProviderModels = vi.fn(() => Promise.resolve(true))
    useAppStore.setState((state) => ({
	  sessions: [{ ...state.sessions[0], id: 'chat-model-cache', providerId: 'codex-cli', workspaceDirectory: '/tmp/project' }],
      acpBindingBySessionId: {
        'chat-model-cache': { ...state.acpBindingBySessionId[state.sessions[0]?.id], modelsLoading: false, modelRefreshError: '' },
      },
      discoverProviderModels,
    }))
    const { host, root } = renderModal()
    const defaults = Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Chat defaults')) as HTMLButtonElement
    act(() => defaults.click())
    openProviderSection(host, 'Codex')
    act(() => (host.querySelector('button[aria-label="Show Codex chat defaults"]') as HTMLButtonElement | null)?.click())
    act(() => (host.querySelector('button[aria-label="Refresh Codex models"]') as HTMLButtonElement).click())
	expect(discoverProviderModels).toHaveBeenCalledWith('chat-model-cache', 'codex-cli', '/tmp/project')

    act(() => useAppStore.setState((state) => ({ acpBindingBySessionId: { ...state.acpBindingBySessionId, 'chat-model-cache': { ...state.acpBindingBySessionId['chat-model-cache'], modelRefreshError: 'Model refresh failed.' } } })))
    expect(host.querySelector('#codex-cli-defaults-panel [role="alert"]')?.textContent).toContain('Model refresh failed.')
    act(() => (host.querySelector('button[aria-label="Dismiss Codex model refresh error"]') as HTMLButtonElement).click())
    expect(host.textContent).not.toContain('Model refresh failed.')
    act(() => (host.querySelector('button[aria-label="Refresh Codex models"]') as HTMLButtonElement).click())
    expect(discoverProviderModels).toHaveBeenCalledTimes(2)
    act(() => useAppStore.setState((state) => ({ acpBindingBySessionId: { ...state.acpBindingBySessionId, 'chat-model-cache': { ...state.acpBindingBySessionId['chat-model-cache'], modelsLoading: true } } })))
    expect(host.querySelector('#codex-cli-defaults-panel [role="status"]')?.textContent).toContain('Refreshing models')
    act(() => useAppStore.setState((state) => ({ acpBindingBySessionId: { ...state.acpBindingBySessionId, 'chat-model-cache': { ...state.acpBindingBySessionId['chat-model-cache'], modelsLoading: false } } })))
    expect(host.querySelector('#codex-cli-defaults-panel [role="alert"]')?.textContent).toContain('Model refresh failed.')

    act(() => root.unmount())
    host.remove()
  })

	it('refreshes provider models with zero chats', () => {
	  const discoverProviderModels = vi.fn(() => Promise.resolve(true))
	  useAppStore.setState({ sessions: [], acpBindingBySessionId: {}, discoverProviderModels })
	  const { host, root } = renderModal()
	  const defaults = Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Chat defaults')) as HTMLButtonElement
	  act(() => defaults.click())
	  openProviderSection(host, 'Codex')
	  act(() => (host.querySelector('button[aria-label="Show Codex chat defaults"]') as HTMLButtonElement | null)?.click())
	  const refresh = host.querySelector('button[aria-label="Refresh Codex models"]') as HTMLButtonElement
	  expect(refresh.disabled).toBe(false)
	  act(() => refresh.click())
	  expect(discoverProviderModels).toHaveBeenCalledWith('', 'codex-cli', '/tmp/project')
	  act(() => root.unmount())
	  host.remove()
	})

  it('switches sections through the sidebar', () => {
    const { host, root } = renderModal()

    openMemorySettingsSection(host)

    expect(host.querySelector('[aria-label="Memory workers"]')).toBeTruthy()
    expect(host.textContent).toContain('Gemini chats')
    expect(host.textContent).toContain('Default')
    expect(host.textContent).not.toContain('CLI default')
    expect(host.textContent).not.toContain('Build and release information')

    openMemoryStoreSection(host)

    expect(host.querySelector('[aria-label="Search memory library"]')).toBeTruthy()
    expect(host.textContent).not.toContain('Memory Backfill')
    expect(host.textContent).not.toContain('Gemini chats')

    const aboutSectionButton = Array.from(host.querySelectorAll('button')).find(
      (button) => button.textContent?.includes('About')
    )
    expect(aboutSectionButton).toBeTruthy()

    act(() => {
      aboutSectionButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(host.querySelector('[aria-label="Updates"]')).toBeTruthy()
    expect(host.textContent).toContain(`V${packageVersion}`)
    expect(host.textContent).not.toContain('Gemini chats')

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('updates the default editor through the custom menu', () => {
    const { host, root } = renderModal()
    openEditorsSection(host)

    expect(host.querySelector('[aria-label="File types"]')).toBeTruthy()
    expect(host.querySelector('select[aria-label="Codex default model"]')).toBeNull()
    expect(host.textContent).toContain('C++')
    expect(host.textContent).not.toContain('8 extensions open in VS Code')

    const defaultEditorButton = host.querySelector(
      'button[title="Default editor"]'
    ) as HTMLButtonElement | null
    expect(defaultEditorButton).toBeTruthy()
    expect(defaultEditorButton?.querySelector('.uam-menu-select__chevron')).toBeTruthy()

    act(() => {
      defaultEditorButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    const webstormOption = Array.from(document.body.querySelectorAll('button[role="option"]')).find(
      (button) => button.textContent?.includes('WebStorm')
    )
    expect(webstormOption).toBeTruthy()

    act(() => {
      webstormOption?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(useAppStore.getState().setEditorSettings).toHaveBeenCalledWith({
      defaultEditorPresetId: 'webstorm',
      editorFileAssociations: [
        {
          id: 'cpp',
          name: 'C++',
          extensions: ['.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx'],
          editorPresetId: 'vscode',
        },
      ],
    })

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('keeps editor groups collapsed until toggled', () => {
    const { host, root } = renderModal()
    openEditorsSection(host)

    expect(host.textContent).toContain('C++')
    expect(host.textContent).not.toContain('Extensions')
    expect(host.textContent).not.toContain('8 extensions open in VS Code')

    const cppGroupToggle = host.querySelector(
      'button[aria-label="Show C++ editor group"]'
    ) as HTMLButtonElement | null
    expect(cppGroupToggle).toBeTruthy()

    act(() => {
      cppGroupToggle?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(host.querySelector('[aria-label="C++ file extensions"]')).toBeTruthy()
    expect((host.querySelector('[aria-label="C++ file extensions"]') as HTMLInputElement).value.split(' ')).toHaveLength(8)
    expect(host.querySelector('#cpp-editor-group-panel')?.className).not.toContain('animate-fade-in')
    expect(host.querySelector('button[aria-label="Delete C++ editor group"]')).toBeTruthy()
    expect(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Add group')).toBeTruthy()

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('updates the C++ editor through the custom menu', () => {
    const { host, root } = renderModal()
    openEditorsSection(host)

    expect(host.querySelector('select[aria-label="Codex default model"]')).toBeNull()

    const cppGroupToggle = host.querySelector(
      'button[aria-label="Show C++ editor group"]'
    ) as HTMLButtonElement | null
    expect(cppGroupToggle).toBeTruthy()

    act(() => {
      cppGroupToggle?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    const cppEditorButton = host.querySelector(
      'button[title="C++ editor"]'
    ) as HTMLButtonElement | null
    expect(cppEditorButton).toBeTruthy()

    act(() => {
      cppEditorButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    const clionOption = Array.from(document.body.querySelectorAll('button[role="option"]')).find(
      (button) => button.textContent?.includes('CLion')
    )
    expect(clionOption).toBeTruthy()

    act(() => {
      clionOption?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(useAppStore.getState().setEditorSettings).toHaveBeenCalledWith({
      defaultEditorPresetId: 'vscode',
      editorFileAssociations: [
        {
          id: 'cpp',
          name: 'C++',
          extensions: ['.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx'],
          editorPresetId: 'clion',
        },
      ],
    })

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('shows the last memory worker log in the memory settings section', () => {
    useAppStore.setState({
      memoryActivity: {
        entryCount: 0,
        lastCreatedAt: '',
        lastCreatedCount: 0,
        runningCount: 0,
        lastStatus: 'Command timed out.',
        lastWorkerChatId: 'chat-1',
        lastWorkerProviderId: 'codex-cli',
        lastWorkerUpdatedAt: '2026-04-23T22:53:00.000Z',
        lastWorkerStatus: 'Command timed out.',
        lastWorkerOutput: 'codex started running commands from the transcript',
        lastWorkerError: 'Command timed out.',
        lastWorkerTimedOut: true,
        lastWorkerCanceled: false,
        lastWorkerHasExitCode: false,
        lastWorkerExitCode: 0,
      },
    })
    const { host, root } = renderModal()

    openMemorySettingsSection(host)

    expect(host.textContent).toContain('Last worker log')
    expect(host.textContent).toContain('Command timed out.')
    expect(host.textContent).toContain('codex started running commands from the transcript')
    expect(host.textContent).toContain('codex-cli')

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('lists memory workers in the usual provider order, whatever order the app reports', () => {
    useAppStore.setState((state) => ({ providers: [...state.providers].reverse() }))
    const { host, root } = renderModal()
    openMemorySettingsSection(host)
    const names = Array.from(host.querySelectorAll('button[title$=" memory worker provider"]'), (item) => item.getAttribute('title')!.replace(' memory worker provider', ''))
    const navigation = Array.from(host.querySelectorAll('nav button'), (item) => item.getAttribute('aria-label')!)
    expect(names.length).toBeGreaterThan(2)
    expect(names).toEqual(navigation.filter((name) => names.includes(name)))
    act(() => root.unmount())
    host.remove()
  })

  it('updates the memory worker provider through the custom menu', async () => {
    const { host, root } = renderModal()

    openMemorySettingsSection(host)

    const providerButton = host.querySelector(
      'button[title="Gemini memory worker provider"]'
    ) as HTMLButtonElement | null
    expect(providerButton).toBeTruthy()

    act(() => {
      providerButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    const codexOption = Array.from(document.body.querySelectorAll('button[role="option"]')).find(
      (button) => button.textContent?.includes('Codex')
    )
    expect(codexOption).toBeTruthy()

    act(() => {
      codexOption?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })
    await act(async () => saveMemorySettings(host).click())

    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({
      memoryWorkerBindings: {
        'gemini-cli': { workerProviderId: 'codex-cli', workerModelId: '' },
      },
    })

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('updates the memory worker model through the custom menu', async () => {
    useAppStore.setState({
      memoryWorkerBindings: {
        'gemini-cli': { workerProviderId: 'gemini-cli', workerModelId: '' },
      },
    })
    const { host, root } = renderModal()

    openMemorySettingsSection(host)

    const modelButton = host.querySelector(
      'button[title="Gemini memory worker model"]'
    ) as HTMLButtonElement | null
    expect(modelButton).toBeTruthy()

    act(() => {
      modelButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    const flashOption = Array.from(document.body.querySelectorAll('button[role="option"]')).find(
      (button) => button.textContent?.includes('Prioritize speed')
    )
    expect(flashOption).toBeTruthy()

    act(() => {
      flashOption?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })
    await act(async () => saveMemorySettings(host).click())

    expect(useAppStore.getState().setMemorySettings).toHaveBeenCalledWith({
      memoryWorkerBindings: {
        'gemini-cli': { workerProviderId: 'gemini-cli', workerModelId: 'flash' },
      },
    })

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('uses discovered provider models for memory workers', () => {
    useAppStore.setState({
      providerModelCatalogs: [{
        providerId: 'gemini-cli',
        workspaceDirectory: '/tmp/project',
		executionHostId: 'local',
        availableModels: [{
          id: 'gemini-runtime-model',
          name: 'Gemini Runtime Model',
          description: 'Discovered from the provider',
          defaultReasoningEffort: '',
          supportedReasoningEfforts: [],
          additionalSpeedTiers: [],
        }],
        currentModelId: 'gemini-runtime-model',
        modelsLoading: false,
        modelRefreshError: '',
      }],
    })
    const { host, root } = renderModal()

    openMemorySettingsSection(host)
    act(() => {
      host.querySelector<HTMLButtonElement>('button[title="Gemini memory worker model"]')?.click()
    })

    const listbox = document.body.querySelector('[role="listbox"][aria-label="Gemini memory worker model"]')
    expect(listbox?.textContent).toContain('Gemini Runtime Model')
    expect(listbox?.textContent).not.toContain('Prioritize speed')

    act(() => root.unmount())
    host.remove()
  })

  it.each(['session', 'catalog'] as const)('isolates settings model discovery to local %s data', (source) => {
    const localModel = { id: 'local-model', name: 'Local Model', description: '', defaultReasoningEffort: '', supportedReasoningEfforts: [], additionalSpeedTiers: [] }
    const remoteModel = { ...localModel, id: 'remote-model', name: 'Remote Model' }
    useAppStore.setState((state) => ({
      permissionReviewerProviderId: 'gemini-cli',
      permissionReviewerModelId: '',
      folders: [
        { ...state.folders[0], id: 'remote-folder', executionHostId: 'ssh-lab', directory: '/srv/remote' },
        state.folders[0],
      ],
      sessions: [
        { ...state.sessions[0], id: 'remote-session', providerId: 'gemini-cli', executionHostId: 'ssh-lab', updatedAt: new Date('2026-09-02') },
        ...(source === 'session' ? [{ ...state.sessions[0], id: 'local-session', providerId: 'gemini-cli', updatedAt: new Date('2026-09-01') }] : []),
      ],
      acpBindingBySessionId: {
        'remote-session': { ...state.acpBindingBySessionId['chat-1'], availableModels: [remoteModel] },
        ...(source === 'session' ? { 'local-session': { ...state.acpBindingBySessionId['chat-1'], availableModels: [localModel] } } : {}),
      },
      providerModelCatalogs: ['ssh-lab', 'local'].map((executionHostId) => ({
        providerId: 'gemini-cli', workspaceDirectory: '/tmp/project', executionHostId,
        availableModels: [executionHostId === 'local' ? localModel : remoteModel],
        currentModelId: '', modelsLoading: false, modelRefreshError: '',
      })),
    }))
    const { host, root } = renderModal()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Chat defaults"]')?.click())
    openProviderSection(host, 'Gemini')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show Gemini chat defaults"]')?.click())
    for (const label of ['AI permission reviewer model', 'Gemini default model', 'Gemini goal reviewer model']) {
      if (label === 'AI permission reviewer model') act(() => host.querySelector<HTMLButtonElement>('[aria-label="Chat defaults"]')?.click())
      else { openProviderSection(host, 'Gemini'); act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show Gemini chat defaults"]')?.click()) }
      act(() => host.querySelector<HTMLButtonElement>(`button[title="${label}"]`)?.click())
      const listbox = document.body.querySelector<HTMLElement>(`[role="listbox"][aria-label="${label}"]`)
      expect(listbox?.textContent).toContain('Local Model')
      expect(listbox?.textContent).not.toContain('Remote Model')
      act(() => listbox?.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
    }
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Refresh Gemini models"]')?.click())
    expect(useAppStore.getState().discoverProviderModels).toHaveBeenCalledWith(source === 'session' ? 'local-session' : '', 'gemini-cli', '/tmp/project')
    openMemorySettingsSection(host)
    act(() => host.querySelector<HTMLButtonElement>('button[title="Gemini memory worker model"]')?.click())
    const listbox = document.body.querySelector('[role="listbox"][aria-label="Gemini memory worker model"]')
    expect(listbox?.textContent).toContain('Local Model')
    expect(listbox?.textContent).not.toContain('Remote Model')
    act(() => root.unmount())
    host.remove()
  })

  it('opens the same all-memory library as the activity rail from settings', () => {
    const { host, root } = renderModal()

    openMemoryStoreSection(host)

    expect(host.querySelector('[aria-label="Search memory library"]')).toBeTruthy()
    expect(host.textContent).not.toContain('Open library')
    expect(useAppStore.getState().openAllMemoryLibrary).toHaveBeenCalledTimes(1)
    expect(useAppStore.getState().openGlobalMemoryLibrary).not.toHaveBeenCalled()

    act(() => {
      root.unmount()
    })
    host.remove()
  })

  it('keeps Markdown Store configuration actions in their own section', () => {
    const { host, root } = renderModal()
    openMarkdownStoreSection(host)

    const library = host.querySelector('[role="region"][aria-label="Skills"]')

    // The folder setting is a row inside the Skills card, not a disclosure above it.
    expect(host.querySelector('[role="region"][aria-label="Skills"] button[role="combobox"][aria-label="Change skills folder"]')).toBeTruthy()
    expect(host.textContent).not.toContain('Enter folder path manually')
    expect(library).toBeTruthy()
    expect(host.querySelectorAll('[aria-modal="true"]')).toHaveLength(0)

    act(() => root.unmount())
    host.remove()
  })

  it('leaves Settings open when Escape belongs to the Skills modal', () => {
    useAppStore.setState({ isMarkdownStoreOpen: true })
    const { host, root } = renderModal()

    act(() => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' })))

    expect(useAppStore.getState().setSettingsOpen).not.toHaveBeenCalled()

    act(() => root.unmount())
    host.remove()
  })

  it('shows a rejected Skills directory without discarding the typed path', async () => {
    useAppStore.setState({
      setMarkdownStoreDirectory: vi.fn(async () => {
        useAppStore.setState({ markdownStoreError: 'That directory cannot be used.' })
        return false
      }),
    })
    const { host, root } = renderModal()
    openMarkdownStoreSection(host)
    await folderAction(host, 'Enter path…')

    const input = host.querySelector('input[placeholder="Skills directory"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(input, '/tmp/rejected-store')
      input.dispatchEvent(new Event('input', { bubbles: true }))
    })
    await act(async () => {
      (Array.from(host.querySelectorAll('button')).find((item) => item.textContent === 'Use path') as HTMLButtonElement).click()
      await Promise.resolve()
    })

    expect((host.querySelector('input[aria-label="Skills directory"]') as HTMLInputElement | null)?.value).toBe('/tmp/rejected-store')
    expect(failures.at(-1)?.detail).toContain('That directory cannot be used.')

    act(() => root.unmount())
    host.remove()
  })

  it('distinguishes failed and cancelled Skills browsing while retaining the typed path', async () => {
    const browse = vi.fn<() => Promise<string | null>>()
      .mockImplementationOnce(async () => {
        useAppStore.setState({ markdownStoreError: 'Folder picker failed.' })
        return null
      })
      .mockImplementationOnce(async () => {
        useAppStore.setState({ markdownStoreError: '' })
        return null
      })
      .mockImplementationOnce(async () => {
        useAppStore.setState({ markdownStoreError: '' })
        return '/tmp/chosen-store'
      })
    const setDirectory = vi.fn(async () => true)
    useAppStore.setState({ browseMarkdownStoreDirectory: browse, setMarkdownStoreDirectory: setDirectory })
    const { host, root } = renderModal()
    openMarkdownStoreSection(host)
    await folderAction(host, 'Enter path…')

    const input = host.querySelector('input[aria-label="Skills directory"]') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(input, '/tmp/typed-store')
      input.dispatchEvent(new Event('input', { bubbles: true }))
    })

    await folderAction(host, 'Choose folder…')
    expect(input.value).toBe('/tmp/typed-store')
    expect(failures.at(-1)?.detail).toContain('Folder picker failed.')

    await folderAction(host, 'Choose folder…')
    expect(input.value).toBe('/tmp/typed-store')
    expect(host.querySelector('[role="alert"]')).toBeNull()

    act(() => useAppStore.setState({ markdownStoreError: 'Stale picker error.' }))
    await folderAction(host, 'Choose folder…')
    expect(setDirectory).toHaveBeenCalledWith('/tmp/chosen-store')
    expect(host.querySelector('[role="alert"]')).toBeNull()

    act(() => root.unmount())
    host.remove()
  })

  it('describes the only supported native system dictation path', () => {
    const { host, root } = renderModal()
    const voiceSection = Array.from(host.querySelectorAll('button')).find((button) => button.textContent?.includes('Voice input'))
    act(() => voiceSection?.click())
    expect(host.textContent).toContain('Start dictation with the microphone button in the message box.')
    expect(host.querySelector<HTMLButtonElement>('[role="group"][aria-label="Transcription service"] button[aria-pressed="true"]')?.textContent).toBe('System')
    expect(Array.from(host.querySelectorAll<HTMLButtonElement>('[role="group"][aria-label="Transcription service"] button')).find((button) => button.textContent === 'Server')?.disabled).toBe(true)
    expect(Array.from(host.querySelectorAll<HTMLButtonElement>('[role="group"][aria-label="Transcription service"] button')).find((button) => button.textContent === 'Local AI')?.disabled).toBe(true)
    expect(host.querySelector('button[aria-label="Speech-to-text service"]')).toBeNull()
    expect(host.querySelector('input[aria-label="Voice transcription server URL"]')).toBeNull()
    expect(host.textContent).not.toContain('OpenAI-compatible server')
    act(() => root.unmount())
    host.remove()
  })

  it('guards an embedded memory draft before changing Settings pages', () => {
    const {host,root} = renderModal()
    openMemoryStoreSection(host)
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'New memory')?.click())
    const title = host.querySelector<HTMLInputElement>('[aria-label="Title"]')!
    act(() => { Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,'value')?.set?.call(title,'Unsaved lesson'); title.dispatchEvent(new Event('input',{bubbles:true})) })
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Editors"]')?.click())
    expect(host.querySelector('[aria-label="Unsaved memory"]')).toBeTruthy()
    expect(host.querySelector('[aria-label="New memory"]')).toBeTruthy()
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Discard')?.click())
    expect(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Add group')).toBeTruthy()
    expect(useAppStore.getState().closeMemoryLibrary).toHaveBeenCalledTimes(1)
    act(() => root.unmount()); host.remove()
  })

  it('guards an embedded skill draft before changing pages or closing Settings', async () => {
    useAppStore.setState({ createMarkdownStoreEntry: vi.fn(() => Promise.resolve(true)) })
    const { host, root } = renderModal()
    openMarkdownStoreSection(host)
    const find = (text: string) => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === text || button.getAttribute('aria-label') === text)
    const type = (label: string, value: string) => act(() => {
      const field = host.querySelector<HTMLInputElement | HTMLTextAreaElement>(`[aria-label="${label}"]`)!
      Object.getOwnPropertyDescriptor(field.tagName === 'TEXTAREA' ? HTMLTextAreaElement.prototype : HTMLInputElement.prototype, 'value')!.set!.call(field, value)
      field.dispatchEvent(new Event('input', { bubbles: true }))
    })
    act(() => find('New skill')?.click()); act(() => find('Create')?.click())
    type('Entry title', 'Unsaved skill'); type('Entry Markdown body', 'Body')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Editors"]')?.click())
    expect(host.querySelector('[aria-label="Unsaved skill changes"]')).toBeTruthy()
    expect(host.querySelector<HTMLInputElement>('[aria-label="Entry title"]')?.value).toBe('Unsaved skill')
    act(() => find('Keep editing')?.click())
    act(() => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' })))
    // Escape inside the editor asks the store first; Settings stays open with the draft.
    expect(useAppStore.getState().setSettingsOpen).not.toHaveBeenCalled()
    act(() => find('Keep editing')?.click())
    act(() => find('Back to chats')?.click())
    expect(useAppStore.getState().setSettingsOpen).not.toHaveBeenCalled()
    expect(host.querySelector('[aria-label="Unsaved skill changes"]')).toBeTruthy()
    await act(async () => { find('Save & close')?.click(); await Promise.resolve() })
    expect(useAppStore.getState().createMarkdownStoreEntry).toHaveBeenCalledWith({ title: 'Unsaved skill', maker: '', review: '', body: 'Body', group: '' })
    expect(useAppStore.getState().setSettingsOpen).toHaveBeenCalledWith(false)
    act(() => root.unmount()); host.remove()
  })

  it('discards an embedded skill draft only when asked and then changes page', () => {
    useAppStore.setState({ createMarkdownStoreEntry: vi.fn(() => Promise.resolve(true)) })
    const { host, root } = renderModal()
    openMarkdownStoreSection(host)
    const find = (text: string) => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === text || button.getAttribute('aria-label') === text)
    act(() => find('New skill')?.click()); act(() => find('Create')?.click())
    act(() => {
      const field = host.querySelector<HTMLInputElement>('[aria-label="Entry title"]')!
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(field, 'Unsaved skill')
      field.dispatchEvent(new Event('input', { bubbles: true }))
    })
    const editors = host.querySelector<HTMLButtonElement>('[aria-label="Editors"]')!
    act(() => { editors.focus(); editors.click() })
    expect(host.querySelector('[aria-label="Unsaved skill changes"]')).toBeTruthy()
    act(() => find('Discard')?.click())
    expect(host.querySelector('[role="region"][aria-label="Skills"]')).toBeNull()
    // The prompt that held focus is gone, so focus returns to the page button that asked to leave.
    expect(document.activeElement).toBe(editors)
    expect(find('Add group')).toBeTruthy()
    expect(useAppStore.getState().createMarkdownStoreEntry).not.toHaveBeenCalled()
    act(() => root.unmount()); host.remove()
  })

  it('disables Save for clean and reverted existing theme drafts', () => {
    const theme = { version: 1 as const, id: 'custom:ocean' as const, name: 'Ocean', base: 'dark' as const, colors: { ...BUILT_IN_THEME_COLORS.dark } }
    useAppStore.setState({ theme: theme.id, customThemes: [theme] })
    const { host, root } = renderModal()
    const button = (text: string) => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((item) => item.textContent === text)!
    const changeName = (name: string) => act(() => {
      const input = host.querySelector<HTMLInputElement>('[aria-label="Theme name"]')!
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, name)
      input.dispatchEvent(new Event('input', { bubbles: true }))
    })
    const review = () => { act(() => button('Next').click()); act(() => button('Next').click()) }
    const editName = () => { act(() => button('Back').click()); act(() => button('Back').click()) }
    try {
      act(() => host.querySelector<HTMLButtonElement>('[aria-label="Edit theme"]')!.click())
      // The theme editor sits in the same padded frame as other settings pages.
      expect(host.querySelector('[aria-label="Theme name"]')!.closest('.uam-settings-scroll > .uam-settings-frame')).not.toBeNull()
      review()
      expect(button('Save theme').disabled).toBe(true)
      act(() => button('Save theme').click())
      expect(useAppStore.getState().saveCustomTheme).not.toHaveBeenCalled()
      editName(); changeName('Changed ocean'); review()
      expect(button('Save theme').disabled).toBe(false)
      editName(); changeName('Ocean'); review()
      expect(button('Save theme').disabled).toBe(true)
      act(() => button('Cancel').click())
      expect(host.querySelector('[aria-label="Unsaved theme changes"]')).toBeNull()
      expect(host.querySelector('[aria-label="Theme name"]')).toBeNull()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('creates, previews, and saves a custom theme', async () => {
    const { host, root } = renderModal()
    const createButton = Array.from(host.querySelectorAll('button')).find((button) => button.getAttribute('aria-label') === 'Add theme')

    act(() => createButton?.dispatchEvent(new MouseEvent('click', { bubbles: true })))

    expect(host.querySelector('[role="group"][aria-label="Theme base"]')).toBeTruthy()
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Next')?.click())
    const backgroundInput = host.querySelector('input[aria-label="Background color"]') as HTMLInputElement | null
    expect(backgroundInput).toBeTruthy()
    expect(host.querySelectorAll('input[type="color"]')).toHaveLength(0)
    expect(host.querySelectorAll('select')).toHaveLength(0)
    expect(host.querySelectorAll('input[pattern="#[0-9A-Fa-f]{6}"]')).toHaveLength(17)

    const nextButton = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Next') as HTMLButtonElement
    act(() => {
      const valueSetter = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set
      valueSetter?.call(backgroundInput, '#123')
      backgroundInput?.dispatchEvent(new Event('change', { bubbles: true }))
    })
    expect(backgroundInput?.getAttribute('aria-invalid')).toBe('true')
    expect(nextButton.disabled).toBe(true)
    expect(host.textContent).toContain('Every color must use #RRGGBB format.')

    act(() => {
      const valueSetter = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set
      valueSetter?.call(backgroundInput, '#123456')
      backgroundInput?.dispatchEvent(new Event('change', { bubbles: true }))
    })

    expect(document.documentElement.style.getPropertyValue('--bg')).toBe('#123456')
    expect(backgroundInput?.getAttribute('aria-invalid')).toBe('false')
    expect(nextButton.disabled).toBe(false)

    act(() => nextButton.click())
    const saveButton = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Save theme')!
    await act(async () => {
      saveButton?.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    const saveTheme = useAppStore.getState().saveCustomTheme
    expect(saveTheme).toHaveBeenCalledWith(expect.objectContaining({
      id: 'custom:custom-theme',
      colors: expect.objectContaining({ background: '#123456' }),
    }))
    expect(useAppStore.getState().setTheme).toHaveBeenCalledWith('custom:custom-theme')

    act(() => root.unmount())
    host.remove()
  })

  it('saves a custom theme only once before the modal rerenders', async () => {
    const finishes: Array<(theme: null) => void> = []
    const save = vi.fn(() => new Promise<null>((resolve) => finishes.push(resolve)))
    useAppStore.setState({ saveCustomTheme: save })
    const { host, root } = renderModal()
    const createButton = Array.from(host.querySelectorAll('button')).find((button) => button.getAttribute('aria-label') === 'Add theme') as HTMLButtonElement
    act(() => createButton.click())
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Next')?.click())
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Next')?.click())
    const saveButton = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Save theme') as HTMLButtonElement

    act(() => {
      saveButton.click()
      saveButton.click()
    })

    expect(save).toHaveBeenCalledTimes(1)
    await act(async () => {
      finishes.forEach((finish) => finish(null))
      await Promise.resolve()
    })
    act(() => root.unmount())
    host.remove()
  })

  it('exports and imports validated theme JSON', async () => {
    const customTheme = {
      version: 1 as const,
      id: 'custom:ocean' as const,
      name: 'Ocean',
      base: 'dark' as const,
      colors: {
        background: '#101820', surface: '#17212b', surfaceUp: '#22303c', text: '#f1f5f9',
        textMuted: '#94a3b8', accent: '#38bdf8', sidebar: '#0b1219', userMessage: '#173047',
        assistantMessage: '#17212b', success: '#22c55e', warning: '#f59e0b', error: '#ef4444',
      },
    }
    useAppStore.setState({ theme: customTheme.id, customThemes: [customTheme] })
    const createObjectUrl = vi.fn(() => 'blob:theme')
    const revokeObjectUrl = vi.fn()
    Object.defineProperty(URL, 'createObjectURL', { configurable: true, value: createObjectUrl })
    Object.defineProperty(URL, 'revokeObjectURL', { configurable: true, value: revokeObjectUrl })
    const clickSpy = vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {})
    const { host, root } = renderModal()

    const exportButton = Array.from(host.querySelectorAll('button')).find((button) => button.getAttribute('aria-label') === 'Export theme')
    act(() => exportButton?.dispatchEvent(new MouseEvent('click', { bubbles: true })))
    expect(createObjectUrl).toHaveBeenCalledTimes(1)
    expect(clickSpy).toHaveBeenCalledTimes(1)
    expect(revokeObjectUrl).toHaveBeenCalledWith('blob:theme')

    const importInput = host.querySelector('input[aria-label="Import theme JSON"]') as HTMLInputElement | null
    const imported = { ...customTheme, id: 'custom:forest', name: 'Forest' }
    const file = new File([], 'forest.json', { type: 'application/json' })
    Object.defineProperty(file, 'text', { value: vi.fn(() => Promise.resolve(JSON.stringify(imported))) })
    Object.defineProperty(importInput, 'files', { configurable: true, value: [file] })
    await act(async () => {
      importInput?.dispatchEvent(new Event('change', { bubbles: true }))
    })

    // A theme exported before token-type colours existed imports with its base's defaults.
    expect(useAppStore.getState().saveCustomTheme).toHaveBeenCalledWith({ ...imported, colors: { ...imported.colors, tokenInput: '#dc7ba3', tokenCacheRead: '#80b756', tokenCacheWrite: '#a3abf4', tokenOutput: '#e0bd85', tokenReasoning: '#b26dbd' } })
    expect(useAppStore.getState().setTheme).toHaveBeenCalledWith('custom:forest')

    act(() => root.unmount())
    host.remove()
  })

  it('asks before an imported theme replaces a saved theme with the same id', async () => {
    const ocean = {
      version: 1 as const, id: 'custom:ocean' as const, name: 'Ocean', base: 'dark' as const,
      colors: { ...BUILT_IN_THEME_COLORS.dark },
    }
    useAppStore.setState({ theme: 'focus', customThemes: [ocean] })
    const { host, root } = renderModal()
    const save = useAppStore.getState().saveCustomTheme
    const importJson = async (theme: object) => {
      const input = host.querySelector('input[aria-label="Import theme JSON"]') as HTMLInputElement
      const file = new File([], 'theme.json', { type: 'application/json' })
      Object.defineProperty(file, 'text', { value: () => Promise.resolve(JSON.stringify(theme)) })
      Object.defineProperty(input, 'files', { configurable: true, value: [file] })
      await act(async () => { input.dispatchEvent(new Event('change', { bubbles: true })) })
    }
    const dialog = () => document.querySelector('[role="alertdialog"][aria-label="Imported theme already exists"]')
    const choose = async (label: string) => {
      const target = Array.from(dialog()!.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === label)!
      await act(async () => { target.click(); await Promise.resolve() })
    }

    // Same default-derived id, different colours: nothing is saved until the user chooses.
    await importJson({ ...ocean, colors: { ...ocean.colors, accent: '#ff0000' } })
    expect(dialog()?.textContent).toContain('Replace “Ocean”?')
    expect(save).not.toHaveBeenCalled()
    await choose('Cancel')
    expect(save).not.toHaveBeenCalled()

    await importJson({ ...ocean, colors: { ...ocean.colors, accent: '#ff0000' } })
    await choose('Keep both')
    expect(save).toHaveBeenLastCalledWith(expect.objectContaining({ id: 'custom:ocean-copy', name: 'Ocean copy' }))
    expect(useAppStore.getState().setTheme).toHaveBeenLastCalledWith('custom:ocean-copy')
    expect(dialog()).toBeNull()

    await importJson({ ...ocean, colors: { ...ocean.colors, accent: '#00ff00' } })
    await choose('Replace theme')
    expect(save).toHaveBeenLastCalledWith(expect.objectContaining({ id: 'custom:ocean', name: 'Ocean' }))
    expect(save).toHaveBeenCalledTimes(2)

    // A theme with a new id imports directly.
    await importJson({ ...ocean, id: 'custom:forest', name: 'Forest' })
    expect(dialog()).toBeNull()
    expect(save).toHaveBeenLastCalledWith(expect.objectContaining({ id: 'custom:forest' }))
    act(() => root.unmount()); host.remove()
  })

  it('keeps both under a unique name within the theme name limit', async () => {
    const longName = 'A'.repeat(62)
    const themes = [
      { version: 1 as const, id: 'custom:ocean' as const, name: 'Ocean', base: 'dark' as const, colors: { ...BUILT_IN_THEME_COLORS.dark } },
      { version: 1 as const, id: 'custom:ocean-copy' as const, name: 'Ocean copy', base: 'dark' as const, colors: { ...BUILT_IN_THEME_COLORS.dark } },
      { version: 1 as const, id: 'custom:long' as const, name: longName, base: 'dark' as const, colors: { ...BUILT_IN_THEME_COLORS.dark } },
    ]
    useAppStore.setState({ theme: 'focus', customThemes: themes })
    const { host, root } = renderModal()
    const save = useAppStore.getState().saveCustomTheme
    const keepBoth = async (theme: object) => {
      const input = host.querySelector('input[aria-label="Import theme JSON"]') as HTMLInputElement
      const file = new File([], 'theme.json', { type: 'application/json' })
      Object.defineProperty(file, 'text', { value: () => Promise.resolve(JSON.stringify(theme)) })
      Object.defineProperty(input, 'files', { configurable: true, value: [file] })
      await act(async () => { input.dispatchEvent(new Event('change', { bubbles: true })) })
      const dialog = document.querySelector('[role="alertdialog"][aria-label="Imported theme already exists"]')!
      await act(async () => { Array.from(dialog.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Keep both')!.click(); await Promise.resolve() })
    }
    await keepBoth(themes[0])
    expect(save).toHaveBeenLastCalledWith(expect.objectContaining({ id: 'custom:ocean-copy-2', name: 'Ocean copy 2' }))
    await keepBoth(themes[2])
    const saved = vi.mocked(save).mock.lastCall![0]
    expect(saved.name).toBe(`${'A'.repeat(59)} copy`)
    expect(saved.name.length).toBeLessThanOrEqual(64)
    expect(saved.id).not.toBe('custom:long')
    act(() => root.unmount()); host.remove()
  })

  it('keeps a clashing theme import pending when saving it fails', async () => {
    const ocean = { version: 1 as const, id: 'custom:ocean' as const, name: 'Ocean', base: 'dark' as const, colors: { ...BUILT_IN_THEME_COLORS.dark } }
    useAppStore.setState({ theme: 'focus', customThemes: [ocean], saveCustomTheme: vi.fn(async () => null) })
    const { host, root } = renderModal()
    const input = host.querySelector('input[aria-label="Import theme JSON"]') as HTMLInputElement
    const file = new File([], 'theme.json', { type: 'application/json' })
    Object.defineProperty(file, 'text', { value: () => Promise.resolve(JSON.stringify(ocean)) })
    Object.defineProperty(input, 'files', { configurable: true, value: [file] })
    await act(async () => { input.dispatchEvent(new Event('change', { bubbles: true })) })
    const dialog = () => document.querySelector('[role="alertdialog"][aria-label="Imported theme already exists"]')
    await act(async () => { Array.from(dialog()!.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Keep both')!.click(); await Promise.resolve() })
    expect(failures.at(-1)).toMatchObject({ message: 'Theme could not be saved.', detail: 'Try again.' })
    expect(dialog()).toBeTruthy()
    expect(useAppStore.getState().setTheme).not.toHaveBeenCalled()
    act(() => root.unmount()); host.remove()
  })

  it('exports and imports portable local chat bundles with honest outcomes', async () => {
    const requests: Array<{ action: string; payload?: { currentValue?: string } }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload?: { currentValue?: string } }
      requests.push(parsed)
      onSuccess(JSON.stringify(parsed.action === 'exportLocalChats'
        ? { cancelled: false, status: 'complete', folder: '/tmp/uam-export', totalCount: 2, exportedCount: 2, warnings: [], errors: [] }
        : { cancelled: false, status: 'degraded', folder: '/tmp/uam-import', totalCount: 2, importedCount: 1, failedCount: 1, renamedCount: 1, warnings: [], errors: ['One chat could not be saved.'], items: [] }))
    }
    const { host, root } = renderModal()
    openChatDataSection(host)

    const exportButton = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Export all chats') as HTMLButtonElement
    await act(async () => exportButton.click())
    expect(requests[0]).toMatchObject({ action: 'exportLocalChats', payload: { currentValue: '' } })
    expect(failures.at(-1)).toMatchObject({ message: 'Exported 2 chats.', detail: '/tmp/uam-export', tone: 'success' })

    const importButton = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Import chat bundle') as HTMLButtonElement
    await act(async () => importButton.click())
    expect(requests[1]).toMatchObject({ action: 'importLocalChats', payload: { currentValue: '/tmp/uam-export' } })
    expect(failures.at(-1)?.message).toBe('Imported 1 of 2 chats; 1 were given new IDs.')
    expect(failures.at(-1)?.detail).toContain('One chat could not be saved.')

    act(() => root.unmount())
    host.remove()
  })
  it('shows the warning of a finished chat export beside its folder', async () => {
    const warning = '1 chat has queued messages that could not be matched to the saved chat, so the export may leave some out.'
    window.cefQuery = ({ request, onSuccess }) => {
      if (JSON.parse(request).action === 'exportLocalChats')
        onSuccess(JSON.stringify({ cancelled: false, status: 'complete', folder: '/tmp/uam-export', totalCount: 2, exportedCount: 2, warnings: [warning], errors: [] }))
    }
    const { host, root } = renderModal()
    openChatDataSection(host)
    await act(async () => Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Export all chats')!.click())
    expect(failures.at(-1)).toMatchObject({ message: 'Exported 2 chats with a warning.', detail: `${warning} Saved in /tmp/uam-export`, tone: 'warning' })
    act(() => root.unmount())
    host.remove()
  })
  it.each([[0, 'Imported 2 chats with a warning.'], [1, 'Imported 2 chats with a warning; 1 were given new IDs.']])('says in the title that a finished chat import had a warning (%i renamed)', async (renamedCount, message) => {
    const warning = 'One attachment is missing from the bundle.'
    window.cefQuery = ({ request, onSuccess }) => {
      if (JSON.parse(request).action === 'importLocalChats')
        onSuccess(JSON.stringify({ cancelled: false, status: 'complete', folder: '/tmp/uam-import', totalCount: 2, importedCount: 2, failedCount: 0, renamedCount, warnings: [warning], errors: [], items: [] }))
    }
    const { host, root } = renderModal()
    openChatDataSection(host)
    await act(async () => Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Import chat bundle')!.click())
    expect(failures.at(-1)).toMatchObject({ message, detail: warning, tone: 'warning' })
    act(() => root.unmount())
    host.remove()
  })

  it('retains a blank editor name, commits on blur, and keeps failed edits guarded', async () => {
    const save = vi.fn(async () => false)
    useAppStore.setState({setEditorSettings:save})
    const {host,root} = renderModal()
    openEditorsSection(host)
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show C++ editor group"]')!.click())
    const field = host.querySelector<HTMLInputElement>('[aria-label="C++ group name"]')!
    const typeName = (value: string) => act(() => { Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,'value')!.set!.call(field,value); field.dispatchEvent(new Event('input',{bubbles:true})) })
    typeName('')
    await act(async () => field.dispatchEvent(new FocusEvent('focusout',{bubbles:true})))
    expect(save).not.toHaveBeenCalled()
    expect(field.value).toBe('')
    expect(host.querySelector('[aria-label="Hide C++ editor group"]')).toBeTruthy()
    expect(failures.at(-1)?.message).toBe('Enter a group name.')
    typeName('Native sources')
    expect(save).not.toHaveBeenCalled()
    await act(async () => field.dispatchEvent(new FocusEvent('focusout',{bubbles:true})))
    expect(save).toHaveBeenCalledWith(expect.objectContaining({editorFileAssociations:[expect.objectContaining({id:'cpp',name:'Native sources'})]}))
    expect(failures.at(-1)?.message).toBe('Editor settings could not be saved.')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Back to chats"]')!.click())
    expect(document.body.querySelector('[aria-label="Unsaved editor changes"]')).toBeTruthy()
    expect(useAppStore.getState().setSettingsOpen).not.toHaveBeenCalled()
    act(() => root.unmount()); host.remove()
  })



  it('scopes CLI controls to the selected provider and confirms a latest download before calling the real action', () => {
    const providers = ['gemini-cli','codex-cli','opencode-cli','claude-cli','copilot-cli'].map(fallbackProviderForId)
    const template = useAppStore.getState().cliVersionManager.providers[0]
    useAppStore.setState({providers,cliVersionManager:{providers:providers.map(provider => ({...template,providerId:provider.id,...(provider.id === 'codex-cli' ? {status:'known-incompatible' as const,message:'Structured chat is incompatible.',lastInstallStatus:'failed' as const} : {})}))}})
    const {host,root} = renderModal()
    openCliVersionSection(host)
    // Provider pages show their single provider flat: no disclosure toggle, issues badge in the status bar.
    expect(host.querySelectorAll('button[aria-label^="Show "][aria-label$="CLI version settings"]')).toHaveLength(0)
    expect(host.querySelector('.uam-status-count')?.textContent).toBe('2')
    expect(host.querySelector('[aria-label="Refresh Codex CLI version"]')).toBeTruthy()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Download Codex CLI"]')!.click())
    act(() => Array.from(document.querySelectorAll<HTMLButtonElement>('[role="menuitem"]')).find(button => button.textContent === 'Download latest')!.click())
    expect(useAppStore.getState().applyCliProviderVersion).not.toHaveBeenCalled()
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Install version')!.click())
    expect(useAppStore.getState().applyCliProviderVersion).toHaveBeenCalledWith('codex-cli','latest')
    act(() => root.unmount()); host.remove()
  })

  it('asks before updating a CLI that did not come from npm', async () => {
    const template = useAppStore.getState().cliVersionManager.providers.find(provider => provider.providerId === 'codex-cli')!
    useAppStore.setState({cliVersionManager:{providers:[{...template,installMethod:'unknown',ownUpdateCommand:'codex update'}]}})
    const {host,root} = renderModal()
    openCliVersionSection(host)
    expect(host.textContent).toContain('Did not come from npm, so UAM asks before updating it.')
    expect(host.querySelector('[aria-label="Download Codex CLI"]')).toBeNull()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Update Codex CLI"]')!.click())
    expect(document.querySelector('[role="alertdialog"]')!.textContent).toContain('own installer?')
    expect(useAppStore.getState().applyCliProviderVersion).not.toHaveBeenCalled()
    await act(async () => [...document.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button')].find(button => button.textContent === 'Yes, update it')!.click())
    expect(useAppStore.getState().applyCliProviderVersion).toHaveBeenCalledExactlyOnceWith('codex-cli','latest',undefined,true)
    act(() => root.unmount()); host.remove()
  })

  it('explains that a desktop app is not enough and offers the download when no CLI is found', () => {
    const template = useAppStore.getState().cliVersionManager.providers.find(provider => provider.providerId === 'codex-cli')!
    useAppStore.setState({cliVersionManager:{providers:[{...template,installedVersion:'',status:'unavailable',checkError:'',message:'Codex CLI is not installed or not on PATH.',installMethod:'npm'}]}})
    const {host,root} = renderModal()
    openCliVersionSection(host)
    expect(host.textContent).toContain('Only have a desktop app?')
    act(() => [...host.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Download CLI')!.click())
    expect(host.textContent).toContain('Install Codex 0.124.0 on this computer using npm?')
    expect(useAppStore.getState().applyCliProviderVersion).not.toHaveBeenCalled()
    act(() => root.unmount()); host.remove()
  })

  it('offers no download while a failed check leaves the installation unknown', () => {
    const template = useAppStore.getState().cliVersionManager.providers.find(provider => provider.providerId === 'codex-cli')!
    useAppStore.setState({cliVersionManager:{providers:[{...template,installedVersion:'',status:'unavailable',checkError:'Could not check Codex CLI version.',installMethod:'unknown'}]}})
    const {host,root} = renderModal()
    openCliVersionSection(host)
    expect(host.querySelector('[aria-label="Refresh Codex CLI version"]')).toBeTruthy()
    expect(host.querySelector('[aria-label="Download Codex CLI"]')).toBeNull()
    expect(host.querySelector('[aria-label="Update Codex CLI"]')).toBeNull()
    expect(host.textContent).not.toContain('Only have a desktop app?')
    act(() => root.unmount()); host.remove()
  })

  it('keeps a rejected theme draft open and restores its preview only after discard', async () => {
    useAppStore.setState({saveCustomTheme:vi.fn(async () => null)})
    const {host,root} = renderModal()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Add theme"]')!.click())
    expect(host.querySelector('[aria-label="Settings pages"]')).toBeTruthy()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Editors"]')!.click())
    const confirmation = document.body.querySelector('[aria-label="Unsaved theme changes"]')!
    expect(confirmation).toBeTruthy()
    await act(async () => Array.from(confirmation.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Save theme')!.click())
    expect(failures.some((failure) => JSON.stringify(failure).includes('Theme could not be saved.'))).toBe(true)
    expect(host.querySelector('[aria-label="Theme name"]')).toBeTruthy()
    act(() => Array.from(confirmation.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Discard')!.click())
    expect(host.querySelector('[aria-label="Theme name"]')).toBeNull()
    expect(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Add group')).toBeTruthy()
    expect(useAppStore.getState().setTheme).not.toHaveBeenCalled()
    act(() => root.unmount()); host.remove()
  })

  it.each(['Computer use', 'MCP servers'])('retries global cleanup from %s without changing OS permissions or target ownership', async page => {
    const requests: Array<{ action: string; payload?: Record<string, unknown> }> = []
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request)
      requests.push(parsed)
      onSuccess(JSON.stringify(parsed.action === 'setComputerUseSettings'
        ? { computerUseGloballyEnabled: parsed.payload.computerUseGloballyEnabled, computerUseRevocationPending: false }
        : {}))
    }
    useAppStore.setState({ computerUseEnabled: false, computerUseRevocationPending: true })
    const { host, root } = renderModal()
    try {
      await act(async () => host.querySelector<HTMLButtonElement>(`nav button[aria-label="${page}"]`)!.click())
      const toggle = () => host.querySelector<HTMLInputElement>('input[aria-label="UAM Computer Use"]')!
      expect(toggle().checked).toBe(false)
      expect(toggle().disabled).toBe(true)
      expect(host.textContent).toContain('Cleanup pending.')
      const retry = [...host.querySelectorAll('button')].find(button => button.textContent === 'Retry disabling')!
      await act(async () => retry.click())
      expect(host.textContent).toContain('Chat access cleared.')
      expect(toggle().disabled).toBe(false)
      await act(async () => toggle().click())
      expect(toggle().checked).toBe(true)
      expect(requests.filter(request => request.action === 'setComputerUseSettings')).toEqual([
        { action: 'setComputerUseSettings', payload: { computerUseGloballyEnabled: false }, requestId: expect.any(String) },
        { action: 'setComputerUseSettings', payload: { computerUseGloballyEnabled: true }, requestId: expect.any(String) },
      ])
      expect(requests.some(request => /ComputerUsePermission|ComputerUseSystemSettings|ChatComputerUse/.test(request.action))).toBe(false)
      expect(useAppStore.getState().sessions[0].computerUseTargetId).toBeUndefined()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('checks Computer Use readiness honestly and persists friendly application selections', async () => {
    const requests: Array<{ action: string; payload?: Record<string, unknown> }> = []
    window.cefQuery = ({ request, onSuccess }: { request: string; onSuccess: (value: string) => void }) => {
      const parsed = JSON.parse(request) as { action: string; payload?: Record<string, unknown> }
      requests.push(parsed)
      if (parsed.action === 'checkComputerUsePermissions') {
        onSuccess(JSON.stringify({ ok: true, data: { screenRecording: { available: true, error: '' }, accessibility: { available: false, error: 'Denied' } } }))
      } else if (parsed.action === 'requestComputerUsePermission') {
        onSuccess(JSON.stringify({ ok: true, data: parsed.payload?.permission === 'screenRecording' ? { granted: true } : { granted: false, openSettingsRequired: true } }))
      } else if (parsed.action === 'openComputerUseSystemSettings') {
        onSuccess(JSON.stringify({ ok: true, data: { opened: true } }))
      } else if (parsed.action === 'listComputerUseApplications') {
        onSuccess(JSON.stringify({ ok: true, data: { applications: [{ identityKind: 'bundleId', identity: 'com.apple.TextEdit', name: 'TextEdit' }] } }))
      } else {
        onSuccess(JSON.stringify({ ok: true, data: {} }))
      }
    }
    useAppStore.setState({
      sessions: useAppStore.getState().sessions.map((session) => ({ ...session, providerId: 'gemini-cli' })),
    })
    const { host, root } = renderModal()
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Computer use"]')!.click())
    expect(host.textContent).toContain('UAM Computer Use')
    expect(host.textContent).toContain('Screen recording')
    // A Gemini chat has no provider backend: the option is disabled and says why.
    act(() => host.querySelector<HTMLButtonElement>('[role="combobox"][aria-label="Computer Use backend"]')!.click())
    const providerBackend = Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((option) => option.textContent?.includes('Provider built-in'))!
    expect(providerBackend.disabled).toBe(true)
    expect(providerBackend.textContent).toContain('Codex chats only')
    act(() => providerBackend.closest<HTMLElement>('[role="listbox"]')?.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
    const uamControlToggle = host.querySelector<HTMLInputElement>('[aria-label="Allow UAM Control requests"]')
    expect(uamControlToggle?.disabled).toBe(false)
    await act(async () => { uamControlToggle?.click() })
    expect(useAppStore.getState().sessions[0].uamControlEnabled).toBe(true)
    expect(host.textContent).toContain('Accessibility')
    expect(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).some((button) => button.textContent === 'System settings')).toBe(true)
    expect(host.querySelector('button[aria-label="Request Screen recording"]')).toBeTruthy()
    expect(host.querySelector('button[aria-label="Request Accessibility"]')).toBeTruthy()
    await act(async () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Check permissions')?.click())
    expect(host.textContent).toContain('Screen recording')
    expect(host.querySelector('[role="img"][aria-label="Available"]')).not.toBeNull()
    expect(host.textContent).toContain('Accessibility')
    expect(host.textContent).toContain('Denied')
    expect(host.textContent).not.toContain('Accessibility request granted')
    await act(async () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.getAttribute('aria-label') === 'Request Accessibility')?.click())
    expect(failures.at(-1)?.message).toContain('Turn on the permission in')
    expect(requests.some((request) => request.action === 'openComputerUseSystemSettings' && request.payload?.permission === 'accessibility')).toBe(true)
    // Granted permissions offer no request button.
    expect(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).some((button) => button.getAttribute('aria-label') === 'Request Screen recording')).toBe(false)
    await act(async () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.getAttribute('aria-label') === 'Refresh applications')?.click())
    expect(host.textContent).toContain('TextEdit')
    act(() => Array.from(host.querySelectorAll<HTMLLabelElement>('label')).find((label) => label.textContent?.includes('TextEdit'))?.querySelector<HTMLInputElement>('input')?.click())
    expect(requests.find((request) => request.action === 'setComputerUseSettings')?.payload).toEqual({ allowlistEnabled: false, allowedApplications: [{ identityKind: 'bundleId', identity: 'com.apple.TextEdit' }] })
    act(() => root.unmount()); host.remove()
  })

  it('selects a custom explorer and reports rejected saves', async () => {
    useAppStore.setState({ fileExplorerApplication: '', setEditorSettings: vi.fn().mockResolvedValue(false) })
    const { host, root } = renderModal()
    openEditorsSection(host)
    act(() => host.querySelector<HTMLButtonElement>('button[title="File explorer"]')!.click())
    act(() => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button[role="option"]')).find(button => button.textContent?.includes('Custom application'))!.click())
    const input = host.querySelector<HTMLInputElement>('[aria-label="File explorer application path"]')!
    act(() => { Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, '/Applications/Files.app'); input.dispatchEvent(new Event('input', { bubbles: true })) })
    await act(async () => Array.from(input.parentElement!.querySelectorAll<HTMLButtonElement>('button')).find(button => button.textContent === 'Save')!.click())
    expect(useAppStore.getState().setEditorSettings).toHaveBeenCalledWith(expect.objectContaining({ fileExplorerApplication: '/Applications/Files.app' }))
    expect(failures.at(-1)?.message).toBe('File explorer could not be saved.')
    act(() => root.unmount()); host.remove()
  })

  it('chooses the Windows PowerShell only on Windows and reports rejected saves', async () => {
    const platform = vi.spyOn(navigator, 'platform', 'get').mockReturnValue('MacIntel')
    useAppStore.setState({ windowsPowerShell: 'auto', setEditorSettings: vi.fn().mockResolvedValue(false) })
    const mac = renderModal()
    openEditorsSection(mac.host)
    expect(mac.host.querySelector('button[title="Terminal shell"]')).toBeNull()
    act(() => mac.root.unmount()); mac.host.remove()

    platform.mockReturnValue('Win32')
    const { host, root } = renderModal()
    openEditorsSection(host)
    expect(host.textContent).toContain("Uses Windows PowerShell 5.1, or PowerShell 7 if it's missing.")
    act(() => host.querySelector<HTMLButtonElement>('button[title="Terminal shell"]')!.click())
    expect(Array.from(document.body.querySelectorAll<HTMLButtonElement>('button[role="option"]')).map(button => button.textContent)).toEqual(['Automatic', 'Windows PowerShell 5.1', 'PowerShell 7'])
    await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button[role="option"]')).find(button => button.textContent === 'PowerShell 7')!.click())
    expect(useAppStore.getState().setEditorSettings).toHaveBeenCalledWith(expect.objectContaining({ windowsPowerShell: 'pwsh' }))
    expect(failures.at(-1)?.message).toBe('Terminal shell could not be saved.')
    act(() => root.unmount()); host.remove()
    platform.mockRestore()
  })

  it('disables unsupported dictation modes and refuses invalid server URLs without saving', async () => {
    const save = vi.fn(async () => true)
    useAppStore.setState({ setVoiceInputSettings: save })
    const { host, root } = renderModal()
    try {
      act(() => host.querySelector<HTMLButtonElement>('nav [aria-label="Voice input"]')!.click())
      const mode = (label: string) => Array.from(host.querySelectorAll<HTMLButtonElement>('[role="group"][aria-label="Transcription service"] button')).find((button) => button.textContent === label)!
      expect(mode('Server').disabled).toBe(true)
      expect(mode('Local AI').disabled).toBe(true)
      act(() => useAppStore.setState({ voiceInputCapabilities: { system: { supported: true, reason: '' }, server: { supported: true, reason: '' }, local: { supported: false, reason: 'Not supported' } } }))
      act(() => mode('Server').click())
      const url = host.querySelector<HTMLInputElement>('input[aria-label="Server URL"]')!
      act(() => { Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(url, 'http://remote.example.test'); url.dispatchEvent(new Event('input', { bubbles: true })) })
      expect(host.querySelector('[role="alert"]')?.textContent).toContain('Use HTTPS')
      const saveButton = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Save voice settings')!
      expect(saveButton.disabled).toBe(true)
      await act(async () => saveButton.click())
      expect(save).not.toHaveBeenCalled()
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('guards unsaved voice choices and saves server fields while keeping credentials and capabilities separate', async () => {
    const capabilities = { system: { supported: true, reason: '' }, server: { supported: true, reason: '' }, local: { supported: false, reason: 'Not supported' } }
    const save = vi.fn(async (settings: import('../../store/cpp/types').VoiceInputSettingsRequest) => {
      useAppStore.setState({ voiceInputMode: settings.mode, voiceInputServerBaseUrl: settings.serverBaseUrl, voiceInputServerEndpoint: settings.serverEndpoint, voiceInputServerModel: settings.serverModel, voiceInputApiKeyEnv: settings.apiKeyEnv })
      return true
    })
    useAppStore.setState({ voiceInputCapabilities: capabilities, setVoiceInputSettings: save })
    const { host, root } = renderModal()
    try {
      act(() => host.querySelector<HTMLButtonElement>('nav [aria-label="Voice input"]')!.click())
      act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('[role="group"][aria-label="Transcription service"] button')).find((button) => button.textContent === 'Server')!.click())
      act(() => host.querySelector<HTMLButtonElement>('nav [aria-label="Memory settings"]')!.click())
      const dialog = document.body.querySelector<HTMLElement>('[role="alertdialog"][aria-label="Unsaved voice settings"]')!
      expect(dialog).toBeTruthy()
      act(() => Array.from(dialog.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Keep editing')!.click())
      await act(async () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Save voice settings')!.click())
      expect(save).toHaveBeenCalledWith({ mode: 'server', serverBaseUrl: 'https://api.openai.com', serverEndpoint: '/v1/audio/transcriptions', serverModel: 'whisper-1', apiKeyEnv: 'OPENAI_API_KEY' })
      expect(useAppStore.getState().voiceInputCapabilities).toBe(capabilities)
      expect(host.querySelector<HTMLInputElement>('input[type="password"]')).toBeNull()
      expect(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Save voice settings')!.disabled).toBe(true)
      act(() => host.querySelector<HTMLButtonElement>('nav [aria-label="Memory settings"]')!.click())
      expect(host.querySelector('[aria-label="Unsaved voice settings"]')).toBeNull()
      expect(host.querySelector('[aria-label="Default memory level"]')).toBeTruthy()
    } finally { act(() => root.unmount()); host.remove() }
  })

  describe('pages with Save and Discard', () => {
    const button = (name: string) => Array.from(document.querySelectorAll<HTMLButtonElement>('button')).find((item) => (item.getAttribute('aria-label') || item.textContent?.trim()) === name)!
    const input = (name: string) => document.querySelector<HTMLInputElement>(`input[aria-label="${name}"]`)!
    const click = async (name: string) => { await act(async () => button(name).click()) }
    const type = (name: string, value: string) => act(() => {
      input(name).focus()
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input(name), value)
      input(name).dispatchEvent(new Event('input', { bubbles: true }))
    })
    const escape = () => act(() => { document.activeElement!.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })) })
    const choose = async (menu: string, option: string) => {
      await click(menu)
      await act(async () => Array.from(document.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((item) => item.textContent?.includes(option))!.click())
    }
    const prompt = (title: string) => document.querySelector(`[role="alertdialog"][aria-label="${title}"]`)
    const close = async (page: { current: SettingsHandle | null }) => { await act(async () => page.current!.requestClose()) }

    const original = useAppStore.getState()
    const show = (section: string) => {
      const page = createRef<SettingsHandle>()
      const host = document.createElement('div')
      document.body.appendChild(host)
      const root = createRoot(host)
      act(() => root.render(<SettingsModal ref={page} />))
      act(() => host.querySelector<HTMLButtonElement>(`nav [aria-label="${section}"]`)!.click())
      return { page, done: () => {
        act(() => root.unmount())
        host.remove()
        useAppStore.setState({ setSessionMemoryLevel: original.setSessionMemoryLevel, setHostAdmission: original.setHostAdmission, setSettingsOpen: original.setSettingsOpen })
      } }
    }

    it('keeps memory edits in a draft until they are saved together', async () => {
      const memory = vi.fn(async (patch: object) => { useAppStore.setState(patch); return true })
      const chat = vi.fn(async (_id: string, _level: string) => true)
      useAppStore.setState({ setMemorySettings: memory, setSessionMemoryLevel: chat })
      const { page, done } = show('Memory settings')
      try {
        const saved = input('Idle delay (seconds)').value
        type('Idle delay (seconds)', '900')
        await choose('Current chat memory policy', 'Read only')
        expect(memory).not.toHaveBeenCalled()
        expect(chat).not.toHaveBeenCalled()
        await click('Discard')
        expect(input('Idle delay (seconds)').value).toBe(saved)
        expect(button('Current chat memory policy').textContent).toContain('Default')
        expect(button('Save memory settings').disabled).toBe(true)

        type('Idle delay (seconds)', '900')
        await choose('Current chat memory policy', 'Read only')
        await close(page)
        expect(prompt('Unsaved memory settings')).toBeTruthy()
        await click('Keep editing')
        expect(input('Idle delay (seconds)').value).toBe('900')
        await act(async () => button('Goal loops').click())
        expect(prompt('Unsaved memory settings')).toBeTruthy()
        await click('Save and leave')
        expect(memory).toHaveBeenCalledWith({ memoryIdleDelaySeconds: 900 })
        expect(chat).toHaveBeenCalledWith(useAppStore.getState().activeSessionId, 'readOnly')
        expect(input('Idle delay (seconds)')).toBeNull()
      } finally { done() }
    })

    it('keeps a chat memory choice with its chat when another chat becomes current', async () => {
      const chat = vi.fn(async (_id: string, _level: string) => true)
      useAppStore.setState((state) => ({ setSessionMemoryLevel: chat, sessions: [...state.sessions, { ...state.sessions[0], id: 'chat-2' }] }))
      const { page, done } = show('Memory settings')
      try {
        await choose('Current chat memory policy', 'Read only')
        act(() => useAppStore.setState({ activeSessionId: 'chat-2' }))
        expect(button('Current chat memory policy').textContent).toContain('Default')
        await close(page)
        expect(prompt('Unsaved memory settings')).toBeTruthy()
        await click('Save and leave')
        expect(chat.mock.calls).toEqual([['chat-1', 'readOnly']])
      } finally { done() }
    })

    it('keeps memory edits when the save fails', async () => {
      useAppStore.setState({ setMemorySettings: vi.fn(async () => false) })
      const { page, done } = show('Memory settings')
      try {
        type('Recall budget (bytes)', '8192')
        // Leaving by shortcut never blurs the field, so its typed text still counts.
        await close(page)
        expect(prompt('Unsaved memory settings')).toBeTruthy()
        await click('Save and leave')
        expect(prompt('Unsaved memory settings')).toBeTruthy()
        await click('Keep editing')
        expect(input('Recall budget (bytes)').value).toBe('8192')
        expect(button('Save memory settings').disabled).toBe(false)
      } finally { done() }
    })

    it.each(['Save', 'Save and leave', 'Discard'] as const)('counts memory values whose save was not confirmed as unsaved, so %s works', async (way) => {
      const saved = { memoryEnabledDefault: true, memoryLevelDefault: 'strict', memoryIdleDelaySeconds: 60, memoryRecallBudgetBytes: 2048, goalMaxLoopIterations: 200, goalTokenBudget: 0, acpSetupInactivityTimeoutSeconds: 600,
        acpTurnOutputLimitMiB: 1024, activeTurnInactivityTimeoutSeconds: 1800, toolCallTimeoutSeconds: 7200, streamLoopRepeatLimit: 20, memoryWorkerBindings: {}, permissionReviewerProviderId: '', permissionReviewerModelId: '' }
      const scope = '11111111-1111-4111-8111-111111111111'
      const sent: Record<string, unknown>[] = []
      let busy = true
      window.cefQuery = ({ request, onSuccess }) => {
        const { action, payload } = JSON.parse(request)
        if (action === 'getMemorySettings') { onSuccess(JSON.stringify({ scope, revision: 0, primaryValidated: true, values: saved })); return }
        if (action !== 'setMemorySettings') { onSuccess('{}'); return }
        sent.push(payload)
        onSuccess(JSON.stringify({ memoryRequestId: payload.memoryRequestId, scope, revision: busy ? 0 : 1, ...(busy ? { outcome: 'unknown', primaryValidated: false }
          : { outcome: 'committed', primaryValidated: true, values: { ...saved, memoryIdleDelaySeconds: payload.idleDelaySeconds, memoryWorkerBindings: payload.workerBindings } }) }))
      }
      useAppStore.setState({ ...saved, memoryLevelDefault: 'strict', memorySettingsUnconfirmedFields: [], setMemorySettings: original.setMemorySettings })
      const { page, done } = show('Memory settings')
      try {
        type('Idle delay (seconds)', '900')
        await choose('Gemini memory worker provider', 'Codex')
        await close(page)
        await click('Save and leave')
        expect(useAppStore.getState().memorySettingsUnconfirmedFields).toEqual(['memoryIdleDelaySeconds', 'memoryWorkerBindings'])
        // The value is still waiting to be saved, so the page can neither be left silently nor lose it.
        expect(prompt('Unsaved memory settings')).toBeTruthy()
        busy = false
        if (way !== 'Save and leave') await click('Keep editing')
        expect(input('Idle delay (seconds)').value).toBe('900')
        expect(button('Discard').disabled).toBe(false)
        await click(way === 'Save' ? 'Save memory settings' : way)
        const request = expect.objectContaining({ idleDelaySeconds: 900, workerBindings: { 'gemini-cli': { workerProviderId: 'codex-cli', workerModelId: '' } } })
        expect(sent).toEqual(way === 'Discard' ? [request] : [request, request])
        expect(useAppStore.getState()).toMatchObject({ memoryIdleDelaySeconds: way === 'Discard' ? 60 : 900, memorySettingsUnconfirmedFields: [] })
        if (way === 'Save and leave') { expect(prompt('Unsaved memory settings')).toBeNull(); return }
        expect(input('Idle delay (seconds)').value).toBe(way === 'Discard' ? '60' : '900')
        expect(button('Save memory settings').disabled).toBe(true)
      } finally { done() }
    })

    it('restores a number field on Escape without closing Settings', () => {
      const setSettingsOpen = vi.fn()
      useAppStore.setState({ setSettingsOpen })
      const { done } = show('Memory settings')
      try {
        const saved = input('Idle delay (seconds)').value
        type('Idle delay (seconds)', '900')
        escape()
        expect(input('Idle delay (seconds)').value).toBe(saved)
        expect(setSettingsOpen).not.toHaveBeenCalled()
        expect(button('Save memory settings').disabled).toBe(true)
        escape()
        expect(setSettingsOpen).toHaveBeenCalledWith(false)
      } finally { done() }
    })

    it('asks before unsaved host limits are lost', async () => {
      const setHostAdmission = vi.fn(async (_limits: object) => 'The settings file is read-only.')
      const setSettingsOpen = vi.fn()
      useAppStore.setState({ setHostAdmission, setSettingsOpen })
      const { page, done } = show('Compute pools')
      try {
        type('Remote computers', '12')
        await act(async () => button('Memory settings').click())
        expect(prompt('Unsaved host limits')).toBeTruthy()
        await click('Keep editing')
        expect(input('Remote computers').value).toBe('12')
        await close(page)
        await click('Save and leave')
        expect(setHostAdmission).toHaveBeenCalledWith(expect.objectContaining({ remoteSlotLimit: 12 }))
        expect(prompt('Unsaved host limits')!.textContent).toContain('The settings file is read-only.')
        expect(setSettingsOpen).not.toHaveBeenCalled()
        await act(async () => Array.from(prompt('Unsaved host limits')!.querySelectorAll('button')).find((item) => item.textContent === 'Discard')!.click())
        expect(setSettingsOpen).toHaveBeenCalledWith(false)
      } finally { done() }
    })

    it('asks before unsaved typography is lost, also when the theme editor would replace the page', async () => {
      const { page, done } = show('Appearance')
      try {
        type('Message input font size', '18')
        await close(page)
        expect(prompt('Unsaved typography')).toBeTruthy()
        await click('Keep editing')
        await click('Add theme')
        expect(prompt('Unsaved typography')).toBeTruthy()
        expect(input('Theme name')).toBeNull()
        await click('Keep editing')
        expect(input('Message input font size').value).toBe('18')
      } finally { done() }
    })
  })

  it('asks on Escape as soon as import filters have unsaved edits', async () => {
    const setSettingsOpen = vi.fn()
    const original = useAppStore.getState().setSettingsOpen
    useAppStore.setState({ setSettingsOpen })
    const { host, root } = renderModal()
    try {
      act(() => host.querySelector<HTMLButtonElement>('nav [aria-label="Chat data"]')!.click())
      const field = host.querySelector<HTMLTextAreaElement>('#native-import-title-prefixes')!
      act(() => {
        field.focus()
        Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype, 'value')!.set!.call(field, '[robot]')
        field.dispatchEvent(new Event('input', { bubbles: true }))
      })
      act(() => { field.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })) })
      expect(setSettingsOpen).not.toHaveBeenCalled()
      expect(document.body.querySelector('[role="alertdialog"]')).toBeTruthy()
    } finally { useAppStore.setState({ setSettingsOpen: original }); act(() => root.unmount()); host.remove() }
  })

  it('binds provider saves to the selected host and retains a failed draft for retry', async () => {
    const save = vi.fn(async (_request: import('../../store/cpp/types').ProviderAvailabilityRequest) => false)
    useAppStore.setState({ executionHosts: [{ id: 'local', label: 'This computer', transport: 'local' }, { id: 'lab', label: 'Lab', transport: 'ssh', sshAlias: 'lab' }], providerAvailability: [{ providerId: 'codex-cli', executionHostId: 'local', enabled: false }], setProviderAvailability: save })
    const { host, root } = renderModal()
    try {
      act(() => host.querySelector<HTMLButtonElement>('nav [aria-label="Codex"]')!.click())
      const availability = () => host.querySelector<HTMLInputElement>('input[aria-label="Codex available"]')!
      expect(availability().checked).toBe(false)
      act(() => useAppStore.getState().setSettingsScopeHostId('lab'))
      expect(availability().checked).toBe(true)
      act(() => availability().click())
      const saveButton = () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Save provider settings')!
      await act(async () => saveButton().click())
      expect(save).toHaveBeenCalledWith({ providerId: 'codex-cli', executionHostId: 'lab', enabled: false })
      expect(failures.some((failure) => JSON.stringify(failure).includes('Could not save provider settings'))).toBe(true)
      expect(availability().checked).toBe(false)
      expect(saveButton().disabled).toBe(false)
      save.mockImplementation(async (request) => { useAppStore.setState((state) => ({ providerAvailability: [...state.providerAvailability, request] })); return true })
      await act(async () => saveButton().click())
      expect(useAppStore.getState().providerAvailability).toEqual([{ providerId: 'codex-cli', executionHostId: 'local', enabled: false }, { providerId: 'codex-cli', executionHostId: 'lab', enabled: false }])
      expect(saveButton().disabled).toBe(true)
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('offers accessible Default recovery for an unavailable saved Gemini default effort', () => {
    const save = vi.fn(async () => true)
    useAppStore.setState({
      providerChatDefaults: { 'gemini-cli': { modelId: 'auto-gemini-3', reasoningEffort: 'high', serviceTier: '', approvalMode: 'default', commandSafetyTier: 'off', memoryLevel: 'default', memoryEnabled: true, smallModelMode: false } },
      setProviderChatDefaults: save,
      providerModelCatalogs: [], acpBindingBySessionId: {},
    })
    const { host, root } = renderModal()
    try {
      act(() => host.querySelector<HTMLButtonElement>('[aria-label="Chat defaults"]')?.click())
      openProviderSection(host, 'Gemini')
      act(() => host.querySelector<HTMLButtonElement>('[aria-label="Show Gemini chat defaults"]')?.click())
      const trigger = host.querySelector<HTMLButtonElement>('[aria-label="Gemini default reasoning"]')
      expect(trigger).not.toBeNull()
      expect(trigger!.textContent).toContain('unavailable')
      act(() => trigger!.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
      const list = document.body.querySelector<HTMLElement>('[role="listbox"][aria-label="Gemini default reasoning"]')!
      expect(list.querySelector<HTMLButtonElement>('[role="option"][disabled]')?.textContent).toContain('unavailable')
      const clear = list.querySelector<HTMLButtonElement>('[role="option"]:not([disabled])')!
      expect(document.activeElement).toBe(clear)
      // Native button activation is a click; JSDOM does not synthesize it from Enter.
      act(() => clear.click())
      expect(save).toHaveBeenCalledWith(expect.objectContaining({ providerChatDefaults: expect.objectContaining({ 'gemini-cli': expect.objectContaining({ reasoningEffort: '' }) }) }), '*')
    } finally { act(() => root.unmount()); host.remove() }
  })

})
