#pragma once
#include <chrono>
#include <cstddef>
#include <functional>

#include "cef/cef_includes.h"
#include "common/state/app_state.h"
#include "common/runtime/acp/acp_session_state_helpers.h"

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace uam
{

	/// Snapshot of one producer's admission only. No delivery, durability, replay or control authority.
	/// The input UUID is native allocated; callers may retain this copied value but cannot supply it.
	struct AcpInputAdmission
	{
		enum class Kind { Queued, RecordedRow, PreparingWithoutRow };
		struct QueueCoordinate
		{
			std::string id;
			int revision = 0;
		};
		struct RowCoordinate
		{
			std::size_t raw_row_index = 0;
			std::string created_at;
		};
		std::string native_input_id;
		std::optional<std::string> origin_request_id;
		Kind kind = Kind::PreparingWithoutRow;
		std::optional<QueueCoordinate> queued;
		std::optional<RowCoordinate> recorded_row;
	};

	/// Shown to the user as they are, for a turn and for a live mode change.
	inline constexpr std::string_view kAgentHasNoPlanMode = "This agent has no Plan mode, so UAM cannot keep it read-only and sent nothing. "
	    "Leave Plan or the read-only agent to use it in this chat.";
	inline constexpr std::string_view kAgentStaysInAutopilot = "This agent is in a mode that skips approvals and UAM knows no safe mode to move it to, so UAM sent nothing.";
	inline constexpr std::string_view kAgentStaysInAcceptEdits = "This agent is in a mode that accepts edits without asking and UAM knows no mode that asks, so UAM sent nothing. "
	    "Choose Accept edits, or start a new chat.";

	bool HasPendingAgentInputForWorkspace(const AppState&, const ChatSession&);
	AcpSessionState* FindAcpSessionForChat(AppState& app, const std::string& chat_id);
	const AcpSessionState* FindAcpSessionForChat(const AppState& app, const std::string& chat_id);

bool SendAcpPrompt(AppState& app, const std::string& chat_id, const std::string& text, const std::vector<std::string>& markdown_store_files = {}, const std::vector<MessageAttachment>& attachments = {}, bool goal_mode = false, std::string* error_out = nullptr, const std::string& goal_id = {}, bool computer_use_mode = false, const std::optional<std::string>& origin_request_id = std::nullopt, std::optional<AcpInputAdmission>* admission_out = nullptr);
bool SendAcpPrompt(AppState& app, const std::string& chat_id, const std::string& text, std::string* error_out);
/// <summary>True while a Send that retires an empty queue hold still awaits its admission save.</summary>
bool AcpEmptyHeldSendPending(const AppState& app, const std::string& chat_id);
bool SteerAcpPrompt(AppState& app, const std::string& chat_id, const std::string& text, const std::vector<std::string>& markdown_store_files = {}, const std::vector<MessageAttachment>& attachments = {}, bool goal_mode = false, std::string* error_out = nullptr, const std::string& goal_id = {}, bool computer_use_mode = false);
bool RemoveQueuedAcpPrompt(AppState& app, const std::string& chat_id, std::size_t index, std::string* error_out = nullptr, const std::optional<std::pair<std::string, int>>& expected = std::nullopt);
/// Explicit retry of one exact retained direct receipt; it never infers delivery from history.
bool RetryQueuedAcpPrompt(AppState& app, const std::string& chat_id, const std::pair<std::string, int>& expected, std::string* error_out = nullptr);
/// Shared Retry eligibility for the single row-less direct receipt held by a failed repository baseline.
/// A missing session is the restored state that RetryQueuedAcpPrompt rebuilds from the saved held outbox.
bool AcpBaselineHoldRetryAllowed(const AppState& app, const ChatSession& chat, const AcpSessionState* session);
bool SteerQueuedAcpPrompt(AppState& app, const std::string& chat_id, std::size_t index, std::string* error_out = nullptr, const std::optional<std::pair<std::string, int>>& expected = std::nullopt);
/// <summary>Updates an undispatched prompt while preserving captured context and optional retained attachment IDs.</summary>
bool EditQueuedAcpPrompt(AppState& app, const std::string& chat_id, const std::string& prompt_id, int expected_revision,
    const std::string& text, std::string* error_out = nullptr,
    const std::optional<std::vector<std::string>>& retained_attachment_ids = std::nullopt);
/// <summary>Reorders the exact observed queue; stale identities or revisions reject the operation.</summary>
bool ReorderQueuedAcpPrompts(AppState& app, const std::string& chat_id, const std::vector<std::pair<std::string, int>>& expected, const std::vector<std::string>& ordered_ids, std::string* error_out = nullptr);
/// <summary>Durably resumes only the exact observed held queue before scheduling delivery.</summary>
bool ResumeQueuedAcpPrompts(AppState& app, const std::string& chat_id, const std::vector<std::pair<std::string, int>>& expected, std::string* error_out = nullptr);
bool StartAcpModelDiscovery(AppState& app, const std::string& chat_id, std::string* error_out = nullptr, bool stop_when_complete = false);
/// Host admission may hold the start (background budget or load on that computer): it then returns false with
/// admission_held set and the one-line wait in error_out; queue it with QueueAcpModelDiscoveryAdmissionRetry.
bool StartEphemeralAcpModelDiscovery(AppState& app, const std::string& provider_id, const std::string& workspace_directory, const std::string& execution_host_id = "local", std::string* error_out = nullptr, bool* admission_held = nullptr);
/// Keeps a discovery held by host admission and starts it once its computer admits it.
void QueueAcpModelDiscoveryAdmissionRetry(AppState& app, const std::string& provider_id, const std::string& workspace_directory, const std::string& execution_host_id);
bool QueueAcpModelDiscoveryCompatibilityRetry(AppState& app, const std::string& chat_id, const std::string& provider_id, const std::string& workspace_directory, const std::string& execution_host_id, const std::string& blocked_reason);
bool RetryCompatibilityBlockedAcpModelDiscoveries(AppState& app);
bool RetryLastAcpPrompt(AppState& app, const std::string& chat_id, std::string* error_out = nullptr);
/// Current local-mutation eligibility, distinct from delivery classification; rechecked when saving.
std::vector<int> EditableUnsentAcpMessageIndices(const AppState& app, const ChatSession& chat);
/// <summary>Raw authored indices excluded from delivered history only when their own interval has no output.</summary>
std::vector<int> KnownUnsentAcpMessageIndices(const AppState& app, const ChatSession& chat);
/// True while the chat has a row the user can still retry, edit or remove; a removed row or one with later output does not count.
bool ChatHasUnsentAcpPrompt(const AppState& app, const ChatSession& chat);
/// A saved unsent-prompt record whose message is still an unanswered, unremoved unsent row of the chat's provider. It reads
/// saved rows only, never runtime state, so the answer does not change while a reconnect or stop retry runs. A record with
/// no such row can be neither sent nor removed. Unloaded history counts, because its rows are unknown.
bool ChatHasActionableUnsentRecovery(const ChatSession& chat);
/// True while a remote turn or delivery may already have received the chat's latest input.
bool ChatHasUncertainRemoteInput(const ChatSession& chat);
/// Gives up a turn the user accepted may have run: settles its rows and saves stranded input as an unsent row, before a provider switch saves.
void AbandonUncertainRemoteTurn(AppState& app, ChatSession& chat, const std::string& previous_provider_id);
/// After the provider switch saves, an active goal that was waiting on the abandoned turn is blocked rather than left waiting.
void BlockActiveGoalForAbandonedTurn(AppState& app, ChatSession& chat);
/// The helper is gone, so its token, cursors and protocol no longer describe anything.
void ForgetStoppedRemoteProcess(ChatSession& chat);
/// <summary>Reports whether a helper install for a host is running in this process; registered by the install handler.</summary>
/// A recovery reattach is let through while the install only waits for busy work; a plain relaunch waits throughout.
using RemoteHelperInstallProbe = bool (*)(std::string_view host_id, bool recovery);
void SetRemoteHelperInstallProbe(RemoteHelperInstallProbe probe);
/// <summary>True while this chat's host installs its helper in this process: a remote reconnect waits instead of racing it (#771).</summary>
bool RemoteReconnectHeldForHelperInstall(const ChatSession& chat, bool recovery);
/// Attaches to the old helper only to stop it, retrying until the host answers; a new launch waits for that confirmation.
void RetireRemoteHelper(AppState& app, ChatSession& chat);
/// <summary>Latest legacy draft authorized for explicit fresh-session retry without replaying any earlier draft.</summary>
std::vector<int> RecoverableUnsentAcpMessageIndices(const AppState& app, const ChatSession& chat);
bool DiscardUnsentAcpMessage(AppState& app, const std::string& chat_id, int message_index, const std::string& expected_messages_digest, std::string* error_out = nullptr);
/// <summary>Locally edits one proven unsent row; optional resource selections retain existing native and skill snapshots.</summary>
bool EditUnsentAcpMessage(AppState& app, const std::string& chat_id, int message_index, const std::string& expected_messages_digest, const std::string& text, std::string* error_out = nullptr, const std::optional<std::vector<std::string>>& retained_attachment_ids = std::nullopt, const std::optional<std::vector<std::string>>& retained_markdown_store_files = std::nullopt);
bool RetryFailedAcpMessage(AppState& app, const std::string& chat_id, int message_index, std::string* error_out = nullptr);
bool DrainNextQueuedAcpUserPrompt(AppState& app, AcpSessionState& session, ChatSession& chat);
bool PersistQueuedAcpUserPromptsAsInterrupted(AcpSessionState& session, ChatSession& chat);
/// <summary>Requests native compaction in a ready idle session without deleting saved history.</summary>
/// Whether the checked CLI on the chat's host meets the runtime's compaction minimum; nullopt while no version is known.
std::optional<bool> AcpCompactionVersionSatisfied(const AppState& app, const IProviderRuntime& runtime, std::string_view provider_id, std::string_view execution_host_id);
/// Requests native manual compaction. Instructions reach only runtimes that accept them; instructions_used reports whether they will.
bool CompactAcpSession(AppState& app, const std::string& chat_id, std::string* error_out = nullptr, const std::string& instructions = {}, bool* instructions_used = nullptr);
/// <summary>Adds one agent-published HTML view to the live turn's assistant message; false when the id already exists.</summary>
bool AppendAcpHtmlView(AcpSessionState& session, ChatSession& chat, const std::string& view_id, const std::string& title, const std::string& html);
/// <summary>Removes an HTML view whose publication could not be durably recorded.</summary>
void RemoveAcpHtmlView(AcpSessionState& session, ChatSession& chat, const std::string& view_id);
/// Error returned to a pending UAM Control request abandoned by a turn stop; callers name non-user stops.
inline constexpr const char* kAcpUserStopDeclineReason = "The user stopped this turn before this request was answered.";
inline constexpr const char* kAcpTimeoutDeclineReason = "The turn timed out without provider activity before this request was answered.";
bool CancelAcpTurn(AppState& app, const std::string& chat_id,
                   std::string* error_out = nullptr, bool update_goal_state = true,
                   bool preserve_queued_prompts = false, bool hold_preserved_queue = false,
                   const char* uam_request_decline_reason = kAcpUserStopDeclineReason);
void FinalizeAcpTurnInactivityTimeout(AppState& app, AcpSessionState& session, ChatSession& chat, bool maintenance_operation = false);
bool HandleAcpTurnInactivityTimeout(AppState& app, AcpSessionState& session, ChatSession& chat, double now_seconds);
/// <summary>Stops a provider; internal recovery may preserve held intent instead of discarding it.</summary>
bool StopAcpSession(AppState& app, const std::string& chat_id, AcpStopPurpose purpose = AcpStopPurpose::Interrupt, bool preserve_held_queue = false, std::shared_ptr<IPlatformProcessService> stop_service = {});
bool SetAcpSessionMode(AppState& app,
                       const std::string& chat_id,
                       const std::string& mode_id,
                       std::string* error_out = nullptr,
                       std::optional<std::string> previous_chat_mode_id = std::nullopt,
                       std::optional<std::string> previous_command_safety_tier = std::nullopt);
bool SetAcpSessionModel(AppState& app, const std::string& chat_id, std::string model_id, std::string* error_out = nullptr, std::optional<std::string> previous_chat_model_id = std::nullopt);
/// The chat's own setting that a provider option repeats, from the running provider's options or the last ones it offered.
AcpChatSetting ChatSettingOfAcpConfigOption(const AppState& app, const std::string& chat_id, const std::string& config_id);
bool SetAcpSessionConfigOption(AppState& app, const std::string& chat_id, const std::string& config_id, const std::string& value, std::string* error_out = nullptr);
bool TryAutoApprovePendingAcpPermission(AppState& app, const std::string& chat_id, std::string* error_out = nullptr);
bool ResolveAcpPermission(AppState& app,
                          const std::string& chat_id,
                          const std::string& request_id_json,
                          const std::string& option_id,
                          bool cancelled,
                          std::string* error_out = nullptr);
bool ResolveAcpUserInput(AppState& app,
                         const std::string& chat_id,
                         const std::string& request_id_json,
                         const std::map<std::string, std::vector<std::string>>& answers,
                         std::string* error_out = nullptr);

/// <summary>True while a local stop was settled for the user at its exit deadline but its process has still not been seen to exit. AcpStopInProgress stays true too, so nothing may start another process for the chat.</summary>
bool AcpStopExitUnobserved(const AppState& app, std::string_view chat_id);
inline constexpr const char* kAcpProcessExitUnobservedMessage = "The previous provider process is still exiting, so nothing new was started.";
bool PollCompletedAcpProcessStops(AppState& app, CefRefPtr<CefBrowser> browser);
bool PollAllAcpSessions(AppState& app, CefRefPtr<CefBrowser> browser = nullptr);
/// A stop that is queued or running now. AcpStopInProgress also counts a remote stop the host never confirmed.
bool AcpStopInFlight(const AppState& app, std::string_view chat_id);
bool AcpStopInProgress(const AppState& app, std::string_view chat_id);
bool EnsureAcpStopProgress(AppState& app, std::string_view chat_id);
/// <summary>
/// The user's explicit override of a remote stop the host never confirmed: settles the chat as stopped without proof,
/// so a process may still be running on the host. Refused until the stop has stayed unconfirmed long enough to be offered.
/// A refusal changes nothing. When only saving the cleared records failed, the chat is already settled in memory,
/// the save retries and this returns false with an error that says so.
/// </summary>
bool TreatUnconfirmedRemoteStopAsStopped(AppState& app, const std::string& chat_id, std::string* error_out = nullptr);
/// <summary>What to tell the user when EnsureAcpStopProgress refuses: the unobserved-exit explanation when that is the reason, otherwise the caller's ordinary "stopping" text.</summary>
inline const char* AcpStopRefusalMessage(const AppState& app, std::string_view chat_id, const char* fallback)
{
	return AcpStopExitUnobserved(app, chat_id) ? kAcpProcessExitUnobservedMessage : fallback;
}
void TransferStdioProcessFields(platform::StdioProcessPlatformFields& source, platform::StdioProcessPlatformFields& destination);
void QueueAcpProcessStop(AppState& app, platform::StdioProcessPlatformFields& process, std::string_view chat_id = {}, AcpStopPurpose purpose = AcpStopPurpose::Interrupt, bool observe_exit = false, std::shared_ptr<IPlatformProcessService> stop_service = {});
bool PrepareCodexThreadForRuntimeLaunch(AppState& app, const ChatSession& chat, std::string* error_out = nullptr);
std::size_t RestoreRemoteAcpSessionsAfterRestart(AppState& app, bool initial_restore = true);
std::size_t RetryPendingRemoteAcpSessionHydration(AppState& app);
bool FlushPendingChatSaves(AppState& app, bool force = false);
/// <summary>Returns every live chat-save worker to its starting priority; call before blocking or spinning on chat saves (#526, #647).</summary>
void RaiseAllChatSaveWorkersForBarrier(AppState& app) noexcept;
/// <summary>Test hook: waits until no chat-save worker thread is running, in any AppState, or until the timeout; true when none is (#1213).
/// Workers outlive a revoked save or a destroyed AppState and keep writing under its data root until they finish.</summary>
bool WaitForChatSaveWorkersForTests(std::chrono::milliseconds timeout);
/// <summary>After normal hydration, settle only proven stopped direct receipts without replay.</summary>
bool SettleStoppedDirectAcpAdmissions(AppState& app, ChatSession& chat);
/// Full-primary publication facts are distinct from current caller eligibility.
struct ControlAuditSaveResult
{
	bool finished = false;
	bool published = false;
	bool eligible = false;
	std::string primary_revision;
};
struct ControlAuditSaveTicket;
/// Only actual full publication containing this exact bounded audit entry can acknowledge it.
std::shared_ptr<ControlAuditSaveTicket> ScheduleControlAuditSave(AppState& app,
    const ChatSession& chat, const UamControlAuditRecord& record, std::function<bool()> still_owned);
ControlAuditSaveResult PollControlAuditSave(const std::shared_ptr<ControlAuditSaveTicket>& ticket);
struct RemoteOutputAckSaveTicket;
/// Background save of a remote chat whose current delivered output cursors must be durable before the helper
/// is acknowledged; only a full primary publication carrying exactly those cursors certifies it.
/// Returns null when an exclusive publication owns the chat's save (the caller saves synchronously instead).
std::shared_ptr<RemoteOutputAckSaveTicket> ScheduleRemoteOutputAckSave(AppState& app, const ChatSession& chat);
/// Empty while the save is pending; true once certified; false when its save task was lost and must be scheduled again.
std::optional<bool> PollRemoteOutputAckSave(const std::shared_ptr<RemoteOutputAckSaveTicket>& ticket);

struct WorkspaceChatSaveTicket;
enum class WorkspaceChatSaveRevocation
{
	OwnedRevoked,
	ForeignNewer,
	NotOwned
};
/// <summary>Schedules a full workspace save with an independently owned acknowledgement.</summary>
std::shared_ptr<WorkspaceChatSaveTicket> ScheduleWorkspaceChatSave(AppState& app, const ChatSession& chat, std::function<void(bool)> completion);
/// <summary>Revokes only an unchanged captured workspace publication or its own failed retry; returns NotOwned before full snapshot capture, including unstarted force barriers.</summary>
WorkspaceChatSaveRevocation RevokeWorkspaceChatSave(AppState& app, const std::shared_ptr<WorkspaceChatSaveTicket>& ticket);

/// <summary>Acknowledges an icon intent only after a matching full snapshot is published.</summary>
bool DeferChatIconSaveResult(AppState& app, const std::string& chat_id, const CustomIcon& expected, std::function<bool()> owned, std::function<void(bool)> completion);
/// <summary>Defers an admission acknowledgement until the owning input is durable in its snapshot or queue journal.</summary>
bool DeferChatSaveResult(AppState& app, const std::string& chat_id, std::function<void(bool)> completion, bool queued_admission = false);
void ResolvePendingChatSaveResults(AppState& app, const std::string& chat_id, bool saved);
void FinalizePendingAcpRemoteStopsForExit(AppState& app);
void FastStopAcpSessionsForExit(AppState& app);

std::vector<std::string> BuildAcpLaunchArgvForTests(const ChatSession& chat);
std::string BuildAcpLaunchDetailForTests(const std::filesystem::path& workspace_root, const ChatSession& chat);
std::string BuildAcpLaunchDetailForTests(const AppState& app, const std::filesystem::path& workspace_root, const ChatSession& chat);
std::string BuildAcpSetModeRequestForTests(int request_id, const std::string& session_id, const std::string& mode_id);
std::string BuildAcpSetModelRequestForTests(int request_id, const std::string& session_id, const std::string& model_id);
std::string BuildCodexUserInputResponseForTests(const std::string& request_id_json, const std::map<std::string, std::vector<std::string>>& answers);
std::string ResolveAcpSessionResumeIdForTests(const AppState& app, const ChatSession& chat);
bool ProcessAcpLineForTests(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& line);
bool UpdateAcpStaleWaitForTests(AcpSessionState& session, double now_seconds);
std::string AutoApproveOptionIdForTests(const AcpPendingPermissionState& pending);
bool ResumeStalledGoalLoopForTests(AppState& app, AcpSessionState& session, ChatSession& chat, double now_seconds);
double AcpReconnectDelaySecondsForTests(int attempt);
double RemoteTurnReconnectDelaySecondsForTests(int attempt);
void ScheduleAcpReconnectForTests(AcpSessionState& session, double now_seconds);
void RecordAcpReconnectFailureForTests(AppState& app, AcpSessionState& session, ChatSession& chat, double now_seconds, const std::string& error);

} // namespace uam
