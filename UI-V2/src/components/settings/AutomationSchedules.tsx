import { useCallback, useEffect, useRef, useState } from 'react'
import { Pencil, Plus, X } from 'lucide-react'
import { useShallow } from 'zustand/react/shallow'
import { sendToCEF } from '../../ipc/cefBridge'
import { useAppStore } from '../../store/useAppStore'
import { reportAppFailure } from '../../utils/appFailure'
import { copyTextToClipboard } from '../../utils/copySelection'
import { WEBHOOKS_ENABLED } from '../../config/buildFeatures'
import { Button, Chip, ConfirmDialog, Dialog, IconButton, MenuSelect, Notice, Presence, Switch } from '../ui'
import { LoadFailure, SettingRow, SettingsField, SettingsLoadingRows, SettingsSection } from './SettingsPrimitives'
import { UnsavedChangesDialog } from './UnsavedChangesDialog'
import { useLeaveGuard } from './useLeaveGuard'

export type ScheduleTrigger = { kind: 'interval'; minutes: number } | { kind: 'weekly'; days: number[]; time: string } | { kind: 'webhook'; allowUnsigned: boolean }

/** What each run does: start a new chat, or send the prompt to a chat chosen here (never one named by a request). */
export type ScheduleAction = { kind: 'newChat' } | { kind: 'existingChat'; chatId: string }

export interface ScheduleRequest {
  prompt: string
  /** Absent, like the provider, when the schedule sends to an existing chat. */
  workspaceId?: string
  providerId?: string
  modelId?: string
  title?: string
  maxIterations?: number
  gitPermission?: string
}

export interface AutomationSchedule {
  id: string
  name: string
  paused: boolean
  trusted: boolean
  trigger: ScheduleTrigger
  missedPolicy: 'skip' | 'runOnce'
  action?: ScheduleAction
  request: ScheduleRequest
  /** Epoch milliseconds; 0 when not yet known. */
  nextRunMs: number
  lastRunMs: number
  lastResult: '' | 'started' | 'awaitingApproval' | 'starting' | 'sent' | 'failed'
  lastError: string
  lastSkipped: number
  /** Existing chat: runs skipped so far because the last message this schedule sent still waits in that chat. */
  waitingSkipped?: number
  /** Webhook: the last request that named this schedule, accepted (200) or refused. */
  lastDeliveryMs?: number
  lastDeliveryStatus?: number
  lastDeliveryError?: string
  /** Set when this build cannot run the saved trigger (for example a webhook in a build without webhooks). */
  unavailableReason?: string
}

const DAY_NAMES = ['Sun', 'Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat']
const DAY_LABELS = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday']
// Monday first, as a week reads in most calendars.
const DAY_ORDER = [1, 2, 3, 4, 5, 6, 0]

const REPEAT_OPTIONS = [
  { value: '15', label: 'Every 15 minutes' },
  { value: '30', label: 'Every 30 minutes' },
  { value: '60', label: 'Every hour' },
  { value: '120', label: 'Every 2 hours' },
  { value: '240', label: 'Every 4 hours' },
  { value: '360', label: 'Every 6 hours' },
  { value: '720', label: 'Every 12 hours' },
  { value: '1440', label: 'Every day' },
  { value: '10080', label: 'Every 7 days' },
  { value: 'weekly', label: 'On chosen days at a time' },
  // Webhook triggers exist only in builds with UAM_ENABLE_WEBHOOKS; the literal folds away otherwise.
  ...(WEBHOOKS_ENABLED ? [{ value: 'webhook', label: 'When its webhook is called' }] : []),
]

const ACTION_OPTIONS = [
  { value: 'newChat', label: 'Start a new chat' },
  { value: 'existingChat', label: 'Send to an existing chat' },
]

const MISSED_OPTIONS = [
  { value: 'skip', label: 'Skip them' },
  { value: 'runOnce', label: 'Run once' },
]

const GIT_OPTIONS = [
  { value: 'commit', label: 'Commit to its branch' },
  { value: 'pr', label: 'Open a pull request' },
]

export function describeTrigger(trigger: ScheduleTrigger): string {
  if (WEBHOOKS_ENABLED && trigger.kind === 'webhook') return trigger.allowUnsigned ? 'When its webhook is called, unsigned allowed' : 'When its webhook is called'
  if (trigger.kind !== 'interval' && trigger.kind !== 'weekly') return 'Not available in this build'
  if (trigger.kind === 'interval') {
    const preset = REPEAT_OPTIONS.find(option => option.value === String(trigger.minutes))
    if (preset) return preset.label
    return trigger.minutes % 60 === 0 ? `Every ${trigger.minutes / 60} hours` : `Every ${trigger.minutes} minutes`
  }
  const days = [...trigger.days].sort((left, right) => DAY_ORDER.indexOf(left) - DAY_ORDER.indexOf(right))
  if (days.length === 7) return `Every day at ${trigger.time}`
  if (days.length === 5 && [1, 2, 3, 4, 5].every(day => days.includes(day))) return `Weekdays at ${trigger.time}`
  return `${days.map(day => DAY_NAMES[day]).join(', ')} at ${trigger.time}`
}

const formatWhen = (ms: number) => new Date(ms).toLocaleString(undefined, { weekday: 'short', day: 'numeric', month: 'short', hour: 'numeric', minute: '2-digit' })

function describeLastRun(schedule: AutomationSchedule): string {
  const missed = schedule.lastSkipped > 0 ? ` · Skipped ${schedule.lastSkipped} missed ${schedule.lastSkipped === 1 ? 'run' : 'runs'}` : ''
  const waiting = schedule.waitingSkipped ? ` · Skipped ${schedule.waitingSkipped} ${schedule.waitingSkipped === 1 ? 'run' : 'runs'} while its last message waited` : ''
  const skipped = missed + waiting
  if (!schedule.lastRunMs) return skipped.replace(/^ · /, '')
  const result = schedule.lastResult === 'started' ? 'started a chat'
    : schedule.lastResult === 'awaitingApproval' ? 'chat waiting for approval'
      : schedule.lastResult === 'starting' ? 'starting a chat'
        : schedule.lastResult === 'sent' ? 'sent its message'
          : schedule.lastResult === 'failed' ? `failed: ${schedule.lastError || 'no chat was started.'}` : ''
  return `Last ${formatWhen(schedule.lastRunMs)}${result ? `, ${result}` : ''}${skipped}`
}

/** A refused webhook request never runs, so it is shown apart from the last run. */
const DELIVERY_REFUSALS: Record<number, string> = {
  400: 'the request was incomplete', 401: 'its signature or time was not accepted', 409: 'the run could not start', 413: 'it was too large',
  429: 'too many requests', 503: 'the signing secret was unavailable',
}
function describeLastDelivery(schedule: AutomationSchedule): string {
  if (!WEBHOOKS_ENABLED || schedule.trigger.kind !== 'webhook' || !schedule.lastDeliveryMs || !schedule.lastDeliveryStatus || schedule.lastDeliveryStatus === 200) return ''
  // An unauthenticated request leaves only its status, so the reason here is UAM's own wording.
  const reason = schedule.lastDeliveryError || DELIVERY_REFUSALS[schedule.lastDeliveryStatus] || `status ${schedule.lastDeliveryStatus}`
  return `Last request ${formatWhen(schedule.lastDeliveryMs)} refused: ${reason}`
}

function describeStatus(schedule: AutomationSchedule): string {
  const next = !schedule.paused && schedule.nextRunMs > 0 ? `Next ${formatWhen(schedule.nextRunMs)}` : ''
  return [next, describeLastRun(schedule), describeLastDelivery(schedule)].filter(Boolean).join(' · ')
}

export const webhookUrl = (origin: string, id: string) => `${origin}/automation/hooks/${id}`

interface Draft {
  name: string
  prompt: string
  workspaceId: string
  providerId: string
  modelId: string
  repeat: string
  days: number[]
  time: string
  missedPolicy: 'skip' | 'runOnce'
  trusted: boolean
  gitPermission: string
  maxIterations: string
  allowUnsigned: boolean
  target: 'newChat' | 'existingChat'
  chatId: string
}

const emptyDraft = (workspaceId: string, providerId: string): Draft => ({
  name: '', prompt: '', workspaceId, providerId, modelId: '', repeat: '1440', days: [1, 2, 3, 4, 5], time: '09:00',
  missedPolicy: 'skip', trusted: false, gitPermission: 'commit', maxIterations: '5', allowUnsigned: false, target: 'newChat', chatId: '',
})

const draftFrom = (schedule: AutomationSchedule): Draft => ({
  name: schedule.name,
  prompt: schedule.request.prompt,
  // A schedule that sends to an existing chat stores neither, so a change to a new chat has to choose them.
  workspaceId: schedule.request.workspaceId ?? '',
  providerId: schedule.request.providerId ?? '',
  modelId: schedule.request.modelId ?? '',
  repeat: schedule.trigger.kind === 'interval' ? String(schedule.trigger.minutes) : schedule.trigger.kind === 'weekly' ? 'weekly'
    // A trigger this build cannot run (such as a webhook without the flag) has no choice selected, so an edit can never
    // turn it into a timer by accident; Save stays disabled until the user picks one.
    : WEBHOOKS_ENABLED && schedule.trigger.kind === 'webhook' ? 'webhook' : '',
  days: schedule.trigger.kind === 'weekly' ? [...schedule.trigger.days].sort() : [1, 2, 3, 4, 5],
  time: schedule.trigger.kind === 'weekly' ? schedule.trigger.time : '09:00',
  missedPolicy: schedule.missedPolicy,
  trusted: schedule.trusted,
  gitPermission: schedule.request.gitPermission ?? 'commit',
  maxIterations: String(schedule.request.maxIterations ?? 5),
  allowUnsigned: WEBHOOKS_ENABLED && schedule.trigger.kind === 'webhook' && schedule.trigger.allowUnsigned,
  target: schedule.action?.kind === 'existingChat' ? 'existingChat' : 'newChat',
  chatId: schedule.action?.kind === 'existingChat' ? schedule.action.chatId : '',
})

function specFrom(draft: Draft) {
  const trigger: ScheduleTrigger = draft.repeat === 'weekly'
    ? { kind: 'weekly', days: [...draft.days].sort(), time: draft.time }
    : WEBHOOKS_ENABLED && draft.repeat === 'webhook' ? { kind: 'webhook', allowUnsigned: draft.allowUnsigned } : { kind: 'interval', minutes: Number(draft.repeat) }
  // An existing chat keeps its own provider, workspace and permissions, so only the prompt is sent.
  if (draft.target === 'existingChat') {
    return { name: draft.name.trim(), trusted: draft.trusted, trigger, missedPolicy: draft.missedPolicy, action: { kind: 'existingChat', chatId: draft.chatId }, request: { prompt: draft.prompt.trim() } }
  }
  return {
    name: draft.name.trim(),
    trusted: draft.trusted,
    trigger,
    missedPolicy: draft.missedPolicy,
    request: {
      prompt: draft.prompt.trim(), workspaceId: draft.workspaceId, providerId: draft.providerId, modelId: draft.modelId.trim(),
      title: draft.name.trim(), maxIterations: Number(draft.maxIterations), gitPermission: draft.gitPermission,
    },
  }
}

const iterationsValid = (value: string) => /^\d+$/.test(value) && Number(value) >= 1 && Number(value) <= 200

/** Automation schedules: stored automation-API chat requests that UAM runs on local timers or webhooks, listed with their last and next run. */
export function AutomationSchedules({ endpointOrigin = '' }: { endpointOrigin?: string }) {
  const folders = useAppStore(useShallow(state => state.folders))
  // A target must take messages: no read-only imports, side chats, subagents or chats still waiting for approval.
  const chatOptions = useAppStore(useShallow(state => state.sessions
    // Chats an automation token or schedule started keep that credential's caps, which a plain message would step around.
    .filter(session => !session.importedReadOnly && !session.temporaryParentChatId && !session.subagentParentChatId && !session.automationPendingPrompt && !session.automationTokenName)
    .map(session => ({ value: session.id, label: session.name }))))
  const providers = useAppStore(useShallow(state => state.providers))
  // A provider that answers its own permission prompts cannot be held to a Git permission, so it is not offered.
  const providerOptions = providers.filter(provider => provider.supportsStructured && provider.structuredPermissionControl !== 'provider')
    .map(provider => ({ value: provider.id, label: provider.name }))
  const workspaceOptions = folders.map(folder => ({ value: folder.id, label: folder.name }))
  const [schedules, setSchedules] = useState<AutomationSchedule[] | null>(null)
  const [editing, setEditing] = useState<AutomationSchedule | 'new' | null>(null)
  const [draft, setDraft] = useState<Draft>(() => emptyDraft('', ''))
  // The draft as the dialog opened, so closing asks only when something was typed or changed.
  const [openedDraft, setOpenedDraft] = useState(draft)
  const [leaving, setLeaving] = useState(false)
  const nameRef = useRef<HTMLInputElement>(null)
  const [busy, setBusy] = useState(false)
  const [deleting, setDeleting] = useState<AutomationSchedule | null>(null)
  const [pausing, setPausing] = useState<string[]>([])
  const [loadError, setLoadError] = useState('')
  // A new webhook secret, shown once after a save and dropped when the dialog closes.
  const [revealed, setRevealed] = useState<{ secret: string; url: string } | null>(null)
  const [copied, setCopied] = useState('')
  const [secretCopied, setSecretCopied] = useState(false)

  const load = useCallback(async (reportFailure: boolean) => {
    const response = await sendToCEF<{ schedules: AutomationSchedule[] }>({ action: 'getAutomationSchedules' })
    if (response.ok && response.data) {
      setSchedules(Array.isArray(response.data.schedules) ? response.data.schedules : [])
      setLoadError('')
    } else {
      if (reportFailure) setSchedules(current => current ?? [])
      // Only the first load decides that schedules are unavailable; a failed background refresh keeps the shown list.
      if (reportFailure) setLoadError(response.error || 'Could not load automation schedules.')
      if (reportFailure) reportAppFailure(`Could not load automation schedules. ${response.error || 'Try again.'}`, '')
    }
  }, [])

  useEffect(() => {
    void load(true)
    // Runs happen while the page is open; their last and next times are re-read every 30 seconds.
    const timer = window.setInterval(() => { void load(false) }, 30_000)
    return () => window.clearInterval(timer)
  }, [load])

  const replace = (next: AutomationSchedule) => setSchedules(current => {
    const list = current ?? []
    return list.some(value => value.id === next.id) ? list.map(value => value.id === next.id ? next : value) : [...list, next]
  })
  const open = (schedule: AutomationSchedule | 'new') => {
    const next = schedule === 'new' ? emptyDraft(workspaceOptions[0]?.value ?? '', providerOptions[0]?.value ?? '') : draftFrom(schedule)
    setDraft(next)
    setOpenedDraft(next)
    setEditing(schedule)
  }
  const dirty = JSON.stringify(draft) !== JSON.stringify(openedDraft)
  // Typed text, or a secret that cannot be shown again. Closing the window asks too.
  const unsaved = editing !== null && (revealed ? !secretCopied : dirty)
  useLeaveGuard(null, unsaved, busy)
  const close = () => { setLeaving(false); setEditing(null); setRevealed(null); setCopied(''); setSecretCopied(false) }
  /** Every way out except Save and Done: typed text and a secret that cannot be shown again are never dropped without asking. */
  const requestClose = () => {
    if (busy) return
    if (unsaved) setLeaving(true)
    else close()
  }
  const copy = async (label: 'address' | 'secret', text: string) => {
    if (!await copyTextToClipboard(text, document)) return
    setCopied(label)
    if (label === 'secret') setSecretCopied(true)
  }
  const update = (patch: Partial<Draft>) => setDraft(current => ({ ...current, ...patch }))
  const save = async () => {
    setLeaving(false)
    setBusy(true)
    const id = editing !== null && editing !== 'new' ? editing.id : ''
    const response = await sendToCEF<{ schedule: AutomationSchedule & { webhookSecret?: string } }>({ action: 'saveAutomationSchedule', payload: { id, schedule: specFrom(draft) } })
    setBusy(false)
    if (!response.ok || !response.data) {
      // The dialog stays open with the draft, so the user can correct it.
      reportAppFailure(`The schedule was not saved. ${response.error || 'Try again.'}`, '')
      return
    }
    const saved: AutomationSchedule & { webhookSecret?: string } = { ...response.data.schedule }
    const secret = WEBHOOKS_ENABLED ? saved.webhookSecret : undefined
    if (WEBHOOKS_ENABLED) delete saved.webhookSecret
    replace(saved)
    if (WEBHOOKS_ENABLED && secret) { setCopied(''); setSecretCopied(false); setRevealed({ secret, url: endpointOrigin ? webhookUrl(endpointOrigin, saved.id) : '' }); return }
    setEditing(null)
  }
  const setPaused = async (schedule: AutomationSchedule, paused: boolean) => {
    setPausing(current => [...current, schedule.id])
    const response = await sendToCEF<{ schedule: AutomationSchedule }>({ action: 'setAutomationSchedulePaused', payload: { id: schedule.id, paused } })
    setPausing(current => current.filter(id => id !== schedule.id))
    if (!response.ok || !response.data) {
      reportAppFailure(`The schedule was not ${paused ? 'paused' : 'resumed'}. ${response.error || 'Try again.'}`, '')
      return
    }
    replace(response.data.schedule)
  }
  const remove = async (schedule: AutomationSchedule) => {
    setDeleting(null)
    const response = await sendToCEF({ action: 'deleteAutomationSchedule', payload: { id: schedule.id } })
    if (!response.ok) { reportAppFailure(`The schedule was not deleted. ${response.error || 'Try again.'}`, ''); return }
    setSchedules(current => current?.filter(value => value.id !== schedule.id) ?? [])
  }

  const weekly = draft.repeat === 'weekly'
  const webhook = WEBHOOKS_ENABLED && draft.repeat === 'webhook'
  const existingChat = draft.target === 'existingChat'
  // The same rule UAM applies when saving: an unsigned webhook could put any prompt into the chosen chat.
  const unsignedToChat = webhook && draft.allowUnsigned && existingChat
  const missing = [
    draft.name.trim() === '' && 'a name',
    draft.prompt.trim() === '' && 'a prompt',
    existingChat && draft.chatId === '' && 'a chat',
    !existingChat && draft.workspaceId === '' && 'a workspace',
    !existingChat && draft.providerId === '' && 'a provider',
    draft.repeat === '' && 'when it repeats',
    weekly && draft.days.length === 0 && 'a day',
    weekly && !/^([01]\d|2[0-3]):[0-5]\d$/.test(draft.time) && 'a time',
    !existingChat && !iterationsValid(draft.maxIterations) && '1 to 200 iterations',
  ].filter(Boolean).join(', ')
  const missingText = missing && `Still needed: ${missing}.`
  const valid = !unsignedToChat && missing === ''
  // An edit that changes nothing keeps Save disabled, as every settings save does.
  const unchanged = editing !== null && editing !== 'new' && JSON.stringify(specFrom(draft)) === JSON.stringify(specFrom(draftFrom(editing)))
  const workspaceName = (id?: string) => folders.find(folder => folder.id === id)?.name ?? 'Missing workspace'
  const chatName = (id: string) => chatOptions.find(option => option.value === id)?.label ?? 'a deleted chat'
  const describeTarget = (schedule: AutomationSchedule) => schedule.action?.kind === 'existingChat'
    ? `Sends to ${chatName(schedule.action.chatId)}`
    : `${workspaceName(schedule.request.workspaceId)} · ${schedule.trusted ? 'Starts straight away' : 'Waits for approval'}`
  const dialogTitle = WEBHOOKS_ENABLED && revealed ? 'Copy your webhook secret' : editing === 'new' ? 'New schedule' : 'Edit schedule'
  const editingUrl = WEBHOOKS_ENABLED && editing !== null && editing !== 'new' && editing.trigger.kind === 'webhook' && endpointOrigin ? webhookUrl(endpointOrigin, editing.id) : ''

  return <>
    <SettingsSection title="Schedules" actions={<Button size="sm" variant="secondary" leadingIcon={<Plus size={14} aria-hidden />} disabled={loadError !== ''} onClick={() => open('new')}>New schedule</Button>}>
      {schedules === null && <SettingsLoadingRows label="Loading automation schedules" rows={2} />}
      {schedules !== null && loadError !== '' && schedules.length === 0 && <LoadFailure title="Automation schedules did not load" detail={loadError} onRetry={() => load(true)} />}
      {schedules !== null && loadError === '' && schedules.length === 0 && <p className="uam-prov-sub">No schedules. They run while UAM is open, even with Phone access off.</p>}
      {schedules?.map(schedule => <SettingRow key={schedule.id} title={schedule.name}
        description={schedule.unavailableReason ? `Not available in this build · ${describeTarget(schedule)}` : `${describeTrigger(schedule.trigger)} · ${describeTarget(schedule)}`}
        status={schedule.unavailableReason || describeStatus(schedule) || undefined}
        control={<div className="flex items-center gap-1">
          <Switch hideLabel label={`Run ${schedule.name} on schedule`} checked={!schedule.paused} disabled={pausing.includes(schedule.id)} onChange={event => void setPaused(schedule, !event.currentTarget.checked)} />
          <IconButton size="sm" icon={<Pencil size={14} />} label={`Edit ${schedule.name}`} onClick={() => open(schedule)} />
          <IconButton size="sm" icon={<X size={14} />} label={`Delete ${schedule.name}`} onClick={() => setDeleting(schedule)} />
        </div>} />)}
    </SettingsSection>

    <Presence open={editing !== null}>
      <Dialog size="lg" zIndex={60} settingsOwned busy={busy} title={dialogTitle} closeLabel="Close schedule dialog" initialFocusRef={nameRef} onClose={requestClose}
        // A click outside never closes the secret; Escape and the X ask until it has been copied.
        dismissible={!revealed} onEscape={() => { if (!revealed) return false; requestClose(); return true }}
        actions={WEBHOOKS_ENABLED && revealed ? <>
          {revealed.url && <Button size="sm" variant="secondary" onClick={() => void copy('address', revealed.url)}>{copied === 'address' ? 'Copied' : 'Copy address'}</Button>}
          <Button size="sm" variant="secondary" onClick={() => void copy('secret', revealed.secret)}>{copied === 'secret' ? 'Copied' : 'Copy secret'}</Button>
          <Button size="sm" variant="primary" onClick={close}>Done</Button>
        </> : <>
          {missingText && <span id="schedule-save-reason" className="mr-auto text-xs" style={{ color: 'var(--text-3)' }}>{missingText}</span>}
          <Button size="sm" variant="secondary" disabled={busy} onClick={requestClose}>Cancel</Button>
          <Button size="sm" variant="primary" disabled={busy || !valid || unchanged} aria-describedby={missingText ? 'schedule-save-reason' : undefined} onClick={() => void save()}>{busy ? 'Saving…' : 'Save schedule'}</Button>
        </>}>
        {WEBHOOKS_ENABLED && revealed ? <>
          <Notice tone="warning" dismissible={false} dismissLabel="Dismiss">This secret is shown once. UAM keeps it in this computer's keychain.</Notice>
          <SettingsField label="Webhook address">
            <input readOnly aria-label="Webhook address" className="uam-field" value={revealed.url || 'Turn on Phone access to get this address.'} onFocus={event => event.currentTarget.select()} style={{ fontFamily: 'var(--font-mono)' }} />
          </SettingsField>
          <SettingsField label="Signing secret" hint={<>
            Sign {'<new ID>.<Unix seconds>.<raw body>'} with HMAC-SHA256, then send:
            {['X-UAM-Delivery: <new ID>', 'X-UAM-Timestamp: <Unix seconds>', 'X-UAM-Signature: sha256=<hex>'].map(header => <code key={header} className="block">{header}</code>)}
          </>}>
            <input readOnly autoFocus aria-label="Webhook secret" className="uam-field" value={revealed.secret} onFocus={event => event.currentTarget.select()} style={{ fontFamily: 'var(--font-mono)' }} />
          </SettingsField>
        </> : <>
          <SettingsField label="Name">
            <input ref={nameRef} aria-label="Schedule name" className="uam-field" value={draft.name} placeholder="Nightly triage" maxLength={80} onChange={event => update({ name: event.currentTarget.value })} />
          </SettingsField>
          <SettingsField label="Prompt">
            <textarea aria-label="Schedule prompt" className="uam-field uam-field--area uam-field--grow" rows={4} value={draft.prompt} placeholder="Summarise yesterday's failing tests and fix the first one."
              onChange={event => update({ prompt: event.currentTarget.value })} />
          </SettingsField>
          <SettingsField label="Each run">
            <MenuSelect label="Each run" value={draft.target} options={ACTION_OPTIONS} onChange={value => update({ target: value === 'existingChat' ? 'existingChat' : 'newChat' })} />
          </SettingsField>
          {existingChat ? <SettingsField label="Chat" hint="Runs send the prompt to this chat. It waits behind a reply in progress; later runs are skipped until it is sent.">
            <MenuSelect label="Chat" value={draft.chatId} options={chatOptions} placeholder="Choose a chat" onChange={value => update({ chatId: value })} />
          </SettingsField> : <>
            <SettingsField label="Workspace">
              <MenuSelect label="Workspace" value={draft.workspaceId} options={workspaceOptions} placeholder="Choose a workspace" onChange={value => update({ workspaceId: value })} />
            </SettingsField>
            <SettingsField label="Provider">
              <MenuSelect label="Provider" value={draft.providerId} options={providerOptions} placeholder="Choose a provider" onChange={value => update({ providerId: value })} />
            </SettingsField>
            <SettingsField label="Model (optional)">
              <input aria-label="Model" className="uam-field" value={draft.modelId} placeholder="Provider default" maxLength={256} onChange={event => update({ modelId: event.currentTarget.value })} />
            </SettingsField>
          </>}
          <SettingsField label="Repeat">
            <MenuSelect label="Repeat" value={draft.repeat} options={REPEAT_OPTIONS} placeholder="Choose when it runs" onChange={value => update({ repeat: value })} />
          </SettingsField>
          {editing !== null && editing !== 'new' && editing.unavailableReason && draft.repeat === '' &&
            <Notice tone="warning" dismissible={false} dismissLabel="Dismiss">{editing.unavailableReason}</Notice>}
          {webhook && <>
            {editingUrl && <SettingsField label="Webhook address">
              <div className="flex items-center gap-2">
                <input readOnly aria-label="Webhook address" className="uam-field min-w-0 flex-1" value={editingUrl} onFocus={event => event.currentTarget.select()} style={{ fontFamily: 'var(--font-mono)' }} />
                <Button size="sm" variant="secondary" onClick={() => void copy('address', editingUrl)}>{copied === 'address' ? 'Copied' : 'Copy address'}</Button>
              </div>
            </SettingsField>}
            <SettingRow title="Accept unsigned requests" description="Off: requests must be signed with its secret."
              control={<Switch hideLabel label="Accept unsigned requests" checked={draft.allowUnsigned} onChange={event => update({ allowUnsigned: event.currentTarget.checked })} />} />
            {draft.allowUnsigned && <Notice tone="warning" dismissible={false} dismissLabel="Dismiss">Anyone who learns this address can start runs with any body. Keep it signed unless the sender cannot sign.</Notice>}
            {unsignedToChat && <Notice tone="error" dismissible={false} dismissLabel="Dismiss">An unsigned webhook cannot send to an existing chat; require a signature or start a new chat.</Notice>}
          </>}
          {weekly && <SettingsField label="Days and time">
            <div className="flex flex-wrap items-center gap-1" role="group" aria-label="Days">
              {DAY_ORDER.map(day => <Chip key={day} size="sm" selected={draft.days.includes(day)} aria-label={DAY_LABELS[day]}
                onClick={() => update({ days: draft.days.includes(day) ? draft.days.filter(value => value !== day) : [...draft.days, day].sort() })}>{DAY_NAMES[day]}</Chip>)}
              <input type="time" aria-label="Time" className="uam-field" style={{ width: 120 }} value={draft.time} onChange={event => update({ time: event.currentTarget.value })} />
            </div>
          </SettingsField>}
          {!webhook && <SettingsField label="Runs missed while UAM was closed">
            <MenuSelect label="Runs missed while UAM was closed" value={draft.missedPolicy} options={MISSED_OPTIONS} onChange={value => update({ missedPolicy: value === 'runOnce' ? 'runOnce' : 'skip' })} />
          </SettingsField>}
          {!existingChat && <>
            <SettingRow title="Start chats straight away" description="Off: each chat waits in Active until you approve it."
              control={<Switch hideLabel label="Start chats straight away" checked={draft.trusted} onChange={event => update({ trusted: event.currentTarget.checked })} />} />
            <SettingsField label="Git access">
              <MenuSelect label="Git access" value={draft.gitPermission} options={GIT_OPTIONS} onChange={value => update({ gitPermission: value })} />
            </SettingsField>
            <SettingsField label="Most goal loop iterations per chat">
              <input aria-label="Most goal loop iterations per chat" className="uam-field" type="number" min={1} max={200} step={1} value={draft.maxIterations}
                aria-invalid={!iterationsValid(draft.maxIterations) || undefined} onChange={event => update({ maxIterations: event.currentTarget.value })} />
            </SettingsField>
          </>}
        </>}
      </Dialog>
    </Presence>

    <Presence open={leaving}>{leaving && (WEBHOOKS_ENABLED && revealed
      ? <ConfirmDialog open settingsOwned title="Close without the secret?" confirmLabel="Close anyway" cancelLabel="Keep open" onCancel={() => setLeaving(false)} onConfirm={close}>
        You cannot see it again.
      </ConfirmDialog>
      : <UnsavedChangesDialog title="Unsaved schedule" detail={missingText || undefined} saveDisabled={!valid || unchanged} onStay={() => setLeaving(false)} onDiscard={close} onSave={() => void save()} />)}</Presence>

    <ConfirmDialog open={deleting !== null} tone="danger" title="Delete this schedule?" label="Delete automation schedule" confirmLabel="Delete schedule"
      onCancel={() => setDeleting(null)} onConfirm={() => { if (deleting) void remove(deleting) }}>
      {deleting?.name} stops running. Chats it already started are kept.
    </ConfirmDialog>
  </>
}
