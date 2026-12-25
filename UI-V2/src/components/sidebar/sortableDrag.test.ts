import type { PointerEvent as ReactPointerEvent } from 'react'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { applyManualOrder, isSorting, sortPreview, startSortableDrag } from './sortableDrag'

const rows = [
  { id: 'a', top: 100, height: 20 },
  { id: 'b', top: 120, height: 60 },
  { id: 'c', top: 180, height: 20 },
]

describe('sortPreview', () => {
  it('keeps the order while the dragged row stays in its slot', () => {
    const { order, offsets } = sortPreview(rows, 'a', 110)
    expect(order).toEqual(['a', 'b', 'c'])
    expect([...offsets.values()]).toEqual([0, 0, 0])
  })

  it('opens a gap the size of the dragged row when it passes a sibling midpoint', () => {
    // Dragging the 20 px row a past the middle of the 60 px row b moves b up by 20 px.
    const { order, offsets } = sortPreview(rows, 'a', 151)
    expect(order).toEqual(['b', 'a', 'c'])
    expect(offsets.get('b')).toBe(-20)
    expect(offsets.get('a')).toBe(60)
    expect(offsets.get('c')).toBe(0)
  })

  it('moves a tall row past several short ones with variable heights', () => {
    const { order, offsets } = sortPreview(rows, 'b', 500)
    expect(order).toEqual(['a', 'c', 'b'])
    expect(offsets.get('c')).toBe(-60)
    expect(offsets.get('b')).toBe(20)
  })

  it('places a row first when dragged above the list', () => {
    const { order, offsets } = sortPreview(rows, 'c', 0)
    expect(order).toEqual(['c', 'a', 'b'])
    expect(offsets.get('c')).toBe(-80)
    expect(offsets.get('a')).toBe(20)
    expect(offsets.get('b')).toBe(20)
  })
})

describe('applyManualOrder', () => {
  it('keeps the default order until the user saves one', () => {
    expect(applyManualOrder(['c', 'b', 'a'], [])).toEqual(['c', 'b', 'a'])
  })

  it('puts saved ids in their saved order and new ids on top in default order', () => {
    // d and e are new pins or newly active chats; a, b, c were placed by the user.
    expect(applyManualOrder(['e', 'a', 'd', 'b', 'c'], ['b', 'c', 'a'])).toEqual(['e', 'd', 'b', 'c', 'a'])
  })

  it('ignores saved ids that are not in the list', () => {
    expect(applyManualOrder(['a', 'b'], ['gone', 'b', 'a'])).toEqual(['b', 'a'])
  })
})

describe('startSortableDrag', () => {
  const box = (top: number, bottom: number, right = 200) => ({ top, bottom, height: bottom - top, left: 0, right, width: right, x: 0, y: top, toJSON: () => ({}) })
  const fire = (type: string, clientX: number, clientY: number) =>
    document.dispatchEvent(new MouseEvent(type, { bubbles: true, cancelable: true, clientX, clientY, button: 0, buttons: type === 'pointerup' ? 0 : 1 }))
  /** Two sortable rows in a scroller, a press on the first, and the body's pointer capture recorded. */
  function setup(onDrop = vi.fn(() => true), targetAt?: (x: number, y: number) => string | null) {
    const scroller = document.createElement('div')
    scroller.style.overflowY = 'auto'
    Object.defineProperties(scroller, { scrollHeight: { value: 500 }, clientHeight: { value: 100 }, scrollTop: { value: 0, writable: true } })
    vi.spyOn(scroller, 'getBoundingClientRect').mockReturnValue(box(0, 100))
    const list = document.createElement('div')
    const rows = ['a', 'b'].map((id, index) => {
      const row = document.createElement('div')
      row.dataset.sortId = id
      vi.spyOn(row, 'getBoundingClientRect').mockReturnValue(box(index * 30, index * 30 + 30))
      return row
    })
    list.append(...rows)
    scroller.append(list)
    document.body.append(scroller)
    let captured: number | null = null
    const capture = {
      setPointerCapture: vi.fn((id: number) => { captured = id }),
      hasPointerCapture: vi.fn((id: number) => captured === id),
      releasePointerCapture: vi.fn(() => { captured = null }),
    }
    Object.assign(document.body, capture)
    const [row] = rows
    startSortableDrag({ button: 0, ctrlKey: false, nativeEvent: { isPrimary: true }, currentTarget: row, target: row, clientX: 10, clientY: 10, pointerId: 7 } as unknown as ReactPointerEvent<HTMLElement>, { onDrop, targetAt })
    return { scroller, capture }
  }
  afterEach(() => {
    for (const name of ['setPointerCapture', 'hasPointerCapture', 'releasePointerCapture']) delete (document.body as unknown as Record<string, unknown>)[name]
    document.body.replaceChildren()
    vi.restoreAllMocks()
  })
  const settle = () => new Promise((resolve) => setTimeout(resolve, 0))

  it('captures the pointer only once a press becomes a drag', async () => {
    const { capture } = setup()
    fire('pointermove', 11, 11)
    fire('pointerup', 11, 11)
    expect(capture.setPointerCapture).not.toHaveBeenCalled()
    expect(isSorting()).toBe(false)
  })

  it.each([
    ['pointerup', () => fire('pointerup', 10, 40)],
    ['Escape', () => { document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })); fire('pointerup', 10, 40) }],
    ['blur', () => window.dispatchEvent(new Event('blur'))],
    ['pointercancel', () => fire('pointercancel', 10, 40)],
  ])('releases the captured pointer on %s', async (_, end) => {
    const { capture } = setup()
    fire('pointermove', 10, 40)
    expect(capture.setPointerCapture).toHaveBeenCalledWith(7)
    end()
    expect(capture.releasePointerCapture).toHaveBeenCalledWith(7)
    await settle()
    expect(isSorting()).toBe(false)
  })

  it('auto-scrolls from the bottom edge only while the pointer is over the scroller, and keeps sorting below it', async () => {
    const targetAt = vi.fn(() => 'pane')
    const { scroller } = setup(vi.fn(() => true), targetAt)
    // Beside the sidebar, near its bottom edge: no scroll.
    fire('pointermove', 300, 95)
    await new Promise((resolve) => requestAnimationFrame(resolve))
    expect(scroller.scrollTop).toBe(0)
    // Below the scroller within its width: the row sorts (no target lookup) and the list scrolls.
    targetAt.mockClear()
    fire('pointermove', 100, 120)
    expect(targetAt).not.toHaveBeenCalled()
    await new Promise((resolve) => requestAnimationFrame(resolve))
    expect(scroller.scrollTop).toBeGreaterThan(0)
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    fire('pointerup', 100, 120)
    await settle()
  })
})
