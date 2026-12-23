import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it } from 'vitest'
import { VcsFollowChoice } from './VcsFollowChoice'
import { sanitizeVcsCommitStatus } from '../../store/cpp/sanitizers'
import { useAppStore } from '../../store/useAppStore'
import { withSvnThroughGit, withVcsFollow } from '../../utils/vcsFollow'

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
const initial = useAppStore.getState()
const conflict = { directory: '/work/game', gitPath: '/work/.git', svnPath: '/work/game/.svn', follow: '' as const }
let host: HTMLElement
let root: Root
let requests: { action: string; payload: Record<string, unknown> }[]
let accept: boolean
beforeEach(() => {
  useAppStore.setState({ ...initial, gitEnabled: true, svnEnabled: true, gitAutoWorktree: true, svnGitMirrorWorkspaces: [], vcsWorkspaceChoices: [] }, true)
  requests = []; accept = true
  window.cefQuery = ({ request, onSuccess, onFailure }) => { requests.push(JSON.parse(request)); if (accept) onSuccess('{}'); else onFailure(500, 'disk full'); return 1 }
  host = document.createElement('div'); document.body.appendChild(host); root = createRoot(host)
})
afterEach(() => { act(() => root.unmount()); delete window.cefQuery; document.body.replaceChildren(); useAppStore.setState(initial, true) })
const button = (text: string) => Array.from(document.querySelectorAll('button')).find((value) => value.textContent === text)!
const option = (follow: string) => document.querySelector<HTMLButtonElement>(`[data-follow="${follow}"]`)!
const press = (target: HTMLElement) => act(async () => { target.click() })

describe('Git and SVN in one folder', () => {
  it('names both sets of files and saves nothing until a system is chosen', async () => {
    act(() => root.render(<VcsFollowChoice conflict={conflict} />))
    const notice = host.querySelector('[role="status"]')!.textContent
    expect(notice).toContain('/work/.git')
    expect(notice).toContain('/work/game/.svn')
    expect(notice).toContain('does not know which to follow')
    await press(button('Choose'))
    expect(Array.from(document.querySelectorAll('[data-follow]')).map((entry) => entry.getAttribute('aria-label'))).toEqual(['Git', 'SVN', 'SVN through Git'])
    await press(button('Cancel'))
    expect(requests).toEqual([])
  })

  it.each(['git', 'svn'] as const)('remembers %s for the working copy in one step', async (follow) => {
    useAppStore.setState({ svnGitMirrorWorkspaces: ['/work/game', '/work/other'] })
    act(() => root.render(<VcsFollowChoice conflict={conflict} />))
    await press(button('Choose'))
    await press(option(follow))
    expect(requests).toMatchObject([{ action: 'setVcsSettings', payload: { vcsWorkspaceChoices: [{ executionHostId: 'local', directory: '/work/game', vcsType: follow }], svnGitMirrorWorkspaces: ['/work/other'] } }])
    expect(requests[0].payload).not.toHaveProperty('gitAutoWorktree')
    expect(useAppStore.getState().vcsWorkspaceChoices).toHaveLength(1)
  })

  it('connects Git and SVN in one step, turning on the isolation it needs', async () => {
    useAppStore.setState({ gitAutoWorktree: false, vcsWorkspaceChoices: [{ executionHostId: 'local', directory: '/work/game/', vcsType: 'git' }] })
    act(() => root.render(<VcsFollowChoice conflict={{ ...conflict, follow: 'git' }} showChosen />))
    expect(host.textContent).toContain('Follows Git. This folder also has SVN files.')
    await press(button('Change'))
    expect(option('git').getAttribute('aria-current')).toBe('true')
    expect(option('svn-git').textContent).toContain('Also turns on Automatic isolation.')
    await press(option('svn-git'))
    expect(requests).toMatchObject([{ payload: { vcsWorkspaceChoices: [], svnGitMirrorWorkspaces: ['/work/game'], gitAutoWorktree: true } }])
  })

  it('keeps the popup open with the reason when saving fails', async () => {
    accept = false
    act(() => root.render(<VcsFollowChoice conflict={conflict} />))
    await press(button('Choose'))
    await press(option('git'))
    expect(document.querySelector('[role="dialog"]')!.textContent).toContain('could not be saved')
    expect(useAppStore.getState().vcsWorkspaceChoices).toEqual([])
  })

  it('offers only Git or SVN for an SSH folder and saves the choice for that computer', async () => {
    act(() => root.render(<VcsFollowChoice conflict={conflict} executionHostId="build-box" />))
    await press(button('Choose'))
    expect(option('svn-git').getAttribute('aria-disabled')).toBe('true')
    await press(option('svn-git'))
    expect(requests).toEqual([])
    await press(option('svn'))
    expect(requests).toMatchObject([{ payload: { vcsWorkspaceChoices: [{ executionHostId: 'build-box', directory: '/work/game', vcsType: 'svn' }] } }])
  })

  it('never keeps a plain choice and SVN through Git for the same folder', () => {
    const chosen = withVcsFollow({ vcsWorkspaceChoices: [], svnGitMirrorWorkspaces: ['D:\\Work\\Game\\client'] }, 'local', 'd:/work/game', 'svn')
    expect(chosen).toEqual({ vcsWorkspaceChoices: [{ executionHostId: 'local', directory: 'd:/work/game', vcsType: 'svn' }], svnGitMirrorWorkspaces: [] })
    expect(withSvnThroughGit(chosen, 'D:\\Work\\Game\\client', true)).toEqual({ vcsWorkspaceChoices: [], svnGitMirrorWorkspaces: ['D:\\Work\\Game\\client'] })
    const others = { vcsWorkspaceChoices: [{ executionHostId: 'build-box', directory: '/work', vcsType: 'git' as const }, { executionHostId: 'local', directory: '/work/gam', vcsType: 'git' as const }], svnGitMirrorWorkspaces: [] }
    expect(withSvnThroughGit(others, '/work/game', true).vcsWorkspaceChoices).toEqual(others.vcsWorkspaceChoices)
  })

  it('reads an unknown followed system as not chosen', () => {
    expect(sanitizeVcsCommitStatus({ conflict: { ...conflict, follow: 'hg' } })?.conflict).toEqual(conflict)
    expect(sanitizeVcsCommitStatus({ conflict: 'x' })).not.toHaveProperty('conflict')
  })
})
