import type { WorktreeCleanupQuestion } from '../store/cpp/types'

const counted = (count: number, one: string, many: string) => `${count} ${count === 1 ? one : many}`

/** The name a worktree goes by: its chat, or its folder when no chat uses it. */
export function worktreeCleanupName(question: WorktreeCleanupQuestion, chatName?: string) {
  return chatName || question.folder.split(/[\\/]/).filter(Boolean).pop() || question.folder
}

/** Why it was not removed by itself, such as "3 changed files, 1 commit on no other branch". */
export function worktreeCleanupReason(question: WorktreeCleanupQuestion) {
  if (question.savedCopy) return `${counted(question.changedCount, 'saved file', 'saved files')} from a deleted chat${question.commits > 0 ? `, ${counted(question.commits, 'commit', 'commits')} on no branch` : ''}`
  return [
    question.changedCount > 0 && counted(question.changedCount, 'changed file', 'changed files'),
    question.commits > 0 && `${counted(question.commits, 'commit', 'commits')} on no other branch`,
    question.ignoredCount > 0 && counted(question.ignoredCount, 'ignored file', 'ignored files'),
  ].filter(Boolean).join(', ')
}
