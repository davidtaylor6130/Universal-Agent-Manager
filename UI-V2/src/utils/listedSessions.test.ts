import { describe, expect, it } from 'vitest'
import type { Session } from '../types/session'
import { listedSessions } from './listedSessions'

const at = (seconds: number) => new Date(seconds * 1000)
const chat = (id: string, extra: Partial<Session> = {}): Session =>
  ({ id, name: id, viewMode: 'chat', folderId: null, providerId: 'codex-cli', createdAt: at(0), updatedAt: at(1), interactionAt: at(1), ...extra })

describe('the listed chats', () => {
  it('stay the same list while a reply streams, and change with anything a list shows', () => {
    const idle = chat('idle')
    const first = listedSessions([chat('streaming'), idle])
    const streaming = { updatedAt: at(9), messageCount: 4, messagesDigest: 'later', createdAt: at(0) }
    expect(listedSessions([chat('streaming', streaming), idle])).toBe(first)

    const renamed = listedSessions([chat('streaming', { ...streaming, name: 'Renamed' }), idle])
    expect(renamed).not.toBe(first)
    expect(renamed[0].name).toBe('Renamed')
    expect(renamed[1]).toBe(first[1])

    const answered = listedSessions([chat('streaming', { ...streaming, name: 'Renamed', interactionAt: at(20) }), idle])
    expect(answered[0].interactionAt).toEqual(at(20))
    expect(listedSessions([idle, chat('streaming', { ...streaming, name: 'Renamed', interactionAt: at(20) })]).map((session) => session.id)).toEqual(['idle', 'streaming'])
  })

  it('follow updatedAt for a chat that has no interaction time to be ordered by', () => {
    const first = listedSessions([chat('old', { interactionAt: null })])
    const later = listedSessions([chat('old', { interactionAt: null, updatedAt: at(9) })])
    expect(later).not.toBe(first)
    expect(later[0].updatedAt).toEqual(at(9))
  })
})
