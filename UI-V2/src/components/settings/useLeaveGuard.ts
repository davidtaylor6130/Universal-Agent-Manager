import { useEffect, useImperativeHandle, useRef, useState, type ForwardedRef } from 'react'
import { flushSync } from 'react-dom'

export interface SettingsDraftHandle { requestLeave: (next: () => void) => void }

/**
 * Asks before a settings page with unsaved edits is left or the window closes.
 * Returns the held-back exit for UnsavedChangesDialog, or null while nothing waits.
 */
export function useLeaveGuard(ref: ForwardedRef<SettingsDraftHandle>, dirty: boolean, busy: boolean) {
  const [exit, setExit] = useState<(() => void) | null>(null)
  const latest = useRef({ dirty, busy })
  latest.current = { dirty, busy }
  // A NumberField hands over typed text on blur, which a shortcut or a closing window never causes.
  // Focus returns so the page keeps answering the keyboard if the user stays.
  const settle = () => {
    const field = document.activeElement
    if (field instanceof HTMLInputElement && field.type === 'number') { flushSync(() => field.blur()); field.focus() }
    return latest.current
  }
  useEffect(() => {
    const guard = (event: BeforeUnloadEvent) => { if (settle().dirty) { event.preventDefault(); event.returnValue = '' } }
    window.addEventListener('beforeunload', guard)
    return () => window.removeEventListener('beforeunload', guard)
  }, [])
  useImperativeHandle(ref, () => ({ requestLeave: (next) => { const now = settle(); if (now.busy) return; if (now.dirty) setExit(() => next); else next() } }), [])
  return [exit, setExit] as const
}
