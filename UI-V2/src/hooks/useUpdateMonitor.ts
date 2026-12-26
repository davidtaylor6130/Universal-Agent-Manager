import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { useAppStore } from '../store/useAppStore'
import { createRequestId, isCefContext, sendToCEF, type CEFResponse } from '../ipc/cefBridge'
import {
  UPDATE_CHECK_INTERVAL_MS,
  availableUpdates,
  availableRemoteHelperUpdates,
  automaticUpdateVersion,
  fetchNpmReleaseHistory,
  localBuildLabel,
  fetchLatestUpdateCatalog,
  readCachedUpdateCatalog,
  type LatestUpdateCatalog,
  type NpmReleaseHistory,
} from '../services/updateCatalog'
import { isSshHost } from '../utils/remoteWorkspace'
import { SSH_ENABLED } from '../config/buildFeatures'
import { cliFromOwnInstaller, providerDisabledOn } from '../utils/providerMetadata'
import { reportAppFailure, reportAppNotice } from '../utils/appFailure'

/** Longer than native lets one CLI install run. */
const CLI_UPDATE_LIMIT_MS = 16 * 60 * 1000
/** How long a finished CLI update waits for its turn to be verified. */
const QUEUED_CHECK_LIMIT_MS = 60 * 1000

function updateCheckErrorIdentity(message: string): string {
  // ponytail: 64-bit FNV-1a keeps settings bounded; collisions are negligible for UI dismissal state.
  let hash = 0xcbf29ce484222325n
  for (let index = 0; index < message.length; index += 1) {
    hash = BigInt.asUintN(64, (hash ^ BigInt(message.charCodeAt(index))) * 0x100000001b3n)
  }
  return `error:${hash.toString(16).padStart(16, '0')}`
}

export function useUpdateMonitor() {
  const appVersion = useAppStore((state) => state.appVersion)
  const uiBuildId = useAppStore((state) => state.uiBuildId)
  const appBuildLabel = localBuildLabel(appVersion, uiBuildId)
  const runnerProtocolVersion = useAppStore((state) => state.runnerProtocolVersion)
  const providers = useAppStore((state) => state.providers)
  const providerAvailability = useAppStore((state) => state.providerAvailability)
  const versionManager = useAppStore((state) => state.cliVersionManager)
  const executionHosts = useAppStore((state) => state.executionHosts)
  const automaticProviderUpdates = useAppStore((state) => state.automaticProviderUpdates)
  const enabled = useAppStore((state) => state.updateChecksEnabled)
  const lastCheckedAt = useAppStore((state) => state.updateLastCheckedAt)
  const dismissedVersions = useAppStore((state) => state.dismissedUpdateVersions)
  const cefStateHydrated = useAppStore((state) => state.lastAppliedStateRevision >= 0)
  const setUpdateSettings = useAppStore((state) => state.setUpdateSettings)
  const refreshCliProviderVersion = useAppStore((state) => state.refreshCliProviderVersion)
  const applyCliProviderVersion = useAppStore((state) => state.applyCliProviderVersion)
  const providerStates = useMemo(() => [...versionManager.providers, ...(versionManager.remoteProviders ?? [])], [versionManager.providers, versionManager.remoteProviders])
  const [catalog, setCatalog] = useState<LatestUpdateCatalog | null>(() => readCachedUpdateCatalog())
  const [requestChecking, setChecking] = useState(false)
  // Native refresh requests return on admission; pushed probe state tracks completion.
  const checking = requestChecking || providerStates.some((provider) => provider.running && provider.status === 'checking')
  const [error, setError] = useState('')
  // Computers whose updates were started together. They run on after the Updates panel closes, so they are kept here.
  const updatingHosts = useRef(new Set<string>())
  const [updatingHostIds, setUpdatingHostIds] = useState<string[]>([])
  const helpersUpdating = useRef(new Set<string>())
  const [remoteHelperUpdatingIds, setRemoteHelperUpdatingIds] = useState<string[]>([])
  const autoCheckAttemptedRef = useRef(false)
  const checkingRef = useRef(false)
  const autoInstallAttempts = useRef(new Set<string>())
  // One registry read per provider per update check; effect reruns reuse it.
  const releaseHistories = useRef(new Map<string, { checkedAt: string; history: Promise<NpmReleaseHistory | null> }>())

  const checkNow = useCallback(async () => {
    if (checkingRef.current) return
    const currentManager = useAppStore.getState().cliVersionManager
    if ([...currentManager.providers, ...(currentManager.remoteProviders ?? [])].some((provider) => provider.running && provider.status === 'checking')) return
    checkingRef.current = true
    setChecking(true)
    setError('')
    try {
      // Cache attempts too, so restarts do not repeatedly hit an unavailable/rate-limited service.
      if (!await setUpdateSettings({ updateLastCheckedAt: new Date().toISOString() }))
        throw new Error('Could not save the update check status.')
      const nextCatalog = await fetchLatestUpdateCatalog()
      setCatalog(nextCatalog)
      if (isCefContext()) {
        const response = await sendToCEF({
          action: 'refreshAllCliProviderVersions',
          requestId: createRequestId('refreshAllCliProviderVersions'),
        })
        if (!response.ok) throw new Error(response.error || 'Provider version refresh failed.')
      } else {
        await Promise.all([...versionManager.providers, ...(versionManager.remoteProviders ?? [])].map((provider) => refreshCliProviderVersion(provider.providerId, ...provider.executionHostId ? [provider.executionHostId] : [])))
      }
      if (!await setUpdateSettings({ updateLastCheckedAt: nextCatalog.checkedAt })) {
        throw new Error('The update check completed, but its status could not be saved.')
      }
    } catch (reason) {
      setError(reason instanceof Error ? reason.message : 'Update check failed.')
    } finally {
      checkingRef.current = false
      setChecking(false)
    }
  }, [refreshCliProviderVersion, setUpdateSettings, versionManager.providers, versionManager.remoteProviders])

  useEffect(() => {
    if (isCefContext() && !cefStateHydrated) return
    if (!enabled) {
      autoCheckAttemptedRef.current = false
      return
    }
    const checkedAt = Date.parse(lastCheckedAt)
    const delay = Number.isFinite(checkedAt)
      ? Math.max(0, UPDATE_CHECK_INTERVAL_MS - (Date.now() - checkedAt))
      : 0
    if (delay > 0) {
      autoCheckAttemptedRef.current = false
      const timer = window.setTimeout(() => {
        if (autoCheckAttemptedRef.current) return
        autoCheckAttemptedRef.current = true
        void checkNow()
      }, delay)
      return () => window.clearTimeout(timer)
    }
    if (!checking && !autoCheckAttemptedRef.current) {
      autoCheckAttemptedRef.current = true
      void checkNow()
    }
  }, [cefStateHydrated, checkNow, checking, enabled, lastCheckedAt])

  const updates = useMemo(() => [
    // Like a build-excluded provider, one disabled on a computer is neither offered nor automatically updated there.
    ...availableUpdates(catalog, appVersion, versionManager, providers, dismissedVersions)
      .filter((update) => !update.providerId || !providerDisabledOn(providerAvailability, update.providerId, update.executionHostId || 'local')),
    ...availableRemoteHelperUpdates(appVersion, runnerProtocolVersion, executionHosts, dismissedVersions, appBuildLabel),
  ], [appBuildLabel, appVersion, catalog, dismissedVersions, executionHosts, providerAvailability, providers, runnerProtocolVersion, versionManager])

  // force is the user's Stop and update after a busy-host refusal (REMOTE_HELPER_BUSY_CODE); without it nothing is stopped.
  const applyRemoteHelperUpdate = useCallback(async (hostId: string, force = false): Promise<CEFResponse> => {
    // Read now: this can follow CLI updates that ran for minutes, and sending a removed computer would add it again.
    const host = useAppStore.getState().executionHosts.find((candidate) => candidate.id === hostId)
    if (!host || !isSshHost(host)) return { ok: false, error: 'This computer is no longer set up.' }
    if (helpersUpdating.current.has(hostId)) return { ok: false, error: 'This SSH helper is already being updated.' }
    helpersUpdating.current.add(hostId)
    setRemoteHelperUpdatingIds([...helpersUpdating.current])
    try {
      const response = await sendToCEF({ action: 'installRemoteHost', payload: force ? { ...host, force: true } : host })
      // A success with a warning leaves the helper's state to the native push instead of claiming it is ready.
      const warning = response.ok ? response.warning?.replace(/\s+/g, ' ').trim() : ''
      if (warning) reportAppNotice(warning, 'warning')
      else if (response.ok) {
        // Native completion can race the pushed state patch; reconcile the card immediately.
        useAppStore.setState((state) => ({
          executionHosts: state.executionHosts.map((candidate) => candidate.id === hostId
            ? { ...candidate, runnerStatus: 'ready', runnerVersion: appVersion, runnerProtocolVersion, runnerSha256: candidate.bundledRunnerSha256, runnerBuildLabel: appBuildLabel || undefined }
            : candidate),
        }))
      }
      return response
    } catch (error) {
      return { ok: false, error: error instanceof Error ? error.message : undefined }
    } finally {
      helpersUpdating.current.delete(hostId)
      setRemoteHelperUpdatingIds([...helpersUpdating.current])
    }
  }, [appBuildLabel, appVersion, runnerProtocolVersion])

  const installCliProviderVersion = useCallback((providerId: string, version: string, executionHostId: string | undefined, signal: AbortSignal) => {
    if (signal.aborted) return Promise.resolve(false)
    return new Promise<boolean>((resolve) => {
      let started = false
      let admitted = false
      let settled = false
      const finish = (succeeded: boolean) => {
        if (settled) return
        settled = true
        unsubscribe()
        window.clearTimeout(timer)
        signal.removeEventListener('abort', abort)
        resolve(succeeded)
      }
      const abort = () => finish(false)
      const observe = () => {
        const manager = useAppStore.getState().cliVersionManager
        const state = [...manager.providers, ...(manager.remoteProviders ?? [])].find((entry) =>
          entry.providerId === providerId && (entry.executionHostId || 'local') === (executionHostId || 'local'))
        const homebrew = state?.installMethod === 'homebrew-formula' || state?.installMethod === 'homebrew-cask'
        const selectedVersion = homebrew ? 'latest' : version
        if (state?.selectedVersion === selectedVersion && (state.lastInstallStatus === 'awaiting-verification' ||
          (state.status === 'installing' && state.lastInstallStatus === 'running'))) started = true
        if (!admitted || !started || state?.running || state?.lastInstallStatus === 'awaiting-verification') return
        finish(state?.lastInstallStatus === 'succeeded' && !state.checkError &&
          Boolean(state.installedVersion) && (selectedVersion === 'latest' || state.installedVersion === version))
      }
      // Subscribe before admission: CEF can push both startup and completion before replying.
      const unsubscribe = useAppStore.subscribe(observe)
      // Background updates have a deadline; terminal input stays pending until verified or canceled.
      const timer = window.setTimeout(() => {
        const manager = useAppStore.getState().cliVersionManager
        const state = [...manager.providers, ...(manager.remoteProviders ?? [])].find((entry) =>
          entry.providerId === providerId && (entry.executionHostId || 'local') === (executionHostId || 'local'))
        if (state?.lastInstallStatus !== 'awaiting-verification') finish(false)
      }, CLI_UPDATE_LIMIT_MS)
      signal.addEventListener('abort', abort, { once: true })
      void applyCliProviderVersion(providerId, version, executionHostId).then((accepted) => {
        if (!accepted) finish(false)
        else { admitted = true; observe() }
      }, () => finish(false))
    })
  }, [applyCliProviderVersion])

  useEffect(() => {
    if (!automaticProviderUpdates || !cefStateHydrated || checking || !catalog) return
    const candidates = updates.flatMap((update) => {
      if (!update.providerId || !update.installable || (SSH_ENABLED && update.remoteHostId)) return []
      const state = providerStates.find((entry) => entry.providerId === update.providerId &&
        (entry.executionHostId || 'local') === (update.executionHostId || 'local'))
      if (!state || state.running || state.lastInstallStatus === 'awaiting-verification' || state.blockingChatIds?.length || state.checkError || cliFromOwnInstaller(state)) return []
      return [{ update, providerId: update.providerId, state }]
    })
    if (!candidates.length) return
    let cancelled = false
    void Promise.all(candidates.map(async ({ update, providerId, state }) => {
      let cached = releaseHistories.current.get(providerId)
      if (cached?.checkedAt !== catalog.checkedAt) {
        cached = { checkedAt: catalog.checkedAt, history: fetchNpmReleaseHistory(providerId) }
        releaseHistories.current.set(providerId, cached)
      }
      const history = await cached.history
      // Only an npm install that tracks latest can take an older, already-aged release; other installers move to their current one.
      const exactOnly = !(state.installMethod === undefined || state.installMethod === 'npm') || state.preferredVersion !== 'latest'
      // Unknown publish time or deprecation never auto-installs; the update stays available manually.
      const version = history ? automaticUpdateVersion(history, update.currentVersion, update.latestVersion, exactOnly) : ''
      return version ? { id: update.id, providerId, version, ...(update.executionHostId ? { executionHostId: update.executionHostId } : {}) } : null
    })).then((resolved) => {
      if (cancelled) return
      const targets: { providerId: string; version: string; executionHostId?: string }[] = []
      for (const target of resolved) {
        if (!target) continue
        const { id, ...install } = target
        const attempt = JSON.stringify([id, install.version])
        if (autoInstallAttempts.current.has(attempt)) continue
        autoInstallAttempts.current.add(attempt)
        // One automatic attempt per release. Failures remain available for manual retry.
        targets.push(install)
      }
      if (targets.length) void sendToCEF({ action: 'applyCliProviderVersions', payload: { targets } }).then((response) => {
        if (!response.ok) setError(response.error || 'Automatic provider updates could not start. Retry manually in Updates.')
      }, () => setError('Automatic provider updates could not start. Retry manually in Updates.'))
    })
    return () => { cancelled = true }
  }, [automaticProviderUpdates, cefStateHydrated, checking, catalog, updates, providerStates])

  const requestCliProviderUpdate = useCallback(async (providerId: string, version: string, executionHostId?: string, useOwnUpdater = false) => {
    return sendToCEF({ action: 'applyCliProviderVersion', payload: { providerId, version, allowInteractiveElevation: true, ...(executionHostId ? { executionHostId } : {}), ...(useOwnUpdater ? { useOwnUpdater } : {}) } })
  }, [])

  const stopSessionsAndUpdate = useCallback(async (providerId: string, version: string, executionHostId?: string, useOwnUpdater = false) => {
    const response = await sendToCEF({ action: 'applyCliProviderVersion', payload: { providerId, version, executionHostId, stopSessions: true, allowInteractiveElevation: true, ...(useOwnUpdater ? { useOwnUpdater } : {}) } })
    return response
  }, [])

  const installProviderUpdates = useCallback(async (targets: { providerId: string; latestVersion: string; executionHostId?: string }[]) => {
    const response = await sendToCEF({ action: 'applyCliProviderVersions', payload: {
      allowInteractiveElevation: true,
      targets: targets.map((target) => ({ providerId: target.providerId, version: target.latestVersion, ...(target.executionHostId ? { executionHostId: target.executionHostId } : {}) })),
    } })
    return response
  }, [])

  // Runs CLI updates on one computer to their end, for a helper update that native refuses while one of them runs there.
  const finishProviderUpdates = useCallback(async (targets: { providerId: string; latestVersion: string; executionHostId?: string }[]) => {
    const states = () => {
      const { providers, remoteProviders = [] } = useAppStore.getState().cliVersionManager
      return [...providers, ...remoteProviders].filter((state) => targets.some((target) => (target.executionHostId || 'local') === (state.executionHostId || 'local')))
    }
    const attempts = new Map(states().map((state) => [state.providerId, state.installAttempt ?? 0]))
    const response = await installProviderUpdates(targets)
    if (!response.ok) return response
    // Every start, a refused one included, counts an attempt. An update that waits in a terminal is the user's to finish.
    const settled = () => {
      const host = useAppStore.getState().executionHosts.find((candidate) => candidate.id === targets[0]?.executionHostId)
      if (!host) return true
      const now = states()
      if (now.some((state) => state.running) || !targets.every((target) => (now.find((state) => state.providerId === target.providerId)?.installAttempt ?? 0) > (attempts.get(target.providerId) ?? 0))) return false
      // Only an installed update has something to verify, and a computer that is busy or gone may not take the check for long.
      const verifying = host.runnerStatus !== 'error' && now.some((state) => state.checkQueued && state.lastInstallStatus === 'succeeded')
      if (verifying && !verifyTimer) verifyTimer = window.setTimeout(() => finish(), QUEUED_CHECK_LIMIT_MS)
      return !verifying
    }
    let verifyTimer = 0
    let finish = () => {}
    await new Promise<void>((resolve) => {
      finish = () => {
        unsubscribe()
        window.clearTimeout(timer)
        window.clearTimeout(verifyTimer)
        resolve()
      }
      const unsubscribe = useAppStore.subscribe(() => { if (settled()) finish() })
      const timer = window.setTimeout(finish, CLI_UPDATE_LIMIT_MS)
      if (settled()) finish()
    })
    return response
  }, [installProviderUpdates])

  /** Runs one computer's updates; a computer that is still at it is left alone. */
  const updateComputer = useCallback(async (hostId: string, run: () => Promise<void>) => {
    if (updatingHosts.current.has(hostId)) return
    updatingHosts.current.add(hostId)
    setUpdatingHostIds([...updatingHosts.current])
    try {
      await run()
    } finally {
      updatingHosts.current.delete(hostId)
      setUpdatingHostIds([...updatingHosts.current])
    }
  }, [])

  const dismiss = useCallback((id: string, version: string) => {
    void setUpdateSettings({ dismissedUpdateVersions: { ...dismissedVersions, [id]: version } })
  }, [dismissedVersions, setUpdateSettings])

  const dismissProviderCheckError = useCallback((error: { providerId: string; executionHostId: string; message: string }) => {
    dismiss(JSON.stringify([error.executionHostId, error.providerId]), updateCheckErrorIdentity(error.message))
  }, [dismiss])

  const dismissAll = useCallback(() => {
    void setUpdateSettings({
      dismissedUpdateVersions: {
        ...dismissedVersions,
        ...Object.fromEntries(updates.map((update) => [update.id, update.latestVersion])),
      },
    })
  }, [dismissedVersions, setUpdateSettings, updates])

  const providerUpdateResults = useMemo(() => providerStates.flatMap((state) => {
    if (state.lastInstallStatus !== 'succeeded' && state.lastInstallStatus !== 'failed') return []
    if (providerDisabledOn(providerAvailability, state.providerId, state.executionHostId || 'local')) return []
    if (state.lastInstallStatus === 'succeeded' && (state.running || state.checkError)) return []
    const provider = providers.find((candidate) => candidate.id === state.providerId)
    return [{
      providerId: state.providerId,
      ...(state.executionHostId ? { executionHostId: state.executionHostId } : {}),
      name: `${provider?.shortName || provider?.name || state.providerId}${state.executionHostId ? ` · ${state.executionHostName || state.executionHostId}` : ''}`,
      shortName: provider?.shortName || provider?.name || state.providerId,
      status: state.lastInstallStatus,
      attempt: state.installAttempt ?? 0,
      message: state.lastInstallStatus === 'succeeded' ? `Installed ${state.installedVersion || 'provider update'}.` : state.message,
      output: state.lastOutput,
      installedVersion: state.installedVersion,
    }]
  }), [providerAvailability, providers, providerStates])
  // Installs run on after the Updates panel closes, so their failures alert from here. A version check rewrites the
  // message of a failed install, so only a new attempt or a new outcome is a new failure.
  const reportedResults = useRef(new Map<string, string>())
  useEffect(() => {
    for (const result of providerUpdateResults) {
      const owner = JSON.stringify([result.executionHostId || '', result.providerId])
      const outcome = `${result.attempt}:${result.status}`
      if (reportedResults.current.get(owner) === outcome) continue
      reportedResults.current.set(owner, outcome)
      if (result.status === 'failed') reportAppFailure(`${result.name} update failed`, result.message)
    }
  }, [providerUpdateResults])
  const allProviderCheckErrors = useMemo(() => (versionManager.remoteProviders ?? []).flatMap((state) => {
    const host = executionHosts.find((candidate) => candidate.id === state.executionHostId && isSshHost(candidate))
    if (!host || state.running || !state.checkError || providerDisabledOn(providerAvailability, state.providerId, host.id)) return []
    const provider = providers.find((candidate) => candidate.id === state.providerId)
    return [{
      providerId: state.providerId,
      executionHostId: host.id,
      name: `${provider?.shortName || provider?.name || state.providerId} · ${host.label}`,
      message: state.checkError,
    }]
  }), [executionHosts, providerAvailability, providers, versionManager.remoteProviders])
  const providerCheckErrors = useMemo(() => allProviderCheckErrors.filter((result) =>
    dismissedVersions[JSON.stringify([result.executionHostId, result.providerId])] !== updateCheckErrorIdentity(result.message)
  ), [allProviderCheckErrors, dismissedVersions])

  return {
    updates,
    automaticProviderUpdates,
    setUpdateSettings,
    stopSessionsAndUpdate,
    installProviderUpdates,
    hasCatalog: catalog !== null,
    checking,
    error,
    lastCheckedAt,
    checkNow,
    dismiss,
    dismissAll,
    applyCliProviderVersion,
    requestCliProviderUpdate,
    installCliProviderVersion,
    applyRemoteHelperUpdate,
    remoteHelperUpdatingIds,
    finishProviderUpdates,
    updateComputer,
    updatingHostIds,
    providerStates,
    providerTaskRunning: providerStates.some((provider) => provider.running),
    providerUpdateResults,
    providerCheckErrors,
    hasProviderCheckErrors: allProviderCheckErrors.length > 0,
    dismissProviderCheckError,
    refreshCliProviderVersion,
  }
}

export type UpdateMonitor = ReturnType<typeof useUpdateMonitor>
