import { useMemo, type DependencyList } from 'react'
import { shallow } from 'zustand/shallow'
import { useAppStore } from '../store/useAppStore'
import type { AppState } from '../store/storeTypes'
import type { Session } from '../types/session'
import { listedSessions } from '../utils/listedSessions'

/** Something worked out over every chat: read again only when the chat list changes, not on every token, key or state patch. */
export function useListedSessions<T>(pick: (sessions: Session[]) => T, deps: DependencyList): T {
  const select = useMemo(() => {
    let read: { sessions: Session[]; value: T } | undefined
    return (state: AppState) => {
      const sessions = listedSessions(state.sessions)
      if (read?.sessions === sessions) return read.value
      const value = pick(sessions)
      read = { sessions, value: read && shallow(read.value, value) ? read.value : value }
      return read.value
    }
  }, deps)
  return useAppStore(select)
}
