import { act, createElement } from 'react'
import { createRoot } from 'react-dom/client'
import { describe, expect, it, vi } from 'vitest'
import { MenuSelect } from './MenuSelect'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

describe('MenuSelect id', () => {
  it('applies the id to the trigger so a label htmlFor can reach it', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(createElement(MenuSelect, { id: 'picker', label: 'Provider', value: 'a', options: [{ value: 'a', label: 'A' }], onChange: vi.fn() })))
      expect(host.querySelector('button#picker')?.getAttribute('role')).toBe('combobox')
    } finally { act(() => root.unmount()); host.remove() }
  })
})

describe('MenuSelect trigger width', () => {
  it('is measured for an open list and never while the picker is closed', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const measure = vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockReturnValue({ width: 240, height: 30, top: 0, bottom: 30, left: 0, right: 240, x: 0, y: 0, toJSON: () => ({}) })
    const picker = (value: string) => createElement(MenuSelect, { label: 'Provider', value, options: [{ value: 'a', label: 'A' }, { value: 'b', label: 'B' }], onChange: vi.fn(), matchTriggerWidth: true })
    try {
      act(() => root.render(picker('a')))
      act(() => root.render(picker('b')))
      expect(measure).not.toHaveBeenCalled()
      act(() => host.querySelector<HTMLButtonElement>('[role="combobox"]')!.click())
      expect(document.querySelector<HTMLElement>('[role="listbox"]')!.style.width).toBe('240px')
      expect(document.querySelector<HTMLElement>('[role="listbox"]')!.style.minWidth).toBe('240px')
    } finally { act(() => root.unmount()); host.remove(); measure.mockRestore() }
  })
})

describe('MenuSelect disabled options', () => {
  it('retries option focus after a positioned menu becomes visible and cancels deferred focus on close', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const frames = new Map<number, FrameRequestCallback>()
    let frameId = 0
    vi.stubGlobal('requestAnimationFrame', (callback: FrameRequestCallback) => { frames.set(++frameId, callback); return frameId })
    vi.stubGlobal('cancelAnimationFrame', (id: number) => { frames.delete(id) })
    const originalFocus = HTMLElement.prototype.focus
    let menuHidden = true
    const focus = vi.spyOn(HTMLElement.prototype, 'focus').mockImplementation(function (this: HTMLElement, options?: FocusOptions) {
      if (menuHidden && this.getAttribute('role') === 'option') return
      originalFocus.call(this, options)
    })
    try {
      act(() => root.render(createElement(MenuSelect, { label: 'Starting branch', value: 'default', options: [{ value: 'default', label: 'Default' }, { value: 'head', label: 'HEAD' }], onChange: vi.fn() })))
      const trigger = host.querySelector<HTMLButtonElement>('[role="combobox"]')!
      trigger.focus()
      act(() => trigger.click())
      const menu = document.querySelector<HTMLElement>('[role="listbox"]')!
      const options = menu.querySelectorAll<HTMLButtonElement>('[role="option"]')
      expect(document.activeElement).toBe(trigger)
      menuHidden = false
      act(() => { for (const [id, callback] of frames) { frames.delete(id); callback(0) } })
      expect(document.activeElement).toBe(options[0])
      act(() => options[0].dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
      expect(document.activeElement).toBe(options[1])
      expect(frames.size).toBeGreaterThan(0)
      act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
      expect(frames.size).toBe(0)
      expect(document.activeElement).toBe(trigger)
    } finally {
      act(() => root.unmount()); host.remove(); focus.mockRestore(); vi.unstubAllGlobals()
    }
  })

  it('rejects hidden options and skips them during keyboard navigation', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const onChange = vi.fn()
    const options = [
      { value: 'hidden', label: 'Hidden model', disabled: true },
      { value: 'available', label: 'Available model' },
      { value: 'other-hidden', label: 'Other hidden model', disabled: true },
      { value: 'other', label: 'Other model' },
    ]
    try {
      act(() => root.render(createElement(MenuSelect, { label: 'Worker model', value: 'hidden', options, onChange })))
      act(() => host.querySelector<HTMLButtonElement>('[role="combobox"]')!.click())
      const menu = document.querySelector<HTMLElement>('[role="listbox"]')!
      const buttons = Array.from(menu.querySelectorAll<HTMLButtonElement>('[role="option"]'))
      expect(buttons[0].disabled).toBe(true)
      act(() => buttons[0].click())
      expect(onChange).not.toHaveBeenCalled()
      expect(document.activeElement).toBe(buttons[1])
      act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
      expect(document.activeElement).toBe(buttons[3])
      act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
      expect(document.activeElement).toBe(buttons[1])
      act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'End', bubbles: true })))
      expect(document.activeElement).toBe(buttons[3])
      act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'Home', bubbles: true })))
      expect(document.activeElement).toBe(buttons[1])
      act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowUp', bubbles: true })))
      expect(document.activeElement).toBe(buttons[3])
      act(() => buttons[1].click())
      expect(onChange).toHaveBeenCalledExactlyOnceWith('available')
    } finally { act(() => root.unmount()); host.remove() }
  })

  it('keeps an all-disabled or empty menu inert', () => {
    for (const options of [[], [{ value: 'hidden', label: 'Hidden model', disabled: true }]]) {
      const host = document.createElement('div')
      document.body.appendChild(host)
      const root = createRoot(host)
      const onChange = vi.fn()
      try {
        act(() => root.render(createElement(MenuSelect, { label: 'Reviewer model', value: 'hidden', options, onChange })))
        const trigger = host.querySelector<HTMLButtonElement>('[role="combobox"]')!
        act(() => trigger.click())
        const menu = document.querySelector<HTMLElement>('[role="listbox"]')!
        act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
        act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'Home', bubbles: true })))
        for (const button of menu.querySelectorAll<HTMLButtonElement>('[role="option"]')) act(() => button.click())
        expect(onChange).not.toHaveBeenCalled()
        expect(document.activeElement).toBe(trigger)
        act(() => menu.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
        expect(trigger.getAttribute('aria-expanded')).toBe('false')
      } finally { act(() => root.unmount()); host.remove() }
    }
  })

  it('redirects focus when a live model list disables its focused option', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const onChange = vi.fn()
    const render = (disabled: boolean) => act(() => root.render(createElement(MenuSelect, {
      label: 'Worker model', value: 'first', onChange,
      options: [{ value: 'first', label: 'First', disabled }, { value: 'second', label: 'Second' }],
    })))
    try {
      render(false)
      act(() => host.querySelector<HTMLButtonElement>('[role="combobox"]')!.click())
      const buttons = Array.from(document.querySelectorAll<HTMLButtonElement>('[role="option"]'))
      expect(document.activeElement).toBe(buttons[0])
      render(true)
      expect(buttons[0].disabled).toBe(true)
      expect(document.activeElement).toBe(buttons[1])
      act(() => buttons[0].click())
      expect(onChange).not.toHaveBeenCalled()
      act(() => buttons[1].click())
      expect(onChange).toHaveBeenCalledExactlyOnceWith('second')
    } finally { act(() => root.unmount()); host.remove() }
  })

})

describe('MenuSelect list height', () => {
  it.each([['ends a list that scrolls after a whole option', 7, '226px'], ['leaves a list that fits alone', 3, '240px']] as const)('%s', (_name, count, maxHeight) => {
    // jsdom has no layout: options are 44 px tall below 4 px of padding, in a list with a 1 px border.
    const client = Math.min(238, count * 44 + 8)
    const size = (name: 'offsetTop' | 'offsetHeight', read: (element: HTMLElement) => number) =>
      vi.spyOn(HTMLElement.prototype, name, 'get').mockImplementation(function (this: HTMLElement) { return read(this) })
    size('offsetTop', (element) => 4 + 44 * [...element.parentElement!.children].indexOf(element))
    size('offsetHeight', (element) => element.getAttribute('role') === 'option' ? 44 : client + 2)
    vi.spyOn(Element.prototype, 'clientHeight', 'get').mockReturnValue(client)
    vi.spyOn(Element.prototype, 'scrollHeight', 'get').mockReturnValue(count * 44 + 8)
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    try {
      act(() => root.render(createElement(MenuSelect, { label: 'Agent', value: '0', options: Array.from({ length: count }, (_, index) => ({ value: String(index), label: `Agent ${index}` })), onChange: vi.fn() })))
      act(() => host.querySelector<HTMLButtonElement>('[role="combobox"]')!.click())
      expect(document.body.querySelector<HTMLElement>('[role="listbox"]')!.style.maxHeight).toBe(maxHeight)
    } finally { act(() => root.unmount()); host.remove(); vi.restoreAllMocks() }
  })
})

describe('MenuSelect inside a dialog', () => {
  const rect = (top: number, bottom: number) => ({ top, bottom, left: 0, right: 400, width: 400, height: bottom - top, x: 0, y: top, toJSON: () => ({}) }) as DOMRect

  it.each([
    ['opens above, capped to the room left in the dialog, when the trigger sits near its bottom', 600, 'top', '176px'],
    ['opens below when the dialog has room for the whole list there', 300, 'bottom', '176px'],
    ['caps the list to the larger room when neither side holds it', 250, 'top', '138px'],
  ] as const)('%s', (_name, triggerTop, side, maxHeight) => {
    const dialog = document.createElement('div')
    dialog.setAttribute('role', 'dialog')
    document.body.appendChild(dialog)
    const root = createRoot(dialog)
    const dialogBounds = triggerTop === 250 ? rect(100, 410) : rect(100, 702)
    vi.spyOn(dialog, 'getBoundingClientRect').mockReturnValue(dialogBounds)
    try {
      act(() => root.render(createElement(MenuSelect, { label: 'Starting branch', value: 'a', options: [{ value: 'a', label: 'A' }, { value: 'b', label: 'B', disabled: true }], onChange: vi.fn(), listMaxHeight: 176, fitWithinDialog: true, listHeader: 'Another chat uses this working copy.' })))
      const trigger = dialog.querySelector<HTMLButtonElement>('[role="combobox"]')!
      vi.spyOn(trigger, 'getBoundingClientRect').mockReturnValue(rect(triggerTop, triggerTop + 36))
      act(() => trigger.click())
      const list = document.body.querySelector<HTMLElement>('[role="listbox"]')!
      expect(list.dataset.menuSide).toBe(side)
      expect(list.style.maxHeight).toBe(maxHeight)
      // The shared reason stays visible at the top of the open list.
      expect(list.querySelector('[role="note"]')?.textContent).toBe('Another chat uses this working copy.')
    } finally { act(() => root.unmount()); dialog.remove(); vi.restoreAllMocks() }
  })
})

describe('MenuSelect inside an Overlay that is itself the dialog', () => {
  it('fits the list to the visible panel, not the full-screen layer', () => {
    const rect = (top: number, bottom: number) => ({ top, bottom, left: 0, right: 400, width: 400, height: bottom - top, x: 0, y: top, toJSON: () => ({}) }) as DOMRect
    const layer = document.createElement('div')
    layer.className = 'uam-overlay'
    layer.setAttribute('role', 'dialog')
    const panel = document.createElement('div')
    layer.appendChild(panel)
    document.body.appendChild(layer)
    vi.spyOn(layer, 'getBoundingClientRect').mockReturnValue(rect(0, 820))
    vi.spyOn(panel, 'getBoundingClientRect').mockReturnValue(rect(118, 702))
    const root = createRoot(panel)
    try {
      act(() => root.render(createElement(MenuSelect, { label: 'Starting branch', value: 'a', options: [{ value: 'a', label: 'A' }], onChange: vi.fn(), listMaxHeight: 176, fitWithinDialog: true })))
      const trigger = panel.querySelector<HTMLButtonElement>('[role="combobox"]')!
      // 212 px below it in the layer, but only 94 px left in the panel: the list opens above.
      vi.spyOn(trigger, 'getBoundingClientRect').mockReturnValue(rect(560, 596))
      act(() => trigger.click())
      const list = document.body.querySelector<HTMLElement>('[role="listbox"]')!
      expect(list.dataset.menuSide).toBe('top')
      expect(list.style.maxHeight).toBe('176px')
    } finally { act(() => root.unmount()); layer.remove(); vi.restoreAllMocks() }
  })
})
