import { useState } from 'react'
import { ConfirmDialog } from '../ui'

/** Native refusal status for a helper install held back only by work on its host (kHostBusyStatus). */
export const REMOTE_HELPER_BUSY_CODE = 423

export interface RemoteHelperBusyChoice {
  /** The helper or host being updated, for example "Homelab SSH helper". */
  name: string
  /** Native refusal that names the chat or work holding the host. */
  reason: string
}

/** The choice a busy host's helper update offers: Stop and update, or Later, which leaves the update offered. */
export function RemoteHelperBusyDialog({ choice, onStopAndUpdate, onLater, settingsOwned = false, returnFocusTo }: {
  choice: RemoteHelperBusyChoice | null
  onStopAndUpdate: () => void
  onLater: () => void
  settingsOwned?: boolean
  /** Where focus goes when the control that asked for the update is gone or disabled. */
  returnFocusTo?: () => HTMLElement | null | undefined
}) {
  // Keeps the text on screen while the dialog leaves.
  const [shown, setShown] = useState(choice)
  if (choice && choice !== shown) setShown(choice)
  const current = choice ?? shown
  return (
    <ConfirmDialog
      open={choice !== null}
      title={`Update ${current?.name ?? 'the SSH helper'} now?`}
      confirmLabel="Stop and update"
      cancelLabel="Later"
      onConfirm={onStopAndUpdate}
      onCancel={onLater}
      settingsOwned={settingsOwned}
      returnFocusTo={returnFocusTo}
    >
      <span className="block">{current?.reason}</span>
      <span className="mt-2 block">Stop and update stops this host's chats, terminals, provider CLI checks and updates, and any chat history import in progress. It then updates the helper, restarts the chats it stopped and continues their interrupted turns.</span>
    </ConfirmDialog>
  )
}
