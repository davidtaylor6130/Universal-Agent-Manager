import { describe, expect, it, vi } from 'vitest'
import type { AcpBinding } from '../../store/cpp/types'

// A build with the opt-in Custom ACP agent turned on (#523).
vi.mock('../../config/buildFeatures', async (importOriginal) => ({
  ...await importOriginal<typeof import('../../config/buildFeatures')>(), CUSTOM_ACP_ENABLED: true,
}))

const { providerModeOptions } = await import('./modelOptions')

describe('provider mode choices', () => {
  const mode = (id: string) => ({ id, name: id, description: '' })
  const acp = (modes: string[], lifecycleState: AcpBinding['lifecycleState'] = 'ready') => ({ availableModes: modes.map(mode), running: true, lifecycleState })
  const ids = (...args: Parameters<typeof providerModeOptions>) => providerModeOptions(...args).map((option) => option.id)

  it('offers a Custom ACP agent Plan only when it has one, and always a way back to Default', () => {
    expect(ids('custom-acp', undefined, 'default')).toEqual(['default', 'plan'])
    expect(ids('custom-acp', acp([], 'starting'), 'default')).toEqual(['default', 'plan'])
    expect(ids('custom-acp', acp(['ask', 'code']), 'default')).toEqual(['default'])
    expect(ids('custom-acp', acp([]), 'default')).toEqual(['default'])
    expect(ids('custom-acp', acp(['ask', 'plan']), 'plan')).toEqual(['default', 'plan'])
    // A chat already in Plan still shows it, so the menu names what is chosen.
    expect(ids('custom-acp', acp([]), 'plan')).toEqual(['default', 'plan'])
  })

  it('leaves the named providers as they were', () => {
    expect(ids('gemini-cli', undefined, 'default')).toEqual(['default', 'plan'])
    expect(ids('gemini-cli', acp(['default', 'plan', 'yolo']), 'default')).toEqual(['default', 'plan'])
  })
})
