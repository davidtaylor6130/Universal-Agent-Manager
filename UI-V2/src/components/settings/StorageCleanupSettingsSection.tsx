import { forwardRef, useEffect, useImperativeHandle, useRef, useState } from 'react'
import { useShallow } from 'zustand/react/shallow'
import { Button, ConfirmDialog, Reveal, Switch, usePresence, FieldError } from '../ui'
import { NumberField } from './NumberField'
import { useAppStore } from '../../store/useAppStore'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { SaveButton, SettingRow, SettingsSection } from './SettingsPrimitives'

export interface StorageCleanupSettingsSectionHandle { requestLeave: (next: () => void) => void }

export const StorageCleanupSettingsSection = forwardRef<StorageCleanupSettingsSectionHandle>(function StorageCleanupSettingsSection(_props, ref) {
  const saved = useAppStore(useShallow((state) => ({ logs: String(state.backupLogRetentionDays), cache: String(state.httpCacheClearIntervalDays), periodic: state.httpCacheClearIntervalDays > 0 })))
  const saveStorage = useAppStore((state) => state.setStorageSettings)
  const [draft, setDraft] = useState(saved)
  const [baseline, setBaseline] = useState(saved)
  const [saving, setSaving] = useState(false)
  const [exit, setExit] = useState<(() => void) | null>(null)
  const busy = useRef(false)
  const dirty = draft.logs !== baseline.logs || draft.cache !== baseline.cache || draft.periodic !== baseline.periodic
  const reset = (value: typeof saved) => { setDraft(value); setBaseline(value) }
  useEffect(() => { if (!saving && !dirty) reset(saved) }, [saved, saving, dirty])
  useEffect(() => {
    if (!dirty) return
    const guard = (event: BeforeUnloadEvent) => { event.preventDefault(); event.returnValue = '' }
    window.addEventListener('beforeunload', guard)
    return () => window.removeEventListener('beforeunload', guard)
  }, [dirty])
  useImperativeHandle(ref, () => ({ requestLeave: (next) => { if (busy.current) return; if (dirty) setExit(() => next); else next() } }))
  const edit = (patch: Partial<typeof draft>) => { setDraft((value) => ({ ...value, ...patch })) }
  const days = (value: string, minimum: number) => /^\d+$/.test(value) && Number.isSafeInteger(Number(value)) && Number(value) >= minimum && Number(value) <= 3650
  const valid = days(draft.logs, 0) && (!draft.periodic || days(draft.cache, 1))
  const alert = usePresence(!valid)
  const save = async () => {
    if (busy.current || !dirty || !valid) return
    busy.current = true; setSaving(true)
    try {
      const ok = await saveStorage({ backupLogRetentionDays: Number(draft.logs), httpCacheClearIntervalDays: draft.periodic ? Number(draft.cache) : 0 })
      if (!ok) { reportAppFailure('Could not save backup and cache policy.', 'Your changes are retained.'); return }
      const accepted = useAppStore.getState()
      reset({ logs: String(accepted.backupLogRetentionDays), cache: String(accepted.httpCacheClearIntervalDays), periodic: accepted.httpCacheClearIntervalDays > 0 })
      reportAppNotice('Backup and cache policy saved.', 'success')
    } catch { reportAppFailure('Could not save cleanup policy.', 'Your changes are retained.') }
    finally { busy.current = false; setSaving(false) }
  }
  // ponytail: NumberField clamps on commit, so the alert below only shows for values typed into the draft by other paths.
  const number = (label: string, value: string, minimum: number, change: (value: string) => void) => <fieldset disabled={saving} className="m-0 min-w-0 border-0 p-0"><NumberField label={label} value={Number(value)} min={minimum} max={3650} unit="days" onCommit={(next) => change(String(next))} /></fieldset>
  return <div className="grid gap-0">
    <SettingsSection title="Logs and cache" actions={<>
        <Button size="sm" disabled={saving || !dirty} aria-label="Discard backup and cache changes" onClick={() => reset(saved)}>Discard</Button>
        <SaveButton saving={saving} disabled={saving || !dirty || !valid} onClick={() => void save()}>Save backup and cache policy</SaveButton>
      </>}>
      <SettingRow title="Backup log retention" description="Current logs are kept. 0 keeps all backups." control={number('Backup log retention', draft.logs, 0, (value) => edit({ logs: value }))} />
      <SettingRow title="HTTP cache clearing" description="Profiles and sign-in data are kept." control={<Switch hideLabel label="HTTP cache clearing" checked={draft.periodic} disabled={saving} onChange={(event) => { const periodic = event.currentTarget.checked; edit({ periodic, cache: periodic ? (Number(draft.cache) > 0 ? draft.cache : '30') : '0' }) }} />} />
      <Reveal open={draft.periodic}><SettingRow title="Cache interval" description="Starts counting without clearing at once." control={number('HTTP cache interval', draft.cache, 1, (value) => edit({ cache: value }))}>
        {alert.mounted && <FieldError className="uam-presence" data-state={alert.closing ? 'closed' : 'open'}>Backup days must be a whole number from 0 to 3650; periodic cache days from 1 to 3650.</FieldError>}
      </SettingRow></Reveal>
    </SettingsSection>
    <ConfirmDialog open={Boolean(exit)} title="Discard unsaved storage changes?" confirmLabel="Discard and leave" cancelLabel="Keep editing"
      onCancel={() => setExit(null)}
      onConfirm={() => { const next = exit; reset(saved); setExit(null); next?.() }}>
      Your unsaved backup and cache changes will be lost.
    </ConfirmDialog>
  </div>
})
