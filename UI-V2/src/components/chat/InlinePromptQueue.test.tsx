// @vitest-environment jsdom
import { act } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { InlinePromptQueue } from './InlinePromptQueue'
import type { AcpQueuedPrompt } from '../../store/cpp/types'
import { reportAppFailure } from '../../utils/appFailure'

vi.mock('../../utils/appFailure', () => ({ reportAppFailure: vi.fn() }))

const prompt = (id: string, text = id, attachments: AcpQueuedPrompt['attachments'] = []): AcpQueuedPrompt => ({ id, revision: 1, text, uamAgentId: 'agent', markdownStoreFiles: ['/skill.md'], attachments, goalMode: false, goalId: '' })
let host: HTMLDivElement
let root: Root
let props: Parameters<typeof InlinePromptQueue>[0]
const button = (label: string, index = 0) => host.querySelectorAll<HTMLButtonElement>(`button[aria-label="${label}"]`)[index]
const click = async (target: HTMLButtonElement) => { await act(async () => target.click()) }
const editText = (value: string, caret = value.length, inputType = 'insertText') => act(() => {
  const textarea = host.querySelector('textarea')!
  Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype, 'value')!.set!.call(textarea, value)
  textarea.setSelectionRange(caret, caret)
  textarea.dispatchEvent(new InputEvent('input', { bubbles: true, inputType }))
})
beforeEach(() => {
  globalThis.IS_REACT_ACT_ENVIRONMENT = true
  host = document.createElement('div')
  document.body.appendChild(host)
  root = createRoot(host)
  props = { prompts: [prompt('a'), prompt('b')], onEdit: vi.fn(async () => true), onReorder: vi.fn(async () => true), onSteer: vi.fn(async () => true), onRemove: vi.fn(async () => true) }
  act(() => root.render(<InlinePromptQueue {...props} />))
})
afterEach(() => { act(() => root.unmount()); host.remove() })

describe('inline queued prompts', () => {
  it('keeps each image with its place while a queued prompt is edited', async () => {
    const image = (id: string) => ({ id, name: 'image.png', type: 'image', size: 1 })
    const file = { id: 'file', name: 'notes.txt', type: 'file', size: 1 }
    props.prompts = [prompt('a', 'Match [Image: image.png] to [Image: image.png]', [file, image('one'), image('two')])]
    act(() => root.render(<InlinePromptQueue {...props} />))
    const names = () => Array.from(host.querySelectorAll('[aria-label="Queued prompt attachments"] .uam-queue-chip__name'), (chip) => chip.textContent)
    const save = async () => { await click(Array.from(host.querySelectorAll('button')).find((candidate) => candidate.textContent === 'Save')!) }
    await click(button('Edit queued prompt'))
    editText('Now match [Image: image.png] to [Image: image.png]', 5)
    await save()
    expect(props.onEdit).toHaveBeenLastCalledWith('a', 1, 'Now match [Image: image.png] to [Image: image.png]', undefined)

    // Deleting a marker drops its image; removing an image's chip takes its marker out of the text.
    await click(button('Edit queued prompt'))
    editText('Match  to [Image: image.png]', 6)
    expect(names()).toEqual(['notes.txt', 'image.png'])
    await save()
    expect(props.onEdit).toHaveBeenLastCalledWith('a', 1, 'Match  to [Image: image.png]', ['file', 'two'])
    await click(button('Edit queued prompt'))
    await click(button('Remove image.png attachment', 1))
    expect(host.querySelector('textarea')!.value).toBe('Match [Image: image.png] to ')
    await save()
    expect(props.onEdit).toHaveBeenLastCalledWith('a', 1, 'Match [Image: image.png] to ', ['file', 'one'])
  })

  it('brings each same-named image back to its own place when two deletions are undone', async () => {
    const image = (id: string) => ({ id, name: 'image.png', type: 'image', size: 1 })
    const text = 'a [Image: image.png] b [Image: image.png] c'
    props.prompts = [prompt('a', text, [image('one'), image('two')])]
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Edit queued prompt'))
    editText('a  b [Image: image.png] c', 2, 'deleteContentBackward')
    editText('a  b  c', 5, 'deleteContentBackward')
    editText('a  b [Image: image.png] c', 23, 'historyUndo')
    editText(text, 20, 'historyUndo')
    await click(Array.from(host.querySelectorAll('button')).find((candidate) => candidate.textContent === 'Save')!)
    expect(props.onEdit).toHaveBeenLastCalledWith('a', 1, text, undefined)
  })

  it('takes back a move of one of two same-named images when it is undone', async () => {
    const image = (id: string) => ({ id, name: 'i.png', type: 'image', size: 1 })
    const line = '[Image: i.png]\n'
    props.prompts = [prompt('a', line + line, [image('one'), image('two')])]
    act(() => root.render(<InlinePromptQueue {...props} />))
    const save = () => click(Array.from(host.querySelectorAll('button')).find((candidate) => candidate.textContent === 'Save')!)
    await click(button('Edit queued prompt'))
    editText(line, 0, 'deleteByCut')
    editText(line + line, 30, 'insertFromPaste')
    editText(line, 0, 'historyUndo')
    editText(line + line, 15, 'historyUndo')
    await save()
    expect(props.onEdit).toHaveBeenLastCalledWith('a', 1, line + line, undefined)
    await click(button('Edit queued prompt'))
    editText(line, 0, 'deleteByCut')
    editText(line + line, 30, 'insertFromPaste')
    await save()
    expect(props.onEdit).toHaveBeenLastCalledWith('a', 1, line + line, ['two', 'one'])
  })

  it('removes a legacy unsent input once and keeps it visible after a rejected save', async () => {
    let finish!: (ok: boolean) => void
    props.prompts = []
    props.unsentPrompts = [{ messageIndex: 0, text: 'Legacy unsent input', attachments: [], retryable: false }]
    props.onRemoveUnsent = vi.fn(() => new Promise((resolve) => { finish = resolve }))
    act(() => root.render(<InlinePromptQueue {...props} />))
    const remove = button('Remove unsent prompt')
    expect(remove).toBeTruthy()
    expect(remove.disabled).toBe(false)
    act(() => { remove.click(); remove.click() })
    expect(props.onRemoveUnsent).toHaveBeenCalledExactlyOnceWith(0, undefined)
    expect(remove.disabled).toBe(true)
    expect(host.textContent).toContain('Legacy unsent input')
    await act(async () => finish(false))
    expect(host.textContent).toContain('Legacy unsent input')
    expect(reportAppFailure).toHaveBeenCalledWith(expect.stringContaining('could not be removed'), expect.anything())
    expect(remove.disabled).toBe(false)
  })

  it('blocks unsent removal alongside other readonly recovery actions', async () => {
    props.prompts = []
    props.unsentPrompts = [{ messageIndex: 0, text: 'Readonly unsent input', attachments: [], retryable: false }]
    props.unsentActionsDisabled = true
    props.onRemoveUnsent = vi.fn(async () => true)
    act(() => root.render(<InlinePromptQueue {...props} />))
    expect(button('Remove unsent prompt').disabled).toBe(true)
    await click(button('Remove unsent prompt'))
    expect(props.onRemoveUnsent).not.toHaveBeenCalled()
  })

  it.each(['stable', 'legacy'] as const)('identifies files in an attachment-only %s row without changing the queue', (identity) => {
    const queued = { ...prompt('a', '', [{ id: 'image', name: 'photo.png', path: '/project/photo.png', type: 'image', size: 1 }]), markdownStoreFiles: ['C:\\skills\\review.md'] }
    props.prompts = [identity === 'legacy' ? { ...queued, id: undefined, revision: undefined } : queued]
    act(() => root.render(<InlinePromptQueue {...props} />))
    const files = host.querySelector('[aria-label="Queued 1 files"]')!
    expect(files.textContent).toContain('photo.png')
    expect(files.textContent).toContain('review.md')
    expect(files.querySelector('[title="/project/photo.png"]')).not.toBeNull()
    expect(files.querySelector('button')).toBeNull()
    expect(props.onEdit).not.toHaveBeenCalled()
    expect(props.onSteer).not.toHaveBeenCalled()
    expect(props.prompts[0].attachments).toEqual(queued.attachments)
  })
  it('edits only the queue snapshot and submits its stable ID and revision', async () => {
    await click(button('Edit queued prompt'))
    editText('Changed queued text')
    await click(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Save')!)
    expect(props.onEdit).toHaveBeenCalledWith('a', 1, 'Changed queued text', undefined)
    expect(host.querySelector('textarea')).toBeNull()
    expect(props.prompts[0]).toEqual(prompt('a'))
  })
  it('keeps the edit on save failure and prevents duplicate admission while pending', async () => {
    let finish!: (ok: boolean) => void
    props.onEdit = vi.fn(() => new Promise((resolve) => { finish = resolve }))
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Edit queued prompt'))
    editText('Keep my edit')
    const save = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Save')!
    act(() => { save.click(); save.click() })
    expect(props.onEdit).toHaveBeenCalledTimes(1)
    expect(save.disabled).toBe(true)
    expect(button('Remove queued prompt').disabled).toBe(true)
    await act(async () => finish(false))
    expect((host.querySelector('textarea') as HTMLTextAreaElement).value).toBe('Keep my edit')
    expect(reportAppFailure).toHaveBeenCalledWith(expect.stringContaining('could not be saved'), expect.anything())
  })
  it('removes only the selected queued attachment and saves the remaining IDs', async () => {
    const attachments = [
      { id: 'keep', name: 'keep.png', type: 'image', size: 1 },
      { id: 'remove', name: 'remove.txt', type: 'file', size: 1 },
    ]
    props.prompts = [prompt('a', 'queued text', attachments)]
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Edit queued prompt'))
    expect(host.textContent).toContain('Editing queued 1')
    expect(host.textContent).toContain('keep.png')
    await click(button('Remove remove.txt attachment'))
    expect(host.textContent).toContain('keep.png')
    expect(host.textContent).not.toContain('remove.txt')
    await click(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Save')!)
    expect(props.onEdit).toHaveBeenCalledWith('a', 1, 'queued text', ['keep'])
  })
  it.each(['button', 'keyboard'] as const)('saves an attachment-only prompt from the %s', async (submit) => {
    props.prompts = [{ ...prompt('a', '', [
      { id: 'keep', name: 'keep.png', type: 'image', size: 1 },
      { id: 'remove', name: 'remove.txt', type: 'file', size: 1 },
    ]), markdownStoreFiles: [] }]
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Edit queued prompt'))
    await click(button('Remove remove.txt attachment'))
    const save = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Save')!
    expect(save.disabled).toBe(false)
    if (submit === 'button') await click(save)
    else await act(async () => host.querySelector('textarea')!.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', metaKey: true, bubbles: true, cancelable: true })))
    expect(props.onEdit).toHaveBeenCalledWith('a', 1, '', ['keep'])
    expect(host.querySelector('textarea')).toBeNull()
  })
  it('disables blank save after every attachment is removed and preserves the draft on failure', async () => {
    props.prompts = [{ ...prompt('a', 'queued text', [{ id: 'only', name: 'only.png', type: 'image', size: 1 }]), markdownStoreFiles: [] }]
    props.onEdit = vi.fn(async () => false)
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Edit queued prompt'))
    await click(button('Remove only.png attachment'))
    editText('')
    const save = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Save')!
    expect(save.disabled).toBe(true)
    editText('keep this text')
    await click(save)
    expect((host.querySelector('textarea') as HTMLTextAreaElement).value).toBe('keep this text')
    expect(reportAppFailure).toHaveBeenCalledWith(expect.stringContaining('could not be saved'), expect.anything())
  })
  it.each(['stale', 'prepared'] as const)('blocks attachment removal from a %s queue row', async (change) => {
    const attachments = [{ id: 'keep', name: 'keep.png', type: 'image' as const, size: 1 }]
    props.prompts = [prompt('a', 'queued text', attachments)]
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Edit queued prompt'))
    const updated = prompt('a', 'queued text', attachments)
    props.prompts = [change === 'stale' ? { ...updated, revision: 2 } : { ...updated, prepared: true }]
    act(() => root.render(<InlinePromptQueue {...props} />))
    const remove = button('Remove keep.png attachment')
    expect(remove.disabled).toBe(true)
    await click(remove)
    expect(host.textContent).toContain('keep.png')
    expect(props.onEdit).not.toHaveBeenCalled()
  })
  it('blocks attachment removal while a save is pending', async () => {
    let finish!: (ok: boolean) => void
    props.prompts = [prompt('a', 'queued text', [
      { id: 'keep', name: 'keep.png', type: 'image', size: 1 },
      { id: 'remove', name: 'remove.txt', type: 'file', size: 1 },
    ])]
    props.onEdit = vi.fn(() => new Promise((resolve) => { finish = resolve }))
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Edit queued prompt'))
    const save = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Save')!
    const remove = button('Remove remove.txt attachment')
    act(() => { save.click(); remove.click() })
    expect(remove.disabled).toBe(true)
    await click(remove)
    expect(host.textContent).toContain('remove.txt')
    expect(props.onEdit).toHaveBeenCalledTimes(1)
    await act(async () => finish(true))
  })
  it('keeps markdown-store files readonly and permits a blank markdown-only prompt save', async () => {
    props.prompts = [{ ...prompt('a', ''), markdownStoreFiles: ['/skills/workflow.md'] }]
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Edit queued prompt'))
    expect(host.querySelector('[aria-label="Queued Skills context"]')?.textContent).toBe('workflow.md')
    const save = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Save')!
    expect(save.disabled).toBe(false)
    expect(host.querySelector('[aria-label="Remove workflow.md attachment"]')).toBeNull()
    await click(save)
    expect(props.onEdit).toHaveBeenCalledWith('a', 1, '', undefined)
  })
  it('reorders a complete expected queue snapshot and shows rejection', async () => {
    props.onReorder = vi.fn(async () => false)
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Move queued prompt down'))
    expect(props.onReorder).toHaveBeenCalledWith([{ id: 'a', revision: 1 }, { id: 'b', revision: 1 }], ['b', 'a'])
    expect(reportAppFailure).toHaveBeenCalledWith(expect.stringContaining('could not be reordered'), expect.anything())
    expect(button('Move queued prompt up').disabled).toBe(true)
  })
  it.each([['Default', '', 180], ['Slow', '1.5', 270], ['Fast', '0.67', 120.6], ['Off', '0', 0]])('slides reordered rows for the %s Animation speed', (_speed, scale, duration) => {
    // Rows sit 30px apart in DOM order, so a reorder gives each row a real offset to slide from.
    const rect = vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockImplementation(function (this: HTMLElement) {
      const index = this.parentElement ? Array.from(this.parentElement.children).indexOf(this) : 0
      return { top: index * 30, bottom: index * 30 + 30, left: 0, right: 0, width: 0, height: 30, x: 0, y: index * 30, toJSON: () => ({}) }
    })
    const animate = vi.fn()
    Object.defineProperty(HTMLElement.prototype, 'animate', { value: animate, configurable: true })
    vi.stubGlobal('matchMedia', (query: string) => ({ matches: false, media: query, addEventListener() {}, removeEventListener() {} }))
    document.documentElement.style.setProperty('--motion-scale', scale)
    try {
      act(() => root.render(<InlinePromptQueue {...props} prompts={[prompt('a'), prompt('b')]} />)) // records the measured positions
      expect(animate).not.toHaveBeenCalled()
      act(() => root.render(<InlinePromptQueue {...props} prompts={[prompt('b'), prompt('a')]} />))
      if (duration === 0) expect(animate).not.toHaveBeenCalled()
      else {
        expect(animate).toHaveBeenCalledTimes(2)
        for (const [, options] of animate.mock.calls) expect(options.duration).toBeCloseTo(duration)
      }
    } finally {
      document.documentElement.style.removeProperty('--motion-scale')
      delete (HTMLElement.prototype as { animate?: unknown }).animate
      vi.unstubAllGlobals()
      rect.mockRestore()
    }
  })
  it('drags a queued row onto another and submits the same expected snapshot as the buttons', async () => {
    const dragEvent = (type: string, target: Element) => {
      const event = new Event(type, { bubbles: true, cancelable: true })
      Object.defineProperty(event, 'dataTransfer', { value: { effectAllowed: '', dropEffect: '', setData: vi.fn() } })
      act(() => { target.dispatchEvent(event) })
    }
    const rowA = host.querySelector('[data-queue-id="a"]')!
    const rowB = host.querySelector('[data-queue-id="b"]')!
    expect(rowA.getAttribute('draggable')).toBe('true')
    dragEvent('dragstart', rowA)
    dragEvent('dragover', rowB)
    dragEvent('drop', rowB)
    await act(async () => {})
    expect(props.onReorder).toHaveBeenCalledWith([{ id: 'a', revision: 1 }, { id: 'b', revision: 1 }], ['b', 'a'])
  })
  it('does not allow dragging a held queue', () => {
    props.held = true
    act(() => root.render(<InlinePromptQueue {...props} />))
    expect(host.querySelector('[data-queue-id="a"]')!.getAttribute('draggable')).toBeNull()
  })
  it('retains text when a queued item changes or dispatches during editing', async () => {
    await click(button('Edit queued prompt'))
    editText('Unsent queue edit')
    props.prompts = [prompt('b')]
    act(() => root.render(<InlinePromptQueue {...props} />))
    expect((host.querySelector('textarea') as HTMLTextAreaElement).value).toBe('Unsent queue edit')
    const save = Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Save')!
    expect(save.disabled).toBe(true)
    expect(host.querySelector('[role="alert"]')?.textContent).toContain('Queued prompt changed')
    await click(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Cancel')!)
    expect(host.querySelector('textarea')).toBeNull()
  })
  it('disables prepared rows and reorder without disabling an independent editable row', () => {
    props.prompts = [{ ...prompt('a'), prepared: true }, prompt('b')]
    act(() => root.render(<InlinePromptQueue {...props} />))
    expect(button('Edit queued prompt').disabled).toBe(true)
    expect(button('Remove queued prompt').disabled).toBe(true)
    expect(button('Steer with this prompt now').disabled).toBe(true)
    expect(button('Move queued prompt up', 1).disabled).toBe(true)
    expect(button('Edit queued prompt', 1).disabled).toBe(false)
  })
  it('keeps existing steer and remove actions at each visible queue index', async () => {
    await click(button('Steer with this prompt now', 1))
    await click(button('Remove queued prompt'))
    expect(props.onSteer).toHaveBeenCalledWith(1, { id: 'b', revision: 1 })
    expect(props.onRemove).toHaveBeenCalledWith(0, { id: 'a', revision: 1 })
  })
  it('preserves legacy index fallback when an older runtime provides no identity', async () => {
    props.prompts = [{ ...prompt('legacy'), id: undefined, revision: undefined }]
    act(() => root.render(<InlinePromptQueue {...props} />))
    await click(button('Remove queued prompt'))
    expect(props.onRemove).toHaveBeenCalledWith(0, undefined)
    expect(button('Edit queued prompt').disabled).toBe(true)
  })

  it('keeps held edits available, blocks steering, and admits Resume once without losing queued work on failure', async () => {
    let finish!: (ok: boolean) => void
    props.held = true
    props.onResume = vi.fn(() => new Promise((resolve) => { finish = resolve }))
    const submitComposer = vi.fn((event: React.FormEvent) => event.preventDefault())
    act(() => root.render(<form onSubmit={submitComposer}><InlinePromptQueue {...props} /></form>))
    const resume = () => Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Resume queue')!
    expect(button('Edit queued prompt').disabled).toBe(false)
    expect(button('Remove queued prompt').disabled).toBe(false)
    expect(button('Move queued prompt down').disabled).toBe(false)
    expect(button('Steer with this prompt now').disabled).toBe(true)
    await click(button('Edit queued prompt'))
    editText('Keep this queued edit')
    expect(resume().disabled).toBe(true)
    expect((host.querySelector('textarea') as HTMLTextAreaElement).value).toBe('Keep this queued edit')
    await click(Array.from(host.querySelectorAll<HTMLButtonElement>('button')).find((entry) => entry.textContent === 'Cancel')!)
    act(() => { resume().click(); resume().click() })
    expect(props.onResume).toHaveBeenCalledTimes(1)
    expect(props.onResume).toHaveBeenCalledWith([{ id: 'a', revision: 1 }, { id: 'b', revision: 1 }])
    await act(async () => finish(false))
    expect(reportAppFailure).toHaveBeenCalledWith(expect.stringContaining('could not be resumed'), expect.anything())
    expect(props.prompts).toEqual([prompt('a'), prompt('b')])
    expect(resume().disabled).toBe(false)
    expect(submitComposer).not.toHaveBeenCalled()
  })

})

it('handles queued edit shortcuts without escaping into chat cancellation', async () => {
  act(() => root.render(<InlinePromptQueue {...props} />))
  const escaped = vi.fn()
  document.addEventListener('keydown', escaped)
  await click(button('Edit queued prompt'))
  editText('Saved with shortcut')
  await act(async () => host.querySelector('textarea')!.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', ctrlKey: true, bubbles: true, cancelable: true })))
  expect(props.onEdit).toHaveBeenCalledWith('a', 1, 'Saved with shortcut', undefined)
  expect(escaped).not.toHaveBeenCalled()
  await click(button('Edit queued prompt'))
  await act(async () => host.querySelector('textarea')!.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })))
  expect(host.querySelector('textarea')).toBeNull()
  expect(escaped).not.toHaveBeenCalled()
  document.removeEventListener('keydown', escaped)
})


it('offers local editing only for ordinary unsent rows and leaves direct receipts without an edit action', async () => {
  props.prompts = []
  props.unsentPrompts = [
    { messageIndex: 7, text: 'Ordinary unsent', attachments: [], retryable: true },
    { messageIndex: 8, text: 'Direct recovery receipt', attachments: [], retryable: false, receipt: { id: 'direct', revision: 1 } },
  ]
  props.onEditUnsent = vi.fn()
  act(() => root.render(<InlinePromptQueue {...props} />))
  const ordinary = host.querySelector('[data-unsent-message-index="7"]')!
  const receipt = host.querySelector('[data-unsent-receipt-id="direct"]')!
  const edit = ordinary.querySelector<HTMLButtonElement>('[aria-label="Edit unsent message"]')!
  expect(edit.disabled).toBe(false)
  expect(receipt.querySelector('[aria-label="Edit unsent message"]')).toBeNull()
  expect(host.querySelector('[aria-label="Edit message in new branch"]')).toBeNull()
  await click(edit)
  expect(props.onEditUnsent).toHaveBeenCalledExactlyOnceWith(7, 'Ordinary unsent')
  expect(props.onEdit).not.toHaveBeenCalled()
})
