import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { expect, it, vi } from 'vitest'
import { formatTimeoutDuration, restartWithRaisedTimeout, TimeoutStopNotice, type TimeoutRestartOutcome } from './TimeoutStopNotice'
import { sanitizeCppAcpSession } from '../../store/cpp/sanitizers'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

it('explains a timeout stop with its name and value and restarts with one action', async () => {
  const host = document.createElement('div')
  document.body.append(host)
  const root = createRoot(host)
  let finish: (outcome?: TimeoutRestartOutcome) => void = () => {}
  const onRestart = vi.fn(() => new Promise<TimeoutRestartOutcome | undefined>((resolve) => { finish = resolve }))
  try {
    act(() => root.render(<TimeoutStopNotice timeoutStop={{ label: 'OpenCode request timeout', seconds: 1800 }} onRestart={onRestart} onDismiss={() => {}} />))
    expect(host.textContent).toContain('Turn timed out')
    expect(host.textContent).toContain('OpenCode request timeout (30 min) expired')
    expect(host.textContent).toContain('Nothing was lost')
    const restart = Array.from(host.querySelectorAll('button')).find((button) => button.textContent === 'Restart with +15 min')!
    act(() => restart.click())
    expect(onRestart).toHaveBeenCalledTimes(1)
    expect(restart.disabled).toBe(true)
    await act(async () => { finish({ tone: 'error', message: 'The turn did not restart: refused.' }) })
    const notice = host.querySelector('[role="status"].uam-notice')!
    const alert = host.querySelector('[role="alert"]')!
    expect(alert.textContent).toContain('did not restart')
    expect(notice.contains(alert)).toBe(false)
    // A refused restart can be tried again.
    expect(restart.isConnected).toBe(true)
    expect(restart.disabled).toBe(false)
    restart.focus()
    act(() => restart.click())
    await act(async () => { finish({ tone: 'info', message: 'Timeout raised to 45 min. This turn already produced output, so send a follow-up to continue it.' }) })
    expect(notice.textContent).toContain('Timeout raised to 45 min')
    expect(notice.querySelectorAll('[role="status"], [role="alert"]')).toHaveLength(0)
    // The limit is raised and only a follow-up helps now, so Restart is gone and focus stays in the notice.
    expect(restart.isConnected).toBe(false)
    expect(document.activeElement?.textContent).toContain('Timeout raised to 45 min')
    expect(notice.querySelector('[aria-label="Dismiss timeout notice"]')).not.toBeNull()
  } finally {
    act(() => root.unmount())
    host.remove()
  }
})

it('explains a provider limit UAM does not own without a value or Restart', () => {
  const host = document.createElement('div')
  document.body.append(host)
  const root = createRoot(host)
  try {
    act(() => root.render(<TimeoutStopNotice timeoutStop={{ label: 'An OpenCode provider timeout', seconds: 0 }} onRestart={vi.fn()} onDismiss={() => {}} />))
    expect(host.textContent).toContain('An OpenCode provider timeout expired')
    expect(host.textContent).toContain('provider’s own configuration')
    expect(Array.from(host.querySelectorAll('button')).some((button) => button.textContent === 'Restart with +15 min')).toBe(false)
  } finally {
    act(() => root.unmount())
    host.remove()
  }
})

it('names the tool call when the tool call limit stopped the turn', () => {
  const host = document.createElement('div')
  document.body.append(host)
  const root = createRoot(host)
  try {
    act(() => root.render(<TimeoutStopNotice timeoutStop={{ label: 'Tool call limit', seconds: 7200, kind: 'tool' }} onRestart={vi.fn()} onDismiss={() => {}} />))
    expect(host.textContent).toContain('A tool call exceeded its 2 h limit with no result, so this turn was stopped.')
    expect(host.textContent).toContain('Settings, Goal Loops, Tool call limit.')
    expect(Array.from(host.querySelectorAll('button')).some((button) => button.textContent === 'Restart with +15 min')).toBe(true)
  } finally {
    act(() => root.unmount())
    host.remove()
  }
})

it('formats timeout values and reads the native timeout stop', () => {
  expect(formatTimeoutDuration(900)).toBe('15 min')
  expect(formatTimeoutDuration(3600)).toBe('1 h')
  expect(formatTimeoutDuration(4500)).toBe('1 h 15 min')
  expect(sanitizeCppAcpSession({ timeoutStop: { label: 'Provider turn timeout', seconds: 2700 } })?.timeoutStop).toEqual({ label: 'Provider turn timeout', seconds: 2700 })
  expect(sanitizeCppAcpSession({ timeoutStop: { label: 'Tool call limit', seconds: 7200, kind: 'tool', channel: '', count: 0, example: '' } })?.timeoutStop).toEqual({ label: 'Tool call limit', seconds: 7200, kind: 'tool' })
  expect(sanitizeCppAcpSession({ timeoutStop: null })?.timeoutStop).toBeUndefined()
})

it('puts the previous timeout back when the restart is refused', async () => {
  const saved: number[] = []
  const saveTimeout = async (seconds: number) => { saved.push(seconds); return true }
  const base = { previous: 900, raised: 1800, queued: false, retryable: true, saveTimeout }
  expect(await restartWithRaisedTimeout({ ...base, retry: async () => ({ ok: false, error: 'refused.' }) })).toEqual({ tone: 'error', message: 'The turn did not restart: refused.' })
  expect(saved).toEqual([1800, 900])
  saved.length = 0
  expect(await restartWithRaisedTimeout({ ...base, retry: async () => ({ ok: true }) })).toBeUndefined()
  expect(saved).toEqual([1800])
  saved.length = 0
  expect((await restartWithRaisedTimeout({ ...base, retryable: false, retry: async () => ({ ok: true }) }))?.message).toContain('Timeout raised to 30 min.')
  expect(saved).toEqual([1800])
  expect((await restartWithRaisedTimeout({ ...base, retryable: false, limitName: 'Tool call limit', retry: async () => ({ ok: true }) }))?.message).toContain('Tool call limit raised to 30 min.')
  // A limit stop holds the queue, so nothing is sent until the user resumes it.
  expect((await restartWithRaisedTimeout({ ...base, queued: true, retry: async () => ({ ok: true }) }))?.message).toContain('Queued messages are held')
})
