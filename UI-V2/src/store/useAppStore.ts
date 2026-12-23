import { MOBILE_COMPANION_ENABLED, SSH_ENABLED } from '../config/buildFeatures'
import { EMPTY_STARTUP_NATIVE_IMPORT_STATUS } from '../types/startupNativeImports'
import { EMPTY_HOST_LOAD } from '../types/hostLoad'
import { createExecutionRoutingSlice } from './slices/executionRoutingSlice'
import { DEFAULT_CENTRAL_PROVIDER_CONFIGURATION, type CentralProviderConfiguration } from './cpp/types'
import { create } from 'zustand'
import { Session, Folder } from '../types/session'
import { Message } from '../types/message'
import { Provider } from '../types/provider'
import type { MemoryLevel } from '../types/memory'
import type { PermissionCommandRule } from '../types/permissionRules'
import type { Goal } from '../types/goal'
import { sendToCEF, isCefContext } from '../ipc/cefBridge'
import {
  CLI_TRANSCRIPT_FLUSH_DELAY_MS,
  STREAM_TOKEN_FLUSH_DELAY_MS,
  pendingCliTranscriptChunksBySessionId,
  pendingStreamTokensByChatId,
  pushFlushTimers,
  discardPendingPushesForChats,
} from './push/pushBuffers'
import {
  CLAUDE_CLI_PROVIDER_ID,
  CODEX_CLI_PROVIDER_ID,
  COPILOT_CLI_PROVIDER_ID,
  DEFAULT_PROVIDER_ID,
  GEMINI_CLI_PROVIDER_ID,
  OPENCODE_CLI_PROVIDER_ID,
  SUPPORTED_CLI_PROVIDER_IDS,
  fallbackProviderForId,
} from '../utils/providerMetadata'
import {
  isRecord,
  sanitizeCppAppState,
  sanitizeMemoryActivity,
  defaultEditorFileAssociations,
  DEFAULT_NATIVE_IMPORT_STARTUP_MAX_AGE_DAYS,
  forgetRetainedChatFieldsExcept,
} from './cpp/sanitizers'
export {
  DEFAULT_MEMORY_IDLE_DELAY_SECONDS,
  MIN_MEMORY_IDLE_DELAY_SECONDS,
  MAX_MEMORY_IDLE_DELAY_SECONDS,
  DEFAULT_MEMORY_RECALL_BUDGET_BYTES,
  MIN_MEMORY_RECALL_BUDGET_BYTES,
  MAX_MEMORY_RECALL_BUDGET_BYTES,
} from './cpp/sanitizers'

// ---------------------------------------------------------------------------
// C++ state serialisation types (mirrors state_serializer.cpp output)
// ---------------------------------------------------------------------------
// Moved to ./cpp/types.ts (MO-1). Re-exported so existing imports keep working.

export * from './cpp/types'
import type { WindowsPowerShellPreference, VoiceInputSettings, VcsStorageSettings, ProviderAvailabilityOverride, AcpBinding, CliBinding, CliTranscript, CliVersionManager, CppAppState, CppCliDebugState, CppGoal, CppStatePatch, EditorFileAssociation, MemoryActivity, MemoryWorkerBinding, McpServerConfiguration, ProviderChatDefaults, ProviderModelCatalog, ShellAction } from './cpp/types'
import { acpBindingFromCppChat, applyPendingCodexOptions, appendCliTranscriptChunk, cliBindingFromCppChat, cppPatchRevision, cppStateRevision, decodeCliChunk, folderFromCppFolder, normalizeCliTranscript, cliOutputMatchesBinding, providerFromCppProvider, reconcileCppMessages, reconcileHeldOutboxHistory, queuedPromptsEquivalent, sameArrayEntries, sameRecordEntries, sessionFromCppChat } from './cpp/reconcile'
import { pendingProviderChatDefaults, withoutDeletedKeys } from './slices/sessionsSlice'
import { parseUamPushPayload, cliDebugSignature, isNewerStateRevision } from './push/uamPush'
import { persistTheme } from './slices/uiSlice'
import { createSessionsSlice } from './slices/sessionsSlice'
import { createFoldersSlice } from './slices/foldersSlice'
import { createGoalsSlice } from './slices/goalsSlice'
import { createUiSlice } from './slices/uiSlice'
import { createResourceCollectionsSlice } from './slices/resourceCollectionsSlice'
import type { ResourceCollection } from '../types/resourceCollection'
import type { AppState } from './storeTypes'
export type { AppState }

// ---------------------------------------------------------------------------
// Deserialiser — convert C++ format → React store format
// ---------------------------------------------------------------------------

const initialProviders: Provider[] = [
  { ...fallbackProviderForId(GEMINI_CLI_PROVIDER_ID), color: '#f97316' },
  { ...fallbackProviderForId(CODEX_CLI_PROVIDER_ID), color: '#0ea5e9' },
  { ...fallbackProviderForId(CLAUDE_CLI_PROVIDER_ID), color: '#7c3aed' },
  { ...fallbackProviderForId(OPENCODE_CLI_PROVIDER_ID), color: '#14b8a6' },
  { ...fallbackProviderForId(COPILOT_CLI_PROVIDER_ID), color: '#22c55e' },
].filter((provider) => SUPPORTED_CLI_PROVIDER_IDS.includes(provider.id))

let lastPushStatusUpdateAtMs = 0

function mergeAssistantText(durable: string, streamed: string): string {
  if (!streamed || durable.endsWith(streamed)) return durable
  if (!durable || streamed.startsWith(durable)) return streamed

  for (let overlap = Math.min(durable.length, streamed.length); overlap > 0; overlap -= 1) {
    if (durable.endsWith(streamed.slice(0, overlap))) {
      return durable + streamed.slice(overlap)
    }
  }
  return durable + streamed
}

function mapCppGoal(chatId: string, cppGoal: CppGoal): Goal {
  return {
    id: cppGoal.id,
    chatId,
    objective: cppGoal.objective,
    status: cppGoal.status,
    tokenBudget: cppGoal.tokenBudget,
    tokensUsed: cppGoal.tokensUsed,
    blockedTurnCount: cppGoal.blockedTurnCount,
    lastBlocker: cppGoal.lastBlocker,
    lastBlockerKind: cppGoal.lastBlockerKind,
    lastDiagnostic: cppGoal.lastDiagnostic,
    lastDecisionSource: cppGoal.lastDecisionSource,
    completedItems: cppGoal.completedItems,
    remainingItems: cppGoal.remainingItems,
    pendingContinuation: cppGoal.pendingContinuation,
    currentStep: cppGoal.currentStep,
    lastVerification: cppGoal.lastVerification,
    lastNextPrompt: cppGoal.lastNextPrompt,
    sameNextPromptCount: cppGoal.sameNextPromptCount,
    loopCount: cppGoal.loopCount,
    createdAt: new Date(cppGoal.createdAt || Date.now()),
    updatedAt: new Date(cppGoal.updatedAt || Date.now()),
    executionOwner: cppGoal.executionOwner ?? 'uam',
    providerCommand: cppGoal.providerCommand ?? '',
    workerModelId: cppGoal.workerModelId ?? '',
    reviewerModelId: cppGoal.reviewerModelId ?? '',
  }
}

function deserializeState(
  cpp: CppAppState,
  existing: VoiceInputSettings & VcsStorageSettings & {
    worktreeCleanup: AppState['worktreeCleanup']
    providerAvailability?: ProviderAvailabilityOverride[]
    sessions: Session[]
    folders: Folder[]
    resourceCollections: ResourceCollection[]
    messages: Record<string, Message[]>
    historyStartIndexBySessionId: AppState['historyStartIndexBySessionId']
    chatSearchNavigation: AppState['chatSearchNavigation']
    providers: Provider[]
    activeSessionId: string | null
    cliTranscriptBySessionId: Record<string, CliTranscript>
    cliBindingBySessionId: Record<string, CliBinding>
    acpBindingBySessionId: Record<string, AcpBinding>
    providerModelCatalogs: ProviderModelCatalog[]
    cliDebugState: CppCliDebugState | null
    memoryEnabledDefault: boolean
    memoryLevelDefault: MemoryLevel
    memoryIdleDelaySeconds: number
    memoryRecallBudgetBytes: number
    goalMaxLoopIterations: number
    goalTokenBudget: number
    acpSetupInactivityTimeoutSeconds: number
    activeTurnInactivityTimeoutSeconds: number
    toolCallTimeoutSeconds: number
    streamLoopRepeatLimit: number
    acpTurnOutputLimitMiB: number
    appVersion: string
    runnerProtocolVersion: number
    showProviderIconsInSidebar: boolean
    showWorktreePathInSidebar: boolean
    sidebarPinnedChatOrder: string[]
    sidebarActiveChatOrder: string[]
    steerActiveTurnOnSend: boolean
    permissionCommandRules: PermissionCommandRule[]
    permissionAiReviewEnabled: boolean
    gitEnabled?: boolean
    svnEnabled?: boolean
    updateChecksEnabled: boolean
  automaticProviderUpdates: boolean
    updateLastCheckedAt: string
    dismissedUpdateVersions: Record<string, string>
    memoryLastStatus: string
    memoryWorkerBindings: Record<string, MemoryWorkerBinding>
    permissionReviewerProviderId: string
    permissionReviewerModelId: string
    memoryActivity: MemoryActivity
    cliVersionManager: CliVersionManager
    markdownStoreDirectory: string
    defaultNewChatProviderId: string
    providerChatDefaults: Record<string, ProviderChatDefaults>
    fileExplorerApplication: string
    windowsPowerShell: WindowsPowerShellPreference
    defaultEditorPresetId: string
    editorFileAssociations: EditorFileAssociation[]
    centralProviderConfiguration: CentralProviderConfiguration
    mcpServers: McpServerConfiguration[]
    executionRouting?: AppState['executionRouting'] // Absent in builds without SSH.
    executionHosts: AppState['executionHosts']
    favoriteUamAgentIds: string[]
    nativeImportExcludedTitlePrefixes: string[]
    nativeImportExcludedDirectories: string[]
    nativeImportStartupMaxAgeDays: number
    uamAgentCycleShortcut: AppState['uamAgentCycleShortcut']
    computerUseEnabled?: boolean
    computerUseAllowlistEnabled: boolean
    computerUseAllowedApplications: AppState['computerUseAllowedApplications']
    branchSwitching?: boolean
    branchSwitchSystems?: string[]
    hostScopedSettings?: boolean
    hostScopedSettingsValues: AppState['hostScopedSettingsValues']
    uamAgentsBySessionId: AppState['uamAgentsBySessionId']
    shellActions: ShellAction[]
    computePools: AppState['computePools']
    computePoolUsage: AppState['computePoolUsage']
    hostAdmission: AppState['hostAdmission']
    hostAdmissionUsage: AppState['hostAdmissionUsage']
    executionHostLoad: AppState['executionHostLoad']
    prWatches: AppState['prWatches']
    timerNotices: AppState['timerNotices']
    shellActionNotification: string
    statusLine: string
  }
) {
  // Build lookup maps for reference-identity preservation
  const existingSessionsById = Object.fromEntries(existing.sessions.map((s) => [s.id, s]))
  const existingFoldersById = Object.fromEntries(existing.folders.map((f) => [f.id, f]))
  const existingProvidersById = Object.fromEntries(existing.providers.map((p) => [p.id, p]))

  const newFolders: Folder[] = cpp.folders.map((folder) =>
    folderFromCppFolder(folder, existingFoldersById[folder.id])
  )
  const folders: Folder[] = newFolders.length === existing.folders.length && newFolders.every((f) => f === existingFoldersById[f.id])
    ? existing.folders
    : newFolders

  const visibleProviders = cpp.providers.length > 0
    ? cpp.providers
    : initialProviders
  const newSessions: Session[] = cpp.chats.map((chat) =>
    sessionFromCppChat(chat, existingSessionsById[chat.id], visibleProviders)
  )
  // Reuse array reference if all elements are identical
  const sessions: Session[] = newSessions.length === existing.sessions.length && newSessions.every((s, i) => s === existing.sessions[i])
    ? existing.sessions
    : newSessions

  const nextMessages: Record<string, Message[]> = {}
  const historyStartIndexBySessionId = { ...existing.historyStartIndexBySessionId }
  for (const chat of cpp.chats) {
    const existingMessages = existing.messages[chat.id]
    if (!Array.isArray(chat.messages)) {
      const retained = reconcileHeldOutboxHistory(chat, existingMessages, historyStartIndexBySessionId[chat.id] ?? 0, existing.acpBindingBySessionId[chat.id], existingSessionsById[chat.id])
      if (retained !== undefined) nextMessages[chat.id] = retained
      else if (retained !== existingMessages) delete historyStartIndexBySessionId[chat.id]
      continue
    }

    if (existing.chatSearchNavigation?.chatId === chat.id && existingMessages) {
      nextMessages[chat.id] = existingMessages
      continue
    }
    historyStartIndexBySessionId[chat.id] = 0
    nextMessages[chat.id] = reconcileCppMessages(chat.id, existingMessages, chat.messages, true)
  }
  const messages = sameRecordEntries(existing.messages, nextMessages) ? existing.messages : nextMessages

  const nextProviders: Provider[] = visibleProviders.map((provider) =>
    providerFromCppProvider(provider, existingProvidersById[provider.id])
  )
  const providers = sameArrayEntries(existing.providers, nextProviders) ? existing.providers : nextProviders

  const selectedByBackend =
    typeof cpp.selectedChatId === 'string' && sessions.some((s) => s.id === cpp.selectedChatId)
      ? cpp.selectedChatId
      : null
  const selectedFromCurrent =
    existing.activeSessionId && sessions.some((s) => s.id === existing.activeSessionId)
      ? existing.activeSessionId
      : null
  const effectiveActiveSessionId = cpp.selectedChatId === null
    ? null
    : selectedByBackend ?? selectedFromCurrent ?? sessions[0]?.id ?? null
  const existingBindings = existing.cliBindingBySessionId
  const nextCliBindingBySessionId = Object.fromEntries(
    cpp.chats.flatMap((chat) => {
      const binding = cliBindingFromCppChat(chat, existingBindings[chat.id])
      return binding ? [[chat.id, binding]] : []
    })
  ) as Record<string, CliBinding>
  const cliBindingBySessionId = sameRecordEntries(existingBindings, nextCliBindingBySessionId)
    ? existingBindings
    : nextCliBindingBySessionId

  const existingAcpBindings = existing.acpBindingBySessionId
  const nextAcpBindingBySessionId = Object.fromEntries(
    cpp.chats.map((chat) => [
      chat.id,
      acpBindingFromCppChat(chat, existingAcpBindings[chat.id]),
    ])
  ) as Record<string, AcpBinding>
  const acpBindingBySessionId = sameRecordEntries(existingAcpBindings, nextAcpBindingBySessionId)
    ? existingAcpBindings
    : nextAcpBindingBySessionId

  const nextCliTranscriptBySessionId = Object.fromEntries(
    sessions.flatMap((session) => {
      const transcript = normalizeCliTranscript(
        existing.cliTranscriptBySessionId[session.id],
        cliBindingBySessionId[session.id]?.terminalId ?? '',
        cliBindingBySessionId[session.id]?.startupTime
      )

      return transcript ? [[session.id, transcript]] : []
    })
  ) as Record<string, CliTranscript>
  const cliTranscriptBySessionId = sameRecordEntries(
    existing.cliTranscriptBySessionId,
    nextCliTranscriptBySessionId
  )
    ? existing.cliTranscriptBySessionId
    : nextCliTranscriptBySessionId

  const nextCliDebugState = cpp.cliDebug ?? null
  const cliDebugState =
    cliDebugSignature(existing.cliDebugState) === cliDebugSignature(nextCliDebugState)
      ? existing.cliDebugState
      : nextCliDebugState

  const sessionsWithPendingCodexOptions = applyPendingCodexOptions(sessions)

  const goalsByChatId: Record<string, Goal[]> = {}
  const activeGoalIdByChatId: Record<string, string | null> = {}
  for (const chat of cpp.chats) {
    if (chat.activeGoalId !== undefined) {
      activeGoalIdByChatId[chat.id] = chat.activeGoalId
    }
    // A full load leaves chats without goals out of the map; applyStatePatch writes [] instead.
    if (Array.isArray(chat.goals) && chat.goals.length > 0) {
      goalsByChatId[chat.id] = chat.goals.map((cppGoal) => mapCppGoal(chat.id, cppGoal))
    }
  }

  return {
    folders,
    resourceCollections: cpp.resourceCollections ?? existing.resourceCollections,
    sessions: sessionsWithPendingCodexOptions,
    messages,
    historyStartIndexBySessionId,
    goalsByChatId,
    activeGoalIdByChatId,
    providers,
    activeSessionId: effectiveActiveSessionId,
    lastAppliedStateRevision: cppStateRevision(cpp),
    theme: cpp.settings.theme,
    cliBindingBySessionId,
    acpBindingBySessionId,
    providerModelCatalogs: cpp.providerModelCatalogs ?? existing.providerModelCatalogs,
    startupNativeImports: cpp.startupNativeImports ?? EMPTY_STARTUP_NATIVE_IMPORT_STATUS,
    cliTranscriptBySessionId,
    cliDebugState,
    memoryEnabledDefault: cpp.settings.memoryEnabledDefault,
    memoryLevelDefault: cpp.settings.memoryLevelDefault ?? (cpp.settings.memoryEnabledDefault ? 'strict' : 'off'),
    memoryIdleDelaySeconds: cpp.settings.memoryIdleDelaySeconds,
    memoryRecallBudgetBytes: cpp.settings.memoryRecallBudgetBytes,
    goalMaxLoopIterations: cpp.settings.goalMaxLoopIterations,
    goalTokenBudget: cpp.settings.goalTokenBudget ?? 0,
    acpSetupInactivityTimeoutSeconds: cpp.settings.acpSetupInactivityTimeoutSeconds ?? 600,
    activeTurnInactivityTimeoutSeconds: cpp.settings.activeTurnInactivityTimeoutSeconds ?? 1800,
    toolCallTimeoutSeconds: cpp.settings.toolCallTimeoutSeconds ?? 7200,
    streamLoopRepeatLimit: cpp.settings.streamLoopRepeatLimit ?? 20,
    acpTurnOutputLimitMiB: cpp.settings.acpTurnOutputLimitMiB ?? 1024,
    appVersion: cpp.appVersion || existing.appVersion,
    runnerProtocolVersion: cpp.runnerProtocolVersion || existing.runnerProtocolVersion,
    showProviderIconsInSidebar: cpp.settings.showProviderIconsInSidebar ?? true,
    showWorktreePathInSidebar: cpp.settings.showWorktreePathInSidebar ?? true,
    sidebarPinnedChatOrder: cpp.settings.sidebarPinnedChatOrder ?? [],
    sidebarActiveChatOrder: cpp.settings.sidebarActiveChatOrder ?? [],
    steerActiveTurnOnSend: cpp.settings.steerActiveTurnOnSend ?? false,
    permissionCommandRules: cpp.settings.permissionCommandRules ?? [],
    permissionAiReviewEnabled: cpp.settings.permissionAiReviewEnabled ?? true,
    gitEnabled: typeof cpp.settings.gitEnabled === 'boolean' ? cpp.settings.gitEnabled : true,
    svnEnabled: typeof cpp.settings.svnEnabled === 'boolean' ? cpp.settings.svnEnabled : true,
    updateChecksEnabled: cpp.settings.updateChecksEnabled,
    automaticProviderUpdates: cpp.settings.automaticProviderUpdates,
    updateLastCheckedAt: cpp.settings.updateLastCheckedAt,
    dismissedUpdateVersions: cpp.settings.dismissedUpdateVersions,
    memoryLastStatus: cpp.settings.memoryLastStatus,
    memoryWorkerBindings: cpp.settings.memoryWorkerBindings,
    permissionReviewerProviderId: cpp.settings.permissionReviewerProviderId ?? '',
    permissionReviewerModelId: cpp.settings.permissionReviewerModelId ?? '',
    memoryActivity: cpp.memoryActivity ?? sanitizeMemoryActivity(undefined, cpp.settings.memoryLastStatus),
    cliVersionManager: cpp.cliVersionManager ?? existing.cliVersionManager,
    markdownStoreDirectory: cpp.settings.markdownStoreDirectory ?? '',
    defaultNewChatProviderId: pendingProviderChatDefaults?.defaultNewChatProviderId ?? cpp.settings.defaultNewChatProviderId ?? cpp.settings.activeProviderId ?? DEFAULT_PROVIDER_ID,
    providerChatDefaults: pendingProviderChatDefaults?.providerChatDefaults ?? cpp.settings.providerChatDefaults ?? {},
    fileExplorerApplication: cpp.settings.fileExplorerApplication ?? '',
    windowsPowerShell: cpp.settings.windowsPowerShell ?? 'auto',
    defaultEditorPresetId: cpp.settings.defaultEditorPresetId ?? 'vscode',
    editorFileAssociations: cpp.settings.editorFileAssociations ?? defaultEditorFileAssociations(),
    voiceInputMode: cpp.settings.voiceInputMode ?? existing.voiceInputMode,
    voiceInputServerBaseUrl: cpp.settings.voiceInputServerBaseUrl ?? existing.voiceInputServerBaseUrl,
    voiceInputServerEndpoint: cpp.settings.voiceInputServerEndpoint ?? existing.voiceInputServerEndpoint,
    voiceInputServerModel: cpp.settings.voiceInputServerModel ?? existing.voiceInputServerModel,
    voiceInputApiKeyEnv: cpp.settings.voiceInputApiKeyEnv ?? existing.voiceInputApiKeyEnv,
    voiceInputCapabilities: cpp.settings.voiceInputCapabilities ?? existing.voiceInputCapabilities,
    providerAvailability: cpp.settings.providerAvailability ?? existing.providerAvailability ?? [],
    gitAutoWorktree: cpp.settings.gitAutoWorktree ?? existing.gitAutoWorktree,
    gitSnapshotSvn: cpp.settings.gitSnapshotSvn ?? existing.gitSnapshotSvn,
    gitSnapshotPlainFolders: cpp.settings.gitSnapshotPlainFolders ?? existing.gitSnapshotPlainFolders,
    gitRollbackUndoCommits: cpp.settings.gitRollbackUndoCommits ?? existing.gitRollbackUndoCommits,
    gitDefaultBaseBranch: cpp.settings.gitDefaultBaseBranch ?? existing.gitDefaultBaseBranch,
    gitPullBeforeChat: cpp.settings.gitPullBeforeChat ?? existing.gitPullBeforeChat,
    svnUpdateBeforeChat: cpp.settings.svnUpdateBeforeChat ?? existing.svnUpdateBeforeChat,
    svnRepositoryLayouts: cpp.settings.svnRepositoryLayouts ?? existing.svnRepositoryLayouts,
    svnGitMirrorWorkspaces: cpp.settings.svnGitMirrorWorkspaces ?? existing.svnGitMirrorWorkspaces,
    gitPortMethod: cpp.settings.gitPortMethod ?? existing.gitPortMethod,
    worktreeCleanupEnabled: cpp.settings.worktreeCleanupEnabled ?? existing.worktreeCleanupEnabled,
    worktreeRetentionDays: cpp.settings.worktreeRetentionDays ?? existing.worktreeRetentionDays,
    backupLogRetentionDays: cpp.settings.backupLogRetentionDays ?? existing.backupLogRetentionDays,
    httpCacheClearIntervalDays: cpp.settings.httpCacheClearIntervalDays ?? existing.httpCacheClearIntervalDays,
    worktreeCleanup: cpp.settings.worktreeCleanup ?? existing.worktreeCleanup,
    centralProviderConfiguration: cpp.settings.centralProviderConfiguration ?? DEFAULT_CENTRAL_PROVIDER_CONFIGURATION,
    mcpServers: cpp.settings.mcpServers ?? [],
    ...(SSH_ENABLED ? { executionRouting: cpp.settings.executionRouting ?? existing.executionRouting } : {}),
    executionHosts: cpp.settings.executionHosts ?? existing.executionHosts,
    favoriteUamAgentIds: cpp.settings.favoriteUamAgentIds ?? [],
    nativeImportExcludedTitlePrefixes: cpp.settings.nativeImportExcludedTitlePrefixes ?? [],
    nativeImportExcludedDirectories: cpp.settings.nativeImportExcludedDirectories ?? [],
    nativeImportStartupMaxAgeDays: cpp.settings.nativeImportStartupMaxAgeDays ?? DEFAULT_NATIVE_IMPORT_STARTUP_MAX_AGE_DAYS,
    uamAgentCycleShortcut: cpp.settings.uamAgentCycleShortcut ?? 'shift+tab',
    computerUseEnabled: cpp.settings.computerUseGloballyEnabled,
    computerUseRevocationPending: cpp.settings.computerUseRevocationPending,
    computerUseSettingsStateRevision: cppStateRevision(cpp),
    computerUseAllowlistEnabled: cpp.settings.computerUseAllowlistEnabled ?? false,
    computerUseAllowedApplications: cpp.settings.computerUseAllowedApplications ?? [],
    branchSwitching: cpp.settings.branchSwitching === true,
    branchSwitchSystems: cpp.settings.branchSwitchSystems,
    hostScopedSettings: cpp.settings.hostScopedSettings,
    hostScopedSettingsValues: cpp.settings.hostScopedSettingsValues ?? {},
    uamAgentsBySessionId: existing.uamAgentsBySessionId,
    shellActions: cpp.shellActions ?? existing.shellActions,
    computePools: cpp.settings.computePools ?? [],
    computePoolUsage: cpp.computePoolUsage ?? {},
    hostAdmission: cpp.settings.hostAdmission ?? existing.hostAdmission,
    hostAdmissionUsage: cpp.hostAdmissionUsage ?? {},
    executionHostLoad: cpp.executionHostLoad ?? EMPTY_HOST_LOAD,
    prWatches: cpp.prWatches ?? existing.prWatches,
    timerNotices: cpp.timers?.notices ?? existing.timerNotices,
    shellActionNotification: cpp.shellActionNotification ?? existing.shellActionNotification,
    statusLine: cpp.statusLine ?? existing.statusLine,
    // Full-state only: absent means no deletion is running, so do not keep the previous value.
    deletionProgress: cpp.deletionProgress,
    pendingDeletion: cpp.pendingDeletion ?? null,
  }
}

type HistoryReadMaps = Pick<AppState, 'chatHistoryPageBySessionId' | 'chatHistoryReadBySessionId' | 'chatHistoryErrorBySessionId' | 'chatHistoryErrorWasRefreshBySessionId'>

// Saved history pages, reads and read errors of chats native removed; empty when none, so unchanged maps keep their identity.
function historyReadMapsWithout(current: HistoryReadMaps, removedChatIds: Set<string>): Partial<HistoryReadMaps> {
  if (removedChatIds.size === 0) return {}
  const prune = <T,>(values: Record<string, T> | undefined) => {
    const next = withoutDeletedKeys(values ?? {}, removedChatIds)
    return values && sameRecordEntries(values, next) ? values : next
  }
  return {
    chatHistoryPageBySessionId: prune(current.chatHistoryPageBySessionId),
    chatHistoryReadBySessionId: prune(current.chatHistoryReadBySessionId),
    chatHistoryErrorBySessionId: prune(current.chatHistoryErrorBySessionId),
    chatHistoryErrorWasRefreshBySessionId: prune(current.chatHistoryErrorWasRefreshBySessionId),
  }
}

// A full state lists every chat, so entries for any other id belong to removed chats. deserializeState keeps page starts
// for chats it does not list, so they are pruned here too.
function historyReadMapsForChats(current: HistoryReadMaps, chats: ReadonlyArray<{ id: string }>, historyStartIndexBySessionId: AppState['historyStartIndexBySessionId']): Partial<HistoryReadMaps & Pick<AppState, 'historyStartIndexBySessionId'>> {
  const liveChatIds = new Set(chats.map((chat) => chat.id))
  const removedChatIds = new Set<string>()
  for (const values of [current.chatHistoryPageBySessionId, current.chatHistoryReadBySessionId, current.chatHistoryErrorBySessionId, current.chatHistoryErrorWasRefreshBySessionId, historyStartIndexBySessionId]) {
    for (const chatId of Object.keys(values ?? {})) if (!liveChatIds.has(chatId)) removedChatIds.add(chatId)
  }
  if (removedChatIds.size === 0) return {}
  const pageStarts = withoutDeletedKeys(historyStartIndexBySessionId, removedChatIds)
  return {
    ...historyReadMapsWithout(current, removedChatIds),
    historyStartIndexBySessionId: sameRecordEntries(historyStartIndexBySessionId, pageStarts) ? historyStartIndexBySessionId : pageStarts,
  }
}

function applyStatePatch(patch: CppStatePatch, current: AppState): Partial<AppState> | null {
  const nextRevision = cppPatchRevision(patch)
  if (!isNewerStateRevision(nextRevision, current.lastAppliedStateRevision)) return null

  const removedChatIds = new Set(patch.removedChatIds ?? [])
  const existingFoldersById = Object.fromEntries(current.folders.map((folder) => [folder.id, folder]))
  const existingSessionsById = Object.fromEntries(current.sessions.map((session) => [session.id, session]))
  const existingProvidersById = Object.fromEntries(current.providers.map((provider) => [provider.id, provider]))

  const folders = patch.folders
    ? patch.folders.map((folder) => folderFromCppFolder(folder, existingFoldersById[folder.id]))
    : current.folders
  const resourceCollections = patch.resourceCollections ?? current.resourceCollections

  const providers = patch.providers
    ? patch.providers.map((provider) => providerFromCppProvider(provider, existingProvidersById[provider.id]))
    : current.providers
  const visibleProviders = providers.length > 0
    ? providers
    : [{ id: DEFAULT_PROVIDER_ID }]

  const patchedSessionsById = new Map(current.sessions.filter((session) => !removedChatIds.has(session.id)).map((session) => [session.id, session]))
  for (const chat of patch.chats ?? []) {
    patchedSessionsById.set(chat.id, sessionFromCppChat(chat, existingSessionsById[chat.id], visibleProviders))
  }
  let sessions = current.sessions
    .filter((session) => patchedSessionsById.has(session.id))
    .map((session) => patchedSessionsById.get(session.id)!)
  for (const chat of patch.chats ?? []) {
    if (!current.sessions.some((session) => session.id === chat.id)) {
      sessions.push(patchedSessionsById.get(chat.id)!)
    }
  }
  if (patch.chatOrder) {
    const order = new Map(patch.chatOrder.map((chatId, index) => [chatId, index]))
    sessions = sessions
      .filter((session) => order.has(session.id))
      .sort((a, b) => (order.get(a.id) ?? Number.MAX_SAFE_INTEGER) - (order.get(b.id) ?? Number.MAX_SAFE_INTEGER))
  }

  const messages = { ...current.messages }
  const historyStartIndexBySessionId = { ...current.historyStartIndexBySessionId }
  for (const chatId of removedChatIds) {
    delete messages[chatId]
    delete historyStartIndexBySessionId[chatId]
  }
  for (const chat of patch.chats ?? []) {
    const retained = reconcileHeldOutboxHistory(chat, messages[chat.id], historyStartIndexBySessionId[chat.id] ?? 0, current.acpBindingBySessionId[chat.id], existingSessionsById[chat.id])
    if (retained !== undefined) messages[chat.id] = retained
    else if (messages[chat.id] !== undefined) {
      delete messages[chat.id]
      delete historyStartIndexBySessionId[chat.id]
    }
  }
  for (const [chatId, cppMessages] of Object.entries(patch.messagesByChatId ?? {})) {
    if (current.chatSearchNavigation?.chatId === chatId) continue
    historyStartIndexBySessionId[chatId] = 0
    messages[chatId] = reconcileCppMessages(chatId, current.messages[chatId], cppMessages, true)
  }

  const cliBindingBySessionId = { ...current.cliBindingBySessionId }
  const acpBindingBySessionId = { ...current.acpBindingBySessionId }
  const cliTranscriptBySessionId = { ...current.cliTranscriptBySessionId }
  for (const chatId of removedChatIds) {
    delete cliBindingBySessionId[chatId]
    delete acpBindingBySessionId[chatId]
    delete cliTranscriptBySessionId[chatId]
  }

  for (const chat of patch.chats ?? []) {
    const nextCli = cliBindingFromCppChat(chat, cliBindingBySessionId[chat.id])
    if (nextCli) {
      cliBindingBySessionId[chat.id] = nextCli
      const nextTranscript = normalizeCliTranscript(
        cliTranscriptBySessionId[chat.id],
        nextCli.terminalId,
        nextCli.startupTime
      )
      if (nextTranscript) cliTranscriptBySessionId[chat.id] = nextTranscript
      else delete cliTranscriptBySessionId[chat.id]
    }

    if (chat.acpSession) {
      acpBindingBySessionId[chat.id] = acpBindingFromCppChat(chat, acpBindingBySessionId[chat.id])
    }
  }

  // Patch goal data
  const goalsByChatId = { ...current.goalsByChatId }
  const activeGoalIdByChatId = { ...current.activeGoalIdByChatId }
  for (const chatId of removedChatIds) {
    delete goalsByChatId[chatId]
    delete activeGoalIdByChatId[chatId]
  }
  for (const chat of patch.chats ?? []) {
    if (chat.activeGoalId !== undefined) {
      activeGoalIdByChatId[chat.id] = chat.activeGoalId
    }
    // Unlike a full load, a patch records [] for a chat without goals so earlier goals are cleared.
    goalsByChatId[chat.id] = (chat.goals ?? []).map((cppGoal) => mapCppGoal(chat.id, cppGoal))
  }

  const activeSessionId =
    patch.selectedChatId !== undefined
      ? patch.selectedChatId && sessions.some((session) => session.id === patch.selectedChatId)
        ? patch.selectedChatId
        : null
      : current.activeSessionId === null
        ? null
        : sessions.some((session) => session.id === current.activeSessionId)
          ? current.activeSessionId
          : sessions[0]?.id ?? null

  const sessionsWithPendingCodexOptions = applyPendingCodexOptions(sessions)
  const goalModeByChatId = withoutDeletedKeys(current.goalModeByChatId, removedChatIds)
  const markdownStoreAttachedBySessionId = withoutDeletedKeys(current.markdownStoreAttachedBySessionId, removedChatIds)
  const repositoryReviewBySessionId = withoutDeletedKeys(current.repositoryReviewBySessionId, removedChatIds)
  const uamAgentsBySessionId = withoutDeletedKeys(current.uamAgentsBySessionId, removedChatIds)
  const historyReadMaps = historyReadMapsWithout(current, removedChatIds)

  return {
    folders,
    resourceCollections,
    sessions: sameArrayEntries(current.sessions, sessionsWithPendingCodexOptions) ? current.sessions : sessionsWithPendingCodexOptions,
    messages: sameRecordEntries(current.messages, messages) ? current.messages : messages,
    historyStartIndexBySessionId,
    ...historyReadMaps,
    chatSearchNavigation: current.chatSearchNavigation && removedChatIds.has(current.chatSearchNavigation.chatId) ? null : current.chatSearchNavigation,
    goalsByChatId: sameRecordEntries(current.goalsByChatId, goalsByChatId) ? current.goalsByChatId : goalsByChatId,
    activeGoalIdByChatId: sameRecordEntries(current.activeGoalIdByChatId, activeGoalIdByChatId) ? current.activeGoalIdByChatId : activeGoalIdByChatId,
    goalModeByChatId: sameRecordEntries(current.goalModeByChatId, goalModeByChatId) ? current.goalModeByChatId : goalModeByChatId,
    markdownStoreAttachedBySessionId: sameRecordEntries(current.markdownStoreAttachedBySessionId, markdownStoreAttachedBySessionId) ? current.markdownStoreAttachedBySessionId : markdownStoreAttachedBySessionId,
    repositoryReviewBySessionId: sameRecordEntries(current.repositoryReviewBySessionId, repositoryReviewBySessionId) ? current.repositoryReviewBySessionId : repositoryReviewBySessionId,
    providers,
    providerModelCatalogs: patch.providerModelCatalogs ?? current.providerModelCatalogs,
    startupNativeImports: patch.startupNativeImports ?? current.startupNativeImports,
    activeSessionId,
    lastAppliedStateRevision: nextRevision,
    theme: patch.settings?.theme ?? current.theme,
    cliBindingBySessionId: sameRecordEntries(current.cliBindingBySessionId, cliBindingBySessionId) ? current.cliBindingBySessionId : cliBindingBySessionId,
    acpBindingBySessionId: sameRecordEntries(current.acpBindingBySessionId, acpBindingBySessionId) ? current.acpBindingBySessionId : acpBindingBySessionId,
    cliTranscriptBySessionId: sameRecordEntries(current.cliTranscriptBySessionId, cliTranscriptBySessionId) ? current.cliTranscriptBySessionId : cliTranscriptBySessionId,
    memoryEnabledDefault: patch.settings?.memoryEnabledDefault ?? current.memoryEnabledDefault,
    memoryLevelDefault: patch.settings?.memoryLevelDefault ?? (patch.settings?.memoryEnabledDefault === undefined ? current.memoryLevelDefault : patch.settings.memoryEnabledDefault ? 'strict' : 'off'),
    memoryIdleDelaySeconds: patch.settings?.memoryIdleDelaySeconds ?? current.memoryIdleDelaySeconds,
    memoryRecallBudgetBytes: patch.settings?.memoryRecallBudgetBytes ?? current.memoryRecallBudgetBytes,
    goalMaxLoopIterations: patch.settings?.goalMaxLoopIterations ?? current.goalMaxLoopIterations,
    goalTokenBudget: patch.settings?.goalTokenBudget ?? current.goalTokenBudget,
    acpSetupInactivityTimeoutSeconds: patch.settings?.acpSetupInactivityTimeoutSeconds ?? current.acpSetupInactivityTimeoutSeconds,
    activeTurnInactivityTimeoutSeconds: patch.settings?.activeTurnInactivityTimeoutSeconds ?? current.activeTurnInactivityTimeoutSeconds,
    toolCallTimeoutSeconds: patch.settings?.toolCallTimeoutSeconds ?? current.toolCallTimeoutSeconds,
    streamLoopRepeatLimit: patch.settings?.streamLoopRepeatLimit ?? current.streamLoopRepeatLimit,
    acpTurnOutputLimitMiB: patch.settings?.acpTurnOutputLimitMiB ?? current.acpTurnOutputLimitMiB,
    showProviderIconsInSidebar: patch.settings?.showProviderIconsInSidebar ?? current.showProviderIconsInSidebar,
    showWorktreePathInSidebar: patch.settings?.showWorktreePathInSidebar ?? current.showWorktreePathInSidebar,
    sidebarPinnedChatOrder: patch.settings?.sidebarPinnedChatOrder ?? current.sidebarPinnedChatOrder,
    sidebarActiveChatOrder: patch.settings?.sidebarActiveChatOrder ?? current.sidebarActiveChatOrder,
    steerActiveTurnOnSend: patch.settings?.steerActiveTurnOnSend ?? current.steerActiveTurnOnSend,
    permissionCommandRules: patch.settings?.permissionCommandRules ?? current.permissionCommandRules,
    permissionAiReviewEnabled: patch.settings?.permissionAiReviewEnabled ?? current.permissionAiReviewEnabled,
    gitEnabled: typeof patch.settings?.gitEnabled === 'boolean' ? patch.settings.gitEnabled : current.gitEnabled,
    svnEnabled: typeof patch.settings?.svnEnabled === 'boolean' ? patch.settings.svnEnabled : current.svnEnabled,
    updateChecksEnabled: patch.settings?.updateChecksEnabled ?? current.updateChecksEnabled,
    automaticProviderUpdates: patch.settings?.automaticProviderUpdates ?? current.automaticProviderUpdates,
    updateLastCheckedAt: patch.settings?.updateLastCheckedAt ?? current.updateLastCheckedAt,
    dismissedUpdateVersions: patch.settings?.dismissedUpdateVersions ?? current.dismissedUpdateVersions,
    memoryLastStatus: patch.settings?.memoryLastStatus ?? current.memoryLastStatus,
    memoryWorkerBindings: patch.settings?.memoryWorkerBindings ?? current.memoryWorkerBindings,
    permissionReviewerProviderId: patch.settings?.permissionReviewerProviderId ?? current.permissionReviewerProviderId,
    permissionReviewerModelId: patch.settings?.permissionReviewerModelId ?? current.permissionReviewerModelId,
    memoryActivity: patch.memoryActivity ?? current.memoryActivity,
    cliVersionManager: patch.cliVersionManager ?? current.cliVersionManager,
    markdownStoreDirectory: patch.settings?.markdownStoreDirectory ?? current.markdownStoreDirectory,
    defaultNewChatProviderId: pendingProviderChatDefaults?.defaultNewChatProviderId ?? patch.settings?.defaultNewChatProviderId ?? current.defaultNewChatProviderId,
    providerChatDefaults: pendingProviderChatDefaults?.providerChatDefaults ?? patch.settings?.providerChatDefaults ?? current.providerChatDefaults,
    fileExplorerApplication: patch.settings?.fileExplorerApplication ?? current.fileExplorerApplication,
    windowsPowerShell: patch.settings?.windowsPowerShell ?? current.windowsPowerShell,
    defaultEditorPresetId: patch.settings?.defaultEditorPresetId ?? current.defaultEditorPresetId,
    editorFileAssociations: patch.settings?.editorFileAssociations ?? current.editorFileAssociations,
    voiceInputMode: patch.settings?.voiceInputMode ?? current.voiceInputMode,
    voiceInputServerBaseUrl: patch.settings?.voiceInputServerBaseUrl ?? current.voiceInputServerBaseUrl,
    voiceInputServerEndpoint: patch.settings?.voiceInputServerEndpoint ?? current.voiceInputServerEndpoint,
    voiceInputServerModel: patch.settings?.voiceInputServerModel ?? current.voiceInputServerModel,
    voiceInputApiKeyEnv: patch.settings?.voiceInputApiKeyEnv ?? current.voiceInputApiKeyEnv,
    voiceInputCapabilities: patch.settings?.voiceInputCapabilities ? { ...current.voiceInputCapabilities, ...patch.settings.voiceInputCapabilities } : current.voiceInputCapabilities,
    providerAvailability: patch.settings?.providerAvailability ?? current.providerAvailability,
    gitAutoWorktree: patch.settings?.gitAutoWorktree ?? current.gitAutoWorktree,
    gitSnapshotSvn: patch.settings?.gitSnapshotSvn ?? current.gitSnapshotSvn,
    gitSnapshotPlainFolders: patch.settings?.gitSnapshotPlainFolders ?? current.gitSnapshotPlainFolders,
    gitRollbackUndoCommits: patch.settings?.gitRollbackUndoCommits ?? current.gitRollbackUndoCommits,
    gitDefaultBaseBranch: patch.settings?.gitDefaultBaseBranch ?? current.gitDefaultBaseBranch,
    gitPullBeforeChat: patch.settings?.gitPullBeforeChat ?? current.gitPullBeforeChat,
    svnUpdateBeforeChat: patch.settings?.svnUpdateBeforeChat ?? current.svnUpdateBeforeChat,
    svnRepositoryLayouts: patch.settings?.svnRepositoryLayouts ?? current.svnRepositoryLayouts,
    svnGitMirrorWorkspaces: patch.settings?.svnGitMirrorWorkspaces ?? current.svnGitMirrorWorkspaces,
    gitPortMethod: patch.settings?.gitPortMethod ?? current.gitPortMethod,
    worktreeCleanupEnabled: patch.settings?.worktreeCleanupEnabled ?? current.worktreeCleanupEnabled,
    worktreeRetentionDays: patch.settings?.worktreeRetentionDays ?? current.worktreeRetentionDays,
    backupLogRetentionDays: patch.settings?.backupLogRetentionDays ?? current.backupLogRetentionDays,
    httpCacheClearIntervalDays: patch.settings?.httpCacheClearIntervalDays ?? current.httpCacheClearIntervalDays,
    worktreeCleanup: patch.settings?.worktreeCleanup ?? current.worktreeCleanup,
    centralProviderConfiguration: patch.settings?.centralProviderConfiguration ?? current.centralProviderConfiguration,
    mcpServers: patch.settings?.mcpServers ?? current.mcpServers,
    ...(SSH_ENABLED ? { executionRouting: patch.settings?.executionRouting ?? current.executionRouting } : {}),
    executionHosts: patch.settings?.executionHosts ?? current.executionHosts,
    favoriteUamAgentIds: patch.settings?.favoriteUamAgentIds ?? current.favoriteUamAgentIds,
    nativeImportExcludedTitlePrefixes: patch.settings?.nativeImportExcludedTitlePrefixes ?? current.nativeImportExcludedTitlePrefixes,
    nativeImportExcludedDirectories: patch.settings?.nativeImportExcludedDirectories ?? current.nativeImportExcludedDirectories,
    nativeImportStartupMaxAgeDays: patch.settings?.nativeImportStartupMaxAgeDays ?? current.nativeImportStartupMaxAgeDays,
    uamAgentCycleShortcut: patch.settings?.uamAgentCycleShortcut ?? current.uamAgentCycleShortcut,
    computerUseEnabled: patch.settings?.computerUseGloballyEnabled ?? current.computerUseEnabled,
    computerUseRevocationPending: patch.settings?.computerUseRevocationPending ?? current.computerUseRevocationPending,
    computerUseSettingsStateRevision: typeof patch.settings?.computerUseGloballyEnabled === 'boolean' || typeof patch.settings?.computerUseRevocationPending === 'boolean'
      ? nextRevision : current.computerUseSettingsStateRevision,
    computerUseAllowlistEnabled: patch.settings?.computerUseAllowlistEnabled ?? current.computerUseAllowlistEnabled,
    computerUseAllowedApplications: patch.settings?.computerUseAllowedApplications ?? current.computerUseAllowedApplications,
    branchSwitching: patch.settings?.branchSwitching ?? current.branchSwitching,
    branchSwitchSystems: patch.settings?.branchSwitchSystems ?? current.branchSwitchSystems,
    hostScopedSettings: patch.settings?.hostScopedSettings ?? current.hostScopedSettings,
    hostScopedSettingsValues: patch.settings?.hostScopedSettingsValues ?? current.hostScopedSettingsValues,
    uamAgentsBySessionId: sameRecordEntries(current.uamAgentsBySessionId, uamAgentsBySessionId) ? current.uamAgentsBySessionId : uamAgentsBySessionId,
    shellActions: patch.shellActions ?? current.shellActions,
    computePools: patch.settings?.computePools ?? current.computePools,
    computePoolUsage: patch.computePoolUsage ?? current.computePoolUsage,
    hostAdmission: patch.settings?.hostAdmission ?? current.hostAdmission,
    hostAdmissionUsage: patch.hostAdmissionUsage ?? current.hostAdmissionUsage,
    executionHostLoad: patch.executionHostLoad ?? current.executionHostLoad,
    prWatches: patch.prWatches ?? current.prWatches,
    timerNotices: patch.timers?.notices ?? current.timerNotices,
    shellActionNotification: patch.shellActionNotification ?? current.shellActionNotification,
    statusLine: patch.statusLine ?? current.statusLine,
    // null clears it; only an absent value keeps the current one.
    pendingDeletion: patch.pendingDeletion === undefined ? current.pendingDeletion : patch.pendingDeletion,
  }
}

// ---------------------------------------------------------------------------
// Store
// ---------------------------------------------------------------------------

const BOOTSTRAP_STATE_BACKOFF_MS = [100, 300, 900]
const BOOTSTRAP_STATE_MAX_PULLS = 8
// A recurring fault costs at most one full pull per spacing step. Spacing doubles from the minimum
// to the maximum while gaps keep arriving and resets only after a quiet interval with no gap.
const STATE_RESYNC_COALESCE_MS = 100
const STATE_RESYNC_MIN_SPACING_MS = 1000
const STATE_RESYNC_MAX_SPACING_MS = 30000
const STATE_RESYNC_QUIET_RESET_MS = 60000
const STATE_RESYNC_DEADLINE_MS = 10000
const STATE_RESYNC_MAX_FAILURES = 5
const STATE_RESYNC_MAX_HELD_PATCHES = 512
// Typing while agents stream (#1025): a state patch costs a few milliseconds of store work and re-rendering, and a
// keystroke that arrives during it waits. For this long after a typed character, patches are held instead of applied
// in the push handler, then applied together shortly after the next typed character (once its frame has painted, and
// well before a typist's following key), or after the hold cap.
const TYPING_PATCH_HOLD_WINDOW_MS = 1000
const TYPING_PATCH_DRAIN_AFTER_KEY_MS = 80
const TYPING_PATCH_HOLD_MAX_MS = 250

export const useAppStore = create<AppState>((set, get) => {
  const flushPendingCliTranscriptChunks = () => {
    pushFlushTimers.cliTranscript = null
    if (pendingCliTranscriptChunksBySessionId.size === 0) return

    const entries = Array.from(pendingCliTranscriptChunksBySessionId.entries())
    pendingCliTranscriptChunksBySessionId.clear()

    set((state) => {
      let nextTranscripts = state.cliTranscriptBySessionId
      const liveSessionIds = new Set(state.sessions.map((session) => session.id))

      for (const [sessionId, pending] of entries) {
        if (!liveSessionIds.has(sessionId)) continue
        const chunk = pending.chunks.join('')
        if (!chunk) continue
        if (!cliOutputMatchesBinding(state.cliBindingBySessionId[sessionId], pending.terminalId, pending.startupTime)) {
          continue
        }

        if (nextTranscripts === state.cliTranscriptBySessionId) {
          nextTranscripts = { ...state.cliTranscriptBySessionId }
        }

        nextTranscripts[sessionId] = appendCliTranscriptChunk(
          nextTranscripts[sessionId],
          pending.terminalId,
          chunk,
          pending.startupTime
        )
      }

      return nextTranscripts === state.cliTranscriptBySessionId
        ? state
        : { cliTranscriptBySessionId: nextTranscripts }
    })
  }

  const scheduleCliTranscriptFlush = () => {
    if (typeof window === 'undefined' || pushFlushTimers.cliTranscript !== null) return
    pushFlushTimers.cliTranscript = window.setTimeout(flushPendingCliTranscriptChunks, CLI_TRANSCRIPT_FLUSH_DELAY_MS)
  }

  const flushPendingStreamTokens = () => {
    pushFlushTimers.streamToken = null
    if (pendingStreamTokensByChatId.size === 0) return

    const entries = Array.from(pendingStreamTokensByChatId.entries())
    pendingStreamTokensByChatId.clear()

    set((state) => {
      let nextMessages = state.messages
      const liveSessionIds = new Set(state.sessions.map((session) => session.id))

      for (const [chatId, pending] of entries) {
        if (!liveSessionIds.has(chatId)) continue
        if (state.chatSearchNavigation?.chatId === chatId) continue
        // An unopened chat with saved history stays unloaded: a fragment would make streamDone read and keep its
        // latest page for the rest of the session. Opening it reads history, which already holds the streamed text.
        if (nextMessages[chatId] === undefined && (state.sessions.find((session) => session.id === chatId)?.messageCount ?? 0) > 0) continue
        const existingMessages = nextMessages[chatId] ?? []
        let lastMessage = existingMessages[existingMessages.length - 1]
        const token = pending.token
        const currentAssistantIndex = pending.messageIndex ?? state.acpBindingBySessionId[chatId]?.turnAssistantMessageIndex ?? -1
        const historyStartIndex = state.historyStartIndexBySessionId[chatId] ?? 0
        const lastAbsoluteIndex = historyStartIndex + existingMessages.length - 1
        // A bounded historical page cannot absorb tokens from another part of the transcript.
        if (historyStartIndex > 0 && (currentAssistantIndex < lastAbsoluteIndex || currentAssistantIndex > lastAbsoluteIndex + 1 ||
            (currentAssistantIndex === lastAbsoluteIndex + 1 && lastAbsoluteIndex + 1 < (state.sessions.find((session) => session.id === chatId)?.messageCount ?? 0)))) continue
        const lastMessageIsCurrentAssistant = lastMessage?.streamMessageIndex === undefined
          ? currentAssistantIndex === lastAbsoluteIndex
          : lastMessage.streamMessageIndex === currentAssistantIndex
        const lastMessageIsPlaceholder = lastMessage?.isStreaming && lastMessage.id.startsWith(`stream-${chatId}-`) &&
          (pending.messageIndex === undefined || lastMessage.streamMessageIndex === pending.messageIndex)

        if (lastMessage?.role === 'assistant' && !lastMessage.isStreaming && !state.acpBindingBySessionId[chatId]?.processing) continue

        if (!lastMessage || lastMessage.role !== 'assistant' || (!lastMessageIsPlaceholder && !lastMessageIsCurrentAssistant)) {
          const placeholder: Message = {
            id: `stream-${chatId}-${Date.now()}-${existingMessages.length}`,
            sessionId: chatId,
            role: 'assistant',
            content: '',
            providerId: state.sessions.find((session) => session.id === chatId)?.providerId,
            thoughts: '',
            planSummary: '',
            planEntries: [],
            toolCalls: [],
            blocks: [],
            attachments: [],
            createdAt: new Date(),
            isStreaming: true,
            streamMessageIndex: pending.messageIndex,
          }
          lastMessage = placeholder
          const updatedMessages = [...existingMessages, placeholder]
          if (nextMessages === state.messages) {
            nextMessages = { ...state.messages }
          }
          nextMessages[chatId] = updatedMessages
        }

        const updatedMessages = [...(nextMessages[chatId] ?? existingMessages)]
        updatedMessages[updatedMessages.length - 1] = {
          ...lastMessage,
          content: (lastMessage as Message).content + token,
          isStreaming: true,
        }
        if (nextMessages === state.messages) {
          nextMessages = { ...state.messages }
        }
        nextMessages[chatId] = updatedMessages
      }

      return nextMessages === state.messages ? state : { messages: nextMessages }
    })
  }

  const scheduleStreamTokenFlush = () => {
    if (typeof window === 'undefined' || pushFlushTimers.streamToken !== null) return
    pushFlushTimers.streamToken = window.setTimeout(flushPendingStreamTokens, STREAM_TOKEN_FLUSH_DELAY_MS)
  }

  // Desktop state arrives via uamPush after this pull too.
  // Native stamps statePatch at revision + 1 without bumping on getInitialState, and the
  // reply and pushes travel separate IPC paths, so a diff-only patch can overtake the
  // snapshot. Until a full state hydrates, re-pull a stale snapshot (#622).
  let bootstrapHydrated = false
  // Resync waits for hydration, so a state push rejected before it is remembered here: the highest rejected revision,
  // Infinity when a rejection's revision is unknown, -1 for none. Hydration re-pulls unless its snapshot covers it.
  let rejectedStateRevisionBeforeHydration = -1
  let resyncAfterHydration: ((reason: string) => void) | null = null
  let bootstrapRetryTimer: ReturnType<typeof setTimeout> | null = null
  // A newer store instance (module reload) owns window.uamPush; this one must stop re-pulling.
  let ownedUamPush: unknown = null
  const failBootstrap = (bootstrapStateError: string) => {
    if (!bootstrapHydrated) set({ bootstrapStateError, bootstrapStateLoading: false, bootstrapPending: false })
  }
  // A stale reply newer than the previous stale one resets the backoff step, but every chain is
  // capped at BOOTSTRAP_STATE_MAX_PULLS so a steady patch stream cannot re-serialise forever.
  let bootstrapPulls = 0
  const pullInitialState = (attempt = 0, lastStaleRevision = -1) => {
    bootstrapRetryTimer = null
    bootstrapPulls += 1
    sendToCEF<CppAppState>({ action: 'getInitialState', payload: { summaryOnly: true } }).then((resp) => {
      // A reloaded or new desktop window still shows phone requests waiting for confirmation.
      const confirmations = MOBILE_COMPANION_ENABLED && resp.ok && isRecord(resp.data) && resp.data.companionConfirmations !== undefined
        ? parseUamPushPayload({ type: 'companionConfirmations', items: resp.data.companionConfirmations }) : null
      if (confirmations?.ok) window.dispatchEvent(new CustomEvent('uam-companion-confirmations', { detail: confirmations.message }))
      // resp.data is the raw CppAppState object. Sanitize before deserializing.
      const sanitized = resp.ok ? sanitizeCppAppState(resp.data) : null
      if (!sanitized) {
        failBootstrap(resp.ok ? 'The backend returned an invalid startup state.' : (resp.error || 'The backend did not return the startup state.'))
        return
      }
      const current = get()
      const nextRevision = cppStateRevision(sanitized)
      // The bootstrap pull is a one-shot authoritative full state. Apply it when
      // its revision is >= the store's: a same-revision full state is complete
      // and idempotent, so it must win over a partial statePatch that already
      // advanced the revision (the stale-UI-after-abnormal-exit race, #622).
      // Only skip when the pull is strictly older than what was applied.
      if (nextRevision >= current.lastAppliedStateRevision) {
        const deserialized = deserializeState(sanitized, {
          sessions: current.sessions,
          folders: current.folders,
          resourceCollections: current.resourceCollections,
          messages: current.messages,
          historyStartIndexBySessionId: current.historyStartIndexBySessionId,
          chatSearchNavigation: current.chatSearchNavigation,
          providers: current.providers,
          activeSessionId: current.activeSessionId,
          cliTranscriptBySessionId: current.cliTranscriptBySessionId,
          cliBindingBySessionId: current.cliBindingBySessionId,
          acpBindingBySessionId: current.acpBindingBySessionId,
          providerModelCatalogs: current.providerModelCatalogs,
          cliDebugState: current.cliDebugState,
          memoryEnabledDefault: current.memoryEnabledDefault,
          memoryLevelDefault: current.memoryLevelDefault,
          memoryIdleDelaySeconds: current.memoryIdleDelaySeconds,
          memoryRecallBudgetBytes: current.memoryRecallBudgetBytes,
          goalMaxLoopIterations: current.goalMaxLoopIterations,
          goalTokenBudget: current.goalTokenBudget,
          acpSetupInactivityTimeoutSeconds: current.acpSetupInactivityTimeoutSeconds,
          activeTurnInactivityTimeoutSeconds: current.activeTurnInactivityTimeoutSeconds,
          toolCallTimeoutSeconds: current.toolCallTimeoutSeconds,
          streamLoopRepeatLimit: current.streamLoopRepeatLimit,
          acpTurnOutputLimitMiB: current.acpTurnOutputLimitMiB,
          appVersion: current.appVersion,
          runnerProtocolVersion: current.runnerProtocolVersion,
          showProviderIconsInSidebar: current.showProviderIconsInSidebar,
          showWorktreePathInSidebar: current.showWorktreePathInSidebar,
          sidebarPinnedChatOrder: current.sidebarPinnedChatOrder,
          sidebarActiveChatOrder: current.sidebarActiveChatOrder,
          steerActiveTurnOnSend: current.steerActiveTurnOnSend,
          permissionCommandRules: current.permissionCommandRules,
          permissionAiReviewEnabled: current.permissionAiReviewEnabled,
        gitEnabled: current.gitEnabled,
        svnEnabled: current.svnEnabled,
          updateChecksEnabled: current.updateChecksEnabled,
          automaticProviderUpdates: current.automaticProviderUpdates,
          updateLastCheckedAt: current.updateLastCheckedAt,
          dismissedUpdateVersions: current.dismissedUpdateVersions,
          memoryLastStatus: current.memoryLastStatus,
          memoryWorkerBindings: current.memoryWorkerBindings,
          permissionReviewerProviderId: current.permissionReviewerProviderId,
          permissionReviewerModelId: current.permissionReviewerModelId,
          memoryActivity: current.memoryActivity,
          cliVersionManager: current.cliVersionManager,
          markdownStoreDirectory: current.markdownStoreDirectory,
          defaultNewChatProviderId: current.defaultNewChatProviderId,
          providerChatDefaults: current.providerChatDefaults,
          voiceInputMode: current.voiceInputMode,
          voiceInputServerBaseUrl: current.voiceInputServerBaseUrl,
          voiceInputServerEndpoint: current.voiceInputServerEndpoint,
          voiceInputServerModel: current.voiceInputServerModel,
          voiceInputApiKeyEnv: current.voiceInputApiKeyEnv,
          voiceInputCapabilities: current.voiceInputCapabilities,
          providerAvailability: current.providerAvailability,
          gitAutoWorktree: current.gitAutoWorktree,
          gitSnapshotSvn: current.gitSnapshotSvn,
          gitSnapshotPlainFolders: current.gitSnapshotPlainFolders,
          gitRollbackUndoCommits: current.gitRollbackUndoCommits,
          gitDefaultBaseBranch: current.gitDefaultBaseBranch,
          gitPullBeforeChat: current.gitPullBeforeChat,
          svnUpdateBeforeChat: current.svnUpdateBeforeChat,
          svnRepositoryLayouts: current.svnRepositoryLayouts,
          svnGitMirrorWorkspaces: current.svnGitMirrorWorkspaces,
          gitPortMethod: current.gitPortMethod,
          worktreeCleanupEnabled: current.worktreeCleanupEnabled,
          worktreeRetentionDays: current.worktreeRetentionDays,
          backupLogRetentionDays: current.backupLogRetentionDays,
          httpCacheClearIntervalDays: current.httpCacheClearIntervalDays,
          worktreeCleanup: current.worktreeCleanup,
          fileExplorerApplication: current.fileExplorerApplication,
          windowsPowerShell: current.windowsPowerShell,
        defaultEditorPresetId: current.defaultEditorPresetId,
          editorFileAssociations: current.editorFileAssociations,
          centralProviderConfiguration: current.centralProviderConfiguration,
          mcpServers: current.mcpServers,
          ...(SSH_ENABLED ? { executionRouting: current.executionRouting } : {}),
          executionHosts: current.executionHosts,
          favoriteUamAgentIds: current.favoriteUamAgentIds,
          nativeImportExcludedTitlePrefixes: current.nativeImportExcludedTitlePrefixes,
          nativeImportExcludedDirectories: current.nativeImportExcludedDirectories,
          nativeImportStartupMaxAgeDays: current.nativeImportStartupMaxAgeDays,
          uamAgentCycleShortcut: current.uamAgentCycleShortcut,
          computerUseEnabled: current.computerUseEnabled,
          computerUseAllowlistEnabled: current.computerUseAllowlistEnabled,
          computerUseAllowedApplications: current.computerUseAllowedApplications,
          branchSwitching: current.branchSwitching,
          branchSwitchSystems: current.branchSwitchSystems,
          hostScopedSettings: current.hostScopedSettings,
          hostScopedSettingsValues: current.hostScopedSettingsValues,
          uamAgentsBySessionId: current.uamAgentsBySessionId,
          shellActions: current.shellActions,
          computePools: current.computePools,
          computePoolUsage: current.computePoolUsage,
          hostAdmission: current.hostAdmission,
          hostAdmissionUsage: current.hostAdmissionUsage,
          executionHostLoad: current.executionHostLoad,
          prWatches: current.prWatches,
          timerNotices: current.timerNotices,
          shellActionNotification: current.shellActionNotification,
          statusLine: current.statusLine,
        })
        set({ ...current.reconcileMemorySettingsProjection(deserialized, sanitized.settings), ...historyReadMapsForChats(current, sanitized.chats, deserialized.historyStartIndexBySessionId), bootstrapStateError: '', bootstrapStateLoading: false, bootstrapPending: false })
        // Only after the state applied: a throw above must still reach failBootstrap.
        bootstrapHydrated = true
        // Native writes "[UI startup]" console lines to the diagnostic log; the packaged smoke tests wait for this one.
        console.info('[UI startup] Initial state loaded through the native bridge.')
        if (bootstrapRetryTimer !== null) clearTimeout(bootstrapRetryTimer)
        bootstrapRetryTimer = null
        // A snapshot at revision R holds every patch up to R; a rejected newer one is only restored by another pull.
        if (rejectedStateRevisionBeforeHydration > nextRevision) resyncAfterHydration?.('state push rejected before startup state loaded')
        rejectedStateRevisionBeforeHydration = -1
        // Sync theme to DOM
        if (deserialized.theme) {
          persistTheme(deserialized.theme, get().customThemes)
        }
      } else {
        if (
          (sanitized.appVersion && sanitized.appVersion !== current.appVersion) ||
          (sanitized.runnerProtocolVersion && sanitized.runnerProtocolVersion !== current.runnerProtocolVersion)
        ) {
          // A state patch can overtake bootstrap; its revision must win, but it lacks runtime metadata.
          set({
            appVersion: sanitized.appVersion || current.appVersion,
            runnerProtocolVersion: sanitized.runnerProtocolVersion || current.runnerProtocolVersion,
          })
        }
        // Never apply an older snapshot over newer patch data; ask for a fresh one.
        if (bootstrapHydrated) return
        const nextAttempt = nextRevision > lastStaleRevision ? 0 : attempt + 1
        if (nextAttempt < BOOTSTRAP_STATE_BACKOFF_MS.length && bootstrapPulls < BOOTSTRAP_STATE_MAX_PULLS) {
          bootstrapRetryTimer = setTimeout(() => { if (window.uamPush === ownedUamPush) pullInitialState(nextAttempt, nextRevision) }, BOOTSTRAP_STATE_BACKOFF_MS[nextAttempt])
        } else {
          failBootstrap('Startup state stayed behind live updates, so collections, workspaces and provider details may be incomplete.')
        }
      }
    }).catch((error: unknown) => failBootstrap(`Startup state could not be applied: ${error instanceof Error ? error.message : String(error)}`))
  }
  if (isCefContext()) pullInitialState()

  // Register window.uamPush SYNCHRONOUSLY at module load time (before React mounts)
  // so that C++'s OnLoadEnd push is never missed.  Using getState() avoids stale closures.
  if (isCefContext() && typeof window !== 'undefined') {
    // Full state only hydrates the selected transcript. Keep buffered
    // background deltas unless this update contains that chat's messages.
    const pruneStreamTokensForFullState = (data: CppAppState) => {
      for (const chatId of pendingStreamTokensByChatId.keys()) {
        const chat = data.chats.find((candidate) => candidate.id === chatId)
        if (!chat || Array.isArray(chat.messages)) {
          pendingStreamTokensByChatId.delete(chatId)
        }
      }
    }
    const applyFullState = (data: CppAppState) => {
      pruneStreamTokensForFullState(data)
      get().loadFromCef(data)
    }
    // Buffered side effects of a patch, separate from its pure projection so a resync can replay it.
    const discardBuffersForPatch = (patch: CppStatePatch) => {
      // A patch that replaces a chat's messages carries the streamed text
      // authoritatively; buffered deltas for those chats must not be
      // re-applied on top.
      if (patch && typeof patch === 'object' && patch.messagesByChatId && typeof patch.messagesByChatId === 'object') {
        for (const chatId of Object.keys(patch.messagesByChatId)) {
          pendingStreamTokensByChatId.delete(chatId)
        }
      }
      discardPendingPushesForChats(patch.removedChatIds ?? [])
    }

    // Compare the visible chat before and after a state change and reload its transcript when the change requires it.
    const reloadActiveTranscriptIfChanged = (current: AppState, activeTranscriptPatched: boolean) => {
      const activeChatId = current.activeSessionId
      const activeBindingBefore = activeChatId ? current.acpBindingBySessionId[activeChatId] : undefined
      const activeBindingAfter = activeChatId ? get().acpBindingBySessionId[activeChatId] : undefined
      const completedActiveTurn = Boolean(activeBindingBefore?.processing && !activeBindingAfter?.processing)
      const advancedContinuousTurn = Boolean(
        activeBindingBefore?.processing &&
        activeBindingAfter?.processing &&
        (activeBindingAfter.turnSerial ?? 0) > (activeBindingBefore.turnSerial ?? 0)
      )
      const appendedTurnMessages = Boolean(
        activeBindingBefore?.processing && activeBindingAfter?.processing &&
        (get().sessions.find((session) => session.id === activeChatId)?.messageCount ?? 0) >
          (current.sessions.find((session) => session.id === activeChatId)?.messageCount ?? 0)
      )
      const activeSessionBefore = current.sessions.find((session) => session.id === activeChatId)
      const activeSessionAfter = get().sessions.find((session) => session.id === activeChatId)
      // External history imports publish summaries. Refresh an already loaded idle
      // transcript when its count or content digest changes, just as turn completion does.
      const refreshedIdleHistory = Boolean(
        activeChatId && current.messages[activeChatId] !== undefined &&
        activeSessionBefore && activeSessionAfter &&
        !activeBindingBefore?.processing && !activeBindingAfter?.processing &&
        !current.cliBindingBySessionId[activeChatId]?.processing &&
        !get().cliBindingBySessionId[activeChatId]?.processing &&
        !current.messages[activeChatId].some((message) => message.isStreaming) &&
        !activeTranscriptPatched &&
        ((activeSessionBefore.messageCount ?? 0) !== (activeSessionAfter.messageCount ?? 0) ||
          (activeSessionBefore.messagesDigest ?? '') !== (activeSessionAfter.messagesDigest ?? ''))
      )
      const newlyHeldOutboxMismatch = Boolean(activeChatId && activeBindingAfter?.queueHeld &&
        activeBindingAfter.queuedPrompts?.length &&
        (!activeBindingBefore?.queueHeld || !queuedPromptsEquivalent(activeBindingBefore.queuedPrompts, activeBindingAfter.queuedPrompts)) &&
        Number.isSafeInteger(activeSessionAfter?.messageCount) && activeSessionAfter?.messagesDigest &&
        (get().historyStartIndexBySessionId[activeChatId] ?? 0) + (get().messages[activeChatId]?.length ?? 0) > activeSessionAfter!.messageCount!)
      if (
        activeChatId &&
        activeChatId === get().activeSessionId &&
        (completedActiveTurn || advancedContinuousTurn || appendedTurnMessages || refreshedIdleHistory || newlyHeldOutboxMismatch)
      ) {
        get().loadSessionMessages(activeChatId, true)
      }
    }

    // Native never resends a diff it has already built, so a lost, rejected or failed patch is
    // repaired by pulling one full state. This relies on two native facts: every published diff is
    // stamped exactly last + 1 (a corrective patch is just another diff), and a snapshot at revision
    // R contains every patch up to R because both are produced on the CEF UI thread.
    // Patches keep applying live while the pull is in flight, so approvals and turn state never wait
    // for it; copies are kept. A snapshot at or above the store's revision makes those copies moot.
    // A snapshot behind it (its reply overtaken by later patches) is applied and the newer copies are
    // replayed in order on top within the same task, unless a full stateUpdate already moved past it
    // or the copies cannot rebuild the store's revision exactly, when it is dropped and pulled again.
    let stateResyncTimer: ReturnType<typeof setTimeout> | null = null
    let stateResyncDeadline: ReturnType<typeof setTimeout> | null = null
    let stateResyncInFlight = false
    let stateResyncGeneration = 0
    let stateResyncFailures = 0
    // A gap is known and no snapshot has closed it yet.
    let stateResyncOutstanding = false
    // A push was lost during the pull, so the snapshot may predate it.
    let stateResyncAgain = false
    let stateResyncReason = ''
    let stateResyncSpacingMs = STATE_RESYNC_MIN_SPACING_MS
    let lastStateResyncAt = Number.NEGATIVE_INFINITY
    let lastStateGapAt = Number.NEGATIVE_INFINITY
    let patchesDuringResync: CppStatePatch[] = []
    let patchesDuringResyncOverflowed = false
    let fullStateRevisionDuringResync = -1

    const requestStateResync = (reason: string) => {
      // Bootstrap owns the first pull.
      if (!bootstrapHydrated || window.uamPush !== ownedUamPush) return
      const now = Date.now()
      if (now - lastStateGapAt >= STATE_RESYNC_QUIET_RESET_MS) stateResyncSpacingMs = STATE_RESYNC_MIN_SPACING_MS
      lastStateGapAt = now
      stateResyncOutstanding = true
      if (!stateResyncReason) stateResyncReason = reason
      if (stateResyncInFlight) {
        stateResyncAgain = true
        return
      }
      if (stateResyncTimer !== null) return
      const delay = Math.max(STATE_RESYNC_COALESCE_MS, lastStateResyncAt + stateResyncSpacingMs - now)
      stateResyncTimer = setTimeout(pullStateResync, delay)
    }
    resyncAfterHydration = requestStateResync

    const settleStateResync = (generation: number, snapshot: CppAppState | null) => {
      if (generation !== stateResyncGeneration || !stateResyncInFlight) return
      if (stateResyncDeadline !== null) clearTimeout(stateResyncDeadline)
      stateResyncDeadline = null
      stateResyncInFlight = false
      const copies = patchesDuringResync
      const overflowed = patchesDuringResyncOverflowed
      const newerFullState = fullStateRevisionDuringResync
      patchesDuringResync = []
      patchesDuringResyncOverflowed = false
      fullStateRevisionDuringResync = -1
      let settled = false
      if (snapshot) {
        try {
          const before = get()
          const snapshotRevision = cppStateRevision(snapshot)
          const storeRevision = before.lastAppliedStateRevision
          // Copies above `base` rebuild the store exactly when they run base + 1 .. storeRevision without a hole.
          const copiesAbove = (base: number) => copies.filter((patch) => cppPatchRevision(patch) > base)
          const rebuilds = (base: number) => {
            const above = copiesAbove(base)
            return !overflowed && above.length === storeRevision - base &&
              above.every((patch, index) => cppPatchRevision(patch) === base + index + 1)
          }
          if (snapshotRevision >= storeRevision || (newerFullState <= snapshotRevision && rebuilds(snapshotRevision))) {
            // Keep this window's selection, including a deliberate none: a click whose selectSession is still
            // unacknowledged must not jump back to the native choice.
            const localSelection = before.activeSessionId
            const keepSelection = localSelection === null || snapshot.chats.some((chat) => chat.id === localSelection)
            // Snapshot and replay are composed off-store and published once, so subscribers never see the
            // snapshot's older revision between them.
            const replayed = copiesAbove(snapshotRevision)
            let working = { ...before, ...fullStateProjection(keepSelection ? { ...snapshot, selectedChatId: localSelection } : snapshot, before) } as AppState
            for (const patch of replayed) {
              const next = applyStatePatch(patch, working)
              if (next) working = { ...working, ...working.reconcileMemorySettingsProjection(next, patch.settings) }
            }
            // Buffers change only once the compose succeeded, so a throw above drops nothing.
            pruneStreamTokensForFullState(snapshot)
            for (const patch of replayed) discardBuffersForPatch(patch)
            set(working)
            if (working.theme) persistTheme(working.theme, get().customThemes)
            reloadActiveTranscriptIfChanged(before, false)
            settled = true
          } else if (newerFullState > snapshotRevision && rebuilds(newerFullState)) {
            // A newer full state arrived during the pull and, with the copies after it, already holds what the gap lost.
            settled = true
          }
        } catch (error) {
          console.error('[uamPush] State resync could not be applied:', error)
        }
      }
      if (settled) {
        stateResyncOutstanding = false
        stateResyncFailures = 0
        stateResyncReason = ''
        if (stateResyncAgain) requestStateResync('state push lost during resync')
      } else {
        stateResyncFailures += 1
        // After the last failure the gap stays outstanding; the next patch retries at the current spacing.
        if (stateResyncFailures < STATE_RESYNC_MAX_FAILURES) requestStateResync('retry after failed resync')
      }
    }

    const pullStateResync = () => {
      stateResyncTimer = null
      if (window.uamPush !== ownedUamPush) return
      lastStateResyncAt = Date.now()
      console.warn(`[uamPush] Pulling full state to repair a lost update (${stateResyncReason || 'gap'}); next pull no sooner than ${stateResyncSpacingMs} ms later.`)
      stateResyncReason = ''
      stateResyncSpacingMs = Math.min(STATE_RESYNC_MAX_SPACING_MS, stateResyncSpacingMs * 2)
      stateResyncInFlight = true
      stateResyncAgain = false
      const generation = ++stateResyncGeneration
      // A reply that never arrives counts as a failure; a late one is ignored.
      stateResyncDeadline = setTimeout(() => settleStateResync(generation, null), STATE_RESYNC_DEADLINE_MS)
      sendToCEF<CppAppState>({ action: 'getInitialState', payload: { summaryOnly: true } })
        .then((resp) => settleStateResync(generation, resp.ok ? sanitizeCppAppState(resp.data) : null))
        .catch(() => settleStateResync(generation, null))
    }

    const applyLivePatch = (patch: CppStatePatch) => {
      const revision = cppPatchRevision(patch)
      const lastRevision = get().lastAppliedStateRevision
      if (!isNewerStateRevision(revision, lastRevision)) return
      // The patch is still applied: its fields are current, the resync only restores what it lost.
      // While a pull is in flight its copies are judged against the snapshot when it settles instead.
      if (!stateResyncInFlight) {
        if (revision !== lastRevision + 1) requestStateResync(`revision ${revision} after ${lastRevision}`)
        else if (stateResyncOutstanding) requestStateResync('retry after failed resync')
      }
      discardBuffersForPatch(patch)
      const current = get()
      const next = applyStatePatch(patch, current)
      if (next) {
        set(current.reconcileMemorySettingsProjection(next, patch.settings))
        if (next.theme) {
          persistTheme(next.theme, get().customThemes)
        }
        reloadActiveTranscriptIfChanged(current, Boolean(current.activeSessionId && patch.messagesByChatId?.[current.activeSessionId]))
      }
    }

    const handlePush = (payload: unknown) => {
      const parsed = parseUamPushPayload(payload)
      if (!parsed.ok) {
        set((state) => ({
          pushChannelStatus: parsed.status,
          pushChannelError: parsed.error,
          lastPushAtMs: state.lastPushAtMs,
        }))
        // One short line: native writes console arguments to its log, where the payload was only [object Object].
        const beforeHydration = Boolean(parsed.mayHaveCarriedState) && !bootstrapHydrated
        const detail = [
          parsed.stateRevision === undefined ? '' : `revision ${parsed.stateRevision}`,
          parsed.missingModelCatalogId ? `missing model catalogue ${parsed.missingModelCatalogId}` : '',
          beforeHydration ? 'before startup state loaded' : '',
        ].filter(Boolean).join(', ')
        console.error(`[uamPush] Rejected payload${detail ? ` (${detail})` : ''}: ${parsed.error}`)
        if (beforeHydration) {
          rejectedStateRevisionBeforeHydration = Math.max(rejectedStateRevisionBeforeHydration, parsed.stateRevision ?? Number.POSITIVE_INFINITY)
        }
        if (parsed.mayHaveCarriedState) requestStateResync('rejected state push')
        return
      }

      const now = Date.now()
      const currentPushState = get()
      if (
        currentPushState.pushChannelStatus !== 'connected' ||
        currentPushState.pushChannelError !== '' ||
        currentPushState.lastPushAtMs === null ||
        now - lastPushStatusUpdateAtMs >= 1000
      ) {
        lastPushStatusUpdateAtMs = now
        set({
          pushChannelStatus: 'connected',
          pushChannelError: '',
          lastPushAtMs: now,
        })
      }

      const store = get()
      const msg = parsed.message
      // Outside the switch so builds without phone access drop the branch and its names.
      if (MOBILE_COMPANION_ENABLED && msg.type === 'companionConfirmations') {
        window.dispatchEvent(new CustomEvent('uam-companion-confirmations', { detail: msg }))
        return
      }

      switch (msg.type) {
        case 'stateUpdate':
          if (!isNewerStateRevision(cppStateRevision(msg.data), store.lastAppliedStateRevision)) break
          applyFullState(msg.data)
          // Pushed full states share the patch channel, so a chat missing here is gone; drop its field copy.
          forgetRetainedChatFieldsExcept(msg.data.chats.map((chat) => chat.id))
          // Only a full state the store actually took can close the gap for the pull in flight.
          if (stateResyncInFlight && get().lastAppliedStateRevision === cppStateRevision(msg.data)) {
            fullStateRevisionDuringResync = Math.max(fullStateRevisionDuringResync, cppStateRevision(msg.data))
          }
          break
        case 'statePatch':
          if (stateResyncInFlight) {
            // A patch that left out a chat is not kept as a copy: one at or below the snapshot is covered by it (the
            // pull is what makes native drop its field copies), and one above it leaves a hole, so rebuilds() fails.
            if (!msg.data.skippedChats) {
              if (patchesDuringResync.length < STATE_RESYNC_MAX_HELD_PATCHES) patchesDuringResync.push(msg.data)
              else patchesDuringResyncOverflowed = true
            }
          } else if (msg.data.skippedChats && isNewerStateRevision(cppPatchRevision(msg.data), get().lastAppliedStateRevision)) {
            requestStateResync('patch built on a chat field copy this page lacks')
          }
          applyLivePatch(msg.data)
          break
        case 'cliOutput':
          {
            const decodedData = decodeCliChunk(msg.data)
            const sessionId = msg.sessionId ?? msg.sourceChatId ?? ''

            if (sessionId) {
              const currentBinding = get().cliBindingBySessionId[sessionId]
              const terminalId = msg.terminalId ?? currentBinding?.terminalId ?? ''
              if (!cliOutputMatchesBinding(currentBinding, terminalId, msg.startupTime)) break
              const boundChatId = msg.sourceChatId ?? currentBinding?.boundChatId ?? sessionId
              const existingPending = pendingCliTranscriptChunksBySessionId.get(sessionId)
              if (existingPending && existingPending.terminalId === terminalId && existingPending.startupTime === msg.startupTime) {
                existingPending.chunks.push(decodedData)
              } else {
                pendingCliTranscriptChunksBySessionId.set(sessionId, {
                  terminalId,
                  startupTime: msg.startupTime,
                  chunks: [decodedData],
                })
              }
              scheduleCliTranscriptFlush()
            }

            window.dispatchEvent(
              new CustomEvent('uam-cli-output', {
                detail: {
                  sessionId: msg.sessionId ?? '',
                  sourceChatId: msg.sourceChatId ?? '',
                  terminalId: msg.terminalId ?? '',
                  startupTime: msg.startupTime,
                  data: decodedData,
                },
              })
            )
          }
          break
        case 'streamToken':
          {
            const { chatId, token, messageIndex } = msg
            const session = get().sessions.find((s) => s.id === chatId)
            if (!session) break
            // Not buffered either: a history page arriving before the flush already holds this text and would show it twice.
            if (get().messages[chatId] === undefined && (session.messageCount ?? 0) > 0) break

            const pending = pendingStreamTokensByChatId.get(chatId)
            if (pending && pending.messageIndex !== messageIndex) {
              if (pushFlushTimers.streamToken !== null) window.clearTimeout(pushFlushTimers.streamToken)
              flushPendingStreamTokens()
            }
            pendingStreamTokensByChatId.set(chatId, { token: (pendingStreamTokensByChatId.get(chatId)?.token ?? '') + token, messageIndex })
            scheduleStreamTokenFlush()
          }
          break
        case 'streamDone':
          {
            const { chatId } = msg
            const session = get().sessions.find((s) => s.id === chatId)
            if (!session) break

            flushPendingStreamTokens()
            const existingMessages = get().messages[chatId] ?? []
            const lastMessage = existingMessages[existingMessages.length - 1]

            if (lastMessage && lastMessage.role === 'assistant' && lastMessage.isStreaming) {
              const binding = get().acpBindingBySessionId[chatId]
              // The native index counts the whole transcript; a loaded page starts at historyStartIndex.
              const currentAssistantIndex = (binding?.turnAssistantMessageIndex ?? -1) - (get().historyStartIndexBySessionId[chatId] ?? 0)
              const currentAssistant = currentAssistantIndex >= 0 ? existingMessages[currentAssistantIndex] : undefined
              const turnAssistantText = (binding?.turnEvents ?? []).reduce(
                (text, event) => event.type === 'assistant_text' ? text + event.text : text,
                ''
              )
              const duplicatePlaceholder = currentAssistantIndex === existingMessages.length - 2 &&
                currentAssistant?.role === 'assistant' &&
                (currentAssistant.content === lastMessage.content || turnAssistantText.length > 0)
              const updatedMessages = duplicatePlaceholder ? existingMessages.slice(0, -1) : [...existingMessages]
              if (duplicatePlaceholder) {
                updatedMessages[currentAssistantIndex] = {
                  ...currentAssistant,
                  content: mergeAssistantText(
                    currentAssistant.content,
                    turnAssistantText || lastMessage.content
                  ),
                  isStreaming: false,
                }
              } else {
                updatedMessages[updatedMessages.length - 1] = {
                  ...lastMessage,
                  isStreaming: false,
                }
              }
              set((state) => ({
                messages: {
                  ...state.messages,
                  [chatId]: updatedMessages,
                },
              }))
            }
            // Completion settles the final token mutation; hydrate durable structure afterwards.
            if (get().messages[chatId] !== undefined) void get().loadSessionMessages(chatId, true)
          }
          break
        case 'dictation':
          window.dispatchEvent(new CustomEvent('uam-dictation', { detail: msg }))
          break
        case 'attachmentProgress':
          window.dispatchEvent(new CustomEvent('uam-attachment-progress', { detail: msg }))
          break
      }
    }
    // A failing handler must not throw into native code; report it and let the next push recover the status.
    const dispatchPush = (payload: unknown) => {
      try {
        handlePush(payload)
      } catch (error) {
        set({ pushChannelStatus: 'invalid-message', pushChannelError: `Push handling failed: ${error instanceof Error ? error.message : String(error)}` })
        console.error('[uamPush] Handler failed:', error)
        requestStateResync('push handler failed')
      }
    }

    // Pushes held while the user types (#1025). Once one is held every later push queues behind it, so the
    // order native sent them in is kept; a drain applies them in one task, which React renders once.
    let lastTypedAtMs = Number.NEGATIVE_INFINITY
    let heldPushes: unknown[] = []
    let heldPushCapTimer: ReturnType<typeof setTimeout> | null = null
    let heldPushKeyTimer: ReturnType<typeof setTimeout> | null = null
    const drainHeldPushes = () => {
      if (heldPushCapTimer !== null) clearTimeout(heldPushCapTimer)
      if (heldPushKeyTimer !== null) clearTimeout(heldPushKeyTimer)
      heldPushCapTimer = null
      heldPushKeyTimer = null
      const batch = heldPushes
      heldPushes = []
      for (const payload of batch) dispatchPush(payload)
    }
    // Not right after the next frame: the work would then sit between the character's paint and anything that waits
    // for it, and a fast typist's following key would queue behind it.
    const drainHeldPushesAfterKeystroke = () => {
      if (heldPushes.length === 0) return
      if (heldPushKeyTimer !== null) clearTimeout(heldPushKeyTimer)
      heldPushKeyTimer = setTimeout(drainHeldPushes, TYPING_PATCH_DRAIN_AFTER_KEY_MS)
    }
    const isTextEntryTarget = (target: EventTarget | null) =>
      target instanceof HTMLTextAreaElement || target instanceof HTMLInputElement || (target instanceof HTMLElement && target.isContentEditable)
    // Only a plain character typed into a text field changes nothing but its own draft. Any other key or a pointer
    // press may act on the store (send, shortcuts, clicks), so held pushes are applied before it is handled.
    window.addEventListener('keydown', (event) => {
      if (event.key.length === 1 && !event.ctrlKey && !event.metaKey && !event.altKey && isTextEntryTarget(event.target)) {
        lastTypedAtMs = performance.now()
        drainHeldPushesAfterKeystroke()
      } else if (heldPushes.length > 0) {
        drainHeldPushes()
      }
    }, true)
    window.addEventListener('pointerdown', () => { if (heldPushes.length > 0) drainHeldPushes() }, true)

    ownedUamPush = window.uamPush = (payload: unknown) => {
      const typing = performance.now() - lastTypedAtMs < TYPING_PATCH_HOLD_WINDOW_MS
      if (heldPushes.length > 0 || (typing && isRecord(payload) && payload.type === 'statePatch')) {
        heldPushes.push(payload)
        if (heldPushCapTimer === null) heldPushCapTimer = setTimeout(drainHeldPushes, TYPING_PATCH_HOLD_MAX_MS)
        return
      }
      dispatchPush(payload)
    }
  }

  // Full state projected onto the current store; the caller decides when to apply it.
  const fullStateProjection = (sanitized: CppAppState, current: AppState): Partial<AppState> => {
    const deserialized = deserializeState(sanitized, {
      sessions: current.sessions,
      folders: current.folders,
      resourceCollections: current.resourceCollections,
      messages: current.messages,
      historyStartIndexBySessionId: current.historyStartIndexBySessionId,
      chatSearchNavigation: current.chatSearchNavigation,
      providers: current.providers,
      activeSessionId: current.activeSessionId,
      cliTranscriptBySessionId: current.cliTranscriptBySessionId,
      cliBindingBySessionId: current.cliBindingBySessionId,
      acpBindingBySessionId: current.acpBindingBySessionId,
      providerModelCatalogs: current.providerModelCatalogs,
      cliDebugState: current.cliDebugState,
      memoryEnabledDefault: current.memoryEnabledDefault,
      memoryLevelDefault: current.memoryLevelDefault,
      memoryIdleDelaySeconds: current.memoryIdleDelaySeconds,
      memoryRecallBudgetBytes: current.memoryRecallBudgetBytes,
      goalMaxLoopIterations: current.goalMaxLoopIterations,
      goalTokenBudget: current.goalTokenBudget,
      acpSetupInactivityTimeoutSeconds: current.acpSetupInactivityTimeoutSeconds,
      activeTurnInactivityTimeoutSeconds: current.activeTurnInactivityTimeoutSeconds,
      toolCallTimeoutSeconds: current.toolCallTimeoutSeconds,
      streamLoopRepeatLimit: current.streamLoopRepeatLimit,
      acpTurnOutputLimitMiB: current.acpTurnOutputLimitMiB,
      appVersion: current.appVersion,
      runnerProtocolVersion: current.runnerProtocolVersion,
      showProviderIconsInSidebar: current.showProviderIconsInSidebar,
      showWorktreePathInSidebar: current.showWorktreePathInSidebar,
      sidebarPinnedChatOrder: current.sidebarPinnedChatOrder,
      sidebarActiveChatOrder: current.sidebarActiveChatOrder,
      steerActiveTurnOnSend: current.steerActiveTurnOnSend,
      permissionCommandRules: current.permissionCommandRules,
      permissionAiReviewEnabled: current.permissionAiReviewEnabled,
      gitEnabled: current.gitEnabled,
      svnEnabled: current.svnEnabled,
      updateChecksEnabled: current.updateChecksEnabled,
          automaticProviderUpdates: current.automaticProviderUpdates,
      updateLastCheckedAt: current.updateLastCheckedAt,
      dismissedUpdateVersions: current.dismissedUpdateVersions,
      memoryLastStatus: current.memoryLastStatus,
      memoryWorkerBindings: current.memoryWorkerBindings,
      permissionReviewerProviderId: current.permissionReviewerProviderId,
      permissionReviewerModelId: current.permissionReviewerModelId,
      memoryActivity: current.memoryActivity,
      cliVersionManager: current.cliVersionManager,
      markdownStoreDirectory: current.markdownStoreDirectory,
      defaultNewChatProviderId: current.defaultNewChatProviderId,
      providerChatDefaults: current.providerChatDefaults,
      voiceInputMode: current.voiceInputMode,
      voiceInputServerBaseUrl: current.voiceInputServerBaseUrl,
      voiceInputServerEndpoint: current.voiceInputServerEndpoint,
      voiceInputServerModel: current.voiceInputServerModel,
      voiceInputApiKeyEnv: current.voiceInputApiKeyEnv,
      voiceInputCapabilities: current.voiceInputCapabilities,
      providerAvailability: current.providerAvailability,
      gitAutoWorktree: current.gitAutoWorktree,
      gitSnapshotSvn: current.gitSnapshotSvn,
      gitSnapshotPlainFolders: current.gitSnapshotPlainFolders,
      gitRollbackUndoCommits: current.gitRollbackUndoCommits,
      gitDefaultBaseBranch: current.gitDefaultBaseBranch,
      gitPullBeforeChat: current.gitPullBeforeChat,
      svnUpdateBeforeChat: current.svnUpdateBeforeChat,
      svnRepositoryLayouts: current.svnRepositoryLayouts,
      svnGitMirrorWorkspaces: current.svnGitMirrorWorkspaces,
      gitPortMethod: current.gitPortMethod,
      worktreeCleanupEnabled: current.worktreeCleanupEnabled,
      worktreeRetentionDays: current.worktreeRetentionDays,
      backupLogRetentionDays: current.backupLogRetentionDays,
      httpCacheClearIntervalDays: current.httpCacheClearIntervalDays,
      worktreeCleanup: current.worktreeCleanup,
      fileExplorerApplication: current.fileExplorerApplication,
      windowsPowerShell: current.windowsPowerShell,
      defaultEditorPresetId: current.defaultEditorPresetId,
      editorFileAssociations: current.editorFileAssociations,
      centralProviderConfiguration: current.centralProviderConfiguration,
          mcpServers: current.mcpServers,
      ...(SSH_ENABLED ? { executionRouting: current.executionRouting } : {}),
      executionHosts: current.executionHosts,
      favoriteUamAgentIds: current.favoriteUamAgentIds,
      nativeImportExcludedTitlePrefixes: current.nativeImportExcludedTitlePrefixes,
      nativeImportExcludedDirectories: current.nativeImportExcludedDirectories,
      nativeImportStartupMaxAgeDays: current.nativeImportStartupMaxAgeDays,
      uamAgentCycleShortcut: current.uamAgentCycleShortcut,
      computerUseEnabled: current.computerUseEnabled,
      computerUseAllowlistEnabled: current.computerUseAllowlistEnabled,
      computerUseAllowedApplications: current.computerUseAllowedApplications,
      branchSwitching: current.branchSwitching,
      branchSwitchSystems: current.branchSwitchSystems,
      hostScopedSettings: current.hostScopedSettings,
      hostScopedSettingsValues: current.hostScopedSettingsValues,
      uamAgentsBySessionId: current.uamAgentsBySessionId,
      shellActions: current.shellActions,
      computePools: current.computePools,
      computePoolUsage: current.computePoolUsage,
      hostAdmission: current.hostAdmission,
      hostAdmissionUsage: current.hostAdmissionUsage,
      executionHostLoad: current.executionHostLoad,
      prWatches: current.prWatches,
      timerNotices: current.timerNotices,
      shellActionNotification: current.shellActionNotification,
      statusLine: current.statusLine,
    })
    return { ...current.reconcileMemorySettingsProjection(deserialized, sanitized.settings), ...historyReadMapsForChats(current, sanitized.chats, deserialized.historyStartIndexBySessionId) }
  }

  const inCef = isCefContext()

  return {
    bootstrapStateError: '',
    bootstrapStateLoading: false,
    bootstrapPending: inCef,
    retryBootstrapState: () => {
      if (bootstrapRetryTimer !== null) clearTimeout(bootstrapRetryTimer)
      // Keep the error (and its Notice) mounted while the retry runs so focus stays on Retry.
      set({ bootstrapStateLoading: true })
      bootstrapPulls = 0
      pullInitialState()
    },
    startupNativeImports: EMPTY_STARTUP_NATIVE_IMPORT_STATUS,
    startupNativeImportReviewSequence: 0,
    startupNativeImportFolderId: null,
    openStartupNativeImportReview: (folderId) => set((state) => ({ startupNativeImportReviewSequence: state.startupNativeImportReviewSequence + 1, startupNativeImportFolderId: folderId ?? null })),
    computerUseAllowlistEnabled: false,
    computerUseAllowedApplications: [],
    ...createSessionsSlice(set, get, inCef),
    // Builds without SSH carry no routing state or actions.
    ...(SSH_ENABLED ? createExecutionRoutingSlice(get) : {}),
    ...createFoldersSlice(set, get),
    ...createResourceCollectionsSlice(set, get),
    ...createGoalsSlice(set, get),
    ...createUiSlice(set, get, inCef),

    // ---- CEF bootstrap ----

    loadFromCef: (cppState) => {
      const sanitized = sanitizeCppAppState(cppState)
      if (!sanitized) return
      const current = get()
      if (!isNewerStateRevision(cppStateRevision(sanitized), current.lastAppliedStateRevision)) return
      const next = fullStateProjection(sanitized, current)
      set(next)
      if (next.theme) {
        persistTheme(next.theme, get().customThemes)
      }
    },
  }
})

// A warm chat over the cap that was processing becomes evictable through a later binding update.
useAppStore.subscribe((state) => state.evictWarmChats())
