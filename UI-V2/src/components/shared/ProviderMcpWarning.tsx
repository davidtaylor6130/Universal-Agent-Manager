import { useEffect, useState } from 'react'
import { Check } from 'lucide-react'
import { sendToCEF } from '../../ipc/cefBridge'
import { useShallow } from 'zustand/react/shallow'
import { useAppStore } from '../../store/useAppStore'
import { listedSessions } from '../../utils/listedSessions'
import { sessionById } from '../../utils/sessionIndex'
import { Button, Notice } from '../ui'
import '../settings/provider-settings.css'

type Connection = { providerId: string; status: string; detail: string; toolsPaused?: boolean }

/** A missing UAM connection is actionable without interrupting the provider's work. */
export function ProviderMcpWarning() {
  const session = useAppStore(state => sessionById(listedSessions(state.sessions), state.activeSessionId))
  const centralConfiguration = useAppStore(state => state.centralProviderConfiguration)
  const servers = useAppStore(state => state.mcpServers)
  const runtime = useAppStore(useShallow(state => {
    const binding = session ? state.acpBindingBySessionId[session.id] : undefined
    return { running: binding?.running, sessionId: binding?.sessionId, lifecycleState: binding?.lifecycleState }
  }))
  const [notice, setNotice] = useState<{ key: string; connection: Connection } | null>(null)
  const [dismissed, setDismissed] = useState<Map<string, { chatId: string; runtimeId: string }>>(() => new Map())
  const [busy, setBusy] = useState(false)
  const [result, setResult] = useState<{ key: string; text: string; success?: boolean } | null>(null)
  const [refresh, setRefresh] = useState(0)
  const scopeKey = session ? JSON.stringify([session.id, session.providerId, session.executionHostId ?? 'local', session.workspaceDirectory ?? '']) : ''
  const runtimeId = runtime.sessionId ?? ''
  const key = JSON.stringify([scopeKey, runtimeId])
  const isDismissed = dismissed.get(scopeKey)?.runtimeId === runtimeId
  const configurationSignature = JSON.stringify([
    centralConfiguration.uamControlEnabled,
    (centralConfiguration.mcpOverrides ?? []).filter(override => override.providerId === session?.providerId &&
      override.executionHostId === (session?.executionHostId ?? 'local') && override.serverId === 'uam-mcp'),
    servers.map(server => [server.id, server.enabled, server.executionHostId, server.workspaceDirectory]),
  ])

  useEffect(() => dismissed.size === 0 ? undefined : useAppStore.subscribe((state, previousState) => {
    const runtimes = state.acpBindingBySessionId
    if (runtimes === previousState.acpBindingBySessionId) return
    setDismissed(previous => [...previous.values()].every(item => runtimes[item.chatId]?.running) ? previous
      : new Map([...previous].filter(([, item]) => runtimes[item.chatId]?.running)))
  }), [dismissed])

  useEffect(() => {
    let canceled = false
    if (session?.viewMode === 'cli') {
      setNotice(null)
      return
    }
    if (!session?.providerId || isDismissed) return
    void sendToCEF<{ executionHostId: string; providers: Connection[] }>({ action: 'getProviderMcpStatus', payload: { chatId: session.id, executionHostId: session.executionHostId ?? 'local', workspaceDirectory: session.workspaceDirectory ?? '' } })
      .then(response => {
        if (canceled) return
        if (!response.ok || response.data?.executionHostId !== (session.executionHostId ?? 'local') || !Array.isArray(response.data.providers)) {
          setNotice(null)
          return
        }
        const connection = response.data.providers.find(item => item.providerId === session.providerId)
        setNotice(connection && ['missing', 'failed'].includes(connection.status) ? { key, connection } : null)
      }).catch(() => { if (!canceled) setNotice(null) })
    return () => { canceled = true }
  }, [key, session?.viewMode, session?.uamControlEnabled, session?.workspaceDirectory, configurationSignature, runtime.running, runtime.sessionId, runtime.lifecycleState, isDismissed, refresh])
  useEffect(() => {
    if (!session?.providerId || session.viewMode === 'cli' || isDismissed || (!notice && !runtime.running)) return
    const timer = window.setInterval(() => setRefresh(value => value + 1), notice?.key === key ? 5000 : 30000)
    return () => window.clearInterval(timer)
  }, [notice, key, session?.viewMode, runtime.running, isDismissed])

  if (session?.viewMode === 'cli' || !notice || notice.key !== key || isDismissed) return null
  const showResult = result?.key === key && !(result.success && notice.connection.status === 'failed')
  const paused = notice.connection.toolsPaused === true
  return <div role="alert" className="uam-prov-warning shrink-0 px-4 py-3 text-sm">
    <Notice tone="warning" title={paused ? 'UAM tools are paused in this chat' : 'UAM tools are unavailable in this chat'} dismissLabel="Dismiss" dismissible={false}>
    <p className="uam-prov-sub flex items-center gap-1.5">{showResult && result?.success && <Check size={14} aria-hidden style={{ color: 'var(--success)' }} />}{showResult ? result?.text : notice.connection.detail}</p>
    <div className="mt-2 flex flex-wrap gap-2">
      {/* A paused connection resumes with the next message; there is nothing to enable or to continue without. */}
      {!paused && <Button size="sm" variant="primary" loading={busy} onClick={() => {
        if (!session) return
        const selected = session; const submittedKey = key
        setBusy(true)
        void (async () => {
          try {
            const store = useAppStore.getState()
            const saved = await store.setCentralProviderConfiguration({ ...store.centralProviderConfiguration, uamControlEnabled: true })
            if (!saved.ok) throw Error(saved.error || 'Could not enable the UAM MCP setup.')
            const current = useAppStore.getState().sessions.find(item => item.id === selected.id)
            if (!current || current.providerId !== selected.providerId || current.executionHostId !== selected.executionHostId || current.workspaceDirectory !== selected.workspaceDirectory) throw Error('This chat changed while saving. Check its current provider settings.')
            if (!await store.setSessionUamControlEnabled(selected.id, true, true)) throw Error('Could not enable UAM tools for this chat. Open provider settings for details.')
            setResult({ key: submittedKey, success: true, text: 'UAM MCP setup enabled. It applies when this provider session next starts; current work keeps running.' })
          } catch (error) { setResult({ key: submittedKey, text: error instanceof Error ? error.message : 'Could not enable UAM MCP setup.' }) }
          finally { setBusy(false) }
        })()
      }}>{busy ? 'Enabling…' : 'Enable UAM connection'}</Button>}
      <Button size="sm" onClick={() => useAppStore.getState().setSettingsOpen(true)}>View settings</Button>
      {!paused && <Button size="sm" variant="ghost" disabled={busy} onClick={() => { if (session) setDismissed(previous => new Map(previous).set(scopeKey, { chatId: session.id, runtimeId })) }}>Continue without it</Button>}
    </div>
    </Notice>
  </div>
}
