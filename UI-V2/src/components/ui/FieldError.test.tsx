import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { describe, expect, it } from 'vitest'
import { FieldError } from './FieldError'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

function render(node: React.ReactNode) {
  const host = document.createElement('div')
  document.body.append(host)
  const root = createRoot(host)
  act(() => root.render(node))
  return { host, done: () => { act(() => root.unmount()); host.remove() } }
}

describe('FieldError', () => {
  it('announces the message as an alert with a decorative circle alert, never an X', () => {
    const view = render(<><input aria-describedby="name-error" /><FieldError id="name-error">Name is required.</FieldError></>)
    try {
      const alert = view.host.querySelector('[role="alert"]')!
      expect(alert.id).toBe('name-error')
      expect(alert.classList.contains('uam-field-error')).toBe(true)
      expect(alert.textContent).toBe('Name is required.')
      const icon = alert.querySelector('svg')!
      expect(icon.getAttribute('aria-hidden')).toBe('true')
      expect(icon.getAttribute('class')).toContain('lucide-circle-alert')
    } finally { view.done() }
  })

  it('renders nothing without a message, so callers can pass the error state directly', () => {
    for (const empty of [undefined, '', false]) {
      const view = render(<FieldError>{empty}</FieldError>)
      try { expect(view.host.querySelector('[role="alert"]')).toBeNull() } finally { view.done() }
    }
  })

  it('passes layout classes and attributes through', () => {
    const view = render(<FieldError className="mr-auto" data-state="open">Pick a folder.</FieldError>)
    try {
      const alert = view.host.querySelector<HTMLElement>('[role="alert"]')!
      expect(alert.className).toContain('mr-auto')
      expect(alert.dataset.state).toBe('open')
    } finally { view.done() }
  })
})
