import type { CustomIcon } from './customIcon'
import type { MemoryLevel } from './memory'
import type { RoutingWaitHost } from './hostLoad'

export type ViewMode = 'chat' | 'cli'

export type ComputerUseControlState = 'armed' | 'running' | 'paused' | 'stopped'
export type ComputerUseBackend = 'auto' | 'provider' | 'uam'
export type ComputerUseEffectiveBackend = 'provider' | 'uam'

export interface ExecutionHost {
  customIcon?: CustomIcon
  id: string
  label: string
  transport: 'local' | 'ssh'
  sshAlias: string
  runnerStatus: 'uninstalled' | 'installing' | 'ready' | 'offline' | 'error'
  runnerVersion: string
  platform: string
  architecture: string
  lastSeenAt: string
  runnerDirectory?: string
  runnerProtocolVersion?: number
  /** SHA-256 of the helper this computer verified and published at installation; absent means unknown. */
  runnerSha256?: string
  /** SHA-256 of this app's packaged helper for the host's platform; absent when none is packaged. */
  bundledRunnerSha256?: string
  /** Display only: local build label (X.Y.Z-alpha-Q) of the app that installed the helper; absent shows runnerVersion. */
  runnerBuildLabel?: string
  instructionFile?: string
  /** Inline host instructions. Absent or null keeps the legacy instruction file; an explicit empty string suppresses it. */
  instructionText?: string | null
  cliUpdatesAsAdmin?: boolean
  startupEnabled?: boolean
  startupStatus?: string
  /** Applied state of the saved startupEnabled preference on the host; absent when the backend does not report it. */
  runnerStartupApplied?: 'enabled' | 'disabled' | 'pending' | 'failed'
  /** Sanitized single-line reason for runnerStartupApplied === 'failed'. */
  runnerStartupError?: string
}

export interface RemoteDirectoryEntry {
  name: string
  path: string
}

export interface RemoteDirectoryListing {
  directory: string
  parentDirectory: string
  directories: RemoteDirectoryEntry[]
  truncated: boolean
}

export type RemoteDirectoryBrowseResult =
  | { ok: true; listing: RemoteDirectoryListing }
  | { ok: false; error: string }

export interface ComputerUseActionResult {
  ok: boolean
  error?: string
}

export interface ComputerUseHistoryEntry {
  time: string
  action: string
  status: string
  detail: string
}

export interface ComputerUseState {
  enabled: boolean
  state: ComputerUseControlState
  history: ComputerUseHistoryEntry[]
}

export interface Session {
  gitBaseBranch?: string | null
  routingMode?: 'explicit' | 'automatic'
  routingSourceFolderId?: string
  routingSourceDirectory?: string
  routingReservationPending?: boolean
  routingAssignedConnectionIdentity?: string
  routingAssignedProviderConfigurationIdentity?: string
  routingWaitReason?: string
  /** Each computer automatic routing passed over for the current wait, and why. */
  routingWaitHosts?: RoutingWaitHost[]
  routingUnresolvedReservation?: boolean

  id: string
  executionHostId?: string
  remoteRecoveryEnabled?: boolean
  remoteRecoveryState?: string
  customIcon?: CustomIcon
  name: string
  viewMode: ViewMode
  folderId: string | null
  isPinned?: boolean
  providerId?: string
  temporaryParentChatId?: string
  sideCleanupRequested?: boolean
  parentChatId?: string
  branchRootChatId?: string
  branchFromMessageIndex?: number
  branchMessageEdited?: boolean
  workspaceDirectory?: string
  workspaceIsolationKind?: string
  workspaceSourceDirectory?: string
  workspaceBaseRef?: string
  workspaceBranchName?: string
  /** New branch chosen before the first message; created when that message is sent. */
  pendingGitBranch?: string
  workspaceWorktreeDirectory?: string
  importedReadOnly?: boolean
  modelId?: string
  reviewerModelId?: string
  reasoningEffort?: string
  /** Provider options chosen for this chat, such as OpenCode effort (option id to value); sent when its session starts. */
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
  /** The level that applies now, after a parent chat and the settings are followed. */
  memoryLevelInForce?: MemoryLevel
  smallModelMode?: boolean
  memoryLastProcessedMessageCount?: number
  memoryLastProcessedAt?: string
  messageCount?: number
  /** Ephemeral managed-run discovery metadata; older summaries default to zero. */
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
  createdAt: Date
  updatedAt: Date
  /** Null means imported without UAM interaction; undefined supports older state. */
  interactionAt?: Date | null
  lastOpenedAt?: Date
  attentionRevision?: string
  attentionSource?: string
  /** ISO time the user marked this chat done in Active chats. */
  settledAt?: string
  snoozedUntilMs?: number
  userMessageIndices?: number[]
}

export interface Folder {
  customIcon?: CustomIcon
  id: string
  name: string
  parentId: string | null
  directory: string
  executionHostId?: string
  isExpanded: boolean
  missing?: boolean
  createdAt: Date
}

export interface WorkspaceFolderRecoveryChat {
  id: string
  title: string
  directory: string
  executionHostId?: string
  reason: string
}

export interface WorkspaceFolderRecoveryGroup {
  title: string
  directory: string
  executionHostId?: string
  existingFolderId: string
  chatIds: string[]
}

export interface WorkspaceFolderRecoveryPreview {
  groups: WorkspaceFolderRecoveryGroup[]
  missing: WorkspaceFolderRecoveryChat[]
  unavailable: WorkspaceFolderRecoveryChat[]
  noLocation: WorkspaceFolderRecoveryChat[]
}
