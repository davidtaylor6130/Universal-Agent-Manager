import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { AutomationSettings } from './AutomationSettings'
import { useAppStore } from '../../store/useAppStore'

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const send = vi.hoisted(() => vi.fn())
vi.mock('../../ipc/cefBridge', async importOriginal => ({ ...await importOriginal<typeof import('../../ipc/cefBridge')>(), sendToCEF: send }))
vi.mock('../../utils/appFailure', () => ({ reportAppFailure: vi.fn(), failureDetail: (detail?: string, fallback = '') => detail || fallback }))

const token = { id: 'at_1', name: 'n8n homelab', trusted: false, workspaces: ['folder-a'], maxGitPermission: 'commit', createdAt: '2026-11-09', lifetimeDays: 90, expiresAt: Math.floor(Date.now() / 1000) + 86400 }
const secret = `uamat_${'a'.repeat(64)}`
const fresh = `uamat_${'b'.repeat(64)}`
let host: HTMLDivElement, root: Root, previous: ReturnType<typeof useAppStore.getState>

const flush = () => act(async () => { await Promise.resolve(); await Promise.resolve() })
const button = (text: string) => [...document.querySelectorAll('button')].find(item => item.textContent?.trim() === text || item.getAttribute('aria-label') === text)!
const type = (input: HTMLInputElement, value: string) => act(() => {
  Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, value)
  input.dispatchEvent(new Event('input', { bubbles: true }))
})

beforeEach(async () => {
  previous = useAppStore.getState()
  useAppStore.setState({ folders: [{ id: 'folder-a', name: 'Parser', parentId: null, directory: '/work/parser', isExpanded: true, createdAt: new Date() }] })
  send.mockImplementation(async ({ action }: { action: string }) => {
    if (action === 'getAutomationTokens') return { ok: true, data: { tokens: [token] } }
    if (action === 'getCompanionSettings') return { ok: true, data: { effectiveUrl: 'https://uam.local:58950/companion' } }
    if (action === 'createAutomationToken') return { ok: true, data: { secret, token: { ...token, id: 'at_2', name: 'New one' } } }
    if (action === 'regenerateAutomationToken') return { ok: true, data: { secret: fresh, token: { ...token, expiresAt: token.expiresAt + 86400 * 90 } } }
    return { ok: true, data: {} }
  })
  host = document.createElement('div'); document.body.append(host); root = createRoot(host)
  act(() => root.render(<AutomationSettings />))
  await flush()
})

afterEach(() => {
  act(() => root.unmount()); host.remove()
  useAppStore.setState(previous, true)
  document.body.innerHTML = ''
  vi.clearAllMocks()
})

describe('Automation settings', () => {
  it('lists token metadata and the endpoint', () => {
    expect(host.textContent).toContain('n8n homelab')
    expect(host.textContent).toContain('Waits for approval')
    expect(host.textContent).toContain('workspaceId: folder-a')
    expect(host.textContent).toContain('https://uam.local:58950/automation/chats')
  })

  it('says that tokens could not be read instead of calling the list empty, and reads them again on Retry', async () => {
    let failing = true
    const answer = send.getMockImplementation()!
    send.mockImplementation(async (request: { action: string }) => failing && request.action === 'getAutomationTokens' ? { ok: false, error: 'Tokens could not be read.' } : answer(request))
    act(() => root.unmount()); root = createRoot(host)
    act(() => root.render(<AutomationSettings />))
    await flush()
    const access = host.querySelector('section[aria-label="API access"]')!
    expect(access.textContent).toContain('Automation tokens did not load')
    expect(access.textContent).not.toContain('No automation tokens.')
    failing = false
    act(() => [...access.querySelectorAll('button')].find(item => item.textContent === 'Retry')!.click())
    await flush()
    expect(access.textContent).toContain('n8n homelab')
    expect(access.querySelector('[role="alert"]')).toBeNull()
  })

  it('shows a new secret once and forgets it when closed', async () => {
    act(() => button('New token').click())
    expect((button('Create token') as HTMLButtonElement).disabled).toBe(true)
    type(document.querySelector<HTMLInputElement>('[aria-label="Token name"]')!, 'New one')
    act(() => document.querySelector<HTMLElement>('[aria-label="Allow Parser"]')!.click())
    expect((button('Create token') as HTMLButtonElement).disabled).toBe(false)
    act(() => document.querySelector<HTMLElement>('[aria-label="Allow Parser"]')!.click())
    expect((button('Create token') as HTMLButtonElement).disabled).toBe(true)
    act(() => document.querySelector<HTMLElement>('[aria-label="Allow Parser"]')!.click())
    await act(async () => { button('Create token').click(); await Promise.resolve() })
    await flush()
    expect(send).toHaveBeenCalledWith({ action: 'createAutomationToken', payload: { name: 'New one', trusted: false, maxGitPermission: 'commit', workspaces: ['folder-a'], lifetimeDays: 90 } })
    expect(document.querySelector<HTMLInputElement>('[aria-label="Automation token"]')?.value).toBe(secret)
    act(() => button('Done').click())
    await flush()
    expect(document.body.innerHTML).not.toContain(secret)
    expect(host.textContent).toContain('New one')
    act(() => button('New token').click())
    expect(document.querySelector('[aria-label="Automation token"]')).toBeNull()
  })

  const question = () => document.querySelector<HTMLElement>('[role="alertdialog"]')
  const nameField = () => document.querySelector<HTMLInputElement>('[aria-label="Token name"]')
  const tokenField = () => document.querySelector<HTMLInputElement>('[aria-label="Automation token"]')
  const clickOutside = () => act(() => { (nameField() ?? tokenField())!.closest('[role="dialog"]')!.parentElement!.dispatchEvent(new MouseEvent('mousedown', { bubbles: true, cancelable: true })) })
  const escape = () => act(() => { (document.activeElement ?? document.body).dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })) })

  it.each([
    ['a click outside', clickOutside],
    ['Escape', escape],
    ['the close button', () => act(() => button('Close token dialog').click())],
    ['Cancel', () => act(() => button('Cancel').click())],
  ])('asks before %s drops a typed token, and closes at once when nothing was typed', (_way, leave) => {
    act(() => button('New token').click())
    leave()
    expect(nameField()).toBeNull()
    expect(question()).toBeNull()
    act(() => button('New token').click())
    type(nameField()!, 'New one')
    leave()
    expect(question()?.textContent).toContain('This token has not been created.')
    // Discard is never the main button, here or in the schedule question.
    expect([...question()!.querySelectorAll('button')].map(value => [value.textContent, value.classList.contains('uam-btn--secondary')])).toEqual([['Keep editing', true], ['Discard', true]])
    act(() => button('Keep editing').click())
    expect(nameField()?.value).toBe('New one')
    leave()
    act(() => button('Discard').click())
    expect(nameField()).toBeNull()
  })

  it('keeps the draft and answers Escape itself after a refused create', async () => {
    const outside = vi.fn((event: KeyboardEvent) => event.defaultPrevented)
    window.addEventListener('keydown', outside)
    try {
      send.mockImplementation(async () => ({ ok: false, error: 'That name is taken.' }))
      act(() => button('New token').click())
      type(nameField()!, 'New one')
      act(() => document.querySelector<HTMLElement>('[aria-label="Allow Parser"]')!.click())
      button('Create token').focus()
      await act(async () => { button('Create token').click(); await Promise.resolve() })
      await flush()
      expect(document.body.textContent).toContain('That name is taken.')
      // Even with keyboard focus lost to the page, the key belongs to this dialog and never reaches Settings.
      act(() => (document.activeElement as HTMLElement | null)?.blur())
      escape()
      expect(question()).not.toBeNull()
      expect(nameField()?.value).toBe('New one')
      expect(outside.mock.results.every(result => result.value === true)).toBe(true)
    } finally { window.removeEventListener('keydown', outside) }
  })

  it('never drops an uncopied token without asking', async () => {
    await act(async () => { button('Regenerate n8n homelab').click(); await Promise.resolve() })
    await act(async () => { button('Regenerate token').click(); await Promise.resolve() })
    await flush()
    clickOutside()
    expect(tokenField()?.value).toBe(fresh)
    expect(question()).toBeNull()
    escape()
    expect(question()?.textContent).toContain('You cannot see it again.')
    act(() => button('Keep open').click())
    expect(tokenField()?.value).toBe(fresh)
    act(() => button('Close token dialog').click())
    act(() => button('Close anyway').click())
    expect(tokenField()).toBeNull()
  })

  it('shows when a token expires, and marks an expired one', async () => {
    expect(host.textContent).toContain('Expires ')
    act(() => root.unmount())
    send.mockImplementation(async ({ action }: { action: string }) => action === 'getAutomationTokens'
      ? { ok: true, data: { tokens: [{ ...token, expiresAt: Math.floor(Date.now() / 1000) - 1 }] } }
      : { ok: true, data: {} })
    root = createRoot(host)
    act(() => root.render(<AutomationSettings />))
    await flush()
    expect(host.textContent).toContain('Expired, regenerate to use')
  })

  it('regenerates only after confirmation and shows the new secret once', async () => {
    act(() => button('Regenerate n8n homelab').click())
    expect(send).not.toHaveBeenCalledWith(expect.objectContaining({ action: 'regenerateAutomationToken' }))
    expect(document.body.textContent).toContain('stops working immediately')
    await act(async () => { button('Regenerate token').click(); await Promise.resolve() })
    await flush()
    expect(send).toHaveBeenCalledWith({ action: 'regenerateAutomationToken', payload: { id: 'at_1' } })
    expect(document.querySelector<HTMLInputElement>('[aria-label="Automation token"]')?.value).toBe(fresh)
    act(() => button('Done').click())
    await flush()
    expect(document.body.innerHTML).not.toContain(fresh)
    expect(host.textContent).toContain('n8n homelab')
  })

  it('revokes only after confirmation', async () => {
    act(() => button('Revoke n8n homelab').click())
    expect(send).not.toHaveBeenCalledWith(expect.objectContaining({ action: 'revokeAutomationToken' }))
    await act(async () => { button('Revoke token').click(); await Promise.resolve() })
    await flush()
    expect(send).toHaveBeenCalledWith({ action: 'revokeAutomationToken', payload: { id: 'at_1' } })
    expect(host.textContent).not.toContain('n8n homelab')
  })
})
