import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'
import type { Message } from '../../types/message'
import type { Session } from '../../types/session'
import { CustomAcpAgentPicker, customAcpHostRefusal } from './CustomAcpAgentPicker'

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const send = vi.hoisted(() => vi.fn())
vi.mock('../../ipc/cefBridge', async importOriginal => ({ ...await importOriginal<typeof import('../../ipc/cefBridge')>(), sendToCEF: send }))

const agent = (id: string, name: string) => ({ id, icon: 'bot', configured: true, name, displayName: name, command: 'agent', arguments: [], environment: [],
  displayCommand: 'agent', fingerprint: '0123456789abcdef', program: '/usr/bin/agent', programError: '', allowed: true })

let host: HTMLDivElement, root: Root | null = null
const flush = () => act(async () => { await Promise.resolve(); await Promise.resolve(); await Promise.resolve() })
const render = async (session: Partial<Session>, executionHostId = 'local') => {
  act(() => useAppStore.setState({ messages: {}, sessions: [{ id: 'chat-1', name: 'Chat', providerId: 'custom-acp', ...session } as Session], activeSessionId: 'chat-1' }))
  root = createRoot(host)
  act(() => root!.render(<CustomAcpAgentPicker executionHostId={executionHostId} />))
  await flush()
}
const trigger = () => host.querySelector<HTMLButtonElement>('button[aria-haspopup], button')!
const reason = () => document.getElementById(trigger().getAttribute('aria-describedby') ?? '')?.textContent

beforeEach(() => {
  send.mockReset()
  send.mockImplementation(async ({ action }: { action: string }) => action === 'getCustomAcpAgents'
    ? { ok: true, data: { agents: [agent('agent-1', 'First'), agent('agent-2', 'Second')], icons: ['bot'], loadError: '' } }
    : { ok: true, data: {} })
  host = document.createElement('div'); document.body.append(host)
})
afterEach(() => { if (root) act(() => root!.unmount()); root = null; host.remove() })

describe('Custom ACP agent picker', () => {
  it('names the agent when a chat on an SSH host cannot use it', () => {
    expect(customAcpHostRefusal('Goose', 'build-box')).toBe('Goose runs only on this computer for now.')
    expect(customAcpHostRefusal('Goose', 'local')).toBe('')
  })

  it('shows the chat\'s chosen agent, or the first agent for a chat that has not chosen', async () => {
    await render({ customAcpAgentId: 'agent-2' })
    expect(trigger().textContent).toContain('Second')
    // Labelled apart from the composer's UAM Agent row.
    expect(host.querySelector('.uam-cmenu__setting > span')?.textContent).toBe('ACP agent')
    act(() => root!.unmount())
    await render({})
    expect(trigger().textContent).toContain('First')
    expect(trigger().disabled).toBe(false)
    expect(reason()).toBeUndefined()
  })

  it('is read-only once the chat has started and says why', async () => {
    await render({ customAcpAgentId: 'agent-2', messageCount: 2 })
    expect(trigger().disabled).toBe(true)
    expect(reason()).toBe('Can’t change once the chat has started.')
  })

  it('keeps a started chat that recorded no agent on the migrated agent only', async () => {
    send.mockImplementation(async ({ action }: { action: string }) => action === 'getCustomAcpAgents'
      ? { ok: true, data: { agents: [agent('agent-2', 'Second'), agent('agent-1', 'Migrated')], icons: ['bot'], loadError: '' } }
      : { ok: true, data: {} })
    await render({ messageCount: 3 })
    expect(trigger().textContent).toContain('Migrated')
    act(() => root!.unmount())
    send.mockImplementation(async () => ({ ok: true, data: { agents: [agent('agent-2', 'Second')], icons: ['bot'], loadError: '' } }))
    await render({ messageCount: 3 })
    expect(trigger().textContent).toContain('Removed agent')
  })

  it('shows the first agent when only an earlier provider answered in the chat', async () => {
    const message = (id: string, role: 'user' | 'assistant', providerId?: string) => ({ id, role, content: id, providerId, createdAt: new Date(0) }) as Message
    send.mockImplementation(async () => ({ ok: true, data: { agents: [agent('agent-2', 'Second')], icons: ['bot'], loadError: '' } }))
    await render({ messageCount: 2 })
    act(() => useAppStore.setState({ messages: { 'chat-1': [message('a', 'user'), message('b', 'assistant', 'codex-cli')] } }))
    expect(trigger().textContent).toContain('Second')
    act(() => useAppStore.setState({ messages: { 'chat-1': [message('a', 'user'), message('b', 'assistant')] } }))
    expect(trigger().textContent).toContain('Removed agent')
  })

  it('reads the agent list again when Settings changes it', async () => {
    await render({})
    const calls = send.mock.calls.length
    await act(async () => { window.dispatchEvent(new Event('uam:custom-acp-agents-changed')) })
    await flush()
    expect(send.mock.calls.length).toBe(calls + 1)
  })

  it('shows a removed agent instead of silently switching', async () => {
    await render({ customAcpAgentId: 'agent-gone' })
    expect(trigger().textContent).toContain('Removed agent')
    act(() => root!.unmount())
    await render({ customAcpAgentId: 'agent-gone', messageCount: 2 })
    expect(trigger().textContent).toContain('Removed agent')
    expect(reason()).toBe('This agent was removed. Start a new chat.')
  })
})
