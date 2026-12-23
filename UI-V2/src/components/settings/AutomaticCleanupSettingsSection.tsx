import { forwardRef, useEffect, useImperativeHandle, useRef, useState } from 'react'
import { useShallow } from 'zustand/react/shallow'
import { Button, ConfirmDialog, Switch } from '../ui'
import { NumberField } from './NumberField'
import { useAppStore } from '../../store/useAppStore'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { SaveButton, SettingRow, SettingsSection } from './SettingsPrimitives'

/** The native retention limit of 3650 days, in whole weeks. */
const MAX_WEEKS = 521

export interface AutomaticCleanupSettingsSectionHandle { requestLeave: (next: () => void) => void }

/** The one retention policy for worktrees, snapshots, port patches and setup copies. Saved in days, chosen in weeks. */
export const AutomaticCleanupSettingsSection = forwardRef<AutomaticCleanupSettingsSectionHandle>(function AutomaticCleanupSettingsSection(_props, ref) {
  const saved = useAppStore(useShallow((state) => ({ enabled: state.worktreeCleanupEnabled, weeks: Math.min(MAX_WEEKS, Math.ceil(state.worktreeRetentionDays / 7)) })))
  const saveVcs = useAppStore((state) => state.setVcsSettings)
  const [draft, setDraft] = useState(saved)
  const [baseline, setBaseline] = useState(saved)
  const [saving, setSaving] = useState(false)
  const [exit, setExit] = useState<(() => void) | null>(null)
  const busy = useRef(false)
  const dirty = draft.enabled !== baseline.enabled || draft.weeks !== baseline.weeks
  const reset = (value: typeof saved) => { setDraft(value); setBaseline(value) }
  useEffect(() => { if (!saving && !dirty) reset(saved) }, [saved, saving, dirty])
  useEffect(() => {
    if (!dirty) return
    const guard = (event: BeforeUnloadEvent) => { event.preventDefault(); event.returnValue = '' }
    window.addEventListener('beforeunload', guard)
    return () => window.removeEventListener('beforeunload', guard)
  }, [dirty])
  useImperativeHandle(ref, () => ({ requestLeave: (next) => { if (busy.current) return; if (dirty) setExit(() => next); else next() } }))
  const save = async () => {
    if (busy.current || !dirty) return
    busy.current = true; setSaving(true)
    try {
      const current = useAppStore.getState()
      const ok = await saveVcs({ gitEnabled: current.gitEnabled, svnEnabled: current.svnEnabled, worktreeCleanupEnabled: draft.enabled, worktreeRetentionDays: draft.weeks * 7 })
      if (!ok) { reportAppFailure('Could not save cleanup settings.', 'Your changes are retained.'); return }
      setBaseline(draft)
      reportAppNotice('Cleanup settings saved.', 'success')
    } catch { reportAppFailure('Could not save cleanup settings.', 'Your changes are retained.') }
    finally { busy.current = false; setSaving(false) }
  }
  return <>
    <SettingsSection title="Automatic cleanup" actions={<>
        <Button size="sm" disabled={saving || !dirty} onClick={() => reset(saved)}>Discard cleanup changes</Button>
        <SaveButton saving={saving} disabled={saving || !dirty} onClick={() => void save()}>Save cleanup settings</SaveButton>
      </>}>
      <SettingRow title="Remove unused worktrees and setup copies" description="Worktrees with unsaved or ignored files are kept." control={<Switch hideLabel label="Remove unused worktrees and setup copies" checked={draft.enabled} disabled={saving} onChange={(event) => { const enabled = event.currentTarget.checked; setDraft((value) => ({ ...value, enabled })) }} />} />
      <SettingRow title="Unused for" description="Branches and commits are kept." control={<fieldset disabled={saving || !draft.enabled} className="m-0 min-w-0 border-0 p-0"><NumberField label="Weeks unused before cleanup" value={draft.weeks} min={1} max={MAX_WEEKS} unit="weeks" onCommit={(weeks) => setDraft((value) => ({ ...value, weeks }))} /></fieldset>} />
    </SettingsSection>
    <ConfirmDialog open={Boolean(exit)} title="Discard unsaved cleanup changes?" confirmLabel="Discard and leave" cancelLabel="Keep editing"
      onCancel={() => setExit(null)}
      onConfirm={() => { const next = exit; reset(saved); setExit(null); next?.() }}>
      Your unsaved automatic cleanup changes will be lost.
    </ConfirmDialog>
  </>
})
