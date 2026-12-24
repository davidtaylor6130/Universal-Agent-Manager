import { useEffect, useId, useRef } from 'react'
import type { CSSProperties, MouseEventHandler, ReactNode, Ref, RefObject } from 'react'
import { X } from 'lucide-react'
import { cx } from './cx'
import { IconButton } from './IconButton'
import { Overlay, useOverlayState } from './Overlay'
import { fromViewportMenu, getTopmostModal } from '../../utils/modalFocus'
import './dialog.css'

export type DialogSize = 'sm' | 'md' | 'lg' | 'xl'

export interface DialogProps {
  /** Defaults to true, for dialogs mounted conditionally inside <Presence>. */
  open?: boolean
  /** Visible title; names the dialog unless `label` is set. */
  title: ReactNode
  /** Text under the title; it becomes the dialog's accessible description. */
  description?: ReactNode
  /** Leading header icon, such as a file icon or the danger triangle. */
  icon?: ReactNode
  /** Extra class on the icon slot, such as `uam-dialog__icon--danger`. */
  iconClassName?: string
  /** Header controls placed before the close button (copy, reload, a layout switch). */
  headerActions?: ReactNode
  /** Footer actions, right-aligned: usually 2-3 Buttons. */
  actions?: ReactNode
  children?: ReactNode
  /** Close button, Escape and backdrop. Escape and backdrop are ignored while busy or when `dismissible` is false. */
  onClose: () => void
  /** Runs first on Escape; return true when it handled the key (such as closing an inner step) so the dialog stays open. */
  onEscape?: () => boolean
  /** Accessible name of the close button; defaults to "Close <label or title>". */
  closeLabel?: string
  /** False hides the X, for alert dialogs whose Cancel is the explicit choice. */
  closeButton?: boolean
  /** Accessible name when the visible title is not a good one. */
  label?: string
  role?: 'dialog' | 'alertdialog'
  /** sm 384px (confirmations), md 560px (forms), lg 680px (editors, choosers), xl 1024px (files and diffs). */
  size?: DialogSize
  /** Sets aria-busy, disables the X and ignores Escape and backdrop dismissal. */
  busy?: boolean
  /** False keeps Escape and backdrop clicks from closing, for choices that must be made explicitly. */
  dismissible?: boolean
  /** Marks the dialog so the Settings modal's keyboard owner lets it handle Escape and Tab. */
  settingsOwned?: boolean
  zIndex?: number
  /** Element focused on open; otherwise the panel itself unless content already took focus. */
  initialFocusRef?: RefObject<HTMLElement | null>
  /** Focus target on close when nothing usable was focused at open (e.g. a menu item that has since closed). */
  returnFocusTo?: () => HTMLElement | null | undefined
  /** Focus target on close that wins over the opener, for a dialog that belongs to one trigger (such as the Goals tab). */
  finalFocus?: () => HTMLElement | null | undefined
  /** Panel id, for a trigger's aria-controls. */
  id?: string
  panelRef?: Ref<HTMLDivElement>
  className?: string
  /** Panel style, such as a per-provider `--accent` its content inherits. */
  style?: CSSProperties
  bodyClassName?: string
  /** Panel height cap (any CSS length), such as `85vh`; defaults to the viewport less the backdrop padding. */
  maxHeight?: string
  /** Fixed panel height (any CSS length), for viewers that should not resize with their content. */
  height?: string
  /** compact: 12px body padding with 8px gaps, for lists of rows. */
  bodyPadding?: 'default' | 'compact'
  /** lg: 16px between body blocks, for forms with grouped fields. */
  bodyGap?: 'default' | 'lg'
  /** Body without padding or scrolling, for content that lays out its own lists, panes or scroll regions. */
  flush?: boolean
  /** Class on the full-screen layer, such as `uam-settings-scope` for a dialog opened from a Settings page. */
  overlayClassName?: string
  onMouseDown?: MouseEventHandler<HTMLDivElement>
}

const FOCUSABLE = 'button:not([disabled]), a[href], input:not([disabled]), select:not([disabled]), textarea:not([disabled]), summary, [tabindex]:not([tabindex="-1"])'

function focusableIn(panel: HTMLElement) {
  return Array.from(panel.querySelectorAll<HTMLElement>(FOCUSABLE))
    .filter((element) => !element.closest('[hidden], [inert], [aria-hidden="true"]') && (!element.closest('details:not([open])') || element.tagName === 'SUMMARY'))
}

function assignRef<T>(ref: Ref<T> | undefined, value: T | null) {
  if (typeof ref === 'function') ref(value)
  else if (ref) (ref as { current: T | null }).current = value
}

/**
 * The shared modal dialog: a rounded panel on a dimmed, blurred Overlay with a title, optional description,
 * X top-right, body and footer actions. While it is the topmost modal it owns Escape and Tab (focus stays
 * inside), focuses the panel or `initialFocusRef` on open and returns focus to the opener on close.
 */
export function Dialog({
  open = true, title, description, icon, iconClassName, headerActions, actions, children, onClose, onEscape, closeLabel, closeButton = true,
  label, role = 'dialog', size = 'md', busy = false, dismissible = true, settingsOwned = false, zIndex = 70,
  initialFocusRef, returnFocusTo, finalFocus, id, panelRef, className, style, maxHeight, height, bodyPadding = 'default', bodyGap = 'default', bodyClassName, flush = false, overlayClassName, onMouseDown,
}: DialogProps) {
  const titleId = useId()
  const descriptionId = useId()
  // Inside <Presence>, keyboard ownership ends when the exit animation starts.
  const presence = useOverlayState()
  const active = open && presence !== 'closed'
  const dialogRef = useRef<HTMLDivElement | null>(null)
  const descriptionRef = useRef<HTMLDivElement>(null)
  const latest = useRef({ onClose, onEscape, busy, dismissible, returnFocusTo, finalFocus, initialFocusRef })
  latest.current = { onClose, onEscape, busy, dismissible, returnFocusTo, finalFocus, initialFocusRef }

  useEffect(() => {
    if (!active) return
    const focusedAtOpen = document.activeElement as HTMLElement | null
    const opener = focusedAtOpen !== document.body ? focusedAtOpen : null
    // The fallback is read at open, because its inputs (e.g. the pending row id) are often cleared by the time the
    // dialog closes, and again at close for a target that only became usable meanwhile (an enabled trigger).
    const openFallback = latest.current.returnFocusTo?.()
    const dialog = dialogRef.current
    if (dialog && getTopmostModal() === dialog) {
      const initial = latest.current.initialFocusRef?.current
      if (latest.current.busy) dialog.focus()
      else if (initial) initial.focus()
      else if (!dialog.contains(document.activeElement)) dialog.focus()
    }
    const onKey = (event: KeyboardEvent) => {
      if (event.defaultPrevented || fromViewportMenu(event) || !dialog || getTopmostModal() !== dialog) return
      if (event.key === 'Escape') {
        // An IME uses Escape to cancel its composition; that keypress belongs to the field.
        if (event.isComposing) return
        event.preventDefault()
        event.stopPropagation()
        if (latest.current.onEscape?.()) return
        if (!latest.current.busy && latest.current.dismissible) latest.current.onClose()
        return
      }
      if (event.key !== 'Tab') return
      const focusable = focusableIn(dialog)
      const first = focusable[0]
      const last = focusable[focusable.length - 1]
      const current = document.activeElement
      if (!first || !dialog.contains(current) || current === dialog || !focusable.includes(current as HTMLElement) || (event.shiftKey ? current === first : current === last)) {
        event.preventDefault()
        event.stopPropagation()
        if (!first) dialog.focus()
        else (event.shiftKey ? last : first).focus()
      }
    }
    // A backdrop press closes the dialog without first moving focus to the page body, so focus returns to the opener.
    const layer = dialog?.parentElement
    const keepFocus = (event: MouseEvent) => { if (event.target === layer) event.preventDefault() }
    layer?.addEventListener('mousedown', keepFocus)
    window.addEventListener('keydown', onKey, true)
    return () => {
      layer?.removeEventListener('mousedown', keepFocus)
      window.removeEventListener('keydown', onKey, true)
      const focused = document.activeElement
      if (focused && focused !== document.body && !dialog?.contains(focused)) return
      const target = [latest.current.finalFocus?.(), opener, openFallback, latest.current.returnFocusTo?.()].find((element) => element?.isConnected)
      target?.focus()
    }
  }, [active])

  // A busy dialog keeps keyboard focus on its panel once the focused control is disabled, instead of losing it.
  useEffect(() => {
    const dialog = dialogRef.current
    if (!active || !busy || !dialog || getTopmostModal() !== dialog) return
    const focused = document.activeElement as HTMLElement | null
    if (!focused || !dialog.contains(focused) || (focused as HTMLButtonElement).disabled || focused.getAttribute('aria-disabled') === 'true') dialog.focus()
  }, [active, busy])

  // A confirmation's message scrolls in a short window; it joins the Tab order only while there is something to scroll.
  useEffect(() => {
    const text = descriptionRef.current
    if (!open || !text || typeof ResizeObserver === 'undefined') return
    const measure = () => { if (text.scrollHeight > text.clientHeight + 1 && getComputedStyle(text).overflowY === 'auto') text.tabIndex = 0; else text.removeAttribute('tabindex') }
    const observer = new ResizeObserver(measure)
    observer.observe(text)
    return () => observer.disconnect()
  }, [open])

  const accessibleTitle = label ?? (typeof title === 'string' ? title : undefined)
  return (
    <Overlay open={open} zIndex={zIndex} className={cx('uam-dialog-layer', overlayClassName)} onBackdropMouseDown={() => { if (!busy && dismissible) onClose() }}>
      <div
        ref={(element) => { dialogRef.current = element; assignRef(panelRef, element) }}
        id={id}
        tabIndex={-1}
        role={role}
        aria-modal="true"
        aria-label={label}
        aria-labelledby={label ? undefined : titleId}
        aria-describedby={description != null ? descriptionId : undefined}
        aria-busy={busy}
        data-settings-owned-overlay={settingsOwned || undefined}
        className={cx('uam-dialog', `uam-dialog--${size}`, className)}
        style={maxHeight || height ? { ...style, ...(maxHeight ? { '--dialog-max-h': maxHeight } : {}), ...(height ? { '--dialog-h': height } : {}) } as CSSProperties : style}
        onMouseDown={onMouseDown}
      >
        <header className="uam-dialog__header">
          {icon && <span className={cx('uam-dialog__icon', iconClassName)} aria-hidden>{icon}</span>}
          <div className="uam-dialog__heading">
            <h2 id={titleId} className="uam-dialog__title">{title}</h2>
            {description != null && <div ref={descriptionRef} id={descriptionId} className="uam-dialog__description">{description}</div>}
          </div>
          {headerActions}
          {closeButton && <IconButton icon={<X size={16} />} label={closeLabel ?? `Close ${accessibleTitle ?? 'dialog'}`} disabled={busy} onClick={onClose} />}
        </header>
        {children != null && children !== false && children !== '' && <div className={cx('uam-dialog__body', flush && 'uam-dialog__body--flush', bodyPadding === 'compact' && 'uam-dialog__body--compact', bodyGap === 'lg' && 'uam-dialog__body--gap-lg', bodyClassName)}>{children}</div>}
        {actions && <footer className="uam-dialog__footer">{actions}</footer>}
      </div>
    </Overlay>
  )
}
