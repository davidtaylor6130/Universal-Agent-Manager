import { COPILOT_ENABLED } from '../config/buildFeatures'

/** User allow/ask/deny rules for permission requests; the native matcher in command_rules.h is authoritative. */
export type PermissionRuleAction = 'allow' | 'ask' | 'deny'
export type PermissionRuleTool = 'any' | 'command' | 'readOnly' | 'edit' | 'fetch' | 'other'

export interface PermissionCommandRule {
  id: string
  action: PermissionRuleAction
  tool: PermissionRuleTool
  /** Command pattern; only used when tool is 'command'. */
  pattern: string
  /** Empty: every provider. */
  providerId: string
  /** Empty: every workspace; otherwise this folder and everything inside it. */
  workspace: string
  enabled: boolean
}

export interface PermissionRuleTestResult {
  outcome: 'allow' | 'ask' | 'deny' | 'none'
  ruleId: string
  reason: string
  readOnly: boolean
}

const ACTIONS: readonly PermissionRuleAction[] = ['allow', 'ask', 'deny']
const TOOLS: readonly PermissionRuleTool[] = ['any', 'command', 'readOnly', 'edit', 'fetch', 'other']

const text = (value: unknown, limit: number): string | undefined =>
  typeof value === 'string' && value.length <= limit && !/[\r\n\0]/.test(value) ? value.trim() : undefined

/** Drops malformed entries rather than repairing them into something broader. */
export function sanitizePermissionCommandRules(value: unknown): PermissionCommandRule[] {
  if (!Array.isArray(value)) return []
  const rules: PermissionCommandRule[] = []
  const ids = new Set<string>()
  for (const item of value.slice(0, 200)) {
    if (typeof item !== 'object' || item === null) continue
    const record = item as Record<string, unknown>
    const id = text(record.id, 128)
    const action = ACTIONS.find((candidate) => candidate === record.action)
    const tool = TOOLS.find((candidate) => candidate === record.tool)
    const pattern = text(record.pattern ?? '', 512)
    const providerId = text(record.providerId ?? '', 128)
    const workspace = text(record.workspace ?? '', 1024)
    if (!id || ids.has(id) || !action || !tool || pattern === undefined || providerId === undefined || workspace === undefined) continue
    ids.add(id)
    rules.push({ id, action, tool, pattern, providerId, workspace, enabled: typeof record.enabled === 'boolean' ? record.enabled : true })
  }
  return rules
}

/** Built-in command groups: a pattern that is exactly one of these tokens stands for every command of that kind. */
export const COMMAND_GROUPS = [
  { token: '@git-read', id: 'command-group-git-read', label: 'Git read commands', examples: 'Such as status, log, diff and show.' },
  { token: '@git-write', id: 'command-group-git-write', label: 'Git write commands', examples: 'Such as commit, push, merge and checkout.' },
  { token: '@svn-read', id: 'command-group-svn-read', label: 'SVN read commands', examples: 'Such as status, log, diff and info.' },
  { token: '@svn-write', id: 'command-group-svn-write', label: 'SVN write commands', examples: 'Such as commit, update and merge.' },
] as const

/** A pattern as people read it: the group's name, or the pattern itself. */
export const commandPatternLabel = (pattern: string) => COMMAND_GROUPS.find((group) => group.token === pattern)?.label ?? pattern

/** The rule a turned-off command group switch saves. Any other rule about a group is an ordinary rule. */
export const commandGroupRule = (group: { id: string; token: string }): PermissionCommandRule =>
  ({ id: group.id, action: 'deny', tool: 'command', pattern: group.token, providerId: '', workspace: '', enabled: true })

export const isCommandGroupSwitch = (rule: PermissionCommandRule) =>
  COMMAND_GROUPS.some((group) => group.id === rule.id && group.token === rule.pattern) &&
  rule.action === 'deny' && rule.tool === 'command' && rule.enabled && !rule.providerId && !rule.workspace

/** Mirrors the native save checks so the editor can block an invalid rule before it is sent. */
export function permissionRuleError(rule: Pick<PermissionCommandRule, 'action' | 'tool' | 'pattern'> & { workspace?: string }): string {
  const pattern = rule.pattern.trim()
  const workspace = rule.workspace?.trim() ?? ''
  if (workspace && !/^(\/|\\\\|[A-Za-z]:[\\/])/.test(workspace)) return 'A workspace must be a full folder path.'
  if (rule.tool !== 'command' && pattern) return 'Only command rules take a pattern.'
  if (rule.tool === 'command') {
    if (!pattern) return 'A command rule needs a pattern.'
    if (/[\r\n]/.test(pattern)) return 'Rules must be a single line.'
    if (pattern.startsWith('@') && !COMMAND_GROUPS.some((group) => group.token === pattern)) return 'Unknown command group. Use @git-read, @git-write, @svn-read or @svn-write on its own.'
    if (pattern.length > 512) return 'A command pattern can be at most 512 characters.'
    if (/(^|[^\\])(;|&|\||<|>|\(|\)|\$\(|`)/.test(pattern.replace(/'[^']*'/g, ''))) return 'A pattern is one command: no ;, &&, |, redirection or $( ).'
  }
  if (rule.action === 'allow' && (rule.tool === 'any' || rule.tool === 'fetch' || rule.tool === 'other')) return 'Allow rules can target commands, read-only work or file edits only.'
  if (rule.action === 'allow' && rule.tool === 'command') {
    const first = pattern.split(/\s+/)[0] ?? ''
    if (!first || first === '**' || /[*?[/\\]/.test(first)) return 'An allow pattern must start with a program name.'
  }
  return ''
}

export interface AgentPermissions {
  workspaceAccess: string
  allowCommands?: string[]
  denyCommands?: string[]
  /** "read" for an agent imported from a read-only source; its access cannot be raised. */
  maxWorkspaceAccess?: string
}

/** Ready-made agent permissions. A listed command still follows the chat's permission level; any other command is refused. */
export const AGENT_PERMISSION_PRESETS = [
  { value: 'open', label: 'No limits of its own', description: 'Follows the chat’s permission level.', workspaceAccess: 'write', allowCommands: [], denyCommands: [] },
  { value: 'read-only', label: 'No file edits', description: 'Reads and searches. Never changes files.', workspaceAccess: 'read', allowCommands: [], denyCommands: [] },
  { value: 'git-read', label: 'Git read only', description: 'Runs only Git commands that read.', workspaceAccess: 'write', allowCommands: ['@git-read'], denyCommands: [] },
  { value: 'git-write', label: 'Git read and write', description: 'Runs only Git commands.', workspaceAccess: 'write', allowCommands: ['@git-read', '@git-write'], denyCommands: [] },
  { value: 'svn-read', label: 'SVN read only', description: 'Runs only SVN commands that read.', workspaceAccess: 'write', allowCommands: ['@svn-read'], denyCommands: [] },
  { value: 'svn-write', label: 'SVN read and write', description: 'Runs only SVN commands.', workspaceAccess: 'write', allowCommands: ['@svn-read', '@svn-write'], denyCommands: [] },
  { value: 'no-commands', label: 'No commands', description: 'Refuses every shell command.', workspaceAccess: 'write', allowCommands: [], denyCommands: ['**'] },
] as const

/** Typed lists hold one entry per line; blank lines and spaces around a command are not part of it. */
export const cleanCommandList = (patterns: readonly string[] | undefined) => (patterns ?? []).map((pattern) => pattern.trim()).filter(Boolean)
const sameSet = (left: readonly string[], right: readonly string[]) => left.length === right.length && left.every((item) => right.includes(item))

export function agentPermissionPreset(agent: AgentPermissions) {
  const allow = cleanCommandList(agent.allowCommands)
  const deny = cleanCommandList(agent.denyCommands)
  return AGENT_PERMISSION_PRESETS.find((preset) => preset.workspaceAccess === agent.workspaceAccess && sameSet(allow, preset.allowCommands) && sameSet(deny, preset.denyCommands))
}

/** The agent's limits in a few words for lists and pickers; empty when it has none. */
export function agentPermissionSummary(agent: AgentPermissions): string {
  const preset = agentPermissionPreset(agent)
  return preset ? (preset.value === 'open' ? '' : preset.label) : 'Custom command limits'
}

/** Why no chat could start this agent, in full and in short for a dialog footer; null when one can. `limitsRunHere` is the native answer for this computer. */
export function agentStartProblem(agent: AgentPermissions, limitsRunHere: boolean): { message: string; short: string } | null {
  if (!cleanCommandList(agent.allowCommands).length && !cleanCommandList(agent.denyCommands).length) return null
  if (agent.workspaceAccess === 'read' && agent.maxWorkspaceAccess === 'read') return {
    message: 'This agent cannot start: it was imported from a read-only source, and command limits need an agent that can change files. Remove the command limits.',
    short: 'Cannot start. Remove the command limits.',
  }
  if (agent.workspaceAccess === 'read') return {
    message: 'This agent cannot start: command limits need Can change files ticked. For an agent that never changes files, choose No file edits.',
    short: 'Cannot start. Tick Can change files or remove the command limits.',
  }
  if (!COPILOT_ENABLED) return {
    message: 'This agent cannot start: no provider in this build can enforce command limits. No file edits works more widely.',
    short: 'Cannot start here. Remove the command limits.',
  }
  return limitsRunHere ? null : {
    message: 'This agent cannot start with this setup. Command limits need Copilot CLI 1.0.112 on a Mac with Apple silicon, set to Prefer UAM, with its Shared setup and Central setup off. No file edits works more widely.',
    short: 'Cannot start here. Remove the command limits.',
  }
}

/** Mirrors the native checks on an agent's allowed or denied commands. */
export function agentCommandListError(patterns: readonly string[] | undefined, allow: boolean): string {
  const list = cleanCommandList(patterns)
  if (list.length > 32) return 'List at most 32 commands.'
  for (const [index, pattern] of list.entries()) {
    const error = permissionRuleError({ action: allow ? 'allow' : 'deny', tool: 'command', pattern })
    if (error) return `${pattern}: ${error}`
    if (list.indexOf(pattern) !== index) return `${commandPatternLabel(pattern)} is listed twice.`
  }
  return ''
}
