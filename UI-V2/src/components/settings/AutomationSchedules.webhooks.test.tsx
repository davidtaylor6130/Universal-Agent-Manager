import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { AutomationSchedules, describeTrigger, type AutomationSchedule } from './AutomationSchedules'
import { useAppStore } from '../../store/useAppStore'
import { reportAppFailure } from '../../utils/appFailure'

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const send = vi.hoisted(() => vi.fn())
vi.mock('../../ipc/cefBridge', async importOriginal => ({ ...await importOriginal<typeof import('../../ipc/cefBridge')>(), sendToCEF: send }))
vi.mock('../../utils/appFailure', () => ({ reportAppFailure: vi.fn() }))
// A build with the opt-in webhook triggers turned on (UAM_ENABLE_WEBHOOKS, #518).
vi.mock('../../config/buildFeatures', async importOriginal => ({ ...await importOriginal<typeof import('../../config/buildFeatures')>(), WEBHOOKS_ENABLED: true }))

const schedule: AutomationSchedule = {
  id: 'as_1', name: 'Nightly triage', paused: false, trusted: false,
  trigger: { kind: 'weekly', days: [1, 2, 3, 4, 5], time: '09:00' }, missedPolicy: 'skip',
  request: { prompt: 'Summarise failures.', workspaceId: 'folder-a', providerId: 'codex-cli', title: 'Nightly triage', maxIterations: 3, gitPermission: 'commit' },
  nextRunMs: Date.UTC(2026, 10, 24, 9, 0), lastRunMs: Date.UTC(2026, 10, 23, 9, 0), lastResult: 'failed', lastError: 'That workspace no longer exists.', lastSkipped: 0,
}
let host: HTMLDivElement, root: Root, previous: ReturnType<typeof useAppStore.getState>

const flush = () => act(async () => { await Promise.resolve(); await Promise.resolve() })
const button = (text: string) => [...document.querySelectorAll('button')].find(item => item.textContent?.trim() === text || item.getAttribute('aria-label') === text)!
const setValue = (element: HTMLInputElement | HTMLTextAreaElement, value: string) => act(() => {
  const prototype = element instanceof HTMLTextAreaElement ? HTMLTextAreaElement.prototype : HTMLInputElement.prototype
  Object.getOwnPropertyDescriptor(prototype, 'value')!.set!.call(element, value)
  element.dispatchEvent(new Event('input', { bubbles: true }))
})

beforeEach(async () => {
  previous = useAppStore.getState()
  useAppStore.setState({
    folders: [{ id: 'folder-a', name: 'Parser', parentId: null, directory: '/work/parser', isExpanded: true, createdAt: new Date() }],
    providers: [
      { id: 'codex-cli', name: 'Codex', shortName: 'Codex', color: '', description: '', supportsStructured: true, structuredPermissionControl: 'uam' },
      { id: 'antigravity-cli', name: 'Antigravity', shortName: 'Antigravity', color: '', description: '', supportsStructured: true, structuredPermissionControl: 'provider' },
    ],
  })
  send.mockImplementation(async ({ action, payload }: { action: string; payload?: Record<string, unknown> }) => {
    if (action === 'getAutomationSchedules') return { ok: true, data: { schedules: [schedule] } }
    if (action === 'saveAutomationSchedule') return { ok: true, data: { schedule: { ...schedule, id: 'as_2', ...(payload?.schedule as object), nextRunMs: 0, lastRunMs: 0, lastResult: '' } } }
    if (action === 'setAutomationSchedulePaused') return { ok: true, data: { schedule: { ...schedule, paused: payload?.paused === true } } }
    return { ok: true, data: {} }
  })
  host = document.createElement('div'); document.body.append(host); root = createRoot(host)
  act(() => root.render(<AutomationSchedules />))
  await flush()
})

afterEach(() => {
  act(() => root.unmount()); host.remove()
  useAppStore.setState(previous, true)
  document.body.innerHTML = ''
  vi.clearAllMocks()
})

describe('Automation schedule webhooks', () => {
  const choose = (menu: string, option: string) => {
    act(() => document.querySelector<HTMLButtonElement>(`button[role="combobox"][aria-label="${menu}"]`)!.click())
    act(() => [...document.querySelectorAll<HTMLButtonElement>('button[role="option"]')].find(item => item.textContent?.trim() === option)!.click())
  }
  const render = async (origin: string) => {
    act(() => root.unmount())
    root = createRoot(host)
    act(() => root.render(<AutomationSchedules endpointOrigin={origin} />))
    await flush()
  }

  it('creates a signed webhook and shows its secret once', async () => {
    send.mockImplementation(async ({ action, payload }: { action: string; payload?: Record<string, unknown> }) => {
      if (action === 'getAutomationSchedules') return { ok: true, data: { schedules: [schedule] } }
      if (action === 'saveAutomationSchedule') return { ok: true, data: { schedule: { ...schedule, id: 'as_2', ...(payload?.schedule as object), nextRunMs: 0, lastRunMs: 0, lastResult: '', webhookSecret: 'uamwh_once' } } }
      return { ok: true, data: {} }
    })
    await render('https://mac.local:8443')
    act(() => button('New schedule').click())
    setValue(document.querySelector<HTMLInputElement>('[aria-label="Schedule name"]')!, 'Issue hook')
    setValue(document.querySelector<HTMLTextAreaElement>('[aria-label="Schedule prompt"]')!, 'Triage {{body.issue.title}}.')
    choose('Repeat', 'When its webhook is called')
    // A webhook has no missed runs, and is signed unless the user opts out.
    expect(document.querySelector('[aria-label="Runs missed while UAM was closed"]')).toBeNull()
    expect(document.querySelector<HTMLInputElement>('[aria-label="Accept unsigned requests"]')?.checked).toBe(false)
    await act(async () => { button('Save schedule').click(); await Promise.resolve() })
    await flush()
    expect(send).toHaveBeenCalledWith(expect.objectContaining({ action: 'saveAutomationSchedule', payload: expect.objectContaining({ schedule: expect.objectContaining({ trigger: { kind: 'webhook', allowUnsigned: false } }) }) }))
    expect(document.querySelector<HTMLInputElement>('[aria-label="Webhook secret"]')?.value).toBe('uamwh_once')
    expect(document.querySelector<HTMLInputElement>('[aria-label="Webhook address"]')?.value).toBe('https://mac.local:8443/automation/hooks/as_2')
    act(() => button('Done').click())
    expect(document.querySelector('[aria-label="Webhook secret"]')).toBeNull()
    // The listed schedule never keeps the secret: editing it shows the address, not the secret.
    act(() => button('Edit Issue hook').click())
    expect(document.querySelector<HTMLInputElement>('[aria-label="Webhook address"]')?.value).toBe('https://mac.local:8443/automation/hooks/as_2')
    expect([...document.querySelectorAll('input')].some(input => input.value === 'uamwh_once')).toBe(false)
    expect(document.body.textContent).not.toContain('uamwh_once')
    expect(host.textContent).toContain('When its webhook is called · Parser · Waits for approval')
  })

  const saveSignedWebhook = async () => {
    send.mockImplementation(async ({ action, payload }: { action: string; payload?: Record<string, unknown> }) => {
      if (action === 'getAutomationSchedules') return { ok: true, data: { schedules: [schedule] } }
      if (action === 'saveAutomationSchedule') return { ok: true, data: { schedule: { ...schedule, id: 'as_2', ...(payload?.schedule as object), webhookSecret: 'uamwh_once' } } }
      return { ok: true, data: {} }
    })
    await render('https://mac.local:8443')
    act(() => button('New schedule').click())
    setValue(document.querySelector<HTMLInputElement>('[aria-label="Schedule name"]')!, 'Issue hook')
    setValue(document.querySelector<HTMLTextAreaElement>('[aria-label="Schedule prompt"]')!, 'Triage {{body.issue.title}}.')
    choose('Repeat', 'When its webhook is called')
    await act(async () => { button('Save schedule').click(); await Promise.resolve() })
    await flush()
  }
  const secretField = () => document.querySelector<HTMLInputElement>('[aria-label="Webhook secret"]')
  const question = () => document.querySelector<HTMLElement>('[role="alertdialog"]')
  const escape = () => act(() => { (document.activeElement ?? document.body).dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })) })

  it('never drops an uncopied secret without asking', async () => {
    await saveSignedWebhook()
    const closing = new Event('beforeunload', { cancelable: true })
    act(() => { window.dispatchEvent(closing) })
    expect(closing.defaultPrevented).toBe(true)
    act(() => { secretField()!.closest('[role="dialog"]')!.parentElement!.dispatchEvent(new MouseEvent('mousedown', { bubbles: true, cancelable: true })) })
    expect(secretField()?.value).toBe('uamwh_once')
    expect(question()).toBeNull()
    for (const leave of [escape, () => act(() => button('Close schedule dialog').click())]) {
      leave()
      expect(question()?.textContent).toContain('You cannot see it again.')
      act(() => button('Keep open').click())
      expect(secretField()?.value).toBe('uamwh_once')
    }
    escape()
    act(() => button('Close anyway').click())
    expect(secretField()).toBeNull()
  })

  it('closes a copied secret without asking', async () => {
    vi.stubGlobal('navigator', { ...navigator, clipboard: { writeText: vi.fn(async () => {}) } })
    try {
      await saveSignedWebhook()
      await act(async () => { button('Copy secret').click(); await Promise.resolve() })
      await flush()
      escape()
      expect(secretField()).toBeNull()
      expect(question()).toBeNull()
    } finally { vi.unstubAllGlobals() }
  })

  it('names the signed text and every header a sender needs', async () => {
    await saveSignedWebhook()
    const text = document.querySelector('[role="dialog"]')!.textContent
    for (const part of ['<new ID>.<Unix seconds>.<raw body>', 'HMAC-SHA256', 'X-UAM-Delivery: <new ID>', 'X-UAM-Timestamp: <Unix seconds>', 'X-UAM-Signature: sha256=<hex>']) expect(text).toContain(part)
  })

  it('shows a refused webhook request on its row', async () => {
    send.mockImplementation(async ({ action }: { action: string }) => action === 'getAutomationSchedules'
      ? { ok: true, data: { schedules: [{ ...schedule, trigger: { kind: 'webhook', allowUnsigned: false }, nextRunMs: 0, lastRunMs: 0, lastResult: '', lastDeliveryMs: Date.UTC(2026, 10, 23, 9, 0), lastDeliveryStatus: 401, lastDeliveryError: 'Invalid webhook signature.' }] } }
      : { ok: true, data: {} })
    await render('')
    expect(host.textContent).toContain('refused: Invalid webhook signature.')
    expect(host.textContent).not.toContain('Next ')
  })

  it('refuses an unsigned webhook that sends to an existing chat and warns about unsigned requests', async () => {
    useAppStore.setState({ sessions: [{ id: 'chat-1', name: 'Parser fix' }] as unknown as ReturnType<typeof useAppStore.getState>['sessions'] })
    act(() => button('New schedule').click())
    setValue(document.querySelector<HTMLInputElement>('[aria-label="Schedule name"]')!, 'Hook to chat')
    setValue(document.querySelector<HTMLTextAreaElement>('[aria-label="Schedule prompt"]')!, 'Check {{body.ref}}.')
    choose('Repeat', 'When its webhook is called')
    choose('Each run', 'Send to an existing chat')
    choose('Chat', 'Parser fix')
    expect((button('Save schedule') as HTMLButtonElement).disabled).toBe(false)
    act(() => document.querySelector<HTMLInputElement>('[aria-label="Accept unsigned requests"]')!.click())
    expect(document.body.textContent).toContain('Anyone who learns this address can start runs with any body.')
    expect(document.body.textContent).toContain('An unsigned webhook cannot send to an existing chat')
    expect((button('Save schedule') as HTMLButtonElement).disabled).toBe(true)
  })
})
