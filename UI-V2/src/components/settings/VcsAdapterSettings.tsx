import { Fragment, useEffect, useRef, useState, type ReactNode } from 'react'
import { Plus, Puzzle, TriangleAlert, X } from 'lucide-react'
import { Button, ConfirmDialog, IconButton, Reveal, Tooltip } from '../ui'
import { sendToCEF } from '../../ipc/cefBridge'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { SettingRow, SettingsField, SettingsLoading, SettingsSection, StatusMark } from './SettingsPrimitives'

/** One registered external VCS adapter as the desktop app reports it (#522, protocol v1). */
export interface VcsAdapterView {
  id: string
  name: string
  executable: string
  arguments: string[]
  /** The exact command, quoted for reading only; UAM launches the argument array, never this text. */
  displayCommand: string
  /** The folders whose every file the approval covers. */
  folders: string[]
  /** The current fingerprint of the command, program and folder; empty when they cannot be checked. */
  fingerprint: string
  allowed: boolean
  /** One plain line why the adapter cannot run, or empty. */
  problem: string
  /** Workspaces where it stopped three times within ten minutes and stays off until turned back on here. */
  turnedOffWorkspaces?: number
}

interface RegistryView { adapters: VcsAdapterView[] }
interface Draft { name: string; executable: string; argumentsText: string }

/** One argument per line, kept exactly as typed; a blank line inside is an empty argument, a final line break is not one. */
export const parseArguments = (text: string) => text === '' ? [] : text.replace(/\r?\n$/, '').split(/\r?\n/)

const emptyDraft: Draft = { name: '', executable: '', argumentsText: '' }
const field = 'uam-field w-full'
/** Monospace, wrapping between words and after path separators; only a single over-long token breaks inside itself. */
const commandStyle = { whiteSpace: 'pre-wrap', overflowWrap: 'break-word', fontFamily: 'var(--font-mono)', fontSize: 'var(--fs-sm)', unicodeBidi: 'isolate', margin: 0 } as const

/** Text with a line-break opportunity after each `/` or `\\`, so a path wraps at its separators rather than mid-name. */
function pathText(text: string): ReactNode {
  return text.split(/(?<=[/\\])/).map((part, index) => <Fragment key={index}>{index > 0 && <wbr />}{part}</Fragment>)
}

function isRegistryView(value: unknown): value is RegistryView {
  const view = value as RegistryView
  return Boolean(view) && Array.isArray(view.adapters) && view.adapters.every((adapter) =>
    typeof adapter?.id === 'string' && typeof adapter.name === 'string' && typeof adapter.displayCommand === 'string' &&
    typeof adapter.fingerprint === 'string' && Array.isArray(adapter.folders) && typeof adapter.allowed === 'boolean' && typeof adapter.problem === 'string')
}

/**
 * External version-control adapters on the Version control page: register a program with its arguments, allow it
 * after reading the exact command, or remove it. Version 1 is local and read-only; nothing here launches an adapter.
 */
export function VcsAdapterSettings() {
  const [adapters, setAdapters] = useState<VcsAdapterView[] | null>(null)
  const [draft, setDraft] = useState<Draft | null>(null)
  const [reviewing, setReviewing] = useState<VcsAdapterView | null>(null)
  const [removing, setRemoving] = useState<VcsAdapterView | null>(null)
  const [busy, setBusy] = useState(false)
  // Each row's Remove button, so focus has somewhere to go when a row's own button (Turn back on) disappears.
  const removeButtons = useRef(new Map<string, HTMLButtonElement>())
  const [focusRemoveOf, setFocusRemoveOf] = useState('')
  useEffect(() => {
    if (!focusRemoveOf) return
    removeButtons.current.get(focusRemoveOf)?.focus()
    setFocusRemoveOf('')
  }, [focusRemoveOf, adapters])
  const [error, setError] = useState('')

  useEffect(() => {
    let active = true
    void sendToCEF<RegistryView>({ action: 'getVcsAdapters' }).then((response) => {
      if (!active) return
      if (response.ok && isRegistryView(response.data)) setAdapters(response.data.adapters)
      else reportAppFailure(response.error || 'The VCS adapters could not be loaded.', 'Reopen Settings to try again.')
    })
    return () => { active = false }
  }, [])

  /** Sends one change; on success replaces the list and closes the dialog, on failure keeps the dialog open with the reason. */
  const run = async (action: string, payload: Record<string, unknown>, success: string) => {
    setBusy(true)
    setError('')
    try {
      const response = await sendToCEF<RegistryView>({ action, payload })
      if (response.ok && isRegistryView(response.data)) {
        setAdapters(response.data.adapters)
        reportAppNotice(success, 'success')
        return true
      }
      setError(response.error || 'The VCS adapter could not be changed.')
      return false
    } finally { setBusy(false) }
  }

  if (!adapters) return <SettingsLoading label="Loading VCS adapters" rows={2} />

  const closeDraft = () => { if (!busy) { setDraft(null); setError('') } }
  const add = async () => {
    if (!draft) return
    if (await run('addVcsAdapter', { name: draft.name.trim(), executable: draft.executable.trim(), arguments: parseArguments(draft.argumentsText) }, 'VCS adapter added.')) setDraft(null)
  }
  const allow = async () => {
    if (!reviewing) return
    const allowed = await run('approveVcsAdapter', { id: reviewing.id, fingerprint: reviewing.fingerprint }, `${reviewing.name} allowed.`)
    if (allowed) setReviewing(null)
    else {
      // The files may have changed while the dialog was open; show the current command so it can be reviewed again.
      const current = await sendToCEF<RegistryView>({ action: 'getVcsAdapters' })
      if (current.ok && isRegistryView(current.data)) {
        setAdapters(current.data.adapters)
        setReviewing(current.data.adapters.find((adapter) => adapter.id === reviewing.id) ?? null)
      }
    }
  }
  const turnOn = async (adapter: VcsAdapterView) => {
    if (busy) return
    const done = await run('turnOnVcsAdapter', { id: adapter.id }, `${adapter.name} is on again.`)
    if (done) setFocusRemoveOf(adapter.id)
    if (!done) reportAppFailure(`${adapter.name} could not be turned back on.`, 'Try again from Settings.')
  }
  const remove = async () => {
    if (removing && await run('removeVcsAdapter', { id: removing.id }, `${removing.name} removed.`)) setRemoving(null)
  }

  return (
    <>
      <SettingsSection title="Adapters" actions={<Button size="sm" variant="secondary" leadingIcon={<Plus size={14} />} onClick={() => { setError(''); setDraft(emptyDraft) }}>Add adapter</Button>}>
        <Reveal open={adapters.length === 0}><p className="uam-prov-sub">No adapters yet. An adapter adds another version-control system, read-only.</p></Reveal>
        {adapters.map((adapter) => (
          <SettingRow key={adapter.id} icon={<Puzzle size={15} aria-hidden />} title={adapter.name}
            description="Local workspaces only. Read-only."
            status={adapter.problem || adapter.turnedOffWorkspaces
              ? <span className="inline-flex items-center gap-1.5"><TriangleAlert size={13} aria-hidden style={{ color: 'var(--warning)', flexShrink: 0 }} />{adapter.problem || `Turned off in ${adapter.turnedOffWorkspaces === 1 ? 'one workspace' : `${adapter.turnedOffWorkspaces} workspaces`} after it stopped three times.`}</span>
              : undefined}
            control={<div className="flex items-center gap-2">
              {adapter.allowed
                ? <StatusMark tone="success" label="Allowed" />
                : adapter.fingerprint
                  ? <Button size="sm" variant="secondary" onClick={() => { setError(''); setReviewing(adapter) }}>Review and allow</Button>
                  // The reason it cannot be allowed is the row's warning line, which the row also links to the button.
                  : <Tooltip label={adapter.problem || 'This adapter cannot be checked yet.'}><span className="inline-flex"><Button size="sm" variant="secondary" disabled>Review and allow</Button></span></Tooltip>}
              {adapter.turnedOffWorkspaces ? <Button size="sm" variant="secondary" disabled={busy} onClick={() => { void turnOn(adapter) }}>Turn back on</Button> : null}
              <IconButton ref={(element) => { if (element) removeButtons.current.set(adapter.id, element); else removeButtons.current.delete(adapter.id) }}
                size="sm" icon={<X size={14} />} label={`Remove ${adapter.name}`} onClick={() => { setError(''); setRemoving(adapter) }} />
            </div>} />
        ))}
      </SettingsSection>
      <ConfirmDialog open={Boolean(draft)} settingsOwned tone="primary" title="Add a VCS adapter" confirmLabel="Add" busy={busy} error={error || undefined}
        confirmDisabled={!draft?.name.trim() || !draft?.executable.trim()} onConfirm={() => void add()} onCancel={closeDraft}>
        {draft && <div className="grid gap-2">
          <SettingsField label="Name" htmlFor="vcs-adapter-name">
            <input id="vcs-adapter-name" className={field} value={draft.name} maxLength={40} disabled={busy} placeholder="Perforce"
              onChange={(event) => setDraft({ ...draft, name: event.currentTarget.value })} />
          </SettingsField>
          <SettingsField label="Program" htmlFor="vcs-adapter-program" hint="Full path, in a folder of its own outside every workspace.">
            <input id="vcs-adapter-program" className={`${field} font-mono`} value={draft.executable} spellCheck={false} autoComplete="off" disabled={busy}
              onChange={(event) => setDraft({ ...draft, executable: event.currentTarget.value })} />
          </SettingsField>
          <SettingsField label="Arguments" htmlFor="vcs-adapter-arguments" hint="One per line, passed exactly as written.">
            <textarea id="vcs-adapter-arguments" className="uam-field uam-field--area w-full font-mono" rows={3} value={draft.argumentsText} spellCheck={false} disabled={busy}
              onChange={(event) => setDraft({ ...draft, argumentsText: event.currentTarget.value })} />
          </SettingsField>
        </div>}
      </ConfirmDialog>
      <ConfirmDialog open={Boolean(reviewing)} settingsOwned tone="primary" title={`Allow ${reviewing?.name ?? 'adapter'}?`} confirmLabel="Allow" busy={busy} error={error || undefined}
        confirmDisabled={!reviewing?.fingerprint} onConfirm={() => void allow()} onCancel={() => { if (!busy) setReviewing(null) }}>
        {reviewing && <div className="grid gap-2">
          <p>UAM will run this command for local workspaces that use the adapter.</p>
          {/* The program, then one argument per line, exactly as UAM passes them. */}
          <div role="group" aria-label="Exact command" dir="ltr" style={commandStyle}>
            {[reviewing.executable, ...reviewing.arguments].map((part, index) => <div key={index} style={index > 0 ? { paddingInlineStart: '1.5em' } : undefined}>{part === '' ? '""' : pathText(part)}</div>)}
          </div>
          <p>Any change to the program or to a file in {reviewing.folders.map((folder, index) => <span key={folder}>{index > 0 && ' or '}<code dir="ltr" style={{ ...commandStyle, display: 'inline' }}>{pathText(folder)}</code></span>)} asks again.</p>
        </div>}
      </ConfirmDialog>
      <ConfirmDialog open={Boolean(removing)} settingsOwned title={`Remove ${removing?.name ?? 'adapter'}?`} confirmLabel="Remove" busy={busy} error={error || undefined}
        onConfirm={() => void remove()} onCancel={() => { if (!busy) setRemoving(null) }}>
        Workspaces that use it lose its status and history.
      </ConfirmDialog>
    </>
  )
}
