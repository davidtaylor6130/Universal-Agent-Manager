import { describe, expect, it } from 'vitest'
import { AGENT_PERMISSION_PRESETS, agentCommandListError, agentPermissionSummary, agentStartProblem, permissionRuleError, sanitizePermissionCommandRules } from './permissionRules'

describe('permission rules', () => {
  it('drops malformed, duplicate and multi-line rules instead of repairing them', () => {
    const rules = sanitizePermissionCommandRules([
      { id: 'a', action: 'deny', tool: 'command', pattern: 'rm', enabled: false },
      { id: 'a', action: 'deny', tool: 'command', pattern: 'mv' },
      { id: 'b', action: 'approve', tool: 'command', pattern: 'rm' },
      { id: 'c', action: 'ask', tool: 'shell', pattern: 'rm' },
      { id: 'd', action: 'ask', tool: 'command', pattern: 'rm\nls' },
      { id: 'e', action: 'allow', tool: 'readOnly' },
      'not a rule',
    ])
    expect(rules).toEqual([
      { id: 'a', action: 'deny', tool: 'command', pattern: 'rm', providerId: '', workspace: '', enabled: false },
      { id: 'e', action: 'allow', tool: 'readOnly', pattern: '', providerId: '', workspace: '', enabled: true },
    ])
    expect(sanitizePermissionCommandRules({})).toEqual([])
  })

  it('mirrors the native save checks', () => {
    expect(permissionRuleError({ action: 'deny', tool: 'command', pattern: 'git ** push ** --force*' })).toBe('')
    expect(permissionRuleError({ action: 'ask', tool: 'command', pattern: 'npm test; rm' })).not.toBe('')
    expect(permissionRuleError({ action: 'ask', tool: 'command', pattern: 'npm $(rm)' })).not.toBe('')
    expect(permissionRuleError({ action: 'ask', tool: 'command', pattern: "grep 'a;b'" })).toBe('')
    expect(permissionRuleError({ action: 'allow', tool: 'any', pattern: '' })).not.toBe('')
    expect(permissionRuleError({ action: 'allow', tool: 'fetch', pattern: '' })).not.toBe('')
    expect(permissionRuleError({ action: 'allow', tool: 'command', pattern: '*' })).not.toBe('')
    expect(permissionRuleError({ action: 'allow', tool: 'command', pattern: 'npm test' })).toBe('')
    expect(permissionRuleError({ action: 'deny', tool: 'edit', pattern: 'x' })).not.toBe('')
    expect(permissionRuleError({ action: 'deny', tool: 'command', pattern: 'npm (x)' })).not.toBe('')
    expect(permissionRuleError({ action: 'allow', tool: 'command', pattern: './npm test' })).not.toBe('')
    expect(permissionRuleError({ action: 'deny', tool: 'command', pattern: 'rm', workspace: 'project' })).not.toBe('')
    expect(permissionRuleError({ action: 'deny', tool: 'command', pattern: 'rm', workspace: '~/project' })).not.toBe('')
    expect(permissionRuleError({ action: 'deny', tool: 'command', pattern: 'rm', workspace: '/work/project' })).toBe('')
    expect(permissionRuleError({ action: 'deny', tool: 'command', pattern: 'rm', workspace: 'C:\\work' })).toBe('')
  })

  it('reads quotes and escapes like the native check', () => {
    const error = (pattern: string, action: 'allow' | 'deny' = 'deny') => permissionRuleError({ action, tool: 'command', pattern })
    for (const pattern of ['git commit -m "a;b"', 'rg "foo|bar" **', 'echo "a > b"', 'echo "it\'s (ok)"', 'echo "a\\"; b"', "echo 'a\"; b'", 'echo a\\;b', 'echo "$X; b"', 'echo "\\$(x)"', 'echo "\\`"', 'echo ${X;-y}']) {
      expect(error(pattern), pattern).toBe('')
      expect(error(pattern, 'allow'), pattern).toBe('')
      expect(agentCommandListError([pattern], false), pattern).toBe('')
    }
    for (const pattern of ['echo "a', "echo 'a", 'echo "a\\"', `echo "a" 'b`, 'echo "a\' b']) expect(error(pattern), pattern).toBe('Close every quote in the pattern.')
    for (const pattern of ['echo "a";b', 'echo "$(rm)"', 'echo "`rm`"', 'echo a\\\\;b', `echo "it's" ; echo "it's"`, 'echo "a" > b', '\\']) expect(error(pattern), pattern).toContain('A pattern is one command')
    // The program name is what the quotes hold.
    expect(error('n\\pm test', 'allow')).toBe('')
    for (const pattern of ['"my tool/run"', '"**" test']) expect(error(pattern, 'allow'), pattern).toBe('An allow pattern must start with a program name.')
    expect(error('"@team" x')).toBe('')
    // Native counts bytes.
    expect(error('é'.repeat(256))).toBe('')
    expect(error('é'.repeat(257))).toContain('at most 512')
  })

  it('accepts only whole known command groups', () => {
    for (const action of ['allow', 'deny'] as const) expect(permissionRuleError({ action, tool: 'command', pattern: '@svn-write' })).toBe('')
    for (const pattern of ['@git', '@git-write push']) expect(permissionRuleError({ action: 'deny', tool: 'command', pattern })).toContain('Unknown command group.')
  })

  it('names an agent by its ready-made permissions and keeps those lists valid', () => {
    for (const preset of AGENT_PERMISSION_PRESETS) {
      expect(agentPermissionSummary(preset as never)).toBe(preset.value === 'open' ? '' : preset.label)
      expect(agentCommandListError(preset.allowCommands, true) + agentCommandListError(preset.denyCommands, false)).toBe('')
    }
    expect(agentPermissionSummary({ workspaceAccess: 'write', allowCommands: ['@git-write', '@git-read'] })).toBe('Git read and write')
    expect(agentPermissionSummary({ workspaceAccess: 'write', denyCommands: ['rm'] })).toBe('Custom command limits')
    expect(agentCommandListError(['rm', ' rm '], false)).toBe('rm is listed twice.')
    expect(agentCommandListError(Array.from({ length: 33 }, (_, index) => `tool${index}`), false)).toBe('List at most 32 commands.')
  })
  it('says when no chat could start an agent', () => {
    expect(agentStartProblem({ workspaceAccess: 'read' }, false)).toBeNull()
    expect(agentStartProblem({ workspaceAccess: 'write', allowCommands: [' '] }, false)).toBeNull()
    expect(agentStartProblem({ workspaceAccess: 'write', allowCommands: ['@git-read'] }, true)).toBeNull()
    expect(agentStartProblem({ workspaceAccess: 'write', denyCommands: ['rm'] }, false)?.short).toBe('Cannot start here. Remove the command limits.')
    expect(agentStartProblem({ workspaceAccess: 'read', allowCommands: ['ls'] }, true)?.short).toContain('Tick Can change files')
    // An imported read-only agent cannot get that tick, so it is only told what it can do.
    const imported = agentStartProblem({ workspaceAccess: 'read', maxWorkspaceAccess: 'read', denyCommands: ['**'] }, true)!
    expect(imported.short).toBe('Cannot start. Remove the command limits.')
    expect(imported.message).toContain('Remove the command limits.')
    expect(imported.message).not.toContain('ticked')
  })
})
