import { useEffect, useState } from 'react'
import { useAppStore } from '../../store/useAppStore'
import { ProgressFill } from '../ui'

/** Most deletions end before this; showing them would only flicker. */
const SHOW_AFTER_MS = 500

// Determinate only when the backend reports per-item progress; otherwise the indeterminate sweep (no fake percentage).
export function DeletionProgressBar({ label, lead, className }: { label: string; lead?: string; className?: string }) {
  const progress = useAppStore((s) => s.deletionProgress)
  const row = `flex h-6 min-w-0 items-center justify-between gap-2 rounded-md px-2 text-xs${className ? ` ${className}` : ''}`
  if (!progress || progress.total <= 0) {
    return <ProgressFill label={label} indeterminate className={row}>{lead ? <span>{lead}…</span> : null}</ProgressFill>
  }
  return <ProgressFill label={label} value={progress.completed} max={progress.total} className={row}>
    <span className="shrink-0 tabular-nums">{lead ? `${lead} · ` : ''}{progress.completed} of {progress.total} removed</span>
    {progress.currentLabel && <span className="truncate" style={{ color: 'var(--text-3)' }}>{progress.currentLabel}</span>}
  </ProgressFill>
}

/** The sidebar's quiet row for a deletion that is still removing files after its dialog closed. It ends without a message. */
export function SidebarDeletionProgress() {
  const deleting = useAppStore((s) => s.deletionProgress !== undefined)
  const [shown, setShown] = useState(false)
  useEffect(() => {
    if (!deleting) { setShown(false); return }
    const timer = window.setTimeout(() => setShown(true), SHOW_AFTER_MS)
    return () => window.clearTimeout(timer)
  }, [deleting])
  if (!deleting || !shown) return null
  return (
    <div data-testid="sidebar-deletion-progress" className="flex-shrink-0 px-3 py-2 animate-fade-in" style={{ borderTop: '1px solid var(--border)' }}>
      <DeletionProgressBar label="Deleting chats and workspaces" lead="Deleting" />
    </div>
  )
}
