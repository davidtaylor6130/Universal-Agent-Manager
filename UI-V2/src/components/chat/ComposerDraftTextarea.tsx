import { memo, type ChangeEvent, type ClipboardEvent, type FocusEvent, type KeyboardEvent, type MutableRefObject, type RefObject, type SyntheticEvent } from 'react'
import { useComposerDraftText, type ComposerDraftStore } from './composerDraftStore'

export type ComposerDraftTextareaHandlers = {
  onChange: (event: ChangeEvent<HTMLTextAreaElement>) => void
  onSelect: (event: SyntheticEvent<HTMLTextAreaElement>) => void
  onKeyDown: (event: KeyboardEvent<HTMLTextAreaElement>) => void
  onBlur: (event: FocusEvent<HTMLTextAreaElement>) => void
  onPaste: (event: ClipboardEvent<HTMLTextAreaElement>) => void
}

type Props = {
  draftStore: ComposerDraftStore
  /** The message being edited in place; it replaces the draft while set. */
  editingText: string | null
  textareaRef: RefObject<HTMLTextAreaElement>
  /** The owner rewrites this ref each render, so handlers see its latest state while these props stay equal. */
  handlersRef: MutableRefObject<ComposerDraftTextareaHandlers>
  ariaLabel?: string
  placeholder: string
  disabled: boolean
  ariaDescribedBy?: string
  ariaExpanded: boolean
  ariaControls?: string
  ariaActiveDescendant?: string
}

/**
 * The composer input is the only component a draft keystroke re-renders (#1025), and with equal props
 * a streamed transcript update re-renders ChatView without re-rendering it.
 */
export const ComposerDraftTextarea = memo(function ComposerDraftTextarea({ draftStore, editingText, textareaRef, handlersRef, ariaLabel,
  placeholder, disabled, ariaDescribedBy, ariaExpanded, ariaControls, ariaActiveDescendant }: Props) {
  const draft = useComposerDraftText(draftStore)
  return <textarea
    ref={textareaRef}
    value={editingText ?? draft}
    aria-label={ariaLabel}
    onChange={(event) => handlersRef.current.onChange(event)}
    onSelect={(event) => handlersRef.current.onSelect(event)}
    onKeyDown={(event) => handlersRef.current.onKeyDown(event)}
    onBlur={(event) => handlersRef.current.onBlur(event)}
    onPaste={(event) => handlersRef.current.onPaste(event)}
    rows={1}
    placeholder={placeholder}
    disabled={disabled}
    aria-describedby={ariaDescribedBy}
    aria-haspopup="listbox"
    aria-expanded={ariaExpanded}
    aria-controls={ariaControls}
    aria-activedescendant={ariaActiveDescendant}
    aria-autocomplete="list"
    className="uam-composer-textarea w-full resize-none text-sm"
  />
})
