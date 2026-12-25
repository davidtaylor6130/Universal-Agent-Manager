import { act, createRef } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { useAppStore } from '../../store/useAppStore'
import { reportAppFailure } from '../../utils/appFailure'
import * as bridge from '../../ipc/cefBridge'
import { CentralProviderSettings, type CentralProviderSettingsHandle } from './CentralProviderSettings'
vi.mock('../../utils/appFailure', async importOriginal => ({ ...await importOriginal<typeof import('../../utils/appFailure')>(), reportAppFailure: vi.fn() }));

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
;(globalThis as typeof globalThis & { ResizeObserver?: typeof ResizeObserver }).ResizeObserver ??= class {
  observe() {}
  unobserve() {}
  disconnect() {}
} as unknown as typeof ResizeObserver
const defaults = { ...useAppStore.getState().centralProviderConfiguration, instructionFiles: [], defaultSkills: [], defaultAgents: [], defaultAgentId: 'build' }
let root: Root
let host: HTMLDivElement
const saveFile = () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((button) => button.textContent === 'Save file')!
const handle = createRef<CentralProviderSettingsHandle>()

beforeEach(() => {
  vi.restoreAllMocks()
  vi.spyOn(bridge, 'sendToCEF').mockResolvedValue({ ok: true, data: { agents: [{ id: 'build', description: 'Build', mode: 'primary', workspaceAccess: 'write', skills: [], delegates: [], instructions: '', builtIn: true }], errors: [] } })
  useAppStore.setState({ centralProviderConfiguration: defaults, markdownStoreEntries: [], refreshMarkdownStore: vi.fn(async () => true), browseProviderAgentImport: vi.fn(async () => '/tmp/private-AGENTS.md') })
  host = document.createElement('div')
  document.body.appendChild(host)
  root = createRoot(host)
})
afterEach(() => { act(() => root.unmount()); host.remove() })
const click = async (text: string) => {
  const button = [...document.querySelectorAll<HTMLButtonElement>('button')].find(item => item.textContent === text)
  expect(button).toBeTruthy()
  await act(async () => button!.click())
}
const editDefaults = async () => {
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await click('Choose file…')
}

it('guards changed defaults and retains the saved configuration on discard', async () => {
  await editDefaults()
  const leave = vi.fn()
  act(() => handle.current!.requestLeave(leave))
  expect(document.querySelector('[aria-label="Save central setup changes?"]')).toBeTruthy()
  await click('Keep editing')
  expect(leave).not.toHaveBeenCalled()
  expect(host.textContent).toContain('private-AGENTS.md')
  act(() => handle.current!.requestLeave(leave))
  await click('Discard')
  expect(leave).toHaveBeenCalledOnce()
  expect(useAppStore.getState().centralProviderConfiguration.instructionFiles).toEqual([])
})

it('keeps a rejected save guarded and leaves only after successful retry', async () => {
  const save = vi.fn(async (configuration: typeof defaults) => { useAppStore.setState({ centralProviderConfiguration: configuration }); return { ok: true } })
  save.mockImplementationOnce(async () => ({ ok: false, error: 'Private save rejection' }))
  useAppStore.setState({ setCentralProviderConfiguration: save })
  await editDefaults()
  const leave = vi.fn()
  act(() => handle.current!.requestLeave(leave))
  await click('Save and leave')
  expect(leave).not.toHaveBeenCalled()
  expect(vi.mocked(reportAppFailure)).toHaveBeenCalledWith('Provider defaults were not saved.', 'Private save rejection. Your changes are kept. Try again.')
  expect(host.textContent).toContain('private-AGENTS.md')
  await click('Save and leave')
  expect(save).toHaveBeenCalledTimes(2)
  expect(leave).toHaveBeenCalledOnce()
  expect(useAppStore.getState().centralProviderConfiguration.instructionFiles).toEqual(['/tmp/private-AGENTS.md'])
})

it('does not leave while a settings save is pending', async () => {
  let resolve!: (result: { ok: boolean }) => void
  const pending = new Promise<{ ok: boolean }>(done => { resolve = done })
  useAppStore.setState({ setCentralProviderConfiguration: vi.fn(async (configuration) => { const result = await pending; if (result.ok) useAppStore.setState({ centralProviderConfiguration: configuration }); return result }) })
  await editDefaults()
  await click('Save')
  const leave = vi.fn()
  act(() => handle.current!.requestLeave(leave))
  expect(leave).not.toHaveBeenCalled()
  await act(async () => resolve({ ok: true }))
  act(() => handle.current!.requestLeave(leave))
  expect(leave).toHaveBeenCalledOnce()
})

const instructionPath = '/tmp/private-AGENTS.md'
const editInstructionText = (value: string) => act(() => {
  const textarea = host.querySelector<HTMLTextAreaElement>('[aria-label="Instruction file contents"]')!
  Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype, 'value')!.set!.call(textarea, value)
  textarea.dispatchEvent(new Event('input', { bubbles: true }))
})
const openInstructions = async () => {
  useAppStore.setState({ centralProviderConfiguration: { ...defaults, instructionFiles: [instructionPath] } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit private-AGENTS.md"]')!.click())
}

it('edits a saved instruction file inline without saving unchanged content', async () => {
  const send = vi.mocked(bridge.sendToCEF)
  send.mockImplementation(async (request) => request.action === 'readCentralInstructionFile'
    ? { ok: true, data: { path: instructionPath, content: 'Keep CRLF\r\n日本語\r\n' } }
    : request.action === 'saveCentralInstructionFile'
      ? { ok: true, data: { path: instructionPath, content: request.payload.content } }
      : { ok: true, data: { agents: [], errors: [] } })
  await openInstructions()
  expect(saveFile().disabled).toBe(true)
  expect(document.activeElement).toBe(host.querySelector('[aria-label="Instruction file contents"]'))
  editInstructionText('Updated instructions\n')
  await act(async () => saveFile().click())
  expect(send).toHaveBeenCalledWith({ action: 'saveCentralInstructionFile', payload: {
    path: instructionPath, content: 'Updated instructions\n', expectedContent: 'Keep CRLF\r\n日本語\r\n',
  } })
  expect(saveFile().disabled).toBe(true)
  expect(useAppStore.getState().centralProviderConfiguration.instructionFiles).toEqual([instructionPath])
  expect(document.activeElement).toBe(host.querySelector('[aria-label="Instruction file contents"]'))
})

it('retains an instruction draft after conflict and guards leaving until discard', async () => {
  vi.mocked(bridge.sendToCEF).mockImplementation(async (request) => request.action === 'readCentralInstructionFile'
    ? { ok: true, data: { path: instructionPath, content: 'Original\n' } }
    : request.action === 'saveCentralInstructionFile'
      ? { ok: false, error: 'The file changed outside UAM. Reopen it before saving.' }
      : { ok: true, data: { agents: [], errors: [] } })
  await openInstructions()
  editInstructionText('Keep this unsaved draft\n')
  await act(async () => saveFile().click())
  expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Instruction file contents"]')!.value).toBe('Keep this unsaved draft\n')
  expect(host.querySelector('[role="alert"]')?.textContent).toContain('The file changed outside UAM')
  const leave = vi.fn()
  act(() => handle.current!.requestLeave(leave))
  expect(leave).not.toHaveBeenCalled()
  await click('Keep editing')
  expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Instruction file contents"]')!.value).toBe('Keep this unsaved draft\n')
  act(() => handle.current!.requestLeave(leave))
  await click('Discard')
  expect(leave).toHaveBeenCalledOnce()
})

it('requires saving a chosen instruction path before editing its file', async () => {
  await editDefaults()
  expect(host.querySelector<HTMLButtonElement>('[aria-label="Edit private-AGENTS.md"]')!.disabled).toBe(true)
  expect(vi.mocked(bridge.sendToCEF).mock.calls.some(([request]) => request.action === 'readCentralInstructionFile')).toBe(false)
})

it('allows enabling an unchanged legacy setup and disables Save once enabled', async () => {
  const save = vi.fn(async (configuration: typeof defaults) => { useAppStore.setState({ centralProviderConfiguration: configuration }); return { ok: true } })
  useAppStore.setState({ centralProviderConfiguration: { ...defaults, enabled: false, instructions: 'Legacy instructions' }, setCentralProviderConfiguration: save })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await click('Save')
  expect(save).toHaveBeenCalledWith(expect.objectContaining({ enabled: true, instructions: 'Legacy instructions' }))
  expect([...host.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Save')!.disabled).toBe(true)
})

it('keeps an empty-file editor mounted after clearing a failed save draft', async () => {
  vi.mocked(bridge.sendToCEF).mockImplementation(async request => request.action === 'readCentralInstructionFile'
    ? { ok: true, data: { path: instructionPath, content: '' } }
    : request.action === 'saveCentralInstructionFile' ? { ok: false, error: 'Disk full' } : { ok: true, data: { agents: [], errors: [] } })
  await openInstructions()
  editInstructionText('x')
  await act(async () => saveFile().click())
  editInstructionText('')
  expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Instruction file contents"]')!.value).toBe('')
})

it('focuses Retry after a read failure and shows the defaults error when leaving', async () => {
  vi.mocked(bridge.sendToCEF).mockImplementation(async request => request.action === 'readCentralInstructionFile'
    ? { ok: false, error: 'Could not read the instruction file' }
    : { ok: true, data: { agents: [], errors: [] } })
  useAppStore.setState({ browseProviderAgentImport: vi.fn(async () => '/tmp/extra-instructions.md'), setCentralProviderConfiguration: vi.fn(async () => ({ ok: false, error: 'Defaults could not be saved' })) })
  await openInstructions()
  expect(document.activeElement?.textContent).toBe('Retry')
  await click('Choose file…')
  const leave = vi.fn()
  act(() => handle.current!.requestLeave(leave))
  await click('Save and leave')
  const dialog = document.querySelector('[role="alertdialog"]')!
  expect(vi.mocked(reportAppFailure)).toHaveBeenCalledWith('Provider defaults were not saved.', expect.stringContaining('Defaults could not be saved'))
  expect(leave).not.toHaveBeenCalled()
})

it('does not move focus behind the leave dialog after a failed defaults save', async () => {
  let resolve!: (result: { ok: boolean; error: string }) => void
  const pending = new Promise<{ ok: boolean; error: string }>(done => { resolve = done })
  vi.mocked(bridge.sendToCEF).mockImplementation(async request => request.action === 'readCentralInstructionFile'
    ? { ok: true, data: { path: instructionPath, content: 'Original' } }
    : { ok: true, data: { agents: [], errors: [] } })
  useAppStore.setState({ browseProviderAgentImport: vi.fn(async () => '/tmp/extra-instructions.md'), setCentralProviderConfiguration: vi.fn(async () => pending) })
  await openInstructions()
  await click('Choose file…')
  act(() => handle.current!.requestLeave(vi.fn()))
  await click('Save and leave')
  expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Instruction file contents"]')!.disabled).toBe(true)
  await act(async () => resolve({ ok: false, error: 'Defaults could not be saved' }))
  expect(document.activeElement).not.toBe(host.querySelector('[aria-label="Instruction file contents"]'))
  expect(document.querySelector('[role="alertdialog"]')).not.toBeNull()
})

it('keeps focus in the leave dialog after an instruction save fails', async () => {
  let resolve!: (result: { ok: false; error: string }) => void
  const pending = new Promise<{ ok: false; error: string }>(done => { resolve = done })
  vi.mocked(bridge.sendToCEF).mockImplementation(async request => request.action === 'readCentralInstructionFile'
    ? { ok: true, data: { path: instructionPath, content: 'Original' } }
    : request.action === 'saveCentralInstructionFile' ? pending : { ok: true, data: { agents: [], errors: [] } })
  await openInstructions()
  editInstructionText('Keep this draft')
  const leave = vi.fn()
  act(() => handle.current!.requestLeave(leave))
  const dialog = document.querySelector<HTMLElement>('[role="alertdialog"]')!
  const save = [...dialog.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Save and leave')!
  act(() => { save.focus(); save.click() })
  await act(async () => resolve({ ok: false, error: 'Disk full' }))
  expect(document.querySelector('[role="alertdialog"]')).toBe(dialog)
  expect(dialog.contains(document.activeElement)).toBe(true)
  expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Instruction file contents"]')!.value).toBe('Keep this draft')
  expect(dialog.querySelector('[role="alert"]')?.textContent).toBe('Disk full')
  expect(leave).not.toHaveBeenCalled()
})

it('keeps a file save single-flight and blocks leaving until it settles', async () => {
  let resolve!: (result: { ok: boolean; data: { path: string; content: string } }) => void
  const pending = new Promise<{ ok: boolean; data: { path: string; content: string } }>(done => { resolve = done })
  const send = vi.mocked(bridge.sendToCEF)
  send.mockImplementation(async request => request.action === 'readCentralInstructionFile'
    ? { ok: true, data: { path: instructionPath, content: 'Original' } }
    : request.action === 'saveCentralInstructionFile' ? pending : { ok: true, data: { agents: [], errors: [] } })
  await openInstructions()
  editInstructionText('Changed')
  const save = saveFile()
  const leave = vi.fn()
  act(() => { save.click(); save.click(); handle.current!.requestLeave(leave) })
  expect(send.mock.calls.filter(([request]) => request.action === 'saveCentralInstructionFile')).toHaveLength(1)
  expect(leave).not.toHaveBeenCalled()
  await act(async () => resolve({ ok: true, data: { path: instructionPath, content: 'Changed' } }))
  act(() => handle.current!.requestLeave(leave))
  expect(leave).toHaveBeenCalledOnce()
})

it('retains a draft when its file is removed from the saved configuration', async () => {
  const send = vi.mocked(bridge.sendToCEF)
  send.mockImplementation(async request => request.action === 'readCentralInstructionFile'
    ? { ok: true, data: { path: instructionPath, content: 'Original' } }
    : { ok: true, data: { agents: [], errors: [] } })
  await openInstructions()
  editInstructionText('Retain me')
  act(() => useAppStore.setState({ centralProviderConfiguration: defaults }))
  await act(async () => saveFile().click())
  expect(send.mock.calls.some(([request]) => request.action === 'saveCentralInstructionFile')).toBe(false)
  expect(host.querySelector<HTMLTextAreaElement>('[aria-label="Instruction file contents"]')!.value).toBe('Retain me')
  expect(host.querySelector('[role="alert"]')?.textContent).toContain('no longer in central setup')
})

it('disables clean custom agent Save and enables only changed drafts', async () => {
  const send = vi.mocked(bridge.sendToCEF)
  send.mockResolvedValue({ ok: true, data: { agents: [{ id: 'reviewer', description: 'Review', mode: 'primary', workspaceAccess: 'read', skills: [], delegates: [], instructions: '', builtIn: false }], errors: [] } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit reviewer"]')!.click())
  const save = [...document.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Save agent')!
  const description = document.querySelector<HTMLInputElement>('[aria-label="Agent description"]')!
  expect(save.disabled).toBe(true)
  await act(async () => save.click())
  expect(send.mock.calls.some(([request]) => request.action === 'saveAgentDefinition')).toBe(false)
  const change = (value: string) => act(() => {
    Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(description, value)
    description.dispatchEvent(new Event('input', { bubbles: true }))
  })
  change('Changed review')
  expect(save.disabled).toBe(false)
  change('Review')
  expect(save.disabled).toBe(true)
})

it('keeps new agent Save disabled for invalid names and allows a valid new draft', async () => {
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await click('Add agent')
  const save = [...document.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Save agent')!
  const name = document.querySelector<HTMLInputElement>('[aria-label="Agent name"]')!
  const change = (value: string) => act(() => {
    Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(name, value)
    name.dispatchEvent(new Event('input', { bubbles: true }))
  })
  expect(save.disabled).toBe(true)
  change('bad name')
  expect(save.disabled).toBe(true)
  change('build')
  expect(save.disabled).toBe(true)
  change('reviewer')
  expect(save.disabled).toBe(false)
  // agent_command_limits_tests.cpp checks the same names against the native save.
  for (const accepted of ['a', '7', 'a-b', 'a--b', 'a'.repeat(64)]) {
    change(accepted)
    expect(save.disabled, accepted).toBe(false)
  }
  const rule = 'Use up to 64 lowercase letters, numbers or dashes, with no dash at either end.'
  for (const refused of ['a_b', 'a-', '-a', 'a b', 'a'.repeat(65)]) {
    change(refused)
    expect(save.disabled, refused).toBe(true)
    expect(save.parentElement!.querySelector('[role="status"]')!.textContent).toBe(rule)
  }
  expect(name.closest('.uam-set-field')!.textContent).toContain(rule)
  // Built in, so also refused while the saved agents cannot be read.
  change('plan')
  expect(save.disabled).toBe(true)
})

it('keeps file changes unavailable for an agent imported from a read-only source', async () => {
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [{ id: 'reader', description: 'Reads', mode: 'subagent', workspaceAccess: 'read', maxWorkspaceAccess: 'read', skills: [], delegates: [], instructions: '', builtIn: false }], errors: [] } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit reader"]')!.click())
  const write = choice('Can change files')
  expect(write.checked).toBe(false)
  expect(write.disabled).toBe(true)
  expect(document.getElementById(write.getAttribute('aria-describedby')!)!.textContent).toBe('Not available: imported from a read-only source.')
  const permissions = [...document.querySelectorAll<HTMLInputElement>('[role="radiogroup"][aria-label="Permissions"] input')]
  expect(permissions.filter(input => !input.disabled).map(input => input.getAttribute('aria-label'))).toEqual(['No file edits'])
})

const storeAgent = (id: string, scope: 'global' | 'workspace', mode = 'primary', builtIn = false) =>
  ({ id, description: `${id} description`, mode, workspaceAccess: 'read', skills: [], delegates: [], instructions: 'Do it.', builtIn, scope })
const listedAgents = [
  storeAgent('build', 'global', 'primary', true),
  storeAgent('shared', 'global'),
  storeAgent('helper', 'global', 'subagent'),
  storeAgent('local-reviewer', 'workspace'),
]
const rowFor = (id: string) => [...host.querySelectorAll<HTMLElement>('.uam-central-agent')].find(row => row.querySelector('.uam-set-row__title')?.textContent?.startsWith(id))

it("lists the open chat's workspace agents beside global ones with scope and Delegate-only badges", async () => {
  const send = vi.spyOn(bridge, 'sendToCEF').mockResolvedValue({ ok: true, data: { agents: listedAgents, errors: [] } })
  useAppStore.setState({ activeSessionId: 'chat-1' })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))

  expect(send).toHaveBeenCalledWith({ action: 'listAgentDefinitions', payload: { chatId: 'chat-1' } })
  const badges = (id: string) => [...rowFor(id)!.querySelectorAll('.uam-badge')].map(badge => badge.textContent)
  expect(badges('build')).toEqual([])
  expect(badges('shared')).toEqual(['All workspaces', 'No file edits'])
  expect(badges('helper')).toEqual(['All workspaces', 'Delegate-only', 'No file edits'])
  expect(badges('local-reviewer')).toEqual(['This workspace', 'No file edits'])
  // Workspace agents live in that workspace's files: viewable here, never saved or deleted as global agents.
  expect(host.querySelector('[aria-label="View local-reviewer"]')).toBeTruthy()
  expect(host.querySelector('[aria-label="Delete agent local-reviewer"]')).toBeNull()
  expect(host.querySelector('[aria-label="Delete agent shared"]')).toBeTruthy()
  // Shared defaults reach every workspace, so they offer only agents saved for all workspaces.
  await act(async () => (host.querySelector('button[aria-label="Default agent for new chats"]') as HTMLButtonElement).click())
  const choices = [...document.body.querySelectorAll('[role="option"]')].map(option => option.textContent)
  expect(choices.some(choice => choice?.startsWith('shared'))).toBe(true)
  expect(choices.some(choice => choice?.startsWith('local-reviewer'))).toBe(false)
})

it('lists global agents only when no chat is open', async () => {
  const send = vi.spyOn(bridge, 'sendToCEF').mockResolvedValue({ ok: true, data: { agents: listedAgents.slice(0, 3), errors: [] } })
  useAppStore.setState({ activeSessionId: null })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  expect(send).toHaveBeenCalledWith({ action: 'listAgentDefinitions', payload: {} })
})

it('scrolls to, focuses and briefly highlights a just-imported agent', async () => {
  vi.spyOn(bridge, 'sendToCEF').mockResolvedValue({ ok: true, data: { agents: listedAgents, errors: [] } })
  useAppStore.setState({ activeSessionId: 'chat-1' })
  const shown = vi.fn()
  const scroll = vi.fn()
  HTMLElement.prototype.scrollIntoView = scroll
  vi.useFakeTimers()
  try {
    await act(async () => root.render(<CentralProviderSettings ref={handle} highlightAgent={{ id: 'local-reviewer', scope: 'workspace', nonce: 1 }} onHighlightShown={shown} />))
    await act(async () => { await vi.advanceTimersByTimeAsync(0) })
    expect(shown).toHaveBeenCalledOnce()
    expect(rowFor('local-reviewer')!.dataset.highlighted).toBe('true')
    expect(rowFor('shared')!.dataset.highlighted).toBeUndefined()
    expect(scroll).toHaveBeenCalled()
    expect(document.activeElement?.getAttribute('aria-label')).toBe('View local-reviewer')
    await act(async () => { await vi.advanceTimersByTimeAsync(4000) })
    expect(rowFor('local-reviewer')!.dataset.highlighted).toBeUndefined()
  } finally {
    vi.useRealTimers()
    delete (HTMLElement.prototype as Partial<HTMLElement>).scrollIntoView
  }
})

it('names the scope in the actions of a global and a workspace agent that share a name', async () => {
  vi.spyOn(bridge, 'sendToCEF').mockResolvedValue({ ok: true, data: { agents: [storeAgent('reviewer', 'global'), storeAgent('reviewer', 'workspace'), storeAgent('solo', 'global')], errors: [] } })
  useAppStore.setState({ activeSessionId: 'chat-1' })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  expect(host.querySelector('[aria-label="Edit reviewer (all workspaces)"]')).toBeTruthy()
  expect(host.querySelector('[aria-label="Delete agent reviewer (all workspaces)"]')).toBeTruthy()
  expect(host.querySelector('[aria-label="View reviewer (this workspace)"]')).toBeTruthy()
  expect(host.querySelector('[aria-label="Edit solo"]')).toBeTruthy()
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="View reviewer (this workspace)"]')!.click())
  expect(document.querySelector('[role="dialog"][aria-label="View reviewer (this workspace)"]')).toBeTruthy()
  await act(async () => document.querySelector<HTMLButtonElement>('[aria-label="Close agent editor"]')!.click())
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Delete agent reviewer (all workspaces)"]')!.click())
  expect(document.body.textContent).toContain('Delete reviewer (all workspaces)?')
})

const typeInto = (selector: string, value: string) => act(() => {
  const element = document.querySelector<HTMLInputElement | HTMLTextAreaElement>(selector)!
  Object.getOwnPropertyDescriptor(Object.getPrototypeOf(element), 'value')!.set!.call(element, value)
  element.dispatchEvent(new Event('input', { bubbles: true }))
})
const choice = (name: string, group = '[role="dialog"]') => document.querySelector<HTMLInputElement>(`${group} input[aria-label="${name}"]`)!
const pick = (name: string, group?: string) => act(async () => choice(name, group).click())
const chosen = (group: string) => [...document.querySelectorAll<HTMLInputElement>(`[aria-label="${group}"] input:checked`)].map(input => input.getAttribute('aria-label'))
const footer = (button: HTMLElement) => button.parentElement!.querySelector('[role="status"]')!.textContent
const savedAgent = () => vi.mocked(bridge.sendToCEF).mock.calls.map(([request]) => request).find(request => request.action === 'saveAgentDefinition')?.payload
const customAgent = { id: 'helper', description: 'Helps', mode: 'primary', workspaceAccess: 'write', skills: [], delegates: [], instructions: 'Help.', builtIn: false, allowCommands: ['@git-read', 'npm test'], denyCommands: ['git push'], outsideReads: 'ask' }

it('fills an agent from a ready-made choice and keeps its limits visible and editable', async () => {
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [customAgent], errors: [], commandLimitsRunHere: true } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  expect(host.textContent).toContain('Custom command limits')
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit helper"]')!.click())
  expect(chosen('Permissions')).toEqual(['Custom'])
  expect(chosen('Allowed command groups')).toEqual(['Git read commands'])
  expect(chosen('Denied command groups')).toEqual([])
  expect(document.querySelector<HTMLTextAreaElement>('textarea[aria-label="Allowed commands"]')!.value).toBe('npm test')
  expect(document.querySelector<HTMLTextAreaElement>('textarea[aria-label="Denied commands"]')!.value).toBe('git push')
  expect(document.body.textContent).toContain('Starts only in a local Copilot CLI 1.0.112 chat, where every command asks you first.')

  // The hint follows both lists.
  const hint = () => document.querySelector('textarea[aria-label="Allowed commands"]')!.closest('.uam-set-field')!.querySelector('.uam-set-field__hint')!.textContent
  expect(hint()).toBe('Only the commands listed here can run. One per line.')
  await pick('No commands')
  expect(hint()).toBe('Every command is denied.')
  await pick('No limits of its own')
  expect(hint()).toBe('One per line. Leave empty to allow any command.')
  // The instructions come right after the description, before every limit.
  const labels = [...document.querySelectorAll('[role="dialog"] .uam-set-field__label')].map(label => label.textContent)
  expect(labels.slice(0, 5)).toEqual(['Name', 'Description', 'Instructions', 'Used as', 'Permissions'])

  // Every choice is on show, one at a time.
  expect(chosen('Permissions')).toEqual(['No limits of its own'])
  await pick('SVN read and write')
  expect(chosen('Allowed command groups')).toEqual(['SVN read commands', 'SVN write commands'])
  typeInto('textarea[aria-label="Denied commands"]', ' svn delete \n\n')
  await pick('AI Review may approve')
  await click('Save agent')
  expect(savedAgent()).toMatchObject({ id: 'helper', workspaceAccess: 'write', allowCommands: ['@svn-read', '@svn-write'], denyCommands: ['svn delete'], outsideReads: 'review', isNew: false })
})

it('edits an agent whose saved commands hold a symbol inside double quotes', async () => {
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [{ ...customAgent, allowCommands: ['rg "foo|bar" **'], denyCommands: ['git commit -m "a;b"'] }], errors: [], commandLimitsRunHere: true } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit helper"]')!.click())
  typeInto('[aria-label="Agent description"]', 'Helps more')
  const save = [...document.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Save agent')!
  expect(save.disabled).toBe(false)
  typeInto('textarea[aria-label="Denied commands"]', 'git commit -m "a')
  expect(save.disabled).toBe(true)
  typeInto('textarea[aria-label="Denied commands"]', 'git commit -m "a;b"')
  await click('Save agent')
  expect(savedAgent()).toMatchObject({ description: 'Helps more', allowCommands: ['rg "foo|bar" **'], denyCommands: ['git commit -m "a;b"'] })
})

it('brings typed limits back after a ready-made choice replaced them', async () => {
  const plain = { ...customAgent, id: 'plain', allowCommands: [], denyCommands: [] }
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [customAgent, plain], errors: [], commandLimitsRunHere: true } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  const lists = () => ['Allowed', 'Denied'].map(name => document.querySelector<HTMLTextAreaElement>(`textarea[aria-label="${name} commands"]`)!.value)
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit plain"]')!.click())
  // An agent that matches a ready-made choice has nothing to bring back.
  expect(choice('Custom')).toBeNull()
  typeInto('textarea[aria-label="Allowed commands"]', 'npm test')
  expect(chosen('Permissions')).toEqual(['Custom'])
  // What Down does from Custom: the next choice is the first one again.
  await pick('No limits of its own')
  await pick('No commands')
  expect(chosen('Permissions')).toEqual(['No commands'])
  expect(lists()).toEqual(['', '**'])
  await pick('Custom')
  expect(chosen('Permissions')).toEqual(['Custom'])
  expect(lists()).toEqual(['npm test', ''])
  await pick('No limits of its own')
  await click('Cancel')
  // Untouched after coming back, another agent's editor starts with its own limits only.
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit helper"]')!.click())
  await pick('No file edits')
  await pick('Custom')
  expect(lists()).toEqual(['npm test', 'git push'])
  expect(chosen('Allowed command groups')).toEqual(['Git read commands'])
  expect(choice('Can change files').checked).toBe(true)
  expect([...document.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Save agent')!.disabled).toBe(true)
  await click('Cancel')
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit plain"]')!.click())
  expect(choice('Custom')).toBeNull()
})

it('keeps replaced limits while the first-agent guide moves between its steps', async () => {
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [], errors: [], commandLimitsRunHere: true } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await click('Start')
  typeInto('[aria-label="Agent name"]', 'tester')
  typeInto('[aria-label="Agent description"]', 'Runs the tests')
  await click('Next')
  typeInto('textarea[aria-label="Allowed commands"]', 'npm test')
  await pick('No file edits')
  await click('Next')
  await click('Back')
  await pick('Custom')
  expect(document.querySelector<HTMLTextAreaElement>('textarea[aria-label="Allowed commands"]')!.value).toBe('npm test')
})

it('does not save a limited agent once saving Defaults has turned Central setup on', async () => {
  useAppStore.setState({ centralProviderConfiguration: { ...defaults, enabled: false }, setCentralProviderConfiguration: vi.fn(async (configuration) => { useAppStore.setState({ centralProviderConfiguration: configuration }); return { ok: true } }) })
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [customAgent], errors: [], commandLimitsRunHere: true } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await click('Choose file…')
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit helper"]')!.click())
  typeInto('[aria-label="Agent description"]', 'Helps more')
  const button = () => [...document.querySelectorAll<HTMLButtonElement>('button')].find(item => item.textContent === 'Save agent')!
  expect(button().disabled).toBe(false)
  const leave = vi.fn()
  act(() => handle.current!.requestLeave(leave))
  await click('Save and leave')
  expect(useAppStore.getState().centralProviderConfiguration.enabled).toBe(true)
  expect(savedAgent()).toBeUndefined()
  expect(leave).not.toHaveBeenCalled()
  // The editor is in front again and says why.
  expect(document.querySelector('[aria-label="Save central setup changes?"]')).toBeNull()
  expect(footer(button())).toBe('Cannot start here. Remove the command limits.')
  expect(button().disabled).toBe(true)
  await pick('No limits of its own')
  await click('Save agent')
  expect(savedAgent()).toMatchObject({ description: 'Helps more', allowCommands: [] })
})

it('shows the permissions step when leaving from the guide\'s first step cannot save its agent', async () => {
  useAppStore.setState({ centralProviderConfiguration: { ...defaults, enabled: false }, setCentralProviderConfiguration: vi.fn(async (configuration) => { useAppStore.setState({ centralProviderConfiguration: configuration }); return { ok: true } }) })
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [], errors: [], commandLimitsRunHere: true } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await click('Choose file…')
  await click('Start')
  typeInto('[aria-label="Agent name"]', 'tester')
  typeInto('[aria-label="Agent description"]', 'Runs the tests')
  await click('Next')
  typeInto('textarea[aria-label="Allowed commands"]', 'npm test')
  await click('Back')
  const leave = vi.fn()
  act(() => handle.current!.requestLeave(leave))
  await click('Save and leave')
  expect(leave).not.toHaveBeenCalled()
  expect(savedAgent()).toBeUndefined()
  const next = [...document.querySelectorAll<HTMLButtonElement>('button')].find(item => item.textContent === 'Next')!
  expect(footer(next)).toBe('Cannot start here. Remove the command limits.')
  expect(chosen('Permissions')).toEqual(['Custom'])
})

it('ticks several command groups beside typed commands', async () => {
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [customAgent], errors: [], commandLimitsRunHere: true } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit helper"]')!.click())
  const allowed = '[aria-label="Allowed command groups"]', denied = '[aria-label="Denied command groups"]'
  await pick('SVN read commands', allowed)
  await pick('Git read commands', allowed)
  await pick('Git write commands', denied)
  await pick('SVN write commands', denied)
  // A ticked group typed by its token stays one entry.
  typeInto('textarea[aria-label="Denied commands"]', 'git push\n@svn-write')
  await click('Save agent')
  expect(savedAgent()).toMatchObject({ workspaceAccess: 'write', allowCommands: ['@svn-read', 'npm test'], denyCommands: ['@git-write', '@svn-write', 'git push'], outsideReads: 'ask' })
})

it('says when limits cannot run and blocks a command list the app would refuse', async () => {
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [customAgent], errors: [], commandLimitsRunHere: false } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit helper"]')!.click())
  expect(document.body.textContent).toContain('This agent cannot start with this setup.')
  await pick('Can change files')
  expect(document.body.textContent).toContain('command limits need Can change files ticked')
  const save = () => [...document.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Save agent')!
  expect(footer(save())).toBe('Cannot start. Tick Can change files or remove the command limits.')
  typeInto('textarea[aria-label="Allowed commands"]', '* status')
  expect(document.body.textContent).toContain('* status: An allow pattern must start with a program name.')
  expect(save().disabled).toBe(true)
  await pick('No file edits')
  expect(document.body.textContent).not.toContain('This agent cannot start')
  expect(footer(save())).toBe('')
  expect(save().disabled).toBe(false)
})

it('does not save an agent that cannot start, and still leaves with other changes', async () => {
  const save = vi.fn(async () => ({ ok: true }))
  useAppStore.setState({ setCentralProviderConfiguration: save })
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: true, data: { agents: [customAgent], errors: [], commandLimitsRunHere: false } })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await click('Choose file…')
  await act(async () => host.querySelector<HTMLButtonElement>('[aria-label="Edit helper"]')!.click())
  // Opened but untouched, it does not stop the other changes on the page from being saved.
  act(() => handle.current!.requestLeave(vi.fn()))
  expect([...document.querySelectorAll('button')].some(button => button.textContent === 'Save and leave')).toBe(true)
  await click('Keep editing')
  typeInto('[aria-label="Agent description"]', 'Helps more')
  const button = [...document.querySelectorAll<HTMLButtonElement>('button')].find(item => item.textContent === 'Save agent')!
  expect(button.disabled).toBe(true)
  expect(footer(button)).toBe('Cannot start here. Remove the command limits.')
  await pick('No limits of its own')
  expect(button.disabled).toBe(false)
  await click('Save agent')
  expect(savedAgent()).toMatchObject({ description: 'Helps more', allowCommands: [], denyCommands: [] })
})

it('does not offer a first agent when the saved agents could not be read', async () => {
  vi.mocked(bridge.sendToCEF).mockResolvedValue({ ok: false, error: 'Unavailable' })
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  expect(host.textContent).toContain('Unavailable')
  expect(host.textContent).not.toContain('Create your first agent')
})

it('walks through a first agent one question at a time', async () => {
  await act(async () => root.render(<CentralProviderSettings ref={handle} />))
  await click('Start')
  const next = () => [...document.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Next')!
  expect(document.body.textContent).toContain('Step 1 of 3: Name it')
  const missing = () => next()?.parentElement!.querySelector('[role="status"]')!.textContent
  expect(next().disabled).toBe(true)
  expect(missing()).toBe('Enter a name.')
  typeInto('[aria-label="Agent name"]', 'My reader')
  expect(missing()).toBe('Use up to 64 lowercase letters, numbers or dashes, with no dash at either end.')
  typeInto('[aria-label="Agent name"]', 'reader')
  expect(next().disabled).toBe(true)
  expect(missing()).toBe('Enter a description.')
  typeInto('[aria-label="Agent description"]', 'Reads the code')
  expect(missing()).toBe('')
  await click('Next')
  expect(document.querySelector('[aria-label="Agent name"]')).toBeNull()
  expect(next().disabled).toBe(false)
  // This computer cannot run command limits, so the step does not go on with them.
  await pick('Git read only')
  expect(next().disabled).toBe(true)
  expect(missing()).toBe('Cannot start here. Remove the command limits.')
  await pick('No file edits')
  await click('Next')
  await click('Back')
  expect(chosen('Permissions')).toEqual(['No file edits'])
  await click('Next')
  const save = [...document.querySelectorAll<HTMLButtonElement>('button')].find(button => button.textContent === 'Save agent')!
  expect(save.disabled).toBe(true)
  expect(save.parentElement!.querySelector('[role="status"]')!.textContent).toBe('Enter instructions.')
  typeInto('textarea[aria-label="Instructions"]', 'Explain what the code does.')
  expect(save.parentElement!.querySelector('[role="status"]')!.textContent).toBe('')
  await click('Save agent')
  expect(savedAgent()).toMatchObject({ id: 'reader', description: 'Reads the code', workspaceAccess: 'read', allowCommands: [], denyCommands: [], outsideReads: '', instructions: 'Explain what the code does.', isNew: true })
})
