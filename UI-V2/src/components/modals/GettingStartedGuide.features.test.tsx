import { act } from 'react'
import { createRoot } from 'react-dom/client'
import { afterEach, expect, it, vi } from 'vitest'

// A build with only Antigravity, which asks for permission in its own way, and without Codex or SSH.
vi.mock('../../config/buildFeatures', async (original) => ({
  ...await original<typeof import('../../config/buildFeatures')>(),
  CODEX_ENABLED: false, CLAUDE_ENABLED: false, GEMINI_ENABLED: false, OPENCODE_ENABLED: false, COPILOT_ENABLED: false, CUSTOM_ACP_ENABLED: false, SSH_ENABLED: false,
}))

import { GettingStartedGuide } from './GettingStartedGuide'
import { useAppStore } from '../../store/useAppStore'
import { BUILT_IN_PROVIDERS } from '../../utils/providerMetadata'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
const before = useAppStore.getState()
afterEach(() => useAppStore.setState(before, true))

it('reaches the end in a build with one provider, without Codex and SSH', async () => {
  useAppStore.setState({ gettingStartedPending: true, gettingStartedView: 'auto', providers: BUILT_IN_PROVIDERS, providerAvailability: [], providerChatDefaults: {}, folders: [], cliVersionManager: { providers: [] } })
  const host = document.body.appendChild(document.createElement('div'))
  const root = createRoot(host)
  act(() => root.render(<GettingStartedGuide onNewChat={() => {}} />))
  const step = () => document.querySelector('.uam-swap__in')!
  const next = () => act(async () => Array.from(document.querySelectorAll('button')).find((button) => button.textContent === 'Next')!.click())
  await next()
  expect(step().querySelectorAll('.uam-set-row')).toHaveLength(1)
  expect(step().textContent).toContain('Antigravity')
  await next()
  expect(step().textContent).toContain('Your AI tools ask in their own way.')
  expect(step().querySelector('[role="radiogroup"]')).toBeNull()
  expect(step().textContent).not.toContain('Codex')
  await next()
  await next()
  expect(step().textContent).toContain('Set in each AI tool')
  act(() => root.unmount())
  host.remove()
})
