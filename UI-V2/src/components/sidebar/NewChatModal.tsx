import { defaultsForExecutionHost } from '../../utils/settingsScope'
import { ExecutionRoutingDialog } from '../modals/ExecutionRoutingDialog'
import { RUNNER_STATUS } from '../settings/ExecutionRoutingSettings'
import { canRouteAutomatically, sanitizeRepositoryMatches, type WorkspaceRepositoryMatches } from '../../types/executionRouting'
import { isCefContext, sendToCEF } from '../../ipc/cefBridge'
import { COMPUTER_USE_ENABLED, MOBILE_COMPANION_ENABLED, SSH_ENABLED } from '../../config/buildFeatures'
import { useState, useEffect, useId, useRef, useCallback, useMemo } from 'react'
import { CircleAlert, FolderPlus, Monitor, RefreshCw, Route, SquareTerminal, X } from 'lucide-react'
import { useAppStore } from '../../store/useAppStore'
import { useShallow } from 'zustand/react/shallow'
import type { Provider } from '../../types/provider'
import { SelectionGrid } from '../shared/SelectionGrid'
import { WorkspacePicker } from './WorkspacePicker'
import { StatusIndicator } from '../shared/StatusIndicator'
import { COPILOT_CLI_PROVIDER_ID, DEFAULT_PROVIDER_ID, OPENCODE_CLI_PROVIDER_ID, providerCapabilities, providerDisabledOn } from '../../utils/providerMetadata'
import { Button, Card, IconButton, MenuSelect, Notice, Overlay } from '../ui'
import { buildCodexReasoningOptions, buildModelOptions, modelCatalogForDefaults, modelOptionFor, reasoningEffortForModel, selectedRuntimeModel } from '../chat/modelOptions'
import { ModelPickerContent } from '../chat/ModelPickerContent'
import { isAbsoluteRemoteWorkspace, isSshHost } from '../../utils/remoteWorkspace'
import { RemoteDirectoryBrowser } from './RemoteDirectoryBrowser'
import { focusableRowWith } from '../../utils/modalFocus'
import { NewChatBranchPicker, type SvnStartingBranch } from './NewChatBranchPicker'

const AUTOMATIC_HOST_OPTION = 'uam:auto-routing'

/** Why a remote computer cannot take a new chat, in words rather than its raw runner status. */
const RUNNER_UNAVAILABLE: Record<Exclude<keyof typeof RUNNER_STATUS, 'ready'>, string> = {
  installing: 'The remote runner is still setting up.',
  uninstalled: 'The remote runner is not set up.',
  offline: 'The computer is offline.',
  error: 'The remote runner reported an error.',
}
const runnerIssue = (status: keyof typeof RUNNER_STATUS) =>
  status === 'ready' ? '' : `${RUNNER_UNAVAILABLE[status]} Open Settings to configure this computer.`

export function NewChatModal({ companion = false, onCreated }: { companion?: boolean; onCreated?: () => void }) {
  // Focus on open (the New chat button, a menu item or the composer), restored on close even after a replaced step.
  // A row menu item closes with its menu, so the dialog then returns to the workspace it was opened for (its sidebar
  // header) or the open chat's row.
  const [returnTarget] = useState(() => {
    const opener = typeof document !== 'undefined' && document.activeElement instanceof HTMLElement && document.activeElement !== document.body ? document.activeElement : null
    const state = useAppStore.getState()
    return { opener, folderId: state.newChatFolderId, sessionId: state.activeSessionId }
  })
  const returnFocus = useCallback(() => returnTarget.opener?.isConnected ? returnTarget.opener
    : focusableRowWith('data-workspace-id', returnTarget.folderId) ?? focusableRowWith('data-session-id', returnTarget.sessionId), [returnTarget])
  const fieldId = useId()
  const addSession = useAppStore((s) => s.addSession)
  const setNewChatModalOpen = useAppStore((s) => s.setNewChatModalOpen)
  const folders = useAppStore(useShallow((s) => s.folders))
  const allProviders = useAppStore(useShallow((s) => s.providers))
  const providerAvailabilityOverrides = useAppStore(useShallow((s) => s.providerAvailability))
  // Like build-excluded providers, a provider switched off for a computer is not offered there.
  const providersFor = (hostId: string) => allProviders.filter((provider) => !providerDisabledOn(providerAvailabilityOverrides, provider.id, hostId))
  const globalDefaultNewChatProviderId = useAppStore((s) => s.defaultNewChatProviderId)
  const globalProviderChatDefaults = useAppStore(useShallow((s) => s.providerChatDefaults))
  const hostScopedSettingsValues = useAppStore(useShallow((s) => s.hostScopedSettingsValues))
	const executionHosts = useAppStore(useShallow((s) => s.executionHosts))
	const sessions = useAppStore(useShallow((s) => s.sessions))
	const resourceCollections = useAppStore(useShallow((s) => s.resourceCollections))
	const activeSessionId = useAppStore((s) => s.activeSessionId)
	const acpBindingBySessionId = useAppStore(useShallow((s) => s.acpBindingBySessionId))
  const providerModelCatalogs = useAppStore(useShallow((s) => s.providerModelCatalogs))
  const discoverProviderModels = useAppStore((s) => s.discoverProviderModels)
  const cliVersionManager = useAppStore(useShallow((s) => s.cliVersionManager))
  const addFolder = useAppStore((s) => s.addFolder)
  const browseFolderDirectory = useAppStore((s) => s.browseFolderDirectory)
  const newChatFolderId = useAppStore((s) => s.newChatFolderId)
  const newChatWorktreeContext = useAppStore((s) => s.newChatWorktreeContext)
  const gitEnabled = useAppStore((s) => s.gitEnabled)
  const gitAutoWorktree = useAppStore((s) => s.gitAutoWorktree)
  const svnEnabled = useAppStore((s) => s.svnEnabled)
  const gitDefaultBaseBranch = useAppStore((s) => s.gitDefaultBaseBranch)
  const activeFolderId = sessions.find((session) => session.id === activeSessionId)?.folderId ?? null
  const initialFolderId = [newChatFolderId, activeFolderId, folders[0]?.id]
    .find((candidate) => candidate !== null && candidate !== undefined && folders.some((folder) => folder.id === candidate)) ?? null
  const initialFolder = folders.find((folder) => folder.id === initialFolderId) ?? null
  // Builds without SSH have no routing state, so automatic routing stays unavailable.
  const executionRouting = useAppStore((state) => SSH_ENABLED ? state.executionRouting : undefined)
  const repositoryMatching = executionRouting?.repositoryMatching === true
  const [repositories, setRepositories] = useState<WorkspaceRepositoryMatches[]>([])
  const [routingOpen, setRoutingOpen] = useState(false)
  const [routingMode, setRoutingMode] = useState<'explicit' | 'automatic'>('explicit')
  const [name, setName] = useState('')
  const [sourceContextInvalid, setSourceContextInvalid] = useState(false)
  const [branchChoice, setBranchChoice] = useState<{ scope: string; branch: string | undefined } | null>(null)
  const [svnBranchChoice, setSvnBranchChoice] = useState<{ scope: string; branch: SvnStartingBranch | undefined } | null>(null)
  const [folderId, setFolderId] = useState<string | null>(initialFolderId)
  const defaultState = { defaultNewChatProviderId: globalDefaultNewChatProviderId, providerChatDefaults: globalProviderChatDefaults, hostScopedSettingsValues, executionHosts }
  const initialDefaults = defaultsForExecutionHost(defaultState, initialFolder?.executionHostId || 'local')
  const initialProviders = providersFor(initialFolder?.executionHostId || 'local')
  const initialProviderId =
    initialProviders.some((provider) => provider.id === initialDefaults.defaultNewChatProviderId)
      ? initialDefaults.defaultNewChatProviderId
      : initialProviders[0]?.id ?? DEFAULT_PROVIDER_ID
  const [chosenProviderId, setProviderId] = useState(initialProviderId)
	const [executionHostId, setExecutionHostId] = useState(initialFolder?.executionHostId || 'local')
  // Automatic routing chooses the computer later and natively skips disabled host/provider pairs.
  const providers = useMemo(() => routingMode === 'automatic' ? allProviders : providersFor(executionHostId), [allProviders, providerAvailabilityOverrides, executionHostId, routingMode])
  const effectiveDefaults = routingMode === 'explicit' ? defaultsForExecutionHost(defaultState, executionHostId) : defaultState
  const defaultNewChatProviderId = effectiveDefaults.defaultNewChatProviderId
  const providerChatDefaults = effectiveDefaults.providerChatDefaults
  // A choice hidden by the computer switch falls back in the same render, so nothing acts on the hidden provider.
  const providerId = providers.some((provider) => provider.id === chosenProviderId) ? chosenProviderId
    : providers.some((provider) => provider.id === defaultNewChatProviderId) ? defaultNewChatProviderId : providers[0]?.id ?? chosenProviderId
  const providerChoiceExplicit = useRef(false)
	const [remoteWorkspace, setRemoteWorkspace] = useState(initialFolder?.executionHostId && initialFolder.executionHostId !== 'local' ? initialFolder.directory : '')
  const [modelId, setModelId] = useState(initialDefaults.providerChatDefaults[initialProviderId]?.modelId ?? '')
  const [reasoningEffort, setReasoningEffort] = useState(initialDefaults.providerChatDefaults[initialProviderId]?.reasoningEffort ?? '')
  const [creatingChat, setCreatingChat] = useState(false)
  const [chatError, setChatError] = useState('')
  const [creatingWorkspace, setCreatingWorkspace] = useState(false)
  const [workspaceError, setWorkspaceError] = useState('')
  const [remoteBrowserOpen, setRemoteBrowserOpen] = useState(false)
  const nameRef = useRef<HTMLInputElement>(null)
  const browseRef = useRef<HTMLButtonElement>(null)
  const remotePathRef = useRef<HTMLInputElement>(null)
  const moreOptionsRef = useRef<HTMLElement>(null)
  // The remote browser and SSH routing replace this form; returning from one refocuses the control that opened it.
  const [stepReturn, setStepReturn] = useState<'browse' | 'routing' | null>(null)
  const creatingChatRef = useRef(false)
  const workspaceChoices = useRef<Record<string, { folderId: string | null; path: string }>>({})
  const providerChoices = useRef<Record<string, { modelId: string; effort: string }>>({})
  const requestedFolderRef = useRef(initialFolder?.id === newChatFolderId ? newChatFolderId : null)

  const requestClose = useCallback(() => {
    if (creatingChatRef.current) return
    setNewChatModalOpen(false)
  }, [setNewChatModalOpen])

  useEffect(() => {
    nameRef.current?.focus()
  }, [])

  // A passive effect, so it runs after the remounted form's own children (the model search) take focus on mount.
  useEffect(() => {
    if (!stepReturn || remoteBrowserOpen || routingOpen) return
    const target = stepReturn === 'browse' ? browseRef.current ?? remotePathRef.current : moreOptionsRef.current
    ;(target ?? nameRef.current)?.focus()
    setStepReturn(null)
  }, [stepReturn, remoteBrowserOpen, routingOpen])

  // One match request per open: this modal mounts per open, so the list is cached for its lifetime.
  useEffect(() => {
    if (!repositoryMatching) return
    let cancelled = false
    void sendToCEF({ action: 'listRepositoryMatches', payload: {} }).then((response) => {
      if (!cancelled && response.ok) setRepositories(sanitizeRepositoryMatches(response.data))
    })
    return () => { cancelled = true }
  }, [repositoryMatching])

  useEffect(() => {
    if (folders.length === 0) {
      if (folderId !== null) setFolderId(null)
      return
    }

    if (folderId === null && executionHostId !== 'local') return
    const folderExists = folderId !== null && folders.some((f) => f.id === folderId && (f.executionHostId || 'local') === executionHostId)
    if (!folderExists) {
	  const compatible = folders.find((folder) => (folder.executionHostId || 'local') === executionHostId)
	  setFolderId(compatible?.id ?? null)
	  if (compatible && executionHostId !== 'local') setRemoteWorkspace(compatible.directory)
    }
  }, [executionHostId, folders, folderId])

  useEffect(() => {
    if (newChatFolderId === null || requestedFolderRef.current === newChatFolderId) return
    const folder = folders.find((candidate) => candidate.id === newChatFolderId)
    if (folder) {
      requestedFolderRef.current = newChatFolderId
      if ((folder.executionHostId || 'local') !== executionHostId) chooseHost(folder.executionHostId || 'local')
      setFolderId(newChatFolderId)
	  if ((folder.executionHostId || 'local') !== 'local') setRemoteWorkspace(folder.directory)
    }
  }, [folders, newChatFolderId])

  useEffect(() => {
    if (providerId !== chosenProviderId) {
      setProviderId(providerId)
      setModelId(providerChatDefaults[providerId]?.modelId ?? '')
	  setReasoningEffort(providerChatDefaults[providerId]?.reasoningEffort ?? '')
    }
  }, [providerId, chosenProviderId, providerChatDefaults])

  // Close on Escape
  useEffect(() => {
    const handler = (e: KeyboardEvent) => {
      if (e.key === 'Escape') {
        if (e.defaultPrevented || (e.target instanceof Element && e.target.closest('[role="listbox"]'))) return
        if (remoteBrowserOpen) {
          setStepReturn('browse')
          setRemoteBrowserOpen(false)
          return
        }

        if (routingOpen) return
        requestClose()
      }
    }
    window.addEventListener('keydown', handler)
    return () => window.removeEventListener('keydown', handler)
  }, [remoteBrowserOpen, routingOpen, requestClose])

  const selectedFolder =
    (folderId !== null ? folders.find((f) => f.id === folderId && (f.executionHostId || 'local') === executionHostId) : null) ?? null
  const automaticAvailable = executionRouting !== undefined && canRouteAutomatically(executionRouting, selectedFolder ?? undefined, providerId, repositories.find((item) => item.folderId === selectedFolder?.id))
  useEffect(() => { if (!automaticAvailable) setRoutingMode('explicit') }, [automaticAvailable])
  useEffect(() => {
    if (!newChatWorktreeContext) return
    const source = sessions.find((candidate) => candidate.id === newChatWorktreeContext.sourceChatId)
    if (!source || source.importedReadOnly || source.workspaceIsolationKind !== 'gitWorktree' || source.folderId !== folderId ||
      (source.executionHostId || 'local') !== newChatWorktreeContext.expectedExecutionHostId || executionHostId !== newChatWorktreeContext.expectedExecutionHostId ||
      source.workspaceWorktreeDirectory !== newChatWorktreeContext.expectedWorkspaceDirectory || routingMode !== 'explicit') {
      setSourceContextInvalid(true)
      setChatError('The selected worktree changed. Choose a workspace again before creating a chat.')
      setNewChatModalOpen(true, folderId, null)
    }
  }, [newChatWorktreeContext, sessions, folderId, executionHostId, routingMode, setNewChatModalOpen])
  const selectedProvider = providers.find((provider) => provider.id === providerId)
  const selectedExecutionHost = executionHosts.find((host) => host.id === executionHostId)
  const isRemote = executionHostId !== 'local'
  const hostIssue = !selectedExecutionHost ? 'This computer is no longer available. Choose another computer.'
    : routingMode !== 'automatic' && isRemote && selectedExecutionHost.runnerStatus !== 'ready'
      ? runnerIssue(selectedExecutionHost.runnerStatus) : ''

  // Use the same availability rules for the picker and the Create action.
  const providerAvailability = (provider: Provider | undefined) => {
    const readiness = routingMode !== 'automatic' && !isRemote ? cliVersionManager.providers.find((item) => item.providerId === provider?.id) : undefined
    const status = readiness?.status ?? 'unknown'
    // A check that failed, timed out or is still running says nothing about whether the CLI runs; launch keeps its own version gate.
    const checkFailed = status === 'unavailable' && Boolean(readiness?.checkError)
    const confirmedUnavailable = status === 'unavailable' && !checkFailed
    const structuredBlocked = !provider || provider.supportsStructured === false ||
      (routingMode !== 'automatic' && !isRemote && (confirmedUnavailable || ['installing', 'known-incompatible'].includes(status)))
    const terminalBlocked = !provider || provider.supportsCli === false ||
      (routingMode !== 'automatic' && !isRemote && (confirmedUnavailable || (provider.id === COPILOT_CLI_PROVIDER_ID && status === 'known-incompatible')))
    const issues: string[] = []
    let readinessOnlyInforms = false
    if (!provider) issues.push('No provider is available. Enable one in Settings > Providers.')
    else {
      if (provider.supportsStructured === false) issues.push(provider.supportsCli !== false ? 'This provider supports terminal chat only.' : 'This provider does not support structured chat. Choose another provider or check Settings.')
      if (provider.supportsCli === false && provider.supportsStructured === false) issues.push('This provider does not support terminal chat. Choose another provider or check Settings.')
      if (routingMode !== 'automatic' && !isRemote && (provider.supportsStructured !== false || readiness) && (['checking', 'installing', 'known-incompatible', 'unavailable'].includes(status) || Boolean(readiness?.checkError))) {
        // Native reports a confirmed-missing CLI with its generic check-failure text.
        const message = confirmedUnavailable ? `${provider.name} is not installed or not on PATH.` : status === 'installing' ? 'Installing the provider CLI.' : readiness?.checkError || readiness?.message || ({
          unknown: 'Provider readiness has not been checked.',
          checking: 'Checking provider compatibility.',
          installing: 'Installing the provider CLI.',
          untested: 'This provider version has not been verified for structured chat.',
          'untested-newer': 'This provider version is newer than the verified range.',
          'known-incompatible': 'This provider version is incompatible with structured chat.',
          unavailable: 'The provider CLI is unavailable.',
        } as Record<string, string>)[status]
        readinessOnlyInforms = status === 'checking' || checkFailed
        issues.push(status === 'checking' ? message : `${message}${provider.id === COPILOT_CLI_PROVIDER_ID && status === 'known-incompatible' ? ' Terminal fallback is also unavailable.' : ''} Check Settings > CLI Version.`)
      }
    }
    return { structuredBlocked, terminalBlocked, issues, blockingIssue: issues[issues.length - (readinessOnlyInforms ? 2 : 1)] }
  }
  const availability = providerAvailability(selectedProvider)
  const structuredCreationBlocked = Boolean(hostIssue) || availability.structuredBlocked
  const terminalCreationBlocked = Boolean(hostIssue) || availability.terminalBlocked
  const terminalFallback = !companion && structuredCreationBlocked && !terminalCreationBlocked
  const providerBlocksCreate = companion ? availability.structuredBlocked : availability.structuredBlocked && availability.terminalBlocked

  const handleCreate = async () => {
    if (creatingChatRef.current || !canCreate || (companion ? structuredCreationBlocked : structuredCreationBlocked && terminalCreationBlocked)) return
    creatingChatRef.current = true
    setCreatingChat(true)
    setChatError('')
    const n = name.trim() || 'New chat'
    const effort = reasoningOptions.length === 0 ? '' : reasoningEffortForModel(cachedAcp, selectedModelId, reasoningEffort, providerId === COPILOT_CLI_PROVIDER_ID)
    try {
      const created = routingMode === 'automatic'
        ? await addSession(n, selectedFolder?.id ?? null, providerId, undefined, undefined, terminalFallback ? 'cli' : 'chat', executionHostId, selectedWorkspace, 'automatic')
        : isRemote && selectedSvnBranch
        ? await addSession(n, selectedFolder?.id ?? null, providerId, selectedModelId, effort, terminalFallback ? 'cli' : 'chat', executionHostId, selectedWorkspace, 'explicit', { svnBranch: selectedSvnBranch })
        : isRemote
        ? await addSession(n, selectedFolder?.id ?? null, providerId, selectedModelId, effort, terminalFallback ? 'cli' : 'chat', executionHostId, selectedWorkspace)
        : newChatWorktreeContext
        ? await addSession(n, selectedFolder!.id, providerId, selectedModelId, effort, terminalFallback ? 'cli' : 'chat', 'local', '', 'explicit', newChatWorktreeContext)
        : selectedGitBaseBranch !== undefined
        ? await addSession(n, selectedFolder!.id, providerId, selectedModelId, effort, terminalFallback ? 'cli' : 'chat', 'local', '', 'explicit', { gitBaseBranch: selectedGitBaseBranch })
        : selectedSvnBranch
        ? await addSession(n, selectedFolder!.id, providerId, selectedModelId, effort, terminalFallback ? 'cli' : 'chat', 'local', '', 'explicit', { svnBranch: selectedSvnBranch })
        : await addSession(n, selectedFolder!.id, providerId, selectedModelId, effort, terminalFallback ? 'cli' : 'chat')
      if (created) {
        onCreated?.()
        return // The store closes the modal only after successful creation.
      }
      setChatError('The chat could not be created. Check the workspace and provider, then try again.')
    } catch (error) {
      setChatError(error instanceof Error ? error.message : 'The chat could not be created. Try again.')
    }
    creatingChatRef.current = false
    setCreatingChat(false)
  }

	const providerSessions = sessions.filter((session) => !session.temporaryParentChatId && session.providerId === providerId)
	const workspaceKey = (value: string | undefined) => {
	  const normalized = (value ?? '').trim().replace(/\\/g, '/').replace(/\/+$/, '')
	  return selectedExecutionHost?.platform.toLowerCase() === 'windows'
		? normalized.toLowerCase()
		: normalized
	}
	const selectedWorkspace = newChatWorktreeContext?.expectedWorkspaceDirectory ?? (isRemote ? selectedFolder?.directory ?? remoteWorkspace.trim() : selectedFolder?.directory ?? '')
  const branchUnavailableReason = companion || !isCefContext() ? 'Branch selection is available in the desktop app.'
    : routingMode === 'automatic' ? 'Choose a computer explicitly to select a starting branch.'
    : isRemote ? 'Starting branch selection is available for local workspaces.'
    : !gitEnabled || !gitAutoWorktree ? 'Enable Git and automatic worktrees in Version Control settings to choose a branch.'
    : !selectedFolder?.directory ? 'Choose a workspace to select a starting branch.'
    : newChatWorktreeContext || sourceContextInvalid ? 'The selected worktree keeps its current branch.' : ''
  const branchScope = JSON.stringify([folderId, selectedWorkspace, executionHostId, routingMode, branchUnavailableReason])
  // Fence both rendered choices and Create immediately; effects alone allow one stale render.
  const selectedGitBaseBranch = !branchUnavailableReason && branchChoice?.scope === branchScope ? branchChoice.branch : undefined
  // SVN working copies list their branches locally and over SSH alike; switching applies once the chat exists.
  const svnBranchesAvailable = !companion && isCefContext() && routingMode === 'explicit' && svnEnabled && Boolean(selectedFolder?.id) && !newChatWorktreeContext && !sourceContextInvalid
  const selectedSvnBranch = svnBranchesAvailable && svnBranchChoice?.scope === branchScope ? svnBranchChoice.branch : undefined
  useEffect(() => { setBranchChoice(null) }, [branchScope])
	const discoverySession = providerSessions.find((session) => (session.executionHostId ?? 'local') === executionHostId && workspaceKey(session.workspaceDirectory) === workspaceKey(selectedWorkspace))
	const scopedCatalog = providerModelCatalogs.find((catalog) => catalog.providerId === providerId && catalog.executionHostId === executionHostId && workspaceKey(catalog.workspaceDirectory) === workspaceKey(selectedWorkspace))
	const liveBinding = discoverySession ? acpBindingBySessionId[discoverySession.id] : undefined
	const cachedAcp = modelCatalogForDefaults(scopedCatalog
	  ? { ...(liveBinding ?? scopedCatalog),
	      availableModels: scopedCatalog.availableModels.length ? scopedCatalog.availableModels : liveBinding?.availableModels ?? [],
	      configOptions: liveBinding?.configOptions?.length ? liveBinding.configOptions : scopedCatalog.configOptions,
	      modelsLoading: scopedCatalog.modelsLoading,
	      modelRefreshError: scopedCatalog.modelRefreshError,
	    }
	  : liveBinding)
	const modelOptions = buildModelOptions(cachedAcp, modelId, selectedProvider ?? undefined, providerId, true, providerChatDefaults[providerId]).filter((option) => !option.disabled)
	const selectedModelId = modelOptionFor(modelOptions, modelId).id
  useEffect(() => {
    if (providerId === OPENCODE_CLI_PROVIDER_ID && selectedModelId !== modelId) setModelId(selectedModelId)
  }, [providerId, selectedModelId, modelId])
	const runtimeSupportsReasoning = (selectedRuntimeModel(cachedAcp, selectedModelId)?.supportedReasoningEfforts?.length ?? 0) > 0
	const capabilities = providerCapabilities(providerId, selectedProvider ?? undefined)
	const reasoningOptions = (capabilities.hasReasoningEffort || runtimeSupportsReasoning) && !(selectedRuntimeModel(cachedAcp, selectedModelId)?.supportedReasoningEfforts?.length === 0)
	  ? buildCodexReasoningOptions(
	      cachedAcp,
	      selectedModelId,
	      reasoningEffort,
	      providerId === COPILOT_CLI_PROVIDER_ID ? capabilities.reasoningOptions.map((option) => option.id) : undefined
	    )
	  : []
  const requestModelDiscovery = () => {
	if (structuredCreationBlocked || !selectedWorkspace || (isRemote && !isAbsoluteRemoteWorkspace(selectedExecutionHost?.platform, selectedWorkspace))) return
	void discoverProviderModels('', providerId, selectedWorkspace, executionHostId)
  }
  const canCreate = !sourceContextInvalid && Boolean(selectedExecutionHost) && (isRemote
    ? isAbsoluteRemoteWorkspace(selectedExecutionHost?.platform, selectedWorkspace)
    : selectedFolder !== null && Boolean(selectedWorkspace))

  const remoteWorkspaceIssue = isRemote && !canCreate ? 'Enter an absolute workspace path.' : ''
  // Every disabled Create names its cause in the footer. A stale worktree choice already shows its error there.
  const createBlockedFault = hostIssue || (providerBlocksCreate ? availability.blockingIssue ?? 'This provider cannot create chats here. Choose another provider.' : '')
  const createBlockedReason = sourceContextInvalid ? '' : createBlockedFault || remoteWorkspaceIssue ||
    (!isRemote && !canCreate ? selectedFolder ? 'This workspace has no folder. Choose another workspace.' : 'Choose a workspace to create this chat.' : '')
  const createWorkspace = async () => {
    if (creatingWorkspace) return
    setCreatingWorkspace(true)
    setWorkspaceError('')
    try {
      const directory = await browseFolderDirectory('')
      const workspaceName = directory?.replace(/[\\/]+$/, '').split(/[\\/]/).pop() || 'Workspace'
      const created = directory ? await addFolder(workspaceName, null, directory) : false
      if (directory && !created) setWorkspaceError('The workspace could not be created. Choose another folder.')
    } catch (error) {
      setWorkspaceError(error instanceof Error ? error.message : 'The workspace could not be created. Try again.')
    } finally {
      setCreatingWorkspace(false)
    }
  }

  const chooseProvider = (nextProviderId: string, nextHostId = executionHostId, explicit = true) => {
    if (explicit) providerChoiceExplicit.current = true
    providerChoices.current[`${executionHostId}\n${providerId}`] = { modelId, effort: reasoningEffort }
    const saved = providerChoices.current[`${nextHostId}\n${nextProviderId}`]
    const defaults = defaultsForExecutionHost(defaultState, nextHostId).providerChatDefaults[nextProviderId]
    setProviderId(nextProviderId)
    setModelId(saved?.modelId ?? defaults?.modelId ?? '')
    setReasoningEffort(saved?.effort ?? defaults?.reasoningEffort ?? '')
  }
  const chooseHost = (hostId: string) => {
    if (newChatWorktreeContext && hostId !== executionHostId) setNewChatModalOpen(true, null, null)
    setSourceContextInvalid(false); setChatError('')
    workspaceChoices.current[executionHostId] = { folderId, path: remoteWorkspace }
    const saved = workspaceChoices.current[hostId]
    const compatible = folders.find((folder) => (folder.executionHostId || 'local') === hostId)
    const preferred = defaultsForExecutionHost(defaultState, hostId).defaultNewChatProviderId
    const nextProvider = !providerChoiceExplicit.current && providersFor(hostId).some(provider => provider.id === preferred) ? preferred : providerId
    chooseProvider(nextProvider, hostId, false)
    setExecutionHostId(hostId)
    setFolderId(saved ? saved.folderId : compatible?.id ?? null)
    setRemoteWorkspace(saved ? saved.path : hostId !== 'local' ? compatible?.directory ?? '' : '')
    setWorkspaceError('')
  }

  // One dialog at a time: the remote browser and SSH routing replace this form as steps, never stacked on it.
  if (remoteBrowserOpen && selectedExecutionHost) {
    return <RemoteDirectoryBrowser
      host={selectedExecutionHost}
      initialPath={remoteWorkspace}
      onCancel={() => { setStepReturn('browse'); setRemoteBrowserOpen(false) }}
      onSelect={(directory) => {
        setRemoteWorkspace(directory)
        setStepReturn('browse')
        setRemoteBrowserOpen(false)
      }}
      returnFocusTo={returnFocus}
      className={MOBILE_COMPANION_ENABLED && companion ? 'uam-companion-overlay' : undefined}
    />
  }
  if (SSH_ENABLED && routingOpen) return <ExecutionRoutingDialog onClose={() => { setStepReturn('routing'); setRoutingOpen(false) }} />

  return (
    // label as well as the visible title: scripts/perf_driven.py finds this dialog by [aria-label="New chat"].
    // The phone browser's overlay class keeps its 16px fields once the dialog is portalled out of the companion shell.
    <Overlay open zIndex={50} label="New chat" labelledBy={`${fieldId}-title`} className={MOBILE_COMPANION_ENABLED && companion ? 'uam-companion-overlay' : undefined} onBackdropMouseDown={requestClose} returnFocusTo={returnFocus}>
      <Card
        elevation={2}
        flush
        className="flex max-h-[calc(100vh-32px)] w-full max-w-4xl flex-col overflow-hidden"
        style={{ borderRadius: 'var(--r-lg)' }}
      >
        {/* Header */}
        <div
          className="flex shrink-0 items-center justify-between px-5 py-3"
          style={{ borderBottom: '1px solid var(--border)' }}
        >
          <h2 id={`${fieldId}-title`} className="text-sm font-semibold" style={{ color: 'var(--text)' }}>
            New chat
          </h2>
          <IconButton icon={<X size={16} />} label="Close new chat" disabled={creatingChat} onClick={requestClose} />
        </div>

        <div className="min-h-0 flex-1 overflow-y-auto p-4 space-y-3 md:grid md:grid-cols-2 md:items-start md:gap-x-5 md:space-y-0">
          <div className="min-w-0 space-y-3">
          {/* Name */}
          <div>
            <label htmlFor={`${fieldId}-name`} className="mb-1.5 block text-xs font-medium" style={{ color: 'var(--text-2)' }}>Chat name</label>
            <input
              ref={nameRef}
              id={`${fieldId}-name`}
              type="text"
              value={name}
              onChange={(e) => setName(e.target.value)}
              onKeyDown={(e) => {
                if (e.key === 'Enter') void handleCreate()
              }}
              placeholder="New chat"
              className="w-full rounded-md px-3 py-2 text-sm outline-none transition-all duration-150"
              style={{
                background: 'var(--surface-up)',
                border: '1px solid var(--border)',
                color: 'var(--text)',
                fontFamily: 'inherit',
              }}
            />
          </div>

          <section aria-label="Workspace" className="space-y-3">
          <h3 className="-mb-2 font-medium uppercase" style={{ color: 'var(--text-3)', fontSize: 'var(--fs-xs)', letterSpacing: '0.08em' }}>Workspace</h3>
          <div>
          <div className="mb-1.5 text-xs font-medium" style={{ color: 'var(--text-2)' }}>Runs on</div>
          <SelectionGrid
            label="Runs on"
            value={routingMode === 'automatic' ? AUTOMATIC_HOST_OPTION : executionHostId}
            options={[...(SSH_ENABLED ? [{ id: AUTOMATIC_HOST_OPTION, label: 'Automatic', icon: <Monitor size={18} aria-hidden />, disabled: creatingChat || !automaticAvailable, issues: automaticAvailable ? [] : ['Configure routing for this workspace.'] }] : []), ...executionHosts.filter((host) => SSH_ENABLED || !isSshHost(host)).map((host) => ({
              id: host.id,
              label: host.label,
              icon: <Monitor size={18} aria-hidden />,
              detail: isSshHost(host) ? host.sshAlias : undefined,
              tone: isSshHost(host) ? RUNNER_STATUS[host.runnerStatus].tone : undefined,
              // The status words for a ready computer; an unavailable one is described by its issue instead.
              status: isSshHost(host) && host.runnerStatus === 'ready' ? RUNNER_STATUS.ready.label : undefined,
              disabled: creatingChat || (isSshHost(host) && host.runnerStatus !== 'ready'),
              issues: isSshHost(host) && host.runnerStatus !== 'ready'
                ? [runnerIssue(host.runnerStatus)] : [],
            }))]}
            onChange={(hostId) => { if (hostId === AUTOMATIC_HOST_OPTION) { if (newChatWorktreeContext) setNewChatModalOpen(true, folderId, null); setSourceContextInvalid(false); setChatError(''); setRoutingMode('automatic') } else { setRoutingMode('explicit'); chooseHost(hostId) } }}
          />
          </div>
          {/* Folder */}
          {folders.some((folder) => (folder.executionHostId || 'local') === executionHostId) && (
            <div>
              <div className="text-xs font-medium mb-1.5 block" style={{ color: 'var(--text-2)' }}>
                Folder
              </div>
              <WorkspacePicker
                label="Folder"
                value={folderId}
                folders={folders}
                collections={resourceCollections}
                executionHostId={executionHostId}
                remoteEmptyOption={isRemote ? { label: 'New remote workspace…', description: `Create on ${selectedExecutionHost?.label}` } : undefined}
                onChange={(nextFolderId) => {
                  if (newChatWorktreeContext && nextFolderId !== folderId) setNewChatModalOpen(true, nextFolderId, null)
                  setSourceContextInvalid(false); setChatError('')
				  setFolderId(nextFolderId)
				  const folder = folders.find((candidate) => candidate.id === nextFolderId)
				  if (folder && isRemote) setRemoteWorkspace(folder.directory)
				}}
              />
            </div>
          )}

          {newChatWorktreeContext && <p role="status" className="text-xs" style={{ color: 'var(--text-2)' }}>Using the selected worktree: {sessions.find((source) => source.id === newChatWorktreeContext.sourceChatId)?.workspaceBranchName || 'existing worktree'}.</p>}

          {!newChatWorktreeContext && <NewChatBranchPicker
            key={branchScope}
            folderId={selectedFolder?.id ?? ''}
            defaultBranch={gitDefaultBaseBranch}
            value={selectedGitBaseBranch}
            unavailableReason={branchUnavailableReason}
            disabled={creatingChat}
            onChange={(branch) => { setBranchChoice({ scope: branchScope, branch }); setChatError('') }}
            svnAvailable={svnBranchesAvailable}
            svnValue={selectedSvnBranch?.path}
            onSvnChange={(branch) => { setSvnBranchChoice({ scope: branchScope, branch }); setChatError('') }}
          />}

          {isRemote && (
            <div>
              <label htmlFor={`${fieldId}-remote-path`} className="text-xs font-medium mb-1.5 block" style={{ color: 'var(--text-2)' }}>
                Remote workspace path
              </label>
              <div className="flex items-center gap-2">
                <div className="relative min-w-0 flex-1">
                <input
                  ref={remotePathRef}
                  id={`${fieldId}-remote-path`}
                  aria-invalid={!canCreate || undefined}
                  aria-describedby={[`${fieldId}-remote-path-hint`, workspaceError ? 'new-chat-workspace-error' : ''].filter(Boolean).join(' ')}
                  type="text"
                  value={remoteWorkspace}
                  onChange={(event) => setRemoteWorkspace(event.target.value)}
                  readOnly={selectedFolder !== null}
                  placeholder="/absolute/path/on/selected/host"
                  className="w-full rounded-md pl-3 pr-10 py-2 text-sm outline-none"
                  style={{ background: 'var(--surface-up)', border: '1px solid var(--border)', color: 'var(--text)', fontFamily: 'var(--font-mono)' }}
                />
                <span className="absolute right-3 top-1/2 -translate-y-1/2"><StatusIndicator issues={remoteWorkspaceIssue ? [remoteWorkspaceIssue] : []} okLabel="Absolute workspace path" /></span>
                </div>
                {!selectedFolder && (
                  <Button
                    ref={browseRef}
                    variant="secondary"
                    size="md"
                    disabled={selectedExecutionHost?.runnerStatus !== 'ready'}
                    onClick={() => setRemoteBrowserOpen(true)}
                  >
                    Browse
                  </Button>
                )}
              </div>
			  <p id={`${fieldId}-remote-path-hint`} className="mt-1 text-xs" style={{ color: 'var(--text-3)' }}>
				{selectedFolder ? 'Owned by the selected workspace.' : `Read only by ${selectedExecutionHost?.label}.`}{COMPUTER_USE_ENABLED && ' Computer Use is off for remote chats.'}
              </p>
            </div>
          )}

          {!companion && !selectedFolder && !isRemote && <div className="flex items-center gap-2">
            <Button className="flex-1" variant="secondary" size="sm" leadingIcon={<FolderPlus size={14} />} disabled={creatingWorkspace} onClick={() => void createWorkspace()}>
              {creatingWorkspace ? 'Choosing…' : 'Choose workspace'}
            </Button>
          </div>}
          {workspaceError && <p id="new-chat-workspace-error" role="alert" className="flex items-center gap-1.5 text-xs" style={{ color: 'var(--error)' }}><CircleAlert size={12} aria-hidden />{workspaceError}</p>}
          {SSH_ENABLED && (
            <details className="-mt-1">
              <summary ref={moreOptionsRef} className="cursor-pointer select-none text-xs" style={{ color: 'var(--text-3)' }}>More options</summary>
              <div className="mt-2 flex justify-start">
                <Button variant="ghost" size="sm" leadingIcon={<Route size={13} />} disabled={creatingChat} onClick={() => setRoutingOpen(true)}>Configure SSH routing</Button>
              </div>
            </details>
          )}
          </section>
          </div>
          <section aria-label="Provider and model" className="flex min-w-0 flex-col gap-3">
          <div className="-mb-2 flex items-center justify-between gap-2">
            <h3 className="font-medium uppercase" style={{ color: 'var(--text-3)', fontSize: 'var(--fs-xs)', letterSpacing: '0.08em' }}>Provider and model</h3>
            <IconButton
              label={cachedAcp?.modelsLoading ? isRemote ? 'Discovering remote models…' : 'Discovering models…' : isRemote ? 'Discover remote models' : 'Refresh models'}
              icon={<RefreshCw size={14} className={cachedAcp?.modelsLoading ? 'animate-spin motion-reduce:animate-none' : undefined} />}
              disabled={routingMode === 'automatic' || !canCreate || structuredCreationBlocked || Boolean(cachedAcp?.modelsLoading)}
              onClick={requestModelDiscovery}
            />
          </div>
          <Card
            elevation={0}
            flush
            className="overflow-hidden"
            style={{
              opacity: routingMode === 'automatic' ? 0.5 : 1,
              pointerEvents: routingMode === 'automatic' ? 'none' : undefined,
            }}
          >
            <ModelPickerContent
              key={providers.map((provider) => provider.id).join()} providers={providers} providerId={providerId} currentModelId={selectedModelId}
              activeOptions={modelOptions} activeLoading={cachedAcp?.modelsLoading} activeError={cachedAcp?.modelRefreshError}
              modelDisabled={routingMode === 'automatic'} canChangeProvider={routingMode !== 'automatic'}
              workspaceDirectory={selectedWorkspace} executionHostId={executionHostId} listHeight={400}
              onClose={requestClose}
              onSelect={(nextProviderId, nextModelId) => {
                if (nextProviderId !== providerId) {
                  chooseProvider(nextProviderId)
                  setModelId(nextModelId)
                  return
                }
                setModelId(nextModelId)
                setReasoningEffort(reasoningEffortForModel(cachedAcp, nextModelId, reasoningEffort, providerId === COPILOT_CLI_PROVIDER_ID))
              }}
            />
          </Card>
          {availability.issues.length > 0 && !providerBlocksCreate && <p className="flex items-center gap-1.5 text-xs" style={{ color: 'var(--text-2)' }}>{availability.issues[availability.issues.length - 1]}</p>}
          {terminalFallback && <p role="status" className="flex items-center gap-2 text-xs" style={{ color: 'var(--text)' }}><SquareTerminal size={14} aria-hidden />Creates a terminal chat. Structured chat is unavailable.</p>}

          <div role="group" aria-label="Model and reasoning" className="space-y-3">
            <StatusIndicator issues={cachedAcp?.modelRefreshError ? [cachedAcp.modelRefreshError] : cachedAcp?.modelsLoading ? ['Discovering models.'] : []} okLabel="Model options available" />
            {cachedAcp?.modelRefreshError && (
              <Notice
                key={`${providerId}\n${executionHostId}\n${workspaceKey(selectedWorkspace)}\n${cachedAcp.modelRefreshError}`}
                tone="error"
                title="Model refresh failed"
                dismissLabel="Dismiss model refresh error"
                actions={<Button variant="secondary" size="sm" onClick={() => {
                  requestModelDiscovery()
                }}>Retry</Button>}
              >
                {cachedAcp.modelRefreshError}
              </Notice>
            )}
            {reasoningOptions.length > 0 && (
              <div>
                <label htmlFor={`${fieldId}-reasoning`} className="mb-1.5 block text-xs font-medium" style={{ color: 'var(--text-2)' }}>Reasoning effort</label>
                <MenuSelect
                  id={`${fieldId}-reasoning`}
                  label="Reasoning effort"
                  disabled={routingMode === 'automatic'}
                  value={routingMode === 'automatic' ? '' : reasoningEffortForModel(cachedAcp, selectedModelId, reasoningEffort, providerId === COPILOT_CLI_PROVIDER_ID)}
                  options={routingMode === 'automatic' ? [{ value: '', label: 'Provider default' }] : reasoningOptions.map((option) => ({ value: option.id, label: option.label, description: option.detail }))}
                  onChange={setReasoningEffort}
                />
              </div>
            )}
          </div>
          </section>
        </div>

        {/* Footer */}
        {chatError && <div role="alert" className="px-5 pt-3 text-xs" style={{ color: 'var(--error)' }}>{chatError}</div>}
        <div
          className="flex shrink-0 items-center justify-end gap-2 px-5 py-3"
          style={{ borderTop: '1px solid var(--border)' }}
        >
          {createBlockedReason && <p id="new-chat-create-blocked" role={createBlockedFault ? 'alert' : 'status'} className="mr-auto flex min-w-0 items-center gap-1.5 text-xs" style={{ color: createBlockedFault ? 'var(--error)' : 'var(--text-2)' }}>{createBlockedFault && <CircleAlert size={12} aria-hidden className="shrink-0" />}{createBlockedReason}</p>}
          <Button variant="ghost" size="md" disabled={creatingChat} onClick={requestClose}>Cancel</Button>
          <Button
            variant="primary"
            size="md"
            onClick={() => void handleCreate()}
            disabled={creatingChat || !canCreate || (companion ? structuredCreationBlocked : structuredCreationBlocked && terminalCreationBlocked)}
            disabledReason={createBlockedReason || undefined}
            aria-busy={creatingChat || undefined}
          >
            {creatingChat ? 'Creating…' : 'Create chat'}
          </Button>
        </div>
      </Card>
    </Overlay>
  )
}
