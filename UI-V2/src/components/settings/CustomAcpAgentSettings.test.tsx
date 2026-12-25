import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { createRef } from 'react'
import { CustomAcpAgentSettings, resetCustomAcpLoadErrorReport, type CustomAcpAgentSettingsHandle, parseArguments, parseEnvironment, type CustomAcpAgentView, type CustomAcpAgentsView } from './CustomAcpAgentSettings'
import { CUSTOM_ACP_ICONS } from './customAcpIcons'

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const send = vi.hoisted(() => vi.fn())
const failure = vi.hoisted(() => vi.fn())
const notice = vi.hoisted(() => vi.fn())
vi.mock('../../ipc/cefBridge', async importOriginal => ({ ...await importOriginal<typeof import('../../ipc/cefBridge')>(), sendToCEF: send }))
vi.mock('../../utils/appFailure', () => ({ reportAppFailure: failure, reportAppNotice: notice }))

const ICONS = ['bot', 'terminal', 'sparkles', 'zap', 'box', 'flask', 'code', 'globe']

const agent = (patch: Partial<CustomAcpAgentView> = {}): CustomAcpAgentView => ({
  id: 'agent-1', icon: 'bot', configured: true, name: 'Fixture', displayName: 'Fixture', command: 'python3',
  arguments: ['-I', 'agent.py', 'two words'], environment: [{ name: 'AGENT_TOKEN', value: 'a=b' }],
  displayCommand: 'python3 -I agent.py "two words"', fingerprint: '0123456789abcdef', program: '/usr/bin/python3', programError: '',
  allowed: false, ...patch,
})
const list = (agents: CustomAcpAgentView[], patch: Partial<CustomAcpAgentsView> = {}): CustomAcpAgentsView => ({ agents, icons: ICONS, loadError: '', ...patch })

let host: HTMLDivElement, root: Root
let agents: CustomAcpAgentView[]
const handle = createRef<CustomAcpAgentSettingsHandle>()
const flush = () => act(async () => { await Promise.resolve(); await Promise.resolve(); await Promise.resolve() })
const button = (text: string) => [...document.querySelectorAll('button')].find(item => item.textContent?.trim() === text)!
const row = (name: string) => [...host.querySelectorAll('[role="listitem"] button')].find(item => item.textContent?.includes(name)) as HTMLButtonElement
const setValue = (element: HTMLInputElement | HTMLTextAreaElement, value: string) => act(() => {
  const prototype = element instanceof HTMLTextAreaElement ? HTMLTextAreaElement.prototype : HTMLInputElement.prototype
  Object.getOwnPropertyDescriptor(prototype, 'value')!.set!.call(element, value)
  element.dispatchEvent(new Event('input', { bubbles: true }))
})
const render = async () => {
  root = createRoot(host)
  act(() => root.render(<CustomAcpAgentSettings ref={handle} />))
  await flush()
}

beforeEach(async () => {
  send.mockReset(); failure.mockReset(); notice.mockReset(); resetCustomAcpLoadErrorReport()
  agents = [agent()]
  send.mockImplementation(async ({ action, payload }: { action: string; payload?: Record<string, unknown> }) => {
    if (action === 'getCustomAcpAgents') return { ok: true, data: list(agents) }
    if (action === 'setCustomAcpAgent') {
      const id = (payload!.id as string) || 'agent-new'
      const saved = agent({ ...(payload as Partial<CustomAcpAgentView>), id, name: (payload!.displayName as string) || 'Custom ACP agent', fingerprint: 'fedcba9876543210', displayCommand: 'agent --acp', allowed: false })
      agents = agents.some(item => item.id === id) ? agents.map(item => item.id === id ? saved : item) : [...agents, saved]
      return { ok: true, data: list(agents, { savedId: id }) }
    }
    if (action === 'removeCustomAcpAgent') { agents = agents.filter(item => item.id !== payload!.id); return { ok: true, data: list(agents) } }
    if (action === 'allowCustomAcpAgent') { agents = agents.map(item => item.id === payload!.id ? { ...item, allowed: true } : item); return { ok: true, data: list(agents) } }
    return { ok: false, error: 'unexpected' }
  })
  host = document.createElement('div'); document.body.append(host)
  await render()
})

afterEach(() => { act(() => root.unmount()); host.remove() })

describe('Custom ACP agent settings', () => {
  it('parses one argument per line exactly and one NAME=value per line', () => {
    expect(parseArguments('--acp\n\n two words \r\n$HOME;id')).toEqual(['--acp', ' two words ', '$HOME;id'])
    expect(parseEnvironment('TOKEN=a=b\n\n DEBUG =1')).toEqual([{ name: 'TOKEN', value: 'a=b' }, { name: 'DEBUG', value: '1' }])
    expect(parseEnvironment('NO_VALUE')).toBe('Write each environment variable on its own line as NAME=value.')
  })

  it('labels the agents best effort and shows the exact command before it is allowed', () => {
    expect(host.textContent).toContain('Best effort')
    expect(host.querySelector('[aria-label="Exact command"]')?.textContent).toBe('python3 -I agent.py "two words"')
    expect(host.querySelector('[aria-label="Environment to set"]')?.textContent).toBe('AGENT_TOKEN=••••••')
    expect(host.textContent).toContain('Runs /usr/bin/python3.')
    expect(button('Allow this command').disabled).toBe(false)
  })

  it('allows only the selected agent, by its id and the fingerprint it showed', async () => {
    act(() => root.unmount())
    agents = [agent(), agent({ id: 'agent-2', name: 'Second', displayName: 'Second', fingerprint: '1111111111111111' })]
    await render()
    await act(async () => { row('Second').click() })
    await act(async () => { button('Allow this command').click() })
    await flush()
    expect(send).toHaveBeenCalledWith({ action: 'allowCustomAcpAgent', payload: { id: 'agent-2', fingerprint: '1111111111111111', program: '/usr/bin/python3' } })
    expect(notice).toHaveBeenCalledWith('Second command allowed.', 'success')
    expect(row('Second').querySelector('[aria-label="Allowed"]')).not.toBeNull()
    expect(row('Fixture').querySelector('[aria-label="Needs approval"]')).not.toBeNull()
    expect(row('Fixture').textContent).not.toContain('Needs approval')
  })

  it('shows environment values masked until revealed, before approval', async () => {
    expect(host.querySelector('[aria-label="Environment to set"]')?.textContent).not.toContain('a=b')
    await act(async () => { button('Show values').click() })
    expect(host.querySelector('[aria-label="Environment to set"]')?.textContent).toBe('AGENT_TOKEN=a=b')
    expect(button('Hide values').getAttribute('aria-pressed')).toBe('true')
  })

  it('tells open agent pickers when the list changes', async () => {
    const changed = vi.fn()
    window.addEventListener('uam:custom-acp-agents-changed', changed)
    await act(async () => { button('Allow this command').click() })
    await flush()
    window.removeEventListener('uam:custom-acp-agents-changed', changed)
    expect(changed).toHaveBeenCalledTimes(1)
  })

  it('adds a new agent with its own icon and keeps the existing one', async () => {
    await act(async () => { button('Add agent').click() })
    expect(host.querySelector<HTMLInputElement>('#custom-acp-name')!.value).toBe('')
    setValue(host.querySelector<HTMLInputElement>('#custom-acp-name')!, 'Second')
    expect(button('Save agent').disabled).toBe(true)
    setValue(host.querySelector<HTMLInputElement>('#custom-acp-command')!, 'agent')
    setValue(host.querySelector<HTMLTextAreaElement>('#custom-acp-arguments')!, '--acp')
    await act(async () => { host.querySelector<HTMLButtonElement>('[aria-label="Lightning"]')!.click() })
    expect(host.querySelector('[aria-label="Lightning"]')!.getAttribute('aria-pressed')).toBe('true')
    await act(async () => { button('Save agent').click() })
    await flush()
    expect(send).toHaveBeenCalledWith({ action: 'setCustomAcpAgent', payload: { id: '', displayName: 'Second', icon: 'zap', command: 'agent', arguments: ['--acp'], environment: [] } })
    expect([...host.querySelectorAll('[role="listitem"]')].map(item => item.textContent)).toEqual([expect.stringContaining('Fixture'), expect.stringContaining('Second')])
    expect(host.querySelector('[aria-label="Exact command"]')?.textContent).toBe('agent --acp')
  })

  it('edits an agent by id, keeps allowing blocked until saved, and blocks bad environment lines', async () => {
    setValue(host.querySelector<HTMLInputElement>('#custom-acp-command')!, 'agent')
    setValue(host.querySelector<HTMLTextAreaElement>('#custom-acp-arguments')!, '--acp')
    expect(button('Allow this command').disabled).toBe(true)
    expect(host.textContent).toContain('Save your changes to review the new command.')
    setValue(host.querySelector<HTMLInputElement>('#custom-acp-command')!, '')
    expect(button('Save agent').disabled).toBe(true)
    setValue(host.querySelector<HTMLInputElement>('#custom-acp-command')!, 'agent')
    setValue(host.querySelector<HTMLTextAreaElement>('#custom-acp-environment')!, 'BROKEN')
    expect(button('Save agent').disabled).toBe(true)
    expect(host.querySelector('#custom-acp-environment')!.getAttribute('aria-invalid')).toBe('true')
    setValue(host.querySelector<HTMLTextAreaElement>('#custom-acp-environment')!, 'AGENT_TOKEN=x')
    await act(async () => { button('Save agent').click() })
    await flush()
    expect(send).toHaveBeenCalledWith({ action: 'setCustomAcpAgent', payload: { id: 'agent-1', displayName: 'Fixture', icon: 'bot', command: 'agent', arguments: ['--acp'], environment: [{ name: 'AGENT_TOKEN', value: 'x' }] } })
    expect(host.querySelector('[aria-label="Exact command"]')?.textContent).toBe('agent --acp')
  })

  it('removes an agent only after confirming', async () => {
    await act(async () => { button('Remove agent').click() })
    expect(document.body.textContent).toContain('Remove Fixture?')
    expect(send).not.toHaveBeenCalledWith(expect.objectContaining({ action: 'removeCustomAcpAgent' }))
    const dialogRemove = [...document.querySelectorAll('[role="alertdialog"] button, [role="dialog"] button')].find(item => item.textContent?.trim() === 'Remove agent') as HTMLButtonElement
    await act(async () => { dialogRemove.click() })
    await flush()
    expect(send).toHaveBeenCalledWith({ action: 'removeCustomAcpAgent', payload: { id: 'agent-1' } })
    expect(host.querySelectorAll('[role="listitem"]')).toHaveLength(0)
    expect(host.textContent).toContain('No agents yet.')
  })

  it('offers only the built-in icons the app reports', async () => {
    const chips = [...host.querySelectorAll('#custom-acp-icon button')].map(item => item.getAttribute('aria-label'))
    expect(chips).toEqual(CUSTOM_ACP_ICONS.map(icon => icon.label))
    expect(CUSTOM_ACP_ICONS.map(icon => icon.id)).toEqual(ICONS)
    expect(host.querySelector('#custom-acp-icon input, #custom-acp-icon img')).toBeNull()
    act(() => root.unmount())
    send.mockImplementation(async () => ({ ok: true, data: list([agent()], { icons: ['bot', 'code'] }) }))
    await render()
    expect([...host.querySelectorAll('#custom-acp-icon button')].map(item => item.getAttribute('aria-label'))).toEqual(['Robot', 'Code'])
  })

  it('reports a save the app refused as one line in the notification system', async () => {
    send.mockImplementation(async ({ action }: { action: string }) => action === 'setCustomAcpAgent'
      ? { ok: false, error: 'Environment variable names must start with a letter or underscore and use only letters, digits and underscores.' }
      : { ok: true, data: list([agent()]) })
    setValue(host.querySelector<HTMLInputElement>('#custom-acp-name')!, 'Renamed')
    await act(async () => { button('Save agent').click() })
    await flush()
    expect(failure).toHaveBeenCalledWith('Environment variable names must start with a letter or underscore and use only letters, digits and underscores.', 'Your changes are kept.')
    expect(host.querySelector<HTMLInputElement>('#custom-acp-name')!.value).toBe('Renamed')
  })

  it('asks before leaving with unsaved edits and keeps the draft on Keep editing', async () => {
    const next = vi.fn()
    act(() => handle.current!.requestLeave(next))
    expect(next).toHaveBeenCalledTimes(1)
    setValue(host.querySelector<HTMLInputElement>('#custom-acp-name')!, 'Renamed')
    act(() => handle.current!.requestLeave(next))
    await flush()
    expect(next).toHaveBeenCalledTimes(1)
    expect(document.body.textContent).toContain('Unsaved custom ACP agent')
    await act(async () => { button('Keep editing').click() })
    expect(host.querySelector<HTMLInputElement>('#custom-acp-name')!.value).toBe('Renamed')
  })

  it('reports a settings file that could not be read at startup', async () => {
    act(() => root.unmount())
    send.mockImplementation(async () => ({ ok: true, data: list([], { loadError: 'The custom ACP agent settings file is damaged. Saving it in Settings replaces the file.' }) }))
    await render()
    expect(failure).toHaveBeenCalledWith('The custom ACP agent settings file is damaged. Saving it in Settings replaces the file.', 'The list shows no agents until you save one.')
    act(() => root.unmount())
    await render()
    expect(failure).toHaveBeenCalledTimes(1)
  })

  it('shows the current command again when allowing is refused because it changed', async () => {
    send.mockImplementation(async ({ action }: { action: string }) => action === 'allowCustomAcpAgent'
      ? { ok: false, error: 'The command for Fixture now finds a different program. Review it again before allowing it.' }
      : { ok: true, data: list([agent({ program: '/opt/other/python3' })]) })
    await act(async () => { button('Allow this command').click() })
    await flush()
    expect(failure).toHaveBeenCalledWith('The command for Fixture now finds a different program. Review it again before allowing it.', 'Review the command and try again.')
    expect(host.textContent).toContain('Runs /opt/other/python3.')
  })

  it('keeps showing the saved name after Save and leave from the agent\'s own row', async () => {
    act(() => row('Fixture').click())
    const name = () => host.querySelector<HTMLInputElement>('#custom-acp-name')!
    setValue(name(), 'Renamed')
    act(() => row('Fixture').click())
    await act(async () => { button('Save and leave').click() })
    await flush()
    expect(agents[0].displayName).toBe('Renamed')
    expect(name().value).toBe('Renamed')
    expect(button('Save agent').disabled).toBe(true)
  })

  it('does not save a new agent without a command, from the page or when leaving', async () => {
    await act(async () => { button('Add agent').click() })
    setValue(host.querySelector<HTMLInputElement>('#custom-acp-name')!, 'Half done')
    expect(button('Save agent').disabled).toBe(true)
    act(() => handle.current!.requestLeave(vi.fn()))
    const leave = [...document.querySelectorAll<HTMLButtonElement>('[role="alertdialog"] button, [role="dialog"] button')].find(item => item.textContent?.trim() === 'Save and leave')!
    expect(leave.disabled).toBe(true)
  })
})
