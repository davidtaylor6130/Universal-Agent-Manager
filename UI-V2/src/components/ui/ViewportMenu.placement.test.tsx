import { act, createRef } from 'react'
import { createRoot } from 'react-dom/client'
import { describe, expect, it, vi } from 'vitest'
import { ViewportMenu } from './ViewportMenu'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

describe('ViewportMenu placement', () => {
  it('places a menu above its trigger by its layout height, not the smaller box its open animation scales it to', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const anchor = document.createElement('button')
    document.body.appendChild(anchor)
    vi.spyOn(anchor, 'getBoundingClientRect').mockReturnValue({ top: 700, bottom: 716, left: 300, right: 390, width: 90, height: 16, x: 300, y: 700, toJSON: () => ({}) } as DOMRect)
    // Mid-animation the menu measures 96% of its 400 px layout height.
    vi.spyOn(HTMLElement.prototype, 'offsetHeight', 'get').mockReturnValue(400)
    vi.spyOn(HTMLElement.prototype, 'offsetWidth', 'get').mockReturnValue(280)
    vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockReturnValue({ top: 0, bottom: 384, left: 0, right: 269, width: 269, height: 384, x: 0, y: 0, toJSON: () => ({}) } as DOMRect)
    const anchorRef = createRef<HTMLButtonElement>() as { current: HTMLButtonElement | null }
    anchorRef.current = anchor
    const root = createRoot(host)
    try {
      act(() => root.render(<ViewportMenu anchorRef={anchorRef as never} side="top" gap={6} role="dialog">menu</ViewportMenu>))
      const menu = document.body.querySelector<HTMLElement>('[data-viewport-menu]')!
      // 700 - 400 - 6: its full-size bottom stays 6 px above the trigger.
      expect(menu.style.top).toBe('294px')
    } finally { act(() => root.unmount()); host.remove(); anchor.remove(); vi.restoreAllMocks() }
  })
})
