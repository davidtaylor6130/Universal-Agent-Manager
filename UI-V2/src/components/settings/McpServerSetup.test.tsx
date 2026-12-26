import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { McpServerSetup, fromJsonText, toJsonText, mergeMcpImport } from './McpServerSetup'
import { sendToCEF } from '../../ipc/cefBridge'
import { useAppStore, type McpServerConfiguration } from '../../store/useAppStore'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'

const buildFeatures = vi.hoisted(() => ({ COMPUTER_USE_ENABLED: true }))
vi.mock('../../config/buildFeatures', async importOriginal => Object.assign(buildFeatures, { ...await importOriginal<typeof import('../../config/buildFeatures')>(), COMPUTER_USE_ENABLED: true }))
vi.mock('../../ipc/cefBridge', async importOriginal => ({ ...await importOriginal<typeof import('../../ipc/cefBridge')>(), sendToCEF: vi.fn() }));
vi.mock('../../utils/appFailure', async importOriginal => ({ ...await importOriginal() as Record<string, unknown>, reportAppFailure: vi.fn(), reportAppNotice: vi.fn() }));

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
let host: HTMLDivElement
let root: Root
const server: McpServerConfiguration = { id: 'pw', name: 'playwright', executionHostId: '', workspaceDirectory: '', transport: 'stdio', command: '/usr/local/bin/npx', args: ['-y', '@playwright/mcp@latest'], url: '', environment: [{ name: 'TOKEN', environmentVariable: 'PW_TOKEN' }], headers: [], enabled: true }
const saveServers = vi.fn(async (servers: McpServerConfiguration[]) => { useAppStore.setState({ mcpServers: servers }); return { ok: true } })
const saveCentral = vi.fn(async (configuration: ReturnType<typeof useAppStore.getState>['centralProviderConfiguration']) => { useAppStore.setState({ centralProviderConfiguration: configuration }); return { ok: true } })
beforeEach(async () => {
  useAppStore.setState({ computerUseSettingsError: '' })
  saveServers.mockClear(); saveCentral.mockClear(); vi.mocked(reportAppFailure).mockClear(); vi.mocked(reportAppNotice).mockClear(); vi.mocked(sendToCEF).mockReset(); buildFeatures.COMPUTER_USE_ENABLED = true
  useAppStore.setState({ computerUseEnabled: undefined, computerUseRevocationPending: undefined, mcpServers: [server], sessions: [], activeSessionId: null, executionHosts: [], centralProviderConfiguration: { enabled: true, instructions: '', instructionFiles: [], skillDirectories: [], defaultAgentId: 'build', uamControlEnabled: true }, setMcpServers: saveServers, setCentralProviderConfiguration: saveCentral })
  host = document.createElement('div'); document.body.appendChild(host); root = createRoot(host)
  await act(async () => root.render(<McpServerSetup onBusyChange={() => {}} onDirtyChange={() => {}} />))
})
afterEach(async () => { await act(async () => root.unmount()); host.remove() })
const button = (text: string) => [...document.querySelectorAll('button')].find(item => item.textContent?.trim() === text || item.querySelector('.uam-btn__label')?.textContent === text || item.getAttribute('aria-label') === text)!
async function click(text: string) { await act(async () => button(text).click()) }
async function type(field: HTMLInputElement | HTMLTextAreaElement, value: string) {
  await act(async () => {
    Object.getOwnPropertyDescriptor(field instanceof HTMLTextAreaElement ? HTMLTextAreaElement.prototype : HTMLInputElement.prototype, 'value')!.set!.call(field, value)
    field.dispatchEvent(new Event('input', { bubbles: true }))
  })
}

it('round-trips OpenCode-style JSON with the built-in UAM service and env references', () => {
  const text = toJsonText([server], false)
  expect(JSON.parse(text).mcp).toEqual({ 'uam-mcp': { type: 'builtin', enabled: false }, playwright: { uamId: server.id, type: 'local', command: ['/usr/local/bin/npx', '-y', '@playwright/mcp@latest'], environment: { TOKEN: '{env:PW_TOKEN}' }, enabled: true } })
  expect(fromJsonText(text, [server])).toEqual({ servers: [server], uamEnabled: false })
  const literal = fromJsonText('{"mcp":{"x":{"type":"remote","url":"http://mcp.example.com:9001/mcp?userToken=abc","headers":{"Authorization":"Bearer t"}}}}', [])
  expect(literal.servers[0]).toMatchObject({ transport: 'http', url: 'http://mcp.example.com:9001/mcp?userToken=abc', headers: [{ name: 'Authorization', environmentVariable: '', value: 'Bearer t' }] })
  expect(JSON.parse(toJsonText(literal.servers, true)).mcp.x.headers).toEqual({ Authorization: 'Bearer t' })
})

it('shows built-ins without delete buttons and deletes a user server only after save', async () => {
  expect(document.body.textContent).toContain('UAM MCP service')
  expect(document.body.textContent).toContain('UAM Computer Use')
  expect(document.querySelectorAll('button[aria-label^="Delete"]')).toHaveLength(1)
  await act(async () => document.querySelector<HTMLButtonElement>('button[aria-label="Delete playwright"]')!.click())
  expect(saveServers).not.toHaveBeenCalled()
  await click('Save')
  expect(saveServers).toHaveBeenCalledWith([], '*')
})

it('adds a server through the form and blocks a relative program path', async () => {
  await click('Add server')
  await click('Manual form')
  const inputs = () => [...document.querySelectorAll('input:not([type=checkbox])')] as HTMLInputElement[]
  await type(inputs()[0], 'docs')
  await type(inputs()[1], 'docs-server')
  await click('Save')
  expect(document.body.textContent).toContain('program path must be a full path')
  // The problem is the docs row's own status line, not a line floating under the card.
  const issue = [...document.querySelectorAll('p[role="status"]')].find(node => node.textContent?.includes('program path must be a full path'))
  expect(issue?.closest('.uam-set-row')?.querySelector('.uam-set-row__title')?.textContent).toContain('docs')
  await type(inputs()[1], '/opt/docs/server')
  await click('Add argument')
  await type(document.querySelector('input[aria-label="Argument 1"]') as HTMLInputElement, '--stdio')
  await click('Save')
  expect(saveServers.mock.calls[0][0][1]).toMatchObject({ name: 'docs', transport: 'stdio', command: '/opt/docs/server', args: ['--stdio'] })
})

it('saves only the fields of the chosen connection type after it changed', async () => {
  const choose = async (label: string) => {
    await act(async () => button('Connection type').click())
    await act(async () => [...document.querySelectorAll<HTMLElement>('[role="option"], [role="menuitemradio"]')].find(item => item.textContent?.includes(label))!.click())
  }
  const field = (label: string) => document.getElementById([...document.querySelectorAll<HTMLLabelElement>('label')].find(item => item.textContent === label)!.htmlFor) as HTMLInputElement
  const saved = () => saveServers.mock.calls[saveServers.mock.calls.length - 1][0][0]
  await click('Edit playwright')
  await choose('Remote URL (HTTP)')
  await type(field('URL'), 'https://mcp.example.com/mcp')
  // Until the save, going back shows the earlier details again.
  await choose('Local program')
  expect(field('Program path').value).toBe(server.command)
  await choose('Remote URL (HTTP)')
  await click('Add header')
  await type(document.querySelector<HTMLInputElement>('input[aria-label="Variable name 1"]')!, 'Authorization')
  await type(document.querySelector<HTMLInputElement>('input[aria-label="Value 1"]')!, 'Bearer t')
  await click('Save')
  expect(saved()).toEqual({ ...server, transport: 'http', command: '', args: [], environment: [], url: 'https://mcp.example.com/mcp', headers: [{ name: 'Authorization', environmentVariable: '', value: 'Bearer t' }] })

  await choose('Local program')
  await type(field('Program path'), '/opt/docs/server')
  await click('Save')
  expect(saved()).toEqual({ ...server, command: '/opt/docs/server', args: [], environment: [] })
})

it('edits in JSON, toggles the built-in UAM service and saves both', async () => {
  await click('JSON')
  const area = document.querySelector('textarea[aria-label="MCP JSON"]') as HTMLTextAreaElement
  await type(area, area.value.replace('"enabled": true\n    },\n    "playwright"', '"enabled": false\n    },\n    "playwright"'))
  await click('Save')
  expect(saveServers).toHaveBeenCalledWith([server], '*')
  expect(saveCentral.mock.calls[0][0].uamControlEnabled).toBe(false)
  await type(area, '{ not json')
  await click('Form')
  expect(document.body.textContent).toContain('not valid')
})


it('imports additively and rejects conflicts without changing the source configuration', () => {
  const text = '{"mcp":{"docs":{"type":"remote","url":"https://example.com/mcp"},"uam-mcp":{"type":"builtin","enabled":false}}}'
  const imported = mergeMcpImport(text, [server])
  expect(imported).toHaveLength(2)
  expect(imported[0]).toEqual(server)
  expect(imported[1]).toMatchObject({ name: 'docs', transport: 'http' })
  expect(() => mergeMcpImport(toJsonText([server], false), [server])).toThrow('already exists')
  expect(() => mergeMcpImport('{"mcp":{"docs":{"type":"remote","url":"file:///etc/passwd"}}}', [server])).toThrow('http:// or https://')
})

it('previews an import without saving or disabling the built-in UAM service', async () => {
  await click('Add server')
  await click('Import configuration')
  await type(document.querySelector('textarea[aria-label="Import MCP configuration"]') as HTMLTextAreaElement, '{"mcp":{"docs":{"type":"remote","url":"https://example.com/mcp"},"uam-mcp":{"type":"builtin","enabled":false}}}')
  await click('Review import')
  expect(saveServers).not.toHaveBeenCalled()
  expect(reportAppNotice).toHaveBeenCalledWith('Imported into the draft; review, then Save.', 'success')
  await click('Save')
  expect(saveServers.mock.calls[0][0]).toHaveLength(2)
  expect(saveCentral).not.toHaveBeenCalled()
})

it('starts guided setup with a named connection and saves only after completing details', async () => {
  await click('Add server')
  await click('Step by step')
  await type(document.querySelector('input[placeholder="playwright"]') as HTMLInputElement, 'docs')
  await click('Next: connection details')
  expect(document.body.textContent).toContain('Enter the connection details, then Save.')
  expect(saveServers).not.toHaveBeenCalled()
  await type(document.querySelector('input[placeholder="/usr/local/bin/npx"]') as HTMLInputElement, '/opt/docs/server')
  await click('Save')
  expect(saveServers.mock.calls[0][0][1]).toMatchObject({ name: 'docs', command: '/opt/docs/server' })
})


it('round-trips same-name servers on different hosts without dropping either definition', () => {
  const remote = { ...server, id: 'remote', executionHostId: 'homelab' }
  expect(fromJsonText(toJsonText([server, remote], true), [server, remote]).servers).toEqual([server, remote])
  expect(fromJsonText(toJsonText([{ ...server, name: '__proto__' }], true), []).servers[0].name).toBe('__proto__')
})


it('preserves concurrent central instruction changes while saving MCP servers', async () => {
  let finish!: () => void
  saveServers.mockImplementationOnce(async servers => { await new Promise<void>(resolve => { finish = resolve }); useAppStore.setState({ mcpServers: servers }); return { ok: true } })
  await click('JSON')
  await type(document.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!, toJsonText(useAppStore.getState().mcpServers, false))
  await click('Save')
  await act(async () => {
    useAppStore.setState({ centralProviderConfiguration: { ...useAppStore.getState().centralProviderConfiguration, instructions: 'New instructions' } })
    finish()
  })
  expect(saveCentral.mock.calls[0][0]).toMatchObject({ instructions: 'New instructions', uamControlEnabled: false })
})

it.each(['import', 'json', 'manual'] as const)('preserves intentional empty arguments and order when saving through %s', async mode => {
  const args = ['--value', '', '--other', 'tail', '']
  if (mode === 'import') {
    await click('Add server')
    await click('Import configuration')
    await type(document.querySelector<HTMLTextAreaElement>('[aria-label="Import MCP configuration"]')!, JSON.stringify({ mcp: { empty: { type: 'local', command: ['/opt/mcp/tool', ...args] } } }))
    await click('Review import')
  } else if (mode === 'json') {
    await click('JSON')
    await type(document.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!, toJsonText([{ ...server, args }], true))
  } else {
    await click('Add server'); await click('Manual form')
    const inputs = [...document.querySelectorAll<HTMLInputElement>('input:not([type=checkbox])')]
    await type(inputs[0], 'empty'); await type(inputs[1], '/opt/mcp/tool')
    for (const [index, arg] of args.entries()) {
      await click('Add argument')
      await type(document.querySelector<HTMLInputElement>(`[aria-label="Argument ${index + 1}"]`)!, arg)
    }
  }
  await click('Save')
  expect(saveServers).toHaveBeenCalledTimes(1)
  expect(saveServers.mock.calls[0][0].at(-1)?.args).toEqual(args)
})

it.each([
  { field: 'workspace', value: 7, error: 'workspace must be text' },
  { field: 'enabled', value: 'false', error: 'enabled must be boolean' },
])('rejects malformed pasted $field before accepting a configuration', ({ field, value, error }) => {
  const text = JSON.stringify({ mcp: { malformed: { type: 'remote', url: 'https://example.test/mcp', [field]: value } } })
  expect(() => fromJsonText(text, [server])).toThrow(error)
  expect(saveServers).not.toHaveBeenCalled()
})

it.each([
  { field: 'workspace', value: 7, error: 'workspace must be text' },
  { field: 'host', value: false, error: 'host must be text' },
  { field: 'enabled', value: 'false', error: 'enabled must be boolean' },
  { field: 'sse', value: 'false', error: 'sse must be boolean' },
])('shows a validation error without saving malformed JSON $field', async ({ field, value, error }) => {
  await click('JSON')
  await type(document.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!, JSON.stringify({ mcp: { malformed: { type: 'remote', url: 'https://example.test/mcp', [field]: value } } }))
  await click('Save')
  expect(document.body.textContent).toContain(error)
  expect(saveServers).not.toHaveBeenCalled()
  expect(saveCentral).not.toHaveBeenCalled()
})


it.each([
  { entry: { type: 'remote', url: 'https://example.test/mcp', oauth: false }, error: 'OAuth settings need manual configuration' },
  { entry: { type: 'local', command: ['/opt/mcp/tool'], timeout: 1000 }, error: 'timeout settings need manual configuration' },
  { entry: { type: 'local', command: ['/opt/mcp/tool', '{env:SECRET}'] }, error: 'command substitutions need manual configuration' },
  { entry: { type: 'local', command: ['/opt/mcp/tool', '--token={file:/private/token}'] }, error: 'command substitutions need manual configuration' },
  { entry: { type: 'remote', url: 'https://example.test/{env:SECRET}' }, error: 'URL substitutions need manual configuration' },
  { entry: { type: 'remote', url: 'https://example.test/mcp', headers: { Authorization: 'Bearer {env:SECRET}' } }, error: 'substitutions need manual configuration' },
  { entry: { type: 'local', command: ['/opt/mcp/tool'], environment: { TOKEN: '{file:/private/token}' } }, error: 'substitutions need manual configuration' },
])('rejects unsupported import semantics: $error', ({ entry, error }) => {
  const text = JSON.stringify({ mcp: { unsupported: entry } })
  expect(() => fromJsonText(text, [server])).toThrow(error)
  expect(() => mergeMcpImport(text, [server])).toThrow(error)
  expect(server.environment).toEqual([{ name: 'TOKEN', environmentVariable: 'PW_TOKEN' }])
})

it('keeps supported root metadata, server scopes, SSE, literal secrets and whole env references', () => {
  const text = JSON.stringify({ $schema: 'https://example.test/config.schema.json', model: 'provider/model', mcp: { docs: { name: 'scoped', type: 'remote', url: 'https://example.test/mcp?token=literal-secret', sse: true, workspace: '/workspace', host: 'ssh', enabled: false, headers: { Authorization: '{env:SECRET}', Token: 'literal-secret' } } } })
  expect(mergeMcpImport(text, [server]).at(-1)).toMatchObject({ name: 'scoped', workspaceDirectory: '/workspace', executionHostId: 'ssh', transport: 'sse', enabled: false, url: 'https://example.test/mcp?token=literal-secret', headers: [{ name: 'Authorization', environmentVariable: 'SECRET' }, { name: 'Token', environmentVariable: '', value: 'literal-secret' }] })
})

it.each(['import', 'json'] as const)('keeps the draft and secrets unchanged after unsupported %s input', async mode => {
  const text = JSON.stringify({ mcp: { docs: { type: 'remote', url: 'https://example.test/mcp', oauth: { clientSecret: 'private-secret-value' } } } })
  if (mode === 'import') {
    await click('Add server'); await click('Import configuration')
    await type(document.querySelector<HTMLTextAreaElement>('[aria-label="Import MCP configuration"]')!, text)
    await click('Review import')
  } else {
    await click('JSON')
    await type(document.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!, text)
    await click('Save')
  }
  // Import failures are events (reported); JSON-view validation stays inline next to Save.
  if (mode === 'import') expect(reportAppFailure).toHaveBeenLastCalledWith('Could not import configuration.', expect.stringContaining('OAuth settings need manual configuration'))
  else expect(document.querySelector('p[role="status"]')?.textContent).toContain('OAuth settings need manual configuration')
  expect(JSON.stringify([...vi.mocked(reportAppFailure).mock.calls, ...document.querySelectorAll('p[role="status"]')].map(item => typeof item === 'string' ? item : item.textContent ?? ''))).not.toContain('private-secret-value')
  expect(useAppStore.getState().mcpServers).toEqual([server])
  expect(saveServers).not.toHaveBeenCalled()
  expect(saveCentral).not.toHaveBeenCalled()
})


it('shows native source paths and warnings beside import controls and accepts a global directory', async () => {
  vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, data: { servers: [{ ...server, id: 'docs', name: 'docs' }], sources: ['/config/opencode/opencode.jsonc'], warnings: ['legacy: OAuth settings need manual configuration'], requiresReview: true } })
  await click('Add server'); await click('Import configuration')
  const section = document.querySelector('[aria-label="MCP setup"]')!
  // The setup step stays in the page flow instead of the Skills pane's absolute overlay.
  expect(section.classList.contains('uam-skills-step--inline')).toBe(true)
  expect(section.textContent).toContain('file or directory')
  await type(section.querySelector<HTMLInputElement>('input')!, '/config/opencode')
  await click("Read OpenCode config")
  expect(sendToCEF).toHaveBeenCalledWith({ action: 'previewOpenCodeMcpImport', payload: { executionHostId: 'local', sourcePath: '/config/opencode' } })
  expect(section.textContent).toContain('/config/opencode/opencode.jsonc')
  expect(section.textContent).toContain('OAuth settings need manual configuration')
  expect(reportAppNotice).toHaveBeenCalledWith(expect.stringContaining('Loaded 1 server;'))
  expect(button('Review import').disabled).toBe(false)
})

it('clears a previous native preview on read failure and blocks stale review', async () => {
  vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, data: { servers: [{ ...server, name: 'docs' }], sources: ['/config/opencode.jsonc'], warnings: [] } }).mockResolvedValueOnce({ ok: false, error: 'No configuration exists in the selected directory.' })
  await click('Add server'); await click('Import configuration'); await click("Read OpenCode config")
  expect(document.querySelector<HTMLTextAreaElement>('[aria-label="Import MCP configuration"]')!.value).toContain('docs')
  await click("Read OpenCode config")
  const section = document.querySelector('[aria-label="MCP setup"]')!
  expect(reportAppFailure).toHaveBeenLastCalledWith('Could not read OpenCode configuration.', expect.stringContaining('No configuration exists'))
  expect(section.textContent).not.toContain('/config/opencode.jsonc')
  expect(section.querySelector<HTMLTextAreaElement>('textarea')!.value).toBe('')
  expect(button('Review import').disabled).toBe(true)
  expect(saveServers).not.toHaveBeenCalled()
})

it('distinguishes zero external servers and keeps warnings and source visible without a UAM-only preview', async () => {
  vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, data: { servers: [], sources: ['/config/opencode.jsonc'], warnings: ['legacy: executable unavailable'], requiresReview: true } })
  await click('Add server'); await click('Import configuration'); await click("Read OpenCode config")
  const section = document.querySelector('[aria-label="MCP setup"]')!
  expect(reportAppNotice).toHaveBeenCalledWith('No external MCP servers found in the configuration.')
  expect(section.textContent).toContain('executable unavailable')
  expect(section.textContent).toContain('/config/opencode.jsonc')
  expect(section.querySelector<HTMLTextAreaElement>('textarea')!.value).toBe('')
  expect(button('Review import').disabled).toBe(true)
})

it.each([true, false])('distinguishes unknown consent from build exclusion %s without a chat permission toggle', async enabled => {
  buildFeatures.COMPUTER_USE_ENABLED = enabled
  await act(async () => root.render(<McpServerSetup onBusyChange={() => {}} onDirtyChange={() => {}} />))
  // A build without computer use has no row for it at all, not an "unavailable" placeholder.
  if (enabled) expect(document.body.textContent).toContain('Status not confirmed.')
  else expect(document.body.textContent).not.toMatch(/Computer Use|in this build/)
  expect(document.querySelector('[aria-label="UAM Computer Use for current chat"]')).toBeNull()
  expect(document.querySelectorAll('button[aria-label^="Delete"]')).toHaveLength(1)
})

it('switches Computer Use from the built-in row, disables it in flight and reports a failed change', async () => {
  useAppStore.setState({ computerUseEnabled: true, computerUseRevocationPending: false })
  await act(async () => root.render(<McpServerSetup onBusyChange={() => {}} onDirtyChange={() => {}} />))
  const toggle = document.querySelector<HTMLInputElement>('input[aria-label="UAM Computer Use"]')!
  expect(toggle.checked).toBe(true)
  let finish!: (value: unknown) => void
  vi.mocked(sendToCEF).mockImplementationOnce((() => new Promise(resolve => { finish = resolve })) as never)
  await act(async () => toggle.click())
  expect(sendToCEF).toHaveBeenCalledWith({ action: 'setComputerUseSettings', payload: { computerUseGloballyEnabled: false } })
  expect(toggle.disabled).toBe(true)
  vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, data: { computerUseGloballyEnabled: true, computerUseRevocationPending: false } })
  await act(async () => finish({ ok: false, error: 'Computer Use could not be turned off.' }))
  expect(toggle.disabled).toBe(false)
  expect(reportAppFailure).toHaveBeenLastCalledWith('Could not change Computer Use.', expect.stringContaining('Computer Use could not be turned off.'))
  useAppStore.setState({ computerUseEnabled: false, computerUseRevocationPending: false })
  await act(async () => root.render(<McpServerSetup onBusyChange={() => {}} onDirtyChange={() => {}} />))
  expect(document.querySelector<HTMLInputElement>('input[aria-label="UAM Computer Use"]')?.checked).toBe(false)
  expect(document.body.textContent).toContain('Chat access cleared.')
})

it('keeps provider override identity when a server is renamed in the JSON editor', async () => {
  const override = { providerId: 'codex-cli', executionHostId: 'local', serverId: server.id, enabled: false }
  useAppStore.setState(state => ({ centralProviderConfiguration: { ...state.centralProviderConfiguration, mcpOverrides: [override] } }))
  await click('JSON')
  const area = document.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!
  const doc = JSON.parse(area.value)
  expect(doc.mcp.playwright.uamId).toBe(server.id)
  doc.mcp['renamed-playwright'] = doc.mcp.playwright
  delete doc.mcp.playwright
  await type(area, JSON.stringify(doc))
  await click('Save')
  expect(saveServers).toHaveBeenCalledWith([{ ...server, name: 'renamed-playwright' }], '*')
  expect(useAppStore.getState().centralProviderConfiguration.mcpOverrides).toEqual([override])
})

it('keeps the known editor ID when workspace metadata changes and generates fresh imported IDs', () => {
  const doc = JSON.parse(toJsonText([server], true))
  doc.mcp.playwright.workspace = '/new-workspace'
  doc.mcp.playwright.name = 'renamed'
  expect(fromJsonText(JSON.stringify(doc), [server]).servers[0]).toMatchObject({ id: server.id, name: 'renamed', workspaceDirectory: '/new-workspace' })
  const imported = mergeMcpImport(JSON.stringify(doc), [server])
  expect(imported[0]).toEqual(server)
  expect(imported[1].id).not.toBe(server.id)
  expect(imported[1]).toMatchObject({ name: 'renamed', workspaceDirectory: '/new-workspace' })
})

it.each([null, 3, '', 'white space', 'id\u0000secret', 'x'.repeat(129)])('rejects invalid editor IDs without echoing their values (%j)', uamId => {
  expect(() => fromJsonText(JSON.stringify({ mcp: { docs: { type: 'remote', url: 'https://example.test/mcp', uamId } } }), [server])).toThrow('uamId must be a valid server identifier')
})

it('rejects duplicate editor IDs and does not adopt an unknown foreign ID', () => {
  const entry = { type: 'remote', url: 'https://example.test/mcp', uamId: 'foreign-id' }
  expect(() => fromJsonText(JSON.stringify({ mcp: { first: entry, second: entry } }), [server])).toThrow('duplicate uamId')
  expect(fromJsonText(JSON.stringify({ mcp: { docs: entry } }), [server]).servers[0].id).not.toBe('foreign-id')
})

it.each(['local', 'remote'])('rejects external %s definitions using the builtin key instead of dropping them', type => {
  const text = JSON.stringify({ mcp: {
    'uam-mcp': { type, command: ['/opt/mcp'], url: 'https://example.test/reserved' },
    docs: { type: 'remote', url: 'https://example.test/docs' },
  } })
  expect(() => fromJsonText(text, [server])).toThrow('reserved for the built-in UAM service')
  expect(() => mergeMcpImport(text, [server])).toThrow('reserved for the built-in UAM service')
})

it('keeps skipped-server warnings through editing, review and save', async () => {
  const warning = 'legacy: OAuth settings need manual configuration'
  vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, data: { servers: [{ ...server, id: 'docs', name: 'docs' }], sources: ['/config/opencode.jsonc'], warnings: [warning] } })
  await click('Add server'); await click('Import configuration')
  await click("Read OpenCode config")
  const area = document.querySelector<HTMLTextAreaElement>('[aria-label="Import MCP configuration"]')!
  await type(area, `${area.value}\n`)
  expect(document.querySelector('[aria-label="Import warnings"]')?.textContent).toContain(warning)
  await click('Review import')
  expect(document.querySelector('[aria-label="Import warnings"]')?.textContent).toContain(warning)
  await click('Save')
  expect(saveServers.mock.calls[0][0]).toHaveLength(2)
  expect(document.querySelector('[aria-label="Import warnings"]')?.textContent).toContain(warning)
})

it('clears earlier read warnings only on a new read or Cancel setup', async () => {
  vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, data: { servers: [], sources: ['/config/opencode.jsonc'], warnings: ['first: manual setup required'] } })
    .mockResolvedValueOnce({ ok: true, data: { servers: [], sources: ['/config/opencode.jsonc'], warnings: ['second: executable unavailable'] } })
  await click('Add server'); await click('Import configuration')
  await click("Read OpenCode config")
  expect(document.body.textContent).toContain('first: manual setup required')
  await click("Read OpenCode config")
  expect(document.body.textContent).not.toContain('first: manual setup required')
  expect(document.body.textContent).toContain('second: executable unavailable')
  await click('Back')
  expect(document.querySelector('[aria-label="Import warnings"]')).toBeNull()
})

it('explains why Save is disabled while server setup is incomplete', async () => {
  await click('Add server'); await click('Import configuration')
  const saveButton = [...document.querySelectorAll('button')].find(item => item.querySelector('.uam-btn__label')?.textContent === 'Save')!
  expect(saveButton.getAttribute('aria-disabled')).toBe('true') // Button disabledReason: stays focusable so the reason is reachable
  expect(document.body.textContent).toContain('Finish or cancel setup before saving.')
})


it('identifies the OpenCode read action as local to this computer', async () => {
  await click('Add server'); await click('Import configuration')
  expect(button("Read OpenCode config")).toBeDefined()
})

it('uses host effective MCP servers and keeps global built-in controls out of host saves', async () => {
  const scopedServer = { ...server, id: 'host-server', name: 'host-only', args: [] }
  useAppStore.setState({ hostScopedSettings: true, executionHosts: [{ id: 'lab', label: 'Lab', transport: 'ssh', sshAlias: 'lab' }], hostScopedSettingsValues: { lab: { defaultNewChatProviderId: 'codex-cli', providerChatDefaults: {}, mcpServers: [scopedServer] } } })
  await act(async () => root.render(<McpServerSetup key="lab" scopeExecutionHostId="lab" onBusyChange={() => {}} onDirtyChange={() => {}} />))
  expect(host.textContent).toContain('host-only')
  expect(host.textContent).not.toContain('UAM Computer Use')
  expect(host.textContent).not.toContain('playwright')
  await click('JSON')
  const field = host.querySelector('textarea[aria-label="MCP JSON"]')!
  await type(field as HTMLTextAreaElement, toJsonText([scopedServer], false))
  await click('Save')
  expect(saveServers).not.toHaveBeenCalled()
  expect(saveCentral).not.toHaveBeenCalled()
  expect(host.textContent).toContain('Could not save MCP servers.')
})

it('does not publish a completed MCP save into a replacement scope', async () => {
  let finish!: (result: { ok: boolean }) => void
  saveServers.mockImplementationOnce(() => new Promise(resolve => { finish = resolve }))
  await click('JSON')
  await type(host.querySelector('textarea[aria-label="MCP JSON"]') as HTMLTextAreaElement, toJsonText([server], false))
  await act(async () => button('Save').click())
  await act(async () => root.render(<McpServerSetup key="replacement" scopeExecutionHostId="lab" onBusyChange={() => {}} onDirtyChange={() => {}} />))
  await act(async () => finish({ ok: true }))
  expect(saveCentral).not.toHaveBeenCalled()
  expect(host.textContent).not.toContain('Saved. Gemini')
})


it.each(['http', 'sse', 'stdio'] as const)('omits long %s endpoint and workspace paths from summaries while preserving editable values', async transport => {
  const endpoint = `https://example.com/${'long-endpoint/'.repeat(100)}mcp`
  const workspace = `/workspace/${'long-directory/'.repeat(100)}`
  const command = `/opt/${'long-program/'.repeat(100)}server`
  const argument = '--private-argument'
  const configured = { ...server, transport, url: endpoint, workspaceDirectory: workspace, command, args: [argument] }
  await act(async () => {
    useAppStore.setState({ mcpServers: [configured] })
    root.render(<McpServerSetup key={transport} onBusyChange={() => {}} onDirtyChange={() => {}} />)
  })
  expect(host.textContent).toContain('playwright')
  expect(host.textContent).toContain('Selected workspace')
  for (const value of [endpoint, workspace, command, argument]) expect(host.textContent).not.toContain(value)
  await click('Edit playwright')
  const values = [...host.querySelectorAll<HTMLInputElement>('input')].map(field => field.value)
  expect(values).toContain(transport === 'stdio' ? command : endpoint)
  expect(values).toContain(workspace)
  if (transport === 'stdio') expect(values).toContain(argument)
  expect(useAppStore.getState().mcpServers).toEqual([configured])
  expect(saveServers).not.toHaveBeenCalled()
})


it.each([
  ['malformed JSON', '{ not json', 'not valid'],
  ['relative command', '{"mcp":{"docs":{"type":"local","command":["relative"]}}}', 'full path'],
  ['invalid URL', '{"mcp":{"docs":{"type":"remote","url":"file:///tmp/tool"}}}', 'http:// or https://'],
] as const)('disables invalid Save for %s, explains it, and restores clean JSON state', async (_label, invalid, detail) => {
  await click('JSON')
  const area = document.querySelector<HTMLTextAreaElement>('[aria-label="MCP JSON"]')!
  const original = area.value
  await type(area, invalid)
  expect(button('Save').getAttribute('aria-disabled')).toBe('true')
  expect(document.body.textContent).toContain(detail)
  await click('Save')
  expect(saveServers).not.toHaveBeenCalled()
  await type(area, original)
  expect(button('Save').disabled).toBe(true)
  await type(area, toJsonText([server], false))
  expect(button('Save').disabled).toBe(false)
  await click('Save')
  expect(saveServers).toHaveBeenCalledOnce()
})

it('disables same-scope duplicate names until the new server is corrected', async () => {
  await click('Add server'); await click('Manual form')
  const inputs = [...document.querySelectorAll<HTMLInputElement>('input:not([type=checkbox])')]
  await type(inputs[0], 'playwright')
  await type(inputs[1], '/opt/docs/server')
  expect(button('Save').getAttribute('aria-disabled')).toBe('true')
  expect(document.body.textContent).toContain('Two servers share the same name')
  await type(inputs[0], 'docs')
  expect(button('Save').disabled).toBe(false)
  await click('Save')
  expect(saveServers.mock.calls[0][0]).toHaveLength(2)
})

it.each(['*', 'lab'])('shows servers as UAM saved them, so nothing looks unsaved after a save for %s', async (scope) => {
  const tidy = (servers: McpServerConfiguration[]) => servers.map(item => ({ ...item, workspaceDirectory: item.workspaceDirectory.replace(/\/$/, '') }))
  const setServers = vi.fn(async (servers: McpServerConfiguration[]) => {
    useAppStore.setState(scope === '*' ? { mcpServers: tidy(servers) } : { hostScopedSettingsValues: { lab: { defaultNewChatProviderId: '', providerChatDefaults: {}, mcpServers: tidy(servers) } } })
    return { ok: true }
  })
  const dirty = vi.fn()
  await act(async () => useAppStore.setState({ setMcpServers: setServers, hostScopedSettings: true, mcpServers: [server], hostScopedSettingsValues: { lab: { defaultNewChatProviderId: '', providerChatDefaults: {}, mcpServers: [server] } },
    executionHosts: [{ id: 'lab', label: 'Lab', transport: 'ssh', sshAlias: 'lab', runnerStatus: 'ready', runnerVersion: '', platform: 'linux', architecture: '', lastSeenAt: '' }] }))
  await act(async () => root.render(<McpServerSetup key={scope} scopeExecutionHostId={scope} onBusyChange={() => {}} onDirtyChange={dirty} />))
  await click('JSON')
  const editor = () => document.querySelector('textarea')!
  await type(editor(), editor().value.replace('"enabled": true\n    }\n  }', '"enabled": true,\n      "workspace": "/tmp/project/"\n    }\n  }'))
  await click('Save')
  expect(setServers).toHaveBeenCalledTimes(1)
  expect(setServers.mock.calls[0][0][0].workspaceDirectory).toBe('/tmp/project/')
  expect(editor().value).toContain('"/tmp/project"')
  expect(button('Save').disabled).toBe(true)
  expect(dirty).toHaveBeenLastCalledWith(false)
  await click('Form')
  expect(button('Save').disabled).toBe(true)
})
