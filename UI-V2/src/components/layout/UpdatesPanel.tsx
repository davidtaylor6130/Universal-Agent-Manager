import { ArrowUpCircle, ArrowUpRight, Check, CheckCircle2, CircleAlert, Download, Loader2, RefreshCw, RotateCcw, TriangleAlert, X } from 'lucide-react'
import { useEffect, useMemo, useRef, useState } from 'react'
import type { UpdateMonitor } from '../../hooks/useUpdateMonitor'
import { ProviderLogo } from '../shared/ProviderLogo'
import { CopyTextButton } from '../chat/StatusHelpers'
import { Button, ConfirmDialog, IconButton, ProgressFill, cx } from '../ui'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { Notice } from '../ui/Notice'
import { REMOTE_HELPER_BUSY_CODE, RemoteHelperBusyDialog, type RemoteHelperBusyChoice } from '../shared/RemoteHelperBusyDialog'
import { OwnInstallerDialog } from '../shared/OwnInstallerDialog'
import { cliFromOwnInstaller } from '../../utils/providerMetadata'
import { useAppStore } from '../../store/useAppStore'
import { useHostLoadInterest } from '../../hooks/useHostLoadInterest'
import { HostName, HostUse, updateHostId } from './HostName'
import { useRowLeave } from './useRowLeave'
import './panels.css'

// The build define is used directly here: this chunk imports buildFeatures through a chunk cycle, which stops
// the bundler from folding the imported constant and would ship the SSH helper branches.

type UpdateItem = UpdateMonitor['updates'][number]
type ProviderUpdate = UpdateItem & { providerId: string }
type RowOutcome = { tone: 'error' | 'success'; output?: string }
type UpdateResult = UpdateMonitor['providerUpdateResults'][number]

const FAILURE_MS = 15_000
const SUCCESS_MS = 1_500
// Module-level so a remounted panel does not re-alert the same persisting monitor error.
let reportedMonitorError = ''

/** One provider on one computer; it has at most one latest install result. */
const ownerKey = (item: { providerId?: string; executionHostId?: string }) => JSON.stringify([item.executionHostId || '', item.providerId])
/** One offered version step, so a finished update never hides a later one for the same provider. */
const offerKey = (update: UpdateItem) => JSON.stringify([update.id, update.currentVersion, update.latestVersion])

export function UpdatesPanel({ monitor, onClose, closing = false }: { monitor: UpdateMonitor; onClose: () => void; closing?: boolean }) {
  const [installError, setInstallError] = useState('')
  const [checkError, setCheckError] = useState('')
  const [outcomes, setOutcomes] = useState<Record<string, RowOutcome>>({})
  const [doneOffers, setDoneOffers] = useState<ReadonlySet<string>>(() => new Set())
  // Failed results with no matching update row: they stay until dismissed.
  const [orphans, setOrphans] = useState<{ key: string; result: UpdateResult }[]>([])
  const [blockedUpdate, setBlockedUpdate] = useState<UpdateItem | null>(null)
  // The blocked update was confirmed to run the CLI's own update command.
  const [blockedOwnUpdater, setBlockedOwnUpdater] = useState(false)
  // CLIs npm does not list wait in turn for the user's answer; nothing runs for them before it.
  const [ownInstallerUpdates, setOwnInstallerUpdates] = useState<UpdateItem[]>([])
  // A helper update refused by work on its host waits here for Stop and update or Later.
  // Busy-host choices wait in turn, so Update everything asks about each held-back helper.
  const [busyHelpers, setBusyHelpers] = useState<(RemoteHelperBusyChoice & { update: UpdateItem })[]>([])
  const busyHelper = busyHelpers[0] ?? null
  // Installs outlive the panel: once it is closed, failures still alert but no row or choice is left to update.
  const mounted = useRef(false)
  const pendingInstalls = useRef(new Set<string>())
  const [pendingInstallIds, setPendingInstallIds] = useState<Set<string>>(() => new Set())
  const timers = useRef(new Map<string, number>())
  // The latest handled result of each provider; null until the first snapshot.
  const seenResults = useRef<Map<string, string> | null>(null)
  const rowVersions = useRef(new Map<string, string>())
  const rows = useRowLeave()
  useEffect(() => {
    mounted.current = true
    return () => {
      mounted.current = false
      timers.current.forEach((timer) => window.clearTimeout(timer))
    }
  }, [])

  const checkFailure = monitor.error || checkError
  // Update check and install failures go to the shared alert path; the panel's Check again and update buttons are the retry.
  // The monitor's error persists across panel mounts; alert once per distinct error, not on every remount.
  useEffect(() => {
    if (!monitor.error) { reportedMonitorError = ''; return }
    if (monitor.error === reportedMonitorError) return
    reportedMonitorError = monitor.error
    reportAppFailure('Update check failed', monitor.error)
  }, [monitor.error])
  useEffect(() => {
    if (!checkError) return
    reportAppFailure('Update check failed', checkError)
    setCheckError('')
  }, [checkError])
  useEffect(() => {
    if (!installError) return
    reportAppFailure('Update failed', installError)
    setInstallError('')
  }, [installError])
  const visibleUpdates = monitor.updates.filter((update) => !doneOffers.has(offerKey(update)))
  const installableUpdates = visibleUpdates.filter((update) => (__UAM_FEATURE_SSH__ && update.remoteHostId) || (update.providerId && update.installable))
  // One group per computer: this one first, then the others in their Settings order. What UAM itself runs there comes before the CLIs.
  const executionHosts = useAppStore((state) => state.executionHosts)
  const computers = [...new Set(['local', ...executionHosts.map((host) => host.id), ...visibleUpdates.map(updateHostId)])].flatMap((hostId) => {
    const items = visibleUpdates.filter((update) => updateHostId(update) === hostId)
    return items.length ? [{ hostId, items: [...items.filter((update) => !update.providerId), ...items.filter((update) => update.providerId)] }] : []
  })
  const { updatingHostIds } = monitor
  const everythingUpdating = updatingHostIds.length > 0 && installableUpdates.every((update) => updatingHostIds.includes(updateHostId(update)))
  useHostLoadInterest(__UAM_FEATURE_SSH__ && computers.some(({ hostId }) => hostId !== 'local'))
  const checked = monitor.lastCheckedAt ? new Date(monitor.lastCheckedAt) : null
  const checkedTime = checked && !Number.isNaN(checked.getTime()) ? checked.toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' }) : ''

  const findState = (update: UpdateItem) => monitor.providerStates.find((state) => state.providerId === update.providerId && (state.executionHostId || '') === (update.executionHostId || ''))
  const ownInstallerUpdate = ownInstallerUpdates[0]
  const ownInstallerState = ownInstallerUpdate && findState(ownInstallerUpdate)
  const ownInstallerChoice = useMemo(() => ownInstallerUpdate ? {
    name: ownInstallerUpdate.shortName || ownInstallerUpdate.name,
    version: ownInstallerUpdate.currentVersion,
    hostName: ownInstallerUpdate.executionHostId ? ownInstallerState?.executionHostName || ownInstallerUpdate.executionHostId : undefined,
    command: ownInstallerState?.ownUpdateCommand,
  } : null, [ownInstallerUpdate, ownInstallerState?.executionHostName, ownInstallerState?.ownUpdateCommand])
  const findUpdate = (result: UpdateResult) => monitor.updates.find((update) => update.providerId === result.providerId && (update.executionHostId || '') === (result.executionHostId || ''))

  // Row outcome: a failed install tints the row for FAILURE_MS, then the row is normal and retryable again.
  const clearOutcome = (id: string) => {
    window.clearTimeout(timers.current.get(id))
    timers.current.delete(id)
    setOutcomes((current) => {
      if (!(id in current)) return current
      const next = { ...current }
      delete next[id]
      return next
    })
  }
  const settleAfter = (id: string, ms: number, run: () => void) => {
    window.clearTimeout(timers.current.get(id))
    timers.current.set(id, window.setTimeout(() => { timers.current.delete(id); run() }, ms))
  }
  const markFailed = (update: UpdateItem, reason: string, output?: string) => {
    setOutcomes((current) => ({ ...current, [update.id]: { tone: 'error', output: output || reason } }))
    settleAfter(update.id, FAILURE_MS, () => clearOutcome(update.id))
  }
  const failRow = (update: UpdateItem, reason: string, output?: string) => {
    reportAppFailure(`${update.name} update failed`, reason)
    if (mounted.current) markFailed(update, reason, output)
  }

  // Provider results arrive asynchronously from the monitor: a new result drives its row (the first snapshot is history, not a new event).
  useEffect(() => {
    const initial = seenResults.current === null
    const seen = seenResults.current ?? new Map<string, string>()
    seenResults.current = seen
    for (const result of monitor.providerUpdateResults) {
      const key = ownerKey(result)
      // A version check rewrites the message or hides the result for a while; only a new attempt or outcome is an event.
      const outcome = `${result.attempt}:${result.status}`
      if (seen.get(key) === outcome) continue
      seen.set(key, outcome)
      const update = findUpdate(result)
      // Failures from before mount still count; successes from before mount are history. The monitor raised the alert.
      if (result.status === 'failed') {
        if (update) markFailed(update, result.message, result.output)
        else setOrphans((current) => [...current.filter((orphan) => orphan.key !== key), { key, result }])
        continue
      }
      if (initial || !update) continue
      // The install moved this row to its new version already; what it offers now is a further update.
      if ((rowVersions.current.get(update.id) ?? update.currentVersion) !== update.currentVersion) { clearOutcome(update.id); continue }
      setOutcomes((current) => ({ ...current, [update.id]: { tone: 'success' } }))
      settleAfter(update.id, SUCCESS_MS, () => rows.leave([update.id], () => {
        setDoneOffers((current) => new Set(current).add(offerKey(update)))
        clearOutcome(update.id)
      }))
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [monitor.providerUpdateResults])
  // After the effect above, which compares each row with the version it showed before.
  useEffect(() => { rowVersions.current = new Map(monitor.updates.map((update) => [update.id, update.currentVersion])) }, [monitor.updates])

  const askOwnInstaller = (asked: UpdateItem[]) => setOwnInstallerUpdates((queued) => [...queued.filter((entry) => !asked.some((update) => update.id === entry.id)), ...asked])

  async function installProvider(update: UpdateItem, useOwnUpdater = false) {
    if (pendingInstalls.current.has(update.id) || updatingHostIds.includes(updateHostId(update))) return
    setInstallError('')
    const providerState = findState(update)
    if (!useOwnUpdater && cliFromOwnInstaller(providerState)) { askOwnInstaller([update]); return }
    if (providerState?.blockingChatIds?.length) { setBlockedOwnUpdater(useOwnUpdater); setBlockedUpdate(update); return }
    pendingInstalls.current.add(update.id)
    setPendingInstallIds(new Set(pendingInstalls.current))
    clearOutcome(update.id)
    try {
      const result = await (useOwnUpdater
        ? monitor.requestCliProviderUpdate(update.providerId!, update.latestVersion, update.executionHostId, true)
        : monitor.requestCliProviderUpdate(update.providerId!, update.latestVersion, ...update.executionHostId ? [update.executionHostId] : []))
      if (!result.ok) failRow(update, result.error?.trim() || 'Check its installation and connection, then retry.', result.error)
    } catch {
      failRow(update, 'Check its installation and connection, then retry.')
    } finally {
      pendingInstalls.current.delete(update.id)
      setPendingInstallIds(new Set(pendingInstalls.current))
    }
  }

  // A busy-host refusal offers the choice instead of failing the row; true when it did.
  const offerBusyHelper = (update: UpdateItem, result: { ok: boolean; code?: number; error?: string }) => {
    if (!mounted.current || result.ok || result.code !== REMOTE_HELPER_BUSY_CODE) return false
    const choice = { update, name: update.name, reason: result.error?.trim() ?? '' }
    setBusyHelpers((queued) => [...queued.filter((entry) => entry.update.id !== update.id), choice])
    return true
  }

  async function installHelper(update: UpdateItem, force = false) {
    if (!__UAM_FEATURE_SSH__) return
    setInstallError('')
    clearOutcome(update.id)
    const result = await (force ? monitor.applyRemoteHelperUpdate(update.remoteHostId!, true) : monitor.applyRemoteHelperUpdate(update.remoteHostId!))
    if (!result.ok && (force || !offerBusyHelper(update, result))) failRow(update, result.error?.trim() || 'Check its SSH connection and bundled helper in Remote Hosts.', result.error)
  }

  async function installProviders(updates: ProviderUpdate[], untilFinished: boolean) {
    if (!updates.length) return
    const result = await (untilFinished ? monitor.finishProviderUpdates(updates) : monitor.installProviderUpdates(updates)).catch(() => ({ ok: false, error: '' }))
    if (!result.ok) updates.forEach((update) => failRow(update, result.error?.trim() || 'Check its update status and retry.', result.error?.trim()))
  }

  /** Starts every given update of one computer. Its CLIs finish first: native refuses the SSH helper while one of them updates there. */
  async function installComputer(hostId: string, updates: UpdateItem[]) {
    if (!updates.length || pendingInstalls.current.size > 0) return
    await monitor.updateComputer(hostId, async () => {
      setInstallError('')
      askOwnInstaller(updates.filter((update) => update.providerId && cliFromOwnInstaller(findState(update))))
      const helper = __UAM_FEATURE_SSH__ ? updates.find((update) => update.remoteHostId) : undefined
      await installProviders(
        updates.filter((update): update is ProviderUpdate => Boolean(update.providerId && !(__UAM_FEATURE_SSH__ && update.remoteHostId) && !cliFromOwnInstaller(findState(update)))),
        Boolean(helper),
      )
      if (!helper) return
      // Stop and update would give up on a CLI update that the user is finishing in a terminal, so it is not offered then.
      if ((useAppStore.getState().cliVersionManager.remoteProviders ?? []).some((state) => state.executionHostId === hostId && state.lastInstallStatus === 'awaiting-verification'))
        reportAppNotice(`${helper.name} was not updated: finish the CLI update in the terminal first.`, 'warning')
      else await installHelper(helper)
    })
  }

  const updateRow = (update: UpdateItem) => {
    // The heading above names the computer; labels and alerts keep it in the name.
    const shownName = update.shortName ?? update.name
  const providerState = findState(update)
  const helper = Boolean(__UAM_FEATURE_SSH__ && update.remoteHostId)
  const providerInstallable = !helper && Boolean(update.providerId && update.installable)
  const outcome = outcomes[update.id]
  const succeeded = outcome?.tone === 'success'
  const failed = outcome?.tone === 'error'
  const installing = !failed && !succeeded && (Boolean(providerState?.running) || pendingInstallIds.has(update.id) || (__UAM_FEATURE_SSH__ && helper && monitor.remoteHelperUpdatingIds.includes(update.remoteHostId!)))
  const waiting = providerState?.blockingChatIds?.length ?? 0
  const excerpt = update.releaseNotesExcerpt?.trim()
  const install = __UAM_FEATURE_SSH__ && helper ? () => installHelper(update) : () => installProvider(update)
  const leaving = rows.leaving.has(update.id)
  const dismiss = () => rows.leave([update.id], () => monitor.dismiss(update.id, update.latestVersion))
  const rowClass = cx('uam-update-row flex min-w-0 max-w-full items-center gap-1.5 rounded-lg px-2 py-1.5', failed && 'uam-update-row--error')
  const content = failed ? (
    <>
      <CircleAlert size={14} aria-hidden className="shrink-0" style={{ color: 'var(--error)' }} />
      <span className="min-w-0 flex-1 truncate text-sm font-medium" style={{ color: 'var(--error)' }}>{`${shownName} update failed`}</span>
      {outcome.output && (
        <CopyTextButton size="sm" text={outcome.output ?? ''} label={`Copy ${update.name} update logs`} title="Copy update logs" />
      )}
      <IconButton size="sm" icon={<RotateCcw size={14} />} label={`Retry ${update.name} update to ${update.latestVersion}`} disabled={updatingHostIds.includes(updateHostId(update))} onClick={install} />
      <IconButton size="sm" icon={<X size={14} />} label={`Dismiss ${update.name} ${update.latestVersion}`} onClick={dismiss} />
    </>
  ) : (
    <>
      {succeeded ? <Check size={14} aria-hidden className="shrink-0" style={{ color: 'var(--success)' }} />
        : update.providerId ? <ProviderLogo providerId={update.providerId} size={14} className="shrink-0" /> : <ArrowUpCircle size={14} aria-hidden className="shrink-0" style={{ color: 'var(--text-3)' }} />}
      <div className="grid min-w-0 flex-1">
        <span className="truncate text-sm font-medium" style={{ color: 'var(--text)' }}>{shownName}</span>
        {!succeeded && <span className="truncate font-mono text-xs" title={`${update.currentVersion} → ${update.latestDisplay ?? update.latestVersion}`} style={{ color: 'var(--text-3)' }}>
          {update.currentVersion} <span aria-hidden>→</span> <span data-kind="next" style={{ color: 'var(--accent)' }}>{update.latestDisplay ?? update.latestVersion}</span>
        </span>}
      </div>
      {update.url && !succeeded && (
        <IconButton
          className="shrink-0"
          size="sm"
          icon={<ArrowUpRight size={14} />}
          label={`Release notes for ${update.name} ${update.latestVersion}`}
          tooltip={excerpt && excerpt.length <= 160 ? excerpt : undefined}
          onClick={() => window.open(update.url, '_blank', 'noopener')}
        />
      )}
      {installing ? (
        <Loader2 size={14} aria-hidden className="shrink-0 animate-spin" style={{ color: 'var(--accent)' }} />
      ) : !succeeded && (helper || providerInstallable) && (
        <IconButton
          className="shrink-0"
          size="sm"
          icon={<Download size={14} />}
          label={`Update ${update.name} to ${update.latestVersion}`}
          tooltip={waiting ? `Waiting for ${waiting} provider session(s)` : undefined}
          disabled={updatingHostIds.includes(updateHostId(update))}
          onClick={install}
        />
      )}
      {!succeeded && <IconButton className="shrink-0" size="sm" icon={<X size={14} />} label={`Dismiss ${update.name} ${update.latestVersion}`} onClick={dismiss} />}
    </>
  )
  return (
    <div key={update.id} className="uam-np-collapse" data-state={leaving ? 'closed' : 'open'}>
      {installing || succeeded ? (
        <ProgressFill
          label={succeeded ? `${update.name} installed` : `Updating ${update.name}`}
          indeterminate={!succeeded}
          value={succeeded ? 100 : undefined}
          className={cx(rowClass, succeeded && 'uam-update-row--success')}
        >
          {content}
        </ProgressFill>
      ) : (
        <article
          data-update-available="true"
          className={rowClass}
        >
          {content}
        </article>
      )}
    </div>
  )
  }

  return (
    <aside
      aria-label="Updates"
      data-testid="updates-panel"
      data-state={closing ? 'closed' : 'open'}
      className="uam-shell-panel uam-shell-panel--right flex h-full w-[360px] max-w-full shrink-0 flex-col overflow-hidden"
      style={{ background: 'var(--surface)', color: 'var(--text)', borderLeft: '1px solid var(--border)', '--panel-w': '360px' } as React.CSSProperties}
    >
      <header className="flex shrink-0 items-center gap-2 px-4" style={{ height: 'var(--pane-header-h)', borderBottom: '1px solid var(--border)' }}>
        <div className="flex min-w-0 flex-1 items-center gap-2 text-sm font-semibold" style={{ color: 'var(--text)' }}>
          <ArrowUpCircle size={16} aria-hidden />
          <span>Updates</span>
          {checkedTime && <span className="text-xs font-normal" style={{ color: 'var(--text-3)' }}>{checkedTime}</span>}
        </div>
        <IconButton
          size="sm"
          icon={<RefreshCw size={14} className={monitor.checking ? 'animate-spin' : undefined} aria-hidden />}
          label="Check again"
          aria-busy={monitor.checking}
          disabled={monitor.checking || updatingHostIds.length > 0}
          onClick={() => { setCheckError(''); void monitor.checkNow() }}
        />
        <IconButton icon={<X size={16} />} label="Close updates" onClick={onClose} />
      </header>

      <div className="min-w-0 flex-1 overflow-y-auto px-4 pb-4 pt-2">
        <ConfirmDialog
          open={blockedUpdate !== null}
          title={`${blockedUpdate?.name ?? 'Provider'} sessions are running`}
          confirmLabel="Stop session and install update"
          onCancel={() => setBlockedUpdate(null)}
          onConfirm={async () => {
            if (!blockedUpdate) return
            const result = await monitor.stopSessionsAndUpdate(blockedUpdate.providerId!, blockedUpdate.latestVersion, blockedUpdate.executionHostId, ...blockedOwnUpdater ? [true] : [])
            if (result.ok) setBlockedUpdate(null)
            else setInstallError(result.error || 'Could not stop the provider sessions. The update was not installed.')
          }}
        >
          Only this provider's sessions on this machine will stop. Current work will end.
        </ConfirmDialog>
        <OwnInstallerDialog
          key={Math.max(ownInstallerUpdates.length, 1)} // Each queued question opens fresh, with focus back on the safe answer.
          choice={blockedUpdate ? null : ownInstallerChoice} // The next question waits, so it cannot replace a running-sessions one.
          onLeave={() => setOwnInstallerUpdates((queued) => queued.slice(1))}
          onUpdate={() => {
            if (!ownInstallerUpdate) return
            setOwnInstallerUpdates((queued) => queued.slice(1))
            void installProvider(ownInstallerUpdate, true)
          }}
        />
        {__UAM_FEATURE_SSH__ && (
          <RemoteHelperBusyDialog
            choice={busyHelper}
            onLater={() => setBusyHelpers((queued) => queued.slice(1))}
            onStopAndUpdate={() => {
              if (!busyHelper) return
              setBusyHelpers((queued) => queued.slice(1))
              void installHelper(busyHelper.update, true)
            }}
          />
        )}

        {monitor.providerCheckErrors.map((result) => (
          <Notice
            key={`check:${JSON.stringify([result.executionHostId, result.providerId])}:${result.message}`}
            tone="error"
            title={`${result.name} version check failed`}
            dismissLabel={`Dismiss ${result.name} version check error`}
            onDismiss={() => monitor.dismissProviderCheckError(result)}
            actions={<Button size="sm" variant="ghost" leadingIcon={<RefreshCw size={14} aria-hidden />}
              aria-label={`Retry ${result.name} version check`} disabled={monitor.checking || monitor.providerTaskRunning}
              onClick={async () => {
                setCheckError('')
                if (!await monitor.refreshCliProviderVersion(result.providerId, result.executionHostId)) {
                  setCheckError(__UAM_FEATURE_SSH__ ? `${result.name} check could not be started. Check its SSH connection and try again.` : `${result.name} check could not be started. Try again.`)
                }
              }}>Retry check</Button>}
          >
            {result.message}
          </Notice>
        ))}

        {orphans.length > 0 && (
          <div className="mb-2 grid min-w-0 max-w-full gap-2">
            {orphans.map(({ key, result }) => {
              const target = findUpdate(result)
              const helper = Boolean(__UAM_FEATURE_SSH__ && target?.remoteHostId)
              return (
                <article key={key} className="uam-update-row uam-update-row--error flex min-w-0 max-w-full items-center gap-1.5 rounded-lg px-2 py-1.5">
                  <CircleAlert size={14} aria-hidden className="shrink-0" style={{ color: 'var(--error)' }} />
                  <span className="min-w-0 flex-1 truncate text-sm font-medium" style={{ color: 'var(--error)' }}>{`${result.name} update failed`}</span>
                  <CopyTextButton size="sm" text={result.output || result.message} label={`Copy ${result.name} update logs`} title="Copy update logs" />
                  {target && (
                    <IconButton size="sm" icon={<RotateCcw size={14} />} label={`Retry ${result.name} update to ${target.latestVersion}`} disabled={updatingHostIds.includes(updateHostId(target))} onClick={() => (helper ? installHelper(target) : installProvider(target))} />
                  )}
                  <IconButton size="sm" icon={<X size={14} />} label={`Dismiss ${result.name} update failure`} onClick={() => setOrphans((current) => current.filter((orphan) => orphan.key !== key))} />
                </article>
              )
            })}
          </div>
        )}
        {monitor.updates.length === 0 && orphans.length === 0 ? monitor.checking ? (
          <div role="status" className="uam-np-empty">
            <span className="uam-np-empty__icon" style={{ color: 'var(--text-2)', background: 'var(--surface-high)' }}><RefreshCw size={16} aria-hidden /></span>
            <div className="uam-np-empty__title">Checking for updates…</div>
          </div>
        ) : checkFailure || monitor.hasProviderCheckErrors ? (
          <div className="uam-np-empty">
            <span className="uam-np-empty__icon" style={{ color: 'var(--warning)', background: 'var(--warning-dim)' }}><TriangleAlert size={16} aria-hidden /></span>
            <div className="uam-np-empty__title">Could not confirm update status</div>
            <div className="uam-np-empty__text">Try the check again when the update services are reachable.</div>
          </div>
        ) : monitor.hasCatalog ? (
          <div className="uam-np-empty">
            <span className="uam-np-empty__icon"><CheckCircle2 size={16} aria-hidden /></span>
            <div className="uam-np-empty__title">Everything is up to date</div>
          </div>
        ) : (
          <div className="uam-np-empty">
            <span className="uam-np-empty__icon" style={{ color: 'var(--text-2)', background: 'var(--surface-high)' }}><ArrowUpCircle size={16} aria-hidden /></span>
            <div className="uam-np-empty__title">Updates have not been checked</div>
            <div className="uam-np-empty__text">Run a check to compare UAM and detected provider versions.</div>
          </div>
        ) : (
          <div className="grid min-w-0 max-w-full gap-2">
            {computers.map(({ hostId, items }, index) => {
              const states = monitor.providerStates.filter((state) => (state.executionHostId || 'local') === hostId)
              const installable = items.filter((update) => installableUpdates.includes(update))
              const label = executionHosts.find((host) => host.id === hostId)?.label || (hostId === 'local' ? 'This computer' : hostId)
              const taskRunning = states.some((state) => state.running)
              return (
                <div key={hostId} className="uam-np-collapse" data-state={items.every((update) => rows.leaving.has(update.id)) ? 'closed' : 'open'}>
                  <section aria-labelledby={`updates-computer-${index}`} className="grid min-w-0 max-w-full gap-1">
                    <div className="flex min-w-0 items-center gap-2 px-2 pb-1 pt-2">
                      <div className="grid min-w-0 flex-1 gap-0.5">
                        <h3 id={`updates-computer-${index}`} className="flex min-w-0 font-semibold"><HostName hostId={hostId} /></h3>
                        <HostUse hostId={hostId} chatIds={[...new Set(states.flatMap((state) => state.blockingChatIds ?? []))]} taskRunning={taskRunning || states.some((state) => state.lastInstallStatus === 'awaiting-verification')} />
                      </div>
                      {/* With one computer this would repeat Update everything. */}
                      {computers.length > 1 && installable.length > 0 && (
                        <Button
                          size="sm"
                          variant="ghost"
                          className="shrink-0"
                          leadingIcon={<Download size={14} aria-hidden />}
                          aria-label={`Update all on ${label}`}
                          loading={updatingHostIds.includes(hostId)}
                          disabled={updatingHostIds.includes(hostId) || pendingInstallIds.size > 0 || taskRunning || (__UAM_FEATURE_SSH__ && monitor.remoteHelperUpdatingIds.includes(hostId))}
                          onClick={() => { void installComputer(hostId, installable) }}
                        >
                          {updatingHostIds.includes(hostId) ? 'Updating…' : 'Update all'}
                        </Button>
                      )}
                    </div>
                    {items.map(updateRow)}
                  </section>
                </div>
              )
            })}
            <div className="mt-1 grid grid-cols-2 gap-2">
              <Button
                size="sm"
                variant="secondary"
                className="w-full"
                leadingIcon={<Download size={14} aria-hidden />}
                aria-label="Update everything"
                loading={everythingUpdating}
                disabled={installableUpdates.length === 0 || updatingHostIds.length > 0 || pendingInstallIds.size > 0 || monitor.providerTaskRunning || (__UAM_FEATURE_SSH__ && monitor.remoteHelperUpdatingIds.length > 0)}
                onClick={() => computers.forEach(({ hostId, items }) => { void installComputer(hostId, items.filter((update) => installableUpdates.includes(update))) })}
              >
                {everythingUpdating ? 'Updating…' : 'Update everything'}
              </Button>
              <Button size="sm" variant="secondary" className="w-full" aria-label="Dismiss all updates" onClick={() => rows.leave(monitor.updates.map((update) => update.id), monitor.dismissAll)}>Dismiss all</Button>
            </div>
          </div>
        )}
      </div>
    </aside>
  )
}
