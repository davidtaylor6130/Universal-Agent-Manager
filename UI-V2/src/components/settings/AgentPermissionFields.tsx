import { COPILOT_ENABLED } from '../../config/buildFeatures'
import { FieldError, MenuSelect, Notice, Reveal } from '../ui'
import { AGENT_PERMISSION_PRESETS, COMMAND_GROUPS, agentCommandListError, agentPermissionPreset, cleanCommandList } from '../../types/permissionRules'
import type { AgentDefinition } from './agentDefinitions'
import { ChipAdd, ChipList } from './ChipPicker'
import { SettingsField } from './SettingsPrimitives'

const GROUP_OPTIONS = COMMAND_GROUPS.map((group) => ({ value: group.token as string, label: group.label, group: group.examples }))
const isGroup = (pattern: string) => GROUP_OPTIONS.some((group) => group.value === pattern)

/** One list of command limits: whole groups as chips, any other command as a line of text. */
function CommandLimitField({ label, hint, allow, patterns, disabled, onChange }: {
  label: string; hint: string; allow: boolean; patterns: string[]; disabled: boolean; onChange: (patterns: string[]) => void
}) {
  const groups = patterns.filter(isGroup)
  const typed = patterns.filter((pattern) => !isGroup(pattern))
  const error = agentCommandListError(patterns, allow)
  return <SettingsField label={label} hint={hint}>
    <div className="grid gap-2">
      <Reveal open={groups.length > 0}><ChipList label={label.toLowerCase()} values={groups} options={GROUP_OPTIONS} onChange={(next) => onChange([...next, ...typed])} disabled={disabled} /></Reveal>
      <ChipAdd label={`${allow ? 'allowed' : 'denied'} command group`} values={groups} options={GROUP_OPTIONS} onChange={(next) => onChange([...next, ...typed])} disabled={disabled} />
      <textarea className="uam-field w-full" aria-label={label} rows={3} spellCheck={false} disabled={disabled} placeholder={allow ? 'npm test' : 'git push --force'}
        aria-invalid={Boolean(error)} style={{ minHeight: 64, height: 'auto', resize: 'vertical', fontFamily: 'var(--font-mono)', fontSize: 'var(--fs-sm)' }}
        value={typed.join('\n')} onChange={(event) => onChange([...groups, ...(event.currentTarget.value ? event.currentTarget.value.split('\n') : [])])} />
      <Reveal open={Boolean(error)}><FieldError>{error}</FieldError></Reveal>
    </div>
  </SettingsField>
}

/** What the agent may do: a ready-made choice, then the same limits spelled out and editable. */
export function AgentPermissionFields({ draft, disabled, runHere, onChange }: {
  draft: AgentDefinition; disabled: boolean; runHere: boolean; onChange: (change: Partial<AgentDefinition>) => void
}) {
  const allow = draft.allowCommands ?? []
  const deny = draft.denyCommands ?? []
  const preset = agentPermissionPreset(draft)
  const limited = cleanCommandList(allow).length + cleanCommandList(deny).length > 0
  const imported = draft.maxWorkspaceAccess === 'read'
  // The hint says what the lists mean together: an empty allow list lets everything through only when nothing else decides.
  const allowHint = cleanCommandList(deny).includes('**') ? 'Every command is denied below.'
    : cleanCommandList(allow).length ? 'Only the commands listed here can run. One per line.' : 'One command per line. Leave empty to allow any command.'
  return <>
    <SettingsField label="Permissions">
      <MenuSelect label="Permissions" value={preset?.value ?? 'custom'} disabled={disabled}
        options={[
          ...AGENT_PERMISSION_PRESETS.map((option) => ({
            value: option.value, label: option.label,
            disabled: imported && option.workspaceAccess !== 'read',
            description: imported && option.workspaceAccess !== 'read' ? 'Imported from a read-only source.' : option.description,
          })),
          ...(preset ? [] : [{ value: 'custom', label: 'Custom', description: 'Set below.' }]),
        ]}
        onChange={(value) => {
          const next = AGENT_PERMISSION_PRESETS.find((option) => option.value === value)
          if (next) onChange({ workspaceAccess: next.workspaceAccess, allowCommands: [...next.allowCommands], denyCommands: [...next.denyCommands] })
        }} />
    </SettingsField>
    <Reveal open={limited}>
      {draft.workspaceAccess === 'read'
        ? <Notice tone="warning" dismissible={false}>This agent cannot start: command limits need Read and write access. For an agent that never changes files, choose No file edits.</Notice>
        : !COPILOT_ENABLED
          ? <Notice tone="warning" dismissible={false}>This agent cannot start: no provider in this build can enforce command limits. No file edits works more widely.</Notice>
        : runHere
          ? <Notice dismissible={false}>Starts only in a local Copilot CLI 1.0.112 chat, where every command asks you first. Other providers refuse it, because they can run commands without asking UAM. File edits still follow the chat’s permission level.</Notice>
          : <Notice tone="warning" dismissible={false}>This agent cannot start with this setup. Command limits need Copilot CLI 1.0.112 on a Mac with Apple silicon and Central setup off. No file edits works more widely.</Notice>}
    </Reveal>
    <SettingsField label="Workspace access">
      <MenuSelect label="Workspace access" value={draft.workspaceAccess} disabled={disabled} options={[{ value: 'write', label: 'Read and write', disabled: imported, description: imported ? 'Imported from a read-only source.' : undefined }, { value: 'read', label: 'Read only' }]} onChange={(workspaceAccess) => onChange({ workspaceAccess })} />
    </SettingsField>
    <CommandLimitField label="Allowed commands" hint={allowHint} allow patterns={allow} disabled={disabled} onChange={(allowCommands) => onChange({ allowCommands })} />
    <CommandLimitField label="Denied commands" hint="Refused even when allowed above, and under YOLO." allow={false} patterns={deny} disabled={disabled} onChange={(denyCommands) => onChange({ denyCommands })} />
    <SettingsField label="Reads outside the workspace">
      <MenuSelect label="Reads outside the workspace" value={draft.outsideReads ?? ''} disabled={disabled} options={[
        { value: '', label: 'Follow Settings', description: 'Uses the switch in Permission rules.' },
        { value: 'review', label: 'AI Review may approve', description: 'UAM’s own data still asks you.' },
        { value: 'ask', label: 'Always ask me', description: 'AI Review never approves them.' },
      ]} onChange={(outsideReads) => onChange({ outsideReads })} />
    </SettingsField>
  </>
}
