import { readFileSync } from 'node:fs'
import { resolve } from 'node:path'
import { act, createRef } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { VcsSettingsSection, type VcsSettingsSectionHandle } from './VcsSettingsSection'
import { useAppStore } from '../../store/useAppStore'
import { reportAppFailure } from '../../utils/appFailure'
vi.mock('../../utils/appFailure', async importOriginal => ({ ...await importOriginal<typeof import('../../utils/appFailure')>(), reportAppFailure: vi.fn() }));

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
const initial = useAppStore.getState()
beforeEach(() => { useAppStore.setState({ ...initial, gitEnabled: true, svnEnabled: true, gitSnapshotSvn: true, gitSnapshotPlainFolders: true, gitRollbackUndoCommits: true, gitAutoWorktree: true, gitDefaultBaseBranch: '', gitPortMethod: 'patch', gitPullBeforeChat: false, svnUpdateBeforeChat: false, svnRepositoryLayouts: [] }, true) })
afterEach(() => { delete window.cefQuery; document.body.replaceChildren(); useAppStore.setState(initial, true) })
function input(element: HTMLInputElement, value: string) {
  Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(element, value)
  element.dispatchEvent(new Event('input', { bubbles: true }))
}
function button(host: HTMLElement, text: string) { return Array.from(host.querySelectorAll('button')).find((value) => value.textContent === text)! }
function toggle(host: HTMLElement, label: string) { return host.querySelector<HTMLInputElement>(`input[type="checkbox"][aria-label="${label}"]`)! }
function mount() {
  const host = document.createElement('div'); document.body.appendChild(host)
  const root = createRoot(host); const ref = createRef<VcsSettingsSectionHandle>()
  act(() => root.render(<VcsSettingsSection ref={ref} />))
  return { host, root, ref }
}
describe('VCS defaults controls', () => {
  it('sends an explicit dirty VCS payload preserving Unicode and NBSP branch bytes', async () => {
    const requests: { action: string; payload: unknown }[] = []
    window.cefQuery = ({ request, onSuccess }) => { const message = JSON.parse(request); requests.push({ action: message.action, payload: message.payload }); onSuccess('{}') }
    const { host, root } = mount()
    try {
      const branch = ' feature/日本語 '
      act(() => input(host.querySelector<HTMLInputElement>('[aria-label="Default local Git base branch"]')!, branch))
      expect(requests).toHaveLength(0)
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests).toEqual([{ action: 'setVcsSettings', payload: { gitEnabled: true, svnEnabled: true, gitSnapshotSvn: true, gitSnapshotPlainFolders: true, gitRollbackUndoCommits: true, gitAutoWorktree: true, gitDefaultBaseBranch: branch, gitPortMethod: 'patch', gitPullBeforeChat: false, svnUpdateBeforeChat: false, svnRepositoryLayouts: [], svnGitMirrorWorkspaces: [], vcsWorkspaceChoices: [] } }])
      expect(button(host, 'Save VCS settings').disabled).toBe(true)
      expect(useAppStore.getState().gitDefaultBaseBranch).toBe(branch)
    } finally { act(() => root.unmount()) }
  })
  it('clears an open leave prompt after save succeeds and allows a fresh navigation request', async () => {
    let finish: ((response: string) => void) | undefined
    window.cefQuery = ({ onSuccess }) => { finish = onSuccess }
    const { host, root, ref } = mount()
    const pendingLeave = vi.fn()
    const nextLeave = vi.fn(() => root.render(<p>Destination settings</p>))
    try {
      act(() => toggle(host, 'Enable Git').click())
      act(() => ref.current!.requestLeave(pendingLeave))
      expect(document.body.textContent).toContain('Discard unsaved VCS changes?')
      expect(pendingLeave).not.toHaveBeenCalled()
      await act(async () => button(host, 'Save VCS settings').click())
      expect(document.body.textContent).toContain('Discard unsaved VCS changes?')
      expect(button(host, 'Saving…').disabled).toBe(true)
      expect(button(document.body, 'Discard and leave').disabled).toBe(true)
      act(() => button(document.body, 'Discard and leave').click())
      expect(toggle(host, 'Enable Git').checked).toBe(false)
      expect(document.body.textContent).toContain('Discard unsaved VCS changes?')
      expect(pendingLeave).not.toHaveBeenCalled()
      await act(async () => finish!('{}'))
      expect(useAppStore.getState().gitEnabled).toBe(false)
      expect(toggle(host, 'Enable Git').checked).toBe(false)
      expect(button(host, 'Save VCS settings').disabled).toBe(true)
      expect(button(host, 'Discard').disabled).toBe(true)
      expect(host.querySelector('[role="alert"]')).toBeNull()
      expect(pendingLeave).not.toHaveBeenCalled()
      act(() => ref.current!.requestLeave(nextLeave))
      expect(nextLeave).toHaveBeenCalledTimes(1)
      expect(pendingLeave).not.toHaveBeenCalled()
      expect(host.textContent).toBe('Destination settings')
    } finally { act(() => root.unmount()) }
  })

  it('retains an open leave prompt and failed-save draft until explicit discard navigates', async () => {
    let fail: (() => void) | undefined
    window.cefQuery = ({ onFailure }) => { fail = () => onFailure(500, 'Disk full') }
    const { host, root, ref } = mount()
    const leave = vi.fn()
    try {
      act(() => toggle(host, 'Enable Git').click())
      act(() => ref.current!.requestLeave(leave))
      expect(document.body.textContent).toContain('Discard unsaved VCS changes?')
      expect(leave).not.toHaveBeenCalled()
      await act(async () => button(host, 'Save VCS settings').click())
      expect(document.body.textContent).toContain('Discard unsaved VCS changes?')
      expect(button(document.body, 'Discard and leave').disabled).toBe(true)
      act(() => button(document.body, 'Discard and leave').click())
      expect(toggle(host, 'Enable Git').checked).toBe(false)
      expect(leave).not.toHaveBeenCalled()
      await act(async () => fail!())
      expect(useAppStore.getState().gitEnabled).toBe(true)
      expect(toggle(host, 'Enable Git').checked).toBe(false)
      expect(vi.mocked(reportAppFailure)).toHaveBeenLastCalledWith('Could not save VCS settings.', 'Your changes are retained.')
      expect(button(host, 'Save VCS settings').disabled).toBe(false)
      expect(document.body.textContent).toContain('Discard unsaved VCS changes?')
      expect(leave).not.toHaveBeenCalled()
      expect(button(document.body, 'Discard and leave').disabled).toBe(false)
      act(() => button(document.body, 'Discard and leave').click())
      expect(leave).toHaveBeenCalledTimes(1)
      expect(toggle(host, 'Enable Git').checked).toBe(true)
      expect(host.querySelector('[role="alert"]')).toBeNull()
    } finally { act(() => root.unmount()) }
  })

  it('clears leave prompts across failed retries and repeated saves without replaying navigation', async () => {
    const replies: { succeed: (response: string) => void; fail: (code: number, message: string) => void }[] = []
    window.cefQuery = ({ onSuccess, onFailure }) => { replies.push({ succeed: onSuccess, fail: onFailure }) }
    const { host, root, ref } = mount()
    const firstLeave = vi.fn()
    const secondLeave = vi.fn()
    const navigate = vi.fn()
    const branch = () => host.querySelector<HTMLInputElement>('[aria-label="Default local Git base branch"]')!
    try {
      act(() => input(branch(), 'feature/retry'))
      act(() => ref.current!.requestLeave(firstLeave))
      act(() => {
        const save = button(host, 'Save VCS settings')
        save.click(); save.click()
      })
      expect(replies).toHaveLength(1)
      await act(async () => replies[0].fail(500, 'Disk full'))
      expect(branch().value).toBe('feature/retry')
      expect(vi.mocked(reportAppFailure)).toHaveBeenLastCalledWith('Could not save VCS settings.', 'Your changes are retained.')
      expect(document.body.textContent).toContain('Discard unsaved VCS changes?')
      expect(firstLeave).not.toHaveBeenCalled()

      await act(async () => button(host, 'Save VCS settings').click())
      expect(replies).toHaveLength(2)
      await act(async () => replies[1].succeed('{}'))
      expect(useAppStore.getState().gitDefaultBaseBranch).toBe('feature/retry')
      expect(host.querySelector('[role="alert"]')).toBeNull()
      act(() => button(host, 'Save VCS settings').click())
      expect(replies).toHaveLength(2)

      act(() => input(branch(), 'feature/second-save'))
      expect(host.querySelector('[role="alert"]')).toBeNull()
      act(() => ref.current!.requestLeave(secondLeave))
      expect(document.body.textContent).toContain('Discard unsaved VCS changes?')
      await act(async () => button(host, 'Save VCS settings').click())
      expect(replies).toHaveLength(3)
      await act(async () => replies[2].succeed('{}'))
      expect(useAppStore.getState().gitDefaultBaseBranch).toBe('feature/second-save')
      expect(host.querySelector('[role="alert"]')).toBeNull()
      expect(button(host, 'Save VCS settings').disabled).toBe(true)
      act(() => ref.current!.requestLeave(navigate))
      expect(navigate).toHaveBeenCalledTimes(1)
      expect(firstLeave).not.toHaveBeenCalled()
      expect(secondLeave).not.toHaveBeenCalled()
    } finally { act(() => root.unmount()) }
  })
})

describe('separate Git and SVN sections', () => {
  it('stacks Git then SVN sections and uses one switch per boolean setting', () => {
    const { host, root } = mount()
    try {
      const sections = Array.from(host.querySelectorAll('section')).map((section) => section.getAttribute('aria-label'))
      expect(sections).toEqual(['Git', 'SVN', 'SVN through Git', 'SVN repository layouts'])
      expect(host.querySelector('[aria-label="Git and SVN"]')).toBeNull()
      const git = host.querySelector<HTMLElement>('section[aria-label="Git"]')!
      const svn = host.querySelector<HTMLElement>('section[aria-label="SVN"]')!
      for (const label of ['Enable Git', 'Automatic isolation', 'Undo commits on rollback', 'Pull before first chat']) expect(git.contains(toggle(host, label)), label).toBe(true)
      expect(git.querySelector('[aria-label="Default local Git base branch"]')).not.toBeNull()
      expect(git.querySelector('[role="group"][aria-label="Port method"]')).not.toBeNull()
      for (const label of ['Enable SVN', 'Update before new chat']) expect(svn.contains(toggle(host, label)), label).toBe(true)
      expect(svn.textContent).not.toContain('branch and merge defaults')
      expect(host.querySelectorAll('input[type="checkbox"]')).toHaveLength(8)
      expect(Array.from(host.querySelectorAll('button')).filter((control) => control.textContent === 'Enabled' || control.textContent === 'Disabled')).toHaveLength(0)
      expect([toggle(host, 'Enable Git'), toggle(host, 'Automatic isolation'), toggle(host, 'Pull before first chat'), toggle(host, 'Enable SVN'), toggle(host, 'Update before new chat')].map((control) => control.checked))
        .toEqual([true, true, false, true, false])
      expect(Array.from(git.querySelectorAll('[role="group"][aria-label="Port method"] button')).map((control) => [control.textContent, control.getAttribute('aria-pressed')]))
        .toEqual([['Patch', 'true'], ['Merge', 'false'], ['Squash', 'false']])
    } finally { act(() => root.unmount()) }
  })

  it('disables only dependent controls and restores them when the parent switch returns', () => {
    const { host, root } = mount()
    try {
      const gitDependents = () => [toggle(host, 'Automatic isolation'), toggle(host, 'Pull before first chat'), host.querySelector<HTMLInputElement>('[aria-label="Default local Git base branch"]')!, ...Array.from(host.querySelectorAll<HTMLButtonElement>('[aria-label="Port method"] button'))]
      const snapshots = () => [toggle(host, 'Local snapshot Git for SVN'), toggle(host, 'Enable local Git files')]
      expect(gitDependents().every((control) => !control.disabled)).toBe(true)
      act(() => toggle(host, 'Automatic isolation').click())
      expect(toggle(host, 'Pull before first chat').disabled).toBe(true)
      expect(toggle(host, 'Enable Git').disabled).toBe(false)
      act(() => toggle(host, 'Automatic isolation').click())
      act(() => toggle(host, 'Enable Git').click())
      expect(gitDependents().every((control) => control.disabled)).toBe(true)
      expect(snapshots().every((control) => !control.disabled && control.checked)).toBe(true)
      expect(toggle(host, 'Enable SVN').disabled).toBe(false)
      expect(toggle(host, 'Update before new chat').disabled).toBe(false)
      act(() => toggle(host, 'Enable SVN').click())
      expect(toggle(host, 'Update before new chat').disabled).toBe(true)
      expect(snapshots().every((control) => !control.disabled && control.checked)).toBe(true)
      act(() => toggle(host, 'Enable Git').click())
      expect(gitDependents().every((control) => !control.disabled)).toBe(true)
      expect(useAppStore.getState().gitEnabled).toBe(true)
      expect(useAppStore.getState().svnEnabled).toBe(true)
    } finally { act(() => root.unmount()) }
  })

  it('keeps every switch draft after a failed save and disables switches while saving', async () => {
    let fail: (() => void) | undefined
    window.cefQuery = ({ onFailure }) => { fail = () => onFailure(500, 'Disk full') }
    const { host, root } = mount()
    try {
      act(() => { toggle(host, 'Pull before first chat').click(); toggle(host, 'Update before new chat').click() })
      act(() => { toggle(host, 'Automatic isolation').click() })
      await act(async () => button(host, 'Save VCS settings').click())
      expect(Array.from(host.querySelectorAll<HTMLInputElement>('input[type="checkbox"]')).every((control) => control.disabled)).toBe(true)
      await act(async () => fail?.())
      expect(vi.mocked(reportAppFailure)).toHaveBeenLastCalledWith('Could not save VCS settings.', 'Your changes are retained.')
      expect([toggle(host, 'Automatic isolation').checked, toggle(host, 'Pull before first chat').checked, toggle(host, 'Update before new chat').checked]).toEqual([false, true, true])
      expect(toggle(host, 'Pull before first chat').disabled).toBe(true)
      expect(useAppStore.getState()).toMatchObject({ gitAutoWorktree: true, gitPullBeforeChat: false, svnUpdateBeforeChat: false })
    } finally { act(() => root.unmount()) }
  })
})

describe('SVN update before new chat', () => {
  it('defaults off and saves only after an explicit draft save', async () => {
    const requests: { action: string; payload: unknown }[] = []
    window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
    const { host, root } = mount()
    try {
      const update = toggle(host, 'Update before new chat')
      expect(update.checked).toBe(false)
      act(() => update.click())
      expect(requests).toHaveLength(0)
      expect(useAppStore.getState().svnUpdateBeforeChat).toBe(false)
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests).toHaveLength(1)
      expect(requests[0]).toMatchObject({ action: 'setVcsSettings', payload: { svnUpdateBeforeChat: true, svnEnabled: true } })
      expect(useAppStore.getState().svnUpdateBeforeChat).toBe(true)
    } finally { act(() => root.unmount()) }
  })

  it('discards the update draft and disables editing when SVN is disabled', () => {
    const { host, root } = mount()
    try {
      const update = () => toggle(host, 'Update before new chat')
      act(() => update().click())
      act(() => button(host, 'Discard').click())
      expect(update().checked).toBe(false)
      act(() => toggle(host, 'Enable SVN').click())
      expect(update().disabled).toBe(true)
      expect(useAppStore.getState().svnUpdateBeforeChat).toBe(false)
    } finally { act(() => root.unmount()) }
  })

  it('retains the update draft after a save failure without changing the saved setting', async () => {
    window.cefQuery = ({ onFailure }) => onFailure(500, 'Disk full')
    const { host, root } = mount()
    try {
      act(() => toggle(host, 'Update before new chat').click())
      await act(async () => button(host, 'Save VCS settings').click())
      expect(useAppStore.getState().svnUpdateBeforeChat).toBe(false)
      expect(toggle(host, 'Update before new chat').checked).toBe(true)
      expect(vi.mocked(reportAppFailure)).toHaveBeenLastCalledWith('Could not save VCS settings.', 'Your changes are retained.')
    } finally { act(() => root.unmount()) }
  })
})


describe('local snapshot Git settings', () => {
  it('places snapshot controls under SVN and local Git files under Git', () => {
    const { host, root } = mount()
    try {
      const section = host.querySelector<HTMLElement>('section[aria-label="Git"]')
      expect(section).not.toBeNull()
      expect(host.querySelector('section[aria-label="SVN"]')!.contains(toggle(host, 'Local snapshot Git for SVN'))).toBe(true)
      expect(section!.contains(toggle(host, 'Local snapshot Git for SVN'))).toBe(false)
      expect(section!.contains(toggle(host, 'Enable local Git files'))).toBe(true)
      expect(toggle(host, 'Local snapshot Git for SVN').checked).toBe(true)
      expect(toggle(host, 'Enable local Git files').checked).toBe(true)
      expect(button(host, 'Save VCS settings').disabled).toBe(true)
    } finally { act(() => root.unmount()) }
  })

  it('saves each snapshot policy independently and discards unsaved changes', async () => {
    const requests: { action: string; payload: unknown }[] = []
    window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
    const { host, root } = mount()
    try {
      expect(toggle(host, 'Enable local Git files')).not.toBeNull()
      act(() => toggle(host, 'Enable local Git files').click())
      expect(requests).toHaveLength(0)
      expect(toggle(host, 'Local snapshot Git for SVN').checked).toBe(true)
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests[0]).toMatchObject({ action: 'setVcsSettings', payload: { gitSnapshotSvn: true, gitSnapshotPlainFolders: false } })
      act(() => toggle(host, 'Local snapshot Git for SVN').click())
      act(() => button(host, 'Discard').click())
      expect(toggle(host, 'Local snapshot Git for SVN').checked).toBe(true)
      expect(toggle(host, 'Enable local Git files').checked).toBe(false)
      expect(button(host, 'Save VCS settings').disabled).toBe(true)
    } finally { act(() => root.unmount()) }
  })

  it.each([true, false])('saves and discards independent snapshot policies with Git disabled and SVN enabled=%s', async (svnEnabled) => {
    useAppStore.setState({ gitEnabled: false, svnEnabled, gitAutoWorktree: false })
    const requests: { action: string; payload: unknown }[] = []
    window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
    const { host, root } = mount()
    try {
      expect(toggle(host, 'Local snapshot Git for SVN').disabled).toBe(false)
      expect(toggle(host, 'Enable local Git files').disabled).toBe(false)
      act(() => toggle(host, 'Local snapshot Git for SVN').click())
      expect(requests).toHaveLength(0)
      expect(useAppStore.getState()).toMatchObject({ gitEnabled: false, svnEnabled, gitSnapshotSvn: true, gitSnapshotPlainFolders: true })
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests).toHaveLength(1)
      expect(requests[0]).toMatchObject({ action: 'setVcsSettings', payload: { gitEnabled: false, svnEnabled, gitAutoWorktree: false, gitSnapshotSvn: false, gitSnapshotPlainFolders: true } })
      expect(useAppStore.getState()).toMatchObject({ gitEnabled: false, svnEnabled, gitSnapshotSvn: false, gitSnapshotPlainFolders: true })

      act(() => toggle(host, 'Enable local Git files').click())
      act(() => button(host, 'Discard').click())
      expect(toggle(host, 'Local snapshot Git for SVN').checked).toBe(false)
      expect(toggle(host, 'Enable local Git files').checked).toBe(true)
      expect(requests).toHaveLength(1)
      act(() => toggle(host, 'Enable local Git files').click())
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests).toHaveLength(2)
      expect(requests[1]).toMatchObject({ action: 'setVcsSettings', payload: { gitEnabled: false, svnEnabled, gitAutoWorktree: false, gitSnapshotSvn: false, gitSnapshotPlainFolders: false } })
      expect(useAppStore.getState()).toMatchObject({ gitEnabled: false, svnEnabled, gitSnapshotSvn: false, gitSnapshotPlainFolders: false })

      act(() => { toggle(host, 'Local snapshot Git for SVN').click(); toggle(host, 'Enable local Git files').click() })
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests).toHaveLength(3)
      expect(requests[2]).toMatchObject({ action: 'setVcsSettings', payload: { gitEnabled: false, svnEnabled, gitAutoWorktree: false, gitSnapshotSvn: true, gitSnapshotPlainFolders: true } })
      expect(useAppStore.getState()).toMatchObject({ gitEnabled: false, svnEnabled, gitSnapshotSvn: true, gitSnapshotPlainFolders: true })
      expect(button(host, 'Save VCS settings').disabled).toBe(true)
      expect(toggle(host, 'Automatic isolation').disabled).toBe(true)
      expect(toggle(host, 'Enable Git').checked).toBe(false)
    } finally { act(() => root.unmount()) }
  })

  it.each([true, false])('retains independent snapshot drafts after native rejection with Git enabled=%s', async (gitEnabled) => {
    useAppStore.setState({ gitEnabled })
    let fail: (() => void) | undefined
    window.cefQuery = ({ onFailure }) => { fail = () => onFailure(500, 'Disk full') }
    const { host, root } = mount()
    try {
      act(() => { toggle(host, 'Local snapshot Git for SVN').click(); toggle(host, 'Enable local Git files').click() })
      await act(async () => button(host, 'Save VCS settings').click())
      expect(toggle(host, 'Local snapshot Git for SVN').disabled).toBe(true)
      expect(toggle(host, 'Enable local Git files').disabled).toBe(true)
      expect(fail).toBeTypeOf('function')
      await act(async () => fail!())
      expect(useAppStore.getState()).toMatchObject({ gitEnabled, gitSnapshotSvn: true, gitSnapshotPlainFolders: true })
      expect(toggle(host, 'Local snapshot Git for SVN').disabled).toBe(false)
      expect(toggle(host, 'Enable local Git files').disabled).toBe(false)
      expect(toggle(host, 'Local snapshot Git for SVN').checked).toBe(false)
      expect(toggle(host, 'Enable local Git files').checked).toBe(false)
      expect(vi.mocked(reportAppFailure)).toHaveBeenLastCalledWith('Could not save VCS settings.', 'Your changes are retained.')
      act(() => button(host, 'Discard').click())
      expect(toggle(host, 'Local snapshot Git for SVN').checked).toBe(true)
      expect(toggle(host, 'Enable local Git files').checked).toBe(true)
    } finally { act(() => root.unmount()) }
  })
  it('styles the base-branch input with theme tokens and a visible disabled state', () => {
    useAppStore.setState({ gitEnabled: false })
    const { host, root } = mount()
    try {
      const field = host.querySelector<HTMLInputElement>('[aria-label="Default local Git base branch"]')!
      expect(field.classList.contains('uam-field')).toBe(true)
      expect(field.disabled).toBe(true)
      const css = readFileSync(resolve(process.cwd(), 'src/index.css'), 'utf8')
      const base = css.slice(css.indexOf('.uam-field {'), css.indexOf('}', css.indexOf('.uam-field {')))
      expect(base).toContain('background: var(--bg)')
      expect(base).toContain('color: var(--text)')
      expect(css).toMatch(/\.uam-field:disabled \{[^}]*opacity: 0\.5;[^}]*cursor: not-allowed;/)
    } finally { act(() => root.unmount()) }
  })
})

describe('SVN repository layouts', () => {
  const field = (label: string) => {
    const caption = Array.from(document.body.querySelectorAll('label')).find((value) => value.textContent === label)!
    return document.getElementById(caption.htmlFor) as HTMLInputElement
  }
  const dialogButton = (text: string) => Array.from(document.body.querySelectorAll<HTMLButtonElement>('[role="dialog"] button')).find((value) => value.textContent === text)!
  it('starts on the standard layout and adds a repository through the editor, then saves it', async () => {
    const requests: { svnRepositoryLayouts?: unknown }[] = []
    window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request).payload); onSuccess('{}') }
    const { host, root } = mount()
    try {
      expect(host.querySelector('section[aria-label="SVN repository layouts"]')!.textContent).toContain('Standard layout for every repository')
      act(() => button(host, 'Add repository').click())
      expect(document.body.querySelector('[role="dialog"]')).not.toBeNull()
      expect(field('Branches folder').value).toBe('branches')
      // The reason is linked to the fields, and the editor cannot be applied until it is resolved.
      // A new form is not an error before anything is typed.
      expect(document.getElementById('svn-layout-problem')).toBeNull()
      act(() => input(field('Main line folder'), 'main'))
      expect(document.getElementById('svn-layout-problem')!.textContent).toBe('Enter the repository root URL or its UUID.')
      expect(field('Main line folder').getAttribute('aria-describedby')).toBe('svn-layout-problem')
      expect(dialogButton('Add layout').disabled).toBe(true)
      act(() => input(field('Repository root URL or UUID'), 'https://svn.example.test/repo/'))
      act(() => input(field('Main line folder'), 'main'))
      act(() => input(field('Branches folder'), '/lines'))
      expect(document.getElementById('svn-layout-problem')!.textContent).toContain('without a leading slash')
      act(() => input(field('Branches folder'), 'lines/dev'))
      expect(document.getElementById('svn-layout-problem')).toBeNull()
      act(() => dialogButton('Add layout').click())
      expect(host.textContent).toContain('https://svn.example.test/repo')
      expect(host.textContent).toContain('main · lines/dev · tags')
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests).toHaveLength(1)
      expect(requests[0].svnRepositoryLayouts).toEqual([{ repository: 'https://svn.example.test/repo', trunk: 'main', branches: 'lines/dev', tags: 'tags' }])
    } finally { act(() => root.unmount()) }
  })
  it('refuses a second layout for the same repository, whatever its case, and removes a row', () => {
    useAppStore.setState({ svnRepositoryLayouts: [{ repository: 'https://svn.example.test/repo', trunk: 'main', branches: 'lines', tags: 'releases' }] })
    const { host, root } = mount()
    try {
      act(() => button(host, 'Add repository').click())
      act(() => input(field('Repository root URL or UUID'), 'HTTPS://svn.example.test/repo/'))
      expect(document.getElementById('svn-layout-problem')!.textContent).toBe('This repository already has a layout.')
      act(() => dialogButton('Cancel').click())
      act(() => host.querySelector<HTMLButtonElement>('[aria-label="Remove layout for https://svn.example.test/repo"]')!.click())
      expect(host.textContent).toContain('Standard layout for every repository')
      expect(button(host, 'Save VCS settings').disabled).toBe(false)
    } finally { act(() => root.unmount()) }
  })
})

describe('Folders with both Git and SVN', () => {
  it('offers all three answers in one row per folder, and forgets one, under Save', async () => {
    const requests: { action: string; payload: Record<string, unknown> }[] = []
    window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}'); return 1 }
    const choice = (directory: string, vcsType: 'git' | 'svn', executionHostId = 'local') => ({ executionHostId, directory, vcsType })
    useAppStore.setState({
      svnGitMirrorWorkspaces: [], vcsWorkspaceChoices: [choice('/work/engine', 'svn'), choice('/work/tools', 'git'), choice('/work/tools', 'git', 'build-box')],
      folders: [{ id: 'f1', name: 'Engine', parentId: null, directory: '/work/engine', isExpanded: true, createdAt: new Date() }],
    })
    const { host, root } = mount()
    try {
      const section = host.querySelector<HTMLElement>('section[aria-label="SVN through Git"]')!
      expect(section.textContent).toContain('tools on build-box')
      act(() => button(section.querySelector<HTMLElement>('[aria-label="System followed in Engine"]')!, 'Git').click())
      act(() => section.querySelectorAll<HTMLButtonElement>('[aria-label="Forget the choice for tools and ask again"]')[0].click())
      expect(requests).toHaveLength(0)
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests[0].payload.vcsWorkspaceChoices).toEqual([choice('/work/engine', 'git'), choice('/work/tools', 'git', 'build-box')])
      // One row answers for the folder: no second switch, and the row stays while the change is unsaved.
      expect(section.querySelectorAll('input[type="checkbox"]')).toHaveLength(0)
      expect(section.querySelector('[aria-label="System followed in tools"]')!.textContent).toBe('GitSVN')
      const engine = () => section.querySelector<HTMLElement>('[aria-label="System followed in Engine"]')!
      act(() => button(engine(), 'SVN through Git').click())
      act(() => button(engine(), 'Git').click())
      expect(button(host, 'Save VCS settings').disabled).toBe(true)
      act(() => button(engine(), 'SVN through Git').click())
      expect(button(engine(), 'SVN through Git').getAttribute('aria-pressed')).toBe('true')
      await act(async () => button(host, 'Save VCS settings').click())
      expect(toggle(host, 'SVN through Git for Engine').checked).toBe(true)
      expect(requests[1].payload).toMatchObject({ vcsWorkspaceChoices: [choice('/work/tools', 'git', 'build-box')], svnGitMirrorWorkspaces: ['/work/engine'] })
    } finally { act(() => root.unmount()) }
  })
})

describe('SVN through Git', () => {
  const folder = (id: string, name: string, directory: string, executionHostId?: string) => ({ id, name, parentId: null, directory, executionHostId, isExpanded: true, createdAt: new Date() })
  it('lists each local workspace folder once with its own switch and sends the toggled directories on save', async () => {
    const requests: { action: string; payload: Record<string, unknown> }[] = []
    window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
    useAppStore.setState({ folders: [folder('f1', 'Engine', '/work/engine'), folder('f2', 'Engine again', '/work/engine/'), folder('f3', 'Tools', '/work/tools'), folder('f4', 'Build box', '/srv/remote', 'build-box'), folder('f5', 'Loose chats', '')] })
    const { host, root } = mount()
    try {
      const section = host.querySelector<HTMLElement>('section[aria-label="SVN through Git"]')!
      expect(section.textContent).toContain('Chats work in Git; Pull and Publish cross to SVN.')
      expect(Array.from(section.querySelectorAll<HTMLInputElement>('input[type="checkbox"]')).map((control) => control.getAttribute('aria-label')))
        .toEqual(['SVN through Git for Engine', 'SVN through Git for Tools'])
      expect(section.textContent).toContain('/work/tools')
      expect(section.textContent).not.toMatch(/\bOn\b|\bOff\b/)
      act(() => toggle(host, 'SVN through Git for Tools').click())
      act(() => toggle(host, 'SVN through Git for Engine').click())
      expect(requests).toHaveLength(0)
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests).toHaveLength(1)
      expect(requests[0]).toMatchObject({ action: 'setVcsSettings', payload: { svnGitMirrorWorkspaces: ['/work/tools', '/work/engine'] } })
      expect(useAppStore.getState().svnGitMirrorWorkspaces).toEqual(['/work/tools', '/work/engine'])
      act(() => toggle(host, 'SVN through Git for Tools').click())
      expect(toggle(host, 'SVN through Git for Tools').checked).toBe(false)
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests[1]).toMatchObject({ action: 'setVcsSettings', payload: { svnGitMirrorWorkspaces: ['/work/engine'] } })
    } finally { act(() => root.unmount()) }
  })

  it('shows a workspace inside a connected working copy as on, and turning it off disconnects that working copy', async () => {
    const requests: { action: string; payload: Record<string, unknown> }[] = []
    window.cefQuery = ({ request, onSuccess }) => { requests.push(JSON.parse(request)); onSuccess('{}') }
    useAppStore.setState({ folders: [folder('f1', 'Engine', '/work/game/engine')], svnGitMirrorWorkspaces: ['/work/game'] })
    const { host, root } = mount()
    try {
      const section = host.querySelector<HTMLElement>('section[aria-label="SVN through Git"]')!
      expect(section.querySelectorAll('input[type="checkbox"]')).toHaveLength(1)
      expect(toggle(host, 'SVN through Git for Engine').checked).toBe(true)
      act(() => toggle(host, 'SVN through Git for Engine').click())
      expect(toggle(host, 'SVN through Git for Engine').checked).toBe(false)
      await act(async () => button(host, 'Save VCS settings').click())
      expect(requests[0].payload.svnGitMirrorWorkspaces).toEqual([])
    } finally { act(() => root.unmount()) }
  })

  it('keeps a saved directory without a folder visible so it can be turned off, and discards an unsaved toggle', () => {
    useAppStore.setState({ folders: [folder('f1', 'Engine', '/work/engine')], svnGitMirrorWorkspaces: ['/old/game'] })
    const { host, root } = mount()
    try {
      expect(toggle(host, 'SVN through Git for game').checked).toBe(true)
      act(() => toggle(host, 'SVN through Git for Engine').click())
      expect(button(host, 'Save VCS settings').disabled).toBe(false)
      act(() => button(host, 'Discard').click())
      expect(toggle(host, 'SVN through Git for Engine').checked).toBe(false)
      expect(button(host, 'Save VCS settings').disabled).toBe(true)
    } finally { act(() => root.unmount()) }
  })

  it('shows one muted row when there are no local workspace folders', () => {
    const { host, root } = mount()
    try {
      const section = host.querySelector<HTMLElement>('section[aria-label="SVN through Git"]')!
      expect(section.textContent).toContain('No local workspace folders')
      expect(section.querySelectorAll('input[type="checkbox"]')).toHaveLength(0)
    } finally { act(() => root.unmount()) }
  })

  it('disables the switches while saving and when SVN is off', async () => {
    let finish: (() => void) | undefined
    window.cefQuery = ({ onSuccess }) => { finish = () => onSuccess('{}') }
    useAppStore.setState({ folders: [folder('f1', 'Engine', '/work/engine')] })
    const { host, root } = mount()
    try {
      act(() => toggle(host, 'SVN through Git for Engine').click())
      await act(async () => button(host, 'Save VCS settings').click())
      expect(toggle(host, 'SVN through Git for Engine').disabled).toBe(true)
      await act(async () => finish?.())
      expect(toggle(host, 'SVN through Git for Engine').disabled).toBe(false)
      act(() => toggle(host, 'Enable SVN').click())
      expect(toggle(host, 'SVN through Git for Engine').disabled).toBe(true)
    } finally { act(() => root.unmount()) }
  })
})
