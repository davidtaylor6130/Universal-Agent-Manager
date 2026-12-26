import { sanitizeStartupNativeImportStatus } from '../../types/startupNativeImports'
import { sanitizeExecutionRouting } from '../../types/executionRouting'
import { sanitizeExecutionHostLoad, sanitizeRoutingWaitHosts } from '../../types/hostLoad'
import { DEFAULT_CENTRAL_PROVIDER_CONFIGURATION, type CentralProviderConfiguration, type WindowsPowerShellPreference } from './types'
import { sanitizeCustomIcon, type CustomIcon } from '../../types/customIcon'
import { sanitizePermissionCommandRules } from '../../types/permissionRules'
// Sanitiser and normaliser functions for raw C++ state payloads.
// Extracted from useAppStore.ts (MO-1). Pure functions — no side effects.

import type {
  TimerNotice,
  ManualCompactionAvailability,
  CopilotAutoRoutingProjection,
  CopilotAutoTierDescriptor,
  NativeModelOptionOwnership,
  NativeModelOptions,
  NativeOptionPresence,
  NativeOptionStatus,
  AcpAgentInfo,
  AcpAttentionKind,
  AcpCommand,
  AcpConfigOption,
  AcpDiagnosticEntry,
  AcpMode,
  AcpModel,
  AcpPendingPermission,
  AcpPendingUserInput,
  AcpSecretRequest,
  AcpSvnPublishCard,
  AcpPermissionArgument,
  AcpPermissionOption,
  AcpPlanEntry,
  AcpProviderUsage,
  AcpQueuedPrompt,
  AcpToolCall,
  AcpTurnEvent,
  AcpUserInputOption,
  AcpUserInputQuestion,
  CliVersionManager,
  CliVersionProviderState,
  CppAcpSession,
  CppAppState,
  CppChat,
  CppCliDebugState,
  CppDeletionProgress,
  CppPendingDeletion,
  CppCliDebugTerminal,
  CppFolder,
  CppGoal,
  CppMessage,
  CppProvider,
  CppSettings,
  ComputerUseAllowedApplication,
  McpServerConfiguration,
  CppStatePatch,
  EditorFileAssociation,
  GitWorktreeResult,
  GitWorktreeStatus,
  MemoryActivity,
  MemoryWorkerBinding,
  ProviderChatDefaults,
  ProviderAvailabilityOverride,
  VoiceInputMode,
  VoiceInputCapabilities,
  VoiceInputSettings,
  VcsStorageSettings,
  WorktreeCleanup,
  SvnMirrorCommit,
  SvnMirrorPublishResult,
  SvnMirrorPullResult,
  SvnMirrorState,
  ProviderModelCatalog,
  ShellAction,
  ComputePool,
  ComputePoolUsage,
  HostAdmissionHealth,
  HostAdmissionSettings,
  HostAdmissionUsage,
  PullRequestWatch,
  VcsCommitResult,
  VcsAdapterChoice,
  VcsCommitStatus,
  VcsConflict,
  VcsHistoryPage,
  VcsOriginReply,
  SvnRepositoryLayout,
  VcsType,
  VcsWorkspaceChoice,
} from './types'
import type { Attachment, MessageBlock } from '../../types/message'
import type { GoalStatus } from '../../types/goal'
import type { MemoryLevel } from '../../types/memory'
import type { ResourceCollection, ResourceReferenceType } from '../../types/resourceCollection'
import { normalizeStoredTheme } from '../../utils/themeStorage'
import {
  DEFAULT_PROVIDER_ID,
  normalizeCliProviderIdAlias,
  SUPPORTED_CLI_PROVIDER_IDS,
  providerCapabilities,
} from '../../utils/providerMetadata'
import { CUSTOM_ACP_ENABLED, SSH_ENABLED, VCS_ADAPTERS_ENABLED } from '../../config/buildFeatures'

// ---------------------------------------------------------------------------
// Memory settings constants (re-exported so useAppStore.ts and slices can use them)
// ---------------------------------------------------------------------------

export const DEFAULT_NATIVE_IMPORT_STARTUP_MAX_AGE_DAYS = 30
export const DEFAULT_MEMORY_IDLE_DELAY_SECONDS = 60
export const MIN_MEMORY_IDLE_DELAY_SECONDS = 30
export const MAX_MEMORY_IDLE_DELAY_SECONDS = 3600
export const DEFAULT_MEMORY_RECALL_BUDGET_BYTES = 2048
export const MIN_MEMORY_RECALL_BUDGET_BYTES = 512
export const MAX_MEMORY_RECALL_BUDGET_BYTES = 8192
export const DEFAULT_GOAL_MAX_LOOP_ITERATIONS = 200
export const MAX_GOAL_MAX_LOOP_ITERATIONS = 200
export const DEFAULT_ACP_SETUP_INACTIVITY_TIMEOUT_SECONDS = 600
export const MIN_ACP_SETUP_INACTIVITY_TIMEOUT_SECONDS = 60
export const MAX_ACP_SETUP_INACTIVITY_TIMEOUT_SECONDS = 3600
export const DEFAULT_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS = 1800
/** Limit for one open tool call that declares no timeout of its own; shares the turn timeout's range. */
export const DEFAULT_TOOL_CALL_TIMEOUT_SECONDS = 7200
export const MIN_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS = 60
export const MAX_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS = 86400
/** Stream loop stop (#636): repeats of the same output in one turn; 0 turns it off. Mirrors stream_watch.h. */
export const DEFAULT_STREAM_LOOP_REPEAT_LIMIT = 20
/** The offered choices; any other value rounds up to the next one, as the native normalizer does. */
export const STREAM_LOOP_REPEAT_LIMIT_OPTIONS = [0, 10, 20, 50] as const
export const DEFAULT_ACP_TURN_OUTPUT_LIMIT_MIB = 1024
export const MIN_ACP_TURN_OUTPUT_LIMIT_MIB = 256
export const MAX_ACP_TURN_OUTPUT_LIMIT_MIB = 4096

export function normalizeGoalMaxLoopIterations(value: unknown): number {
  const parsed = Math.floor(finiteNumberOr(value, DEFAULT_GOAL_MAX_LOOP_ITERATIONS))
  return parsed <= 0 ? DEFAULT_GOAL_MAX_LOOP_ITERATIONS : Math.min(MAX_GOAL_MAX_LOOP_ITERATIONS, parsed)
}

export function normalizeAcpTurnOutputLimitMiB(value: unknown): number {
  const parsed = Math.floor(finiteNumberOr(value, DEFAULT_ACP_TURN_OUTPUT_LIMIT_MIB))
  return parsed <= 0
    ? DEFAULT_ACP_TURN_OUTPUT_LIMIT_MIB
    : Math.min(MAX_ACP_TURN_OUTPUT_LIMIT_MIB, Math.max(MIN_ACP_TURN_OUTPUT_LIMIT_MIB, parsed))
}

export function normalizeAcpSetupInactivityTimeoutSeconds(value: unknown): number {
  return clampedFiniteNumberOr(value, DEFAULT_ACP_SETUP_INACTIVITY_TIMEOUT_SECONDS, MIN_ACP_SETUP_INACTIVITY_TIMEOUT_SECONDS, MAX_ACP_SETUP_INACTIVITY_TIMEOUT_SECONDS)
}

export function normalizeStreamLoopRepeatLimit(value: unknown): number {
  if (typeof value !== 'number' || !Number.isFinite(value)) return DEFAULT_STREAM_LOOP_REPEAT_LIMIT
  return STREAM_LOOP_REPEAT_LIMIT_OPTIONS.find((option) => value <= option) ?? 50
}

export function normalizeActiveTurnInactivityTimeoutSeconds(value: unknown): number {
  return Math.floor(clampedFiniteNumberOr(value, DEFAULT_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS, MIN_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS, MAX_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS))
}

export function normalizeToolCallTimeoutSeconds(value: unknown): number {
  return Math.floor(clampedFiniteNumberOr(value, DEFAULT_TOOL_CALL_TIMEOUT_SECONDS, MIN_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS, MAX_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS))
}

export function normalizeMemoryLevel(value: unknown, legacyEnabled = true, allowDefault = true): MemoryLevel {
  const normalized = typeof value === 'string' ? value.trim().toLowerCase() : ''
  if (allowDefault && normalized === 'default') return 'default'
  if (!legacyEnabled) return 'off'
  if (normalized === 'readonly') return 'readOnly'
  return normalized === 'off' || normalized === 'strict' || normalized === 'balanced' || normalized === 'open'
    ? normalized
    : 'strict'
}

/** Default retains the native resolved enabled flag instead of treating the marker as an enabled policy. */
export function memoryEnabledForLevel(value: unknown, nativeEnabled = true): boolean {
  const level = normalizeMemoryLevel(value, nativeEnabled)
  return level === 'default' ? nativeEnabled : level !== 'off'
}

// ---------------------------------------------------------------------------
// Primitive helpers
// ---------------------------------------------------------------------------

export function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null
}

/** Like isRecord, but rejects arrays, for validators where `[]` must not pass as an object. */
export function isPlainRecord(value: unknown): value is Record<string, unknown> {
  return isRecord(value) && !Array.isArray(value)
}

export function isString(value: unknown): value is string {
  return typeof value === 'string'
}

export function stringOr(value: unknown, fallback = ''): string {
  return isString(value) ? value : fallback
}

export function finiteNumberOr(value: unknown, fallback: number): number {
  return typeof value === 'number' && Number.isFinite(value) ? value : fallback
}

export function clampedFiniteNumberOr(value: unknown, fallback: number, min: number, max: number): number {
  return Math.min(max, Math.max(min, finiteNumberOr(value, fallback)))
}

export function booleanOr(value: unknown, fallback = false): boolean {
  return typeof value === 'boolean' ? value : fallback
}

export const emptyMemoryActivity: MemoryActivity = {
  entryCount: 0,
  lastCreatedAt: '',
  lastCreatedCount: 0,
  runningCount: 0,
  lastStatus: '',
  lastWorkerChatId: '',
  lastWorkerProviderId: '',
  lastWorkerUpdatedAt: '',
  lastWorkerStatus: '',
  lastWorkerOutput: '',
  lastWorkerError: '',
  lastWorkerTimedOut: false,
  lastWorkerCanceled: false,
  lastWorkerHasExitCode: false,
  lastWorkerExitCode: 0,
}

// ---------------------------------------------------------------------------
// Sanitisers
// ---------------------------------------------------------------------------

export function sanitizeMemoryActivity(value: unknown, fallbackStatus = ''): MemoryActivity {
  if (!isRecord(value)) {
    return { ...emptyMemoryActivity, lastStatus: fallbackStatus }
  }

  return {
    entryCount: Math.max(0, Math.floor(finiteNumberOr(value.entryCount, 0))),
    lastCreatedAt: stringOr(value.lastCreatedAt),
    lastCreatedCount: Math.max(0, Math.floor(finiteNumberOr(value.lastCreatedCount, 0))),
    runningCount: Math.max(0, Math.floor(finiteNumberOr(value.runningCount, 0))),
    lastStatus: stringOr(value.lastStatus, fallbackStatus),
    lastWorkerChatId: stringOr(value.lastWorkerChatId),
    lastWorkerProviderId: stringOr(value.lastWorkerProviderId),
    lastWorkerUpdatedAt: stringOr(value.lastWorkerUpdatedAt),
    lastWorkerStatus: stringOr(value.lastWorkerStatus),
    lastWorkerOutput: stringOr(value.lastWorkerOutput),
    lastWorkerError: stringOr(value.lastWorkerError),
    lastWorkerTimedOut: booleanOr(value.lastWorkerTimedOut),
    lastWorkerCanceled: booleanOr(value.lastWorkerCanceled),
    lastWorkerHasExitCode: booleanOr(value.lastWorkerHasExitCode),
    lastWorkerExitCode: Math.floor(finiteNumberOr(value.lastWorkerExitCode, 0)),
  }
}

export function sanitizeAcpAttentionKind(value: unknown, fallback: AcpAttentionKind | null = null): AcpAttentionKind | null {
  if (
    value === 'question' ||
    value === 'plan' ||
    value === 'memory' ||
    value === 'permission' ||
    value === 'command' ||
    value === 'file' ||
    value === 'error' ||
    value === 'generic'
  ) {
    return value
  }
  return fallback
}

export function normalizeAcpModelId(value: unknown): string {
  const modelId = stringOr(value).trim()
  return isAllowedAcpModelId(modelId) ? modelId : ''
}

export function isAllowedAcpModelId(modelId: string): boolean {
  if (modelId === '') return true
  if (modelId.length > 160 || modelId.startsWith('-')) return false
  return /^[A-Za-z0-9._:/-]+$/.test(modelId)
}

/** Any provider's level name in canonical form, or '' when its shape is unsafe (the same rule as native `uam::codex::NormalizeReasoningEffort`). */
export function normalizeCodexReasoningEffort(value: unknown): string {
  const effort = stringOr(value).trim()
  return /^[A-Za-z0-9._][A-Za-z0-9._-]{0,31}$/.test(effort) ? effort.toLowerCase() : ''
}

export function normalizeCodexServiceTier(value: unknown): string {
  const tier = stringOr(value).trim().toLowerCase()
  return tier === 'fast' || tier === 'flex' ? tier : ''
}

export function normalizeAcpApprovalMode(value: unknown): string {
  const modeId = stringOr(value).trim() || 'default'
  if (modeId === 'yolo') return 'default'
  if (modeId === 'auto_edit') return 'acceptEdits'
  return (ACP_APPROVAL_MODE_IDS as readonly string[]).includes(modeId) ? modeId : 'default'
}

export function normalizeAgentMode(value: unknown): string {
  const modeId = stringOr(value).trim()
  return (AGENT_MODE_IDS as readonly string[]).includes(modeId) ? modeId : 'default'
}

export function normalizeCommandSafetyTier(value: unknown): 'off' | 'acceptEdits' | 'aiReview' | 'yolo' {
  const tier = stringOr(value).trim().toLowerCase()
  if (tier === 'acceptedits') return 'acceptEdits'
  if (tier === 'aireview' || tier === 'low' || tier === 'medium' || tier === 'high') return 'aiReview'
  return tier === 'yolo' ? 'yolo' : 'off'
}

export function sanitizePlanEntry(value: unknown): AcpPlanEntry | null {
  if (!isRecord(value)) return null
  return {
    content: stringOr(value.content),
    priority: stringOr(value.priority),
    status: stringOr(value.status),
  }
}

function sanitizeSubAgentChildren(value: unknown): AcpToolCall['subAgentChildren'] {
  if (!Array.isArray(value)) return undefined
  const seen = new Set<string>()
  const children: NonNullable<AcpToolCall['subAgentChildren']> = []
  for (const entry of value) {
    if (!isRecord(entry) || !isString(entry.id) || !entry.id.trim() || seen.has(entry.id)) continue
    seen.add(entry.id)
    children.push({
      id: entry.id,
      ...(isString(entry.title) && entry.title ? { title: entry.title } : {}),
      ...(isString(entry.status) && entry.status ? { status: entry.status } : {}),
      ...Object.fromEntries(['startedAtEpochMs', 'finishedAtEpochMs', 'durationMs'].flatMap(key => {
        const clock = entry[key]
        return typeof clock === 'number' && Number.isSafeInteger(clock) && clock >= 0 && clock <= 8640000000000000 ? [[key, clock]] : []
      })),
    })
  }
  return children
}

export function sanitizeToolCall(value: unknown): AcpToolCall | null {
  if (!isRecord(value)) return null
  const id = stringOr(value.id)
  if (!id) return null
  return {
    id,
    title: stringOr(value.title),
    kind: stringOr(value.kind),
    status: stringOr(value.status),
    approvalStatus: stringOr(value.approvalStatus),
    content: stringOr(value.content),
    contentDeferred: booleanOr(value.contentDeferred),
    contentDigest: stringOr(value.contentDigest),
    ...(isString(value.historyDigest) && /^[a-f0-9]{16}$/.test(value.historyDigest) ? { historyDigest: value.historyDigest } : {}),
    managedLaunchRunId: value.contentDeferred === true ? sanitizeManagedOriginRunId(value.managedLaunchRunId) : undefined,
    isSubAgent: booleanOr(value.isSubAgent),
    subAgentId: stringOr(value.subAgentId),
    subAgentTitle: stringOr(value.subAgentTitle),
    subAgentResultContent: isString(value.subAgentResultContent) && value.subAgentResultContent.length <= 8192 ? value.subAgentResultContent : undefined,
    subAgentChildren: sanitizeSubAgentChildren(value.subAgentChildren),
    currentActivity: stringOr(value.currentActivity).slice(0, 240),
  }
}

export function sanitizeTurnEvent(value: unknown): AcpTurnEvent | null {
  if (!isRecord(value)) return null
  const type = value.type
  if (type === 'context_compaction' || type === 'context_compaction_interrupted') {
    const count = (value: unknown) => typeof value === 'number' && Number.isSafeInteger(value) && value >= 0 ? value : undefined
    return { type, text: stringOr(value.text), toolCallId: isString(value.toolCallId) ? value.toolCallId : undefined,
      requestId: isString(value.requestId) ? value.requestId : undefined,
      tokensBefore: count(value.tokensBefore), tokensAfter: count(value.tokensAfter) }
  }
  if (type === 'assistant_text' || type === 'thought' || type === 'context_compaction_summary' || type === 'session_replaced') {
    return {
      type,
      text: stringOr(value.text),
      toolCallId: isString(value.toolCallId) ? value.toolCallId : undefined,
      requestId: isString(value.requestId) ? value.requestId : undefined,
    }
  }

  if (type === 'html_view') {
    // Agent-published page: kept as inert text here and only ever rendered inside the sandboxed frame host.
    const requestId = stringOr(value.requestId)
    const text = stringOr(value.text)
    if (!requestId || !text) return null
    return { type, text, requestId, title: stringOr(value.title) || 'HTML view' }
  }

  if (type === 'plan') {
    return {
      type,
      text: isString(value.text) ? value.text : undefined,
      toolCallId: isString(value.toolCallId) ? value.toolCallId : undefined,
      requestId: isString(value.requestId) ? value.requestId : undefined,
    }
  }

  if (type === 'tool_call') {
    const toolCallId = stringOr(value.toolCallId)
    if (!toolCallId) return null
    return {
      type,
      toolCallId,
      text: isString(value.text) ? value.text : undefined,
      requestId: isString(value.requestId) ? value.requestId : undefined,
    }
  }

  if (type === 'permission_request') {
    const requestId = stringOr(value.requestId)
    if (!requestId) return null
    return {
      type,
      requestId,
      toolCallId: isString(value.toolCallId) ? value.toolCallId : undefined,
      text: isString(value.text) ? value.text : undefined,
    }
  }

  if (type === 'user_input_request') {
    const requestId = stringOr(value.requestId)
    if (!requestId) return null
    return {
      type,
      requestId,
      toolCallId: isString(value.toolCallId) ? value.toolCallId : undefined,
      text: isString(value.text) ? value.text : undefined,
    }
  }

  return null
}

export function sanitizeAttachment(value: unknown): Attachment | null {
  if (!isRecord(value)) return null
  const legacy = value.source === undefined || value.source === 'legacy_path'
  const source = value.source === 'legacy_path' || value.source === 'native_inline_pending' || value.source === 'owned_native_asset' || value.source === 'provider_uri' ? value.source : undefined
  const path = legacy && isString(value.path) ? value.path : ''
  const name = isString(value.name) ? value.name : path.split(/[\\/]/).pop() || ''
  const id = isString(value.id) ? value.id : path || name
  if (!id || !name) return null
  const type = isString(value.kind)
    ? value.kind
    : isString(value.type)
      ? value.type
      : 'file'
  const mimeType = isString(value.mimeType) ? value.mimeType : isString(value.type) && value.type.includes('/') ? value.type : undefined
  return {
    id,
    name,
    type,
    ...(mimeType ? { mimeType } : {}),
    ...((legacy || source === 'owned_native_asset') && isString(value.previewKey) && /^[a-f0-9]{64}$/.test(value.previewKey) ? { previewKey: value.previewKey } : {}),
    ...(legacy && isString(value.previewOriginPath) ? { previewOriginPath: value.previewOriginPath } : {}),
    ...(source ? { source } : {}),
    ...(isString(value.sourceUri) ? { sourceUri: value.sourceUri } : {}),
    ...(isString(value.originExecutionHostId) ? { originExecutionHostId: value.originExecutionHostId } : {}),
    ...(isString(value.nativePartKey) ? { nativePartKey: value.nativePartKey } : {}),
    ...(isString(value.nativeToolCallId) ? { nativeToolCallId: value.nativeToolCallId } : {}),
    ...(isString(value.nativeSourceField) ? { nativeSourceField: value.nativeSourceField } : {}),
    ...(isString(value.nativeAssetKey) ? { nativeAssetKey: value.nativeAssetKey } : {}),
    ...(isString(value.contentDigest) ? { contentDigest: value.contentDigest } : {}),
    ...(isString(value.historyDigest) && /^[a-f0-9]{16}$/.test(value.historyDigest) ? { historyDigest: value.historyDigest } : {}),
    size: finiteNumberOr(value.size, finiteNumberOr(value.sizeBytes, 0)),
    ...(legacy ? { path } : {}),
  }
}

export function messageAttachments(message: Pick<CppMessage, 'markdownStoreFiles' | 'attachments'>): Attachment[] {
  const markdownStoreFiles = message.markdownStoreFiles ?? []
  const attachments = (message.attachments ?? []).flatMap((value) => {
    const attachment = sanitizeAttachment(value)
    if (attachment && value.path === undefined) delete attachment.path
    return attachment ? [attachment] : []
  })
  if (markdownStoreFiles.length === 0) return attachments
  const markdownAttachments = markdownStoreFiles.map((filePath) => ({
    id: filePath,
    name: filePath.split(/[\\/]/).pop() || filePath,
    type: 'markdown-store',
    size: 0,
    path: filePath,
  }))
  return [...markdownAttachments, ...attachments]
}

export function sanitizeNativeInputId(value: unknown): string | undefined {
  return typeof value === 'string' && value.length === 36 && /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(value) ? value : undefined
}

export function sanitizeOriginRequestId(value: unknown): string | undefined {
  return typeof value === 'string' && value.length > 0 && value.length <= 128 && /^[\x20-\x7e]+$/.test(value) ? value : undefined
}

export function sanitizeQueuedPrompt(value: unknown): AcpQueuedPrompt | null {
  if (!isRecord(value) || !isString(value.text)) return null
  const text = value.text
  const attachments = Array.isArray(value.attachments)
    ? value.attachments.flatMap((attachment) => {
        const sanitized = sanitizeAttachment(attachment)
        return sanitized ? [sanitized] : []
      })
    : []
  // Native admission permits attachment-only input. Preserve authored bytes for
  // exact receipt matching; only the native ASCII blank set determines emptiness.
  if (!text.replace(/^[ \t\r\n\f\v]+|[ \t\r\n\f\v]+$/g, '') && attachments.length === 0) return null
  return {
    nativeInputId: sanitizeNativeInputId(value.nativeInputId),
    originRequestId: sanitizeOriginRequestId(value.originRequestId),
    ...(isString(value.id) && value.id.trim() ? { id: value.id } : {}),
    ...(Number.isSafeInteger(value.revision) && Number(value.revision) > 0 ? { revision: Number(value.revision) } : {}),
    ...(value.prepared === true ? { prepared: true } : {}),
    ...(typeof value.retryAllowed === 'boolean' ? { retryAllowed: value.retryAllowed } : {}),
    ...(Number.isSafeInteger(value.existingUserMessageIndex) && Number(value.existingUserMessageIndex) >= 0 ? { existingUserMessageIndex: Number(value.existingUserMessageIndex) } : {}),
    ...(isString(value.referencedMessageCreatedAt) && value.referencedMessageCreatedAt.length <= 128 &&
      Number.isFinite(Date.parse(value.referencedMessageCreatedAt)) && Number.isSafeInteger(value.existingUserMessageIndex) && Number(value.existingUserMessageIndex) >= 0
      ? { referencedMessageCreatedAt: value.referencedMessageCreatedAt } : {}),
    text,
    uamAgentId: stringOr(value.uamAgentId).trim() || 'build',
    markdownStoreFiles: Array.isArray(value.markdownStoreFiles)
      ? value.markdownStoreFiles.filter(isString)
      : [],
    attachments,
    goalMode: Boolean(value.goalMode),
    goalId: stringOr(value.goalId),
    ...(value.computerUseMode === true ? { computerUseMode: true } : {}),
    prioritySteer: typeof value.prioritySteer === 'boolean' ? value.prioritySteer : undefined,
  }
}

export function sanitizeManagedOriginRunId(value: unknown): string | undefined {
  return typeof value === 'string' && value.length === 36 && /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(value) ? value : undefined
}

// Same validated set buildMessageFromCpp accepts; anything else is dropped rather than shown as a stop label.
const KNOWN_STOP_REASONS = new Set(['timeout', 'provider-update', 'forced', 'failed', 'unknown', 'interrupt'])

export function sanitizeCppMessage(value: unknown): CppMessage | null {
  if (!isRecord(value)) return null
  const role = value.role
  if (role !== 'user' && role !== 'assistant' && role !== 'system') return null
  if (!isString(value.content)) return null

  return {
    role,
    managedOriginRunId: sanitizeManagedOriginRunId(value.managedOriginRunId),
    nativeInputId: sanitizeNativeInputId(value.nativeInputId),
    originRequestId: sanitizeOriginRequestId(value.originRequestId),
    inputWriteCompleted: role === 'user' && sanitizeNativeInputId(value.nativeInputId) && value.inputWriteCompleted === true ? true : undefined,
    inputDeliveryTracked: role === 'user' && value.inputDeliveryTracked === true ? true : undefined,
    content: value.content,
    modelId: isString(value.modelId) ? value.modelId : undefined,
    providerId: isString(value.providerId) ? value.providerId : undefined,
    thoughts: isString(value.thoughts) ? value.thoughts : undefined,
    planSummary: isString(value.planSummary) ? value.planSummary : undefined,
    planEntries: Array.isArray(value.planEntries) && value.planEntries.length > 0
      ? value.planEntries.flatMap((entry) => {
          const sanitized = sanitizePlanEntry(entry)
          return sanitized ? [sanitized] : []
        })
      : undefined,
    toolCalls: Array.isArray(value.toolCalls) && value.toolCalls.length > 0
      ? value.toolCalls.flatMap((toolCall) => {
          const sanitized = sanitizeToolCall(toolCall)
          return sanitized ? [sanitized] : []
        })
      : undefined,
    blocks: Array.isArray(value.blocks) && value.blocks.length > 0
      ? value.blocks.flatMap((block) => {
          const sanitized = sanitizeTurnEvent(block)
          return sanitized ? [sanitized as MessageBlock] : []
        })
      : undefined,
    markdownStoreFiles: Array.isArray(value.markdownStoreFiles) && value.markdownStoreFiles.length > 0
      ? value.markdownStoreFiles.filter(isString)
      : undefined,
    attachments: Array.isArray(value.attachments) && value.attachments.length > 0
      ? value.attachments.flatMap((attachment) => {
          const sanitized = sanitizeAttachment(attachment)
          return sanitized ? [sanitized] : []
      })
      : undefined,
    processingTimeMs: Math.max(0, finiteNumberOr(value.processingTimeMs, 0)),
    interrupted: booleanOr(value.interrupted),
    acpPromptNotSent: booleanOr(value.acpPromptNotSent),
    acpPromptDiscarded: value.acpPromptDiscarded === true,
    prioritySteer: booleanOr(value.prioritySteer),
    continuesTurn: booleanOr(value.continuesTurn),
    stopReason: isString(value.stopReason) && KNOWN_STOP_REASONS.has(value.stopReason) ? value.stopReason : undefined,
    checkpointSha: isString(value.checkpointSha) ? value.checkpointSha : undefined,
    checkpointParentSha: isString(value.checkpointParentSha) ? value.checkpointParentSha : undefined,
    createdAt: stringOr(value.createdAt),
  }
}

export function sanitizeCppCliTerminal(value: unknown): CppChat['cliTerminal'] | undefined {
  if (!isRecord(value)) return undefined

  return {
    terminalId: isString(value.terminalId) ? value.terminalId : undefined,
    startupTime: typeof value.startupTime === 'number' && Number.isFinite(value.startupTime) && value.startupTime >= 0 ? value.startupTime : undefined,
    frontendChatId: isString(value.frontendChatId) ? value.frontendChatId : undefined,
    sourceChatId: isString(value.sourceChatId) ? value.sourceChatId : undefined,
    idleCountdownStartsAtMs: typeof value.idleCountdownStartsAtMs === 'number' && Number.isFinite(value.idleCountdownStartsAtMs) ? value.idleCountdownStartsAtMs : undefined,
    idleShutdownAtMs: typeof value.idleShutdownAtMs === 'number' && Number.isFinite(value.idleShutdownAtMs) ? value.idleShutdownAtMs : undefined,
    idleShutdownTimeoutSeconds: typeof value.idleShutdownTimeoutSeconds === 'number' && Number.isFinite(value.idleShutdownTimeoutSeconds) ? value.idleShutdownTimeoutSeconds : undefined,
    running: booleanOr(value.running),
    lifecycleState: isString(value.lifecycleState) ? value.lifecycleState : undefined,
    turnState: isString(value.turnState) ? value.turnState : undefined,
    processing: typeof value.processing === 'boolean' ? value.processing : undefined,
    readySinceLastSelect: typeof value.readySinceLastSelect === 'boolean' ? value.readySinceLastSelect : undefined,
    active: typeof value.active === 'boolean' ? value.active : undefined,
    pendingSteer: typeof value.pendingSteer === 'boolean' ? value.pendingSteer : undefined,
    lastError: stringOr(value.lastError),
    hostAdmissionWait: isRecord(value.hostAdmissionWait) && isString(value.hostAdmissionWait.message) && value.hostAdmissionWait.message
      ? { message: value.hostAdmissionWait.message, runAnyway: value.hostAdmissionWait.runAnyway === true }
      : undefined,
  }
}

export function sanitizeDiagnostic(value: unknown): AcpDiagnosticEntry | null {
  if (!isRecord(value)) return null
  return {
    time: stringOr(value.time),
    event: stringOr(value.event),
    reason: stringOr(value.reason),
    method: stringOr(value.method),
    requestId: stringOr(value.requestId),
    code: typeof value.code === 'number' && Number.isFinite(value.code) ? value.code : null,
    message: stringOr(value.message),
    detail: stringOr(value.detail),
    lifecycleState: stringOr(value.lifecycleState),
  }
}

export function sanitizePermissionOption(value: unknown): AcpPermissionOption | null {
  if (!isRecord(value)) return null
  const id = stringOr(value.id)
  if (!id) return null
  return {
    id,
    name: stringOr(value.name),
    kind: stringOr(value.kind),
  }
}

// All or nothing: a card that cannot show every argument falls back to its text.
const isPermissionArgument = (value: unknown): value is AcpPermissionArgument =>
  isRecord(value) && isString(value.name) && isString(value.value) && typeof value.nested === 'boolean'

export function sanitizePendingPermission(value: unknown): AcpPendingPermission | null {
  if (value == null) return null
  if (!isRecord(value)) return null
  const requestId = stringOr(value.requestId)
  if (!requestId) return null
  return {
    requestId,
    toolCallId: stringOr(value.toolCallId),
    title: stringOr(value.title),
    kind: stringOr(value.kind),
    status: stringOr(value.status),
    content: stringOr(value.content),
    safetyRisk: value.safetyRisk === 'allowed' || value.safetyRisk === 'warn' || value.safetyRisk === 'warn_high' ? value.safetyRisk : undefined,
    safetyTier: value.safetyTier === 'low' || value.safetyTier === 'medium' || value.safetyTier === 'high' ? value.safetyTier : undefined,
    safetyRequiresApproval: booleanOr(value.safetyRequiresApproval),
    ruleNotice: typeof value.ruleNotice === 'string' && value.ruleNotice.trim() ? value.ruleNotice.trim().slice(0, 300) : undefined,
    ...(Array.isArray(value.arguments) && value.arguments.length > 0 && value.arguments.every(isPermissionArgument)
      ? { summary: stringOr(value.summary), arguments: value.arguments.map(({ name, value: text, nested }) => ({ name, value: text, nested })) }
      : {}),
    options: Array.isArray(value.options)
      ? value.options.flatMap((option) => {
          const sanitized = sanitizePermissionOption(option)
          return sanitized ? [sanitized] : []
        })
      : [],
  }
}

export function sanitizeUserInputOption(value: unknown): AcpUserInputOption | null {
  if (!isRecord(value)) return null
  return {
    label: stringOr(value.label),
    description: stringOr(value.description),
  }
}

export function sanitizeUserInputQuestion(value: unknown): AcpUserInputQuestion | null {
  if (!isRecord(value)) return null
  const id = stringOr(value.id)
  if (!id) return null
  return {
    id,
    header: stringOr(value.header),
    question: stringOr(value.question),
    isOther: booleanOr(value.isOther),
    isMultiple: booleanOr(value.isMultiple),
    isSecret: booleanOr(value.isSecret),
    options: Array.isArray(value.options)
      ? value.options.flatMap((option) => {
          const sanitized = sanitizeUserInputOption(option)
          return sanitized ? [sanitized] : []
        })
      : [],
  }
}

/** Every field must be present and well typed; anything else drops the whole request. */
export function sanitizeSecretRequest(value: unknown): AcpSecretRequest | undefined {
  if (!isRecord(value)) return undefined
  const { label, reason, placeholder, url, provider, host, planOptIn, keychain, localPlatform } = value
  if (!isString(label) || !label.trim() || !isString(reason) || !isString(placeholder) || !isString(provider) || !provider.trim()
    || !isString(url) || typeof planOptIn !== 'boolean') return undefined
  if (url) {
    try { if (new URL(url).protocol !== 'https:') return undefined } catch { return undefined }
  }
  if (host !== null && !(isRecord(host) && isString(host.name) && host.name.trim() && isString(host.platform))) return undefined
  if (!isRecord(keychain) || typeof keychain.available !== 'boolean' || typeof keychain.saved !== 'boolean') return undefined
  const savedAt = typeof keychain.savedAt === 'number' && Number.isFinite(keychain.savedAt) && keychain.savedAt > 0 ? keychain.savedAt : undefined
  const agent = isString(keychain.agent) && keychain.agent.trim() ? keychain.agent : undefined
  return {
    label, reason, placeholder, url, provider, planOptIn,
    localPlatform: localPlatform === 'windows' ? 'windows' : 'macos',
    host: host === null ? null : { name: host.name as string, platform: host.platform as string },
    keychain: {
      available: keychain.available, saved: keychain.saved,
      ...(savedAt !== undefined ? { savedAt } : {}), ...(agent ? { agent } : {}), ...(keychain.legacySaved === true ? { legacySaved: true } : {}),
    },
  }
}

/** An svn_publish card's data, whole or not at all: a card that cannot show every commit falls back to its text. */
export function sanitizeSvnPublishCard(value: unknown): AcpSvnPublishCard | undefined {
  if (!isRecord(value) || !isString(value.svnPath) || !Array.isArray(value.commits) || value.commits.length === 0 || value.commits.length > 1000) return undefined
  const commits: AcpSvnPublishCard['commits'] = []
  for (const item of value.commits) {
    if (!isRecord(item) || !isString(item.commit) || !item.commit || !isString(item.subject) || !Array.isArray(item.files) || !item.files.every(isString)) return undefined
    commits.push({ commit: item.commit, subject: item.subject, files: [...item.files] as string[] })
  }
  return { svnPath: value.svnPath, commits }
}

export function sanitizePendingUserInput(value: unknown): AcpPendingUserInput | null {
  if (value == null) return null
  if (!isRecord(value)) return null
  const requestId = stringOr(value.requestId)
  if (!requestId) return null
  const secretRequest = sanitizeSecretRequest(value.secretRequest)
  const svnPublish = sanitizeSvnPublishCard(value.svnPublish)
  return {
    ...(secretRequest ? { secretRequest } : {}),
    ...(svnPublish ? { svnPublish } : {}),
    ...(value.canDecline === true ? { canDecline: true } : {}),
    requestId,
    itemId: stringOr(value.itemId),
    status: stringOr(value.status),
    attentionKind: sanitizeAcpAttentionKind(value.attentionKind, 'question') ?? 'question',
    questions: Array.isArray(value.questions)
      ? value.questions.flatMap((question) => {
          const sanitized = sanitizeUserInputQuestion(question)
          return sanitized ? [sanitized] : []
        })
      : [],
  }
}

export function sanitizeAgentInfo(value: unknown): Partial<AcpAgentInfo> | undefined {
  if (!isRecord(value)) return undefined
  return {
    name: stringOr(value.name),
    title: stringOr(value.title),
    version: stringOr(value.version),
  }
}

export function sanitizeAcpMode(value: unknown): AcpMode | null {
  if (!isRecord(value)) return null
  const rawId = stringOr(value.id).trim()
  if (!rawId) return null
  const id = normalizeAcpApprovalMode(rawId)
  if (id === 'default' && rawId !== 'default') return null
  return {
    id,
    name: stringOr(value.name, id),
    description: stringOr(value.description),
  }
}

export function sanitizeAcpCommand(value: unknown): AcpCommand | null {
  if (!isRecord(value)) return null
  const name = stringOr(value.name).trim().replace(/^\/+/, '')
  if (!name) return null
  return {
    name,
    description: stringOr(value.description).trim(),
    inputHint: stringOr(value.inputHint).trim(),
  }
}

export function sanitizeAcpModel(value: unknown): AcpModel | null {
  if (!isRecord(value)) return null
  const id = normalizeAcpModelId(value.id)
  if (!id) return null
  const supportedReasoningEfforts = Array.isArray(value.supportedReasoningEfforts)
    ? Array.from(new Set(value.supportedReasoningEfforts.map(normalizeCodexReasoningEffort).filter(Boolean)))
    : []
  const additionalSpeedTiers = Array.isArray(value.additionalSpeedTiers)
    ? Array.from(new Set(value.additionalSpeedTiers.map(normalizeCodexServiceTier).filter(Boolean)))
    : []
  return {
    id,
    name: stringOr(value.name, id),
    description: stringOr(value.description),
    defaultReasoningEffort: normalizeCodexReasoningEffort(value.defaultReasoningEffort),
    supportedReasoningEfforts,
    additionalSpeedTiers,
    contextWindowTokens: nonNegativeInteger(value.contextWindowTokens),
    maxOutputTokens: nonNegativeInteger(value.maxOutputTokens),
  }
}

export function sanitizeAcpConfigOption(value: unknown): AcpConfigOption | null {
  if (!isRecord(value)) return null
  const id = stringOr(value.id).trim().slice(0, 256)
  if (!id) return null
  return {
    id,
    name: stringOr(value.name, id).slice(0, 512),
    description: stringOr(value.description).slice(0, 1024),
    category: stringOr(value.category).slice(0, 256),
    currentValue: stringOr(value.currentValue).trim().slice(0, 512),
    options: Array.isArray(value.options)
      ? value.options.slice(0, 128).flatMap((choice) => {
          if (!isRecord(choice)) return []
          const choiceValue = stringOr(choice.value).trim().slice(0, 512)
          if (!choiceValue) return []
          return [{
            value: choiceValue,
            name: stringOr(choice.name, choiceValue).slice(0, 512),
            description: stringOr(choice.description).slice(0, 1024),
          }]
        })
      : [],
  }
}

function nonNegativeInteger(value: unknown): number | null {
  return typeof value === 'number' && Number.isSafeInteger(value) && value >= 0 ? value : null
}

function sanitizeTokenUsageBreakdown(value: unknown) {
  if (!isRecord(value)) return null
  const totalTokens = nonNegativeInteger(value.totalTokens)
  if (totalTokens === null) return null
  return {
    inputTokens: nonNegativeInteger(value.inputTokens) ?? 0,
    cachedInputTokens: nonNegativeInteger(value.cachedInputTokens) ?? 0,
    cacheWriteInputTokens: nonNegativeInteger(value.cacheWriteInputTokens) ?? 0,
    outputTokens: nonNegativeInteger(value.outputTokens) ?? 0,
    reasoningOutputTokens: nonNegativeInteger(value.reasoningOutputTokens) ?? 0,
    totalTokens,
  }
}

function sanitizeRateLimitWindow(value: unknown) {
  if (!isRecord(value)) return null
  const usedPercent = nonNegativeInteger(value.usedPercent)
  if (usedPercent === null || usedPercent > 100) return null
  return {
    usedPercent,
    resetsAt: nonNegativeInteger(value.resetsAt),
    windowDurationMinutes: nonNegativeInteger(value.windowDurationMinutes),
  }
}

function sanitizeCredits(value: unknown) {
  if (!isRecord(value) || typeof value.hasCredits !== 'boolean' || typeof value.unlimited !== 'boolean') return null
  return {
    hasCredits: value.hasCredits,
    unlimited: value.unlimited,
    balance: typeof value.balance === 'string' ? value.balance : null,
  }
}

function sanitizeSpendControlLimit(value: unknown) {
  if (!isRecord(value)) return null
  const remainingPercent = nonNegativeInteger(value.remainingPercent)
  const resetsAt = nonNegativeInteger(value.resetsAt)
  if (typeof value.limit !== 'string' || typeof value.used !== 'string' || remainingPercent === null || remainingPercent > 100 || resetsAt === null) return null
  return { limit: value.limit, used: value.used, remainingPercent, resetsAt }
}

function sanitizeProviderUsage(value: unknown): AcpProviderUsage | null {
  if (!isRecord(value)) return null

  let contextUsage = null
  if (isRecord(value.contextUsage)) {
    const updatedAt = nonNegativeInteger(value.contextUsage.updatedAt)
    const usedTokens = nonNegativeInteger(value.contextUsage.usedTokens)
    const windowTokens = nonNegativeInteger(value.contextUsage.windowTokens)
    if (updatedAt !== null && usedTokens !== null && windowTokens !== null && windowTokens > 0 && usedTokens <= windowTokens) contextUsage = { updatedAt, usedTokens, windowTokens }
  }
  let tokenUsage = null
  if (isRecord(value.tokenUsage)) {
    const updatedAt = nonNegativeInteger(value.tokenUsage.updatedAt)
    const total = sanitizeTokenUsageBreakdown(value.tokenUsage.total)
    const last = sanitizeTokenUsageBreakdown(value.tokenUsage.last)
    if (updatedAt !== null && total && (last || value.tokenUsage.last === null)) {
      tokenUsage = {
        updatedAt,
        total,
        last,
        modelContextWindow: nonNegativeInteger(value.tokenUsage.modelContextWindow),
      }
    }
  }

  let rateLimits = null
  if (isRecord(value.rateLimits)) {
    const updatedAt = nonNegativeInteger(value.rateLimits.updatedAt)
    const limitId = stringOr(value.rateLimits.limitId)
    const limitName = stringOr(value.rateLimits.limitName)
    const primary = sanitizeRateLimitWindow(value.rateLimits.primary)
    const secondary = sanitizeRateLimitWindow(value.rateLimits.secondary)
    const credits = sanitizeCredits(value.rateLimits.credits)
    const individualLimit = sanitizeSpendControlLimit(value.rateLimits.individualLimit)
    const spendControlReached = typeof value.rateLimits.spendControlReached === 'boolean' ? value.rateLimits.spendControlReached : null
    const planType = stringOr(value.rateLimits.planType)
    const rateLimitReachedType = stringOr(value.rateLimits.rateLimitReachedType)
    if (updatedAt !== null && (limitId || limitName || primary || secondary || credits || individualLimit || spendControlReached !== null || planType || rateLimitReachedType)) {
      rateLimits = { updatedAt, limitId, limitName, primary, secondary, credits, individualLimit, spendControlReached, planType, rateLimitReachedType }
    }
  }

  return tokenUsage || rateLimits || contextUsage ? { tokenUsage, rateLimits, contextUsage } : null
}

// Native model options are an allowlist, never a bridge for private adapter JSON.
function nativeOptionString(value: unknown, maximum: number, nonempty = true): value is string {
  return typeof value === 'string' && value.length <= maximum && (!nonempty || value.length > 0)
    && new TextEncoder().encode(value).length <= maximum
}

function nativeOptionPresence<T>(value: unknown, parse: (raw: unknown) => T | undefined): NativeOptionPresence<T> | undefined {
  if (!isRecord(value) || typeof value.present !== 'boolean') return undefined
  if (!value.present) return { present: false }
  const parsed = parse(value.value)
  return parsed === undefined ? undefined : { present: true, value: parsed }
}

function nativeOptionOwner(value: unknown): NativeModelOptionOwnership | undefined {
  if (!isRecord(value) || !nativeOptionString(value.chatId, 512) || !nativeOptionString(value.nativeSessionId, 512)
    || !nativeOptionString(value.executionHostId, 512) || !nativeOptionString(value.lifetime, 128)) return undefined
  return { chatId: value.chatId, nativeSessionId: value.nativeSessionId, executionHostId: value.executionHostId, lifetime: value.lifetime }
}

function nativeAutoTiers(value: unknown): CopilotAutoTierDescriptor[] | undefined {
  if (!Array.isArray(value) || value.length > 64) return undefined
  const seen = new Set<string>()
  const result: CopilotAutoTierDescriptor[] = []
  for (const tier of value) {
    if (!isRecord(tier) || !nativeOptionString(tier.id, 512) || seen.has(tier.id)
      || !nativeOptionString(tier.displayName, 256, false) || !nativeOptionString(tier.description, 2048, false)
      || !nativeOptionString(tier.type, 64) || !isRecord(tier.status) || typeof tier.status.enabled !== 'boolean'
      || (tier.status.reason !== undefined && !nativeOptionString(tier.status.reason, 128, false))
      || (tier.status.message !== undefined && !nativeOptionString(tier.status.message, 2048, false))) return undefined
    seen.add(tier.id)
    result.push({ id: tier.id, displayName: tier.displayName, description: tier.description, type: tier.type,
      status: { enabled: tier.status.enabled,
        ...(tier.status.reason !== undefined ? { reason: tier.status.reason as string } : {}),
        ...(tier.status.message !== undefined ? { message: tier.status.message as string } : {}) } })
  }
  return new TextEncoder().encode(JSON.stringify(result)).length <= 65536 ? result : undefined
}

export function sanitizeNativeModelOptions(value: unknown): NativeModelOptions | undefined {
  if (!isRecord(value) || !isRecord(value.autoRouting)) return undefined
  const raw = value.autoRouting
  const statuses: NativeOptionStatus[] = ['unknown', 'ready', 'invalid', 'unsupported']
  if (!statuses.includes(raw.catalogStatus as NativeOptionStatus) || !statuses.includes(raw.stateStatus as NativeOptionStatus)
    || typeof raw.available !== 'boolean' || typeof raw.requestPending !== 'boolean'
    || !nativeOptionString(raw.disabledCode, 128, false) || !nativeOptionString(raw.disabledReason, 2048, false)
    || !nativeOptionString(raw.lastError, 2048, false) || !['', 'pending', 'unchanged'].includes(raw.lastAckStatus as string)) return undefined
  const parseTier = (entry: unknown) => nativeOptionString(entry, 512) ? entry : undefined
  const parseNullableTier = (entry: unknown) => entry === null ? null : parseTier(entry)
  const eligibleTiers = nativeOptionPresence(raw.eligibleTiers, nativeAutoTiers)
  const providerDefault = nativeOptionPresence(raw.providerDefault, parseTier)
  const currentModel = nativeOptionPresence(raw.currentModel, parseTier)
  const effective = nativeOptionPresence(raw.effective, parseTier)
  const pending = nativeOptionPresence(raw.pending, parseNullableTier)
  const activating = nativeOptionPresence(raw.activating, parseNullableTier)
  const ownership = raw.ownership === undefined ? undefined : nativeOptionOwner(raw.ownership)
  if (!eligibleTiers || !providerDefault || !currentModel || !effective || !pending || !activating
    || (raw.ownership !== undefined && !ownership)) return undefined
  const autoRouting: CopilotAutoRoutingProjection = {
    ...(ownership ? { ownership } : {}), catalogStatus: raw.catalogStatus as NativeOptionStatus, stateStatus: raw.stateStatus as NativeOptionStatus,
    eligibleTiers, providerDefault, currentModel, effective, pending, activating,
    requestPending: raw.requestPending, available: raw.available, disabledCode: raw.disabledCode, disabledReason: raw.disabledReason,
    lastAckStatus: raw.lastAckStatus as CopilotAutoRoutingProjection['lastAckStatus'], lastError: raw.lastError,
  }
  return { autoRouting }
}

export function sanitizeManualCompaction(value: unknown): ManualCompactionAvailability | undefined {
  if (!isRecord(value) || typeof value.available !== 'boolean' || !isString(value.providerId)
    || !isString(value.modelId) || !isString(value.nativeSessionId)) return undefined
  if (value.available && (!value.providerId || !value.nativeSessionId)) return undefined
  return { available: value.available, providerId: value.providerId, modelId: value.modelId, nativeSessionId: value.nativeSessionId }
}

// Native sends each model catalogue once under a content id (top-level modelCatalogs) and chats reference it by
// acpSession.modelCatalogId. Each entry is sanitized once and shared by every chat that references it.
type ModelCatalogEntry = { availableModels: AcpModel[]; configOptions: AcpConfigOption[] }
// Native bounds it: a patch with modelCatalogsReset clears it first, keeping it equal to what native believes was sent.
const modelCatalogsById = new Map<string, ModelCatalogEntry>()
let missingModelCatalog = false
// The first catalogue id the last state sanitised referenced without having it, for the rejection log.
let missingModelCatalogId = ''

function sanitizeAcpModels(value: unknown): AcpModel[] {
  return Array.isArray(value)
    ? value.flatMap((model) => {
        const sanitized = sanitizeAcpModel(model)
        return sanitized ? [sanitized] : []
      })
    : []
}

function sanitizeAcpConfigOptions(value: unknown): AcpConfigOption[] {
  return Array.isArray(value)
    ? value.slice(0, 64).flatMap((option) => {
        const sanitized = sanitizeAcpConfigOption(option)
        return sanitized ? [sanitized] : []
      })
    : []
}

function rememberModelCatalogs(value: unknown, reset: boolean): void {
  missingModelCatalog = false
  missingModelCatalogId = ''
  if (reset) modelCatalogsById.clear()
  if (!isRecord(value)) return
  for (const [id, entry] of Object.entries(value)) {
    // Ids are content digests, so a known id already holds this content.
    if (!isRecord(entry) || modelCatalogsById.has(id)) continue
    modelCatalogsById.set(id, { availableModels: sanitizeAcpModels(entry.availableModels), configOptions: sanitizeAcpConfigOptions(entry.configOptions) })
  }
}

export function lastMissingModelCatalogId(): string {
  return missingModelCatalog ? missingModelCatalogId : ''
}

export function resetModelCatalogsForTests(): void {
  modelCatalogsById.clear()
}

/** Drops field copies of chats a pushed full state no longer lists (pulled snapshots may be overtaken, so not those). */
export function forgetRetainedChatFieldsExcept(chatIds: readonly string[]): void {
  const kept = new Set(chatIds.map((chatId) => chatId.trim()))
  for (const chatId of retainedChatFieldsByChatId.keys()) if (!kept.has(chatId)) retainedChatFieldsByChatId.delete(chatId)
}

export function resetRetainedChatFieldsForTests(): void {
  retainedChatFieldsByChatId.clear()
}

// Native leaves a chat's large fields out of a patch when this page already holds them (#947): a PNG customIcon
// with its data URL, and the live-session fields below, named 'acpSession.toolCalls' and so on. The chat's
// reusedFields maps a field to true (unchanged, omitted) or, for an array, to the number of leading entries kept
// from this page's copy, the patch carrying only the entries after them. reusedFieldsFrom names the copy's
// revision; retainedFieldsRevision asks the page to keep this patch's values under a new one. Raw values are
// kept, so a restored chat gives the sanitizer exactly what a patch carrying every field would have.
const RETAINED_ACP_SESSION_FIELDS = ['toolCalls', 'turnEvents', 'availableCommands', 'availableModes', 'diagnostics',
  'planEntries', 'nativeModelOptions', 'providerUsage', 'recentStderr'] as const
const RETAINED_CHAT_FIELDS = new Set<string>(['customIcon', ...RETAINED_ACP_SESSION_FIELDS.map((name) => `acpSession.${name}`)])
type RetainedChatFields = { revision: number; fields: Record<string, unknown> }
const retainedChatFieldsByChatId = new Map<string, RetainedChatFields>()

// A patched chat built on a copy this page lacks: the patch applies without it and the store pulls full state.
const MISSING_RETAINED_COPY = Symbol('missing retained copy')

function restoreRetainedChatFields(chat: unknown): unknown {
  if (!isRecord(chat) || !isString(chat.id)) return chat
  const chatId = chat.id.trim()
  const restored: Record<string, unknown> = { ...chat }
  const acp: Record<string, unknown> | undefined = isRecord(chat.acpSession) ? { ...chat.acpSession } : undefined
  if (acp) restored.acpSession = acp
  const ownerOf = (name: string) => name.startsWith('acpSession.') ? acp : restored
  const fieldOf = (name: string) => name.startsWith('acpSession.') ? name.slice('acpSession.'.length) : name
  if (chat.reusedFields !== undefined) {
    const known = retainedChatFieldsByChatId.get(chatId)
    // A copy this page never received or has since replaced (a lost patch, say). Native has moved its copy on,
    // so the page drops its own too; every later patch for this chat then skips it until the full state arrives.
    if (!isRecord(chat.reusedFields) || !known || known.revision !== chat.reusedFieldsFrom) {
      retainedChatFieldsByChatId.delete(chatId)
      return MISSING_RETAINED_COPY
    }
    for (const [name, reuse] of Object.entries(chat.reusedFields)) {
      const owner = ownerOf(name)
      const previous = known.fields[name]
      const rest = owner?.[fieldOf(name)]
      if (owner && RETAINED_CHAT_FIELDS.has(name) && reuse === true && previous !== undefined) {
        owner[fieldOf(name)] = previous
      } else if (owner && RETAINED_CHAT_FIELDS.has(name) && typeof reuse === 'number' && Number.isSafeInteger(reuse) && reuse > 0 &&
          Array.isArray(previous) && reuse <= previous.length && Array.isArray(rest)) {
        owner[fieldOf(name)] = [...previous.slice(0, reuse), ...rest]
      } else {
        retainedChatFieldsByChatId.delete(chatId)
        return MISSING_RETAINED_COPY
      }
    }
  }
  delete restored.reusedFields
  delete restored.reusedFieldsFrom
  delete restored.retainedFieldsRevision
  const revision = chat.retainedFieldsRevision
  if (typeof revision === 'number' && Number.isSafeInteger(revision)) {
    const fields: Record<string, unknown> = {}
    for (const name of RETAINED_CHAT_FIELDS) {
      const value = ownerOf(name)?.[fieldOf(name)]
      if (value !== undefined) fields[name] = value
    }
    retainedChatFieldsByChatId.set(chatId, { revision, fields })
  } else {
    retainedChatFieldsByChatId.delete(chatId)
  }
  return restored
}

export function sanitizeCppAcpSession(value: unknown): CppAcpSession | undefined {
  if (!isRecord(value)) return undefined
  const catalog = isString(value.modelCatalogId) ? modelCatalogsById.get(value.modelCatalogId) : undefined
  if (isString(value.modelCatalogId) && !catalog) {
    if (!missingModelCatalog) missingModelCatalogId = value.modelCatalogId
    missingModelCatalog = true
  }

  return {
    sessionId: isString(value.sessionId) ? value.sessionId : undefined,
    providerId: isString(value.providerId) ? value.providerId : undefined,
    protocolKind: isString(value.protocolKind) ? value.protocolKind : undefined,
    threadId: isString(value.threadId) ? value.threadId : undefined,
    idleCountdownStartsAtMs: typeof value.idleCountdownStartsAtMs === 'number' && Number.isFinite(value.idleCountdownStartsAtMs) ? value.idleCountdownStartsAtMs : undefined,
    idleShutdownAtMs: typeof value.idleShutdownAtMs === 'number' && Number.isFinite(value.idleShutdownAtMs) ? value.idleShutdownAtMs : undefined,
    idleShutdownTimeoutSeconds: typeof value.idleShutdownTimeoutSeconds === 'number' && Number.isFinite(value.idleShutdownTimeoutSeconds) ? value.idleShutdownTimeoutSeconds : undefined,
    running: typeof value.running === 'boolean' ? value.running : undefined,
    processing: typeof value.processing === 'boolean' ? value.processing : undefined,
    compacting: value.compacting === true,
    manualCompaction: sanitizeManualCompaction(value.manualCompaction),
    backgroundTaskCount: nonNegativeInteger(value.backgroundTaskCount) ?? 0,
    readySinceLastSelect: typeof value.readySinceLastSelect === 'boolean' ? value.readySinceLastSelect : undefined,
    attentionKind: sanitizeAcpAttentionKind(value.attentionKind),
    lifecycleState: isString(value.lifecycleState) ? value.lifecycleState : undefined,
    lastError: isString(value.lastError) ? value.lastError : undefined,
    recentStderr: isString(value.recentStderr) ? value.recentStderr : undefined,
    lastStopReason: isString(value.lastStopReason) ? value.lastStopReason : undefined,
    remoteStopForceAvailable: value.remoteStopForceAvailable === true || undefined,
    computePoolWait: isRecord(value.computePoolWait) && isString(value.computePoolWait.poolName)
      ? {
          poolName: value.computePoolWait.poolName,
          inUse: nonNegativeInteger(value.computePoolWait.inUse) ?? 0,
          limit: nonNegativeInteger(value.computePoolWait.limit) ?? 0,
          message: isString(value.computePoolWait.message) && value.computePoolWait.message ? value.computePoolWait.message : undefined,
          runAnyway: value.computePoolWait.runAnyway === true || undefined,
        }
      : undefined,
    timeoutStop: isRecord(value.timeoutStop) && isString(value.timeoutStop.label) && value.timeoutStop.label
      ? {
          label: value.timeoutStop.label,
          seconds: nonNegativeInteger(value.timeoutStop.seconds) ?? 0,
          ...(value.timeoutStop.kind === 'loop'
            ? {
                kind: 'loop' as const,
                channel: isString(value.timeoutStop.channel) ? value.timeoutStop.channel : '',
                count: nonNegativeInteger(value.timeoutStop.count) ?? 0,
                example: isString(value.timeoutStop.example) ? value.timeoutStop.example : '',
              }
            : value.timeoutStop.kind === 'tool' ? { kind: 'tool' as const } : {}),
        }
      : undefined,
    lastExitCode: typeof value.lastExitCode === 'number' && Number.isFinite(value.lastExitCode) ? value.lastExitCode : null,
    diagnostics: Array.isArray(value.diagnostics)
      ? value.diagnostics.flatMap((entry) => {
          const sanitized = sanitizeDiagnostic(entry)
          return sanitized ? [sanitized] : []
        })
      : [],
    agentInfo: sanitizeAgentInfo(value.agentInfo),
    toolCalls: Array.isArray(value.toolCalls)
      ? value.toolCalls.flatMap((toolCall) => {
          const sanitized = sanitizeToolCall(toolCall)
          return sanitized ? [sanitized] : []
        })
      : [],
    planSummary: stringOr(value.planSummary),
    planEntries: Array.isArray(value.planEntries)
      ? value.planEntries.flatMap((entry) => {
          const sanitized = sanitizePlanEntry(entry)
          return sanitized ? [sanitized] : []
        })
      : [],
    availableCommands: Array.isArray(value.availableCommands)
      ? value.availableCommands.flatMap((command) => {
          const sanitized = sanitizeAcpCommand(command)
          return sanitized ? [sanitized] : []
        })
      : [],
    availableModes: Array.isArray(value.availableModes)
      ? value.availableModes.flatMap((mode) => {
          const sanitized = sanitizeAcpMode(mode)
          return sanitized ? [sanitized] : []
        })
      : [],
    currentModeId: normalizeAcpApprovalMode(value.currentModeId),
    availableModels: catalog?.availableModels ?? sanitizeAcpModels(value.availableModels),
    nativeModelOptions: sanitizeNativeModelOptions(value.nativeModelOptions),
    configOptions: catalog?.configOptions ?? sanitizeAcpConfigOptions(value.configOptions),
    modelsLoading: booleanOr(value.modelsLoading),
    modelRefreshError: stringOr(value.modelRefreshError),
    currentModelId: normalizeAcpModelId(value.currentModelId),
    turnEvents: Array.isArray(value.turnEvents)
      ? value.turnEvents.flatMap((event) => {
          const sanitized = sanitizeTurnEvent(event)
          return sanitized ? [sanitized] : []
        })
      : [],
    turnUserMessageIndex: finiteNumberOr(value.turnUserMessageIndex, -1),
    turnAssistantMessageIndex: finiteNumberOr(value.turnAssistantMessageIndex, -1),
    turnSerial: finiteNumberOr(value.turnSerial, 0),
    queueHeld: booleanOr(value.queueHeld),
    providerSwitchOverride: value.providerSwitchOverride === 'warn' || value.providerSwitchOverride === 'disconnected' || value.providerSwitchOverride === 'stranded' || value.providerSwitchOverride === 'stranded-disconnected' ? value.providerSwitchOverride : 'none',
    unsentMessageIndices: Array.isArray(value.unsentMessageIndices) ? value.unsentMessageIndices.filter((index): index is number => typeof index === 'number' && Number.isSafeInteger(index) && index >= 0) : [],
    editableUnsentMessageIndices: Array.isArray(value.editableUnsentMessageIndices) ? value.editableUnsentMessageIndices.filter((index): index is number => typeof index === 'number' && Number.isSafeInteger(index) && index >= 0) : [],
    recoverableUnsentMessageIndices: Array.isArray(value.recoverableUnsentMessageIndices) ? value.recoverableUnsentMessageIndices.filter((index): index is number => typeof index === 'number' && Number.isSafeInteger(index) && index >= 0) : [],
    queuedPrompts: Array.isArray(value.queuedPrompts)
      ? value.queuedPrompts.flatMap((prompt) => {
          const sanitized = sanitizeQueuedPrompt(prompt)
          return sanitized ? [sanitized] : []
        })
      : [],
    pendingDirectPrompts: Array.isArray(value.pendingDirectPrompts)
      ? value.pendingDirectPrompts.flatMap((prompt) => {
          const sanitized = sanitizeQueuedPrompt(prompt)
          return sanitized ? [sanitized] : []
        })
      : [],
    unsentDirectPrompts: Array.isArray(value.unsentDirectPrompts)
      ? value.unsentDirectPrompts.flatMap((prompt) => {
          const sanitized = sanitizeQueuedPrompt(prompt)
          return sanitized ? [sanitized] : []
        })
      : [],
    waitIsStale: Boolean(value.waitIsStale),
    waitStaleReason: stringOr(value.waitStaleReason),
    waitSeconds: finiteNumberOr(value.waitSeconds, 0),
    limitResetsAt: nonNegativeInteger(value.limitResetsAt) ?? 0,
    pendingPermission: sanitizePendingPermission(value.pendingPermission),
    pendingUserInput: sanitizePendingUserInput(value.pendingUserInput),
    providerUsage: sanitizeProviderUsage(value.providerUsage),
  }
}

export function sanitizeGoalStatus(value: unknown): GoalStatus {
  if (value === 'active' || value === 'complete' || value === 'blocked' || value === 'paused') return value
  return 'active'
}

export function sanitizeCppGoal(value: unknown): CppGoal | null {
  if (!isRecord(value)) return null
  const id = stringOr(value.id).trim()
  if (!id) return null
  return {
    id,
    objective: stringOr(value.objective),
    status: sanitizeGoalStatus(value.status),
    tokenBudget: finiteNumberOr(value.tokenBudget, 0),
    tokensUsed: finiteNumberOr(value.tokensUsed, 0),
    blockedTurnCount: finiteNumberOr(value.blockedTurnCount, 0),
    lastBlocker: isString(value.lastBlocker) ? value.lastBlocker : undefined,
    lastBlockerKind: isString(value.lastBlockerKind) ? value.lastBlockerKind : undefined,
    lastDiagnostic: isString(value.lastDiagnostic) ? value.lastDiagnostic : undefined,
    lastDecisionSource: isString(value.lastDecisionSource) ? value.lastDecisionSource : undefined,
    pendingContinuation: value.pendingContinuation === true,
    completedItems: Array.isArray(value.completedItems) ? value.completedItems.filter(isString) : undefined,
    remainingItems: Array.isArray(value.remainingItems) ? value.remainingItems.filter(isString) : undefined,
    currentStep: isString(value.currentStep) ? value.currentStep : undefined,
    lastVerification: isString(value.lastVerification) ? value.lastVerification : undefined,
    lastNextPrompt: isString(value.lastNextPrompt) ? value.lastNextPrompt : undefined,
    sameNextPromptCount: finiteNumberOr(value.sameNextPromptCount, 0),
    loopCount: finiteNumberOr(value.loopCount, 0),
    createdAt: stringOr(value.createdAt),
    updatedAt: stringOr(value.updatedAt),
    executionOwner: value.executionOwner === 'provider' ? 'provider' : 'uam',
    workerModelId: isString(value.workerModelId) ? value.workerModelId : '',
    reviewerModelId: isString(value.reviewerModelId) ? value.reviewerModelId : '',
    providerCommand: isString(value.providerCommand) ? value.providerCommand : '',
  }
}

/** Detected workspace icons are display-only PNG, SVG or ICO data shown through <img>; the value only keys failed-image fallback. */
function sanitizeProjectIcon(value: unknown, folderId: string): CustomIcon | undefined {
  return typeof value === 'string' && value.length <= 350000 && /^data:image\/(?:png|svg\+xml|x-icon);base64,[A-Za-z0-9+/]+={0,2}$/.test(value)
    ? { type: 'png', value: `project-icon:${folderId}`, dataUrl: value }
    : undefined
}

export function sanitizeCppFolder(value: unknown): CppFolder | null {
  if (!isRecord(value)) return null
  const id = stringOr(value.id).trim()
  if (!id) return null
  return {
    id,
    title: stringOr(value.title, 'Untitled'),
    // A chosen icon wins; otherwise the workspace's own website or app icon (PNG, SVG or ICO), when native found one.
    customIcon: sanitizeCustomIcon(value.customIcon) ?? sanitizeProjectIcon(value.projectIcon, id),
    directory: stringOr(value.directory),
    collapsed: booleanOr(value.collapsed),
    executionHostId: stringOr(value.executionHostId).trim() || 'local',
    missing: booleanOr(value.missing),
  }
}

/** Native branch override boundary: undefined is invalid/absent, empty means explicit HEAD. */
export function sanitizeGitBaseBranch(value: unknown): string | undefined {
  if (typeof value !== 'string' || /[\u0000-\u001f\u007f]/.test(value) || new TextEncoder().encode(value).length > 255) return undefined
  return value.replace(/^ +| +$/g, '')
}

export function sanitizeCppChat(value: unknown): CppChat | null {
  if (!isRecord(value)) return null
  const id = stringOr(value.id).trim()
  if (!id) return null
  return {
    gitBaseBranch: value.gitBaseBranch === null ? null : sanitizeGitBaseBranch(value.gitBaseBranch),
    id,
    executionHostId: stringOr(value.executionHostId).trim() || 'local',
    remoteRecoveryEnabled: booleanOr(value.remoteRecoveryEnabled, false),
    remoteRecoveryState: stringOr(value.remoteRecoveryState),
    title: stringOr(value.title, 'Untitled'),
    customIcon: sanitizeCustomIcon(value.customIcon),
    folderId: stringOr(value.folderId),
    pinned: booleanOr(value.pinned),
    providerId: stringOr(value.providerId, DEFAULT_PROVIDER_ID),
    temporaryParentChatId: isString(value.temporaryParentChatId) ? value.temporaryParentChatId : undefined,
    sideCleanupRequested: booleanOr(value.sideCleanupRequested),
    parentChatId: isString(value.parentChatId) ? value.parentChatId : undefined,
    branchRootChatId: isString(value.branchRootChatId) ? value.branchRootChatId : undefined,
    branchFromMessageIndex: Math.trunc(finiteNumberOr(value.branchFromMessageIndex, -1)),
    branchMessageEdited: booleanOr(value.branchMessageEdited),
    modelId: normalizeAcpModelId(value.modelId),
    reviewerModelId: normalizeAcpModelId(value.reviewerModelId),
    reasoningEffort: normalizeCodexReasoningEffort(value.reasoningEffort),
    ...(isRecord(value.providerOptionChoices) ? { providerOptionChoices: Object.fromEntries(Object.entries(value.providerOptionChoices).filter((entry): entry is [string, string] => isString(entry[1]))) } : {}),
    serviceTier: normalizeCodexServiceTier(value.serviceTier),
    serviceTierExplicit: booleanOr(value.serviceTierExplicit, normalizeCodexServiceTier(value.serviceTier) !== ''),
    approvalMode: normalizeAgentMode(value.approvalMode),
    uamAgentId: stringOr(value.uamAgentId).trim() || 'build',
    ...(CUSTOM_ACP_ENABLED && isString(value.customAcpAgentId) && value.customAcpAgentId.trim() ? { customAcpAgentId: value.customAcpAgentId.trim() } : {}),
    uamControlEnabled: booleanOr(value.uamControlEnabled),
    commandSafetyTier: normalizeCommandSafetyTier(
      isString(value.commandSafetyTier)
        ? value.commandSafetyTier
        : booleanOr(value.autoApproveCommands) || stringOr(value.approvalMode).trim() === 'yolo' ? 'yolo' : 'off'
    ),
    computerUseEnabled: booleanOr(value.computerUseEnabled),
    computerUseBackend: value.computerUseBackend === 'provider' || value.computerUseBackend === 'uam' ? value.computerUseBackend : 'auto',
    computerUseEffectiveBackend: value.computerUseEffectiveBackend === 'provider' ? 'provider' : 'uam',
    computerUseProviderAvailable: booleanOr(value.computerUseProviderAvailable),
    computerUseTargetKind: value.computerUseTargetKind === 'screen' ? 'screen' : 'window',
    computerUseTargetId: stringOr(value.computerUseTargetId),
    computerUseTargetTitle: stringOr(value.computerUseTargetTitle),
    computerUseTargetInputMode: value.computerUseTargetInputMode === 'background' ? 'background' : 'foreground',
    computerUse: isRecord(value.computerUse)
      ? {
          enabled: booleanOr(value.computerUse.enabled),
          state: value.computerUse.state === 'armed' || value.computerUse.state === 'paused' || value.computerUse.state === 'stopped' ? value.computerUse.state : 'running',
          history: Array.isArray(value.computerUse.history)
            ? value.computerUse.history.flatMap((entry) => isRecord(entry) ? [{
                time: stringOr(entry.time),
                action: stringOr(entry.action),
                status: stringOr(entry.status),
                detail: stringOr(entry.detail),
              }] : [])
            : [],
        }
      : undefined,
    memoryEnabled: memoryEnabledForLevel(value.memoryLevel, booleanOr(value.memoryEnabled, true)),
    memoryLevel: normalizeMemoryLevel(value.memoryLevel, booleanOr(value.memoryEnabled, true)),
    memoryLevelInForce: isString(value.memoryLevelInForce) ? normalizeMemoryLevel(value.memoryLevelInForce, true, false) : undefined,
    smallModelMode: booleanOr(value.smallModelMode),
    memoryLastProcessedMessageCount: finiteNumberOr(value.memoryLastProcessedMessageCount, 0),
    memoryLastProcessedAt: isString(value.memoryLastProcessedAt) ? value.memoryLastProcessedAt : undefined,
    workspaceDirectory: isString(value.workspaceDirectory) ? value.workspaceDirectory : undefined,
    workspaceIsolationKind: isString(value.workspaceIsolationKind) ? value.workspaceIsolationKind : undefined,
    workspaceSourceDirectory: isString(value.workspaceSourceDirectory) ? value.workspaceSourceDirectory : undefined,
    workspaceBaseRef: isString(value.workspaceBaseRef) ? value.workspaceBaseRef : undefined,
    workspaceBranchName: isString(value.workspaceBranchName) ? value.workspaceBranchName : undefined,
    pendingGitBranch: isString(value.pendingGitBranch) ? value.pendingGitBranch : undefined,
    routingMode: value.routingMode === 'automatic' ? 'automatic' : 'explicit',
    routingSourceFolderId: isString(value.routingSourceFolderId) ? value.routingSourceFolderId : undefined,
    routingSourceDirectory: isString(value.routingSourceDirectory) ? value.routingSourceDirectory : undefined,
    routingAssignedConnectionIdentity: isString(value.routingAssignedConnectionIdentity) ? value.routingAssignedConnectionIdentity : undefined,
    routingAssignedProviderConfigurationIdentity: isString(value.routingAssignedProviderConfigurationIdentity) ? value.routingAssignedProviderConfigurationIdentity : undefined,
    routingWaitReason: isString(value.routingWaitReason) ? value.routingWaitReason : undefined,
    routingWaitHosts: sanitizeRoutingWaitHosts(value.routingWaitHosts),
    routingReservationPending: booleanOr(value.routingReservationPending),
    routingUnresolvedReservation: booleanOr(value.routingUnresolvedReservation),

    workspaceWorktreeDirectory: isString(value.workspaceWorktreeDirectory) ? value.workspaceWorktreeDirectory : undefined,
    importedReadOnly: booleanOr(value.importedReadOnly),
    createdAt: stringOr(value.createdAt),
    updatedAt: stringOr(value.updatedAt),
    interactionAt: isString(value.interactionAt) ? value.interactionAt : undefined,
    lastOpenedAt: isString(value.lastOpenedAt) ? value.lastOpenedAt : undefined,
    attentionRevision: isString(value.attentionRevision) ? value.attentionRevision : undefined,
    attentionSource: isString(value.attentionSource) ? value.attentionSource : undefined,
    settledAt: isString(value.settledAt) && value.settledAt ? value.settledAt : undefined,
    snoozedUntilMs: Number.isSafeInteger(value.snoozedUntilMs) && (value.snoozedUntilMs as number) >= 0 && (value.snoozedUntilMs as number) <= 8_640_000_000_000_000 ? value.snoozedUntilMs as number : 0,
    messageCount: typeof value.messageCount === 'number' && Number.isSafeInteger(value.messageCount) && value.messageCount >= 0 ? value.messageCount : undefined,
    subagentParentChatId: isString(value.subagentParentChatId) ? value.subagentParentChatId : undefined,
    subagentParentCreatedAt: isString(value.subagentParentCreatedAt) ? value.subagentParentCreatedAt : undefined,
    createdByChatId: isString(value.createdByChatId) && value.createdByChatId ? value.createdByChatId : undefined,
    automationTokenName: isString(value.automationTokenName) && value.automationTokenName ? value.automationTokenName : undefined,
    automationGitPermission: isString(value.automationGitPermission) && value.automationGitPermission ? value.automationGitPermission : undefined,
    automationMaxIterations: typeof value.automationMaxIterations === 'number' && Number.isSafeInteger(value.automationMaxIterations) && value.automationMaxIterations > 0 ? value.automationMaxIterations : undefined,
    automationPendingPrompt: isString(value.automationPendingPrompt) && value.automationPendingPrompt ? value.automationPendingPrompt : undefined,
    managedSubagentCount: typeof value.managedSubagentCount === 'number' && Number.isSafeInteger(value.managedSubagentCount) && value.managedSubagentCount >= 0 ? value.managedSubagentCount : 0,
    managedSubagentRevision: typeof value.managedSubagentRevision === 'number' && Number.isSafeInteger(value.managedSubagentRevision) && value.managedSubagentRevision >= 0 ? value.managedSubagentRevision : 0,
    messagesDigest: isString(value.messagesDigest) ? value.messagesDigest : undefined,
    messages: Array.isArray(value.messages)
      ? value.messages.flatMap((message) => {
          const sanitized = sanitizeCppMessage(message)
          return sanitized ? [sanitized] : []
        })
      : undefined,
    cliTerminal: sanitizeCppCliTerminal(value.cliTerminal),
    acpSession: sanitizeCppAcpSession(value.acpSession),
    activeGoalId: isString(value.activeGoalId) ? value.activeGoalId : null,
    goals: Array.isArray(value.goals)
      ? value.goals.flatMap((goal) => {
          const sanitized = sanitizeCppGoal(goal)
          return sanitized ? [sanitized] : []
        })
      : undefined,
  }
}

export function sanitizeCppProvider(value: unknown): CppProvider | null {
  if (!isRecord(value)) return null
  const id = stringOr(value.id).trim()
  if (!id) return null
  return {
    id,
    name: stringOr(value.name, id),
    shortName: stringOr(value.shortName, stringOr(value.name, id)),
    outputMode: isString(value.outputMode) ? value.outputMode : undefined,
    supportsCli: typeof value.supportsCli === 'boolean' ? value.supportsCli : undefined,
    supportsStructured: typeof value.supportsStructured === 'boolean' ? value.supportsStructured : undefined,
    structuredProtocol: isString(value.structuredProtocol) ? value.structuredProtocol : undefined,
    structuredPermissionControl: value.structuredPermissionControl === 'uam' ? 'uam' : 'provider',
    terminalPermissionControl: 'provider',
    npmPackageName: isString(value.npmPackageName) ? value.npmPackageName.trim() : undefined,
    nativeGoalCommand: isString(value.nativeGoalCommand) ? value.nativeGoalCommand.trim() : undefined,
    supportsNativeSteering: value.supportsNativeSteering === true,
  }
}

export function sanitizeCliDebugTerminal(value: unknown): CppCliDebugTerminal | null {
  if (!isRecord(value)) return null
  const terminalId = stringOr(value.terminalId)
  if (!terminalId) return null
  return {
    terminalId,
    frontendChatId: stringOr(value.frontendChatId),
    sourceChatId: stringOr(value.sourceChatId),
    attachedSessionId: stringOr(value.attachedSessionId),
    providerId: stringOr(value.providerId),
    nativeSessionId: stringOr(value.nativeSessionId),
    processId: stringOr(value.processId),
    running: booleanOr(value.running),
    uiAttached: booleanOr(value.uiAttached),
    lifecycleState: isString(value.lifecycleState) ? value.lifecycleState : undefined,
    turnState: isString(value.turnState) ? value.turnState : 'idle',
    inputReady: booleanOr(value.inputReady),
    generationInProgress: booleanOr(value.generationInProgress),
    lastUserInputAt: finiteNumberOr(value.lastUserInputAt, 0),
    lastAiOutputAt: finiteNumberOr(value.lastAiOutputAt, 0),
    lastPolledAt: finiteNumberOr(value.lastPolledAt, 0),
    lastError: stringOr(value.lastError),
  }
}

export function sanitizeCliDebugState(value: unknown): CppCliDebugState | undefined {
  if (!isRecord(value)) return undefined
  const terminals = Array.isArray(value.terminals)
    ? value.terminals.flatMap((terminal) => {
        const sanitized = sanitizeCliDebugTerminal(terminal)
        return sanitized ? [sanitized] : []
      })
    : []

  return {
    selectedChatId: isString(value.selectedChatId) ? value.selectedChatId : null,
    terminalCount: finiteNumberOr(value.terminalCount, terminals.length),
    runningTerminalCount: finiteNumberOr(value.runningTerminalCount, terminals.filter((terminal) => terminal.running).length),
    busyTerminalCount: finiteNumberOr(value.busyTerminalCount, terminals.filter((terminal) => terminal.turnState === 'busy').length),
    terminals,
  }
}

export function sanitizeGitWorktreeStatus(value: unknown): GitWorktreeStatus | null {
  if (!isRecord(value)) return null
  return {
    isGitRepository: booleanOr(value.isGitRepository),
    isSvnWorkspace: booleanOr(value.isSvnWorkspace),
    managedRepository: booleanOr(value.managedRepository),
    isolated: booleanOr(value.isolated),
    sourceDirty: booleanOr(value.sourceDirty),
    worktreeDirty: booleanOr(value.worktreeDirty),
    worktreeMissing: booleanOr(value.worktreeMissing),
    sourceDirectory: stringOr(value.sourceDirectory),
    worktreeDirectory: stringOr(value.worktreeDirectory),
    branchName: stringOr(value.branchName),
    baseRef: stringOr(value.baseRef),
    warning: stringOr(value.warning),
    error: stringOr(value.error),
  }
}

export function sanitizeGitWorktreeResult(value: unknown): GitWorktreeResult {
  if (!isRecord(value)) {
    return { ok: false, message: 'Invalid worktree response.', patchPath: '' }
  }
  return {
    ok: booleanOr(value.ok, true),
    status: sanitizeGitWorktreeStatus(value.status) ?? undefined,
    message: stringOr(value.message),
    patchPath: stringOr(value.patchPath),
  }
}

export function failedGitWorktreeResult(message: string): GitWorktreeResult {
  return { ok: false, message, patchPath: '' }
}

export function cefPayloadOrRawResponse<T>(response: { data?: T }): unknown {
  return response.data ?? response
}

export const ACP_APPROVAL_MODE_IDS = ['default', 'acceptEdits', 'plan'] as const
export const AGENT_MODE_IDS = ['default', 'plan'] as const

export function sanitizeVcsType(value: unknown): VcsType {
  return value === 'svn' ? 'svn' : 'git'
}

export function sanitizeVcsConflict(value: unknown): VcsConflict | undefined {
  if (!isRecord(value) || !stringOr(value.directory)) return undefined
  const { follow } = value
  return {
    directory: stringOr(value.directory),
    gitPath: stringOr(value.gitPath),
    svnPath: stringOr(value.svnPath),
    follow: follow === 'git' || follow === 'svn' || follow === 'svn-git' ? follow : '',
  }
}

export function sanitizeVcsCommitStatus(value: unknown): VcsCommitStatus | null {
  if (!isRecord(value)) return null
  const conflict = sanitizeVcsConflict(value.conflict)
  return {
    ...(conflict ? { conflict } : {}),
    available: booleanOr(value.available),
    vcsTypes: Array.isArray(value.vcsTypes)
      ? value.vcsTypes.map(sanitizeVcsType).filter((candidate, index, all) => all.indexOf(candidate) === index)
      : [],
    activeVcsType: sanitizeVcsType(value.activeVcsType),
    workspaceDirectory: stringOr(value.workspaceDirectory),
    branchOrRevision: stringOr(value.branchOrRevision),
    ...(typeof value.svnLocation === 'string' && value.svnLocation.startsWith('^/') ? { svnLocation: value.svnLocation } : {}),
    changedFiles: Array.isArray(value.changedFiles)
      ? value.changedFiles.flatMap((file) => {
          if (!isRecord(file)) return []
          const path = stringOr(file.path)
          return path
            ? [{
                path,
                status: stringOr(file.status),
                staged: booleanOr(file.staged),
                additions: finiteNumberOr(file.additions, 0),
                deletions: finiteNumberOr(file.deletions, 0),
                binary: booleanOr(file.binary),
                contentFingerprint: stringOr(file.contentFingerprint),
                ...(file.external === true ? { external: true } : {}),
                ...(Array.isArray(file.commitWith) ? { commitWith: file.commitWith.filter((path): path is string => typeof path === 'string') } : {}),
                ...(typeof file.commitBlocked === 'string' && file.commitBlocked ? { commitBlocked: file.commitBlocked } : {}),
                ...(file.folder === true ? { folder: true } : {}),
                ...(file.wholeFolder === true ? { wholeFolder: true } : {}),
                ...(file.blocksIncoming === true ? { blocksIncoming: true } : {}),
              }]
            : []
        })
      : [],
    lineStatsReady: typeof value.lineStatsReady === 'boolean' ? value.lineStatsReady : true,
    baselineUnavailable: value.baselineUnavailable === true,
    mergeInProgress: value.mergeInProgress === true,
    detachedHead: value.detachedHead === true,
    capabilities: Array.isArray(value.capabilities) ? value.capabilities.filter((capability): capability is string => typeof capability === 'string') : [],
    localSnapshot: sanitizeVcsLocalSnapshot(value.localSnapshot),
    ...(VCS_ADAPTERS_ENABLED ? sanitizeVcsAdapterFields(value) : {}),
    warning: stringOr(value.warning),
    error: stringOr(value.error),
  }
}

function sanitizeVcsAdapterChoice(value: unknown): VcsAdapterChoice | null {
  return isRecord(value) && typeof value.id === 'string' && value.id && typeof value.name === 'string' && value.name ? { id: value.id, name: value.name } : null
}

/** The opt-in external systems: only present when the reply carries them, so Git and SVN statuses keep their shape. */
function sanitizeVcsAdapterFields(value: Record<string, unknown>): Pick<VcsCommitStatus, 'adapters' | 'adapter' | 'notices'> {
  const adapters = Array.isArray(value.adapters) ? value.adapters.map(sanitizeVcsAdapterChoice).filter((choice): choice is VcsAdapterChoice => choice !== null) : []
  const adapter = sanitizeVcsAdapterChoice(value.adapter)
  const notices = Array.isArray(value.notices) ? value.notices.filter((line): line is string => typeof line === 'string' && line.length > 0) : []
  return { ...(adapters.length ? { adapters } : {}), ...(adapter ? { adapter } : {}), ...(notices.length ? { notices } : {}) }
}

function sanitizeVcsLocalSnapshot(value: unknown): VcsCommitStatus['localSnapshot'] {
  if (!isRecord(value) || (value.sourceKind !== 'svn' && value.sourceKind !== 'folder')) return undefined
  return {
    sourceKind: value.sourceKind,
    sourceDirectory: stringOr(value.sourceDirectory),
    sourceCapabilities: Array.isArray(value.sourceCapabilities) ? value.sourceCapabilities.filter((capability): capability is string => typeof capability === 'string') : [],
  }
}

export function sanitizeVcsHistoryPage(value: unknown): VcsHistoryPage | null {
  if (!isRecord(value) || !Array.isArray(value.entries)) return null
  return {
    entries: value.entries.flatMap((entry) => {
      if (!isRecord(entry)) return []
      const revision = stringOr(entry.revision)
      return revision
        ? [{
            revision,
            author: stringOr(entry.author),
            date: stringOr(entry.date),
            message: stringOr(entry.message),
            paths: Array.isArray(entry.paths)
              ? entry.paths.flatMap((path) => isRecord(path) && stringOr(path.path)
                  ? [{ action: stringOr(path.action), path: stringOr(path.path), kind: stringOr(path.kind), copyFromPath: stringOr(path.copyFromPath), copyFromRevision: stringOr(path.copyFromRevision) }]
                  : [])
              : [],
            pathsOmitted: finiteNumberOr(entry.pathsOmitted, 0),
          }]
        : []
    }),
    next: stringOr(value.next),
    workingRevision: stringOr(value.workingRevision),
    location: stringOr(value.location),
    repositoryRoot: stringOr(value.repositoryRoot),
    repositoryUuid: stringOr(value.repositoryUuid),
  }
}

export function sanitizeVcsOriginReply(value: unknown): VcsOriginReply | null {
  if (!isRecord(value)) return null
  return {
    branchPath: stringOr(value.branchPath),
    originPath: stringOr(value.originPath),
    copyRevision: stringOr(value.copyRevision),
    originRevision: stringOr(value.originRevision),
    behindRevisions: Array.isArray(value.behindRevisions) ? value.behindRevisions.filter((revision): revision is string => typeof revision === 'string' && /^\d+$/.test(revision)) : [],
    mergesRecorded: value.mergesRecorded === true,
    behindFromLog: value.behindFromLog === true,
    page: sanitizeVcsHistoryPage(value.page) ?? { entries: [], next: '', workingRevision: '', location: '', repositoryRoot: '', repositoryUuid: '' },
  }
}

/** A repository-relative folder: no leading or trailing slash and no empty, `.` or `..` segment. */
export function isSvnLayoutFolder(value: string): boolean {
  // eslint-disable-next-line no-control-regex
  return value.length > 0 && value.length <= 512 && !/[\u0000-\u001f\u007f\\]/.test(value) && value.split('/').every((segment) => segment !== '' && segment !== '.' && segment !== '..')
}

/** Complete, unique entries only; `undefined` when any entry is unusable so a bad list is never half-applied. */
export function sanitizeSvnRepositoryLayouts(value: unknown): SvnRepositoryLayout[] | undefined {
  if (!Array.isArray(value) || value.length > 64) return undefined
  const layouts: SvnRepositoryLayout[] = []
  for (const item of value) {
    if (!isRecord(item)) return undefined
    const repository = stringOr(item.repository).trim().replace(/(.)\/+$/, '$1')
    const layout = { repository, trunk: stringOr(item.trunk).trim(), branches: stringOr(item.branches).trim(), tags: stringOr(item.tags).trim() }
    // eslint-disable-next-line no-control-regex
    if (!repository || repository.length > 512 || /[\u0000-\u0020\u007f]/.test(repository) || !isSvnLayoutFolder(layout.trunk) || !isSvnLayoutFolder(layout.branches) || !isSvnLayoutFolder(layout.tags)) return undefined
    if (layouts.some((other) => other.repository.toLowerCase() === repository.toLowerCase())) return undefined
    layouts.push(layout)
  }
  return layouts
}

/** Absolute local directories in SVN-through-Git mode; an invalid list is rejected whole, as native would. */
export function sanitizeSvnGitMirrorWorkspaces(value: unknown): string[] | undefined {
  if (!Array.isArray(value) || value.length > 64) return undefined
  const directories: string[] = []
  for (const item of value) {
    if (typeof item !== 'string' || !item.trim() || item.length > 4096 || /[\u0000-\u001f\u007f]/.test(item)) return undefined
    if (!directories.includes(item)) directories.push(item)
  }
  return directories
}

/** Remembered Git or SVN choices, one per computer and working copy; an invalid list is rejected whole, as native would. */
export function sanitizeVcsWorkspaceChoices(value: unknown): VcsWorkspaceChoice[] | undefined {
  if (!Array.isArray(value) || value.length > 256) return undefined
  const choices: VcsWorkspaceChoice[] = []
  for (const item of value) {
    if (!isRecord(item) || (item.vcsType !== 'git' && item.vcsType !== 'svn')) return undefined
    const directory = stringOr(item.directory)
    // eslint-disable-next-line no-control-regex
    if (!directory.trim() || directory.length > 4096 || /[\u0000-\u001f\u007f]/.test(directory)) return undefined
    choices.push({ executionHostId: stringOr(item.executionHostId) || 'local', directory, vcsType: item.vcsType })
  }
  return choices
}

function svnRevisionNumber(value: unknown): number {
  return typeof value === 'number' && Number.isSafeInteger(value) && value >= 0 ? value : 0
}

export function stringList(value: unknown): string[] {
  return Array.isArray(value) ? value.filter((item): item is string => typeof item === 'string' && item.length > 0) : []
}

export function sanitizeSvnMirrorState(value: unknown, fallbackError = ''): SvnMirrorState {
  const record = isRecord(value) ? value : {}
  const ok = record.ok !== false
  const rebaseRequired = ok && record.rebaseRequired === true
  return {
    ok,
    error: ok ? '' : stringOr(record.error) || fallbackError,
    mirror: ok && record.mirror === true,
    svnPath: stringOr(record.svnPath),
    upstream: stringOr(record.upstream),
    branch: stringOr(record.branch),
    revision: svnRevisionNumber(record.revision),
    rebaseRequired,
    // An older native side names only the upstream.
    rebaseCommand: rebaseRequired ? stringOr(record.rebaseCommand) || `git rebase ${stringOr(record.upstream)}` : '',
    commits: record.rebaseRequired === true ? [] : Array.isArray(record.commits) ? record.commits.flatMap((commit): SvnMirrorCommit[] => {
      if (!isRecord(commit) || typeof commit.commit !== 'string' || !commit.commit) return []
      return [{ commit: commit.commit, subject: stringOr(commit.subject), files: stringList(commit.files) }]
    }) : [],
  }
}

export function sanitizeSvnMirrorPullResult(value: unknown, fallbackError = ''): SvnMirrorPullResult {
  const record = isRecord(value) ? value : {}
  const ok = record.ok !== false
  return {
    ok,
    error: ok ? '' : stringOr(record.error) || fallbackError,
    imported: Array.isArray(record.imported) ? record.imported.filter((revision): revision is number => typeof revision === 'number' && Number.isSafeInteger(revision) && revision > 0) : [],
    revision: svnRevisionNumber(record.revision),
    warning: ok ? stringOr(record.warning) : '',
  }
}

export function sanitizeSvnMirrorPublishResult(value: unknown, fallbackError = ''): SvnMirrorPublishResult {
  const record = isRecord(value) ? value : {}
  const ok = record.ok !== false
  return {
    ok,
    error: ok ? '' : stringOr(record.error) || fallbackError,
    published: Array.isArray(record.published) ? record.published.flatMap((entry) => isRecord(entry) && typeof entry.commit === 'string' && entry.commit ? [{ commit: entry.commit, revision: svnRevisionNumber(entry.revision) }] : []) : [],
    changed: record.changed === true,
  }
}

export function sanitizeVcsCommitResult(value: unknown): VcsCommitResult {
  if (!isRecord(value)) {
    return { ok: false, message: '', error: 'Invalid VCS commit response.' }
  }
  return {
    ok: booleanOr(value.ok),
    status: sanitizeVcsCommitStatus(value.status) ?? undefined,
    message: stringOr(value.message),
    error: stringOr(value.error),
  }
}

// ---------------------------------------------------------------------------
// CLI version manager sanitisers
// ---------------------------------------------------------------------------

export const emptyCliVersionManager: CliVersionManager = {
  providers: [],
}

export function sanitizeCliVersionProviderState(value: unknown): CliVersionProviderState | null {
  if (!isRecord(value)) return null
  const providerId = stringOr(value.providerId, DEFAULT_PROVIDER_ID).trim()
  if (!providerId) return null
  const status = stringOr(value.status)
  const normalizedStatus: CliVersionProviderState['status'] =
    status === 'checking' ||
    status === 'installing' ||
    status === 'verified' ||
    status === 'untested' ||
    status === 'untested-newer' ||
    status === 'known-incompatible' ||
    status === 'unavailable' ||
    status === 'provider-managed' ||
    status === 'unknown'
      ? status
      : 'unknown'
  const installMethod = stringOr(value.installMethod)
  const normalizedInstallMethod: NonNullable<CliVersionProviderState['installMethod']> =
    installMethod === 'homebrew-formula' || installMethod === 'homebrew-cask' || installMethod === 'winget' || installMethod === 'unknown'
      ? installMethod
      : 'npm'
  const lastInstallStatus = stringOr(value.lastInstallStatus)
  const normalizedLastInstallStatus: NonNullable<CliVersionProviderState['lastInstallStatus']> =
    lastInstallStatus === 'running' ||
    lastInstallStatus === 'awaiting-verification' ||
    lastInstallStatus === 'succeeded' ||
    lastInstallStatus === 'failed'
      ? lastInstallStatus
      : 'none'

  return {
    providerId,
    ...(stringOr(value.executionHostId).trim() ? { executionHostId: stringOr(value.executionHostId).trim(), executionHostName: stringOr(value.executionHostName).trim() } : {}),
    routingConnectionIdentity: isString(value.routingConnectionIdentity) ? value.routingConnectionIdentity.slice(0, 128) : undefined,
    routingProviderConfigurationIdentity: isString(value.routingProviderConfigurationIdentity) ? value.routingProviderConfigurationIdentity.slice(0, 128) : undefined,
    installedVersion: stringOr(value.installedVersion),
    selectedVersion: stringOr(value.selectedVersion),
    availableVersions: Array.isArray(value.availableVersions)
      ? value.availableVersions.flatMap((option) => {
          if (!isRecord(option)) return []
          const version = stringOr(option.version).trim()
          return version ? [{ version, preferred: booleanOr(option.preferred) }] : []
        })
      : [],
    preferredVersion: stringOr(value.preferredVersion),
    ...(typeof value.canInstall === 'boolean' ? { canInstall: value.canInstall } : {}),
    verifiedVersion: stringOr(value.verifiedVersion),
    verifiedAt: stringOr(value.verifiedAt),
    status: normalizedStatus,
    message: stringOr(value.message),
    checkError: stringOr(value.checkError),
    running: booleanOr(value.running),
    ...(value.checkQueued === true ? { checkQueued: true } : {}),
    blockingChatIds: Array.isArray(value.blockingChatIds) ? value.blockingChatIds.filter((id): id is string => typeof id === 'string') : [],
    installMethod: normalizedInstallMethod,
    ...(stringOr(value.ownUpdateCommand) ? { ownUpdateCommand: stringOr(value.ownUpdateCommand) } : {}),
    lastInstallStatus: normalizedLastInstallStatus,
    ...(typeof value.installAttempt === 'number' ? { installAttempt: value.installAttempt } : {}),
    lastCommand: stringOr(value.lastCommand),
    lastOutput: stringOr(value.lastOutput),
  }
}

export function sanitizeCliVersionManager(value: unknown): CliVersionManager | undefined {
  if (!isRecord(value)) return undefined
  const providers = Array.isArray(value.providers)
    ? value.providers.flatMap((provider) => {
        const sanitized = sanitizeCliVersionProviderState(provider)
        return sanitized ? [sanitized] : []
      })
    : []
  const remoteProviders = Array.isArray(value.remoteProviders)
    ? value.remoteProviders.flatMap((provider) => {
        if (!isRecord(provider) || !stringOr(provider.providerId).trim() || !stringOr(provider.executionHostId).trim()) return []
        const sanitized = sanitizeCliVersionProviderState(provider)
        return sanitized ? [sanitized] : []
      })
    : []
  if (Array.isArray(value.providers) || remoteProviders.length > 0) {
    return { providers, remoteProviders }
  }

  const legacy = sanitizeCliVersionProviderState(value)
  return { providers: legacy ? [legacy] : [] }
}

// ---------------------------------------------------------------------------
// Editor settings sanitisers
// ---------------------------------------------------------------------------

const DEFAULT_EDITOR_FILE_ASSOCIATIONS: EditorFileAssociation[] = [
  {
    id: 'cpp',
    name: 'C++',
    extensions: ['.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx'],
    editorPresetId: 'clion',
  },
  {
    id: 'csharp',
    name: 'C#',
    extensions: ['.cs', '.csx', '.csproj', '.sln'],
    editorPresetId: 'rider',
  },
  {
    id: 'python',
    name: 'Python',
    extensions: ['.py', '.pyw', '.ipynb'],
    editorPresetId: 'pycharm',
  },
  {
    id: 'javascript',
    name: 'JavaScript',
    extensions: ['.js', '.mjs', '.cjs'],
    editorPresetId: 'webstorm',
  },
  {
    id: 'react-typescript',
    name: 'React / TypeScript',
    extensions: ['.jsx', '.ts', '.tsx', '.mts', '.cts'],
    editorPresetId: 'webstorm',
  },
  {
    id: 'rust',
    name: 'Rust',
    extensions: ['.rs'],
    editorPresetId: 'rustrover',
  },
  {
    id: 'go',
    name: 'Go',
    extensions: ['.go'],
    editorPresetId: 'goland',
  },
  {
    id: 'java-kotlin',
    name: 'Java / Kotlin',
    extensions: ['.java', '.kt', '.kts'],
    editorPresetId: 'idea',
  },
  {
    id: 'swift-apple',
    name: 'Swift / Apple',
    extensions: ['.swift'],
    editorPresetId: 'xcode',
  },
  {
    id: 'powershell',
    name: 'PowerShell',
    extensions: ['.ps1', '.psm1', '.psd1'],
    editorPresetId: 'vscode',
  },
  {
    id: 'shell',
    name: 'Bash / Shell',
    extensions: ['.sh', '.bash', '.zsh', '.fish'],
    editorPresetId: 'vscode',
  },
  {
    id: 'web-styles',
    name: 'Web Styles / Templates',
    extensions: ['.html', '.css', '.scss', '.sass', '.less'],
    editorPresetId: 'webstorm',
  },
]

const EDITOR_PRESET_IDS = [
  'vscode',
  'xcode',
  'visualstudio',
  'clion',
  'rider',
  'webstorm',
  'pycharm',
  'idea',
  'goland',
  'rustrover',
]

export function defaultEditorFileAssociations(): EditorFileAssociation[] {
  return DEFAULT_EDITOR_FILE_ASSOCIATIONS.map((association) => ({
    ...association,
    extensions: [...association.extensions],
  }))
}

function normalizeEditorExtension(value: string) {
  const trimmed = value.trim().toLowerCase()
  if (!trimmed) return ''
  return trimmed.startsWith('.') ? trimmed : `.${trimmed}`
}

export function sanitizeWindowsPowerShell(value: unknown): WindowsPowerShellPreference {
  return value === 'windows-powershell' || value === 'pwsh' ? value : 'auto'
}

export function sanitizeEditorPresetId(value: unknown) {
  const preset = stringOr(value, 'vscode').trim()
  return EDITOR_PRESET_IDS.includes(preset) ? preset : 'vscode'
}

export function sanitizeEditorFileAssociations(value: unknown): EditorFileAssociation[] {
  if (!Array.isArray(value)) return defaultEditorFileAssociations()
  const associations = value.flatMap((item, index) => {
    if (!isRecord(item)) return []
    const extensions = Array.isArray(item.extensions)
      ? Array.from(new Set(item.extensions.map((extension) => normalizeEditorExtension(stringOr(extension))).filter(Boolean)))
      : []
    const name = stringOr(item.name).trim()
    if (!name || extensions.length === 0) return []
    return [{
      id: stringOr(item.id, `editor-group-${index + 1}`).trim() || `editor-group-${index + 1}`,
      name,
      extensions,
      editorPresetId: sanitizeEditorPresetId(item.editorPresetId),
    }]
  })
  return associations.length > 0 ? associations : defaultEditorFileAssociations()
}

// ---------------------------------------------------------------------------
// Provider chat defaults sanitisers
// ---------------------------------------------------------------------------

export function sanitizeProviderChatDefaults(value: unknown): ProviderChatDefaults {
  if (!isRecord(value)) {
    return {
      modelId: '',
      approvalMode: 'default',
      commandSafetyTier: 'off',
      memoryEnabled: true,
      memoryLevel: 'strict',
      smallModelMode: false,
      reasoningEffort: '',
      serviceTier: '',
    }
  }
  return {
    modelId: normalizeAcpModelId(value.modelId),
    reviewerModelId: normalizeAcpModelId(value.reviewerModelId),
    featurePreference: value.featurePreference === 'provider' ? 'provider' : 'uam',
    ...(Array.isArray(value.hiddenModelIds) ? { hiddenModelIds: value.hiddenModelIds.filter(isString) } : {}),
    ...(Array.isArray(value.hiddenProviderIds) ? { hiddenProviderIds: value.hiddenProviderIds.filter(isString) } : {}),
    approvalMode: normalizeAcpApprovalMode(value.approvalMode),
    commandSafetyTier: normalizeCommandSafetyTier(
      isString(value.commandSafetyTier) ? value.commandSafetyTier : booleanOr(value.autoApproveCommands) ? 'yolo' : 'off'
    ),
    memoryEnabled: memoryEnabledForLevel(value.memoryLevel, booleanOr(value.memoryEnabled, true)),
    memoryLevel: normalizeMemoryLevel(value.memoryLevel, booleanOr(value.memoryEnabled, true)),
    smallModelMode: booleanOr(value.smallModelMode),
    reasoningEffort: normalizeCodexReasoningEffort(value.reasoningEffort),
    serviceTier: normalizeCodexServiceTier(value.serviceTier),
  }
}

export function sanitizeProviderChatDefaultsMap(value: unknown): Record<string, ProviderChatDefaults> {
  const defaults: Record<string, ProviderChatDefaults> = {}
  if (!isRecord(value)) return defaults
  for (const [providerId, providerDefaults] of Object.entries(value)) {
    const id = normalizeCliProviderIdAlias(providerId)
    if (!id) continue
    defaults[id] = sanitizeProviderChatDefaults(providerDefaults)
  }
  return defaults
}

export function providerChatDefaultsForNewChat(
  state: {
    providerChatDefaults: Record<string, ProviderChatDefaults>
    memoryEnabledDefault: boolean
    memoryLevelDefault: MemoryLevel
  },
  providerId: string
): ProviderChatDefaults {
  const saved = state.providerChatDefaults[providerId]
  const defaults = sanitizeProviderChatDefaults(saved ?? null)
  if (!saved) {
    defaults.memoryLevel = normalizeMemoryLevel(state.memoryLevelDefault, state.memoryEnabledDefault, false)
    defaults.memoryEnabled = defaults.memoryLevel !== 'off'
  }
  const caps = providerCapabilities(providerId)
  if (!caps.hasReasoningEffort) {
    defaults.reasoningEffort = ''
  }
  if (!caps.hasServiceTier) {
    defaults.serviceTier = ''
  }
  return defaults
}

// ---------------------------------------------------------------------------
// Settings sanitiser
// ---------------------------------------------------------------------------

export function sanitizeCentralProviderConfiguration(value: unknown): CentralProviderConfiguration {
  if (!isRecord(value)) return { ...DEFAULT_CENTRAL_PROVIDER_CONFIGURATION }
  const paths = (entries: unknown): string[] => Array.isArray(entries) ? entries.filter((entry): entry is string => typeof entry === 'string').slice(0, 64) : []
  return {
    enabled: booleanOr(value.enabled, false), instructions: stringOr(value.instructions),
    instructionFiles: paths(value.instructionFiles), skillDirectories: paths(value.skillDirectories),
    defaultAgentId: stringOr(value.defaultAgentId, 'build'), uamControlEnabled: booleanOr(value.uamControlEnabled, true),
    defaultSkills: Array.isArray(value.defaultSkills) ? value.defaultSkills.filter((entry): entry is string => typeof entry === 'string').slice(0, 256) : [],
    defaultAgents: Array.isArray(value.defaultAgents) ? value.defaultAgents.filter((entry): entry is string => typeof entry === 'string').slice(0, 256) : [],
    mcpOverrides: Array.isArray(value.mcpOverrides) ? value.mcpOverrides.filter(isRecord).flatMap(entry => typeof entry.providerId === 'string' && typeof entry.executionHostId === 'string' && typeof entry.serverId === 'string' && typeof entry.enabled === 'boolean' && (entry.kind === undefined || entry.kind === 'preference') ? [{ providerId: entry.providerId, executionHostId: entry.executionHostId, serverId: entry.serverId, enabled: entry.enabled, ...(entry.kind === 'preference' ? { kind: 'preference' as const } : {}) }] : []).slice(0, 4096) : [],
  }
}

/** Reject an invalid override set instead of accidentally enabling a previously disabled provider. */
export function sanitizeProviderAvailability(value: unknown): ProviderAvailabilityOverride[] | undefined {
  if (!Array.isArray(value) || value.length > 4096) return undefined
  const entries = new Map<string, ProviderAvailabilityOverride>()
  for (const item of value) {
    if (!isRecord(item) || typeof item.providerId !== 'string' || typeof item.executionHostId !== 'string' || typeof item.enabled !== 'boolean') return undefined
    const providerId = normalizeCliProviderIdAlias(item.providerId)
    const executionHostId = item.executionHostId.trim() || 'local'
    if (!/^[a-zA-Z0-9_-]{1,64}$/.test(executionHostId)) return undefined
    // Native keeps switches for providers this build leaves out; one of those must not discard everyone else's.
    if (!SUPPORTED_CLI_PROVIDER_IDS.includes(providerId)) continue
    entries.set(JSON.stringify([providerId, executionHostId]), { providerId, executionHostId, enabled: item.enabled })
  }
  return [...entries.values()]
}

function voiceText(value: unknown, limit: number): string | undefined {
  if (typeof value !== 'string' || /[\u0000-\u001f\u007f]/.test(value) || new TextEncoder().encode(value).length > limit) return undefined
  return value.trim()
}

/** Preserve only validated native settings and explicit capability observations; never infer platform support. */
export function sanitizeVoiceInputSettings(value: unknown): VoiceInputSettings {
  if (!isRecord(value)) return {}
  const settings: VoiceInputSettings = {}
  if (typeof value.voiceInputMode === 'string') {
    const mode = value.voiceInputMode.trim().toLowerCase()
    if (mode === 'system' || mode === 'local' || mode === 'server') settings.voiceInputMode = mode
  }
  const url = voiceText(value.voiceInputServerBaseUrl, 4096)
  if (url !== undefined && !/[\\@?#\s]/.test(url)) {
    const lower = url.toLowerCase()
    const https = lower.startsWith('https://')
    const http = lower.startsWith('http://')
    const authority = lower.slice(https ? 8 : 7).split('/')[0]
    if (authority && (https || (http && /^(localhost(?::.*)?|127\.0\.0\.1(?::.*)?|\[::1\](?::.*)?)$/.test(authority)))) settings.voiceInputServerBaseUrl = url
  }
  const endpoint = voiceText(value.voiceInputServerEndpoint, 2048)
  if (endpoint?.startsWith('/') && !endpoint.startsWith('//') && !/[ \\?#]/.test(endpoint)) settings.voiceInputServerEndpoint = endpoint
  const model = voiceText(value.voiceInputServerModel, 256)
  if (model) settings.voiceInputServerModel = model
  const env = voiceText(value.voiceInputApiKeyEnv, 128)
  if (env !== undefined && (env === '' || /^[a-zA-Z_][a-zA-Z0-9_]*$/.test(env))) settings.voiceInputApiKeyEnv = env
  if (isRecord(value.voiceInputCapabilities)) {
    const capabilities: VoiceInputCapabilities = {}
    let valid = true
    for (const mode of ['system', 'local', 'server'] as VoiceInputMode[]) {
      if (!(mode in value.voiceInputCapabilities)) continue
      const entry = value.voiceInputCapabilities[mode]
      const reason = isRecord(entry) ? voiceText(entry.reason, 4096) : undefined
      if (!isRecord(entry) || typeof entry.supported !== 'boolean' || reason === undefined) { valid = false; break }
      capabilities[mode] = { supported: entry.supported, reason }
    }
    if (valid) settings.voiceInputCapabilities = capabilities
  }
  return settings
}

export function sanitizeVcsStorageSettings(value: unknown): Partial<VcsStorageSettings> {
  if (!isRecord(value)) return {}
  const settings: Partial<VcsStorageSettings> = {}
  for (const key of ['gitAutoWorktree', 'gitSnapshotSvn', 'gitSnapshotPlainFolders', 'gitRollbackUndoCommits', 'gitPullBeforeChat', 'svnUpdateBeforeChat', 'worktreeCleanupEnabled'] as const) {
    if (typeof value[key] === 'boolean') settings[key] = value[key]
  }
  const branch = sanitizeGitBaseBranch(value.gitDefaultBaseBranch)
  if (branch !== undefined) settings.gitDefaultBaseBranch = branch
  const layouts = sanitizeSvnRepositoryLayouts(value.svnRepositoryLayouts)
  if (layouts !== undefined) settings.svnRepositoryLayouts = layouts
  const mirrorWorkspaces = sanitizeSvnGitMirrorWorkspaces(value.svnGitMirrorWorkspaces)
  if (mirrorWorkspaces !== undefined) settings.svnGitMirrorWorkspaces = mirrorWorkspaces
  const choices = sanitizeVcsWorkspaceChoices(value.vcsWorkspaceChoices)
  if (choices !== undefined) settings.vcsWorkspaceChoices = choices
  if (value.gitPortMethod === 'patch' || value.gitPortMethod === 'merge' || value.gitPortMethod === 'squash') settings.gitPortMethod = value.gitPortMethod
  for (const key of ['worktreeRetentionDays', 'backupLogRetentionDays', 'httpCacheClearIntervalDays'] as const) {
    const days = value[key]
    if (typeof days === 'number' && Number.isInteger(days) && days >= (key === 'worktreeRetentionDays' ? 1 : 0) && days <= 3650) settings[key] = days
  }
  return settings
}

function sanitizeWorktreeCleanup(value: unknown): WorktreeCleanup | undefined {
  if (!isRecord(value) || !Array.isArray(value.questions) || !Array.isArray(value.saved)) return undefined
  const text = (entry: unknown) => typeof entry === 'string' ? entry : ''
  const count = (entry: unknown) => typeof entry === 'number' && Number.isSafeInteger(entry) && entry > 0 ? entry : 0
  const texts = (entry: unknown) => Array.isArray(entry) ? entry.filter((item): item is string => typeof item === 'string') : []
  return {
    questions: value.questions.filter(isRecord).filter((entry) => text(entry.id) && text(entry.state)).map((entry) => ({
      id: text(entry.id), state: text(entry.state), folder: text(entry.folder), source: text(entry.source), branch: text(entry.branch), chatId: text(entry.chatId),
      changed: texts(entry.changed), changedCount: count(entry.changedCount), ignored: texts(entry.ignored), ignoredCount: count(entry.ignoredCount),
      commits: count(entry.commits), snapshot: entry.snapshot === true, shared: entry.shared === true, submodules: entry.submodules === true, savedCopy: entry.savedCopy === true, told: entry.told === true,
    })),
    saved: value.saved.filter(isRecord).map((entry) => ({ folder: text(entry.folder), savedAt: text(entry.savedAt), fileCount: count(entry.fileCount), chatIds: texts(entry.chatIds) })),
  }
}

/** Partial bridge updates carry only explicitly supplied settings, so omitted values cannot reset saved configuration. */
function sanitizeCppSettingsPatch(value: Record<string, unknown>): Partial<CppSettings> {
  const sanitized = sanitizeCppSettings(value)
  return Object.fromEntries(Object.keys(value).flatMap((key) => {
    if (!Object.prototype.hasOwnProperty.call(sanitized, key)) return []
    if ((key === 'gitEnabled' || key === 'svnEnabled') && typeof value[key] !== 'boolean') return []
    const field = sanitized[key as keyof CppSettings]
    return field === undefined ? [] : [[key, field]]
  })) as Partial<CppSettings>
}

export function sanitizeCppSettings(value: unknown): CppSettings {
  if (!isRecord(value)) {
    return {
      activeProviderId: DEFAULT_PROVIDER_ID,
      theme: 'focus',
      showProviderIconsInSidebar: true,
      showWorktreePathInSidebar: true,
      sidebarPinnedChatOrder: [],
      sidebarActiveChatOrder: [],
      steerActiveTurnOnSend: false,
      gettingStartedPending: false,
      permissionCommandRules: [],
      permissionAiReviewEnabled: true,
      permissionAiReviewOutsideReads: false,
      gitEnabled: true,
      svnEnabled: true,
      memoryEnabledDefault: true,
      memoryLevelDefault: 'strict',
      memoryIdleDelaySeconds: DEFAULT_MEMORY_IDLE_DELAY_SECONDS,
      memoryRecallBudgetBytes: DEFAULT_MEMORY_RECALL_BUDGET_BYTES,
      goalMaxLoopIterations: DEFAULT_GOAL_MAX_LOOP_ITERATIONS,
      goalTokenBudget: 0,
      acpSetupInactivityTimeoutSeconds: DEFAULT_ACP_SETUP_INACTIVITY_TIMEOUT_SECONDS,
      activeTurnInactivityTimeoutSeconds: DEFAULT_ACTIVE_TURN_INACTIVITY_TIMEOUT_SECONDS,
      toolCallTimeoutSeconds: DEFAULT_TOOL_CALL_TIMEOUT_SECONDS,
      streamLoopRepeatLimit: DEFAULT_STREAM_LOOP_REPEAT_LIMIT,
      computePools: [],
      acpTurnOutputLimitMiB: DEFAULT_ACP_TURN_OUTPUT_LIMIT_MIB,
      updateChecksEnabled: true,
      automaticProviderUpdates: false,
      updateLastCheckedAt: '',
      dismissedUpdateVersions: {},
      memoryLastStatus: '',
      memoryWorkerBindings: {},
      permissionReviewerProviderId: '',
      permissionReviewerModelId: '',
      defaultNewChatProviderId: DEFAULT_PROVIDER_ID,
      providerChatDefaults: {},
      markdownStoreDirectory: '',
      fileExplorerApplication: '',
      windowsPowerShell: 'auto',
      defaultEditorPresetId: 'vscode',
      editorFileAssociations: defaultEditorFileAssociations(),
      centralProviderConfiguration: { ...DEFAULT_CENTRAL_PROVIDER_CONFIGURATION },
      mcpServers: [],
      executionHosts: [{
        id: 'local', label: 'This computer', transport: 'local', sshAlias: '',
        runnerStatus: 'ready', runnerVersion: '', platform: '', architecture: '', lastSeenAt: '',
      }],
      favoriteUamAgentIds: [],
      nativeImportExcludedTitlePrefixes: [],
      nativeImportExcludedDirectories: [],
      nativeImportStartupMaxAgeDays: DEFAULT_NATIVE_IMPORT_STARTUP_MAX_AGE_DAYS,
      uamAgentCycleShortcut: 'shift+tab',
      computerUseAllowlistEnabled: false,
      computerUseAllowedApplications: [],
    }
  }

  const theme = normalizeStoredTheme(value.theme) ?? 'focus'
  const bindings: Record<string, MemoryWorkerBinding> = {}
  if (isRecord(value.memoryWorkerBindings)) {
    for (const [providerId, binding] of Object.entries(value.memoryWorkerBindings)) {
      if (!isRecord(binding)) continue
      bindings[providerId] = {
        workerProviderId: stringOr(binding.workerProviderId),
        workerModelId: stringOr(binding.workerModelId),
      }
    }
  }
  const dismissedUpdateVersions: Record<string, string> = {}
  if (isRecord(value.dismissedUpdateVersions)) {
    for (const [id, version] of Object.entries(value.dismissedUpdateVersions)) {
      if (typeof version === 'string' && id.trim() && version.trim()) {
        dismissedUpdateVersions[id.trim()] = version.trim()
      }
    }
  }
  const mcpServers: McpServerConfiguration[] = Array.isArray(value.mcpServers)
    ? value.mcpServers.flatMap((entry) => {
        if (!isRecord(entry)) return []
        const transport = stringOr(entry.transport)
        if (transport !== 'stdio' && transport !== 'http' && transport !== 'sse') return []
        const references = (input: unknown) => Array.isArray(input)
          ? input.flatMap((reference) => isRecord(reference)
            ? [{ name: stringOr(reference.name), environmentVariable: stringOr(reference.environmentVariable), ...(typeof reference.value === 'string' ? { value: reference.value } : {}) }]
            : [])
          : []
        return [{
          id: stringOr(entry.id),
          name: stringOr(entry.name),
          workspaceDirectory: stringOr(entry.workspaceDirectory),
          executionHostId: stringOr(entry.executionHostId),
          transport,
          command: stringOr(entry.command),
          args: Array.isArray(entry.args) ? entry.args.filter((arg): arg is string => typeof arg === 'string') : [],
          url: stringOr(entry.url),
          environment: references(entry.environment),
          headers: references(entry.headers),
          enabled: booleanOr(entry.enabled, true),
        }]
      })
    : []
  const favoriteUamAgentIds = Array.isArray(value.favoriteUamAgentIds)
    ? Array.from(new Set(value.favoriteUamAgentIds
        .filter((id): id is string => typeof id === 'string')
        .map((id) => id.trim().toLowerCase())
        .filter((id) => id !== 'build' && id !== 'plan' && /^[a-z0-9](?:[a-z0-9-]{0,62}[a-z0-9])?$/.test(id))))
        .slice(0, 64)
    : []
  // Native keeps at most 2,000 ids per list (settings_normalization.h).
  const sidebarChatOrder = (raw: unknown) => Array.isArray(raw)
    ? Array.from(new Set(raw.filter((id): id is string => typeof id === 'string').map((id) => id.trim()).filter((id) => id && id.length <= 256))).slice(0, 2000)
    : []
  const importRules = (raw: unknown) => Array.isArray(raw)
    ? Array.from(new Set(raw.filter((rule): rule is string => typeof rule === 'string').map((rule) => rule.trim())
        .filter((rule) => rule && rule.length <= 4096))).slice(0, 100)
    : []
  const nativeImportExcludedTitlePrefixes = importRules(value.nativeImportExcludedTitlePrefixes)
  const nativeImportExcludedDirectories = importRules(value.nativeImportExcludedDirectories)
  const startupAge = value.nativeImportStartupMaxAgeDays
  const nativeImportStartupMaxAgeDays = typeof startupAge === 'number' && Number.isFinite(startupAge) ? Math.min(3650, Math.max(0, Math.round(startupAge))) : DEFAULT_NATIVE_IMPORT_STARTUP_MAX_AGE_DAYS
  const executionHosts: NonNullable<CppSettings['executionHosts']> = [{
    id: 'local', label: 'This computer', transport: 'local' as const, sshAlias: '',
    runnerStatus: 'ready' as const, runnerVersion: '', platform: '', architecture: '', lastSeenAt: '',
  }]
  const seenExecutionHostIds = new Set(['local'])
  if (Array.isArray(value.executionHosts)) {
    for (const entry of value.executionHosts) {
      if (!isRecord(entry)) continue
      if (entry.id === 'local') {
        executionHosts[0].customIcon = sanitizeCustomIcon(entry.customIcon)
        continue
      }
      if (!SSH_ENABLED) continue // Builds without SSH keep only this computer.
      const id = stringOr(entry.id).trim()
      const sshAlias = stringOr(entry.sshAlias).trim()
      if (!/^[A-Za-z0-9_-]{1,64}$/.test(id) || id === 'local' ||
          !/^[A-Za-z0-9][A-Za-z0-9._-]{0,254}$/.test(sshAlias) || seenExecutionHostIds.has(id)) continue
      seenExecutionHostIds.add(id)
      const runnerStatus = ['uninstalled', 'installing', 'ready', 'offline', 'error'].includes(stringOr(entry.runnerStatus))
        ? stringOr(entry.runnerStatus) as 'uninstalled' | 'installing' | 'ready' | 'offline' | 'error'
        : 'uninstalled'
      const runnerStartupApplied = ['enabled', 'disabled', 'pending', 'failed'].includes(stringOr(entry.runnerStartupApplied))
        ? stringOr(entry.runnerStartupApplied) as 'enabled' | 'disabled' | 'pending' | 'failed'
        : undefined
      const runnerStartupError = stringOr(entry.runnerStartupError).replace(/[\u0000-\u001f\u007f]+/g, ' ').trim().slice(0, 300)
      executionHosts.push({
        id,
        label: stringOr(entry.label).trim() || sshAlias,
        transport: 'ssh',
        sshAlias,
        runnerStatus,
        runnerVersion: stringOr(entry.runnerVersion),
        platform: stringOr(entry.platform),
        architecture: stringOr(entry.architecture),
        lastSeenAt: stringOr(entry.lastSeenAt),
        customIcon: sanitizeCustomIcon(entry.customIcon),
        runnerDirectory: stringOr(entry.runnerDirectory),
        runnerProtocolVersion: finiteNumberOr(entry.runnerProtocolVersion, 0),
        ...(/^[0-9a-f]{64}$/.test(stringOr(entry.runnerSha256)) ? { runnerSha256: stringOr(entry.runnerSha256) } : {}),
        ...(/^[0-9a-f]{64}$/.test(stringOr(entry.bundledRunnerSha256)) ? { bundledRunnerSha256: stringOr(entry.bundledRunnerSha256) } : {}),
        ...(/^\d+\.\d+\.\d+-alpha-[1-9]\d*$/.test(stringOr(entry.runnerBuildLabel)) ? { runnerBuildLabel: stringOr(entry.runnerBuildLabel) } : {}),
        instructionFile: stringOr(entry.instructionFile),
        instructionText: typeof entry.instructionText === 'string' ? entry.instructionText : undefined,
        startupEnabled: booleanOr(entry.startupEnabled, false),
        cliUpdatesAsAdmin: booleanOr(entry.cliUpdatesAsAdmin, false),
        startupStatus: stringOr(entry.startupStatus, 'disabled'),
        ...(runnerStartupApplied ? { runnerStartupApplied } : {}),
        ...(runnerStartupError ? { runnerStartupError } : {}),
      })
    }
  }
  const requestedUamAgentCycleShortcut = stringOr(value.uamAgentCycleShortcut).toLowerCase()
  const uamAgentCycleShortcut = ['shift+tab', 'control+shift+tab', 'alt+shift+tab', 'meta+shift+tab', 'disabled'].includes(requestedUamAgentCycleShortcut)
    ? requestedUamAgentCycleShortcut as CppSettings['uamAgentCycleShortcut']
    : 'shift+tab'
  return {
    ...sanitizeVoiceInputSettings(value),
    ...sanitizeVcsStorageSettings(value),
    worktreeCleanup: sanitizeWorktreeCleanup(value.worktreeCleanup),
    providerAvailability: sanitizeProviderAvailability(value.providerAvailability),
    activeProviderId: stringOr(value.activeProviderId, DEFAULT_PROVIDER_ID),
    theme,
    showProviderIconsInSidebar: booleanOr(value.showProviderIconsInSidebar, true),
    showWorktreePathInSidebar: booleanOr(value.showWorktreePathInSidebar, true),
    sidebarPinnedChatOrder: sidebarChatOrder(value.sidebarPinnedChatOrder),
    sidebarActiveChatOrder: sidebarChatOrder(value.sidebarActiveChatOrder),
    steerActiveTurnOnSend: booleanOr(value.steerActiveTurnOnSend, false),
    gettingStartedPending: booleanOr(value.gettingStartedPending, false),
    permissionCommandRules: sanitizePermissionCommandRules(value.permissionCommandRules),
    permissionAiReviewEnabled: booleanOr(value.permissionAiReviewEnabled, true),
    permissionAiReviewOutsideReads: booleanOr(value.permissionAiReviewOutsideReads, false),
    gitEnabled: booleanOr(value.gitEnabled, true),
    svnEnabled: booleanOr(value.svnEnabled, true),
    memoryEnabledDefault: normalizeMemoryLevel(value.memoryLevelDefault, booleanOr(value.memoryEnabledDefault, true), false) !== 'off',
    memoryLevelDefault: normalizeMemoryLevel(value.memoryLevelDefault, booleanOr(value.memoryEnabledDefault, true), false),
    memoryIdleDelaySeconds: clampedFiniteNumberOr(value.memoryIdleDelaySeconds, DEFAULT_MEMORY_IDLE_DELAY_SECONDS, MIN_MEMORY_IDLE_DELAY_SECONDS, MAX_MEMORY_IDLE_DELAY_SECONDS),
    memoryRecallBudgetBytes: clampedFiniteNumberOr(value.memoryRecallBudgetBytes, DEFAULT_MEMORY_RECALL_BUDGET_BYTES, MIN_MEMORY_RECALL_BUDGET_BYTES, MAX_MEMORY_RECALL_BUDGET_BYTES),
    goalMaxLoopIterations: normalizeGoalMaxLoopIterations(value.goalMaxLoopIterations),
    goalTokenBudget: Math.max(0, Math.floor(typeof value.goalTokenBudget === 'number' && Number.isFinite(value.goalTokenBudget) ? value.goalTokenBudget : 0)),
    acpSetupInactivityTimeoutSeconds: normalizeAcpSetupInactivityTimeoutSeconds(value.acpSetupInactivityTimeoutSeconds),
    activeTurnInactivityTimeoutSeconds: normalizeActiveTurnInactivityTimeoutSeconds(value.activeTurnInactivityTimeoutSeconds),
    toolCallTimeoutSeconds: normalizeToolCallTimeoutSeconds(value.toolCallTimeoutSeconds),
    streamLoopRepeatLimit: normalizeStreamLoopRepeatLimit(value.streamLoopRepeatLimit),
    computePools: sanitizeComputePools(value.computePools),
    hostAdmission: sanitizeHostAdmissionSettings(value.hostAdmission),
    acpTurnOutputLimitMiB: normalizeAcpTurnOutputLimitMiB(value.acpTurnOutputLimitMiB),
    updateChecksEnabled: booleanOr(value.updateChecksEnabled, true),
    automaticProviderUpdates: booleanOr(value.automaticProviderUpdates, false),
    updateLastCheckedAt: stringOr(value.updateLastCheckedAt),
    dismissedUpdateVersions,
    memoryLastStatus: stringOr(value.memoryLastStatus),
    memoryWorkerBindings: bindings,
    permissionReviewerProviderId: stringOr(value.permissionReviewerProviderId),
    permissionReviewerModelId: stringOr(value.permissionReviewerModelId),
    defaultNewChatProviderId: stringOr(value.defaultNewChatProviderId, stringOr(value.activeProviderId, DEFAULT_PROVIDER_ID)),
    providerChatDefaults: sanitizeProviderChatDefaultsMap(value.providerChatDefaults),
    markdownStoreDirectory: stringOr(value.markdownStoreDirectory),
    fileExplorerApplication: stringOr(value.fileExplorerApplication),
    windowsPowerShell: sanitizeWindowsPowerShell(value.windowsPowerShell),
    defaultEditorPresetId: sanitizeEditorPresetId(value.defaultEditorPresetId),
    editorFileAssociations: sanitizeEditorFileAssociations(value.editorFileAssociations),
    centralProviderConfiguration: sanitizeCentralProviderConfiguration(value.centralProviderConfiguration),
    mcpServers,
    ...(SSH_ENABLED ? { executionRouting: sanitizeExecutionRouting(value.executionRouting) } : {}),
    executionHosts,
    favoriteUamAgentIds,
    nativeImportExcludedTitlePrefixes,
    nativeImportExcludedDirectories,
    nativeImportStartupMaxAgeDays,
    uamAgentCycleShortcut,
    computerUseGloballyEnabled: typeof value.computerUseGloballyEnabled === 'boolean' ? value.computerUseGloballyEnabled : undefined,
    computerUseRevocationPending: typeof value.computerUseRevocationPending === 'boolean' ? value.computerUseRevocationPending : undefined,
    computerUseAllowlistEnabled: booleanOr(value.computerUseAllowlistEnabled, false),
    branchSwitching: typeof value.branchSwitching === 'boolean' ? value.branchSwitching : undefined,
    branchSwitchSystems: Array.isArray(value.branchSwitchSystems) ? value.branchSwitchSystems.filter((id): id is string => typeof id === 'string') : undefined,
    hostScopedSettings: typeof value.hostScopedSettings === 'boolean' ? value.hostScopedSettings : undefined,
    hostScopedSettingsValues: isRecord(value.hostScopedSettingsValues)
      ? Object.fromEntries(Object.entries(value.hostScopedSettingsValues).flatMap(([hostId, entry]) => {
          if (!hostId || hostId === '*' || hostId === 'local' || !isRecord(entry)) return []
          const scoped = sanitizeCppSettings({ defaultNewChatProviderId: entry.defaultNewChatProviderId, providerChatDefaults: entry.providerChatDefaults, mcpServers: entry.mcpServers })
          return [[hostId, { defaultNewChatProviderId: scoped.defaultNewChatProviderId ?? '', providerChatDefaults: scoped.providerChatDefaults ?? {}, mcpServers: scoped.mcpServers ?? [] }]]
        }))
      : {},
    computerUseAllowedApplications: Array.isArray(value.computerUseAllowedApplications)
      ? value.computerUseAllowedApplications.flatMap((entry): ComputerUseAllowedApplication[] => {
          if (!isRecord(entry)) return []
          const identityKindValue = stringOr(entry.identityKind).trim().toLowerCase()
          const identityKind = identityKindValue === 'bundleid'
            ? 'bundleId'
            : identityKindValue === 'executablepath'
              ? 'executablePath'
              : null
          if (!identityKind) return []
          const identity = stringOr(entry.identity).trim()
          return identity ? [{ identityKind, identity }] : []
        })
      : [],
  }
}

// ---------------------------------------------------------------------------
// Top-level app-state and patch sanitisers
// ---------------------------------------------------------------------------

export function sanitizeCppAppState(value: unknown): CppAppState | null {
  if (!isRecord(value)) return null
  rememberModelCatalogs(value.modelCatalogs, false)

  const folders = Array.isArray(value.folders)
    ? value.folders.flatMap((folder) => {
        const sanitized = sanitizeCppFolder(folder)
        return sanitized ? [sanitized] : []
      })
    : []
  const chats = Array.isArray(value.chats)
    ? value.chats.flatMap((chat) => {
        const sanitized = sanitizeCppChat(chat)
        return sanitized ? [sanitized] : []
      })
    : []
  if (missingModelCatalog) return null
  const providers = Array.isArray(value.providers)
    ? value.providers.flatMap((provider) => {
        const sanitized = sanitizeCppProvider(provider)
        return sanitized ? [sanitized] : []
      })
    : []
  const resourceCollections = sanitizeResourceCollections(value.resourceCollections)
  const providerModelCatalogs = sanitizeProviderModelCatalogs(value.providerModelCatalogs)

  const selectedChatId =
    isString(value.selectedChatId)
      ? value.selectedChatId
      : typeof value.selectedChatIndex === 'number' &&
          Number.isInteger(value.selectedChatIndex) &&
          value.selectedChatIndex >= 0 &&
          value.selectedChatIndex < chats.length
        ? chats[value.selectedChatIndex].id
        : null

  const settings = sanitizeCppSettings(value.settings)
  const shellActions = sanitizeShellActions(value.shellActions)

  return {
    stateRevision: finiteNumberOr(value.stateRevision, 0),
    appVersion: stringOr(value.appVersion),
    runnerProtocolVersion: finiteNumberOr(value.runnerProtocolVersion, 0),
    folders,
    resourceCollections,
    chats,
    cliDebug: sanitizeCliDebugState(value.cliDebug),
    selectedChatId,
    selectedChatIndex: finiteNumberOr(value.selectedChatIndex, -1),
    providers,
    providerModelCatalogs,
    startupNativeImports: sanitizeStartupNativeImportStatus(value.startupNativeImports),
    settings,
    memoryActivity: sanitizeMemoryActivity(value.memoryActivity, settings.memoryLastStatus),
    cliVersionManager: sanitizeCliVersionManager(value.cliVersionManager),
    shellActions,
    computePoolUsage: sanitizeComputePoolUsage(value.computePoolUsage),
    hostAdmissionUsage: sanitizeHostAdmissionUsage(value.hostAdmissionUsage),
    executionHostLoad: sanitizeExecutionHostLoad(value.executionHostLoad),
    prWatches: sanitizePullRequestWatches(value.prWatches),
    timers: sanitizeTimers(value.timers),
    shellActionNotification: stringOr(value.shellActionNotification),
    statusLine: stringOr(value.statusLine),
    deletionProgress: sanitizeDeletionProgress(value.deletionProgress),
    pendingDeletion: sanitizePendingDeletion(value.pendingDeletion) ?? null,
  }
}

export function sanitizeDeletionProgress(value: unknown): CppDeletionProgress | undefined {
  if (!isRecord(value)) return undefined
  const { completed, total } = value
  if (!Number.isFinite(completed) || !Number.isFinite(total)) return undefined
  const done = completed as number
  const all = total as number
  if (done < 0 || all < 0 || done > all) return undefined
  return {
    requestId: isString(value.requestId) ? value.requestId : undefined,
    completed: done,
    total: all,
    currentLabel: isString(value.currentLabel) ? value.currentLabel : undefined,
  }
}

/** null means nothing is pending; undefined means the value is absent or malformed, so a patch keeps the current one. */
function sanitizePendingDeletion(value: unknown): CppPendingDeletion | null | undefined {
  if (value === null) return null
  if (!isRecord(value) || !isString(value.detail) || !value.detail.trim()) return undefined
  if (!Number.isSafeInteger(value.attempt) || (value.attempt as number) < 1) return undefined
  return { detail: value.detail, attempt: value.attempt as number, retrying: value.retrying === true }
}

function sanitizeProviderModelCatalogs(value: unknown): ProviderModelCatalog[] {
  if (!Array.isArray(value)) return []
  return value.flatMap((entry) => {
    if (!isRecord(entry)) return []
    const providerId = normalizeCliProviderIdAlias(stringOr(entry.providerId))
    const workspaceDirectory = stringOr(entry.workspaceDirectory).trim()
    if (!providerId || !workspaceDirectory) return []
    return [{
      providerId,
      workspaceDirectory,
      executionHostId: stringOr(entry.executionHostId, 'local').trim() || 'local',
      availableModels: Array.isArray(entry.availableModels)
        ? entry.availableModels.flatMap((model) => {
            const sanitized = sanitizeAcpModel(model)
            return sanitized ? [sanitized] : []
          })
        : [],
      configOptions: Array.isArray(entry.configOptions)
        ? entry.configOptions.flatMap((option) => {
          const sanitized = sanitizeAcpConfigOption(option)
          return sanitized ? [sanitized] : []
        })
        : [],
      currentModelId: normalizeAcpModelId(entry.currentModelId),
      modelsLoading: booleanOr(entry.modelsLoading),
      modelRefreshError: stringOr(entry.modelRefreshError),
    }]
  })
}

function sanitizeComputePools(value: unknown): ComputePool[] {
  if (!Array.isArray(value)) return []
  return value.flatMap((entry) => {
    if (!isRecord(entry) || !isString(entry.id) || !isString(entry.name) || !Array.isArray(entry.members)) return []
    return [{
      id: entry.id,
      name: entry.name,
      limit: nonNegativeInteger(entry.limit) ?? 1,
      members: entry.members.flatMap((member) => isRecord(member) && isString(member.providerId)
        ? [{ providerId: member.providerId, modelId: stringOr(member.modelId) }]
        : []),
    }]
  })
}

function sanitizeComputePoolUsage(value: unknown): ComputePoolUsage {
  if (!isRecord(value)) return {}
  const counts = (entry: Record<string, unknown>) => ({ inUse: nonNegativeInteger(entry.inUse) ?? 0, waiting: nonNegativeInteger(entry.waiting) ?? 0 })
  return Object.fromEntries(Object.entries(value).flatMap(([id, entry]) => isRecord(entry)
    ? [[id, { ...counts(entry), ...(isRecord(entry.hosts) ? { hosts: Object.fromEntries(Object.entries(entry.hosts).flatMap(([host, figures]) => isRecord(figures) ? [[host, counts(figures)]] : [])) } : {}) }]]
    : []))
}

export const DEFAULT_HOST_ADMISSION: HostAdmissionSettings = {
  localSlotLimit: 0,
  remoteSlotLimit: 8,
  backgroundBudget: 2,
  softCpuPercent: 70,
  softFreeMemoryPercent: 15,
  hardCpuPercent: 90,
  hardCpuSeconds: 10,
  hardFreeMemoryPercent: 10,
}

export function sanitizeHostAdmissionSettings(value: unknown): HostAdmissionSettings {
  if (!isRecord(value)) return { ...DEFAULT_HOST_ADMISSION }
  const read = (key: keyof HostAdmissionSettings) => nonNegativeInteger(value[key]) ?? DEFAULT_HOST_ADMISSION[key]
  return {
    localSlotLimit: read('localSlotLimit'),
    remoteSlotLimit: read('remoteSlotLimit'),
    backgroundBudget: read('backgroundBudget'),
    softCpuPercent: read('softCpuPercent'),
    softFreeMemoryPercent: read('softFreeMemoryPercent'),
    hardCpuPercent: read('hardCpuPercent'),
    hardCpuSeconds: read('hardCpuSeconds'),
    hardFreeMemoryPercent: read('hardFreeMemoryPercent'),
  }
}

const HOST_HEALTH: readonly HostAdmissionHealth[] = ['ready', 'degraded', 'overloaded', 'unreachable']

function sanitizeHostAdmissionUsage(value: unknown): HostAdmissionUsage {
  if (!isRecord(value)) return {}
  return Object.fromEntries(Object.entries(value).flatMap(([id, entry]) => isRecord(entry)
    ? [[id, {
        label: stringOr(entry.label) || id,
        interactive: nonNegativeInteger(entry.interactive) ?? 0,
        agent: nonNegativeInteger(entry.agent) ?? 0,
        background: nonNegativeInteger(entry.background) ?? 0,
        waiting: nonNegativeInteger(entry.waiting) ?? 0,
        slotLimit: nonNegativeInteger(entry.slotLimit) ?? 0,
        backgroundBudget: nonNegativeInteger(entry.backgroundBudget) ?? 0,
        health: HOST_HEALTH.includes(entry.health as HostAdmissionHealth) ? entry.health as HostAdmissionHealth : 'ready',
      }]]
    : []))
}

const noticeTone = (value: unknown): 'info' | 'success' | 'warning' => value === 'success' || value === 'warning' ? value : 'info'

export function sanitizePullRequestWatches(value: unknown): PullRequestWatch[] {
  if (!Array.isArray(value)) return []
  return value.flatMap((entry) => {
    if (!isRecord(entry)) return []
    const chatId = stringOr(entry.chatId)
    const repository = stringOr(entry.repository)
    const number = nonNegativeInteger(entry.number) ?? 0
    // The link is rebuilt here, so a pushed value can never point the row anywhere but github.com.
    if (!chatId || number < 1 || !/^[A-Za-z0-9_.-]+\/[A-Za-z0-9_.-]+$/.test(repository)) return []
    const state = stringOr(entry.state)
    const notice = isRecord(entry.notice) && (nonNegativeInteger(entry.notice.serial) ?? 0) > 0 && stringOr(entry.notice.message)
      ? { serial: nonNegativeInteger(entry.notice.serial) ?? 0, message: stringOr(entry.notice.message), tone: noticeTone(entry.notice.tone) }
      : undefined
    return [{
      chatId, repository, number, url: `https://github.com/${repository}/pull/${number}`, title: stringOr(entry.title),
      state: state === 'open' || state === 'closed' || state === 'merged' || state === 'missing' ? state : 'unknown',
      watching: entry.watching === true,
      checksPassed: nonNegativeInteger(entry.checksPassed) ?? 0, checksFailed: nonNegativeInteger(entry.checksFailed) ?? 0, checksPending: nonNegativeInteger(entry.checksPending) ?? 0,
      conflicting: entry.conflicting === true, readFailing: entry.readFailing === true, paused: entry.paused === true,
      ...(notice ? { notice } : {}),
    }]
  })
}

export function sanitizeTimers(value: unknown): { notices: TimerNotice[] } {
  const notices = isRecord(value) && Array.isArray(value.notices) ? value.notices : []
  return {
    notices: notices.flatMap((entry) => {
      if (!isRecord(entry)) return []
      const serial = nonNegativeInteger(entry.serial) ?? 0
      const message = stringOr(entry.message)
      if (serial < 1 || !message) return []
      const chatId = stringOr(entry.chatId)
      const title = stringOr(entry.title).trim()
      return [{ serial, message, tone: noticeTone(entry.tone), ...(title ? { title } : {}), ...(chatId ? { chatId } : {}) }]
    }),
  }
}

function sanitizeShellActions(value: unknown): ShellAction[] {
  if (!Array.isArray(value)) return []
  return value.flatMap((entry) => {
    if (!isRecord(entry)) return []
    const id = stringOr(entry.id).trim()
    const label = stringOr(entry.label).trim()
    if (!id || !label) return []
    const invalidReason = stringOr(entry.invalidReason).trim()
    return [{
      ...(invalidReason ? { invalidReason } : {}),
      id,
      label,
      skillPath: stringOr(entry.skillPath),
      providerId: normalizeCliProviderIdAlias(stringOr(entry.providerId)),
      modelId: normalizeAcpModelId(entry.modelId),
      groupPath: Array.isArray(entry.groupPath)
        ? entry.groupPath.map((segment) => stringOr(segment).trim()).filter(Boolean)
        : [],
      acceptsFiles: booleanOr(entry.acceptsFiles, true),
      acceptsFolders: booleanOr(entry.acceptsFolders, true),
      enabled: booleanOr(entry.enabled, true),
      openWorkspace: booleanOr(entry.openWorkspace, false),
    }]
  })
}

export function sanitizeMessagesByChatId(value: unknown): Record<string, CppMessage[]> | undefined {
  if (!isRecord(value)) return undefined
  const messagesByChatId: Record<string, CppMessage[]> = {}
  for (const [chatId, messages] of Object.entries(value)) {
    if (!Array.isArray(messages)) continue
    messagesByChatId[chatId] = messages.flatMap((message) => {
      const sanitized = sanitizeCppMessage(message)
      return sanitized ? [sanitized] : []
    })
  }
  return messagesByChatId
}

const RESOURCE_REFERENCE_TYPES = new Set<ResourceReferenceType>([
  'workspace-folder', 'chat', 'file', 'website', 'desktop-app',
])

function sanitizeResourceCollections(value: unknown): ResourceCollection[] {
  if (!Array.isArray(value)) return []
  return value.flatMap((entry) => {
    if (!isRecord(entry)) return []
    const id = stringOr(entry.id).trim()
    const name = stringOr(entry.name).trim()
    if (!id || !name) return []
    const references = Array.isArray(entry.references)
      ? entry.references.flatMap((item) => {
          if (!isRecord(item)) return []
          const referenceId = stringOr(item.id).trim()
          const type = stringOr(item.type).trim() as ResourceReferenceType
          const target = stringOr(item.target).trim()
          if (!referenceId || !target || !RESOURCE_REFERENCE_TYPES.has(type)) return []
          return [{ id: referenceId, type, target, label: stringOr(item.label).trim(), customIcon: sanitizeCustomIcon(item.customIcon) }]
        })
      : []
    const parentId = stringOr(entry.parentId).trim()
    return [{ id, name, ...(parentId ? { parentId } : {}), collapsed: booleanOr(entry.collapsed, false), references, customIcon: sanitizeCustomIcon(entry.customIcon) }]
  })
}

export function sanitizeCppStatePatch(value: unknown): CppStatePatch | null {
  if (!isRecord(value)) return null
  rememberModelCatalogs(value.modelCatalogs, value.modelCatalogsReset === true)
  let skippedChat = false
  const chats = Array.isArray(value.chats)
    ? value.chats.flatMap((chat) => {
        const restored = restoreRetainedChatFields(chat)
        if (restored === MISSING_RETAINED_COPY) {
          skippedChat = true
          return []
        }
        const sanitized = sanitizeCppChat(restored)
        return sanitized ? [sanitized] : []
      })
    : undefined
  // A catalogue this page never received (a lost patch, say): reject so the store pulls full state.
  if (missingModelCatalog) return null
  if (Array.isArray(value.removedChatIds))
    for (const chatId of value.removedChatIds) if (isString(chatId)) retainedChatFieldsByChatId.delete(chatId.trim())

  return {
    stateRevision: finiteNumberOr(value.stateRevision, 0),
    folders: Array.isArray(value.folders)
      ? value.folders.flatMap((folder) => {
          const sanitized = sanitizeCppFolder(folder)
          return sanitized ? [sanitized] : []
        })
      : undefined,
    resourceCollections: value.resourceCollections !== undefined
      ? sanitizeResourceCollections(value.resourceCollections)
      : undefined,
    chats,
    // The other chats and fields still apply, so approvals and turn state do not wait for the pull.
    ...(skippedChat ? { skippedChats: true as const } : {}),
    removedChatIds: Array.isArray(value.removedChatIds)
      ? value.removedChatIds.filter(isString)
      : undefined,
    chatOrder: Array.isArray(value.chatOrder)
      ? value.chatOrder.filter(isString)
      : undefined,
    messagesByChatId: sanitizeMessagesByChatId(value.messagesByChatId),
    selectedChatId:
      isString(value.selectedChatId)
        ? value.selectedChatId
        : value.selectedChatId === null
          ? null
          : undefined,
    providers: Array.isArray(value.providers)
      ? value.providers.flatMap((provider) => {
          const sanitized = sanitizeCppProvider(provider)
          return sanitized ? [sanitized] : []
        })
      : undefined,
    providerModelCatalogs: value.providerModelCatalogs !== undefined
      ? sanitizeProviderModelCatalogs(value.providerModelCatalogs)
      : undefined,
    startupNativeImports: value.startupNativeImports !== undefined ? sanitizeStartupNativeImportStatus(value.startupNativeImports) : undefined,
    settings: isRecord(value.settings) ? sanitizeCppSettingsPatch(value.settings) : undefined,
    memoryActivity: value.memoryActivity !== undefined ? sanitizeMemoryActivity(value.memoryActivity) : undefined,
    cliVersionManager: value.cliVersionManager !== undefined ? sanitizeCliVersionManager(value.cliVersionManager) : undefined,
    shellActions: value.shellActions !== undefined ? sanitizeShellActions(value.shellActions) : undefined,
    computePoolUsage: value.computePoolUsage !== undefined ? sanitizeComputePoolUsage(value.computePoolUsage) : undefined,
    hostAdmissionUsage: value.hostAdmissionUsage !== undefined ? sanitizeHostAdmissionUsage(value.hostAdmissionUsage) : undefined,
    executionHostLoad: value.executionHostLoad !== undefined ? sanitizeExecutionHostLoad(value.executionHostLoad) : undefined,
    prWatches: value.prWatches !== undefined ? sanitizePullRequestWatches(value.prWatches) : undefined,
    timers: value.timers !== undefined ? sanitizeTimers(value.timers) : undefined,
    shellActionNotification: value.shellActionNotification !== undefined ? stringOr(value.shellActionNotification) : undefined,
    statusLine: value.statusLine !== undefined ? stringOr(value.statusLine) : undefined,
    deletionProgress: value.deletionProgress === null ? null : sanitizeDeletionProgress(value.deletionProgress),
    pendingDeletion: sanitizePendingDeletion(value.pendingDeletion),
  }
}
