import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { ExecutionRoutingDialog, ExecutionRoutingWaitNotice } from './ExecutionRoutingDialog'
import { useAppStore } from '../../store/useAppStore'
import { createExecutionRoutingSlice } from '../../store/slices/executionRoutingSlice'
import type { Session } from '../../types/session'
import { reportAppFailure } from '../../utils/appFailure'
vi.mock('../../utils/appFailure', async importOriginal => ({ ...await importOriginal<typeof import('../../utils/appFailure')>(), reportAppFailure: vi.fn() }));

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
const originalSave = useAppStore.getState().setExecutionRoutingSettings
const originalRelease = useAppStore.getState().releaseExecutionRoutingReservation
const mounted: { host: HTMLElement; root: ReturnType<typeof createRoot> }[] = []
function mount(component: React.ReactNode) { const host = document.createElement('div'); document.body.appendChild(host); const root = createRoot(host); mounted.push({ host, root }); act(() => root.render(component)); return host }
function buttonNamed(text: string) { return Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === text)! }
function input(selector: string, value: string) { const element = document.body.querySelector<HTMLInputElement>(selector)!; act(() => { Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(element, value); element.dispatchEvent(new Event('input', { bubbles: true })) }) }

describe('SSH routing controls', () => {
  beforeEach(() => {
    useAppStore.setState({ executionRouting: { enabled: false, hosts: [] },
      setExecutionRoutingSettings: originalSave, releaseExecutionRoutingReservation: originalRelease,
      executionHosts: [{ id: 'ssh-a', label: 'Server A', transport: 'ssh', sshAlias: 'server', runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' }],
      folders: [
        { id: 'source', name: 'Source', directory: '/source', parentId: null, isExpanded: true, createdAt: new Date() },
        { id: 'target', name: 'Destination', directory: '/remote', executionHostId: 'ssh-a', parentId: null, isExpanded: true, createdAt: new Date() },
        { id: 'wrong', name: 'Other computer folder', directory: '/other', executionHostId: 'ssh-b', parentId: null, isExpanded: true, createdAt: new Date() },
      ], providers: [{ id: 'codex-cli', name: 'Codex', shortName: 'Codex', color: '', description: '', supportsStructured: true }],
    })
  })
  afterEach(() => { for (const { host, root } of mounted.splice(0)) { act(() => root.unmount()); host.remove() } useAppStore.setState({ setExecutionRoutingSettings: originalSave, releaseExecutionRoutingReservation: originalRelease }); delete window.cefQuery })

  it('clamps capacity on commit, maps only registered destinations on this SSH host, and keeps configuration after save failure', async () => {
    const save = vi.fn().mockRejectedValue(new Error('Disk full'))
    const close = vi.fn()
    useAppStore.setState({ setExecutionRoutingSettings: save })
    mount(<ExecutionRoutingDialog onClose={close} />)
    act(() => (document.body.querySelector('[aria-label="Route to Server A"]') as HTMLInputElement).click())
    const capacity = document.body.querySelector<HTMLInputElement>('[aria-label="Concurrent sessions on Server A"]')!
    input('[aria-label="Concurrent sessions on Server A"]', '1025')
    act(() => capacity.focus())
    act(() => capacity.blur())
    expect(capacity.value).toBe('1024')
    input('[aria-label="Concurrent sessions on Server A"]', '2')
    act(() => capacity.focus())
    act(() => capacity.blur())
    const submit = () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Save routing')!
    expect(save).not.toHaveBeenCalled()
    act(() => buttonNamed('Map folder…').click())
    act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Remote folder for Source on Server A"]')!.click())
    expect(Array.from(document.body.querySelectorAll<HTMLElement>('[role="option"]')).map((option) => option.textContent)).toEqual(['Destination · /remote'])
    act(() => Array.from(document.body.querySelectorAll<HTMLElement>('[role="option"]')).find((option) => option.textContent?.includes('Destination · /remote'))!.click())
    act(() => buttonNamed('Map folder').click())
    act(() => (document.body.querySelector('[aria-label="Codex signed in on Server A"]') as HTMLInputElement).click())
    await act(async () => submit().click())
    expect(save).toHaveBeenCalledWith(expect.objectContaining({ hosts: [expect.objectContaining({ maxActiveTurns: 2, providers: [{ providerId: 'codex-cli', connectionIdentity: '', providerConfigurationIdentity: '', confirm: true }], workspaceMappings: [{ sourceFolderId: 'source', sourceDirectory: '/source', destinationFolderId: 'target' }] })] }))
    expect(close).not.toHaveBeenCalled()
    expect(vi.mocked(reportAppFailure)).toHaveBeenCalledWith('Routing settings could not be saved.', 'Disk full')
    expect(document.body.querySelector('.uam-rt-map-row')?.textContent).toContain('/remote')
  })

  const escape = () => act(() => { (document.activeElement ?? document.body).dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })) })
  it.each([
    ['Escape', escape],
    ['a click outside', () => act(() => { document.body.querySelector('[role="dialog"]')!.parentElement!.dispatchEvent(new MouseEvent('mousedown', { bubbles: true, cancelable: true })) })],
    ['the close button', () => act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Close SSH routing"]')!.click())],
    ['Cancel', () => act(() => buttonNamed('Cancel').click())],
  ])('asks in place before %s drops routing changes, and closes at once when nothing changed', async (_way, leave) => {
    const close = vi.fn(), save = vi.fn().mockResolvedValue(undefined)
    useAppStore.setState({ setExecutionRoutingSettings: save })
    mount(<ExecutionRoutingDialog onClose={close} />)
    const closing = () => { const event = new Event('beforeunload', { cancelable: true }); act(() => { window.dispatchEvent(event) }); return event.defaultPrevented }
    const route = () => document.body.querySelector<HTMLInputElement>('[aria-label="Route to Server A"]')!
    const question = () => document.body.querySelector('[aria-label="Unsaved routing settings"]')
    leave()
    expect(close).toHaveBeenCalledTimes(1)
    expect(closing()).toBe(false)

    act(() => { route().focus(); route().click() })
    expect(closing()).toBe(true)
    leave()
    expect(close).toHaveBeenCalledTimes(1)
    expect(question()).not.toBeNull()
    expect(document.activeElement).toBe(buttonNamed('Keep editing'))
    escape()
    expect(question()).toBeNull()
    expect(route().checked).toBe(true)
    expect(document.activeElement).toBe(route())
    leave()
    act(() => buttonNamed('Keep editing').click())
    expect(route().checked).toBe(true)
    leave()
    await act(async () => buttonNamed('Save and leave').click())
    expect(save).toHaveBeenCalledWith(expect.objectContaining({ hosts: [expect.objectContaining({ hostId: 'ssh-a', enabled: true })] }))
    expect(close).toHaveBeenCalledTimes(2)
  })

  it('keeps the folder choices being made when Keep editing answers the question', () => {
    mount(<ExecutionRoutingDialog onClose={vi.fn()} />)
    act(() => document.body.querySelector<HTMLInputElement>('[aria-label="Route to Server A"]')!.click())
    act(() => buttonNamed('Map folder…').click())
    const source = () => document.body.querySelector<HTMLInputElement>('[aria-label="Select Source"]')!
    act(() => source().click())
    const closeButton = document.body.querySelector<HTMLButtonElement>('[aria-label="Close SSH routing"]')!
    act(() => { closeButton.focus(); closeButton.click() })
    act(() => buttonNamed('Keep editing').click())
    expect(source().checked).toBe(true)
    expect(source().closest('.hidden')).toBeNull()
  })

  it('discards routing changes from the question', () => {
    const close = vi.fn(), save = vi.fn()
    useAppStore.setState({ setExecutionRoutingSettings: save })
    mount(<ExecutionRoutingDialog onClose={close} />)
    act(() => document.body.querySelector<HTMLInputElement>('[aria-label="Route to Server A"]')!.click())
    escape()
    expect(close).not.toHaveBeenCalled()
    act(() => buttonNamed('Discard').click())
    expect(close).toHaveBeenCalledTimes(1)
    expect(save).not.toHaveBeenCalled()
  })

  it('shows an actionable wait and rejects release when the assignment changes during confirmation', async () => {
    const session: Session = { id: 'chat', name: 'Waiting', viewMode: 'chat', folderId: 'target', executionHostId: 'ssh-a', workspaceDirectory: '/remote', createdAt: new Date(), updatedAt: new Date(), routingWaitReason: 'All configured computers are busy.', routingReservationPending: true, routingUnresolvedReservation: true, routingAssignedConnectionIdentity: 'host-v1', routingAssignedProviderConfigurationIdentity: 'provider-v1' }
    useAppStore.setState({ sessions: [session], releaseExecutionRoutingReservation: createExecutionRoutingSlice(useAppStore.getState).releaseExecutionRoutingReservation })
    const host = mount(<ExecutionRoutingWaitNotice session={session} />)
    expect(host.querySelector('[role="status"]')?.textContent).toContain('busy')
    expect(host.querySelector('[role="alert"]')).toBeNull()
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Release reservation')!.click())
    expect(document.body.querySelector('[role="alertdialog"]')?.textContent).toContain('runner process may still exist')
    useAppStore.setState({ sessions: [{ ...session, routingAssignedConnectionIdentity: 'host-v2' }] })
    const query = vi.fn(); window.cefQuery = query
    await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button')).find((button) => button.textContent === 'Release reservation')!.click())
    expect(document.body.querySelector('[role="alertdialog"] [role="alert"]')?.textContent).toContain('assignment changed')
    expect(query).not.toHaveBeenCalled()
  })
  it('names each computer the wait passed over with its reason and in-use count, grouping computers that are off', () => {
    useAppStore.setState((state) => ({
      executionHosts: [...state.executionHosts, { id: 'ssh-b', label: 'Server B', transport: 'ssh', sshAlias: 'b', runnerStatus: 'error', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '' }],
      executionHostLoad: { hosts: { 'ssh-a': { status: 'known', cores: 8, loadAverage1m: 7.9, cpuPercent: null, memoryAvailableBytes: null, memoryTotalBytes: null, processes: 8, inUse: 4, waiting: 1, limit: 4 } }, unassignedWaiting: 1 },
    }))
    const session: Session = { id: 'chat', name: 'Waiting', viewMode: 'chat', createdAt: new Date(), updatedAt: new Date(), routingMode: 'automatic', routingWaitReason: 'No computer can take this chat yet: 1 full, 1 unreachable, 2 off.',
      routingWaitHosts: [{ hostId: 'ssh-a', reason: 'full' }, { hostId: 'ssh-b', reason: 'unreachable' }, { hostId: 'ssh-c', reason: 'off' }, { hostId: 'ssh-d', reason: 'off' }] }
    const host = mount(<ExecutionRoutingWaitNotice session={session} />)
    const rows = Array.from(host.querySelectorAll('[aria-label="Computers passed over"] li')).map((row) => row.textContent)
    expect(rows).toEqual(['Server AFull · 4/4', 'Server BUnreachable', '2 computersOff'])
    // Changing in-use counts stay out of the notice's live region.
    expect(host.querySelector('[role="status"] [aria-label="Computers passed over"]')).toBeNull()
    // It follows the notice directly, so it reads as part of the notice it explains.
    expect(host.querySelector('[role="status"] + [aria-label="Computers passed over"]')?.className).toBe('uam-rt-wait-hosts')
    expect(host.textContent).toContain('No computer can take this chat yet: 1 full, 1 unreachable, 2 off.')
  })

  it('shows no computer list for a wait without per-computer reasons', () => {
    const session: Session = { id: 'chat', name: 'Waiting', viewMode: 'chat', createdAt: new Date(), updatedAt: new Date(), routingWaitReason: 'Waiting for routing admission before the first turn.' }
    const host = mount(<ExecutionRoutingWaitNotice session={session} />)
    expect(host.querySelector('[aria-label="Computers passed over"]')).toBeNull()
  })

  it('requires manual reconfirmation after provider configuration changes and leaves a newer dialog focused on unmount', async () => {
    const save = vi.fn().mockResolvedValue(undefined)
    useAppStore.setState((state) => ({
      setExecutionRoutingSettings: save,
      providers: [...state.providers, { id: 'terminal-provider', name: 'Terminal provider', shortName: 'Terminal', color: '', description: '', supportsStructured: false, supportsCli: true }],
      executionRouting: { enabled: true, hosts: [{ hostId: 'ssh-a', enabled: true, maxActiveTurns: 1, providers: [{ providerId: 'codex-cli', connectionIdentity: 'host-v1', providerConfigurationIdentity: 'provider-v1' }], workspaceMappings: [] }] },
      cliVersionManager: { providers: [], remoteProviders: [{ providerId: 'codex-cli', executionHostId: 'ssh-a', routingConnectionIdentity: 'host-v1', routingProviderConfigurationIdentity: 'provider-v2', installedVersion: '', selectedVersion: '', availableVersions: [], preferredVersion: '', status: 'verified', message: '', running: false, lastCommand: '', lastOutput: '' }] },
    }))
    mount(<ExecutionRoutingDialog onClose={vi.fn()} />)
    const confirmation = document.body.querySelector<HTMLInputElement>('[aria-label="Codex signed in on Server A"]')!
    expect(confirmation.checked).toBe(false)
    expect(document.body.querySelector('[aria-label="Terminal provider signed in on Server A"]')).not.toBeNull()
    act(() => confirmation.click())
    await act(async () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Save routing')!.click())
    expect(save.mock.calls[0][0].hosts[0].providers[0]).toMatchObject({ providerId: 'codex-cli', confirm: true })
    const newer = document.createElement('div'); newer.setAttribute('role', 'dialog'); newer.setAttribute('aria-modal', 'true')
    const input = document.createElement('input'); newer.appendChild(input); document.body.appendChild(newer); input.focus()
    const component = mounted.pop()!
    act(() => component.root.unmount()); component.host.remove()
    expect(document.activeElement).toBe(input)
    newer.remove()
  })

  it('maps folders as an in-place step of the routing dialog instead of a second dialog', () => {
    const close = vi.fn()
    mount(<ExecutionRoutingDialog onClose={close} />)
    const escape = (target: EventTarget = window) => act(() => { target.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })) })
    const computer = () => Array.from(document.body.querySelectorAll<HTMLButtonElement>('.uam-rt-host .uam-disclosure__summary'))[0]
    act(() => computer().click())
    expect(computer().getAttribute('aria-expanded')).toBe('true')
    act(() => { buttonNamed('Map folder…').focus(); buttonNamed('Map folder…').click() })
    expect(document.body.querySelectorAll('[role="dialog"]')).toHaveLength(1)
    expect(document.body.querySelector('[role="dialog"] [role="group"][aria-label="Map folders to a computer"]')).not.toBeNull()
    // The routing list stays mounted but hidden and inert while the step is open.
    expect(buttonNamed('Save routing').closest('.hidden[inert]')).not.toBeNull()
    // Escape inside an open remote-folder menu closes only the menu, keeping the step and its picks.
    act(() => document.body.querySelector<HTMLInputElement>('[aria-label="Select Source"]')!.click())
    act(() => document.body.querySelector<HTMLButtonElement>('[aria-label="Remote folder for Source on Server A"]')!.click())
    escape(document.body.querySelector('[data-viewport-menu] [role="option"]')!)
    expect(close).not.toHaveBeenCalled()
    expect(document.body.querySelector('[aria-label="Map folders to a computer"]')).not.toBeNull()
    expect(document.body.querySelector('[data-viewport-menu]:not([data-state="closed"])')).toBeNull()
    expect(document.body.querySelector<HTMLInputElement>('[aria-label="Select Source"]')!.checked).toBe(true)
    escape()
    expect(close).not.toHaveBeenCalled()
    expect(document.body.querySelector('[aria-label="Map folders to a computer"]')).toBeNull()
    expect(document.activeElement).toBe(buttonNamed('Map folder…'))
    // The list was not remounted, so the expanded computer is still open.
    expect(computer().getAttribute('aria-expanded')).toBe('true')
    escape()
    expect(close).toHaveBeenCalledOnce()
  })
})
