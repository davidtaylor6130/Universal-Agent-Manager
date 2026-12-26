import { Monitor, Server } from 'lucide-react'
import type { UpdateMonitor } from '../../hooks/useUpdateMonitor'
import { useAppStore } from '../../store/useAppStore'
import { CustomIcon } from '../shared/CustomIcon'
import { StatusDot } from '../ui'
import './panels.css'

/** Which computer an update is for; SSH helper updates exist only in SSH builds. */
export function updateHostId(update: UpdateMonitor['updates'][number]): string {
  return update.executionHostId || (__UAM_FEATURE_SSH__ && update.remoteHostId) || 'local'
}

/** The computer a notice or update belongs to, with the icon the sidebar and pickers use for it. */
export function HostName({ hostId }: { hostId: string }) {
  const host = useAppStore((s) => s.executionHosts.find((candidate) => candidate.id === hostId))
  const remote = hostId !== 'local'
  const label = host?.label || (remote ? hostId : 'This computer')
  return (
    <span className="uam-np-row__host" title={label}>
      <CustomIcon icon={host?.customIcon} fallback={remote ? <Server size={12} aria-hidden /> : <Monitor size={12} aria-hidden />} />
      <span className="truncate">{label}</span>
    </span>
  )
}

/** Whether anything UAM knows of is using a computer, so an update that would interrupt it is no surprise. */
export function HostUse({ hostId, chatIds, taskRunning }: { hostId: string; chatIds: string[]; taskRunning: boolean }) {
  const figures = useAppStore((s) => s.executionHostLoad.hosts[hostId])
  // Chats the user can see; anything else that holds a CLI is UAM's own background work, such as a model list.
  const names = useAppStore((s) => JSON.stringify(s.sessions.filter((session) => chatIds.includes(session.id)).map((session) => session.name || 'Untitled')))
  const named: string[] = JSON.parse(names)
  const chats = Math.max(named.length, figures?.inUse ?? 0)
  const processes = figures?.processes ?? 0
  const use = chats > 0 ? `In use · ${chats} ${chats === 1 ? 'chat' : 'chats'}${named.length ? `: ${named.join(', ')}` : ''}`
    : taskRunning ? 'In use · CLI check or update'
      : processes > 0 ? `In use · ${processes} ${processes === 1 ? 'process' : 'processes'}`
        : chatIds.length > 0 ? 'In use · background work'
          : ''
  // An SSH computer without a current reading may still run something that UAM did not start here.
  const text = use || (hostId === 'local' || figures?.status === 'known' ? 'Not in use' : figures?.status === 'pending' ? 'Checking use…' : 'No chats · other use unknown')
  return (
    <span className="flex min-w-0 items-center gap-1.5 text-xs font-normal" style={{ color: use ? 'var(--text)' : 'var(--text-3)' }}>
      <StatusDot tone={use ? 'warning' : 'neutral'} size={6} className="shrink-0" />
      <span className="truncate" title={text}>{text}</span>
    </span>
  )
}
