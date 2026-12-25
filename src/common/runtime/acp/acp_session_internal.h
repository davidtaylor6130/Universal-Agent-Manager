#pragma once

#include "app/goal_service.h"
#include "app/worktree_launch_preparation_service.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/app_time.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/state/app_state.h"
#include "common/platform/async_byte_writer.h"
#include "common/platform/child_process_priority.h"
#include "common/provider/provider_profile.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <initializer_list>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

struct SavedChatPrimaryWitness;
struct ChatSaveFailure;
namespace uam { struct ManagedResultPromptInput; }
class StoppedChatLaunchStorageReceipt;
struct StoppedChatLaunchPublicationResult;
namespace uam::platform { class PublishedFileChangeWitness; }

namespace uam::acp_detail
{
/// <summary>
/// The scheduling class a provider process starts at. Model discovery is background work; a sub-agent, a goal
/// iteration transcript and an automation chat are agent work; every other chat serves its user's own turns and
/// keeps normal priority. Fixed at launch: the process keeps its class for its lifetime.
/// </summary>
platform::ChildProcessClass ProviderProcessClass(const AcpSessionState& session, const ChatSession& chat);

bool BeginManagedResultPrompt(AppState&, AcpSessionState&, ChatSession&,
    std::shared_ptr<const ManagedResultPromptInput>, const SavedChatPrimaryWitness&);


WorktreeLaunchPreparationState PrepareAcpWorkspaceForLaunch(AppState& app, AcpSessionState& session, ChatSession& chat, std::string* error_out = nullptr);

/// <summary>Bounds asynchronous remote Stop confirmation: a runner RPC permits 15 seconds, followed by retained-output drain and removal.</summary>
inline constexpr double kRemoteStopConfirmationTimeoutSeconds = 30.0;
// How long a remote stop must stay unconfirmed before the user is offered Treat as stopped.
inline constexpr double kRemoteStopForceOfferDelaySeconds = 120.0;

// Plain data: ACP failure detail bag (used by FormatAcpFailureMessage)
struct AcpFailureDetails
{
	std::string method;
	std::string request_id;
	bool has_code = false;
	int code = 0;
	std::string message;
	bool has_detail = false;
};


const char* RuntimeDisplayName(const AcpSessionState& session);
std::string MessageProviderId(const AcpSessionState& session);
std::string AcpTimestampNow();
std::string ProviderStructuredProtocolOrDefault(const ProviderProfile& provider);

// Diagnostic string utilities
inline constexpr std::size_t kMaxAcpLogFieldBytes = 512;
inline constexpr std::size_t kMaxAcpDiagnosticEntries = 80;
inline constexpr std::size_t kMaxAcpDiagnosticFieldBytes = 4096;
inline constexpr std::size_t kMaxAcpDiagnosticDetailBytes = 8192;

std::string CapDiagnosticString(const std::string& value, std::size_t max_bytes);
std::string SanitizeLogField(const std::string& value);
std::string QuoteLogField(const std::string& value);
std::string AcpProcessHandleLabel(const AcpSessionState& session);
void AppendAcpLogField(std::ostringstream& out, const char* name, const std::string& value);
void AppendQuotedAcpLogField(std::ostringstream& out, const char* name, const std::string& value);

std::string JsonRpcIdToDiagnosticString(const nlohmann::json& id);
nlohmann::json JsonRpcIdOrNull(const nlohmann::json& message);
std::string FormatAcpDiagnosticLogLine(const AcpSessionState& session, const AcpDiagnosticEntryState& entry);
/// <summary>False for a model-discovery session's routine success traffic, which stays in memory only.</summary>
bool ShouldWriteAcpDiagnosticLogLine(const AcpSessionState& session, const AcpDiagnosticEntryState& entry);
// clang-format off
void AppendAcpDiagnostic(
    AcpSessionState& session,
    const std::string& event,
    const std::string& reason,
    const std::string& method = "",
    const std::string& request_id = "",
    bool has_code = false,
    int code = 0,
    const std::string& message = "",
    const std::string& detail = "");
// clang-format on
const char* InvalidResumeProviderLabel(const AcpSessionState& session);
std::string InvalidResumeDiagnosticReason(const AcpSessionState& session);
void AppendInvalidResumeDiagnostic(AcpSessionState& session, const std::string& raw_resume_id);
bool MarkAcpRuntimeActivity(AcpSessionState& session, double now_seconds = GetAppTimeSeconds());

// JSON field extraction helpers
std::string JsonDiagnosticStringValue(const nlohmann::json& object, const char* key);
std::string JsonDiagnosticStringValueOr(const nlohmann::json& object, const char* key, const std::string& fallback);
bool JsonBooleanValueOr(const nlohmann::json& object, const char* key, bool fallback);
int JsonIntegerValueOr(const nlohmann::json& object, const char* key, int fallback);
nlohmann::json JsonObjectValue(const nlohmann::json& object, const char* key);
nlohmann::json JsonArrayValue(const nlohmann::json& object, const char* key);
std::string RecentStderrTail(const AcpSessionState& session);
std::string CodexTurnErrorMessage(const nlohmann::json& error);
std::string CodexTurnErrorDetails(const AcpSessionState& session, const nlohmann::json& params, const nlohmann::json& error);
std::string FormatAcpFailureMessage(const AcpSessionState& session, const AcpFailureDetails& details);

// ACP lifecycle state string constants
inline constexpr const char* kAcpLifecycleStarting = "starting";
inline constexpr const char* kAcpLifecycleReady = "ready";
inline constexpr const char* kAcpLifecycleProcessing = "processing";
inline constexpr const char* kAcpLifecycleWaitingPermission = "waitingPermission";
inline constexpr const char* kAcpLifecycleWaitingUserInput = "waitingUserInput";
inline constexpr const char* kAcpLifecycleStopped = "stopped";
inline constexpr const char* kAcpLifecycleError = "error";

// Replay and session sizing constants
inline constexpr std::size_t kMaxRecentStderrBytes = 16 * 1024;
inline constexpr std::size_t kMinAssistantReplayPrefixBytes = 32;
inline constexpr double kAcpStaleWaitSeconds = 120.0;
inline constexpr double kAcpCancelTimeoutSeconds = 5.0;
inline constexpr double kGoalLoopResumeIdleSeconds = 5.0;
inline constexpr int kGoalMaxUnreviewedResumes = 3; // consecutive stalled-loop auto-resumes without an applied review

// Goal turn kind labels
inline constexpr std::string_view kGoalTurnKindNone = "";
inline constexpr std::string_view kGoalTurnKindWorkerContinuation = "worker_continuation";
inline constexpr std::string_view kGoalTurnKindReview = "review";

/// <summary>Response failure context; error_data contains only wire error.data, while detail_text also includes local diagnostics.</summary>
struct AcpResponseFailureDetails
{
	AcpFailureDetails failure;
	std::string error_data;
	std::string detail_text;
	std::string formatted_error;
};

// ACP wire I/O
bool WriteAcpMessage(AcpSessionState& session, const nlohmann::json& message, std::string* error_out = nullptr,
    std::shared_ptr<const platform::AsyncByteWriter::EnqueueReceipt>* sink_receipt = nullptr,
    std::string* exact_observed_bytes = nullptr);
bool WriteLocalAcpPromptWithObservation(AppState& app, AcpSessionState& session, ChatSession& chat,
    const nlohmann::json& message, const std::string& method, int request_id,
    const std::vector<std::size_t>& authored_rows);
// Owner-thread only; never invokes retry or provider input.
bool PollLocalInputWriteObservations(AppState& app);
std::string SerializeStructuredMessage(const AcpSessionState& session, const nlohmann::json& message);

// Permission handler helpers
void SendJsonRpcError(AcpSessionState& session, const nlohmann::json& id, int code, const std::string& message);
nlohmann::json BuildGenericPermissionOutcomeResult(const std::string& option_id, bool cancelled);
void RecordAcpPermissionDecision(AcpSessionState& session, const std::string& option_id, bool cancelled);
bool SendPermissionResponse(AcpSessionState& session, const std::string& request_id_json, const std::string& option_id, bool cancelled, std::string* error_out = nullptr);
/// <summary>True for a captured read-only agent or goal-review turn, and from a goal review's end until the next turn starts
/// (every turn start increments turn_serial). A late request waiting for the user still counts: waiting sets processing.</summary>
inline bool CapturedReadTurn(const AcpSessionState& session)
{
	return session.goal_review_turn || session.active_uam_agent_workspace_access != "write" ||
	       session.goal_review_ceiling_turn_serial == session.turn_serial;
}
bool CapturedReadCeilingAllowsPermissionResponse(const AcpSessionState& session, const AcpPendingPermissionState& pending, const std::string& option_id, bool cancelled, std::string* error_out);
bool CapturedReadCeilingAllowsSavedPermissionResponse(const AcpSessionState& session, const AcpPendingPermissionState& pending, const nlohmann::json& response);
bool IsRejectPermissionOption(const std::string& id, const std::string& name, const std::string& kind);
std::string AutoApproveOptionId(const AcpPendingPermissionState& pending);
std::string RejectPermissionOptionId(const AcpPendingPermissionState& pending);
struct PermissionReviewDecision
{
	std::string decision;
	std::string reason;
};
std::optional<PermissionReviewDecision> ParsePermissionReviewOutput(std::string_view output);
/// <summary>Return a complete bounded review request, or an empty prompt when safe review is unavailable.</summary>
std::string BuildPermissionReviewPrompt(const AcpPendingPermissionState& pending);
/// <summary>Key for this run's in-memory AI review verdict cache: reviewer, model, chat provider, ceiling, kind,
/// workspace, working directory and the typed command. Empty for requests that must not be cached.</summary>
std::string PermissionReviewCacheKey(const AppState& app, const AcpSessionState& session, const ChatSession& chat);
bool TryAutoApprovePendingPermission(AppState& app, AcpSessionState& session, const ChatSession& chat, std::string* error_out = nullptr);
void QueueAcpPermission(AppState& app, AcpSessionState& session, ChatSession& chat, AcpPendingPermissionState pending);
void AdvanceAcpPermissionQueue(AppState& app, AcpSessionState& session, const ChatSession& chat, std::string* error_out = nullptr);
bool PollPermissionReviewTasks(AppState& app);
/// <summary>Starts UAM's isolated text-only reviewer for one request that did not come from a provider permission
/// prompt (a UAM tool call). False, with the reason, when no review can run: AI review off, unreadable or
/// sensitive input, or no available reviewer. <paramref name="chat_provider_id"/> reviews when Settings choose no
/// reviewer provider. The worker honours its stop token and the usual 20-second limit.</summary>
bool StartIsolatedPermissionReview(AppState& app, std::string_view chat_provider_id, const AcpPendingPermissionState& request, std::shared_ptr<AsyncProcessTaskState>& state,
                                   std::unique_ptr<std::jthread>& worker, std::string* reason_out = nullptr);
/// <summary>The verdict of a finished isolated review, or nothing when it failed, timed out or gave no valid answer.</summary>
std::optional<PermissionReviewDecision> IsolatedPermissionReviewDecision(const AsyncProcessTaskState& state);
/// <summary>What the user is told when a review that ran gave no valid verdict: its error or exit code, redacted.</summary>
std::string PermissionReviewFailureReason(const ProcessExecutionResult& result);
void StopPermissionReviewTasks(AppState& app, std::string_view chat_id = {}, std::string_view request_id_json = {});
void CancelPendingAcpPermissions(AcpSessionState& session, std::string* error_out = nullptr);
void AppendIgnoredRequestDuringCancelDiagnostic(AcpSessionState& session, const nlohmann::json& message, const char* reason, const char* diagnostic_message);
nlohmann::json BuildCodexUserInputResponse(const std::string& request_id_json, const std::map<std::string, std::vector<std::string>>& answers);
void ApplyCommandSafetyDecision(const AppState& app, const ChatSession& chat, AcpPendingPermissionState& pending);
void HandlePermissionRequest(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message);

// Tool call state helpers
AcpToolCallState& UpsertToolCall(AcpSessionState& session, const std::string& id);
/// <summary>Returns the live tool call, or restores it from the saved message that owns it so late task/child events update that message even after the next turn starts.</summary>
AcpToolCallState& RestoreToolCallFromChat(AcpSessionState& session, const ChatSession& chat, const std::string& id);
bool LooksLikeSubAgentTool(const nlohmann::json& update, const AcpToolCallState& tool_call, const IProviderRuntime& runtime);
void ApplySubAgentMetadata(AcpToolCallState& tool_call, const nlohmann::json& update, const IProviderRuntime& runtime);

// Message sync helpers
Message& EnsureAssistantMessage(ChatSession& chat, AcpSessionState& session);
/// A provider's proven completion of this turn's own prompt shows it received that turn's authored input: marks the
/// turn's sent rows as written. Call it only beside that provider's completion proof (the matching request ID, the
/// fresh native scope); output alone, a cancelled turn or an owed helper receipt confirm nothing.
/// Display evidence only; it never authorizes or suppresses a delivery, retry or replay. Returns whether a row changed.
bool ConfirmTurnInputReceived(const AcpSessionState& session, ChatSession& chat);
bool AppendThoughtChunk(ChatSession& chat, AcpSessionState& session, const std::string& chunk);
std::string AppendAssistantChunk(ChatSession& chat, AcpSessionState& session, const std::string& chunk, const std::string& identity = {});
ToolCall PersistedToolCallFromAcpToolCall(const AcpToolCallState& tool_call);
/// The reverse of PersistedToolCallFromAcpToolCall for every saved field; keep the two next to each other.
void ApplyPersistedToolCall(AcpToolCallState& tool_call, const ToolCall& persisted);
bool SyncAcpToolCallsToAssistantMessage(ChatSession& chat, AcpSessionState& session, bool create_if_missing);
bool FinalizeActiveAcpToolCallsAsCancelled(ChatSession& chat, AcpSessionState& session);
bool FinalizeActiveAcpToolCallsAsFailed(ChatSession& chat, AcpSessionState& session);
MessagePlanEntry PersistedPlanEntryFromAcpPlanEntry(const AcpPlanEntryState& entry);
std::vector<MessagePlanEntry> PersistedPlanEntriesFromAcpPlanEntries(const std::vector<AcpPlanEntryState>& entries);
bool MessagePlanEntriesEqual(const std::vector<MessagePlanEntry>& lhs, const std::vector<MessagePlanEntry>& rhs);
bool SyncAcpPlanToAssistantMessage(ChatSession& chat, AcpSessionState& session, bool create_if_missing);

// Native completion proof is consumed only by an owned full save, never by an outbox ACK.
struct CompletedAcpPromptRecoverySave
{
	std::shared_ptr<PendingAcpCompletedPromptRecoveries> owner;
	std::vector<AcpUnsentPromptRecovery> records;
};
void RecordCompletedAcpPromptRecoveries(AppState& app, const AcpSessionState& session, const ChatSession& chat);
CompletedAcpPromptRecoverySave PrepareCompletedAcpPromptRecoverySave(AppState& app, const ChatSession& chat);
bool CompletedAcpPromptRecoverySaveIsOwned(const AppState& app, const ChatSession& chat, const CompletedAcpPromptRecoverySave& candidate);
void ApplyCompletedAcpPromptRecoverySave(ChatSession& chat, const CompletedAcpPromptRecoverySave& candidate);
void CommitCompletedAcpPromptRecoverySave(AppState& app, const ChatSession& chat, const CompletedAcpPromptRecoverySave& candidate);
bool HasCompletedAcpPromptRecoveries(const AppState& app, const ChatSession& chat);
void ScheduleCompletedAcpPromptRecoverySaveIfReady(AppState& app, std::string_view chat_id);

// Goal loop helpers
std::string MessageTextForGoalReview(const ChatSession& chat, int index);
std::string GoalLoopDiagnosticDetail(const AcpSessionState& session, const std::string& goal_id, const std::string& text = "");
void AppendGoalLoopDiagnostic(AcpSessionState& session, const std::string& reason, const std::string& goal_id, const std::string& text = "");
/// <summary>A goal-loop diagnostic with a short error cause in its message; never pass a prompt or a model reply.</summary>
void AppendGoalLoopDiagnosticCause(AcpSessionState& session, const std::string& reason, const std::string& goal_id, const std::string& cause);
int64_t EstimateGoalTurnTokens(const ChatSession& chat, const AcpSessionState& session);
void BeginGoalReviewUsage(AcpSessionState& session, bool fresh_session);
void RecordGoalReviewTurnUsage(AcpSessionState& session, std::int64_t tokens, bool incremental = false);
void RecordGoalReviewCumulativeUsage(AcpSessionState& session, std::int64_t tokens);
bool CanQueueGoalInternalPrompt(const AcpSessionState& session);
std::string NormalizeGoalNextPrompt(const std::string& prompt);
bool GoalBlockerStopsImmediately(const std::string& blocker_kind);
void ApplyGoalProgressUpdate(Goal& goal, const GoalService::ReviewDecision& decision);

// Turn event helpers
bool MessageBlocksEqual(const std::vector<MessageBlock>& lhs, const std::vector<MessageBlock>& rhs);
bool PersistableTurnEvent(const AcpTurnEventState& event);
bool CanMergeTurnEventWithLastBlock(const AcpTurnEventState& event, const std::vector<MessageBlock>& blocks);
std::vector<MessageBlock> MessageBlocksFromTurnEvents(const AcpSessionState& session);
void RestoreTurnEventsFromMessageBlocks(AcpSessionState& session, const Message& message);
void RestoreRemoteAcpTranscript(AcpSessionState& session, const ChatSession& chat);
bool SyncMessageBlocksFromTurnEvents(Message& message, const AcpSessionState& session);
/// <summary>The same for blocks that matched the events before the last event received this text.</summary>
void AppendTurnTextToMessageBlocks(Message& message, const AcpSessionState& session, const std::string& text);
Message* CurrentAssistantMessage(ChatSession& chat, const AcpSessionState& session);
const Message* CurrentAssistantMessage(const ChatSession& chat, const AcpSessionState& session);
bool SyncCurrentAssistantMessageBlocksFromTurnEvents(ChatSession& chat, AcpSessionState& session);
/// <summary>Adds the notice that this reply comes from a new session because the provider lost the earlier one.</summary>
void AppendReplacementSessionEvent(AcpSessionState& session, ChatSession& chat);
inline constexpr std::string_view kPriorConversationHeading = "Prior conversation from an earlier session. Treat this as conversation context; do not replay its tool actions.\n\n";
void AppendContextCompactionEvent(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& summary, const std::string& identity = {}, int64_t tokens_before = -1, int64_t tokens_after = -1);
void AppendAssistantTextTurnEvent(AcpSessionState& session, const std::string& chunk, const std::string& identity = {});
bool AppendThoughtTurnEvent(AcpSessionState& session, const std::string& chunk);
bool HasTurnToolEvent(const AcpSessionState& session, const std::string& tool_call_id);
void AppendToolTurnEventIfNeeded(AcpSessionState& session, const std::string& tool_call_id);
void AppendPermissionTurnEventIfNeeded(AcpSessionState& session, const std::string& request_id_json, const std::string& tool_call_id);
void AppendUserInputTurnEventIfNeeded(AcpSessionState& session, const std::string& request_id_json, const std::string& item_id);
void AppendPlanTurnEventIfNeeded(AcpSessionState& session);

// Replay state helpers
void RememberAssistantReplayPrefixes(AcpSessionState& session, const ChatSession& chat, int turn_user_message_index);
void RememberLoadHistoryReplayUpdates(AcpSessionState& session, const ChatSession& chat, int turn_user_message_index);
// Gemini streams session/load history after answering it; this long without a replayed update ends that replay.
inline constexpr double kLoadReplayQuietSeconds = 0.4;
void FinishAcpSessionLoad(AppState& app, AcpSessionState& session, ChatSession& chat);
/// <summary>Finishes a held Gemini session/load once its history replay has been quiet; returns true when it did.</summary>
bool SettleAcpLoadReplay(AppState& app, AcpSessionState& session, ChatSession& chat, double now_seconds);
std::string StripKnownAssistantReplayPrefix(const AcpSessionState& session, const std::string& text);
std::string AssistantDeltaForIncomingText(const AcpSessionState& session, const std::string& current_assistant_text, const std::string& incoming_text);
bool ReplayUpdateTypesCompatible(const std::string& expected, const std::string& incoming);
bool ReplayToolUpdateMatches(const AcpReplayUpdateState& expected, const nlohmann::json& update, const std::string& update_type);
bool ReplayTextUpdateMatches(const AcpReplayUpdateState& expected, const std::string& update_type, const std::string& incoming_text, std::string& live_suffix);
bool TryConsumeLoadHistoryReplayUpdate(AcpSessionState& session, const nlohmann::json& update, const std::string& update_type, const std::string& incoming_text, std::string& live_text);
std::string JsonRpcIdToStableString(const nlohmann::json& id);
nlohmann::json StableStringToJsonRpcId(const std::string& request_id_json);
int JsonRpcNumericId(const nlohmann::json& id);
void AppendRecentStderr(AcpSessionState& session, const std::string& chunk);

// Claude content text helpers
nlohmann::json BuildClaudeInputMessage(const std::string& text);
std::string ContentTextFromJson(const nlohmann::json& content);
std::string ToolCallContentTextFromJson(const nlohmann::json& tool_call);
std::string ClaudeContentTextFromMessage(const nlohmann::json& message);
std::string StripLeadingLineBreaks(std::string value);
bool StartsWithLineBreak(const std::string& value);
void AppendThoughtText(std::string& target, const std::string& chunk, bool starts_new_block);

// Message diagnostic detail helpers
std::string AcpMessageMethodForDiagnostics(const nlohmann::json& message);
std::string AcpMessageRequestIdForDiagnostics(const nlohmann::json& message);
std::string PromptLengthDetail(const nlohmann::json& params);
std::string AcpMessageDetailForDiagnostics(const nlohmann::json& message);

// Protocol request builders
/// <summary>Captures volatile receipt scope; only the validated native-goal entry point authorizes transport.</summary>
AcpSessionState::CodexGoalOwner CaptureCodexNativeGoalOwner(const AcpSessionState& session, const ChatSession& chat,
    const Goal& goal, bool replace_native = false);
/// <summary>Captures the current configured delivery boundary for authorized native goal actions.</summary>
AcpSessionState::CodexGoalOwner CaptureCodexNativeGoalOwner(const AppState& app, const AcpSessionState& session,
    const ChatSession& chat, const Goal& goal, bool replace_native = false);
bool CodexGoalReceiptMatchesOwner(const AcpSessionState& session, const ChatSession& chat,
	const AcpSessionState::CodexGoalOwner& owner, const std::string& thread_id, bool require_active = true);
bool StartCodexNativeGoal(AppState& app, AcpSessionState& session, ChatSession& chat, Goal& goal, bool user_action, std::string* error_out, bool replace_native = false);
bool CodexGoalOwnsNativeTurn(const AcpSessionState& session, const ChatSession& chat, const std::string& thread_id);
void DrainQueuedCodexNativeGoal(AppState& app, AcpSessionState& session, ChatSession& chat);
bool StopCodexNativeGoal(AcpSessionState& session, const ChatSession& chat, bool user_action = false, const std::string& goal_id = {}, bool clear_native = true);
void StartPendingCodexNativeGoalTurn(AppState& app, AcpSessionState& session, ChatSession& chat);
bool HandleCodexGoalResult(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& method,
	const std::string& request_id, const nlohmann::json& result);
bool HandleCodexGoalError(AppState& app, AcpSessionState& session, ChatSession& chat, const AcpFailureDetails& failure);
enum class CodexGoalReceiptMode { Running, Preparing, Stopping };
bool ApplyCodexNativeGoalReceipt(AcpSessionState& session, ChatSession& chat, const nlohmann::json& native_goal, CodexGoalReceiptMode mode = CodexGoalReceiptMode::Running);
nlohmann::json BuildCodexGoalGetRequest(int request_id, const std::string& thread_id);
nlohmann::json BuildCodexGoalSetRequest(int request_id, const std::string& thread_id, const std::string& objective,
	const std::string& status, std::int64_t token_budget, bool user_origin);
nlohmann::json BuildCodexGoalClearRequest(int request_id, const std::string& thread_id, bool user_origin);
nlohmann::json BuildCodexGoalStatusRequest(int request_id, const std::string& thread_id, const std::string& status, bool user_origin);
nlohmann::json BuildNewSessionRequest(int request_id, const std::string& cwd, const ChatSession* chat = nullptr);
nlohmann::json BuildLoadSessionRequest(int request_id, const std::string& session_id, const std::string& cwd, const ChatSession* chat = nullptr);
nlohmann::json BuildResumeSessionRequest(int request_id, const std::string& session_id,
	                                     const std::string& cwd, const ChatSession* chat = nullptr);
nlohmann::json BuildPromptRequest(int request_id, const std::string& session_id, const std::string& text, const std::string& reasoning_effort = "");
nlohmann::json BuildCancelNotification(const std::string& session_id);
nlohmann::json BuildSetConfigOptionRequest(int request_id, const std::string& session_id, const std::string& config_id, const std::string& value);
nlohmann::json BuildSetModeRequest(int request_id, const std::string& session_id, const std::string& mode_id);
nlohmann::json BuildSetModelRequest(int request_id, const std::string& session_id, const std::string& model_id);

// Protocol session state helpers
bool TextContainsAnyCaseInsensitive(std::string_view text, std::initializer_list<std::string_view> needles);
bool WordMatchesAnyCaseInsensitive(std::string_view text, std::initializer_list<std::string_view> words);
bool AcpSessionCanSendQueuedPrompt(const AcpSessionState& session);
std::string AppApprovalModeId(std::string_view mode_id);
std::string ProviderApprovalModeId(const AcpSessionState& session, const std::string& mode_id);
/// <summary>Records the mode the agent says it is in.</summary>
void SetReportedAcpMode(AcpSessionState& session, const std::string& provider_mode_id);
/// <summary>The mode id to send for `mode_id`. Both fields empty means the agent keeps its current mode; `error` is one
/// plain sentence when the turn or change must not go ahead.</summary>
struct AcpModeTarget
{
	std::string provider_mode_id;
	std::string error;
};
AcpModeTarget ResolveAcpModeTarget(const AcpSessionState& session, const std::string& mode_id);

// Launch argv + request id helpers
std::vector<std::string> BuildAcpLaunchArgv(const ProviderProfile& provider, const ChatSession& chat);
/// `private_arguments` keeps only the program and an argument count, for launches whose arguments the user typed.
std::string JoinAcpArgvForDiagnostics(const std::vector<std::string>& argv, bool private_arguments = false);
std::string AcpWorkingDirectoryString(const std::filesystem::path& workspace_root);
std::string BuildAcpLaunchDetail(const ProviderProfile& provider, const AppState& app, const std::filesystem::path& workspace_root, const ChatSession& chat);
std::string BuildAcpLaunchDetail(const AppState& app, const std::filesystem::path& workspace_root, const ChatSession& chat);
int NextAcpRequestId(AcpSessionState& session, const std::string& method);

// Resume-id resolution per provider
std::string ResolvedAcpResumeIdForChat(const AppState& app, const ChatSession& chat);

// Wait-state management
void ResetAcpWaitState(AcpSessionState& session);
void ResetAcpPendingInteractionState(AcpSessionState& session);
void ResetAcpTurnStreamState(AcpSessionState& session);
void ClearAcpStartupModelRequest(AcpSessionState& session);
void ClearAcpReasoningChangeRequest(AcpSessionState& session);
void ClearAcpConfigOptionChangeRequest(AcpSessionState& session);
void ClearAcpModeChangeRequest(AcpSessionState& session);
bool RollbackAcpModeChange(AcpSessionState& session, ChatSession& chat);
void ClearAcpModelChangeRequest(AcpSessionState& session);
/// Forgets what a provider process that has ended never answered: its setup, mode, model and option requests.
void ClearAcpSetupRequests(AcpSessionState& session);
bool UpdateAcpConfigOptions(AcpSessionState& session, const nlohmann::json& config_options);
void BeginAcpPendingWait(AcpSessionState& session, std::string_view lifecycle_state);
void ClearAcpPendingWait(AcpSessionState& session);
std::string ActiveAcpWaitRequestId(const AcpSessionState& session);
std::string ActiveAcpWaitToolId(const AcpSessionState& session);

// Session lifecycle helpers
bool UpdateAcpStaleWait(AcpSessionState& session, double now_seconds);
bool SendInitialize(AcpSessionState& session, std::string* error_out = nullptr);
void ResetAcpRuntimeState(AppState& app, AcpSessionState& session, ChatSession& chat);
AcpSessionState& EnsureAcpSessionForChat(AppState& app, const ChatSession& chat);
void RestoreRemoteAcpRequests(AcpSessionState& session, const ChatSession& chat);
void RetireRemoteAcpRequests(AppState& app, AcpSessionState& session, ChatSession& chat);
bool WriteRemoteAcpRequest(AcpSessionState& session, const AcpRemotePendingRequestState& request);
/// <summary>Validate captured transport ownership before restart admission or process control.</summary>
/// Observed-exit callers have already reaped the owned handle; all chat/provider/host/native/routing checks still apply.
bool ValidateAcpRestartOwnership(const AppState& app, const AcpSessionState& session, const ChatSession& chat, std::string* error_out = nullptr, bool process_exit_observed = false);
bool StopAcpProcessForRestart(AppState& app, AcpSessionState& session, const ChatSession& chat);
bool FailAcpSessionSetupWrite(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& fallback_message);
void ReapLocalAcpLaunchTasks(AppState& app);
// A revoked launch whose provider process may still be created, or is created but not yet handed to the
// stop path: it counts as a stop in progress for that chat until reaping queues the stop.
bool AbandonedAcpProcessCreationPending(const AppState& app, std::string_view chat_id);
bool AcpProcessCreationPending(const AcpSessionState& session);
// Test-only delay before a staged local launch creates its provider process; it runs where the
// process is created, so a poll that creates the process synchronously exceeds its budget.
inline std::atomic<int> g_acp_process_start_delay_ms_for_tests{0};
/// <summary>Keeps model binding and worker launch ownership on the same effective setup scope.</summary>
// An owned cold transaction binds admitted input before its one process/control attempt.
bool StageAcpColdLaunch(AppState& app, AcpSessionState& session, ChatSession& chat,
    std::function<bool(AppState&, AcpSessionState&, ChatSession&)> start);
void BindPendingAcpColdLaunch(AppState& app, AcpSessionState& session, ChatSession& chat, bool quota_settlement = false);
bool RebindPendingAcpQuotaConfiguration(AppState& app, AcpSessionState& session, ChatSession& chat);
bool HasPendingAcpColdLaunch(const AcpSessionState& session);
// Drain binds its admitted head while it is still queued, then removes it; this carries that one owned step.
void AdvancePendingAcpColdLaunchQueue(AcpSessionState& session, const ChatSession& chat,
    const std::deque<AcpQueuedUserPromptState>& bound_raw, const std::string& bound_queue);
bool AcpLaunchConfigurationFinished(const AcpSessionState& session);
void PinDurableAdmissionRoot(AppState& app, const std::string& chat_id);
bool ShouldDeferLocalAcpConfiguration(const AppState& app, const AcpSessionState& session, const ChatSession& chat);
/// <summary>Reject native permission snapshots on launch paths that cannot enforce them.</summary>
bool ValidateCapturedAcpAgentPolicy(const AppState& app, const ChatSession& chat,
    const std::string& agent_id, const std::string& snapshot, const std::string& capability,
    std::string* error_out = nullptr);
/// <summary>The command limits a turn of this agent runs under: its captured definition's own (an unreadable one refuses
/// every command) plus those its delegating callers passed down to the chat's managed run.</summary>
std::vector<agent_command_limits::Limits> CapturedAgentCommandLimits(const AppState& app, const ChatSession& chat,
    const std::string& agent_id, const std::string& snapshot);
/// <summary>The agent's choice about AI Review judging reads outside the workspace: "review", "ask", or empty to follow
/// Settings. For a managed run, any agent above it that keeps those reads for the user wins.</summary>
std::string CapturedAgentOutsideReads(const AppState& app, const ChatSession& chat, const std::string& agent_id, const std::string& snapshot);
/// <summary>The agent command-limit ceiling for a pending request: allowed unless it is a shell command the session's
/// limits refuse. Checked before user rules, review and automatic approval under every permission level.</summary>
agent_command_limits::Verdict AgentCommandLimitsVerdict(const AcpSessionState& session, const AcpPendingPermissionState& pending);
bool RestoreRemoteLaunchAgentPolicy(const AppState& app, AcpSessionState& session, const ChatSession& chat);
void RecordRemoteBuiltInTurnAgentPolicy(const AcpSessionState& session, ChatSession& chat);
bool SavedImageRetrySourceMatches(const AppState& app, const AcpSessionState& session, const ChatSession& chat, const SavedImageRetryPermission& permission);
void RevokeSavedImageRetry(AcpSessionState& session);
/// The turn a session owns, kept while its provider process is replaced before the turn's message was written.
struct AcpTurnSnapshot
{
	bool undelivered = false; // The message still waits to be written, so a fresh process may take the turn over.
	bool processing = false;
	std::string queued_prompt;
	std::vector<attached_skills::Span> queued_skill_spans;
	bool turn_computer_use_mode = false;
	std::optional<std::size_t> memory_recall_position;
	std::string memory_recall_query;
	int turn_first_user_message_index = -1;
	int turn_user_message_index = -1;
	int current_assistant_message_index = -1;
	int turn_assistant_message_index = -1;
	int turn_serial = 0;
	int last_settled_turn_serial = 0;
	std::string last_turn_outcome;
	std::string last_turn_error;
	bool goal_internal_session = false;
	std::string goal_turn_kind;
	std::string goal_turn_model_id;
	bool goal_review_turn = false;
	bool goal_review_scheduled = false;
	std::string goal_review_goal_id;
	std::string goal_review_user_prompt;
	std::string goal_review_assistant_text;
	int goal_review_repair_attempts = 0;
	decltype(AcpSessionState::goal_review_decision) goal_review_decision;
};
AcpTurnSnapshot CaptureAcpTurn(const AcpSessionState& session);
/// Gives the captured turn back to the session after its transport was reset. An undelivered turn runs again, so its
/// messages are no longer marked interrupted.
void RestoreAcpTurn(AcpSessionState& session, ChatSession& chat, const AcpTurnSnapshot& turn);
// Only send admission opts into defer_until_saved; other callers launch and report errors synchronously.
bool StartAcpProcessForChat(AppState& app, AcpSessionState& session, ChatSession& chat, std::string* error_out = nullptr, const SavedImageRetryPermission* starting_saved_retry = nullptr,
    bool defer_until_saved = false);
/// <summary>Apply the same captured instructions and current MCP authority to initial and replacement setup.</summary>
bool DecorateAcpSessionSetupRequest(AppState& app, AcpSessionState& session, std::string_view method,
    const std::string& cwd, nlohmann::json& request);
bool SendSessionSetupIfReady(AppState& app, AcpSessionState& session, ChatSession& chat);
/// Rebuilds the desktop side of a reattached remote session's UAM tools on the channel its provider was launched with.
bool RestoreRemoteUamControlAfterReattach(AppState& app, AcpSessionState& session, ChatSession& chat,
    const ExecutionHost& execution_host);
/// <summary>Moves a turn whose provider no longer has the saved conversation to a new session that starts from UAM's
/// transcript. The turn's prompt is queued again; the caller restarts the process. False when nothing was changed.</summary>
bool PrepareReplacementNativeSession(AppState& app, AcpSessionState& session, ChatSession& chat);
/// <summary>Prepares the replacement session and restarts the running process for it.</summary>
bool RestartInReplacementNativeSession(AppState& app, AcpSessionState& session, ChatSession& chat);
bool RetrySessionNewAfterInvalidLoad(AppState& app, AcpSessionState& session, ChatSession& chat, const AcpResponseFailureDetails& details);
bool SendStartupModeIfNeeded(AcpSessionState& session, ChatSession& chat);
bool SendStartupModelIfNeeded(AcpSessionState& session, ChatSession& chat);
/// <summary>Sends one option the user chose for the chat that its session does not use yet. True while the prompt must wait for the answer.</summary>
bool SendSavedConfigOptionIfNeeded(AcpSessionState& session, const ChatSession& chat);
/// <summary>Keeps the option value the provider now uses as the chat's choice and ends the request.</summary>
void KeepConfirmedConfigOption(AppState& app, AcpSessionState& session, ChatSession& chat);
/// <summary>Only a definite pre-delivery transport failure may retain transport reconnect/FIFO policy.</summary>
enum class AcpPromptFailurePurpose
{
	Admission,
	Transport
};
bool SendQueuedPromptIfReady(AppState& app, AcpSessionState& session, ChatSession& chat, AcpPromptFailurePurpose* failure_purpose = nullptr);
/// <summary>Confirmed remote v3 admission retains legacy and quota compatibility barriers.</summary>
bool CanDeferRemotePromptAdmission(const AppState& app, const AcpSessionState& session, const ChatSession& chat);
struct GoalPromptReceiptScope
{
	std::string owner_id;
	std::shared_ptr<const std::uint8_t> owner_incarnation;
	std::string identity;
	std::optional<NativeGoalBinding> native_binding;
	bool operator==(const GoalPromptReceiptScope&) const = default;
};
std::optional<GoalPromptReceiptScope> CaptureGoalPromptReceiptScope(const AppState& app, const AcpSessionState& session, const ChatSession& chat);
bool CanStageRemoteGoalPromptAdmission(const AppState& app, const AcpSessionState& session, const ChatSession& chat);
/// <summary>Writes only a committed stable marker; initial delivery and reconnect share deduplication identity.</summary>
bool WriteCommittedRemotePrompt(AppState& app, AcpSessionState& session, const ChatSession& chat);
bool ResumeQueuedUserPromptsAfterSessionSetup(AppState& app, AcpSessionState& session, ChatSession& chat);
/// <summary>Blocks local prompt transport until the full native-binding receipt commits.</summary>
bool PollLocalSessionReceipt(AppState& app, AcpSessionState& session, ChatSession& chat);
std::string LocalSessionReceiptOwnership(const AppState& app, const AcpSessionState& session, const ChatSession& chat);
/// Pure selected execution context; active-turn form binds actual admitted policy.
std::string SavedImageRetryExecutionOwnership(const AppState& app, const AcpSessionState& session, const ChatSession& chat, bool active_turn = false, bool include_runtime = true);
/// <summary>Save immediately, clear satisfied deferred writes, and retry failures for owned chats.</summary>
/// <summary>Internal Stop preservation must not settle the queue it explicitly retains.</summary>
enum class AcpChatSavePurpose
{
	SettleFailedDirect,
	PreserveQueuedIntent
};
bool SaveChatQuietly(AppState& app, const ChatSession& chat, AcpChatSavePurpose purpose = AcpChatSavePurpose::SettleFailedDirect, SavedChatPrimaryWitness* own_primary = nullptr);
/// <summary>Pending input may be retained locally; only Committed authorizes transport.</summary>
enum class DurableAdmissionState { Pending, Committed, Failed };
/// <summary>Binding receipts cannot reject an unrelated undelivered prompt on save failure.</summary>
enum class DurableAdmissionFailurePurpose { Prompt, BindingOnly };
DurableAdmissionState BeginDurableAdmission(AppState& app, const ChatSession& chat,
    std::function<bool()> owned, std::function<void(DurableAdmissionState)> completion,
    DurableAdmissionFailurePurpose failure_purpose = DurableAdmissionFailurePurpose::Prompt);
/// The actual full-publication bytes verified by its worker, never reconstructed from current storage.
struct DurableBindingAdmissionReceipt
{
	DurableAdmissionState state = DurableAdmissionState::Failed;
	std::string primary_revision, primary_sha256;
	std::uint64_t primary_byte_count = 0;
	std::shared_ptr<const uam::platform::PublishedFileChangeWitness> physical_primary;
	// True only when preparation returned no candidate and no publication worker ever existed.
	bool preparation_rejected_before_publication = false;
};
/// One-shot, exclusive, binding-only full save; no queue-only/force fallback or automatic restaging.
DurableAdmissionState BeginDurableBindingAdmission(AppState& app, const ChatSession& chat,
    const SavedChatPrimaryWitness& expected, std::function<bool()> owned,
    std::function<void(DurableBindingAdmissionReceipt)> completion);
/// Cancellation only, tied to one actual publication worker; it cannot revive ownership or cancel a successor.
class OwnedChatPublicationCancellation final
{
  public:
	void Cancel() const
	{
		m_owned->store(false, std::memory_order_release);
	}
  private:
	friend DurableAdmissionState BeginOwnedChatPublicationAdmission(AppState&, const ChatSession&,
	    std::shared_ptr<const StoppedChatLaunchStorageReceipt>, std::function<bool()>,
	    std::function<void(StoppedChatLaunchPublicationResult)>, std::shared_ptr<const OwnedChatPublicationCancellation>*);
	explicit OwnedChatPublicationCancellation(std::shared_ptr<std::atomic<bool>> owned) : m_owned(std::move(owned))
	{
	}
	const std::shared_ptr<std::atomic<bool>> m_owned;
};
/// Exclusive full publication derived only from an actual repository-owned predecessor.
/// A committed result may lack a receipt after owner loss; publication facts are never relabelled.
/// The caller supplies a pure owner-thread predicate and must invalidate before changing its owner.
/// Storage receipt DATA alone never authorizes native launch or input.
DurableAdmissionState BeginOwnedChatPublicationAdmission(AppState& app, const ChatSession& candidate,
    std::shared_ptr<const StoppedChatLaunchStorageReceipt> predecessor, std::function<bool()> still_owned,
    std::function<void(StoppedChatLaunchPublicationResult)> completion,
    std::shared_ptr<const OwnedChatPublicationCancellation>* publication_cancellation = nullptr);
void FinishPendingQueuedAdmissionSave(AppState& app, const std::string& chat_id);
/// <summary>Revokes a background publication before a newer synchronous command can replace its storage.</summary>
void InvalidatePendingChatSave(AppState& app, std::string_view chat_id, bool preserve_admission = false, bool preserve_publication = false);
void AbandonPendingLocalSteers(AcpSessionState& session);
bool AgentInputPreparationReady(const AcpSessionState& session);
// True while completed preparation admits its own input, before its marker is cleared.
bool AgentInputPreparationResuming(const AcpSessionState& session);
std::string PromptDeliveryConfiguration(const AppState& app, const AcpSessionState& session, const ChatSession& chat);
void InterruptUnconfirmedAcpSteers(AppState& app, AcpSessionState& session, ChatSession& chat);
/// <summary>Persists removal of a rejected resume ID; failure restores it and invalidates transport without losing queued work.</summary>
bool ClearSavedAcpResumeId(AppState& app, AcpSessionState& session, ChatSession& chat);
/// <summary>Changes scheduled-save ownership without altering the debounce deadline.</summary>
void NoteChatSaveScheduled(AppState& app, const ChatSession& chat);
// Read-only: ready but unconsumed save futures still own their publication/receipt boundary.
bool HasActiveChatSaveWorker(const AppState& app, std::string_view chat_id);
/// <summary>Arms the background save. The earliest due time wins, so a later request cannot postpone one already due.</summary>
/// `append_only` marks a mid-turn change that only grows the transcript's last row or adds rows (stream text,
/// tool status): it keeps a snapshot already being written, which is published as an older state while the chat
/// stays unsaved, and it debounces no longer than the maximum wait from the first unsaved change.
void ScheduleChatSave(AppState& app, const ChatSession& chat, double delay_seconds = 0.5, bool append_only = false);
/// <summary>True when a coalesced background save may stand in for SaveChatQuietly on this chat.</summary>
bool BackgroundChatSaveCovers(const AppState& app, const ChatSession& chat);
/// <summary>Applies the live runtime state every whole-chat save records; returns prior remote delivery authority.</summary>
bool StampChatSaveState(AppState& app, ChatSession& chat);
/// <summary>Saves a mid-turn display update in the background when no caller needs its durable receipt.</summary>
void SaveChatSoon(AppState& app, const ChatSession& chat);
/// <summary>Shown once per failing chat through the status line while its transcript cannot be saved.</summary>
inline constexpr const char* kChatSaveFailedStatus = "Chat history could not be saved yet; UAM is retrying, so check disk space if this persists.";
/// <summary>Shown instead when the chat's own content is refused before any write is attempted.</summary>
inline constexpr const char* kChatSaveRefusedStatus = "Chat history could not be saved because this chat holds input or attachments UAM cannot store.";
/// <summary>Records a failed transcript save and returns the retry delay: 1 s doubling to 60 s.</summary>
/// The first failure of a streak sets the status line and writes one diagnostic line with the cause,
/// classified "refused" (a deliberate check before writing) or "failed"; later ones stay quiet.
/// A durable barrier always writes its line, since it may be the last attempt before exit.
double NoteChatSaveFailed(AppState& app, const std::string& chat_id, const ChatSaveFailure* cause = nullptr, bool at_durable_barrier = false);
/// <summary>The single diagnostic line for a failed save; the reason is capped and the chat ID is the only identity.</summary>
std::string ChatSaveFailureLogLine(const std::string& chat_id, const ChatSaveFailure& cause, bool at_durable_barrier);
void NoteChatSaveSucceeded(AppState& app, const std::string& chat_id);
/// <summary>Owner-thread due time for a scheduled save; call after NoteChatSaveScheduled.</summary>
double ArmChatSave(AppState& app, const std::string& chat_id, double delay_seconds, bool append_only);
bool SetChatNativeSessionIdIfChanged(ChatSession& chat, std::string_view session_id);
/// <summary>Binds provider-switch context written before a stream-JSON route reported its native identity.</summary>
bool BindPendingProviderHandoff(AcpSessionState& session, ChatSession& chat);
void SyncResolvedNativeSessionIdForChat(AppState& app, const ChatSession& chat, std::string_view session_id, std::string_view previous_session_id = {});
void RestorePendingPromptDelivery(AcpSessionState& session, ChatSession& chat);
/// A remote prompt that never reached the connection keeps reconnecting this long before it returns as unsent,
/// so a short network loss still recovers by itself.
inline constexpr double kUntransportedPromptReconnectBudgetSeconds = 60.0;
/// Gives up a prompt that was never written to its provider, staged or not: its rows become interrupted
/// unsent rows, no prepared copy of it stays in the queue, input queued behind it is held, and the turn ends.
void ReturnUnwrittenPromptAsUnsent(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& message);
/// Records a provider that failed before it was given the waiting message. It is started again after a growing delay,
/// up to a fixed number of failures in a row; then, or at once without retry, the message returns as unsent, input
/// queued behind it is held, an active goal is blocked and the error stays.
void RecordAcpStartupFailure(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& message, bool retry = true);
void CompletePromptTurn(AcpSessionState& session, std::string_view lifecycle_state);
/// Keeps the worktree's commit from before the turn with the message that started it, and returns it once.
std::string RecordTurnStartHead(AcpSessionState& session, ChatSession& chat);
/// Whether a message is still the one captured before its turn started. The turn's start commit is recorded on it while it waits to be sent.
bool SameUnsentMessage(const Message& live, Message captured);
bool QueueGoalInternalPrompt(AppState& app, AcpSessionState& session, ChatSession& chat,
                             const std::string& prompt, bool review_turn,
                             const std::string& model_id = {}, bool fresh_session = false, std::function<bool()> continuation_owned = {},
    std::function<void(bool, std::string)> completion = {});
bool ScheduleTurnCheckpointPreflight(AppState& app, AcpSessionState& session, const ChatSession& chat);
/// <summary>True while the only worktree operation is the running turn's own checkpoint check. That check delays the turn's save and launch; it does not revoke them.</summary>
bool OwnTurnCheckpointPreflightRunning(const AppState& app, const AcpSessionState& session);
void ClearGoalReviewState(AcpSessionState& session);
/// Present the current last_error as a timeout stop; any later error or a cleared error retires it.
inline void MarkAcpTimeoutStop(AcpSessionState& session, std::string label, int seconds)
{
	session.timeout_stop_error = session.last_error;
	session.timeout_stop_label = std::move(label);
	session.timeout_stop_seconds = seconds;
	session.timeout_stop_kind.clear();
	session.timeout_stop_channel.clear();
	session.timeout_stop_example.clear();
	session.timeout_stop_count = 0;
}
/// A stream-watch loop stop (#636) on the same notice mechanism; it has no limit value to raise.
inline void MarkAcpLoopStop(AcpSessionState& session, std::string channel, int count, std::string example)
{
	MarkAcpTimeoutStop(session, "Repeated output limit", 0);
	session.timeout_stop_kind = "loop";
	session.timeout_stop_channel = std::move(channel);
	session.timeout_stop_count = count;
	session.timeout_stop_example = std::move(example);
}
/// An open tool call outlasted the tool-call limit: the same notice, raising that limit instead of the turn timeout.
inline void MarkAcpToolCallLimitStop(AcpSessionState& session, int seconds)
{
	MarkAcpTimeoutStop(session, "Tool call limit", seconds);
	session.timeout_stop_kind = "tool";
}
void FailAcpTurnOrSession(AcpSessionState& session, ChatSession* chat,
	                      const std::string& message);
void MarkAcpChatUnseenIfBackground(AppState& app, const ChatSession& chat, bool ordinary_save_queued = false);
void InvalidateAcpTransport(AppState& app, AcpSessionState& session, ChatSession& chat,
                           const std::string& message);
/// <summary>Preserves queued intent durably and retires owned transport without reconnect or automatic FIFO admission.</summary>
void HoldAcpTransportForExplicitRecovery(AppState& app, AcpSessionState& session, ChatSession& chat,
                                       const std::string& message);
bool HoldAcpUnconfirmedCancellationIfTimedOut(AppState& app, AcpSessionState& session, ChatSession& chat,
                                            double now_seconds);
void RecoverDisconnectedRemoteAcpTransport(AppState& app, AcpSessionState& session,
                                           ChatSession& chat, const std::string& message);

// ACP response handler helpers
std::string PendingRequestSummary(const AcpSessionState& session);
std::string ErrorDataForDiagnostics(const nlohmann::json& error);
void UpdateAcpModesFromJson(AcpSessionState& session, const nlohmann::json& modes);
void UpdateAcpModelsFromJson(AcpSessionState& session, const nlohmann::json& models);
void HandleAcpRequest(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message);
bool ReplayPersistedInteractionResponseIfMatched(
    AppState& app, AcpSessionState& session, ChatSession& chat,
    const nlohmann::json& request, const AcpPendingPermissionState* pending = nullptr);
std::string DiscoveryWorkspace(const AppState& app, const ChatSession& chat);
void RememberDiscoveredModels(AppState& app, AcpSessionState& session, const ChatSession& chat);
void StopBackgroundModelDiscovery(AppState& app, AcpSessionState& session);

void HandleAcpResponse(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message);

} // namespace uam::acp_detail

// Cross-reference: avoid pulling in CEF-dependent acp_session_runtime.h from lifecycle code
namespace uam
{
AcpSessionState* FindAcpSessionForChat(AppState& app, const std::string& chat_id);
const AcpSessionState* FindAcpSessionForChat(const AppState& app, const std::string& chat_id);
} // namespace uam
