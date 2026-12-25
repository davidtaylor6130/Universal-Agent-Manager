import { useEffect, useRef } from 'react'
import type { ReactNode } from 'react'
import { TriangleAlert } from 'lucide-react'
import { Button } from './Button'
import { Dialog } from './Dialog'
import { FieldError } from './FieldError'

export interface ConfirmDialogProps {
  open: boolean
  title: string
  children: ReactNode
  confirmLabel: string
  onConfirm: () => void
  onCancel: () => void
  /** Answers Escape and backdrop clicks when the cancel button is itself a choice; defaults to onCancel. */
  onDismiss?: () => void
  /** Accessible name; defaults to the title. */
  label?: string
  tone?: 'danger' | 'primary' | 'neutral'
  busy?: boolean
  /** The action goes on without the dialog: while busy, Cancel reads Close and it, Escape and backdrop clicks close the dialog. */
  background?: boolean
  error?: ReactNode
  /** Defaults to Cancel. */
  cancelLabel?: string
  /** Optional middle action between cancel and confirm. */
  secondaryAction?: { label: string; onClick: () => void }
  /** False keeps Escape and backdrop clicks from cancelling, for choices that must be made explicitly. */
  dismissible?: boolean
  /** Blocks the confirm action while a reason shown in children (or error) prevents it. */
  confirmDisabled?: boolean
  /** Marks the dialog so the Settings modal's keyboard owner lets it handle Escape and Tab. */
  settingsOwned?: boolean
  /** Focus target on close when nothing usable was focused at open (e.g. a menu item that has since closed). */
  returnFocusTo?: () => HTMLElement | null | undefined
}

/** Small alert dialog for confirming a (usually destructive) action, built on Dialog. Escape cancels while idle unless dismissible is false. */
export function ConfirmDialog({ open, title, children, confirmLabel, onConfirm, onCancel, onDismiss, label, tone = 'danger', busy = false, background = false, error, cancelLabel = 'Cancel', secondaryAction, dismissible = true, confirmDisabled = false, settingsOwned = false, returnFocusTo }: ConfirmDialogProps) {
  const cancelRef = useRef<HTMLButtonElement>(null)
  const locked = busy && !background
  // The pressed confirm button is disabled while the action runs; Close is what the keyboard can use next.
  useEffect(() => { if (open && busy && background) cancelRef.current?.focus() }, [open, busy, background])
  return (
    <Dialog
      open={open}
      role="alertdialog"
      size="sm"
      className="uam-dialog--confirm"
      title={title}
      label={label ?? title}
      description={children}
      icon={tone === 'danger' ? <TriangleAlert size={16} /> : undefined}
      iconClassName={tone === 'danger' ? 'uam-dialog__icon--danger' : undefined}
      closeButton={false}
      onClose={onDismiss ?? onCancel}
      busy={locked}
      dismissible={dismissible}
      settingsOwned={settingsOwned}
      initialFocusRef={cancelRef}
      returnFocusTo={returnFocusTo}
      actions={<>
        <Button ref={cancelRef} size="sm" disabled={locked} onClick={onCancel}>{busy && background ? 'Close' : cancelLabel}</Button>
        {secondaryAction && <Button size="sm" disabled={busy} onClick={secondaryAction.onClick}>{secondaryAction.label}</Button>}
        <Button size="sm" variant={tone === 'neutral' ? 'secondary' : tone} loading={busy} disabled={confirmDisabled} onClick={onConfirm}>{confirmLabel}</Button>
      </>}
    >
      {/* Lines up with the title and message, which sit after the icon tile. */}
      {error ? <div style={tone === 'danger' ? { paddingLeft: 'calc(32px + var(--sp-3))' } : undefined}><FieldError>{error}</FieldError></div> : null}
    </Dialog>
  )
}
