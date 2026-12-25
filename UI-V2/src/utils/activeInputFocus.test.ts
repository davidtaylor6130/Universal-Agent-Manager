import { afterEach, describe, expect, it, vi } from 'vitest'
import { focusActiveInput, FOCUS_ACTIVE_INPUT_EVENT } from './activeInputFocus'
import { inputValue } from '../test/composerInput'

afterEach(() => document.body.replaceChildren())
describe('active input focus', () => {
  // The composer input itself returns a programmatic focus to its last caret (ComposerRichInput.test.tsx).
  it('focuses only the active composer and preserves its draft', () => {
    document.body.innerHTML = '<div class="uam-chat-pane" data-focused="false"><div class="uam-composer-input" contenteditable="true" tabindex="0">Inactive</div></div><div class="uam-chat-pane" data-focused="true"><div class="uam-composer-input" contenteditable="true" tabindex="0">Active draft</div></div>'
    const inputs = document.querySelectorAll<HTMLElement>('.uam-composer-input')
    expect(focusActiveInput()).toBe(true)
    expect(document.activeElement).toBe(inputs[1])
    expect(inputValue(inputs[1])).toBe('Active draft')
  })
  it('refuses modal, disabled, read-only, hidden and ambiguous panes without falling back', () => {
    document.body.innerHTML = '<button>Owner</button><div class="uam-chat-pane" data-focused="true"><div class="uam-composer-input" contenteditable="true" tabindex="0"></div></div>'
    const owner = document.querySelector('button')!
    const pane = document.querySelector<HTMLElement>('.uam-chat-pane')!
    const input = pane.querySelector<HTMLElement>('.uam-composer-input')!
    owner.focus()
    input.setAttribute('contenteditable', 'false'); input.setAttribute('aria-disabled', 'true')
    expect(focusActiveInput()).toBe(false)
    input.removeAttribute('aria-disabled'); input.setAttribute('aria-readonly', 'true')
    expect(focusActiveInput()).toBe(false)
    input.removeAttribute('aria-readonly'); input.setAttribute('contenteditable', 'true'); pane.hidden = true
    expect(focusActiveInput()).toBe(false)
    pane.hidden = false; pane.style.display = 'none'
    expect(focusActiveInput()).toBe(false)
    pane.style.display = ''; pane.style.visibility = 'collapse'
    expect(focusActiveInput()).toBe(false)
    pane.style.visibility = ''
    pane.style.display = ''; owner.setAttribute('aria-modal', 'true')
    expect(focusActiveInput()).toBe(false)
    owner.setAttribute('data-state', 'closed')
    expect(focusActiveInput()).toBe(true)
    owner.removeAttribute('data-state'); owner.hidden = true
    expect(focusActiveInput()).toBe(true)
    owner.hidden = false; owner.removeAttribute('aria-modal'); document.body.appendChild(pane.cloneNode(true))
    owner.focus()
    expect(focusActiveInput()).toBe(false)
    expect(document.activeElement).toBe(owner)
  })
  it('addresses a non-bubbling request only to the active terminal and requires a live acknowledgment', () => {
    document.body.innerHTML = '<div class="uam-chat-pane" data-focused="false"><div data-uam-terminal></div></div><div class="uam-chat-pane" data-focused="true"><div data-uam-terminal></div></div>'
    const nodes = document.querySelectorAll('[data-uam-terminal]')
    const inactive = vi.fn()
    const parent = vi.fn()
    nodes[0].addEventListener(FOCUS_ACTIVE_INPUT_EVENT, inactive)
    document.body.addEventListener(FOCUS_ACTIVE_INPUT_EVENT, parent)
    expect(focusActiveInput()).toBe(false)
    const active = vi.fn((event: Event) => event.preventDefault())
    nodes[1].addEventListener(FOCUS_ACTIVE_INPUT_EVENT, active)
    expect(focusActiveInput()).toBe(true)
    expect(active).toHaveBeenCalledOnce()
    expect(inactive).not.toHaveBeenCalled()
    expect(parent).not.toHaveBeenCalled()
    document.body.removeEventListener(FOCUS_ACTIVE_INPUT_EVENT, parent)
  })
})
