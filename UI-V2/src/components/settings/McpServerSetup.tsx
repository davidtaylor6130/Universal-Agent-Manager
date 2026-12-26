import { useEffect, useId, useRef, useState, type ReactNode } from 'react'
import { ArrowLeft, Braces, ChevronRight, Download, ListPlus, Plus, Server, Wand2, X } from 'lucide-react'
import { useAppStore, type McpServerConfiguration } from '../../store/useAppStore'
import { COMPUTER_USE_ENABLED, OPENCODE_ENABLED, SSH_ENABLED } from '../../config/buildFeatures'
import { sendToCEF } from '../../ipc/cefBridge'
import { Button, Disclosure, EXIT_MS, IconButton, MenuSelect, Notice, RowButton, StatusDot, Switch, Tab, Tabs, Tooltip, motionAllowed, scaledMs, usePresence, Reveal, Swap } from '../ui'
import { SaveButton, SettingRow, SettingsField, SettingsSection, StatusMark } from './SettingsPrimitives'
import { ComputerUseSettingRow } from './ComputerUseSettingRow'
import { SETTINGS_ALL_ENVIRONMENTS } from '../../utils/settingsScope'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import './provider-settings.css'
import './stores.css'
import { isSshHost } from '../../utils/remoteWorkspace'

type Reference = McpServerConfiguration['environment'][number]

const MCP_SAVED_MESSAGE = 'MCP servers saved.'

/** Grid-rows collapse for a server editor; keeps the last open content mounted while it closes. */
function ServerEditorCollapse({ open, children }: { open: boolean; children: ReactNode }) {
  const { mounted, closing } = usePresence(open)
  const lastChildren = useRef(children)
  if (open) lastChildren.current = children
  if (!mounted) return null
  return <div className="uam-prov-collapse" data-state={closing ? 'closed' : 'open'}>
    <div className="uam-prov-collapse__inner">{open ? children : lastChildren.current}</div>
  </div>
}

/** Labelled text input; the label is tied to the input so it stays a real form field. */
function TextField({ label, value, onChange, placeholder, help, disabled }: { label: string; value: string; onChange: (value: string) => void; placeholder: string; help: string; disabled: boolean }) {
  const id = useId()
  return <SettingsField label={label} htmlFor={id} hint={help || undefined}>
    <input id={id} className="uam-field w-full" value={value} placeholder={placeholder} disabled={disabled} onChange={event => onChange(event.currentTarget.value)} />
  </SettingsField>
}
type JsonEntry = { type: 'builtin' | 'local' | 'remote'; name?: string; uamId?: string; enabled?: boolean; command?: string[]; environment?: Record<string, string>; url?: string; headers?: Record<string, string>; sse?: boolean; workspace?: string; host?: string }
const BUILTIN = 'uam-mcp'
const hasSubstitution = (value: string) => /\{(?:env|file):/.test(value)
const absolutePath = (value: string) => /^(\/|[a-z]:[\\/]|\\\\)/i.test(value)
const refsToJson = (refs: Reference[]) => refs.length ? Object.fromEntries(refs.map(ref => [ref.name, ref.value !== undefined ? ref.value : `{env:${ref.environmentVariable}}`])) : undefined
const refsFromJson = (value: unknown, label: string): Reference[] => {
  if (value === undefined) return []
  if (!value || typeof value !== 'object' || Array.isArray(value)) throw Error(`${label} must be an object of "NAME": "value" or "NAME": "{env:VARIABLE}".`)
  return Object.entries(value).map(([name, text]) => {
    const match = typeof text === 'string' ? /^\{env:([A-Za-z_][A-Za-z0-9_]*)\}$/.exec(text) : null
    if (typeof text !== 'string') throw Error(`${label} "${name}" must be text.`)
    if (!match && hasSubstitution(text)) throw Error(`${label}: substitutions need manual configuration. Use a whole "{env:VARIABLE}" reference or enter a literal value.`)
    return match ? { name, environmentVariable: match[1] } : { name, environmentVariable: '', value: text }
  })
}

/** OpenCode-style editor document. uamId retains local server identity across name and scope edits. */
export function toJsonText(servers: McpServerConfiguration[], uamEnabled: boolean) {
  const mcp: Record<string, JsonEntry> = Object.assign(Object.create(null), { [BUILTIN]: { type: 'builtin', enabled: uamEnabled } })
  for (const server of servers) {
    let key = server.name
    let suffix = 2
    while (Object.prototype.hasOwnProperty.call(mcp, key)) key = `${server.name} (${suffix++})`
    mcp[key] = {
    uamId: server.id,
    ...(key !== server.name ? { name: server.name } : {}),
    type: server.transport === 'stdio' ? 'local' : 'remote',
    ...(server.transport === 'stdio' ? { command: [server.command, ...server.args], environment: refsToJson(server.environment) } : { url: server.url, headers: refsToJson(server.headers), sse: server.transport === 'sse' || undefined }),
    enabled: server.enabled,
    workspace: server.workspaceDirectory || undefined,
    host: server.executionHostId || undefined,
    }
  }
  return JSON.stringify({ mcp }, null, 2)
}

export function fromJsonText(text: string, previous: McpServerConfiguration[]): { servers: McpServerConfiguration[]; uamEnabled: boolean } {
  let parsed: unknown
  try { parsed = JSON.parse(text) } catch { throw Error('The JSON is not valid. Check for a missing comma or quote.') }
  const mcp = (parsed as { mcp?: unknown })?.mcp
  if (!mcp || typeof mcp !== 'object' || Array.isArray(mcp)) throw Error('Put servers inside { "mcp": { ... } }.')
  let uamEnabled = true
  const editorIds = new Set<string>()
  const serverIds = new Set<string>()
  const servers = Object.entries(mcp as Record<string, JsonEntry>).flatMap(([key, entry]): McpServerConfiguration[] => {
    const name = entry?.name ?? key
    if (typeof name !== 'string') throw Error('Server names must be text.')
    if (!entry || typeof entry !== 'object' || Array.isArray(entry)) throw Error(`"${name}" must be an object.`)
    for (const field of ['workspace', 'host'] as const) {
      if (entry[field] !== undefined && typeof entry[field] !== 'string') throw Error(`"${name}": ${field} must be text.`)
    }
    for (const field of ['enabled', 'sse'] as const) {
      if (entry[field] !== undefined && typeof entry[field] !== 'boolean') throw Error(`"${name}": ${field} must be boolean.`)
    }
    if (key === BUILTIN) {
      if (entry.type !== 'builtin') throw Error('"uam-mcp" is reserved for the built-in UAM service. Rename the external server before importing.')
      uamEnabled = entry.enabled !== false
      return []
    }
    if (entry.uamId !== undefined) {
      if (typeof entry.uamId !== 'string' || !/^[^\s\x00-\x1f\x7f]{1,128}$/.test(entry.uamId)) throw Error(`"${name}": uamId must be a valid server identifier.`)
      if (editorIds.has(entry.uamId)) throw Error(`"${name}": duplicate uamId. Each server needs its own editor identifier.`)
      editorIds.add(entry.uamId)
    }
    if (entry.type !== 'local' && entry.type !== 'remote') throw Error(`"${name}" needs "type": "local" or "remote".`)
    for (const field of ['oauth', 'timeout'] as const) {
      if (field in entry) throw Error(`"${name}": ${field === 'oauth' ? 'OAuth' : field} settings need manual configuration; this editor cannot preserve them.`)
    }
    const workspaceDirectory = entry.workspace ?? ''
    const executionHostId = entry.host ?? ''
    const known = entry.uamId !== undefined ? previous.find(server => server.id === entry.uamId) : undefined
    const id = known?.id ?? previous.find(server => server.name === name && server.workspaceDirectory === workspaceDirectory && server.executionHostId === executionHostId)?.id ?? crypto.randomUUID()
    if (serverIds.has(id)) throw Error(`"${name}": duplicate server identity. Each server needs its own editor identifier.`)
    serverIds.add(id)
    const base = { id, name, workspaceDirectory, executionHostId, enabled: entry.enabled !== false, command: '', args: [], url: '', environment: [], headers: [] }
    if (entry.type === 'local') {
      if (!Array.isArray(entry.command) || !entry.command.length || entry.command.some(part => typeof part !== 'string')) throw Error(`"${name}" needs "command": ["/path/to/program", "argument", ...].`)
      if (entry.command.some(hasSubstitution)) throw Error(`"${name}": command substitutions need manual configuration. Enter the program path and literal arguments.`)
      return [{ ...base, transport: 'stdio', command: entry.command[0], args: entry.command.slice(1), environment: refsFromJson(entry.environment, `"${name}" environment`) }]
    }
    if (typeof entry.url !== 'string') throw Error(`"${name}" needs "url".`)
    if (hasSubstitution(entry.url)) throw Error(`"${name}": URL substitutions need manual configuration. Enter a literal URL.`)
    return [{ ...base, transport: entry.sse ? 'sse' : 'http', url: entry.url, headers: refsFromJson(entry.headers, `"${name}" headers`) }]
  })
  return { servers, uamEnabled }
}

function problem(server: McpServerConfiguration): string {
  const label = server.name.trim() || 'Unnamed server'
  if (!server.name.trim()) return 'Every server needs a name.'
  if ([BUILTIN, 'uam-control', 'uam-computer'].includes(server.name.trim())) return `"${label}" is reserved for a built-in UAM service.`
  if (server.transport === 'stdio' && !absolutePath(server.command.trim())) return `${label}: program path must be a full path, such as /usr/local/bin/npx.`
  if (server.transport !== 'stdio') {
    try {
      const url = new URL(server.url.trim())
      if (!['http:', 'https:'].includes(url.protocol) || !url.hostname || url.username || url.password) throw Error()
    } catch { return `${label}: enter an http:// or https:// URL, such as http://mcp.example.com:9001/mcp.` }
  }
  if (server.workspaceDirectory.trim() && !absolutePath(server.workspaceDirectory.trim())) return `${label}: workspace must be a full path, or empty for all workspaces.`
  const refs = server.transport === 'stdio' ? server.environment : server.headers
  if (refs.some(ref => !ref.name.trim() || (ref.value !== undefined ? !ref.value || /[\r\n]/.test(ref.value) : !/^[A-Za-z_][A-Za-z0-9_]*$/.test(ref.environmentVariable.trim())))) return `${label}: each variable needs a name and a value (or a valid source variable).`
  return ''
}

const newServer = (name: string): McpServerConfiguration => ({ id: crypto.randomUUID(), name, workspaceDirectory: '', executionHostId: '', transport: 'stdio', command: '', args: [], url: '', environment: [], headers: [], enabled: true })

/** Import adds definitions without replacing existing servers or changing UAM's built-in service. */
export function mergeMcpImport(text: string, previous: McpServerConfiguration[]): McpServerConfiguration[] {
  // Imported metadata cannot adopt an existing server or its provider overrides.
  const incoming = fromJsonText(text, []).servers.map(server => ({ ...server, name: server.name.trim() }))
  const keys = new Set(previous.map(server => `${server.name.trim().toLowerCase()}|${server.workspaceDirectory}|${server.executionHostId}`))
  for (const server of incoming) {
    const issue = problem(server)
    if (issue) throw Error(issue)
    const key = `${server.name.toLowerCase()}|${server.workspaceDirectory}|${server.executionHostId}`
    if (keys.has(key)) throw Error(`A server named "${server.name}" already exists for this workspace and machine. Rename it before importing.`)
    keys.add(key)
  }
  if (!incoming.length) throw Error('This configuration contains no servers to import.')
  return [...previous, ...incoming]
}

/** One list of MCP servers, edited as a form or as JSON, sent to every provider on launch (local and SSH). */
export function McpServerSetup({ onBusyChange, onDirtyChange, scopeExecutionHostId = SETTINGS_ALL_ENVIRONMENTS }: { onBusyChange: (busy: boolean) => void; onDirtyChange: (dirty: boolean) => void; scopeExecutionHostId?: string }) {
  const hosts = useAppStore(state => state.executionHosts)
  const scoped = scopeExecutionHostId !== SETTINGS_ALL_ENVIRONMENTS && hosts.some(host => isSshHost(host) && host.id === scopeExecutionHostId)
  const readSaved = (state: ReturnType<typeof useAppStore.getState>) => (scoped && state.hostScopedSettings && state.hostScopedSettingsValues?.[scopeExecutionHostId]?.mcpServers) || state.mcpServers
  const savedServers = useAppStore(readSaved)
  const savedUam = useAppStore(state => state.centralProviderConfiguration.uamControlEnabled)
  const [servers, setServers] = useState(savedServers)
  const [uamEnabled, setUamEnabled] = useState(savedUam)
  const [view, setView] = useState<'form' | 'json'>('form')
  const [jsonText, setJsonText] = useState('')
  const [open, setOpen] = useState<string | null>(null)
  // Rows shown collapsing out before they are removed from the draft.
  const [removingIds, setRemovingIds] = useState<Set<string>>(() => new Set())
  const [busy, setBusy] = useState(false)
  const [setup, setSetup] = useState<'choose' | 'import' | 'guided' | null>(null)
  // Setup is an in-place step in Your servers; its last content stays mounted while it slides out.
  const setupPresence = usePresence(setup !== null)
  const setupSnapshot = useRef<{ step: NonNullable<typeof setup>; title: string; body: ReactNode } | null>(null)
  const [importText, setImportText] = useState('')
  const [guidedName, setGuidedName] = useState('')
  const [guidedTransport, setGuidedTransport] = useState<McpServerConfiguration['transport']>('stdio')
  // Server whose editor shows the connection-details hint after guided setup.
  const [setupHintId, setSetupHintId] = useState<string | null>(null)
  const [importPath, setImportPath] = useState('')
  const [importSources, setImportSources] = useState<string[]>([])
  const [importWarnings, setImportWarnings] = useState<string[]>([])
  const importGeneration = useRef(0)
  useEffect(() => () => { importGeneration.current++ }, [])
  const dirty = view === 'json' ? jsonText !== toJsonText(savedServers, savedUam) : toJsonText(servers, uamEnabled) !== toJsonText(savedServers, savedUam)
  const setupDirty = setup === 'import' ? Boolean(importText) : setup === 'guided' && Boolean(guidedName)
  useEffect(() => onDirtyChange(dirty || setupDirty), [dirty, setupDirty, onDirtyChange])
  useEffect(() => { if (!dirty) { setServers(savedServers); setUamEnabled(savedUam) } }, [savedServers, savedUam])

  // Argument and variable rows collapse out, then the draft drops them.
  const [removingRows, setRemovingRows] = useState<Set<string>>(() => new Set())
  const removeRow = (key: string, drop: () => void) => {
    if (!motionAllowed()) { drop(); return }
    setRemovingRows(keys => new Set(keys).add(key))
    window.setTimeout(() => { drop(); setRemovingRows(keys => { const next = new Set(keys); next.delete(key); return next }) }, scaledMs(EXIT_MS))
  }
  const removeServer = (id: string) => {
    const drop = () => { setServers(list => list.filter(item => item.id !== id)); setRemovingIds(ids => { const next = new Set(ids); next.delete(id); return next }) }
    if (!motionAllowed()) { drop(); return }
    setRemovingIds(ids => new Set(ids).add(id))
    window.setTimeout(drop, scaledMs(EXIT_MS))
  }
  const update = (id: string, change: Partial<McpServerConfiguration>) => { setServers(list => list.map(server => server.id === id ? { ...server, ...change } : server)) }
  const switchView = (next: 'form' | 'json') => {
    if (next === view) return
    if (next === 'json') { setJsonText(toJsonText(servers, uamEnabled)); setView('json'); return }
    try { const parsed = fromJsonText(jsonText, servers); setServers(parsed.servers); setUamEnabled(parsed.uamEnabled); setView('form') }
    catch (error) { reportAppFailure('Could not switch to the form.', (error as Error).message) }
  }
  const readOpenCode = async () => {
    const generation = ++importGeneration.current
    setBusy(true); onBusyChange(true); setImportText(''); setImportSources([]); setImportWarnings([])
    try {
      const response = await sendToCEF<{ servers: McpServerConfiguration[]; warnings: string[]; sources: string[] }>({ action: 'previewOpenCodeMcpImport', payload: { executionHostId: 'local', ...(importPath.trim() ? { sourcePath: importPath.trim() } : {}) } })
      if (generation !== importGeneration.current) return
      if (!response.ok || !response.data) { reportAppFailure('Could not read OpenCode configuration.', response.error || 'Try again.'); return }
      setImportSources(response.data.sources)
      setImportWarnings(response.data.warnings)
      setImportText(response.data.servers.length ? toJsonText(response.data.servers, uamEnabled) : '')
      if (response.data.servers.length) reportAppNotice(`Loaded ${response.data.servers.length} server${response.data.servers.length === 1 ? '' : 's'}; review them before importing.`)
      else reportAppNotice('No external MCP servers found in the configuration.')
    } catch { if (generation === importGeneration.current) reportAppFailure('Could not read OpenCode configuration.', 'Try again.') }
    finally { if (generation === importGeneration.current) { setBusy(false); onBusyChange(false) } }
  }
  let preparedServers = servers, preparedUam = uamEnabled
  let validationError = ''
  try {
    if (view === 'json') ({ servers: preparedServers, uamEnabled: preparedUam } = fromJsonText(jsonText, servers))
    if (scoped && preparedUam !== savedUam) throw Error('Could not save MCP servers.')
    // UAM refuses fields of another connection type. The draft keeps them until the save, for switching back.
    preparedServers = preparedServers.map(server => ({ ...server, name: server.name.trim(), workspaceDirectory: server.workspaceDirectory.trim(), ...(server.transport === 'stdio' ? { command: server.command.trim(), url: '', headers: [] } : { command: '', args: [], url: server.url.trim(), environment: [] }) }))
    const issue = preparedServers.map(problem).find(Boolean)
    if (issue) throw Error(issue)
    const keys = preparedServers.map(server => `${server.name.toLowerCase()}|${server.workspaceDirectory}|${server.executionHostId}`)
    if (new Set(keys).size !== keys.length) throw Error('Two servers share the same name. Rename one.')
  } catch (error) { validationError = (error as Error).message }
  // A server's own problem is that server row's status line; anything else (JSON, duplicate names) is the editor row's.
  const serverIssue = (server: McpServerConfiguration) => setup === null && view === 'form' ? problem(server) : ''
  const editorIssue = setup === null && !servers.some(serverIssue) ? validationError : ''
  const issueLine = (issue: string) => issue ? <p role="status" className="flex items-center gap-1.5" style={{ color: 'var(--error)' }}><StatusDot tone="error" />{issue}</p> : undefined
  const save = async () => {
    // Save stays disabled while setup or validation blocks it; the button carries the reason.
    if (setup !== null || validationError) return
    const generation = importGeneration.current
    const ownsSave = () => generation === importGeneration.current
    const next = removingIds.size ? preparedServers.filter(item => !removingIds.has(item.id)) : preparedServers, nextUam = preparedUam
    setBusy(true); onBusyChange(true)
    try {
      const store = useAppStore.getState()
      const result = await store.setMcpServers(next, scoped ? scopeExecutionHostId : SETTINGS_ALL_ENVIRONMENTS)
      if (!ownsSave()) return
      if (!result.ok) { reportAppFailure('Could not save MCP servers.', result.error || 'Try again.'); return }
      const currentStore = useAppStore.getState()
      if (!scoped && nextUam !== currentStore.centralProviderConfiguration.uamControlEnabled) {
        const central = await currentStore.setCentralProviderConfiguration({ ...currentStore.centralProviderConfiguration, uamControlEnabled: nextUam })
        if (!ownsSave()) return
        if (!central.ok) { reportAppFailure('Servers saved, but the UAM MCP setting was not.', central.error || 'Try again.'); return }
      }
      const accepted = readSaved(useAppStore.getState())
      setServers(accepted); setUamEnabled(nextUam); setSetupHintId(null)
      if (view === 'json') setJsonText(toJsonText(accepted, nextUam))
      reportAppNotice(MCP_SAVED_MESSAGE, 'success')
    } catch { if (ownsSave()) reportAppFailure('Could not save MCP servers.', 'Try again.') }
    finally { if (ownsSave()) { setBusy(false); onBusyChange(false) } }
  }

  const text = (label: string, value: string, onChange: (value: string) => void, placeholder = '', help = '') => <TextField label={label} value={value} onChange={onChange} placeholder={placeholder} help={help} disabled={busy} />
  const toggle = (label: string, checked: boolean, onChange: (checked: boolean) => void, disabled = false) => <Switch label={label} hideLabel checked={checked} disabled={busy || disabled} onChange={event => onChange(event.currentTarget.checked)} />
  const warningNotice = (show: boolean) => <Reveal open={show}><div aria-label="Import warnings"><Notice tone="warning" title="Some settings need attention" dismissLabel="Dismiss import notes">{importWarnings.map(warning => <p key={warning}>{warning}</p>)}</Notice></div></Reveal>
  const cancelSetup = () => { setSetup(null); setImportWarnings([]) }
  const setupTitle = setup === 'choose' ? 'Add a server' : setup === 'import' ? 'Import configuration' : 'Step 1 of 2: name and connection'
  const option = (icon: ReactNode, label: string, detail: string, onClick: () => void) => <Tooltip label={detail} side="bottom" align="start">
    <RowButton className="uam-step-choice" aria-label={label} onClick={onClick}>
      <span className="uam-step-choice__icon" aria-hidden>{icon}</span>
      <span className="uam-step-choice__label">{label}</span>
      <span className="uam-step-choice__hint">{detail}</span>
      <ChevronRight size={14} aria-hidden />
    </RowButton>
  </Tooltip>
  const setupBody = setup === 'choose' ? <div className="grid">
    {option(<Download size={14} />, 'Import configuration', OPENCODE_ENABLED ? 'Bring servers over from OpenCode or pasted JSON.' : 'Bring servers over from pasted JSON.', () => { setSetup('import'); setImportText(''); setImportSources([]) })}
    {option(<Wand2 size={14} />, 'Step by step', 'Answer two short questions. Best for a single new server.', () => { setSetup('guided'); setGuidedName(''); setGuidedTransport('stdio') })}
    {option(<ListPlus size={14} />, 'Manual form', 'Fill in every field yourself.', () => { const server = newServer(''); setServers(list => [...list, server]); setOpen(server.id); setSetup(null) })}
    {option(<Braces size={14} />, 'Edit JSON', 'Edit the full server list as JSON.', () => { switchView('json'); setSetup(null) })}
  </div> : setup === 'import' ? <>
    {OPENCODE_ENABLED && <>
      <p className="text-sm" style={{ color: 'var(--text-2)' }}>Read OpenCode's config or paste its MCP section.</p>
      {text('OpenCode configuration file or directory (optional)', importPath, setImportPath, 'Empty: read global OpenCode configuration')}
      <Button size="sm" className="self-start" disabled={busy} loading={busy} onClick={() => void readOpenCode()}>Read OpenCode config</Button>
    </>}
    <textarea aria-label="Import MCP configuration" className="uam-prov-json uam-prov-json--compact" spellCheck={false} rows={8} disabled={busy} value={importText} onChange={event => { setImportText(event.currentTarget.value); setImportSources([]) }} />
    <Reveal open={importSources.length > 0}><div className="text-xs break-all" style={{ color: 'var(--text-3)' }}>{importSources.map(source => <div key={source}>{source}</div>)}</div></Reveal>
    {warningNotice(importWarnings.length > 0)}
    <Button size="sm" variant="primary" className="self-start" disabled={busy || !importText.trim()} onClick={() => { try { setServers(mergeMcpImport(importText, servers)); setSetup(null); reportAppNotice('Imported into the draft; review, then Save.', 'success') } catch (error) { reportAppFailure('Could not import configuration.', error instanceof Error ? error.message : 'Check the JSON and try again.') } }}>Review import</Button>
  </> : <>
    {text('Server name', guidedName, setGuidedName, 'playwright')}
    <SettingsField label="How does this server connect?"><MenuSelect label="Setup connection type" value={guidedTransport} onChange={value => setGuidedTransport(value as McpServerConfiguration['transport'])} options={[{ value: 'stdio', label: "Run a program on the agent's machine" }, { value: 'http', label: 'Connect to an HTTP URL' }, { value: 'sse', label: 'Connect to an SSE URL' }]} /></SettingsField>
    <Button variant="primary" size="sm" className="self-start" disabled={!guidedName.trim()} onClick={() => { const server = { ...newServer(guidedName.trim()), transport: guidedTransport }; setServers(list => [...list, server]); setOpen(server.id); setSetup(null); setSetupHintId(server.id) }}>Next: connection details</Button>
  </>

  if (setup !== null) setupSnapshot.current = { step: setup, title: setupTitle, body: setupBody }

  return <div className="grid gap-0" style={{ color: 'var(--text)' }}>

    <Reveal open={view === 'form' && !scoped}><SettingsSection title="Built in">
      <Swap swapKey={String(uamEnabled)}><SettingRow title="UAM MCP service" description="Agent questions, goals and UAM skills."
        status={uamEnabled ? undefined : 'Off in this draft until you save.'}
        control={uamEnabled
          ? <span className="uam-prov-status" data-tone="success"><StatusMark tone="success" label="On" /></span>
          : <Button size="sm" disabled={busy} onClick={() => setUamEnabled(true)}>Turn back on</Button>} /></Swap>
      {COMPUTER_USE_ENABLED && <ComputerUseSettingRow disabled={busy} />}
    </SettingsSection></Reveal>

    <SettingsSection title={view === 'json' ? 'JSON editor' : 'Your servers'}
      description={setup === null ? 'Running chats keep their old setup until restarted.' : undefined}
      actions={<>
        <Reveal as="span" open={view === 'form'}><Button size="sm" leadingIcon={<Plus size={14} />} disabled={busy} onClick={() => setSetup('choose')}>Add server</Button></Reveal>
        <Reveal open={dirty}><Button size="sm" className="uam-reveal" disabled={busy} onClick={() => { setServers(savedServers); setUamEnabled(savedUam); setJsonText(toJsonText(savedServers, savedUam)) }}>Undo changes</Button></Reveal>
        <SaveButton saving={busy} loading={busy} disabled={busy || !dirty || setup !== null || Boolean(validationError)} disabledReason={setup !== null ? 'Finish or cancel setup before saving.' : validationError || undefined} onClick={() => void save()}>Save</SaveButton>
      </>}>
      <SettingRow title="Editor view" status={issueLine(editorIssue)} control={<Tabs value={view} onChange={switchView} aria-label="Editor view" variant="pill">
          <Tab value="form" disabled={busy}>Form</Tab>
          <Tab value="json" disabled={busy}>JSON</Tab>
        </Tabs>} />
      <Swap swapKey={view}>{setupPresence.mounted && setupSnapshot.current && view === 'form' ? <div role="group" aria-label="MCP setup" tabIndex={-1} data-closing={setupPresence.closing ? 'true' : undefined}
        className="uam-skills-step uam-skills-step--inline grid gap-3 py-3" onKeyDown={event => { if (event.key === 'Escape') { event.preventDefault(); if (!busy) cancelSetup() } }}>
        <div className="flex items-center gap-2"><IconButton size="sm" icon={<ArrowLeft size={15} aria-hidden />} label="Back" disabled={busy} onClick={cancelSetup} /><strong className="text-sm">{setupSnapshot.current.title}</strong></div>
        <Swap swapKey={setupSnapshot.current.step}>{setupSnapshot.current.body}</Swap>
      </div> : view === 'json' ? <div className="grid gap-2 py-3">
        <textarea aria-label="MCP JSON" className="uam-prov-json" rows={20} spellCheck={false} value={jsonText} disabled={busy} onChange={event => setJsonText(event.currentTarget.value)} />
        <p className="uam-set-field__hint"><code>{'"{env:VARIABLE}"'}</code> reads this machine's environment.</p>
      </div> : <>
        <Reveal open={servers.length === 0}><p className="uam-prov-sub py-3">No servers yet.</p></Reveal>
        {servers.map((server, index) => {
          const expanded = open === server.id
          const removing = removingIds.has(server.id)
          const refs = server.transport === 'stdio' ? server.environment : server.headers
          const setRefs = (values: Reference[]) => update(server.id, server.transport === 'stdio' ? { environment: values } : { headers: values })
          const serverName = server.name || 'server'
          const scope = [server.workspaceDirectory ? 'Selected workspace' : 'All workspaces', server.executionHostId ? (hosts.find(host => host.id === server.executionHostId)?.label ?? server.executionHostId) : 'All machines'].join(' · ')
          // Wrapper replaces the row's sibling separators, so the separator moves onto it.
          return <div key={server.id} className="uam-prov-collapse" data-state={removing ? 'closed' : 'open'}
            style={index > 0 ? { borderTop: '1px solid var(--border)' } : undefined}>
          <div className="uam-prov-collapse__inner uam-presence"><SettingRow icon={<Server size={15} aria-hidden />} title={server.name || 'New server'} description={scope}
            status={issueLine(serverIssue(server))}
            control={<>
              {toggle(`${serverName} enabled`, server.enabled, enabled => update(server.id, { enabled }))}
              <IconButton size="sm" aria-expanded={expanded} icon={<ChevronRight size={14} aria-hidden style={{ transform: expanded ? 'rotate(90deg)' : 'none', transition: 'transform var(--dur-fast) var(--ease)' }} />} label={expanded ? `Collapse ${serverName}` : `Edit ${serverName}`} onClick={() => setOpen(expanded ? null : server.id)} />
              <IconButton size="sm" icon={<X size={14} />} label={`Delete ${serverName}`} disabled={busy || removing} onClick={() => removeServer(server.id)} />
            </>}>
            <ServerEditorCollapse open={expanded}><div className="uam-prov-enter grid gap-3 pb-1">
              <Reveal open={setupHintId === server.id}><p className="uam-set-field__hint">Enter the connection details, then Save.</p></Reveal>
              {text('Name', server.name, name => update(server.id, { name }), 'playwright')}
              <SettingsField label="Connection type" hint={server.transport === 'stdio' ? 'Runs on the same computer as the agent.' : undefined}><MenuSelect label="Connection type" value={server.transport} disabled={busy} onChange={value => update(server.id, { transport: value as McpServerConfiguration['transport'] })} options={[{ value: 'stdio', label: 'Local program' }, { value: 'http', label: 'Remote URL (HTTP)' }, { value: 'sse', label: 'Remote URL (SSE, older servers)' }]} /></SettingsField>
              <Swap swapKey={server.transport}><div className="grid gap-3">{server.transport === 'stdio' ? <>
                {text('Program path', server.command, command => update(server.id, { command }), '/usr/local/bin/npx', SSH_ENABLED ? 'Full path. Over SSH, the path on the remote machine.' : 'Full path.')}
                <SettingsField label="Arguments" hint="One value per box, no quotes.">
                  {server.args.map((arg, index) => <div key={index} className="flex gap-2 uam-presence" data-state={removingRows.has(`${server.id}|arg|${index}`) ? 'closed' : 'open'}>
                    <input aria-label={`Argument ${index + 1}`} className="uam-field flex-1" value={arg} disabled={busy} onChange={event => { const value = event.currentTarget.value; update(server.id, { args: server.args.map((item, i) => i === index ? value : item) }) }} />
                    <IconButton size="sm" disabled={busy} icon={<X size={14} />} label={`Remove argument ${index + 1}`} onClick={() => removeRow(`${server.id}|arg|${index}`, () => setServers(list => list.map(item => item.id === server.id ? { ...item, args: item.args.filter((_, i) => i !== index) } : item)))} />
                  </div>)}
                  <Button size="sm" className="self-start" leadingIcon={<Plus size={14} />} disabled={busy} onClick={() => update(server.id, { args: [...server.args, ''] })}>Add argument</Button>
                                  </SettingsField>
              </> : text('URL', server.url, url => update(server.id, { url }), 'http://mcp.example.com:9001/mcp', SSH_ENABLED ? 'http:// or https://. Over SSH, localhost is the remote machine.' : 'http:// or https://.')}</div></Swap>
              <SettingsField label={server.transport === 'stdio' ? 'Environment variables' : 'Headers'} hint="Typed values are saved as plain text.">
                {refs.map((ref, index) => <div key={index} className="flex gap-2 items-center uam-presence" data-state={removingRows.has(`${server.id}|ref|${index}`) ? 'closed' : 'open'}>
                  <input aria-label={`Variable name ${index + 1}`} className="uam-field flex-1" placeholder={server.transport === 'stdio' ? 'API_TOKEN' : 'Authorization'} value={ref.name} disabled={busy} onChange={event => { const name = event.currentTarget.value; setRefs(refs.map((item, i) => i === index ? { ...item, name } : item)) }} />
                  <div className="w-36 shrink-0"><MenuSelect label={`Value source ${index + 1}`} value={ref.value !== undefined ? 'value' : 'variable'} disabled={busy} onChange={value => { const literal = value === 'value'; setRefs(refs.map((item, i) => i === index ? { name: item.name, environmentVariable: '', ...(literal ? { value: '' } : {}) } : item)) }} options={[{ value: 'value', label: 'Literal value' }, { value: 'variable', label: 'From variable' }]} /></div>
                  <Swap className="flex-1 min-w-0" swapKey={ref.value !== undefined ? 'value' : 'variable'}>{ref.value !== undefined
                    ? <input aria-label={`Value ${index + 1}`} className="uam-field flex-1" placeholder="http://mcp.example.com:8081" value={ref.value} disabled={busy} onChange={event => { const value = event.currentTarget.value; setRefs(refs.map((item, i) => i === index ? { ...item, value } : item)) }} />
                    : <input aria-label={`Source variable ${index + 1}`} className="uam-field flex-1" placeholder="MY_TOKEN" value={ref.environmentVariable} disabled={busy} onChange={event => { const environmentVariable = event.currentTarget.value; setRefs(refs.map((item, i) => i === index ? { ...item, environmentVariable } : item)) }} />}</Swap>
                  <IconButton size="sm" disabled={busy} icon={<X size={14} />} label={`Remove variable ${index + 1}`} onClick={() => removeRow(`${server.id}|ref|${index}`, () => setServers(list => list.map(item => item.id === server.id ? (item.transport === 'stdio' ? { ...item, environment: item.environment.filter((_, i) => i !== index) } : { ...item, headers: item.headers.filter((_, i) => i !== index) }) : item)))} />
                </div>)}
                <Button size="sm" className="self-start" leadingIcon={<Plus size={14} />} disabled={busy} onClick={() => setRefs([...refs, { name: '', environmentVariable: '', value: '' }])}>Add {server.transport === 'stdio' ? 'variable' : 'header'}</Button>
                              </SettingsField>
              <Disclosure className="uam-mcp-advanced" summary="Limit where it runs (optional)">
                <div className="grid gap-3">
                  {text('Only in this workspace', server.workspaceDirectory, workspaceDirectory => update(server.id, { workspaceDirectory }), 'Empty = every workspace')}
                  <SettingsField label="Only on this machine">
                    <MenuSelect label="Only on this machine" value={server.executionHostId ?? ''} disabled={busy} onChange={executionHostId => update(server.id, { executionHostId })} options={[
                      { value: '', label: SSH_ENABLED ? 'Every machine, including SSH' : 'Every machine' },
                      ...hosts.map(host => ({ value: host.id, label: host.label })),
                      ...(server.executionHostId && !hosts.some(host => host.id === server.executionHostId) ? [{ value: server.executionHostId, label: `${server.executionHostId} (unavailable)` }] : []),
                    ]} />
                  </SettingsField>
                </div>
              </Disclosure>
            </div></ServerEditorCollapse>
          </SettingRow></div></div>
        })}
      </>}</Swap>
    </SettingsSection>

    {warningNotice(setup === null && importWarnings.length > 0)}
  </div>
}
