import { act, createRef } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { AutomaticCleanupSettingsSection, type AutomaticCleanupSettingsSectionHandle } from './AutomaticCleanupSettingsSection'
import { StorageCleanupSettingsSection } from './StorageCleanupSettingsSection'
import { UnusedWorktreesSettingsSection } from './UnusedWorktreesSettingsSection'
import { sanitizeCppAppState } from '../../store/cpp/sanitizers'
import { useAppStore } from '../../store/useAppStore'
import { reportAppFailure } from '../../utils/appFailure'
vi.mock('../../utils/appFailure', async importOriginal => ({ ...await importOriginal<typeof import('../../utils/appFailure')>(), reportAppFailure: vi.fn() }));

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
const initial = useAppStore.getState()
beforeEach(() => { useAppStore.setState({ ...initial, gitEnabled: true, svnEnabled: true, worktreeCleanupEnabled: true, worktreeRetentionDays: 14, backupLogRetentionDays: 14, httpCacheClearIntervalDays: 0 }, true) })
afterEach(() => { delete window.cefQuery; document.body.replaceChildren(); useAppStore.setState(initial, true) })
function input(element: HTMLInputElement, value: string) {
  Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(element, value)
  element.dispatchEvent(new Event('input', { bubbles: true }))
}
// NumberField commits on blur, so each edit is committed in its own act after the value lands.
function commit(element: HTMLInputElement, value: string) {
  act(() => input(element, value))
  act(() => element.focus())
  act(() => element.blur())
}
function button(host: HTMLElement, text: string) { return Array.from(host.querySelectorAll('button')).find((value) => value.textContent === text)! }
function mount() {
  const host = document.createElement('div'); document.body.appendChild(host)
  const root = createRoot(host); act(() => root.render(<><AutomaticCleanupSettingsSection /><StorageCleanupSettingsSection /></>))
  return { host, root }
}
describe('Cleanup policy controls', () => {
  it('renders numeric inputs with the themed field class so text follows the theme tokens', () => {
    const { host, root } = mount()
    try {
      for (const label of ['Weeks unused before cleanup', 'Backup log retention']) {
        const field = host.querySelector<HTMLInputElement>(`[aria-label="${label}"]`)!
        expect(field.classList.contains('uam-field')).toBe(true)
      }
      // Cache interval is only shown while HTTP cache clearing is on.
      expect(host.querySelector('[aria-label="HTTP cache interval"]')).toBeNull()
      act(() => host.querySelector<HTMLInputElement>('[aria-label="HTTP cache clearing"]')!.click())
      expect(host.querySelector<HTMLInputElement>('[aria-label="HTTP cache interval"]')!.classList.contains('uam-field')).toBe(true)
    } finally { act(() => root.unmount()) }
  })
  it('keeps independent endpoint acceptance when backup and cache persistence fails', async () => {
    const requests: { action: string; payload: unknown }[] = []
    window.cefQuery = ({ request, onSuccess, onFailure }) => { const message = JSON.parse(request); requests.push({ action: message.action, payload: message.payload }); if (message.action === 'setStorageSettings') onFailure(500, 'Disk full'); else onSuccess('{}') }
    const { host, root } = mount()
    try {
      commit(host.querySelector<HTMLInputElement>('[aria-label="Weeks unused before cleanup"]')!, '5')
      await act(async () => button(host, 'Save cleanup settings').click())
      commit(host.querySelector<HTMLInputElement>('[aria-label="Backup log retention"]')!, '7')
      await act(async () => button(host, 'Save backup and cache policy').click())
      expect(requests).toEqual([{ action: 'setVcsSettings', payload: { gitEnabled: true, svnEnabled: true, worktreeCleanupEnabled: true, worktreeRetentionDays: 35 } }, { action: 'setStorageSettings', payload: { backupLogRetentionDays: 7, httpCacheClearIntervalDays: 0 } }])
      expect(useAppStore.getState().worktreeRetentionDays).toBe(35)
      expect(useAppStore.getState().backupLogRetentionDays).toBe(14)
      expect(host.querySelector<HTMLInputElement>('[aria-label="Backup log retention"]')!.value).toBe('7')
      expect(button(host, 'Save cleanup settings').disabled).toBe(true)
      expect(button(host, 'Save backup and cache policy').disabled).toBe(false)
      expect(vi.mocked(reportAppFailure)).toHaveBeenCalledWith('Could not save backup and cache policy.', 'Your changes are retained.')
    } finally { act(() => root.unmount()) }
  })
  it('clamps retention values into range on commit without a native request', async () => {
    let requests = 0
    window.cefQuery = () => { requests++ }
    const { host, root } = mount()
    try {
      const worktree = host.querySelector<HTMLInputElement>('[aria-label="Weeks unused before cleanup"]')!
      commit(worktree, '-1')
      expect(worktree.value).toBe('1')
      commit(worktree, '3651')
      expect(worktree.value).toBe('521')
      const backup = host.querySelector<HTMLInputElement>('[aria-label="Backup log retention"]')!
      commit(backup, '-4')
      expect(backup.value).toBe('0')
      expect(requests).toBe(0)
    } finally { act(() => root.unmount()) }
  })
  it.each([
    ['Weeks unused before cleanup', 'Unsaved cleanup settings', AutomaticCleanupSettingsSection],
    ['Backup log retention', 'Discard unsaved storage changes?', StorageCleanupSettingsSection],
  ])('asks about text still being typed in %s before leaving the page or closing the window', (label, title, Section) => {
    const host = document.createElement('div'); document.body.appendChild(host)
    const root = createRoot(host)
    const handle = createRef<{ requestLeave: (next: () => void) => void }>()
    act(() => root.render(<Section ref={handle} />))
    const left = vi.fn()
    const typing = () => { const field = host.querySelector<HTMLInputElement>(`[aria-label="${label}"]`)!; act(() => field.focus()); act(() => input(field, '7')) }
    try {
      typing()
      act(() => handle.current!.requestLeave(left))
      expect(left).not.toHaveBeenCalled()
      expect(document.body.textContent).toContain(title)
      act(() => [...document.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button')].find((item) => item.textContent!.startsWith('Discard'))!.click())
      expect(left).toHaveBeenCalledTimes(1)

      typing()
      const closing = new Event('beforeunload', { cancelable: true })
      act(() => { window.dispatchEvent(closing) })
      expect(closing.defaultPrevented).toBe(true)
    } finally { act(() => root.unmount()) }
  })
  it('shows saved days as whole weeks, saves only the cleanup policy and guards unsaved changes', async () => {
    useAppStore.setState({ worktreeRetentionDays: 10 })
    const requests: { action: string; payload: unknown }[] = []
    let accept = false
    window.cefQuery = ({ request, onSuccess, onFailure }) => { const message = JSON.parse(request); requests.push({ action: message.action, payload: message.payload }); if (accept) onSuccess('{}'); else onFailure(409, 'Busy') }
    const host = document.createElement('div'); document.body.appendChild(host)
    const root = createRoot(host)
    const handle = createRef<AutomaticCleanupSettingsSectionHandle>()
    act(() => root.render(<AutomaticCleanupSettingsSection ref={handle} />))
    const left = vi.fn()
    try {
      const weeks = () => host.querySelector<HTMLInputElement>('[aria-label="Weeks unused before cleanup"]')!
      expect(weeks().value).toBe('2')
      expect(button(host, 'Save cleanup settings').disabled).toBe(true)
      act(() => handle.current!.requestLeave(left))
      expect(left).toHaveBeenCalledTimes(1)

      act(() => host.querySelector<HTMLInputElement>('[aria-label="Remove unused worktrees and setup copies"]')!.click())
      expect(weeks().matches(':disabled')).toBe(true)
      act(() => handle.current!.requestLeave(left))
      expect(left).toHaveBeenCalledTimes(1)
      expect(document.body.textContent).toContain('Unsaved cleanup settings')
      act(() => button(document.body, 'Keep editing').click())

      await act(async () => button(host, 'Save cleanup settings').click())
      expect(button(host, 'Save cleanup settings').disabled).toBe(false)
      accept = true
      // Leaving with a save: a refused one stays on the page with the draft, a good one goes on.
      accept = false
      act(() => handle.current!.requestLeave(left))
      await act(async () => button(document.body, 'Save and leave').click())
      expect(document.body.textContent).toContain('Could not save cleanup settings.')
      expect(left).toHaveBeenCalledTimes(1)
      accept = true
      requests.length = 1
      await act(async () => button(document.body, 'Save and leave').click())
      expect(left).toHaveBeenCalledTimes(2)
      expect(requests).toHaveLength(2)
      expect(requests[1]).toEqual({ action: 'setVcsSettings', payload: { gitEnabled: true, svnEnabled: true, worktreeCleanupEnabled: false, worktreeRetentionDays: 14 } })
      expect(button(host, 'Save cleanup settings').disabled).toBe(true)
    } finally { act(() => root.unmount()) }
  })
})

describe('Unused worktrees with work in them', () => {
  const base = { id: 'one', state: 's1', folder: '/data/worktrees/one', source: '/repo', branch: 'uam/one', chatId: '', changed: ['src/app.ts'], changedCount: 1, ignored: [] as string[], ignoredCount: 0, commits: 2, snapshot: false, shared: false, submodules: false, savedCopy: false, told: true }
  function mountQuestions(...questions: (typeof base)[]) {
    useAppStore.setState({ worktreeCleanup: { questions, saved: [] }, sessions: [{ id: 'chat', name: 'Fix login' }] as never })
    const answers: Record<string, unknown>[] = []
    const reply = { error: '' }
    window.cefQuery = ({ request, onSuccess, onFailure }) => { answers.push(JSON.parse(request).payload); if (reply.error) onFailure(409, reply.error); else onSuccess('{}') }
    const host = document.createElement('div'); document.body.appendChild(host)
    const root = createRoot(host); act(() => root.render(<UnusedWorktreesSettingsSection />))
    return { host, root, answers, reply, labelled: (label: string) => host.querySelector<HTMLButtonElement>(`[aria-label="${label}"]`) }
  }

  it('shows nothing without questions and drops malformed ones from native state', () => {
    const { host, root } = mountQuestions()
    expect(host.textContent).toBe('')
    act(() => root.unmount())
    const state = sanitizeCppAppState({ settings: { worktreeCleanup: { questions: [base, { folder: '/x' }, 4], saved: [{ folder: '/data/worktrees/two', savedAt: 't', fileCount: 3, chatIds: ['chat', 1] }] } } })
    expect(state?.settings.worktreeCleanup).toEqual({ questions: [base], saved: [{ folder: '/data/worktrees/two', savedAt: 't', fileCount: 3, chatIds: ['chat'] }] })
  })
  it('names every ignored file and what stays before removing, and removes only after the confirmation', async () => {
    const { host, root, answers, reply, labelled } = mountQuestions({ ...base, ignored: ['.env'], ignoredCount: 1 })
    try {
      expect(host.textContent).toContain('1 changed file, 2 commits on no other branch, 1 ignored file')
      expect(labelled('Keep only the changed files of one')).toBeNull()
      act(() => labelled('Remove one')!.click())
      expect(answers).toEqual([])
      for (const text of ['src/app.ts', '.env', 'Its 2 commits stay on branch uam/one.']) expect(document.body.textContent).toContain(text)
      act(() => button(document.body, 'Cancel').click())
      expect(answers).toEqual([])
      act(() => labelled('Remove one')!.click())
      reply.error = 'This worktree changed since you were asked.'
      await act(async () => button(document.body, 'Remove worktree').click())
      expect(document.body.textContent).toContain('This worktree changed since you were asked.')
      reply.error = ''
      await act(async () => button(document.body, 'Remove worktree').click())
      expect(answers).toEqual(Array(2).fill({ id: 'one', state: 's1', answer: 'remove' }))
    } finally { act(() => root.unmount()) }
  })
  it('says what goes with saved files and why a shared worktree cannot be removed here', () => {
    const { host, root, labelled } = mountQuestions({ ...base, savedCopy: true, commits: 1 }, { ...base, id: 'two', folder: '/data/worktrees/two', shared: true }, { ...base, id: 'three', folder: '/data/worktrees/three', chatId: 'chat', submodules: true })
    try {
      expect(labelled('Remove two')!.disabled).toBe(true)
      expect(host.textContent).toContain('More than one chat uses it.')
      expect(labelled('Remove Fix login')!.disabled).toBe(true)
      expect(labelled('Keep only the changed files of Fix login')).toBeNull()
      expect(host.textContent).toContain('It holds submodules')
      act(() => labelled('Remove one')!.click())
      for (const text of ['src/app.ts', 'One commit is on no branch and deleted too.']) expect(document.body.textContent).toContain(text)
    } finally { act(() => root.unmount()) }
  })
  it('keeps at once, offers the smaller copy only for a chat, and never removes ignored files it cannot name', async () => {
    const { root, answers, labelled } = mountQuestions({ ...base, chatId: 'chat' }, { ...base, id: 'many', folder: '/data/worktrees/many', ignored: ['a'], ignoredCount: 2 })
    try {
      expect(labelled('Remove many')!.disabled).toBe(true)
      expect(labelled('Keep only the changed files of many')).toBeNull()
      act(() => labelled('Keep only the changed files of Fix login')!.click())
      expect(answers).toEqual([])
      await act(async () => button(document.body, 'Save files and remove folder').click())
      await act(async () => labelled('Keep many')!.click())
      expect(answers).toEqual([{ id: 'one', state: 's1', answer: 'saveChanges' }, { id: 'many', state: 's1', answer: 'keep' }])
    } finally { act(() => root.unmount()) }
  })
})
