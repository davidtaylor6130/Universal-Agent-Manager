import { forwardRef, useEffect, useImperativeHandle, useRef, useState } from 'react'
import { Plus } from 'lucide-react'
import { Button, Chip, ConfirmDialog, Presence, Reveal, RowButton } from '../ui'
import { sendToCEF } from '../../ipc/cefBridge'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { SaveButton, SettingRow, SettingsField, SettingsLoading, SettingsSection, StatusMark } from './SettingsPrimitives'
import { UnsavedChangesDialog } from './UnsavedChangesDialog'
import { CUSTOM_ACP_ICONS, CustomAcpIcon } from './customAcpIcons'

/** One saved Custom ACP agent as the desktop app reports it (#523). */
export interface CustomAcpAgentView {
  id: string
  icon: string
  configured: boolean
  name: string
  displayName: string
  command: string
  arguments: string[]
  environment: { name: string; value: string }[]
  /** The exact command, quoted for reading only; UAM launches the argument array, never this text. */
  displayCommand: string
  fingerprint: string
  /** The program file the command finds now, or empty with `programError`. */
  program: string
  programError: string
  allowed: boolean
}

/** Every saved agent, the built-in icon ids and why the saved file could not be read at startup, if it could not. */
export interface CustomAcpAgentsView {
  agents: CustomAcpAgentView[]
  icons: string[]
  loadError: string
  /** The id of the agent a save just wrote. */
  savedId?: string
}

export interface CustomAcpAgentSettingsHandle { requestLeave: (next: () => void) => void }

interface Draft { displayName: string; icon: string; command: string; argumentsText: string; environmentText: string }

const NEW_AGENT = ''
const EMPTY_DRAFT: Draft = { displayName: '', icon: 'bot', command: '', argumentsText: '', environmentText: '' }

/** Dispatched on window after the agent list changes, so open agent pickers read it again. */
export const CUSTOM_ACP_AGENTS_CHANGED_EVENT = 'uam:custom-acp-agents-changed'

let loadErrorReported = false
/** Test hook: lets each case see the startup load error again. */
export function resetCustomAcpLoadErrorReport() { loadErrorReported = false }

const field = 'uam-field w-full'
const monoArea = { minHeight: 96, resize: 'vertical' as const, fontFamily: 'var(--font-mono)', fontSize: 'var(--fs-sm)' }

function draftFrom(view: CustomAcpAgentView | undefined): Draft {
  if (!view) return EMPTY_DRAFT
  return {
    displayName: view.displayName,
    icon: view.icon,
    command: view.command,
    argumentsText: view.arguments.join('\n'),
    environmentText: view.environment.map(({ name, value }) => `${name}=${value}`).join('\n'),
  }
}

/** One argument per line, kept exactly as typed; blank lines are ignored. */
export function parseArguments(text: string): string[] {
  return text.split(/\r?\n/).filter((line) => line.length > 0)
}

/** One NAME=value per line; the value is everything after the first `=`. Returns an error line instead when a line has no `=`. */
export function parseEnvironment(text: string): { name: string; value: string }[] | string {
  const variables: { name: string; value: string }[] = []
  for (const line of text.split(/\r?\n/)) {
    if (!line.trim()) continue
    const split = line.indexOf('=')
    if (split <= 0) return 'Write each environment variable on its own line as NAME=value.'
    variables.push({ name: line.slice(0, split).trim(), value: line.slice(split + 1) })
  }
  return variables
}

function isAgentView(value: unknown): value is CustomAcpAgentView {
  const view = value as CustomAcpAgentView
  return Boolean(view) && typeof view.id === 'string' && typeof view.icon === 'string' && typeof view.displayCommand === 'string' &&
    typeof view.fingerprint === 'string' && typeof view.allowed === 'boolean' && typeof view.program === 'string' &&
    Array.isArray(view.arguments) && Array.isArray(view.environment)
}

export function isCustomAcpAgentsView(value: unknown): value is CustomAcpAgentsView {
  const view = value as CustomAcpAgentsView
  return Boolean(view) && Array.isArray(view.agents) && view.agents.every(isAgentView) && Array.isArray(view.icons)
}

/**
 * Settings for the Custom ACP agents: any number, each with a name, a built-in icon, a command, arguments and
 * environment. The configuration lives only in these settings, and each agent's changed command must be allowed
 * here, after reading it, before its first launch. Allowing one agent never allows another.
 */
// Pure, so a build without the Custom ACP agent drops this component entirely.
export const CustomAcpAgentSettings = /* @__PURE__ */ forwardRef<CustomAcpAgentSettingsHandle>(function CustomAcpAgentSettings(_props, ref) {
  const [saved, setSaved] = useState<CustomAcpAgentsView | null>(null)
  /** The newest list, for an exit that was held back while its save changed it. */
  const latest = useRef(saved)
  latest.current = saved
  /** The agent being edited: an id, NEW_AGENT for one not saved yet, or null for none. */
  const [selectedId, setSelectedId] = useState<string | null>(null)
  const [draft, setDraft] = useState<Draft | null>(null)
  const [saving, setSaving] = useState(false)
  const [allowing, setAllowing] = useState(false)
  const [removing, setRemoving] = useState(false)
  const [confirmRemove, setConfirmRemove] = useState(false)
  const [exit, setExit] = useState<(() => void) | null>(null)
  const [showValues, setShowValues] = useState(false)
  const current = saved?.agents.find((agent) => agent.id === selectedId)
  const dirty = Boolean(saved && draft && selectedId !== null && JSON.stringify(draft) !== JSON.stringify(draftFrom(current)))
  const environment = draft ? parseEnvironment(draft.environmentText) : []
  const environmentError = typeof environment === 'string' ? environment : ''
  /** An agent needs a command; one already saved without it can still be renamed. */
  const saveBlocked = Boolean(environmentError) || (!draft?.command.trim() && (selectedId === NEW_AGENT || Boolean(current?.command.trim())))
  const icons = CUSTOM_ACP_ICONS.filter((icon) => saved?.icons.includes(icon.id))

  const select = (id: string | null, view: CustomAcpAgentsView | null = latest.current) => {
    setSelectedId(id)
    setShowValues(false)
    setDraft(id === null ? null : draftFrom(view?.agents.find((agent) => agent.id === id)))
  }

  useEffect(() => {
    let active = true
    void sendToCEF<CustomAcpAgentsView>({ action: 'getCustomAcpAgents' }).then((response) => {
      if (!active) return
      if (response.ok && isCustomAcpAgentsView(response.data)) {
        setSaved(response.data)
        if (response.data.agents.length === 1) select(response.data.agents[0].id, response.data)
        // Reported once per app run, not on every visit to the page.
        if (response.data.loadError && !loadErrorReported) {
          loadErrorReported = true
          reportAppFailure(response.data.loadError, 'The list shows no agents until you save one.')
        }
      } else reportAppFailure(response.error || 'The custom ACP agent settings could not be loaded.', 'Reopen Settings to try again.')
    })
    return () => { active = false }
  }, [])

  useEffect(() => {
    if (!dirty) return
    const guard = (event: BeforeUnloadEvent) => { event.preventDefault(); event.returnValue = '' }
    window.addEventListener('beforeunload', guard)
    return () => window.removeEventListener('beforeunload', guard)
  }, [dirty])

  const accept = (view: unknown, message: string, nextId: string | null) => {
    if (!isCustomAcpAgentsView(view)) {
      reportAppFailure('The custom ACP agent settings could not be read back.', 'Reopen Settings to check them.')
      return false
    }
    setSaved(view)
    latest.current = view
    window.dispatchEvent(new Event(CUSTOM_ACP_AGENTS_CHANGED_EVENT))
    select(nextId !== null && view.agents.some((agent) => agent.id === nextId) ? nextId : null, view)
    reportAppNotice(message, 'success')
    return true
  }

  const save = async (next?: () => void) => {
    if (!draft || selectedId === null || saving || saveBlocked || typeof environment === 'string') return
    setSaving(true)
    try {
      const response = await sendToCEF<CustomAcpAgentsView>({ action: 'setCustomAcpAgent', payload: {
        id: selectedId, displayName: draft.displayName, icon: draft.icon, command: draft.command, arguments: parseArguments(draft.argumentsText), environment,
      } })
      const savedId = response.ok && isCustomAcpAgentsView(response.data) ? response.data.savedId ?? selectedId : selectedId
      if (!response.ok) reportAppFailure(response.error || 'The custom ACP agent could not be saved.', 'Your changes are kept.')
      else if (accept(response.data, 'Custom ACP agent saved.', savedId) && next) { setExit(null); next() }
    } finally { setSaving(false) }
  }

  // Switching agents or leaving the page with unsaved edits asks first.
  const guarded = (next: () => void) => { if (saving) return; if (dirty) setExit(() => next); else next() }
  useImperativeHandle(ref, () => ({ requestLeave: guarded }))

  if (!saved) return <SettingsLoading label="Loading custom ACP agents" rows={4} />

  const refresh = async () => {
    const latest = await sendToCEF<CustomAcpAgentsView>({ action: 'getCustomAcpAgents' })
    if (latest.ok && isCustomAcpAgentsView(latest.data)) setSaved(latest.data)
  }

  const allow = async () => {
    if (!current) return
    setAllowing(true)
    try {
      const response = await sendToCEF<CustomAcpAgentsView>({ action: 'allowCustomAcpAgent', payload: { id: current.id, fingerprint: current.fingerprint, program: current.program } })
      if (response.ok) accept(response.data, `${current.name} command allowed.`, current.id)
      else {
        reportAppFailure(response.error || 'The custom ACP agent command could not be allowed.', 'Review the command and try again.')
        // The command or the program it finds may have changed; show the current one so it can be reviewed.
        await refresh()
      }
    } finally { setAllowing(false) }
  }

  const remove = async () => {
    if (!current) return
    setRemoving(true)
    try {
      const response = await sendToCEF<CustomAcpAgentsView>({ action: 'removeCustomAcpAgent', payload: { id: current.id } })
      if (response.ok) { setConfirmRemove(false); accept(response.data, `${current.name} removed.`, null) }
      else reportAppFailure(response.error || 'The custom ACP agent could not be removed.', 'It is still saved.')
    } finally { setRemoving(false) }
  }

  const set = (patch: Partial<Draft>) => draft && setDraft({ ...draft, ...patch })

  return (
    <div className="grid gap-0">
      <SettingsSection title="Custom ACP agents" actions={
        <Button size="sm" variant="secondary" leadingIcon={<Plus size={14} aria-hidden="true" />} disabled={saving || selectedId === NEW_AGENT}
          onClick={() => guarded(() => select(NEW_AGENT))}>Add agent</Button>
      }>
        <SettingRow title="Best effort" description="Works only with what each agent reports. No CLI View. Runs on this computer only." />
        {saved.agents.length === 0 && selectedId !== NEW_AGENT && <p className="uam-set-field__hint">No agents yet. Add one to start chats with it.</p>}
        <div role="list" aria-label="Custom ACP agents" className="grid gap-1">
          {saved.agents.map((agent) => (
            <div role="listitem" key={agent.id}>
              <RowButton selected={agent.id === selectedId} aria-current={agent.id === selectedId ? 'true' : undefined}
                className="uam-set-row flex w-full items-center gap-2" onClick={() => guarded(() => select(agent.id))}>
                <CustomAcpIcon id={agent.icon} />
                <span className="flex-1 truncate text-left">{agent.name}</span>
                <StatusMark tone={agent.allowed ? 'success' : 'error'} label={agent.allowed ? 'Allowed' : 'Needs approval'} />
              </RowButton>
            </div>
          ))}
        </div>
      </SettingsSection>
      <Reveal open={draft !== null}>
        {draft && (
          <SettingsSection title={selectedId === NEW_AGENT ? 'New agent' : current?.name ?? 'Agent'} actions={<>
              {current && <Button size="sm" variant="danger" disabled={saving || removing} onClick={() => setConfirmRemove(true)}>Remove agent</Button>}
              <Button size="sm" disabled={saving || (!dirty && selectedId !== NEW_AGENT)}
                onClick={() => selectedId === NEW_AGENT ? select(null) : setDraft(draftFrom(current))}>Discard</Button>
              <SaveButton saving={saving} disabled={(!dirty && selectedId !== NEW_AGENT) || saving || saveBlocked} onClick={() => void save()}>Save agent</SaveButton>
            </>}>
            <SettingsField label="Name" htmlFor="custom-acp-name">
              <input id="custom-acp-name" className={field} value={draft.displayName} placeholder="Custom ACP agent" maxLength={80} disabled={saving}
                onChange={(event) => set({ displayName: event.currentTarget.value })} />
            </SettingsField>
            <SettingsField label="Icon" htmlFor="custom-acp-icon">
              <div id="custom-acp-icon" role="group" aria-label="Icon" className="flex flex-wrap gap-1">
                {icons.map(({ id, label }) => (
                  <Chip key={id} size="sm" selected={draft.icon === id} aria-label={label} title={label} disabled={saving}
                    icon={<CustomAcpIcon id={id} />} onClick={() => set({ icon: id })} />
                ))}
              </div>
            </SettingsField>
            <SettingsField label="Command" htmlFor="custom-acp-command" hint="The program's name or full path. It is never run through a shell.">
              <input id="custom-acp-command" className={`${field} font-mono`} value={draft.command} spellCheck={false} autoComplete="off" disabled={saving}
                onChange={(event) => set({ command: event.currentTarget.value })} />
            </SettingsField>
            <SettingsField label="Arguments" htmlFor="custom-acp-arguments" hint="One per line, passed exactly as written.">
              <textarea id="custom-acp-arguments" className="uam-field uam-field--area w-full" rows={4} style={monoArea} value={draft.argumentsText} spellCheck={false} disabled={saving}
                onChange={(event) => set({ argumentsText: event.currentTarget.value })} />
            </SettingsField>
            <SettingsField label="Environment" htmlFor="custom-acp-environment" hint={environmentError || "One NAME=value per line, added to the agent's environment."}>
              <textarea id="custom-acp-environment" className="uam-field uam-field--area w-full" rows={3} style={monoArea} value={draft.environmentText} spellCheck={false} disabled={saving}
                aria-invalid={environmentError ? true : undefined} onChange={(event) => set({ environmentText: event.currentTarget.value })} />
            </SettingsField>
          </SettingsSection>
        )}
      </Reveal>
      <Reveal open={Boolean(current?.configured)}>
        {current && (
          <SettingsSection title="Command to run">
            <SettingRow
              title="Approval"
              description={current.allowed ? 'A new command, argument, variable or program needs a new approval.' : 'Read the command below, then allow it before the first launch.'}
              control={current.allowed
                ? <StatusMark tone="success" label="Allowed" />
                : <Button size="sm" variant="secondary" disabled={allowing || dirty || !current.program} aria-busy={allowing || undefined} onClick={() => void allow()}>Allow this command</Button>}
              status={dirty ? 'Save your changes to review the new command.' : current.programError || undefined}
            >
              <pre role="group" aria-label="Exact command" dir="ltr" className="uam-set-field__hint" style={{ whiteSpace: 'pre-wrap', wordBreak: 'break-all', fontFamily: 'var(--font-mono)', unicodeBidi: 'isolate' }}>{current.displayCommand}</pre>
              {current.program && <p className="uam-set-field__hint">Runs <code dir="ltr" style={{ unicodeBidi: 'isolate' }}>{current.program}</code>.</p>}
              {current.environment.length > 0 && (
                <div className="grid gap-1">
                  <div className="flex items-center gap-2">
                    <p className="uam-set-field__hint">Also sets these environment variables:</p>
                    <Button size="sm" variant="ghost" aria-pressed={showValues} onClick={() => setShowValues(!showValues)}>{showValues ? 'Hide values' : 'Show values'}</Button>
                  </div>
                  <pre role="group" aria-label="Environment to set" dir="ltr" className="uam-set-field__hint" style={{ whiteSpace: 'pre-wrap', wordBreak: 'break-all', fontFamily: 'var(--font-mono)', unicodeBidi: 'isolate' }}>
                    {current.environment.map(({ name, value }) => `${name}=${showValues ? value : '••••••'}`).join('\n')}
                  </pre>
                </div>
              )}
            </SettingRow>
          </SettingsSection>
        )}
      </Reveal>
      <ConfirmDialog open={confirmRemove && Boolean(current)} title={`Remove ${current?.name ?? 'agent'}?`} confirmLabel="Remove agent" busy={removing} settingsOwned
        onConfirm={() => void remove()} onCancel={() => setConfirmRemove(false)}>
        Chats that use this agent stop working and say so when you next send to them.
      </ConfirmDialog>
      <Presence open={Boolean(exit)}>{exit && <UnsavedChangesDialog title="Unsaved custom ACP agent" busy={saving} saveDisabled={saveBlocked}
        onStay={() => setExit(null)} onDiscard={() => { const next = exit; setExit(null); setDraft(draftFrom(current)); next() }} onSave={() => void save(exit)} />}</Presence>
    </div>
  )
})
