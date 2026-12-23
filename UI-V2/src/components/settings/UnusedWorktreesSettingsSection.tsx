import { useState } from 'react'
import { Button, ConfirmDialog } from '../ui'
import { useAppStore } from '../../store/useAppStore'
import type { WorktreeCleanupAnswer, WorktreeCleanupQuestion } from '../../store/cpp/types'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { worktreeCleanupName, worktreeCleanupReason } from '../../utils/worktreeCleanup'
import { SettingRow, SettingsSection } from './SettingsPrimitives'

const DONE = { keep: 'Worktree kept.', remove: 'Worktree removed.', saveChanges: 'Changed files saved and worktree removed.' } as const

function FileNames({ title, names, count }: { title: string; names: string[]; count: number }) {
  if (count === 0) return null
  return <div className="mt-2">
    <div className="font-medium">{title}</div>
    <ul className="m-0 mt-1 max-h-40 list-none overflow-y-auto p-0 font-mono text-xs" tabIndex={0} aria-label={title}>
      {names.map((name) => <li key={name} style={{ overflowWrap: 'anywhere' }}>{name}</li>)}
      {count > names.length && <li>and {count - names.length} more</li>}
    </ul>
  </div>
}

/** Unused worktrees that hold work. Nothing here is removed without an answer, and no answer keeps it. */
export function UnusedWorktreesSettingsSection() {
  const questions = useAppStore((state) => state.worktreeCleanup.questions)
  const sessions = useAppStore((state) => state.sessions)
  const answerQuestion = useAppStore((state) => state.answerWorktreeCleanup)
  const [confirm, setConfirm] = useState<{ question: WorktreeCleanupQuestion; answer: 'remove' | 'saveChanges' } | null>(null)
  const [busyId, setBusyId] = useState('')
  const [error, setError] = useState('')
  const nameOf = (question: WorktreeCleanupQuestion) => worktreeCleanupName(question, sessions.find((session) => session.id === question.chatId)?.name)
  const answer = async (question: WorktreeCleanupQuestion, choice: Exclude<WorktreeCleanupAnswer, 'told'>) => {
    if (busyId) return
    setBusyId(question.id); setError('')
    const refused = await answerQuestion(question, choice).catch(() => 'UAM could not carry out your answer.')
    setBusyId('')
    if (refused && choice !== 'keep') { setError(refused); return }
    if (refused) reportAppFailure('The answer was not saved.', refused)
    else reportAppNotice(question.savedCopy && choice === 'remove' ? 'Saved files removed.' : question.savedCopy ? 'Saved files kept.' : DONE[choice], 'success')
    setConfirm(null)
  }
  if (questions.length === 0 && !confirm) return null
  const asked = confirm?.question
  const removing = confirm?.answer === 'remove'
  return <>
    <SettingsSection title="Unused worktrees with work in them" description="Nothing here is removed unless you choose it.">
      {questions.map((question) => {
        const name = nameOf(question)
        return <SettingRow key={question.id} title={name} description={worktreeCleanupReason(question)} status={question.folder}
          control={<div className="flex flex-wrap justify-end gap-2">
            <Button size="sm" disabled={Boolean(busyId)} aria-label={`Keep ${name}`} onClick={() => void answer(question, 'keep')}>Keep</Button>
            {question.chatId && question.ignoredCount === 0 && !question.submodules && <Button size="sm" disabled={Boolean(busyId)} aria-label={`Keep only the changed files of ${name}`} onClick={() => { setError(''); setConfirm({ question, answer: 'saveChanges' }) }}>Keep only the changed files</Button>}
            <Button size="sm" variant="danger" disabled={Boolean(busyId) || question.shared || question.submodules || question.ignoredCount > question.ignored.length} aria-label={`Remove ${name}`} onClick={() => { setError(''); setConfirm({ question, answer: 'remove' }) }}>Remove…</Button>
          </div>}>
          {question.submodules && <p className="m-0 text-xs" style={{ color: 'var(--text-3)' }}>It holds submodules, which UAM cannot check completely. Remove it yourself if nothing in them matters.</p>}
          {question.shared && <p className="m-0 text-xs" style={{ color: 'var(--text-3)' }}>More than one chat uses it. Delete the other chats to remove it here.</p>}
          {question.ignoredCount > question.ignored.length && <p className="m-0 text-xs" style={{ color: 'var(--text-3)' }}>It holds too many ignored files to name here. Remove it yourself if none of them matter.</p>}
        </SettingRow>
      })}
    </SettingsSection>
    <ConfirmDialog open={Boolean(confirm)} settingsOwned tone={removing ? 'danger' : 'primary'} busy={Boolean(busyId)} error={error}
      title={asked?.savedCopy ? 'Remove these saved files?' : removing ? 'Remove this worktree?' : 'Keep only the changed files?'}
      confirmLabel={asked?.savedCopy ? 'Remove saved files' : removing ? 'Remove worktree' : 'Save files and remove folder'}
      onCancel={() => setConfirm(null)}
      onConfirm={() => { if (confirm) void answer(confirm.question, confirm.answer) }}>
      {asked && (removing ? <>
        <p className="m-0">“{nameOf(asked)}”: {asked.savedCopy ? asked.changed.length > 0 ? 'the saved files below are' : 'its saved files are' : asked.changedCount + asked.ignoredCount > 0 ? 'the folder and the files below are' : 'the folder is'} deleted. This cannot be undone.{asked.chatId && ' The chat stays and works in its original folder from then on.'}</p>
        {(!asked.savedCopy || asked.changed.length > 0) && <FileNames title={asked.savedCopy ? 'Saved files' : 'Changed files'} names={asked.changed} count={asked.changedCount} />}
        <FileNames title="Ignored files" names={asked.ignored} count={asked.ignoredCount} />
        {asked.commits > 0 && <p className="m-0 mt-2">{asked.savedCopy
          ? `${asked.commits === 1 ? 'One commit is' : `${asked.commits} commits are`} on no branch and deleted too.`
          : `Its ${asked.commits === 1 ? 'commit stays' : `${asked.commits} commits stay`} on branch ${asked.branch}${asked.snapshot ? ' in UAM’s own copy of the folder' : ''}.`}</p>}
      </> : <p className="m-0">UAM saves the changed files and commits of “{nameOf(asked)}”, checks the copy, then removes the folder. Restore it from the chat before you continue there. If anything cannot be saved exactly, the whole worktree stays.</p>)}
    </ConfirmDialog>
  </>
}
