import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'
import type { VcsCommitStatus } from '../../store/cpp/types'
import { VcsSystemStoppedError } from '../../utils/vcsSystemStopped'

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

  it('never starts a stopped adapter by itself when a Git commit ends or Git and SVN are turned on or off', async () => {
    let finish: (r: unknown) => void = () => {}
    let answer: (r: VcsCommitStatus) => void = () => {}
    const files = [{ path: 'a.txt', status: ' M', staged: false, additions: 1, deletions: 1, binary: false }]
    const getVcsCommitStatus = vi.fn((_i: string, _t?: string, o?: { systemId?: string }) => o?.systemId ? new Promise((r) => { answer = r }) : Promise.resolve({ ...gitStatus(), changedFiles: files }))
    const adapterReads = () => getVcsCommitStatus.mock.calls.filter((call) => call[2]?.systemId).length
    useAppStore.setState({ commitVcsChanges: vi.fn(() => new Promise((r) => { finish = r })) as never, getVcsCommitStatus: getVcsCommitStatus as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Select a.txt"]')!.click())
    const summary = host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!
    await act(async () => { Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(summary, 'S'); summary.dispatchEvent(new Event('input', { bubbles: true })) })
    await act(async () => buttonNamed('Commit 1 file')!.click())
    await chooseSystem('Folder')
    // The commit ends while the adapter is still starting; Git and SVN settings change after it has stopped.
    await act(async () => finish({ ok: true, message: '' }))
    expect(adapterReads()).toBe(1)
    await act(async () => answer({ ...failed('The Folder adapter stopped responding.'), notices: ['The Folder adapter stopped responding.'] }))
    await act(async () => useAppStore.setState({ svnEnabled: false }))
    expect(adapterReads()).toBe(1)
    expect(failures).toHaveBeenCalledTimes(1)
    expect(host.textContent).toContain('Changes are unknown until this system answers again.')
    // The person's own Refresh does start it again.
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Refresh VCS status"]')!.click())
    expect(adapterReads()).toBe(2)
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

  const changed = { path: 'g.txt', status: ' M', staged: false, additions: 1, deletions: 1, binary: false }
  type Read = (id: string, type?: string, options?: { systemId?: string; includeLineStats?: boolean }) => unknown
  /** Git answers with `git`, the adapter with `adapter`; every read is recorded. */
  const readsWith = (adapter: Read, git: Read = () => ({ ...gitStatus(), changedFiles: [changed] })) => {
    const read = vi.fn(async (...args: Parameters<Read>) => args[2]?.systemId ? adapter(...args) : git(...args))
    useAppStore.setState({ getVcsCommitStatus: read as never })
    return read
  }
  const adapterReads = (read: ReturnType<typeof readsWith>) => read.mock.calls.filter((call) => call[2]?.systemId)
  const row = (path: string) => host.querySelector<HTMLButtonElement>(`[data-vcs-row="${path}"]`)
  const click = (element: Element | null | undefined) => act(async () => (element as HTMLElement).click())
  const type = async (label: string, value: string) => {
    const field = host.querySelector<HTMLInputElement | HTMLTextAreaElement>(`[aria-label="${label}"]`)!
    await act(async () => { Object.getOwnPropertyDescriptor(Object.getPrototypeOf(field), 'value')!.set!.call(field, value); field.dispatchEvent(new Event('input', { bubbles: true })) })
  }
  const stopLine = 'The Folder adapter stopped three times and is turned off for this workspace. Turn it back on in Settings.'
  const expectStopped = () => {
    expect(failures.mock.calls).toEqual([['The Folder adapter stopped three times and is turned off for this workspace.', 'Turn it back on in Settings.']])
    expect(host.textContent).toContain('Changes unknown')
    expect(host.textContent).toContain('Unknown')
    expect(host.textContent).not.toContain('baseline')
    expect(row('a.txt')).toBeNull()
    expect(menu()!.textContent).toContain('Folder')
  }

  it("keeps an adapter's open diff when the panel renders again", async () => {
    readsWith(() => adapterStatus())
    const getVcsFileDiff = vi.fn(async () => '@@ -1 +1 @@\n-old\n+new')
    useAppStore.setState({ getVcsFileDiff })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    await click(row('a.txt'))
    await type('Commit summary', 'A')
    await type('Commit summary', 'AB')
    expect(getVcsFileDiff).toHaveBeenCalledTimes(1)
    expect(getVcsFileDiff).toHaveBeenCalledWith('chat-a', 'a.txt', 'git', undefined, 'adapter-1')
  })

  it("asks for an adapter's line counts in its first read and never loads Git's status over its list", async () => {
    const read = readsWith(() => adapterStatus({ lineStatsReady: false }))
    await act(async () => root.render(<VcsCommitPanel />))
    const before = read.mock.calls.length
    await chooseSystem('Folder')
    const after = read.mock.calls.slice(before)
    expect(after.length).toBeGreaterThan(0)
    expect(after.every((call) => call[2]?.systemId === 'adapter-1' && call[2]?.includeLineStats === true)).toBe(true)
    expect(row('a.txt')).not.toBeNull()
    expect(row('g.txt')).toBeNull()
  })

  it('lets nothing of Git be used while a chosen adapter starts, and nothing of the adapter while Git is read again', async () => {
    let answerAdapter: (status: VcsCommitStatus) => void = () => {}
    let answerGit: ((status: VcsCommitStatus) => void) | undefined
    let holdGit = false
    const git = () => ({ ...gitStatus(), changedFiles: [changed], capabilities: ['status', 'diff', 'commit', 'update', 'openIn', 'history'] })
    readsWith(() => new Promise((resolve) => { answerAdapter = resolve }), () => holdGit ? new Promise((resolve) => { answerGit = resolve }) : git())
    const commitVcsChanges = vi.fn(async () => ({ ok: true }))
    const generateVcsCommitMessage = vi.fn(async () => null)
    useAppStore.setState({ commitVcsChanges: commitVcsChanges as never, generateVcsCommitMessage: generateVcsCommitMessage as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await click(host.querySelector('[aria-label="Select g.txt"]'))
    await type('Commit summary', 'Typed summary')
    await type('Commit description', 'Typed description')
    expect(buttonNamed('Commit 1 file')!.getAttribute('aria-disabled')).not.toBe('true')

    const expectNothingUsable = async () => {
      for (const button of [...host.querySelectorAll('button')].filter((candidate) => candidate.textContent?.startsWith('Commit ') || candidate.getAttribute('aria-label') === 'Generate commit message')) await click(button)
      expect(commitVcsChanges).not.toHaveBeenCalled()
      expect(generateVcsCommitMessage).not.toHaveBeenCalled()
      expect(host.querySelector('[data-vcs-row]')).toBeNull()
      expect(buttonNamed('Update')).toBeUndefined()
      expect(host.querySelector('[aria-label="Open in"]')).toBeNull()
      expect(host.textContent).toContain('Loading changes…')
      expect(host.textContent).not.toContain('No Git or SVN repository')
      expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).toBe('Typed summary')
      expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Commit description"]')!.value).toBe('Typed description')
    }
    await chooseSystem('Folder')
    expect(menu()!.textContent).toContain('Folder')
    expect(host.textContent).not.toContain('Changes unknown')
    await expectNothingUsable()
    await act(async () => answerAdapter(adapterStatus({ changedFiles: [{ ...changed }] })))
    expect(row('g.txt')).not.toBeNull()

    holdGit = true
    await chooseSystem('GIT')
    expect(menu()!.textContent).toContain('GIT')
    await expectNothingUsable()
    // A failed read ends the wait too, with its reason, and Retry works.
    await act(async () => answerGit!(failed('Git could not be read.')))
    expect(host.textContent).toContain('Git could not be read.')
    expect(host.textContent).not.toContain('Loading changes…')
    holdGit = false
    await click(buttonNamed('Retry'))
    expect(row('g.txt')).not.toBeNull()
    expect(buttonNamed('Commit 0 files')).toBeTruthy()
  })

  it('closes an open merge confirmation when an adapter is chosen', async () => {
    readsWith(() => new Promise(() => {}), () => ({ ...gitStatus(), capabilities: ['status', 'diff', 'commit', 'merge'], mergeInProgress: true }))
    const mergeVcsBranch = vi.fn(async () => ({ ok: true }))
    useAppStore.setState({ mergeVcsBranch: mergeVcsBranch as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await click(buttonNamed('Abort merge'))
    expect(document.querySelector('[role="alertdialog"]')).not.toBeNull()
    await chooseSystem('Folder')
    expect(buttonNamed('Abort merge')).toBeUndefined()
    expect(buttonNamed('Commit merge')).toBeUndefined()
    const confirm = [...document.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button')].find((button) => button.textContent === 'Abort merge')
    if (confirm) await click(confirm)
    expect(mergeVcsBranch).not.toHaveBeenCalled()
  })

  it.each([
    ['folder', { workspaceDirectory: '/tmp/b' }],
    ['worktree', { workspaceWorktreeDirectory: '/tmp/a-tree' }],
    ['host', { executionHostId: 'ssh-1' }],
  ])('starts no adapter in the new %s when the chat moves', async (_what, extra) => {
    const read = readsWith(() => adapterStatus())
    useAppStore.setState({ sessions: [chat('chat-a', { workspaceDirectory: '/tmp/a' })] })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    expect(adapterReads(read)).toHaveLength(1)
    await act(async () => useAppStore.setState({ sessions: [chat('chat-a', { workspaceDirectory: '/tmp/a', ...extra })] }))
    expect(adapterReads(read)).toHaveLength(1)
    expect(row('g.txt')).not.toBeNull()
    // Going back does not bring the choice back either.
    await act(async () => useAppStore.setState({ sessions: [chat('chat-a', { workspaceDirectory: '/tmp/a' })] }))
    expect(adapterReads(read)).toHaveLength(1)
  })

  it('tells once that an adapter stopped during a diff, shows its changes as unknown and reads nothing again', async () => {
    const read = readsWith(() => adapterStatus())
    const getVcsFileDiff = vi.fn(async () => { throw new VcsSystemStoppedError(stopLine) })
    useAppStore.setState({ getVcsFileDiff })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    const reads = read.mock.calls.length
    await click(row('a.txt'))
    expectStopped()
    expect(document.querySelector('[role="dialog"]')!.textContent).toContain(stopLine)
    expect(getVcsFileDiff).toHaveBeenCalledTimes(1)
    expect(read).toHaveBeenCalledTimes(reads)
  })

  it('keeps the changes when an adapter only refuses a diff', async () => {
    readsWith(() => adapterStatus())
    useAppStore.setState({ getVcsFileDiff: vi.fn(async () => { throw new Error('This file has no changes.') }) })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    await click(row('a.txt'))
    expect(failures).not.toHaveBeenCalled()
    expect(row('a.txt')).not.toBeNull()
  })

  it.each(['history', 'revision diff'])('does the same for a stop during %s, whose view keeps its message', async (where) => {
    const read = readsWith(() => adapterStatus({ capabilities: ['status', 'diff', 'history'] }))
    const entry = { revision: '7', author: 'A', date: '2026-12-01T10:00:00Z', message: 'Change', paths: [{ action: 'M', path: 'a.txt', kind: 'file', copyFromPath: '', copyFromRevision: '' }], pathsOmitted: 0 }
    const stop = async () => { throw new VcsSystemStoppedError(stopLine) }
    const getVcsHistory = vi.fn(where === 'history' ? stop : async () => ({ entries: [entry], next: '', workingRevision: '', location: '', repositoryRoot: '', repositoryUuid: '' }))
    useAppStore.setState({ getVcsHistory: getVcsHistory as never, getVcsRevisionDiff: vi.fn(stop) })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    const reads = read.mock.calls.length
    const tab = (name: string) => [...host.querySelectorAll('[role="tab"]')].find((candidate) => candidate.textContent === name)
    await click(tab('History'))
    if (where === 'revision diff') {
      await click(host.querySelector('[aria-label="Revisions"] button'))
      await click(host.querySelector('[aria-label^="Review modified a.txt"]'))
      expect(document.querySelector('[role="dialog"]')!.textContent).toContain(stopLine)
    } else expect(host.textContent).toContain(`History unavailable ${stopLine}`)
    expect(getVcsHistory).toHaveBeenCalledTimes(1)
    await click(tab('Workspace'))
    expectStopped()
    expect(read).toHaveBeenCalledTimes(reads)
  })

  it.each(['reading the menu', 'opening an action'])('does the same for a stop while %s of Open in', async (when) => {
    const read = readsWith(() => adapterStatus())
    const stop = async () => { throw new VcsSystemStoppedError(stopLine) }
    useAppStore.setState({
      getVcsOpenIn: when === 'reading the menu' ? stop : vi.fn(async () => [{ id: 'reveal' as const, label: 'Show folder', url: '', disabledReason: '', systemActionId: 'show-folder' }]),
      openVcsSystemAction: stop,
    })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    const reads = read.mock.calls.length
    await click(host.querySelector('[aria-label="Open in"]'))
    if (when === 'opening an action') await click(document.querySelector('[role="menu"][aria-label="Open in"] [role="menuitem"]'))
    expectStopped()
    expect(read).toHaveBeenCalledTimes(reads)
  })

  it.each(['the adapter', 'the chat', 'the choice before it was made again'])('leaves the panel alone when a stop arrives after leaving %s', async (left) => {
    readsWith(() => adapterStatus())
    let stop: (reason: Error) => void = () => {}
    useAppStore.setState({ sessions: [chat('chat-a'), chat('chat-b')], getVcsFileDiff: vi.fn(() => new Promise<string>((_resolve, reject) => { stop = reject })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    await click(row('a.txt'))
    if (left === 'the chat') await act(async () => useAppStore.setState({ activeSessionId: 'chat-b' }))
    else await chooseSystem('GIT')
    if (left === 'the choice before it was made again') await chooseSystem('Folder')
    await act(async () => stop(new VcsSystemStoppedError(stopLine)))
    expect(failures).toHaveBeenCalledTimes(1)
    expect(host.textContent).not.toContain('Changes unknown')
    expect(row(left === 'the choice before it was made again' ? 'a.txt' : 'g.txt')).not.toBeNull()
  })

  it("explains an adapter's conflict without Git's steps", async () => {
    readsWith(() => adapterStatus({ changedFiles: [{ path: 'a.txt', status: 'UU', staged: false, additions: 0, deletions: 0, binary: false }] }))
    await act(async () => root.render(<VcsCommitPanel />))
    await chooseSystem('Folder')
    await act(async () => row('a.txt')!.focus())
    const tip = [...document.querySelectorAll('[role="tooltip"]')].map((element) => element.textContent).join(' ')
    expect(tip).toContain("Folder reports a conflict in this file. Resolve it with that system's own tools.")
    expect(tip).not.toContain('Git')
  })

  it("compares an adapter's file with its own base in a Git worktree chat, and drops what Git said before", async () => {
    readsWith(() => adapterStatus())
    const getVcsFileDiff = vi.fn(async () => '@@ -1 +1 @@\n-old\n+new')
    useAppStore.setState({ getVcsFileDiff, commitVcsChanges: vi.fn(async () => ({ ok: true, message: '[main abc] S' })) as never,
      sessions: [chat('chat-a', { workspaceIsolationKind: 'gitWorktree', workspaceBaseRef: 'origin/main' })] })
    await act(async () => root.render(<VcsCommitPanel />))
    await click(host.querySelector('[aria-label="Select g.txt"]'))
    await type('Commit summary', 'S')
    await click(buttonNamed('Commit 1 file'))
    expect(host.textContent).toContain('Commit created.')
    await chooseSystem('Folder')
    expect(host.textContent).not.toContain('Commit created.')
    expect(host.textContent).not.toContain('Command output')
    await click(row('a.txt'))
    expect(getVcsFileDiff).toHaveBeenCalledWith('chat-a', 'a.txt', 'git', undefined, 'adapter-1')
    expect(document.querySelector('[role="dialog"]')!.textContent).not.toContain('Against')
  })
})
