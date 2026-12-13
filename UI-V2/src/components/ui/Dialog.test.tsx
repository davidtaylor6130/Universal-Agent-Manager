import { act, createRef } from 'react'
import { createRoot } from 'react-dom/client'
import { describe, expect, it, vi } from 'vitest'
import { Button } from './Button'
import { Dialog } from './Dialog'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

function mount(props: Partial<Parameters<typeof Dialog>[0]> = {}) {
  const opener = document.createElement('button')
  opener.textContent = 'Open'
  const host = document.createElement('div')
  document.body.append(opener, host)
  opener.focus()
  const root = createRoot(host)
  const onClose = vi.fn()
  const render = (next: Partial<Parameters<typeof Dialog>[0]> = {}) => act(() => root.render(
    <Dialog title="Edit layout" description="Changes apply to new chats." onClose={onClose} actions={<><Button size="sm">Cancel</Button><Button size="sm">Save</Button></>} {...props} {...next}>
      <input aria-label="Name" />
    </Dialog>,
  ))
  render()
  const dialog = () => document.querySelector<HTMLElement>('[role="dialog"], [role="alertdialog"]')!
  return { opener, onClose, render, dialog, close: () => { act(() => root.unmount()); const restored = document.activeElement === opener; host.remove(); opener.remove(); return restored } }
}

function key(name: string, shiftKey = false) {
  const event = new KeyboardEvent('keydown', { key: name, shiftKey, bubbles: true, cancelable: true })
  act(() => (document.activeElement ?? document.body).dispatchEvent(event))
  return event
}

describe('Dialog', () => {
  it('names the dialog from its title and description and puts the close button top-right', () => {
    const view = mount()
    try {
      const dialog = view.dialog()
      expect(dialog.getAttribute('aria-modal')).toBe('true')
      expect(document.getElementById(dialog.getAttribute('aria-labelledby')!)?.textContent).toBe('Edit layout')
      expect(document.getElementById(dialog.getAttribute('aria-describedby')!)?.textContent).toBe('Changes apply to new chats.')
      const header = dialog.querySelector('header')!
      expect(header.querySelector('button')?.getAttribute('aria-label')).toBe('Close Edit layout')
      expect(dialog.closest('.uam-overlay')?.classList.contains('uam-overlay--dim')).toBe(true)
    } finally { view.close() }
  })

  it('prefers an explicit label and omits the description when there is none', () => {
    const view = mount({ label: 'Layout editor', description: undefined })
    try {
      expect(view.dialog().getAttribute('aria-label')).toBe('Layout editor')
      expect(view.dialog().hasAttribute('aria-labelledby')).toBe(false)
      expect(view.dialog().hasAttribute('aria-describedby')).toBe(false)
    } finally { view.close() }
  })

  it('focuses the panel on open and keeps Tab inside the dialog in both directions', () => {
    const view = mount()
    try {
      const dialog = view.dialog()
      expect(document.activeElement).toBe(dialog)
      const controls = Array.from(dialog.querySelectorAll<HTMLElement>('button, input'))
      key('Tab')
      expect(document.activeElement).toBe(controls[0])
      controls[controls.length - 1].focus()
      key('Tab')
      expect(document.activeElement).toBe(controls[0])
      key('Tab', true)
      expect(document.activeElement).toBe(controls[controls.length - 1])
    } finally { view.close() }
  })

  it('focuses initialFocusRef when given', () => {
    const target = createRef<HTMLButtonElement>()
    const view = mount({ initialFocusRef: target, actions: <Button ref={target} size="sm">Keep</Button> })
    try { expect(document.activeElement).toBe(target.current) } finally { view.close() }
  })

  it('closes on Escape and returns focus to the opener', () => {
    const view = mount()
    expect(key('Escape').defaultPrevented).toBe(true)
    expect(view.onClose).toHaveBeenCalledOnce()
    expect(view.close()).toBe(true)
  })

  it('returns focus to the returnFocusTo fallback when the opener is gone, and to finalFocus over the opener', () => {
    const fallback = document.createElement('button'); document.body.append(fallback)
    const gone = mount({ returnFocusTo: () => fallback })
    gone.opener.remove()
    gone.close()
    expect(document.activeElement).toBe(fallback)
    const owner = mount({ finalFocus: () => fallback })
    expect(owner.close()).toBe(false)
    expect(document.activeElement).toBe(fallback)
    fallback.remove()
  })

  it('consumes Escape without closing while busy, not dismissible, or when onEscape handled it', () => {
    const busy = mount({ busy: true })
    try {
      expect(busy.dialog().getAttribute('aria-busy')).toBe('true')
      expect(key('Escape').defaultPrevented).toBe(true)
      expect(busy.onClose).not.toHaveBeenCalled()
    } finally { busy.close() }
    const locked = mount({ dismissible: false })
    try { key('Escape'); expect(locked.onClose).not.toHaveBeenCalled() } finally { locked.close() }
    const onEscape = vi.fn(() => true)
    const stepped = mount({ onEscape })
    try { key('Escape'); expect(onEscape).toHaveBeenCalledOnce(); expect(stepped.onClose).not.toHaveBeenCalled() } finally { stepped.close() }
  })

  it('closes from its X and backdrop, but not the backdrop while busy', () => {
    const view = mount()
    try {
      act(() => view.dialog().querySelector<HTMLButtonElement>('header button')!.click())
      expect(view.onClose).toHaveBeenCalledTimes(1)
      const layer = view.dialog().closest('.uam-overlay')!
      const press = new MouseEvent('mousedown', { bubbles: true, cancelable: true })
      act(() => { layer.dispatchEvent(press) })
      expect(view.onClose).toHaveBeenCalledTimes(2)
      // The press must not move focus to the page body before focus returns to the opener.
      expect(press.defaultPrevented).toBe(true)
      view.render({ busy: true })
      act(() => { layer.dispatchEvent(new MouseEvent('mousedown', { bubbles: true })) })
      expect(view.onClose).toHaveBeenCalledTimes(2)
    } finally { view.close() }
  })

  it('only the top dialog owns Escape when dialogs are stacked', () => {
    const lower = mount()
    const upper = mount({ title: 'Upper' })
    try {
      key('Escape')
      expect(upper.onClose).toHaveBeenCalledOnce()
      expect(lower.onClose).not.toHaveBeenCalled()
    } finally { upper.close(); lower.close() }
  })

  it('hides the X for alert dialogs that ask for an explicit choice', () => {
    const view = mount({ role: 'alertdialog', closeButton: false })
    try {
      expect(view.dialog().getAttribute('role')).toBe('alertdialog')
      expect(view.dialog().querySelector('header button')).toBeNull()
    } finally { view.close() }
  })

  it('leaves Escape to an input method that is composing', () => {
    const view = mount()
    try {
      const event = new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true, isComposing: true })
      act(() => view.dialog().dispatchEvent(event))
      expect(event.defaultPrevented).toBe(false)
      expect(view.onClose).not.toHaveBeenCalled()
    } finally { view.close() }
  })

  it('sizes the panel and body through props, not caller classes', () => {
    const view = mount({ maxHeight: '85vh', height: '60vh', bodyPadding: 'compact', bodyGap: 'lg' })
    try {
      const dialog = view.dialog()
      expect(dialog.style.getPropertyValue('--dialog-max-h')).toBe('85vh')
      expect(dialog.style.getPropertyValue('--dialog-h')).toBe('60vh')
      expect(dialog.querySelector('.uam-dialog__body')!.className).toContain('uam-dialog__body--compact')
      expect(dialog.querySelector('.uam-dialog__body')!.className).toContain('uam-dialog__body--gap-lg')
      // The layer class carries the 8px small-screen backdrop margin the full-height xl panel fits inside.
      expect(dialog.parentElement!.classList).toContain('uam-dialog-layer')
    } finally { view.close() }
  })
})
