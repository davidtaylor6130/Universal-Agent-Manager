import { sameRoutingWaitHosts } from '../../types/hostLoad'
import { customIconsEqual } from '../../types/customIcon'
// Equivalence checkers, binding builders, message reconciler, and request-clear
// helpers. Extracted from useAppStore.ts (MO-1). Module-level mutable state
// (pendingProviderChatDefaults, lastPushStatusUpdateAtMs) is exported for use
// by the push deserializer.

import type { Session, Folder } from '../../types/session'
import type { Attachment, Message, MessageBlock } from '../../types/message'
import type { Provider } from '../../types/provider'
import { readChatViewMode } from '../../utils/chatGridStorage'
import { COMPUTER_USE_ENABLED, COPILOT_ENABLED, CUSTOM_ACP_ENABLED } from '../../config/buildFeatures'
import {
  DEFAULT_PROVIDER_ID,
  COPILOT_CLI_PROVIDER_ID,
  normalizeCliProviderIdAlias,
} from '../../utils/providerMetadata'
import {
  sanitizeManagedOriginRunId,
  sanitizeNativeInputId,
  sanitizeOriginRequestId,
  messageAttachments,
  sanitizeNativeModelOptions,
  sanitizeManualCompaction,
  sanitizeTurnEvent,
  sanitizeToolCall,
  normalizeAcpApprovalMode,
  normalizeCommandSafetyTier,
  normalizeAcpModelId,
  normalizeCodexReasoningEffort,
  normalizeCodexServiceTier,
  normalizeMemoryLevel,
  memoryEnabledForLevel,
} from './sanitizers'
import {
  pendingModelByChatId,
  pendingRequestIdsByKey,
  pendingViewModeBySessionId,
} from '../push/pushBuffers'
import type {
  AcpAgentInfo,
  AcpBinding,
  AcpCommand,
  AcpConfigOption,
  AcpDiagnosticEntry,
  AcpLifecycleState,
  AcpMode,
  AcpModel,
  AcpPendingPermission,
  AcpPendingUserInput,
  AcpPlanEntry,
  AcpProviderUsage,
  AcpToolCall,
  AcpTurnEvent,
  CliBinding,
  CliLifecycleState,
  CliTranscript,
  CppAppState,
  CppChat,
  CppFolder,
  CppMessage,
  CppProvider,
  CppStatePatch,
} from './types'

export function cppStateRevision(state: CppAppState): number {
  return typeof state.stateRevision === 'number' && Number.isFinite(state.stateRevision)
    ? state.stateRevision
    : 0
}

export function cppPatchRevision(patch: CppStatePatch): number {
  return typeof patch.stateRevision === 'number' && Number.isFinite(patch.stateRevision)
    ? patch.stateRevision
    : 0
}

export function normalizeProviderIdForVisibleProviders(
  providerId: string | undefined,
  providers: Array<{ id: string }>
): string {
  const requestedProviderId = normalizeCliProviderIdAlias(providerId ?? '') || DEFAULT_PROVIDER_ID
  if (providers.some((provider) => provider.id === requestedProviderId)) {
    return requestedProviderId
  }
  return providers[0]?.id ?? DEFAULT_PROVIDER_ID
}

export function foldersEquivalent(previous: Folder, next: Folder): boolean {
  return previous.name === next.name &&
    previous.directory === next.directory &&
    previous.executionHostId === next.executionHostId &&
    customIconsEqual(previous.customIcon, next.customIcon) &&
    previous.isExpanded === next.isExpanded &&
    previous.missing === next.missing
}

export function folderFromCppFolder(folder: CppFolder, previous: Folder | undefined): Folder {
  const nextFolder: Folder = {
    id: folder.id,
    name: folder.title,
    parentId: null,
    directory: folder.directory ?? '',
    executionHostId: folder.executionHostId || 'local',
    customIcon: folder.customIcon,
    isExpanded: !folder.collapsed,
    missing: folder.missing,
    createdAt: previous?.createdAt ?? new Date(),
  }

  return previous && foldersEquivalent(previous, nextFolder) ? previous : nextFolder
}

export function providersEquivalent(previous: Provider, next: Provider): boolean {
  return previous.id === next.id &&
    previous.name === next.name &&
    previous.shortName === next.shortName &&
    previous.color === next.color &&
    previous.description === next.description &&
    previous.outputMode === next.outputMode &&
    previous.supportsCli === next.supportsCli &&
    previous.supportsStructured === next.supportsStructured &&
    previous.structuredProtocol === next.structuredProtocol &&
	previous.structuredPermissionControl === next.structuredPermissionControl &&
	previous.terminalPermissionControl === next.terminalPermissionControl &&
	previous.npmPackageName === next.npmPackageName &&
	previous.nativeGoalCommand === next.nativeGoalCommand &&
	previous.supportsNativeSteering === next.supportsNativeSteering
}

export function providerFromCppProvider(provider: CppProvider, previous: Provider | undefined): Provider {
  const nextProvider: Provider = {
    id: provider.id,
    name: provider.name,
    shortName: provider.shortName,
    color: previous?.color ?? '#f97316',
    description: previous?.description ?? '',
    outputMode: provider.outputMode,
    supportsCli: provider.supportsCli,
    supportsStructured: provider.supportsStructured,
    structuredProtocol: provider.structuredProtocol,
	structuredPermissionControl: provider.structuredPermissionControl,
	terminalPermissionControl: provider.terminalPermissionControl,
    npmPackageName: provider.npmPackageName,
	  nativeGoalCommand: provider.nativeGoalCommand,
    supportsNativeSteering: provider.supportsNativeSteering,
  }

  if (previous) {
    return providersEquivalent(previous, nextProvider) ? previous : nextProvider
  }

  return nextProvider
}

const sameComputerUse = (previous: Session['computerUse'], next: Session['computerUse']) =>
  previous === next || JSON.stringify(previous) === JSON.stringify(next)

export function sessionsEquivalent(previous: Session, next: Session): boolean {
  return previous.gitBaseBranch === next.gitBaseBranch &&
    (previous.uamControlEnabled ?? false) === (next.uamControlEnabled ?? false) &&
    (previous.executionHostId ?? 'local') === (next.executionHostId ?? 'local') &&
    (previous.remoteRecoveryEnabled ?? false) === (next.remoteRecoveryEnabled ?? false) &&
    (previous.remoteRecoveryState ?? '') === (next.remoteRecoveryState ?? '') &&
    previous.routingMode === next.routingMode &&
    previous.routingSourceFolderId === next.routingSourceFolderId &&
    previous.routingSourceDirectory === next.routingSourceDirectory &&
    previous.routingAssignedConnectionIdentity === next.routingAssignedConnectionIdentity &&
    previous.routingAssignedProviderConfigurationIdentity === next.routingAssignedProviderConfigurationIdentity &&
    previous.routingWaitReason === next.routingWaitReason &&
    sameRoutingWaitHosts(previous.routingWaitHosts, next.routingWaitHosts) &&
    previous.routingReservationPending === next.routingReservationPending &&
    previous.routingUnresolvedReservation === next.routingUnresolvedReservation &&
    previous.name === next.name &&
    customIconsEqual(previous.customIcon, next.customIcon) &&
    previous.folderId === next.folderId &&
    (previous.isPinned ?? false) === (next.isPinned ?? false) &&
    (previous.providerId ?? DEFAULT_PROVIDER_ID) === next.providerId &&
    (previous.temporaryParentChatId ?? '') === (next.temporaryParentChatId ?? '') &&
    (previous.sideCleanupRequested ?? false) === (next.sideCleanupRequested ?? false) &&
    (previous.parentChatId ?? '') === (next.parentChatId ?? '') &&
    (previous.branchRootChatId ?? previous.id) === (next.branchRootChatId ?? next.id) &&
    (previous.branchFromMessageIndex ?? -1) === (next.branchFromMessageIndex ?? -1) &&
    (previous.branchMessageEdited ?? false) === (next.branchMessageEdited ?? false) &&
    (previous.modelId ?? '') === (next.modelId ?? '') &&
    (previous.reviewerModelId ?? '') === (next.reviewerModelId ?? '') &&
    (previous.reasoningEffort ?? '') === (next.reasoningEffort ?? '') &&
    JSON.stringify(previous.providerOptionChoices ?? {}) === JSON.stringify(next.providerOptionChoices ?? {}) &&
    (previous.serviceTier ?? '') === (next.serviceTier ?? '') &&
    (previous.serviceTierExplicit ?? (previous.serviceTier ?? '') !== '') === (next.serviceTierExplicit ?? false) &&
    (previous.approvalMode ?? 'default') === next.approvalMode &&
    (previous.uamAgentId ?? 'build') === (next.uamAgentId ?? 'build') &&
    (!CUSTOM_ACP_ENABLED || (previous.customAcpAgentId ?? '') === (next.customAcpAgentId ?? '')) &&
    (previous.commandSafetyTier ?? 'off') === (next.commandSafetyTier ?? 'off') &&
    (previous.computerUseEnabled ?? false) === (next.computerUseEnabled ?? false) &&
    (previous.computerUseBackend ?? 'auto') === (next.computerUseBackend ?? 'auto') &&
    (previous.computerUseEffectiveBackend ?? 'uam') === (next.computerUseEffectiveBackend ?? 'uam') &&
    (previous.computerUseProviderAvailable ?? false) === (next.computerUseProviderAvailable ?? false) &&
    (previous.computerUseTargetKind ?? 'window') === (next.computerUseTargetKind ?? 'window') &&
    (previous.computerUseTargetId ?? '') === (next.computerUseTargetId ?? '') &&
    (previous.computerUseTargetTitle ?? '') === (next.computerUseTargetTitle ?? '') &&
    (previous.computerUseTargetInputMode ?? 'foreground') === (next.computerUseTargetInputMode ?? 'foreground') &&
    (!COMPUTER_USE_ENABLED || sameComputerUse(previous.computerUse, next.computerUse)) &&
    (previous.memoryEnabled ?? true) === next.memoryEnabled &&
    (previous.memoryLevel ?? ((previous.memoryEnabled ?? true) ? 'strict' : 'off')) === next.memoryLevel &&
    previous.memoryLevelInForce === next.memoryLevelInForce &&
    (previous.smallModelMode ?? false) === (next.smallModelMode ?? false) &&
    (previous.memoryLastProcessedMessageCount ?? 0) === next.memoryLastProcessedMessageCount &&
    (previous.memoryLastProcessedAt ?? '') === next.memoryLastProcessedAt &&
    (previous.workspaceDirectory ?? '') === (next.workspaceDirectory ?? '') &&
    (previous.workspaceIsolationKind ?? '') === (next.workspaceIsolationKind ?? '') &&
    (previous.workspaceSourceDirectory ?? '') === (next.workspaceSourceDirectory ?? '') &&
    (previous.workspaceBaseRef ?? '') === (next.workspaceBaseRef ?? '') &&
    (previous.workspaceBranchName ?? '') === (next.workspaceBranchName ?? '') &&
    (previous.pendingGitBranch ?? '') === (next.pendingGitBranch ?? '') &&
    (previous.workspaceWorktreeDirectory ?? '') === (next.workspaceWorktreeDirectory ?? '') &&
    (previous.importedReadOnly ?? false) === (next.importedReadOnly ?? false) &&
    (previous.messageCount ?? 0) === (next.messageCount ?? 0) &&
    (previous.subagentParentChatId ?? '') === (next.subagentParentChatId ?? '') &&
    (previous.subagentParentCreatedAt ?? '') === (next.subagentParentCreatedAt ?? '') &&
    (previous.createdByChatId ?? '') === (next.createdByChatId ?? '') &&
    previous.automationTokenName === next.automationTokenName &&
    previous.automationGitPermission === next.automationGitPermission &&
    previous.automationMaxIterations === next.automationMaxIterations &&
    previous.automationPendingPrompt === next.automationPendingPrompt &&
    (previous.managedSubagentCount ?? 0) === (next.managedSubagentCount ?? 0) &&
    (previous.managedSubagentRevision ?? 0) === (next.managedSubagentRevision ?? 0) &&
    (previous.messagesDigest ?? '') === (next.messagesDigest ?? '') &&
    previous.viewMode === next.viewMode &&
    previous.createdAt.getTime() === next.createdAt.getTime() &&
    previous.updatedAt.getTime() === next.updatedAt.getTime() &&
    (previous.lastOpenedAt ?? previous.updatedAt).getTime() === next.lastOpenedAt?.getTime() &&
    previous.attentionRevision === next.attentionRevision &&
    previous.attentionSource === next.attentionSource &&
    previous.interactionAt?.getTime() === next.interactionAt?.getTime() &&
    (previous.interactionAt === null) === (next.interactionAt === null) &&
    previous.settledAt === next.settledAt &&
    previous.snoozedUntilMs === next.snoozedUntilMs &&
    previous.userMessageIndices === next.userMessageIndices
}

export function sessionFromCppChat(
  chat: CppChat,
  previous: Session | undefined,
  visibleProviders: Array<{ id: string }>
): Session {
  const createdAt = new Date(chat.createdAt || Date.now())
  const updatedAt = new Date(chat.updatedAt || Date.now())
  const lastOpenedAt = new Date(chat.lastOpenedAt || chat.updatedAt || chat.createdAt || Date.now())
  const pendingViewMode = pendingViewModeBySessionId.get(chat.id)
  if (pendingViewMode) pendingViewModeBySessionId.delete(chat.id)
  const nextSession: Session = {
    uamControlEnabled: chat.uamControlEnabled ?? false,
    gitBaseBranch: chat.gitBaseBranch === undefined ? previous?.gitBaseBranch : chat.gitBaseBranch,
    id: chat.id,
    executionHostId: chat.executionHostId ?? 'local',
    remoteRecoveryEnabled: chat.remoteRecoveryEnabled ?? false,
    remoteRecoveryState: chat.remoteRecoveryState ?? '',
    name: chat.title || 'Untitled',
    // A field parsed again with the same content keeps its object, so a reader of the chat list can compare by identity.
    customIcon: customIconsEqual(previous?.customIcon, chat.customIcon) ? previous?.customIcon : chat.customIcon,
    viewMode: pendingViewMode ?? readChatViewMode(chat.id) ?? previous?.viewMode ?? 'chat',
    folderId: chat.folderId || null,
    isPinned: chat.pinned ?? false,
    providerId: normalizeProviderIdForVisibleProviders(chat.providerId, visibleProviders),
    temporaryParentChatId: chat.temporaryParentChatId ?? '',
    sideCleanupRequested: chat.sideCleanupRequested ?? false,
    parentChatId: chat.parentChatId ?? '',
    branchRootChatId: chat.branchRootChatId || chat.id,
    branchFromMessageIndex: chat.branchFromMessageIndex ?? -1,
    branchMessageEdited: chat.branchMessageEdited ?? false,
    modelId: chat.modelId ?? '',
    reviewerModelId: chat.reviewerModelId ?? '',
    reasoningEffort: normalizeCodexReasoningEffort(chat.reasoningEffort),
    providerOptionChoices: chat.providerOptionChoices,
    serviceTier: normalizeCodexServiceTier(chat.serviceTier),
    serviceTierExplicit: chat.serviceTierExplicit ?? normalizeCodexServiceTier(chat.serviceTier) !== '',
    approvalMode: normalizeAcpApprovalMode(chat.approvalMode),
    uamAgentId: chat.uamAgentId?.trim() || 'build',
    ...(CUSTOM_ACP_ENABLED && chat.customAcpAgentId ? { customAcpAgentId: chat.customAcpAgentId } : {}),
    commandSafetyTier: normalizeCommandSafetyTier(chat.commandSafetyTier),
    computerUseEnabled: chat.computerUseEnabled ?? chat.computerUse?.enabled ?? false,
    computerUseBackend: chat.computerUseBackend ?? 'auto',
    computerUseEffectiveBackend: chat.computerUseEffectiveBackend ?? 'uam',
    computerUseProviderAvailable: chat.computerUseProviderAvailable ?? false,
    computerUseTargetKind: chat.computerUseTargetKind ?? 'window',
    computerUseTargetId: chat.computerUseTargetId ?? '',
    computerUseTargetTitle: chat.computerUseTargetTitle ?? '',
    computerUseTargetInputMode: chat.computerUseTargetInputMode ?? 'foreground',
    ...(COMPUTER_USE_ENABLED ? { computerUse: sameComputerUse(previous?.computerUse, chat.computerUse) ? previous?.computerUse : chat.computerUse } : {}),
    memoryLevel: normalizeMemoryLevel(chat.memoryLevel, chat.memoryEnabled ?? true),
    memoryEnabled: memoryEnabledForLevel(chat.memoryLevel, chat.memoryEnabled ?? true),
    memoryLevelInForce: chat.memoryLevelInForce,
    smallModelMode: chat.smallModelMode ?? false,
    memoryLastProcessedMessageCount: chat.memoryLastProcessedMessageCount ?? 0,
    memoryLastProcessedAt: chat.memoryLastProcessedAt ?? '',
    workspaceDirectory: chat.workspaceDirectory ?? '',
    workspaceIsolationKind: chat.workspaceIsolationKind ?? '',
    workspaceSourceDirectory: chat.workspaceSourceDirectory ?? '',
    workspaceBaseRef: chat.workspaceBaseRef ?? '',
    workspaceBranchName: chat.workspaceBranchName ?? '',
    pendingGitBranch: chat.pendingGitBranch,
    routingMode: chat.routingMode,
    routingSourceFolderId: chat.routingSourceFolderId,
    routingSourceDirectory: chat.routingSourceDirectory,
    routingAssignedConnectionIdentity: chat.routingAssignedConnectionIdentity,
    routingAssignedProviderConfigurationIdentity: chat.routingAssignedProviderConfigurationIdentity,
    routingWaitReason: chat.routingWaitReason,
    routingWaitHosts: sameRoutingWaitHosts(previous?.routingWaitHosts, chat.routingWaitHosts) ? previous?.routingWaitHosts : chat.routingWaitHosts,
    routingReservationPending: chat.routingReservationPending,
    routingUnresolvedReservation: chat.routingUnresolvedReservation,

    workspaceWorktreeDirectory: chat.workspaceWorktreeDirectory ?? '',
    importedReadOnly: chat.importedReadOnly ?? false,
    messageCount: chat.messageCount ?? 0,
    subagentParentChatId: chat.subagentParentChatId ?? '',
    subagentParentCreatedAt: chat.subagentParentCreatedAt ?? '',
    createdByChatId: chat.createdByChatId ?? '',
    automationTokenName: chat.automationTokenName,
    automationGitPermission: chat.automationGitPermission,
    automationMaxIterations: chat.automationMaxIterations,
    automationPendingPrompt: chat.automationPendingPrompt,
    managedSubagentCount: chat.managedSubagentCount ?? 0,
    managedSubagentRevision: chat.managedSubagentRevision ?? 0,
    messagesDigest: chat.messagesDigest ?? '',
    createdAt,
    updatedAt,
    interactionAt: chat.interactionAt === undefined
      ? previous?.interactionAt === undefined ? updatedAt : previous.interactionAt
      : chat.interactionAt ? new Date(chat.interactionAt) : null,
    lastOpenedAt,
    attentionRevision: chat.attentionRevision,
    attentionSource: chat.attentionSource,
    settledAt: chat.settledAt,
    snoozedUntilMs: chat.snoozedUntilMs ?? 0,
    userMessageIndices: previous?.messagesDigest === chat.messagesDigest ? previous?.userMessageIndices : undefined,
  }

  return previous && sessionsEquivalent(previous, nextSession) ? previous : nextSession
}

export const MAX_CLI_TRANSCRIPT_BYTES = 1024 * 1024

export function decodeCliChunk(encoded: string): string {
  try {
    return atob(encoded)
  } catch {
    return encoded
  }
}

export function clampCliTranscript(content: string): string {
  return content.length > MAX_CLI_TRANSCRIPT_BYTES
    ? content.slice(content.length - MAX_CLI_TRANSCRIPT_BYTES)
    : content
}

export function cliOutputMatchesBinding(binding: Pick<CliBinding, 'terminalId' | 'startupTime'> | undefined, terminalId: string, startupTime?: number): boolean {
  if (binding?.terminalId && terminalId && binding.terminalId !== terminalId) return false
  return binding?.startupTime === undefined || binding.startupTime === startupTime
}

export function appendCliTranscriptChunk(
  existing: CliTranscript | undefined,
  terminalId: string,
  chunk: string,
  startupTime?: number
): CliTranscript {
  const nextTerminalId = terminalId || existing?.terminalId || ''
  const resetTranscript =
    (Boolean(existing?.terminalId) && Boolean(terminalId) && existing?.terminalId !== terminalId) ||
    (startupTime !== undefined && existing?.startupTime !== startupTime)
  const nextContent = clampCliTranscript((resetTranscript ? '' : existing?.content ?? '') + chunk)

  return {
    terminalId: nextTerminalId,
    startupTime,
    content: nextContent,
  }
}

export function normalizeCliLifecycleState(
  value: unknown,
  running: boolean,
  turnState?: string,
  processing?: boolean
): CliLifecycleState {
  if (
    value === 'starting' ||
    value === 'unknown' ||
    value === 'disabled' ||
    value === 'stopped' ||
    value === 'idle' ||
    value === 'busy' ||
    value === 'starting' ||
    value === 'shuttingDown'
  ) {
    return value
  }

  if (!running) {
    return 'stopped'
  }

  if (turnState === 'unknown') return 'unknown'

  if (turnState === 'busy' || processing) {
    return 'busy'
  }

  return 'idle'
}

export function cliLifecycleIsProcessing(lifecycleState: CliLifecycleState): boolean {
  return lifecycleState === 'starting' || lifecycleState === 'busy' || lifecycleState === 'shuttingDown'
}

export function normalizeAcpLifecycleState(value: unknown, running: boolean, processing: boolean): AcpLifecycleState {
  if (
    value === 'stopped' ||
    value === 'starting' ||
    value === 'ready' ||
    value === 'processing' ||
    value === 'waitingPermission' ||
    value === 'waitingUserInput' ||
    value === 'waiting_quota' ||
    value === 'error'
  ) {
    return value
  }

  if (processing) return 'processing'
  if (running) return 'ready'
  return 'stopped'
}

function diagnosticsEquivalent(existing: AcpDiagnosticEntry[], next: AcpDiagnosticEntry[]) {
  if (existing.length !== next.length) return false
  return existing.every((entry, index) => {
    const other = next[index]
    return (
      entry.time === other.time &&
      entry.event === other.event &&
      entry.reason === other.reason &&
      entry.method === other.method &&
      entry.requestId === other.requestId &&
      entry.code === other.code &&
      entry.message === other.message &&
      entry.detail === other.detail &&
      entry.lifecycleState === other.lifecycleState
    )
  })
}

function modesEquivalent(existing: AcpMode[], next: AcpMode[]) {
  if (existing.length !== next.length) return false
  return existing.every((mode, index) => {
    const other = next[index]
    return mode.id === other.id && mode.name === other.name && mode.description === other.description
  })
}

function commandsEquivalent(existing: AcpCommand[], next: AcpCommand[]) {
  if (existing.length !== next.length) return false
  return existing.every((command, index) => {
    const other = next[index]
    return command.name === other.name && command.description === other.description && command.inputHint === other.inputHint
  })
}

function modelsEquivalent(existing: AcpModel[], next: AcpModel[]) {
  if (existing.length !== next.length) return false
  return existing.every((model, index) => {
    const other = next[index]
    return model.id === other.id &&
      model.name === other.name &&
      model.description === other.description &&
      (model.defaultReasoningEffort ?? '') === (other.defaultReasoningEffort ?? '') &&
      (model.supportedReasoningEfforts ?? []).join('|') === (other.supportedReasoningEfforts ?? []).join('|') &&
      (model.additionalSpeedTiers ?? []).join('|') === (other.additionalSpeedTiers ?? []).join('|') &&
      (model.contextWindowTokens ?? null) === (other.contextWindowTokens ?? null) &&
      (model.maxOutputTokens ?? null) === (other.maxOutputTokens ?? null)
  })
}

function configOptionsEquivalent(existing: AcpConfigOption[], next: AcpConfigOption[]) {
  return existing.length === next.length && existing.every((option, index) => {
    const other = next[index]
    return option.id === other.id && option.name === other.name && option.description === other.description &&
      option.category === other.category && option.currentValue === other.currentValue &&
      option.options.length === other.options.length && option.options.every((choice, choiceIndex) => {
        const otherChoice = other.options[choiceIndex]
        return choice.value === otherChoice.value && choice.name === otherChoice.name && choice.description === otherChoice.description
      })
  })
}

// Compare every field sanitizeTurnEvent keeps: shareTurnEvents reuses the prior object when this says equal.
function turnEventEquivalent(event: AcpTurnEvent, other: AcpTurnEvent) {
  if (event.type !== other.type) return false
  if ((event.type === 'context_compaction' || event.type === 'context_compaction_interrupted') &&
    (other.type === 'context_compaction' || other.type === 'context_compaction_interrupted') &&
    (event.tokensBefore !== other.tokensBefore || event.tokensAfter !== other.tokensAfter)) return false
  if ('text' in event || 'text' in other) {
    if ((event as { text?: string }).text !== (other as { text?: string }).text) return false
  }
  return (
    (event as { toolCallId?: string }).toolCallId === (other as { toolCallId?: string }).toolCallId &&
    (event as { requestId?: string }).requestId === (other as { requestId?: string }).requestId
  )
}

function turnEventsEquivalent(existing: AcpTurnEvent[], next: AcpTurnEvent[]) {
  return existing.length === next.length && existing.every((event, index) => turnEventEquivalent(event, next[index]))
}

/** Reuses unchanged previous event objects (and the array itself) so per-event and timeline memos hold while a turn grows. */
export function shareTurnEvents(previous: AcpTurnEvent[] | undefined, next: AcpTurnEvent[]): AcpTurnEvent[] {
  if (!previous || previous.length === 0) return next
  let changed = previous.length !== next.length
  const shared = next.map((event, index) => {
    const prior = previous[index]
    if (prior && turnEventEquivalent(prior, event)) return prior
    changed = true
    return event
  })
  return changed ? shared : previous
}

function agentInfoEquivalent(existing: AcpAgentInfo | null, next: AcpAgentInfo | null) {
  if (existing === next) return true
  if (!existing || !next) return false
  return existing.name === next.name && existing.title === next.title && existing.version === next.version
}

function providerUsageEquivalent(existing: AcpProviderUsage | null | undefined, next: AcpProviderUsage | null | undefined) {
  return existing === next || JSON.stringify(existing) === JSON.stringify(next)
}

function pendingPermissionEquivalent(existing: AcpPendingPermission | null, next: AcpPendingPermission | null) {
  if (existing === next) return true
  if (!existing || !next) return false
  return (
    existing.requestId === next.requestId &&
    existing.toolCallId === next.toolCallId &&
    existing.title === next.title &&
    existing.kind === next.kind &&
    existing.status === next.status &&
    existing.content === next.content &&
    existing.safetyRisk === next.safetyRisk &&
    existing.safetyTier === next.safetyTier &&
    existing.safetyRequiresApproval === next.safetyRequiresApproval &&
    existing.ruleNotice === next.ruleNotice &&
    existing.summary === next.summary &&
    JSON.stringify(existing.arguments) === JSON.stringify(next.arguments) &&
    existing.options.length === next.options.length &&
    existing.options.every((option, index) => {
      const other = next.options[index]
      return option.id === other.id && option.name === other.name && option.kind === other.kind
    })
  )
}

function pendingUserInputEquivalent(existing: AcpPendingUserInput | null, next: AcpPendingUserInput | null) {
  if (existing === next) return true
  if (!existing || !next) return false
  return (
    existing.requestId === next.requestId &&
    existing.itemId === next.itemId &&
    existing.status === next.status &&
    existing.attentionKind === next.attentionKind &&
    JSON.stringify(existing.secretRequest) === JSON.stringify(next.secretRequest) &&
    existing.questions.length === next.questions.length &&
    existing.questions.every((question, index) => {
      const other = next.questions[index]
      return (
        question.id === other.id &&
        question.header === other.header &&
        question.question === other.question &&
        question.isOther === other.isOther &&
        Boolean(question.isMultiple) === Boolean(other.isMultiple) &&
        question.isSecret === other.isSecret &&
        question.options.length === other.options.length &&
        question.options.every((option, optionIndex) => {
          const otherOption = other.options[optionIndex]
          return option.label === otherOption.label && option.description === otherOption.description
        })
      )
    })
  )
}

export function acpBindingsEquivalent(existing: AcpBinding | undefined, next: AcpBinding) {
  if (!existing) return false
  return (
    existing.sessionId === next.sessionId &&
    existing.providerId === next.providerId &&
    existing.protocolKind === next.protocolKind &&
    existing.threadId === next.threadId &&
    existing.running === next.running &&
    existing.lifecycleState === next.lifecycleState &&
    existing.idleCountdownStartsAtMs === next.idleCountdownStartsAtMs &&
    existing.idleShutdownAtMs === next.idleShutdownAtMs &&
    existing.idleShutdownTimeoutSeconds === next.idleShutdownTimeoutSeconds &&
    existing.processing === next.processing &&
    existing.compacting === next.compacting &&
    existing.manualCompaction?.available === next.manualCompaction?.available &&
    existing.manualCompaction?.providerId === next.manualCompaction?.providerId &&
    existing.manualCompaction?.modelId === next.manualCompaction?.modelId &&
    existing.manualCompaction?.nativeSessionId === next.manualCompaction?.nativeSessionId &&
    existing.backgroundTaskCount === next.backgroundTaskCount &&
    existing.idleShutdownAtMs === next.idleShutdownAtMs &&
    existing.idleShutdownTimeoutSeconds === next.idleShutdownTimeoutSeconds &&
    existing.readySinceLastSelect === next.readySinceLastSelect &&
    existing.attentionKind === next.attentionKind &&
    existing.processingStartedAtMs === next.processingStartedAtMs &&
    existing.promptActionError === next.promptActionError &&
    existing.lastError === next.lastError &&
    existing.recentStderr === next.recentStderr &&
    existing.lastExitCode === next.lastExitCode &&
    existing.lastStopReason === next.lastStopReason &&
    existing.remoteStopForceAvailable === next.remoteStopForceAvailable &&
    existing.computePoolWait?.poolName === next.computePoolWait?.poolName && existing.computePoolWait?.inUse === next.computePoolWait?.inUse && existing.computePoolWait?.limit === next.computePoolWait?.limit &&
    existing.computePoolWait?.message === next.computePoolWait?.message && existing.computePoolWait?.runAnyway === next.computePoolWait?.runAnyway &&
    existing.timeoutStop?.label === next.timeoutStop?.label && existing.timeoutStop?.seconds === next.timeoutStop?.seconds &&
    existing.timeoutStop?.kind === next.timeoutStop?.kind && existing.timeoutStop?.count === next.timeoutStop?.count && existing.timeoutStop?.example === next.timeoutStop?.example &&
    diagnosticsEquivalent(existing.diagnostics, next.diagnostics) &&
    toolCallsEquivalent(existing.toolCalls, next.toolCalls) &&
    existing.planSummary === next.planSummary &&
    planEntriesEquivalent(existing.planEntries, next.planEntries) &&
    commandsEquivalent(existing.availableCommands ?? [], next.availableCommands ?? []) &&
    modesEquivalent(existing.availableModes, next.availableModes) &&
    existing.currentModeId === next.currentModeId &&
    modelsEquivalent(existing.availableModels, next.availableModels) &&
    configOptionsEquivalent(existing.configOptions ?? [], next.configOptions ?? []) &&
    (existing.nativeModelOptions === next.nativeModelOptions || JSON.stringify(existing.nativeModelOptions) === JSON.stringify(next.nativeModelOptions)) &&
    existing.modelsLoading === next.modelsLoading &&
    existing.modelRefreshError === next.modelRefreshError &&
    existing.currentModelId === next.currentModelId &&
    turnEventsEquivalent(existing.turnEvents, next.turnEvents) &&
    existing.turnUserMessageIndex === next.turnUserMessageIndex &&
    existing.turnAssistantMessageIndex === next.turnAssistantMessageIndex &&
    existing.turnSerial === next.turnSerial &&
    (existing.queueHeld ?? false) === (next.queueHeld ?? false) &&
    (existing.providerSwitchOverride ?? 'none') === (next.providerSwitchOverride ?? 'none') &&
    sameArrayEntries(existing.unsentMessageIndices ?? [], next.unsentMessageIndices ?? []) &&
    sameArrayEntries(existing.editableUnsentMessageIndices ?? [], next.editableUnsentMessageIndices ?? []) &&
    sameArrayEntries(existing.recoverableUnsentMessageIndices ?? [], next.recoverableUnsentMessageIndices ?? []) &&
    queuedPromptsEquivalent(existing.queuedPrompts ?? [], next.queuedPrompts ?? []) &&
    queuedPromptsEquivalent(existing.pendingDirectPrompts ?? [], next.pendingDirectPrompts ?? []) &&
    queuedPromptsEquivalent(existing.unsentDirectPrompts ?? [], next.unsentDirectPrompts ?? []) &&
    existing.waitIsStale === next.waitIsStale &&
    existing.waitStaleReason === next.waitStaleReason &&
    existing.waitSeconds === next.waitSeconds &&
    (existing.limitResetsAt ?? 0) === (next.limitResetsAt ?? 0) &&
    pendingPermissionEquivalent(existing.pendingPermission, next.pendingPermission) &&
    pendingUserInputEquivalent(existing.pendingUserInput, next.pendingUserInput) &&
    agentInfoEquivalent(existing.agentInfo, next.agentInfo) &&
    providerUsageEquivalent(existing.providerUsage, next.providerUsage)
  )
}

export function cliBindingsEquivalent(existing: CliBinding | undefined, next: CliBinding) {
  if (!existing) return false
  return (
    existing.terminalId === next.terminalId &&
    existing.startupTime === next.startupTime &&
    existing.boundChatId === next.boundChatId &&
    existing.running === next.running &&
    existing.lifecycleState === next.lifecycleState &&
    existing.turnState === next.turnState &&
    existing.idleCountdownStartsAtMs === next.idleCountdownStartsAtMs &&
    existing.idleShutdownAtMs === next.idleShutdownAtMs &&
    existing.idleShutdownTimeoutSeconds === next.idleShutdownTimeoutSeconds &&
    existing.processing === next.processing &&
    existing.readySinceLastSelect === next.readySinceLastSelect &&
    existing.active === next.active &&
    existing.pendingSteer === next.pendingSteer &&
    existing.lastError === next.lastError &&
    existing.hostAdmissionWait?.message === next.hostAdmissionWait?.message &&
    existing.hostAdmissionWait?.runAnyway === next.hostAdmissionWait?.runAnyway
  )
}

export function cliBindingFromCppChat(chat: CppChat, previous: CliBinding | undefined): CliBinding | null {
  if (!chat.cliTerminal) return null

  const running = Boolean(chat.cliTerminal.running)
  const lifecycleState = normalizeCliLifecycleState(
    chat.cliTerminal.lifecycleState,
    running,
    chat.cliTerminal.turnState,
    chat.cliTerminal.processing
  )
  const processing = lifecycleState !== 'unknown' && (Boolean(chat.cliTerminal.processing) || cliLifecycleIsProcessing(lifecycleState))
  const next: CliBinding = {
    terminalId: chat.cliTerminal.terminalId ?? '',
    startupTime: chat.cliTerminal.startupTime,
    boundChatId: chat.cliTerminal.sourceChatId ?? chat.id,
    idleCountdownStartsAtMs: chat.cliTerminal.idleCountdownStartsAtMs,
    idleShutdownAtMs: chat.cliTerminal.idleShutdownAtMs,
    idleShutdownTimeoutSeconds: chat.cliTerminal.idleShutdownTimeoutSeconds,
    running,
    lifecycleState,
    turnState: lifecycleState === 'unknown' ? 'unknown' : processing ? 'busy' : 'idle',
    processing,
    readySinceLastSelect: Boolean(chat.cliTerminal.readySinceLastSelect),
    active: lifecycleState === 'idle' && running,
    pendingSteer: Boolean(chat.cliTerminal.pendingSteer),
    lastError: chat.cliTerminal.lastError ?? '',
    hostAdmissionWait: chat.cliTerminal.hostAdmissionWait,
  }

  return cliBindingsEquivalent(previous, next) ? previous! : next
}

export function acpBindingFromCppChat(chat: CppChat, previous: AcpBinding | undefined): AcpBinding {
  const acp = chat.acpSession
  const running = Boolean(acp?.running)
  const processing = Boolean(acp?.processing)
  // UAM did not continue the chat after Claude's limit: nothing runs, and its `lastError` asks for a message.
  const limitWaitEnded = acp?.lifecycleState === 'quota_held'
  const lifecycleState = normalizeAcpLifecycleState(acp?.lifecycleState, running, processing && !limitWaitEnded)
  const effectiveProcessing =
    lifecycleState === 'error' || limitWaitEnded
      ? false
      : processing ||
        lifecycleState === 'processing' ||
        lifecycleState === 'waitingPermission' ||
        lifecycleState === 'waitingUserInput'
  // Only the owning visible Copilot chat may receive this native action target.
  let nativeModelOptions = sanitizeNativeModelOptions(acp?.nativeModelOptions)
  const owner = nativeModelOptions?.autoRouting?.ownership
  if (nativeModelOptions && (chat.importedReadOnly || normalizeCliProviderIdAlias(chat.providerId ?? '') !== COPILOT_CLI_PROVIDER_ID
    || normalizeCliProviderIdAlias(acp?.providerId ?? '') !== COPILOT_CLI_PROVIDER_ID || !COPILOT_ENABLED || acp?.protocolKind !== 'copilot-sdk'
    || (owner && (owner.chatId !== chat.id || owner.nativeSessionId !== acp.sessionId || owner.executionHostId !== (chat.executionHostId || 'local'))))) {
    nativeModelOptions = undefined
  }
  let manualCompaction = sanitizeManualCompaction(acp?.manualCompaction)
  if (manualCompaction && (manualCompaction.providerId !== (chat.providerId ?? '')
    || manualCompaction.providerId !== (acp?.providerId ?? chat.providerId ?? '')
    || manualCompaction.modelId !== (chat.modelId ?? '')
    || manualCompaction.nativeSessionId !== (acp?.sessionId ?? ''))) manualCompaction = undefined
  const next: AcpBinding = {
    sessionId: acp?.sessionId ?? '',
    providerId: acp?.providerId ?? chat.providerId ?? DEFAULT_PROVIDER_ID,
    protocolKind: acp?.protocolKind ?? '',
    threadId: acp?.threadId ?? '',
    running,
    lifecycleState,
    processing: effectiveProcessing,
    compacting: running && effectiveProcessing && acp?.compacting === true,
    manualCompaction,
    backgroundTaskCount: acp?.backgroundTaskCount ?? 0,
    idleCountdownStartsAtMs: acp?.idleCountdownStartsAtMs,
    idleShutdownAtMs: acp?.idleShutdownAtMs,
    idleShutdownTimeoutSeconds: acp?.idleShutdownTimeoutSeconds,
    readySinceLastSelect: Boolean(acp?.readySinceLastSelect),
    attentionKind: acp?.attentionKind ?? null,
    processingStartedAtMs: effectiveProcessing
      // Time spent waiting for a compute pool slot is not work: the clock starts when the turn is admitted.
      ? previous?.processing && previous.turnSerial === (acp?.turnSerial ?? 0) && !(previous.computePoolWait && !acp?.computePoolWait)
        ? previous.processingStartedAtMs ?? Date.now()
        : Date.now()
      : null,
    promptActionError: previous?.promptActionError,
    lastError: acp?.lastError ?? '',
    recentStderr: acp?.recentStderr ?? '',
    lastExitCode: typeof acp?.lastExitCode === 'number' ? acp.lastExitCode : null,
    lastStopReason: acp?.lastStopReason,
    timeoutStop: acp?.timeoutStop ?? undefined,
    computePoolWait: acp?.computePoolWait ?? undefined,
    remoteStopForceAvailable: acp?.remoteStopForceAvailable || undefined,
    diagnostics: Array.isArray(acp?.diagnostics) ? acp!.diagnostics : [],
    toolCalls: Array.isArray(acp?.toolCalls) ? acp!.toolCalls : [],
    planSummary: acp?.planSummary ?? '',
    planEntries: Array.isArray(acp?.planEntries) ? acp!.planEntries : [],
    availableCommands: Array.isArray(acp?.availableCommands) ? acp!.availableCommands : [],
    availableModes: Array.isArray(acp?.availableModes) ? acp!.availableModes : [],
    currentModeId: normalizeAcpApprovalMode(acp?.currentModeId ?? chat.approvalMode),
    availableModels: Array.isArray(acp?.availableModels) ? acp!.availableModels : [],
    configOptions: Array.isArray(acp?.configOptions) ? acp!.configOptions : [],
    nativeModelOptions,
    modelsLoading: Boolean(acp?.modelsLoading),
    modelRefreshError: acp?.modelRefreshError ?? '',
    currentModelId: normalizeAcpModelId(acp?.currentModelId ?? chat.modelId),
    turnEvents: shareTurnEvents(previous?.turnEvents, Array.isArray(acp?.turnEvents) ? acp!.turnEvents : []),
    turnUserMessageIndex: typeof acp?.turnUserMessageIndex === 'number' ? acp.turnUserMessageIndex : -1,
    turnAssistantMessageIndex: typeof acp?.turnAssistantMessageIndex === 'number' ? acp.turnAssistantMessageIndex : -1,
    turnSerial: typeof acp?.turnSerial === 'number' ? acp.turnSerial : 0,
    queueHeld: acp?.queueHeld ?? false,
    providerSwitchOverride: acp?.providerSwitchOverride ?? 'none',
    unsentMessageIndices: acp?.unsentMessageIndices ?? [],
    editableUnsentMessageIndices: acp?.editableUnsentMessageIndices ?? [],
    recoverableUnsentMessageIndices: acp?.recoverableUnsentMessageIndices ?? [],
    queuedPrompts: acp?.queuedPrompts ?? [],
    pendingDirectPrompts: acp?.pendingDirectPrompts ?? [],
    unsentDirectPrompts: acp?.unsentDirectPrompts ?? [],
    waitIsStale: Boolean(acp?.waitIsStale),
    waitStaleReason: typeof acp?.waitStaleReason === 'string' ? acp.waitStaleReason : '',
    waitSeconds: typeof acp?.waitSeconds === 'number' ? acp.waitSeconds : 0,
    limitResetsAt: acp?.limitResetsAt ?? 0,
    pendingPermission: acp?.pendingPermission ?? null,
    pendingUserInput: acp?.pendingUserInput ?? null,
    providerUsage: acp?.providerUsage ?? null,
    agentInfo: acp?.agentInfo
      ? {
          name: acp.agentInfo.name ?? '',
          title: acp.agentInfo.title ?? '',
          version: acp.agentInfo.version ?? '',
        }
      : null,
  }

  return acpBindingsEquivalent(previous, next) ? previous! : next
}

export function normalizeCliTranscript(
  existing: CliTranscript | undefined,
  terminalId: string,
  startupTime?: number
): CliTranscript | undefined {
  if (!existing) {
    return undefined
  }

  if (!cliOutputMatchesBinding({ terminalId, startupTime }, existing.terminalId, existing.startupTime)) {
    return undefined
  }

  const nextTranscript: CliTranscript = {
    terminalId: terminalId || existing.terminalId || '',
    startupTime: startupTime ?? existing.startupTime,
    content: clampCliTranscript(existing.content),
  }

  if (
    existing.terminalId === nextTranscript.terminalId &&
    existing.startupTime === nextTranscript.startupTime &&
    existing.content === nextTranscript.content
  ) {
    return existing
  }

  return nextTranscript
}

export function rememberPendingRequest(key: string, requestId: string) {
  pendingRequestIdsByKey.set(key, requestId)
}

let optimisticFieldRevision = 0
const optimisticFieldRevisions = new Map<string, number>()

export function rememberOptimisticFields(fields: readonly string[]) {
  const revision = ++optimisticFieldRevision
  fields.forEach((field) => optimisticFieldRevisions.set(field, revision))
  return revision
}

export function latestOptimisticRollback<T extends object>(previous: T, revision: number): Partial<T> {
  return Object.fromEntries(
    Object.entries(previous).filter(([field]) => optimisticFieldRevisions.get(field) === revision)
  ) as Partial<T>
}

export function isLatestPendingRequest(key: string, requestId?: string) {
  return typeof requestId === 'string' && pendingRequestIdsByKey.get(key) === requestId
}

export function sameRecordEntries<T>(existing: Record<string, T>, next: Record<string, T>) {
  const existingKeys = Object.keys(existing)
  const nextKeys = Object.keys(next)

  if (existingKeys.length !== nextKeys.length) {
    return false
  }

  for (const key of nextKeys) {
    if (!Object.prototype.hasOwnProperty.call(existing, key)) {
      return false
    }

    if (!Object.is(existing[key], next[key])) {
      return false
    }
  }

  return true
}

export function sameArrayEntries<T>(existing: T[], next: T[]) {
  if (existing.length !== next.length) {
    return false
  }

  for (let i = 0; i < next.length; i++) {
    if (!Object.is(existing[i], next[i])) {
      return false
    }
  }

  return true
}

function cppMessageCreatedAtMillis(message: CppMessage) {
  if (!message.createdAt) {
    return 0
  }

  const timestamp = Date.parse(message.createdAt)
  return Number.isFinite(timestamp) ? timestamp : 0
}

function cppMessagesEquivalent(existing: Message, next: CppMessage, index: number) {
  return (
    existing.nativeMessageIndex === index &&
    existing.managedOriginRunId === sanitizeManagedOriginRunId(next.managedOriginRunId) &&
    existing.nativeInputId === sanitizeNativeInputId(next.nativeInputId) &&
    existing.originRequestId === sanitizeOriginRequestId(next.originRequestId) &&
    existing.inputWriteCompleted === (next.role === 'user' && sanitizeNativeInputId(next.nativeInputId) && next.inputWriteCompleted === true ? true : undefined) &&
    existing.inputDeliveryTracked === (next.role === 'user' && next.inputDeliveryTracked === true ? true : undefined) &&
    existing.role === next.role &&
    existing.content === next.content &&
    (existing.providerId ?? '') === (next.providerId ?? '') &&
    (existing.modelId ?? '') === (next.modelId ?? '') &&
    (existing.thoughts ?? '') === (next.thoughts ?? '') &&
    (existing.planSummary ?? '') === (next.planSummary ?? '') &&
    planEntriesEquivalent(existing.planEntries ?? [], next.planEntries ?? []) &&
    toolCallsEquivalent(existing.toolCalls ?? [], next.toolCalls ?? []) &&
    messageBlocksEquivalent(existing.blocks ?? [], next.blocks ?? []) &&
    attachmentsEquivalent(existing.attachments ?? [], messageAttachments(next)) &&
    (existing.processingTimeMs ?? 0) === (next.processingTimeMs ?? 0) &&
		Boolean(existing.interrupted) === Boolean(next.interrupted) &&
    existing.stopReason === next.stopReason &&
		Boolean(existing.acpPromptNotSent) === Boolean(next.acpPromptNotSent) &&
		Boolean(existing.acpPromptDiscarded) === Boolean(next.acpPromptDiscarded) &&
		Boolean(existing.prioritySteer) === Boolean(next.prioritySteer) &&
		Boolean(existing.continuesTurn) === Boolean(next.continuesTurn) &&
    (existing.checkpointSha ?? '') === (next.checkpointSha ?? '') &&
    (existing.checkpointParentSha ?? '') === (next.checkpointParentSha ?? '') &&
    existing.createdAt.getTime() === cppMessageCreatedAtMillis(next)
  )
}

export function buildMessageFromCpp(chatId: string, message: CppMessage, index: number): Message {
  const createdAtMillis = cppMessageCreatedAtMillis(message)
  const attachments = messageAttachments(message)
  // Lazy history responses bypass the state sanitizer. Normalize omitted text here too.
  const blocks = message.blocks?.flatMap((block) => {
    const sanitized = sanitizeTurnEvent(block)
    return sanitized ? [sanitized as MessageBlock] : []
  })
  return {
    id: `cef-m-${chatId}-${createdAtMillis}-${index}-${message.role}`,
    sessionId: chatId,
    nativeMessageIndex: Number.isSafeInteger(index) && index >= 0 ? index : undefined,
    managedOriginRunId: sanitizeManagedOriginRunId(message.managedOriginRunId),
    nativeInputId: sanitizeNativeInputId(message.nativeInputId),
    originRequestId: sanitizeOriginRequestId(message.originRequestId),
    inputWriteCompleted: message.role === 'user' && sanitizeNativeInputId(message.nativeInputId) && message.inputWriteCompleted === true ? true : undefined,
    inputDeliveryTracked: message.role === 'user' && message.inputDeliveryTracked === true ? true : undefined,
    role: message.role,
    content: message.content,
    providerId: message.providerId,
    modelId: message.modelId,
    thoughts: message.thoughts ?? '',
    planSummary: message.planSummary ?? '',
    planEntries: message.planEntries?.length ? message.planEntries : undefined,
    toolCalls: message.toolCalls?.length ? message.toolCalls.flatMap(value => {
      const tool = sanitizeToolCall(value)
      return tool ? [tool] : []
    }) : undefined,
    blocks: blocks?.length ? blocks : undefined,
    attachments: attachments.length ? attachments : undefined,
    processingTimeMs: message.processingTimeMs ?? 0,
		interrupted: Boolean(message.interrupted),
    stopReason: message.stopReason === 'timeout' || message.stopReason === 'provider-update' || message.stopReason === 'forced' || message.stopReason === 'failed' || message.stopReason === 'unknown' || message.stopReason === 'interrupt' ? message.stopReason : undefined,
		acpPromptNotSent: Boolean(message.acpPromptNotSent),
		acpPromptDiscarded: message.acpPromptDiscarded === true,
		prioritySteer: Boolean(message.prioritySteer),
		continuesTurn: Boolean(message.continuesTurn),
    checkpointSha: message.checkpointSha,
    checkpointParentSha: message.checkpointParentSha,
    createdAt: new Date(createdAtMillis),
  }
}

/** Authoritative count contraction retires only an exact recovered or explicitly removed native outbox suffix. */
export function reconcileHeldOutboxHistory(chat: CppChat, existing: Message[] | undefined, startIndex = 0, previousBinding?: AcpBinding, previousSession?: Pick<Session, 'messageCount' | 'messagesDigest'>): Message[] | undefined {
  if (!existing?.length || !Number.isSafeInteger(chat.messageCount) || chat.messageCount! < 0 || !chat.messagesDigest) return existing
  const retained = chat.messageCount! - startIndex
  if (retained >= existing.length) return existing
  const incomingQueue = chat.acpSession?.queuedPrompts ?? []
  const known = new Set(previousBinding?.unsentMessageIndices ?? [])
  const removedReferences = previousBinding?.queueHeld && Array.isArray(chat.acpSession?.queuedPrompts) &&
    previousSession?.messagesDigest && previousSession.messagesDigest !== chat.messagesDigest &&
    Number.isSafeInteger(previousSession.messageCount) && chat.messageCount! < previousSession.messageCount!
    ? (previousBinding.queuedPrompts ?? []).filter((prompt) => !prompt.prepared &&
        Number.isSafeInteger(prompt.existingUserMessageIndex) && known.has(prompt.existingUserMessageIndex!) &&
        !incomingQueue.some((incoming) => incoming.id === prompt.id)) : []
  const queue = [...(chat.acpSession?.queueHeld ? incomingQueue : []), ...removedReferences]
  if (!queue.length || queue.some((prompt) => !prompt.id || !Number.isSafeInteger(prompt.revision) || prompt.revision! < 1)) return existing
  const unmatched = [...queue]
  let matchedRemovedReference = false
  let optimisticStart = existing.length
  for (let index = Math.max(0, retained); index < existing.length; index += 1) {
    const message = existing[index]
    if (message.nativeMessageIndex === undefined && message.role === 'user' && matchedRemovedReference) {
      optimisticStart = index
      break
    }
    if (message.role === 'assistant' && !message.content.trim() && !message.thoughts?.trim() && !message.planSummary?.trim() &&
        !message.planEntries?.length && !message.toolCalls?.length && !message.blocks?.length && !message.attachments?.length) continue
    if (message.role !== 'user' || message.nativeMessageIndex !== startIndex + index) return existing
    const queuedIndex = unmatched.findIndex((prompt) =>
      (prompt.existingUserMessageIndex === undefined || prompt.existingUserMessageIndex === startIndex + index) &&
      (!removedReferences.includes(prompt) || message.acpPromptNotSent) && prompt.text === message.content &&
      attachmentsEquivalent(message.attachments ?? [], messageAttachments(prompt)))
    if (queuedIndex < 0) return existing
    matchedRemovedReference ||= removedReferences.includes(unmatched[queuedIndex])
    unmatched.splice(queuedIndex, 1)
  }
  const optimistic = existing.slice(optimisticStart)
  if (optimistic.some((message) => message.role !== 'user' || message.nativeMessageIndex !== undefined || message.isStreaming ||
      message.thoughts?.trim() || message.planSummary?.trim() || message.planEntries?.length || message.toolCalls?.length || message.blocks?.length)) return existing
  return retained <= 0 && chat.messageCount! > 0 && !optimistic.length ? undefined : [...existing.slice(0, Math.max(0, retained)), ...optimistic]
}

export function reconcileCppMessages(
  chatId: string,
  existingMessages: Message[] | undefined,
  cppMessages: CppMessage[],
  authoritative = false,
  startIndex = 0
): Message[] {
  const existing = existingMessages ?? []
  if (!authoritative && existing[existing.length - 1]?.isStreaming) {
    let hasEarlierStreamingPlaceholder = false
    for (let index = 0; index < existing.length - 1; index += 1) {
      if (existing[index].isStreaming) {
        hasEarlierStreamingPlaceholder = true
        break
      }
    }
    if (!hasEarlierStreamingPlaceholder && cppMessages.length <= existing.length - 1) return existing
  }
  const existingRealMessages = existing.filter((message) => !message.isStreaming)
  const hasStreamingPlaceholder = existing.some((message) => message.isStreaming)

  if (!authoritative && hasStreamingPlaceholder && cppMessages.length <= existingRealMessages.length) {
    return existing
  }

  if (!authoritative && cppMessages.length < existingRealMessages.length) {
    return existing
  }

  let prefixLength = 0
  while (
    prefixLength < existingRealMessages.length &&
    prefixLength < cppMessages.length &&
    cppMessagesEquivalent(existingRealMessages[prefixLength], cppMessages[prefixLength], startIndex + prefixLength)
  ) {
    prefixLength++
  }

  if (!hasStreamingPlaceholder && prefixLength === existingRealMessages.length && prefixLength === cppMessages.length) {
    return existing
  }

  const reconciled = existingRealMessages.slice(0, prefixLength)
  for (let index = prefixLength; index < cppMessages.length; index += 1) {
    reconciled.push(buildMessageFromCpp(chatId, cppMessages[index], startIndex + index))
  }
  return reconciled
}

export function planEntriesEquivalent(existing: AcpPlanEntry[], next: AcpPlanEntry[]) {
  if (existing.length !== next.length) return false
  return existing.every((entry, index) => {
    const other = next[index]
    return entry.content === other.content && entry.priority === other.priority && entry.status === other.status
  })
}

export function toolCallsEquivalent(existing: AcpToolCall[], next: AcpToolCall[]) {
  if (existing.length !== next.length) return false
  return existing.every((tool, index) => {
    const other = next[index]
    return (
      tool.id === other.id &&
      tool.title === other.title &&
      tool.kind === other.kind &&
      tool.status === other.status &&
      (tool.approvalStatus ?? '') === (other.approvalStatus ?? '') &&
      (tool.content ?? '') === (other.content ?? '') &&
      Boolean(tool.contentDeferred) === Boolean(other.contentDeferred) &&
      (tool.contentDigest ?? '') === (other.contentDigest ?? '') &&
      tool.historyDigest === other.historyDigest &&
      tool.managedLaunchRunId === other.managedLaunchRunId &&
      Boolean(tool.isSubAgent) === Boolean(other.isSubAgent) &&
      (tool.subAgentId ?? '') === (other.subAgentId ?? '') &&
      (tool.subAgentTitle ?? '') === (other.subAgentTitle ?? '') &&
      (tool.subAgentResultContent ?? '') === (other.subAgentResultContent ?? '') &&
      (tool.subAgentChildren?.length ?? 0) === (other.subAgentChildren?.length ?? 0) &&
      (tool.subAgentChildren ?? []).every((child, childIndex) => {
        const otherChild = other.subAgentChildren![childIndex]
        return child.id === otherChild.id && (child.title ?? '') === (otherChild.title ?? '') && (child.status ?? '') === (otherChild.status ?? '') &&
          child.startedAtEpochMs === otherChild.startedAtEpochMs && child.finishedAtEpochMs === otherChild.finishedAtEpochMs && child.durationMs === otherChild.durationMs
      }) &&
      (tool.currentActivity ?? '') === (other.currentActivity ?? '')
    )
  })
}

export function messageBlocksEquivalent(existing: MessageBlock[], next: MessageBlock[]) {
  if (existing.length !== next.length) return false
  return existing.every((block, index) => {
    const other = next[index]
    if ((block.type === 'context_compaction' || block.type === 'context_compaction_interrupted') &&
      (other.type === 'context_compaction' || other.type === 'context_compaction_interrupted') &&
      (block.tokensBefore !== other.tokensBefore || block.tokensAfter !== other.tokensAfter)) return false
    return (
      block.type === other.type &&
      (block.text ?? '') === (other.text ?? '') &&
      (block.toolCallId ?? '') === (other.toolCallId ?? '') &&
      (block.requestId ?? '') === (other.requestId ?? '')
    )
  })
}

export function attachmentsEquivalent(existing: Attachment[], next: Attachment[]) {
  if (existing.length !== next.length) return false
  return existing.every((attachment, index) => {
    const other = next[index]
    return attachment.id === other.id &&
      attachment.name === other.name &&
      attachment.type === other.type &&
      attachment.size === other.size &&
      (attachment.path ?? '') === (other.path ?? '') &&
      (attachment.mimeType ?? '') === (other.mimeType ?? '') &&
      (attachment.previewKey ?? '') === (other.previewKey ?? '') &&
      (attachment.previewOriginPath ?? '') === (other.previewOriginPath ?? '') &&
      (attachment.source ?? 'legacy_path') === (other.source ?? 'legacy_path') &&
      (attachment.sourceUri ?? '') === (other.sourceUri ?? '') &&
      (attachment.originExecutionHostId ?? '') === (other.originExecutionHostId ?? '') &&
      (attachment.nativePartKey ?? '') === (other.nativePartKey ?? '') &&
      (attachment.nativeToolCallId ?? '') === (other.nativeToolCallId ?? '') &&
      (attachment.nativeSourceField ?? '') === (other.nativeSourceField ?? '') &&
      (attachment.nativeAssetKey ?? '') === (other.nativeAssetKey ?? '') &&
      (attachment.contentDigest ?? '') === (other.contentDigest ?? '') &&
      attachment.historyDigest === other.historyDigest
  })
}

export function queuedPromptsEquivalent(existing: AcpBinding['queuedPrompts'], next: AcpBinding['queuedPrompts']) {
  const previous = existing ?? []
  const incoming = next ?? []
  if (previous.length !== incoming.length) return false
  return previous.every((prompt, index) => {
    const other = incoming[index]
    return prompt.id === other.id && prompt.revision === other.revision && Boolean(prompt.prepared) === Boolean(other.prepared) &&
      sanitizeNativeInputId(prompt.nativeInputId) === sanitizeNativeInputId(other.nativeInputId) &&
      sanitizeOriginRequestId(prompt.originRequestId) === sanitizeOriginRequestId(other.originRequestId) &&
      prompt.existingUserMessageIndex === other.existingUserMessageIndex &&
      prompt.referencedMessageCreatedAt === other.referencedMessageCreatedAt &&
      prompt.retryAllowed === other.retryAllowed &&
      prompt.uamAgentId === other.uamAgentId && prompt.text === other.text &&
      prompt.goalMode === other.goalMode &&
      prompt.goalId === other.goalId &&
      Boolean(prompt.computerUseMode) === Boolean(other.computerUseMode) &&
      Boolean(prompt.prioritySteer) === Boolean(other.prioritySteer) &&
      sameArrayEntries(prompt.markdownStoreFiles, other.markdownStoreFiles) &&
      attachmentsEquivalent(prompt.attachments, other.attachments)
  })
}

export function clearPendingRequest(key: string, requestId?: string) {
  if (typeof requestId === 'string' && pendingRequestIdsByKey.get(key) === requestId) {
    pendingRequestIdsByKey.delete(key)
  }
}

export function applyPendingCodexOptions(sessions: Session[]): Session[] {
	if (pendingModelByChatId.size === 0) return sessions
  let changed = false
  const nextSessions = sessions.map((session) => {
    let nextSession = session
    const pendingModel = pendingModelByChatId.get(session.id)
    if (pendingModel) {
      if (
        (session.modelId ?? '') === pendingModel.modelId &&
        (session.reasoningEffort ?? '') === pendingModel.reasoningEffort &&
        (session.serviceTier ?? '') === pendingModel.serviceTier &&
		(session.serviceTierExplicit ?? (session.serviceTier ?? '') !== '') === pendingModel.serviceTierExplicit
      ) {
        pendingModelByChatId.delete(session.id)
      } else {
        changed = true
        nextSession = {
          ...nextSession,
          modelId: pendingModel.modelId,
          reasoningEffort: pendingModel.reasoningEffort,
          serviceTier: pendingModel.serviceTier,
		  serviceTierExplicit: pendingModel.serviceTierExplicit,
        }
      }
    }
	return nextSession
  })
  return changed ? nextSessions : sessions
}
