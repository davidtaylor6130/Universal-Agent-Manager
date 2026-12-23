import { useEffect, useState } from 'react'
import { sendToCEF } from '../../ipc/cefBridge'
import { ConfirmDialog } from '../ui'

interface LeftoverShellAction { id: string; label: string; paths: string[] }

/** Asks about each shell action an earlier run of UAM did not finish. None starts without an answer. */
export function LeftoverShellActionPrompt() {
  const [actions, setActions] = useState<LeftoverShellAction[]>([])
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  useEffect(() => {
    let active = true
    void sendToCEF<{ actions?: LeftoverShellAction[] }>({ action: 'getLeftoverShellActions' }).then((response) => {
      if (active && response.ok) setActions(response.data?.actions ?? [])
    })
    return () => { active = false }
  }, [])
  const action = actions[0]
  if (!action) return null

  const resolve = async (run: boolean) => {
    setBusy(true)
    setError('')
    const response = await sendToCEF({ action: 'resolveLeftoverShellAction', payload: { id: action.id, run } })
    setBusy(false)
    if (!response.ok) {
      setError(response.error || 'Nothing was changed. Try again.')
      return
    }
    setActions((current) => current.slice(1))
  }
  const others = action.paths.length - 1

  return (
    <ConfirmDialog
      open
      tone="primary"
      title="Run this shell action now?"
      confirmLabel="Run"
      cancelLabel="Don't run"
      dismissible={false}
      busy={busy}
      error={error}
      onConfirm={() => void resolve(true)}
      onCancel={() => void resolve(false)}
    >
      <p>{action.label ? <>“{action.label}”</> : 'A shell action'} was chosen{action.paths[0] ? <> for <span className="break-all">{action.paths[0]}</span></> : null}{others > 0 ? ` and ${others} more` : ''}, but Universal Agent Manager closed before it finished starting.</p>
      <p className="mt-2">Run starts it in a new chat. Don't run forgets it.</p>
    </ConfirmDialog>
  )
}
