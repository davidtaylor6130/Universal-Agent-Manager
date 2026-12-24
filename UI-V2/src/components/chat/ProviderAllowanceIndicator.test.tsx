import { act, type ComponentProps } from 'react'
import { createRoot } from 'react-dom/client'
import { afterAll, afterEach, beforeAll, beforeEach, describe, expect, it, vi } from 'vitest'
import type { AcpRateLimits } from '../../store/cpp/types'
import { useAppStore } from '../../store/useAppStore'
import { ProviderAllowanceIndicator as Indicator } from './ProviderAllowanceIndicator'
import { clearProviderAllowanceCache, type ProviderAllowance } from '../../services/providerAllowances'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
const now = 1_700_000_000_000
const limits: AcpRateLimits = {
  updatedAt: now - 60_000, limitId: 'codex', limitName: 'Codex',
  primary: { usedPercent: 25, resetsAt: now / 1000 + 3600, windowDurationMinutes: 300 },
  secondary: { usedPercent: 80, resetsAt: now / 1000 + 7200, windowDurationMinutes: 10080 },
  credits: { hasCredits: true, unlimited: false, balance: '4.50' }, individualLimit: null,
  spendControlReached: null, planType: 'plus', rateLimitReachedType: '',
}

type Props = ComponentProps<typeof Indicator>
/** A chat on another computer, where the session's own report is the only source, unless a case says otherwise. */
const ProviderAllowanceIndicator = (props: Omit<Props, 'executionHostId' | 'processing'> & Partial<Props>) => <Indicator executionHostId="lab" processing={false} {...props} />

function render(props: Parameters<typeof ProviderAllowanceIndicator>[0]) {
  const host = document.createElement('div')
  document.body.appendChild(host)
  const root = createRoot(host)
  act(() => root.render(<ProviderAllowanceIndicator {...props} />))
  return { host, root, close: () => { act(() => root.unmount()); host.remove() } }
}

const accessibleName = (view: { host: HTMLElement }) => view.host.querySelector('button')?.getAttribute('aria-label') ?? ''

describe('ProviderAllowanceIndicator', () => {
  beforeAll(() => vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} }))
  afterAll(() => vi.unstubAllGlobals())
  it('formats provider credit balances without dropping the exact source value', async () => {
    const raw = '41049.6267850000'
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: { ...limits, credits: { hasCredits: true, unlimited: false, balance: raw } }, running: true, nowMs: now })
    try {
      await act(async () => view.host.querySelector('button')!.focus())
      expect(document.querySelector('[role="tooltip"]')?.textContent).toContain('Credits: 41,049.63')
      expect(document.querySelector(`[title="${raw}"]`)?.textContent).toBe('Credits: 41,049.63')
    } finally { view.close() }
  })
  it('shows the limiting native window and source/reset details on keyboard focus', async () => {
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: limits, running: true, nowMs: now })
    try {
      expect(accessibleName(view)).toContain('20% remaining')
      await act(async () => { view.host.querySelector('button')!.focus() })
      const tooltip = document.querySelector('[role="tooltip"]')?.textContent
      expect(tooltip).toContain('Codex account allowance, reported by this chat')
      expect(tooltip).toContain('Updated 1 min ago')
      expect(tooltip).toContain('5-hour: 75% remaining. Resets in 1h')
      expect(tooltip).toContain('Credits: 4.5')
      expect(document.querySelector('[title="4.50"]')?.textContent).toBe('Credits: 4.5')
    } finally { view.close() }
  })

  it('gives reset times in the short words Limits uses', async () => {
    const seconds = now / 1000, hour = 3600
    const short = (at: number, options: Intl.DateTimeFormatOptions) => new Intl.DateTimeFormat(undefined, { ...options, hour: 'numeric', minute: '2-digit' }).format(at * 1000)
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: {
      ...limits,
      primary: { ...limits.primary!, resetsAt: seconds + 70 * hour }, secondary: { ...limits.secondary!, resetsAt: seconds + 216 * hour },
      individualLimit: { used: 75, limit: 100, remainingPercent: 25, resetsAt: seconds - 1 },
    }, running: true, nowMs: now })
    try {
      await act(async () => view.host.querySelector('button')!.focus())
      const tooltip = document.querySelector('[role="tooltip"]')?.textContent
      expect(tooltip).toContain(`Resets ${short(seconds + 70 * hour, { weekday: 'short' })}`)
      expect(tooltip).toContain(`Resets ${short(seconds + 216 * hour, { day: 'numeric', month: 'short' })}`)
      expect(tooltip).toContain('Spend limit: 75 of 100. Reset passed')
    } finally { view.close() }
  })

  it.each([
    { providerId: 'claude-cli', sourceProviderId: 'codex-cli', rateLimits: limits },
    { providerId: 'codex-cli', sourceProviderId: 'claude-cli', rateLimits: limits },
    { providerId: 'codex-cli', sourceProviderId: undefined, rateLimits: limits },
    { providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: null },
  ])('never exposes another provider or missing session quota: $providerId / $sourceProviderId', (props) => {
    const view = render({ ...props, running: true, nowMs: now })
    try {
      expect(view.host.querySelector('button')?.getAttribute('aria-label')).toBe('Account allowance: Unavailable')
      expect(view.host.textContent).not.toContain('%')
    } finally { view.close() }
  })

  it('marks stale and stopped snapshots as cached and rejects invalid update times', async () => {
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: { ...limits, updatedAt: now - 10 * 60_000 }, running: true, nowMs: now })
    try {
      expect(accessibleName(view)).toContain('Cached 20% remaining')
      await act(async () => { view.host.querySelector('button')!.focus() })
      expect(document.querySelector('[role="tooltip"]')?.textContent).toContain('Updated 10 min ago (stale)')
      act(() => view.root.render(<ProviderAllowanceIndicator providerId="codex-cli" sourceProviderId="codex-cli" rateLimits={limits} running={false} nowMs={now} />))
      expect(accessibleName(view)).toContain('Cached 20% remaining')
      for (const updatedAt of [0, Number.NaN, now + 1000]) {
        act(() => view.root.render(<ProviderAllowanceIndicator providerId="codex-cli" sourceProviderId="codex-cli" rateLimits={{ ...limits, updatedAt }} running nowMs={now} />))
        expect(view.host.querySelector('button')?.getAttribute('aria-label')).toBe('Account allowance: Unavailable')
      }
    } finally { view.close() }
  })

  it('updates snapshot freshness on focus without polling and marks passed resets as cached', async () => {
    vi.spyOn(Date, 'now').mockReturnValue(now)
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: limits, running: true })
    try {
      expect(accessibleName(view)).toContain('20% remaining')
      expect(accessibleName(view)).not.toContain('Cached')
      vi.spyOn(Date, 'now').mockReturnValue(now + 10 * 60_000)
      await act(async () => { view.host.querySelector('button')!.focus() })
      expect(accessibleName(view)).toContain('Cached 20% remaining')
      expect(document.querySelector('[role="tooltip"]')?.textContent).toContain('Updated 11 min ago (stale)')
      act(() => view.root.render(<ProviderAllowanceIndicator providerId="codex-cli" sourceProviderId="codex-cli" rateLimits={{ ...limits, primary: { ...limits.primary!, resetsAt: now / 1000 - 1 } }} running nowMs={now} />))
      expect(accessibleName(view)).toContain('Cached 20% remaining')
      expect(document.querySelector('[role="tooltip"]')?.textContent).toContain('Reset time passed; awaiting a new snapshot')
    } finally { view.close(); vi.restoreAllMocks() }
  })

  it('shows zero remaining for a native reached spend limit without inferring it from missing credits', () => {
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: { ...limits, spendControlReached: true }, running: true, nowMs: now })
    try {
      expect(accessibleName(view)).toContain('0% remaining')
      act(() => view.root.render(<ProviderAllowanceIndicator providerId="codex-cli" sourceProviderId="codex-cli" rateLimits={{ ...limits, credits: { hasCredits: false, unlimited: false, balance: null } }} running nowMs={now} />))
      expect(accessibleName(view)).toContain('20% remaining')
    } finally { view.close() }
  })

  it('does not invent quota percentages from credits or invalid usage windows', () => {
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: { ...limits, primary: null, secondary: null }, running: true, nowMs: now })
    try {
      expect(accessibleName(view)).toContain('Credits available')
      expect(view.host.textContent).not.toContain('%')
      act(() => view.root.render(<ProviderAllowanceIndicator providerId="codex-cli" sourceProviderId="codex-cli" rateLimits={{ ...limits, primary: { ...limits.primary!, usedPercent: Number.NaN }, secondary: null, credits: null }} running nowMs={now} />))
      expect(view.host.querySelector('button')?.getAttribute('aria-label')).toBe('Account allowance: Unavailable')
    } finally { view.close() }
  })

  it('marks a passed individual spend reset as cached even without token windows', async () => {
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: {
      ...limits, primary: null, secondary: null, credits: null,
      individualLimit: { used: 75, limit: 100, remainingPercent: 25, resetsAt: now / 1000 - 1 },
    }, running: true, nowMs: now })
    try {
      expect(accessibleName(view)).toContain('Cached 25% remaining')
      await act(async () => view.host.querySelector('button')!.focus())
      expect(document.querySelector('[role="tooltip"]')?.textContent).toContain('Reset time passed; awaiting a new snapshot')
    } finally { view.close() }
  })

  it('shows matching Claude allowance snapshots without relabelling them Codex', async () => {
    const view = render({ providerId: 'claude-cli', sourceProviderId: 'claude-cli', rateLimits: limits, running: true, nowMs: now })
    try {
      expect(accessibleName(view)).toContain('20% remaining')
      await act(async () => view.host.querySelector('button')!.focus())
      expect(document.querySelector('[role="tooltip"]')?.textContent).toContain('Claude account allowance, reported by this chat')
      expect(document.querySelector('[role="tooltip"]')?.textContent).not.toContain('Codex')
    } finally { view.close() }
  })

  it('renders the usage gauge as the only readout, with the needle at the most-used window', () => {
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: limits, running: true, nowMs: now })
    try {
      expect(view.host.textContent).toBe('')
      expect(accessibleName(view)).toBe('Account allowance: 20% remaining')
      // Button children are presentational, so the gauge is decorative and the value lives in the button's name.
      expect(view.host.querySelector('[role="meter"]')).toBeNull()
      expect(view.host.querySelector('[data-usage-gauge]')?.getAttribute('aria-hidden')).toBe('true')
      expect(view.host.querySelector('button')?.className).toContain('uam-composer-action')
      expect(view.host.querySelector('button')?.hasAttribute('data-cached')).toBe(false)
      expect(view.host.querySelector('button')?.hasAttribute('data-credit')).toBe(false)
      expect(view.host.querySelector<SVGGElement>('[data-needle]')?.style.transform).toBe('rotate(54deg)')
      act(() => view.root.render(<ProviderAllowanceIndicator providerId="codex-cli" sourceProviderId="codex-cli" rateLimits={{ ...limits, spendControlReached: true }} running nowMs={now} />))
      expect(view.host.querySelector<SVGGElement>('[data-needle]')?.style.transform).toBe('rotate(90deg)')
    } finally { view.close() }
  })

  it.each([
    ['unavailable', null, null],
    ['unlimited credits only', { ...limits, primary: null, secondary: null, credits: { hasCredits: true, unlimited: true, balance: null } }, 'unlimited'],
    ['credits only', { ...limits, primary: null, secondary: null }, 'credits'],
  ])('shows a neutral gauge without a needle or meter value when allowance is %s', (_name, rateLimits, marker) => {
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits, running: true, nowMs: now })
    try {
      expect(view.host.querySelector('button')?.getAttribute('data-credit')).toBe(marker)
      expect(view.host.querySelectorAll('button svg').length).toBe(marker ? 2 : 1)
      expect(view.host.querySelector('[data-usage-gauge]')?.getAttribute('aria-hidden')).toBe('true')
      expect(view.host.querySelector('[data-needle]')).toBeNull()
      expect(view.host.querySelector('[role="meter"]')).toBeNull()
    } finally { view.close() }
  })

  it('marks cached snapshots, including credit-only ones, with a visible history mark instead of dimming the bands', () => {
    const view = render({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: limits, running: false, nowMs: now })
    try {
      expect(accessibleName(view)).toBe('Account allowance: Cached 20% remaining')
      expect(view.host.querySelector('button')?.getAttribute('data-cached')).toBe('true')
      expect(view.host.querySelectorAll('button svg').length).toBe(2)
      expect(view.host.querySelector('[data-usage-gauge]')?.parentElement?.tagName).toBe('BUTTON')
      act(() => view.root.render(<ProviderAllowanceIndicator providerId="codex-cli" sourceProviderId="codex-cli" rateLimits={{ ...limits, primary: null, secondary: null }} running={false} nowMs={now} />))
      expect(accessibleName(view)).toBe('Account allowance: Cached Credits available')
      expect(view.host.querySelector('button')?.getAttribute('data-cached')).toBe('true')
      expect(view.host.querySelector('button')?.getAttribute('data-credit')).toBe('credits')
      expect(view.host.querySelectorAll('button svg').length).toBe(3)
    } finally { view.close() }
  })
})

describe('ProviderAllowanceIndicator on this computer', () => {
  const account = (row: Partial<ProviderAllowance> & { providerId: string }, refreshing = false) => ({ executionHostId: 'local', refreshing, providers: [{ scope: 'account', status: 'ready', error: '', limits: null, ...row }] })
  let answer: unknown
  let reads: Array<{ turnFinishedProviderId?: string }> = []
  beforeAll(() => vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} }))
  afterAll(() => vi.unstubAllGlobals())
  beforeEach(() => {
    clearProviderAllowanceCache()
    reads = []
    window.cefQuery = ({ request, onSuccess }) => { reads.push(JSON.parse(request).payload); onSuccess(JSON.stringify(answer)) }
  })
  afterEach(() => { delete window.cefQuery; vi.useRealTimers() })
  const local = async (props: Partial<Props>) => {
    const view = render({ providerId: 'copilot-cli', sourceProviderId: 'copilot-cli', running: true, nowMs: now, executionHostId: 'local', ...props } as Props)
    await act(async () => {})
    return view
  }
  const tooltip = async (view: { host: HTMLElement }) => {
    await act(async () => view.host.querySelector('button')!.focus())
    return document.querySelector('[role="tooltip"]')?.textContent ?? ''
  }

  it('shows the Copilot account quota although the chat session reports none', async () => {
    answer = account({ providerId: 'copilot-cli', primaryLabel: 'Premium requests allowance', limits: { ...limits, primary: { usedPercent: 37.5, resetsAt: now / 1000 + 3600, windowDurationMinutes: null }, secondary: null, credits: null } })
    const view = await local({ rateLimits: null })
    try {
      expect(accessibleName(view)).toBe('Account allowance: 62% remaining')
      expect(view.host.querySelector('[data-needle]')).not.toBeNull()
      expect(await tooltip(view)).toContain('Premium requests allowance: 62% remaining')
    } finally { view.close() }
  })

  it('shows the account snapshot instead of a different session report, running or not', async () => {
    answer = account({ providerId: 'codex-cli', limits })
    const view = await local({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: { ...limits, primary: { ...limits.primary!, usedPercent: 1 }, secondary: null }, running: false })
    try { expect(accessibleName(view)).toBe('Account allowance: 20% remaining') } finally { view.close() }
  })

  it('says why an account cannot be read rather than showing the session report', async () => {
    answer = account({ providerId: 'codex-cli', status: 'error', error: 'Sign in again to read account allowances.' })
    const view = await local({ providerId: 'codex-cli', sourceProviderId: 'codex-cli', rateLimits: limits })
    try {
      expect(accessibleName(view)).toBe('Account allowance: Unavailable')
      expect(await tooltip(view)).toBe('Sign in again to read account allowances. Refresh allowances is in Usage, under Limits.')
    } finally { view.close() }
  })

  it('keeps known values as cached after a failed read', async () => {
    answer = account({ providerId: 'codex-cli', status: 'error', error: 'Timed out.', limits })
    const view = await local({ providerId: 'codex-cli', sourceProviderId: 'codex-cli' })
    try {
      expect(accessibleName(view)).toBe('Account allowance: Cached 20% remaining')
      expect(await tooltip(view)).toContain('Timed out.')
    } finally { view.close() }
  })

  it('lists the most used model allowances and points to Usage for the rest', async () => {
    const windows = [5, 72, 12, 48, 1].map((usedPercent, index) => ({ id: `m${index}`, label: `Model ${index}`, usedPercent, resetsAt: null, windowDurationMinutes: null }))
    answer = account({ providerId: 'antigravity-cli', windows, limits: { ...limits, primary: null, secondary: null, credits: null } })
    const view = await local({ providerId: 'antigravity-cli', sourceProviderId: undefined })
    try {
      expect(accessibleName(view)).toBe('Account allowance: 28% remaining')
      const text = await tooltip(view)
      expect(text.indexOf('Model 1: 28%')).toBeLessThan(text.indexOf('Model 3: 52%'))
      expect(text).not.toContain('Model 4')
      expect(text).toContain('1 more in Usage')
    } finally { view.close() }
  })

  it('follows a running read until it settles, then asks again only when a turn ends or on focus', async () => {
    vi.useFakeTimers(); vi.setSystemTime(now)
    answer = account({ providerId: 'copilot-cli', status: 'loading' }, true)
    const view = await local({})
    try {
      expect(accessibleName(view)).toBe('Account allowance: Reading')
      answer = account({ providerId: 'copilot-cli', limits })
      await act(async () => vi.advanceTimersByTimeAsync(1000))
      expect(accessibleName(view)).toBe('Account allowance: 20% remaining')
      const settled = reads.length
      await act(async () => vi.advanceTimersByTimeAsync(3_600_000))
      expect(reads).toHaveLength(settled)
      const props = { providerId: 'copilot-cli', sourceProviderId: 'copilot-cli', running: true, nowMs: now, executionHostId: 'local' }
      await act(async () => view.root.render(<ProviderAllowanceIndicator {...props} processing />))
      expect(reads).toHaveLength(settled)
      await act(async () => view.root.render(<ProviderAllowanceIndicator {...props} processing={false} />))
      expect(reads).toHaveLength(settled + 1)
      expect(reads[settled].turnFinishedProviderId).toBe('copilot-cli')
      expect(reads[0].turnFinishedProviderId).toBeUndefined()
      await act(async () => view.host.querySelector('button')!.focus())
      expect(reads).toHaveLength(settled + 2)
    } finally { view.close() }
  })

  it('stops saying Reading and gives the reason when following a read fails', async () => {
    vi.useFakeTimers(); vi.setSystemTime(now)
    answer = account({ providerId: 'copilot-cli', status: 'loading' }, true)
    const view = await local({})
    try {
      window.cefQuery = ({ onFailure }) => onFailure(503, 'Account service temporarily unavailable')
      await act(async () => vi.advanceTimersByTimeAsync(1000))
      expect(accessibleName(view)).toBe('Account allowance: Unavailable')
      expect(await tooltip(view)).toBe('Account service temporarily unavailable')
    } finally { view.close() }
  })

  it('asks again when a provider is turned on or off', async () => {
    answer = account({ providerId: 'copilot-cli', status: 'unavailable', error: 'Off.' })
    const view = await local({})
    const previous = useAppStore.getState().providerAvailability
    try {
      answer = account({ providerId: 'copilot-cli', limits })
      await act(async () => useAppStore.setState({ providerAvailability: [{ providerId: 'copilot-cli', executionHostId: 'local', enabled: true }] }))
      expect(accessibleName(view)).toBe('Account allowance: 20% remaining')
    } finally { view.close(); useAppStore.setState({ providerAvailability: previous }) }
  })

  it('marks an untouched snapshot as cached at 5 minutes and reads once more only if a turn ended since', async () => {
    vi.useFakeTimers(); vi.setSystemTime(now)
    answer = account({ providerId: 'copilot-cli', limits: { ...limits, updatedAt: now } })
    const view = await local({ nowMs: undefined })
    const props = { providerId: 'copilot-cli', sourceProviderId: 'copilot-cli', running: true, executionHostId: 'local' }
    try {
      const idle = reads.length
      await act(async () => vi.advanceTimersByTimeAsync(299_999))
      expect(accessibleName(view)).toBe('Account allowance: 20% remaining')
      await act(async () => vi.advanceTimersByTimeAsync(1))
      expect(accessibleName(view)).toBe('Account allowance: Cached 20% remaining')
      expect(reads).toHaveLength(idle)
      answer = account({ providerId: 'copilot-cli', limits: { ...limits, updatedAt: Date.now() } })
      await act(async () => view.root.render(<ProviderAllowanceIndicator {...props} processing />))
      await act(async () => view.root.render(<ProviderAllowanceIndicator {...props} processing={false} />))
      await act(async () => vi.advanceTimersByTimeAsync(1000))
      await act(async () => view.root.render(<ProviderAllowanceIndicator {...props} processing />))
      await act(async () => view.root.render(<ProviderAllowanceIndicator {...props} processing={false} />))
      const ended = reads.length
      await act(async () => vi.advanceTimersByTimeAsync(300_000))
      expect(reads).toHaveLength(ended + 1)
      await act(async () => vi.advanceTimersByTimeAsync(1_000_000))
      expect(reads).toHaveLength(ended + 1)
    } finally { view.close() }
    expect(vi.getTimerCount()).toBe(0)
  })

  it('shows a reached usage limit as nothing remaining, as Limits does', async () => {
    answer = account({ providerId: 'codex-cli', limits: { ...limits, rateLimitReachedType: 'primary' } })
    const view = await local({ providerId: 'codex-cli', sourceProviderId: 'codex-cli' })
    try {
      expect(accessibleName(view)).toBe('Account allowance: 0% remaining')
      expect(await tooltip(view)).toContain('Usage limit reached')
    } finally { view.close() }
  })
})
