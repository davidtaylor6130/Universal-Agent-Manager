import type { Session } from '../types/session'

// Where each chat sits in one immutable list. A list that only replaced chats in place takes the index over, so a
// lookup costs the same with three chats and three thousand.
const positions = new WeakMap<Session[], Map<string, number>>()

function positionsOf(sessions: Session[]): Map<string, number> {
  let index = positions.get(sessions)
  if (!index) {
    index = new Map()
    for (let at = 0; at < sessions.length; at += 1) if (!index.has(sessions[at].id)) index.set(sessions[at].id, at)
    positions.set(sessions, index)
  }
  return index
}

export function sessionById(sessions: Session[], id: string | null | undefined): Session | undefined {
  const at = id ? positionsOf(sessions).get(id) : undefined
  return at === undefined ? undefined : sessions[at]
}

/** The list with these chats replaced in place, or appended when new; the same list when none of them changed. */
export function upsertSessions(sessions: Session[], changed: Session[]): Session[] {
  const index = positionsOf(sessions)
  let next = sessions
  for (const session of changed) {
    const at = index.get(session.id)
    if (at !== undefined && next[at] === session) continue
    if (next === sessions) next = sessions.slice()
    if (at === undefined) next.push(session)
    else next[at] = session
  }
  if (next !== sessions && next.length === sessions.length) positions.set(next, index)
  return next
}
