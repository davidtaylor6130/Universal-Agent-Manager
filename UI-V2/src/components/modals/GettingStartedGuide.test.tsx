import { readFileSync } from 'node:fs'
import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { GettingStartedGuide } from './GettingStartedGuide'
import { useAppStore } from '../../store/useAppStore'
import type { CliVersionProviderState } from '../../store/cpp/types'
import { APP_FAILURE_EVENT } from '../../utils/appFailure'
import { fallbackProviderForId } from '../../utils/providerMetadata'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
let host: HTMLDivElement
let root: ReturnType<typeof createRoot>
let requests: { action: string; payload?: Record<string, unknown> }[]
let failing: string[]
const before = useAppStore.getState()
const onNewChat = vi.fn()
const actions = () => requests.map((request) => request.action)
const dialog = () => document.body.querySelector<HTMLElement>('.uam-overlay:not([data-state="closed"]) [role="dialog"]')
// The step that is leaving stays on screen for its exit; only the arriving one counts.
const step = () => dialog()!.querySelector<HTMLElement>('.uam-swap__in')!
const button = (label: string) => Array.from(dialog()!.querySelectorAll<HTMLButtonElement>('button')).find((item) => !item.closest('[aria-hidden="true"]') && ((item.querySelector('.uam-btn__label') ?? item).textContent === label || item.getAttribute('aria-label') === label))!
const click = (label: string) => act(async () => button(label).click())
const next = async (times = 1) => { for (let index = 0; index < times; index++) await click('Next') }
const progress = () => dialog()!.querySelector('[role="status"]')!.textContent
const title = () => dialog()!.querySelector('h2')!.textContent
const tool = (providerId: string, extra: Partial<CliVersionProviderState> = {}): CliVersionProviderState => ({ providerId, installedVersion: '1.2.3', selectedVersion: '1.2.3', availableVersions: [], preferredVersion: '1.3.0', status: 'verified', message: '', running: false, installMethod: 'npm', lastCommand: '', lastOutput: '', ...extra })
const missing = (providerId: string, extra: Partial<CliVersionProviderState> = {}) => tool(providerId, { installedVersion: '', selectedVersion: '', status: 'unavailable', ...extra })
const setTools = (...providers: CliVersionProviderState[]) => act(() => useAppStore.setState({ cliVersionManager: { providers } }))
const radio = (label: string) => Array.from(step().querySelectorAll<HTMLInputElement>('input[type="radio"]')).find((input) => input.closest('label')!.textContent!.startsWith(label))!

describe('getting started guide', () => {
  beforeEach(() => {
    requests = []
    failing = []
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const parsed = JSON.parse(request)
      requests.push(parsed)
      if (failing.includes(parsed.action)) onFailure(500, 'Disk full')
      else if (parsed.action === 'browseFolderDirectory') onSuccess('{"selectedPath":"/Users/me/code/shop"}')
      else if (parsed.action === 'createFolder') onSuccess(JSON.stringify({ id: 'f-new', title: parsed.payload.title, directory: parsed.payload.directory }))
      else onSuccess('{}')
    }
    useAppStore.setState({
      gettingStartedPending: true, gettingStartedView: 'auto', isSettingsOpen: false, requestedSettingsSection: null, isNewChatModalOpen: false,
      providers: ['codex-cli', 'claude-cli', 'antigravity-cli'].map(fallbackProviderForId), providerAvailability: [], providerChatDefaults: {}, folders: [],
      executionHosts: [{ id: 'local', label: 'This computer', transport: 'local' } as never],
      cliVersionManager: { providers: [tool('codex-cli'), missing('claude-cli'), tool('antigravity-cli')] },
    })
    host = document.body.appendChild(document.createElement('div'))
    root = createRoot(host)
    onNewChat.mockClear()
    act(() => root.render(<GettingStartedGuide onNewChat={onNewChat} />))
  })
  afterEach(() => {
    act(() => root.unmount())
    host.remove()
    delete window.cefQuery
    useAppStore.setState(before, true)
  })

  it('walks through every step without asking for a choice, and saves nothing on the way', async () => {
    expect(progress()).toBe('Step 1 of 5')
    expect(step().textContent).toContain('UAM does not edit them')
    expect(button('Back').disabled).toBe(true)
    const titles = [title()]
    for (let index = 2; index <= 5; index++) {
      await next()
      expect(progress()).toBe(`Step ${index} of 5`)
      // Each step starts at its title, so a screen reader reads it.
      expect(document.activeElement?.textContent).toBe(title())
      titles.push(title())
    }
    expect(titles).toEqual(['Welcome to UAM', 'Choose your AI tools', 'Choose when chats ask you', 'Add a workspace', 'Your setup'])
    expect(button('Next')).toBeUndefined()
    await click('Back')
    expect(progress()).toBe('Step 4 of 5')
    expect(actions()).toEqual([])
  })

  it.each(['Close getting started', 'Escape'])('%s closes it for this run and leaves it due at the next start', async (how) => {
    await next()
    if (how === 'Escape') act(() => { window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })) })
    else await click(how)
    expect(dialog()).toBeNull()
    expect(actions()).toEqual([])
    expect(useAppStore.getState().gettingStartedPending).toBe(true)
  })

  it('is over for good after Skip setup, and starts at step 1 when opened from About', async () => {
    await click('Skip setup')
    expect(dialog()).toBeNull()
    expect(actions()).toEqual(['dismissGettingStarted'])
    // A state push that still carries the old value must not bring it back in this window.
    act(() => useAppStore.setState({ gettingStartedPending: true }))
    expect(dialog()).toBeNull()

    act(() => useAppStore.setState({ gettingStartedPending: false }))
    act(() => useAppStore.getState().openGettingStarted())
    expect(progress()).toBe('Step 1 of 5')
    // Nothing is left to skip once setup is over.
    expect(button('Skip setup')).toBeUndefined()
    await next(4)
    await click('Finish')
    expect(dialog()).toBeNull()
    expect(actions()).toEqual(['dismissGettingStarted'])
  })

  it('stays away when it is not a first run', () => {
    act(() => useAppStore.setState({ gettingStartedPending: false }))
    expect(dialog()).toBeNull()
  })

  it('shows what was found and saves a switched-off tool on Next', async () => {
    await next()
    expect(step().textContent).toContain('Found 1.2.3')
    expect(step().textContent).toContain('Not found on this computer')
    const use = () => step().querySelector<HTMLInputElement>('input[aria-label="Use Claude"]') ?? Array.from(step().querySelectorAll<HTMLInputElement>('input[type="checkbox"]'))[1]
    await act(async () => use().click())
    expect(actions()).toEqual([])
    // The choice survives going back before it is saved.
    await click('Back')
    await next()
    expect(use().checked).toBe(false)

    failing = ['setProviderAvailability']
    await next()
    expect(progress()).toBe('Step 2 of 5')
    expect(dialog()!.querySelector('[role="alert"]')?.textContent).toBe('Could not save provider settings. Try again.')
    expect(document.activeElement).toBe(button('Next'))

    failing = []
    await next()
    expect(progress()).toBe('Step 3 of 5')
    expect(requests.at(-1)).toMatchObject({ action: 'setProviderAvailability', payload: { providerId: 'claude-cli', executionHostId: 'local', enabled: false } })
  })

  it('installs a missing tool in its row after a confirmation', async () => {
    await next()
    await click('Download Claude CLI')
    expect(step().textContent).toContain('Install Claude 1.3.0 using npm?')
    await click('Cancel')
    expect(document.activeElement).toBe(button('Download Claude CLI'))
    expect(actions()).toEqual([])
    await click('Download Claude CLI')
    await click('Install')
    expect(requests.at(-1)).toMatchObject({ action: 'applyCliProviderVersion', payload: { providerId: 'claude-cli', version: '1.3.0' } })
    setTools(missing('claude-cli', { status: 'installing', running: true }))
    expect(step().textContent).toContain('Installing…')
    setTools(missing('claude-cli', { lastInstallStatus: 'failed', lastOutput: 'npm ERR!' }))
    expect(step().textContent).toContain('Installation failed')
    setTools(missing('claude-cli', { installMethod: 'unknown' }))
    expect(step().textContent).toContain('Install it yourself, then check again.')
    expect(button('Download Claude CLI')).toBeUndefined()
    expect(progress()).toBe('Step 2 of 5')
  })

  it('looks for tools that were never checked, and again on request', async () => {
    setTools(tool('codex-cli', { status: 'unknown', installedVersion: '' }))
    await next()
    expect(actions()).toEqual(['refreshAllCliProviderVersions'])
    setTools(tool('codex-cli'))
    await click('Check again')
    expect(actions()).toEqual(['refreshAllCliProviderVersions', 'refreshAllCliProviderVersions'])
  })

  it('keeps focus on Check again while the check it started runs', async () => {
    await next()
    act(() => button('Check again').focus())
    await click('Check again')
    setTools(tool('codex-cli', { status: 'checking', running: true }), missing('claude-cli'))
    expect(document.activeElement).toBe(button('Check again'))
    expect(button('Check again').getAttribute('aria-disabled')).toBe('true')
    await click('Check again')
    expect(actions()).toEqual(['refreshAllCliProviderVersions'])
    setTools(tool('codex-cli'), missing('claude-cli'))
    expect(document.activeElement).toBe(button('Check again'))
    expect(button('Check again').hasAttribute('aria-disabled')).toBe(false)
  })

  it('leaves focus where it is when anything but Next fails', async () => {
    failing = ['refreshAllCliProviderVersions', 'applyCliProviderVersion']
    await next()
    act(() => button('Check again').focus())
    await click('Check again')
    expect(dialog()!.querySelector('[role="alert"]')?.textContent).toBe('Could not check your AI tools. Try again.')
    expect(document.activeElement).toBe(button('Check again'))
    await click('Download Claude CLI')
    await click('Install')
    expect(dialog()!.querySelector('[role="alert"]')?.textContent).toBe('Installation could not start. Try again.')
    expect(document.activeElement).not.toBe(button('Next'))
  })

  it('offers a second install only where UAM would start it', async () => {
    const reason = (control: HTMLElement) => document.getElementById(control.getAttribute('aria-describedby') ?? '')?.textContent
    await next()
    await click('Download Claude CLI')
    // Another package manager works on its own tools, so it blocks nothing here.
    setTools(tool('codex-cli', { status: 'installing', running: true, installMethod: 'homebrew-cask' }), missing('claude-cli'), missing('antigravity-cli'))
    for (const label of ['Download Claude CLI', 'Install', 'Download Antigravity CLI']) expect(button(label).hasAttribute('aria-disabled'), label).toBe(false)

    setTools(tool('codex-cli', { status: 'installing', running: true }), missing('claude-cli'), missing('antigravity-cli'))
    for (const label of ['Download Claude CLI', 'Install', 'Download Antigravity CLI']) {
      expect(button(label).getAttribute('aria-disabled'), label).toBe('true')
      expect(reason(button(label)), label).toBe('Wait until Codex is installed.')
    }
    await click('Install')
    expect(actions()).toEqual([])
    act(() => button('Download Antigravity CLI').focus())
    setTools(tool('codex-cli'), missing('claude-cli'), missing('antigravity-cli'))
    expect(document.activeElement).toBe(button('Download Antigravity CLI'))
    await click('Install')
    expect(actions()).toEqual(['applyCliProviderVersion'])
  })

  it('saves one permission level for every tool that takes one', async () => {
    useAppStore.setState({ defaultNewChatProviderId: 'codex-cli', providerChatDefaults: { 'claude-cli': { modelId: 'opus', approvalMode: 'default', commandSafetyTier: 'off', memoryEnabled: true, reasoningEffort: '', serviceTier: '' } } })
    await next(2)
    expect(radio('Ask every time').checked).toBe(true)
    expect(step().textContent).toContain('Antigravity: change this in the tool itself.')
    await act(async () => radio('YOLO').click())
    expect(step().textContent).toContain('YOLO does not ask first.')
    await act(async () => radio('Accept edits').click())
    expect(actions()).toEqual([])
    failing = ['setProviderChatDefaults']
    await next()
    expect(progress()).toBe('Step 3 of 5')
    expect(dialog()!.querySelector('[role="alert"]')?.textContent).toBe('Could not save the permission level. Try again.')
    expect(radio('Accept edits').checked).toBe(true)
    failing = []
    await next()
    const { defaults } = requests.at(-1)!.payload as { defaults: Record<string, { commandSafetyTier: string; modelId: string }> }
    expect(defaults['codex-cli'].commandSafetyTier).toBe('acceptEdits')
    expect(defaults['claude-cli']).toMatchObject({ commandSafetyTier: 'acceptEdits', modelId: 'opus' })
    expect(defaults['antigravity-cli']).toBeUndefined()
    await next()
    expect(step().textContent).toContain('Accept edits')
  })

  it('leaves levels that differ alone until one is chosen', async () => {
    useAppStore.setState({ providerChatDefaults: { 'claude-cli': { modelId: '', approvalMode: 'default', commandSafetyTier: 'aiReview', memoryEnabled: true, reasoningEffort: '', serviceTier: '' } } })
    await next(2)
    expect(step().querySelector('input:checked')).toBeNull()
    expect(step().textContent).toContain('start with different levels now')
    await next(2)
    expect(actions()).toEqual([])
    expect(step().textContent).toContain('Different for each AI tool')
  })

  it('explains saved Codex rules without leaving the step', async () => {
    await next(2)
    expect(step().textContent).toContain('Commands you already allowed in Codex still run without asking')
    await click('Learn more')
    expect(step().textContent).toContain('.codex/rules')
    expect(progress()).toBe('Step 3 of 5')
    expect(useAppStore.getState().isSettingsOpen).toBe(false)
  })

  it('adds a workspace from a chosen folder and refuses the same one twice', async () => {
    await next(3)
    expect(step().textContent).toContain('Any folder you add to UAM.')
    expect(step().textContent).toContain('A folder whose changes Git or SVN keeps track of')
    await click('Choose folder')
    expect(requests.at(-1)).toMatchObject({ action: 'createFolder', payload: { title: 'shop', directory: '/Users/me/code/shop', executionHostId: 'local' } })
    expect(step().textContent).toContain('/Users/me/code/shop')
    await click('Add another folder')
    expect(actions().filter((action) => action === 'createFolder')).toHaveLength(1)
    expect(dialog()!.querySelector('[role="alert"]')?.textContent).toBe('That folder is already a workspace.')
    await next()
    expect(step().textContent).toContain('shop')
    expect(dialog()!.querySelector('[role="alert"]')).toBeNull()
  })

  it('keeps Add another folder inside the window when a folder path is long', async () => {
    const style = document.createElement('style')
    style.textContent = ['src/components/settings/settings-shell.css', 'src/components/modals/getting-started.css'].map((path) => readFileSync(path, 'utf8')).join('\n')
    document.head.appendChild(style)
    try {
      const directory = '/Users/me/'.padEnd(200, 'folder/')
      act(() => useAppStore.setState({ folders: [{ id: 'long', name: 'shop', parentId: null, directory, isExpanded: true, createdAt: new Date() }] }))
      await next(3)
      expect(step().textContent).toContain(directory)
      // jsdom has no layout. A grid column without minmax(0, …) takes the width of its longest line, which pushes the button out.
      const columns: string[] = []
      for (let item = button('Add another folder').parentElement!; item !== step(); item = item.parentElement!) {
        const { display, gridTemplateColumns } = getComputedStyle(item)
        if (display === 'grid') columns.push(gridTemplateColumns)
      }
      expect(columns).toEqual(['minmax(0, 1fr)', 'minmax(0, 1fr)'])
    } finally { style.remove() }
  })

  it('stays on the workspace step with an error when the folder could not be added', async () => {
    vi.spyOn(console, 'error').mockImplementation(() => {})
    failing = ['createFolder']
    await next(3)
    await click('Choose folder')
    expect(progress()).toBe('Step 4 of 5')
    expect(dialog()!.querySelector('[role="alert"]')?.textContent).toBe('The workspace could not be created. Try another folder.')
    vi.restoreAllMocks()
  })

  it('ends in New chat', async () => {
    await next(4)
    expect(step().textContent).toContain('Codex, Antigravity')
    await click('New chat')
    expect(dialog()).toBeNull()
    expect(actions()).toEqual(['dismissGettingStarted'])
    expect(onNewChat).toHaveBeenCalledOnce()
  })

  it('leaves a tool that is too old out of what is set up', async () => {
    setTools(tool('codex-cli', { status: 'known-incompatible' }), missing('claude-cli'), tool('antigravity-cli'))
    await next(4)
    expect(step().textContent).toContain('Antigravity')
    expect(step().textContent).not.toContain('Codex')
  })

  it.each([
    ['Open Agents', 'agents'],
    ['Open Permission rules', 'permission-rules'],
    ['Open Central setup', 'central-configuration'],
  ])('%s ends setup on that Settings page', async (label, section) => {
    await next(4)
    await click(label)
    expect(dialog()).toBeNull()
    expect(actions()).toEqual(['dismissGettingStarted'])
    expect(useAppStore.getState()).toMatchObject({ isSettingsOpen: true, requestedSettingsSection: section })
  })

  it('stays closed and says so when finishing could not be saved', async () => {
    failing = ['dismissGettingStarted']
    const failed = vi.fn()
    window.addEventListener(APP_FAILURE_EVENT, failed)
    await click('Skip setup')
    window.removeEventListener(APP_FAILURE_EVENT, failed)
    expect(dialog()).toBeNull()
    expect(failed).toHaveBeenCalledTimes(1)
  })
})
