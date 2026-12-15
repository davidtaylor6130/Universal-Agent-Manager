import { beforeEach, describe, expect, it, vi } from 'vitest'
import { createSessionsSlice } from './sessionsSlice'
import { sendToCEF } from '../../ipc/cefBridge'
import { sanitizeSvnGitMirrorWorkspaces, sanitizeVcsStorageSettings } from '../cpp/sanitizers'
import type { AppState } from '../storeTypes'
vi.mock('../../ipc/cefBridge', async (original) => ({ ...await original<typeof import('../../ipc/cefBridge')>(), isCefContext: () => true, sendToCEF: vi.fn() }))

describe('SVN through Git bridge actions', () => {
  beforeEach(() => vi.resetAllMocks())
  const actions = () => createSessionsSlice(vi.fn(), () => ({}) as unknown as AppState, true)

  it('reads the mirror state and drops malformed commits', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, mirror: true, svnPath: 'trunk', branch: 'uam/chat-1', revision: 42,
      commits: [{ commit: 'a1', subject: 'Fix the parser', files: ['src/a.c', 3, ''] }, { subject: 'no id' }, 'junk'] } as never)
    await expect(actions().getSvnMirrorState('chat-1')).resolves.toEqual({ ok: true, error: '', mirror: true, svnPath: 'trunk', branch: 'uam/chat-1', revision: 42,
      commits: [{ commit: 'a1', subject: 'Fix the parser', files: ['src/a.c'] }] })
    expect(sendToCEF).toHaveBeenLastCalledWith({ action: 'getSvnMirrorState', payload: { chatId: 'chat-1' } }, false)
  })

  it('reports a refused state read as not in this mode, with native wording', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: false, error: 'The mirror is locked by another step.', requestId: 'r' })
    await expect(actions().getSvnMirrorState('chat-1')).resolves.toMatchObject({ ok: false, mirror: false, error: 'The mirror is locked by another step.' })
  })

  it('sends Pull with its request id and reads the imported revisions', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, imported: [5, 6, 7], revision: 7 } as never)
    await expect(actions().pullSvnMirror('chat-1', 'pull-1')).resolves.toEqual({ ok: true, error: '', imported: [5, 6, 7], revision: 7 })
    expect(sendToCEF).toHaveBeenLastCalledWith({ action: 'pullSvnMirror', payload: { chatId: 'chat-1', requestId: 'pull-1' } }, false)
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: false, error: 'SVN could not be reached.' } as never)
    await expect(actions().pullSvnMirror('chat-1', 'pull-2')).resolves.toMatchObject({ ok: false, error: 'SVN could not be reached.', imported: [] })
  })

  it('publishes exactly the listed commits in order and reads changed', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, published: [{ commit: 'a1', revision: 12 }, { commit: 'b2', revision: 13 }] } as never)
    await expect(actions().publishSvnMirror('chat-1', ['a1', 'b2'])).resolves.toEqual({ ok: true, error: '', published: [{ commit: 'a1', revision: 12 }, { commit: 'b2', revision: 13 }], changed: false })
    expect(sendToCEF).toHaveBeenLastCalledWith({ action: 'publishSvnMirror', payload: { chatId: 'chat-1', commits: ['a1', 'b2'] } }, false)
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, published: [], changed: true } as never)
    await expect(actions().publishSvnMirror('chat-1', ['a1'])).resolves.toMatchObject({ ok: true, published: [], changed: true })
  })

  it('never sends an empty Publish', async () => {
    await expect(actions().publishSvnMirror('chat-1', [])).resolves.toMatchObject({ ok: false })
    expect(sendToCEF).not.toHaveBeenCalled()
  })
})

describe('SVN through Git settings', () => {
  it('keeps a valid directory list and rejects an invalid one whole', () => {
    expect(sanitizeVcsStorageSettings({ svnGitMirrorWorkspaces: ['/work/a', 'C:\\work\\b', '/work/a'] }).svnGitMirrorWorkspaces).toEqual(['/work/a', 'C:\\work\\b'])
    expect(sanitizeSvnGitMirrorWorkspaces(['/work/a', ''])).toBeUndefined()
    expect(sanitizeSvnGitMirrorWorkspaces(['/work/a\nb'])).toBeUndefined()
    expect(sanitizeSvnGitMirrorWorkspaces(['/'.repeat(4097)])).toBeUndefined()
    expect(sanitizeSvnGitMirrorWorkspaces(Array.from({ length: 65 }, (_, index) => `/w/${index}`))).toBeUndefined()
    expect(sanitizeVcsStorageSettings({ svnGitMirrorWorkspaces: 'not a list' })).not.toHaveProperty('svnGitMirrorWorkspaces')
  })
})
