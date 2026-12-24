import { useEffect, useRef, useState } from 'react'
import type { KeyboardEvent as ReactKeyboardEvent, ReactNode } from 'react'
import { ChevronRight } from 'lucide-react'
import { MenuItem, ViewportMenu, scaledMs } from '../ui'

const HOVER_OPEN_DELAY = 150 // hover intent: sweeping across rows must not flash submenus
const HOVER_CLOSE_DELAY = 120
const EXIT_MS = 170 // matches --dur-exit; the submenu stays mounted while it fades out

type Phase = 'closed' | 'open' | 'closing'

/** Submenu row for chat/folder context menus: hover-intent open, ArrowRight/ArrowLeft and Escape, edge-aware placement. */
export function RowSubmenu({ label, ariaLabel, icon, children }: { label: string; ariaLabel: string; icon: ReactNode; children: ReactNode }) {
  const [phase, setPhase] = useState<Phase>('closed')
  const [takesFocus, setTakesFocus] = useState(false) // resting the pointer on the row must not move the keyboard
  const triggerRef = useRef<HTMLButtonElement>(null)
  const timerRef = useRef<ReturnType<typeof setTimeout> | null>(null)
  const clearTimer = () => {
    if (timerRef.current) clearTimeout(timerRef.current)
    timerRef.current = null
  }
  const later = (ms: number, action: () => void) => {
    clearTimer()
    timerRef.current = setTimeout(action, ms)
  }
  const open = (withFocus: boolean) => { clearTimer(); setTakesFocus(withFocus); setPhase('open') }
  const close = (restoreFocus = false) => {
    clearTimer()
    if (restoreFocus) triggerRef.current?.focus()
    if (phase === 'closed') return
    setPhase('closing')
    timerRef.current = setTimeout(() => setPhase('closed'), scaledMs(EXIT_MS))
  }
  const scheduleClose = () => later(HOVER_CLOSE_DELAY, () => close())

  useEffect(() => () => clearTimer(), [])

  const onTriggerKeyDown = (event: ReactKeyboardEvent<HTMLButtonElement>) => {
    if (event.key !== 'ArrowRight' && event.key !== 'Enter' && event.key !== ' ') return
    event.preventDefault()
    event.stopPropagation()
    open(true)
  }
  const onSubmenuKeyDown = (event: ReactKeyboardEvent<HTMLDivElement>) => {
    if (event.key !== 'ArrowLeft') return
    event.preventDefault()
    event.stopPropagation()
    close(true)
  }

  return (
    <>
      <MenuItem
        ref={triggerRef}
        aria-haspopup="menu"
        aria-expanded={phase === 'open'}
        className="uam-sb-menu-item"
        icon={icon}
        label={label}
        trailing={<ChevronRight size={13} aria-hidden />}
        onClick={() => open(true)}
        onKeyDown={onTriggerKeyDown}
        onMouseEnter={() => { if (phase === 'open') clearTimer(); else later(HOVER_OPEN_DELAY, () => open(false)) }}
        onMouseLeave={() => { if (phase === 'closed') clearTimer(); else scheduleClose() }}
      />
      {phase !== 'closed' && (
        <ViewportMenu
          anchorRef={triggerRef}
          side="right"
          role="menu"
          aria-label={ariaLabel}
          data-state={phase}
          className="uam-sb-submenu"
          style={{ minWidth: 170 }}
          manageFocus={takesFocus}
          onFocus={() => setTakesFocus(true)}
          onRequestClose={() => close(true)}
          onKeyDown={onSubmenuKeyDown}
          onMouseEnter={clearTimer}
          onMouseLeave={scheduleClose}
        >
          {children}
        </ViewportMenu>
      )}
    </>
  )
}
