import { readFileSync } from 'node:fs'
import { act, createElement } from 'react'
import { createRoot } from 'react-dom/client'
import { describe, expect, it } from 'vitest'
import { Dialog, SettingsScopeContext } from '.'
import { Switch } from './Switch'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

// Only the switch rules: jsdom's CSS parser does not need the rest of the sheet.
const switchCss = readFileSync('src/index.css', 'utf8').split('\n').filter((line) => /^(\.uam-settings-scope )?\.uam-switch/.test(line)).join('\n')

// Fresh render per state: jsdom does not recompute styles when only the checked property changes.
function renderSwitch(checked: boolean, scope: string | null = 'uam-settings-scope') {
  const style = document.createElement('style')
  style.textContent = switchCss
  document.head.appendChild(style)
  const host = document.createElement('div')
  if (scope) host.className = scope
  document.body.appendChild(host)
  const root = createRoot(host)
  act(() => root.render(createElement(Switch, { label: 'Enable Git', defaultChecked: checked })))
  const icon = (name: string) => getComputedStyle(host.querySelector(`.uam-switch__thumb .uam-switch__icon--${name}`)!)
  const thumb = getComputedStyle(host.querySelector('.uam-switch__thumb')!)
  return { host, shown: [icon('on').opacity, icon('off').opacity], displayed: [icon('on').display, icon('off').display], thumb: thumb.getPropertyValue('background'), cleanup: () => { act(() => root.unmount()); host.remove(); style.remove() } }
}

describe('Switch', () => {
  it('keeps checkbox semantics with the label and a hidden track', () => {
    const { host, cleanup } = renderSwitch(false)
    const input = host.querySelector('input')!
    expect(input.type).toBe('checkbox')
    expect(input.getAttribute('aria-label')).toBe('Enable Git')
    expect(host.querySelector('.uam-switch__track')!.getAttribute('aria-hidden')).toBe('true')
    cleanup()
  })

  it('shows a red X in the thumb when off and a green tick when on inside Settings', () => {
    const off = renderSwitch(false)
    expect(off.shown).toEqual(['0', '1'])
    expect(off.displayed).toEqual(['block', 'block'])
    off.cleanup()
    const on = renderSwitch(true)
    expect(on.shown).toEqual(['1', '0'])
    on.cleanup()
  })

  it('shows the tick/X in a portaled settings popover that carries the settings scope', () => {
    const on = renderSwitch(true, 'uam-prov-pop uam-settings-scope')
    expect(on.displayed).toEqual(['block', 'block'])
    expect(on.shown).toEqual(['1', '0'])
    on.cleanup()
  })

  it('gives every dialog opened from a Settings page the settings scope, and no other dialog', () => {
    const host = document.createElement('div'); document.body.append(host); const root = createRoot(host)
    const layer = () => document.querySelector('.uam-overlay')!.classList.contains('uam-settings-scope')
    act(() => root.render(<SettingsScopeContext.Provider value={true}><Dialog title="New schedule" onClose={() => {}} /></SettingsScopeContext.Provider>))
    expect(layer()).toBe(true)
    act(() => root.render(<Dialog title="New chat" onClose={() => {}} />))
    expect(layer()).toBe(false)
    act(() => root.unmount()); host.remove()
  })

  // Settings rules never change the composer or other non-settings switches (David, 2026-11-02).
  it('keeps the plain black-and-white thumb with no icons outside Settings', () => {
    const off = renderSwitch(false, null)
    expect(off.displayed).toEqual(['none', 'none'])
    expect(off.thumb).toBe('var(--text-3)')
    off.cleanup()
    const on = renderSwitch(true, null)
    expect(on.displayed).toEqual(['none', 'none'])
    expect(on.thumb).toBe('var(--bg)')
    on.cleanup()
  })
})
