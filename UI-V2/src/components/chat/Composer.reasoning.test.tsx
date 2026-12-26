import { act, createRef, type ComponentProps } from 'react'
import { createRoot } from 'react-dom/client'
import { describe, expect, it, vi } from 'vitest'
import { ComposerToolbar } from './Composer'
import { useAppStore } from '../../store/useAppStore'
import { fallbackProviderForId } from '../../utils/providerMetadata'

globalThis.IS_REACT_ACT_ENVIRONMENT = true

vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} })

const noop = () => {}
const toolbarProps = (providerId: string): ComponentProps<typeof ComposerToolbar> => {
  const provider = fallbackProviderForId(providerId)
  return {
    provider, providers: [provider], providerId, canChangeProvider: false, canSend: true,
    runtimeStatusLabel: 'Stopped', runtimeStatusColor: '',
    featurePreference: 'provider', uamAgentId: 'build', uamAgentNextTurn: false, permissionModeId: 'default', permissionsManagedByUam: true,
    permissionControlsDisabled: false, providerModes: [], uamAgents: [], computerUseMode: false, computerUseAwaitingTarget: false,
    memoryLevel: 'default', memoryLevelInForce: 'off', defaultMemoryLevel: 'off', smallModelMode: false, modelOpen: false, modelMenuRef: createRef<HTMLDivElement>(),
    workspaceDirectory: '/private/fixture', executionHostId: 'local', onToggleModel: noop, onSelectProviderModel: noop, onSelectModel: noop,
    onSelectReviewerModel: noop, onSelectReasoning: noop, onSelectSpeed: noop, onSelectConfigOption: noop, onSelectProviderMode: noop,
    onSelectUamAgent: noop, onSelectPermissionMode: noop, onToggleComputerUseMode: noop, onSelectMemoryLevel: noop, onToggleSmallModelMode: noop,
    goalArmed: false, goalActive: false, goalPaused: false, onToggleGoal: noop,
    onCancelTurn: noop, onAttachFile: noop, onOpenMarkdownStore: noop, dictationState: 'idle', dictationElapsedSeconds: 0,
    dictationAvailable: false, onToggleDictation: noop,
  }
}

describe('Composer unavailable Gemini thinking', () => {
  it('exposes the saved unavailable choice and keyboard Default recovery for an alias', () => {
    window.cefQuery = undefined
    useAppStore.setState({ providerChatDefaults: {}, providerModelCatalogs: [] })
    const onSelectReasoning = vi.fn()
    const props = { ...toolbarProps('gemini-cli'), providerId: 'gemini', modelId: 'auto-gemini-3', reasoningEffort: 'high', onSelectReasoning }
    const host = document.createElement('div'); document.body.append(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<ComposerToolbar {...props} />))
      const trigger = host.querySelector<HTMLButtonElement>('[role="combobox"][aria-label="Reasoning"]')
      expect(trigger).not.toBeNull()
      expect(trigger!.textContent).toContain('unavailable')
      act(() => trigger!.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true })))
      const list = document.body.querySelector<HTMLElement>('[role="listbox"][aria-label="Reasoning"]')!
      expect(list.querySelector<HTMLButtonElement>('[role="option"][disabled]')?.textContent).toContain('unavailable')
      const clear = list.querySelector<HTMLButtonElement>('[role="option"]:not([disabled])')!
      expect(document.activeElement).toBe(clear)
      // Native button activation is a click; JSDOM does not synthesize it from Enter.
      act(() => clear.click())
      expect(onSelectReasoning).toHaveBeenCalledWith('')
    } finally { act(() => root.unmount()); host.remove() }
  })
})

describe('Composer reasoning levels', () => {
  const render = (reasoningEffort: string, check: (host: HTMLElement, trigger: HTMLButtonElement) => void) => {
    window.cefQuery = undefined
    useAppStore.setState({ providerChatDefaults: {}, providerModelCatalogs: [] })
    const host = document.createElement('div'); document.body.append(host)
    const root = createRoot(host)
    const acp = { lifecycleState: 'ready', availableModels: [{ id: 'model', name: 'Model', description: '', supportedReasoningEfforts: ['low', 'persistent'], defaultReasoningEffort: 'low' }] } as never
    try {
      act(() => root.render(<ComposerToolbar {...toolbarProps('codex-cli')} modelId="model" acp={acp} reasoningEffort={reasoningEffort} />))
      check(host, host.querySelector<HTMLButtonElement>('[role="combobox"][aria-label="Reasoning"]')!)
    } finally { act(() => root.unmount()); host.remove() }
  }

  it('marks the levels that change how the agent works with one shared icon', () => {
    render('persistent', (_host, trigger) => {
      expect(trigger.textContent).toContain('Persistent')
      expect(trigger.querySelector('.lucide-sparkles')).not.toBeNull()
      act(() => trigger.click())
      const marked = [...document.body.querySelectorAll('[role="listbox"][aria-label="Reasoning"] [role="option"]')].filter((option) => option.querySelector('.lucide-sparkles'))
      expect(marked.map((option) => option.textContent)).toEqual([expect.stringContaining('Persistent')])
    })
  })

  it('shows a saved level the model does not list instead of the default', () => {
    render('retired', (_host, trigger) => {
      expect(trigger.textContent).toContain('Retired (unavailable)')
      expect(trigger.querySelector('.lucide-sparkles')).toBeNull()
    })
  })
})

describe('Composer Claude Ultracode', () => {
  const efforts = ['medium', 'high', 'xhigh']
  it.each([
    ['on for a new enough CLI', 'claude-cli', efforts, '2.1.284', 'on', true],
    ['off for a new enough CLI', 'claude-cli', efforts, '2.1.358', undefined, false],
    ['on when the version was not checked but the chat has the setting', 'claude-cli', efforts, '', 'on', true],
    ['not offered without a checked version or a saved setting', 'claude-cli', efforts, '', undefined, undefined],
    ['not offered by an older CLI', 'claude-cli', efforts, '2.1.283', 'on', undefined],
    ['not offered without Extra High', 'claude-cli', ['medium', 'high'], '2.1.358', 'on', undefined],
    ['not offered by another provider', 'codex-cli', efforts, '2.1.358', 'on', undefined],
  ])('is %s', (_name, providerId, supportedReasoningEfforts, installedVersion, saved, state) => {
    window.cefQuery = undefined
    const other = { providerId, executionHostId: 'build-box', installedVersion: '1.0.0' }
    useAppStore.setState({ providerChatDefaults: {}, providerModelCatalogs: [], cliVersionManager: { providers: [{ providerId, installedVersion }], remoteProviders: [other] } as never })
    const onToggleUltracode = vi.fn()
    const host = document.createElement('div'); document.body.append(host)
    const root = createRoot(host)
    const acp = { lifecycleState: 'ready', availableModels: [{ id: 'model', name: 'Model', description: '', supportedReasoningEfforts }] } as never
    try {
      act(() => root.render(<ComposerToolbar {...toolbarProps(providerId)} modelId="model" acp={acp} reasoningEffort="high" onToggleUltracode={onToggleUltracode}
        optionChoices={saved === undefined ? undefined : { ultracode: saved }} />))
      const chip = host.querySelector('[data-mode-chip^="Reasoning: "]')!
      expect(chip.getAttribute('data-mode-chip')).toBe(state ? 'Reasoning: High · Ultracode' : 'Reasoning: High')
      expect(chip.textContent).toBe(state ? 'High · Ultracode' : 'High')
      expect(chip.querySelector('.lucide-sparkles') !== null).toBe(Boolean(state))
      act(() => host.querySelector<HTMLButtonElement>('button[aria-label="Options"]')!.click())
      const toggle = [...document.body.querySelectorAll<HTMLInputElement>('[role="menuitemcheckbox"]')].find((input) => input.closest('.uam-cmenu__toggle')?.textContent?.includes('Ultracode'))
      expect(toggle?.checked).toBe(state)
      if (toggle) {
        act(() => toggle.click())
        expect(onToggleUltracode).toHaveBeenCalledWith(!state)
      }
    } finally { act(() => root.unmount()); host.remove() }
  })
})

describe('Composer provider mode', () => {
  const mode = (id: string, name: string) => ({ id, name })
  it.each([
    ['text with the reason when the agent has no Plan mode', [mode('default', 'Default')], 'default', false],
    ['a menu when there is a choice', [mode('default', 'Default'), mode('plan', 'Plan')], 'default', true],
    ['a menu when the chat still has to leave Plan', [mode('default', 'Default')], 'plan', true],
  ])('is %s', (_name, providerModes, providerModeId, menu) => {
    window.cefQuery = undefined
    const host = document.createElement('div'); document.body.append(host)
    const root = createRoot(host)
    try {
      act(() => root.render(<ComposerToolbar {...toolbarProps('gemini-cli')} providerModes={providerModes} providerModeId={providerModeId} />))
      act(() => host.querySelector<HTMLButtonElement>('button[aria-label="Options"]')!.click())
      const row = [...document.body.querySelectorAll('.uam-cmenu__setting')].find((element) => element.firstElementChild?.textContent === 'Mode')!
      expect(row.querySelector('[role="combobox"]') !== null).toBe(menu)
      expect(row.textContent).toContain('Default')
      expect(document.body.textContent!.includes('This agent has no Plan mode.')).toBe(!menu)
    } finally { act(() => root.unmount()); host.remove() }
  })
})
