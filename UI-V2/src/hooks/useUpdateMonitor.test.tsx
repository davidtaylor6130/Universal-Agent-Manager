import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { UPDATE_CHECK_INTERVAL_MS } from '../services/updateCatalog'
import { useAppStore } from '../store/useAppStore'
import { useUpdateMonitor } from './useUpdateMonitor'
import { UpdatesPanel } from '../components/layout/UpdatesPanel'
import type { CliVersionProviderState } from '../store/cpp/types'
import { APP_FAILURE_EVENT, type AppFailure } from '../utils/appFailure'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

function Probe() {
  useUpdateMonitor()
  return null
}

const DAY_MS = 24 * 60 * 60 * 1000

/** Serves a full npm document whose versions were published the given number of days ago. */
function stubNpmRegistry(versions: Record<string, { daysAgo: number; deprecated?: string }>) {
  const fetchMock = vi.fn(async (input: RequestInfo | URL) => {
    if (!String(input).startsWith('https://registry.npmjs.org/')) return { ok: false, json: async () => ({}) }
    return { ok: true, json: async () => ({
      versions: Object.fromEntries(Object.entries(versions).map(([version, entry]) => [version, { version, ...(entry.deprecated ? { deprecated: entry.deprecated } : {}) }])),
      time: Object.fromEntries(Object.entries(versions).map(([version, entry]) => [version, new Date(Date.now() - entry.daysAgo * DAY_MS).toISOString()])),
    }) }
  })
  vi.stubGlobal('fetch', fetchMock)
  return fetchMock
}

describe('useUpdateMonitor', () => {
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    delete window.cefQuery
  })

  it.each(['single', 'all'] as const)('shows the native helper installation error for %s updates', async (mode) => {
    const previous = useAppStore.getState()
    const remoteHost = { id: 'alpha', label: 'Windows workstation', transport: 'ssh' as const, sshAlias: 'alpha', runnerStatus: 'ready' as const, runnerVersion: '4.9.0-alpha-9', platform: 'windows', architecture: 'x86_64', lastSeenAt: '' }
    useAppStore.setState({ updateChecksEnabled: false, executionHosts: [remoteHost] })
    const detail = 'Stop or finish work running on this host before updating its helper.'
    window.cefQuery = ({ onFailure }) => onFailure(409, detail)
    const updates = [{ id: 'remote-helper-alpha', remoteHostId: 'alpha', name: 'Windows workstation SSH helper', currentVersion: '4.9.0-alpha-9', latestVersion: '4.9.0-alpha-19', url: '', installable: true }]
    const failures: AppFailure[] = []
    const listen = (event: Event) => failures.push((event as CustomEvent<AppFailure>).detail)
    window.addEventListener(APP_FAILURE_EVENT, listen)
    function Panel() { return <UpdatesPanel monitor={{ ...useUpdateMonitor(), updates }} onClose={() => {}} /> }
    const host = document.createElement('div')
    const root = createRoot(host)
    try {
      await act(async () => root.render(<Panel />))
      const label = mode === 'all' ? 'Update everything' : 'Update Windows workstation SSH helper to 4.9.0-alpha-19'
      await act(async () => host.querySelector<HTMLButtonElement>(`button[aria-label="${label}"]`)!.click())
      expect(failures).toEqual([expect.objectContaining({ message: 'Windows workstation SSH helper update failed', detail })])
      expect(host.querySelector('button[aria-label="Retry Windows workstation SSH helper update to 4.9.0-alpha-19"]')).not.toBeNull()
    } finally {
      window.removeEventListener(APP_FAILURE_EVENT, listen)
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('clears a helper update from the panel when native install succeeds before its state push', async () => {
    const previous = useAppStore.getState()
    const remoteHost = { id: 'homelab', label: 'Homelab', transport: 'ssh' as const, sshAlias: 'homelab', runnerStatus: 'ready' as const, runnerVersion: '4.9.0-beta-32', platform: 'linux', architecture: 'x86_64', lastSeenAt: '', runnerProtocolVersion: 3 }
    useAppStore.setState({
      appVersion: '4.9.0-beta-33',
      runnerProtocolVersion: 3,
      updateChecksEnabled: false,
      executionHosts: [remoteHost],
    })
    window.cefQuery = ({ onSuccess }) => onSuccess('{"ok":true}')
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    try {
      act(() => root.render(<Results />))
      expect(result!.updates).toHaveLength(1)
      await act(async () => { await result!.applyRemoteHelperUpdate('homelab') })
      expect(result!.updates).toHaveLength(0)
      expect(useAppStore.getState().executionHosts[0]).toMatchObject({ runnerVersion: '4.9.0-beta-33', runnerProtocolVersion: 3 })
    } finally {
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('sends force only for Stop and update and passes the busy-host code back', async () => {
    const previous = useAppStore.getState()
    const remoteHost = { id: 'homelab', label: 'Homelab', transport: 'ssh' as const, sshAlias: 'homelab', runnerStatus: 'ready' as const, runnerVersion: '5.2.2', platform: 'linux', architecture: 'x86_64', lastSeenAt: '', runnerProtocolVersion: 3 }
    useAppStore.setState({ appVersion: '5.2.3', runnerProtocolVersion: 3, updateChecksEnabled: false, executionHosts: [remoteHost] })
    const payloads: Record<string, unknown>[] = []
    window.cefQuery = ({ request, onSuccess, onFailure }) => {
      const parsed = JSON.parse(request) as { action: string; payload: Record<string, unknown> }
      if (parsed.action !== 'installRemoteHost') { onSuccess('{}'); return }
      payloads.push(parsed.payload)
      if (parsed.payload.force) onSuccess('{"ok":true}')
      else onFailure(423, 'A provider CLI check or update is running on this host; update the helper after it finishes.')
    }
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    try {
      act(() => root.render(<Results />))
      let refused: Awaited<ReturnType<typeof result.applyRemoteHelperUpdate>> | undefined
      await act(async () => { refused = await result!.applyRemoteHelperUpdate('homelab') })
      expect(refused).toMatchObject({ ok: false, code: 423 })
      expect(payloads[0]).not.toHaveProperty('force')
      expect(result!.updates).toHaveLength(1)
      await act(async () => { await result!.applyRemoteHelperUpdate('homelab', true) })
      expect(payloads[1]).toMatchObject({ id: 'homelab', force: true })
      expect(result!.updates).toHaveLength(0)
    } finally {
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('updates two SSH helpers side by side but never the same one twice', async () => {
    const previous = useAppStore.getState()
    const computer = (id: string) => ({ id, label: id, transport: 'ssh' as const, sshAlias: id, runnerStatus: 'ready' as const, runnerVersion: '5.2.2', platform: 'linux', architecture: 'x86_64', lastSeenAt: '', runnerProtocolVersion: 3 })
    useAppStore.setState({ appVersion: '5.2.3', runnerProtocolVersion: 3, updateChecksEnabled: false, executionHosts: [computer('box'), computer('mini')] })
    const pending: Record<string, (response: string) => void> = {}
    window.cefQuery = ({ request, onSuccess }) => {
      const parsed = JSON.parse(request) as { action: string; payload: { id: string } }
      if (parsed.action === 'installRemoteHost') pending[parsed.payload.id] = onSuccess
      else onSuccess('{}')
    }
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    try {
      act(() => root.render(<Results />))
      let first: ReturnType<NonNullable<typeof result>['applyRemoteHelperUpdate']>, second: typeof first
      await act(async () => { first = result!.applyRemoteHelperUpdate('box', true) })
      // The user answers the second computer's question while the first is still installing.
      await act(async () => { second = result!.applyRemoteHelperUpdate('mini', true) })
      expect(Object.keys(pending)).toEqual(['box', 'mini'])
      expect(result!.remoteHelperUpdatingIds).toEqual(['box', 'mini'])
      expect(await result!.applyRemoteHelperUpdate('mini')).toEqual({ ok: false, error: 'This SSH helper is already being updated.' })
      await act(async () => { pending.box('{"ok":true}'); await first })
      expect(result!.remoteHelperUpdatingIds).toEqual(['mini'])
      await act(async () => { pending.mini('{"ok":true}'); await second })
      expect(result!.remoteHelperUpdatingIds).toEqual([])
    } finally {
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('runs a computer\'s CLI updates to their end, and only that computer\'s', async () => {
    const previous = useAppStore.getState()
    const cli = (providerId: string, installAttempt: number, extra = {}) => ({ providerId, executionHostId: 'box', executionHostName: 'box', installedVersion: '1.0.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'unknown' as const, message: '', running: false, lastCommand: '', lastOutput: '', installAttempt, ...extra })
    const push = (...remoteProviders: ReturnType<typeof cli>[]) => act(async () => useAppStore.setState({ cliVersionManager: { providers: [], remoteProviders } }))
    const box = { id: 'box', label: 'box', transport: 'ssh' as const, sshAlias: 'box', runnerStatus: 'ready' as const, runnerVersion: '5.2.2', platform: 'linux', architecture: 'x86_64', lastSeenAt: '', runnerProtocolVersion: 3 }
    useAppStore.setState({ updateChecksEnabled: false, executionHosts: [box] })
    const actions: string[] = []
    window.cefQuery = ({ request, onSuccess }) => { actions.push((JSON.parse(request) as { action: string }).action); onSuccess('{}') }
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    const targets = ['codex-cli', 'claude-cli'].map((providerId) => ({ providerId, latestVersion: '2.0.0', executionHostId: 'box' }))
    try {
      act(() => root.render(<Results />))
      await push(cli('codex-cli', 1), cli('claude-cli', 0))
      const done = vi.fn()
      await act(async () => { void result!.finishProviderUpdates(targets).then(done) })
      // Accepted, but native has not pushed the start yet.
      expect(done).not.toHaveBeenCalled()
      await push(cli('codex-cli', 2, { running: true }), cli('claude-cli', 1, { running: true }))
      // Codex is done while Claude still installs; then Codex is verified.
      await push(cli('codex-cli', 2), cli('claude-cli', 1, { running: true }))
      await push(cli('codex-cli', 2, { running: true }), cli('claude-cli', 1))
      // Claude's own verification still waits behind another computer's check.
      await push(cli('codex-cli', 2), cli('claude-cli', 1, { lastInstallStatus: 'succeeded', checkQueued: true }))
      expect(done).not.toHaveBeenCalled()
      await push(cli('codex-cli', 2), cli('claude-cli', 1), cli('codex-cli', 5, { executionHostId: 'mini', running: true }))
      expect(done).toHaveBeenCalledWith(expect.objectContaining({ ok: true }))

      // Nothing left to verify after a failed install, whose computer may not answer at all.
      const failed = vi.fn()
      await act(async () => { void result!.finishProviderUpdates(targets).then(failed) })
      await push(cli('codex-cli', 3, { lastInstallStatus: 'failed', checkQueued: true }), cli('claude-cli', 2, { lastInstallStatus: 'failed', checkQueued: true }))
      expect(failed).toHaveBeenCalled()

      // A computer that stays too busy for the check holds nothing up for long.
      vi.useFakeTimers()
      const busy = vi.fn()
      await act(async () => { void result!.finishProviderUpdates(targets).then(busy) })
      await push(cli('codex-cli', 4, { lastInstallStatus: 'succeeded', checkQueued: true }), cli('claude-cli', 3, { lastInstallStatus: 'succeeded' }))
      expect(busy).not.toHaveBeenCalled()
      await act(async () => { await vi.advanceTimersByTimeAsync(60 * 1000) })
      expect(busy).toHaveBeenCalled()
      vi.useRealTimers()

      // A computer removed meanwhile ends the wait and is not set up again, not even by a request held from before.
      const removed = vi.fn()
      const { applyRemoteHelperUpdate } = result!
      await act(async () => { void result!.finishProviderUpdates(targets).then(removed) })
      await act(async () => useAppStore.setState({ executionHosts: [] }))
      expect(removed).toHaveBeenCalled()
      await act(async () => { expect(await applyRemoteHelperUpdate('box')).toMatchObject({ ok: false }) })
      expect(actions).not.toContain('installRemoteHost')

      let finish!: () => void
      const run = vi.fn(() => new Promise<void>((resolve) => { finish = resolve }))
      act(() => { void result!.updateComputer('box', run) })
      act(() => { void result!.updateComputer('box', run) })
      expect(run).toHaveBeenCalledOnce()
      expect(result!.updatingHostIds).toEqual(['box'])
      await act(async () => finish())
      expect(result!.updatingHostIds).toEqual([])
    } finally {
      vi.useRealTimers()
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('reports a helper update that succeeded with a warning without marking the helper ready', async () => {
    const previous = useAppStore.getState()
    const remoteHost = { id: 'homelab', label: 'Homelab', transport: 'ssh' as const, sshAlias: 'homelab', runnerStatus: 'ready' as const, runnerVersion: '4.9.0-beta-32', platform: 'linux', architecture: 'x86_64', lastSeenAt: '', runnerProtocolVersion: 3 }
    useAppStore.setState({ appVersion: '4.9.0-beta-33', runnerProtocolVersion: 3, updateChecksEnabled: false, executionHosts: [remoteHost] })
    window.cefQuery = ({ onSuccess }) => onSuccess(JSON.stringify({ ok: true, warning: 'The old remote helper backup\ncould not be removed.' }))
    const notices: AppFailure[] = []
    const listen = (event: Event) => notices.push((event as CustomEvent<AppFailure>).detail)
    window.addEventListener(APP_FAILURE_EVENT, listen)
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    try {
      act(() => root.render(<Results />))
      let response: Awaited<ReturnType<typeof result.applyRemoteHelperUpdate>> | undefined
      await act(async () => { response = await result!.applyRemoteHelperUpdate('homelab') })
      expect(response?.ok).toBe(true)
      expect(notices).toEqual([expect.objectContaining({ tone: 'warning', message: 'The old remote helper backup could not be removed.' })])
      // The native state push, not this success, decides what the helper's status and version are.
      expect(useAppStore.getState().executionHosts[0]).toEqual(remoteHost)
      expect(result!.updates).toHaveLength(1)
    } finally {
      window.removeEventListener(APP_FAILURE_EVENT, listen)
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it.each(['close', 'failure'] as const)('admits independent bulk updates together and preserves their results on %s', async (ending) => {
    const previous = useAppStore.getState()
    const provider = { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '2.0.0', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: '', running: false, lastCommand: '', lastOutput: '', lastInstallStatus: 'succeeded' as const }
    const updates = ['alpha', 'beta', 'gamma'].map((executionHostId) => ({ id: executionHostId, providerId: provider.providerId, executionHostId, name: executionHostId, currentVersion: '1.0.0', latestVersion: '2.0.0', url: '', installable: true }))
    useAppStore.setState({ updateChecksEnabled: false, cliVersionManager: { providers: [], remoteProviders: updates.map((update) => ({ ...provider, executionHostId: update.executionHostId })) } })
    const requests: string[] = []
    const push = (executionHostId: string, changes: Partial<CliVersionProviderState>) => {
      const manager = useAppStore.getState().cliVersionManager
      useAppStore.setState({ cliVersionManager: { ...manager, remoteProviders: manager.remoteProviders!.map((entry) => entry.executionHostId === executionHostId ? { ...entry, ...changes } : entry) } })
    }
    window.cefQuery = ({ request, onSuccess }) => {
      const { action, payload } = JSON.parse(request)
      expect(action).toBe('applyCliProviderVersions')
      expect(payload.allowInteractiveElevation).toBe(true)
      for (const target of payload.targets) {
        requests.push(target.executionHostId)
        push(target.executionHostId, { status: 'installing', running: true, lastInstallStatus: 'running', installAttempt: 1 })
      }
      onSuccess('{}')
    }
    function Panel() { return <UpdatesPanel monitor={{ ...useUpdateMonitor(), updates }} onClose={() => {}} /> }
    const host = document.createElement('div')
    const root = createRoot(host)
    try {
      await act(async () => root.render(<Panel />))
      await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Update everything"]')!.click())
      expect(requests).toEqual(['alpha', 'beta', 'gamma'])
      await act(async () => push('alpha', { status: 'verified', running: false, installedVersion: '2.0.0', lastInstallStatus: 'succeeded' }))
      if (ending === 'close') {
        await act(async () => root.render(null))
        await act(async () => push('beta', { status: 'verified', running: false, installedVersion: '2.0.0', lastInstallStatus: 'succeeded' }))
      } else {
        await act(async () => push('beta', { status: 'verified', running: false, lastInstallStatus: 'failed', message: 'fixture failure' }))
        expect(host.textContent).toContain('beta update failed')
        expect(host.querySelector('[role="progressbar"][aria-label="alpha installed"]')).not.toBeNull()
      }
      expect(requests).toEqual(['alpha', 'beta', 'gamma'])
    } finally {
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('keeps interactive elevation pending until the owned host update is verified', async () => {
    vi.useFakeTimers()
    const previous = useAppStore.getState()
    const provider: CliVersionProviderState = { providerId: 'codex-cli', executionHostId: 'alpha', installedVersion: '1.0.0', selectedVersion: '2.0.0', availableVersions: [], preferredVersion: 'latest', status: 'verified', message: '', running: false, lastCommand: '', lastOutput: '', lastInstallStatus: 'none' }
    useAppStore.setState({ updateChecksEnabled: false, cliVersionManager: { providers: [], remoteProviders: [provider] } })
    window.cefQuery = vi.fn(({ request, onSuccess }) => {
      expect(JSON.parse(request)).toMatchObject({ action: 'applyCliProviderVersion', payload: { executionHostId: 'alpha', allowInteractiveElevation: true } })
      useAppStore.setState({ cliVersionManager: { providers: [], remoteProviders: [{ ...provider, status: 'installing', running: true, lastInstallStatus: 'running' }] } })
      onSuccess('{}')
    })
    let monitor: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { monitor = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    const controller = new AbortController()
    try {
      act(() => root.render(<Results />))
      let completed!: Promise<boolean>
      let settled = false
      await act(async () => {
        completed = monitor!.installCliProviderVersion('codex-cli', '2.0.0', 'alpha', controller.signal)
        void completed.then(() => { settled = true })
      })
      await act(async () => {
        useAppStore.setState({ cliVersionManager: { providers: [], remoteProviders: [{ ...provider, lastInstallStatus: 'awaiting-verification' }] } })
        vi.advanceTimersByTime(16 * 60 * 1000)
      })
      expect(settled).toBe(false)
      await act(async () => useAppStore.setState({ cliVersionManager: { providers: [], remoteProviders: [{ ...provider, installedVersion: '2.0.0', lastInstallStatus: 'succeeded' }] } }))
      expect(await completed).toBe(true)
      expect(window.cefQuery).toHaveBeenCalledTimes(1)
      expect(vi.getTimerCount()).toBe(0)
    } finally {
      controller.abort()
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it.each(['rejected', 'failed', 'verification failed', 'missing', 'timeout', 'aborted', 'fast completion'] as const)('settles a CLI update on %s without replay or a leaked subscription', async (outcome) => {
    vi.useFakeTimers()
    const previous = useAppStore.getState()
    const provider = { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '2.0.0', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: '', running: false, lastCommand: '', lastOutput: '', lastInstallStatus: 'succeeded' as const }
    useAppStore.setState({ updateChecksEnabled: false, cliVersionManager: { providers: [provider] } })
    window.cefQuery = vi.fn(({ onSuccess }) => {
      if (outcome === 'rejected') { onSuccess('{"ok":false}'); return }
      if (outcome !== 'timeout') useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, status: 'installing', running: true, lastInstallStatus: 'running' }] } })
      if (outcome === 'fast completion') useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, installedVersion: '2.0.0' }] } })
      onSuccess('{}')
    })
    const subscribe = useAppStore.subscribe
    const unsubscribe = vi.fn()
    const subscription = vi.spyOn(useAppStore, 'subscribe').mockImplementation((listener) => {
      const remove = subscribe(listener)
      return () => { unsubscribe(); remove() }
    })
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    try {
      act(() => root.render(<Results />))
      const controller = new AbortController()
      let completed!: Promise<boolean>
      await act(async () => { completed = result!.installCliProviderVersion('codex-cli', '2.0.0', undefined, controller.signal) })
      await act(async () => {
        if (outcome === 'aborted') controller.abort()
        else if (outcome === 'timeout') vi.advanceTimersByTime(16 * 60 * 1000)
        else if (outcome === 'missing') useAppStore.setState({ cliVersionManager: { providers: [] } })
        else if (outcome === 'failed' || outcome === 'verification failed') useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, lastInstallStatus: outcome === 'failed' ? 'failed' : 'succeeded', checkError: outcome === 'verification failed' ? 'Disconnected' : '' }] } })
      })
      expect(await completed).toBe(outcome === 'fast completion')
      expect(window.cefQuery).toHaveBeenCalledTimes(1)
      expect(unsubscribe).toHaveBeenCalledTimes(1)
      expect(vi.getTimerCount()).toBe(0)
    } finally {
      act(() => root.unmount())
      subscription.mockRestore()
      useAppStore.setState(previous, true)
    }
  })

  it('preserves the native provider update rejection without guessing active work', async () => {
    const previous = useAppStore.getState()
    useAppStore.setState({ updateChecksEnabled: false })
    const detail = 'The CLI installation method could not be identified.'
    window.cefQuery = vi.fn(({ request, onFailure }) => {
      expect(JSON.parse(request)).toMatchObject({ action: 'applyCliProviderVersion', payload: { providerId: 'opencode-cli', version: '1.18.35', executionHostId: 'homelab' } })
      onFailure(400, detail)
    })
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    try {
      act(() => root.render(<Results />))
      await expect(result!.requestCliProviderUpdate('opencode-cli', '1.18.35', 'homelab')).resolves.toMatchObject({ ok: false, error: detail })
      expect(window.cefQuery).toHaveBeenCalledTimes(1)
    } finally {
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('observes Homebrew latest selection and shows the installed version after verification', async () => {
    const previous = useAppStore.getState()
    const provider: CliVersionProviderState = { providerId: 'opencode-cli', installedVersion: '1.18.34', selectedVersion: 'latest', installMethod: 'homebrew-formula', availableVersions: [], preferredVersion: 'latest', status: 'untested-newer', message: 'Newer than the last verified build.', running: false, lastCommand: '', lastOutput: '', lastInstallStatus: 'succeeded' }
    useAppStore.setState({ updateChecksEnabled: false, cliVersionManager: { providers: [provider] } })
    window.cefQuery = vi.fn(({ onSuccess }) => {
      useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, status: 'installing', running: true, lastInstallStatus: 'running' }] } })
      useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, installedVersion: '1.18.36' }] } })
      onSuccess('{}')
    })
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    try {
      act(() => root.render(<Results />))
      await act(async () => {
        expect(await result!.installCliProviderVersion('opencode-cli', '1.18.35', undefined, new AbortController().signal)).toBe(true)
      })
      expect(result!.providerUpdateResults[0].message).toBe('Installed 1.18.36.')
      expect(window.cefQuery).toHaveBeenCalledTimes(1)
    } finally {
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('withholds installation success until the version recheck finishes', () => {
    const previous = useAppStore.getState()
    const provider: CliVersionProviderState = { providerId: 'opencode-cli', installedVersion: '1.18.34', selectedVersion: 'latest', availableVersions: [], preferredVersion: 'latest', status: 'checking', message: 'Checking installed OpenCode version...', running: true, lastCommand: '', lastOutput: '', lastInstallStatus: 'succeeded' }
    useAppStore.setState({ updateChecksEnabled: false, cliVersionManager: { providers: [provider] } })
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const root = createRoot(document.createElement('div'))
    try {
      act(() => root.render(<Results />))
      expect(result!.providerUpdateResults).toEqual([])
      act(() => useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, running: false, checkError: 'Version check failed.' }] } }))
      expect(result!.providerUpdateResults).toEqual([])
      act(() => useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, running: false, installedVersion: '1.18.35' }] } }))
      expect(result!.providerUpdateResults[0].message).toBe('Installed 1.18.35.')
    } finally {
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('alerts once per failed install without the Updates panel open', () => {
    const failures: AppFailure[] = []
    const listen = (event: Event) => failures.push((event as CustomEvent<AppFailure>).detail)
    window.addEventListener(APP_FAILURE_EVENT, listen)
    const push = (lastInstallStatus: 'running' | 'failed', installAttempt: number, message: string) => act(() => useAppStore.setState({ updateChecksEnabled: false, cliVersionManager: { providers: [
      { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified', message, running: false, lastInstallStatus, installAttempt, lastCommand: '', lastOutput: '' },
    ] } }))
    function Results() { useUpdateMonitor(); return null }
    const host = document.createElement('div')
    const root = createRoot(host)
    try {
      push('running', 1, '')
      act(() => root.render(<Results />))
      push('failed', 1, 'Update command failed.')
      expect(failures).toEqual([expect.objectContaining({ message: 'Codex update failed', detail: 'Update command failed.' })])
      push('failed', 1, 'Checking installed Codex version...')
      expect(failures).toHaveLength(1)
      // The same refusal of a second attempt is a second failure.
      push('failed', 2, 'Update command failed.')
      expect(failures).toHaveLength(2)
    } finally {
      window.removeEventListener(APP_FAILURE_EVENT, listen)
      act(() => root.unmount())
    }
  })

  it('reports same-provider remote failures with their host identity', () => {
    const state = { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: 'Install failed', running: false, lastInstallStatus: 'failed' as const, lastCommand: '', lastOutput: 'installer output' }
    useAppStore.setState({ updateChecksEnabled: false, cliVersionManager: { providers: [state], remoteProviders: [
      { ...state, executionHostId: 'alpha', executionHostName: 'Alpha' },
      { ...state, executionHostId: 'beta', executionHostName: 'Beta' },
    ] } })
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const host = document.createElement('div')
    const root = createRoot(host)
    act(() => root.render(<Results />))
    expect(result?.providerUpdateResults.map((entry) => entry.executionHostId)).toEqual([undefined, 'alpha', 'beta'])
    expect(result?.providerUpdateResults[1].name).toContain('Alpha')
    expect(result?.providerUpdateResults[2].name).toContain('Beta')
    act(() => root.unmount())
  })

  it('keeps failed empty-version remote checks separate from missing CLIs and other hosts', () => {
    const provider = { providerId: 'codex-cli', installedVersion: '', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'unavailable' as const, message: 'Could not check Codex version.', checkError: 'SSH connection timed out.', running: false, lastCommand: '', lastOutput: '' }
    const remoteHost = { id: 'alpha', label: 'Alpha server', transport: 'ssh' as const, sshAlias: 'alpha', runnerStatus: 'ready' as const, runnerVersion: '4.9.0', platform: 'windows', architecture: 'x64', lastSeenAt: '' }
    useAppStore.setState({ updateChecksEnabled: false, executionHosts: [remoteHost], cliVersionManager: {
      providers: [provider], remoteProviders: [
        { ...provider, executionHostId: 'alpha' },
        { ...provider, providerId: 'opencode-cli', executionHostId: 'alpha', checkError: '' },
        { ...provider, executionHostId: 'deleted' },
      ],
    } })
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const host = document.createElement('div')
    const root = createRoot(host)
    act(() => root.render(<Results />))
    expect(result!.providerCheckErrors).toEqual([{ providerId: 'codex-cli', executionHostId: 'alpha', name: expect.stringContaining('Alpha server'), message: 'SSH connection timed out.' }])
    act(() => useAppStore.setState({ cliVersionManager: { providers: [], remoteProviders: [{ ...provider, executionHostId: 'alpha', status: 'checking', running: true }] } }))
    expect(result!.providerCheckErrors).toEqual([])
    act(() => root.unmount())
  })

  it('persists dismissal of a remote check error across panel remounts and shows a changed failure', async () => {
    const previous = useAppStore.getState()
    const failurePrefix = 'SSH connection timed out while checking remote CLI version; verify SSH transport and runner status. '.repeat(5)
    const firstFailure = `${failurePrefix}certificate detail A`
    const nextFailure = `${failurePrefix}certificate detail B`
    const provider = { providerId: 'codex-cli', installedVersion: '', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'unavailable' as const, message: 'Could not check Codex version.', checkError: firstFailure, running: false, lastCommand: '', lastOutput: '' }
    const remoteHost = { id: 'alpha', label: 'Alpha server', transport: 'ssh' as const, sshAlias: 'alpha', runnerStatus: 'ready' as const, runnerVersion: '4.9.0', platform: 'windows', architecture: 'x64', lastSeenAt: '' }
    useAppStore.setState({ updateChecksEnabled: false, dismissedUpdateVersions: {}, executionHosts: [remoteHost], providers: [{ id: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', color: '', description: '' }], setUpdateSettings: async (settings) => {
      const dismissedUpdateVersions = settings.dismissedUpdateVersions ?? useAppStore.getState().dismissedUpdateVersions
      useAppStore.setState({ dismissedUpdateVersions: Object.fromEntries(Object.entries(dismissedUpdateVersions).map(([key, value]) => [key, value.slice(0, 128)])) })
      return true
    }, cliVersionManager: {
      providers: [], remoteProviders: [{ ...provider, executionHostId: 'alpha' }],
    } })
    function Panel() { return <UpdatesPanel monitor={useUpdateMonitor()} onClose={() => {}} /> }
    const host = document.createElement('div')
    const root = createRoot(host)
    try {
      await act(async () => root.render(<Panel />))
      expect(host.textContent).toContain('Codex · Alpha server version check failed')
      await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Dismiss Codex · Alpha server version check error"]')!.click())
      const persistedIdentity = useAppStore.getState().dismissedUpdateVersions['["alpha","codex-cli"]']
      expect(firstFailure.length).toBeGreaterThan(128)
      expect(persistedIdentity).toMatch(/^error:[a-f0-9]{16}$/)
      expect(persistedIdentity.length).toBeLessThanOrEqual(128)
      await act(async () => root.render(null))
      await act(async () => root.render(<Panel />))
      expect(host.textContent).not.toContain('Codex · Alpha server version check failed')
      expect(host.textContent).toContain('Could not confirm update status')
      expect(host.textContent).not.toContain('Everything is up to date')

      act(() => useAppStore.setState({ cliVersionManager: { providers: [], remoteProviders: [{ ...provider, executionHostId: 'alpha', checkError: nextFailure }] } }))
      expect(host.textContent).toContain('Codex · Alpha server version check failed')
      expect(host.textContent).toContain('certificate detail B')
    } finally {
      act(() => root.unmount())
      useAppStore.setState(previous, true)
    }
  })

  it('waits for persisted CEF settings before attempting an automatic check', async () => {
    window.cefQuery = vi.fn()
    vi.stubGlobal('fetch', vi.fn())
    useAppStore.setState({
      lastAppliedStateRevision: -1,
      updateChecksEnabled: true,
      updateLastCheckedAt: '',
    })

    const host = document.createElement('div')
    const root = createRoot(host)
    act(() => root.render(<Probe />))
    await act(async () => { await Promise.resolve() })
    expect(fetch).not.toHaveBeenCalled()

    act(() => useAppStore.setState({ lastAppliedStateRevision: 0, updateChecksEnabled: false }))
    await act(async () => { await Promise.resolve() })
    expect(fetch).not.toHaveBeenCalled()
    act(() => root.unmount())
  })

  it('checks again every 24 hours while the app remains open', async () => {
    vi.useFakeTimers()
    vi.setSystemTime(new Date('2026-07-13T12:00:00.000Z'))
    vi.stubGlobal('fetch', vi.fn(async (input: RequestInfo | URL) => {
      const url = String(input)
      return {
        ok: !url.includes('/releases/tags/'),
        json: async () => url.includes('api.github.com')
          ? { tag_name: 'V4.1.0', html_url: 'https://example.test/uam' }
          : { version: '1.0.0' },
      }
    }))
    useAppStore.setState({
      appVersion: 'V4.1.0',
      providers: [],
      cliVersionManager: { providers: [] },
      updateChecksEnabled: true,
      updateLastCheckedAt: new Date().toISOString(),
      dismissedUpdateVersions: {},
    })

    const host = document.createElement('div')
    const root = createRoot(host)
    act(() => root.render(<Probe />))

    await act(async () => { await vi.advanceTimersByTimeAsync(UPDATE_CHECK_INTERVAL_MS - 1) })
    expect(fetch).not.toHaveBeenCalled()
    await act(async () => { await vi.advanceTimersByTimeAsync(1) })
    expect(fetch).toHaveBeenCalledTimes(16)
    await act(async () => { await vi.advanceTimersByTimeAsync(UPDATE_CHECK_INTERVAL_MS) })
    expect(fetch).toHaveBeenCalledTimes(32)

    act(() => root.unmount())
  })

  it('starts only one update check before the checking state rerenders', async () => {
    let monitor: ReturnType<typeof useUpdateMonitor> | null = null
    function MonitorProbe() {
      monitor = useUpdateMonitor()
      return null
    }
    const finishFetches: Array<(response: { ok: boolean; json: () => Promise<{ version: string }> }) => void> = []
    vi.stubGlobal('fetch', vi.fn((input: RequestInfo | URL) => String(input).includes('/releases/tags/')
      ? Promise.resolve({ ok: false }) : new Promise((resolve) => finishFetches.push(resolve))))
    useAppStore.setState({
      providers: [],
      cliVersionManager: { providers: [] },
      updateChecksEnabled: false,
      dismissedUpdateVersions: {},
    })
    const host = document.createElement('div')
    const root = createRoot(host)
    act(() => root.render(<MonitorProbe />))

    const checks: Array<Promise<void>> = []
    act(() => {
      if (monitor) {
        checks.push(monitor.checkNow(), monitor.checkNow())
      }
    })

    await act(async () => { await Promise.resolve() })
    expect(fetch).toHaveBeenCalledTimes(11)
    finishFetches.forEach((finish) => finish({ ok: true, json: async () => ({ version: '1.0.0' }) }))
    await act(async () => { await Promise.all(checks) })
    act(() => root.unmount())
  })

  it('keeps checking until the native local and remote probe queue drains', async () => {
    const previousSettings = useAppStore.getState().setUpdateSettings
    const provider = { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: '', running: false, lastCommand: '', lastOutput: '' }
    vi.stubGlobal('fetch', vi.fn(async (url: string) => ({ ok: true, json: async () => url.includes('api.github.com')
      ? { tag_name: 'V4.9.0', html_url: 'https://example.test/uam' } : { version: '1.0.0' } })))
    useAppStore.setState({ updateChecksEnabled: false, cliVersionManager: { providers: [provider] },
      setUpdateSettings: vi.fn(async () => true) })
    window.cefQuery = ({ onSuccess }) => {
      useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, status: 'checking', running: true }] } })
      onSuccess('{}')
    }
    let result: ReturnType<typeof useUpdateMonitor> | undefined
    function Results() { result = useUpdateMonitor(); return null }
    const host = document.createElement('div')
    const root = createRoot(host)
    act(() => root.render(<Results />))
    await act(async () => result!.checkNow())
    expect(result!.checking).toBe(true)
    await act(async () => result!.checkNow())
    expect(fetch).toHaveBeenCalledTimes(16)
    act(() => useAppStore.setState({ cliVersionManager: { providers: [provider], remoteProviders: [
      { ...provider, executionHostId: 'alpha', status: 'checking', running: true },
    ] } }))
    expect(result!.checking).toBe(true)
    act(() => useAppStore.setState({ cliVersionManager: { providers: [provider], remoteProviders: [
      { ...provider, executionHostId: 'alpha' },
    ] } }))
    expect(result!.checking).toBe(false)
    act(() => root.unmount())
    useAppStore.setState({ setUpdateSettings: previousSettings })
  })
})

it('automatically installs only opted-in idle providers and defers running sessions without retry loops', async () => {
  const previous = useAppStore.getState()
  const originalStorage = Object.getOwnPropertyDescriptor(window, 'localStorage')
  const entries = new Map<string, string>()
  Object.defineProperty(window, 'localStorage', { configurable: true, value: { getItem: (key: string) => entries.get(key) ?? null, setItem: (key: string, value: string) => entries.set(key, value), removeItem: (key: string) => entries.delete(key) } })
  const cache = window.localStorage.getItem('uam-update-catalog-v1')
  window.localStorage.setItem('uam-update-catalog-v1', JSON.stringify({ checkedAt: new Date().toISOString(), uam: { version: '4.9.0', url: '' }, providers: { 'codex-cli': { version: '2.0.0', url: '' } } }))
  const provider = { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: '', running: false, blockingChatIds: ['active-chat'], lastCommand: '', lastOutput: '' }
  useAppStore.setState({ appVersion: '4.9.0', updateChecksEnabled: false, automaticProviderUpdates: false, lastAppliedStateRevision: 0, dismissedUpdateVersions: {}, cliVersionManager: { providers: [provider] } })
  const requests: { action: string; payload: unknown }[] = []
  window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
  const registry = stubNpmRegistry({ '1.0.0': { daysAgo: 90 }, '2.0.0': { daysAgo: 30 } })
  const root = createRoot(document.createElement('div'))
  try {
    await act(async () => root.render(<Probe />))
    expect(requests).toEqual([])
    await act(async () => useAppStore.setState({ automaticProviderUpdates: true }))
    expect(requests).toEqual([])
    await act(async () => useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, blockingChatIds: [] }] } }))
    expect(requests).toEqual([expect.objectContaining({ action: 'applyCliProviderVersions', payload: { targets: [{ providerId: 'codex-cli', version: '2.0.0' }] } })])
    await act(async () => useAppStore.setState({ cliVersionManager: { providers: [{ ...provider, blockingChatIds: [], lastInstallStatus: 'failed' }] } }))
    expect(requests).toHaveLength(1)
    // Effect reruns within one update check reuse a single registry read.
    expect(registry).toHaveBeenCalledTimes(1)
  } finally {
    vi.unstubAllGlobals()
    await act(async () => root.unmount())
    useAppStore.setState(previous, true)
    if (cache) window.localStorage.setItem('uam-update-catalog-v1', cache)
    else window.localStorage.removeItem('uam-update-catalog-v1')
    if (originalStorage) Object.defineProperty(window, 'localStorage', originalStorage)
    delete window.cefQuery
  }
})

it('neither offers nor automatically installs an update for a provider disabled on that computer', async () => {
  const previous = useAppStore.getState()
  const originalStorage = Object.getOwnPropertyDescriptor(window, 'localStorage')
  const entries = new Map<string, string>()
  Object.defineProperty(window, 'localStorage', { configurable: true, value: { getItem: (key: string) => entries.get(key) ?? null, setItem: (key: string, value: string) => entries.set(key, value), removeItem: (key: string) => entries.delete(key) } })
  window.localStorage.setItem('uam-update-catalog-v1', JSON.stringify({ checkedAt: new Date().toISOString(), uam: { version: '4.9.0', url: '' }, providers: { 'codex-cli': { version: '2.0.0', url: '' } } }))
  const provider = { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: '', running: false, blockingChatIds: [], lastCommand: '', lastOutput: '' }
  useAppStore.setState({ appVersion: '4.9.0', updateChecksEnabled: false, automaticProviderUpdates: true, lastAppliedStateRevision: 0, dismissedUpdateVersions: {}, cliVersionManager: { providers: [provider] }, providerAvailability: [{ providerId: 'codex-cli', executionHostId: 'local', enabled: false }] })
  const requests: { action: string }[] = []
  window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
  stubNpmRegistry({ '1.0.0': { daysAgo: 90 } })
  let result: ReturnType<typeof useUpdateMonitor> | undefined
  function Results() { result = useUpdateMonitor(); return null }
  const root = createRoot(document.createElement('div'))
  try {
    await act(async () => root.render(<Results />))
    expect(result!.updates.map((update) => update.providerId)).not.toContain('codex-cli')
    expect(requests.filter((request) => request.action === 'applyCliProviderVersions')).toEqual([])
    await act(async () => useAppStore.setState({ providerAvailability: [] }))
    expect(result!.updates.map((update) => update.providerId)).toContain('codex-cli')
  } finally {
    vi.unstubAllGlobals()
    await act(async () => root.unmount())
    useAppStore.setState(previous, true)
    if (originalStorage) Object.defineProperty(window, 'localStorage', originalStorage)
    delete window.cefQuery
  }
})

describe('automatic provider update release age', () => {
  async function autoInstallRequests(versions: Record<string, { daysAgo: number; deprecated?: string }> | null, provider: Partial<CliVersionProviderState> = {}, latest = '2.0.0') {
    const previous = useAppStore.getState()
    const originalStorage = Object.getOwnPropertyDescriptor(window, 'localStorage')
    const entries = new Map<string, string>()
    Object.defineProperty(window, 'localStorage', { configurable: true, value: { getItem: (key: string) => entries.get(key) ?? null, setItem: (key: string, value: string) => entries.set(key, value), removeItem: (key: string) => entries.delete(key) } })
    window.localStorage.setItem('uam-update-catalog-v1', JSON.stringify({ checkedAt: new Date().toISOString(), uam: { version: '4.9.0', url: '' }, providers: { 'codex-cli': { version: latest, url: '', homebrew: { version: latest, url: '' } } } }))
    const state = { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: '', running: false, blockingChatIds: [], lastCommand: '', lastOutput: '', ...provider }
    useAppStore.setState({ appVersion: '4.9.0', updateChecksEnabled: false, automaticProviderUpdates: true, lastAppliedStateRevision: 0, dismissedUpdateVersions: {}, cliVersionManager: { providers: [state] }, providerAvailability: [] })
    const requests: { action: string; payload: unknown }[] = []
    window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
    if (versions) stubNpmRegistry(versions)
    else vi.stubGlobal('fetch', vi.fn(async () => { throw new Error('offline') }))
    const root = createRoot(document.createElement('div'))
    try {
      await act(async () => root.render(<Probe />))
      await act(async () => {})
      return requests.filter((request) => request.action === 'applyCliProviderVersions')
    } finally {
      vi.unstubAllGlobals()
      await act(async () => root.unmount())
      useAppStore.setState(previous, true)
      if (originalStorage) Object.defineProperty(window, 'localStorage', originalStorage)
      delete window.cefQuery
    }
  }
  const target = (version: string) => [expect.objectContaining({ payload: { targets: [{ providerId: 'codex-cli', version }] } })]

  it('installs the newest release that is at least seven days old instead of a newer one', async () => {
    expect(await autoInstallRequests({ '1.0.0': { daysAgo: 90 }, '1.5.0': { daysAgo: 8 }, '2.0.0': { daysAgo: 2 } })).toEqual(target('1.5.0'))
  })

  it('never auto-updates a CLI that did not come from npm, Homebrew or WinGet', async () => {
    expect(await autoInstallRequests({ '1.0.0': { daysAgo: 90 }, '2.0.0': { daysAgo: 30 } }, { installMethod: 'unknown' })).toEqual([])
  })

  it('waits when every newer release is younger than seven days', async () => {
    expect(await autoInstallRequests({ '1.0.0': { daysAgo: 90 }, '1.5.0': { daysAgo: 6 }, '2.0.0': { daysAgo: 1 } })).toEqual([])
  })

  it('never auto-installs a deprecated, unpublished or prerelease version', async () => {
    expect(await autoInstallRequests({ '1.0.0': { daysAgo: 90 }, '1.5.0-beta.1': { daysAgo: 20 }, '2.0.0': { daysAgo: 30, deprecated: 'Pulled' } })).toEqual([])
    expect(await autoInstallRequests({ '1.0.0': { daysAgo: 90 } })).toEqual([])
  })

  it('does not auto-install when the publish time cannot be read', async () => {
    expect(await autoInstallRequests(null)).toEqual([])
  })

  it('lets Homebrew move only to its current release once that release is old enough', async () => {
    const aged = { '1.0.0': { daysAgo: 90 }, '1.5.0': { daysAgo: 30 } }
    expect(await autoInstallRequests({ ...aged, '2.0.0': { daysAgo: 2 } }, { installMethod: 'homebrew-cask' })).toEqual([])
    expect(await autoInstallRequests({ ...aged, '2.0.0': { daysAgo: 9 } }, { installMethod: 'homebrew-cask' })).toEqual(target('2.0.0'))
  })
})
