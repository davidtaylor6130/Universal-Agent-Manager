import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { UpdatesPanel } from './UpdatesPanel'
import type { UpdateMonitor } from '../../hooks/useUpdateMonitor'
import { availableUpdates } from '../../services/updateCatalog'
import { APP_FAILURE_EVENT, type AppFailure } from '../../utils/appFailure'
import { useAppStore } from '../../store/useAppStore'
import * as copySelection from '../../utils/copySelection'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

// Check and install failures reach the shared alert path (reportAppFailure); collect them here.
const appFailures: AppFailure[] = []
const onAppFailure = (event: Event) => appFailures.push((event as CustomEvent<AppFailure>).detail)
const reportedText = () => appFailures.map((failure) => `${failure.message} ${failure.detail}`).join('\n')
beforeEach(() => { appFailures.length = 0; window.addEventListener(APP_FAILURE_EVENT, onAppFailure) })
afterEach(() => window.removeEventListener(APP_FAILURE_EVENT, onAppFailure))

function monitor(overrides: Partial<UpdateMonitor> = {}): UpdateMonitor {
  return {
    updates: [{
      id: 'codex-cli',
      providerId: 'codex-cli',
      name: 'Codex CLI',
      currentVersion: '0.124.0',
      latestVersion: '0.130.0',
      url: 'https://example.test/codex',
      installable: true,
    }],
    hasCatalog: true,
    checking: false,
    error: '',
    lastCheckedAt: '2026-07-13T20:00:00.000Z',
    checkNow: vi.fn(async () => undefined),
    dismiss: vi.fn(),
    dismissAll: vi.fn(),
    applyCliProviderVersion: vi.fn(async () => true),
    requestCliProviderUpdate: vi.fn(async () => ({ ok: true })),
    installCliProviderVersion: vi.fn(async () => true),
    installProviderUpdates: vi.fn(async () => ({ ok: true })),
    automaticProviderUpdates: false,
    setUpdateSettings: vi.fn(async () => true),
    stopSessionsAndUpdate: vi.fn(async () => ({ ok: true })),
    applyRemoteHelperUpdate: vi.fn(async () => ({ ok: true })),
    remoteHelperUpdatingIds: [],
    finishProviderUpdates: vi.fn(async () => ({ ok: true })),
    updatingHostIds: [],
    updateComputer: vi.fn(async (_hostId: string, run: () => Promise<void>) => run()),
    providerStates: [],
    providerTaskRunning: false,
    providerUpdateResults: [],
    providerCheckErrors: [],
    dismissProviderCheckError: vi.fn(),
    refreshCliProviderVersion: vi.fn(async () => true),
    ...overrides,
    hasProviderCheckErrors: overrides.hasProviderCheckErrors ?? (overrides.providerCheckErrors?.length ?? 0) > 0,
  }
}

describe('UpdatesPanel', () => {
  it.each([
    ['gemini-cli', 'Gemini CLI', true], ['gemini-cli', 'Gemini CLI', false],
    ['codex-cli', 'Codex CLI', true], ['codex-cli', 'Codex CLI', false],
  ])('announces %s / %s update-log copy outcome (success: %s)', async (providerId, name, success) => {
    const copy = vi.spyOn(copySelection, 'copyTextToClipboard').mockResolvedValue(success)
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({ providerUpdateResults: [{
      providerId, name, status: 'failed', message: 'Update failed',
      output: 'diagnostic output', installedVersion: '1.0.0',
    }] })
    try {
      await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
      const button = host.querySelector<HTMLButtonElement>(`[aria-label="Copy ${name} update logs"]`)!
      expect(button.classList.contains('uam-iconbtn--sm')).toBe(true)
      await act(async () => button.click())
      expect(copy).toHaveBeenCalledWith('diagnostic output', document)
      expect([...host.querySelectorAll('[role="status"]')].some(node => node.textContent === (success ? 'Copied' : 'Copy failed'))).toBe(true)
    } finally {
      act(() => root.unmount())
      copy.mockRestore()
    }
  })

  it('copies the failure message when an orphan update has no output', async () => {
    const copy = vi.spyOn(copySelection, 'copyTextToClipboard').mockResolvedValue(true)
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({ providerUpdateResults: [{
      providerId: 'gemini-cli', name: 'Gemini CLI', status: 'failed', message: 'Failure detail',
      output: '', installedVersion: '1.0.0',
    }] })
    try {
      await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Copy Gemini CLI update logs"]')!.click())
      expect(copy).toHaveBeenCalledWith('Failure detail', document)
    } finally {
      act(() => root.unmount())
      copy.mockRestore()
    }
  })
  describe('a CLI that npm does not list', () => {
    const state = { providerId: 'codex-cli', installedVersion: '0.124.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: '', running: false, blockingChatIds: [] as string[], installMethod: 'unknown' as const, ownUpdateCommand: 'codex update', lastCommand: '', lastOutput: '' }
    const dialogButton = (text: string) => [...document.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button, [role="dialog"] button')].find((button) => button.textContent === text)
    async function show(overrides: Partial<UpdateMonitor>, run: (host: HTMLElement, current: UpdateMonitor) => Promise<void>) {
      const host = document.body.appendChild(document.createElement('div'))
      const root = createRoot(host)
      const current = monitor({ providerStates: [state], ...overrides })
      try {
        await act(async () => root.render(<UpdatesPanel monitor={current} onClose={vi.fn()} />))
        await run(host, current)
      } finally {
        act(() => root.unmount())
        host.remove()
      }
    }
    const update = (host: HTMLElement) => act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Update Codex CLI to 0.130.0"]')!.click())

    it('asks about its own installer and runs nothing when it is left alone', () => show({}, async (host, current) => {
      await update(host)
      const dialog = document.querySelector('[role="alertdialog"]')!
      expect(dialog.textContent).toContain('Did you use Codex CLI’s own installer?')
      expect(dialog.textContent).toContain('UAM found Codex CLI 0.124.0, and it did not come from npm.')
      expect(dialog.textContent).toContain('codex update')
      await act(async () => dialogButton('Leave it alone')!.click())
      expect(current.requestCliProviderUpdate).not.toHaveBeenCalled()
    }))

    it('runs its own update command once confirmed', () => show({}, async (host, current) => {
      await update(host)
      await act(async () => dialogButton('Yes, update it')!.click())
      expect(current.requestCliProviderUpdate).toHaveBeenCalledExactlyOnceWith('codex-cli', '0.130.0', undefined, true)
    }))

    it('keeps the confirmation when running sessions must stop first', () => show({ providerStates: [{ ...state, blockingChatIds: ['chat'] }] }, async (host, current) => {
      await update(host)
      await act(async () => dialogButton('Yes, update it')!.click())
      expect(current.requestCliProviderUpdate).not.toHaveBeenCalled()
      await act(async () => dialogButton('Stop session and install update')!.click())
      expect(current.stopSessionsAndUpdate).toHaveBeenCalledExactlyOnceWith('codex-cli', '0.130.0', undefined, true)
    }))

    it('only explains when the CLI has no update command or is on another computer', async () => {
      await show({ providerStates: [{ ...state, ownUpdateCommand: undefined }] }, async (host, current) => {
        await update(host)
        const dialog = document.querySelector('[role="dialog"]')!
        expect(dialog.querySelector('h2')!.textContent).toBe('Codex CLI did not come from npm')
        expect(dialog.textContent).toContain('Update it the way you installed it.')
        expect([...dialog.querySelectorAll('button')].map((button) => button.textContent)).toEqual(['Close'])
        await act(async () => dialogButton('Close')!.click())
        expect(current.requestCliProviderUpdate).not.toHaveBeenCalled()
      })
      await show({
        updates: [{ ...monitor().updates[0], shortName: 'Codex CLI', name: 'Codex CLI · Lab', executionHostId: 'lab' }],
        providerStates: [{ ...state, executionHostId: 'lab', executionHostName: 'Lab' }],
      }, async (host) => {
        await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Update Codex CLI · Lab to 0.130.0"]')!.click())
        const dialog = document.querySelector('[role="dialog"]')!
        expect(dialog.querySelector('h2')!.textContent).toBe('Codex CLI did not come from npm')
        expect(dialog.textContent).toContain('run codex update on Lab')
        expect([...dialog.querySelectorAll('button')].map((button) => button.textContent)).toEqual(['Close'])
      })
    })

    it('is left out of Update everything and asked about afterwards', () => show({
      updates: [...monitor().updates, { ...monitor().updates[0], id: 'gemini-cli', providerId: 'gemini-cli', name: 'Gemini CLI' }],
      providerStates: [state, { ...state, providerId: 'gemini-cli', installMethod: 'npm' }],
    }, async (host, current) => {
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Update everything"]')!.click())
      expect(current.installProviderUpdates).toHaveBeenCalledExactlyOnceWith([expect.objectContaining({ providerId: 'gemini-cli' })])
      expect(document.querySelector('[role="alertdialog"]')!.textContent).toContain('Did you use Codex CLI’s own installer?')
    }))

    it('runs every confirmed update when both CLIs have running sessions', () => show({
      updates: [...monitor().updates, { ...monitor().updates[0], id: 'claude-cli', providerId: 'claude-cli', name: 'Claude Code' }],
      providerStates: [{ ...state, blockingChatIds: ['chat'] }, { ...state, providerId: 'claude-cli', ownUpdateCommand: 'claude update', blockingChatIds: ['other'] }],
    }, async (host, current) => {
      const question = () => [...document.querySelectorAll('[role="alertdialog"]')].map((dialog) => dialog.querySelector('h2')!.textContent)
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Update everything"]')!.click())
      await act(async () => dialogButton('Yes, update it')!.click())
      // One question at a time: Claude Code is only asked about once Codex CLI is answered.
      expect(question()).toEqual(['Codex CLI sessions are running'])
      await act(async () => dialogButton('Stop session and install update')!.click())
      expect(question()).toEqual(['Did you use Claude Code’s own installer?'])
      await act(async () => dialogButton('Yes, update it')!.click())
      await act(async () => dialogButton('Stop session and install update')!.click())
      expect(question()).toEqual([])
      expect(vi.mocked(current.stopSessionsAndUpdate).mock.calls).toEqual([['codex-cli', '0.130.0', undefined, true], ['claude-cli', '0.130.0', undefined, true]])
    }))

    it('puts focus back on the safe answer for each question', () => show({
      updates: [...monitor().updates, { ...monitor().updates[0], id: 'claude-cli', providerId: 'claude-cli', name: 'Claude Code' }],
      providerStates: [state, { ...state, providerId: 'claude-cli', ownUpdateCommand: 'claude update' }],
    }, async (host) => {
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Update everything"]')!.click())
      const confirm = [...document.querySelectorAll('button')].find((button) => button.textContent === 'Yes, update it')!
      confirm.focus()
      await act(async () => confirm.click())
      await vi.waitFor(() => expect(document.activeElement?.textContent).toBe('Leave it alone'))
      expect(document.activeElement!.closest('[role="alertdialog"]')!.textContent).toContain('Did you use Claude Code’s own installer?')
    }))
  })

  it('renders version-matched UAM, npm and Homebrew excerpts from the update projection', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const installed = { providerId: 'codex-cli', installedVersion: '1.0.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified' as const, message: '', running: false, lastCommand: '', lastOutput: '' }
    const updates = availableUpdates({
      checkedAt: '2026-10-23T00:00:00Z',
      uam: { version: '5.0.0', url: 'https://example.test/uam', releaseNotesExcerpt: 'Application fixes.' },
      providers: { 'codex-cli': {
        version: '2.0.0', url: 'https://example.test/npm', releaseNotesExcerpt: 'npm release fixes.',
        homebrew: { version: '1.9.0', url: 'https://example.test/homebrew', releaseNotesExcerpt: 'Homebrew release fixes.' },
      } },
    }, '4.9.0', {
      providers: [{ ...installed, installMethod: 'npm' }],
      remoteProviders: [{ ...installed, installMethod: 'homebrew-cask', executionHostId: 'lab', executionHostName: 'Lab' }],
    }, [], {})
    const state = monitor({ updates })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))

    const rows = [...host.querySelectorAll('article[data-update-available]')]
    expect(rows).toHaveLength(3)
    // Excerpts no longer render as a disclosure; they are only offered as the release-notes tooltip.
    expect(host.querySelector('details')).toBeNull()
    expect(rows).toHaveLength(3)
    const open = vi.spyOn(window, 'open').mockImplementation(() => null)
    try {
      await act(async () => host.querySelector<HTMLButtonElement>(`[aria-label="Release notes for ${updates[0].name} ${updates[0].latestVersion}"]`)!.click())
      expect(open).toHaveBeenLastCalledWith('https://example.test/uam', '_blank', 'noopener')
      await act(async () => host.querySelector<HTMLButtonElement>(`[aria-label="Release notes for ${updates[2].name} ${updates[2].latestVersion}"]`)!.click())
      expect(open).toHaveBeenLastCalledWith('https://example.test/homebrew', '_blank', 'noopener')
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Update codex-cli · Lab to 1.9.0"]')!.click())
      expect(state.requestCliProviderUpdate).toHaveBeenCalledExactlyOnceWith('codex-cli', '1.9.0', 'lab')
    } finally {
      open.mockRestore()
      act(() => root.unmount())
    }
  })

  it('renders excerpts as literal text without HTML or Markdown execution', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const excerpt = '<script>unsafe()</script><img src=x onerror=unsafe()> [link](javascript:unsafe())'
    const base = monitor().updates[0]
    await act(async () => root.render(<UpdatesPanel monitor={monitor({ updates: [{ ...base, releaseNotesExcerpt: excerpt }] })} onClose={vi.fn()} />))
    // The excerpt is never rendered as markup; it only reaches the release-notes tooltip as text.
    expect(host.querySelector('details')).toBeNull()
    expect(host.querySelector('script, img[src="x"], article a')).toBeNull()
    expect(host.textContent).not.toContain('unsafe()')
    act(() => root.unmount())
  })

  it('drops the excerpt when the available release changes and keeps the actions for the newest release', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const base = monitor().updates[0]
    const render = (releaseNotesExcerpt?: string, latestVersion = base.latestVersion) => act(async () => root.render(
      <UpdatesPanel monitor={monitor({ updates: [{ ...base, latestVersion, releaseNotesExcerpt }] })} onClose={vi.fn()} />,
    ))
    await render('Older fixes.')
    expect(host.querySelector('details')).toBeNull()
    await render('Newer fixes.', '0.131.0')
    expect(host.querySelector('[aria-label="Release notes for Codex CLI 0.131.0"]')).not.toBeNull()
    expect(host.textContent).not.toContain('Older fixes.')
    for (const excerpt of [undefined, '', '   ']) {
      await render(excerpt)
      expect(host.querySelector('details')).toBeNull()
      expect(host.querySelector('[aria-label="Release notes for Codex CLI 0.130.0"]')).not.toBeNull()
      expect(host.querySelector('[aria-label="Update Codex CLI to 0.130.0"]')).not.toBeNull()
    }
    act(() => root.unmount())
  })

  describe('grouping by computer', () => {
    const local = monitor().updates[0]
    const sshHost = (id: string, label: string) => ({ id, label, transport: 'ssh' as const, sshAlias: id, runnerStatus: 'ready' as const, runnerVersion: '5.1.0' })
    const remote = (hostId: string, label: string) => ({ ...local, id: JSON.stringify([hostId, 'codex-cli']), executionHostId: hostId, name: `Codex · ${label}`, shortName: 'Codex' })
    const helper = (hostId: string, label: string) => ({ id: `remote-helper-${hostId}`, remoteHostId: hostId, name: `${label} SSH helper`, shortName: 'SSH helper', currentVersion: '5.1.0', latestVersion: '5.2.3 · helper protocol 3', url: '', installable: true })
    const groups = (host: HTMLElement) => [...host.querySelectorAll('section')].map((section) => ({
      heading: section.querySelector('h3')?.textContent,
      rows: [...section.querySelectorAll('.uam-update-row .font-medium')].map((name) => name.textContent),
    }))
    const initialHosts = useAppStore.getState().executionHosts
    afterEach(() => act(() => useAppStore.setState({ executionHosts: initialHosts })))
    const render = async (updates: UpdateMonitor['updates'], hosts: ReturnType<typeof sshHost>[], check: (host: HTMLElement, rerender: (overrides: Partial<UpdateMonitor>) => Promise<void>) => void | Promise<void>) => {
      const host = document.createElement('div')
      const root = createRoot(host)
      useAppStore.setState({ executionHosts: [...initialHosts.filter((entry) => entry.id === 'local'), ...hosts] })
      const rerender = async (overrides: Partial<UpdateMonitor>) => act(async () => root.render(<UpdatesPanel monitor={monitor({ updates, ...overrides })} onClose={vi.fn()} />))
      try { await rerender({}); await check(host, rerender) } finally { act(() => root.unmount()) }
    }

    it('lists each computer once, this one first, with its helper above its CLIs', () => render(
      [local, remote('beta', 'Mac mini'), remote('alpha', 'Linux box'), helper('alpha', 'Linux box'), helper('beta', 'Mac mini')],
      [sshHost('alpha', 'Linux box'), sshHost('beta', 'Mac mini')],
      (host) => {
        expect(groups(host)).toEqual([
          { heading: 'This computer', rows: ['Codex CLI'] },
          { heading: 'Linux box', rows: ['SSH helper', 'Codex'] },
          { heading: 'Mac mini', rows: ['SSH helper', 'Codex'] },
        ])
        // The heading is not read with a button, so its label still names the computer.
        expect(host.querySelector('button[aria-label="Update Linux box SSH helper to 5.2.3 · helper protocol 3"]')).not.toBeNull()
        expect(host.querySelector('button[aria-label="Dismiss Codex · Mac mini 0.130.0"]')).not.toBeNull()
        for (const section of host.querySelectorAll('section')) expect(host.querySelector(`#${section.getAttribute('aria-labelledby')}`)?.textContent).toBe(section.querySelector('h3')?.textContent)
      },
    ))

    it('names the computer but offers no second Update everything when there is only one', () => render([local], [], (host) => {
      expect(groups(host)).toEqual([{ heading: 'This computer', rows: ['Codex CLI'] }])
      expect(host.querySelector('button[aria-label^="Update all on"]')).toBeNull()
    }))

    it('drops the heading with the last update of its computer and names a computer it no longer knows by its ID', () => render(
      [local, helper('gone', 'Old box')], [],
      async (host, rerender) => {
        expect(groups(host).map((group) => group.heading)).toEqual(['This computer', 'gone'])
        await rerender({ updates: [helper('gone', 'Old box')] })
        expect(groups(host).map((group) => group.heading)).toEqual(['gone'])
      },
    ))

    const hosts = [sshHost('alpha', 'Linux box'), sshHost('beta', 'Mac mini')]
    const everywhere = [local, remote('alpha', 'Linux box'), remote('beta', 'Mac mini'), helper('alpha', 'Linux box'), helper('beta', 'Mac mini')]
    const click = (host: ParentNode, label: string) => act(async () => host.querySelector<HTMLButtonElement>(`button[aria-label="${label}"]`)!.click())

    it('updates one computer only, its CLIs to the end before its helper', async () => {
      const calls: string[] = []
      let finish!: () => void
      const finishProviderUpdates = vi.fn((targets: { executionHostId?: string }[]) => new Promise<{ ok: boolean }>((resolve) => { calls.push(`CLIs ${targets.map((target) => target.executionHostId ?? 'local')}`); finish = () => resolve({ ok: true }) }))
      const applyRemoteHelperUpdate = vi.fn(async (hostId: string) => { calls.push(`helper ${hostId}`); return { ok: true } })
      await render(everywhere, hosts, async (host, rerender) => {
        await rerender({ applyRemoteHelperUpdate, finishProviderUpdates })
        await click(host, 'Update all on Linux box')
        // Native refuses the helper while a CLI updates there.
        expect(calls).toEqual(['CLIs alpha'])
        await act(async () => finish())
        expect(calls).toEqual(['CLIs alpha', 'helper alpha'])
      })
    })

    it('shows a computer that is still updating, also in a panel opened meanwhile, and leaves the others free', () => render(everywhere, hosts, async (host, rerender) => {
      const button = (label: string) => host.querySelector<HTMLButtonElement>(`button[aria-label="${label}"]`)!
      await rerender({ updatingHostIds: ['alpha'] })
      expect(button('Update all on Linux box').textContent).toBe('Updating…')
      expect(button('Update all on Linux box').disabled).toBe(true)
      // Its helper is already next in line; asking for it now would offer to stop the CLI update.
      expect(button('Update Linux box SSH helper to 5.2.3 · helper protocol 3').disabled).toBe(true)
      expect(button('Update everything').disabled).toBe(true)
      expect(button('Update all on Mac mini').disabled).toBe(false)
      expect(button('Update Mac mini SSH helper to 5.2.3 · helper protocol 3').disabled).toBe(false)
    }))

    it('leaves the helper alone while a CLI update there waits in a terminal', () => {
      const before = useAppStore.getState().cliVersionManager
      const applyRemoteHelperUpdate = vi.fn(async () => ({ ok: true }))
      return render(everywhere, hosts, async (host, rerender) => {
        const waiting = { providerId: 'codex-cli', executionHostId: 'alpha', installedVersion: '0.124.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'ready' as const, message: '', running: false, lastInstallStatus: 'awaiting-verification' as const, lastCommand: '', lastOutput: '' }
        try {
          act(() => useAppStore.setState({ cliVersionManager: { providers: [], remoteProviders: [waiting] } }))
          await rerender({ applyRemoteHelperUpdate, providerStates: [waiting] })
          expect(host.textContent).toContain('In use · CLI check or update')
          await click(host, 'Update all on Linux box')
          expect(applyRemoteHelperUpdate).not.toHaveBeenCalled()
          expect(reportedText()).toContain('Linux box SSH helper was not updated: finish the CLI update in the terminal first.')
        } finally {
          act(() => useAppStore.setState({ cliVersionManager: before }))
        }
      })
    })

    it('still updates the helper of a computer whose CLI updates could not start', () => {
      const applyRemoteHelperUpdate = vi.fn(async () => ({ ok: true }))
      return render(everywhere, hosts, async (host, rerender) => {
        await rerender({ applyRemoteHelperUpdate, finishProviderUpdates: vi.fn(async () => ({ ok: false, error: 'Disk full.' })) })
        await click(host, 'Update all on Linux box')
        expect(reportedText()).toContain('update failed Disk full.')
        expect(applyRemoteHelperUpdate).toHaveBeenCalledWith('alpha')
      })
    })

    it('shows what is using each computer before anything is clicked', () => {
      const state = { providerId: 'codex-cli', installedVersion: '0.124.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'ready' as const, message: '', running: false, lastCommand: '', lastOutput: '' }
      const use = (host: HTMLElement) => [...host.querySelectorAll('section h3 + span')].map((line) => line.textContent)
      const figures = { status: 'known' as const, cores: null, loadAverage1m: null, cpuPercent: null, memoryAvailableBytes: null, memoryTotalBytes: null, processes: null, inUse: 0, waiting: 0, limit: null }
      const before = useAppStore.getState()
      return render(everywhere, hosts, async (host, rerender) => {
        try {
          // Only a current reading shows that an SSH computer is idle.
          expect(use(host)).toEqual(['Not in use', 'No chats · other use unknown', 'No chats · other use unknown'])
          for (const [status, text] of [['known', 'Not in use'], ['pending', 'Checking use…'], ['unsupported', 'No chats · other use unknown'], ['unreachable', 'No chats · other use unknown'], ['stale', 'No chats · other use unknown'], ['notSampled', 'No chats · other use unknown']] as const) {
            act(() => useAppStore.setState({ executionHostLoad: { hosts: { alpha: { ...figures, status } }, unassignedWaiting: 0 } }))
            expect(use(host)[1]).toBe(text)
          }
          act(() => useAppStore.setState({
            sessions: [{ id: 'chat', name: 'Fix login' }, { id: 'other', name: 'Elsewhere' }] as typeof before.sessions,
            executionHostLoad: { hosts: { alpha: figures, beta: { ...figures, processes: 1 } }, unassignedWaiting: 0 },
          }))
          // A provider without an update still counts, and a chat is counted once.
          await rerender({ providerStates: [{ ...state, running: true }, { ...state, executionHostId: 'alpha', blockingChatIds: ['chat'] }, { ...state, providerId: 'claude-cli', executionHostId: 'alpha', blockingChatIds: ['chat', 'hidden'] }] })
          expect(use(host)).toEqual(['In use · CLI check or update', 'In use · 1 chat: Fix login', 'In use · 1 process'])
          // A provider process that belongs to no chat the user can see is not called a chat.
          await rerender({ providerStates: [{ ...state, executionHostId: 'alpha', blockingChatIds: ['hidden'] }] })
          expect(use(host)[1]).toBe('In use · background work')
          await rerender({ providerStates: [{ ...state, running: true }, { ...state, executionHostId: 'alpha', blockingChatIds: ['chat'] }] })
          act(() => useAppStore.setState({ executionHostLoad: { hosts: { alpha: { ...figures, inUse: 3 }, beta: { ...figures, status: 'unreachable' } }, unassignedWaiting: 0 } }))
          expect(use(host)).toEqual(['In use · CLI check or update', 'In use · 3 chats: Fix login', 'No chats · other use unknown'])
        } finally {
          act(() => useAppStore.setState({ sessions: before.sessions, executionHostLoad: before.executionHostLoad }))
        }
      })
    })
  })

  it('routes same-provider remote items and update-all to their own hosts', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const base = monitor().updates[0]
    const state = monitor({ updates: [base, ...['alpha', 'beta'].map((executionHostId) => ({ ...base, id: JSON.stringify([executionHostId, base.providerId]), executionHostId, name: `Codex · ${executionHostId}` })),
      { id: 'helper', remoteHostId: 'alpha', name: 'Alpha SSH helper', currentVersion: '1', latestVersion: '2', url: '', installable: true }],
    })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
    await act(async () => (host.querySelector('button[aria-label="Update Codex · beta to 0.130.0"]') as HTMLButtonElement).click())
    expect(state.requestCliProviderUpdate).toHaveBeenCalledWith('codex-cli', '0.130.0', 'beta')
    await act(async () => (host.querySelector('button[aria-label="Dismiss Codex · alpha 0.130.0"]') as HTMLButtonElement).click())
    expect(state.dismiss).toHaveBeenCalledWith(JSON.stringify(['alpha', 'codex-cli']), '0.130.0')
    vi.mocked(state.requestCliProviderUpdate).mockClear()
    await act(async () => (host.querySelector('button[aria-label="Update everything"]') as HTMLButtonElement).click())
    expect(state.installProviderUpdates).toHaveBeenCalledWith([expect.objectContaining({ id: 'codex-cli' })])
    expect(state.installProviderUpdates).toHaveBeenCalledWith([expect.objectContaining({ providerId: 'codex-cli', executionHostId: 'beta' })])
    // Alpha's helper waits for alpha's CLI to finish.
    expect(state.finishProviderUpdates).toHaveBeenCalledWith([expect.objectContaining({ providerId: 'codex-cli', executionHostId: 'alpha' })])
    expect(state.applyRemoteHelperUpdate).toHaveBeenCalledWith('alpha')
    const providerState = { providerId: 'codex-cli', installedVersion: '0.124.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'installing' as const, message: '', running: true, lastCommand: '', lastOutput: '' }
    await act(async () => root.render(<UpdatesPanel monitor={{ ...state, providerStates: [{ ...providerState, executionHostId: 'alpha' }], providerTaskRunning: true }} onClose={vi.fn()} />))
    expect(host.querySelector('button[aria-label="Update Codex · alpha to 0.130.0"]')).toBeNull()
    expect(host.querySelector('[role="progressbar"][aria-busy="true"]')?.textContent).toContain('Codex · alpha')
    expect(host.querySelector('button[aria-label="Update Codex · beta to 0.130.0"]')).not.toBeNull()
    expect(host.querySelector('button[aria-label="Update Codex CLI to 0.130.0"]')).not.toBeNull()
    act(() => root.unmount())
  })

  it('shows current/latest versions and exposes update and dismiss actions', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor()
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))

    expect(host.textContent).toContain('Codex CLI')
    expect(host.textContent).not.toContain('1 update available')
    expect(host.textContent).not.toContain('Current')
    expect(host.textContent).not.toContain('Available')
    expect(host.textContent).toContain('0.124.0')
    expect(host.textContent).toContain('0.130.0')
    expect(host.querySelector('[data-update-available="true"]')).toBeTruthy()
    expect(host.querySelector('button[aria-label="Update Codex CLI to 0.130.0"]')).not.toBeNull()
    expect(host.querySelector('button[aria-label="Release notes for Codex CLI 0.130.0"]')).not.toBeNull()

    await act(async () => {
      ;(host.querySelector('button[aria-label="Update Codex CLI to 0.130.0"]') as HTMLButtonElement).click()
    })
    expect(state.requestCliProviderUpdate).toHaveBeenCalledWith('codex-cli', '0.130.0')

    await act(async () => {
      ;(host.querySelector('button[aria-label^="Dismiss Codex CLI"]') as HTMLButtonElement).click()
    })
    expect(state.dismiss).toHaveBeenCalledWith('codex-cli', '0.130.0')
    act(() => root.unmount())
  })

  it.each([false, true])('admits one manual install while awaiting native admission and permits retry after failure (throws: %s)', async (throws) => {
    const host = document.createElement('div')
    const root = createRoot(host)
    let resolve!: (value: { ok: boolean; error?: string }) => void
    let reject!: (reason: Error) => void
    const request = vi.fn(() => new Promise<{ ok: boolean; error?: string }>((done, fail) => { resolve = done; reject = fail }))
    const state = monitor({ requestCliProviderUpdate: request })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
    const install = host.querySelector<HTMLButtonElement>('[aria-label="Update Codex CLI to 0.130.0"]')!
    act(() => { install.click(); install.click(); host.querySelector<HTMLButtonElement>('[aria-label="Update everything"]')!.click() })
    expect(request).toHaveBeenCalledTimes(1)
    expect(state.installProviderUpdates).not.toHaveBeenCalled()
    expect(host.querySelector('[aria-label="Update Codex CLI to 0.130.0"]')).toBeNull()
    expect(host.querySelector('[role="progressbar"][aria-busy="true"]')).not.toBeNull()
    expect(host.querySelector<HTMLButtonElement>('[aria-label="Update everything"]')!.disabled).toBe(true)
    await act(async () => { if (throws) reject(new Error('Connection lost')); else resolve({ ok: false, error: 'Not admitted' }) })
    expect(host.querySelector('.uam-update-row--error')).not.toBeNull()
    expect(host.querySelector('.uam-update-row--error')?.textContent).toContain('Codex CLI update failed')
    act(() => host.querySelector<HTMLButtonElement>('[aria-label="Retry Codex CLI update to 0.130.0"]')!.click())
    expect(request).toHaveBeenCalledTimes(2)
    await act(async () => resolve({ ok: true }))
    act(() => root.unmount())
  })

  it('surfaces a provider update that the backend refuses to start', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({ requestCliProviderUpdate: vi.fn(async () => ({ ok: false, error: 'The CLI installation method could not be identified.' })) })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))

    await act(async () => {
      ;(host.querySelector('button[aria-label="Update Codex CLI to 0.130.0"]') as HTMLButtonElement).click()
    })

    expect(host.querySelector('.uam-update-row--error')?.textContent).toContain('Codex CLI update failed')
    expect(host.querySelector('button[aria-label="Copy Codex CLI update logs"]')).not.toBeNull()
    expect(host.querySelector('[role="alert"]')).toBeNull()
    expect(host.textContent).not.toContain('Finish active provider work')
    await act(async () => (host.querySelector('button[aria-label="Retry Codex CLI update to 0.130.0"]') as HTMLButtonElement).click())
    expect(host.querySelector('.uam-update-row--error')?.textContent).toContain('Codex CLI update failed')
    act(() => root.unmount())
  })

  it('installs an available SSH helper update from the updates panel', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({
      updates: [{
        id: 'remote-helper-lab', remoteHostId: 'lab', name: 'Homelab SSH helper',
        currentVersion: '4.8.0-alpha', latestVersion: '4.8.0-alpha-2', url: '', installable: true,
      }],
    })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))

    const update = host.querySelector('button[aria-label="Update Homelab SSH helper to 4.8.0-alpha-2"]') as HTMLButtonElement
    expect(update.querySelector('svg')).not.toBeNull()
    await act(async () => update.click())
    expect(state.applyRemoteHelperUpdate).toHaveBeenCalledWith('lab')
    expect(host.textContent).not.toContain('View release')
    act(() => root.unmount())
  })

  it.each(['single', 'all'] as const)('keeps a fallback notice when a %s helper update has no error detail', async (mode) => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({
      updates: [{ id: 'remote-helper-lab', remoteHostId: 'lab', name: 'Homelab SSH helper', currentVersion: '4.9.0-alpha-9', latestVersion: '4.9.0-alpha-19', url: '', installable: true }],
      applyRemoteHelperUpdate: vi.fn(async () => ({ ok: false, error: '  ' })),
    })
    try {
      await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
      const label = mode === 'all' ? 'Update everything' : 'Update Homelab SSH helper to 4.9.0-alpha-19'
      await act(async () => host.querySelector<HTMLButtonElement>(`button[aria-label="${label}"]`)!.click())
      expect(host.querySelector('.uam-update-row--error')?.textContent).toContain('Homelab SSH helper update failed')
      expect(host.querySelector('button[aria-label="Copy Homelab SSH helper update logs"]')).not.toBeNull()
    } finally {
      act(() => root.unmount())
    }
  })

  it.each([
    ['single', 'stop'], ['single', 'later'], ['all', 'stop'], ['all', 'later'],
  ] as const)('offers Stop and update or Later when a %s helper update is held back by host work (%s)', async (mode, choice) => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const reason = '\u201cFix login\u201d has a turn in progress on this host; stop it or let it finish before updating the helper.'
    const apply = vi.fn(async (_hostId: string, force?: boolean) => force ? { ok: true } : { ok: false, code: 423, error: reason })
    const state = monitor({
      updates: [{ id: 'remote-helper-lab', remoteHostId: 'lab', name: 'Homelab SSH helper', currentVersion: '5.2.2', latestVersion: '5.2.3', url: '', installable: true }],
      applyRemoteHelperUpdate: apply,
    })
    try {
      await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
      const label = mode === 'all' ? 'Update everything' : 'Update Homelab SSH helper to 5.2.3'
      await act(async () => host.querySelector<HTMLButtonElement>(`button[aria-label="${label}"]`)!.click())
      // A busy host is a choice, not a failed row or an alert.
      const dialog = document.body.querySelector('[role="alertdialog"]')!
      expect(dialog.textContent).toContain(reason)
      expect(dialog.textContent).toContain('restarts the chats it stopped')
      expect(host.querySelector('.uam-update-row--error')).toBeNull()
      expect(appFailures).toEqual([])
      expect(apply).toHaveBeenCalledTimes(1)
      const button = [...dialog.querySelectorAll('button')].find((candidate) => candidate.textContent === (choice === 'stop' ? 'Stop and update' : 'Later'))!
      await act(async () => button.click())
      if (choice === 'stop') expect(apply).toHaveBeenLastCalledWith('lab', true)
      else expect(apply).toHaveBeenCalledTimes(1)
      // Later leaves the update offered.
      expect(host.querySelector('button[aria-label="Update Homelab SSH helper to 5.2.3"]')).not.toBeNull()
    } finally {
      act(() => root.unmount())
    }
  })

  it('asks about each busy helper in turn after Update everything', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const apply = vi.fn(async (hostId: string, force?: boolean) => force ? { ok: true } : { ok: false, code: 423, error: `Work is running on ${hostId}.` })
    const state = monitor({
      updates: [
        { id: 'remote-helper-lab', remoteHostId: 'lab', name: 'Homelab SSH helper', currentVersion: '5.2.2', latestVersion: '5.2.3', url: '', installable: true },
        { id: 'remote-helper-pi', remoteHostId: 'pi', name: 'Pi SSH helper', currentVersion: '5.2.2', latestVersion: '5.2.3', url: '', installable: true },
      ],
      applyRemoteHelperUpdate: apply,
    })
    const dialogButton = (label: string) => [...document.body.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button')].find((candidate) => candidate.textContent === label)!
    try {
      await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
      await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Update everything"]')!.click())
      expect(apply).toHaveBeenCalledTimes(2)
      expect(document.body.querySelector('[role="alertdialog"]')!.textContent).toContain('Work is running on lab.')
      await act(async () => dialogButton('Later').click())
      // The second refusal was queued, not dropped.
      expect(document.body.querySelector('[role="alertdialog"]')!.textContent).toContain('Work is running on pi.')
      await act(async () => dialogButton('Stop and update').click())
      expect(apply).toHaveBeenLastCalledWith('pi', true)
      expect(apply).not.toHaveBeenCalledWith('lab', true)
      expect(host.querySelector('.uam-update-row--error')).toBeNull()
    } finally {
      act(() => root.unmount())
    }
  })

  it('reports a forced helper update that still fails instead of asking again', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const apply = vi.fn(async (_hostId: string, force?: boolean) => ({ ok: false, code: force ? 409 : 423, error: 'A Git or SVN operation is running on this host; update the helper after it finishes.' }))
    const state = monitor({
      updates: [{ id: 'remote-helper-lab', remoteHostId: 'lab', name: 'Homelab SSH helper', currentVersion: '5.2.2', latestVersion: '5.2.3', url: '', installable: true }],
      applyRemoteHelperUpdate: apply,
    })
    try {
      await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
      await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Update Homelab SSH helper to 5.2.3"]')!.click())
      const stop = [...document.body.querySelectorAll('[role="alertdialog"] button')].find((candidate) => candidate.textContent === 'Stop and update') as HTMLButtonElement
      await act(async () => stop.click())
      expect(apply).toHaveBeenLastCalledWith('lab', true)
      expect(host.querySelector('.uam-update-row--error')?.textContent).toContain('Homelab SSH helper update failed')
      expect(reportedText()).toContain('A Git or SVN operation is running on this host')
    } finally {
      act(() => root.unmount())
    }
  })

  it('marks the row again when a retry fails the same way, but not for a version check', async () => {
    vi.useFakeTimers()
    const host = document.createElement('div')
    const root = createRoot(host)
    const failed = (attempt: number, message = 'npm exited with 1') => monitor({ providerUpdateResults: [{ providerId: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', status: 'failed', message, output: 'log', installedVersion: '0.124.0', attempt }] })
    const show = (state: UpdateMonitor) => act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
    const row = () => host.querySelector('.uam-update-row--error')
    try {
      await show(monitor())
      await show(failed(1))
      expect(row()?.textContent).toContain('Codex CLI update failed')
      await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Retry Codex CLI update to 0.130.0"]')!.click())
      expect(row()).toBeNull()
      await show(failed(2))
      expect(row()?.textContent).toContain('Codex CLI update failed')
      await act(async () => { await vi.advanceTimersByTimeAsync(16_000) })
      expect(row()).toBeNull()
      await show(failed(2, 'Checking installed Codex CLI version...'))
      expect(row()).toBeNull()
      // The update monitor owns these alerts, so they do not depend on this panel being open.
      expect(appFailures).toEqual([])
    } finally {
      act(() => root.unmount())
      vi.useRealTimers()
    }
  })

  it('does not take a version check after an earlier update as that update finishing again', async () => {
    vi.useFakeTimers()
    const host = document.createElement('div')
    const root = createRoot(host)
    const succeeded = [{ providerId: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', status: 'succeeded' as const, message: 'Installed 0.124.0.', output: '', installedVersion: '0.124.0', attempt: 1 }]
    const show = (state: UpdateMonitor) => act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
    try {
      await show(monitor({ updates: [], providerUpdateResults: succeeded }))
      // The result is held back while the version is checked, then returns next to a newer offer.
      await show(monitor({ updates: [], providerUpdateResults: [] }))
      await show(monitor({ providerUpdateResults: succeeded }))
      await act(async () => { await vi.advanceTimersByTimeAsync(3_000) })
      expect(host.querySelector('button[aria-label="Update Codex CLI to 0.130.0"]')).not.toBeNull()
    } finally {
      act(() => root.unmount())
      vi.useRealTimers()
    }
  })

  it('offers a newer update after an earlier one finished in the same panel', async () => {
    vi.useFakeTimers()
    const host = document.createElement('div')
    const root = createRoot(host)
    const succeeded = [{ providerId: 'codex-cli', name: 'Codex CLI', shortName: 'Codex', status: 'succeeded' as const, message: 'Updated', output: '', installedVersion: '0.130.0', attempt: 1 }]
    const offer = (currentVersion: string, latestVersion: string) => [{ ...monitor().updates[0], currentVersion, latestVersion }]
    try {
      await act(async () => root.render(<UpdatesPanel monitor={monitor()} onClose={vi.fn()} />))
      await act(async () => root.render(<UpdatesPanel monitor={monitor({ providerUpdateResults: succeeded })} onClose={vi.fn()} />))
      await act(async () => { await vi.advanceTimersByTimeAsync(3_000) })
      expect(host.querySelector('.uam-update-row')).toBeNull()
      await act(async () => root.render(<UpdatesPanel monitor={monitor({ providerUpdateResults: succeeded, updates: offer('0.130.0', '0.131.0') })} onClose={vi.fn()} />))
      expect(host.querySelector('button[aria-label="Update Codex CLI to 0.131.0"]')).not.toBeNull()
      // An install that only reaches an intermediate version leaves the rest of the update on offer.
      await act(async () => root.render(<UpdatesPanel monitor={monitor({ providerUpdateResults: [{ ...succeeded[0], attempt: 2 }], updates: offer('0.130.5', '0.131.0') })} onClose={vi.fn()} />))
      await act(async () => { await vi.advanceTimersByTimeAsync(3_000) })
      expect(host.querySelector('button[aria-label="Update Codex CLI to 0.131.0"]')).not.toBeNull()
    } finally {
      act(() => root.unmount())
      vi.useRealTimers()
    }
  })

  it.each([
    ['fails', { ok: false, error: 'Host unreachable.' }, 'Host unreachable.'],
    ['is held back by host work', { ok: false, code: 423, error: 'Work is running on lab.' }, 'Work is running on lab.'],
  ])('alerts when an SSH helper %s after Update everything outlives the panel', async (_name, reply, detail) => {
    const host = document.createElement('div')
    const root = createRoot(host)
    let finish!: (result: { ok: boolean; error?: string }) => void
    const state = monitor({
      updates: [...monitor().updates, { id: 'remote-helper-lab', remoteHostId: 'lab', name: 'Homelab SSH helper', currentVersion: '5.2.2', latestVersion: '5.2.3', url: '', installable: true }],
      applyRemoteHelperUpdate: vi.fn(() => new Promise<{ ok: boolean; error?: string }>((resolve) => { finish = resolve })),
      installProviderUpdates: vi.fn(async () => ({ ok: false, error: 'Another update is running.' })),
    })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
    await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Update everything"]')!.click())
    act(() => root.unmount())
    expect(appFailures.map((failure) => failure.message)).toEqual(['Codex CLI update failed'])
    await act(async () => finish(reply))
    expect(reportedText()).toContain('Homelab SSH helper update failed')
    expect(reportedText()).toContain(detail)
    expect(reportedText()).toContain('Codex CLI update failed Another update is running.')
    expect(appFailures).toHaveLength(2)
  })

  it('updates every installable item from one button', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({
      updates: [
        ...monitor().updates,
        { id: 'remote-helper-lab', remoteHostId: 'lab', name: 'Homelab SSH helper', currentVersion: '4.9.0-alpha-10', latestVersion: '4.9.0-alpha-11', url: '', installable: true },
      ],
    })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))

    await act(async () => {
      ;(host.querySelector('button[aria-label="Update everything"]') as HTMLButtonElement).click()
      await Promise.resolve()
      await Promise.resolve()
    })
    expect(state.installProviderUpdates).toHaveBeenCalledWith(expect.arrayContaining([expect.objectContaining({ providerId: 'codex-cli', latestVersion: '0.130.0' })]))
    expect(state.applyRemoteHelperUpdate).toHaveBeenCalledWith('lab')
    act(() => root.unmount())
  })

  it('renders accessible icon-only footer actions and their loading state', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({ updates: [] })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
    expect(host.textContent).toContain('Everything is up to date')
    expect(host.querySelector('header button[aria-label="Check again"]')).toBeTruthy()
    expect(host.querySelector('footer')).toBeNull()
    await act(async () => {
      ;(host.querySelector('button[aria-label="Check again"]') as HTMLButtonElement).click()
    })
    expect(state.checkNow).toHaveBeenCalledOnce()
    await act(async () => root.render(<UpdatesPanel monitor={monitor({ updates: [], checking: true })} onClose={vi.fn()} />))
    const checking = host.querySelector('button[aria-label="Check again"]') as HTMLButtonElement
    expect(checking.disabled).toBe(true)
    expect(checking.getAttribute('aria-busy')).toBe('true')
    act(() => root.unmount())
  })

  it('does not claim the app is current before a successful check or after a failure', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    await act(async () => root.render(<UpdatesPanel monitor={monitor({ updates: [], hasCatalog: false, lastCheckedAt: '' })} onClose={vi.fn()} />))
    expect(host.textContent).toContain('Updates have not been checked')
    expect(host.textContent).not.toContain('Everything is up to date')

    await act(async () => root.render(<UpdatesPanel monitor={monitor({ updates: [], hasCatalog: false, error: 'Offline' })} onClose={vi.fn()} />))
    expect(host.textContent).toContain('Could not confirm update status')
    expect(appFailures.map((failure) => failure.message)).toEqual(['Update check failed'])
    expect(reportedText()).toContain('Offline')
    expect(host.textContent).not.toContain('Everything is up to date')
    act(() => root.unmount())
  })

  it('alerts once per distinct monitor error across panel remounts', async () => {
    const error = 'Remount check offline'
    for (let mount = 0; mount < 2; mount++) {
      const host = document.createElement('div')
      const root = createRoot(host)
      await act(async () => root.render(<UpdatesPanel monitor={monitor({ updates: [], hasCatalog: false, error })} onClose={vi.fn()} />))
      act(() => root.unmount())
    }
    expect(appFailures.filter((failure) => failure.detail === error)).toHaveLength(1)
  })

  it('animates only the provider being updated', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({
      updates: [
        ...monitor().updates,
        {
          id: 'opencode-cli',
          providerId: 'opencode-cli',
          name: 'OpenCode',
          currentVersion: '1.17.15',
          latestVersion: '1.18.0',
          url: 'https://example.test/opencode',
          installable: true,
        },
      ],
      providerStates: [
        {
          providerId: 'codex-cli',
          installedVersion: '0.124.0',
          selectedVersion: '0.130.0',
          availableVersions: [],
          preferredVersion: '',
          status: 'installing',
          message: 'Running Codex install command...',
          running: true,
          lastCommand: '',
          lastOutput: '',
          installMethod: 'npm',
          lastInstallStatus: 'running',
        },
      ],
      providerTaskRunning: true,
    })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))

    const [codex, opencode] = [...host.querySelectorAll<HTMLElement>('section .uam-np-collapse > *')]
    expect(codex.getAttribute('aria-busy')).toBe('true')
    expect(codex.getAttribute('data-indeterminate')).toBe('true')
    expect(codex.classList.contains('uam-progress-fill')).toBe(true)
    expect(opencode.getAttribute('aria-busy')).toBeNull()
    expect(opencode.classList.contains('uam-progress-fill')).toBe(false)
    const install = opencode.querySelector<HTMLButtonElement>('button[aria-label="Update OpenCode to 1.18.0"]')!
    expect(install.disabled).toBe(false)
    act(() => root.unmount())
  })

  it('dismisses a failed provider install from its update row', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const state = monitor({
      updates: [{ ...monitor().updates[0], id: 'opencode-cli', providerId: 'opencode-cli', name: 'OpenCode', currentVersion: '1.17.15', latestVersion: '1.18.0' }],
      providerUpdateResults: [{
        providerId: 'opencode-cli',
        name: 'OpenCode',
        status: 'failed',
        message: 'Update command failed.',
        output: 'EEXIST: /opt/homebrew/bin/opencode',
        installedVersion: '1.17.15',
      }],
    })
    await act(async () => root.render(<UpdatesPanel monitor={{ ...state, providerUpdateResults: [] }} onClose={vi.fn()} />))
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))

    expect(host.querySelector('[role="alert"]')).toBeNull()
    expect(host.querySelector('.uam-update-row--error')?.textContent).toContain('OpenCode update failed')
    expect(host.textContent).not.toContain('EEXIST: /opt/homebrew/bin/opencode')
    expect(host.querySelector('button[aria-label="Copy OpenCode update logs"]')).not.toBeNull()
    act(() => (host.querySelector('button[aria-label="Dismiss OpenCode 1.18.0"]') as HTMLButtonElement).click())
    expect(state.dismiss).toHaveBeenCalledWith('opencode-cli', '1.18.0')
    act(() => root.unmount())
  })

  it('shows a retryable remote check failure without claiming an empty catalog is current', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const failure = { providerId: 'codex-cli', executionHostId: 'alpha', name: 'Codex · Alpha', message: 'SSH connection timed out.' }
    const state = monitor({ updates: [], providerCheckErrors: [failure] })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
    expect(host.querySelector('[role="alert"]')?.textContent).toContain('Codex · Alpha version check failed')
    expect(host.textContent).toContain('SSH connection timed out.')
    expect(host.textContent).not.toContain('Everything is up to date')
    await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Retry Codex · Alpha version check"]')!.click())
    expect(state.refreshCliProviderVersion).toHaveBeenCalledExactlyOnceWith('codex-cli', 'alpha')
    vi.mocked(state.refreshCliProviderVersion).mockResolvedValueOnce(false)
    await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Retry Codex · Alpha version check"]')!.click())
    expect(reportedText()).toContain('Codex · Alpha check could not be started.')
    await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Retry Codex · Alpha version check"]')!.click())
    expect(appFailures.filter((failure) => failure.detail.includes('check could not be started.'))).toHaveLength(1)
    act(() => host.querySelector<HTMLButtonElement>('button[aria-label="Dismiss Codex · Alpha version check error"]')!.click())
    expect(host.querySelector('[role="alert"]')).toBeNull()
    expect(host.textContent).not.toContain('Everything is up to date')
    await act(async () => root.render(<UpdatesPanel monitor={{ ...state, providerCheckErrors: [], checking: true }} onClose={vi.fn()} />))
    expect(host.textContent).toContain('Checking for updates')
    await act(async () => root.render(<UpdatesPanel monitor={{ ...state, providerCheckErrors: [], hasProviderCheckErrors: false }} onClose={vi.fn()} />))
    expect(host.textContent).toContain('Everything is up to date')
    act(() => root.unmount())
  })

  it('keeps the 360px panel boundary when a failed install is shown on its row', async () => {
    const host = document.createElement('div')
    host.style.width = '360px'
    const root = createRoot(host)
    const empty = monitor({ updates: [{ ...monitor().updates[0], name: 'Codex CLI' }] })
    await act(async () => root.render(<UpdatesPanel monitor={empty} onClose={vi.fn()} />))
    await act(async () => root.render(<UpdatesPanel monitor={monitor({
      updates: [{ ...monitor().updates[0], name: 'Codex CLI' }],
      providerUpdateResults: [{
        providerId: 'codex-cli', name: 'Codex CLI', status: 'failed', message: 'Failed',
        output: 'x'.repeat(2000), installedVersion: '0.124.0',
      }],
    })} onClose={vi.fn()} />))

    expect(host.querySelector('[data-testid="updates-panel"]')?.className).toContain('max-w-full')
    expect(host.querySelector('details')).toBeNull()
    expect(host.querySelector('pre')).toBeNull()
    expect(host.querySelector('.uam-update-row--error')).not.toBeNull()
    act(() => root.unmount())
  })

  it('keeps a failed result with no matching row visible until dismissed', async () => {
    vi.useFakeTimers()
    const host = document.createElement('div')
    const root = createRoot(host)
    const failed = { providerId: 'gemini-cli', name: 'Gemini CLI', status: 'failed' as const, message: 'Install refused.', output: 'EACCES: /usr/local/bin' }
    const state = monitor({ updates: [] })
    await act(async () => root.render(<UpdatesPanel monitor={state} onClose={vi.fn()} />))
    await act(async () => root.render(<UpdatesPanel monitor={{ ...state, providerUpdateResults: [failed] }} onClose={vi.fn()} />))

    const row = host.querySelector('.uam-update-row--error')
    expect(row?.textContent).toContain('Gemini CLI update failed')
    expect(host.querySelector('button[aria-label="Copy Gemini CLI update logs"]')).not.toBeNull()
    expect(host.querySelector('button[aria-label^="Retry Gemini CLI"]')).toBeNull()
    expect(host.textContent).not.toContain('Everything is up to date')
    await act(async () => vi.advanceTimersByTime(20_000))
    expect(host.querySelector('.uam-update-row--error')?.textContent).toContain('Gemini CLI update failed')
    act(() => (host.querySelector('button[aria-label="Dismiss Gemini CLI update failure"]') as HTMLButtonElement).click())
    expect(host.querySelector('.uam-update-row--error')).toBeNull()
    act(() => root.unmount())
    vi.useRealTimers()
  })

  it('shows failures from before mount as rows but keeps earlier successes hidden', async () => {
    const host = document.createElement('div')
    const root = createRoot(host)
    const results = [
      { providerId: 'gemini-cli', name: 'Gemini CLI', status: 'failed' as const, message: 'Install refused.', output: 'EACCES' },
      { providerId: 'opencode-cli', name: 'OpenCode', status: 'succeeded' as const, message: 'Installed 1.18.0.', installedVersion: '1.18.0' },
    ]
    await act(async () => root.render(<UpdatesPanel monitor={monitor({ updates: [], providerUpdateResults: results })} onClose={vi.fn()} />))

    expect(host.querySelector('.uam-update-row--error')?.textContent).toContain('Gemini CLI update failed')
    expect(host.textContent).not.toContain('OpenCode')
    act(() => root.unmount())
  })
})

it('keeps a running session intact when cancelled and requests scoped shutdown only after confirmation', async () => {
  const host = document.createElement('div')
  const root = createRoot(host)
  const state = monitor({ providerStates: [{ providerId: 'codex-cli', installedVersion: '0.124.0', selectedVersion: '', availableVersions: [], preferredVersion: 'latest', status: 'verified', message: '', running: false, blockingChatIds: ['chat-one'], lastCommand: '', lastOutput: '' }] })
  await act(async () => root.render(<UpdatesPanel monitor={state} onClose={() => {}} />))
  await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Update Codex CLI to 0.130.0"]')!.click())
  expect(state.requestCliProviderUpdate).not.toHaveBeenCalled()
  // ConfirmDialog portals to document.body, so its buttons are looked up there.
  await act(async () => [...document.body.querySelectorAll('button')].find((button) => button.textContent === 'Cancel')!.click())
  expect(state.stopSessionsAndUpdate).not.toHaveBeenCalled()
  await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Update Codex CLI to 0.130.0"]')!.click())
  await act(async () => [...document.body.querySelectorAll('button')].find((button) => button.textContent === 'Stop session and install update')!.click())
  expect(state.stopSessionsAndUpdate).toHaveBeenCalledWith('codex-cli', '0.130.0', undefined)
  await act(async () => root.unmount())
})
