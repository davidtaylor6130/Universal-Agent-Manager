import { useEffect } from 'react'
import { useAppStore, type AcpPendingUserInput } from '../../store/useAppStore'
import type { Session } from '../../types/session'
import { createQuestionMemory, type QuestionMemory } from './QuestionInput'

/**
 * Unsubmitted answers to pending questions, kept in this window's memory only. Chat and CLI View unmount on every chat
 * or view switch, so the answers live here until native clears the question; they are never written to storage.
 */
const memories = new Map<string, { chatId: string; secretIds: string[]; memory: QuestionMemory }>()
let stopWatching: (() => void) | undefined

export const questionKeyFor = (chat: Pick<Session, 'id' | 'createdAt'>, input: Pick<AcpPendingUserInput, 'requestId' | 'itemId'>) =>
  JSON.stringify([chat.id, chat.createdAt.getTime(), input.requestId, input.itemId])

// Once a chat has no pending question its answers are dropped, even while the chat is not shown, so a provider that
// reuses a request id (Copilot's JSON-RPC ids restart with the runtime) opens a fresh, answerable question. A question
// that only gives way to another one (a UAM approval arriving meanwhile) keeps its answers.
function dropSettled() {
  const bindings = useAppStore.getState().acpBindingBySessionId
  for (const [key, entry] of memories) if (!bindings[entry.chatId]?.pendingUserInput) memories.delete(key)
  if (memories.size === 0) { stopWatching?.(); stopWatching = undefined }
}

function memoryFor(chat: Session, input: AcpPendingUserInput): QuestionMemory {
  const key = questionKeyFor(chat, input)
  let entry = memories.get(key)
  if (!entry) {
    entry = { chatId: chat.id, secretIds: input.questions.filter((question) => question.isSecret).map((question) => question.id), memory: createQuestionMemory() }
    memories.set(key, entry)
    stopWatching ??= useAppStore.subscribe((state, previous) => { if (state.acpBindingBySessionId !== previous.acpBindingBySessionId) dropSettled() })
  }
  return entry.memory
}

/** The pending question's answer state, shared by every form the question takes. Secret answers do not outlive the view. */
export function useQuestionMemory(chat: Session, input: AcpPendingUserInput | null | undefined): QuestionMemory | undefined {
  useEffect(() => () => {
    for (const { chatId, secretIds, memory } of memories.values())
      if (chatId === chat.id && secretIds.length > 0) memory.drafts = Object.fromEntries(Object.entries(memory.drafts).filter(([id]) => !secretIds.includes(id)))
  }, [chat.id])
  return input ? memoryFor(chat, input) : undefined
}
