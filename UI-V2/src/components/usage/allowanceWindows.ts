import type { AcpRateLimits, AcpRateLimitWindow } from '../../store/cpp/types'
import type { ProviderAllowance } from '../../services/providerAllowances'
import type { UsageProviderId } from '../../services/usageHistory'
import { CODEX_ENABLED } from '../../config/buildFeatures'
import { CODEX_CLI_PROVIDER_ID } from '../../utils/providerMetadata'
import { allowancePace, type AllowancePace } from './allowancePace'

// How one account snapshot is read. Usage > Limits and the composer both use it, so they name and judge the same windows.

const isValidPercent = (percent: number) => Number.isFinite(percent) && percent >= 0 && percent <= 100

export type WindowRow = { id: string; label: string; meterLabel: string; window: AcpRateLimitWindow | null; pace?: AllowancePace; unknownReset?: boolean; missingLabel?: string; unlimited?: boolean; period?: boolean; bucket?: boolean }

/** Provider windows in display order, each with its pace. Model allowances replace primary/secondary when the provider reports them. */
export function windowRows(provider: UsageProviderId, name: string, allowance: ProviderAllowance | undefined, now: number): WindowRow[] {
  const limits = allowance?.limits ?? undefined
  const modelWindows = allowance?.windows ?? []
  const paced = (row: WindowRow): WindowRow => row.window && isValidPercent(row.window.usedPercent) ? { ...row, pace: allowancePace(row.window, now) } : row
  if (modelWindows.length) return modelWindows.map(window => paced({ id: window.id, label: window.label, meterLabel: `${name} ${window.label} usage`, window, unknownReset: true, bucket: true }))
  // ponytail: plan-name match is an inference; drop it once Codex reports a real secondary window for Pro.
  const noFiveHourCap = CODEX_ENABLED && provider === CODEX_CLI_PROVIDER_ID && !limits?.secondary && /pro/i.test(limits?.planType ?? '')
  const rows: WindowRow[] = (['primary', 'secondary'] as const).map(key => {
    const window = limits?.[key] ?? null
    if (noFiveHourCap && key === 'secondary') return { id: key, label: '5-hour', meterLabel: '', window: null, unlimited: true }
    // A window the provider did not report has no period to name, so it is "Allowance" rather than an invented Primary/Secondary window.
    const declared = key === 'primary' ? allowance?.primaryLabel : allowance?.secondaryLabel
    return paced({ id: key, label: declared || (window ? windowLabel(window.windowDurationMinutes, key) : 'Allowance'), period: !declared && !!window, meterLabel: `${name} ${key} usage`, window, missingLabel: allowance?.status === 'ready' ? 'Not reported by provider' : undefined })
  })
  // With no window reported, one unknown allowance stands in for the pair rather than two identical rows.
  return rows.every(row => !row.window && !row.unlimited && row.label === 'Allowance') ? rows.slice(0, 1) : rows
}

/** The provider's own stop, which holds whatever its windows say. */
export const reportedStop = (limits: AcpRateLimits | null | undefined) => limits?.spendControlReached ? 'spend limit' : limits?.rateLimitReachedType ? 'usage limit' : null
export const validUpdateTime = (limits: AcpRateLimits | null | undefined, now: number) => Boolean(limits && limits.updatedAt > 0 && limits.updatedAt <= now && Number.isFinite(new Date(limits.updatedAt).getTime()))
export const CACHED_AFTER_MS = 300000
/** A cached rather than current snapshot: a failed refresh, a read not settled as ready, no valid time, or 5 minutes old. */
export const snapshotStale = (allowance: ProviderAllowance | undefined, refreshFailed: boolean, now: number) => refreshFailed || allowance?.status !== 'ready' || !validUpdateTime(allowance?.limits, now) || now - allowance!.limits!.updatedAt >= CACHED_AFTER_MS

function windowLabel(minutes: number | null | undefined, key: 'primary' | 'secondary') {
  if (!minutes) return key === 'primary' ? 'Primary' : 'Secondary'
  if (minutes === 10080) return 'Weekly'
  if (minutes === 1440) return 'Daily'
  if (minutes % 1440 === 0) return `${minutes / 1440}-day`
  return `${+(minutes / 60).toFixed(1)}-hour`
}

// Reset times read the same in both places.
export function span(ms: number) {
  const minutes = Math.max(1, Math.round(ms / 60000))
  if (minutes < 60) return `${minutes}m`
  const hours = Math.floor(minutes / 60)
  if (hours < 48) return minutes % 60 ? `${hours}h ${minutes % 60}m` : `${hours}h`
  return `${Math.round(hours / 24)}d`
}
/** How far off an exact moment is, without rounding the last seconds up to a minute. */
export const inSpan = (ms: number) => ms < 60000 ? 'in under 1m' : `in ${span(ms)}`
export const DAY = 86400000
export const WEEK = 7 * DAY
const dayTime = new Intl.DateTimeFormat(undefined, { weekday: 'short', hour: 'numeric', minute: '2-digit' })
const dateTime = new Intl.DateTimeFormat(undefined, { day: 'numeric', month: 'short', hour: 'numeric', minute: '2-digit' })
/** A weekday can only mean the next one within a week; past that, a 30-day reset needs its date. */
export const later = (at: number, now: number) => (at - now < WEEK ? dayTime : dateTime).format(at)
/** A future moment in words: relative within a day, otherwise its weekday or date and time. */
export const moment = (at: number, now: number) => at - now < DAY ? inSpan(at - now) : later(at, now)
