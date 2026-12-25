import type { ComputerUseHistoryEntry } from '../../types/session'
import { Dialog, StatusDot, type StatusTone } from '../ui'

const ACTION_LABELS: Record<string, string> = {
  observe: 'Look at the window',
  capture: 'Look at the window',
  move: 'Move the pointer',
  click: 'Click',
  drag: 'Drag',
  scroll: 'Scroll',
  type: 'Type text',
  hotkey: 'Press keys',
  wait: 'Wait',
}

const STATUS: Record<string, { label: string; tone: StatusTone }> = {
  completed: { label: 'Done', tone: 'success' },
  failed: { label: 'Failed', tone: 'error' },
  interrupted: { label: 'Interrupted', tone: 'warning' },
}

const APPROVALS: Record<string, { label: string; status: string; tone: StatusTone }> = {
  requested: { label: 'Asked to use', status: 'Asked', tone: 'info' },
  allowed: { label: 'Allowed', status: 'Allowed', tone: 'success' },
  denied: { label: 'Denied', status: 'Denied', tone: 'error' },
  cancelled: { label: 'Stopped asking to use', status: 'Closed', tone: 'neutral' },
}

const GRANTS: Record<string, { label: string; status: string; tone: StatusTone }> = {
  approved: { label: 'Started controlling', status: 'Started', tone: 'success' },
  revoked: { label: 'Control ended', status: 'Ended', tone: 'warning' },
  failed: { label: 'Control could not start', status: 'Failed', tone: 'error' },
}

/** The recorded detail also told the agent what to do next; the person reads only what happened. */
function whatHappened(detail: string) {
  return detail.replace(/\s*\b(?:Observe (?:it )?again|Do not retry|Use computer_use_request)\b[^.]*\./g, '').trim() || undefined
}

/** One recorded step in words; the status says whether it happened. The companion also records its own start, which is not an action. */
export function describeComputerUseEntry({ action, status, detail }: ComputerUseHistoryEntry): { label: string; status: string; tone: StatusTone; detail?: string } | null {
  if (action === 'server') return null
  const approval = action === 'approval' ? APPROVALS[status] : undefined
  if (approval) return { ...approval, label: `${approval.label} ${detail}` }
  const grant = action === 'grant' ? GRANTS[status] : undefined
  if (grant) return status === 'approved' ? { ...grant, label: `${grant.label} ${detail}` } : { ...grant, detail: whatHappened(detail) }
  const known = STATUS[status] ?? { label: status, tone: 'neutral' as const }
  return { label: ACTION_LABELS[action] ?? action, status: known.label, tone: known.tone, detail: status === 'completed' ? undefined : whatHappened(detail) }
}

function entryTime(time: string) {
  const date = new Date(time)
  if (Number.isNaN(date.getTime())) return time
  const clock = date.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' })
  return date.toDateString() === new Date().toDateString() ? clock : `${date.toLocaleDateString([], { day: 'numeric', month: 'short' })}, ${clock}`
}

/** Everything the agent did on this computer in one chat, newest first. It stays available after Computer Use ends. */
export function ComputerUseHistoryDialog({ open, history, onClose, returnFocusTo }: {
  open: boolean
  history: ComputerUseHistoryEntry[]
  onClose: () => void
  returnFocusTo?: () => HTMLElement | null | undefined
}) {
  const rows = history.flatMap((entry) => {
    const described = describeComputerUseEntry(entry)
    return described ? [{ ...described, time: entry.time }] : []
  }).reverse()
  return (
    <Dialog open={open} zIndex={1000} title="Computer use history" description="The latest actions in this chat, newest first. Typed text is not saved." onClose={onClose} returnFocusTo={returnFocusTo} bodyPadding="compact">
      {rows.length === 0
        ? <p className="m-0 py-4 text-center text-xs" style={{ color: 'var(--text-3)' }}>No actions yet.</p>
        : <ol aria-label="Actions" className="uam-computer-history">
          {rows.map((row, index) => (
            <li key={`${rows.length - index}-${row.time}`} className="uam-computer-history__row">
              <time dateTime={row.time} className="tabular-nums" style={{ color: 'var(--text-3)' }}>{entryTime(row.time)}</time>
              <span className="uam-computer-history__text">
                <span>{row.label}</span>
                {row.detail && <span style={{ color: 'var(--text-3)' }}>{row.detail}</span>}
              </span>
              <span className="uam-computer-history__status" style={{ color: 'var(--text-2)' }}><StatusDot tone={row.tone} />{row.status}</span>
            </li>
          ))}
        </ol>}
    </Dialog>
  )
}
