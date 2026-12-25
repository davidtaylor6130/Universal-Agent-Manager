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
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, mirror: true, svnPath: 'branches/rel-1.0', upstream: 'svn/branches/rel-1%2E0', branch: 'uam/chat-1', revision: 42,
      commits: [{ commit: 'a1', subject: 'Fix the parser', files: ['src/a.c', 3, ''] }, { subject: 'no id' }, 'junk'] } as never)
    await expect(actions().getSvnMirrorState('chat-1')).resolves.toEqual({ ok: true, error: '', mirror: true, svnPath: 'branches/rel-1.0', upstream: 'svn/branches/rel-1%2E0', branch: 'uam/chat-1', revision: 42, rebaseRequired: false, rebaseCommand: '',
      commits: [{ commit: 'a1', subject: 'Fix the parser', files: ['src/a.c'] }] })
    expect(sendToCEF).toHaveBeenLastCalledWith({ action: 'getSvnMirrorState', payload: { chatId: 'chat-1' } }, false)
  })

  it('reads rebaseRequired and then lists no commits', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, mirror: true, svnPath: 'branches/feat', revision: 9, rebaseRequired: true, commits: [{ commit: 'a1', subject: 's', files: [] }] } as never)
    await expect(actions().getSvnMirrorState('chat-1')).resolves.toMatchObject({ ok: true, mirror: true, rebaseRequired: true, commits: [] })
  })

  it('reads the rebase command, and names the upstream when an older native side sends none', async () => {
    const reply = { ok: true, mirror: true, svnPath: 'trunk', upstream: 'svn/trunk', revision: 9, rebaseRequired: true, commits: [] }
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ...reply, rebaseCommand: 'git rebase --onto svn/trunk 4f2a' } as never)
    await expect(actions().getSvnMirrorState('chat-1')).resolves.toMatchObject({ rebaseCommand: 'git rebase --onto svn/trunk 4f2a' })
    vi.mocked(sendToCEF).mockResolvedValueOnce(reply as never)
    await expect(actions().getSvnMirrorState('chat-1')).resolves.toMatchObject({ rebaseCommand: 'git rebase svn/trunk' })
  })

  it('reports a refused state read as not in this mode, with native wording', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: false, error: 'The mirror is locked by another step.', requestId: 'r' })
    await expect(actions().getSvnMirrorState('chat-1')).resolves.toMatchObject({ ok: false, mirror: false, error: 'The mirror is locked by another step.' })
  })

  it('sends Pull with its request id and reads the imported revisions', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, imported: [5, 6, 7], revision: 7, warning: 'Left out of the Git mirror: trunk/lib/.git (SVN r6).' } as never)
    await expect(actions().pullSvnMirror('chat-1', 'pull-1')).resolves.toEqual({ ok: true, error: '', imported: [5, 6, 7], revision: 7, warning: 'Left out of the Git mirror: trunk/lib/.git (SVN r6).' })
    expect(sendToCEF).toHaveBeenLastCalledWith({ action: 'pullSvnMirror', payload: { chatId: 'chat-1', requestId: 'pull-1' } }, false)
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: false, error: 'SVN could not be reached.' } as never)
    await expect(actions().pullSvnMirror('chat-1', 'pull-2')).resolves.toMatchObject({ ok: false, error: 'SVN could not be reached.', imported: [] })
  })

  it('publishes exactly the listed commits in order and reads changed', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: true, published: [{ commit: 'a1', revision: 12 }, { commit: 'b2', revision: 13 }] } as never)
    await expect(actions().publishSvnMirror('chat-1', ['a1', 'b2'], 'trunk')).resolves.toEqual({ ok: true, error: '', published: [{ commit: 'a1', revision: 12 }, { commit: 'b2', revision: 13 }], changed: false })
    expect(sendToCEF).toHaveBeenLastCalledWith({ action: 'publishSvnMirror', payload: { chatId: 'chat-1', commits: ['a1', 'b2'], svnPath: 'trunk' } }, false)
  })

  // Native answers a refused Publish with a successful bridge reply whose body says ok:false; the real bridge passes the body up whole.
  const throughBridge = async (body: unknown) => {
    const bridge = await vi.importActual<typeof import('../../ipc/cefBridge')>('../../ipc/cefBridge')
    window.cefQuery = ({ onSuccess }) => onSuccess(JSON.stringify(body))
    vi.mocked(sendToCEF).mockImplementationOnce(bridge.sendToCEF)
  }

  it('reads changed from the real refused shape, so the dialog can ask again', async () => {
    try {
      await throughBridge({ ok: false, changed: true, error: 'The branch changed; review the commits again.', published: [] })
      await expect(actions().publishSvnMirror('chat-1', ['a1'], 'trunk')).resolves.toEqual({ ok: false, changed: true, error: 'The branch changed; review the commits again.', published: [] })
    } finally { delete window.cefQuery }
  })

  it('keeps the commits already published when a Publish is refused part-way', async () => {
    try {
      await throughBridge({ ok: false, error: 'SVN refused r14.', published: [{ commit: 'a1', revision: 12 }, { commit: 'b2', revision: 13 }] })
      await expect(actions().publishSvnMirror('chat-1', ['a1', 'b2', 'c3'], 'trunk')).resolves.toEqual({ ok: false, changed: false, error: 'SVN refused r14.', published: [{ commit: 'a1', revision: 12 }, { commit: 'b2', revision: 13 }] })
    } finally { delete window.cefQuery }
  })

  it('reports a bridge failure with its own reason', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: false, error: 'Publish needs the SVN path.', code: 400 })
    await expect(actions().publishSvnMirror('chat-1', ['a1'], 'trunk')).resolves.toEqual({ ok: false, changed: false, error: 'Publish needs the SVN path.', published: [] })
  })

  it('never sends an empty Publish or one without its SVN path', async () => {
    await expect(actions().publishSvnMirror('chat-1', [], 'trunk')).resolves.toMatchObject({ ok: false })
    await expect(actions().publishSvnMirror('chat-1', ['a1'], '')).resolves.toMatchObject({ ok: false })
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
