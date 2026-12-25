import { getTopmostModal } from './modalFocus'

export const FOCUS_ACTIVE_INPUT_EVENT = 'uam-focus-active-input'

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

let pendingChatInput: { chatId: string; from: Element | null } | null = null

/**
 * Focuses a chat's input once its pane is on screen: now, or after the MainPanel commit that shows it.
 * `from` is what had focus when the user asked; focus they have moved elsewhere since then stays there.
 */
export function requestChatInputFocus(chatId: string, from: Element | null, activeChatId: string | null) {
  pendingChatInput = { chatId, from }
  settleChatInputFocus(activeChatId)
}

/** Completes the waiting request, or drops it when the user is in another chat, a dialog or another control. */
export function settleChatInputFocus(activeChatId: string | null) {
  if (!pendingChatInput) return
  const { chatId, from } = pendingChatInput
  const focused = document.activeElement
  if (activeChatId !== chatId || getTopmostModal() || (focused && focused !== document.body && focused !== from)) { pendingChatInput = null; return }
  // The pane can still show the previous chat until its next commit.
  if (!Array.from(document.querySelectorAll<HTMLElement>('.uam-chat-pane[data-focused="true"] [data-pane-content]')).some((pane) => pane.dataset.paneContent === chatId)) return
  pendingChatInput = null
  focusActiveInput()
}
