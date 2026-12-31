/**
 * Inline images: an attached image written as `[Image: name]` in the message text, where it belongs in the sentence.
 * The marker is ordinary text to the provider; the images themselves travel as attachments, in the order of their
 * markers. The composer and transcript draw each marker as a chip. The Nth marker of a name is the Nth image of that
 * name in the message's attachment list, so two images may share one name. Every reader pairs them here.
 */
import type { Attachment } from '../types/message'
import { authoredText } from './skillTokens'

export type ImageName = { id: string; name: string }
/** Where an image's marker sits in the text. */
export type ImagePlace = { id: string; start: number; end: number }

// The names a staged copy can have (imageFileName), so a marker needs no escaping.
const MARKER = /\[Image: ([A-Za-z0-9._-]+)\]/g
const MARKER_START = '[Image: '
const ZWSP = '\u200b'

export const imageMarker = (name: string) => `${MARKER_START}${name}]`

export function isImageAttachment(attachment: Pick<Attachment, 'type' | 'mimeType'>): boolean {
  return attachment.type === 'image' || Boolean(attachment.mimeType?.startsWith('image/'))
}

/** The name native gives the staged copy (SafeAttachmentName, src/cef/acp_handlers.cpp), known before the copy ends. */
export function imageFileName(name: string): string {
  const safe = name.replace(/ /g, '-').replace(/[^A-Za-z0-9._-]/g, '')
  return safe === '' || safe === '.' || safe === '..' ? 'attachment' : safe.slice(0, 120)
}

/** Every marker in the text, whether or not an image belongs to it. */
export function imageMarkers(text: string): { name: string; start: number; end: number }[] {
  if (!text.includes(MARKER_START)) return []
  return Array.from(text.matchAll(MARKER), (match) => ({ name: match[1], start: match.index, end: match.index + match[0].length }))
}

/** The images written in the text, in text order. A marker in quoted context, or without an image, is only text. */
export function placedImages(text: string, images: readonly ImageName[]): ImagePlace[] {
  if (images.length === 0 || !text.includes(MARKER_START)) return []
  const waiting = new Map<string, string[]>()
  for (const image of images) waiting.set(image.name, [...(waiting.get(image.name) ?? []), image.id])
  return imageMarkers(authoredText(text)).flatMap(({ name, start, end }) => {
    const id = waiting.get(name)?.shift()
    return id === undefined ? [] : [{ id, start, end }]
  })
}

const placedIds = (text: string, attachments: readonly Attachment[]) => placedImages(text, attachments.filter(isImageAttachment)).map((place) => place.id)

/** The list with these images in this order, after the files and before images that have no place in the text. */
export function withImageOrder<T extends Attachment>(attachments: readonly T[], ids: readonly string[]): T[] {
  if (ids.length === 0) return [...attachments]
  const placed = ids.flatMap((id) => attachments.find((attachment) => attachment.id === id && isImageAttachment(attachment)) ?? [])
  const rest = attachments.filter((attachment) => !placed.includes(attachment))
  return [...rest.filter((attachment) => !isImageAttachment(attachment)), ...placed, ...rest.filter(isImageAttachment)]
}

/** What a send carries: the images in the order the text names them. Without markers the list is unchanged. */
export function attachmentsInTextOrder<T extends Attachment>(text: string, attachments: readonly T[]): T[] {
  return withImageOrder(attachments, placedIds(text, attachments))
}

/** Cuts these ranges, each with one space it would leave doubled. `at` maps an offset in the old text to the new one. */
export function withoutRanges(text: string, ranges: readonly { start: number; end: number }[]): { text: string; at: (offset: number) => number } {
  const cuts = [...ranges].sort((left, right) => left.start - right.start).map(({ start, end }) =>
    text[end] === ' ' && (start === 0 || /\s/.test(text[start - 1])) ? { start, end: end + 1 } : { start, end })
  let result = ''
  let cursor = 0
  for (const cut of cuts) {
    result += text.slice(cursor, cut.start)
    cursor = cut.end
  }
  return {
    text: result + text.slice(cursor),
    at: (offset) => offset - cuts.reduce((total, cut) => total + Math.max(0, Math.min(offset, cut.end) - cut.start), 0),
  }
}

/** The text without the markers of images that are gone. `attachments` is the list from before they went. */
export function withoutImages(text: string, attachments: readonly Attachment[], gone: (id: string) => boolean): string {
  const places = placedImages(text, attachments.filter(isImageAttachment)).filter((place) => gone(place.id))
  return places.length === 0 ? text : withoutRanges(text, places).text
}

/**
 * Text that only looks like a marker must not become an image, so a zero-width space breaks every marker that names
 * one of `names` and does not start at one of the `real` offsets. Quoted context names no image, so it stays as it is.
 * `at` maps an offset in the old text to the new one.
 */
export function breakLookalikes(text: string, names: ReadonlySet<string>, real: ReadonlySet<number>): { text: string; at: (offset: number) => number } {
  const breaks = names.size === 0 ? [] : imageMarkers(authoredText(text)).filter(({ name, start }) => names.has(name) && !real.has(start)).map(({ start }) => start + 1)
  if (breaks.length === 0) return { text, at: (offset) => offset }
  let result = ''
  let cursor = 0
  for (const at of breaks) {
    result += `${text.slice(cursor, at)}${ZWSP}`
    cursor = at
  }
  return { text: result + text.slice(cursor), at: (offset) => offset + breaks.filter((at) => at < offset).length }
}

/**
 * The images of a message edited as plain text, after one edit of that text. `caret` is where the edit left the caret,
 * which tells two images of one name apart when one goes. A marker that comes back (undo, or a cut and paste) brings
 * back its image from `originals`.
 */
export function imagesAfterTextEdit(before: string, places: readonly ImagePlace[], text: string, caret: number, originals: readonly ImageName[]): ImagePlace[] {
  let prefix = 0
  while (prefix < Math.min(before.length, text.length, caret) && before[prefix] === text[prefix]) prefix += 1
  let suffix = 0
  while (suffix < Math.min(before.length - prefix, text.length - Math.max(prefix, caret)) && before[before.length - 1 - suffix] === text[text.length - 1 - suffix]) suffix += 1
  const moved = text.length - before.length
  const kept = places.flatMap((place) => place.end <= prefix ? [place]
    : place.start >= before.length - suffix ? [{ id: place.id, start: place.start + moved, end: place.end + moved }] : [])
  for (const { name, start, end } of imageMarkers(authoredText(text))) {
    if (kept.some((place) => place.start === start)) continue
    const image = originals.find((candidate) => candidate.name === name && !kept.some((place) => place.id === candidate.id))
    if (image) kept.push({ id: image.id, start, end })
  }
  return kept.sort((left, right) => left.start - right.start)
}
