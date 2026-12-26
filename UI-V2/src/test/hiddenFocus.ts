import { vi } from 'vitest'

/** Browsers refuse focus on an element that computes to visibility: hidden; jsdom accepts it. Restore with vi.restoreAllMocks(). */
export function refuseHiddenFocus() {
  const focus = HTMLElement.prototype.focus
  return vi.spyOn(HTMLElement.prototype, 'focus').mockImplementation(function (this: HTMLElement, options?: FocusOptions) {
    if (getComputedStyle(this).visibility !== 'hidden') focus.call(this, options)
  })
}
