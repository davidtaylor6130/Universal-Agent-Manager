import { useId } from 'react'
import { COPILOT_ENABLED } from '../../config/buildFeatures'
import { ChoiceList, ChoiceRow, FieldError, Notice, Reveal, type ChoiceListOption } from '../ui'
import { AGENT_PERMISSION_PRESETS, COMMAND_GROUPS, agentCommandListError, agentPermissionPreset, agentStartProblem, cleanCommandList, type AgentPermissions } from '../../types/permissionRules'
import type { AgentDefinition } from './agentDefinitions'
import { SettingsField } from './SettingsPrimitives'

const isGroup = (pattern: string) => COMMAND_GROUPS.some((group) => group.token === pattern)

/** A setting with every option on show, one chosen at a time. */
function ChoiceField({ label, hint, value, options, disabled, onChange }: {
  label: string; hint?: string; value: string; disabled: boolean; options: ChoiceListOption<string>[]; onChange: (value: string) => void
}) {
  const hintId = useId()
  return <SettingsField label={label} hint={hint && <span id={hintId}>{hint}</span>}>
    <ChoiceList label={label} describedBy={hint ? hintId : undefined} value={value} options={options} disabled={disabled} onChange={onChange} />
  </SettingsField>
}

/** One list of command limits: a tick box per command group, any other command as a line of text. */
function CommandLimitField({ label, hint, allow, patterns, disabled, onChange }: {
  label: string; hint: string; allow: boolean; patterns: string[]; disabled: boolean; onChange: (patterns: string[]) => void
}) {
  const id = useId()
  const groups = patterns.filter(isGroup)
  const typed = patterns.filter((pattern) => !isGroup(pattern))
  const error = agentCommandListError(patterns, allow)
  return <SettingsField label={label} hint={<span id={`${id}-hint`}>{hint}</span>}>
    <div role="group" aria-label={`${allow ? 'Allowed' : 'Denied'} command groups`}>
      {COMMAND_GROUPS.map((group) => <ChoiceRow key={group.token} type="checkbox" label={group.label} description={group.examples} checked={groups.includes(group.token)} disabled={disabled}
        onChange={(checked) => onChange([...groups.filter((token) => token !== group.token), ...(checked ? [group.token] : []), ...typed])} />)}
    </div>
    <textarea className="uam-field w-full" aria-label={label} rows={3} spellCheck={false} disabled={disabled} placeholder={allow ? 'npm test' : 'git push --force'}
      aria-invalid={Boolean(error)} aria-describedby={error ? `${id}-error` : `${id}-hint`} style={{ minHeight: 64, height: 'auto', resize: 'vertical', fontFamily: 'var(--font-mono)', fontSize: 'var(--fs-sm)' }}
      // A group typed by its token ticks its box; typing it again is not a second entry.
      value={typed.join('\n')} onChange={(event) => onChange([...groups, ...(event.currentTarget.value ? event.currentTarget.value.split('\n').filter((line) => !groups.includes(line)) : [])])} />
    <Reveal open={Boolean(error)}><FieldError id={`${id}-error`}>{error}</FieldError></Reveal>
  </SettingsField>
}

/** What the agent may do: a ready-made choice, then the same limits spelled out and editable. */
export function AgentPermissionFields({ draft, disabled, runHere, custom, onKeepCustom, onChange }: {
  draft: AgentDefinition; disabled: boolean; runHere: boolean; onChange: (change: Partial<AgentDefinition>) => void
  /** The limits a ready-made choice last replaced; the editor holds them, so the guide's steps keep them too. */
  custom?: AgentPermissions; onKeepCustom: (limits: AgentPermissions) => void
}) {
  const allow = draft.allowCommands ?? []
  const deny = draft.denyCommands ?? []
  const preset = agentPermissionPreset(draft)
  const limited = cleanCommandList(allow).length + cleanCommandList(deny).length > 0
  const startProblem = agentStartProblem(draft, runHere)
  const imported = draft.maxWorkspaceAccess === 'read'
  // The hint says what the lists mean together: an empty allow list lets everything through only when nothing else decides.
  const allowHint = cleanCommandList(deny).includes('**') ? 'Every command is denied.'
    : cleanCommandList(allow).length ? 'Only the commands listed here can run. One per line.' : 'One per line. Leave empty to allow any command.'
  return <>
    <ChoiceField label="Permissions" value={preset?.value ?? 'custom'} disabled={disabled}
      hint={imported ? 'Imported from a read-only source, so only No file edits is available.' : undefined}
      options={[
        ...AGENT_PERMISSION_PRESETS.map((option) => ({ value: option.value, label: option.label, description: option.description, disabled: imported && option.workspaceAccess !== 'read' })),
        ...(preset && !custom ? [] : [{ value: 'custom', label: 'Custom', description: 'Set below.' }]),
      ]}
      onChange={(value) => {
        if (value === 'custom') { if (custom) onChange(custom); return }
        // An arrow key moves the choice too, so typed limits must survive it.
        if (!preset) onKeepCustom({ workspaceAccess: draft.workspaceAccess, allowCommands: draft.allowCommands, denyCommands: draft.denyCommands })
        const next = AGENT_PERMISSION_PRESETS.find((option) => option.value === value)
        if (next) onChange({ workspaceAccess: next.workspaceAccess, allowCommands: [...next.allowCommands], denyCommands: [...next.denyCommands] })
      }} />
    <Reveal open={limited}>
      {startProblem
        ? <Notice tone="warning" dismissible={false}>{startProblem.message}</Notice>
        : <Notice dismissible={false}>{COPILOT_ENABLED
          ? 'Starts only in a local Copilot CLI 1.0.112 chat, where every command asks you first. Other providers refuse it, because they can run commands without asking UAM.'
          : 'Does not start in this version of UAM, because its providers can run commands without asking UAM.'} File edits still follow the chat’s permission level.</Notice>}
    </Reveal>
    <SettingsField label="Workspace access">
      <ChoiceRow type="checkbox" label="Can change files" description={imported ? 'Not available: imported from a read-only source.' : 'Edits still follow the chat’s permission level.'}
        checked={draft.workspaceAccess === 'write'} disabled={disabled || (imported && draft.workspaceAccess !== 'write')} onChange={(checked) => onChange({ workspaceAccess: checked ? 'write' : 'read' })} />
    </SettingsField>
    <div className="uam-choices uam-choices--fields">
      <CommandLimitField label="Allowed commands" hint={allowHint} allow patterns={allow} disabled={disabled} onChange={(allowCommands) => onChange({ allowCommands })} />
      <CommandLimitField label="Denied commands" hint="Refused even when allowed, and under YOLO." allow={false} patterns={deny} disabled={disabled} onChange={(denyCommands) => onChange({ denyCommands })} />
    </div>
    <ChoiceField label="Reads outside the workspace" value={draft.outsideReads ?? ''} disabled={disabled} options={[
      { value: '', label: 'Follow Settings', description: 'Uses the switch in Permission rules.' },
      { value: 'review', label: 'AI Review may approve', description: 'UAM’s own data still asks you.' },
      { value: 'ask', label: 'Always ask me', description: 'AI Review never approves them.' },
    ]} onChange={(outsideReads) => onChange({ outsideReads })} />
  </>
}
