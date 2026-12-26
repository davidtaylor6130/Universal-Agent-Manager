import { forwardRef, useEffect, useImperativeHandle, useLayoutEffect, useRef, useState } from 'react'
import type { CSSProperties, HTMLAttributes, RefObject } from 'react'
import { createPortal } from 'react-dom'
import { motionAllowed, usePresence } from './Overlay'
import { cx } from './cx'
import './viewport-menu.css'

const VIEWPORT_GAP = 8
export const VIEWPORT_MENU_Z_INDEX = 1100

export interface ViewportMenuAnchor {
  left: number
  right: number
  top: number
  bottom: number
}

export function placeViewportMenu(
  anchor: ViewportMenuAnchor,
  menu: { width: number; height: number },
  viewport: { width: number; height: number },
  side: 'top' | 'right' | 'bottom' | 'left' = 'bottom',
  align: 'start' | 'end' = 'start',
  gap = 4,
) {
  if (side === 'left' || side === 'right') {
    const preferredLeft = side === 'right' ? anchor.right + gap : anchor.left - menu.width - gap
    const alternateLeft = side === 'right' ? anchor.left - menu.width - gap : anchor.right + gap
    const preferredFits = preferredLeft >= VIEWPORT_GAP && preferredLeft + menu.width <= viewport.width - VIEWPORT_GAP
    return {
      left: Math.min(
        Math.max(preferredFits ? preferredLeft : alternateLeft, VIEWPORT_GAP),
        Math.max(VIEWPORT_GAP, viewport.width - menu.width - VIEWPORT_GAP),
      ),
      top: Math.min(
        Math.max(align === 'end' ? anchor.bottom - menu.height : anchor.top, VIEWPORT_GAP),
        Math.max(VIEWPORT_GAP, viewport.height - menu.height - VIEWPORT_GAP),
      ),
    }
  }

  const below = anchor.bottom + gap
  const above = anchor.top - menu.height - gap
  const preferredTop = side === 'bottom' ? below : above
  const alternateTop = side === 'bottom' ? above : below
  const preferredFits = preferredTop >= VIEWPORT_GAP && preferredTop + menu.height <= viewport.height - VIEWPORT_GAP
  const top = Math.min(
    Math.max(preferredFits ? preferredTop : alternateTop, VIEWPORT_GAP),
    Math.max(VIEWPORT_GAP, viewport.height - menu.height - VIEWPORT_GAP),
  )
  const alignedLeft = align === 'end' ? anchor.right - menu.width : anchor.left
  const left = Math.min(
    Math.max(alignedLeft, VIEWPORT_GAP),
    Math.max(VIEWPORT_GAP, viewport.width - menu.width - VIEWPORT_GAP),
  )
  return { left, top }
}

/**
 * Callers unmount menus on close, so the exit plays on an inert copy left at the same place.
 * Skipped under reduced motion and Motion Off, before the menu was ever placed (StrictMode's simulated
 * unmount), and when the caller already ran its own exit (`data-state` other than open).
 */
export function leaveMenuGhost(menu: HTMLElement | null) {
  if (!menu?.isConnected || menu.style.opacity === '0' || (menu.dataset.state && menu.dataset.state !== 'open') || !motionAllowed()) return
  const ghost = menu.cloneNode(true) as HTMLElement
  ghost.dataset.state = 'closed'
  // The copy must not answer id lookups (ARIA references, a reopened picker) or test-id queries.
  for (const node of [ghost, ...ghost.querySelectorAll<HTMLElement>('[id], [data-testid]')]) {
    node.removeAttribute('id')
    node.removeAttribute('data-testid')
  }
  ghost.setAttribute('aria-hidden', 'true')
  ghost.inert = true
  document.body.appendChild(ghost)
  ghost.scrollTop = menu.scrollTop
  const animations = typeof ghost.getAnimations === 'function' ? ghost.getAnimations() : []
  if (animations.length === 0) { ghost.remove(); return }
  void Promise.allSettled(animations.map((animation) => animation.finished)).then(() => ghost.remove())
}

export interface ViewportMenuProps extends HTMLAttributes<HTMLDivElement> {
  anchorRef?: RefObject<HTMLElement>
  point?: { x: number; y: number }
  side?: 'top' | 'right' | 'bottom' | 'left'
  align?: 'start' | 'end'
  gap?: number
  onRequestClose?: () => void
  manageFocus?: boolean
  /**
   * Controlled presence. Pass `open` on a persistently rendered menu so it plays its exit (scale back toward the
   * trigger) before unmounting. Omit it for `cond && <ViewportMenu>`: the parent unmount then plays the inert-copy exit.
   */
  open?: boolean
}

const ViewportMenuPanel = forwardRef<HTMLDivElement, ViewportMenuProps & { closing?: boolean }>(function ViewportMenuPanel({
  anchorRef,
  point,
  side = 'bottom',
  align = 'start',
  gap = 4,
  onRequestClose,
  manageFocus,
  closing,
  className,
  style,
  ...props
}, forwardedRef) {
  const menuRef = useRef<HTMLDivElement>(null)
  const onRequestCloseRef = useRef(onRequestClose)
  onRequestCloseRef.current = onRequestClose
  const anchorRefRef = useRef(anchorRef)
  anchorRefRef.current = anchorRef
  const state = (props as Record<string, unknown>)['data-state'] as string ?? (closing ? 'closed' : 'open')
  const heldFocusRef = useRef(false)
  const atPoint = Boolean(point)
  const [position, setPosition] = useState<{ left: number; top: number } | null>(null)
  useImperativeHandle(forwardedRef, () => menuRef.current as HTMLDivElement)
  // Runs before React detaches the portal, while the menu is still on screen.
  useLayoutEffect(() => {
    const menu = menuRef.current
    return () => {
      // Read here because the focused item is gone before effects clean up. It may be in a submenu that closes with this menu.
      heldFocusRef.current = Boolean(document.activeElement?.closest('[data-viewport-menu]'))
      leaveMenuGhost(menu)
    }
  }, [])

  useLayoutEffect(() => {
    const update = () => {
      const menu = menuRef.current
      const element = anchorRef?.current
      if (!menu || (!point && !element)) return
      const rect = element?.getBoundingClientRect()
      const anchor = point
        ? { left: point.x, right: point.x, top: point.y, bottom: point.y }
        : { left: rect!.left, right: rect!.right, top: rect!.top, bottom: rect!.bottom }
      // Layout size, not getBoundingClientRect: the open animation scales the menu to 0.96, and measuring that smaller
      // box would place a tall menu on its own trigger once it reaches full size. (Without layout, as in jsdom, the
      // client rect stands in.)
      const measured = menu.getBoundingClientRect()
      const size = menu.offsetWidth || menu.offsetHeight ? { width: menu.offsetWidth, height: menu.offsetHeight } : measured
      const next = placeViewportMenu(
        anchor,
        size,
        { width: window.innerWidth, height: window.innerHeight },
        side,
        align,
        gap,
      )
      setPosition((current) => current?.left === next.left && current.top === next.top ? current : next)
    }

    update()
    const resizeObserver = typeof ResizeObserver === 'undefined'
      ? null
      : new ResizeObserver(update)
    if (menuRef.current) resizeObserver?.observe(menuRef.current)
    if (anchorRef?.current) resizeObserver?.observe(anchorRef.current)
    window.addEventListener('resize', update)
    window.addEventListener('scroll', update, true)
    return () => {
      resizeObserver?.disconnect()
      window.removeEventListener('resize', update)
      window.removeEventListener('scroll', update, true)
    }
  }, [align, anchorRef, gap, point?.x, point?.y, side])

  useEffect(() => {
    const menu = menuRef.current
    if (!menu || state !== 'open' || (manageFocus ?? props.role === 'menu') === false) return
    const opener = document.activeElement as HTMLElement | null
    const returnFocus = () => {
      // A right-click menu goes back to what had focus. An anchor may be a plain box that cannot take it.
      const targets = [anchorRefRef.current?.current, opener]
      if (atPoint) targets.reverse()
      targets.find((target) => { if (target !== document.body) target?.focus(); return target && target === document.activeElement })
    }
    const items = () => Array.from(menu.querySelectorAll<HTMLElement>('[role^="menuitem"]:not([disabled])'))
    // Open on the first usable action; unavailable items stay reachable with the arrow keys.
    const initial = items()
    if (!menu.contains(document.activeElement)) (initial.find((item) => item.getAttribute('aria-disabled') !== 'true') ?? initial[0])?.focus()
    const onKeyDown = (event: KeyboardEvent) => {
      if (event.key === 'Escape' && onRequestCloseRef.current) {
        event.preventDefault()
        event.stopPropagation()
        returnFocus()
        onRequestCloseRef.current()
        return
      }
      if (!['ArrowDown', 'ArrowUp', 'Home', 'End'].includes(event.key)) return
      const available = items()
      if (available.length === 0) return
      event.preventDefault()
      const current = Math.max(0, available.indexOf(document.activeElement as HTMLElement))
      const next = event.key === 'Home' ? 0
        : event.key === 'End' ? available.length - 1
          : (current + (event.key === 'ArrowDown' ? 1 : -1) + available.length) % available.length
      available[next]?.focus()
    }
    menu.addEventListener('keydown', onKeyDown)
    return () => {
      menu.removeEventListener('keydown', onKeyDown)
      // Never pulls focus back from where the chosen action put it.
      if (menu.contains(document.activeElement) || (heldFocusRef.current && document.activeElement === document.body)) returnFocus()
    }
  }, [atPoint, manageFocus, props.role, state])

  return createPortal(
    <div
      {...props}
      ref={menuRef}
      data-viewport-menu=""
      data-menu-side={point ? 'point' : side}
      data-menu-align={align}
      data-state={state}
      className={cx('uam-viewport-menu', className)}
      style={{
        ...style,
        position: 'fixed',
        zIndex: VIEWPORT_MENU_Z_INDEX,
        left: position?.left ?? 0,
        top: position?.top ?? 0,
        maxWidth: style?.maxWidth ?? 'calc(100vw - 16px)',
        maxHeight: style?.maxHeight ?? 'calc(100vh - 16px)',
        overflowY: style?.overflowY ?? 'auto',
        // Unseen until placed, but never visibility: hidden, because a browser refuses focus on anything hidden.
        opacity: position ? style?.opacity : 0,
        pointerEvents: position ? style?.pointerEvents : 'none',
      } as CSSProperties}
    />,
    document.body,
  )
})

export const ViewportMenu = forwardRef<HTMLDivElement, ViewportMenuProps>(function ViewportMenu({ open = true, ...props }, forwardedRef) {
  const { mounted, closing } = usePresence(open, 120)
  // Keep the last open props on screen while the exit plays.
  const lastProps = useRef(props)
  if (open) lastProps.current = props
  if (!mounted) return null
  return <ViewportMenuPanel ref={forwardedRef} {...(open ? props : lastProps.current)} closing={closing} />
})
