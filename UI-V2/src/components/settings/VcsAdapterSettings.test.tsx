import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { VcsAdapterSettings, parseArguments, type VcsAdapterView } from './VcsAdapterSettings'

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const send = vi.hoisted(() => vi.fn())
const failure = vi.hoisted(() => vi.fn())
const notice = vi.hoisted(() => vi.fn())
vi.mock('../../ipc/cefBridge', async importOriginal => ({ ...await importOriginal<typeof import('../../ipc/cefBridge')>(), sendToCEF: send }))
vi.mock('../../utils/appFailure', () => ({ reportAppFailure: failure, reportAppNotice: notice }))

const adapter = (patch: Partial<VcsAdapterView> = {}): VcsAdapterView => ({
  id: 'adapter-1', name: 'Folder', executable: '/usr/bin/python3', arguments: ['/opt/folder-adapter/adapter.py'],
  displayCommand: '/usr/bin/python3 /opt/folder-adapter/adapter.py', folders: ['/opt/folder-adapter'],
  fingerprint: 'a'.repeat(64), allowed: false, problem: '', ...patch,
})

let host: HTMLDivElement, root: Root
let registry: VcsAdapterView[]
const flush = () => act(async () => { await Promise.resolve(); await Promise.resolve(); await Promise.resolve() })
const button = (text: string) => [...document.querySelectorAll('button')].find(item => item.textContent?.trim() === text)
const setValue = (element: HTMLInputElement | HTMLTextAreaElement, value: string) => act(() => {
  const prototype = element instanceof HTMLTextAreaElement ? HTMLTextAreaElement.prototype : HTMLInputElement.prototype
  Object.getOwnPropertyDescriptor(prototype, 'value')!.set!.call(element, value)
  element.dispatchEvent(new Event('input', { bubbles: true }))
})
const click = async (element: Element | undefined | null) => { expect(element).toBeTruthy(); act(() => (element as HTMLElement).click()); await flush() }

beforeEach(() => {
  send.mockReset(); failure.mockReset(); notice.mockReset()
  registry = []
  send.mockImplementation(async ({ action, payload }: { action: string; payload?: Record<string, unknown> }) => {
    if (action === 'getVcsAdapters') return { ok: true, data: { adapters: registry } }
    if (action === 'addVcsAdapter') {
      if (String(payload?.executable).startsWith('/work/')) return { ok: false, error: 'The adapter lies inside a workspace. Install it in a folder of its own.' }
      registry = [...registry, adapter({ name: String(payload?.name), executable: String(payload?.executable), arguments: payload?.arguments as string[] })]
      return { ok: true, data: { adapters: registry } }
    }
    if (action === 'approveVcsAdapter') {
      if (payload?.fingerprint !== 'a'.repeat(64)) return { ok: false, error: "The adapter's files changed. Review it again before allowing it." }
      registry = registry.map(item => item.id === payload?.id ? { ...item, allowed: true } : item)
      return { ok: true, data: { adapters: registry } }
    }
    if (action === 'removeVcsAdapter') {
      registry = registry.filter(item => item.id !== payload?.id)
      return { ok: true, data: { adapters: registry } }
    }
    return { ok: false, error: 'unexpected' }
  })
  host = document.createElement('div'); document.body.append(host); root = createRoot(host)
})

afterEach(() => { act(() => root.unmount()); host.remove() })

const render = async () => { act(() => root.render(<VcsAdapterSettings />)); await flush() }

describe('VCS adapter settings', () => {
  it('keeps arguments exactly, including empty ones, without a trailing one', () => {
    expect(parseArguments('')).toEqual([])
    expect(parseArguments('a\r\n\n b \n')).toEqual(['a', '', ' b '])
  })

  it('registers an adapter with one argument per line, then allows it after showing the exact command', async () => {
    await render()
    expect(document.body.textContent).toContain('No adapters yet.')
    await click(button('Add adapter'))
    expect(document.getElementById('vcs-adapter-arguments')!.classList.contains('uam-field--area')).toBe(true)
    await click(button('Cancel'))
    await click(button('Add adapter'))
    setValue(document.getElementById('vcs-adapter-name') as HTMLInputElement, 'Folder')
    setValue(document.getElementById('vcs-adapter-program') as HTMLInputElement, ' /usr/bin/python3 ')
    setValue(document.getElementById('vcs-adapter-arguments') as HTMLTextAreaElement, '/opt/folder-adapter/adapter.py\n\n--two words\n')
    await click(document.querySelector('[role="dialog"] .uam-dialog__footer .uam-btn--primary'))
    expect(send).toHaveBeenCalledWith({ action: 'addVcsAdapter', payload: { name: 'Folder', executable: '/usr/bin/python3', arguments: ['/opt/folder-adapter/adapter.py', '', '--two words'] } })
    expect(document.querySelector('[role="alertdialog"]')).toBeNull()
    expect(notice).toHaveBeenCalledWith('VCS adapter added.', 'success')

    await click(button('Review and allow'))
    const dialog = document.querySelector('[role="alertdialog"]')!
    const command = dialog.querySelector('[aria-label="Exact command"]')!
    // One line per argv element, wrapping only after path separators.
    expect([...command.children].map((line) => line.textContent)).toEqual(['/usr/bin/python3', '/opt/folder-adapter/adapter.py', '""', '--two words'])
    expect(command.children[1].querySelectorAll('wbr')).toHaveLength(3)
    expect(dialog.textContent).toContain('/opt/folder-adapter')
    await click(button('Allow'))
    expect(send).toHaveBeenCalledWith({ action: 'approveVcsAdapter', payload: { id: 'adapter-1', fingerprint: 'a'.repeat(64) } })
    expect(button('Review and allow')).toBeUndefined()
    expect(document.querySelector('[aria-label="Allowed"]')).not.toBeNull()
  })

  it('keeps the add dialog open with the reason when the adapter is refused', async () => {
    await render()
    await click(button('Add adapter'))
    setValue(document.getElementById('vcs-adapter-name') as HTMLInputElement, 'Inside')
    setValue(document.getElementById('vcs-adapter-program') as HTMLInputElement, '/work/repo/adapter')
    await click(document.querySelector('[role="dialog"] .uam-dialog__footer .uam-btn--primary'))
    const dialog = document.querySelector('[role="dialog"]')!
    expect(dialog.textContent).toContain('The adapter lies inside a workspace.')
    expect((document.getElementById('vcs-adapter-program') as HTMLInputElement).value).toBe('/work/repo/adapter')
    expect(registry).toEqual([])
  })

  it('shows a changed adapter again for review instead of allowing what was shown before', async () => {
    registry = [adapter({ fingerprint: 'b'.repeat(64), problem: "The adapter's files changed since you allowed it. Review it again." })]
    await render()
    expect(document.body.textContent).toContain("The adapter's files changed since you allowed it.")
    await click(button('Review and allow'))
    registry = [adapter({ fingerprint: 'c'.repeat(64) })]
    await click(button('Allow'))
    expect(document.querySelector('[role="alertdialog"]')!.textContent).toContain('Review it again before allowing it.')
    expect(registry[0].allowed).toBe(false)
  })

  it('shows why an adapter cannot be allowed beside its disabled button', async () => {
    registry = [adapter({ fingerprint: '', problem: "The adapter's program was not found." })]
    await render()
    const allow = button('Review and allow')!
    expect(allow.disabled).toBe(true)
    const status = document.body.querySelector('.uam-set-row__status')!
    expect(status.textContent).toBe("The adapter's program was not found.")
    expect(status.querySelector('svg')).not.toBeNull()
    expect(allow.getAttribute('aria-describedby')).toContain(status.id)
  })

  it('offers to turn an adapter back on where it was turned off after repeated stops', async () => {
    registry = [adapter({ allowed: true, turnedOffWorkspaces: 1 })]
    send.mockImplementation(async ({ action, payload }: { action: string; payload?: Record<string, unknown> }) => {
      if (action === 'getVcsAdapters') return { ok: true, data: { adapters: registry } }
      if (action === 'turnOnVcsAdapter') { registry = registry.map(item => item.id === payload?.id ? { ...item, turnedOffWorkspaces: 0 } : item); return { ok: true, data: { adapters: registry } } }
      return { ok: false, error: 'unexpected' }
    })
    await render()
    expect(document.body.querySelector('.uam-set-row__status')!.textContent).toBe('Turned off in one workspace after it stopped three times.')
    await click(button('Turn back on'))
    expect(send).toHaveBeenCalledWith({ action: 'turnOnVcsAdapter', payload: { id: 'adapter-1' } })
    expect(button('Turn back on')).toBeUndefined()
    // The pressed button is gone, so focus moves to the same row's Remove button rather than the page.
    expect(document.activeElement?.getAttribute('aria-label')).toBe('Remove Folder')
    expect(notice).toHaveBeenCalledWith('Folder is on again.', 'success')
  })

  it('removes an adapter after confirmation', async () => {
    registry = [adapter({ allowed: true })]
    await render()
    await click(document.querySelector('button[aria-label="Remove Folder"]'))
    await click(button('Remove adapter'))
    expect(send).toHaveBeenCalledWith({ action: 'removeVcsAdapter', payload: { id: 'adapter-1' } })
    expect(document.body.textContent).toContain('No adapters yet.')
  })
})
