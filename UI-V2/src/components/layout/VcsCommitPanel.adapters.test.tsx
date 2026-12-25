import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'
import type { VcsCommitStatus } from '../../store/cpp/types'

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

// The opt-in build with external VCS adapters (#522); the default build compiles every adapter branch out.
vi.mock('../../config/buildFeatures', async (original) => ({ ...await original<typeof import('../../config/buildFeatures')>(), VCS_ADAPTERS_ENABLED: true }))
const failures = vi.hoisted(() => vi.fn())
vi.mock('../../utils/appFailure', async (original) => ({ ...await original<typeof import('../../utils/appFailure')>(), reportAppFailure: failures }))
const { VcsCommitPanel } = await import('./VcsCommitPanel')

let host: HTMLDivElement
let root: Root

const choice = { id: 'adapter-1', name: 'Folder' }
const gitStatus = (): VcsCommitStatus => ({
  available: true, vcsTypes: ['git'], activeVcsType: 'git', workspaceDirectory: '/tmp/a', branchOrRevision: 'main',
  changedFiles: [], lineStatsReady: true, warning: '', error: '', capabilities: ['status', 'diff', 'commit'], adapters: [choice],
})
const adapterStatus = (patch: Partial<VcsCommitStatus> = {}): VcsCommitStatus => ({
  available: true, vcsTypes: [], activeVcsType: 'git', workspaceDirectory: '/tmp/a', branchOrRevision: 'baseline',
  changedFiles: [{ path: 'a.txt', status: ' M', staged: false, additions: 1, deletions: 1, binary: false }],
  lineStatsReady: true, warning: '', error: '', capabilities: ['status', 'diff', 'openIn'], adapters: [choice], adapter: choice, ...patch,
})
const buttonNamed = (name: string) => [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => candidate.textContent?.trim() === name)
const chooseSystem = async (label: string) => {
  await act(async () => host.querySelector<HTMLButtonElement>('[role="combobox"][aria-label="VCS"]')!.click())
  const option = [...document.querySelectorAll<HTMLButtonElement>('[role="option"]')].find((candidate) => candidate.textContent?.includes(label))
  expect(option).toBeTruthy()
  await act(async () => option!.click())
}

beforeEach(() => {
  failures.mockReset()
  host = document.createElement('div')
  document.body.appendChild(host)
  root = createRoot(host)
  useAppStore.setState({
    sessions: [{ id: 'chat-a', name: 'A', viewMode: 'chat', folderId: null, workspaceDirectory: '/tmp/a', createdAt: new Date(), updatedAt: new Date() }],
    activeSessionId: 'chat-a',
    gitEnabled: true,
    svnEnabled: true,
  })
})

afterEach(() => {
  act(() => root.unmount())
  host.remove()
})

const failed = (error: string): VcsCommitStatus => ({ available: false, vcsTypes: [], activeVcsType: 'git', workspaceDirectory: '', branchOrRevision: '', changedFiles: [], lineStatsReady: true, warning: '', error })
const chat = (id: string, extra = {}) => ({ id, name: id, viewMode: 'chat', folderId: null, workspaceDirectory: '/tmp/' + id, createdAt: new Date(), updatedAt: new Date(), ...extra }) as never
const menu = () => host.querySelector('[role="combobox"][aria-label="VCS"]')

describe('external VCS adapters in the commit panel', () => {
  it('offers a registered adapter beside Git, reads it with its id and greys every write with the reason', async () => {
    const getVcsCommitStatus = vi.fn(async (_id: string, _type?: string, options?: { systemId?: string }) => options?.systemId ? adapterStatus() : gitStatus())
    useAppStore.setState({ getVcsCommitStatus: getVcsCommitStatus as never })
    await act(async () => root.render(<VcsCommitPanel />))
    // Nothing starts an adapter until the person chooses it.
    expect(getVcsCommitStatus.mock.calls.every((call) => !call[2]?.systemId)).toBe(true)

    await chooseSystem('Folder')
    expect(getVcsCommitStatus).toHaveBeenLastCalledWith('chat-a', 'git', expect.objectContaining({ systemId: 'adapter-1' }))
    expect(host.textContent).toContain('a.txt')
    // Nothing can be selected for a commit, so neither the selection circles nor the count are shown.
    expect(host.querySelector('[aria-label="Select all changed files"]')).toBeNull()
    expect(host.querySelector('[aria-label="Select a.txt"]')).toBeNull()
    expect([...host.querySelectorAll('span')].some((span) => /^\d+ selected$/.test(span.textContent ?? ''))).toBe(false)
    const summary = host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!
    await act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(summary, 'A summary')
      summary.dispatchEvent(new Event('input', { bubbles: true }))
    })
    // Both writes stay reachable from the keyboard and say why they are unavailable: read-only is the only reason given.
    const reasonOf = (element: Element) => document.getElementById(element.getAttribute('aria-describedby') ?? '')?.textContent
    const commit = [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => candidate.textContent?.startsWith('Commit '))!
    expect(commit.getAttribute('aria-disabled')).toBe('true')
    expect(reasonOf(commit)).toBe('This version-control system is read-only in UAM.')
    const generate = host.querySelector<HTMLButtonElement>('[aria-label="Generate commit message"]')!
    expect(generate.disabled).toBe(false)
    expect(generate.getAttribute('aria-disabled')).toBe('true')
    expect(reasonOf(generate)).toBe('This version-control system is read-only in UAM.')
    expect(host.innerHTML).toContain('This version-control system is read-only in UAM.')
    expect(host.querySelector('[aria-label="Open in"]')).not.toBeNull()

    // Git stays one choice away.
    await chooseSystem('GIT')
    expect(getVcsCommitStatus).toHaveBeenLastCalledWith('chat-a', 'git', expect.not.objectContaining({ systemId: expect.anything() }))
    expect(buttonNamed('Commit 0 files')).toBeTruthy()
  })

  it('reports a stop once as an error and shows the changes as unknown rather than clean', async () => {
    const turnedOff = 'The Folder adapter stopped three times and is turned off for this workspace. Turn it back on in Settings.'
    const getVcsCommitStatus = vi.fn(async (_id: string, _type?: string, options?: { systemId?: string }) => options?.systemId
      ? adapterStatus({ available: false, changedFiles: [], capabilities: [], branchOrRevision: '', error: 'The Folder adapter stopped responding.', notices: ['The Folder adapter stopped responding.', turnedOff] })
      : gitStatus())
    useAppStore.setState({ getVcsCommitStatus: getVcsCommitStatus as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    expect(failures).toHaveBeenCalledTimes(2)
    expect(failures).toHaveBeenNthCalledWith(1, 'The Folder adapter stopped responding.', '')
    // The first sentence is the message; the next step is the detail.
    expect(failures).toHaveBeenNthCalledWith(2, 'The Folder adapter stopped three times and is turned off for this workspace.', 'Turn it back on in Settings.')
    expect(host.textContent).toContain('The Folder adapter stopped responding.')
    expect(host.textContent).toContain('Changes unknown')
    expect(host.textContent).toContain('Unknown')
    expect(host.textContent).not.toContain('No changed files')
    expect(host.textContent).not.toContain('0 changed files')
  })

  it('keys each of an adapter\'s own actions by its id, so two file actions are both listed', async () => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async (_id: string, _type?: string, options?: { systemId?: string }) => options?.systemId ? adapterStatus() : gitStatus()) as never })
    useAppStore.setState({ getVcsOpenIn: vi.fn(async () => [
      { id: 'reveal' as const, label: 'Show folder', url: '', disabledReason: '', systemActionId: 'show-folder' },
      { id: 'reveal' as const, label: 'Show baseline', url: '', disabledReason: '', systemActionId: 'show-baseline' },
    ]) })
    const consoleError = vi.spyOn(console, 'error').mockImplementation(() => {})
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      await chooseSystem('Folder')
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Open in"]')!.click())
      const labels = [...document.querySelectorAll('[role="menu"][aria-label="Open in"] [role="menuitem"]')].map((item) => item.getAttribute('aria-label'))
      expect(labels).toEqual(['Show folder', 'Show baseline'])
      expect(consoleError.mock.calls.some((call) => String(call[0]).includes('same key'))).toBe(false)
    } finally {
      consoleError.mockRestore()
    }
  })

  it("reveals an adapter's file action natively and opens its web address through the page", async () => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async (_id: string, _type?: string, options?: { systemId?: string }) => options?.systemId ? adapterStatus() : gitStatus()) as never })
    const getVcsOpenIn = vi.fn(async () => [
      { id: 'browser' as const, label: 'Open in web UI', url: 'https://example.com/repo', disabledReason: '', systemActionId: 'web' },
      { id: 'reveal' as const, label: 'Show folder', url: '', disabledReason: '', systemActionId: 'show-folder' },
    ])
    const openAction = vi.fn(async () => ({ ok: true, url: '', error: '' }))
    const openSessionWorkspace = vi.fn(async () => true)
    const open = vi.spyOn(window, 'open').mockImplementation(() => null)
    useAppStore.setState({ getVcsOpenIn, openVcsSystemAction: openAction, openSessionWorkspace })
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      await chooseSystem('Folder')
      const items = () => [...document.querySelectorAll<HTMLButtonElement>('[role="menu"][aria-label="Open in"] [role="menuitem"]')]
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Open in"]')!.click())
      expect(getVcsOpenIn).toHaveBeenCalledWith('chat-a', 'git', 'adapter-1')
      await act(async () => items()[1].click())
      expect(openAction).toHaveBeenCalledWith('chat-a', 'adapter-1', 'show-folder')
      expect(openSessionWorkspace).not.toHaveBeenCalled()
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Open in"]')!.click())
      await act(async () => items()[0].click())
      expect(open).toHaveBeenCalledWith('https://example.com/repo', '_blank', 'noopener')
    } finally {
      open.mockRestore()
    }
  })

  it('offers an adapter for a folder that is not a Git or SVN repository, and None to leave it again', async () => {
    const getVcsCommitStatus = vi.fn(async (_id: string, _type?: string, options?: { systemId?: string }) => options?.systemId
      ? adapterStatus()
      : { ...gitStatus(), available: false, vcsTypes: [], capabilities: [] })
    useAppStore.setState({ getVcsCommitStatus: getVcsCommitStatus as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    expect(host.textContent).toContain('a.txt')
    // The menu stays (no static chip), and None returns to the plain folder.
    expect(host.querySelector('[role="combobox"][aria-label="VCS"]')).not.toBeNull()
    await chooseSystem('None')
    expect(getVcsCommitStatus).toHaveBeenLastCalledWith('chat-a', 'git', expect.not.objectContaining({ systemId: expect.anything() }))
    expect(host.textContent).not.toContain('a.txt')
  })

  it('keeps the system menu when the chosen adapter is no longer registered', async () => {
    let gone = false
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async (_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? (gone ? failed('This version-control adapter is no longer registered.') : adapterStatus()) : gitStatus()) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    gone = true
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Refresh VCS status"]')!.click())
    expect(host.querySelector('[role="combobox"][aria-label="VCS"]')).not.toBeNull()
  })

  it('reads an adapter once when it is chosen from SVN', async () => {
    const read = vi.fn(async (_i: string, t?: string, o?: { systemId?: string }) => o?.systemId ? adapterStatus({ available: false, changedFiles: [], capabilities: [], error: 'x', notices: ['The Folder adapter stopped responding.'] }) : { ...gitStatus(), vcsTypes: ['git', 'svn'], activeVcsType: t })
    useAppStore.setState({ getVcsCommitStatus: read as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('SVN')
    await chooseSystem('Folder')
    expect(read.mock.calls.filter((call) => call[2]?.systemId)).toHaveLength(1)
  })

  it('offers no Pull or Publish to SVN while an adapter is chosen', async () => {
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => ({ ok: true, mirror: true, svnPath: 'trunk', upstream: 'svn/trunk', branch: 'b', revision: 3, rebaseRequired: false, commits: [{ commit: 'a', subject: 's', files: 1 }], leftOut: [], error: '' })) as never,
      getVcsCommitStatus: vi.fn(async (_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? adapterStatus() : gitStatus()) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    expect(buttonNamed('Pull from SVN')).toBeUndefined()
    expect(buttonNamed('Publish to SVN')).toBeUndefined()
  })

  it('keeps the system menu while an adapter loads in a folder without Git or SVN', async () => {
    let done: (s: VcsCommitStatus) => void = () => {}
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => ({ ok: true, mirror: false })) as never, getVcsCommitStatus: vi.fn((_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? new Promise<VcsCommitStatus>((r) => { done = r }) : Promise.resolve({ ...gitStatus(), available: false, vcsTypes: [], capabilities: [], warning: 'No Git or SVN repository detected for this workspace.' })) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    const present = Boolean(host.querySelector('[role="combobox"][aria-label="VCS"]'))
    await act(async () => done(adapterStatus()))
    expect(present).toBe(true)
  })

  it('stays on the adapter when a Git commit ends after the switch', async () => {
    let finish: (r: unknown) => void = () => {}
    const files = [{ path: 'a.txt', status: ' M', staged: false, additions: 1, deletions: 1, binary: false }]
    useAppStore.setState({ commitVcsChanges: vi.fn(() => new Promise((r) => { finish = r })) as never, getVcsCommitStatus: vi.fn(async (_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? adapterStatus() : { ...gitStatus(), changedFiles: files }) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Select a.txt"]')!.click())
    const summary = host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!
    await act(async () => { Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(summary, 'S'); summary.dispatchEvent(new Event('input', { bubbles: true })) })
    await act(async () => buttonNamed('Commit 1 file')!.click())
    await chooseSystem('Folder')
    await act(async () => finish({ ok: true, message: '' }))
    expect(host.querySelector('[role="combobox"][aria-label="VCS"]')!.textContent).toContain('Folder')
  })

  it('shows Git again on returning to a chat whose adapter was removed meanwhile', async () => {
    let gone = false
    useAppStore.setState({ sessions: [chat('chat-a'), chat('chat-b')], getVcsCommitStatus: vi.fn(async (_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? (gone ? failed('This version-control adapter is no longer registered.') : adapterStatus()) : gitStatus()) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-b' }))
    gone = true
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-a' }))
    expect(menu()).not.toBeNull()
  })

  it('leaves the adapter when the chat moves to an SSH host', async () => {
    let remote = false
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async (_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? (remote ? failed('VCS adapters run only on this computer for now.') : adapterStatus()) : gitStatus()) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    remote = true
    await act(async () => useAppStore.setState({ sessions: [chat('chat-a', { executionHostId: 'ssh-1' })] }))
    expect(menu()).not.toBeNull()
  })

  it('starts no adapter by itself on returning to a chat', async () => {
    let hang = false
    useAppStore.setState({ sessions: [chat('chat-a'), chat('chat-b')], getVcsCommitStatus: vi.fn((_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? (hang ? new Promise(() => {}) : Promise.resolve(adapterStatus())) : Promise.resolve(gitStatus())) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-b' }))
    hang = true
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-a' }))
    expect(menu()).not.toBeNull()
  })

  it('keeps the system menu when Git is turned off while the adapter cannot be read', async () => {
    let gone = false
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async (_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? (gone ? failed('gone') : adapterStatus()) : gitStatus()) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    gone = true
    await act(async () => useAppStore.setState({ gitEnabled: false }))
    expect(menu()).not.toBeNull()
  })
})
