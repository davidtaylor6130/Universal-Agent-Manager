import { describe, expect, it } from 'vitest'
import { sanitizeCppAppState, sanitizeCppStatePatch, sanitizeDeletionProgress } from './sanitizers'

describe('deletion progress contract', () => {
  it('keeps well-formed progress and drops the optional fields when absent', () => {
    expect(sanitizeDeletionProgress({ requestId: 'r1', completed: 3, total: 12, currentLabel: 'alpha' }))
      .toEqual({ requestId: 'r1', completed: 3, total: 12, currentLabel: 'alpha' })
    expect(sanitizeDeletionProgress({ completed: 0, total: 1 })).toEqual({ completed: 0, total: 1 })
  })

  it.each([
    undefined,
    null,
    'x',
    {},
    { completed: 1 },
    { completed: NaN, total: 2 },
    { completed: 1, total: Infinity },
    { completed: -1, total: 2 },
    { completed: 1, total: -2 },
    { completed: 3, total: 2 },
    { completed: '1', total: '2' },
  ])('rejects invalid progress %j', (value) => {
    expect(sanitizeDeletionProgress(value)).toBeUndefined()
  })

  it('passes progress through the full app state sanitizer', () => {
    expect(sanitizeCppAppState({ deletionProgress: { completed: 2, total: 5 } })?.deletionProgress)
      .toEqual({ completed: 2, total: 5 })
    expect(sanitizeCppAppState({ deletionProgress: { completed: 9, total: 5 } })?.deletionProgress).toBeUndefined()
    expect(sanitizeCppAppState({})?.deletionProgress).toBeUndefined()
  })

  it('tells ended progress from unchanged progress in a patch', () => {
    expect(sanitizeCppStatePatch({ stateRevision: 2, deletionProgress: { completed: 2, total: 5, currentLabel: 'alpha' } })?.deletionProgress)
      .toEqual({ completed: 2, total: 5, currentLabel: 'alpha' })
    expect(sanitizeCppStatePatch({ stateRevision: 2, deletionProgress: null })?.deletionProgress).toBeNull()
    expect(sanitizeCppStatePatch({ stateRevision: 2 })?.deletionProgress).toBeUndefined()
    expect(sanitizeCppStatePatch({ stateRevision: 2, deletionProgress: { completed: 9, total: 5 } })?.deletionProgress).toBeUndefined()
  })
})

describe('unfinished deletion contract', () => {
  const pending = { detail: 'Chat “Alpha”: /tmp/a could not be removed.\nWorkspace “Beta”: access denied.', attempt: 2, retrying: true }

  it('keeps a well-formed unfinished deletion in full state and patches', () => {
    expect(sanitizeCppAppState({ pendingDeletion: pending })?.pendingDeletion).toEqual(pending)
    expect(sanitizeCppStatePatch({ stateRevision: 2, pendingDeletion: pending })?.pendingDeletion).toEqual(pending)
  })

  it('tells a cleared unfinished deletion from an unchanged one in a patch', () => {
    expect(sanitizeCppStatePatch({ stateRevision: 2, pendingDeletion: null })?.pendingDeletion).toBeNull()
    expect(sanitizeCppStatePatch({ stateRevision: 2 })?.pendingDeletion).toBeUndefined()
    expect(sanitizeCppAppState({})?.pendingDeletion).toBeNull()
  })

  it.each([
    'x',
    [],
    {},
    { attempt: 1, retrying: false },
    { detail: ' ', attempt: 1, retrying: false },
    { detail: 'x', attempt: 0, retrying: false },
    { detail: 'x', attempt: 1.5, retrying: false },
    { detail: 'x', attempt: '1', retrying: false },
  ])('drops the malformed unfinished deletion %j', (value) => {
    expect(sanitizeCppAppState({ pendingDeletion: value })?.pendingDeletion).toBeNull()
    expect(sanitizeCppStatePatch({ stateRevision: 2, pendingDeletion: value })?.pendingDeletion).toBeUndefined()
  })
})
