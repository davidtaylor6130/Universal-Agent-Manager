import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { expect, it, vi } from 'vitest'
import { ChoiceList } from './ChoiceList'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true

it('names each option, describes it and reports a new choice', () => {
  const host = document.body.appendChild(document.createElement('div'))
  const root = createRoot(host)
  const onChange = vi.fn()
  act(() => root.render(<ChoiceList label="Level" value="" onChange={onChange} options={[{ value: 'ask', label: 'Ask', description: 'You decide.' }, { value: 'auto', label: 'Automatic' }]} />))
  const [ask, auto] = Array.from(host.querySelectorAll<HTMLInputElement>('input'))
  const text = (id: string | null) => document.getElementById(id!)?.textContent
  expect(host.querySelector('[role="radiogroup"]')?.getAttribute('aria-label')).toBe('Level')
  expect(ask.getAttribute('aria-label')).toBe('Ask')
  expect(text(ask.getAttribute('aria-describedby'))).toBe('You decide.')
  expect(auto.hasAttribute('aria-describedby')).toBe(false)
  expect([ask.checked, auto.checked]).toEqual([false, false])
  act(() => auto.click())
  expect(onChange).toHaveBeenCalledWith('auto')
  act(() => root.unmount())
  host.remove()
})
