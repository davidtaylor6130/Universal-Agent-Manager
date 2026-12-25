import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { sendToCEF } from '../../ipc/cefBridge'
import { useAppStore } from '../../store/useAppStore'
import type { Session } from '../../types/session'
import { NewChatBranchPicker } from './NewChatBranchPicker'

vi.mock('../../ipc/cefBridge', async (importOriginal) => ({ ...await importOriginal<typeof import('../../ipc/cefBridge')>(), sendToCEF: vi.fn() }))

vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} })
const send = vi.mocked(sendToCEF)
const context = {
  vcs: 'git', currentBranch: 'main', currentCommit: 'a'.repeat(40), detached: false,
  localBranches: [{ name: 'main', commit: 'a'.repeat(40) }, { name: 'feature/base', commit: 'b'.repeat(40) }],
}

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

describe('NewChatBranchPicker', () => {
  let host: HTMLDivElement
  let root: ReturnType<typeof createRoot>
  const onChange = vi.fn()
  const render = (props: Partial<Parameters<typeof NewChatBranchPicker>[0]> = {}) => root.render(
    <NewChatBranchPicker folderId="project" defaultBranch="main" value={undefined} onChange={onChange} {...props} />,
  )
  const trigger = () => host.querySelector<HTMLButtonElement>('[aria-label="Starting branch"]')!
  const choose = (text: string) => {
    act(() => trigger().click())
    const option = Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((entry) => entry.textContent?.startsWith(text))
    expect(option).toBeDefined()
    act(() => option!.click())
  }

  beforeEach(() => {
    send.mockReset().mockResolvedValue({ ok: true, data: context })
    onChange.mockReset()
    useAppStore.setState({ sessions: [] })
    host = document.createElement('div')
    document.body.appendChild(host)
    root = createRoot(host)
  })
  afterEach(() => { act(() => root.unmount()); host.remove() })

  it('reads local refs only and distinguishes inherited, HEAD and named bases without changing a branch', async () => {
    send.mockResolvedValue({ ok: true, data: { ...context, currentBranch: 'feature/base', currentCommit: 'b'.repeat(40) } })
    await act(async () => render())
    expect(send).toHaveBeenCalledOnce()
    expect(send).toHaveBeenCalledWith({ action: 'getWorkspaceVcsContext', payload: { folderId: 'project' } }, false)
    expect(onChange).not.toHaveBeenCalled()
    choose('feature/base')
    expect(onChange).toHaveBeenLastCalledWith('feature/base')
    choose('Current branch (feature/base)')
    expect(onChange).toHaveBeenLastCalledWith('')
    choose('Use default (main)')
    expect(onChange).toHaveBeenLastCalledWith(undefined)
    expect(send).toHaveBeenCalledTimes(1)
  })

  it('asks Git or SVN before offering branches and lists them once Git is chosen', async () => {
    const conflict = { directory: '/work/game', gitPath: '/work/game/.git', svnPath: '/work/game/.svn', follow: '' }
    useAppStore.setState({ vcsWorkspaceChoices: [], svnGitMirrorWorkspaces: [] })
    send.mockResolvedValue({ ok: true, data: { vcs: '', conflict } })
    await act(async () => render())
    expect(host.textContent).toContain('both Git (/work/game/.git) and SVN (/work/game/.svn) files')
    expect(host.textContent).toContain('Branches are listed once you choose Git or SVN.')
    expect(trigger().disabled).toBe(true)
    send.mockResolvedValue({ ok: true, data: { ...context, conflict: { ...conflict, follow: 'git' } } })
    await act(async () => useAppStore.setState({ vcsWorkspaceChoices: [{ executionHostId: 'local', directory: '/work/game', vcsType: 'git' }] }))
    expect(host.textContent).not.toContain('does not know which to follow')
    expect(trigger().disabled).toBe(false)
    useAppStore.setState({ vcsWorkspaceChoices: [] })
  })

  it('asks Git or SVN even where Git offers no branch, and lists SVN branches only once SVN is followed', async () => {
    const conflict = { directory: '/work/game', gitPath: '/work/game/.git', svnPath: '/work/game/.svn', follow: '' }
    const listed = () => send.mock.calls.filter(([request]) => request.action === 'listChatBranches').length
    useAppStore.setState({ vcsWorkspaceChoices: [], svnGitMirrorWorkspaces: [] })
    send.mockResolvedValue({ ok: true, data: { vcs: '', conflict } })
    await act(async () => render({ unavailableReason: 'Automatic worktrees are off.', localFolder: true, svnAvailable: true }))
    expect(host.textContent).toContain('both Git (/work/game/.git) and SVN (/work/game/.svn) files')
    expect(listed()).toBe(0)
    const follow = async (vcsType: 'git' | 'svn') => {
      send.mockResolvedValue({ ok: true, data: { vcs: vcsType, conflict: { ...conflict, follow: vcsType } } })
      await act(async () => useAppStore.setState({ vcsWorkspaceChoices: [{ executionHostId: 'local', directory: '/work/game', vcsType }] }))
    }
    await follow('git')
    expect(listed()).toBe(0)
    await follow('svn')
    expect(listed()).toBe(1)
    useAppStore.setState({ vcsWorkspaceChoices: [] })
  })

  it('preselects the furthest-ahead branch once, never another chat\'s worktree, keeping the default on an exact tie', async () => {
    const options = () => { act(() => trigger().click()); const labels = Array.from(document.body.querySelectorAll('[role="option"]')).map((entry) => entry.textContent); act(() => trigger().click()); return labels }
    const reason = 'Preselected: furthest ahead (newest commit).'
    const ahead = [{ name: 'agents/live', commit: 'd'.repeat(40) }, { name: 'feature/ahead', commit: 'c'.repeat(40) }, { name: 'main', commit: 'a'.repeat(40) }, { name: 'feature/base', commit: 'b'.repeat(40) }]
    useAppStore.setState({ sessions: [{ id: 'chat', folderId: 'project', workspaceBranchName: 'agents/live', createdAt: new Date(0), updatedAt: new Date(0) } as Session] })
    send.mockResolvedValue({ ok: true, data: { ...context, localBranches: ahead } })
    await act(async () => render())
    expect(onChange.mock.calls).toEqual([['feature/ahead']])
    await act(async () => render({ value: 'feature/ahead' }))
    expect(host.textContent).toContain(reason)
    // The default stands for HEAD and the default branch, so neither repeats in the list.
    expect(options()).toEqual(['Use default (main)', 'feature/ahead', 'feature/base', 'agents/live'])
    // Choosing the same branch again is the user's choice, not a preselection.
    choose('feature/ahead')
    await act(async () => render({ value: 'feature/ahead' }))
    expect(host.textContent).not.toContain(reason)
    // After the user returns to the default, a refresh does not preselect again.
    choose('Use default (main)')
    await act(async () => render())
    await act(async () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Refresh branches')!.click())
    expect(onChange.mock.calls).toEqual([['feature/ahead'], ['feature/ahead'], [undefined]])
    act(() => root.unmount())

    useAppStore.setState({ sessions: [] })
    // A creation attempt before the first read completes blocks a later preselection that would clear its error.
    root = createRoot(host)
    useAppStore.setState({ sessions: [] })
    let finish!: (response: Awaited<ReturnType<typeof send>>) => void
    send.mockReturnValue(new Promise((resolve) => { finish = resolve }))
    onChange.mockReset()
    await act(async () => render({ disabled: true }))
    await act(async () => render())
    await act(async () => finish({ ok: true, data: { ...context, localBranches: [{ name: 'feature/base', commit: 'b'.repeat(40) }, ...context.localBranches.slice(0, 1)] } }))
    expect(onChange).not.toHaveBeenCalled()
    act(() => root.unmount())
    for (const [localBranches, props, expected] of [
      [[{ name: 'feature/base', commit: 'b'.repeat(40) }, ...context.localBranches.slice(0, 1)], {}, [['feature/base']]],
      [[{ name: 'feature/base', commit: 'a'.repeat(40) }, ...context.localBranches.slice(0, 1)], {}, []],
      [[{ name: 'feature/base', commit: 'b'.repeat(40) }, ...context.localBranches.slice(0, 1)], { disabled: true }, []],
    ] as const) {
      onChange.mockReset()
      root = createRoot(host)
      send.mockResolvedValue({ ok: true, data: { ...context, localBranches } })
      await act(async () => render(props))
      // Creation finishing later must not apply a preselection that was skipped while disabled.
      await act(async () => render())
      expect(onChange.mock.calls).toEqual(expected)
      act(() => root.unmount())
    }
    root = createRoot(host)
    await act(async () => render({ defaultBranch: '' }))
    expect(options()).toEqual(['Use default branch', 'feature/base', 'main'])
  })

  it('labels the selector with its explanation and offers Refresh after a successful read', async () => {
    await act(async () => render())
    const describedBy = trigger().getAttribute('aria-describedby')!
    expect(document.getElementById(describedBy)?.textContent).toContain('isolated worktree')
    expect(host.querySelector('label')?.htmlFor).toBe(trigger().id)
    expect(host.querySelector('[role="alert"]')).toBeNull()
    await act(async () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Refresh branches')!.click())
    expect(send).toHaveBeenCalledTimes(2)
  })

  it.each([
    [{ vcs: '', localBranches: [] }, 'no enabled Git repository'],
    [{ vcs: 'svn' }, 'Enable SVN'],
    [{ ...context, detached: true, currentBranch: '' }, 'starts from the default or current branch'],
    [{ ...context, localBranches: [] }, 'starts from the default or current branch'],
    [{ ...context, localBranches: [{ name: 'main', commit: 'invalid' }] }, 'starts from the default or current branch'],
    [{ ...context, currentCommit: 'b'.repeat(40) }, 'starts from the default or current branch'],
  ])('keeps unsupported or uncertain context display-only: %j', async (data, message) => {
    send.mockResolvedValue({ ok: true, data })
    await act(async () => render())
    expect(trigger().disabled).toBe(true)
    expect(host.textContent).toContain(message)
    expect(host.querySelector('[role="alert"]')).toBeNull()
    expect(host.querySelectorAll('button:not([aria-label="Starting branch"])')).toHaveLength(0)
    expect(onChange).not.toHaveBeenCalled()
  })

  it('shows loading, then stays quiet with no error or retry when the first read fails', async () => {
    let reply!: (response: { ok: boolean; error: string }) => void
    send.mockImplementationOnce(() => new Promise((resolve) => { reply = resolve }))
    act(() => render())
    expect(trigger().disabled).toBe(true)
    expect(host.textContent).toContain('Loading branches')
    expect(host.querySelector('[role="status"] .animate-spin')).not.toBeNull()
    expect(host.querySelector('[aria-busy="true"]')).not.toBeNull()
    await act(async () => reply({ ok: false, error: 'Could not read local Git branches.' }))
    expect(host.querySelector('[role="alert"]')).toBeNull()
    expect(host.textContent).not.toContain('Could not read')
    expect(host.textContent).toContain('starts from the default or current branch')
    expect(host.querySelectorAll('button:not([aria-label="Starting branch"])')).toHaveLength(0)
    expect(trigger().disabled).toBe(true)
    expect(send).toHaveBeenCalledOnce()
    expect(onChange).not.toHaveBeenCalled()
  })

  it('stops waiting on a silent refresh after 30 seconds, keeps the shown list and ignores the late reply', async () => {
    vi.useFakeTimers()
    try {
      let reply!: (response: { ok: boolean; data?: typeof context }) => void
      send.mockResolvedValueOnce({ ok: true, data: context }).mockImplementationOnce(() => new Promise((resolve) => { reply = resolve }))
      await act(async () => render())
      const refresh = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Refresh branches')!
      act(() => refresh.click())
      expect(host.querySelector('[aria-busy="true"]')).not.toBeNull()
      await act(async () => { vi.advanceTimersByTime(30_000); await Promise.resolve() })
      expect(host.querySelector('[aria-busy="true"]')).toBeNull()
      expect(trigger().disabled).toBe(false)
      await act(async () => reply({ ok: true, data: { ...context, localBranches: [] } }))
      choose('feature/base')
      expect(onChange).toHaveBeenLastCalledWith('feature/base')
    } finally { vi.useRealTimers() }
  })

  it('re-reads once silently after a busy reply and then offers the branches', async () => {
    vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] })
    try {
      send.mockResolvedValueOnce({ ok: false, code: 429, error: 'Repository context is busy. Try again shortly.' })
      await act(async () => render())
      expect(host.querySelector('[role="alert"]')).toBeNull()
      expect(host.textContent).toContain('Loading branches')
      expect(send).toHaveBeenCalledTimes(1)
      await act(async () => { await vi.advanceTimersByTimeAsync(1000) })
      expect(send).toHaveBeenCalledTimes(2)
      expect(trigger().disabled).toBe(false)
    } finally { vi.useRealTimers() }
  })

  it('gives up quietly after a second busy reply', async () => {
    vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] })
    try {
      send.mockResolvedValue({ ok: false, code: 429, error: 'Repository context is busy. Try again shortly.' })
      await act(async () => render())
      await act(async () => { await vi.advanceTimersByTimeAsync(5000) })
      expect(send).toHaveBeenCalledTimes(2)
      expect(host.querySelector('[role="alert"]')).toBeNull()
      expect(host.textContent).toContain('starts from the default or current branch')
    } finally { vi.useRealTimers() }
  })

  it('stays quiet when the bridge request itself rejects', async () => {
    send.mockRejectedValue(new Error('bridge unavailable'))
    await act(async () => render())
    expect(host.querySelector('[role="alert"]')).toBeNull()
    expect(host.textContent).toContain('starts from the default or current branch')
  })

  it('ignores a late result from the previous workspace', async () => {
    let reply!: (response: { ok: boolean; data: typeof context }) => void
    send.mockImplementationOnce(() => new Promise((resolve) => { reply = resolve }))
    act(() => render())
    await act(async () => render({ folderId: 'other' }))
    await act(async () => reply({ ok: true, data: { ...context, currentBranch: 'obsolete', localBranches: [{ name: 'obsolete', commit: 'a'.repeat(40) }] } }))
    act(() => trigger().click())
    expect(document.body.querySelector('[role="listbox"]')?.textContent).toContain('feature/base')
    expect(document.body.querySelector('[role="listbox"]')?.textContent).not.toContain('obsolete')
  })

  it.each([false, true])('retains Refresh focus during loading and after success=%s', async (success) => {
    let reply!: (response: { ok: boolean; error?: string; data?: typeof context }) => void
    send.mockResolvedValueOnce({ ok: true, data: context })
      .mockImplementationOnce(() => new Promise((resolve) => { reply = resolve }))
    await act(async () => render())
    const refresh = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Refresh branches')!
    refresh.focus()
    act(() => refresh.click())
    expect(document.activeElement).toBe(refresh)
    expect(refresh.isConnected).toBe(true)
    expect(refresh.getAttribute('aria-disabled')).toBe('true')
    expect(trigger().disabled).toBe(true)
    act(() => refresh.click())
    expect(send).toHaveBeenCalledTimes(2)

    await act(async () => reply(success ? { ok: true, data: context } : { ok: false, error: 'Still unavailable.' }))
    expect(document.activeElement).toBe(refresh)
    expect(refresh.textContent).toBe('Refresh branches')
    // A failed refresh keeps the list already shown, with no error.
    expect(trigger().disabled).toBe(false)
    expect(host.querySelector('[role="alert"]')).toBeNull()
    await act(async () => refresh.click())
    expect(send).toHaveBeenCalledTimes(3)
    expect(document.activeElement).toBe(refresh)
    expect(onChange).not.toHaveBeenCalled()
    expect(send.mock.calls.every(([request]) => request.action === 'getWorkspaceVcsContext')).toBe(true)
  })

  it('does not steal focus when the user leaves Refresh while discovery is pending', async () => {
    let reply!: (response: { ok: boolean; data: typeof context }) => void
    send.mockResolvedValueOnce({ ok: true, data: context })
      .mockImplementationOnce(() => new Promise((resolve) => { reply = resolve }))
    await act(async () => render())
    const refresh = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Refresh branches')!
    refresh.focus()
    act(() => refresh.click())
    const other = document.createElement('button')
    host.appendChild(other)
    other.focus()
    await act(async () => reply({ ok: true, data: context }))
    expect(document.activeElement).toBe(other)
    expect(trigger().disabled).toBe(false)
  })

  it('ignores a stale refresh failure from the previous workspace', async () => {
    let reply!: (response: { ok: boolean; error: string }) => void
    send.mockResolvedValueOnce({ ok: true, data: context })
      .mockImplementationOnce(() => new Promise((resolve) => { reply = resolve }))
      .mockImplementationOnce(() => new Promise(() => {}))
    await act(async () => render())
    act(() => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Refresh branches')!.click())
    await act(async () => render({ folderId: 'other' }))
    await act(async () => reply({ ok: false, error: 'Obsolete workspace failure.' }))
    // The replacement read is still pending, so the stale reply must not end its loading state.
    expect(host.textContent).toContain('Loading branches')
    expect(host.querySelector('[aria-busy="true"]')).not.toBeNull()
    expect(host.querySelector('[role="alert"]')).toBeNull()
    expect(send).toHaveBeenLastCalledWith({ action: 'getWorkspaceVcsContext', payload: { folderId: 'other' } }, false)
    expect(onChange).not.toHaveBeenCalled()
  })

  it('does not probe when the selected execution context cannot choose a base', async () => {
    await act(async () => render({ unavailableReason: 'Starting branch selection is available for local workspaces.' }))
    expect(trigger().disabled).toBe(true)
    expect(send).not.toHaveBeenCalled()
  })

  it('preserves the complete long local ref when selecting a wrapped branch label', async () => {
    const branch = 'feature/' + 'x'.repeat(180)
    send.mockResolvedValue({ ok: true, data: { ...context, localBranches: [...context.localBranches, { name: branch, commit: 'c'.repeat(40) }] } })
    await act(async () => render())
    choose(branch)
    expect(onChange).toHaveBeenLastCalledWith(branch)
    expect(send).toHaveBeenCalledOnce()
  })

  describe('SVN working copies', () => {
    const svnContext = { directory: '/wc', url: 'file:///repo/trunk', repository: 'file:///repo', uuid: 'u', revision: '5', parent: '', repositoryRevision: '' }
    const listed = { ...svnContext, parent: '^/branches', repositoryRevision: '9' }
    const reply = (refusal?: string) => (request: { action: string; payload: { svnParent?: string } }) => Promise.resolve(
      request.action === 'getWorkspaceVcsContext' ? { ok: true, data: { vcs: 'svn' } }
      : request.payload.svnParent === '' ? { ok: true, data: { vcsType: 'svn', branches: [], svnContext, svnBranchLocations: { branches: '^/branches', mainLine: '^/trunk' } } }
      : { ok: true, data: { vcsType: 'svn', svnContext: listed, ...(refusal ? { svnSwitchRefusal: refusal } : {}), branches: [
        { name: 'newest', path: '^/branches/newest', current: false, revision: '9' },
        { name: 'trunk', path: '^/trunk', current: true, revision: '4' },
        { name: 'older', path: '^/branches/older', current: false, revision: '2' },
      ] } })
    const labels = () => { act(() => trigger().click()); const found = Array.from(document.body.querySelectorAll('[role="option"]')).map((entry) => ({ text: entry.textContent ?? '', disabled: entry.getAttribute('aria-disabled') === 'true' || (entry as HTMLButtonElement).disabled })); act(() => trigger().click()); return found }

    it('lists the layout\'s branches newest first, keeps the current one by default and offers the others to switch to', async () => {
      const onSvnChange = vi.fn()
      send.mockImplementation(reply() as never)
      await act(async () => render({ svnAvailable: true, onSvnChange }))
      expect(send).toHaveBeenCalledWith({ action: 'listChatBranches', payload: { folderId: 'project', vcsType: 'svn', svnParent: '^/branches' } }, false)
      expect(labels().map((entry) => entry.text)).toEqual(['Keep current (^/trunk)r4Most recently used', 'newestr9', 'olderr2'])
      // Each revision is the shared Badge, as in the composer's folder list.
      act(() => trigger().click())
      expect(Array.from(document.body.querySelectorAll('[role="option"] .uam-badge')).map((badge) => badge.textContent)).toEqual(['r4', 'r9', 'r2'])
      act(() => trigger().click())
      expect(trigger().textContent).toContain('Keep current (^/trunk)')
      expect(onSvnChange).not.toHaveBeenCalled()
      expect(onChange).not.toHaveBeenCalled()
      choose('newest')
      expect(onSvnChange).toHaveBeenLastCalledWith({ path: '^/branches/newest', context: listed })
    })

    it('lists a remote workspace\'s SVN branches even though Git offers no base there', async () => {
      send.mockImplementation(reply() as never)
      await act(async () => render({ svnAvailable: true, unavailableReason: 'Starting branch selection is available for local workspaces.' }))
      expect(send).not.toHaveBeenCalledWith({ action: 'getWorkspaceVcsContext', payload: { folderId: 'project' } }, false)
      expect(trigger().disabled).toBe(false)
      expect(labels()).toHaveLength(3)
    })

    it('hands over the refreshed list\'s context for a branch chosen before the refresh', async () => {
      const onSvnChange = vi.fn()
      send.mockImplementation(reply() as never)
      const props = { svnAvailable: true, onSvnChange, svnValue: '^/branches/newest' }
      await act(async () => render({ svnAvailable: true, onSvnChange }))
      choose('newest')
      await act(async () => render(props))
      expect(onSvnChange).toHaveBeenCalledTimes(1)
      // Someone commits elsewhere in the repository, so the switch is only accepted with the newer revision.
      const newer = { ...listed, repositoryRevision: '10' }
      const refreshed = reply()
      send.mockImplementation(((request: Parameters<typeof refreshed>[0]) => refreshed(request).then((response) =>
        'svnContext' in response.data && response.data.svnContext === listed ? { ...response, data: { ...response.data, svnContext: newer } } : response)) as never)
      const refresh = () => act(async () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Refresh branches')!.click())
      await refresh()
      expect(onSvnChange).toHaveBeenCalledTimes(2)
      expect(onSvnChange).toHaveBeenLastCalledWith({ path: '^/branches/newest', context: newer })
      // A refresh that fails keeps both the list and the choice.
      send.mockResolvedValue({ ok: false, error: 'Unreachable.' })
      await refresh()
      expect(onSvnChange).toHaveBeenCalledTimes(2)
    })

    it('says why the branches could not be listed', async () => {
      const reason = 'Could not verify the full SVN working-copy root. This working copy has more files and folders than UAM can check.'
      send.mockImplementation(((request: { action: string }) => Promise.resolve(request.action === 'getWorkspaceVcsContext' ? { ok: true, data: { vcs: 'svn' } } : { ok: false, error: reason })) as never)
      await act(async () => render({ svnAvailable: true }))
      expect(host.textContent).toContain(`SVN branches could not be listed; the chat starts on the working copy's current branch. ${reason}`)
    })

    it('greys the other branches with the reason when another chat uses the working copy', async () => {
      const refusal = 'Another chat uses this SVN working copy; use a separate working copy before switching.'
      send.mockImplementation(reply(refusal) as never)
      await act(async () => render({ svnAvailable: true }))
      expect(host.textContent).toContain(refusal)
      // The reason is stated once, under the picker and announced with it, not repeated on every greyed option.
      expect(host.textContent!.split(refusal)).toHaveLength(2)
      expect(document.getElementById(trigger().getAttribute('aria-describedby')!)?.textContent).toContain(refusal)
      const options = labels()
      expect(options.filter((entry) => entry.disabled).map((entry) => entry.text)).toEqual(['newestr9', 'olderr2'])
      expect(options.some((entry) => entry.text.includes(refusal))).toBe(false)
      // While the list is open it may cover that line, so the list repeats the reason once as its header.
      act(() => trigger().click())
      expect(document.body.querySelector('[role="listbox"] [role="note"]')?.textContent).toBe(refusal)
      // Heard once: the line under the field is hidden from assistive technology while the list repeats it.
      const line = Array.from(host.querySelectorAll<HTMLElement>('[role="status"]')).find((entry) => entry.textContent === refusal)!
      expect(line.closest('[aria-hidden="true"]')).not.toBeNull()
      expect(trigger().hasAttribute('aria-describedby')).toBe(false)
      act(() => trigger().click())
      expect(line.closest('[aria-hidden="true"]')).toBeNull()
      expect(trigger().getAttribute('aria-describedby')).toBeTruthy()
    })
  })
})
