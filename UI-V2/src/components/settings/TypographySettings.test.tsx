import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { TypographySettings } from './TypographySettings'
import { applyTypography, DEFAULT_TYPOGRAPHY, normalizeTypography, useTypographyStore } from '../../store/typographyStore'

vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} })

;(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

const stored = new Map<string, string>()
const originalStorage = Object.getOwnPropertyDescriptor(window, 'localStorage')
beforeEach(() => {
  stored.clear()
  Object.defineProperty(window, 'localStorage', { configurable: true, value: {
    getItem: (key: string) => stored.get(key) ?? null,
    setItem: (key: string, value: string) => stored.set(key, value),
    removeItem: (key: string) => stored.delete(key),
  } })
})

afterEach(() => {
  useTypographyStore.getState().reset()
  document.documentElement.removeAttribute('style')
  if (originalStorage) Object.defineProperty(window, 'localStorage', originalStorage)
  vi.restoreAllMocks()
})

describe('Typography preferences', () => {
  it('rejects invalid persisted fonts and bounds sizes without accepting nonnumeric data', () => {
    expect(normalizeTypography(null)).toEqual(DEFAULT_TYPOGRAPHY)
    expect(normalizeTypography({ interfaceFont: '__proto__', codeFont: 'url(evil)', interfaceSize: 99, promptSize: '18', codeSize: NaN, terminalSize: -20 }))
      .toMatchObject({ interfaceFont: 'system', codeFont: 'jetbrains', interfaceSize: 20, promptSize: 13, codeSize: 12, terminalSize: 8 })
  })

  it('keeps usable preferences when browser storage is blocked', () => {
    const logged = vi.spyOn(console, 'error').mockImplementation(() => {})
    Object.defineProperty(window, 'localStorage', { configurable: true, get: () => { throw new Error('Storage blocked') } })
    expect(() => useTypographyStore.getState().update({ promptSize: 18 })).not.toThrow()
    expect(useTypographyStore.getState().preferences.promptSize).toBe(18)
    expect(logged).toHaveBeenCalled()
  })

  it('applies separate interface, prompt and code settings and restores default sizes', () => {
    const preferences = normalizeTypography({ ...DEFAULT_TYPOGRAPHY, interfaceSize: 20, promptSize: 18, codeFont: 'consolas', codeSize: 16 })
    applyTypography(preferences)
    const style = document.documentElement.style
    expect(style.getPropertyValue('--fs-base')).toBe('20px')
    expect(style.getPropertyValue('--fs-prompt')).toBe('18px')
    expect(style.getPropertyValue('--font-mono')).toContain('Consolas')
    expect(style.getPropertyValue('--fs-code')).toBe('16px')
    applyTypography(DEFAULT_TYPOGRAPHY)
    expect(style.getPropertyValue('--fs-base')).toBe('13px')
  })

  it('previews edits, then persists, discards or resets them on request', () => {
    const host = document.createElement('div')
    document.body.append(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<TypographySettings />))
      const font = host.querySelector<HTMLButtonElement>('[aria-label="CLI fallback terminal font"]')!
      act(() => font.click())
      const option = Array.from(document.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((item) => item.textContent?.includes('Consolas'))!
      act(() => option.click())
      const input = host.querySelector<HTMLInputElement>('[aria-label="Message input font size"]')!
      act(() => {
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, '18')
        input.dispatchEvent(new Event('input', { bubbles: true }))
        input.focus()
        input.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true }))
      })
      const press = (label: string) => act(() => Array.from(host.querySelectorAll('button')).find((button) => button.textContent === label)!.click())
      const shown = () => document.documentElement.style.getPropertyValue('--fs-prompt')
      expect(useTypographyStore.getState().preferences).toEqual(DEFAULT_TYPOGRAPHY)
      expect(shown()).toBe('18px')
      press('Discard')
      expect(input.value).toBe('13')
      expect(shown()).toBe('13px')
      act(() => {
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, '18')
        input.dispatchEvent(new Event('input', { bubbles: true }))
        input.focus()
        input.blur()
      })
      act(() => font.click())
      act(() => Array.from(document.querySelectorAll<HTMLButtonElement>('[role="option"]')).find((item) => item.textContent?.includes('Consolas'))!.click())
      press('Save typography')
      expect(useTypographyStore.getState().preferences).toMatchObject({ terminalFont: 'consolas', promptSize: 18 })
      expect(JSON.parse(window.localStorage.getItem('uam-typography-v1')!).state.preferences).toMatchObject({ terminalFont: 'consolas', promptSize: 18 })
      press('Reset typography')
      expect(input.value).toBe('13')
      expect(useTypographyStore.getState().preferences.promptSize).toBe(18)
      press('Save typography')
      expect(useTypographyStore.getState().preferences).toEqual(DEFAULT_TYPOGRAPHY)
      expect(font.textContent).toContain('JetBrains')
    } finally {
      act(() => root.unmount())
      host.remove()
    }
  })
})
