import { describe, expect, it } from 'vitest'
import { normalizeMemoryLevel, providerChatDefaultsForNewChat, sanitizeCppChat, sanitizeCppSettings, sanitizeProviderChatDefaults } from './sanitizers'
import { sessionFromCppChat } from './reconcile'
import { memoryLevelInForce } from '../../types/memory'

describe('native memory policy transport', () => {
  it('preserves Read Only while keeping legacy disabled concrete policies off', () => {
    expect(normalizeMemoryLevel(' readOnly ')).toBe('readOnly')
    expect(normalizeMemoryLevel('READONLY')).toBe('readOnly')
    expect(sanitizeCppChat({ id: 'chat', memoryLevel: 'readOnly', memoryEnabled: true })).toMatchObject({ memoryLevel: 'readOnly', memoryEnabled: true })
    expect(sanitizeProviderChatDefaults({ memoryLevel: 'readOnly', memoryEnabled: true })).toMatchObject({ memoryLevel: 'readOnly', memoryEnabled: true })
    expect(normalizeMemoryLevel('readOnly', false)).toBe('off')
    expect(normalizeMemoryLevel(undefined, false)).toBe('off')
    expect(normalizeMemoryLevel('invalid')).toBe('strict')
  })

  it('preserves Default markers and native effective enabled values for chats and providers', () => {
    for (const enabled of [false, true]) {
      expect(normalizeMemoryLevel(' Default ', enabled)).toBe('default')
      expect(sanitizeCppChat({ id: 'chat', memoryLevel: 'default', memoryEnabled: enabled })).toMatchObject({ memoryLevel: 'default', memoryEnabled: enabled })
      expect(sanitizeProviderChatDefaults({ memoryLevel: 'default', memoryEnabled: enabled })).toMatchObject({ memoryLevel: 'default', memoryEnabled: enabled })
    }
  })

  it('keeps inherited Off through session reconciliation and later native enabled changes', () => {
    const off = sanitizeCppChat({ id: 'chat', providerId: 'codex-cli', memoryLevel: 'default', memoryEnabled: false })!
    const first = sessionFromCppChat(off, undefined, [])
    expect(first).toMatchObject({ memoryLevel: 'default', memoryEnabled: false })
    const on = sanitizeCppChat({ id: 'chat', providerId: 'codex-cli', memoryLevel: 'default', memoryEnabled: true })!
    expect(sessionFromCppChat(on, first, [])).toMatchObject({ memoryLevel: 'default', memoryEnabled: true })
  })

  it('carries the level in force separately from the choice, and a change to it reaches the chat', () => {
    const strict = sanitizeCppChat({ id: 'chat', providerId: 'codex-cli', memoryLevel: 'default', memoryEnabled: true, memoryLevelInForce: 'strict' })!
    const first = sessionFromCppChat(strict, undefined, [])
    expect(first).toMatchObject({ memoryLevel: 'default', memoryLevelInForce: 'strict' })
    const readOnly = sanitizeCppChat({ id: 'chat', providerId: 'codex-cli', memoryLevel: 'default', memoryEnabled: true, memoryLevelInForce: 'readOnly' })!
    expect(sessionFromCppChat(readOnly, first, [])).toMatchObject({ memoryLevel: 'default', memoryLevelInForce: 'readOnly' })
    expect(sanitizeCppChat({ id: 'chat', memoryLevel: 'default' })!.memoryLevelInForce).toBeUndefined()
  })

  it('names the level in force, using the app default only until the app reports one', () => {
    expect(memoryLevelInForce({ memoryLevel: 'default', memoryEnabled: true, memoryLevelInForce: 'readOnly' }, 'open')).toBe('readOnly')
    expect(memoryLevelInForce({ memoryLevel: 'default', memoryEnabled: true }, 'open')).toBe('open')
    expect(memoryLevelInForce({ memoryLevel: 'default', memoryEnabled: false }, 'open')).toBe('off')
    expect(memoryLevelInForce({ memoryLevel: 'balanced' }, 'off')).toBe('balanced')
    expect(memoryLevelInForce({}, 'off')).toBe('strict')
  })

  it('keeps app defaults concrete and provider Default selections intact for new chats', () => {
    expect(sanitizeCppSettings({ memoryLevelDefault: 'default', memoryEnabledDefault: true })).toMatchObject({ memoryLevelDefault: 'strict', memoryEnabledDefault: true })
    expect(sanitizeCppSettings({ memoryLevelDefault: 'default', memoryEnabledDefault: false })).toMatchObject({ memoryLevelDefault: 'off', memoryEnabledDefault: false })
    expect(sanitizeCppSettings({ memoryLevelDefault: 'readOnly', memoryEnabledDefault: true })).toMatchObject({ memoryLevelDefault: 'readOnly', memoryEnabledDefault: true })
    const provider = sanitizeProviderChatDefaults({ memoryLevel: 'default', memoryEnabled: false })
    expect(providerChatDefaultsForNewChat({ providerChatDefaults: { 'codex-cli': provider }, memoryEnabledDefault: true, memoryLevelDefault: 'open' }, 'codex-cli')).toMatchObject({ memoryLevel: 'default', memoryEnabled: false })
  })
})
