import { beforeEach, describe, expect, it, vi } from 'vitest'
import { createSessionsSlice } from './sessionsSlice'
import { sendToCEF } from '../../ipc/cefBridge'
import { VcsSystemStoppedError } from '../../utils/vcsSystemStopped'
import type { AppState } from '../storeTypes'

vi.mock('../../config/buildFeatures', async (original) => ({ ...await original<typeof import('../../config/buildFeatures')>(), VCS_ADAPTERS_ENABLED: true }))
vi.mock('../../ipc/cefBridge', async (original) => ({ ...await original<typeof import('../../ipc/cefBridge')>(), isCefContext: () => true, sendToCEF: vi.fn() }))

const slice = createSessionsSlice(vi.fn(), () => ({ sessions: [] }) as unknown as AppState, true)
const requests: [string, (systemId?: string) => Promise<unknown>][] = [
  ['a diff', (systemId) => slice.getVcsFileDiff('chat', 'a.txt', 'git', undefined, systemId)],
  ['history', (systemId) => slice.getVcsHistory('chat', 'git', { systemId })],
  ['a revision diff', (systemId) => slice.getVcsRevisionDiff('chat', 'git', '7', 'a.txt', undefined, systemId)],
  ['Open in', (systemId) => slice.getVcsOpenIn('chat', 'git', systemId)],
]
const caught = (request: Promise<unknown>) => request.then(() => undefined, (reason: unknown) => reason)

describe('an external system that stops during a request', () => {
  beforeEach(() => { vi.resetAllMocks(); vi.spyOn(console, 'error').mockImplementation(() => undefined) })

  it.each(requests)('is told apart from any other failure of %s', async (_name, request) => {
    vi.mocked(sendToCEF).mockResolvedValue({ ok: false, code: 502, error: 'It stopped responding.' })
    const stopped = await caught(request('adapter-1'))
    expect(stopped).toBeInstanceOf(VcsSystemStoppedError)
    expect((stopped as Error).message).toBe('It stopped responding.')
    // Git and SVN requests name no system, so the same code means nothing there.
    expect(await caught(request())).not.toBeInstanceOf(VcsSystemStoppedError)
    vi.mocked(sendToCEF).mockResolvedValue({ ok: false, code: 400, error: 'No changes.' })
    const refused = await caught(request('adapter-1'))
    expect(refused).toBeInstanceOf(Error)
    expect(refused).not.toBeInstanceOf(VcsSystemStoppedError)
  })

  it('is thrown by its own actions, whose other failures stay a result', async () => {
    vi.mocked(sendToCEF).mockResolvedValueOnce({ ok: false, code: 502, error: 'It stopped responding.' }).mockResolvedValueOnce({ ok: false, code: 400, error: 'It is gone.' })
    expect(await caught(slice.openVcsSystemAction('chat', 'adapter-1', 'show'))).toBeInstanceOf(VcsSystemStoppedError)
    await expect(slice.openVcsSystemAction('chat', 'adapter-1', 'show')).resolves.toEqual({ ok: false, url: '', error: 'It is gone.' })
  })
})
