import { forwardRef, useCallback, useEffect, useImperativeHandle, useRef, useState } from 'react'
import { Bot, FileText, Pencil, Plus, X } from 'lucide-react'
import { useAppStore } from '../../store/useAppStore'
import { sendToCEF } from '../../ipc/cefBridge'
import { Badge, Button, ConfirmDialog, Dialog, EXIT_MS, IconButton, MenuSelect, Notice, Presence, motionAllowed, scaledMs, usePresence, Reveal } from '../ui'
import { SaveButton, SettingRow, SettingsField, SettingsLoading, SettingsSection } from './SettingsPrimitives'
import './provider-settings.css'
import { UnsavedChangesDialog } from './UnsavedChangesDialog'
import { failureDetail, reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { AGENT_SCOPE_LABEL, agentKey, listAgentDefinitions, type AgentDefinition } from './agentDefinitions'
import { AgentPermissionFields } from './AgentPermissionFields'
import { ChipAdd, ChipList, type ChipOption } from './ChipPicker'
import { agentCommandListError, agentPermissionSummary, agentStartProblem, cleanCommandList, type AgentPermissions } from '../../types/permissionRules'
import type { AgentDefinitionScope } from '../../store/useAppStore'

/** The names UAM saves (ValidId in agent_definition_service.cpp), and the same rule in words. */
const AGENT_NAME = /^[a-z0-9](?:[a-z0-9-]{0,62}[a-z0-9])?$/
const AGENT_NAME_RULE = 'Use up to 64 lowercase letters, numbers or dashes, with no dash at either end.'
const same = (left: unknown, right: unknown) => JSON.stringify(left) === JSON.stringify(right)

type Agent = AgentDefinition
type InstructionEditor = { path: string; content: string; original: string; loading: boolean; readFailed: boolean; error: string }
const blankAgent = (): Agent => ({ id: '', description: '', mode: 'primary', workspaceAccess: 'write', skills: [], delegates: [], instructions: '', builtIn: false, scope: 'global', allowCommands: [], denyCommands: [], outsideReads: '' })
/** How long a just-imported agent's row stays highlighted. */
const HIGHLIGHT_MS = 4000
const field = 'uam-field w-full'
const USED_AS = [
  { value: 'primary', label: 'Chat agent', detail: 'Pick it as the agent for a chat.' },
  { value: 'subagent', label: 'Helper', detail: 'Other agents can delegate work to it.' },
  { value: 'both', label: 'Both', detail: 'A chat agent that helpers can also use.' },
]
/** The first-agent walkthrough asks for the same fields as the editor, one question at a time. */
const GUIDE_STEPS = ['Name it', 'Choose what it may do', 'Say how it works'] as const
const fileName = (path: string) => path.split(/[\\/]/).pop() || path

/** Shared instructions, default agent, default skills and agents, and the agent store. Installed natively at every provider launch, local and SSH. */
export interface CentralProviderSettingsHandle { requestLeave(next: () => void): void }
/** A just-imported agent to scroll to, focus and highlight once the list shows it; `nonce` tells repeated imports apart. */
export type CentralAgentHighlight = { id: string; scope: AgentDefinitionScope; nonce: number }
export const CentralProviderSettings = forwardRef<CentralProviderSettingsHandle, { highlightAgent?: CentralAgentHighlight | null; onHighlightShown?: () => void }>(function CentralProviderSettings({ highlightAgent = null, onHighlightShown }, ref) {
  const saved = useAppStore(state => state.centralProviderConfiguration)
  const activeSessionId = useAppStore(state => state.activeSessionId)
  const skills = useAppStore(state => state.markdownStoreEntries)
  const [instructionFiles, setInstructionFiles] = useState(saved.instructionFiles ?? [])
  const [defaultAgents, setDefaultAgents] = useState(saved.defaultAgents ?? [])
  const [defaultSkills, setDefaultSkills] = useState(saved.defaultSkills ?? [])
  const [defaultAgentId, setDefaultAgentId] = useState(saved.defaultAgentId)
  const [agents, setAgents] = useState<Agent[]>([])
  const [agentsLoaded, setAgentsLoaded] = useState(false)
  const [agentErrors, setAgentErrors] = useState<string[]>([])
  const [commandLimitsRunHere, setCommandLimitsRunHere] = useState(false)
  const [editing, setEditing] = useState<{ draft: Agent; isNew: boolean; guideStep?: number; customLimits?: AgentPermissions } | null>(null)
  const [busy, setBusy] = useState(false)
  const [saving, setSaving] = useState<'defaults' | 'agent' | null>(null)
  const [pendingDelete, setPendingDelete] = useState<string | null>(null)
  const [pendingExit, setPendingExit] = useState<{ next: () => void } | null>(null)
  const [agentExitPrompt, setAgentExitPrompt] = useState(false)
  const [removingKeys, setRemovingKeys] = useState<Set<string>>(() => new Set())
  const editingOriginal = useRef<Agent | null>(null)
  const [instructionEditor, setInstructionEditor] = useState<InstructionEditor | null>(null)
  const instructionRequest = useRef(0)
  const instructionOperation = useRef(false)
  const instructionTrigger = useRef<HTMLButtonElement | null>(null)
  const instructionTextarea = useRef<HTMLTextAreaElement | null>(null)
  const instructionRetry = useRef<HTMLButtonElement | null>(null)
  const [instructionFocusRequest, setInstructionFocusRequest] = useState(0)
  const instructionPresence = usePresence(instructionEditor !== null)
  const lastInstructionEditor = useRef<InstructionEditor | null>(null)
  if (instructionEditor) lastInstructionEditor.current = instructionEditor
  const shownEditor = instructionEditor ?? lastInstructionEditor.current
  useEffect(() => () => { ++instructionRequest.current }, [])
  useEffect(() => {
    if (!instructionEditor) instructionTrigger.current?.focus()
  }, [instructionEditor?.path])
  useEffect(() => {
    if (instructionFocusRequest && !pendingExit && !editing && !pendingDelete) (instructionTextarea.current || instructionRetry.current)?.focus()
  }, [instructionFocusRequest])
  const instructionDirty = Boolean(instructionEditor && instructionEditor.content !== instructionEditor.original)

  // The store lists global agents and, when a chat is open, the agents saved in that chat's workspace.
  const agentsRequest = useRef(0)
  const loadAgents = useCallback(async () => {
    const request = ++agentsRequest.current
    const result = await listAgentDefinitions(activeSessionId)
    if (request !== agentsRequest.current) return
    if (result.ok) { setAgents(result.agents); setAgentErrors(result.errors); setCommandLimitsRunHere(result.commandLimitsRunHere) }
    else setAgentErrors([result.error])
    setAgentsLoaded(true)
  }, [activeSessionId])
  useEffect(() => () => { ++agentsRequest.current }, [])
  const [highlightedKey, setHighlightedKey] = useState<string | null>(null)
  const agentRows = useRef(new Map<string, HTMLDivElement>())
  // Reveal a just-imported agent: scroll to its row, focus its first action and tint the row briefly.
  useEffect(() => {
    if (!highlightAgent || !agentsLoaded) return
    const key = agentKey(highlightAgent)
    const row = agentRows.current.get(key)
    onHighlightShown?.()
    // Not listed (for example a workspace agent while no chat is open): drop the request rather than highlight it later.
    if (!row) return
    setHighlightedKey(key)
    row.scrollIntoView?.({ block: 'center', behavior: motionAllowed() ? 'smooth' : 'auto' })
    row.querySelector<HTMLButtonElement>('button:not(:disabled)')?.focus({ preventScroll: true })
  }, [highlightAgent?.nonce, agentsLoaded, agents])
  useEffect(() => {
    if (!highlightedKey) return
    const timer = window.setTimeout(() => setHighlightedKey(null), HIGHLIGHT_MS)
    return () => window.clearTimeout(timer)
  }, [highlightedKey])
  useEffect(() => { void loadAgents(); void useAppStore.getState().refreshMarkdownStore() }, [loadAgents])

  const run = async (action: () => Promise<{ ok: boolean; error?: string }>, success: string, save: 'defaults' | 'agent' | null = null) => {
    setBusy(true); setSaving(save)
    const failedMessage = save === 'defaults' ? 'Provider defaults were not saved.' : save === 'agent' ? 'The agent was not saved.' : 'The change was not saved.'
    try {
      const result = await action()
      if (result.ok) reportAppNotice(success, 'success')
      else reportAppFailure(failedMessage, failureDetail(result.error, 'Your changes are kept. Try again.'))
      return result.ok
    }
    catch { reportAppFailure(failedMessage, 'Your changes are kept. Try again.'); return false }
    finally { setBusy(false); setSaving(null) }
  }
  const startEditing = (next: { draft: Agent; isNew: boolean; guideStep?: number } | null) => { editingOriginal.current = next ? { ...next.draft } : null; setAgentExitPrompt(false); setEditing(next) }
  const draftId = editing ? editing.draft.id.trim().toLowerCase() : ''
  // New agents are saved for all workspaces; a workspace agent with the same name keeps overriding it in that workspace.
  const nameError = !editing?.isNew ? '' : !draftId ? 'Enter a name.' : !AGENT_NAME.test(draftId) ? AGENT_NAME_RULE : ['build', 'plan'].includes(draftId) || agents.some(agent => agent.scope === 'global' && agent.id === draftId) ? `An agent named ${draftId} already exists.` : ''
  const commandError = editing ? agentCommandListError(editing.draft.allowCommands, true) || agentCommandListError(editing.draft.denyCommands, false) : ''
  // An agent no chat could start is not saved; one saved earlier still opens so it can be fixed.
  // Saving Defaults turns Central setup on, which ends the listed answer, so it is read again each time.
  const limitsRunHere = () => commandLimitsRunHere && !useAppStore.getState().centralProviderConfiguration.enabled
  const startError = editing ? agentStartProblem(editing.draft, limitsRunHere())?.short ?? '' : ''
  const agentBlocked = Boolean(nameError || commandError || startError)
  const agentDirty = Boolean(editing && !same(editing.draft, editingOriginal.current))
  const saveAgent = async () => {
    if (!editing || agentBlocked) return false
    // The leave dialog saves Defaults first. Back in the editor, its footer says why this agent cannot start any more;
    // the guide's first step has no such footer, so it moves on to its permissions.
    if (agentStartProblem(editing.draft, limitsRunHere())) {
      setPendingExit(null)
      setEditing(current => current && (current.guideStep === 0 ? { ...current, guideStep: 1 } : current))
      return false
    }
    const { scope: _scope, ...fields } = editing.draft
    const draft = { ...fields, id: draftId, description: editing.draft.description.trim(), allowCommands: cleanCommandList(fields.allowCommands), denyCommands: cleanCommandList(fields.denyCommands), outsideReads: fields.outsideReads ?? '', isNew: editing.isNew }
    if (!await run(() => sendToCEF({ action: 'saveAgentDefinition', payload: draft }), `Agent ${draft.id} saved.`, 'agent')) return false
    startEditing(null); await loadAgents()
    return true
  }
  // Keeps a removed row mounted through its exit (Reveal), then runs the removal; the row returns if the removal fails.
  const exitRow = async (key: string, remove: () => Promise<boolean> | boolean) => {
    if (!motionAllowed()) return remove()
    setRemovingKeys(current => new Set([...current, key]))
    await new Promise(resolve => window.setTimeout(resolve, scaledMs(EXIT_MS)))
    try { return await remove() }
    finally { setRemovingKeys(current => { const next = new Set(current); next.delete(key); return next }) }
  }
  const deleteAgent = async (id: string) => {
    const removed = await exitRow(`agent:${agentKey({ id, scope: 'global' })}`, () => run(() => sendToCEF({ action: 'deleteAgentDefinition', payload: { id } }), `Agent ${id} deleted.`))
    if (removed) {
      if (editing?.draft.id === id) startEditing(null)
      setPendingDelete(null)
      await loadAgents()
    }
  }
  const defaultsDirty = !same(instructionFiles, saved.instructionFiles) || !same(defaultSkills, saved.defaultSkills ?? []) || !same(defaultAgents, saved.defaultAgents ?? []) || defaultAgentId !== saved.defaultAgentId
  const saveDefaults = () => run(() => {
    const store = useAppStore.getState()
    return store.setCentralProviderConfiguration({ ...store.centralProviderConfiguration, enabled: true, instructionFiles, defaultSkills, defaultAgents, defaultAgentId })
  }, 'Saved. New and restarted chats get this setup.', 'defaults')
  const undoDefaults = () => { setInstructionFiles(saved.instructionFiles); setDefaultSkills(saved.defaultSkills ?? []); setDefaultAgents(saved.defaultAgents ?? []); setDefaultAgentId(saved.defaultAgentId) }
  const dirty = defaultsDirty || agentDirty || instructionDirty
  useImperativeHandle(ref, () => ({ requestLeave(next) {
    if (busy || instructionOperation.current) return
    if (dirty) setPendingExit({ next })
    else next()
  } }))
  useEffect(() => {
    if (!dirty) return
    const guard = (event: BeforeUnloadEvent) => { event.preventDefault(); event.returnValue = '' }
    window.addEventListener('beforeunload', guard)
    return () => window.removeEventListener('beforeunload', guard)
  }, [dirty])
  // Shared defaults apply to every workspace, so they offer only agents saved for all workspaces.
  const globalAgents = agents.filter(agent => agent.scope === 'global')
  const primaryAgents = globalAgents.filter(agent => agent.mode !== 'subagent')
  // A global and a workspace agent can share a name; their action and dialog names then say which scope they belong to.
  const agentAccessibleName = (agent: Agent) => agents.filter(other => other.id === agent.id).length > 1
    ? `${agent.id} (${AGENT_SCOPE_LABEL[agent.scope].toLowerCase()})`
    : agent.id
  const skillName = (entry: typeof skills[number]) => entry.commandName || entry.title
  const skillOptions: ChipOption[] = skills.map(entry => ({ value: skillName(entry), label: entry.title, group: entry.group || 'Ungrouped' }))
  const agentOptions: ChipOption[] = globalAgents.filter(agent => !agent.builtIn).map(agent => ({ value: agent.id, label: agent.id, group: agent.mode === 'subagent' ? 'Helpers' : 'Chat agents' }))
  const defaultAgentChoices = [
    ...primaryAgents.map(agent => ({ value: agent.id, label: agent.id, description: agent.description })),
    ...(primaryAgents.some(agent => agent.id === defaultAgentId) ? [] : [{ value: defaultAgentId, label: `${defaultAgentId} (not found)` }]),
  ]
  const addInstructionFile = async () => {
    const path = await useAppStore.getState().browseProviderAgentImport(instructionFiles[instructionFiles.length - 1] ?? '')
    if (path && !instructionFiles.includes(path)) setInstructionFiles([...instructionFiles, path])
  }
  const openInstructionFile = async (path: string) => {
    if (busy || instructionOperation.current || instructionDirty || !saved.instructionFiles.includes(path)) return
    const request = ++instructionRequest.current
    instructionOperation.current = true
    setBusy(true)
    setInstructionEditor({ path, content: '', original: '', loading: true, readFailed: false, error: '' })
    try {
      const response = await sendToCEF<{ path: string; content: string }>({ action: 'readCentralInstructionFile', payload: { path } })
      if (request !== instructionRequest.current) return
      if (!response.ok || response.data?.path !== path || typeof response.data.content !== 'string') {
        setInstructionEditor({ path, content: '', original: '', loading: false, readFailed: true, error: response.error || 'Could not open this instruction file.' })
      } else setInstructionEditor({ path, content: response.data.content, original: response.data.content, loading: false, readFailed: false, error: '' })
    } catch {
      if (request === instructionRequest.current) setInstructionEditor({ path, content: '', original: '', loading: false, readFailed: true, error: 'Could not open this instruction file.' })
    } finally {
      if (request === instructionRequest.current) { instructionOperation.current = false; setBusy(false); setInstructionFocusRequest(current => current + 1) }
    }
  }
  const saveInstructionFile = async () => {
    if (busy || instructionOperation.current || !instructionEditor || !instructionDirty) return false
    const draft = instructionEditor
    if (!useAppStore.getState().centralProviderConfiguration.instructionFiles.includes(draft.path)) {
      setInstructionEditor({ ...draft, error: 'This file is no longer in central setup. Your changes are retained.' })
      return false
    }
    const request = ++instructionRequest.current
    instructionOperation.current = true
    setBusy(true)
    setInstructionEditor({ ...draft, error: '' })
    try {
      const response = await sendToCEF<{ path: string; content: string }>({ action: 'saveCentralInstructionFile', payload: { path: draft.path, content: draft.content, expectedContent: draft.original } })
      if (request !== instructionRequest.current) return false
      if (!response.ok || response.data?.path !== draft.path || response.data.content !== draft.content) {
        setInstructionEditor({ ...draft, error: response.error || 'Could not confirm the save. Your changes are retained.' })
        return false
      }
      setInstructionEditor({ ...draft, original: draft.content, error: '' })
      return true
    } catch {
      if (request === instructionRequest.current) setInstructionEditor({ ...draft, error: 'Could not save this file. Your changes are retained.' })
      return false
    } finally {
      if (request === instructionRequest.current) { instructionOperation.current = false; setBusy(false); setInstructionFocusRequest(current => current + 1) }
    }
  }
  // Unsaved agent edits ask inside the editor footer; a dialog must not open on top of the editor overlay.
  const closeEditor = () => { if (busy) return; if (agentExitPrompt) setAgentExitPrompt(false); else if (agentDirty) setAgentExitPrompt(true); else startEditing(null) }

  if (!agentsLoaded) return <SettingsLoading label="Loading agents" rows={3} />

  const leaveDialog = <Presence open={pendingExit !== null}>{pendingExit && <UnsavedChangesDialog
    title="Save central setup changes?"
    busy={busy} error={instructionDirty && instructionEditor?.error ? instructionEditor.error : undefined}
    onStay={() => setPendingExit(null)}
    onDiscard={() => { undoDefaults(); setInstructionEditor(null); startEditing(null); const next = pendingExit.next; setPendingExit(null); next() }}
    onSave={!(agentDirty && agentBlocked) ? async () => {
      if (instructionDirty && !await saveInstructionFile()) return
      if (defaultsDirty && !await saveDefaults()) return
      if (agentDirty && !await saveAgent()) return
      const next = pendingExit.next; setPendingExit(null); next()
    } : undefined}
  />}</Presence>
  return <div className="grid gap-0" style={{ color: 'var(--text)' }}>
    {leaveDialog}
    <ConfirmDialog open={pendingDelete !== null} title={`Delete ${pendingDelete ? agentAccessibleName({ ...blankAgent(), id: pendingDelete }) : 'agent'}?`} confirmLabel="Delete agent" busy={busy} onCancel={() => setPendingDelete(null)} onConfirm={() => { if (pendingDelete) void deleteAgent(pendingDelete) }}>This removes the agent from the UAM agent store.</ConfirmDialog>
    <SettingsSection title="Shared instructions"
      actions={<Button size="sm" leadingIcon={<Plus size={14} />} disabled={busy} onClick={() => void addInstructionFile()}>Choose file…</Button>}>
      <Reveal open={instructionFiles.length === 0}><p className="uam-prov-sub">No instruction files. Choose an AGENTS.md file to share.</p></Reveal>
      {instructionFiles.map(path => <Reveal key={path} open={!removingKeys.has(`instruction:${path}`)}><SettingRow icon={<FileText size={15} aria-hidden />} title={fileName(path)}
        description={<span className="uam-prov-detail">{path}</span>}
        control={<>
          <IconButton size="sm" icon={<Pencil size={14} />} label={`Edit ${fileName(path)}`} disabled={busy || instructionDirty || !saved.instructionFiles.includes(path)} onClick={event => { instructionTrigger.current = event.currentTarget; void openInstructionFile(path) }} />
          <IconButton size="sm" icon={<X size={14} />} label={`Remove ${fileName(path)}`} disabled={busy || instructionEditor?.path === path} onClick={() => void exitRow(`instruction:${path}`, () => { setInstructionFiles(instructionFiles.filter(item => item !== path)); return true })} />
        </>}>
        {instructionPresence.mounted && shownEditor?.path === path && <div className="uam-central-editor uam-presence grid gap-3" data-state={instructionPresence.closing ? 'closed' : 'open'}>
          <Reveal open={shownEditor.loading}><SettingsLoading label="Opening instruction file" rows={3} /></Reveal>
          <Reveal open={!shownEditor.loading} className="grid gap-3"><>
            <Reveal open={!!(shownEditor.error)}><Notice key={shownEditor.error} tone="error" dismissLabel="Dismiss">{shownEditor.error}</Notice></Reveal>
            <Reveal open={!shownEditor.readFailed}><SettingsField label={fileName(path)}>
              <textarea ref={instructionTextarea} aria-label="Instruction file contents" className={`${field} uam-field--area`} rows={12} spellCheck={false} disabled={busy} style={{ minHeight: 180, fontFamily: 'var(--font-mono)' }} value={shownEditor.content} onChange={event => setInstructionEditor({ ...shownEditor, content: event.currentTarget.value })} />
            </SettingsField></Reveal>
            <div className="flex justify-end gap-2">
              <Button size="sm" disabled={busy} onClick={() => setInstructionEditor(null)}>{instructionDirty ? 'Discard file changes' : 'Close file'}</Button>
              <Reveal open={shownEditor.readFailed}><Button ref={instructionRetry} size="sm" disabled={busy} onClick={() => void openInstructionFile(path)}>Retry</Button></Reveal>
              <Button size="sm" variant="primary" disabled={busy || !instructionDirty} onClick={() => void saveInstructionFile()}>Save file</Button>
            </div>
          </></Reveal>
        </div>}
      </SettingRow></Reveal>)}
      <Reveal open={!!(saved.instructions)}><SettingRow title="Older typed instructions" description="Still applied. Choosing files does not remove them." /></Reveal>
    </SettingsSection>

    <SettingsSection title="Defaults"
      actions={<SaveButton saving={saving === 'defaults'} loading={busy} disabled={busy || (saved.enabled && !defaultsDirty)} onClick={() => void saveDefaults()}>Save</SaveButton>}>
      <SettingRow title="Default agent for new chats"
        control={<MenuSelect label="Default agent for new chats" value={defaultAgentId} disabled={busy} options={defaultAgentChoices} onChange={setDefaultAgentId} />} />
      <Reveal open={skills.length === 0}><p className="uam-prov-sub">No skills yet. Add skills in the Skills page first.</p></Reveal>
      <Reveal open={skills.length > 0}><SettingRow title="Skills on every agent" description={defaultSkills.length ? undefined : 'None chosen.'}
          control={<ChipAdd label="skill" values={defaultSkills} options={skillOptions} onChange={setDefaultSkills} disabled={busy} />}>
          <Reveal open={defaultSkills.length > 0}><ChipList label="default skills" values={defaultSkills} options={skillOptions} onChange={setDefaultSkills} disabled={busy} /></Reveal>
        </SettingRow></Reveal>
      <SettingRow title="Agents on every provider" description={defaultAgents.length ? undefined : 'None chosen.'}
        control={<ChipAdd label="agent" values={defaultAgents} options={agentOptions} onChange={setDefaultAgents} disabled={busy} />}>
        <Reveal open={defaultAgents.length > 0}><ChipList label="default agents" values={defaultAgents} options={agentOptions} onChange={setDefaultAgents} disabled={busy} /></Reveal>
      </SettingRow>
    </SettingsSection>

    <SettingsSection title="Agent store"
      actions={<Button size="sm" leadingIcon={<Plus size={14} />} disabled={busy} onClick={() => startEditing({ draft: blankAgent(), isNew: true })}>Add agent</Button>}>
      <Reveal open={agentErrors.length > 0}>{agentErrors.map(error => <Notice key={error} tone="error" title="Some agents could not be read" dismissLabel="Dismiss">{error}</Notice>)}</Reveal>
      <Reveal open={agentErrors.length === 0 && !agents.some(agent => !agent.builtIn)}><SettingRow title="Create your first agent" description="Three steps: name it, choose what it may do, say how it works."
        control={<Button size="sm" disabled={busy} onClick={() => startEditing({ draft: blankAgent(), isNew: true, guideStep: 0 })}>Start</Button>} /></Reveal>
      <Reveal open={agents.length === 0}><p className="uam-prov-sub">No agents yet. Add one to give every provider a helper.</p></Reveal>
      {agents.map(agent => {
        const key = agentKey(agent)
        const delegateOnly = agent.mode === 'subagent'
        // Workspace agents live in that workspace's .uam/agents folder; this store edits only agents saved for all workspaces.
        const readOnly = agent.builtIn || agent.scope === 'workspace'
        const usedAs = USED_AS.find(option => option.value === agent.mode)
        const name = agentAccessibleName(agent)
        const permissions = agent.builtIn ? '' : agentPermissionSummary(agent)
        return <Reveal key={key} open={!removingKeys.has(`agent:${key}`)}>
          <div className="uam-central-agent" data-highlighted={highlightedKey === key || undefined}
            ref={element => { if (element) agentRows.current.set(key, element); else agentRows.current.delete(key) }}>
            <SettingRow icon={<Bot size={15} aria-hidden />}
              title={<span className="uam-central-agent__title">
                <span className="truncate">{agent.id}</span>
                {!agent.builtIn && <Badge>{AGENT_SCOPE_LABEL[agent.scope]}</Badge>}
                {delegateOnly && <Badge>Delegate-only</Badge>}
                {permissions && <Badge>{permissions}</Badge>}
              </span>}
              description={[delegateOnly ? undefined : usedAs?.label, agent.builtIn ? 'Built in' : agent.description || 'No description yet'].filter(Boolean).join(' · ')}
              control={<>
                <IconButton size="sm" icon={<Pencil size={14} />} label={readOnly ? `View ${name}` : `Edit ${name}`} disabled={busy} onClick={() => startEditing({ draft: { ...agent }, isNew: false })} />
                {!readOnly && <IconButton size="sm" icon={<X size={14} />} label={`Delete agent ${name}`} disabled={busy} onClick={() => setPendingDelete(agent.id)} />}
              </>} />
          </div>
        </Reveal>
      })}
    </SettingsSection>

    <Presence open={editing !== null}>
      {editing && (() => {
          const { draft, isNew, guideStep } = editing
          const guided = guideStep !== undefined
          const lastStep = !guided || guideStep === GUIDE_STEPS.length - 1
          const goToStep = (step: number) => setEditing(current => current && { ...current, guideStep: step })
          // Says why Next or Save is unavailable; a refused command list explains itself beside its field.
          const missing = guideStep === 0 ? nameError || (draft.description.trim() ? '' : 'Enter a description.')
            : guideStep === 1 ? startError
              : guideStep === 2 ? startError || (draft.instructions.trim() ? '' : 'Enter instructions.')
                : nameError || startError
          // A step opens the next one only when its own answers are ready.
          const stepReady = !missing && !(guideStep === 1 && commandError)
          // Built-in and workspace agents open read-only: saving here would write an agent for all workspaces instead.
          const builtIn = draft.builtIn || draft.scope === 'workspace'
          const set = (change: Partial<Agent>) => setEditing(current => current && { ...current, draft: { ...current.draft, ...change } })
          const instructions = <SettingsField label="Instructions">
            <textarea aria-label="Instructions" className={`${field} uam-field--area`} rows={10} style={{ minHeight: 160, fontFamily: "var(--font-mono)", fontSize: "var(--fs-sm)" }} value={draft.instructions} disabled={busy || builtIn} onChange={event => set({ instructions: event.currentTarget.value })} />
          </SettingsField>
          return <Dialog size="lg" zIndex={60} busy={busy} label={isNew ? 'New agent' : `${builtIn ? 'View' : 'Edit'} ${agentAccessibleName(draft)}`}
            title={isNew ? 'New agent' : builtIn ? draft.id : `Edit ${draft.id}`} closeLabel="Close agent editor" onClose={closeEditor}
            description={!builtIn || draft.scope === 'workspace' ? <>
              {guided
                ? <p className="uam-prov-sub" role="status">{`Step ${guideStep + 1} of ${GUIDE_STEPS.length}: ${GUIDE_STEPS[guideStep]}`}</p>
                : !builtIn && <p className="uam-prov-sub">Changes apply to new chats.</p>}
              {draft.scope === 'workspace' && <p className="uam-prov-sub">Saved in this workspace. Edit its file in the workspace's .uam/agents folder.</p>}
            </> : undefined}
            actions={<>
              <Reveal open={builtIn} className="flex items-center justify-end gap-2">
                <Button size="sm" onClick={closeEditor}>Close</Button>
              </Reveal>
              <Reveal open={!builtIn && agentExitPrompt} className="flex min-w-0 flex-1 items-center justify-end gap-2">
                <p className="mr-auto text-sm" role="status">Save agent changes? {startError || 'Your changes have not been saved.'}</p>
                <Button size="sm" onClick={() => setAgentExitPrompt(false)}>Keep editing</Button>
                <Button size="sm" variant="secondary" onClick={() => startEditing(null)}>Discard</Button>
                <SaveButton saving={saving === 'agent'} loading={busy} disabled={busy || agentBlocked} onClick={() => void saveAgent()}>Save agent</SaveButton>
              </Reveal>
              <Reveal open={!builtIn && !agentExitPrompt} className="flex min-w-0 flex-1 items-center justify-end gap-2">
                <p className="mr-auto text-sm" role="status">{missing}</p>
                <Button size="sm" disabled={busy} onClick={closeEditor}>Cancel</Button>
                {guided && guideStep > 0 && <Button size="sm" disabled={busy} onClick={() => goToStep(guideStep - 1)}>Back</Button>}
                {lastStep
                  ? <SaveButton saving={saving === 'agent'} loading={busy} disabled={busy || !agentDirty || agentBlocked || (guided && !stepReady)} onClick={() => void saveAgent()}>Save agent</SaveButton>
                  : <Button size="sm" variant="primary" disabled={busy || !stepReady} onClick={() => goToStep(guideStep! + 1)}>Next</Button>}
              </Reveal>
            </>}>
              {(!guided || guideStep === 0) && <>
                <SettingsField label="Name" hint={`${AGENT_NAME_RULE} Cannot be changed after saving.`}>
                  <input autoFocus={isNew} className={field} aria-label="Agent name" value={draft.id} placeholder="reviewer" disabled={busy || builtIn || !isNew} onChange={event => set({ id: event.currentTarget.value })} />
                </SettingsField>
                <SettingsField label="Description">
                  <input className={field} aria-label="Agent description" value={draft.description} placeholder="Reviews diffs for bugs" disabled={busy || builtIn} onChange={event => set({ description: event.currentTarget.value })} />
                </SettingsField>
                {!guided && instructions}
                <SettingsField label="Used as">
                  <MenuSelect label="Used as" value={draft.mode} disabled={busy || builtIn} options={USED_AS.map(option => ({ value: option.value, label: option.label, description: option.detail }))} onChange={mode => set({ mode })} />
                </SettingsField>
              </>}
              {(!guided || guideStep === 1) && <AgentPermissionFields draft={draft} disabled={busy || builtIn} runHere={limitsRunHere()} custom={editing.customLimits} onKeepCustom={customLimits => setEditing(current => current && { ...current, customLimits })} onChange={set} />}
              {(!guided || guideStep === 2) && <>
                {guided && instructions}
                <SettingsField label="Skills for this agent">
                  <div className="grid gap-2">
                    <Reveal open={draft.skills.length > 0}><ChipList label="this agent" values={draft.skills} options={skillOptions} onChange={skills => set({ skills })} disabled={busy || builtIn} /></Reveal>
                    <ChipAdd label="skill" values={draft.skills} options={skillOptions} onChange={skills => set({ skills })} disabled={busy || builtIn} />
                  </div>
                </SettingsField>
                {guided && <p className="uam-prov-sub">Save it, then choose it as the agent in a new chat.</p>}
              </>}
          </Dialog>
        })()}
    </Presence>
  </div>
})
