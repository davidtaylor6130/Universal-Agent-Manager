import { useEffect, useRef, useState } from 'react'
import { Plus, RefreshCw, X } from 'lucide-react'
import { useShallow } from 'zustand/react/shallow'
import { sendToCEF } from '../../ipc/cefBridge'
import { useAppStore } from '../../store/useAppStore'
import { failureDetail, reportAppFailure } from '../../utils/appFailure'
import { copyTextToClipboard } from '../../utils/copySelection'
import { Button, ConfirmDialog, Dialog, IconButton, MenuSelect, Notice, Presence, Switch } from '../ui'
import { AutomationSchedules } from './AutomationSchedules'
import { LoadFailure, SettingRow, SettingsField, SettingsLoadingRows, SettingsSection } from './SettingsPrimitives'
import { UnsavedChangesDialog } from './UnsavedChangesDialog'

export interface AutomationToken {
  id: string
  name: string
  trusted: boolean
  workspaces: string[]
  maxGitPermission: string
  createdAt: string
  lifetimeDays?: number
  /** Epoch seconds. */
  expiresAt?: number
}

const GIT_OPTIONS = [
  { value: 'commit', label: 'Commit to its branch' },
  { value: 'pr', label: 'Open a pull request' },
]

const LIFETIME_OPTIONS = [
  { value: '30', label: '30 days' },
  { value: '90', label: '90 days' },
  { value: '365', label: '1 year' },
]

const describeExpiry = (expiresAt?: number) => {
  if (expiresAt === undefined) return ''
  if (expiresAt * 1000 <= Date.now()) return ' · Expired, regenerate to use'
  return ` · Expires ${new Date(expiresAt * 1000).toLocaleDateString(undefined, { day: 'numeric', month: 'short', year: 'numeric' })}`
}

const describeToken = (token: AutomationToken) =>
  `${token.trusted ? 'Starts straight away' : 'Waits for approval'} · ${token.maxGitPermission === 'pr' ? 'Pull requests allowed' : 'Commit only'} · ${token.workspaces.length} ${token.workspaces.length === 1 ? 'workspace' : 'workspaces'}${describeExpiry(token.expiresAt)}`

/** Tokens are listed as metadata only; the secret exists solely in the create response shown once here. */
export function AutomationSettings() {
  const folders = useAppStore(useShallow(state => state.folders))
  const [tokens, setTokens] = useState<AutomationToken[] | null>(null)
  const [endpoint, setEndpoint] = useState('')
  const [editing, setEditing] = useState(false)
  const [name, setName] = useState('')
  const [trusted, setTrusted] = useState(false)
  const [git, setGit] = useState('commit')
  const [workspaces, setWorkspaces] = useState<string[]>([])
  const [lifetime, setLifetime] = useState('90')
  const [secret, setSecret] = useState('')
  const [error, setError] = useState('')
  const [busy, setBusy] = useState(false)
  const [copied, setCopied] = useState(false)
  const [leaving, setLeaving] = useState(false)
  const nameRef = useRef<HTMLInputElement>(null)
  const [revoking, setRevoking] = useState<AutomationToken | null>(null)
  const [regenerating, setRegenerating] = useState<AutomationToken | null>(null)

  const [loadError, setLoadError] = useState('')
  const alive = useRef(true)
  const loadTokens = async () => {
    const response = await sendToCEF<{ tokens: AutomationToken[] }>({ action: 'getAutomationTokens' })
    if (!alive.current) return
    if (response.ok && response.data) { setTokens(response.data.tokens); setLoadError(''); return }
    setLoadError(response.error || 'Try again.')
    reportAppFailure('Could not load automation tokens.', failureDetail(response.error, 'Try again.'))
  }

  useEffect(() => {
    let current = true
    alive.current = true
    void loadTokens()
    void sendToCEF<{ effectiveUrl?: string; state?: string }>({ action: 'getCompanionSettings' }).then(response => {
      if (!current || !response.ok || !response.data?.effectiveUrl) return
      setEndpoint(`${new URL(response.data.effectiveUrl).origin}/automation/chats`)
    })
    return () => { current = false; alive.current = false }
  }, [])

  // Compared with the values `open` sets.
  const dirty = name !== '' || trusted || git !== 'commit' || workspaces.length > 0 || lifetime !== '90'
  const close = () => { setLeaving(false); setEditing(false); setSecret(''); setError(''); setCopied(false) }
  /** Every way out except Create and Done: typed text and a token that cannot be shown again are never dropped without asking. */
  const requestClose = () => {
    if (busy) return
    if (secret ? !copied : dirty) setLeaving(true)
    else close()
  }
  const open = () => { setName(''); setTrusted(false); setGit('commit'); setWorkspaces([]); setLifetime('90'); setError(''); setSecret(''); setCopied(false); setEditing(true) }
  const create = async () => {
    setBusy(true); setError('')
    const response = await sendToCEF<{ secret: string; token: AutomationToken }>({ action: 'createAutomationToken', payload: { name, trusted, maxGitPermission: git, workspaces, lifetimeDays: Number(lifetime) } })
    setBusy(false)
    if (!response.ok || !response.data) { setError(response.error || 'Could not create the token.'); return }
    setTokens(current => [...(current ?? []), response.data!.token])
    setSecret(response.data.secret)
  }
  const revoke = async (token: AutomationToken) => {
    setRevoking(null)
    const response = await sendToCEF({ action: 'revokeAutomationToken', payload: { id: token.id } })
    if (!response.ok) { reportAppFailure('Could not revoke the token.', failureDetail(response.error, 'Try again.')); return }
    setTokens(current => current?.filter(value => value.id !== token.id) ?? [])
  }
  const regenerate = async (token: AutomationToken) => {
    setRegenerating(null)
    const response = await sendToCEF<{ secret: string; token: AutomationToken }>({ action: 'regenerateAutomationToken', payload: { id: token.id } })
    if (!response.ok || !response.data) { reportAppFailure('Could not regenerate the token.', failureDetail(response.error, 'Try again.')); return }
    const next = response.data.token
    setTokens(current => current?.map(value => value.id === next.id ? next : value) ?? [next])
    setError(''); setCopied(false); setSecret(response.data.secret); setEditing(true)
  }
  const copy = async () => { if (await copyTextToClipboard(secret, document)) setCopied(true) }

  return <div className="grid gap-0">
    <SettingsSection title="API access" actions={<Button size="sm" variant="secondary" leadingIcon={<Plus size={14} aria-hidden />} onClick={open}>New token</Button>}>
      <SettingRow title="Endpoint" description={endpoint || 'Turn on Phone access to reach this API.'} />
      {loadError && <LoadFailure title="Automation tokens did not load" detail={loadError} onRetry={loadTokens} />}
      {tokens === null && !loadError && <SettingsLoadingRows label="Loading automation tokens" rows={2} />}
      {tokens !== null && tokens.length === 0 && <p className="uam-prov-sub">No automation tokens.</p>}
      {tokens?.map(token => <SettingRow key={token.id} title={token.name} description={describeToken(token)} status={`workspaceId: ${token.workspaces.join(', ')}`}
        control={<div className="flex gap-1">
          <IconButton size="sm" icon={<RefreshCw size={14} />} label={`Regenerate ${token.name}`} onClick={() => setRegenerating(token)} />
          <IconButton size="sm" icon={<X size={14} />} label={`Revoke ${token.name}`} onClick={() => setRevoking(token)} />
        </div>} />)}
    </SettingsSection>

    <AutomationSchedules endpointOrigin={endpoint ? new URL(endpoint).origin : ''} />

    <Presence open={editing}>
      <Dialog size="lg" zIndex={60} settingsOwned busy={busy} title={secret ? 'Copy your token' : 'New automation token'} closeLabel="Close token dialog" initialFocusRef={nameRef} onClose={requestClose}
        // A click outside never closes the token; Escape and the X ask until it has been copied.
        dismissible={!secret} onEscape={() => { if (!secret) return false; requestClose(); return true }}
        actions={secret ? <>
          <Button size="sm" variant="secondary" onClick={() => void copy()}>{copied ? 'Copied' : 'Copy token'}</Button>
          <Button size="sm" variant="primary" onClick={close}>Done</Button>
        </> : <>
          <Button size="sm" variant="secondary" disabled={busy} onClick={requestClose}>Cancel</Button>
          <Button size="sm" variant="primary" disabled={busy || !name.trim() || workspaces.length === 0} onClick={() => void create()}>{busy ? 'Creating…' : 'Create token'}</Button>
        </>}>
        {secret ? <>
          <Notice tone="warning" dismissible={false} dismissLabel="Dismiss">This token is shown once. UAM keeps only its hash.</Notice>
          <SettingsField label="Token">
            <input readOnly autoFocus aria-label="Automation token" className="uam-field" value={secret} onFocus={event => event.currentTarget.select()} style={{ fontFamily: 'var(--font-mono)' }} />
          </SettingsField>
        </> : <>
          <SettingsField label="Name">
            <input ref={nameRef} aria-label="Token name" className="uam-field" value={name} placeholder="n8n homelab" maxLength={80} onChange={event => setName(event.currentTarget.value)} />
          </SettingsField>
          <SettingRow title="Start chats straight away" description="Off: chats wait in Active until you approve them."
            control={<Switch hideLabel label="Start chats straight away" checked={trusted} onChange={event => setTrusted(event.currentTarget.checked)} />} />
          <SettingsField label="Most Git access a request can ask for">
            <MenuSelect label="Most Git access a request can ask for" value={git} options={GIT_OPTIONS} onChange={setGit} />
          </SettingsField>
          <SettingsField label="Expires after">
            <MenuSelect label="Expires after" value={lifetime} options={LIFETIME_OPTIONS} onChange={setLifetime} />
          </SettingsField>
          <SettingsField label="Allowed workspaces">
            <div className="grid gap-1">
              {folders.map(folder => <SettingRow key={folder.id} title={folder.name} description={`${folder.directory} · ${folder.id}`}
                control={<Switch hideLabel label={`Allow ${folder.name}`} checked={workspaces.includes(folder.id)}
                  onChange={event => { const checked = event.currentTarget.checked; setWorkspaces(current => checked ? [...current, folder.id] : current.filter(value => value !== folder.id)) }} />} />)}
            </div>
          </SettingsField>
          {error && <Notice tone="error" dismissible={false} dismissLabel="Dismiss">{error}</Notice>}
        </>}
      </Dialog>
    </Presence>

    <Presence open={leaving}>{leaving && (secret
      ? <ConfirmDialog open settingsOwned title="Close without the token?" confirmLabel="Close anyway" cancelLabel="Keep open" onCancel={() => setLeaving(false)} onConfirm={close}>
        You cannot see it again.
      </ConfirmDialog>
      : <UnsavedChangesDialog title="Unsaved token" detail="This token has not been created." onStay={() => setLeaving(false)} onDiscard={close} />)}</Presence>

    <ConfirmDialog open={revoking !== null} tone="danger" title="Revoke this token?" label="Revoke automation token" confirmLabel="Revoke token"
      onCancel={() => setRevoking(null)} onConfirm={() => { if (revoking) void revoke(revoking) }}>
      Requests using {revoking?.name} are refused immediately. Chats it already created are kept.
    </ConfirmDialog>

    <ConfirmDialog open={regenerating !== null} tone="danger" title="Regenerate this token?" label="Regenerate automation token" confirmLabel="Regenerate token"
      onCancel={() => setRegenerating(null)} onConfirm={() => { if (regenerating) void regenerate(regenerating) }}>
      The current {regenerating?.name} token stops working immediately. Update anything that uses it with the new token. Its settings and chats are kept.
    </ConfirmDialog>
  </div>
}
