import { act, createRef } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { ComposerRichInput, composerInputText, type ComposerInputHandlers } from './ComposerRichInput'
import { createComposerDraftStore } from './composerDraftStore'
import { copySelection, dispatchBeforeInput, inputSelection, inputValue, paste, pressKey, setInputSelection, setInputValue, typeText } from '../../test/composerInput'

const SKILLS = [
  { filePath: 'skills/code-review.md', title: 'Code review', commandName: 'code-review' },
  { filePath: 'skills/deploy.md', title: 'Deploy', commandName: 'deploy' },
]

let root: Root | null = null
let host: HTMLDivElement | null = null
afterEach(() => {
  act(() => root?.unmount())
  host?.remove()
  root = null
  host = null
})

// Commands that begin with another command's name, and one that begins a path.
const PREFIX_SKILLS = [...SKILLS, ...['code', 'deploy-prod', 'review', 'review-pr', 'docs'].map((commandName) => ({ filePath: `skills/${commandName}.md`, title: commandName, commandName }))]

function mount({ text = '', editingText = null as string | null, disabled = false, readOnly = false, skills = SKILLS } = {}) {
  const store = createComposerDraftStore(text)
  const handlers = {
    onChange: vi.fn((value: string, selection: { start: number; end: number }) => store.setText(value, selection)),
    onSelect: vi.fn((selection: { start: number; end: number }) => store.setSelection(selection)),
    onKeyDown: vi.fn(),
    onBlur: vi.fn(),
    onPaste: vi.fn(),
  } satisfies ComposerInputHandlers
  const inputRef = createRef<HTMLDivElement>()
  const handlersRef = { current: handlers }
  host = document.createElement('div')
  document.body.append(host)
  root = createRoot(host)
  const render = (editing: string | null, nowDisabled = disabled, nowSkills = skills, nowReadOnly = readOnly) => root!.render(<ComposerRichInput draftStore={store} editingText={editing} inputRef={inputRef} handlersRef={handlersRef}
    placeholder="Message" disabled={nowDisabled} readOnly={nowReadOnly} ariaExpanded={false} skillEntries={nowSkills} />)
  act(() => render(editingText))
  const el = inputRef.current!
  return { store, handlers, el, render, chips: () => Array.from(el.querySelectorAll('.uam-composer-chip')).map((chip) => chip.getAttribute('data-token')) }
}

/** The DOM selection's ends, each as "chip" when it is inside a chip (where the browser sends no edits) or "text". */
function selectionEnds() {
  const selection = document.getSelection()!
  return [selection.anchorNode, selection.focusNode].map((node) => (node instanceof Element ? node : node?.parentElement)?.closest('.uam-composer-chip') ? 'chip' : 'text')
}

/**
 * jsdom lays nothing out, so this gives the input one: 20px lines, three of them visible, the input's top at 100.
 * The boxes follow scrollTop, as a real layout's do.
 */
function fakeLayout(el: HTMLElement) {
  const line = (node: Node, offset = 0) => {
    let before = node.nodeType === 3 ? (node as Text).data.slice(0, offset) : ''
    for (let sibling = node.previousSibling; sibling; sibling = sibling.previousSibling) before = (sibling.textContent ?? '') + before
    return before.split('\n').length - 1
  }
  const box = (top: number, height: number) => ({ top, bottom: top + height, left: 0, right: 0, width: 0, height, x: 0, y: top, toJSON: () => ({}) }) as DOMRect
  const lineBox = (index: number) => box(100 + index * 20 - el.scrollTop, 20)
  Object.defineProperty(el, 'clientHeight', { configurable: true, get: () => 60 })
  Object.defineProperty(el, 'scrollHeight', { configurable: true, get: () => (inputValue(el).split('\n').length) * 20 })
  const rangePrototype = Range.prototype as unknown as { getClientRects?: () => DOMRect[] }
  rangePrototype.getClientRects = function (this: Range) { return [lineBox(line(this.startContainer, this.startOffset))] }
  const elementBox = vi.spyOn(Element.prototype, 'getBoundingClientRect').mockImplementation(function (this: Element) { return this === el ? box(100, 60) : lineBox(line(this)) })
  return () => { delete rangePrototype.getClientRects; elementBox.mockRestore() }
}

describe('ComposerRichInput', () => {
  it('shows library skill tokens as atomic chips and reads back the exact draft, newlines included', () => {
    const text = 'Now run /code-review on src/auth\nthen /deploy\n'
    const { el, chips } = mount({ text })
    expect(chips()).toEqual(['/code-review', '/deploy'])
    expect(inputValue(el)).toBe(text)
    expect(composerInputText(el)).toBe(text)
    const chip = el.querySelector('.uam-composer-chip')!
    expect(chip.getAttribute('contenteditable')).toBe('false')
    expect(chip.textContent).toBe('/code-review, skill Code review')
    expect(chip.querySelector('svg')?.getAttribute('aria-hidden')).toBe('true')
    // The trailing newline keeps its empty line without adding a character.
    expect(el.lastElementChild?.matches('br[data-end]')).toBe(true)
    const description = document.getElementById(el.getAttribute('aria-describedby')!)
    expect(description?.textContent).toBe('Skills: Code review, Deploy')
    expect(el.getAttribute('role')).toBe('textbox')
    expect(el.getAttribute('aria-multiline')).toBe('true')
  })

  it('keeps an unknown /command and repeated skill tokens as plain text', () => {
    const { el, chips } = mount({ text: '/unknown then /deploy and /deploy' })
    expect(chips()).toEqual(['/deploy'])
    expect(inputValue(el)).toBe('/unknown then /deploy and /deploy')
  })

  it('maps caret offsets across chips, counting each chip as its token characters', () => {
    const { el, store } = mount({ text: 'run /code-review on src' })
    act(() => setInputSelection(el, 16))
    expect(inputSelection(el)).toEqual({ start: 16, end: 16 })
    expect(store.get().selection).toEqual({ start: 16, end: 16 })
    act(() => setInputSelection(el, 20))
    expect(inputSelection(el)).toEqual({ start: 20, end: 20 })
    // An offset inside a chip lands after it.
    act(() => setInputSelection(el, 9))
    expect(inputSelection(el)).toEqual({ start: 16, end: 16 })
    // A selection inside the chip's own text (a double-click) takes the whole chip.
    const name = el.querySelector('.uam-composer-chip__name')!.firstChild!
    act(() => { document.getSelection()!.setBaseAndExtent(name, 2, name, 6); document.dispatchEvent(new Event('selectionchange')) })
    expect(inputSelection(el)).toEqual({ start: 4, end: 16 })
    expect(store.get().selection).toEqual({ start: 4, end: 16 })
    expect(el.querySelector('.uam-composer-chip')!.hasAttribute('data-selected')).toBe(true)
  })

  it('removes a whole chip with one Backspace or Delete beside it, and undo brings it back', () => {
    const { el, store, chips } = mount({ text: 'run /code-review now' })
    act(() => setInputSelection(el, 16))
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get()).toEqual({ text: 'run  now', selection: { start: 4, end: 4 } })
    expect(chips()).toEqual([])
    act(() => { pressKey(el, 'z', { metaKey: true }) })
    expect(inputValue(el)).toBe('run /code-review now')
    expect(chips()).toEqual(['/code-review'])
    act(() => setInputSelection(el, 4))
    act(() => { pressKey(el, 'Delete') })
    expect(store.get().text).toBe('run  now')
  })

  it('deletes a chip as one word with Option+Backspace', () => {
    const { el, store } = mount({ text: 'run /code-review ' })
    act(() => setInputSelection(el, 17))
    act(() => { pressKey(el, 'Backspace', { altKey: true }) })
    expect(store.get().text).toBe('run ')
  })

  it('steps the caret over a chip with the arrow keys and extends a selection across it with Shift', () => {
    const { el } = mount({ text: 'run /code-review now' })
    act(() => setInputSelection(el, 4))
    act(() => { pressKey(el, 'ArrowRight') })
    expect(inputSelection(el)).toEqual({ start: 16, end: 16 })
    act(() => { pressKey(el, 'ArrowRight') })
    expect(inputSelection(el)).toEqual({ start: 17, end: 17 })
    act(() => { pressKey(el, 'ArrowLeft') })
    act(() => { pressKey(el, 'ArrowLeft') })
    expect(inputSelection(el)).toEqual({ start: 4, end: 4 })
    act(() => { pressKey(el, 'ArrowRight', { shiftKey: true }) })
    expect(inputSelection(el)).toEqual({ start: 4, end: 16 })
    act(() => { pressKey(el, 'ArrowLeft') })
    expect(inputSelection(el)).toEqual({ start: 4, end: 4 })
  })

  it('widens an edit that would cut a chip so the token is replaced whole', () => {
    const { el, store } = mount({ text: 'run /code-review now' })
    act(() => setInputSelection(el, 2, 9))
    act(() => typeText(el, 'x'))
    expect(store.get().text).toBe('rux now')
  })

  it('turns a typed known command into a chip once a space or punctuation ends it; an unknown one stays text', () => {
    const { el, chips, store } = mount()
    act(() => typeText(el, 'please /code-review'))
    // Still being typed at the end: text, so Backspace fixes a letter rather than removing the chip.
    expect(chips()).toEqual([])
    act(() => typeText(el, ' now'))
    expect(chips()).toEqual(['/code-review'])
    expect(store.get().text).toBe('please /code-review now')
    act(() => setInputValue(el, ''))
    act(() => typeText(el, '/deploy.'))
    expect(chips()).toEqual(['/deploy'])
    act(() => setInputValue(el, ''))
    act(() => typeText(el, '/unknown now'))
    expect(chips()).toEqual([])
    expect(store.get().text).toBe('/unknown now')
  })

  it('shows a picked command (the owner writes the draft) as a chip with the caret after it', () => {
    const { el, store, chips } = mount({ text: 'try /cod' })
    act(() => el.focus())
    act(() => { store.setText('try /code-review '); store.setSelection({ start: 17, end: 17 }) })
    expect(chips()).toEqual(['/code-review'])
    expect(inputSelection(el)).toEqual({ start: 17, end: 17 })
  })

  it('keeps a command being typed as letters when Backspace corrects it', () => {
    const { el, chips, store } = mount()
    act(() => el.focus())
    act(() => typeText(el, '/deploys'))
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get().text).toBe('/deploy')
    expect(chips()).toEqual([])
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get().text).toBe('/deplo')
  })

  it('tells the owner nothing for a Backspace or Delete that removes nothing', () => {
    const { el, handlers } = mount({ text: 'abc' })
    act(() => el.focus())
    act(() => setInputSelection(el, 0))
    act(() => { pressKey(el, 'Backspace') })
    act(() => setInputSelection(el, 3))
    act(() => { pressKey(el, 'Delete') })
    expect(handlers.onChange).not.toHaveBeenCalled()
    expect(inputSelection(el)).toEqual({ start: 3, end: 3 })
  })

  it('starts a fresh history when the owner replaces the text, as a textarea does', () => {
    const { el, store } = mount()
    act(() => el.focus())
    act(() => typeText(el, 'sent text'))
    // Send clears the draft, then dictation writes fragments.
    act(() => store.setText(''))
    act(() => store.setText('spoken'))
    act(() => store.setText('spoken words'))
    act(() => { pressKey(el, 'z', { metaKey: true }) })
    expect(store.get().text).toBe('spoken words')
    act(() => typeText(el, '!'))
    act(() => { pressKey(el, 'z', { metaKey: true }) })
    expect(store.get().text).toBe('spoken words')
  })

  it('never moves the document selection into the input while it is not focused', async () => {
    const { el, store } = mount({ text: 'run /deploy now' })
    act(() => setInputSelection(el, 4))
    const modal = document.body.appendChild(document.createElement('button'))
    act(() => modal.focus())
    const setBaseAndExtent = vi.spyOn(Selection.prototype, 'setBaseAndExtent')
    // A Skills-window attach or dictation rewrites the draft while focus is elsewhere.
    act(() => { store.setText('run /deploy now /code-review '); store.setSelection({ start: 29, end: 29 }) })
    expect(setBaseAndExtent).not.toHaveBeenCalled()
    setBaseAndExtent.mockRestore()
    expect(document.activeElement).toBe(modal)
    expect(inputSelection(el)).toEqual({ start: -1, end: -1 })
    // The caret the owner placed is kept for the next focus.
    await act(async () => el.focus())
    expect(inputSelection(el)).toEqual({ start: 29, end: 29 })
    modal.remove()
  })

  it('finishes a command typed at the end when the caret moves away', () => {
    const { el, chips } = mount()
    act(() => typeText(el, 'run /deploy'))
    expect(chips()).toEqual([])
    act(() => setInputSelection(el, 0))
    expect(chips()).toEqual(['/deploy'])
  })

  it('keeps a chip whole when text is typed right against it', () => {
    const { el, store, chips } = mount({ text: 'run /deploy' })
    act(() => setInputSelection(el, 11))
    act(() => typeText(el, 'now'))
    expect(store.get().text).toBe('run /deploy now')
    expect(chips()).toEqual(['/deploy'])
    act(() => setInputSelection(el, 4))
    act(() => typeText(el, 'go'))
    expect(store.get().text).toBe('run go /deploy now')
    expect(chips()).toEqual(['/deploy'])
  })

  it('inserts a line break for Shift+Enter and leaves plain Enter to the owner', () => {
    const { el, store, handlers } = mount({ text: 'one' })
    act(() => setInputSelection(el, 3))
    act(() => { pressKey(el, 'Enter', { shiftKey: true }) })
    expect(store.get().text).toBe('one\n')
    expect(el.lastElementChild?.matches('br[data-end]')).toBe(true)
    expect(handlers.onKeyDown).toHaveBeenCalledWith(expect.objectContaining({ key: 'Enter', shiftKey: true }))
    // Plain Enter is the owner's (send): the input passes it on and writes nothing itself.
    handlers.onChange.mockClear()
    act(() => { pressKey(el, 'Enter') })
    expect(handlers.onKeyDown).toHaveBeenLastCalledWith(expect.objectContaining({ key: 'Enter', shiftKey: false }))
    expect(handlers.onChange).not.toHaveBeenCalled()
    expect(inputValue(el)).toBe('one\n')
  })

  it('pastes plain text only and still hands files to the owner', () => {
    const { el, store, handlers } = mount({ text: 'ab' })
    act(() => setInputSelection(el, 1))
    let event!: Event
    const file = new File(['pixels'], 'shot.png', { type: 'image/png' })
    act(() => { event = paste(el, 'one\r\ntwo', { html: '<b>bold</b>', files: [file] }) })
    expect(event.defaultPrevented).toBe(true)
    expect(handlers.onPaste).toHaveBeenCalledOnce()
    expect(handlers.onPaste.mock.calls[0][0].clipboardData.files[0]).toBe(file)
    expect(store.get().text).toBe('aone\ntwob')
    expect(el.querySelector('b')).toBeNull()
    // A paste the browser routes through beforeinput is plain text as well.
    act(() => setInputSelection(el, 0))
    act(() => { dispatchBeforeInput(el, 'insertFromPaste', 'x') })
    expect(store.get().text).toBe('xaone\ntwob')
    act(() => { dispatchBeforeInput(el, 'formatBold') })
    expect(store.get().text).toBe('xaone\ntwob')
  })

  it('copies and cuts the selection as plain text with chips as their /command', () => {
    const { el, store } = mount({ text: 'run /code-review now' })
    act(() => setInputSelection(el, 0, 20))
    expect(copySelection(el)).toEqual({ text: 'run /code-review now', prevented: true })
    act(() => setInputSelection(el, 4, 16))
    let cut!: { text: string }
    act(() => { cut = copySelection(el, 'cut') })
    expect(cut.text).toBe('/code-review')
    expect(store.get().text).toBe('run  now')
  })

  it('undoes and redoes typing a word at a time with Cmd/Ctrl+Z, Shift+Cmd+Z and Ctrl+Y', () => {
    const { el, store } = mount()
    act(() => el.focus())
    act(() => typeText(el, 'hello world'))
    act(() => { pressKey(el, 'z', { metaKey: true }) })
    expect(store.get().text).toBe('hello')
    act(() => { pressKey(el, 'z', { ctrlKey: true }) })
    expect(store.get().text).toBe('')
    act(() => { pressKey(el, 'z', { metaKey: true, shiftKey: true }) })
    expect(store.get().text).toBe('hello')
    act(() => { pressKey(el, 'y', { ctrlKey: true }) })
    expect(store.get().text).toBe('hello world')
    expect(inputSelection(el)).toEqual({ start: 11, end: 11 })
    act(() => { dispatchBeforeInput(el, 'historyUndo') })
    expect(store.get().text).toBe('hello')
  })

  it('lets IME composition run natively and reads the result back when it ends, keeping a chip it was typed against', () => {
    const { el, store, handlers, chips } = mount({ text: 'run /deploy' })
    act(() => el.focus())
    act(() => setInputSelection(el, 11))
    el.dispatchEvent(new CompositionEvent('compositionstart', { bubbles: true }))
    const allowed = dispatchBeforeInput(el, 'insertCompositionText', 'に')
    expect(allowed).toBe(true)
    // The IME writes into the spacer after the chip.
    const spacer = el.lastChild as Text
    spacer.data += 'に'
    el.dispatchEvent(new InputEvent('input', { bubbles: true, isComposing: true, inputType: 'insertCompositionText', data: 'に' }))
    expect(handlers.onChange).not.toHaveBeenCalled()
    // Keys that belong to the composition (Enter choosing a candidate) never reach the owner.
    el.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', isComposing: true, bubbles: true, cancelable: true }))
    el.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', keyCode: 229, bubbles: true, cancelable: true }))
    expect(handlers.onKeyDown).not.toHaveBeenCalled()
    act(() => { el.dispatchEvent(new CompositionEvent('compositionend', { bubbles: true, data: 'に' })) })
    expect(store.get()).toEqual({ text: 'run /deploy に', selection: { start: 13, end: 13 } })
    expect(inputValue(el)).toBe('run /deploy に')
    expect(chips()).toEqual(['/deploy'])
    expect(inputSelection(el)).toEqual({ start: 13, end: 13 })
  })

  it('keeps a text the owner set during a composition instead of the composed one', () => {
    const { el, store } = mount({ text: 'hello' })
    act(() => el.focus())
    act(() => setInputSelection(el, 5))
    el.dispatchEvent(new CompositionEvent('compositionstart', { bubbles: true }))
    ;(el.firstChild as Text).data += 'に'
    // Sent meanwhile: the owner clears the draft.
    act(() => store.setText(''))
    act(() => { el.dispatchEvent(new CompositionEvent('compositionend', { bubbles: true, data: 'に' })) })
    expect(store.get().text).toBe('')
    expect(inputValue(el)).toBe('')
  })

  it('ends a composition when edit mode ends, so the edited text never lands in the draft', () => {
    const { el, store, render, handlers } = mount({ text: 'my draft', editingText: 'sent message' })
    act(() => el.focus())
    act(() => setInputSelection(el, 12))
    el.dispatchEvent(new CompositionEvent('compositionstart', { bubbles: true }))
    ;(el.firstChild as Text).data += 'に'
    act(() => render(null))
    expect(inputValue(el)).toBe('my draft')
    act(() => { el.dispatchEvent(new CompositionEvent('compositionend', { bubbles: true, data: 'に' })) })
    expect(store.get().text).toBe('my draft')
    expect(inputValue(el)).toBe('my draft')
    expect(handlers.onChange).not.toHaveBeenCalled()
  })

  it('returns a programmatic focus to the last caret, as a textarea does', async () => {
    const { el } = mount({ text: 'run /deploy now' })
    act(() => setInputSelection(el, 11))
    const elsewhere = document.body.appendChild(document.createElement('button'))
    act(() => elsewhere.focus())
    await act(async () => el.focus())
    expect(inputSelection(el)).toEqual({ start: 11, end: 11 })
    elsewhere.remove()
  })

  it('accepts no edits while disabled or read-only', () => {
    const disabled = mount({ text: 'fixed', disabled: true })
    expect(disabled.el.getAttribute('contenteditable')).toBe('false')
    expect(disabled.el.getAttribute('aria-disabled')).toBe('true')
    expect(disabled.el.hasAttribute('tabindex')).toBe(false)
    act(() => setInputSelection(disabled.el, 5))
    act(() => typeText(disabled.el, 'x'))
    expect(disabled.store.get().text).toBe('fixed')
    act(() => root!.unmount()); host!.remove()
    const readOnly = mount({ text: 'fixed', readOnly: true })
    expect(readOnly.el.getAttribute('contenteditable')).toBe('false')
    expect(readOnly.el.getAttribute('aria-readonly')).toBe('true')
    expect(readOnly.el.getAttribute('tabindex')).toBe('0')
    act(() => setInputSelection(readOnly.el, 5))
    act(() => { pressKey(readOnly.el, 'Backspace') })
    act(() => { paste(readOnly.el, 'x') })
    expect(readOnly.store.get().text).toBe('fixed')
  })

  it('edits a sent message in its own text, reporting each change to the owner and leaving the draft alone', () => {
    const { el, handlers, store, render } = mount({ text: 'draft', editingText: 'sent /deploy' })
    // As ChatView routes it: while a message is edited, a change goes to that message, not to the draft store.
    handlers.onChange.mockImplementation((value: string) => render(value))
    expect(inputValue(el)).toBe('sent /deploy')
    act(() => setInputSelection(el, 4))
    act(() => typeText(el, '!'))
    expect(handlers.onChange).toHaveBeenLastCalledWith('sent! /deploy', { start: 5, end: 5 })
    expect(inputValue(el)).toBe('sent! /deploy')
    expect(store.get().text).toBe('draft')
    // Leaving edit mode shows the draft again, and its history holds none of the edit.
    act(() => render(null))
    expect(inputValue(el)).toBe('draft')
    handlers.onChange.mockClear()
    act(() => { pressKey(el, 'z', { metaKey: true }) })
    expect(handlers.onChange).not.toHaveBeenCalled()
    expect(inputValue(el)).toBe('draft')
  })

  it.each([
    ['a longer command before text that already ends the shorter one', ' please', 0, '/deploy-prod', '/deploy-prod please'],
    ['a longer word on a line that is not the last', '\nsecond line', 0, '/deploys', '/deploys\nsecond line'],
    ['a longer command in the middle of a line', 'Run  later', 4, '/code-review', 'Run /code-review later'],
    ['a longer command before a closing bracket', '(see )', 5, '/code-review', '(see /code-review)'],
    ['a longer command at the end of the first of two lines', 'First step: \nthen summarise', 12, '/review-pr', 'First step: /review-pr\nthen summarise'],
    ['a word that only begins with a command', 'First step: \nthen summarise', 12, '/reviewers', 'First step: /reviewers\nthen summarise'],
    ['a path that begins with a command', 'open  please', 5, '/docs/readme.md', 'open /docs/readme.md please'],
  ])('keeps a command being typed as plain text wherever the caret is: %s', (_name, text, at, typed, expected) => {
    const { el, store, chips } = mount({ text, skills: PREFIX_SKILLS })
    act(() => el.focus())
    act(() => setInputSelection(el, at))
    act(() => typeText(el, typed))
    // No chip while its end is the caret, so no space is pushed into the word and no shorter skill is attached.
    expect(store.get().text).toBe(expected)
    expect(chips()).toEqual([])
    expect(inputSelection(el)).toEqual({ start: at + typed.length, end: at + typed.length })
  })

  it('draws a command typed mid-draft as its chip once a boundary is typed after it, and Backspace before that edits its letters', () => {
    const { el, store, chips } = mount({ text: ' please', skills: PREFIX_SKILLS })
    act(() => el.focus())
    act(() => setInputSelection(el, 0))
    act(() => typeText(el, '/deploy-prox'))
    act(() => { pressKey(el, 'Backspace') })
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get().text).toBe('/deploy-pr please')
    expect(chips()).toEqual([])
    act(() => typeText(el, 'od'))
    expect(chips()).toEqual([])
    act(() => typeText(el, ','))
    expect(store.get().text).toBe('/deploy-prod, please')
    expect(chips()).toEqual(['/deploy-prod'])
  })

  it('finishes a command typed mid-draft when the input loses focus', () => {
    const { el, chips, handlers } = mount({ text: ' now' })
    act(() => el.focus())
    act(() => setInputSelection(el, 0))
    act(() => typeText(el, '/deploy'))
    expect(chips()).toEqual([])
    act(() => el.blur())
    expect(chips()).toEqual(['/deploy'])
    expect(handlers.onBlur).toHaveBeenCalledOnce()
  })

  it('still removes a chip whole after text typed behind it is deleted again', () => {
    // A picked command: the owner writes "/deploy " and the chip is drawn.
    const { el, store, chips } = mount({ text: '/deploy ' })
    act(() => el.focus())
    act(() => setInputSelection(el, 8))
    act(() => typeText(el, 'x'))
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get().text).toBe('/deploy ')
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get().text).toBe('/deploy')
    expect(chips()).toEqual(['/deploy'])
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get().text).toBe('')
  })

  it('steps left over a command just typed as one chip', () => {
    const { el, chips } = mount()
    act(() => el.focus())
    act(() => typeText(el, 'run /deploy'))
    act(() => { pressKey(el, 'ArrowLeft') })
    expect(chips()).toEqual(['/deploy'])
    expect(inputSelection(el)).toEqual({ start: 4, end: 4 })
  })

  it('extends a selection leftwards across a chip with Shift+ArrowLeft', () => {
    const { el, store } = mount({ text: 'run /code-review now' })
    act(() => el.focus())
    act(() => setInputSelection(el, 17))
    act(() => { pressKey(el, 'ArrowLeft', { shiftKey: true }) })
    act(() => { pressKey(el, 'ArrowLeft', { shiftKey: true }) })
    expect(inputSelection(el)).toEqual({ start: 4, end: 17 })
    expect(store.get().selection).toEqual({ start: 4, end: 17 })
    expect(el.querySelector('.uam-composer-chip')!.hasAttribute('data-selected')).toBe(true)
    // Backward: the focus is the left end, so one Shift+ArrowRight gives the chip back.
    act(() => { pressKey(el, 'ArrowRight', { shiftKey: true }) })
    expect(inputSelection(el)).toEqual({ start: 16, end: 17 })
    expect(copySelection(el)).toEqual({ text: ' ', prevented: true })
  })

  it('leaves a copy with no selection to the browser', () => {
    const { el } = mount({ text: 'run /deploy' })
    act(() => setInputSelection(el, 3))
    expect(copySelection(el).prevented).toBe(false)
  })

  it('moves a selection the browser put inside a chip to the editable text around it, so the next key edits', () => {
    const { el, store, chips } = mount({ text: 'ab /deploy cd' })
    act(() => el.focus())
    const name = el.querySelector('.uam-composer-chip__name')!.firstChild!
    // A click on the chip: the browser leaves a caret in the chip's own text.
    act(() => { document.getSelection()!.setBaseAndExtent(name, 2, name, 2); document.dispatchEvent(new Event('selectionchange')) })
    expect(selectionEnds()).toEqual(['text', 'text'])
    expect(inputSelection(el)).toEqual({ start: 3, end: 10 })
    expect(store.get().selection).toEqual({ start: 3, end: 10 })
    expect(el.querySelector('.uam-composer-chip')!.hasAttribute('data-selected')).toBe(true)
    // The same model selection again (a second click on the selected chip) is moved out as well.
    act(() => { document.getSelection()!.setBaseAndExtent(name, 1, name, 7); document.dispatchEvent(new Event('selectionchange')) })
    expect(selectionEnds()).toEqual(['text', 'text'])
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get().text).toBe('ab  cd')
    expect(chips()).toEqual([])
  })

  it('waits for the pointer to be released before moving a selection out of a chip, so a drag is not restarted', () => {
    const { el } = mount({ text: 'ab /deploy cd' })
    act(() => el.focus())
    const name = el.querySelector('.uam-composer-chip__name')!.firstChild!
    act(() => { el.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true })) })
    act(() => { document.getSelection()!.setBaseAndExtent(name, 2, name, 5); document.dispatchEvent(new Event('selectionchange')) })
    expect(selectionEnds()).toEqual(['chip', 'chip'])
    expect(inputSelection(el)).toEqual({ start: 3, end: 10 })
    // Released outside the input, as a drag can be.
    act(() => { document.body.dispatchEvent(new PointerEvent('pointerup', { bubbles: true })) })
    expect(selectionEnds()).toEqual(['text', 'text'])
    expect(inputSelection(el)).toEqual({ start: 3, end: 10 })
  })

  it('moves the selection out of a chip for a key pressed when the release of the press never arrived', () => {
    const { el, store } = mount({ text: 'ab /deploy cd' })
    act(() => el.focus())
    const name = el.querySelector('.uam-composer-chip__name')!.firstChild!
    // A context menu can take the release.
    act(() => { el.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true })) })
    act(() => { document.getSelection()!.setBaseAndExtent(name, 2, name, 2); document.dispatchEvent(new Event('selectionchange')) })
    act(() => { el.dispatchEvent(new KeyboardEvent('keydown', { key: 'Delete', bubbles: true, cancelable: true })) })
    expect(selectionEnds()).toEqual(['text', 'text'])
    act(() => { dispatchBeforeInput(el, 'deleteContentForward') })
    expect(store.get().text).toBe('ab  cd')
  })

  it('leaves the caret after IME text that replaces a selection, even when it ends like the text it replaced', () => {
    const { el, store } = mount({ text: '行きます' })
    act(() => el.focus())
    act(() => setInputSelection(el, 0, 4))
    el.dispatchEvent(new CompositionEvent('compositionstart', { bubbles: true }))
    // The IME replaces the selection and leaves the caret after what it wrote.
    const text = el.firstChild as Text
    text.data = '来ます'
    document.getSelection()!.setBaseAndExtent(text, 3, text, 3)
    act(() => { el.dispatchEvent(new CompositionEvent('compositionend', { bubbles: true, data: '来ます' })) })
    expect(store.get()).toEqual({ text: '来ます', selection: { start: 3, end: 3 } })
    expect(inputSelection(el)).toEqual({ start: 3, end: 3 })
    act(() => typeText(el, 'X'))
    expect(store.get().text).toBe('来ますX')
  })

  it('collapses the selection after an IME composes the same text over it', () => {
    const { el, store, handlers } = mount({ text: 'ab' })
    act(() => el.focus())
    act(() => setInputSelection(el, 0, 2))
    el.dispatchEvent(new CompositionEvent('compositionstart', { bubbles: true }))
    const text = el.firstChild as Text
    document.getSelection()!.setBaseAndExtent(text, 2, text, 2)
    act(() => { el.dispatchEvent(new CompositionEvent('compositionend', { bubbles: true, data: 'ab' })) })
    expect(handlers.onChange).not.toHaveBeenCalled()
    expect(inputSelection(el)).toEqual({ start: 2, end: 2 })
    expect(store.get().selection).toEqual({ start: 2, end: 2 })
    act(() => typeText(el, 'X'))
    expect(store.get().text).toBe('abX')
  })

  it('removes a selected chip when an IME composition starts over it, since the browser cannot compose into a chip', () => {
    const { el, store, chips } = mount({ text: 'ab /deploy cd' })
    act(() => el.focus())
    act(() => setInputSelection(el, 3, 10))
    act(() => { el.dispatchEvent(new CompositionEvent('compositionstart', { bubbles: true })) })
    expect(store.get()).toEqual({ text: 'ab  cd', selection: { start: 3, end: 3 } })
    expect(chips()).toEqual([])
    const text = el.firstChild as Text
    text.data = 'ab か cd'
    document.getSelection()!.setBaseAndExtent(text, 4, text, 4)
    act(() => { el.dispatchEvent(new CompositionEvent('compositionend', { bubbles: true, data: 'か' })) })
    expect(store.get()).toEqual({ text: 'ab か cd', selection: { start: 4, end: 4 } })
  })

  it('does nothing for a line delete at the very start of a draft that begins with a newline', () => {
    const { el, handlers } = mount({ text: '\nabc' })
    act(() => el.focus())
    act(() => setInputSelection(el, 0))
    act(() => { dispatchBeforeInput(el, 'deleteSoftLineBackward') })
    act(() => { dispatchBeforeInput(el, 'deleteHardLineBackward') })
    expect(handlers.onChange).not.toHaveBeenCalled()
    expect(inputValue(el)).toBe('\nabc')
    expect(inputSelection(el)).toEqual({ start: 0, end: 0 })
    // From the line's end it still removes the line.
    act(() => setInputSelection(el, 4))
    act(() => { dispatchBeforeInput(el, 'deleteSoftLineBackward') })
    expect(inputValue(el)).toBe('\n')
  })

  it('returns a programmatic focus to the caret after a press on the input while it was disabled', async () => {
    const { el, store, render } = mount({ text: 'draft', disabled: true })
    // A disabled input takes no focus, so nothing follows this press to say it is over.
    act(() => { el.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true })) })
    // Dictated words arrive, then the owner re-enables the input and focuses it.
    act(() => store.setText('dictated text'))
    act(() => render(null, false))
    await act(async () => el.focus())
    expect(inputSelection(el)).toEqual({ start: 13, end: 13 })
  })

  it('takes a change the browser made in the DOM itself (an input it was not asked about) into the draft', () => {
    const { el, store, chips } = mount({ text: 'run /deploy now' })
    act(() => el.focus())
    act(() => setInputSelection(el, 15))
    const last = el.lastChild as Text
    last.data = ' now then'
    document.getSelection()!.setBaseAndExtent(last, 9, last, 9)
    act(() => { el.dispatchEvent(new InputEvent('input', { bubbles: true, inputType: 'insertText', data: ' then' })) })
    expect(store.get()).toEqual({ text: 'run /deploy now then', selection: { start: 20, end: 20 } })
    expect(chips()).toEqual(['/deploy'])
    expect(inputSelection(el)).toEqual({ start: 20, end: 20 })
  })

  it('replaces the word a spellcheck correction names, not the selection', () => {
    const { el, store } = mount({ text: 'run teh /deploy' })
    act(() => el.focus())
    act(() => setInputSelection(el, 15))
    const first = el.firstChild as Text
    const event = new InputEvent('beforeinput', { inputType: 'insertReplacementText', data: 'the', bubbles: true, cancelable: true })
    event.getTargetRanges = () => [new StaticRange({ startContainer: first, startOffset: 4, endContainer: first, endOffset: 7 })]
    act(() => { el.dispatchEvent(event) })
    expect(store.get()).toEqual({ text: 'run the /deploy', selection: { start: 7, end: 7 } })
  })

  it('scrolls the caret into view after an edit, a caret move and a paste, including a caret after a trailing newline', async () => {
    const { el } = mount()
    await act(async () => el.focus())
    const restore = fakeLayout(el)
    try {
      // Five lines in a three-line input: the caret's line (the fifth) ends at the bottom edge.
      act(() => typeText(el, 'a\nb\nc\nd\ne'))
      expect(el.scrollTop).toBe(40)
      // A caret after a trailing newline has no box of its own; the empty last line is still revealed.
      act(() => typeText(el, '\n'))
      expect(el.scrollTop).toBe(60)
      // A caret placed by script (the owner jumping to a token).
      act(() => setInputSelection(el, 0))
      expect(el.scrollTop).toBe(0)
      // The input was scrolled away from the caret; an arrow key brings its line back.
      el.scrollTop = 60
      act(() => { pressKey(el, 'ArrowRight') })
      expect(el.scrollTop).toBe(0)
      act(() => setInputSelection(el, 10))
      el.scrollTop = 0
      act(() => { paste(el, '1\n2') })
      expect(inputValue(el)).toBe('a\nb\nc\nd\ne\n1\n2')
      // Seven lines now; the caret's (the seventh) ends at the bottom edge.
      expect(el.scrollTop).toBe(80)
      // Scrolled past the caret: Backspace brings its line back to the top edge.
      el.scrollTop = 160
      act(() => { pressKey(el, 'Backspace') })
      expect(el.scrollTop).toBe(120)
    } finally { restore() }
  })

  it('puts the selection back from the model when the browser drops it for a click on a chip that is already selected', () => {
    const { el, store, chips } = mount({ text: 'ab /deploy cd' })
    act(() => el.focus())
    act(() => setInputSelection(el, 3, 10))
    const dropSelection = () => act(() => { document.getSelection()!.removeAllRanges(); document.dispatchEvent(new Event('selectionchange')) })
    // While the pointer is down the browser is still placing the selection.
    act(() => { el.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true })) })
    dropSelection()
    expect(document.getSelection()!.rangeCount).toBe(0)
    act(() => { document.body.dispatchEvent(new PointerEvent('pointerup', { bubbles: true })) })
    expect(inputSelection(el)).toEqual({ start: 3, end: 10 })
    // Chromium drops it on the release itself, after the pointerup.
    dropSelection()
    expect(inputSelection(el)).toEqual({ start: 3, end: 10 })
    expect(selectionEnds()).toEqual(['text', 'text'])
    expect(store.get().selection).toEqual({ start: 3, end: 10 })
    expect(el.querySelector('.uam-composer-chip')!.hasAttribute('data-selected')).toBe(true)
    act(() => { pressKey(el, 'Backspace') })
    expect(store.get()).toEqual({ text: 'ab  cd', selection: { start: 3, end: 3 } })
    expect(chips()).toEqual([])
    // An input without focus leaves the document selection alone.
    act(() => el.blur())
    dropSelection()
    expect(document.getSelection()!.rangeCount).toBe(0)
  })

  it('never rewrites the selection while the pointer is down, and finishes a typed command only once no click of a double-click can follow', () => {
    vi.useFakeTimers()
    try {
      const { el, store, chips } = mount({ text: 'go  now and then' })
      act(() => el.focus())
      act(() => setInputSelection(el, 3))
      act(() => typeText(el, '/deploy'))
      expect(chips()).toEqual([])
      const selection = document.getSelection()!
      const text = el.firstChild as Text
      const placed = vi.spyOn(selection, 'setBaseAndExtent')
      const press = () => act(() => { el.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true })) })
      const release = () => act(() => { document.body.dispatchEvent(new PointerEvent('pointerup', { bubbles: true })) })
      // A press at the start of "and", held, then dragged to the end of "then".
      press()
      act(() => { selection.collapse(text, 15); document.dispatchEvent(new Event('selectionchange')) })
      act(() => { selection.extend(text, 23); document.dispatchEvent(new Event('selectionchange')) })
      expect(placed).not.toHaveBeenCalled()
      expect(chips()).toEqual([])
      expect(store.get().selection).toEqual({ start: 15, end: 23 })
      // Released: the command is still text, so a second click lands on the line as the first one left it.
      release()
      act(() => { vi.advanceTimersByTime(300) })
      expect(placed).not.toHaveBeenCalled()
      expect(chips()).toEqual([])
      // The second press of a double-click, held past the first release's wait.
      press()
      act(() => { vi.advanceTimersByTime(600) })
      expect(chips()).toEqual([])
      release()
      act(() => { vi.advanceTimersByTime(499) })
      expect(chips()).toEqual([])
      act(() => { vi.advanceTimersByTime(1) })
      expect(chips()).toEqual(['/deploy'])
      expect(inputSelection(el)).toEqual({ start: 15, end: 23 })
      expect(inputValue(el)).toBe('go /deploy now and then')
    } finally { vi.useRealTimers(); vi.restoreAllMocks() }
  })

  it('widens a mouse selection that cuts a typed command to the whole chip once the command is finished', () => {
    vi.useFakeTimers()
    try {
      const { el, store, chips } = mount({ text: 'go  now and' })
      act(() => el.focus())
      act(() => setInputSelection(el, 3))
      act(() => typeText(el, '/deploy'))
      const selection = document.getSelection()!
      const text = el.firstChild as Text
      // A drag from inside the command to the end of "now".
      act(() => { el.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true })) })
      act(() => { selection.collapse(text, 6); document.dispatchEvent(new Event('selectionchange')) })
      act(() => { selection.extend(text, 14); document.dispatchEvent(new Event('selectionchange')) })
      act(() => { document.body.dispatchEvent(new PointerEvent('pointerup', { bubbles: true })) })
      expect(store.get().selection).toEqual({ start: 6, end: 14 })
      act(() => { vi.advanceTimersByTime(500) })
      expect(chips()).toEqual(['/deploy'])
      expect(inputSelection(el)).toEqual({ start: 3, end: 14 })
      expect(store.get().selection).toEqual({ start: 3, end: 14 })
      expect(selectionEnds()).toEqual(['text', 'text'])
      act(() => typeText(el, 'X'))
      expect(inputValue(el)).toBe('go X and')
    } finally { vi.useRealTimers() }
  })

  it('tells the owner where the caret ends when an edit inside a word completes a command', () => {
    const { el, store, chips } = mount({ text: 'go /deloy now' })
    act(() => el.focus())
    act(() => setInputSelection(el, 6))
    act(() => typeText(el, 'p'))
    act(() => pressKey(el, 'ArrowRight'))
    act(() => { document.dispatchEvent(new Event('selectionchange')) })
    expect(chips()).toEqual(['/deploy'])
    expect(store.get().selection).toEqual(inputSelection(el))
  })

  it('finishes a typed command at once for a key or an edit that follows a click, without waiting for a double-click', () => {
    const { el, chips } = mount({ text: 'go  now' })
    act(() => el.focus())
    act(() => setInputSelection(el, 3))
    act(() => typeText(el, '/deploy'))
    act(() => { el.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true })) })
    act(() => { document.getSelection()!.collapse(el.firstChild, 14); document.dispatchEvent(new Event('selectionchange')) })
    act(() => { document.body.dispatchEvent(new PointerEvent('pointerup', { bubbles: true })) })
    expect(chips()).toEqual([])
    act(() => typeText(el, '!'))
    expect(chips()).toEqual(['/deploy'])
    expect(inputValue(el)).toBe('go /deploy now!')
  })

  it.each([
    ['Alt+ArrowLeft', 'ArrowLeft', { altKey: true }],
    ['Alt+Shift+ArrowLeft', 'ArrowLeft', { altKey: true, shiftKey: true }],
    ['Cmd+ArrowLeft', 'ArrowLeft', { metaKey: true }],
    ['Home', 'Home', {}],
    ['ArrowUp', 'ArrowUp', {}],
    ['Ctrl+B', 'b', { ctrlKey: true }],
  ] as const)('finishes a typed command before the browser moves the caret for %s, so the move goes over its chip', (_name, key, init) => {
    const { el, chips } = mount({ text: 'go  now' })
    act(() => el.focus())
    act(() => setInputSelection(el, 3))
    act(() => typeText(el, '/deploy'))
    expect(chips()).toEqual([])
    // The keydown comes before the browser's own move.
    act(() => { pressKey(el, key, init) })
    expect(chips()).toEqual(['/deploy'])
    expect(inputSelection(el)).toEqual({ start: 10, end: 10 })
    expect(selectionEnds()).toEqual(['text', 'text'])
  })

  it('keeps a command being typed as text for keys that move no caret', () => {
    const { el, chips } = mount({ text: 'go  now' })
    act(() => el.focus())
    act(() => setInputSelection(el, 3))
    act(() => typeText(el, '/deploy'))
    for (const [key, init] of [['Shift', { shiftKey: true }], ['b', {}], ['Alt', { altKey: true }]] as const) act(() => { pressKey(el, key, init) })
    expect(chips()).toEqual([])
  })

  it('keeps the scroll position when only its props change, and still reveals the caret for the next edit', async () => {
    const { el, render } = mount()
    await act(async () => el.focus())
    const restore = fakeLayout(el)
    try {
      act(() => typeText(el, 'a\nb\nc\nd\ne'))
      expect(el.scrollTop).toBe(40)
      // Scrolled up with the wheel; then the library refreshes, and the input turns read-only and back.
      el.scrollTop = 0
      act(() => render(null, false, [...SKILLS]))
      expect(el.scrollTop).toBe(0)
      act(() => render(null, false, SKILLS, true))
      expect(el.scrollTop).toBe(0)
      act(() => render(null, false, SKILLS, false))
      expect(el.scrollTop).toBe(0)
      expect(inputSelection(el)).toEqual({ start: 9, end: 9 })
      act(() => typeText(el, 'f'))
      expect(el.scrollTop).toBe(40)
    } finally { restore() }
  })

  it('shows the placeholder only while empty', () => {
    const { el } = mount()
    expect(el.getAttribute('data-placeholder')).toBe('Message')
    expect(el.getAttribute('aria-placeholder')).toBe('Message')
    expect(el.childNodes).toHaveLength(0)
    act(() => typeText(el, 'a'))
    expect(el.childNodes).toHaveLength(1)
    act(() => { pressKey(el, 'Backspace') })
    expect(el.childNodes).toHaveLength(0)
  })
})
