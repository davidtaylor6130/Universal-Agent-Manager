import { SSH_ENABLED } from '../../config/buildFeatures'
import { forwardRef, useEffect, useImperativeHandle, useRef, useState } from 'react'
import { Cpu, Pencil, Plus, Server, X } from 'lucide-react'
import { useAppStore } from '../../store/useAppStore'
import type { ComputePool, ComputePoolMember, HostAdmissionSettings } from '../../store/cpp/types'
import { buildModelOptions } from '../chat/modelOptions'
import { DEFAULT_PROVIDER_ID, providerShortName } from '../../utils/providerMetadata'
import { Button, ConfirmDialog, Dialog, EXIT_MS, IconButton, MenuSelect, Presence, Reveal, motionAllowed, scaledMs, FieldError } from '../ui'
import { SaveButton, SettingRow, SettingsField, SettingsSection } from './SettingsPrimitives'
import { UnsavedChangesDialog } from './UnsavedChangesDialog'
import { useLeaveGuard, type SettingsDraftHandle } from './useLeaveGuard'

const MIN_LIMIT = 1
const MAX_LIMIT = 64
const ALL_MODELS = ''
const MAX_NAME_BYTES = 80

function newPool(providerId: string): ComputePool {
  const token = globalThis.crypto?.randomUUID?.() ?? `${Date.now()}-${Math.random().toString(16).slice(2)}`
  return { id: `pool-${token}`, name: '', limit: 2, members: [{ providerId, modelId: ALL_MODELS }] }
}

function validLimit(limit: number) {
  return Number.isInteger(limit) && limit >= MIN_LIMIT && limit <= MAX_LIMIT
}

type LimitField = { key: keyof HostAdmissionSettings; label: string; unit?: string; min: number; max: number; hint?: string }

const HOST_LIMIT_FIELDS: LimitField[] = [
  { key: 'localSlotLimit', label: 'This computer', min: 0, max: 256, hint: 'User turns and agents at once. 0 uses processors minus two.' },
  { key: 'remoteSlotLimit', label: 'Remote computers', min: 1, max: 256, hint: 'Used when routing sets no slot count for that computer.' },
  { key: 'backgroundBudget', label: 'Background work per computer', min: 1, max: 4, hint: 'Model lists, memory, history import and checks.' },
]

const LOAD_FIELDS: LimitField[] = [
  { key: 'softCpuPercent', label: 'Pause background above CPU %', unit: '%', min: 10, max: 100 },
  { key: 'softFreeMemoryPercent', label: 'Pause background below free memory %', unit: '%', min: 1, max: 90 },
  { key: 'hardCpuPercent', label: 'Hold new work above CPU %', unit: '%', min: 10, max: 100 },
  { key: 'hardCpuSeconds', label: 'For at least (seconds)', unit: 'seconds', min: 1, max: 300 },
  { key: 'hardFreeMemoryPercent', label: 'Hold new work below free memory %', unit: '%', min: 1, max: 90 },
]

function hostLimitsError(draft: HostAdmissionSettings) {
  for (const field of [...HOST_LIMIT_FIELDS, ...LOAD_FIELDS]) {
    const value = draft[field.key]
    if (!Number.isInteger(value) || value < field.min || value > field.max) return `${field.label} must be from ${field.min} to ${field.max}.`
  }
  if (draft.hardCpuPercent < draft.softCpuPercent) return 'The hold CPU limit must be at least the pause limit.'
  if (draft.hardFreeMemoryPercent > draft.softFreeMemoryPercent) return 'The hold memory limit must be at most the pause limit.'
  return ''
}

/** Per-computer limits for host admission: slots, background budget and load thresholds, with live use per computer. */
const HostLimitsSettings = forwardRef<SettingsDraftHandle>(function HostLimitsSettings(_props, ref) {
  const saved = useAppStore((s) => s.hostAdmission)
  const usage = useAppStore((s) => s.hostAdmissionUsage)
  const save = useAppStore((s) => s.setHostAdmission)
  const [edits, setEdits] = useState<Partial<HostAdmissionSettings>>({})
  const [busy, setBusy] = useState(false)
  const [saveError, setSaveError] = useState('')
  const draft: HostAdmissionSettings = { ...saved, ...edits }
  const dirty = (Object.keys(edits) as (keyof HostAdmissionSettings)[]).some((key) => edits[key] !== saved[key])
  const [exit, setExit] = useLeaveGuard(ref, dirty, busy)
  const error = hostLimitsError(draft)
  const field = (spec: LimitField) => <SettingRow key={spec.key} title={spec.unit ? spec.label.replace(/ (%|\(seconds\))$/, '') : spec.label} description={spec.hint} control={<span className="relative flex items-center">
    <input className="uam-field tabular-nums" style={{ width: 128, minWidth: 0, paddingRight: spec.unit === 'seconds' ? 64 : spec.unit ? 32 : undefined }} aria-label={spec.label} type="number" min={spec.min} max={spec.max} step={1} disabled={busy}
      value={Number.isNaN(draft[spec.key]) ? '' : draft[spec.key]} onChange={(event) => { const value = event.currentTarget.valueAsNumber; setSaveError(''); setEdits((current) => ({ ...current, [spec.key]: value })) }}
      onKeyDown={(event) => {
        // Escape restores a changed field; an unchanged one leaves it to the page.
        if (event.key !== 'Escape' || draft[spec.key] === saved[spec.key]) return
        event.preventDefault()
        setSaveError('')
        setEdits((current) => ({ ...current, [spec.key]: saved[spec.key] }))
      }} />
    {spec.unit && <span aria-hidden className="pointer-events-none absolute right-3 text-xs" style={{ color: 'var(--text-3)' }}>{spec.unit}</span>}
  </span>} />
  const persist = async (next?: () => void) => {
    if (!dirty || error) return
    setBusy(true)
    try {
      const failure = await save(draft)
      setSaveError(failure)
      if (failure) return
      setEdits({})
      if (next) { setExit(null); next() }
    } finally { setBusy(false) }
  }
  const hosts = Object.entries(usage)
  return <>
    <SettingsSection title="Host limits" actions={<>
        <Button size="sm" disabled={busy || !dirty} onClick={() => { setEdits({}); setSaveError('') }}>Discard</Button>
        <SaveButton saving={busy} loading={busy} disabled={busy || !dirty || Boolean(error)} onClick={() => void persist()}>Save limits</SaveButton>
      </>}>
      {HOST_LIMIT_FIELDS.map(field)}
      {LOAD_FIELDS.map(field)}
      <p className="uam-prov-sub">Load limits apply once live load readings are available; until then only the slot counts apply.</p>
      <Reveal open={Boolean(error || saveError)}><FieldError className="pb-3">{error || saveError}</FieldError></Reveal>
    </SettingsSection>
    {hosts.length > 0 && <SettingsSection title="Computers">
      {hosts.map(([id, host]) => <SettingRow key={id} icon={<Server size={15} aria-hidden />} title={host.label}
        description={host.health === 'ready' ? undefined : host.health === 'degraded' ? 'Busy: background work waits' : host.health === 'overloaded' ? 'Overloaded: new work waits' : 'Unreachable'}
        status={`${host.interactive + host.agent}/${host.slotLimit || '∞'} running · ${host.background}/${host.backgroundBudget} background${host.waiting > 0 ? ` · ${host.waiting} waiting` : ''}`} />)}
    </SettingsSection>}
    <Presence open={Boolean(exit)}>{exit && <UnsavedChangesDialog title="Unsaved host limits" busy={busy} error={error || saveError} onStay={() => setExit(null)}
      onDiscard={() => { setEdits({}); setExit(null); exit() }} onSave={error ? undefined : () => void persist(exit)} />}</Presence>
  </>
})

export const ComputePoolsSettings = forwardRef<SettingsDraftHandle>(function ComputePoolsSettings(_props, ref) {
  const pools = useAppStore((s) => s.computePools)
  const usage = useAppStore((s) => s.computePoolUsage)
  const executionHosts = useAppStore((s) => s.executionHosts)
  const providers = useAppStore((s) => s.providers)
  const catalogs = useAppStore((s) => s.providerModelCatalogs)
  const defaultProviderId = useAppStore((s) => s.defaultNewChatProviderId) || DEFAULT_PROVIDER_ID
  const save = useAppStore((s) => s.setComputePools)
  const [editing, setEditing] = useState<{ draft: ComputePool; isNew: boolean; original: string } | null>(null)
  const [exitPrompt, setExitPrompt] = useState(false)
  const [pendingDelete, setPendingDelete] = useState<ComputePool | null>(null)
  const [busy, setBusy] = useState(false)
  const [removingIds, setRemovingIds] = useState<Set<string>>(() => new Set())
  const dialogRef = useRef<HTMLDivElement>(null)
  const limitsRef = useRef<SettingsDraftHandle>(null)
  const editorOpen = editing !== null
  useEffect(() => {
    if (!editorOpen) return
    const opener = document.activeElement as HTMLElement | null
    dialogRef.current?.querySelector<HTMLElement>('input')?.focus()
    return () => opener?.focus()
  }, [editorOpen])

  const providerName = (id: string) => providerShortName(providers.find((provider) => provider.id === id), id)
  const hostName = (id: string) => id === 'local' ? 'This computer' : executionHosts.find((host) => host.id === id)?.label || 'Removed computer'
  // Pools span every computer; with SSH the row also says where its turns run.
  const byHost = (pool: ComputePool) => SSH_ENABLED ? Object.entries(usage[pool.id]?.hosts ?? {})
    .map(([id, counts]) => `${hostName(id)} ${counts.inUse}${counts.waiting > 0 ? ` (${counts.waiting} waiting)` : ''}`).join(', ') : ''
  const describe = (pool: ComputePool) => pool.members.map((member) => `${providerName(member.providerId)} · ${member.modelId || 'All models'}`).join(', ')
  const startEditing = (draft: ComputePool, isNew: boolean) => { setExitPrompt(false); setEditing({ draft, isNew, original: JSON.stringify(draft) }) }

  const draft = editing?.draft
  const dirty = editing ? JSON.stringify(editing.draft) !== editing.original : false
  const canSave = Boolean(draft && draft.name.trim() && new TextEncoder().encode(draft.name.trim()).length <= MAX_NAME_BYTES && validLimit(draft.limit) && draft.members.length > 0)
  const closeEditor = () => { if (busy) return; if (dirty) { setExitPrompt(true); dialogRef.current?.focus() } else setEditing(null) }
  // A shortcut can ask to leave while the pool editor is open; its own prompt then covers the pool.
  useImperativeHandle(ref, () => ({ requestLeave: (next) => { if (editing && (dirty || busy)) closeEditor(); else if (limitsRef.current) limitsRef.current.requestLeave(next); else next() } }))
  const setDraft = (change: Partial<ComputePool>) => { setExitPrompt(false); setEditing((current) => current && { ...current, draft: { ...current.draft, ...change } }) }
  const setMember = (index: number, change: Partial<ComputePoolMember>) => draft && setDraft({ members: draft.members.map((member, at) => at === index ? { ...member, ...change } : member) })

  const persist = async (next: ComputePool[]) => {
    setBusy(true)
    try { return await save(next) } finally { setBusy(false) }
  }
  const saveDraft = async () => {
    if (!editing || !canSave) return
    const prepared = { ...editing.draft, name: editing.draft.name.trim() }
    const next = editing.isNew ? [...pools, prepared] : pools.map((pool) => pool.id === prepared.id ? prepared : pool)
    if (await persist(next)) setEditing(null)
  }
  const deletePool = async () => {
    if (!pendingDelete) return
    const { id } = pendingDelete
    setPendingDelete(null)
    // The row leaves through its exit before the store drops it; a failed save brings it back.
    setRemovingIds((current) => new Set(current).add(id))
    if (motionAllowed()) await new Promise((resolve) => window.setTimeout(resolve, scaledMs(EXIT_MS)))
    await persist(pools.filter((pool) => pool.id !== id))
    setRemovingIds((current) => { const next = new Set(current); next.delete(id); return next })
  }

  return <div className="grid gap-0">
    <HostLimitsSettings ref={limitsRef} />
    <ConfirmDialog open={pendingDelete !== null} title="Delete compute pool?" confirmLabel="Delete pool" busy={busy} onCancel={() => setPendingDelete(null)} onConfirm={() => void deletePool()}>Chats using this pool stop waiting for its slots.</ConfirmDialog>
    <SettingsSection title="Pools"
      actions={<Button size="sm" leadingIcon={<Plus size={14} />} disabled={busy} onClick={() => startEditing(newPool(defaultProviderId), true)}>Add pool</Button>}>
      <Reveal open={pools.length === 0}><p className="uam-prov-sub">No pools yet. Without one, chats run with no limit.</p></Reveal>
      {pools.map((pool) => {
        const inUse = usage[pool.id]?.inUse ?? 0
        const waiting = usage[pool.id]?.waiting ?? 0
        return <Reveal key={pool.id} open={!removingIds.has(pool.id)}><SettingRow icon={<Cpu size={15} aria-hidden />} title={pool.name} description={describe(pool)}
          status={`${inUse}/${pool.limit} in use${waiting > 0 ? ` · ${waiting} waiting` : ''}${byHost(pool) ? ` · ${byHost(pool)}` : ''}`}
          control={<>
            <IconButton size="sm" icon={<Pencil size={14} />} label={`Edit ${pool.name}`} disabled={busy} onClick={() => startEditing(pool, false)} />
            <IconButton size="sm" icon={<X size={14} />} label={`Delete ${pool.name}`} disabled={busy} onClick={() => setPendingDelete(pool)} />
          </>} /></Reveal>
      })}
    </SettingsSection>

    <Presence open={editing !== null}>
      {editing && draft && <Dialog size="lg" zIndex={60} panelRef={dialogRef} busy={busy} title={editing.isNew ? 'New compute pool' : `Edit ${draft.name}`} closeLabel="Close compute pool editor" onClose={closeEditor}
          actions={<>
            <Reveal open={exitPrompt} className="flex min-w-0 flex-1 items-center justify-end gap-2">
              <p className="mr-auto text-sm" role="status">Your changes have not been saved.</p>
              <Button size="sm" onClick={() => { setExitPrompt(false); dialogRef.current?.focus() }}>Keep editing</Button>
              <Button size="sm" variant="secondary" onClick={() => setEditing(null)}>Discard</Button>
            </Reveal>
            <Reveal open={!exitPrompt} className="flex items-center justify-end gap-2">
              <Button size="sm" disabled={busy} onClick={closeEditor}>Cancel</Button>
              <SaveButton saving={busy} loading={busy} disabled={busy || !dirty || !canSave} onClick={() => void saveDraft()}>Save pool</SaveButton>
            </Reveal>
          </>}>
            <SettingsField label="Name">
              <input className="uam-field w-full" aria-label="Pool name" value={draft.name} maxLength={80} placeholder="InferDeck" disabled={busy} onChange={(event) => setDraft({ name: event.currentTarget.value })} />
            </SettingsField>
            <SettingsField label="Chats running at once" hint={`From ${MIN_LIMIT} to ${MAX_LIMIT}. Later turns wait for a slot.`}>
              <input className="uam-field w-full" aria-label="Chats running at once" type="number" min={MIN_LIMIT} max={MAX_LIMIT} step={1} value={Number.isNaN(draft.limit) ? '' : draft.limit} disabled={busy} onChange={(event) => setDraft({ limit: event.currentTarget.valueAsNumber })} />
            </SettingsField>
            <SettingsField label="Providers and models" hint="Choose All models to include chats on the provider default.">
              <div className="grid gap-2">
                {draft.members.map((member, index) => {
                  const provider = providers.find((candidate) => candidate.id === member.providerId)
                  const availableModels = catalogs.filter((catalog) => catalog.providerId === member.providerId).flatMap((catalog) => catalog.availableModels ?? [])
                  const models = buildModelOptions({ availableModels }, member.modelId, provider, member.providerId).filter((option, at, all) => option.id && all.findIndex((other) => other.id === option.id) === at)
                  const modelOptions = [{ value: ALL_MODELS, label: 'All models' }, ...models.map((option) => ({ value: option.id, label: option.label }))]
                  if (member.modelId && !models.some((option) => option.id === member.modelId)) modelOptions.push({ value: member.modelId, label: member.modelId })
                  return <div key={index} className="grid grid-cols-[1fr_1fr_auto] items-center gap-2">
                    <MenuSelect label="Provider" value={member.providerId} disabled={busy} options={providers.map((option) => ({ value: option.id, label: providerName(option.id) }))} onChange={(providerId) => setMember(index, { providerId, modelId: ALL_MODELS })} />
                    <MenuSelect label="Model" value={member.modelId} disabled={busy} options={modelOptions} onChange={(modelId) => setMember(index, { modelId })} />
                    <IconButton size="sm" icon={<X size={14} />} label="Remove provider" disabled={busy || draft.members.length === 1} onClick={() => setDraft({ members: draft.members.filter((_, at) => at !== index) })} />
                  </div>
                })}
                <div><Button size="sm" leadingIcon={<Plus size={14} />} disabled={busy} onClick={() => setDraft({ members: [...draft.members, { providerId: defaultProviderId, modelId: ALL_MODELS }] })}>Add provider</Button></div>
              </div>
            </SettingsField>
        </Dialog>}
    </Presence>
  </div>
})
