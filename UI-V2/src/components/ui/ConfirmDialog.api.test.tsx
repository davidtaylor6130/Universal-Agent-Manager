import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { describe, expect, it, vi } from 'vitest'
import { ConfirmDialog, type ConfirmDialogProps } from './ConfirmDialog'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

// ConfirmDialog keeps its API while built on Dialog: these cover each prop through the shared shell.
function mount(props: Partial<ConfirmDialogProps> = {}) {
  const host = document.createElement('div')
  document.body.append(host)
  const root = createRoot(host)
  const handlers = { onConfirm: vi.fn(), onCancel: vi.fn() }
  act(() => root.render(<ConfirmDialog open title="Delete chat?" confirmLabel="Delete" {...handlers} {...props}>Saved chat</ConfirmDialog>))
  const dialog = document.querySelector<HTMLElement>('[role="alertdialog"]')!
  const buttons = () => Array.from(dialog.querySelectorAll<HTMLButtonElement>('button')).map((button) => button.textContent)
  const escape = () => act(() => { dialog.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true })) })
  const backdrop = () => act(() => { dialog.parentElement!.dispatchEvent(new MouseEvent('mousedown', { bubbles: true, cancelable: true })) })
  return { ...handlers, dialog, buttons, escape, backdrop, done: () => { act(() => root.unmount()); host.remove() } }
}

describe('ConfirmDialog on Dialog', () => {
  it('is a small alert dialog named by label or title and described by its message, without an X', () => {
    const view = mount({ label: 'Delete Saved chat' })
    try {
      expect(view.dialog.classList).toContain('uam-dialog--sm')
      expect(view.dialog.getAttribute('aria-label')).toBe('Delete Saved chat')
      expect(document.getElementById(view.dialog.getAttribute('aria-describedby')!)?.textContent).toBe('Saved chat')
      expect(view.dialog.querySelector('[aria-label^="Close"]')).toBeNull()
      expect(view.dialog.querySelector('.uam-dialog__icon--danger')).not.toBeNull()
      expect(view.buttons()).toEqual(['Cancel', 'Delete'])
    } finally { view.done() }
  })

  it('orders a custom cancel label, the secondary action and a primary confirm', () => {
    const secondary = vi.fn()
    const view = mount({ tone: 'primary', cancelLabel: 'Stay', secondaryAction: { label: 'Discard', onClick: secondary } })
    try {
      expect(view.buttons()).toEqual(['Stay', 'Discard', 'Delete'])
      expect(view.dialog.querySelector('.uam-dialog__icon')).toBeNull()
      act(() => Array.from(view.dialog.querySelectorAll('button'))[1].click())
      expect(secondary).toHaveBeenCalledOnce()
    } finally { view.done() }
  })

  it('answers Escape and the backdrop with onDismiss when given, and the cancel button with onCancel', () => {
    const onDismiss = vi.fn()
    const view = mount({ onDismiss })
    try {
      view.escape(); view.backdrop()
      expect(onDismiss).toHaveBeenCalledTimes(2)
      expect(view.onCancel).not.toHaveBeenCalled()
      act(() => view.dialog.querySelector<HTMLButtonElement>('button')!.click())
      expect(view.onCancel).toHaveBeenCalledOnce()
    } finally { view.done() }
  })

  it('ignores Escape and the backdrop when not dismissible', () => {
    const view = mount({ dismissible: false })
    try {
      view.escape(); view.backdrop()
      expect(view.onCancel).not.toHaveBeenCalled()
    } finally { view.done() }
  })

  it('marks settings-owned dialogs and shows an error only when there is one', () => {
    const empty = mount({ settingsOwned: true, error: '' })
    try {
      expect(empty.dialog.hasAttribute('data-settings-owned-overlay')).toBe(true)
      expect(empty.dialog.querySelector('.uam-dialog__body')).toBeNull()
    } finally { empty.done() }
    const failed = mount({ error: 'Could not delete.' })
    try {
      expect(failed.dialog.querySelector('.uam-dialog__body [role="alert"]')?.textContent).toBe('Could not delete.')
    } finally { failed.done() }
  })
})
