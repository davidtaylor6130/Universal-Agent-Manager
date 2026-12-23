import { getTopmostModal } from './modalFocus'

export const FOCUS_ACTIVE_INPUT_EVENT = 'uam-focus-active-input'
/** Sent when a chat's message box appears, hides or changes height, so notices can keep clear of it. */
export const COMPOSER_DOCK_RESIZE_EVENT = 'uam-composer-dock-resize'

/** Focus only an existing input in the currently focused visible chat pane. */
export function focusActiveInput(doc: Document = document): boolean {
  if (getTopmostModal(doc)) return false
  const panes = Array.from(doc.querySelectorAll<HTMLElement>('.uam-chat-pane[data-focused="true"]')).filter((pane) => {
    for (let element: HTMLElement | null = pane; element; element = element.parentElement) {
      if (element.matches('[hidden], [inert], [aria-hidden="true"]')) return false
      const style = doc.defaultView?.getComputedStyle(element)
      if (style?.display === 'none' || style?.visibility === 'hidden' || style?.visibility === 'collapse') return false
    }
    return true
  })
  if (panes.length !== 1) return false
  const composer = panes[0].querySelector<HTMLElement>('.uam-composer-input')
  if (composer) {
    // Disabled and read-only composer inputs are not contenteditable.
    if (composer.getAttribute('contenteditable') !== 'true') return false
    composer.focus()
    return doc.activeElement === composer
  }
  const terminal = panes[0].querySelector<HTMLElement>('[data-uam-terminal]')
  if (!terminal) return false
  return !terminal.dispatchEvent(new Event(FOCUS_ACTIVE_INPUT_EVENT, { cancelable: true }))
}
