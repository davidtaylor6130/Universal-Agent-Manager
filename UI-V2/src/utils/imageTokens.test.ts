import { describe, expect, it } from 'vitest'
import { attachmentsInTextOrder, breakLookalikes, imageFileName, imageMarker, imagesAfterTextEdit, placedImages, withoutImages } from './imageTokens'

const image = (id: string, name = 'image.png') => ({ id, name, type: 'image', size: 1 })

describe('image markers', () => {
  it('pairs repeated names by order of appearance and leaves markers without an image as text', () => {
    const text = 'A [Image: image.png] B [Image: other.png] C [Image: image.png] D [Image: image.png]'
    expect(placedImages(text, [image('one'), image('two')]).map(({ id, start }) => [id, start])).toEqual([['one', 2], ['two', 44]])
    expect(placedImages(text, [])).toEqual([])
  })

  it('never reads a marker inside quoted context', () => {
    const text = 'See [Image: image.png]\n\nReferenced context (quoted snapshot):\n{"text":"[Image: image.png]"}'
    expect(placedImages(text, [image('one'), image('two')]).map((place) => place.id)).toEqual(['one'])
  })

  it('orders the images of a send by the text, after its files, and leaves a list without markers alone', () => {
    const file = { id: 'file', name: 'notes.txt', type: 'file', size: 1 }
    const list = [image('b', 'b.png'), file, image('row', 'row.png'), image('a', 'a.png')]
    expect(attachmentsInTextOrder('[Image: a.png] then [Image: b.png]', list).map((item) => item.id)).toEqual(['file', 'a', 'b', 'row'])
    expect(attachmentsInTextOrder('no markers', list)).toEqual(list)
  })

  it('names a copy as native does, and a second time changes nothing', () => {
    for (const [name, safe] of [['Screen shot 1.png', 'Screen-shot-1.png'], ['a[1](2).png', 'a12.png'], ['\u00fcber.png', 'ber.png'], ['..', 'attachment'], ['', 'attachment'], [`${'x'.repeat(130)}.png`, 'x'.repeat(120)]]) {
      expect(imageFileName(name)).toBe(safe)
      expect(imageFileName(safe)).toBe(safe)
      expect(placedImages(imageMarker(safe), [image('one', safe)])).toHaveLength(1)
    }
  })

  it('takes out only the markers of the images that went', () => {
    expect(withoutImages('A [Image: image.png] B [Image: image.png]', [image('one'), image('two')], (id) => id === 'one')).toBe('A B [Image: image.png]')
  })

  it('breaks look-alikes and keeps the caret beside the same letters', () => {
    const { text, at } = breakLookalikes('x [Image: image.png] [Image: image.png]', new Set(['image.png']), new Set([21]))
    expect(text).toBe('x [\u200bImage: image.png] [Image: image.png]')
    expect([at(2), at(20), at(39)]).toEqual([2, 21, 40])
    const quoted = 'x\n\nReferenced context (quoted snapshot):\n{"text":"[Image: image.png]"}'
    expect(breakLookalikes(quoted, new Set(['image.png']), new Set()).text).toBe(quoted)
  })
})

describe('images in a plain text edit', () => {
  const originals = [image('one'), image('two')]
  const before = '[Image: image.png] [Image: image.png] '
  const places = placedImages(before, originals)

  it('tells which of two equal markers was deleted from where the caret is', () => {
    const after = '[Image: image.png] '
    expect(imagesAfterTextEdit(before, places, after, 0, originals)).toEqual([{ id: 'two', start: 0, end: 18 }])
    expect(imagesAfterTextEdit(before, places, after, after.length, originals)).toEqual([{ id: 'one', start: 0, end: 18 }])
  })

  it('drops an image whose marker is broken and brings it back with the marker', () => {
    const broken = '[Image: image.pn] [Image: image.png] '
    const left = imagesAfterTextEdit(before, places, broken, 16, originals)
    expect(left.map((place) => place.id)).toEqual(['two'])
    expect(imagesAfterTextEdit(broken, left, before, 17, originals).map((place) => place.id)).toEqual(['one', 'two'])
  })
})
