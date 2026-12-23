import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { GettingStartedGuide } from './GettingStartedGuide'
import { useAppStore } from '../../store/useAppStore'
import { APP_FAILURE_EVENT } from '../../utils/appFailure'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
let host: HTMLDivElement
let root: ReturnType<typeof createRoot>
let actions: string[]
const dialog = () => document.body.querySelector<HTMLElement>('.uam-overlay:not([data-state="closed"]) [role="dialog"]')
const button = (label: string) => Array.from(document.body.querySelectorAll<HTMLButtonElement>('button')).find((item) => item.textContent === label || item.getAttribute('aria-label') === label)!
const click = (label: string) => act(async () => button(label).click())

describe('getting started guide', () => {
  beforeEach(() => {
    actions = []
    window.cefQuery = ({ request, onSuccess }) => { actions.push(JSON.parse(request).action); onSuccess('{}') }
    useAppStore.setState({ gettingStartedPending: true, gettingStartedView: 'auto', isSettingsOpen: false, requestedSettingsSection: null })
    host = document.body.appendChild(document.createElement('div'))
    root = createRoot(host)
    act(() => root.render(<GettingStartedGuide />))
  })
  afterEach(() => {
    act(() => root.unmount())
    host.remove()
    delete window.cefQuery
    useAppStore.setState({ gettingStartedPending: false, gettingStartedView: 'auto', isSettingsOpen: false, requestedSettingsSection: null })
  })

  it('starts with the setup links, then explains settings and saved Codex rules', () => {
    const text = dialog()!.textContent!
    expect(text).toContain('Those come first, and UAM does not edit them.')
    expect(Array.from(dialog()!.querySelectorAll('h3')).map((heading) => heading.textContent)).toEqual(['Set up', 'Your settings', 'Permissions'])
    expect(text).toContain('fills the gaps')
    expect(text).toContain('Codex can run commands you already allowed.')
    expect(text).toContain('without asking, even in a chat that should only read')
    expect(text).toContain('Settings › About')
  })

  it.each(['Got it', 'Close getting started', 'Escape'])('is skipped for good with %s and opens again on request', async (how) => {
    if (how === 'Escape') act(() => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
    else await click(how)
    expect(dialog()).toBeNull()
    expect(actions).toEqual(['dismissGettingStarted'])
    // A state push that still carries the old value must not bring it back in this window.
    act(() => useAppStore.setState({ gettingStartedPending: true }))
    expect(dialog()).toBeNull()

    act(() => useAppStore.setState({ gettingStartedPending: false }))
    act(() => useAppStore.getState().openGettingStarted())
    expect(dialog()).not.toBeNull()
    await click('Got it')
    expect(dialog()).toBeNull()
    expect(actions).toEqual(['dismissGettingStarted'])
  })

  it('stays away when it is not a first run', () => {
    act(() => useAppStore.setState({ gettingStartedPending: false }))
    expect(dialog()).toBeNull()
  })

  it.each([
    ['Open Agents', 'agents'],
    ['Open Providers', 'provider-summary'],
    ['Open Permission rules', 'permission-rules'],
    ['Open Central setup', 'central-configuration'],
    ['Learn more', 'permission-rules'],
  ])('%s closes the guide and opens that Settings page', async (label, section) => {
    await click(label)
    expect(dialog()).toBeNull()
    expect(actions).toEqual(['dismissGettingStarted'])
    expect(useAppStore.getState()).toMatchObject({ isSettingsOpen: true, requestedSettingsSection: section })
  })

  it('stays closed and says so when closing it could not be saved', async () => {
    window.cefQuery = ({ onFailure }) => onFailure(500, 'Disk full')
    const failed = vi.fn()
    window.addEventListener(APP_FAILURE_EVENT, failed)
    await click('Got it')
    window.removeEventListener(APP_FAILURE_EVENT, failed)
    expect(dialog()).toBeNull()
    expect(failed).toHaveBeenCalledTimes(1)
  })
})
