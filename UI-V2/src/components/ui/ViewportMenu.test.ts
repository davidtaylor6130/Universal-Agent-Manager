import { readFileSync, readdirSync } from 'node:fs'
import { join } from 'node:path'
import { act, createElement } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { refuseHiddenFocus } from '../../test/hiddenFocus'
import { placeViewportMenu, VIEWPORT_MENU_Z_INDEX, ViewportMenu } from './ViewportMenu'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

afterEach(() => {
  vi.restoreAllMocks()
  vi.unstubAllGlobals()
})

describe('placeViewportMenu', () => {
  it('keeps viewport menus above application dialogs', () => {
    expect(VIEWPORT_MENU_Z_INDEX).toBeGreaterThan(1000)
  })

  it('flips above a bottom-edge anchor and clamps both horizontal edges', () => {
    expect(placeViewportMenu(
      { left: 290, right: 290, top: 190, bottom: 190 },
      { width: 120, height: 100 },
      { width: 320, height: 200 },
    )).toEqual({ left: 192, top: 86 })

    expect(placeViewportMenu(
      { left: -20, right: -20, top: 20, bottom: 20 },
      { width: 120, height: 100 },
      { width: 320, height: 200 },
    ).left).toBe(8)
  })

  it('opens beside an anchor and flips at the right edge', () => {
    expect(placeViewportMenu(
      { left: 280, right: 300, top: 40, bottom: 70 },
      { width: 120, height: 80 },
      { width: 320, height: 200 },
      'right',
    )).toEqual({ left: 156, top: 40 })
  })

  it('repositions when the menu or anchor size changes', () => {
    let resizeCallback: ResizeObserverCallback | undefined
    const observe = vi.fn()
    const disconnect = vi.fn()
    vi.stubGlobal('ResizeObserver', class {
      constructor(callback: ResizeObserverCallback) {
        resizeCallback = callback
      }
      observe = observe
      unobserve() {}
      disconnect = disconnect
    })

    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const anchorRef = { current: document.createElement('button') }
    document.body.appendChild(anchorRef.current)
    let anchorTop = 300
    let menuHeight = 120
    vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockImplementation(function () {
      if (this === anchorRef.current) {
        return { left: 100, right: 180, top: anchorTop, bottom: anchorTop + 30, width: 80, height: 30, x: 100, y: anchorTop, toJSON: () => ({}) }
      }
      if ((this as HTMLElement).hasAttribute('data-viewport-menu')) {
        return { left: 0, right: 160, top: 0, bottom: menuHeight, width: 160, height: menuHeight, x: 0, y: 0, toJSON: () => ({}) }
      }
      return { left: 0, right: 0, top: 0, bottom: 0, width: 0, height: 0, x: 0, y: 0, toJSON: () => ({}) }
    })

    act(() => root.render(createElement(
      ViewportMenu,
      { anchorRef, side: 'top', manageFocus: false },
      createElement('div', null, 'Commands'),
    )))

    const menu = document.body.querySelector('[data-viewport-menu]') as HTMLElement
    expect(menu.style.top).toBe('176px')
    expect(observe).toHaveBeenCalledWith(menu)
    expect(observe).toHaveBeenCalledWith(anchorRef.current)

    menuHeight = 40
    act(() => resizeCallback?.([], {} as ResizeObserver))
    expect(menu.style.top).toBe('256px')

    anchorTop = 280
    act(() => resizeCallback?.([], {} as ResizeObserver))
    expect(menu.style.top).toBe('236px')

    act(() => root.unmount())
    expect(disconnect).toHaveBeenCalledTimes(1)
    anchorRef.current.remove()
    host.remove()
  })

  it('manages focus and Escape dismissal for menu popups', () => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const anchorRef = { current: document.createElement('button') }
    anchorRef.current.textContent = 'Open'
    document.body.appendChild(anchorRef.current)
    anchorRef.current.focus()
    const onRequestClose = vi.fn()

    act(() => root.render(createElement(
      ViewportMenu,
      { anchorRef, role: 'menu', onRequestClose },
      createElement('button', { role: 'menuitem' }, 'First'),
      createElement('button', { role: 'menuitem' }, 'Second'),
    )))

    expect(document.activeElement?.textContent).toBe('First')
    act(() => document.activeElement?.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
    expect(document.activeElement?.textContent).toBe('Second')
    act(() => document.activeElement?.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })))
    expect(onRequestClose).toHaveBeenCalledTimes(1)
    expect(document.activeElement).toBe(anchorRef.current)

    act(() => root.unmount())
    anchorRef.current.remove()
    host.remove()
  })
})

describe('ViewportMenu keyboard', () => {
  const setUp = () => {
    refuseHiddenFocus()
    const host = document.createElement('div')
    host.innerHTML = '<span><button>Open</button></span><input><div></div>'
    document.body.appendChild(host)
    const trigger = host.querySelector('button')!
    trigger.focus()
    const root = createRoot(host.querySelector('div')!)
    // An inline anchor object is new on every render, as Settings passes it.
    const render = (menu: Record<string, unknown> | null) => act(() => root.render(menu && createElement(ViewportMenu, { role: 'menu', ...menu },
      createElement('button', { role: 'menuitem' }, 'First'), createElement('button', { role: 'menuitem' }, 'Second'))))
    return { host, trigger, render, press: (key: string) => act(() => { document.activeElement!.dispatchEvent(new KeyboardEvent('keydown', { key, bubbles: true })) }), done: () => { act(() => root.unmount()); host.remove() } }
  }

  it.each(['on', 'off'])('takes the keyboard as it opens and gives it back when it closes, with motion %s', (motion) => {
    if (motion === 'off') document.documentElement.setAttribute('data-motion', 'off')
    const { trigger, render, press, done } = setUp()
    try {
      render({ anchorRef: { current: trigger } })
      expect(document.activeElement?.textContent).toBe('First')
      press('ArrowDown')
      render({ anchorRef: { current: trigger } })
      expect(document.activeElement?.textContent).toBe('Second')
      render(null)
      expect(document.activeElement).toBe(trigger)
    } finally { done(); document.documentElement.removeAttribute('data-motion') }
  })

  it('returns to the control that opened it when it has no anchor or a box that cannot take focus', () => {
    const { host, trigger, render, press, done } = setUp()
    try {
      const onRequestClose = vi.fn()
      // The sidebar passes a row's Actions button too; a right-click still returns to the row.
      render({ point: { x: 10, y: 10 }, anchorRef: { current: host.querySelector('input') }, onRequestClose })
      press('Escape')
      expect(onRequestClose).toHaveBeenCalledTimes(1)
      expect(document.activeElement).toBe(trigger)
      render(null)
      render({ anchorRef: { current: host.querySelector('span') } })
      expect(document.activeElement?.textContent).toBe('First')
      render(null)
      expect(document.activeElement).toBe(trigger)
    } finally { done() }
  })

  it('is told how to close by every action menu, so its Escape reaches nothing behind it', () => {
    const files = readdirSync('src/components', { recursive: true, encoding: 'utf8' }).filter((file) => file.endsWith('.tsx') && !file.endsWith('.test.tsx'))
    const menus = files.flatMap((file) => [...readFileSync(join('src/components', file), 'utf8').matchAll(/<ViewportMenu\b(.*?[^=]>)\n/gs)].map(([, props]) => ({ file, props })))
      .filter(({ props }) => props.includes('role="menu"') && !props.includes('manageFocus={false}'))
    expect(menus.length).toBeGreaterThan(8)
    expect(menus.filter(({ props }) => !props.includes('onRequestClose')).map(({ file }) => file)).toEqual([])
  })

  it('leaves the keyboard where the chosen action put it, and takes it again when reopened while closing', () => {
    const { host, trigger, render, done } = setUp()
    try {
      render({ anchorRef: { current: trigger }, 'data-state': 'open' })
      host.querySelector('input')!.focus()
      render({ anchorRef: { current: trigger }, 'data-state': 'closed' })
      expect(document.activeElement).toBe(host.querySelector('input'))
      render({ anchorRef: { current: trigger }, 'data-state': 'open' })
      expect(document.activeElement?.textContent).toBe('First')
    } finally { done() }
  })
})

describe('ViewportMenu exit motion', () => {
  const stubReducedMotion = (reduce: boolean) => vi.stubGlobal('matchMedia', (query: string) => ({ matches: reduce && query.includes('reduce'), media: query, addEventListener() {}, removeEventListener() {} }))
  const openThenClose = (extra: Record<string, unknown> = {}) => {
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    act(() => root.render(createElement(ViewportMenu, { point: { x: 10, y: 10 }, role: 'menu', 'aria-label': 'Row actions', id: 'row-menu', ...extra },
      createElement('div', { id: 'row-option', 'data-testid': 'row-option', role: 'menuitem' }, 'Rename'))))
    act(() => root.unmount())
    host.remove()
    return document.querySelector<HTMLElement>('[data-viewport-menu][data-state="closed"]')
  }

  afterEach(() => {
    document.documentElement.removeAttribute('data-motion')
    document.querySelectorAll('[data-viewport-menu]').forEach((node) => node.remove())
  })

  it('leaves an inert copy that is removed once its exit animation finishes', async () => {
    stubReducedMotion(false)
    let finish = () => {}
    const finished = new Promise<void>((resolve) => { finish = resolve })
    const getAnimations = vi.fn(() => [{ finished }] as unknown as Animation[])
    Object.defineProperty(HTMLElement.prototype, 'getAnimations', { configurable: true, value: getAnimations })
    try {
      const ghost = openThenClose()
      expect(ghost).toBeTruthy()
      expect(ghost?.getAttribute('aria-hidden')).toBe('true')
      expect(ghost?.inert).toBe(true)
      expect(ghost?.getAttribute('aria-label')).toBe('Row actions')
      expect(ghost?.textContent).toBe('Rename')
      expect(ghost?.querySelector('[id], [data-testid]')).toBeNull()
      expect(ghost?.id).toBe('')
      finish()
      await act(async () => { await finished; await Promise.resolve() })
      expect(ghost?.isConnected).toBe(false)
    } finally {
      delete (HTMLElement.prototype as Partial<HTMLElement>).getAnimations
    }
  })

  it('leaves no copy when the caller already played its own exit', () => {
    stubReducedMotion(false)
    Object.defineProperty(HTMLElement.prototype, 'getAnimations', { configurable: true, value: () => [{ finished: new Promise(() => {}) }] })
    try {
      expect(openThenClose({ 'data-state': 'closing' })).toBeNull()
    } finally {
      delete (HTMLElement.prototype as Partial<HTMLElement>).getAnimations
    }
  })

  it('closes immediately under reduced motion', () => {
    stubReducedMotion(true)
    Object.defineProperty(HTMLElement.prototype, 'getAnimations', { configurable: true, value: () => [{ finished: new Promise(() => {}) }] })
    try {
      expect(openThenClose()).toBeNull()
    } finally {
      delete (HTMLElement.prototype as Partial<HTMLElement>).getAnimations
    }
  })

  it('closes immediately when Appearance motion is Off', () => {
    stubReducedMotion(false)
    document.documentElement.setAttribute('data-motion', 'off')
    Object.defineProperty(HTMLElement.prototype, 'getAnimations', { configurable: true, value: () => [{ finished: new Promise(() => {}) }] })
    try {
      expect(openThenClose()).toBeNull()
    } finally {
      delete (HTMLElement.prototype as Partial<HTMLElement>).getAnimations
    }
  })

  it('stays mounted through a controlled close, then unmounts after the exit length', () => {
    stubReducedMotion(false)
    vi.useFakeTimers()
    const host = document.createElement('div')
    document.body.appendChild(host)
    const root = createRoot(host)
    const render = (open: boolean) => act(() => root.render(createElement(
      ViewportMenu,
      { open, point: { x: 10, y: 10 }, role: 'menu' },
      createElement('div', null, 'Rename'),
    )))
    render(true)
    expect(document.querySelector('[data-viewport-menu]')?.getAttribute('data-state')).toBe('open')
    render(false)
    expect(document.querySelector('[data-viewport-menu]')?.getAttribute('data-state')).toBe('closed')
    act(() => { vi.advanceTimersByTime(119) })
    expect(document.querySelector('[data-viewport-menu]')).not.toBeNull()
    act(() => { vi.advanceTimersByTime(1) })
    expect(document.querySelector('[data-viewport-menu]')).toBeNull()
    act(() => root.unmount())
    host.remove()
    vi.useRealTimers()
  })
})
