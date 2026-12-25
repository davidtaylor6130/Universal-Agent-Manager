import { useId, useState } from 'react'
import { Check } from 'lucide-react'
import { Button, Dialog, FieldError, Notice, Presence, RowButton } from '../ui'
import { blockDisabledClick } from '../ui/Button'
import { useAppStore } from '../../store/useAppStore'
import type { VcsConflict, VcsFollow } from '../../store/cpp/types'
import { VCS_FOLLOW_LABELS, withVcsFollow } from '../../utils/vcsFollow'

/** Changes whenever a followed system can have changed, so repository reads that depend on it run again. */
export function useVcsFollowKey(): string {
  return useAppStore((state) => JSON.stringify([state.vcsWorkspaceChoices, state.svnGitMirrorWorkspaces]))
}

function VcsFollowDialog({ conflict, executionHostId, onClose }: { conflict: VcsConflict; executionHostId: string; onClose: () => void }) {
  const autoWorktree = useAppStore((state) => state.gitAutoWorktree)
  const [saving, setSaving] = useState<VcsFollow | null>(null)
  const [error, setError] = useState('')
  const id = useId()
  const remote = executionHostId !== 'local'
  const choose = async (follow: VcsFollow) => {
    if (saving) return
    setSaving(follow)
    setError('')
    const state = useAppStore.getState()
    const saved = await state.setVcsSettings({
      gitEnabled: state.gitEnabled, svnEnabled: state.svnEnabled,
      ...withVcsFollow(state, executionHostId, conflict.directory, follow),
      // Only an isolated chat can work in Git and leave the SVN files alone.
      ...(follow === 'svn-git' && !state.gitAutoWorktree ? { gitAutoWorktree: true } : {}),
    }).catch(() => false)
    setSaving(null)
    if (saved) onClose()
    else setError('Your choice could not be saved. Try again.')
  }
  const options: Array<{ follow: VcsFollow; description: string; unavailable?: string }> = [
    { follow: 'git', description: 'Branches, commits and isolated chats use Git. SVN is left alone.' },
    { follow: 'svn', description: 'Update and commits use SVN. Git is left alone.' },
    {
      follow: 'svn-git',
      description: `Connects the two: new chats work in Git, then Pull and Publish exchange changes with SVN.${autoWorktree || remote ? '' : ' Also turns on Automatic isolation.'}`,
      ...(remote ? { unavailable: 'Available only for folders on this computer.' } : {}),
    },
  ]
  return <Dialog size="md" busy={saving !== null} title="Which system should UAM follow?"
    description="This folder has both Git and SVN files. UAM uses only the one you choose."
    closeLabel="Close" onClose={onClose}
    actions={<Button size="sm" disabled={saving !== null} onClick={onClose}>Cancel</Button>}>
    <dl className="grid grid-cols-[auto_minmax(0,1fr)] gap-x-3 gap-y-1 text-xs" style={{ color: 'var(--text-2)' }}>
      <dt style={{ color: 'var(--text-3)' }}>Git</dt><dd className="break-all font-mono">{conflict.gitPath}</dd>
      <dt style={{ color: 'var(--text-3)' }}>SVN</dt><dd className="break-all font-mono">{conflict.svnPath}</dd>
    </dl>
    <div role="group" aria-label="System to follow" className="grid gap-2">
      {options.map(({ follow, description, unavailable }) => <RowButton key={follow} data-follow={follow}
        selected={conflict.follow === follow} aria-label={VCS_FOLLOW_LABELS[follow]} aria-describedby={`${id}-${follow}`}
        aria-disabled={Boolean(unavailable) || saving !== null || undefined}
        onClick={unavailable || saving ? blockDisabledClick : () => { void choose(follow) }}
        className="flex items-start gap-2 rounded-md px-3 py-2 text-left" style={{ border: '1px solid var(--border)', opacity: unavailable ? 0.6 : undefined }}>
        <span className="min-w-0 flex-1">
          <span className="block text-sm font-medium" style={{ color: 'var(--text)' }}>{VCS_FOLLOW_LABELS[follow]}</span>
          <span id={`${id}-${follow}`} className="block text-xs" style={{ color: 'var(--text-2)' }}>{unavailable ?? description}</span>
        </span>
        {conflict.follow === follow && <Check size={14} aria-hidden className="mt-1 shrink-0" style={{ color: 'var(--accent)' }} />}
      </RowButton>)}
    </div>
    <p className="text-xs" style={{ color: 'var(--text-3)' }}>UAM remembers this for the folder. A chat that already has its own copy keeps it.</p>
    {error && <FieldError>{error}</FieldError>}
  </Dialog>
}

/**
 * The warning for a folder both systems claim; nothing once one is chosen. `inPanel` is the commit panel's version: a short
 * prompt, since the chat beside it carries the warning, then the chosen system with a way to change it.
 */
export function VcsFollowChoice({ conflict, executionHostId = 'local', inPanel = false }: { conflict?: VcsConflict; executionHostId?: string; inPanel?: boolean }) {
  const [open, setOpen] = useState(false)
  if (!conflict) return null
  return <>
    {!conflict.follow ? inPanel ? <div className="px-3 py-6 text-center text-xs" style={{ color: 'var(--text-3)' }}>
      <p className="mb-3">Choose Git or SVN to see changes and commit.</p>
      <Button size="sm" variant="secondary" aria-haspopup="dialog" onClick={() => setOpen(true)}>Choose</Button>
    </div> : <Notice tone="warning" title="Git or SVN?" dismissible={false}
      actions={<Button size="sm" variant="secondary" aria-haspopup="dialog" onClick={() => setOpen(true)}>Choose</Button>}>
      This workspace has both Git ({conflict.gitPath}) and SVN ({conflict.svnPath}) files, and UAM does not know which to follow.
    </Notice> : inPanel && <p className="mb-2 flex items-center gap-2 text-xs" style={{ color: 'var(--text-3)' }}>
      <span className="min-w-0 flex-1">Follows {VCS_FOLLOW_LABELS[conflict.follow]}. This folder also has {conflict.follow === 'git' ? 'SVN' : 'Git'} files.</span>
      <Button asLink aria-haspopup="dialog" onClick={() => setOpen(true)}>Change</Button>
    </p>}
    <Presence open={open}>{open && <VcsFollowDialog conflict={conflict} executionHostId={executionHostId || 'local'} onClose={() => setOpen(false)} />}</Presence>
  </>
}
