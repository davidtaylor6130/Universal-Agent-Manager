import { useState } from 'react'
import { Button, ConfirmDialog, Dialog } from '../ui'

export interface OwnInstallerChoice {
  /** The CLI's name without its computer, for example "Claude Code". */
  name: string
  version: string
  /** Set when the CLI is on an SSH computer, where UAM does not run its update command. */
  hostName?: string
  /** The CLI's own update command, for example "claude update"; empty when it has none. */
  command?: string
}

/** Asks how a CLI that npm does not list was installed. Nothing runs unless the user confirms its own update command. */
export function OwnInstallerDialog({ choice, onUpdate, onLeave, settingsOwned = false }: {
  choice: OwnInstallerChoice | null
  onUpdate: () => void
  onLeave: () => void
  settingsOwned?: boolean
}) {
  // Keeps the text on screen while the dialog leaves.
  const [shown, setShown] = useState(choice)
  if (choice && choice !== shown) setShown(choice)
  const current = choice ?? shown
  if (!current) return null
  const { name, version, hostName, command } = current
  const title = `Did you use ${name}’s own installer?`
  const found = <span className="block">{`UAM found ${name} ${version}${hostName ? ` on ${hostName}` : ''}, and it did not come from npm. npm would add a second copy, so nothing has changed.`}</span>
  const code = <code className="font-mono">{command}</code>
  if (command && !hostName) return (
    <ConfirmDialog open={choice !== null} title={title} tone="primary" confirmLabel="Yes, update it" cancelLabel="Leave it alone" onConfirm={onUpdate} onCancel={onLeave} settingsOwned={settingsOwned}>
      {found}
      <span className="mt-2 block">If you did, UAM can run {code}. If not, leave it alone and update it the way you installed it.</span>
    </ConfirmDialog>
  )
  return (
    <Dialog open={choice !== null} size="sm" title={title} onClose={onLeave} settingsOwned={settingsOwned} actions={<Button size="sm" onClick={onLeave}>Leave it alone</Button>}
      description={<>
        {found}
        <span className="mt-2 block">{command ? <>If you did, run {code} on {hostName}. If not, update it the way you installed it.</> : 'If you did, run that installer again. If not, update it the way you installed it.'}</span>
      </>} />
  )
}
