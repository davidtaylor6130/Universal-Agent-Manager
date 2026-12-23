import { useEffect, useRef, useState } from 'react'
import { useAppStore } from '../../store/useAppStore'
import { Coins, History, Infinity as InfinityIcon } from 'lucide-react'
import type { AcpRateLimits } from '../../store/cpp/types'
import { Tooltip, UsageGauge } from '../ui'
import { providerShortName } from '../../utils/providerMetadata'
import { formatCreditBalance } from '../../utils/providerAllowanceFormatting'
import { useProviderAllowances } from '../../hooks/useProviderAllowances'
import { preloadProviderAllowances, type ProviderAllowance } from '../../services/providerAllowances'
import { CACHED_AFTER_MS, moment, reportedStop, snapshotStale, validUpdateTime, windowRows } from '../usage/allowanceWindows'

type Props = {
  providerId: string
  executionHostId: string
  /** A turn is running. Its end is when the allowance has moved, so the account is checked again then. */
  processing: boolean
  /** What the chat's own session reported; only shown for a chat on another computer, whose account UAM does not read. */
  sourceProviderId: string | undefined
  rateLimits?: AcpRateLimits | null
  running: boolean
  nowMs?: number
}

/** Model allowances listed in the tooltip, most used first; Usage has the rest. */
const MAX_MODEL_ROWS = 4
const validPercent = (value: unknown): value is number => typeof value === 'number' && Number.isFinite(value) && value >= 0 && value <= 100
/** The reset in the same short words as Limits. */
const resetLabel = (seconds: number | null, now: number) => !(typeof seconds === 'number' && Number.isFinite(seconds) && seconds > 0 && Number.isFinite(new Date(seconds * 1000).getTime())) ? 'Reset time unavailable'
  : seconds * 1000 > now ? `Resets ${moment(seconds * 1000, now)}` : 'Reset passed'

/** The chat's account allowance, from the same account snapshot as Usage > Limits. Token counts are a separate source. */
export function ProviderAllowanceIndicator({ providerId, executionHostId, processing, sourceProviderId, rateLimits, running, nowMs }: Props) {
  const [interactionTime, setInteractionTime] = useState(() => Date.now())
  const currentTime = nowMs ?? Math.max(interactionTime, Date.now())
  const remote = executionHostId !== 'local'
  const account = useProviderAllowances(executionHostId, false)
  const availability = useAppStore(state => state.providerAvailability)
  const wasProcessing = useRef(false)
  const turnEndedAt = useRef(0)
  // Asks for the snapshot, which starts a new read only when it has aged. Turning a provider on or off changes what is read.
  useEffect(() => {
    if (processing) { wasProcessing.current = true; return }
    const turnEnded = wasProcessing.current
    wasProcessing.current = false
    if (turnEnded) turnEndedAt.current = Date.now()
    if (!remote) void preloadProviderAllowances(executionHostId, false, turnEnded ? providerId : undefined)
  }, [remote, processing, executionHostId, providerId, availability])
  const check = () => {
    setInteractionTime(Date.now())
    if (!remote) void preloadProviderAllowances(executionHostId)
  }
  const name = providerShortName(undefined, providerId)
  const reported: ProviderAllowance | undefined = rateLimits && sourceProviderId === providerId ? { providerId, scope: 'session', status: 'ready', error: '', limits: rateLimits } : undefined
  const allowance = remote ? reported : account.data?.providers.find(row => row.providerId === providerId)
  const limits = allowance?.limits
  const reading = !remote && !limits && !account.error && (account.loading || allowance?.status === 'loading')
  const rows = limits ? windowRows(providerId, name, allowance, currentTime).filter(row => row.window || row.unlimited) : []
  const remaining = rows.flatMap(row => row.pace ? [100 - row.window!.usedPercent] : [])
  if (limits?.individualLimit && validPercent(limits.individualLimit.remainingPercent)) remaining.push(limits.individualLimit.remainingPercent)
  const timestampValid = validUpdateTime(limits, currentTime)
  const age = timestampValid ? currentTime - limits!.updatedAt : 0
  const ageMinutes = Math.floor(age / 60_000)
  const resets = [...rows.map(row => row.window?.resetsAt), limits?.individualLimit?.resetsAt].filter((at): at is number => typeof at === 'number' && Number.isFinite(at) && at > 0)
  const resetPassed = resets.some(at => at * 1000 <= currentTime)
  // A stop has no reset of its own, so it lapses with the provider's windows, as in Limits.
  const stop = reportedStop(limits)
  if (stop === 'spend limit' || (stop && !resetPassed)) remaining.push(0)
  const cached = snapshotStale(allowance, !remote && Boolean(account.error), currentTime) || resetPassed || (remote && !running)
  // Redraws once when the snapshot ages or a window resets, so an idle chat never shows an old value as current. A turn
  // that ended after the snapshot was read gets its one read then; with no new turn nothing more is asked for.
  const updatedAt = timestampValid ? limits!.updatedAt : 0
  const nextChange = Math.min(...[updatedAt ? updatedAt + CACHED_AFTER_MS : 0, ...resets.map(at => at * 1000)].filter(at => at > currentTime))
  useEffect(() => {
    // Longer delays overflow a browser timer and would fire at once.
    if (!(nextChange - Date.now() < 86_400_000)) return
    const timer = setTimeout(() => {
      setInteractionTime(Date.now())
      if (!remote && updatedAt && turnEndedAt.current > updatedAt && Date.now() - updatedAt >= CACHED_AFTER_MS) void preloadProviderAllowances(executionHostId)
    }, Math.max(0, nextChange - Date.now()))
    return () => clearTimeout(timer)
  }, [nextChange, updatedAt, remote, executionHostId])
  const percent = remaining.length ? Math.floor(Math.min(...remaining)) : null
  const creditOnly = limits?.credits?.unlimited ? 'Unlimited' : limits?.credits?.hasCredits ? 'Credits available' : null
  const value = percent === null ? creditOnly : `${percent}% remaining`
  const label = timestampValid && value ? `${cached ? 'Cached ' : ''}${value}` : reading ? 'Reading' : 'Unavailable'
  // The gauge needle shows the most-used window; unknown, unavailable and credit-only (including unlimited) stay neutral.
  const known = timestampValid && value !== null
  const usedPercent = percent === null || !known ? null : 100 - percent
  // Visible, non-colour cues for states the label carries: a history mark for cached snapshots and the credit kind for credit-only.
  const cachedMark = known && cached
  const creditMark = !known || percent !== null ? null : limits?.credits?.unlimited ? 'unlimited' : 'credits'
  const modelRows = rows.some(row => row.bucket)
  const listed = modelRows ? [...rows].sort((a, b) => b.window!.usedPercent - a.window!.usedPercent).slice(0, MAX_MODEL_ROWS) : rows
  // Refresh lives in Usage, and is the only way to answer a permission prompt.
  const failure = remote ? '' : account.error || (allowance?.status === 'error' && allowance.error ? `${allowance.error} Refresh allowances is in Usage, under Limits.` : allowance?.error)
  const detail = limits ? <div className="flex flex-col gap-1">
    <span>{name} account allowance{remote ? ', reported by this chat' : ''}</span>
    {remote && <span>{running ? 'Live' : 'Last checked'}</span>}
    <span>{timestampValid ? ageMinutes ? `Updated ${ageMinutes} min ago${age >= CACHED_AFTER_MS ? ' (stale)' : ''}` : 'Updated just now' : 'Update time unavailable'}</span>
    {failure && <span>{failure}</span>}
    {resetPassed && <span>Reset time passed; awaiting a new snapshot</span>}
    {listed.map(row => <span key={row.id}>{row.label}: {row.unlimited ? 'Unlimited' : <>{row.pace ? `${Math.floor(100 - row.window!.usedPercent)}% remaining` : 'Usage unavailable'}. <span className="whitespace-nowrap">{resetLabel(row.window!.resetsAt, currentTime)}</span></>}</span>)}
    {rows.length > listed.length && <span>{rows.length - listed.length} more in Usage</span>}
    {limits.credits && <span title={limits.credits.balance ?? undefined}>{limits.credits.unlimited ? 'Unlimited credits' : limits.credits.hasCredits ? `Credits: ${limits.credits.balance === null ? 'balance unavailable' : formatCreditBalance(limits.credits.balance)}` : 'No credits available'}</span>}
    {limits.individualLimit && <span>Spend limit: {limits.individualLimit.used} of {limits.individualLimit.limit}. <span className="whitespace-nowrap">{resetLabel(limits.individualLimit.resetsAt, currentTime)}</span></span>}
    {stop && <span>{stop === 'spend limit' ? 'Spend' : 'Usage'} limit reached</span>}
    {limits.planType && <span>Plan: {limits.planType}</span>}
  </div> : <span>{reading ? `Reading the ${name} account allowance.`
    : remote ? `${name} has not reported an account allowance for this chat. UAM reads accounts on this computer only.`
      : failure || `${name} did not report an account allowance.`}</span>
  return <Tooltip label={detail}>
    {/* ui: raw button kept — inline meter-plus-label trigger, neither icon-only nor a button or row shape any primitive covers */}
    <button type="button" onFocus={check} onMouseEnter={check} aria-label={`Account allowance: ${label}`} data-cached={cachedMark || undefined} data-credit={creditMark ?? undefined} className="uam-composer-action inline-flex h-[26px] shrink-0 items-center gap-1 px-1.5" style={{ color: 'var(--text-2)', border: '1px solid transparent', borderRadius: 'var(--r-sm)', background: 'transparent' }}>
      <UsageGauge usedPercent={usedPercent} decorative />
      {cachedMark && <History size={12} aria-hidden />}
      {creditMark === 'unlimited' && <InfinityIcon size={12} aria-hidden />}
      {creditMark === 'credits' && <Coins size={12} aria-hidden />}
    </button>
  </Tooltip>
}
