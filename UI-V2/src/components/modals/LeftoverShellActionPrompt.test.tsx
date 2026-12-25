import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, describe, expect, it, vi } from 'vitest'

const bridge = vi.hoisted(() => ({ send: vi.fn() }))
vi.mock('../../ipc/cefBridge', async (original) => ({ ...await original<typeof import('../../ipc/cefBridge')>(), sendToCEF: bridge.send }))
import { LeftoverShellActionPrompt } from './LeftoverShellActionPrompt'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const actions = [
  { id: '1.json', label: 'Bug Fix', paths: ['/work/Café app', '/work/other'] },
  { id: '2.json', label: '', paths: ['/work/notes.txt'] },
]

async function mount(found: unknown[], resolve: () => unknown = async () => ({ ok: true })) {
  bridge.send.mockImplementation(async (request: { action: string }) =>
    request.action === 'getLeftoverShellActions' ? { ok: true, data: { actions: found } } : resolve())
  const host = document.createElement('div')
  document.body.append(host)
  const root = createRoot(host)
  await act(async () => root.render(<LeftoverShellActionPrompt />))
  return { dialog: () => document.querySelector('[role="alertdialog"]'), close: () => { act(() => root.unmount()); host.remove() } }
}

function button(label: string) {
  return Array.from(document.querySelectorAll('button')).find((item) => item.textContent === label)!
}

afterEach(() => bridge.send.mockReset())

describe('LeftoverShellActionPrompt', () => {
  it('asks about each unfinished action in turn and starts none unanswered', async () => {
    const view = await mount(actions)
    expect(view.dialog()?.textContent).toContain('“Bug Fix” was chosen for /work/Café app and 1 more')
    expect(view.dialog()?.querySelector('[role="alert"]')).toBeNull()
    expect(bridge.send).toHaveBeenCalledTimes(1)
    await act(async () => button('Run').click())
    expect(bridge.send).toHaveBeenLastCalledWith({ action: 'resolveLeftoverShellAction', payload: { id: '1.json', run: true } })
    expect(view.dialog()?.textContent).toContain('A shell action was chosen for /work/notes.txt, but')
    await act(async () => button("Don't run").click())
    expect(bridge.send).toHaveBeenLastCalledWith({ action: 'resolveLeftoverShellAction', payload: { id: '2.json', run: false } })
    expect(view.dialog()).toBeNull()
    view.close()
  })

  it('stays open with the reason when the answer is refused, and ignores Escape', async () => {
    const view = await mount(actions, async () => ({ ok: false, error: 'The saved request could not be removed.' }))
    await act(async () => { document.activeElement?.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })) })
    expect(bridge.send).toHaveBeenCalledTimes(1)
    await act(async () => button("Don't run").click())
    expect(view.dialog()?.querySelector('[role="alert"]')?.textContent).toBe('The saved request could not be removed.')
    expect(view.dialog()?.textContent).toContain('Bug Fix')
    view.close()
  })

  it('lets long paths wrap only after their separators, in the question and in the error', async () => {
    const parts = (root: Element | null | undefined) => root?.innerHTML.split('<wbr>')
    const view = await mount([{ id: '1.json', label: 'Bug Fix', paths: ['C:\\Users\\José\\My project'] }], async () => ({ ok: false, error: 'Could not remove /work/app/1.json' }))
    const question = view.dialog()?.querySelector('p')
    expect(parts(question)?.slice(1)).toEqual(['Users\\', 'José\\', expect.stringMatching(/^My project, but/)])
    expect(view.dialog()?.querySelector('.break-all')).toBeNull()
    await act(async () => button('Run').click())
    expect(parts(view.dialog()?.querySelector('[role="alert"]'))).toHaveLength(4)
    expect(view.dialog()?.querySelector('[role="alert"]')?.textContent).toBe('Could not remove /work/app/1.json')
    view.close()
  })

  it('shows nothing when no action was left over', async () => {
    const view = await mount([])
    expect(view.dialog()).toBeNull()
    view.close()
  })
})
