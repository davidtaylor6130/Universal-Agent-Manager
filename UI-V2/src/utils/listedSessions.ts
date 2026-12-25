import type { Session } from '../types/session'
import { sessionById } from './sessionIndex'

// A streaming reply moves these on every state patch. No sidebar order, filter or label is worked out from them.
const UNLISTED_FIELDS = new Set<string>(['messageCount', 'messagesDigest', 'userMessageIndices', 'memoryLastProcessedMessageCount', 'memoryLastProcessedAt'])

function sameListing(previous: Session, next: Session): boolean {
  const before = previous as unknown as Record<string, unknown>
  const after = next as unknown as Record<string, unknown>
  for (const field of new Set([...Object.keys(before), ...Object.keys(after)])) {
    const [a, b] = [before[field], after[field]]
    if (Object.is(a, b) || UNLISTED_FIELDS.has(field)) continue
    // Chats are ordered by interactionAt; updatedAt stands in only for a chat without one. A row that shows its age reads it itself.
    if (field === 'updatedAt' && next.interactionAt) continue
    if (a instanceof Date && b instanceof Date && a.getTime() === b.getTime()) continue
    return false
  }
  return true
}

let source: Session[] = []
let listed: Session[] = []

/** The chats as the sidebar lists them: the same list, holding the same chats, until something the sidebar shows changes. */
export function listedSessions(sessions: Session[]): Session[] {
  if (sessions === source) return listed
  let changed = sessions.length !== listed.length
  const next = sessions.map((session, at) => {
    const known = source[at]?.id === session.id ? listed[at] : sessionById(listed, session.id)
    const kept = known && (session === source[at] || sameListing(known, session)) ? known : session
    if (kept !== listed[at]) changed = true
    return kept
  })
  source = sessions
  if (changed) listed = next
  return listed
}
