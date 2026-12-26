import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'
import { VcsCommitPanel, pathMention, splitUrlForDisplay, svnMergedRange } from './VcsCommitPanel'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

/** A button's text without the hidden disabled reason Button keeps inside it. */
function visibleText(element: HTMLElement): string {
  return [...element.childNodes].filter((node) => !(node instanceof HTMLElement && node.hidden)).map((node) => node.textContent ?? '').join('')
}

const bridge = vi.hoisted(() => ({ send: vi.fn() }))
vi.mock('../../ipc/cefBridge', async (original) => ({ ...await original<typeof import('../../ipc/cefBridge')>(), sendToCEF: bridge.send }))

let host: HTMLDivElement
let root: Root

beforeEach(() => {
  host = document.createElement('div')
  document.body.appendChild(host)
  root = createRoot(host)
  useAppStore.setState({
    sessions: [
      { id: 'chat-a', name: 'A', viewMode: 'chat', folderId: null, workspaceDirectory: '/tmp/a', createdAt: new Date(), updatedAt: new Date() },
      { id: 'chat-b', name: 'B', viewMode: 'chat', folderId: null, workspaceDirectory: '/tmp/b', createdAt: new Date(), updatedAt: new Date() },
    ],
    activeSessionId: 'chat-a',
    gitEnabled: true,
    svnEnabled: true,
    getVcsCommitStatus: vi.fn(async () => ({
      available: true, vcsTypes: ['git'], activeVcsType: 'git', workspaceDirectory: '/tmp/a', branchOrRevision: 'main',
      changedFiles: [{ path: 'owned-by-a.ts', status: ' M', staged: false, additions: 1, deletions: 0, binary: false }],
      lineStatsReady: true, warning: '', error: '',
    })),
    getVcsFileDiff: vi.fn(async () => '+original workspace diff'),
  })
})

afterEach(() => {
  act(() => root.unmount())
  host.remove()
})

describe('workspace warning', () => {
  it('waits for the first answer, then stays in place while the panel refreshes', async () => {
    type Status = Awaited<ReturnType<ReturnType<typeof useAppStore.getState>['getVcsCommitStatus']>>
    const answers: Array<(value: Status) => void> = []
    useAppStore.setState({ getVcsCommitStatus: vi.fn(() => new Promise<Status>((resolve) => { answers.push(resolve) })) })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(host.textContent).toContain('Loading changes…')
    expect(host.textContent).not.toContain('No Git or SVN repository')
    const warning = 'SVN could not read its conflict details.'
    await act(async () => answers.forEach((answer) => answer({ available: true, vcsTypes: ['git'], activeVcsType: 'git', workspaceDirectory: '/tmp/a', branchOrRevision: 'main', changedFiles: [], lineStatsReady: true, warning, error: '' } as Status)))
    expect(host.textContent).toContain(warning)
    const asked = answers.length
    await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label^="Refresh"]')!.click())
    expect(answers.length).toBeGreaterThan(asked)
    expect(host.textContent).toContain(warning)
  })
})

describe('failed workspace read', () => {
  it('says the changes did not load, keeps that beside an action result, and reads again on Retry', async () => {
    const good = await useAppStore.getState().getVcsCommitStatus('chat-a')
    const read = vi.fn(async () => ({ ...good!, available: false, changedFiles: [], error: 'The remote helper is not ready.' }))
    useAppStore.setState({ getVcsCommitStatus: read })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(read).toHaveBeenCalledWith('chat-a', 'git', expect.objectContaining({ reportFailure: true }))
    expect(host.querySelector('[role="alert"]')!.textContent).toContain('The remote helper is not ready.')
    expect(host.textContent).not.toContain('No Git or SVN repository')
    expect(host.textContent).not.toContain('No changed files.')
    read.mockResolvedValue(good!)
    await act(async () => [...host.querySelectorAll('button')].find((button) => button.textContent === 'Retry')!.click())
    expect(host.querySelector('[role="alert"]')).toBeNull()
    expect(host.textContent).toContain('owned-by-a.ts')
  })
})

describe('commit diff ownership', () => {
  it.each(['chat', 'workspace', 'worktree', 'host'] as const)('closes the old diff before requesting it from a changed %s', async (change) => {
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Review changes to owned-by-a.ts"]')!.click())
    expect(document.querySelector('[aria-label="Changes in owned-by-a.ts"]')).not.toBeNull()
    const getDiff = useAppStore.getState().getVcsFileDiff
    expect(getDiff).toHaveBeenCalledTimes(1)

    await act(async () => {
      if (change === 'chat') useAppStore.setState({ activeSessionId: 'chat-b' })
      else useAppStore.setState((state) => ({ sessions: state.sessions.map((session) => session.id === 'chat-a' ? { ...session, ...(change === 'workspace' ? { workspaceDirectory: '/tmp/another-workspace' } : change === 'worktree' ? { workspaceWorktreeDirectory: '/tmp/another-worktree' } : { executionHostId: 'remote' }) } : session) }))
    })

    expect(document.querySelector('[aria-label="Changes in owned-by-a.ts"]')).toBeNull()
    expect(getDiff).toHaveBeenCalledTimes(1)
  })
})

describe('a workspace with both Git and SVN files', () => {
  it('asks which to follow, reads again once chosen, and offers a way to change it', async () => {
    const base = await useAppStore.getState().getVcsCommitStatus('chat-a')
    const conflict = { directory: '/tmp/a', gitPath: '/tmp/a/.git', svnPath: '/tmp/a/.svn' }
    const read = vi.fn(async () => useAppStore.getState().vcsWorkspaceChoices.length > 0
      ? { ...base!, conflict: { ...conflict, follow: 'git' as const } }
      : { ...base!, available: false, vcsTypes: [], changedFiles: [], warning: 'Plain warning.', conflict: { ...conflict, follow: '' as const } })
    useAppStore.setState({ vcsWorkspaceChoices: [], svnGitMirrorWorkspaces: [], getVcsCommitStatus: read })
    await act(async () => root.render(<VcsCommitPanel />))
    // The chat carries the warning; the panel only asks, with nothing to list or commit yet.
    expect(host.textContent).toContain('Choose Git or SVN to see changes and commit.')
    expect(host.textContent).not.toContain('does not know which to follow')
    expect(host.querySelector('[aria-label="Commit summary"]')).toBeNull()
    expect(host.textContent).not.toContain('Plain warning.')
    expect(host.textContent).not.toContain('No changed files.')
    await act(async () => Array.from(host.querySelectorAll('button')).find((value) => value.textContent === 'Choose')!.click())
    await act(async () => document.querySelector<HTMLButtonElement>('[data-follow="git"]')!.click())
    expect(useAppStore.getState().vcsWorkspaceChoices).toEqual([{ executionHostId: 'local', directory: '/tmp/a', vcsType: 'git' }])
    expect(host.textContent).toContain('Follows Git. This folder also has SVN files.')
    expect(host.querySelector('[aria-label="Commit summary"]')).not.toBeNull()
    expect(host.querySelector('[aria-label="Select owned-by-a.ts"]')).not.toBeNull()
    useAppStore.setState({ vcsWorkspaceChoices: [] })
  })
})

describe('commit draft ownership', () => {
  function edit(label: string, value: string) {
    const input = host.querySelector<HTMLInputElement | HTMLTextAreaElement>(`[aria-label="${label}"]`)!
    act(() => {
      Object.getOwnPropertyDescriptor(input instanceof HTMLTextAreaElement ? HTMLTextAreaElement.prototype : HTMLInputElement.prototype, 'value')!.set!.call(input, value)
      input.dispatchEvent(new Event('input', { bubbles: true }))
    })
  }
  async function selectFile() {
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Select owned-by-a.ts"]')!.click())
  }
  it('preserves a draft and ignores a pending suggestion when VCS support changes', async () => {
    type Suggestion = Awaited<ReturnType<ReturnType<typeof useAppStore.getState>['generateVcsCommitMessage']>>
    let finish!: (value: Suggestion) => void
    const original = useAppStore.getState().generateVcsCommitMessage
    useAppStore.setState({ generateVcsCommitMessage: vi.fn(() => new Promise<Suggestion>((resolve) => { finish = resolve })) })
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      await selectFile()
      edit('Commit summary', 'Keep my summary')
      edit('Commit description', 'Keep my description')
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Generate commit message"]')!.click())
      await act(async () => useAppStore.setState({ gitEnabled: false }))
      await act(async () => finish({ title: 'Obsolete suggestion', description: 'Obsolete details' }))
      expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).toBe('Keep my summary')
      expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Commit description"]')!.value).toBe('Keep my description')
      expect(host.querySelector<HTMLButtonElement>('[aria-label="Generate commit message"]')!.disabled).toBe(true)
      await act(async () => useAppStore.setState({ gitEnabled: true }))
      expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).toBe('Keep my summary')
    } finally { act(() => useAppStore.setState({ generateVcsCommitMessage: original })) }
  })

  it('keeps newer summary and description edits when an older generated message arrives', async () => {
    type Suggestion = Awaited<ReturnType<ReturnType<typeof useAppStore.getState>['generateVcsCommitMessage']>>
    let finish!: (value: Suggestion) => void
    const generate = vi.fn(() => new Promise<Suggestion>((resolve) => { finish = resolve }))
    const original = useAppStore.getState().generateVcsCommitMessage
    useAppStore.setState({ generateVcsCommitMessage: generate })
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      await selectFile()
      edit('Commit summary', 'Original summary')
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Generate commit message"]')!.click())
      edit('Commit summary', 'Newer summary')
      edit('Commit description', 'Newer description')
      await act(async () => finish({ title: 'Old generated summary', description: 'Old generated description' }))
      expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).toBe('Newer summary')
      expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Commit description"]')!.value).toBe('Newer description')
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Generate commit message"]')!.click())
      await act(async () => finish({ title: 'Accepted suggestion', description: 'Accepted details' }))
      expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).toBe('Accepted suggestion')
      expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Commit description"]')!.value).toBe('Accepted details')
    } finally { act(() => useAppStore.setState({ generateVcsCommitMessage: original })) }
  })
  it('keeps the next edited draft when an earlier commit succeeds and clears an unchanged submitted draft', async () => {
    type Result = Awaited<ReturnType<ReturnType<typeof useAppStore.getState>['commitVcsChanges']>>
    let finish!: (value: Result) => void
    const commit = vi.fn(() => new Promise<Result>((resolve) => { finish = resolve }))
    const original = useAppStore.getState().commitVcsChanges
    useAppStore.setState({ commitVcsChanges: commit })
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      await selectFile()
      edit('Commit summary', 'Submitted summary')
      edit('Commit description', 'Submitted description')
      const commitButton = () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Commit 1 file')!
      await act(async () => commitButton().click())
      expect(commit).toHaveBeenCalledWith('chat-a', 'git', 'Submitted summary\n\nSubmitted description', ['owned-by-a.ts'])
      edit('Commit summary', 'Next summary')
      edit('Commit description', 'Next description')
      await act(async () => finish({ ok: true, message: 'Committed' }))
      expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).toBe('Next summary')
      expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Commit description"]')!.value).toBe('Next description')
      await selectFile()
      await act(async () => commitButton().click())
      await act(async () => finish({ ok: true, message: 'Committed next' }))
      expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).toBe('')
      expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Commit description"]')!.value).toBe('')
    } finally { act(() => useAppStore.setState({ commitVcsChanges: original })) }
  })
})

describe('commit panel layout', () => {
  const commitButton = () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent?.startsWith('Commit '))!
  function typeSummary(value: string) {
    const summary = host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(summary, value)
      summary.dispatchEvent(new Event('input', { bubbles: true }))
    })
    return summary
  }

  it('disables Commit until a file is selected and keeps the form after the file list in keyboard order', async () => {
    await act(async () => root.render(<VcsCommitPanel />))
    typeSummary('Summary')
    expect(commitButton().textContent).toBe('Commit 0 files')
    expect(commitButton().disabled).toBe(true)
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Select owned-by-a.ts"]')!.click())
    expect(host.querySelector('[aria-label="Select all changed files"]')!.parentElement!.textContent).toContain('1 selected')
    expect(commitButton().disabled).toBe(false)

    // Keyboard order: file row, summary, generate, description, commit.
    const order = ['[aria-label="Deselect owned-by-a.ts"]', '[aria-label="Commit summary"]', '[aria-label="Generate commit message"]', '[aria-label="Commit description"]']
      .map((selector) => host.querySelector(selector)!)
    order.push(commitButton())
    for (let i = 1; i < order.length; i += 1) expect(order[i - 1].compareDocumentPosition(order[i]) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy()
  })

  it('gives the file list the spare height and keeps the commit form whole at the bottom', async () => {
    await act(async () => root.render(<VcsCommitPanel />))
    const form = commitButton().parentElement!
    const list = host.querySelector('.uam-rv-file')!.parentElement!
    const panel = form.parentElement!
    expect(panel.lastElementChild).toBe(form)
    expect(list.parentElement).toBe(panel)
    // Only the list grows; the panel itself scrolls once the list is down to its smallest height.
    expect([...panel.children].filter((child) => child.classList.contains('flex-1'))).toEqual([list])
    expect(form.classList.contains('shrink-0')).toBe(true)
    expect(list.className).toMatch(/min-h-32.*overflow-y-auto/)
    expect(panel.classList.contains('overflow-y-auto')).toBe(true)
  })

  it('keeps command output collapsed after a commit', async () => {
    const original = useAppStore.getState().commitVcsChanges
    useAppStore.setState({ commitVcsChanges: vi.fn(async () => ({ ok: true, message: '[main abc123] Summary' })) })
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Select owned-by-a.ts"]')!.click())
      typeSummary('Summary')
      await act(async () => commitButton().click())
      const output = [...host.querySelectorAll('.uam-disclosure')].find((item) => item.querySelector('button')!.textContent === 'Command output')!
      expect(output.querySelector('button')!.getAttribute('aria-expanded')).toBe('false')
      expect(output.querySelector('pre')!.textContent).toBe('[main abc123] Summary')
    } finally { act(() => useAppStore.setState({ commitVcsChanges: original })) }
  })
})

describe('external VCS adapters', () => {
  it('ignores registered adapters in a build without them', async () => {
    const getVcsCommitStatus = vi.fn(async () => ({
      available: true, vcsTypes: ['git'], activeVcsType: 'git', workspaceDirectory: '/tmp/a', branchOrRevision: 'main',
      changedFiles: [], lineStatsReady: true, warning: '', error: '', capabilities: ['status', 'commit'], adapters: [{ id: 'adapter-1', name: 'Folder' }],
    }))
    useAppStore.setState({ getVcsCommitStatus: getVcsCommitStatus as never })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(host.querySelector('[role="combobox"][aria-label="VCS"]')).toBeNull()
    expect(host.textContent).not.toContain('Folder')
    expect(getVcsCommitStatus).not.toHaveBeenCalledWith('chat-a', 'git', expect.objectContaining({ systemId: expect.anything() }))
  })
})

describe('open in actions', () => {
  function withStatus(capabilities: string[] | undefined) {
    useAppStore.setState({
      getVcsCommitStatus: vi.fn(async () => ({
        available: true, vcsTypes: ['git'], activeVcsType: 'git', workspaceDirectory: '/tmp/a', branchOrRevision: 'main',
        changedFiles: [], lineStatsReady: true, warning: '', error: '', capabilities,
      })),
    } as Partial<ReturnType<typeof useAppStore.getState>>)
  }
  const trigger = () => host.querySelector<HTMLButtonElement>('[aria-label="Open in"]')
  const items = () => Array.from(document.querySelectorAll<HTMLButtonElement>('[role="menu"][aria-label="Open in"] [role="menuitem"]'))

  it('shows the actions the system declares and opens each through its existing route', async () => {
    withStatus(['status', 'diff', 'commit', 'openIn'])
    const getVcsOpenIn = vi.fn(async () => [
      { id: 'browser' as const, label: 'Open remote in browser', url: 'https://github.com/owner/repo', disabledReason: '' },
      { id: 'reveal' as const, label: 'Reveal folder', url: '', disabledReason: '' },
    ])
    const openSessionWorkspace = vi.fn(async () => true)
    const open = vi.spyOn(window, 'open').mockImplementation(() => null)
    useAppStore.setState({ getVcsOpenIn, openSessionWorkspace })
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      await act(async () => trigger()!.click())
      expect(getVcsOpenIn).toHaveBeenCalledWith('chat-a', 'git')
      expect(items().map((item) => item.getAttribute('aria-label'))).toEqual(['Open remote in browser', 'Reveal folder'])
      await act(async () => items()[0].click())
      expect(open).toHaveBeenCalledWith('https://github.com/owner/repo', '_blank', 'noopener')
      await act(async () => trigger()!.click())
      await act(async () => items()[1].click())
      expect(openSessionWorkspace).toHaveBeenCalledWith('chat-a')
    } finally {
      open.mockRestore()
    }
  })

  it('offers no Open in menu when the system does not declare it', async () => {
    withStatus(['status', 'diff', 'commit'])
    const getVcsOpenIn = vi.fn(async () => [])
    useAppStore.setState({ getVcsOpenIn })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(host.querySelector('[aria-label="Refresh VCS status"]')).not.toBeNull()
    expect(trigger()).toBeNull()
    expect(getVcsOpenIn).not.toHaveBeenCalled()
  })

  it('keeps Reveal folder visible but unavailable with its reason for an SSH chat', async () => {
    withStatus(['status', 'openIn'])
    const reason = 'Only a workspace on this computer can be revealed.'
    const openSessionWorkspace = vi.fn(async () => false)
    useAppStore.setState((state) => ({
      sessions: state.sessions.map((session) => session.id === 'chat-a' ? { ...session, executionHostId: 'remote' } : session),
      getVcsOpenIn: vi.fn(async () => [{ id: 'reveal' as const, label: 'Reveal folder', url: '', disabledReason: reason }]),
      openSessionWorkspace,
    }))
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => trigger()!.click())
    const [reveal] = items()
    expect(items()).toHaveLength(1)
    expect(reveal.getAttribute('aria-disabled')).toBe('true')
    expect(reveal.title).toBe(reason)
    await act(async () => reveal.click())
    expect(openSessionWorkspace).not.toHaveBeenCalled()
  })

  it('keeps the branch or trunk as the tail that stays visible when the address is cut', () => {
    expect(splitUrlForDisplay('https://github.com/owner/repo')).toEqual({ head: 'github.com/', tail: 'owner/repo' })
    expect(splitUrlForDisplay('https://svn.example.org/repos/legacy-portal/trunk')).toEqual({ head: 'svn.example.org/repos/', tail: 'legacy-portal/trunk' })
    expect(splitUrlForDisplay('https://svn.example.org:8443/repos/very-long-project-name/branches/feature-login-rework')).toEqual({ head: 'svn.example.org:8443/repos/very-long-project-name/', tail: 'branches/feature-login-rework' })
    expect(splitUrlForDisplay(`https://host.example.org/a/${'x'.repeat(40)}`)).toEqual({ head: 'host.example.org/a/', tail: 'x'.repeat(40) })
    expect(splitUrlForDisplay('https://host.example.org/')).toEqual({ head: 'host.example.org', tail: '' })
  })

  it('holds the trigger open, bounds the menu to the panel and shows the full address on hover', async () => {
    withStatus(['openIn'])
    const url = 'https://svn.example.org/repos/very-long-project-name/branches/feature-login-rework'
    useAppStore.setState({ getVcsOpenIn: vi.fn(async () => [{ id: 'browser' as const, label: 'Open remote in browser', url, disabledReason: '' }]) })
    await act(async () => root.render(<VcsCommitPanel />))
    const rect = (left: number, right: number) => ({ left, right, width: right - left, top: 0, bottom: 20, height: 20, x: left, y: 0, toJSON: () => ({}) }) as DOMRect
    const panelRect = vi.spyOn(host.querySelector('aside')!, 'getBoundingClientRect').mockReturnValue(rect(400, 640))
    vi.spyOn(trigger()!, 'getBoundingClientRect').mockReturnValue(rect(560, 590))
    expect(trigger()!.getAttribute('aria-expanded')).toBe('false')
    await act(async () => trigger()!.click())
    expect(trigger()!.getAttribute('aria-expanded')).toBe('true')
    expect(trigger()!.getAttribute('aria-haspopup')).toBe('menu')
    const menu = document.querySelector<HTMLElement>('[role="menu"][aria-label="Open in"]')!
    // 590 - 400 - 8: only the panel's width to the button's left.
    expect(menu.style.maxWidth).toBe('182px')
    const shown = items()[0].querySelector<HTMLElement>('[title]')!
    expect(shown.title).toBe(url)
    // Only the head may give way; the branch tail never shrinks and wraps (to a second line, then within itself) instead of being cut.
    const [head, tail] = Array.from(shown.children) as HTMLElement[]
    expect(head.textContent).toBe('svn.example.org/repos/very-long-project-name/')
    expect(tail.textContent).toBe('branches/feature-login-rework')
    expect(shown.className).toContain('flex-wrap')
    expect(head.style.flex).toBe('1 1 8ch')
    expect(head.style.maxWidth).toBe('max-content')
    expect(tail.style.flex).toBe('0 0 auto')
    expect(tail.style.maxWidth).toBe('100%')
    expect(tail.style.whiteSpace).toBe('normal')
    expect(tail.style.overflowWrap).toBe('anywhere')
    expect(tail.className).not.toContain('truncate')

    // A wide panel lets the menu grow to 420px, never further.
    await act(async () => trigger()!.click())
    panelRect.mockReturnValue(rect(0, 640))
    await act(async () => trigger()!.click())
    expect(document.querySelector<HTMLElement>('[role="menu"][aria-label="Open in"]')!.style.maxWidth).toBe('420px')
  })

  it('marks an unavailable action with its reason so the reason reads as secondary text', async () => {
    withStatus(['openIn'])
    useAppStore.setState({ getVcsOpenIn: vi.fn(async () => [{ id: 'reveal' as const, label: 'Reveal folder', url: '', disabledReason: 'Only a workspace on this computer can be revealed.' }]) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => trigger()!.click())
    expect(items()[0].classList.contains('has-reason')).toBe(true)
  })

  it('moves focus from the reading row to the first usable action when the actions arrive', async () => {
    withStatus(['openIn'])
    let finish!: (actions: { id: 'browser' | 'reveal'; label: string; url: string; disabledReason: string }[]) => void
    useAppStore.setState({ getVcsOpenIn: vi.fn(() => new Promise<never>((resolve) => { finish = resolve as never })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => trigger()!.click())
    expect(document.activeElement).toBe(items()[0])
    await act(async () => finish([
      { id: 'browser', label: 'Open remote in browser', url: '', disabledReason: 'No web page.' },
      { id: 'reveal', label: 'Reveal folder', url: '', disabledReason: '' },
    ]))
    expect(document.activeElement).toBe(items()[1])
    await act(async () => { document.activeElement!.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })) })
    expect(trigger()!.getAttribute('aria-expanded')).toBe('false')
  })

  it('leaves focus where the person moved it while the actions were read', async () => {
    withStatus(['openIn'])
    let finish!: (actions: never[]) => void
    useAppStore.setState({ getVcsOpenIn: vi.fn(() => new Promise<never[]>((resolve) => { finish = resolve })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => trigger()!.click())
    const elsewhere = host.querySelector<HTMLButtonElement>('[aria-label="Refresh VCS status"]')!
    act(() => elsewhere.focus())
    await act(async () => finish([{ id: 'reveal', label: 'Reveal folder', url: '', disabledReason: '' } as never]))
    expect(document.activeElement).toBe(elsewhere)
  })

  it('closes on a press outside the menu and its button, and stays open on a press inside', async () => {
    withStatus(['openIn'])
    useAppStore.setState({ getVcsOpenIn: vi.fn(async () => [{ id: 'reveal' as const, label: 'Reveal folder', url: '', disabledReason: '' }]) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => trigger()!.click())
    const press = (target: Element) => act(async () => { target.dispatchEvent(new MouseEvent('mousedown', { bubbles: true })) })
    await press(items()[0])
    await press(trigger()!)
    expect(trigger()!.getAttribute('aria-expanded')).toBe('true')
    await press(document.body)
    expect(trigger()!.getAttribute('aria-expanded')).toBe('false')
  })

  it('closes a conflict menu on a press outside it', async () => {
    useAppStore.setState({
      getVcsCommitStatus: vi.fn(async () => ({
        available: true, vcsTypes: ['svn'], activeVcsType: 'svn', workspaceDirectory: '/tmp/a', branchOrRevision: '3', capabilities: ['resolve'],
        changedFiles: [{ path: 'a.txt', status: 'C', staged: false, additions: 0, deletions: 0, binary: false }], lineStatsReady: true, warning: '', error: '',
      })) as never,
    })
    await act(async () => root.render(<VcsCommitPanel />))
    const resolve = host.querySelector<HTMLButtonElement>('[aria-label="Resolve conflict in a.txt"]')!
    await act(async () => resolve.click())
    expect(resolve.getAttribute('aria-expanded')).toBe('true')
    await act(async () => { document.body.dispatchEvent(new MouseEvent('mousedown', { bubbles: true })) })
    expect(resolve.getAttribute('aria-expanded')).toBe('false')
  })
})

describe('branch merge', () => {
  const gitStatus = (changedFiles: { path: string; status: string }[], capabilities = ['status', 'commit', 'merge'], mergeInProgress = false) => ({
    available: true, vcsTypes: ['git'], activeVcsType: 'git', workspaceDirectory: '/tmp/a', branchOrRevision: 'main', capabilities, mergeInProgress,
    changedFiles: changedFiles.map((file) => ({ ...file, staged: false, additions: 0, deletions: 0, binary: false })),
    lineStatsReady: true, warning: '', error: '',
  })
  const button = (name: string) => [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => visibleText(candidate) === name)
  const dialogButton = (name: string) => [...document.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button')].find((candidate) => candidate.textContent === name)

  beforeEach(() => { bridge.send.mockReset() })

  /** The Merge dialog's own branch list, which the merge service reads for any Git workspace. */
  const listed = { ok: true, conflicts: false, conflictedFiles: [], revision: '', output: '', error: '', target: 'main', sources: [{ path: 'feature', reintegrate: false, eligible: 0, blocked: '' }] }

  it('offers Merge only for a system that declares it', async () => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => gitStatus([], ['status', 'commit'])) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(button('Merge')).toBeUndefined()
  })

  it('says when the branch had nothing left to merge', async () => {
    const merge = vi.fn(async (_id: string, _type: string, request: object) => 'sources' in request ? listed : { ok: true, conflicts: false, upToDate: true, conflictedFiles: [], revision: '', output: '', error: '' })
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => gitStatus([])) as never, mergeVcsBranch: merge })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    await act(async () => document.querySelector<HTMLButtonElement>('[aria-label="Merge from"]')!.click())
    await act(async () => document.querySelector<HTMLElement>('[role="option"]')!.click())
    await act(async () => dialogButton('Merge branch')!.click())
    expect(host.querySelector('[role="status"]')?.textContent).toContain('main is already up to date with feature. Nothing was merged.')
  })

  it('confirms the chosen local branch, then reports the merge without pushing', async () => {
    const merge = vi.fn(async (_id: string, _type: string, request: object) => 'sources' in request ? listed : { ok: true, conflicts: false, conflictedFiles: [], revision: 'abc1234', output: 'Merge made', error: '' })
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => gitStatus([])) as never, mergeVcsBranch: merge })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    // Switching a chat's branch refuses workspaces that can still be merged into, so its list is not used here.
    expect(merge).toHaveBeenCalledWith('chat-a', 'git', { sources: true })
    expect(bridge.send).not.toHaveBeenCalledWith(expect.objectContaining({ action: 'listChatBranches' }))
    expect(document.querySelector('[role="alertdialog"]')?.textContent).toContain('Merge a branch into main?')
    // Nothing is merged until a branch is chosen.
    expect(dialogButton('Merge branch')!.disabled).toBe(true)
    await act(async () => document.querySelector<HTMLButtonElement>('[aria-label="Merge from"]')!.click())
    const options = [...document.querySelectorAll<HTMLElement>('[role="option"]')].map((option) => option.textContent)
    expect(options).toEqual(['feature'])
    await act(async () => document.querySelector<HTMLElement>('[role="option"]')!.click())
    await act(async () => dialogButton('Merge branch')!.click())
    expect(merge).toHaveBeenCalledWith('chat-a', 'git', { branch: 'feature' })
    expect(document.querySelector('[role="alertdialog"]')).toBeNull()
    expect(host.querySelector('[role="status"]')?.textContent).toContain('Merged feature into main. Nothing was pushed.')
  })

  it('keeps the current chat on screen when a merge in a chat left meanwhile finishes', async () => {
    let finish!: (result: object) => void
    const merge = vi.fn((_id: string, _type: string, request: object) => 'sources' in request ? Promise.resolve(listed) : new Promise((resolve) => { finish = resolve }))
    const getStatus = vi.fn(async (id: string) => gitStatus([{ path: `${id}.ts`, status: '??' }]))
    useAppStore.setState({ getVcsCommitStatus: getStatus as never, mergeVcsBranch: merge as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    await act(async () => document.querySelector<HTMLButtonElement>('[aria-label="Merge from"]')!.click())
    await act(async () => document.querySelector<HTMLElement>('[role="option"]')!.click())
    await act(async () => dialogButton('Merge branch')!.click())
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-b' }))
    expect(host.textContent).toContain('chat-b.ts')
    getStatus.mockClear()
    await act(async () => finish({ ok: true, conflicts: false, conflictedFiles: [], revision: 'abc1234', output: '', error: '' }))
    // The chat on screen may share the merged folder, so it is read again; the one left behind is not.
    expect(getStatus.mock.calls.every(([id]) => id === 'chat-b')).toBe(true)
    expect(host.textContent).toContain('chat-b.ts')
    expect(host.textContent).not.toContain('chat-a.ts')
  })

  it('shows why the branches could not be listed', async () => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => gitStatus([])) as never, mergeVcsBranch: vi.fn(async () => ({ ...listed, ok: false, sources: [], error: 'The remote host is unavailable.' })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    expect(document.querySelector('[role="alertdialog"]')?.textContent).toContain('The remote host is unavailable.')
    expect(dialogButton('Merge branch')!.disabled).toBe(true)
  })

  it('names the files Git kept changed after an abort instead of claiming a full restore', async () => {
    const merge = vi.fn(async () => ({ ok: true, conflicts: false, conflictedFiles: [], remainingFiles: ['shared.txt'], revision: '', output: '', error: '' }))
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => gitStatus([{ path: 'shared.txt', status: ' M' }], undefined, true)) as never, mergeVcsBranch: merge })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Abort merge')!.click())
    await act(async () => [...document.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button')].find((candidate) => candidate.textContent === 'Abort merge')!.click())
    const notice = host.querySelector('[role="status"]')!.textContent
    expect(notice).toContain('Git kept the unstaged edits made during the merge in 1 file')
    expect(notice).toContain('shared.txt')
    expect(notice).not.toContain('back as it was')
  })

  it('labels the branch picker visibly', async () => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => gitStatus([])) as never, mergeVcsBranch: vi.fn(async () => listed) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    const picker = document.querySelector<HTMLButtonElement>('[aria-label="Merge from"]')!
    const label = document.querySelector<HTMLLabelElement>(`label[for="${picker.id}"]`)
    expect(label?.textContent).toBe('Merge from')
  })

  it.each([
    ['the chat agent is working', () => useAppStore.setState({ acpBindingBySessionId: { 'chat-a': { processing: true } as never } }), [] as { path: string; status: string }[], false, "Stop the chat's agent before merging."],
    ['tracked files are changed', () => undefined, [{ path: 'a.ts', status: ' M' }], false, 'Commit or discard the uncommitted changes before merging.'],
    ['the checkout is detached', () => undefined, [], true, 'This checkout is not on a branch (detached HEAD). Switch to a branch before merging.'],
  ])('disables Merge up front while %s, with the reason', async (_case, arrange, files, detached, reason) => {
    arrange()
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => ({ ...gitStatus(files), detachedHead: detached })) as never })
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      const merge = button('Merge')!
      // A reasoned disabled button stays focusable so the reason is announced.
      expect(merge.getAttribute('aria-disabled')).toBe('true')
      expect(document.getElementById(merge.getAttribute('aria-describedby') ?? '')?.textContent).toBe(reason)
      await act(async () => merge.click())
      expect(bridge.send).not.toHaveBeenCalled()
    } finally { act(() => useAppStore.setState({ acpBindingBySessionId: {} })) }
  })

  it('still offers Merge with only untracked files', async () => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => gitStatus([{ path: 'new.ts', status: '??' }])) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(button('Merge')!.disabled).toBe(false)
  })

  it('lists conflicted files after a stopped merge and confirms Abort merge', async () => {
    let conflicted = false
    const merge = vi.fn(async (_id: string, _type: string, request: object) => {
      if ('sources' in request) return listed
      if ('abort' in request) { conflicted = false; return { ok: true, conflicts: false, conflictedFiles: [], revision: '', output: '', error: '' } }
      conflicted = true
      return { ok: true, conflicts: true, conflictedFiles: ['shared.txt'], revision: '', output: 'CONFLICT', error: '' }
    })
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => gitStatus(conflicted ? [{ path: 'shared.txt', status: 'UU' }] : [], undefined, conflicted)) as never, mergeVcsBranch: merge })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    await act(async () => document.querySelector<HTMLButtonElement>('[aria-label="Merge from"]')!.click())
    await act(async () => document.querySelector<HTMLElement>('[role="option"]')!.click())
    await act(async () => dialogButton('Merge branch')!.click())
    const notice = host.querySelector('[role="status"]')!.textContent
    expect(notice).toContain('Merging feature stopped with conflicts. Resolve them and commit, or abort the merge.')
    expect(notice).toContain('shared.txt')
    // While the merge is in progress, the merge entry becomes its abort.
    expect(button('Merge')).toBeUndefined()
    // The unmerged row reads as a conflict and cannot be selected; the merge cannot be committed until it is resolved.
    expect(host.querySelector('[data-vcs-row="shared.txt"]')?.textContent).toContain('Conflict')
    // A merge commit takes every tracked change, so per-file selection is gone and the header says so.
    expect(host.querySelectorAll('[role="checkbox"]').length).toBe(0)
    // A list holding a conflict gives every row the same status column width, so file names align.
    expect(host.querySelector('[data-vcs-row="shared.txt"]')!.closest('[data-has-conflicts]')).not.toBeNull()
    expect(host.textContent).not.toContain('selected')
    expect(host.textContent).toContain('The merge commit includes every tracked change in the workspace')
    expect([...host.querySelectorAll<HTMLButtonElement>('button')].filter((candidate) => candidate.textContent === 'Commit merge').at(-1)!.disabled).toBe(true)
    await act(async () => button('Abort merge')!.click())
    expect(document.querySelector('[role="alertdialog"]')?.textContent).toContain('Abort the merge?')
    expect(document.querySelector('[role="alertdialog"]')?.textContent).toContain('leaves files Git does not track alone')
    expect(merge).not.toHaveBeenCalledWith('chat-a', 'git', { abort: true })
    await act(async () => dialogButton('Abort merge')!.click())
    expect(merge).toHaveBeenLastCalledWith('chat-a', 'git', { abort: true })
    expect(host.querySelector('[role="status"]')?.textContent).toContain('Merge aborted. Tracked files are back as they were before the merge.')
    expect(button('Merge')).toBeDefined()
  })
})

describe('merge in progress', () => {
  const status = (changedFiles: { path: string; status: string }[], mergeInProgress: boolean, capabilities = ['status', 'commit', 'merge']) => ({
    available: true, vcsTypes: ['git'], activeVcsType: 'git', workspaceDirectory: '/tmp/a', branchOrRevision: 'main', capabilities, mergeInProgress,
    changedFiles: changedFiles.map((file) => ({ ...file, staged: true, additions: 1, deletions: 0, binary: false })),
    lineStatsReady: true, warning: '', error: '',
  })
  const button = (name: string) => [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => visibleText(candidate) === name)

  it('keeps Abort merge and commits the merge whole once its conflicts are staged', async () => {
    let inProgress = true
    const merge = vi.fn(async () => { inProgress = false; return { ok: true, conflicts: false, conflictedFiles: [], revision: 'def5678', output: '', error: '' } })
    // `git add` turned the conflict into an ordinary staged change, but MERGE_HEAD is still there.
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => status(inProgress ? [{ path: 'shared.txt', status: 'M ' }] : [], inProgress)) as never, mergeVcsBranch: merge })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(button('Abort merge')).toBeDefined()
    expect(button('Merge')).toBeUndefined()
    const commit = button('Commit merge')!
    // No file selection or summary is needed: Git takes the merge whole and writes its own message.
    expect(commit.disabled).toBe(false)
    await act(async () => commit.click())
    expect(merge).toHaveBeenCalledWith('chat-a', 'git', { commit: true, message: '' })
    expect(host.querySelector('[role="status"]')?.textContent).toContain('Merge committed as def5678. Nothing was pushed.')
    expect(host.querySelector('[role="status"]')?.textContent).not.toContain('submodule')
    expect(button('Commit merge')).toBeUndefined()
    expect(button('Merge')).toBeDefined()
  })

  it('names the submodules a merge commit left on their old commit', async () => {
    let inProgress = true
    const merge = vi.fn(async () => { inProgress = false; return { ok: true, conflicts: false, conflictedFiles: [], remainingFiles: ['libs/module'], revision: 'def5678', output: '', error: '' } })
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => status(inProgress ? [{ path: 'shared.txt', status: 'M ' }] : [], inProgress)) as never, mergeVcsBranch: merge })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Commit merge')!.click())
    const notice = host.querySelector('[role="status"]')?.textContent
    expect(notice).toContain('Merge committed as def5678.')
    expect(notice).toContain('This submodule does not match the merge:libs/moduleBefore the next commit, run:git submodule update')
    expect(notice).toContain('If you moved it yourself, commit it first.')
    expect([...host.querySelectorAll('[role="status"] code')].map((code) => code.textContent)).toEqual(['libs/module', 'git submodule update'])
    const writeText = vi.fn(async () => undefined)
    vi.stubGlobal('navigator', { clipboard: { writeText } })
    await act(async () => host.querySelector<HTMLButtonElement>('button[aria-label="Copy command"]')!.click())
    vi.unstubAllGlobals()
    expect(writeText).toHaveBeenCalledWith('git submodule update')
  })

  it('disables Merge while an update runs', async () => {
    let finish: (value: { ok: boolean; conflicts: boolean; revision: string; output: string; error: string }) => void = () => undefined
    useAppStore.setState({
      getVcsCommitStatus: vi.fn(async () => status([], false, ['status', 'commit', 'update', 'merge'])) as never,
      updateVcsWorkspace: vi.fn(() => new Promise((resolve) => { finish = resolve })) as never,
    })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(button('Merge')!.disabled).toBe(false)
    await act(async () => button('Update')!.click())
    expect(button('Merge')!.getAttribute('aria-disabled')).toBe('true')
    await act(async () => finish({ ok: true, conflicts: false, revision: '2', output: '', error: '' }))
    expect(button('Merge')!.disabled).toBe(false)
  })
})

describe('SVN merge', () => {
  const svnStatus = (changedFiles: { path: string; status: string }[], mergeInProgress: boolean) => ({
    available: true, vcsTypes: ['svn'], activeVcsType: 'svn', workspaceDirectory: '/tmp/a', branchOrRevision: '5', capabilities: ['status', 'commit', 'resolve', 'merge'], mergeInProgress,
    changedFiles: changedFiles.map((file) => ({ ...file, staged: false, additions: 1, deletions: 0, binary: false })),
    lineStatsReady: true, warning: '', error: '',
  })
  const button = (name: string) => [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => candidate.textContent === name)
  const dialogButton = (name: string) => [...document.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button')].find((candidate) => candidate.textContent === name)
  const ok = { ok: true, conflicts: false, conflictedFiles: [], revision: '', output: '', error: '' }

  it('requires a Preview of the chosen source, merges at its revision, then commits the merge to SVN after confirmation', async () => {
    let merged = false
    const merge = vi.fn(async (_id: string, _type: string, request: Record<string, unknown>) => {
      if (request.sources) return { ...ok, target: '/branches/feature', sources: [{ path: '/trunk', reintegrate: false, eligible: 3, blocked: '' }, { path: '/branches/other', reintegrate: true, eligible: 1, blocked: 'Catch /branches/other up from /trunk first.' }] }
      if (request.preview) return { ...ok, revision: '42', previewed: [{ action: 'U', path: 'a.txt' }, { action: 'A', path: 'n.txt' }, { action: ' U', path: '.' }] }
      if (request.commit) { merged = false; return { ...ok, revision: '43' } }
      merged = true
      return { ...ok, revision: '42', output: "--- Merging r3 through r5 into '.':\nU    a.txt\n--- Merging r7 into '.':\nA    n.txt" }
    })
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus(merged ? [{ path: '.', status: ' M' }, { path: 'a.txt', status: 'M' }] : [], merged)) as never, mergeVcsBranch: merge as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    expect(merge).toHaveBeenCalledWith('chat-a', 'svn', { sources: true })
    expect(document.querySelector('[role="alertdialog"]')?.textContent).toContain('Merge into /branches/feature?')
    const picker = document.querySelector<HTMLButtonElement>('[aria-label="Merge from"]')!
    expect(document.querySelector(`label[for="${picker.id}"]`)?.textContent).toBe('Merge from')
    // The one source that can merge is chosen, but Merge waits for its Preview.
    expect(dialogButton('Merge branch')!.disabled).toBe(true)
    await act(async () => document.querySelector<HTMLButtonElement>('[aria-label="Merge from"]')!.click())
    const blocked = [...document.querySelectorAll<HTMLElement>('[role="option"]')].find((option) => option.textContent?.includes('/branches/other'))!
    expect((blocked as HTMLButtonElement).disabled).toBe(true)
    expect(blocked.textContent).toContain('Catch /branches/other up from /trunk first.')
    await act(async () => [...document.querySelectorAll<HTMLElement>('[role="option"]')].find((option) => option.textContent?.includes('Catch up from /trunk'))!.click())
    await act(async () => dialogButton('Preview')!.click())
    expect(merge).toHaveBeenCalledWith('chat-a', 'svn', { branch: '/trunk', preview: true })
    expect(document.querySelector('[role="alertdialog"]')?.textContent).toContain('Preview at r42: 3 paths')
    // svn's property column survives (` U`), and the root row says it is the merge tracking.
    const rootRow = [...document.querySelectorAll<HTMLElement>('[role="alertdialog"] .whitespace-pre')].map((cell) => cell.parentElement!.textContent)
    expect(rootRow).toContain(' U . (svn:mergeinfo)')
    await act(async () => dialogButton('Merge branch')!.click())
    expect(merge).toHaveBeenCalledWith('chat-a', 'svn', { branch: '/trunk', revision: '42' })
    expect(host.querySelector('[role="status"]')?.textContent).toContain('nothing has reached the server yet')
    // The merge commit's message is offered, and committing it is confirmed as a commit to the server.
    expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).toBe('Merge ^/trunk r3:r7 into ^/branches/feature')
    await act(async () => button('Commit merge')!.click())
    expect(document.querySelector('[role="alertdialog"]')?.textContent).toContain('Commit the merge to SVN?')
    expect(merge).not.toHaveBeenCalledWith('chat-a', 'svn', expect.objectContaining({ commit: true }))
    await act(async () => dialogButton('Commit to SVN')!.click())
    expect(merge).toHaveBeenCalledWith('chat-a', 'svn', { commit: true, message: 'Merge ^/trunk r3:r7 into ^/branches/feature' })
    expect(host.querySelector('[role="status"]')?.textContent).toContain('Merge committed to SVN as r43.')
  })

  /** A chat on `/branches/feature` whose Merge answers with `merged`, and whose status says a merge waits until it is committed or aborted. */
  function svnMerge(merged: Record<string, unknown>, steps: { commit?: () => Record<string, unknown>; abort?: Record<string, unknown>; capabilities?: string[] } = {}) {
    let waiting = false
    const merge = vi.fn(async (_id: string, _type: string, request: Record<string, unknown>) => {
      if (request.sources) return { ...ok, target: '/branches/feature', sources: [{ path: '/trunk', reintegrate: false, eligible: 1, blocked: '' }] }
      if (request.preview) return { ...ok, revision: '7', previewed: [{ action: 'A', path: 'n.txt' }] }
      if (request.abort) { waiting = false; return { ...ok, ...steps.abort } }
      if (request.commit) { const result = { ...ok, revision: '8', ...steps.commit?.() }; if (result.ok) waiting = false; return result }
      waiting = true
      return { ...ok, revision: '7', ...merged }
    })
    const status = vi.fn(async () => ({ ...svnStatus(waiting ? [{ path: '.', status: ' M' }] : [], waiting), ...(steps.capabilities ? { capabilities: steps.capabilities } : {}) }))
    useAppStore.setState({ getVcsCommitStatus: status as never, mergeVcsBranch: merge as never })
    return merge
  }
  const startMerge = async () => {
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    await act(async () => dialogButton('Preview')!.click())
    await act(async () => dialogButton('Merge branch')!.click())
  }

  it('says what an abort loses and keeps, and names the kept files that are unversioned afterwards', async () => {
    const merge = svnMerge({}, { abort: { remainingFiles: ['d/notes.txt', 'copy.txt'] } })
    await startMerge()
    await act(async () => button('Abort merge')!.click())
    const dialog = document.querySelector('[role="alertdialog"]')!.textContent
    expect(dialog).toContain('files the merge added are removed')
    expect(dialog).toContain('Files you made yourself are kept.')
    await act(async () => dialogButton('Abort merge')!.click())
    expect(merge).toHaveBeenLastCalledWith('chat-a', 'svn', { abort: true })
    const notice = host.querySelector('[role="status"]')!.textContent
    expect(notice).toContain('Merge aborted. The workspace is back as it was before the merge. Your own files were kept and are unversioned now:')
    expect(notice).toContain('d/notes.txt')
    expect(notice).toContain('copy.txt')
  })

  it('aborts a merge it did not start itself, as after a restart, without a warning about leftovers', async () => {
    let waiting = true
    const merge = vi.fn(async () => { waiting = false; return ok })
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus(waiting ? [{ path: '.', status: ' M' }] : [], waiting)) as never, mergeVcsBranch: merge as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Abort merge')!.click())
    await act(async () => dialogButton('Abort merge')!.click())
    expect(merge).toHaveBeenLastCalledWith('chat-a', 'svn', { abort: true })
    const notice = host.querySelector('[role="status"]')!.textContent
    expect(notice).toContain('Merge aborted. The workspace is back as it was before the merge.')
    expect(notice).not.toContain('unversioned')
  })

  it('clears the message UAM offered once its merge is aborted or gone, and never one the person wrote', async () => {
    const summary = () => host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!
    const type = (value: string) => act(async () => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(summary(), value)
      summary().dispatchEvent(new Event('input', { bubbles: true }))
    })
    const mergeFrom = async () => {
      await act(async () => button('Merge')!.click())
      await act(async () => dialogButton('Preview')!.click())
      await act(async () => dialogButton('Merge branch')!.click())
    }
    const abort = async () => {
      await act(async () => button('Abort merge')!.click())
      await act(async () => dialogButton('Abort merge')!.click())
    }
    let source = '/trunk'
    svnMerge({})
    const plain = useAppStore.getState().mergeVcsBranch
    useAppStore.setState({ mergeVcsBranch: (async (...args: Parameters<typeof plain>) => ({ ...await plain(...args), ...('sources' in args[2] ? { sources: [{ path: source, reintegrate: false, eligible: 1, blocked: '' }] } : {}) })) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await mergeFrom()
    expect(summary().value).toBe('Merge ^/trunk into ^/branches/feature')
    await abort()
    expect(summary().value).toBe('')
    // The next merge gets its own message, also when the last one ended after a visit to another chat.
    source = '/branches/other'
    await mergeFrom()
    expect(summary().value).toBe('Merge ^/branches/other into ^/branches/feature')
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-b' }))
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-a' }))
    expect(summary().value).toBe('Merge ^/branches/other into ^/branches/feature')
    await abort()
    expect(summary().value).toBe('')
    // Changed by the person, or typed before the merge: kept.
    await mergeFrom()
    await type('Merge ^/branches/other, reviewed')
    await abort()
    expect(summary().value).toBe('Merge ^/branches/other, reviewed')
    await mergeFrom()
    await abort()
    expect(summary().value).toBe('Merge ^/branches/other, reviewed')
  })

  it('does not call a merge complete when SVN left paths out, and holds its commit until it is aborted', async () => {
    svnMerge({ skipped: ['n.txt', 'd/x.txt'] })
    await startMerge()
    const notice = host.querySelector('[role="status"]')!.textContent
    expect(notice).toContain('This merge is not complete. SVN left out 2 incoming paths')
    expect(notice).toContain('n.txt')
    expect(notice).toContain('d/x.txt')
    expect(host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!.value).not.toBe('')
    expect(button('Commit merge')!.disabled).toBe(true)
    expect(host.textContent).toContain('This merge is not complete: SVN left out 2 incoming paths. Abort it, move what is in the way, then merge again.')
    await act(async () => button('Abort merge')!.click())
    await act(async () => dialogButton('Abort merge')!.click())
    expect(host.textContent).not.toContain('This merge is not complete')
  })

  it('keeps the merge\'s message through a visit to another chat, also when the merge ends there, and shares it on the same working copy', async () => {
    let waiting = false
    let finish!: () => void
    const merge = vi.fn(async (_id: string, _type: string, request: Record<string, unknown>) => {
      if (request.sources) return { ...ok, target: '/branches/feature', sources: [{ path: '/trunk', reintegrate: false, eligible: 1, blocked: '' }] }
      if (request.preview) return { ...ok, revision: '7', previewed: [{ action: 'A', path: 'n.txt' }] }
      if (request.abort) { waiting = false; return ok }
      await new Promise<void>((resolve) => { finish = resolve })
      waiting = true
      return { ...ok, revision: '7', output: "--- Merging r3 through r5 into '.':\nA    n.txt", skipped: ['n.txt'] }
    })
    const status = vi.fn(async (id: string) => id === 'chat-b' ? { ...svnStatus([], false), workspaceDirectory: '/tmp/b' } : svnStatus(waiting ? [{ path: '.', status: ' M' }] : [], waiting))
    useAppStore.setState((state) => ({ getVcsCommitStatus: status as never, mergeVcsBranch: merge as never, sessions: [...state.sessions, { ...state.sessions[0], id: 'chat-c', name: 'C' }] }))
    const summary = () => host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!
    const open = (chat: string) => act(async () => useAppStore.setState({ activeSessionId: chat }))
    await startMerge()
    await open('chat-b')
    await act(async () => finish())
    // The other chat's panel keeps showing its own working copy.
    expect(summary().value).toBe('')
    expect(button('Abort merge')).toBeUndefined()
    await open('chat-a')
    expect(summary().value).toBe('Merge ^/trunk r3:r5 into ^/branches/feature')
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(summary(), 'My own words')
      summary().dispatchEvent(new Event('input', { bubbles: true }))
    })
    await open('chat-c')
    expect(summary().value).toBe('My own words')
    expect(host.textContent).toContain('This merge is not complete')
    expect(button('Commit merge')!.disabled).toBe(true)
    // Aborted from one chat, it is over for the other.
    await act(async () => button('Abort merge')!.click())
    await act(async () => dialogButton('Abort merge')!.click())
    await open('chat-a')
    expect(summary().value).toBe('')
    expect(host.textContent).not.toContain('This merge is not complete')
  })

  it('keeps a message typed for a merge it did not start itself, as after a restart', async () => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async (id: string) => id === 'chat-b' ? { ...svnStatus([], false), workspaceDirectory: '/tmp/b' } : svnStatus([{ path: '.', status: ' M' }], true)) as never })
    const summary = () => host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!
    await act(async () => root.render(<VcsCommitPanel />))
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(summary(), 'Typed after a restart')
      summary().dispatchEvent(new Event('input', { bubbles: true }))
    })
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-b' }))
    expect(summary().value).toBe('')
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-a' }))
    expect(summary().value).toBe('Typed after a restart')
    // Leave no merge behind for the next test: it was committed outside UAM.
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus([], false)) as never })
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-b' }))
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-a' }))
  })

  it('says that a merge stopped by conflicts has later revisions left, until they are merged too', async () => {
    svnMerge({ conflicts: true, conflictedFiles: ['a.txt'], revisionsLeft: true })
    const plain = useAppStore.getState().mergeVcsBranch
    useAppStore.setState({ mergeVcsBranch: (async (...args: Parameters<typeof plain>) => ({ ...await plain(...args), ...('preview' in args[2] ? { conflicts: true, revisionsLeft: true } : {}) })) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    await act(async () => dialogButton('Preview')!.click())
    expect(document.querySelector('[role="alertdialog"]')!.textContent).toContain('SVN stops at these conflicts: once they are resolved and committed, update and merge again for the later revisions.')
    expect(document.querySelector<HTMLElement>('[role="alertdialog"] [role="status"] > span')!.style.color).toBe('var(--warning-text)')
    await act(async () => dialogButton('Merge branch')!.click())
    expect(host.querySelector('[role="status"]')!.textContent).toContain('Merging /trunk stopped at conflicts, before its later revisions.')
    expect(host.textContent).toContain('This merge stopped before later revisions of /trunk.')
    await act(async () => button('Commit merge')!.click())
    await act(async () => dialogButton('Commit to SVN')!.click())
    expect(host.querySelector('[role="status"]')!.textContent).toContain('Merge committed to SVN as r8. /trunk has later revisions left: update, then merge it again.')
  })

  it('offers Update only when SVN refused the merge commit for want of it, and takes it back once updated', async () => {
    let behind = true
    svnMerge({}, { capabilities: ['status', 'commit', 'update', 'resolve', 'merge'], commit: () => behind ? { ok: false, error: 'This branch has newer commits. Update, then commit the merge again.', updateNeeded: true } : {} })
    const update = vi.fn(async () => { behind = false; return { ok: true, conflicts: false, revision: '9', output: '', error: '', warnings: [] } })
    useAppStore.setState({ updateVcsWorkspace: update as never })
    const updateButton = () => [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => visibleText(candidate) === 'Update')!
    await startMerge()
    expect(updateButton().getAttribute('aria-disabled')).toBe('true')
    await act(async () => button('Commit merge')!.click())
    await act(async () => dialogButton('Commit to SVN')!.click())
    expect(document.querySelector('[role="alertdialog"]')!.textContent).toContain('This branch has newer commits.')
    await act(async () => dialogButton('Cancel')!.click())
    expect(updateButton().getAttribute('aria-disabled')).not.toBe('true')
    await act(async () => updateButton().click())
    expect(update).toHaveBeenCalledTimes(1)
    expect(updateButton().getAttribute('aria-disabled')).toBe('true')
    await act(async () => button('Commit merge')!.click())
    await act(async () => dialogButton('Commit to SVN')!.click())
    expect(host.querySelector('[role="status"]')?.textContent).toContain('Merge committed to SVN as r8.')
  })
})

describe('svnMergedRange', () => {
  it('reads the revisions svn merge reports', () => {
    expect(svnMergedRange("--- Merging r3 through r5 into '.':\nU    a.txt")).toBe('r3:r5')
    expect(svnMergedRange("--- Merging r9 into '.':")).toBe('r9')
    expect(svnMergedRange("--- Merging differences between repository URLs into '.':")).toBe('')
  })
})

describe('SVN merge review fixes', () => {
  it('keeps the first blocked reason on the title line and puts each later one on its own line', async () => {
    useAppStore.setState({
      getVcsCommitStatus: vi.fn(async () => ({ available: true, vcsTypes: ['svn'], activeVcsType: 'svn', workspaceDirectory: '/tmp/a', branchOrRevision: '5', capabilities: ['merge'], changedFiles: [], lineStatsReady: true, warning: '', error: '' })) as never,
      mergeVcsBranch: vi.fn(async () => ({ ok: true, conflicts: false, conflictedFiles: [], revision: '', output: '', error: '', target: '/trunk', sources: [
        { path: '/branches/feature', reintegrate: true, eligible: 1, blocked: 'Catch /branches/feature up from /trunk first: it has 2 revisions left to merge.' },
        { path: '/branches/feature-2', reintegrate: true, eligible: 0, blocked: 'Nothing left to merge from /branches/feature-2.' },
      ] })) as never,
    })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => visibleText(candidate) === 'Merge')!.click())
    const dialog = document.querySelector('[role="alertdialog"]')!
    const title = [...dialog.querySelectorAll<HTMLElement>('.font-semibold')].find((element) => element.textContent === 'Nothing can be merged now')!
    const texts = ['Catch /branches/feature up from /trunk first: it has 2 revisions left to merge.', 'Nothing left to merge from /branches/feature-2.']
    const reasons = texts.map((text) => [...title.parentElement!.querySelectorAll<HTMLElement>('span')].find((span) => span.textContent === text)!)
    expect(reasons.map((span) => [span.className, span.textContent])).toEqual([
      ['', 'Catch /branches/feature up from /trunk first: it has 2 revisions left to merge.'],
      ['block', 'Nothing left to merge from /branches/feature-2.'],
    ])
    // /branches/feature is not found inside /branches/feature-2, so neither reason gets a repeated path prefix.
    expect(dialog.textContent).not.toContain('/branches/feature:')
  })

  const svnStatus = (changedFiles: { path: string; status: string }[], mergeInProgress = false, branchOrRevision = '5') => ({
    available: true, vcsTypes: ['svn'], activeVcsType: 'svn', workspaceDirectory: '/tmp/a', branchOrRevision, svnLocation: '^/branches/feature', capabilities: ['status', 'commit', 'update', 'resolve', 'merge'], mergeInProgress,
    changedFiles: changedFiles.map((file) => ({ ...file, staged: false, additions: 0, deletions: 0, binary: false })),
    lineStatsReady: true, warning: '', error: '',
  })
  const button = (name: string) => [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => visibleText(candidate) === name)
  const reason = (element: HTMLElement) => document.getElementById(element.getAttribute('aria-describedby') ?? '')?.textContent
  const ok = { ok: true, conflicts: false, conflictedFiles: [], revision: '', output: '', error: '' }

  it('shows every blocking reason without opening the picker, and keeps each count together', async () => {
    const merge = vi.fn(async () => ({ ...ok, target: '/trunk', sources: [{ path: '/branches/a-very-long-feature-name', reintegrate: true, eligible: 2, blocked: 'Catch /branches/a-very-long-feature-name up from /trunk first: it has 1 revision left to merge.' }] }))
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus([])) as never, mergeVcsBranch: merge as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    const dialog = document.querySelector('[role="alertdialog"]')!
    expect(dialog.textContent).toContain('Nothing can be merged now')
    expect(dialog.textContent).toContain('Catch /branches/a-very-long-feature-name up from /trunk first')
    // The reason already names the branch, so it is not repeated as a prefix; title and reason share the Notice's one line.
    expect(dialog.textContent?.split('/branches/a-very-long-feature-name').length).toBe(2)
    const notice = [...dialog.querySelectorAll<HTMLElement>('.inline-block')].find((span) => span.textContent === '/branches/a-very-long-feature-name')
    expect(notice).toBeDefined()
    // The reason follows the title inline, as in the refusal Notice, rather than starting a new block line.
    expect([...dialog.querySelectorAll<HTMLElement>('.block')].some((block) => block.textContent?.startsWith('Catch /branches'))).toBe(false)
    const title = [...dialog.querySelectorAll<HTMLElement>('.font-semibold')].find((element) => element.textContent === 'Nothing can be merged now')!
    expect(title.parentElement?.textContent).toContain('Nothing can be merged now Catch /branches/a-very-long-feature-name up')
    await act(async () => document.querySelector<HTMLButtonElement>('[aria-label="Merge from"]')!.click())
    expect(document.querySelector('[role="option"]')!.textContent).toContain('(2\u00a0revisions)')
  })

  it('shows only the refusal, with the path in the title and a Close button, when native refuses on open', async () => {
    const merge = vi.fn(async () => ({ ...ok, ok: false, error: 'Part of this working copy is switched to another path. Switch it back before merging.' }))
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus([])) as never, mergeVcsBranch: merge as never })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => button('Merge')!.click())
    const dialog = document.querySelector('[role="alertdialog"]')!
    // Every merge dialog title uses the repository-path form (/branches/feature), not svn's ^/ form.
    expect(dialog.textContent).toContain("Can't merge into /branches/feature")
    expect(dialog.textContent).not.toContain('^/branches/feature')
    expect(dialog.textContent).toContain('Part of this working copy is switched to another path.')
    expect(dialog.querySelector('[aria-label="Merge from"]')).toBeNull()
    const buttons = [...dialog.querySelectorAll<HTMLButtonElement>('button')].map((candidate) => visibleText(candidate))
    expect(buttons).toEqual(['Close'])
    await act(async () => [...dialog.querySelectorAll<HTMLButtonElement>('button')][0].click())
    expect(document.querySelector('[role="alertdialog"]')).toBeNull()
  })

  it.each([
    ['mixed revisions', svnStatus([], false, '4818:4821'), 'This working copy has items at different revisions (r4818:4821). Update it, then merge.'],
    ['local changes', svnStatus([{ path: 'a.txt', status: 'M' }]), 'Commit or revert the local changes before merging.'],
  ])('disables Merge up front for %s with the SVN reason', async (_case, status, expected) => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => status) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    const merge = button('Merge')!
    expect(merge.getAttribute('aria-disabled')).toBe('true')
    expect(reason(merge)).toBe(expected)
  })

  it('does not count what svn:externals brings in as a local change, but does count an edited external file', async () => {
    const externals = [{ path: 'ext', status: 'X', external: true }, { path: 'h.txt', status: '    X', external: true }, { path: 'ext/a.txt', status: 'M', external: true }, { path: 'ext/b.txt', status: 'C', external: true }]
    const show = async (changedFiles: { path: string; status: string }[], merging = false) => {
      act(() => root.unmount())
      root = createRoot(host)
      useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus(changedFiles, merging)) as never })
      await act(async () => root.render(<VcsCommitPanel />))
    }
    await show(externals)
    expect(button('Merge')!.getAttribute('aria-disabled')).not.toBe('true')
    expect(button('Merge')!.disabled).toBe(false)
    await show([...externals, { path: 'edited.txt', status: 'M   X' }])
    expect(reason(button('Merge')!)).toBe('Commit or revert the local changes before merging.')
    // A conflict inside an external folder is not one this merge has to settle.
    await show([...externals, { path: '.', status: ' M' }], true)
    expect(host.textContent).not.toContain('before committing the merge.')
  })

  it('labels the root merge-tracking row and disables Update while the merge is uncommitted', async () => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus([{ path: '.', status: ' M' }, { path: 'a.txt', status: 'M' }], true)) as never })
    await act(async () => root.render(<VcsCommitPanel />))
    const row = host.querySelector<HTMLElement>('[data-vcs-row="."]')!
    expect(row.getAttribute('aria-label')).toBe('Review the merge-tracking property change (svn:mergeinfo) on the working copy root')
    // A short name that fits narrow panels, the property in place of a path, and a merge mark instead of the content letter M.
    expect(row.querySelector('.uam-rv-file__name')?.textContent).toBe('Merge tracking')
    expect(row.querySelector('.uam-rv-file__dir')?.textContent).toBe('svn:mergeinfo')
    expect(row.hasAttribute('data-merge-tracking')).toBe(true)
    // The tooltip names the row instead of its path (`.`), and the mark is not the Resolve button's GitMerge icon.
    expect(row.querySelector('.uam-rv-file__path')?.getAttribute('title')).toBe('Merge tracking (svn:mergeinfo)')
    expect(row.querySelector('[data-merge-tracking-mark]')?.getAttribute('class')).toContain('lucide-merge')
    expect(row.querySelector('[data-merge-tracking-mark]')?.getAttribute('class')).not.toContain('lucide-git-merge')
    expect(row.querySelector('.uam-rv-file__status [data-merge-tracking-mark]')).not.toBeNull()
    expect(row.querySelector('.uam-rv-file__status')?.textContent).toBe('')
    expect(row.textContent).toContain('property')
    expect(row.textContent).not.toContain('+0')
    const update = button('Update')!
    expect(update.getAttribute('aria-disabled')).toBe('true')
    expect(reason(update)).toBe('Commit or abort the merge before updating.')
  })

  it('names a source without the path in its reason once, as a prefix', async () => {
    const host2 = document.createElement('div')
    document.body.appendChild(host2)
    const root2 = createRoot(host2)
    useAppStore.setState({
      sessions: [{ id: 'chat-a', name: 'A', viewMode: 'chat', folderId: null, workspaceDirectory: '/tmp/a', createdAt: new Date(), updatedAt: new Date() }],
      activeSessionId: 'chat-a', svnEnabled: true,
      getVcsCommitStatus: vi.fn(async () => ({ available: true, vcsTypes: ['svn'], activeVcsType: 'svn', workspaceDirectory: '/tmp/a', branchOrRevision: '5', capabilities: ['merge'], changedFiles: [], lineStatsReady: true, warning: '', error: '' })) as never,
      mergeVcsBranch: vi.fn(async () => ({ ok: true, conflicts: false, conflictedFiles: [], revision: '', output: '', error: '', target: '/trunk', sources: [{ path: '/branches/x', reintegrate: true, eligible: 1, blocked: "SVN's merge tracking could not be read here." }] })) as never,
    })
    await act(async () => root2.render(<VcsCommitPanel />))
    await act(async () => [...host2.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => visibleText(candidate) === 'Merge')!.click())
    expect(document.querySelector('[role="alertdialog"]')?.textContent).toContain("/branches/x: SVN's merge tracking could not be read here.")
    act(() => root2.unmount())
    host2.remove()
  })
})

describe('SVN commit selection', () => {
  type Row = { path: string; status: string; external?: boolean; commitWith?: string[]; commitBlocked?: string; folder?: boolean; wholeFolder?: boolean }
  const svnStatus = (rows: Row[]) => ({
    available: true, vcsTypes: ['svn'], activeVcsType: 'svn', workspaceDirectory: '/tmp/a', branchOrRevision: '5', capabilities: ['status', 'commit'],
    changedFiles: rows.map((row) => ({ staged: false, additions: 0, deletions: 0, binary: false, ...row })),
    lineStatsReady: true, warning: '', error: '',
  })
  const original = useAppStore.getState().commitVcsChanges
  afterEach(() => { useAppStore.setState({ commitVcsChanges: original }) })
  const show = async (rows: Row[]) => {
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus(rows)) as never })
    await act(async () => root.render(<VcsCommitPanel />))
  }
  const box = (path: string) => [...host.querySelectorAll<HTMLButtonElement>('[role="checkbox"]')].find((candidate) => candidate.closest('.uam-rv-file')?.querySelector(`[data-vcs-row="${path}"]`))!
  const ticked = () => [...host.querySelectorAll<HTMLButtonElement>('[role="checkbox"][aria-checked="true"]')].map((candidate) => candidate.getAttribute('aria-label')!.replace('Deselect ', ''))
  const click = async (element: HTMLElement) => { await act(async () => element.click()) }
  const summary = (value: string) => act(() => {
    const input = host.querySelector<HTMLInputElement>('[aria-label="Commit summary"]')!
    Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, value)
    input.dispatchEvent(new Event('input', { bubbles: true }))
  })
  const commitButton = () => [...host.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => /^Commit \d+ (file|folder)/.test(visibleText(candidate)))!
  const dialog = () => document.querySelector<HTMLElement>('[role="alertdialog"]')
  const dialogButton = (name: string) => [...dialog()!.querySelectorAll<HTMLButtonElement>('button')].find((candidate) => visibleText(candidate) === name)!

  it('lists externals without counting them or letting them be selected', async () => {
    await show([
      { path: 'a.txt', status: 'M' }, { path: 'ext', status: 'X', external: true }, { path: 'ext/in.txt', status: 'M', external: true }, { path: 'pinned.txt', status: 'M   X' },
    ])
    expect(host.textContent).toContain('1 changed file · 3 external')
    await click(host.querySelector<HTMLButtonElement>('[aria-label="Select all changed files"]')!)
    expect(host.textContent).toContain('1 selected')
    expect(ticked()).toContain('a.txt')
    for (const path of ['ext', 'ext/in.txt', 'pinned.txt'])
    {
      expect(box(path).getAttribute('aria-disabled')).toBe('true')
      expect(box(path).closest('[data-blocked]')!.querySelector('.uam-rv-file__reason')!.textContent).toBe('From svn:externals. Commit it from its own checkout.')
      expect(box(path).getAttribute('aria-label')).toBe(`${path} cannot be selected. From svn:externals. Commit it from its own checkout.`)
      await click(box(path))
      expect(box(path).getAttribute('aria-checked')).toBe('false')
    }
  })

  it('ticks and unticks what SVN commits together as one', async () => {
    await show([
      { path: 'old', status: 'D', commitWith: ['new'], wholeFolder: true }, { path: 'new', status: 'A  +', commitWith: ['old'], wholeFolder: true },
      { path: 'new/edited.txt', status: 'M  +', commitWith: ['new'] }, { path: 'other.txt', status: 'M' },
    ])
    await click(box('new/edited.txt'))
    expect(ticked().sort()).toEqual(['new', 'new/edited.txt', 'old'])
    await click(box('new/edited.txt'))
    expect(ticked().sort()).toEqual(['new', 'old'])
    await click(box('new/edited.txt'))
    await click(box('old'))
    expect(ticked()).toEqual([])
  })

  it('keeps a row from being selected when what it needs is conflicted or outside this workspace', async () => {
    await show([
      { path: 'moved.txt', status: 'D', commitWith: ['../elsewhere.txt'] }, { path: 'copy', status: 'A  + C', commitWith: ['from'] }, { path: 'from', status: 'D', commitWith: ['copy'] },
      { path: 'clash', status: 'C' }, { path: 'needs', status: 'D', commitWith: ['clash'] }, { path: 'needs-too', status: 'M', commitWith: ['needs'] }, { path: 'free.txt', status: 'M' },
      { path: 'gone/new.txt', status: '?', commitBlocked: "Its folder 'gone' is being deleted. Commit that deletion first." },
    ])
    expect(box('gone/new.txt').getAttribute('aria-label')).toBe("gone/new.txt cannot be selected. Its folder 'gone' is being deleted. Commit that deletion first.")
    expect(box('moved.txt').getAttribute('aria-label')).toBe('moved.txt cannot be selected. SVN commits this together with ../elsewhere.txt, which cannot be committed here.')
    expect(box('needs').getAttribute('aria-disabled')).toBe('true')
    expect(box('needs-too').getAttribute('aria-disabled')).toBe('true')
    await click(host.querySelector<HTMLButtonElement>('[aria-label="Select all changed files"]')!)
    expect(box('free.txt').getAttribute('aria-checked')).toBe('true')
    expect(box('needs').getAttribute('aria-checked')).toBe('false')
  })

  it('drops a tick a refresh made impossible or left without what it needs', async () => {
    await show([{ path: 'a.txt', status: 'D' }, { path: 'b.txt', status: 'M' }, { path: 'c.txt', status: 'M' }])
    await click(host.querySelector<HTMLButtonElement>('[aria-label="Select all changed files"]')!)
    expect(host.textContent).toContain('3 selected')
    useAppStore.setState({ getVcsCommitStatus: vi.fn(async () => svnStatus([{ path: 'a.txt', status: 'D', commitWith: ['new.txt'] }, { path: 'new.txt', status: 'A  +', commitWith: ['a.txt'] }, { path: 'b.txt', status: 'M   X' }, { path: 'c.txt', status: 'M' }])) as never })
    await click(host.querySelector<HTMLButtonElement>('[aria-label="Refresh VCS status"]')!)
    expect(ticked()).toEqual(['c.txt'])
  })

  it('names files and folders apart, and marks only blocked rows', async () => {
    await show([
      { path: 'a.txt', status: 'M' }, { path: 'b.txt', status: 'M' }, { path: 'new', status: '?', folder: true }, { path: 'old', status: 'D', wholeFolder: true }, { path: 'clash', status: 'C' },
    ])
    expect(host.textContent).toContain('3 changed files and 2 folders')
    expect(host.textContent).not.toContain('external')
    // A conflict keeps its own word and actions.
    expect(host.querySelectorAll('[data-blocked]')).toHaveLength(0)
    await click(box('a.txt'))
    await click(box('new'))
    expect(visibleText(commitButton())).toBe('Commit 1 file and 1 folder')
    await click(box('a.txt'))
    expect(visibleText(commitButton())).toBe('Commit 1 folder')
  })

  it('confirms folders SVN commits whole, but not files', async () => {
    const commit = vi.fn(async () => ({ ok: true, message: 'Committed' }))
    useAppStore.setState({ commitVcsChanges: commit as never })
    await show([
      { path: 'file.txt', status: 'D' }, { path: 'old', status: 'D', wholeFolder: true }, { path: 'old/sub', status: 'D', wholeFolder: true }, { path: 'copy', status: 'A  +', wholeFolder: true },
    ])
    summary('Tidy up')
    await click(box('old'))
    await click(box('old/sub'))
    await click(box('copy'))
    await click(commitButton())
    expect(commit).not.toHaveBeenCalled()
    expect(dialog()!.textContent).toContain('everything inside them')
    expect(dialog()!.textContent).toContain('old (deleted)')
    expect(dialog()!.textContent).not.toContain('old/sub')
    expect(dialog()!.textContent).toContain('copy (copied or moved)')
    expect(dialog()!.textContent).toContain('only if they are selected too')
    await click(dialogButton('Cancel'))
    expect(dialog()).toBeNull()
    expect(commit).not.toHaveBeenCalled()
    await click(commitButton())
    await click(dialogButton('Commit 3 folders'))
    expect(commit).toHaveBeenCalledWith('chat-a', 'svn', 'Tidy up', ['old', 'old/sub', 'copy'])
    await act(async () => { useAppStore.setState({ activeSessionId: 'chat-b' }) })
    commit.mockClear()
    summary('One file')
    await click(box('file.txt'))
    await click(commitButton())
    expect(dialog()).toBeNull()
    expect(commit).toHaveBeenCalledTimes(1)
  })
})

describe('SVN through Git', () => {
  type MirrorState = Awaited<ReturnType<ReturnType<typeof useAppStore.getState>['getSvnMirrorState']>>
  type PublishResult = Awaited<ReturnType<ReturnType<typeof useAppStore.getState>['publishSvnMirror']>>
  const commits = [
    { commit: 'c1', subject: 'Add the parser', files: ['src/parser.c', 'src/parser.h'] },
    { commit: 'c2', subject: 'Wire the parser in', files: Array.from({ length: 11 }, (_, index) => `src/file${index}.c`) },
  ]
  const state = (patch: Partial<MirrorState> = {}): MirrorState => ({ ok: true, error: '', mirror: true, svnPath: 'trunk', upstream: 'svn/trunk', branch: 'uam/a', revision: 42, commits, rebaseRequired: false, rebaseCommand: '', ...patch })
  const original = useAppStore.getState()
  afterEach(() => { useAppStore.setState({ getSvnMirrorState: original.getSvnMirrorState, pullSvnMirror: original.pullSvnMirror, publishSvnMirror: original.publishSvnMirror }) })
  const buttonByText = (text: string, scope: ParentNode = host) => [...scope.querySelectorAll<HTMLButtonElement>('button')].find((button) => visibleText(button).trim() === text)
  const dialog = () => document.querySelector<HTMLElement>('[role="dialog"][aria-labelledby]')

  it('shows nothing for a chat that is not in this mode', async () => {
    const getState = vi.fn(async () => state({ mirror: false }))
    useAppStore.setState({ getSvnMirrorState: getState })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(getState).toHaveBeenCalledWith('chat-a')
    expect(host.querySelector('[data-svn-mirror]')).toBeNull()
    expect(buttonByText('Pull from SVN')).toBeUndefined()
  })

  it('keeps the path and the buttons apart so the buttons wrap below a long path, which breaks only after a slash', async () => {
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state({ svnPath: 'branches/feature-login/sub' })) })
    await act(async () => root.render(<VcsCommitPanel />))
    const row = host.querySelector<HTMLElement>('[data-svn-mirror]')!
    expect(row.className).toContain('flex-wrap')
    const path = row.querySelector<HTMLElement>('[data-svn-mirror-path]')!
    const actions = row.querySelector<HTMLElement>('[data-svn-mirror-actions]')!
    // The path group takes the row's width and may shrink; the buttons stay together and move to the next line.
    expect(path.className).toContain('min-w-0')
    expect(path.className).toContain('flex-[1_1_auto]')
    expect(actions.className).toContain('shrink-0')
    expect(actions.contains(buttonByText('Pull from SVN')!) && actions.contains(buttonByText('Publish to SVN')!)).toBe(true)
    expect(path.contains(buttonByText('Pull from SVN')!)).toBe(false)
    // Break opportunities only after each slash, never inside a folder name.
    const wbrs = [...path.querySelectorAll('wbr')]
    expect(wbrs).toHaveLength(2)
    for (const wbr of wbrs) expect(wbr.previousSibling?.textContent?.endsWith('/')).toBe(true)
    expect(path.textContent).toContain('branches/feature-login/sub · r42')
    // The revision never splits from its marker.
    expect(path.querySelector('.whitespace-nowrap')!.textContent).toBe(' · r42')
  })

  it('shows the SVN path and revision, and disables Publish with a reason when there is nothing to publish', async () => {
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state({ commits: [] })) })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(host.querySelector('[data-svn-mirror]')!.textContent).toContain('trunk · r42')
    expect(buttonByText('Pull from SVN')!.disabled).toBe(false)
    // Focusable while unavailable, so the reason is announced and shown as a tooltip.
    expect(buttonByText('Publish to SVN')!.getAttribute('aria-disabled')).toBe('true')
    expect(host.querySelector('[data-svn-mirror]')!.textContent).toContain('No new commits to publish.')
    await act(async () => buttonByText('Publish to SVN')!.click())
    expect(dialog()).toBeNull()
  })

  it('pulls without confirmation, shows progress, then the outcome, and reloads the state', async () => {
    let finish!: (value: { ok: boolean; error: string; imported: number[]; revision: number; warning: string }) => void
    const getState = vi.fn(async () => state())
    const pull = vi.fn(() => new Promise<{ ok: boolean; error: string; imported: number[]; revision: number; warning: string }>((resolve) => { finish = resolve }))
    useAppStore.setState({ getSvnMirrorState: getState, pullSvnMirror: pull })
    await act(async () => root.render(<VcsCommitPanel />))
    const calls = getState.mock.calls.length
    await act(async () => buttonByText('Pull from SVN')!.click())
    expect(pull).toHaveBeenCalledWith('chat-a', expect.any(String))
    expect(dialog()).toBeNull()
    expect(buttonByText('Pulling…')).toBeDefined()
    expect(buttonByText('Publish to SVN')!.disabled).toBe(true)
    await act(async () => finish({ ok: true, error: '', imported: [7, 5, 6], revision: 7, warning: '' }))
    expect(host.querySelector('[role="status"]')!.textContent).toContain('Pulled r5 to r7.')
    expect(getState.mock.calls.length).toBeGreaterThan(calls)
    pull.mockResolvedValueOnce({ ok: true, error: '', imported: [], revision: 7, warning: '' })
    await act(async () => buttonByText('Pull from SVN')!.click())
    expect(host.querySelector('[role="status"]')!.textContent).toContain('SVN has no newer revisions.')
    // Nothing happened, so the outcome is information rather than a success.
    expect(host.querySelector('[role="status"]')!.textContent).toMatch(/^Notice/)
    // Something Git cannot hold was left out: the outcome stays, with the reason below it as a warning.
    pull.mockResolvedValueOnce({ ok: true, error: '', imported: [8], revision: 8, warning: 'Left out of the Git mirror: trunk/lib/.git (SVN r8).' })
    await act(async () => buttonByText('Pull from SVN')!.click())
    expect(host.querySelector('[role="status"]')!.textContent).toContain('Pulled r8.Left out of the Git mirror: trunk/lib/.git (SVN r8).')
    expect(host.querySelector('[role="status"]')!.textContent).toMatch(/^Warning/)
    pull.mockResolvedValueOnce({ ok: false, error: 'SVN could not be reached.', imported: [], revision: 0, warning: '' })
    await act(async () => buttonByText('Pull from SVN')!.click())
    expect(host.querySelector('[role="alert"]')!.textContent).toContain('SVN could not be reached.')
  })

  it('lists every file of a long commit in full inside the scrolling dialog body', async () => {
    const files = Array.from({ length: 60 }, (_, index) => `branches/feature-login/src/deeply/nested/module${index}/implementation-file-${index}.c`)
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state({ commits: [{ commit: 'c9', subject: 'Large change', files }] })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => buttonByText('Publish to SVN')!.click())
    const open = dialog()!
    const shown = [...open.querySelectorAll('ol[aria-label="Commits to publish"] ul li')]
    expect(shown.map((file) => file.textContent)).toEqual(files)
    // Names are never cut: they wrap, and the list sits in the dialog's scrolling body.
    for (const file of shown) expect(file.className).not.toContain('truncate')
    expect(open.querySelector('ol[aria-label="Commits to publish"]')!.closest('.uam-dialog__body')).not.toBeNull()
  })

  it('lists every commit and its files in the Publish dialog and sends exactly the shown ids', async () => {
    const publish = vi.fn(async (): Promise<PublishResult> => ({ ok: true, error: '', published: [{ commit: 'c1', revision: 12 }, { commit: 'c2', revision: 13 }], changed: false }))
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state()), publishSvnMirror: publish })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => buttonByText('Publish to SVN')!.click())
    const open = dialog()!
    expect(open.querySelector('h2')!.textContent).toBe('Publish to SVN')
    expect(open.textContent).toContain('Each commit becomes one SVN revision on trunk, in this order:')
    const items = [...open.querySelectorAll('ol[aria-label="Commits to publish"] > li')]
    expect(items.map((item) => item.querySelector('.font-medium')!.textContent)).toEqual(['Add the parser', 'Wire the parser in'])
    expect([...items[0].querySelectorAll('ul li')].map((file) => file.textContent)).toEqual(['src/parser.c', 'src/parser.h'])
    // Every file of every commit, with nothing summarised (David, 2026-12-15).
    expect([...items[1].querySelectorAll('ul li')].map((file) => file.textContent)).toEqual(Array.from({ length: 11 }, (_, index) => `src/file${index}.c`))
    expect(items[1].textContent).not.toContain('more')
    expect(document.activeElement).toBe(buttonByText('Cancel', open))
    expect(publish).not.toHaveBeenCalled()
    await act(async () => buttonByText('Publish 2 commits', open)!.click())
    expect(publish).toHaveBeenCalledWith('chat-a', ['c1', 'c2'], 'trunk')
    expect(dialog()).toBeNull()
    expect(host.querySelector('[role="status"]')!.textContent).toContain('Published 2 commits to trunk (r12\u2011r13).')
  })

  it('asks again with the new list when the branch changed, and Escape cancels', async () => {
    const changed = [...commits, { commit: 'c3', subject: 'Late fix', files: ['src/late.c'] }]
    const getState = vi.fn(async () => state())
    const publish = vi.fn(async (): Promise<PublishResult> => ({ ok: true, error: '', published: [], changed: true }))
    useAppStore.setState({ getSvnMirrorState: getState, publishSvnMirror: publish })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => buttonByText('Publish to SVN')!.click())
    getState.mockImplementation(async () => state({ commits: changed }))
    await act(async () => buttonByText('Publish 2 commits', dialog()!)!.click())
    expect(publish).toHaveBeenCalledTimes(1)
    const open = dialog()!
    expect(open.textContent).toContain('The branch changed; review the commits again.')
    expect([...open.querySelectorAll('ol[aria-label="Commits to publish"] > li .font-medium')].map((item) => item.textContent)).toEqual(['Add the parser', 'Wire the parser in', 'Late fix'])
    expect(host.querySelector('[role="status"]')?.textContent ?? '').not.toContain('Published')
    publish.mockResolvedValueOnce({ ok: true, error: '', published: [{ commit: 'c1', revision: 12 }, { commit: 'c2', revision: 13 }, { commit: 'c3', revision: 14 }], changed: false })
    await act(async () => buttonByText('Publish 3 commits', open)!.click())
    expect(publish).toHaveBeenLastCalledWith('chat-a', ['c1', 'c2', 'c3'], 'trunk')
    expect(host.querySelector('[role="status"]')!.textContent).toContain('Published 3 commits to trunk (r12\u2011r14).')
    await act(async () => buttonByText('Publish to SVN')!.click())
    await act(async () => { window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })) })
    expect(dialog()).toBeNull()
    expect(publish).toHaveBeenCalledTimes(2)
  })

  it('re-asks from the real refused changed reply instead of closing with an error', async () => {
    const getState = vi.fn(async () => state())
    const publish = vi.fn(async (): Promise<PublishResult> => ({ ok: false, error: 'The branch changed; review the commits again.', published: [], changed: true }))
    useAppStore.setState({ getSvnMirrorState: getState, publishSvnMirror: publish })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => buttonByText('Publish to SVN')!.click())
    getState.mockImplementation(async () => state({ commits: [commits[1]] }))
    await act(async () => buttonByText('Publish 2 commits', dialog()!)!.click())
    expect(dialog()!.textContent).toContain('The branch changed; review the commits again.')
    expect(buttonByText('Publish 1 commit', dialog()!)).toBeDefined()
    expect(host.querySelector('[role="alert"].uam-notice')).toBeNull()
  })

  it('names the SVN branch when the changed branch needs a rebase', async () => {
    const getState = vi.fn(async () => state({ svnPath: 'branches/rel-1.0', upstream: 'svn/branches/rel-1%2E0' }))
    useAppStore.setState({ getSvnMirrorState: getState, publishSvnMirror: vi.fn(async (): Promise<PublishResult> => ({ ok: false, error: '', published: [], changed: true })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => buttonByText('Publish to SVN')!.click())
    getState.mockImplementation(async () => state({ svnPath: 'branches/rel-1.0', upstream: 'svn/branches/rel-1%2E0', rebaseRequired: true, rebaseCommand: 'git rebase svn/branches/rel-1%2E0', commits: [] }))
    await act(async () => buttonByText('Publish 2 commits', dialog()!)!.click())
    expect(dialog()).toBeNull()
    expect(host.querySelector('[role="status"].uam-notice')!.textContent).toBe('Warning The branch changed. Pull from SVN, then rebase onto branches/rel-1.0.')
    expect(host.querySelector('[data-svn-mirror-rebase] code')!.textContent).toBe('git rebase svn/branches/rel-1%2E0')
  })

  it('shows the spaces that belong to a file name in the Publish list', async () => {
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state({ commits: [{ commit: 'c1', subject: 'Remove notes', files: [' notes.txt'] }] })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => buttonByText('Publish to SVN')!.click())
    const file = dialog()!.querySelector('ul[aria-label="Files in Remove notes"] > li')!
    expect(file.textContent).toBe(' notes.txt')
    expect(file.classList.contains('whitespace-pre-wrap')).toBe(true)
  })

  it('names the commits already in SVN when a Publish fails part-way', async () => {
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state()), publishSvnMirror: vi.fn(async (): Promise<PublishResult> => ({ ok: false, error: 'SVN refused the commit.', published: [{ commit: 'c1', revision: 12 }, { commit: 'c2', revision: 14 }], changed: false })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => buttonByText('Publish to SVN')!.click())
    await act(async () => buttonByText('Publish 2 commits', dialog()!)!.click())
    const notice = host.querySelector('[role="alert"]')!.textContent
    expect(notice).toContain('SVN refused the commit.')
    expect(notice).toContain('Already in SVN: 2 of the commits (r12\u2060\u2013\u2060r14).')
  })

  it('says to pull and rebase instead of offering a Publish list when the branch needs it', async () => {
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state({ svnPath: 'branches/rel-1.0', upstream: 'svn/branches/rel-1%2E0', rebaseRequired: true, rebaseCommand: 'git rebase svn/branches/rel-1%2E0', commits: [] })) })
    await act(async () => root.render(<VcsCommitPanel />))
    const publishButton = buttonByText('Publish to SVN')!
    expect(publishButton.disabled).toBe(true)
    // The visible line is the reason, linked for screen readers; no tooltip covers the branch row above it.
    const line = host.querySelector<HTMLElement>('[data-svn-mirror-rebase]')!
    expect(line.textContent).toBe('Pull from SVN, then rebase onto branches/rel-1.0: git rebase svn/branches/rel-1%2E0 (Git needs the % codes)')
    // Only the command has the name as Git has it, so it works when run.
    expect(line.querySelector('code')!.textContent).toBe('git rebase svn/branches/rel-1%2E0')
    expect(publishButton.getAttribute('aria-describedby')).toBe(line.id)
    expect(publishButton.textContent).not.toContain('rebase onto')
    await act(async () => publishButton.click())
    expect(dialog()).toBeNull()
  })

  it('does not explain codes when the rebase command has none', async () => {
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state({ rebaseRequired: true, rebaseCommand: 'git rebase svn/trunk', commits: [] })) })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(host.querySelector('[data-svn-mirror-rebase]')!.textContent).toBe('Pull from SVN, then rebase onto trunk: git rebase svn/trunk')
  })

  it('shows the command that moves only the chat\'s own commits when the chat started from a newer checkout', async () => {
    const command = `git rebase --onto svn/trunk ${'4f'.repeat(20)}`
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state({ rebaseRequired: true, rebaseCommand: command, commits: [] })) })
    await act(async () => root.render(<VcsCommitPanel />))
    const line = host.querySelector<HTMLElement>('[data-svn-mirror-rebase]')!
    expect(line.querySelector('code')!.textContent).toBe(command)
    expect(line.textContent).toBe(`Pull from SVN, then rebase onto trunk: ${command}`)
  })

  it('keeps the shown row when a later state read fails, and hides it only when native says the chat left the mode', async () => {
    const getState = vi.fn(async () => state())
    useAppStore.setState({ getSvnMirrorState: getState })
    await act(async () => root.render(<VcsCommitPanel />))
    expect(host.querySelector('[data-svn-mirror]')).not.toBeNull()
    getState.mockImplementation(async () => ({ ...state({ mirror: false }), ok: false, error: 'The SVN mirror state is already being read.' }))
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Refresh VCS status"]')!.click())
    expect(host.querySelector('[data-svn-mirror]')!.textContent).toContain('trunk · r42')
    getState.mockImplementation(async () => state({ mirror: false }))
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Refresh VCS status"]')!.click())
    expect(host.querySelector('[data-svn-mirror]')).toBeNull()
  })

  it('keeps an older successful read when the newer concurrent one is refused', async () => {
    let finishFirst!: (value: MirrorState) => void
    const getState = vi.fn(() => new Promise<MirrorState>((resolve) => { finishFirst = resolve }))
    useAppStore.setState({ getSvnMirrorState: getState })
    await act(async () => root.render(<VcsCommitPanel />))
    const first = finishFirst
    getState.mockImplementationOnce(async () => ({ ...state({ mirror: false }), ok: false, error: 'The SVN mirror state is already being read.' }))
    await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Refresh VCS status"]')!.click())
    await act(async () => first(state()))
    expect(host.querySelector('[data-svn-mirror]')).not.toBeNull()
  })

  it('shows a read that finishes after a visit to another chat', async () => {
    let finishFirst!: (value: MirrorState) => void
    const refused = { ...state({ mirror: false }), ok: false, error: 'The SVN mirror state is already being read.' }
    const getState = vi.fn((id: string) => Promise.resolve(id === 'chat-b' ? state({ mirror: false }) : refused))
    getState.mockImplementationOnce(() => new Promise<MirrorState>((resolve) => { finishFirst = resolve }))
    useAppStore.setState({ getSvnMirrorState: getState })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-b' }))
    await act(async () => useAppStore.setState({ activeSessionId: 'chat-a' }))
    await act(async () => finishFirst(state()))
    expect(host.querySelector('[data-svn-mirror]')!.textContent).toContain('trunk · r42')
  })

  it('shows a refused Publish in the panel notice', async () => {
    useAppStore.setState({ getSvnMirrorState: vi.fn(async () => state()), publishSvnMirror: vi.fn(async (): Promise<PublishResult> => ({ ok: false, error: 'SVN has newer revisions. Pull first.', published: [], changed: false })) })
    await act(async () => root.render(<VcsCommitPanel />))
    await act(async () => buttonByText('Publish to SVN')!.click())
    await act(async () => buttonByText('Publish 2 commits', dialog()!)!.click())
    expect(dialog()).toBeNull()
    expect(host.querySelector('[role="alert"]')!.textContent).toContain('SVN has newer revisions. Pull first.')
  })
})

describe('pathMention', () => {
  it('finds a path only as a whole name', () => {
    expect(pathMention('Catch /branches/feature up from /trunk first.', '/branches/feature')).toBe(6)
    expect(pathMention('Nothing left to merge from /branches/feature.', '/branches/feature')).toBe(27)
    expect(pathMention('Catch /branches/feature-2 up from /trunk first.', '/branches/feature')).toBe(-1)
    expect(pathMention('From /branches/feature.v2 only.', '/branches/feature')).toBe(-1)
    expect(pathMention('Catch /branches/feature-2 up; /branches/feature: later.', '/branches/feature')).toBe(30)
    expect(pathMention('x/branches/feature y', '/branches/feature')).toBe(-1)
  })
})
