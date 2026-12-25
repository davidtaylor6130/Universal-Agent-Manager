import { describe, expect, it } from 'vitest'
import type { Session } from '../types/session'
import { changedKeys, draftRecord } from './draftRecord'
import { sessionById, upsertSessions } from './sessionIndex'

const at = (seconds: number) => new Date(seconds * 1000)
/** A chat that counts how often its id is read. */
const reads = { id: 0 }
function chat(id: string, extra: Partial<Session> = {}): Session {
  return Object.defineProperty({ name: id, viewMode: 'chat', folderId: null, providerId: 'codex-cli', createdAt: at(0), updatedAt: at(1), interactionAt: at(1), ...extra },
    'id', { enumerable: true, get: () => { reads.id += 1; return id } }) as Session
}

describe('the chat index', () => {
  it('finds and replaces a chat without reading the others once the list is indexed', () => {
    let sessions = Array.from({ length: 1000 }, (_, index) => chat(`chat-${index}`))
    expect(sessionById(sessions, 'chat-999')).toBe(sessions[999])
    reads.id = 0
    for (let patch = 0; patch < 50; patch += 1) {
      const next = chat('chat-500', { messageCount: patch })
      sessions = upsertSessions(sessions, [next])
      expect(sessionById(sessions, 'chat-500')).toBe(next)
      expect(sessionById(sessions, 'missing')).toBeUndefined()
    }
    expect(reads.id).toBeLessThanOrEqual(50)
  })

  it('appends a new chat, keeps the order of the rest and leaves an unchanged list alone', () => {
    const sessions = [chat('a'), chat('b')]
    const added = chat('c')
    const next = upsertSessions(sessions, [added])
    expect(next.map((session) => session.id)).toEqual(['a', 'b', 'c'])
    expect(sessionById(next, 'c')).toBe(added)
    expect(sessionById(sessions, 'c')).toBeUndefined()
    expect(upsertSessions(next, [added])).toBe(next)
  })
})

describe('a draft of a per-chat map', () => {
  it('copies only on a real change and says which entries differ', () => {
    const current: Record<string, number> = { a: 1, b: 2, c: 3 }
    const same = draftRecord(current)
    same.set('a', 1)
    same.delete('missing')
    expect(same.result()).toBe(current)

    const draft = draftRecord(current)
    draft.set('a', 5)
    draft.delete('b')
    draft.set('new', 7)
    const next = draft.result()
    expect(next).toEqual({ a: 5, c: 3, new: 7 })
    expect(current).toEqual({ a: 1, b: 2, c: 3 })
    expect([...changedKeys(current, next)!].sort()).toEqual(['a', 'b', 'new'])
    expect([...changedKeys(next, next)!]).toEqual([])
    // Nothing is known about a map copied some other way, or one two changes back.
    expect(changedKeys(current, { ...next })).toBeUndefined()
    const later = draftRecord(next)
    later.set('c', 4)
    expect(changedKeys(current, later.result())).toBeUndefined()
  })
})
