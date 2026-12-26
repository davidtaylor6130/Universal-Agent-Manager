import type { StartupNativeImportStatus } from '../../types/startupNativeImports'
import type { ExecutionRoutingSettings } from '../../types/executionRouting'
import type { ExecutionHostLoad, RoutingWaitHost } from '../../types/hostLoad'
import type { CustomIcon } from '../../types/customIcon'
// C++ state serialisation types (mirrors state_serializer.cpp output) plus the
// frontend-facing binding/push types. Extracted from useAppStore.ts (MO-1); the
// store re-exports everything here so existing imports keep working.

import type { Attachment, MessageBlock, MessageToolCall } from '../../types/message'
import type { Goal } from '../../types/goal'
import type { StoredTheme } from '../../utils/themeStorage'
import type { ResourceCollection } from '../../types/resourceCollection'
import type { MemoryLevel } from '../../types/memory'
import type { PermissionCommandRule } from '../../types/permissionRules'

/** Which PowerShell hosts UAM's Windows terminal windows; auto prefers built-in Windows PowerShell 5.1. */
export type WindowsPowerShellPreference = 'auto' | 'windows-powershell' | 'pwsh'
import type { ComputerUseBackend, ComputerUseEffectiveBackend, ComputerUseState, ExecutionHost } from '../../types/session'

export type CliLifecycleState = 'disabled' | 'starting' | 'stopped' | 'idle' | 'busy' | 'shuttingDown' | 'unknown'
export type AcpLifecycleState =
  | 'stopped'
  | 'starting'
  | 'ready'
  | 'processing'
  | 'waitingPermission'
  | 'waitingUserInput'
  /** The Claude turn met its five-hour limit and continues after the reset. */
  | 'waiting_quota'
  | 'error'

export type AcpAttentionKind =
  | 'question'
  | 'plan'
  | 'memory'
  | 'permission'
  | 'command'
  | 'file'
  | 'error'
  | 'generic'

export interface CppMessage {
  /** Positive historical local OS-sink write fact only; absent/false is unknown, never retry authority. */
  inputWriteCompleted?: boolean
  inputDeliveryTracked?: boolean
  /** Inert per-input provenance; never admission/delivery/control proof. */
  nativeInputId?: string
  originRequestId?: string
  /** Output-only correlation; scoped native list alone supplies child authority. */
  managedOriginRunId?: string
  role: 'user' | 'assistant' | 'system'
  content: string
  providerId?: string
  modelId?: string
  thoughts?: string
  planSummary?: string
  planEntries?: AcpPlanEntry[]
  toolCalls?: AcpToolCall[]
  blocks?: MessageBlock[]
  markdownStoreFiles?: string[]
  attachments?: Attachment[]
  processingTimeMs?: number
	interrupted?: boolean
  stopReason?: string
	acpPromptNotSent?: boolean
	acpPromptDiscarded?: boolean
	prioritySteer?: boolean
	continuesTurn?: boolean
  checkpointSha?: string
  checkpointParentSha?: string
  createdAt: string
}

export interface ChatAttachmentInput {
  id: string
  name: string
  kind: 'file' | 'image' | 'directory'
  mimeType?: string
  size?: number
  path?: string
  dataBase64?: string
}

export interface NewChatWorktreeContext {
  sourceChatId: string
  expectedWorkspaceDirectory: string
  expectedExecutionHostId: string
}

/** The SVN working copy as a branch listing read it; native switching refuses it once anything has changed. */
export interface SvnBranchContext {
  directory: string
  url: string
  repository: string
  uuid: string
  revision: string
  parent: string
  repositoryRevision: string
}

export interface CreateSessionOptions extends Partial<NewChatWorktreeContext> {
  gitBaseBranch?: string
  /** SVN starting branch: the new chat's working copy is switched to `path` (from that listing) right after creation. */
  svnBranch?: { path: string; context: SvnBranchContext }
  /** The chat exists and its switch to `svnBranch` has started, so it can be stopped. */
  onSvnSwitch?: (chatId: string) => void
}

export interface CppChat {
  gitBaseBranch?: string | null
  routingMode?: 'explicit' | 'automatic'
  routingSourceFolderId?: string
  routingSourceDirectory?: string
  routingReservationPending?: boolean
  routingAssignedConnectionIdentity?: string
  routingAssignedProviderConfigurationIdentity?: string
  routingWaitReason?: string
  routingWaitHosts?: RoutingWaitHost[]
  routingUnresolvedReservation?: boolean

  id: string
  executionHostId?: string
  remoteRecoveryEnabled?: boolean
  remoteRecoveryState?: string
  customIcon?: CustomIcon
  title: string
  folderId: string
  pinned?: boolean
  providerId: string
  temporaryParentChatId?: string
  sideCleanupRequested?: boolean
  parentChatId?: string
  branchRootChatId?: string
  branchFromMessageIndex?: number
  branchMessageEdited?: boolean
  modelId?: string
  reviewerModelId?: string
  reasoningEffort?: string
  providerOptionChoices?: Record<string, string>
  serviceTier?: string
  serviceTierExplicit?: boolean
  approvalMode?: string
  uamAgentId?: string
  /** Custom ACP agent the chat chose; absent uses the first agent in Settings. */
  customAcpAgentId?: string
  uamControlEnabled?: boolean
  commandSafetyTier?: 'off' | 'acceptEdits' | 'aiReview' | 'yolo'
  computerUseEnabled?: boolean
  computerUseBackend?: ComputerUseBackend
  computerUseEffectiveBackend?: ComputerUseEffectiveBackend
  computerUseProviderAvailable?: boolean
  computerUseTargetKind?: 'window' | 'screen'
  computerUseTargetId?: string
  computerUseTargetTitle?: string
  computerUseTargetInputMode?: 'background' | 'foreground'
  computerUse?: ComputerUseState
  memoryEnabled?: boolean
  memoryLevel?: MemoryLevel
  memoryLevelInForce?: MemoryLevel
  smallModelMode?: boolean
  memoryLastProcessedMessageCount?: number
  memoryLastProcessedAt?: string
  workspaceDirectory?: string
  workspaceIsolationKind?: string
  workspaceSourceDirectory?: string
  workspaceBaseRef?: string
  workspaceBranchName?: string
  /** New branch chosen before the first message; created when that message is sent. */
  pendingGitBranch?: string
  workspaceWorktreeDirectory?: string
  importedReadOnly?: boolean
  createdAt: string
  updatedAt: string
  interactionAt?: string
  lastOpenedAt?: string
  attentionRevision?: string
  attentionSource?: string
  settledAt?: string
  snoozedUntilMs?: number
  messageCount?: number
  /** Display-only native lineage; never provider resume or control authority. */
  subagentParentChatId?: string
  subagentParentCreatedAt?: string
  /** Display-only chat_create provenance; never lineage, resume or control authority. */
  createdByChatId?: string
  /** Automation API origin and approval hold; the prompt is held until the user starts the chat. */
  automationTokenName?: string
  automationGitPermission?: string
  automationMaxIterations?: number
  automationPendingPrompt?: string
  managedSubagentCount?: number
  managedSubagentRevision?: number
  messagesDigest?: string
  messages?: CppMessage[]
  cliTerminal?: {
    terminalId?: string
    startupTime?: number
    frontendChatId?: string
    sourceChatId?: string
    idleCountdownStartsAtMs?: number
    idleShutdownAtMs?: number
    idleShutdownTimeoutSeconds?: number
    running: boolean
    lifecycleState?: CliLifecycleState | string
    turnState?: 'idle' | 'busy' | string
    processing?: boolean
    readySinceLastSelect?: boolean
    active?: boolean
    pendingSteer?: boolean
    lastError: string
    /** Host admission hold on this CLI View's launch. */
    hostAdmissionWait?: { message: string; runAnyway: boolean }
  }
  acpSession?: CppAcpSession
  activeGoalId?: string | null
  goals?: CppGoal[]
  goalMode?: boolean
}

/** The native goal record: the frontend Goal before its chat id is attached and its ISO timestamps become Dates. */
export type CppGoal = Omit<Goal, 'chatId' | 'createdAt' | 'updatedAt'> & {
  createdAt: string
  updatedAt: string
}

export interface GitWorktreeStatus {
  isGitRepository: boolean
  isSvnWorkspace: boolean
	managedRepository: boolean
  isolated: boolean
  sourceDirty: boolean
  worktreeDirty: boolean
  worktreeMissing: boolean
  sourceDirectory: string
  worktreeDirectory: string
  branchName: string
  baseRef: string
  warning: string
  error: string
}

export interface GitWorktreeResult {
  ok: boolean
  status?: GitWorktreeStatus
  message: string
  patchPath: string
}

export interface GitTurnCheckpointResult {
  message: string
  /** What rolling back changes, one "<added>\t<removed>\t<path>" row per file; a binary file has "-" for both. */
  diff: string
  checkpointSha: string
  parentSha: string
  /** Commits made during the turn, newest first, as "<short id> <subject>". */
  commits?: string[]
  /** How many there are; `commits` names at most the newest 50. */
  commitCount?: number
  /** Why those commits cannot be undone; empty when they can. */
  undoCommitsBlocked?: string
  /** What rolling back changes when those commits are kept; empty when the turn left nothing else. */
  diffKeepingCommits?: string
  /** False when only the changes the turn left uncommitted can be rolled back. */
  reachesTurnStart?: boolean
}

export type AcpToolCall = MessageToolCall

export interface AcpPlanEntry {
  content: string
  priority: string
  status: string
}

export interface AcpMode {
  id: string
  name: string
  description: string
}

export interface AcpCommand {
  name: string
  description: string
  inputHint: string
}

export interface AcpModel {
  id: string
  name: string
  description: string
  defaultReasoningEffort?: string
  supportedReasoningEfforts?: string[]
  additionalSpeedTiers?: string[]
  contextWindowTokens?: number | null
  maxOutputTokens?: number | null
}

/** Native observations preserve omitted versus explicitly nullable staged values. */
export type NativeOptionPresence<T> = { present: false } | { present: true; value: T }
export type NativeOptionStatus = 'unknown' | 'ready' | 'invalid' | 'unsupported'

export interface NativeModelOptionOwnership {
  chatId: string
  nativeSessionId: string
  executionHostId: string
  /** Public process token; never the adapter's private lifetime nonce. */
  lifetime: string
}

export interface CopilotAutoTierDescriptor {
  id: string
  displayName: string
  description: string
  type: string
  status: { enabled: boolean; reason?: string; message?: string }
}

export interface CopilotAutoRoutingProjection {
  ownership?: NativeModelOptionOwnership
  catalogStatus: NativeOptionStatus
  stateStatus: NativeOptionStatus
  eligibleTiers: NativeOptionPresence<CopilotAutoTierDescriptor[]>
  providerDefault: NativeOptionPresence<string>
  currentModel: NativeOptionPresence<string>
  effective: NativeOptionPresence<string>
  pending: NativeOptionPresence<string | null>
  activating: NativeOptionPresence<string | null>
  requestPending: boolean
  available: boolean
  disabledCode: string
  disabledReason: string
  lastAckStatus: '' | 'pending' | 'unchanged'
  lastError: string
}

export interface NativeModelOptions {
  autoRouting?: CopilotAutoRoutingProjection
}

export interface AcpConfigOptionChoice {
  value: string
  name: string
  description: string
}

export interface AcpConfigOption {
  id: string
  name: string
  description: string
  category: string
  currentValue: string
  options: AcpConfigOptionChoice[]
}

export type AcpTurnEvent =
  | { type: 'assistant_text'; text: string; toolCallId?: string; requestId?: string }
  | { type: 'context_compaction_summary'; text: string; toolCallId?: string; requestId?: string }
  | { type: 'thought'; text: string; toolCallId?: string; requestId?: string }
  /** The provider lost its own conversation, so this reply runs in a new one. `text` is the notice to show. */
  | { type: 'session_replaced'; text: string; toolCallId?: string; requestId?: string }
  | { type: 'context_compaction' | 'context_compaction_interrupted'; text: string; toolCallId?: string; requestId?: string; tokensBefore?: number; tokensAfter?: number }
  | { type: 'plan'; text?: string; toolCallId?: string; requestId?: string }
  | { type: 'html_view'; text: string; title: string; requestId: string; toolCallId?: string }
  | { type: 'tool_call'; toolCallId: string; text?: string; requestId?: string }
  | { type: 'permission_request'; requestId: string; toolCallId?: string; text?: string }
  | { type: 'user_input_request'; requestId: string; toolCallId?: string; text?: string }

export interface AcpPermissionOption {
  id: string
  name: string
  kind: string
}

export interface AcpPermissionArgument {
  name: string
  value: string
  /** The value is the JSON text of a list or group. */
  nested: boolean
}

export interface AcpPendingPermission {
  requestId: string
  toolCallId: string
  title: string
  kind: string
  status: string
  content: string
  safetyRisk?: 'allowed' | 'warn' | 'warn_high'
  safetyTier?: 'low' | 'medium' | 'high'
  safetyRequiresApproval?: boolean
  /** One-line reason a permission rule holds this request, such as a push waiting for approval. */
  ruleNotice?: string
  /** An MCP tool's request without its arguments, and those arguments as rows. `content` holds both as text. */
  summary?: string
  arguments?: AcpPermissionArgument[]
  options: AcpPermissionOption[]
}

export interface AcpUserInputOption {
  label: string
  description: string
}

export interface AcpUserInputQuestion {
  isMultiple?: boolean
  id: string
  header: string
  question: string
  isOther: boolean
  isSecret: boolean
  options: AcpUserInputOption[]
}

export interface AcpPendingUserInput {
  requestId: string
  itemId: string
  status: string
  attentionKind?: AcpAttentionKind
  questions: AcpUserInputQuestion[]
  /** UAM-control `secret_request`: the value is typed into the card and goes straight to native, never into this state. */
  secretRequest?: AcpSecretRequest
  /** UAM-control `svn_publish` card (#521): exactly the commits and SVN path Allow approves; the question text is the fallback. */
  svnPublish?: AcpSvnPublishCard
  /** An MCP server's form: the whole request may be declined instead of answered. */
  canDecline?: boolean
}

export interface AcpSvnPublishCard {
  svnPath: string
  commits: Array<{ commit: string; subject: string; files: string[] }>
}

export interface AcpSecretRequest {
  label: string
  reason: string
  placeholder: string
  /** Empty or an https sign-in page, opened in the system browser. */
  url: string
  /** Provider display name, e.g. "Codex". */
  provider: string
  /** Null: the chat runs on this computer. */
  host: { name: string; platform: string } | null
  /** This computer's platform, for the local wording: "macos" or "windows". */
  localPlatform: string
  /** The chat is in Plan mode: the user allows this one request before the field appears. */
  planOptIn: boolean
  /**
   * Saved secrets are scoped to this workspace, provider, agent and label. savedAt (epoch ms) and agent describe the saved
   * entry; legacySaved marks an entry from before scoping, which is never offered for use and can only be forgotten.
   */
  keychain: { available: boolean; saved: boolean; savedAt?: number; agent?: string; legacySaved?: boolean }
}

export type SecretSubmission = { value?: string; useSaved?: boolean; save?: boolean }

export type AcpUserInputAnswers = Record<string, string[]>

export interface AcpAgentInfo {
  name: string
  title: string
  version: string
}

export interface AcpQueuedPrompt {
  /** Inert per-input provenance; never admission/delivery/control proof. */
  nativeInputId?: string
  originRequestId?: string
  id?: string
  revision?: number
  prepared?: boolean
  existingUserMessageIndex?: number
  /** Native-validated current raw-row reference; not durable identity or delivery authority. */
  referencedMessageCreatedAt?: string
  retryAllowed?: boolean
  text: string
  uamAgentId: string
  markdownStoreFiles: string[]
  attachments: Attachment[]
  goalMode: boolean
  goalId: string
  computerUseMode?: boolean
  prioritySteer?: boolean
}

export interface AcpDiagnosticEntry {
  time: string
  event: string
  reason: string
  method: string
  requestId: string
  code: number | null
  message: string
  detail: string
  lifecycleState: string
}

export interface AcpTokenUsageBreakdown {
  inputTokens: number
  cachedInputTokens: number
  cacheWriteInputTokens: number
  outputTokens: number
  reasoningOutputTokens: number
  totalTokens: number
}

export interface AcpTokenUsage {
  updatedAt: number
  total: AcpTokenUsageBreakdown
  last: AcpTokenUsageBreakdown | null
  modelContextWindow: number | null
}

export interface AcpRateLimitWindow {
  usedPercent: number
  resetsAt: number | null
  windowDurationMinutes: number | null
}

export interface AcpCredits {
  hasCredits: boolean
  unlimited: boolean
  balance: string | null
}

export interface AcpSpendControlLimit {
  limit: string
  used: string
  remainingPercent: number
  resetsAt: number
}

export interface AcpRateLimits {
  updatedAt: number
  limitId: string
  limitName: string
  primary: AcpRateLimitWindow | null
  secondary: AcpRateLimitWindow | null
  credits: AcpCredits | null
  individualLimit: AcpSpendControlLimit | null
  spendControlReached: boolean | null
  planType: string
  rateLimitReachedType: string
}

export interface AcpContextUsage {
  updatedAt: number
  usedTokens: number
  windowTokens: number
}

export interface AcpProviderUsage {
  contextUsage?: AcpContextUsage | null
  tokenUsage: AcpTokenUsage | null
  rateLimits: AcpRateLimits | null
}

/** Advisory native projection; missing or malformed support is unavailable. */
export interface ManualCompactionAvailability {
  available: boolean
  providerId: string
  modelId: string
  nativeSessionId: string
}

/** The current lastError is a timeout stop: which limit expired and its value (0 when unknown). */
export interface AcpTimeoutStop {
  label: string
  seconds: number
  /** 'loop' when the stream watch stopped repeated output (#636); 'tool' when an open tool call outlasted the tool-call limit; absent for a turn timeout. */
  kind?: 'loop' | 'tool'
  /** Loop: the repeated stream (text, thought or tool call), its repeat count and a bounded example. */
  channel?: string
  count?: number
  example?: string
}

export interface CppAcpSession {
  lastStopReason?: string
  timeoutStop?: AcpTimeoutStop | null
  computePoolWait?: ComputePoolWait
  /** A remote stop has stayed unconfirmed long enough for the user to be offered Treat as stopped. */
  remoteStopForceAvailable?: boolean
  idleCountdownStartsAtMs?: number
  idleShutdownAtMs?: number
  idleShutdownTimeoutSeconds?: number

  sessionId?: string
  providerId?: string
	/** Exact UAM execution path: provider-native config/plugin or UAM prompt injection. */
	uamAgentExecutionCapability?: string
  protocolKind?: string
  threadId?: string
  running?: boolean
  processing?: boolean
  compacting?: boolean
  manualCompaction?: ManualCompactionAvailability
  backgroundTaskCount?: number
  readySinceLastSelect?: boolean
  attentionKind?: AcpAttentionKind | null
  lifecycleState?: AcpLifecycleState | string
  lastError?: string
  recentStderr?: string
  lastExitCode?: number | null
  diagnostics?: AcpDiagnosticEntry[]
  agentInfo?: Partial<AcpAgentInfo>
  toolCalls?: AcpToolCall[]
  planSummary?: string
  planEntries?: AcpPlanEntry[]
  availableCommands?: AcpCommand[]
  availableModes?: AcpMode[]
  currentModeId?: string
  availableModels?: AcpModel[]
  configOptions?: AcpConfigOption[]
  nativeModelOptions?: NativeModelOptions
  modelsLoading?: boolean
  modelRefreshError?: string
  currentModelId?: string
  turnEvents?: AcpTurnEvent[]
  turnUserMessageIndex?: number
  turnAssistantMessageIndex?: number
  turnSerial?: number
  queueHeld?: boolean
  providerSwitchOverride?: ProviderSwitchOverride
  unsentMessageIndices?: number[]
  editableUnsentMessageIndices?: number[]
  recoverableUnsentMessageIndices?: number[]
  queuedPrompts?: AcpQueuedPrompt[]
  pendingDirectPrompts?: AcpQueuedPrompt[]
  unsentDirectPrompts?: AcpQueuedPrompt[]
  waitIsStale?: boolean
  waitStaleReason?: string
  waitSeconds?: number
  /** Epoch seconds at which UAM continues after the provider's limit; only while it waits for one. */
  limitResetsAt?: number
  pendingPermission?: AcpPendingPermission | null
  pendingUserInput?: AcpPendingUserInput | null
  providerUsage?: AcpProviderUsage | null
}

export interface ProviderModelCatalog {
  providerId: string
  workspaceDirectory: string
	executionHostId: string
  availableModels: AcpModel[]
	configOptions?: AcpConfigOption[]
  currentModelId: string
  modelsLoading: boolean
  modelRefreshError: string
}

export interface CppCliDebugTerminal {
  terminalId: string
  frontendChatId: string
  sourceChatId: string
  attachedSessionId: string
  providerId: string
  nativeSessionId: string
  processId: string
  running: boolean
  uiAttached: boolean
  lifecycleState?: CliLifecycleState | string
  turnState: 'idle' | 'busy' | string
  inputReady: boolean
  generationInProgress: boolean
  lastUserInputAt: number
  lastAiOutputAt: number
  lastPolledAt: number
  lastError: string
}

export interface CppCliDebugState {
  selectedChatId: string | null
  terminalCount: number
  runningTerminalCount: number
  busyTerminalCount: number
  terminals: CppCliDebugTerminal[]
}

export interface CppFolder {
  customIcon?: CustomIcon
  id: string
  title: string
  directory: string
  collapsed: boolean
  executionHostId: string
  missing?: boolean
}

export interface CppProvider {
  id: string
  name: string
  shortName: string
  outputMode?: 'structured' | 'cli' | string
  supportsCli?: boolean
  supportsStructured?: boolean
  structuredProtocol?: string
  structuredPermissionControl?: 'uam' | 'provider'
  terminalPermissionControl?: 'provider'
  npmPackageName?: string
	nativeGoalCommand?: string
  supportsNativeSteering?: boolean
}

export interface MemoryWorkerBinding {
  workerProviderId: string
  workerModelId: string
}

export interface HostScopedSettingsValues {
  defaultNewChatProviderId: string
  providerChatDefaults: Record<string, ProviderChatDefaults>
  mcpServers: McpServerConfiguration[]
}

export interface ProviderChatDefaults {
  hiddenModelIds?: string[]
  hiddenProviderIds?: string[]
  modelId: string
  reviewerModelId?: string
  featurePreference?: 'uam' | 'provider'
  approvalMode: string
  commandSafetyTier: 'off' | 'acceptEdits' | 'aiReview' | 'yolo'
  memoryEnabled: boolean
  memoryLevel?: MemoryLevel
  smallModelMode?: boolean
  reasoningEffort: string
	serviceTier: string
}

export interface MemoryActivity {
  entryCount: number
  lastCreatedAt: string
  lastCreatedCount: number
  runningCount: number
  lastStatus: string
  lastWorkerChatId?: string
  lastWorkerProviderId?: string
  lastWorkerUpdatedAt?: string
  lastWorkerStatus?: string
  lastWorkerOutput?: string
  lastWorkerError?: string
  lastWorkerTimedOut?: boolean
  lastWorkerCanceled?: boolean
  lastWorkerHasExitCode?: boolean
  lastWorkerExitCode?: number
}

export interface CliVersionOption {
  version: string
  preferred: boolean
}

export interface CliVersionProviderState {
  canInstall?: boolean
  routingConnectionIdentity?: string
  routingProviderConfigurationIdentity?: string
  providerId: string
  blockingChatIds?: string[]
  executionHostId?: string
  executionHostName?: string
  installedVersion: string
  selectedVersion: string
  availableVersions: CliVersionOption[]
  preferredVersion: string
  verifiedVersion?: string
  verifiedAt?: string
  status: 'unknown' | 'checking' | 'installing' | 'verified' | 'untested' | 'untested-newer' | 'known-incompatible' | 'unavailable' | 'provider-managed'
  message: string
  checkError?: string
  running: boolean
  /** A version check, such as the one after an install, waits for its turn. */
  checkQueued?: boolean
  /** The CLI's own update command, offered only for a CLI npm does not list; empty when it has none. */
  ownUpdateCommand?: string
  /** unknown: not from npm, Homebrew or WinGet, or not identified yet. */
  installMethod?: 'npm' | 'homebrew-formula' | 'homebrew-cask' | 'winget' | 'unknown'
  lastInstallStatus?: 'none' | 'running' | 'awaiting-verification' | 'succeeded' | 'failed'
  /** Counts installs asked for; tells a repeated failure from the same one sent again. */
  installAttempt?: number
  lastCommand: string
  lastOutput: string
}

export interface CliVersionManager {
  providers: CliVersionProviderState[]
  remoteProviders?: CliVersionProviderState[]
}

export interface ComputePoolMember {
  providerId: string
  /** Empty covers every model of the provider. */
  modelId: string
}

export interface ComputePool {
  id: string
  name: string
  limit: number
  members: ComputePoolMember[]
}

export interface ComputePoolWait {
  poolName: string
  inUse: number
  limit: number
  /** Host admission hold: one plain line, for example "8 of 8 agents are running on host A. This one starts when one finishes.". Absent for a compute pool wait. */
  message?: string
  /** The hold may be skipped by the user (their own turn on a full or overloaded computer). */
  runAnyway?: boolean
}

/** Host admission limits; see docs/settings/compute-pools.md#host-limits. A local limit of 0 means processors minus two. */
export interface HostAdmissionSettings {
  localSlotLimit: number
  remoteSlotLimit: number
  backgroundBudget: number
  softCpuPercent: number
  softFreeMemoryPercent: number
  hardCpuPercent: number
  hardCpuSeconds: number
  hardFreeMemoryPercent: number
}

export type HostAdmissionHealth = 'ready' | 'degraded' | 'overloaded' | 'unreachable'

/** Live work per computer by class, keyed by host id. */
export type HostAdmissionUsage = Record<string, { label: string; interactive: number; agent: number; background: number; waiting: number; slotLimit: number; backgroundBudget: number; health: HostAdmissionHealth }>

/** Per pool; `hosts` splits the same counts by the computer each turn runs on. */
export type ComputePoolUsage = Record<string, { inUse: number; waiting: number; hosts?: Record<string, { inUse: number; waiting: number }> }>

/** One pull request linked to one chat. The native watch service owns it; the UI only displays and toggles it. */
export interface PullRequestWatch {
  chatId: string
  /** owner/name on github.com. */
  repository: string
  number: number
  url: string
  title: string
  state: 'open' | 'closed' | 'merged' | 'missing' | 'unknown'
  /** False for a link that is kept but no longer wakes the chat. */
  watching: boolean
  checksPassed: number
  checksFailed: number
  checksPending: number
  conflicting: boolean
  /** The last read failed; watching ends after eight in a row. */
  readFailing: boolean
  /** GitHub's rate limit paused reading. */
  paused: boolean
  /** Latest news of this app run; a new serial is reported once in the notifications panel. */
  notice?: { serial: number; message: string; tone: 'info' | 'success' | 'warning' }
}

/** A one-line message from the native timer service (scheduled follow-ups and automation schedules) for the notifications panel. */
export interface TimerNotice {
  serial: number
  /** Short panel title naming what happened, such as "Follow-up dropped". */
  title?: string
  message: string
  tone: 'info' | 'success' | 'warning'
  /** The chat it concerns, when there is one. */
  chatId?: string
}

export interface ShellAction {
  id: string
  label: string
  skillPath: string
  providerId: string
  modelId: string
  groupPath: string[]
  acceptsFiles: boolean
  acceptsFolders: boolean
  enabled: boolean
  openWorkspace: boolean
  /** Set when the saved entry failed validation: it stays disabled and read-only, and saving keeps it as saved. */
  invalidReason?: string
}

export interface ProviderAvailabilityOverride {
  providerId: string
  executionHostId: string
  enabled: boolean
}

export type ProviderAvailabilityRequest = ProviderAvailabilityOverride
export interface VoiceInputSettingsRequest {
  mode: VoiceInputMode
  serverBaseUrl?: string
  serverEndpoint?: string
  serverModel?: string
  apiKeyEnv?: string
}

export type VoiceInputMode = 'system' | 'local' | 'server'
export type VoiceInputCapabilities = Partial<Record<VoiceInputMode, { supported: boolean; reason: string }>>

export interface VoiceInputSettings {
  voiceInputMode?: VoiceInputMode
  voiceInputServerBaseUrl?: string
  voiceInputServerEndpoint?: string
  voiceInputServerModel?: string
  voiceInputApiKeyEnv?: string
  voiceInputCapabilities?: VoiceInputCapabilities
}

export interface VcsStorageSettings {
  gitAutoWorktree: boolean
  gitSnapshotSvn: boolean
  gitSnapshotPlainFolders: boolean
  /** Whether Roll back turn starts with "Also undo that commit" ticked. */
  gitRollbackUndoCommits: boolean
  gitDefaultBaseBranch: string
  gitPullBeforeChat: boolean
  svnUpdateBeforeChat: boolean
  /** Repositories that do not use trunk/branches/tags; display only. */
  svnRepositoryLayouts: SvnRepositoryLayout[]
  /** Local workspace directories whose chats work in Git and cross to SVN only through Pull and Publish. */
  svnGitMirrorWorkspaces: string[]
  /** The system followed in each SVN working copy that also has Git files; SVN through Git is in `svnGitMirrorWorkspaces` instead. */
  vcsWorkspaceChoices: VcsWorkspaceChoice[]
  gitPortMethod: 'patch' | 'merge' | 'squash'
  worktreeCleanupEnabled: boolean
  worktreeRetentionDays: number
  backupLogRetentionDays: number
  httpCacheClearIntervalDays: number
}
export interface VcsWorkspaceChoice { executionHostId: string; directory: string; vcsType: VcsType }
/** An unused worktree that holds work and stays until the person answers. `state` names exactly what was shown. */
export interface WorktreeCleanupQuestion {
  id: string
  state: string
  folder: string
  source: string
  branch: string
  /** The chat that works in it; empty when none does. */
  chatId: string
  changed: string[]
  changedCount: number
  ignored: string[]
  ignoredCount: number
  /** Commits that no other branch holds. */
  commits: number
  /** The branch lives in UAM's own snapshot of the folder. */
  snapshot: boolean
  /** More than one chat works in it, so it cannot be removed for one of them. */
  shared: boolean
  /** It holds submodules, which UAM cannot check completely. */
  submodules: boolean
  /** Changed files saved earlier, whose chat no longer exists. */
  savedCopy: boolean
  told: boolean
}
export interface SavedWorktree { folder: string; savedAt: string; fileCount: number; chatIds: string[] }
export interface WorktreeCleanup { questions: WorktreeCleanupQuestion[]; saved: SavedWorktree[] }
export type WorktreeCleanupAnswer = 'told' | 'keep' | 'remove' | 'saveChanges'
export type VcsSettingsRequest = { gitEnabled: boolean; svnEnabled: boolean } & Partial<Omit<VcsStorageSettings, 'backupLogRetentionDays' | 'httpCacheClearIntervalDays'>>
export type StorageSettingsRequest = Pick<VcsStorageSettings, 'backupLogRetentionDays' | 'httpCacheClearIntervalDays'>

export interface CppSettings extends VoiceInputSettings, Partial<VcsStorageSettings> {
  worktreeCleanup?: WorktreeCleanup
  providerAvailability?: ProviderAvailabilityOverride[]
  activeProviderId: string
  theme: StoredTheme
  showProviderIconsInSidebar?: boolean
  showWorktreePathInSidebar?: boolean
  sidebarPinnedChatOrder?: string[]
  sidebarActiveChatOrder?: string[]
  steerActiveTurnOnSend?: boolean
  gettingStartedPending?: boolean
  permissionCommandRules?: PermissionCommandRule[]
  permissionAiReviewEnabled?: boolean
  permissionAiReviewOutsideReads?: boolean
  gitEnabled?: boolean
  svnEnabled?: boolean
  memoryEnabledDefault: boolean
  memoryLevelDefault?: MemoryLevel
  memoryIdleDelaySeconds: number
  memoryRecallBudgetBytes: number
  goalMaxLoopIterations: number
  goalTokenBudget: number
  acpSetupInactivityTimeoutSeconds?: number
  activeTurnInactivityTimeoutSeconds?: number
  toolCallTimeoutSeconds?: number
  streamLoopRepeatLimit?: number
  computePools?: ComputePool[]
  hostAdmission?: HostAdmissionSettings
  acpTurnOutputLimitMiB?: number
  updateChecksEnabled: boolean
  automaticProviderUpdates: boolean
  updateLastCheckedAt: string
  dismissedUpdateVersions: Record<string, string>
  memoryLastStatus: string
  memoryWorkerBindings: Record<string, MemoryWorkerBinding>
  permissionReviewerProviderId?: string
  permissionReviewerModelId?: string
  defaultNewChatProviderId?: string
  providerChatDefaults?: Record<string, ProviderChatDefaults>
  markdownStoreDirectory?: string
  fileExplorerApplication?: string
  windowsPowerShell?: WindowsPowerShellPreference
  defaultEditorPresetId?: string
  editorFileAssociations?: EditorFileAssociation[]
  centralProviderConfiguration?: CentralProviderConfiguration
  mcpServers?: McpServerConfiguration[]
  executionRouting?: ExecutionRoutingSettings
  executionHosts?: ExecutionHost[]
  favoriteUamAgentIds?: string[]
  nativeImportExcludedTitlePrefixes?: string[]
  nativeImportExcludedDirectories?: string[]
  /** Startup import leaves out sessions with no activity in this many days (0 = no limit). */
  nativeImportStartupMaxAgeDays?: number
  uamAgentCycleShortcut?: UamAgentCycleShortcut
  /** Saved global Computer Use consent. Unknown when absent; does not grant a target. */
  computerUseGloballyEnabled?: boolean
  /** Native owned-resource cleanup remains incomplete. Unknown when absent. */
  computerUseRevocationPending?: boolean
  computerUseAllowlistEnabled?: boolean
  computerUseAllowedApplications?: ComputerUseAllowedApplication[]

  /** Backend supports listing and switching a chat workspace's git branch. Tab stays display-only when absent or false. */
  branchSwitching?: boolean
  /** Version-control systems whose declaration includes branch switching; the composer greys the tab for any other system. */
  branchSwitchSystems?: string[]
  /** Backend accepts scopeExecutionHostId on settings saves. Hidden/disabled when absent or false. */
  hostScopedSettings?: boolean
  hostScopedSettingsValues?: Record<string, HostScopedSettingsValues>
}

export interface ComputerUseAllowedApplication {
  identityKind: 'bundleId' | 'executablePath'
  identity: string
}

export type UamAgentCycleShortcut = 'shift+tab' | 'control+shift+tab' | 'alt+shift+tab' | 'meta+shift+tab' | 'disabled'

export interface UamAgentSummary {
  id: string
  description: string
  builtIn: boolean
  /** Only other agents can delegate to it: listed for visibility, never selectable as a chat's own agent. */
  delegateOnly?: boolean
  /** What its permissions limit, in a few words; absent for built-in agents and ones without limits. */
  permissions?: string
}

/** Where a saved agent definition lives: every workspace, or only the active chat's workspace. */
export type AgentDefinitionScope = 'global' | 'workspace'

export interface ProviderAgentImportOptions {
  chatId: string
  providerId: string
  sourcePath: string
  canonicalId: string
  workspaceAccess: 'read' | 'write'
  workspaceScope: boolean
  acknowledgeIgnoredFields: boolean
  /** Agent key inside an OpenCode JSON(C) config; empty or absent for a Markdown agent file. */
  sourceEntry?: string
  /** Overwrite an agent with the same ID in the target scope; sent only after the user confirms. */
  replaceExisting?: boolean
}

/** A refused import carries the backend's one-line reason, or '' when it gave none. */
export type ProviderAgentImportOutcome =
  | { ok: true; id: string; mode: string; scope: AgentDefinitionScope }
  | { ok: false; error: string }

/** A native agent file or OpenCode JSON(C) entry found in a provider's global or workspace folder. */
export interface ProviderAgentCandidate {
  providerId: string
  id: string
  description: string
  sourcePath: string
  /** Agent key inside an OpenCode JSON(C) config; empty for a Markdown agent file. */
  sourceEntry: string
  scope: 'global' | 'workspace'
  alreadyImported: boolean
}

export interface ProviderAgentDiscovery {
  candidates: ProviderAgentCandidate[]
  searched: string[]
  errors: string[]
  /** Set when the provider has no native agent files to import. */
  unsupported: string
}

export interface ProviderAgentImportPreview {
  providerId: string
  sourcePath: string
  sourceEntry?: string
  suggestedId: string
  description: string
  mode: string
  securityFields: string[]
  ignoredFields: string[]
  /** One line per mapped restriction, shortened text or runtime limit. */
  notes?: string[]
  /** The rules hold a deny that workspace access cannot express, so the agent runs only on local OpenCode 1.x. */
  providerBound?: boolean
  /** A read-only source never imports with write access. */
  maxWorkspaceAccess?: 'read' | 'write'
  suggestedWorkspaceAccess?: 'read' | 'write'
  error: string
  supported: boolean
}

export interface McpSecretReference {
  name: string
  environmentVariable: string
  /** Literal value stored in settings; present means "use this value" instead of a host variable. */
  value?: string
}

export interface McpServerConfiguration {
  executionHostId?: string
  id: string
  name: string
  workspaceDirectory: string
  transport: 'stdio' | 'http' | 'sse'
  command: string
  args: string[]
  url: string
  environment: McpSecretReference[]
  headers: McpSecretReference[]
  enabled: boolean
}

export interface EditorFileAssociation {
  id: string
  name: string
  extensions: string[]
  editorPresetId: string
}

export type VcsType = 'git' | 'svn'

export interface VcsChangedFile {
  path: string
  status: string
  staged: boolean
  additions: number
  deletions: number
  binary: boolean
  contentFingerprint?: string
  /** SVN: an unchanged item of svn:externals, or anything inside an external folder: no local change of this working copy. */
  external?: boolean
  /** SVN: paths that must be committed with this one, such as the other side of a move. One missing from the list cannot be committed here. */
  commitWith?: string[]
  /** SVN: why this path cannot be committed as it stands. */
  commitBlocked?: string
  /** SVN: a folder rather than a file. */
  folder?: boolean
  /** SVN: a deleted, copied, moved or replaced folder, committed with contents the list does not show. */
  wholeFolder?: boolean
  /** SVN tree conflict: an update brought in an item where this unversioned one was; left as it is, a commit would delete the repository's. */
  blocksIncoming?: boolean
}

export type VcsFollow = VcsType | 'svn-git'

/** Git and SVN files that claim the same folder. `directory` is the SVN working copy, which a choice is saved for. */
export interface VcsConflict {
  directory: string
  gitPath: string
  svnPath: string
  /** Empty until a system is chosen; UAM then uses neither. */
  follow: VcsFollow | ''
}

export interface VcsCommitStatus {
  conflict?: VcsConflict
  available: boolean
  vcsTypes: VcsType[]
  activeVcsType: VcsType
  workspaceDirectory: string
  branchOrRevision: string
  /** SVN context reads: the working copy's repository-relative URL (`^/branches/x`). */
  svnLocation?: string
  changedFiles: VcsChangedFile[]
  lineStatsReady: boolean
  /** The chat comparison has no usable baseline, so Retry cannot help. */
  baselineUnavailable?: boolean
  /** Git: a merge is in progress until it is committed whole or aborted, even once its conflicts are staged. */
  mergeInProgress?: boolean
  /** Git: the checkout is not on a branch; `branchOrRevision` is then a commit. */
  detachedHead?: boolean
  /** Renderer-only: the read was refused because the chat's workspace or host changed while it ran, so the result is stale rather than a failure. */
  contextChanged?: boolean
  /** What the active system offers beyond status, diff and commit, such as `history` and `update`. */
  capabilities?: string[]
  /** Set when the workspace is UAM's hidden Git copy of a plain folder or SVN working copy: commits stay in the copy. */
  localSnapshot?: VcsLocalSnapshot
  /** Registered external systems the panel may offer for this local chat (opt-in build). */
  adapters?: VcsAdapterChoice[]
  /** Set when this status came from one of those systems rather than Git or SVN. */
  adapter?: VcsAdapterChoice
  /** Plain lines to show once through the notification system, such as an external system that stopped responding. */
  notices?: string[]
  warning: string
  error: string
}

/** The folder a local snapshot was copied from, and what its own system offers there (`history`, `update`, `originComparison`). */
export interface VcsLocalSnapshot {
  sourceKind: 'svn' | 'folder'
  sourceDirectory: string
  sourceCapabilities: string[]
}

/** Where one SVN repository keeps its main line, branches and tags, as repository-relative folders. */
export interface SvnRepositoryLayout {
  /** Repository root URL or repository UUID. */
  repository: string
  trunk: string
  branches: string
  tags: string
}

export interface VcsHistoryPath {
  action: string
  /** Repository path as the system reports it (SVN: `/trunk/a.txt`). */
  path: string
  kind: string
  copyFromPath: string
  copyFromRevision: string
}

export interface VcsHistoryEntry {
  revision: string
  author: string
  date: string
  message: string
  paths: VcsHistoryPath[]
  /** Changed paths left out to keep the reply bounded. */
  pathsOmitted: number
}

export interface VcsHistoryPage {
  entries: VcsHistoryEntry[]
  /** Cursor for the next older page; empty at the start of history. */
  next: string
  /** Newest page only. */
  workingRevision: string
  location: string
  /** Newest page only: identify the repository for its layout setting. */
  repositoryRoot: string
  repositoryUuid: string
}

/** How a branch or tag relates to the path it was copied from; an empty `originPath` means a main line. */
export interface VcsOriginSummary {
  branchPath: string
  originPath: string
  copyRevision: string
  originRevision: string
  /** Origin revisions SVN's merge tracking would still merge, newest first; with no merge recorded, every origin revision since the copy. */
  behindRevisions: string[]
  /** A merge from the origin is recorded, so `behindRevisions` leaves out what was merged. */
  mergesRecorded: boolean
  /** Merge tracking could not be read; `behindRevisions` is every origin revision since the copy. */
  behindFromLog: boolean
}

export type VcsOriginView = 'summary' | 'ahead' | 'behind'

export interface VcsOriginReply extends VcsOriginSummary {
  page: VcsHistoryPage
}

/** One commit panel "open in" action: `browser` opens `url` (the repository's web page), `reveal` shows the workspace folder. */
export interface VcsAdapterChoice {
  id: string
  name: string
}

export interface VcsOpenInAction {
  id: 'browser' | 'reveal'
  /** One of an external system's own actions, opened through openVcsSystemAction. */
  systemActionId?: string
  label: string
  url: string
  /** Non-empty: shown but unavailable, for this reason. */
  disabledReason: string
}

export interface VcsUpdateResult {
  ok: boolean
  conflicts: boolean
  revision: string
  output: string
  /** The update finished, but something it covers did not, one line each (an external that could not be updated). */
  warnings?: string[]
  error: string
}

/** One Git commit a Publish would turn into an SVN revision, in the order shown. */
export interface SvnMirrorCommit {
  commit: string
  subject: string
  files: string[]
}

/** A chat's SVN-through-Git state; `mirror` false means the chat is not in this mode and nothing is shown. */
export interface SvnMirrorState {
  ok: boolean
  error: string
  mirror: boolean
  svnPath: string
  /** The upstream as Git names it (`svn/branches/rel-1%2E0`): what the chat rebases onto. */
  upstream: string
  branch: string
  revision: number
  commits: SvnMirrorCommit[]
  /** The branch must be rebased onto `upstream` before it can be published; `commits` is then empty. */
  rebaseRequired: boolean
  /** The command that moves only the chat's own commits onto `upstream`; empty when no rebase is needed. */
  rebaseCommand: string
}

export interface SvnMirrorPullResult {
  ok: boolean
  error: string
  imported: number[]
  revision: number
  /** What this Pull left out of the mirror because Git cannot hold it, in plain words; empty when nothing was. */
  warning: string
}

export interface SvnMirrorPublishResult {
  ok: boolean
  error: string
  published: { commit: string; revision: number }[]
  /** The branch's commits differ from the ones shown: nothing was published. */
  changed: boolean
}

/** One merge step the commit panel asks native for. */
export type VcsMergeBridgeRequest =
  | { branch: string }
  | { branch: string; preview: true }
  | { branch: string; revision: string }
  | { sources: true }
  | { abort: true }
  | { commit: true; message: string }

/** What the workspace can merge from. Git: a local branch. SVN: a path, its origin (sync) or a branch copied from this main line (reintegrate). */
export interface VcsMergeSource {
  path: string
  reintegrate: boolean
  /** Revisions merge tracking still has to merge from it. */
  eligible: number
  /** Why it cannot be merged now; empty when it can. */
  blocked: string
}

/** A branch merge into the chat's current branch, or aborting the merge in progress. */
export interface VcsMergeResult {
  ok: boolean
  /** The merge stopped with conflicts; the workspace stays mid-merge until they are resolved and committed, or the merge is aborted. */
  conflicts: boolean
  /** Git: the current branch already held everything on the chosen branch, so nothing changed. */
  upToDate?: boolean
  conflictedFiles: string[]
  /** The merge commit after a clean merge or a committed one; for an SVN preview, the repository revision it pinned. */
  revision: string
  /** After an abort. Git: tracked files it kept changed (edits that were never staged), so the workspace is not fully restored.
   * SVN: the person's own files that were kept and are unversioned now. */
  remainingFiles?: string[]
  output: string
  error: string
  /** Sources: what the merge would go into (Git's current branch, the SVN working copy's repository path) and what it can merge from. */
  target?: string
  sources?: VcsMergeSource[]
  /** SVN preview: what the merge would do, one row per path with svn's action letter. */
  previewed?: { action: string; path: string }[]
  /** SVN merge: incoming paths svn left out because something it does not track was in the way; the merge is not complete. */
  skipped?: string[]
  /** SVN preview and merge: svn stopped at conflicts before the source's later revisions; merging again afterwards brings them in. */
  revisionsLeft?: boolean
  /** SVN commit: refused because the branch has newer commits. Update works despite the merge, and then the commit can. */
  updateNeeded?: boolean
}

/** How `svn resolve` settles a conflicted path: keep the file as it is now, take the repository's version or keep the local one. */
export type VcsResolveChoice = 'working' | 'theirs-full' | 'mine-full'

export interface VcsResolveResult {
  ok: boolean
  output: string
  error: string
}

export interface VcsCommitResult {
  ok: boolean
  status?: VcsCommitStatus
  message: string
  error: string
}

export interface VcsFileDiffResponse {
  diff?: string
}

export interface OpenWorkspaceEditorResponse {
  editorPresetId?: string
}

export interface ChatMessagesResponse {
  unsentMessageIndices?: number[]
  editableUnsentMessageIndices?: number[]
  recoverableUnsentMessageIndices?: number[]
  userMessageIndices?: number[] | null
  chatId?: string
  messagesDigest?: string
  unchanged?: boolean
  messages?: CppMessage[]
  startIndex?: number
  totalCount?: number
}

export interface OpenNativeSessionChatResponse {
  chatId?: string
}

export interface VcsCommitMessageSuggestion {
  title: string
  description: string
}

export interface CppAppState {
  startupNativeImports?: StartupNativeImportStatus
  /** Desktop bootstrap only: phone requests still waiting for confirmation; read raw, never stored in app state. */
  companionConfirmations?: unknown
  unchanged?: false
  stateRevision?: number
  bootId?: string
  appVersion?: string
  runnerProtocolVersion?: number
  folders: CppFolder[]
  resourceCollections?: ResourceCollection[]
  chats: CppChat[]
  cliDebug?: CppCliDebugState
  selectedChatId: string | null
  selectedChatIndex?: number
  providers: CppProvider[]
  providerModelCatalogs?: ProviderModelCatalog[]
  settings: CppSettings
  memoryActivity?: MemoryActivity
  cliVersionManager?: CliVersionManager
  shellActions?: ShellAction[]
  computePoolUsage?: ComputePoolUsage
  hostAdmissionUsage?: HostAdmissionUsage
  executionHostLoad?: ExecutionHostLoad
  prWatches?: PullRequestWatch[]
  timers?: { notices: TimerNotice[] }
  shellActionNotification?: string
  statusLine?: string
  deletionProgress?: CppDeletionProgress
  pendingDeletion?: CppPendingDeletion | null
}

export interface CppDeletionProgress {
  requestId?: string
  completed: number
  total: number
  currentLabel?: string
}

/** Deleted items whose files could not be removed yet; `attempt` grows each time a try fails. */
export interface CppPendingDeletion {
  detail: string
  attempt: number
  retrying: boolean
}

export interface CppStatePatch {
  /** A patched chat named a field copy this page lacks (#947); it was left out and the store pulls full state. */
  skippedChats?: true
  startupNativeImports?: StartupNativeImportStatus
  stateRevision?: number
  folders?: CppFolder[]
  resourceCollections?: ResourceCollection[]
  chats?: CppChat[]
  chatOrder?: string[]
  removedChatIds?: string[]
  messagesByChatId?: Record<string, CppMessage[]>
  selectedChatId?: string | null
  providers?: CppProvider[]
  providerModelCatalogs?: ProviderModelCatalog[]
  settings?: Partial<CppSettings>
  memoryActivity?: MemoryActivity
  cliVersionManager?: CliVersionManager
  shellActions?: ShellAction[]
  computePoolUsage?: ComputePoolUsage
  hostAdmissionUsage?: HostAdmissionUsage
  executionHostLoad?: ExecutionHostLoad
  prWatches?: PullRequestWatch[]
  timers?: { notices: TimerNotice[] }
  shellActionNotification?: string
  statusLine?: string
  /** Absent means unchanged; null means cleared. */
  deletionProgress?: CppDeletionProgress | null
  /** Absent means unchanged; null means cleared. */
  pendingDeletion?: CppPendingDeletion | null
}

export interface CliBinding {
  startupTime?: number
  idleCountdownStartsAtMs?: number
  idleShutdownAtMs?: number
  idleShutdownTimeoutSeconds?: number

  terminalId: string
  boundChatId: string
  running: boolean
  lifecycleState: CliLifecycleState
  turnState: 'idle' | 'busy' | 'unknown'
  processing: boolean
  readySinceLastSelect: boolean
  active: boolean
  pendingSteer?: boolean
  lastError: string
  hostAdmissionWait?: { message: string; runAnyway: boolean }
}

/** Native verdict on states the user cannot clear; every value except `none` and `warn` also lifts the provider lock. */
export type ProviderSwitchOverride = 'none' | 'warn' | 'disconnected' | 'stranded' | 'stranded-disconnected'

export interface AcpBinding {
  lastStopReason?: string
  timeoutStop?: AcpTimeoutStop
  computePoolWait?: ComputePoolWait
  /** A remote stop has stayed unconfirmed long enough for the user to be offered Treat as stopped. */
  remoteStopForceAvailable?: boolean
  idleCountdownStartsAtMs?: number
  idleShutdownAtMs?: number
  idleShutdownTimeoutSeconds?: number

  sessionId: string
  providerId: string
  protocolKind: string
  threadId: string
  running: boolean
  lifecycleState: AcpLifecycleState
  processing: boolean
  compacting?: boolean
  manualCompaction?: ManualCompactionAvailability
  backgroundTaskCount?: number
  readySinceLastSelect: boolean
  attentionKind?: AcpAttentionKind | null
  processingStartedAtMs: number | null
  /** Local explicit-action failure; native snapshots do not own this value. */
  promptActionError?: { id: string; message: string }
  lastError: string
  recentStderr: string
  lastExitCode: number | null
  diagnostics: AcpDiagnosticEntry[]
  toolCalls: AcpToolCall[]
  planSummary?: string
  planEntries: AcpPlanEntry[]
  availableCommands?: AcpCommand[]
  availableModes: AcpMode[]
  currentModeId: string
  availableModels: AcpModel[]
  configOptions?: AcpConfigOption[]
  nativeModelOptions?: NativeModelOptions
  modelsLoading?: boolean
  modelRefreshError?: string
  currentModelId: string
  turnEvents: AcpTurnEvent[]
  turnUserMessageIndex: number
  turnAssistantMessageIndex: number
  turnSerial: number
  queueHeld?: boolean
  providerSwitchOverride?: ProviderSwitchOverride
  unsentMessageIndices?: number[]
  editableUnsentMessageIndices?: number[]
  recoverableUnsentMessageIndices?: number[]
  queuedPrompts?: AcpQueuedPrompt[]
  pendingDirectPrompts?: AcpQueuedPrompt[]
  unsentDirectPrompts?: AcpQueuedPrompt[]
  waitIsStale?: boolean
  waitStaleReason?: string
  waitSeconds?: number
  /** Epoch seconds at which UAM continues after the provider's limit; only while it waits for one. */
  limitResetsAt?: number
  pendingPermission: AcpPendingPermission | null
  pendingUserInput: AcpPendingUserInput | null
  agentInfo: AcpAgentInfo | null
  providerUsage?: AcpProviderUsage | null
}

export interface CliTranscript {
  startupTime?: number
  terminalId: string
  content: string
}

export type PushChannelStatus = 'no-push-yet' | 'connected' | 'parse-error' | 'invalid-message'

/** A phone request held until the desktop user allows or denies it; the stored request itself stays native. */
export interface CompanionConfirmation {
  id: string
  chatId: string
  chatTitle: string
  description: string
  /** Epoch milliseconds. */
  expiresAt: number
}

export type DictationPushMessage =
  | { type: 'dictation'; dictationId: string; event: 'interim' | 'final'; text: string }
  | { type: 'dictation'; dictationId: string; event: 'error'; message: string }
  | { type: 'dictation'; dictationId: string; event: 'end' }

export type ParsedPushMessage =
  | { type: 'stateUpdate'; data: CppAppState }
  | { type: 'statePatch'; data: CppStatePatch }
  | {
      type: 'cliOutput'
      data: string
      sessionId?: string
      sourceChatId?: string
      terminalId?: string
      startupTime?: number
    }
  | { type: 'streamToken'; chatId: string; token: string; messageIndex?: number }
  | { type: 'streamDone'; chatId: string }
  | DictationPushMessage
  | { type: 'attachmentProgress'; chatId: string; attachmentId: string; copiedBytes: number; totalBytes: number }
  | { type: 'companionConfirmations'; items: CompanionConfirmation[] }

export type ParsedPushResult =
  | { ok: true; message: ParsedPushMessage }
  | { ok: false; status: Exclude<PushChannelStatus, 'connected' | 'no-push-yet'>; error: string; mayHaveCarriedState?: true
      // A rejected state message's own revision and the model catalogue it referenced without having, when known.
      stateRevision?: number; missingModelCatalogId?: string }

export interface CentralProviderConfiguration {
  mcpOverrides?: Array<{ providerId: string; executionHostId: string; serverId: string; enabled: boolean; kind?: 'preference' }>
  enabled: boolean
  instructions: string
  instructionFiles: string[]
  skillDirectories: string[]
  defaultSkills?: string[]
  defaultAgents?: string[]
  defaultAgentId: string
  uamControlEnabled: boolean
}

export const DEFAULT_CENTRAL_PROVIDER_CONFIGURATION: CentralProviderConfiguration = {
  enabled: false, instructions: '', instructionFiles: [], skillDirectories: [], defaultSkills: [], defaultAgentId: 'build', uamControlEnabled: true,
}

/** Immutable provider edit evidence, separate from current workspace changes. */
export interface ChatFileChangeReceipt {
  chatId: string
  messageIndex: number
  messageCreatedAt: string
  providerId: string
  toolCallId: string
  reportedPath: string
  path: string
  destinationPath: string
  kind: string | Record<string, unknown>
  patch: string
}
export interface ChatFileChangeReceiptsResponse {
  chatId: string
  scope: 'recorded-provider-edits'
  receipts: ChatFileChangeReceipt[]
  omittedCount: number
}
