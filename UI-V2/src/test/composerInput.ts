/**
 * Drives the chat composer input in tests through the same events the browser sends it (beforeinput, selection
 * changes, keydown, paste), so a test exercises the editor's real editing path. The value and selection helpers
 * also accept ordinary text fields, so one call reads or sets either kind.
 */
import { composerInputSelection, composerInputText, setComposerInputSelection } from '../components/chat/ComposerRichInput'

type Field = HTMLTextAreaElement | HTMLInputElement
const isField = (element: Element): element is Field => element instanceof HTMLTextAreaElement || element instanceof HTMLInputElement

/** The composer input inside `root`; pass "Edit message" for the input that edits a sent message. */
export function composerInput(root: ParentNode = document, label?: string): HTMLElement {
  return root.querySelector<HTMLElement>(`.uam-composer-input${label ? `[aria-label="${label}"]` : ''}`)!
}

export function inputValue(element: Element): string {
  return isField(element) ? element.value : composerInputText(element as HTMLElement)
}

export function inputSelection(element: Element): { start: number; end: number } {
  if (isField(element)) return { start: element.selectionStart ?? 0, end: element.selectionEnd ?? 0 }
  const selection = composerInputSelection(element as HTMLElement)
  return selection ? { start: selection.start, end: selection.end } : { start: -1, end: -1 }
}

/** Disabled composer inputs are aria-disabled and not contenteditable. */
export function inputDisabled(element: Element): boolean {
  return isField(element) ? element.disabled : element.getAttribute('aria-disabled') === 'true'
}

export function dispatchBeforeInput(element: Element, inputType: string, data: string | null = null) {
  return element.dispatchEvent(new InputEvent('beforeinput', { inputType, data, bubbles: true, cancelable: true }))
}

/**
 * Moves the selection. The browser queues `selectionchange`; tests dispatch it now so the next assertion sees it.
 */
export function setInputSelection(element: Element, start: number, end = start) {
  if (isField(element)) { element.setSelectionRange(start, end); return }
  setComposerInputSelection(element as HTMLElement, start, end)
  element.ownerDocument.dispatchEvent(new Event('selectionchange'))
}

/**
 * Replaces the whole text as a user would: select everything, then type it (or delete it) in one input.
 * A text field gets its native value set instead; its callers still dispatch `input`, as before.
 */
export function setInputValue(element: Element, value: string) {
  if (isField(element)) {
    Object.getOwnPropertyDescriptor(Object.getPrototypeOf(element), 'value')!.set!.call(element, value)
    return
  }
  setInputSelection(element, 0, inputValue(element).length)
  dispatchBeforeInput(element, value ? 'insertText' : 'deleteContentBackward', value || null)
}

/** Types each character at the selection, one beforeinput per character. */
export function typeText(element: Element, text: string) {
  for (const character of text) dispatchBeforeInput(element, character === '\n' ? 'insertLineBreak' : 'insertText', character === '\n' ? null : character)
}

/** Presses a key: keydown first; Backspace and Delete then send their beforeinput unless the keydown was cancelled. */
export function pressKey(element: Element, key: string, init: KeyboardEventInit = {}) {
  const allowed = element.dispatchEvent(new KeyboardEvent('keydown', { key, bubbles: true, cancelable: true, ...init }))
  if (!allowed) return false
  if (key === 'Backspace') dispatchBeforeInput(element, init.altKey ? 'deleteWordBackward' : 'deleteContentBackward')
  if (key === 'Delete') dispatchBeforeInput(element, init.altKey ? 'deleteWordForward' : 'deleteContentForward')
  if (key === 'Enter' && init.shiftKey) dispatchBeforeInput(element, 'insertLineBreak')
  return true
}

type Clipboard = { getData: (type: string) => string; setData: (type: string, value: string) => void; files: File[]; data: Record<string, string> }

function clipboardEvent(type: string, text = '', files: File[] = [], html = '') {
  const data: Record<string, string> = { 'text/plain': text, 'text/html': html }
  const clipboardData: Clipboard = { data, files, getData: (kind) => data[kind] ?? '', setData: (kind, value) => { data[kind] = value } }
  const event = new Event(type, { bubbles: true, cancelable: true })
  Object.defineProperty(event, 'clipboardData', { value: clipboardData })
  return { event, clipboardData }
}

/** Pastes clipboard contents (plain text, optional HTML, files and what copyWithChips returned) at the selection. */
export function paste(element: Element, text: string, options: { html?: string; files?: File[]; data?: Record<string, string> } = {}) {
  const { event, clipboardData } = clipboardEvent('paste', text, options.files, options.html)
  Object.assign(clipboardData.data, options.data)
  element.dispatchEvent(event)
  return event
}

/** Copies (or cuts) the selection and returns everything the clipboard received, for `paste` to put back. */
export function copyWithChips(element: Element, type: 'copy' | 'cut' = 'copy') {
  const { event, clipboardData } = clipboardEvent(type)
  element.dispatchEvent(event)
  return { text: clipboardData.data['text/plain'], data: clipboardData.data, prevented: event.defaultPrevented }
}

/** Copies (or cuts) the selection and returns what the clipboard received as plain text. */
export function copySelection(element: Element, type: 'copy' | 'cut' = 'copy') {
  const { text, prevented } = copyWithChips(element, type)
  return { text, prevented }
}
