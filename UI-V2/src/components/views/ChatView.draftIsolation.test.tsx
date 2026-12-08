import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { ChatView } from './ChatView'
import { useAppStore } from '../../store/useAppStore'
import { readChatComposerDraft, removeComposerDrafts } from '../../utils/composerDraftStorage'
import type { Message } from '../../types/message'
import type { Session } from '../../types/session'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
// #1025: ChatView calls useComposerReferences once per render, and only the composer input reads the draft text.
const renders = vi.hoisted(() => ({ chatView: 0, input: 0 }))
vi.mock('../chat/ComposerContextReferences', async (importOriginal) => {
  const actual = await importOriginal<typeof import('../chat/ComposerContextReferences')>()
  return { ...actual, useComposerReferences: (...args: Parameters<typeof actual.useComposerReferences>) => {
    renders.chatView += 1
    return actual.useComposerReferences(...args)
  } }
})
vi.mock('../chat/composerDraftStore', async (importOriginal) => {
  const actual = await importOriginal<typeof import('../chat/composerDraftStore')>()
  return { ...actual, useComposerDraftText: (...args: Parameters<typeof actual.useComposerDraftText>) => {
    renders.input += 1
    return actual.useComposerDraftText(...args)
  } }
})

const initial = useAppStore.getState()
const session: Session = { id: 'draft-isolation-chat', name: 'Draft isolation', viewMode: 'chat', folderId: null,
  providerId: 'gemini-cli', createdAt: new Date(0), updatedAt: new Date(0) }
let host: HTMLDivElement
let root: ReturnType<typeof createRoot>

const transcript: Message[] = Array.from({ length: 20 }, (_, index) => ({ id: `message-${index}`, sessionId: session.id,
  role: index % 2 ? 'assistant' : 'user', content: `Transcript message ${index}`, createdAt: new Date(index) }))

function input() { return host.querySelector<HTMLTextAreaElement>('.uam-composer-textarea')! }
function type(text: string) {
  act(() => {
    const element = input()
    Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype, 'value')!.set!.call(element, text)
    element.setSelectionRange(text.length, text.length)
    element.dispatchEvent(new Event('input', { bubbles: true }))
  })
}

beforeEach(() => {
  vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} })
  removeComposerDrafts([session.id])
  useAppStore.setState(initial, true)
  useAppStore.setState({ sessions: [session], activeSessionId: session.id, folders: [],
    messages: { [session.id]: transcript }, acpBindingBySessionId: {}, cliBindingBySessionId: {},
    historyStartIndexBySessionId: {}, chatHistoryErrorBySessionId: {},
    refreshUamAgents: vi.fn(async () => true), loadSessionMessages: vi.fn(async () => true) })
  host = document.createElement('div')
  document.body.append(host)
  root = createRoot(host)
  act(() => root.render(<ChatView session={session} />))
})

afterEach(() => {
  act(() => root.unmount())
  host.remove()
  removeComposerDrafts([session.id])
  useAppStore.setState(initial, true)
  vi.unstubAllGlobals()
})

describe('ChatView composer draft isolation (#1025)', () => {
  it('re-renders only the composer input for plain keystrokes', () => {
    type('H')
    // The first character enables Send and shows the Draft marker, so ChatView renders once for it.
    expect(host.querySelector<HTMLButtonElement>('[aria-label="Send prompt"]')!.disabled).toBe(false)
    expect(host.querySelector('[data-draft-indicator]')).not.toBeNull()
    const chatViewRenders = renders.chatView
    const inputRenders = renders.input
    const words = 'Hello there, this draft keeps typing'
    for (let index = 2; index <= words.length; index += 1) type(words.slice(0, index))
    expect(input().value).toBe(words)
    expect(renders.chatView).toBe(chatViewRenders)
    expect(renders.input).toBe(inputRenders + words.length - 1)
    expect(host.textContent).toContain('Transcript message 19')
    act(() => window.dispatchEvent(new Event('pagehide')))
    expect(readChatComposerDraft(session.id).text).toBe(words)
  })

  it('keeps the composer input out of streamed transcript renders', () => {
    type('Draft while streaming')
    const chatViewRenders = renders.chatView
    const inputRenders = renders.input
    expect(inputRenders).toBeGreaterThan(0)
    for (let index = 0; index < 5; index += 1) {
      act(() => useAppStore.setState((state) => ({ messages: { ...state.messages,
        [session.id]: [...state.messages[session.id], { id: `streamed-${index}`, sessionId: session.id, role: 'assistant' as const,
          content: `Streamed reply ${index}`, createdAt: new Date(100 + index) }] } })))
    }
    expect(host.textContent).toContain('Streamed reply 4')
    expect(renders.chatView).toBeGreaterThan(chatViewRenders)
    expect(renders.input).toBe(inputRenders)
    expect(input().value).toBe('Draft while streaming')
  })

  it('still renders ChatView for slash and mention palettes', () => {
    type('/')
    expect(document.body.querySelector('[role="listbox"]')).not.toBeNull()
    const chatViewRenders = renders.chatView
    type('/m')
    expect(renders.chatView).toBeGreaterThan(chatViewRenders)
    const mentionRenders = renders.chatView
    type('Ask @src/ma')
    expect(renders.chatView).toBeGreaterThan(mentionRenders)
    type('')
    expect(document.body.querySelector('[role="listbox"]')).toBeNull()
  })
})
