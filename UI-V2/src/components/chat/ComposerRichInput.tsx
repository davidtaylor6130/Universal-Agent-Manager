import { memo, useCallback, useContext, useEffect, useId, useLayoutEffect, useMemo, useRef, useState, type ClipboardEvent, type FocusEvent, type KeyboardEvent, type MutableRefObject, type PointerEvent as ReactPointerEvent, type RefObject } from 'react'
import { createPortal, flushSync } from 'react-dom'
import { useComposerDraftText, type ComposerDraftStore, type ComposerSelection } from './composerDraftStore'
import { authoredText, skillTextSegments, type SkillTokenEntry } from '../../utils/skillTokens'
import { breakLookalikes, imageMarker, imageMarkers, placedImages, withoutRanges, type ImageName, type ImagePlace } from '../../utils/imageTokens'
import { FileInspectionContext } from '../shared/fileInspectionContext'
import { usePresence } from '../ui'

export type ComposerInputHandlers = {
  /**
   * The text and caret after an edit. Offsets count each chip as the characters it stands for. `images` are the ids of
   * the images now in the text, in text order; it is given only when the edit changed them.
   */
  onChange: (value: string, selection: ComposerSelection, images?: string[]) => void
  onSelect: (selection: ComposerSelection) => void
  onKeyDown: (event: KeyboardEvent<HTMLElement>) => void
  onBlur: (event: FocusEvent<HTMLElement>) => void
  onPaste: (event: ClipboardEvent<HTMLElement>) => void
  /** Whether undo can bring back an image that was removed from the text. */
  hasImage: (id: string) => boolean
  /** The image a pasted chip stands for: itself when it has no other place in the text, else a copy; null when it is gone. */
  pasteImage: (id: string, elsewhere: boolean) => string | null
}

/** An image the text can hold as a chip. */
export type ComposerImage = ImageName & { status: 'ready' | 'staging' | 'failed'; path?: string; error?: string; progress?: number }

type Props = {
  draftStore: ComposerDraftStore
  /** The message being edited in place; it replaces the draft while set. */
  editingText: string | null
  inputRef: RefObject<HTMLDivElement>
  /** The owner rewrites this ref each render, so handlers see its latest state while these props stay equal. */
  handlersRef: MutableRefObject<ComposerInputHandlers>
  ariaLabel?: string
  placeholder: string
  disabled: boolean
  readOnly?: boolean
  ariaDescribedBy?: string
  ariaExpanded: boolean
  ariaControls?: string
  ariaActiveDescendant?: string
  /** Library skills; a `/command` naming one is drawn as an atomic chip. */
  skillEntries?: readonly SkillTokenEntry[]
  /** The message's images, in list order; the `[Image: name]` markers of the text are drawn as their chips. */
  images?: readonly ComposerImage[]
}

/*
 * The draft string stays the only model: the element shows it as text plus `contenteditable="false"` chips, and
 * every edit is applied to the string (beforeinput), then painted back. IME composition alone runs natively and is
 * read back from the DOM when it ends. An empty text node next to a chip holds a zero-width space, so the caret
 * always sits in a text node; those spacers count as no characters.
 */
const ZWSP = '\u200b'
const ZWSP_ALL = /\u200b/g
const SVG_NS = 'http://www.w3.org/2000/svg'
// lucide-react's BookOpen (ISC), drawn without React because the chips live outside React's tree.
const BOOK_OPEN = ['M12 7v14', 'M3 18a1 1 0 0 1-1-1V4a1 1 0 0 1 1-1h5a4 4 0 0 1 4 4 4 4 0 0 1 4-4h5a1 1 0 0 1 1 1v13a1 1 0 0 1-1 1h-6a3 3 0 0 0-3 3 3 3 0 0 0-3-3z']
// The skill-token grammar (utils/skillTokens.ts): what may sit right before and right after a token.
const BEFORE_TOKEN = /[ \t\r\n([{"']/
const AFTER_TOKEN = /[ \t\r\n.,;:!?)\]}"']/
const NO_SKILLS: readonly SkillTokenEntry[] = []
const NO_IMAGES: readonly ComposerImage[] = []
// lucide-react's Image (ISC).
const IMAGE_ICON: readonly [string, Record<string, string>][] = [['rect', { width: '18', height: '18', x: '3', y: '3', rx: '2', ry: '2' }],
  ['circle', { cx: '9', cy: '9', r: '2' }], ['path', { d: 'm21 15-3.086-3.086a2 2 0 0 0-2.828 0L6 21' }]]
const SKILL_ICON: readonly [string, Record<string, string>][] = BOOK_OPEN.map((d) => ['path', { d }])
// What a copied chip is, for a paste in the same chat: per marker of the copied text, its image or null for plain text.
const CLIPBOARD_IMAGES = 'application/x-uam-images'
const spacers = new WeakSet<Node>()

type Segmenter = { segment: (text: string) => Iterable<{ segment: string; index: number }> }
const SegmenterClass = (Intl as unknown as { Segmenter?: new (locale?: string, options?: { granularity: string }) => Segmenter }).Segmenter
const graphemes = SegmenterClass ? new SegmenterClass(undefined, { granularity: 'grapheme' }) : null

const isText = (node: Node): node is Text => node.nodeType === 3
const isChip = (node: Node): node is HTMLElement => node.nodeType === 1 && (node as Element).hasAttribute('data-token')

function nodeText(node: Node): string {
  if (isText(node)) return spacers.has(node) ? node.data.replace(ZWSP_ALL, '') : node.data
  if (node.nodeType !== 1) return ''
  const element = node as Element
  if (element.hasAttribute('data-token')) return element.getAttribute('data-token') ?? ''
  if (element.tagName === 'BR') return element.hasAttribute('data-end') ? '' : '\n'
  // Anything else (an IME or spellcheck wrapper) reads as the text inside it.
  return Array.from(element.childNodes, nodeText).join('')
}

/** The plain text the element shows: chips as the characters they stand for, spacers as nothing. */
export function composerInputText(root: HTMLElement): string {
  return Array.from(root.childNodes, nodeText).join('')
}

/** Characters before a DOM point; a point inside a chip snaps to the chip's start or end edge. */
function pointOffset(root: Node, node: Node, offset: number, edge: 'start' | 'end' = 'end'): number {
  let total = 0
  const visit = (current: Node): boolean => {
    if (isChip(current) && current.contains(node)) {
      if (edge === 'end' && (current !== node || offset > 0)) total += nodeText(current).length
      return true
    }
    if (current === node) {
      if (isText(current)) {
        const before = current.data.slice(0, offset)
        total += spacers.has(current) ? before.replace(ZWSP_ALL, '').length : before.length
      } else {
        for (let index = 0; index < offset && index < current.childNodes.length; index += 1) total += nodeText(current.childNodes[index]).length
      }
      return true
    }
    if (isText(current) || isChip(current) || current.nodeName === 'BR') { total += nodeText(current).length; return false }
    for (const child of Array.from(current.childNodes)) if (visit(child)) return true
    return false
  }
  visit(root)
  return total
}

/** The DOM point for a text offset. Every chip has a text node on each side, so the caret lands in one. */
function domPoint(root: HTMLElement, offset: number): [Node, number] {
  let rest = Math.max(0, offset)
  const children = Array.from(root.childNodes)
  for (let index = 0; index < children.length; index += 1) {
    const child = children[index]
    const length = nodeText(child).length
    if (isText(child) && rest <= length) return [child, spacers.has(child) ? child.data.length : rest]
    if (rest < length) return [root, index + 1]
    rest -= length
  }
  return [root, children.length]
}

export type ComposerInputDomSelection = ComposerSelection & { anchor: number; focus: number }

/** The document selection as text offsets, or null when it is not inside this input. */
export function composerInputSelection(root: HTMLElement): ComposerInputDomSelection | null {
  const selection = root.ownerDocument.getSelection()
  if (!selection?.anchorNode || !selection.focusNode || !root.contains(selection.anchorNode) || !root.contains(selection.focusNode)) return null
  const { anchorNode, anchorOffset, focusNode, focusOffset } = selection
  // A selection that reaches into a chip (a double-click on it, say) takes the whole chip.
  const anchorStart = pointOffset(root, anchorNode, anchorOffset, 'start')
  const focusStart = pointOffset(root, focusNode, focusOffset, 'start')
  const forward = anchorStart < focusStart || (anchorStart === focusStart && (anchorNode !== focusNode || anchorOffset <= focusOffset))
  const anchor = forward ? anchorStart : pointOffset(root, anchorNode, anchorOffset, 'end')
  const focus = forward ? pointOffset(root, focusNode, focusOffset, 'end') : focusStart
  return { start: Math.min(anchor, focus), end: Math.max(anchor, focus), anchor, focus }
}

/**
 * Scrolls the input so the line of the selection's focus is in view. The browser reveals a caret it moves itself
 * (typing in a textarea, an arrow key); one placed by script stays wherever the input was scrolled to.
 */
function revealCaret(root: HTMLElement) {
  // A draft shorter than the input's max-height has nothing to scroll.
  if (root.scrollHeight <= root.clientHeight) return
  const selection = root.ownerDocument.getSelection()
  const node = selection?.focusNode
  if (!selection || !node || !root.contains(node)) return
  const offset = selection.focusOffset
  const range = root.ownerDocument.createRange()
  const characterBox = (text: Text, from: number, last = false) => {
    range.setStart(text, from)
    range.setEnd(text, from + 1)
    const rects = range.getClientRects()
    return rects[last ? rects.length - 1 : 0] as DOMRect | undefined
  }
  const elementBox = (sibling: Node | null | undefined) => sibling?.nodeType === 1 ? (sibling as Element).getBoundingClientRect() : undefined
  // A collapsed range has no box after a newline or in a spacer, so what sits beside the caret gives its line: the
  // character after it, the one before it unless that is the newline above, then the chip or line break next to it.
  const candidates = isText(node)
    ? [offset < node.length ? characterBox(node, offset) : undefined, offset > 0 && node.data[offset - 1] !== '\n' ? characterBox(node, offset - 1, true) : undefined,
      elementBox(node.nextSibling), elementBox(node.previousSibling)]
    : [elementBox(node.childNodes[offset - 1]), elementBox(node.childNodes[offset])]
  const box = candidates.find((candidate) => candidate && candidate.height > 0)
  if (!box) return
  const view = root.getBoundingClientRect()
  const style = root.ownerDocument.defaultView?.getComputedStyle(root)
  // The box is the glyphs' height; the rest of the line and the input's padding stay in view with it, so the first
  // and last lines scroll all the way to the top and bottom.
  const leading = Math.max(0, (parseFloat(style?.lineHeight ?? '') - box.height) / 2) || 0
  const top = view.top + root.clientTop + (parseFloat(style?.paddingTop ?? '') || 0) + leading
  const bottom = view.top + root.clientTop + root.clientHeight - (parseFloat(style?.paddingBottom ?? '') || 0) - leading
  if (box.top < top) root.scrollTop -= top - box.top
  else if (box.bottom > bottom) root.scrollTop += box.bottom - bottom
}

/** Puts the document selection at these text offsets (focus at `start` when `backward`) and, unless `reveal` is off, scrolls its focus into view. */
export function setComposerInputSelection(root: HTMLElement, start: number, end = start, backward = false, reveal = true) {
  const selection = root.ownerDocument.getSelection()
  if (!selection) return
  const [anchorNode, anchorOffset] = domPoint(root, backward ? end : start)
  const [focusNode, focusOffset] = domPoint(root, backward ? start : end)
  selection.setBaseAndExtent(anchorNode, anchorOffset, focusNode, focusOffset)
  if (reveal) revealCaret(root)
}

/** Whether the composer input currently accepts edits (not disabled or read-only). */
export function composerInputEditable(root: Element) {
  return root.getAttribute('contenteditable') === 'true'
}

type Piece = { text: string; entry?: SkillTokenEntry; image?: ComposerImage; end?: true }
type Chip = { start: number; end: number; image?: string }

/** `pendingEnd` is where a command still being typed ends (-1 when none is). */
function pieces(value: string, entries: readonly SkillTokenEntry[], images: readonly ComposerImage[], pendingEnd: number): Piece[] {
  const result: Piece[] = []
  let text = ''
  let offset = 0
  const chip = (piece: Piece) => { result.push({ text }, piece); text = '' }
  // A marker holds no `/`, so it always lies whole inside one plain segment.
  const places = placedImages(value, images)
  for (const segment of skillTextSegments(value, entries)) {
    let cursor = offset
    offset += segment.text.length
    // A command still being typed, wherever it is in the draft, stays text until a space, punctuation or a caret
    // move ends it: the text after the caret may already end the token, and more letters can make it another word.
    if (segment.entry && offset !== pendingEnd) { chip({ text: segment.text, entry: segment.entry }); continue }
    for (const place of places) {
      if (place.start < cursor || place.end > offset) continue
      text += value.slice(cursor, place.start)
      chip({ text: value.slice(place.start, place.end), image: images.find((image) => image.id === place.id) })
      cursor = place.end
    }
    text += value.slice(cursor, offset)
  }
  if (text || result.length > 0) result.push({ text })
  if (value.endsWith('\n')) result.push({ text: '', end: true })
  return result
}

function chipIcon(doc: Document, shapes: readonly [string, Record<string, string>][]) {
  const svg = doc.createElementNS(SVG_NS, 'svg')
  const attributes = { class: 'uam-composer-chip__icon', viewBox: '0 0 24 24', width: '13', height: '13', fill: 'none', stroke: 'currentColor',
    'stroke-width': '2', 'stroke-linecap': 'round', 'stroke-linejoin': 'round', 'aria-hidden': 'true', focusable: 'false' }
  for (const [name, value] of Object.entries(attributes)) svg.setAttribute(name, value)
  for (const [tag, shape] of shapes) {
    const element = doc.createElementNS(SVG_NS, tag)
    for (const [name, value] of Object.entries(shape)) element.setAttribute(name, value)
    svg.append(element)
  }
  return svg
}

function createChip(doc: Document, token: string, label: string, shapes: readonly [string, Record<string, string>][]) {
  const chip = doc.createElement('span')
  chip.className = 'uam-composer-chip'
  chip.setAttribute('contenteditable', 'false')
  chip.setAttribute('data-token', token)
  const name = doc.createElement('span')
  name.className = 'uam-composer-chip__name'
  name.textContent = label
  const description = doc.createElement('span')
  description.className = 'sr-only'
  chip.append(chipIcon(doc, shapes), name, description)
  return chip
}

const imageState = (image: ComposerImage) => image.status === 'failed' ? `not added: ${image.error || 'The copy failed.'}`
  : image.status === 'staging' ? `copying${image.progress === undefined ? '' : ` ${image.progress}%`}` : ''

/** The chip for this piece: the one already there when it stands for the same thing, brought up to date. */
function chipFor(doc: Document, existing: ChildNode | undefined, { text, entry, image }: Piece) {
  const key = image ? 'data-image' : 'data-skill'
  const id = image ? image.id : entry!.filePath
  const same = existing && isChip(existing) && existing.getAttribute('data-token') === text && existing.getAttribute(key) === id
  const chip = same ? existing : image ? createChip(doc, text, image.name, IMAGE_ICON) : createChip(doc, text, text, SKILL_ICON)
  const state = image ? imageState(image) : ''
  // Read with the text: "/code-review, skill Code review", "diagram.png, image, copying 40%".
  const description = image ? `, image${state && `, ${state}`}` : `, skill ${entry!.title || text.slice(1)}`
  const attributes: Record<string, string> = image
    ? { [key]: id, 'data-status': image.status, 'data-title': image.name, 'data-detail': state || image.path || '' }
    : { [key]: id, 'data-title': entry!.title, 'data-detail': entry!.filePath }
  for (const [name, value] of Object.entries(attributes)) if (chip.getAttribute(name) !== value) chip.setAttribute(name, value)
  if (chip.lastChild!.textContent !== description) chip.lastChild!.textContent = description
  if (image) chip.style.setProperty('--copied', `${image.status === 'staging' ? image.progress ?? 0 : 0}%`)
  return chip
}

/** Updates the element's children to these pieces, reusing text nodes and unchanged chips. */
function paintPieces(root: HTMLElement, list: Piece[]) {
  const doc = root.ownerDocument
  list.forEach((piece, index) => {
    const existing = root.childNodes[index] as ChildNode | undefined
    let node: Node
    if (piece.end) {
      node = existing?.nodeName === 'BR' && (existing as Element).hasAttribute('data-end') ? existing : doc.createElement('br')
      // Keeps the empty last line a trailing newline opens; it is no character.
      ;(node as Element).setAttribute('data-end', '')
    } else if (piece.entry || piece.image) {
      node = chipFor(doc, existing, piece)
    } else {
      const data = piece.text || ZWSP
      node = existing && isText(existing) ? existing : doc.createTextNode(data)
      if ((node as Text).data !== data) (node as Text).data = data
      if (piece.text) spacers.delete(node)
      else spacers.add(node)
    }
    if (node === existing) return
    if (existing) root.replaceChild(node, existing)
    else root.append(node)
  })
  while (root.childNodes.length > list.length) root.lastChild!.remove()
}

type Snapshot = { value: string; selection: ComposerSelection; images: ImagePlace[] }
type EditKind = 'insert' | 'delete' | 'other'

type EditorState = {
  root: HTMLDivElement | null
  handlers: MutableRefObject<ComposerInputHandlers>
  store: ComposerDraftStore
  value: string
  /** A value this editor emitted; the layout effect then keeps the editor's own caret. */
  emitted: string | null
  entries: readonly SkillTokenEntry[]
  images: readonly ComposerImage[]
  chips: Chip[]
  selection: ComposerSelection
  backward: boolean
  /** The store's caret as last seen, so an owner's own caret placement can be told from a stale one. */
  storeSelection: ComposerSelection
  editing: boolean
  editable: boolean
  /** Where the last edit left the caret when it typed characters, so a command ending there is still being written; -1 otherwise. */
  typingAt: number
  composing: boolean
  /** The text when an IME composition started; its result applies only while the text is still this. */
  composeBase: string | null
  pointerFocus: boolean
  /** A pointer is pressed on the input, so the browser is still placing its selection. */
  pointerDown: boolean
  /** The timer that runs while another click of a double-click can still follow the last release; 0 otherwise. */
  settle: number
  undo: Snapshot[]
  redo: Snapshot[]
  lastKind: EditKind | ''
  lastAt: number
}

const HISTORY_LIMIT = 200
const COALESCE_MS = 1000
// The longest pause between the clicks of a double-click (the platforms' default).
const MULTI_CLICK_MS = 500
// Keys that move the caret, with any modifier; with Control alone also the macOS text keys (Ctrl+B, Ctrl+E and so on).
const CARET_KEY = /^(Arrow|Home$|End$|Page)/
const CARET_CONTROL_KEY = /^[abefnp]$/
const caret = (offset: number): ComposerSelection => ({ start: offset, end: offset })
const clampSelection = (selection: ComposerSelection, length: number) => ({ start: Math.min(selection.start, length), end: Math.min(selection.end, length) })

/**
 * Draws the model. `moved` is off for a repaint that changed neither the text nor the caret (new props): it leaves
 * the scroll position alone, and a selection the pointer is still placing. `cover` widens the selection over the
 * chips just drawn; only the caller that reports the result to the owner asks for it.
 */
function paint(state: EditorState, moved = true, cover = false) {
  const root = state.root
  if (!root || state.composing) return
  const selectionInside = composerInputSelection(root) !== null
  const list = pieces(state.value, state.entries, state.images, state.typingAt)
  paintPieces(root, list)
  let offset = 0
  state.chips = []
  for (const piece of list) {
    if (piece.entry || piece.image) state.chips.push({ start: offset, end: offset + piece.text.length, image: piece.image?.id })
    offset += piece.text.length
  }
  // A chip that has just formed (a typed command finished under a mouse selection) must not be cut by the selection.
  // The widened selection is on the new chip, so it is shown even when this repaint would not scroll.
  let reveal = moved
  if (cover) {
    const [start, end] = coverChips(state, state.selection.start, state.selection.end)
    if (start !== state.selection.start || end !== state.selection.end) { state.selection = { start, end }; reveal = true }
  }
  // Setting the selection can focus an editable, so it is placed only while the input has focus; otherwise the model
  // keeps the caret for the next focus, and a stale selection left in the input is cleared rather than moved.
  if (root.ownerDocument.activeElement !== root) { if (selectionInside) root.ownerDocument.getSelection()?.removeAllRanges() }
  else if (moved || !state.pointerDown) setComposerInputSelection(root, state.selection.start, state.selection.end, state.backward, reveal)
  markSelectedChips(state)
}

/** Marks the chips a selection covers, so the whole chip shows as selected rather than only its text. */
function markSelectedChips(state: EditorState) {
  const root = state.root
  if (!root) return
  const { start, end } = state.selection
  let index = 0
  for (const node of Array.from(root.childNodes)) {
    if (!isChip(node)) continue
    const chip = state.chips[index++]
    const selected = Boolean(chip) && start < end && chip.start >= start && chip.end <= end
    if (selected !== node.hasAttribute('data-selected')) node.toggleAttribute('data-selected', selected)
  }
}

const imagePlaces = (state: EditorState): ImagePlace[] => state.chips.flatMap(({ start, end, image }) => image === undefined ? [] : [{ id: image, start, end }])

const sameImages = (left: readonly ImagePlace[], right: readonly ImagePlace[]) => left.length === right.length && left.every((place, index) => place.id === right[index].id)

/**
 * Hands an edit to the owner. `places` are the images in the new text: they alone are chips, so any other text that
 * reads like one of their markers is broken first.
 */
function emit(state: EditorState, value: string, selection: ComposerSelection, places: readonly ImagePlace[]) {
  let images: string[] | undefined
  if (places.length > 0 || state.images.length > 0) {
    // An image just added may not be among the drawn ones yet, so its marker names it.
    const names = new Set([...state.images, ...imageMarkers(value).filter((marker) => places.some((place) => place.start === marker.start))].map(({ name }) => name))
    const authored = authoredText(value).length
    const real = places.filter((place) => place.end <= authored)
    const broken = breakLookalikes(value, names, new Set(real.map((place) => place.start)))
    value = broken.text
    selection = { start: broken.at(selection.start), end: broken.at(selection.end) }
    if (!sameImages(real, imagePlaces(state))) images = real.map((place) => place.id)
  }
  state.selection = selection
  state.backward = false
  state.emitted = value
  flushSync(() => images ? state.handlers.current.onChange(value, selection, images) : state.handlers.current.onChange(value, selection))
  state.emitted = null
  if (!state.editing) state.storeSelection = state.store.get().selection
  // The owner kept the old text (nothing changed or it refused the edit): keep a caret that fits it.
  if (state.value !== value) state.selection = clampSelection(selection, state.value.length)
  paint(state)
}

function commit(state: EditorState, value: string, selection: ComposerSelection, kind: EditKind, inserted: string, places: readonly ImagePlace[]) {
  const now = Date.now()
  // One image pasted over another of its name changes no text.
  if (value !== state.value || !sameImages(places, imagePlaces(state))) {
    const coalesce = kind !== 'other' && kind === state.lastKind && now - state.lastAt < COALESCE_MS && !/\s/.test(inserted)
    if (!coalesce) {
      state.undo.push({ value: state.value, selection: state.selection, images: imagePlaces(state) })
      if (state.undo.length > HISTORY_LIMIT) state.undo.shift()
    }
    state.redo = []
  }
  state.lastKind = kind
  state.lastAt = now
  // Backspace in a command being typed keeps editing its letters, as in a textarea. A chip that was already drawn
  // (state.chips is still the list before this edit) stays a chip when the delete brings the caret back to its end.
  state.typingAt = kind === 'insert' || (kind === 'delete' && state.typingAt >= 0 && !state.chips.some((chip) => chip.end === selection.start)) ? selection.start : -1
  emit(state, value, selection, places)
}

/** Widens a range so it never cuts a chip; a caret inside one moves to its end. */
function coverChips(state: EditorState, start: number, end: number): [number, number] {
  for (const chip of state.chips) {
    if (start === end) {
      if (chip.start < start && start < chip.end) start = end = chip.end
    } else if (chip.start < end && chip.end > start) {
      start = Math.min(start, chip.start)
      end = Math.max(end, chip.end)
    }
  }
  return [start, end]
}

/** `inserted` are the images of the markers in `text`, by their offsets in it. */
function replaceRange(state: EditorState, start: number, end: number, text: string, kind: EditKind, inserted: readonly ImagePlace[] = []) {
  if (!state.editable) return
  ;[start, end] = coverChips(state, start, end)
  text = text.replace(/\r\n?/g, '\n')
  let caretOffset = start + text.length
  let shift = start
  if (text) {
    // Text typed against a chip would make its token a different word, so a space keeps the chip whole.
    if (state.chips.some((chip) => chip.end === start) && !AFTER_TOKEN.test(text[0])) { text = ` ${text}`; caretOffset += 1; shift += 1 }
    if (state.chips.some((chip) => chip.start === end) && !BEFORE_TOKEN.test(text[text.length - 1])) text = `${text} `
  }
  if (!text && start === end) {
    // Nothing to remove (Backspace at the start, say): the text is unchanged, so the owner hears nothing.
    state.selection = caret(start)
    state.backward = false
    paint(state)
    return
  }
  const moved = text.length - (end - start)
  const places = [
    ...imagePlaces(state).flatMap((place) => place.end <= start ? [place] : place.start >= end ? [{ id: place.id, start: place.start + moved, end: place.end + moved }] : []),
    ...inserted.map((place) => ({ id: place.id, start: place.start + shift, end: place.end + shift })),
  ].sort((left, right) => left.start - right.start)
  commit(state, state.value.slice(0, start) + text + state.value.slice(end), caret(caretOffset), kind, text, places)
}

const editors = new WeakMap<Element, EditorState>()

/**
 * Writes these images at the caret as chips, spaced from the words around them; `replace` puts them over the selection
 * as a paste does. False when they cannot go into the draft, which leaves them in the row above it.
 */
export function insertComposerImages(root: Element, images: readonly ImageName[], replace: boolean): boolean {
  const state = editors.get(root)
  if (!state || !state.editable || state.editing || state.composing || images.length === 0) return false
  const selection = currentSelection(state)
  const [start, end] = coverChips(state, replace ? selection.start : selection.end, selection.end)
  // Nothing the user adds belongs to the quoted context after their text.
  if (start > authoredText(state.value).length) return false
  let text = start > 0 && !BEFORE_TOKEN.test(state.value[start - 1]) ? ' ' : ''
  const places = images.map(({ id, name }) => {
    const from = text.length
    text += imageMarker(name)
    const place = { id, start: from, end: text.length }
    text += ' '
    return place
  })
  // The last space is the one already there, or none before punctuation.
  if (end < state.value.length && AFTER_TOKEN.test(state.value[end])) text = text.slice(0, -1)
  replaceRange(state, start, end, text, 'other', places)
  return true
}

/** What the clipboard says about the chips in this pasted text, as the images to put there. */
function pastedImages(state: EditorState, clipboard: string, text: string, start: number, end: number): ImagePlace[] {
  let ids: unknown
  try { ids = clipboard ? JSON.parse(clipboard) : null } catch { return [] }
  const markers = imageMarkers(text)
  if (!Array.isArray(ids) || ids.length !== markers.length) return []
  const used = new Set(imagePlaces(state).filter((place) => place.end <= start || place.start >= end).map((place) => place.id))
  return markers.flatMap((marker, index) => {
    const wanted: unknown = ids[index]
    const id = typeof wanted === 'string' ? state.handlers.current.pasteImage(wanted, used.has(wanted)) : null
    if (id === null) return []
    used.add(id)
    return [{ id, start: marker.start, end: marker.end }]
  })
}

function copyTo(state: EditorState, clipboard: DataTransfer, start: number, end: number) {
  const text = state.value.slice(start, end)
  clipboard.setData('text/plain', text)
  const places = imagePlaces(state)
  const ids = imageMarkers(text).map((marker) => places.find((place) => place.start === marker.start + start)?.id ?? null)
  if (ids.some((id) => id !== null)) clipboard.setData(CLIPBOARD_IMAGES, JSON.stringify(ids))
}

function nextBoundary(text: string, offset: number) {
  if (offset >= text.length) return text.length
  if (!graphemes) return offset + (/[\ud800-\udbff]/.test(text[offset]) ? 2 : 1)
  for (const segment of graphemes.segment(text.slice(offset, offset + 32))) return offset + segment.segment.length
  return offset + 1
}

function previousBoundary(text: string, offset: number) {
  if (offset <= 0) return 0
  if (!graphemes) return offset - (/[\udc00-\udfff]/.test(text[offset - 1]) && offset > 1 ? 2 : 1)
  const from = Math.max(0, offset - 32)
  let last = from
  for (const segment of graphemes.segment(text.slice(from, offset))) last = from + segment.index
  return last
}

/** The range a delete removes: the whole chip beside a caret, else the browser's target range, else the model's. */
function deletionRange(state: EditorState, inputType: string, start: number, end: number, target: ComposerSelection | null): [number, number] {
  if (start !== end) return [start, end]
  const value = state.value
  const backward = inputType.endsWith('Backward')
  const chip = state.chips.find((candidate) => backward ? candidate.end === start : candidate.start === start)
  if (chip) return [chip.start, chip.end]
  if (inputType === 'deleteContentBackward') return [previousBoundary(value, start), start]
  if (inputType === 'deleteContentForward') return [start, nextBoundary(value, start)]
  if (target && target.start !== target.end) return [target.start, target.end]
  if (inputType === 'deleteWordBackward') return [start - (/\S*\s*$/.exec(value.slice(0, start))?.[0].length ?? 0), start]
  if (inputType === 'deleteWordForward') return [start, start + (/^\s*\S*/.exec(value.slice(start))?.[0].length ?? 0)]
  if (backward) {
    // lastIndexOf clamps a negative start to 0, which would find a newline that opens the draft.
    const lineStart = start === 0 ? 0 : value.lastIndexOf('\n', start - 1) + 1
    return [lineStart === start ? Math.max(0, start - 1) : lineStart, start]
  }
  const lineEnd = value.indexOf('\n', start)
  return [start, lineEnd === -1 ? value.length : lineEnd === start ? start + 1 : lineEnd]
}

function currentSelection(state: EditorState): ComposerInputDomSelection {
  const fromDom = state.root ? composerInputSelection(state.root) : null
  if (fromDom) return fromDom
  const { start, end } = clampSelection(state.selection, state.value.length)
  return { start, end, anchor: state.backward ? end : start, focus: state.backward ? start : end }
}

function targetRange(state: EditorState, event: InputEvent): ComposerSelection | null {
  const range = typeof event.getTargetRanges === 'function' ? event.getTargetRanges()[0] : undefined
  if (!range || !state.root || !state.root.contains(range.startContainer) || !state.root.contains(range.endContainer)) return null
  return { start: pointOffset(state.root, range.startContainer, range.startOffset, 'start'), end: pointOffset(state.root, range.endContainer, range.endOffset, 'end') }
}

function beforeInput(state: EditorState, event: InputEvent) {
  // Composition runs natively and is read back at compositionend.
  if (state.composing || event.isComposing || event.inputType.includes('Composition')) return
  event.preventDefault()
  if (!state.editable) return
  const { start, end } = currentSelection(state)
  const data = event.data ?? event.dataTransfer?.getData('text/plain') ?? ''
  switch (event.inputType) {
    case 'insertText':
      replaceRange(state, start, end, data, 'insert')
      return
    case 'insertReplacementText': {
      // Spellcheck and text substitution name the word they replace.
      const target = targetRange(state, event) ?? { start, end }
      replaceRange(state, target.start, target.end, data, 'other')
      return
    }
    case 'insertFromPaste':
    case 'insertFromPasteAsQuotation':
    case 'insertFromYank':
      replaceRange(state, start, end, data, 'other')
      return
    case 'insertLineBreak':
    case 'insertParagraph':
      replaceRange(state, start, end, '\n', 'other')
      return
    case 'deleteContentBackward':
    case 'deleteContentForward':
    case 'deleteWordBackward':
    case 'deleteWordForward':
    case 'deleteSoftLineBackward':
    case 'deleteSoftLineForward':
    case 'deleteHardLineBackward':
    case 'deleteHardLineForward': {
      const [from, to] = deletionRange(state, event.inputType, start, end, targetRange(state, event))
      replaceRange(state, from, to, '', 'delete')
      return
    }
    case 'deleteByCut':
    case 'deleteContent':
      replaceRange(state, start, end, '', 'other')
      return
    case 'historyUndo':
      stepHistory(state, 'undo')
      return
    case 'historyRedo':
      stepHistory(state, 'redo')
      return
    // Formatting, drag and drop, and anything else would put markup in a plain-text draft.
    default:
  }
}

function stepHistory(state: EditorState, direction: 'undo' | 'redo') {
  if (!state.editable) return
  const from = direction === 'undo' ? state.undo : state.redo
  const to = direction === 'undo' ? state.redo : state.undo
  const target = from.pop()
  if (!target) return
  to.push({ value: state.value, selection: state.selection, images: imagePlaces(state) })
  state.lastKind = ''
  state.typingAt = -1
  // An image that is gone for good (its copy was dropped after a send, say) takes its marker with it.
  const gone = target.images.filter((place) => !state.handlers.current.hasImage(place.id))
  const { text, at } = withoutRanges(target.value, gone)
  const images = target.images.filter((place) => !gone.includes(place)).map((place) => ({ id: place.id, start: at(place.start), end: at(place.end) }))
  emit(state, text, { start: at(target.selection.start), end: at(target.selection.end) }, images)
}

/** Reads a selection change into the model; the input's owner sees it as onSelect. */
function syncSelection(state: EditorState, reveal = true) {
  const root = state.root
  if (!root || state.composing) return
  const selection = root.ownerDocument.getSelection()
  const focused = root.ownerDocument.activeElement === root
  const current = composerInputSelection(root)
  if (!current) {
    // A click on a chip that is already selected makes the browser drop the selection altogether, and the next key
    // would then act at the start of the draft. The focused input keeps the selection its model has.
    if (focused && !state.pointerDown && selection?.rangeCount === 0) setComposerInputSelection(root, state.selection.start, state.selection.end, state.backward, false)
    return
  }
  // A click, double-click or drag on a chip leaves the selection in the chip's own text, which is not editable, so
  // the browser would send no edits for the next key. The model takes the whole chip; once the pointer is released
  // (moving the selection under a drag would restart it) the selection is put back from the model, in the editable
  // text around the chip.
  const inChip = !state.pointerDown && state.editable && focused && [selection?.anchorNode, selection?.focusNode].some((node) => {
    for (let parent = node ?? null; parent && parent !== root; parent = parent.parentNode) if (isChip(parent)) return true
    return false
  })
  const moved = current.start !== state.selection.start || current.end !== state.selection.end
  // A caret that left a command being typed finishes it. Its chip is wider than its letters and redrawing replaces
  // the selection, so this waits for the pointer: a drag keeps its anchor, and the next click of a double-click
  // finds the text where the first one left it.
  const finish = state.typingAt >= 0 && !state.pointerDown && !state.settle && (current.start !== state.typingAt || current.end !== state.typingAt)
  if (!moved && !inChip && !finish) return
  state.backward = current.focus < current.anchor
  // A caret move ends the undo group.
  state.lastKind = ''
  const before = state.selection
  state.selection = { start: current.start, end: current.end }
  if (finish) state.typingAt = -1
  // Drawing the finished command can widen the selection to its whole chip; the owner hears the widened one.
  if (finish || inChip) paint(state, reveal, finish)
  else markSelectedChips(state)
  const { start, end } = state.selection
  if (start === before.start && end === before.end) return
  flushSync(() => state.handlers.current.onSelect({ start, end }))
  if (!state.editing) state.storeSelection = state.store.get().selection
}

/** Left/Right step over a chip as one character; other keys keep the platform's movement. */
function moveCaret(state: EditorState, direction: 1 | -1, extend: boolean) {
  const root = state.root
  if (!root) return
  const { start, end, anchor, focus } = currentSelection(state)
  const step = (offset: number) => {
    const chip = state.chips.find((candidate) => direction > 0 ? candidate.start === offset : candidate.end === offset)
    if (chip) return direction > 0 ? chip.end : chip.start
    return direction > 0 ? nextBoundary(state.value, offset) : previousBoundary(state.value, offset)
  }
  if (extend) {
    const next = step(focus)
    setComposerInputSelection(root, Math.min(anchor, next), Math.max(anchor, next), next < anchor)
  } else {
    setComposerInputSelection(root, start !== end ? (direction > 0 ? end : start) : step(focus))
  }
  syncSelection(state)
}

/**
 * Applies what the browser changed in the DOM itself (an IME composition, an unhandled input) as one edit of the
 * model: the span that differs from the text is replaced through replaceRange, so the chip rules still hold.
 */
function reconcileFromDom(state: EditorState, kind: EditKind = 'other') {
  const root = state.root
  if (!root) return
  const base = state.value
  const text = composerInputText(root)
  // The same text composed over a selection changes nothing, but the caret is now where the browser left it.
  if (text === base) { syncSelection(state); paint(state); return }
  const limit = Math.min(base.length, text.length)
  let prefix = 0
  while (prefix < limit && base[prefix] === text[prefix]) prefix += 1
  // Attribute a change in a repeated run to the caret rather than the run's start.
  prefix = Math.min(prefix, state.selection.start)
  // The browser's caret is the end of what it wrote: text composed over a selection can end like the text it
  // replaced ("行きます" to "来ます"), and that shared ending is part of the change, not text left untouched.
  const written = composerInputSelection(root)
  const untouched = Math.min(limit - prefix, written ? text.length - written.end : limit)
  let suffix = 0
  while (suffix < untouched && base[base.length - 1 - suffix] === text[text.length - 1 - suffix]) suffix += 1
  replaceRange(state, prefix, base.length - suffix, text.slice(prefix, text.length - suffix), kind)
  // Redrawn from the model either way, so a refused edit (read-only, say) leaves no browser text behind.
  paint(state)
}

function compositionEnd(state: EditorState) {
  const base = state.composeBase
  state.composing = false
  state.composeBase = null
  // The text changed under the composition (sent, replaced, edit mode left): drop the IME text, keep the model.
  if (base === null || base !== state.value) { paint(state); return }
  reconcileFromDom(state, 'insert')
}

type Tip = { left: number; top: number; title: string; file: string }

/**
 * The composer input is the only component a draft keystroke re-renders (#1025), and with equal props
 * a streamed transcript update re-renders ChatView without re-rendering it.
 */
export const ComposerRichInput = memo(function ComposerRichInput({ draftStore, editingText, inputRef, handlersRef, ariaLabel, placeholder,
  disabled, readOnly = false, ariaDescribedBy, ariaExpanded, ariaControls, ariaActiveDescendant, skillEntries = NO_SKILLS, images = NO_IMAGES }: Props) {
  const draft = useComposerDraftText(draftStore)
  const value = editingText ?? draft
  const editing = editingText !== null
  const editable = !disabled && !readOnly
  const stateRef = useRef<EditorState | null>(null)
  if (!stateRef.current) {
    stateRef.current = { root: null, handlers: handlersRef, store: draftStore, value, emitted: null, entries: skillEntries, images, chips: [], selection: caret(value.length),
      backward: false, storeSelection: draftStore.get().selection, editing, editable, typingAt: -1, composing: false, composeBase: null, pointerFocus: false,
      pointerDown: false, settle: 0, undo: [], redo: [], lastKind: '', lastAt: 0 }
  }
  const state = stateRef.current
  state.handlers = handlersRef

  const setRoot = useCallback((node: HTMLDivElement | null) => {
    stateRef.current!.root = node
    if (node) editors.set(node, stateRef.current!)
    ;(inputRef as MutableRefObject<HTMLDivElement | null>).current = node
  }, [inputRef])

  useLayoutEffect(() => {
    state.entries = skillEntries
    state.images = images
    state.editable = editable
    state.store = draftStore
    const changed = state.editing !== editing || value !== state.value
    if (state.editing !== editing) {
      // Editing a sent message and the draft are separate texts with separate histories; a composition in one ends there.
      Object.assign(state, { editing, value, selection: caret(value.length), backward: false, undo: [], redo: [], lastKind: '', typingAt: -1,
        composing: false, composeBase: null })
    } else if (value !== state.value) {
      if (value !== state.emitted) {
        // The owner replaced the text (a picked command, send, dictation): as with a textarea, history starts again.
        state.undo = []
        state.redo = []
        state.lastKind = ''
        state.typingAt = -1
        const stored = draftStore.get().selection
        const placed = !editing && (stored.start !== state.storeSelection.start || stored.end !== state.storeSelection.end)
        // As a textarea does, a replaced text leaves the caret at its end unless the owner placed it.
        state.selection = placed ? clampSelection(stored, value.length) : caret(value.length)
        state.backward = false
      }
      state.value = value
    }
    if (!editing) state.storeSelection = draftStore.get().selection
    paint(state, changed)
  }, [value, editing, skillEntries, images, editable, draftStore, state])

  useLayoutEffect(() => {
    const root = state.root
    if (!root) return
    const doc = root.ownerDocument
    const onBeforeInput = (event: Event) => beforeInput(state, event as InputEvent)
    const onInput = (event: Event) => {
      if (state.composing || (event as InputEvent).isComposing) return
      if (composerInputText(root) !== state.value) reconcileFromDom(state)
    }
    const onCompositionStart = () => {
      // The composition starts at the selection the browser has now.
      state.pointerDown = false
      syncSelection(state)
      const { start, end } = state.selection
      // The browser cannot compose over a chip, which is not editable: it would write nothing and never end the
      // composition. The selected text is removed first, as the composition itself removes a selection of plain text.
      if (state.chips.some((chip) => chip.start < end && chip.end > start)) replaceRange(state, start, end, '', 'other')
      state.composing = true
      state.composeBase = state.value
    }
    const onCompositionEnd = () => compositionEnd(state)
    const onSelectionChange = () => syncSelection(state)
    // On the document: a drag that started in the input can end anywhere.
    const onPointerEnd = () => {
      state.pointerFocus = false
      if (!state.pointerDown) return
      state.pointerDown = false
      if (state.typingAt >= 0) state.settle = window.setTimeout(() => { state.settle = 0; syncSelection(state, false) }, MULTI_CLICK_MS)
      syncSelection(state)
    }
    root.addEventListener('beforeinput', onBeforeInput)
    root.addEventListener('input', onInput)
    root.addEventListener('compositionstart', onCompositionStart)
    root.addEventListener('compositionend', onCompositionEnd)
    doc.addEventListener('selectionchange', onSelectionChange)
    doc.addEventListener('pointerup', onPointerEnd)
    doc.addEventListener('pointercancel', onPointerEnd)
    return () => {
      window.clearTimeout(state.settle)
      state.settle = 0
      root.removeEventListener('beforeinput', onBeforeInput)
      root.removeEventListener('input', onInput)
      root.removeEventListener('compositionstart', onCompositionStart)
      root.removeEventListener('compositionend', onCompositionEnd)
      doc.removeEventListener('selectionchange', onSelectionChange)
      doc.removeEventListener('pointerup', onPointerEnd)
      doc.removeEventListener('pointercancel', onPointerEnd)
    }
  }, [state])

  const imageNames = useMemo(() => placedImages(value, images).flatMap((place) => images.find((image) => image.id === place.id)?.name ?? []), [value, images])
  const skillTitles = useMemo(() => skillTextSegments(value, skillEntries).flatMap((segment) => segment.entry ? [segment.entry.title] : []), [value, skillEntries])
  const chipsDescriptionId = useId()
  // Tells assistive technology which /commands are skills rather than text for the provider, and which images the text holds.
  const chipsDescription = [
    skillTitles.length > 0 && `Skill${skillTitles.length === 1 ? '' : 's'}: ${skillTitles.join(', ')}`,
    imageNames.length > 0 && `Image${imageNames.length === 1 ? '' : 's'}: ${imageNames.join(', ')}. Alt+Enter beside one opens it`,
  ].filter(Boolean).join('. ')
  const describedBy = [ariaDescribedBy, chipsDescription ? chipsDescriptionId : ''].filter(Boolean).join(' ') || undefined

  const inspect = useContext(FileInspectionContext)
  const openImage = (id: string | null | undefined) => {
    const image = images.find((candidate) => candidate.id === id)
    if (!inspect || image?.status !== 'ready' || !image.path) return false
    inspect({ path: image.path })
    return true
  }

  // Hovering a chip shows its skill's title and file (or its image's name and state), as a sent chip's tooltip does.
  const [tip, setTip] = useState<Tip | null>(null)
  const lastTip = useRef<Tip | null>(null)
  if (tip) lastTip.current = tip
  const tipPresence = usePresence(tip !== null)
  const tipTimer = useRef<number | undefined>(undefined)
  const hoveredChip = useRef<Element | null>(null)
  useEffect(() => () => window.clearTimeout(tipTimer.current), [])
  const onPointerOver = (event: ReactPointerEvent<HTMLDivElement>) => {
    const chip = (event.target as Element).closest?.('.uam-composer-chip') ?? null
    if (chip === hoveredChip.current) return
    hoveredChip.current = chip
    window.clearTimeout(tipTimer.current)
    if (!chip) { setTip(null); return }
    tipTimer.current = window.setTimeout(() => {
      const rect = chip.getBoundingClientRect()
      // Starts at the chip, kept inside the window (the tooltip is at most 260px wide).
      setTip({ left: Math.max(8, Math.min(rect.left, window.innerWidth - 268)), top: rect.top, title: chip.getAttribute('data-title') ?? '', file: chip.getAttribute('data-detail') ?? '' })
    }, 350)
  }
  const onPointerLeave = () => { hoveredChip.current = null; window.clearTimeout(tipTimer.current); setTip(null) }
  const shownTip = tip ?? lastTip.current

  return <>
    <div
      ref={setRoot}
      role="textbox"
      aria-multiline="true"
      aria-label={ariaLabel}
      aria-placeholder={placeholder}
      data-placeholder={placeholder}
      aria-disabled={disabled || undefined}
      aria-readonly={readOnly || undefined}
      aria-describedby={describedBy}
      aria-haspopup="listbox"
      aria-expanded={ariaExpanded}
      aria-controls={ariaControls}
      aria-activedescendant={ariaActiveDescendant}
      aria-autocomplete="list"
      contentEditable={editable}
      suppressContentEditableWarning
      spellCheck
      tabIndex={disabled ? undefined : 0}
      className="uam-composer-input w-full text-sm"
      onKeyDown={(event) => {
        // A key that belongs to an IME composition (Enter or Escape picking a candidate) is the IME's alone.
        if (state.composing || event.nativeEvent.isComposing || event.nativeEvent.keyCode === 229) return
        // A press whose release never arrived (a context menu took it): the key must still find an editable selection.
        if (state.pointerDown) { state.pointerDown = false; syncSelection(state) }
        // The keyboard's click on an image: the one selected, or beside the caret.
        if (event.key === 'Enter' && event.altKey && !event.ctrlKey && !event.metaKey && !event.shiftKey) {
          const { start, end } = state.selection
          const chip = state.chips.find((candidate) => candidate.image && (start === end ? candidate.end === start || candidate.start === start : candidate.start === start && candidate.end === end))
          if (openImage(chip?.image)) { event.preventDefault(); return }
        }
        handlersRef.current.onKeyDown(event)
        if (event.defaultPrevented) return
        const key = event.key.toLowerCase()
        const command = event.metaKey || event.ctrlKey
        if (command && !event.altKey && key === 'z') { event.preventDefault(); stepHistory(state, event.shiftKey ? 'redo' : 'undo'); return }
        if (event.ctrlKey && !event.metaKey && !event.altKey && !event.shiftKey && key === 'y') { event.preventDefault(); stepHistory(state, 'redo'); return }
        // A key that moves the caret finishes a command being typed first, so the move already goes over its chip.
        if (state.typingAt >= 0 && (CARET_KEY.test(event.key) || (event.ctrlKey && !event.metaKey && !event.altKey && CARET_CONTROL_KEY.test(key)))) { state.typingAt = -1; paint(state) }
        if ((event.key === 'ArrowLeft' || event.key === 'ArrowRight') && !command && !event.altKey) {
          event.preventDefault()
          moveCaret(state, event.key === 'ArrowRight' ? 1 : -1, event.shiftKey)
        }
      }}
      onPaste={(event) => {
        handlersRef.current.onPaste(event)
        // Plain text only: a paste never brings markup into the draft. Files were handled above.
        event.preventDefault()
        const text = typeof event.clipboardData?.getData === 'function' ? event.clipboardData.getData('text/plain') : ''
        if (!text) return
        const { start, end } = currentSelection(state)
        const clean = text.replace(/\r\n?/g, '\n')
        const pasted = state.editable ? pastedImages(state, event.clipboardData.getData(CLIPBOARD_IMAGES), clean, start, end) : []
        replaceRange(state, start, end, clean, 'other', pasted)
      }}
      onCopy={(event) => {
        const { start, end } = currentSelection(state)
        if (start === end) return
        event.preventDefault()
        copyTo(state, event.clipboardData, start, end)
      }}
      onCut={(event) => {
        const { start, end } = currentSelection(state)
        if (start === end) return
        event.preventDefault()
        copyTo(state, event.clipboardData, start, end)
        replaceRange(state, start, end, '', 'other')
      }}
      onClick={(event) => {
        if (!event.shiftKey) openImage((event.target as Element).closest?.('.uam-composer-chip')?.getAttribute('data-image'))
      }}
      onPointerDown={() => {
        state.pointerDown = true
        window.clearTimeout(state.settle)
        state.settle = 0
        // Only a press that is about to focus the input: a disabled input gets no focus or blur to clear the flag,
        // and it would then stop the next programmatic focus from returning to the caret.
        state.pointerFocus = !disabled && state.root?.ownerDocument.activeElement !== state.root
      }}
      onFocus={() => {
        // A click places its own caret; a programmatic focus returns to the last one, as a textarea does. The
        // engine puts the caret at the start after focusing, so this follows it.
        if (!state.pointerFocus) queueMicrotask(() => {
          const root = state.root
          if (root && root.ownerDocument.activeElement === root) setComposerInputSelection(root, state.selection.start, state.selection.end, state.backward)
        })
        state.pointerFocus = false
      }}
      onBlur={(event) => {
        state.pointerFocus = false
        if (state.typingAt >= 0) { state.typingAt = -1; paint(state) }
        handlersRef.current.onBlur(event)
      }}
      onPointerOver={onPointerOver}
      onPointerLeave={onPointerLeave}
    />
    {chipsDescription && <span id={chipsDescriptionId} className="sr-only">{chipsDescription}</span>}
    {tipPresence.mounted && shownTip && createPortal(
      <div className="uam-composer-chip-tip" style={{ left: shownTip.left, top: shownTip.top }}>
        <div role="tooltip" className="uam-tooltip" data-state={tipPresence.closing ? 'closed' : 'open'}>
          <span style={{ fontFamily: 'var(--font-mono)', whiteSpace: 'pre-line' }}>{[shownTip.title, shownTip.file].filter(Boolean).join('\n')}</span>
        </div>
      </div>, document.body)}
  </>
})
