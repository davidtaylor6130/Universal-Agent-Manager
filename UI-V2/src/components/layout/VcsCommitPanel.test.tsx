import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'
import { VcsCommitPanel, splitUrlForDisplay } from './VcsCommitPanel'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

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

  it('keeps command output collapsed after a commit', async () => {
    const original = useAppStore.getState().commitVcsChanges
    useAppStore.setState({ commitVcsChanges: vi.fn(async () => ({ ok: true, message: '[main abc123] Summary' })) })
    try {
      await act(async () => root.render(<VcsCommitPanel />))
      await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Select owned-by-a.ts"]')!.click())
      typeSummary('Summary')
      await act(async () => commitButton().click())
      const output = host.querySelector('details')!
      expect(output.querySelector('summary')!.textContent).toBe('Command output')
      expect(output.open).toBe(false)
      expect(output.querySelector('pre')!.textContent).toBe('[main abc123] Summary')
    } finally { act(() => useAppStore.setState({ commitVcsChanges: original })) }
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
})
