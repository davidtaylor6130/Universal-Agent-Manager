import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { beforeEach, describe, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'

vi.mock('../sidebar/ChatSearchBar', () => ({
  ChatSearchBar: ({ value, onChange, onClear, onToggleDeepSearch, providerOptions }: { value: string; onChange: (value: string) => void; onClear: () => void; onToggleDeepSearch: () => void; providerOptions: { id: string }[] }) => (
    <div data-testid="chat-search" data-providers={providerOptions.map((option) => option.id).join()}>
      <input value={value} onChange={(event) => onChange(event.currentTarget.value)} />
      <button type="button" onClick={onClear}>Clear</button>
      <button type="button" onClick={onToggleDeepSearch}>Deep</button>
    </div>
  ),
}))

vi.mock('../sidebar/FolderTree', () => ({
  FolderTree: ({ searchQuery, deepSearchSessionIds }: { searchQuery: string; deepSearchSessionIds?: string[] }) => <div data-testid="folder-tree" data-deep-ids={JSON.stringify(deepSearchSessionIds)}>{searchQuery}</div>,
}))

import { Sidebar } from './Sidebar'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

describe('Sidebar', () => {
  beforeEach(() => {
    vi.restoreAllMocks()
    delete window.cefQuery
    useAppStore.setState({
      setNewChatModalOpen: vi.fn(),
      sessions: [],
      providers: [],
      providerAvailability: [],
      chatSearchNavigation: null,
      bootstrapPending: false,
    })
  })

  it('shows a loading list, not an empty tree, until the startup state arrives', () => {
    useAppStore.setState({ bootstrapPending: true })
    const host = document.createElement('div'), root = createRoot(host)
    act(() => root.render(<Sidebar />))
    try {
      expect(host.querySelector('[role="status"][aria-label="Loading chats"]')).not.toBeNull()
      expect(host.querySelector('[data-testid="folder-tree"]')).toBeNull()
      act(() => useAppStore.setState({ bootstrapPending: false }))
      expect(host.querySelector('[aria-label="Loading chats"]')).toBeNull()
      expect(host.querySelector('[data-testid="folder-tree"]')).not.toBeNull()
    } finally { act(() => root.unmount()) }
  })

  it('offers a provider disabled on this computer as a chat filter only while chats use it', () => {
    useAppStore.setState({
      providers: [{ id: 'codex-cli', name: 'Codex CLI' }, { id: 'gemini-cli', name: 'Gemini CLI' }, { id: 'claude-cli', name: 'Claude Code' }] as ReturnType<typeof useAppStore.getState>['providers'],
      providerAvailability: [{ providerId: 'codex-cli', executionHostId: 'local', enabled: false }, { providerId: 'gemini-cli', executionHostId: 'local', enabled: false }],
      sessions: [{ id: 'old', name: 'Old Gemini chat', providerId: 'gemini-cli' }] as ReturnType<typeof useAppStore.getState>['sessions'],
    })
    const host = document.createElement('div'), root = createRoot(host)
    act(() => root.render(<Sidebar />))
    try {
      expect(host.querySelector('[data-testid="chat-search"]')!.getAttribute('data-providers')!.split(',').sort()).toEqual(['claude-cli', 'gemini-cli'])
    } finally { act(() => root.unmount()) }
  })

  it('shows a deletion that goes on for a while and leaves without a message when it ends', async () => {
    vi.useFakeTimers()
    const host = document.createElement('div'), root = createRoot(host)
    const row = () => host.querySelector('[data-testid="sidebar-deletion-progress"]')
    act(() => root.render(<Sidebar />))
    try {
      // A quick deletion never shows the row.
      act(() => useAppStore.setState({ deletionProgress: { completed: 0, total: 1 } }))
      await act(async () => { await vi.advanceTimersByTimeAsync(400) })
      act(() => useAppStore.setState({ deletionProgress: undefined }))
      await act(async () => { await vi.advanceTimersByTimeAsync(400) })
      expect(row()).toBeNull()
      act(() => useAppStore.setState({ deletionProgress: { completed: 1, total: 12 } }))
      await act(async () => { await vi.advanceTimersByTimeAsync(400) })
      act(() => useAppStore.setState({ deletionProgress: { completed: 3, total: 12, currentLabel: 'alpha' } }))
      expect(row()).toBeNull()
      await act(async () => { await vi.advanceTimersByTimeAsync(100) })
      expect(row()?.querySelector('[role="progressbar"]')?.getAttribute('aria-valuenow')).toBe('3')
      expect(row()?.textContent).toBe('Deleting · 3 of 12 removedalpha')
      act(() => useAppStore.setState({ deletionProgress: undefined }))
      expect(row()).toBeNull()
    } finally { act(() => root.unmount()); vi.useRealTimers() }
  })

  it('offers a provider turned off on this computer while another computer has it on', () => {
    const off = (executionHostId: string) => ({ providerId: 'antigravity-cli', executionHostId, enabled: false })
    const executionHosts = useAppStore.getState().executionHosts
    useAppStore.setState({
      providers: [{ id: 'antigravity-cli', name: 'Antigravity CLI' }, { id: 'claude-cli', name: 'Claude Code' }] as ReturnType<typeof useAppStore.getState>['providers'],
      executionHosts: [{ id: 'local', label: 'This computer', transport: 'local' }, { id: 'lab', label: 'Lab', transport: 'ssh' }] as ReturnType<typeof useAppStore.getState>['executionHosts'],
      providerAvailability: [off('local')],
    })
    const host = document.createElement('div'), root = createRoot(host)
    act(() => root.render(<Sidebar />))
    const offered = () => host.querySelector('[data-testid="chat-search"]')!.getAttribute('data-providers')
    try {
      expect(offered()).toBe('antigravity-cli,claude-cli')
      act(() => useAppStore.setState({ providerAvailability: [off('local'), off('lab')] }))
      expect(offered()).toBe('claude-cli')
    } finally { act(() => root.unmount()); useAppStore.setState({ executionHosts }) }
  })

  it('distinguishes a failed deep search from no matches and retries', async () => {
    vi.useFakeTimers()
    const requests: string[] = []
    window.cefQuery = ({ request, onFailure }) => {
      requests.push(request)
      onFailure(500, 'Search index unavailable.')
    }
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(<Sidebar />))

    const input = host.querySelector('input') as HTMLInputElement
    act(() => {
      Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')?.set?.call(input, 'needle')
      input.dispatchEvent(new Event('input', { bubbles: true }))
    })
    act(() => Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Deep')?.click())
    await act(async () => { await vi.advanceTimersByTimeAsync(180) })
    expect(host.querySelector('[role="alert"]')?.textContent).toContain('Search index unavailable.')
    expect(requests).toHaveLength(1)

    act(() => Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Retry')?.click())
    await act(async () => { await vi.advanceTimersByTimeAsync(180) })
    expect(requests).toHaveLength(2)

    act(() => root.unmount())
    host.remove()
    delete window.cefQuery
    vi.useRealTimers()
  })

  it('places New Chat in the bottom sidebar footer', () => {
    const setNewChatModalOpen = vi.fn()
    useAppStore.setState({ setNewChatModalOpen })

    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)

    act(() => {
      root.render(<Sidebar />)
    })

    const button = Array.from(host.querySelectorAll('button')).find((candidate) => candidate.textContent?.startsWith('New chat')) as HTMLButtonElement
    expect(button).toBeTruthy()
    expect(button.closest('.flex-shrink-0')).toBeTruthy()
    expect(host.querySelector('[data-testid="sidebar-tree-scroll"]')?.className).toContain('py-1')

    act(() => {
      button.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    })

    expect(setNewChatModalOpen).toHaveBeenCalledWith(true)

    act(() => {
      root.unmount()
    })
    host.remove()
  })
  it('opens a bounded contributing message while retaining metadata-only matching chats', async () => {
    vi.useFakeTimers()
    const jump = vi.fn().mockResolvedValue(true)
    useAppStore.setState({ jumpToChatSearchHit: jump, sessions: ['chat', 'metadata'].map(id => ({ id, name: id, folderId: null, createdAt: new Date(0), updatedAt: new Date(0) })) })
    const hit = { chatId: 'chat', messageIndex: 12, messagesDigest: 'snapshot', field: 'thoughts', excerpt: 'A useful needle' }
    window.cefQuery = ({ request, onSuccess }) => onSuccess(JSON.stringify({ chatIds: ['chat', 'metadata'], hits: [hit], requestId: JSON.parse(request).requestId }))
    const host = document.createElement('div'); document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<Sidebar />))
      const input = host.querySelector('input')!
      act(() => { Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, 'needle'); input.dispatchEvent(new Event('input', { bubbles: true })) })
      act(() => Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Deep')!.click())
      await act(async () => { await vi.advanceTimersByTimeAsync(180) })
      const result = host.querySelector<HTMLButtonElement>('[aria-label="Message matches"] button')!
      expect(result.textContent).toContain('chat · Thoughts 13')
      expect(result.textContent).toContain('A useful needle')
      expect(host.querySelector('[data-testid="folder-tree"]')?.getAttribute('data-deep-ids')).toBe('["chat","metadata"]')
      result.focus(); expect(document.activeElement).toBe(result)
      await act(async () => result.click())
      expect(jump).toHaveBeenCalledWith(hit, expect.any(String))
    } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery; vi.useRealTimers() }
  })

  it('ignores out-of-order result responses and clears only the previous query navigation', async () => {
    vi.useFakeTimers()
    const clear = vi.fn().mockResolvedValue(undefined)
    const replies: Array<{ requestId: string; reply: (excerpt: string) => void }> = []
    useAppStore.setState({ clearChatSearchNavigation: clear, sessions: [{ id: 'chat', name: 'Chat', folderId: null, createdAt: new Date(0), updatedAt: new Date(0) }] })
    window.cefQuery = ({ request, onSuccess }) => {
      const requestId = JSON.parse(request).requestId
      replies.push({ requestId, reply: (excerpt) => onSuccess(JSON.stringify({ chatIds: ['chat'], hits: [{ chatId: 'chat', messageIndex: 1, messagesDigest: 'snapshot', field: 'content', excerpt }], requestId })) })
    }
    const host = document.createElement('div'); document.body.appendChild(host)
    const root = createRoot(host)
    const query = (text: string) => act(() => { const input = host.querySelector('input')!; Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, text); input.dispatchEvent(new Event('input', { bubbles: true })) })
    try {
      act(() => root.render(<Sidebar />))
      act(() => Array.from(host.querySelectorAll('button')).find(button => button.textContent === 'Deep')!.click())
      query('old'); await act(async () => { await vi.advanceTimersByTimeAsync(180) })
      query('new'); await act(async () => { await vi.advanceTimersByTimeAsync(180) })
      await act(async () => replies[1].reply('new result'))
      await act(async () => replies[0].reply('old result'))
      expect(host.textContent).toContain('new result')
      expect(host.textContent).not.toContain('old result')
      expect(clear).toHaveBeenCalledWith(replies[0].requestId)
      query('')
      expect(host.querySelector('[aria-label="Message matches"]')).toBeNull()
      expect(clear).toHaveBeenCalledWith(replies[1].requestId)
    } finally { act(() => root.unmount()); host.remove(); delete window.cefQuery; vi.useRealTimers() }
  })

})
