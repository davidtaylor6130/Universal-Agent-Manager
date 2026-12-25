import { useEffect, useRef, useState } from 'react'
import { ArrowUpRight, Download, Folder, FolderPlus, GitBranch, KeyRound, MessageSquare, Plus, RefreshCw, ShieldCheck, SlidersHorizontal, TerminalSquare } from 'lucide-react'
import { CODEX_ENABLED, COMPUTER_USE_ENABLED, CUSTOM_ACP_ENABLED } from '../../config/buildFeatures'
import { sendToCEF } from '../../ipc/cefBridge'
import { useAppStore } from '../../store/useAppStore'
import type { CliVersionProviderState } from '../../store/cpp/types'
import type { AppState, LinkedSettingsSection } from '../../store/storeTypes'
import { PERMISSION_DEFAULT_OPTIONS, completeProviderDefaults, type PermissionTier } from '../../utils/permissionDefaults'
import { CUSTOM_ACP_PROVIDER_ID, cliInstallManager, providerCapabilities, providerDisabledOn, providerShortName } from '../../utils/providerMetadata'
import type { Provider } from '../../types/provider'
import { ProviderLogo } from '../shared/ProviderLogo'
import { SavedCodexRulesText } from '../shared/SavedCodexRulesText'
import { SettingRow, SettingsSection } from '../settings/SettingsPrimitives'
import { Button, ChoiceList, Dialog, Disclosure, FieldError, Notice, Presence, ProgressFill, Reveal, StatusDot, Swap, Switch } from '../ui'
import './getting-started.css'

const STEPS = [
  { id: 'welcome', label: 'Welcome', title: 'Welcome to UAM' },
  { id: 'tools', label: 'AI tools', title: 'Choose your AI tools' },
  { id: 'permissions', label: 'Permissions', title: 'Choose when chats ask you' },
  { id: 'workspace', label: 'Workspace', title: 'Add a workspace' },
  { id: 'finish', label: 'Finish', title: 'Your setup' },
] as const

// Titles match the Settings names of the pages they open, so people can find those pages again.
const LATER: { section: LinkedSettingsSection; title: string }[] = [
  { section: 'agents', title: 'Agents' },
  { section: 'permission-rules', title: 'Permission rules' },
  { section: 'central-configuration', title: 'Central setup' },
]
const SHOWN_WORKSPACES = 5

/** True while a first run still has to show the guide. */
export const isFirstRunGuideOpen = (state: AppState) => state.gettingStartedView === 'auto' && state.gettingStartedPending

/** Walks a new person through setup, one step at a time. Opens on a first run and from Settings › About. */
export function GettingStartedGuide({ onNewChat }: { onNewChat: () => void }) {
  const open = useAppStore((state) => state.gettingStartedView === 'open' || isFirstRunGuideOpen(state))
  return <Presence open={open}><SetupWizard onNewChat={onNewChat} /></Presence>
}

function SetupWizard({ onNewChat }: { onNewChat: () => void }) {
  const pending = useAppStore((state) => state.gettingStartedPending)
  const close = useAppStore((state) => state.closeGettingStarted)
  const finish = useAppStore((state) => state.finishGettingStarted)
  const providers = useAppStore((state) => state.providers)
  const availability = useAppStore((state) => state.providerAvailability)
  const [step, setStep] = useState(0)
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const [failedSaves, setFailedSaves] = useState(0)
  // Choices wait here until Next saves them, so going back and forth keeps them.
  const [toolChoices, setToolChoices] = useState<Record<string, boolean>>({})
  const [tierChoice, setTierChoice] = useState<PermissionTier | null>(null)
  const titleRef = useRef<HTMLSpanElement>(null)
  const nextRef = useRef<HTMLButtonElement>(null)
  const shownStep = useRef(step)
  const current = STEPS[step]

  // The dialog focuses the title on open; each later step starts there too, at the top of its content.
  useEffect(() => {
    if (shownStep.current === step) return
    shownStep.current = step
    titleRef.current?.closest('.uam-dialog')?.querySelector('.uam-dialog__body')?.scrollTo?.(0, 0)
    titleRef.current?.focus()
  }, [step])
  // The dialog takes focus while a save runs; a failed one hands it back to Next. Any other error leaves focus where it is.
  useEffect(() => { if (failedSaves) nextRef.current?.focus() }, [failedSaves])

  const checkTools = async () => {
    setError('')
    const response = await sendToCEF({ action: 'refreshAllCliProviderVersions' })
    if (!response.ok) setError('Could not check your AI tools. Try again.')
  }
  // A new data folder has not looked for the tools yet unless the update check got there first.
  useEffect(() => {
    if (current.id !== 'tools') return
    const tools = useAppStore.getState().cliVersionManager.providers
    if (tools.some((tool) => tool.status === 'unknown') && !tools.some((tool) => tool.running)) void checkTools()
  }, [current.id])

  const toolEnabled = (id: string) => toolChoices[id] ?? !providerDisabledOn(availability, id, 'local')
  /** The save this step still needs, resolving to an error message or nothing; null when there is nothing to save. */
  const stepSave = (): (() => Promise<string>) | null => {
    const state = useAppStore.getState()
    if (current.id === 'tools') {
      const changed = providers.filter((provider) => toolEnabled(provider.id) === providerDisabledOn(availability, provider.id, 'local'))
      return changed.length === 0 ? null : async () => {
        const saved = await Promise.all(changed.map((provider) => state.setProviderAvailability({ providerId: provider.id, executionHostId: 'local', enabled: toolEnabled(provider.id) })))
        return saved.every(Boolean) ? '' : 'Could not save provider settings. Try again.'
      }
    }
    if (current.id === 'permissions' && tierChoice) {
      const changed = permissionProviders(providers).filter((provider) => (state.providerChatDefaults[provider.id]?.commandSafetyTier ?? 'off') !== tierFor(provider, tierChoice))
      const providerChatDefaults = Object.fromEntries(changed.map((provider) => [provider.id, { ...completeProviderDefaults(state.providerChatDefaults[provider.id], state.memoryEnabledDefault), commandSafetyTier: tierFor(provider, tierChoice) }]))
      return changed.length === 0 ? null : async () => await state.setProviderChatDefaults({ providerChatDefaults }) ? '' : 'Could not save the permission level. Try again.'
    }
    return null
  }
  const next = async () => {
    setError('')
    const save = stepSave()
    if (save) {
      setBusy(true)
      const failure = await save().catch(() => 'Could not save your choice. Try again.')
      setBusy(false)
      if (failure) { setError(failure); setFailedSaves((count) => count + 1); return }
    }
    if (current.id === 'tools') setToolChoices({})
    if (current.id === 'permissions') setTierChoice(null)
    setStep(step + 1)
  }
  const back = () => { setError(''); setStep(step - 1) }
  const openPage = (section: LinkedSettingsSection) => { useAppStore.getState().openSettingsSection(section); void finish() }
  const newChat = () => { void finish(); onNewChat() }

  return (
    <Dialog
      size="lg"
      height="640px"
      label="Getting started"
      title={<span ref={titleRef} tabIndex={-1} className="uam-setup-title">{current.title}</span>}
      description={<>
        <span role="status">{`Step ${step + 1} of ${STEPS.length}`}</span>
        <span className="uam-setup-steps" aria-hidden>
          {STEPS.map((item, index) => <span key={item.id} className="truncate" data-state={index < step ? 'done' : index === step ? 'current' : 'todo'}>{item.label}</span>)}
        </span>
      </>}
      closeLabel="Close getting started"
      initialFocusRef={titleRef}
      busy={busy}
      onClose={close}
      actions={<>
        <div className="mr-auto flex min-w-0 items-center">
          {step === 0 && pending && <Button size="sm" variant="ghost" onClick={() => void finish()}>Skip setup</Button>}
          <FieldError>{error}</FieldError>
        </div>
        <Button size="sm" disabled={busy || step === 0} onClick={back}>Back</Button>
        {current.id === 'finish' ? <>
          <Button size="sm" onClick={() => void finish()}>Finish</Button>
          <Button size="sm" variant="primary" leadingIcon={<Plus size={14} aria-hidden />} onClick={newChat}>New chat</Button>
        </> : <Button ref={nextRef} size="sm" variant="primary" loading={busy} onClick={() => void next()}>Next</Button>}
      </>}
    >
      <Swap swapKey={current.id}>
        <div className="uam-setup-step">
          {current.id === 'welcome' && <WelcomeStep />}
          {current.id === 'tools' && <ToolsStep providers={providers} enabled={toolEnabled} onEnabledChange={(id, enabled) => setToolChoices((choices) => ({ ...choices, [id]: enabled }))} onCheck={() => void checkTools()} onError={setError} />}
          {current.id === 'permissions' && <PermissionsStep providers={providers} choice={tierChoice} onChoose={setTierChoice} />}
          {current.id === 'workspace' && <WorkspaceStep onError={setError} />}
          {current.id === 'finish' && <FinishStep providers={providers} onOpenPage={openPage} />}
        </div>
      </Swap>
    </Dialog>
  )
}

function WelcomeStep() {
  return <>
    <p>UAM runs your AI coding tools side by side in one app. The next steps get you ready for your first chat.</p>
    <SettingsSection title="What UAM leaves alone">
      <SettingRow icon={<KeyRound size={16} aria-hidden />} title="Your sign-ins" description="You sign in to each AI tool in the tool itself." />
      <SettingRow icon={<SlidersHorizontal size={16} aria-hidden />} title="Each tool’s own settings" description="They come first, and UAM does not edit them." />
      <SettingRow icon={<MessageSquare size={16} aria-hidden />} title="Work outside UAM" description="What you choose here applies only to chats in UAM." />
    </SettingsSection>
    <p style={{ color: 'var(--text-3)' }}>You can change every choice later in Settings.</p>
  </>
}

const isMissing = (tool: CliVersionProviderState) => !tool.running && tool.status === 'unavailable' && !tool.checkError
const isFound = (tool?: CliVersionProviderState) => Boolean(tool?.installedVersion)

/** What the app knows about one tool on this computer, in a few words. */
function toolState(tool: CliVersionProviderState | undefined, checking: boolean) {
  if (!tool) return { tone: 'neutral', text: 'Not checked yet' } as const
  if (tool.status === 'installing') return { tone: 'info', text: 'Installing…' } as const
  if (tool.status === 'checking' || (tool.status === 'unknown' && checking)) return { tone: 'info', text: 'Checking…' } as const
  if (tool.checkError) return { tone: 'warning', text: `Could not check: ${tool.checkError}` } as const
  if (tool.status === 'known-incompatible') return { tone: 'warning', text: `Found ${tool.installedVersion}. Update it before you use it in chats.` } as const
  if (isFound(tool)) return { tone: 'success', text: `Found ${tool.installedVersion}` } as const
  if (tool.status === 'unavailable') return { tone: 'neutral', text: 'Not found on this computer' } as const
  return { tone: 'neutral', text: 'Not checked yet' } as const
}

/** The confirmation leaves with its buttons, so focus first moves to a control that stays in the row. */
const focusInRow = (from: HTMLElement, selector: string) => from.closest('.uam-set-row')?.querySelector<HTMLElement>(selector)?.focus()

function ToolsStep({ providers, enabled, onEnabledChange, onCheck, onError }: {
  providers: Provider[]
  enabled: (id: string) => boolean
  onEnabledChange: (id: string, enabled: boolean) => void
  onCheck: () => void
  onError: (message: string) => void
}) {
  const tools = useAppStore((state) => state.cliVersionManager.providers)
  const [confirming, setConfirming] = useState('')
  const checking = tools.some((tool) => tool.status === 'checking')
  const install = async (tool: CliVersionProviderState) => {
    setConfirming('')
    onError('')
    const started = await useAppStore.getState().applyCliProviderVersion(tool.providerId, tool.preferredVersion || 'latest').catch(() => false)
    if (!started) onError('Installation could not start. Try again.')
  }
  return (
    <SettingsSection title="On this computer" actions={<Button size="sm" variant="ghost" leadingIcon={<RefreshCw size={14} aria-hidden />} disabled={checking} disabledReason="Already checking." onClick={onCheck}>Check again</Button>}>
      {providers.map((provider) => {
        const name = providerShortName(provider, provider.id)
        const control = <Switch hideLabel label={`Use ${name}`} checked={enabled(provider.id)} onChange={(event) => onEnabledChange(provider.id, event.currentTarget.checked)} />
        const icon = <ProviderLogo providerId={provider.id} size={18} />
        // The Custom ACP agent has no CLI to look for; its own page says how to start it.
        if (CUSTOM_ACP_ENABLED && provider.id === CUSTOM_ACP_PROVIDER_ID) return <SettingRow key={provider.id} icon={icon} title={name} status={`Set it up later in Settings › ${name}`} control={control} />
        const tool = tools.find((entry) => entry.providerId === provider.id)
        const { tone, text } = toolState(tool, checking)
        const missing = tool !== undefined && isMissing(tool)
        const downloadable = missing && tool.canInstall !== false && tool.installMethod !== 'unknown'
        const failed = missing && tool.lastInstallStatus === 'failed'
        const version = tool?.preferredVersion || 'latest'
        // UAM refuses a second install with the same package manager until the first one ends.
        const installing = tools.find((entry) => entry.status === 'installing' && cliInstallManager(entry.installMethod) === cliInstallManager(tool?.installMethod))
        const installWait = installing ? `Wait until ${providerShortName(providers.find((entry) => entry.id === installing.providerId), installing.providerId)} is installed.` : ''
        return (
          <ProgressFill key={provider.id} label={`Installing ${name}`} indeterminate active={tool?.status === 'installing'}>
            <SettingRow icon={icon} title={name}
              status={<><span className="uam-setup-mark"><StatusDot tone={tone} /></span>{failed ? 'Installation failed' : missing && !downloadable ? 'Not found. Install it yourself, then check again.' : text}</>}
              control={<>
                {downloadable && <Button size="sm" disabled={Boolean(installing)} disabledReason={installWait} leadingIcon={<Download size={14} aria-hidden />} aria-label={`Download ${name} CLI`} aria-expanded={confirming === provider.id} data-setup-download onClick={() => setConfirming(confirming === provider.id ? '' : provider.id)}>Download</Button>}
                {control}
              </>}>
              {downloadable && confirming === provider.id && <div role="group" aria-label={`Install ${name}`} className="uam-setup-confirm flex flex-wrap items-center justify-end gap-2">
                <span className="mr-auto text-xs" style={{ color: 'var(--text-2)' }}>{`Install ${name} ${version} using ${tool.installMethod || 'npm'}?`}</span>
                <Button size="sm" onClick={(event) => { focusInRow(event.currentTarget, '[data-setup-download]'); setConfirming('') }}>Cancel</Button>
                <Button size="sm" autoFocus disabled={Boolean(installing)} disabledReason={installWait} onClick={(event) => { focusInRow(event.currentTarget, 'input'); void install(tool) }}>Install</Button>
              </div>}
              {failed && confirming !== provider.id && tool.lastOutput && <Disclosure summary="What went wrong"><pre className="uam-setup-output">{tool.lastOutput}</pre></Disclosure>}
            </SettingRow>
          </ProgressFill>
        )
      })}
    </SettingsSection>
  )
}

/** Tools whose new chats take a permission level from UAM; the others keep their own. */
const permissionProviders = (providers: Provider[]) => providers.filter((provider) => providerCapabilities(provider.id, provider).structuredPermissionControl === 'uam')
/** The level a tool gets for a choice: one that cannot accept edits by itself asks every time instead. */
const tierFor = (provider: Provider, tier: PermissionTier): PermissionTier => tier === 'acceptEdits' && !providerCapabilities(provider.id, provider).hasAcceptEditsMode ? 'off' : tier

/** The one level that describes every tool's saved default, or nothing when they differ. */
function useSavedTier(providers: Provider[]) {
  const defaults = useAppStore((state) => state.providerChatDefaults)
  const controlled = permissionProviders(providers)
  return PERMISSION_DEFAULT_OPTIONS.find((option) => controlled.every((provider) => (defaults[provider.id]?.commandSafetyTier ?? 'off') === tierFor(provider, option.id)))?.id ?? ''
}

function PermissionsStep({ providers, choice, onChoose }: { providers: Provider[]; choice: PermissionTier | null; onChoose: (tier: PermissionTier) => void }) {
  const [learnMore, setLearnMore] = useState(false)
  const saved = useSavedTier(providers)
  const tier = choice ?? saved
  const controlled = permissionProviders(providers)
  const own = providers.filter((provider) => !controlled.includes(provider)).map((provider) => providerShortName(provider, provider.id))
  const asksInstead = tier === 'acceptEdits' ? controlled.filter((provider) => tierFor(provider, tier) !== tier).map((provider) => providerShortName(provider, provider.id)) : []
  return <>
    <p>{controlled.length === 0 ? 'Your AI tools ask in their own way. Change that in each tool.'
      : tier ? 'New chats start with this. You can change it in any chat.'
      : 'Your AI tools start with different levels now. Choose one to use it for all of them, or keep them as they are.'}</p>
    {controlled.length > 0 && <ChoiceList card label="Permission level for new chats" value={tier} onChange={onChoose}
      options={PERMISSION_DEFAULT_OPTIONS.map((option) => ({ value: option.id, label: option.label, description: option.detail }))} />}
    <Reveal open={tier === 'yolo'}><Notice tone="warning" title="YOLO does not ask first." dismissible={false}>
      New chats approve every command and file change on their own.{COMPUTER_USE_ENABLED && ' Turning on Computer Use still asks.'}
    </Notice></Reveal>
    {controlled.length > 0 && (own.length > 0 || asksInstead.length > 0) && <p className="text-xs" style={{ color: 'var(--text-3)' }}>
      {[asksInstead.length ? `${asksInstead.join(', ')}: asks every time instead.` : '', own.length ? `${own.join(', ')}: change this in the tool itself.` : ''].filter(Boolean).join(' ')}
    </p>}
    {CODEX_ENABLED && <div>
      <p style={{ color: 'var(--text-2)' }}>
        Commands you already allowed in Codex still run without asking, even in read-only chats.{' '}
        <Button asLink aria-expanded={learnMore} onClick={() => setLearnMore((shown) => !shown)}>{learnMore ? 'Show less' : 'Learn more'}</Button>
      </p>
      <Reveal open={learnMore} className="grid gap-2 pt-3"><SavedCodexRulesText /></Reveal>
    </div>}
  </>
}

function WorkspaceStep({ onError }: { onError: (message: string) => void }) {
  const folders = useAppStore((state) => state.folders)
  const choosing = useRef(false)
  const add = async () => {
    if (choosing.current) return
    choosing.current = true
    onError('')
    try {
      const { browseFolderDirectory, addFolder } = useAppStore.getState()
      const directory = await browseFolderDirectory('')
      if (!directory) return
      if (folders.some((folder) => (folder.executionHostId || 'local') === 'local' && folder.directory === directory)) { onError('That folder is already a workspace.'); return }
      const name = directory.split(/[\\/]/).filter(Boolean).pop() ?? directory
      if (!await addFolder(name, null, directory)) onError('The workspace could not be created. Try another folder.')
    } catch { onError('The workspace could not be created. Try again.') }
    finally { choosing.current = false }
  }
  // Newest first, so a folder that was just added is on screen.
  const shown = [...folders].reverse().slice(0, SHOWN_WORKSPACES)
  return <>
    <SettingsSection title="Workspaces and projects">
      <SettingRow icon={<Folder size={16} aria-hidden />} title="Workspace" description="Any folder you add to UAM. Chats in it can read its files and, when you allow it, change them." />
      <SettingRow icon={<GitBranch size={16} aria-hidden />} title="Git or SVN project" description="A folder whose changes Git or SVN keeps track of, with or without UAM." />
      <p className="uam-prov-sub">Add a Git or SVN project as a workspace to use branches and commits in UAM too.</p>
    </SettingsSection>
    <SettingsSection title="Your workspaces" actions={<Button size="sm" leadingIcon={<FolderPlus size={14} aria-hidden />} onClick={() => void add()}>{folders.length ? 'Add another folder' : 'Choose folder'}</Button>}>
      {folders.length === 0 && <p className="uam-prov-sub">No workspaces yet. You can also add one later from the sidebar.</p>}
      {shown.map((folder) => <SettingRow key={folder.id} icon={<Folder size={16} aria-hidden />} title={folder.name} description={folder.directory} />)}
      {folders.length > shown.length && <p className="uam-prov-sub">{`And ${folders.length - shown.length} more in the sidebar.`}</p>}
    </SettingsSection>
  </>
}

function FinishStep({ providers, onOpenPage }: { providers: Provider[]; onOpenPage: (section: LinkedSettingsSection) => void }) {
  const tools = useAppStore((state) => state.cliVersionManager.providers)
  const availability = useAppStore((state) => state.providerAvailability)
  const folders = useAppStore((state) => state.folders)
  const saved = useSavedTier(providers)
  const ready = providers.filter((provider) => {
    const tool = tools.find((entry) => entry.providerId === provider.id)
    return !providerDisabledOn(availability, provider.id, 'local') && isFound(tool) && tool?.status !== 'known-incompatible'
  })
  const level = permissionProviders(providers).length === 0 ? 'Set in each AI tool' : PERMISSION_DEFAULT_OPTIONS.find((option) => option.id === saved)?.label ?? 'Different for each AI tool'
  return <>
    <SettingsSection title="What is set up">
      <SettingRow icon={<TerminalSquare size={16} aria-hidden />} title="AI tools" description={ready.map((provider) => providerShortName(provider, provider.id)).join(', ') || 'None ready yet. Go back to add one.'} />
      <SettingRow icon={<ShieldCheck size={16} aria-hidden />} title="Permissions for new chats" description={level} />
      <SettingRow icon={<Folder size={16} aria-hidden />} title="Workspaces" description={folders.map((folder) => folder.name).join(', ') || 'None yet. Add one from the sidebar when you need it.'} />
    </SettingsSection>
    <div className="flex flex-wrap items-center gap-x-4 gap-y-1">
      <span style={{ color: 'var(--text-3)' }}>For later:</span>
      {LATER.map(({ section, title }) => <Button key={section} asLink trailingIcon={<ArrowUpRight size={12} aria-hidden />} aria-label={`Open ${title}`} onClick={() => onOpenPage(section)}>{title}</Button>)}
    </div>
    <p style={{ color: 'var(--text-3)' }}>Open this again from Settings › About.</p>
  </>
}
