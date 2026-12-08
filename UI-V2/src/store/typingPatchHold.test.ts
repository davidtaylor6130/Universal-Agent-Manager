import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import type { CppAppState } from './cpp/types'

type TestWindow = Window & typeof globalThis & { cefQuery?: Window['cefQuery']; uamPush?: (payload: unknown) => void }

const chat = (id: string, title: string) => ({ id, title, folderId: '', providerId: 'codex-cli', createdAt: '2026-01-01T00:00:00Z', updatedAt: '2026-01-01T00:00:00Z' })

function fullState(revision: number, title = `Chat at ${revision}`): CppAppState {
  return {
    stateRevision: revision, selectedChatId: 'chat-1', folders: [], resourceCollections: [], providers: [],
    chats: [chat('chat-1', title)],
    settings: {}, statusLine: '',
  } as unknown as CppAppState
}

const chatPatch = (revision: number, title = `Patch ${revision}`) => ({
  type: 'statePatch',
  data: { stateRevision: revision, chats: [chat('chat-1', title)] },
})

async function startStore() {
  const win = window as TestWindow
  vi.resetModules()
  win.dispatchEvent = vi.fn(() => true)
  let bootstrapped = false
  const pulls: string[] = []
  win.cefQuery = ({ request, onSuccess }) => {
    if (JSON.parse(request).action !== 'getInitialState') { onSuccess('{}'); return }
    if (!bootstrapped) { bootstrapped = true; onSuccess(JSON.stringify(fullState(5))); return }
    pulls.push(request)
  }
  const { useAppStore } = await import('./useAppStore')
  await new Promise((resolve) => setTimeout(resolve, 0))
  vi.useFakeTimers()
  const push = (payload: unknown) => win.uamPush?.(payload)
  const flush = (ms: number) => vi.advanceTimersByTimeAsync(ms)
  return { store: useAppStore, pulls, push, flush }
}

// #1025: while five agents stream, a state patch applied inside the push handler delays a keystroke queued behind it.
describe('state patches while typing', () => {
  let composer: HTMLTextAreaElement
  beforeEach(() => {
    vi.spyOn(console, 'error').mockImplementation(() => undefined)
    vi.spyOn(console, 'warn').mockImplementation(() => undefined)
    composer = document.body.appendChild(document.createElement('textarea'))
  })
  afterEach(() => { composer.remove(); vi.clearAllTimers(); vi.useRealTimers(); vi.restoreAllMocks() })
  const type = (key: string) => composer.dispatchEvent(new KeyboardEvent('keydown', { key, bubbles: true, cancelable: true }))

  it('keeps stream patches out of the push handler while a character is typed, then applies all of them in order', async () => {
    const { store, pulls, push, flush } = await startStore()
    type('a')
    push(chatPatch(6)); push(chatPatch(7, 'Latest'))
    // The push handler did no store work, so a keystroke queued behind it is not delayed.
    expect(store.getState().lastAppliedStateRevision).toBe(5)
    type('b')
    await flush(50)
    // Not straight after the next character's frame, which would put the work in front of anything waiting on it.
    expect(store.getState().lastAppliedStateRevision).toBe(5)
    await flush(50)
    expect(store.getState().lastAppliedStateRevision).toBe(7)
    expect(store.getState().sessions[0].name).toBe('Latest')
    expect(pulls).toHaveLength(0)
  })

  it('applies held patches before any other key is handled and within the hold cap when typing pauses', async () => {
    const { store, push, flush } = await startStore()
    type('a')
    push(chatPatch(6))
    type('Enter')
    expect(store.getState().lastAppliedStateRevision).toBe(6)
    push(chatPatch(7))
    expect(store.getState().lastAppliedStateRevision).toBe(6)
    await flush(260)
    expect(store.getState().lastAppliedStateRevision).toBe(7)
    // Once typing stops for the hold window, patches apply in the push handler again.
    await flush(1000)
    push(chatPatch(8))
    expect(store.getState().lastAppliedStateRevision).toBe(8)
  })
})
