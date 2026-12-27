#pragma once

#include "app/provider_model_catalog_service.h"
#include "app/execution_routing_service.h"
#include "app/repository_route_match_service.h"
#include "common/utils/store_load_fence.h"
#include "common/models/app_models.h"
#include "common/memory/memory_worker_failure_pause.h"
#include "common/paths/workspace_lease.h"
#include "common/config/frontend_actions.h"
#include "common/platform/platform_state_fields.h"
#include "common/platform/observed_process_stop.h"
#include "common/provider/provider_profile.h"
#include "common/provider/attached_skill_resources.h"
#include "common/runtime/host_admission.h"
#include "common/runtime/terminal/terminal_dimensions.h"
#include "common/runtime/host_load_sampler.h"
#include "common/runtime/stream_watch.h"
#include "common/security/read_only_command.h"

#include <atomic>
#include <array>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class IProviderRuntime;
struct PreparedChatSave;
struct PreparedMemoryOutput;

namespace uam
{
	namespace claude_preinput { class Observation; }
	namespace html_view { class RenderChecker; }
	namespace usage { class AccountAllowanceService; }

	class StartupNativeImportService;
	class StorageRetentionService;
	class PrWatchService;
	class TimerService;
	class DataFolderSettingsService;
	class OpenCodeNativeActivityService;
	class ManagedSubagentCancellationReceipt;
	class ManagedWorktreeFamily;
	struct ManagedInitialHistoryCatalogue;
	struct OpenCodeNativeCompanion;
	struct OpenCodeTerminalActivityObserver;
	struct WorktreeLaunchPreparationTask;
	struct TerminalNativeMediaCoordinator;
	struct CliTerminalHistoryGeneration
	{
		std::atomic<bool> revoked{false};
		std::atomic<bool> stopped{false};
	};
	enum class OpenCodeCompactionGateState;

	namespace fs = std::filesystem;
	struct ChatBaselinePreparation;

	/// <summary>
	/// Runtime state for one embedded provider CLI terminal instance.
	/// PTY output is forwarded to xterm.js in the React frontend via
	/// uam::PushCliOutput().
	/// </summary>
	enum class CliTerminalTurnState
	{
		Unknown,
		Idle,
		Busy,
	};

	enum class CliTerminalLifecycleState
	{
		Disabled,
		Stopped,
		Unknown,
		Idle,
		Busy,
		ShuttingDown,
	};

	struct CliContextPreparation
	{
		std::atomic<bool> finished{false};
		std::stop_source cancellation;
		std::string baseline;
		std::string chat_id;
		std::vector<std::string> argv;
		std::vector<std::pair<std::string, std::string>> environment;
		std::filesystem::path provider_configuration_directory;
		std::string channel;
		bool history_preparation = false;
		std::string prepared_context;
		std::string storage_revision;
		std::vector<Message> baseline_messages;
		std::shared_ptr<PreparedChatSave> prepared_chat_save;
		std::string error;
		bool succeeded = false;
	};

	struct CliContextPreparationTask
	{
		std::shared_ptr<CliContextPreparation> state;
		std::unique_ptr<std::jthread> worker;
	};

	struct CodexActivityStringCursor
	{
		bool discard_checkpoint_tail = false;
		bool inside_string = false;
		bool escaped = false;
		bool compacting = false;
		std::string token;
		int token_expected_bytes = 0;
	};

	struct PendingManagedInitialMention;
	struct PendingManagedFollowup;
	struct ManagedFollowupCompletedOwnerWitness;
	struct ManagedInitialRuntimeOwner;
	/// Runtime lookup over the provider event receipts saved in a chat's messages; see copilot_event_receipts.h.
	struct ProviderEventReceiptIndex
	{
		std::unordered_set<std::string> saved;
		std::unordered_set<std::string> partial;         ///< Streamed pieces of the running turn.
		std::unordered_set<std::string> settled_partial; ///< Streamed pieces of finished turns, still to be dropped.
		std::size_t message_count = 0;
		std::size_t receipt_count = 0;
		std::uintmax_t settled_cursor = 0; ///< Remote output already acknowledged when settled_partial last grew.
	};

	struct AcpSessionState;
	struct PendingAcpPromptDelivery;
	struct LocalInputWriteObservation;
	struct ManagedParentContinuationLease;
	struct PendingAcpCompaction;
	struct PendingLocalAcpLaunch;
	struct PendingLocalSessionReceipt;
	struct PendingAgentInputPreparation;
	struct PendingQueuedHistoryPreparation;
	struct ClaudeQuotaHistoryTask;
	/// <summary>A shell action request found at launch, waiting for the user to run or forget it.</summary>
	struct LeftoverShellAction
	{
		std::string id; // The request's file name.
		std::string action_id;
		std::vector<std::string> paths;
	};

	struct CliTerminalState : public platform::CliTerminalPlatformFields
	{
		std::shared_ptr<OpenCodeTerminalActivityObserver> opencode_activity_observer;
		std::shared_ptr<AcpSessionState> uam_control_session;
		std::unique_ptr<std::jthread> uam_control_relay;
		/// The installed setup copy this CLI View was launched with; upkeep never removes it while the terminal exists.
		std::filesystem::path provider_configuration_directory;
		std::string terminal_id;
		// A final history receipt survives handle close/row erasure, never a new launch.
		std::shared_ptr<CliTerminalHistoryGeneration> native_history_generation = std::make_shared<CliTerminalHistoryGeneration>();
		std::string frontend_chat_id;
		bool running = false;
		bool repository_baseline_pending = false;
		std::shared_ptr<std::stop_source> repository_baseline_cancel;
		std::string attached_chat_id;
		std::string attached_session_id;
		/// The --session-id a first Claude launch will use, kept while its context is prepared. The chat is linked to
		/// it only when the launch is ready, so an abandoned preparation never leaves a session that was not created.
		std::string pending_claude_session_id;
		/// The provider, computer and workspace the pending ID was made for.
		std::string pending_claude_session_owner;
		std::vector<std::string> session_ids_before;
		bool native_session_discovery_ambiguous = false;
		bool native_identity_requires_owned_reply = false;
		std::string native_identity_command;
		std::string native_identity_output;
		std::string native_identity_deferred_input;
		int native_identity_query_phase = 0;
		double native_identity_query_time_s = 0.0;
		std::vector<std::string> linked_files_snapshot;
		int rows = kCliTerminalDefaultRows;
		int cols = kCliTerminalDefaultCols;
		bool should_launch = false;
		/// Host admission hold on this CLI View's launch: one plain line, and whether Run anyway is offered.
		std::string host_admission_wait;
		bool host_admission_run_anyway_offered = false;
		/// That hold is for the repository check before a routed start; Run anyway starts the check, not the CLI.
		bool repository_check_held = false;
		bool host_admission_run_anyway = false;
		double host_admission_retry_at_s = 0.0;
		bool worktree_launch_pending = false;
		std::shared_ptr<std::stop_source> worktree_launch_cancellation;
		std::shared_ptr<CliContextPreparation> context_preparation;
		bool ui_attached = false;
		std::string ui_attachment_id;
		std::shared_ptr<std::stop_source> native_session_setup_cancel;
		double last_sync_time_s = 0.0;
		double last_output_time_s = 0.0;
		double last_activity_time_s = 0.0;
		double last_user_input_time_s = 0.0;
		double last_ai_output_time_s = 0.0;
		double last_polled_time_s = 0.0;
		double last_idle_confirmed_time_s = 0.0;
		double idle_interaction_started_time_s = 0.0;
		double last_busy_time_s = 0.0;
		double shutdown_requested_time_s = 0.0;
		double inactivity_interrupt_requested_time_s = 0.0;
		// Input reached the provider composer after the last submitted line, so it may hold an unsent draft.
		bool composer_may_hold_draft = false;
		// Last byte of the previous composer input, to recognise a backslash-then-Enter line break.
		char composer_last_input_byte = 0;
		bool input_ready = false;
		double startup_time_s = 0.0;
		bool generation_in_progress = false;
		bool uses_prompt_activity_tracking = true;
		CliTerminalTurnState turn_state = CliTerminalTurnState::Idle;
		CliTerminalLifecycleState lifecycle_state = CliTerminalLifecycleState::Stopped;
		std::string recent_output_bytes;
		std::uint64_t output_cursor = 0;
		std::string current_turn_output_bytes;
		bool prompt_settle_required = false;
		double prompt_settle_candidate_time_s = 0.0;
		// Transient cursor for the verified native Codex rollout, never persisted.
		std::string native_activity_provider_id;
		std::string codex_activity_session_id;
		std::filesystem::path codex_activity_cwd;
		std::filesystem::path codex_activity_rollout;
		std::uintmax_t codex_activity_offset = 0;
		std::string codex_activity_partial_line;
		CodexActivityStringCursor codex_activity_string_cursor;
		std::string codex_activity_turn_id;
		bool codex_activity_discard_line = false;
		bool codex_activity_awaiting_turn = false;
		// App time the submission that set codex_activity_awaiting_turn was sent; its receipt deadline runs from here.
		double codex_activity_awaiting_since_s = 0.0;
		// A native observer's wait for a submission's turn start just expired; the poll reads and clears it for logging.
		bool native_turn_receipt_expired = false;
		// Unknown was set because a turn's end could not be proven; a later idle prompt may still confirm Ready.
		bool turn_end_unconfirmed = false;
		bool codex_activity_read_failed = false;
		bool codex_activity_completed = false;
		std::string last_native_history_snapshot_digest;
		std::string pending_steer_prompt;
		double pending_steer_started_time_s = 0.0;
		bool pending_steer_restart_attempted = false;
		// The pending steer's delivery or recovery was reported as failed; it is only retained for retry.
		bool pending_steer_failed = false;
		std::string last_error;
	};

	/// <summary>Recent native envelope identities. Past 4096 the oldest is forgotten, so a long session stays bounded.</summary>
	struct RecentIdentitySet
	{
		static constexpr std::size_t kCapacity = 4096;
		std::unordered_set<std::string> ids;
		std::deque<std::string> order;
		/// <summary>True for a new identity; false for one still remembered.</summary>
		bool Insert(const std::string& id)
		{
			if (!ids.insert(id).second) return false;
			order.push_back(id);
			if (order.size() > kCapacity) { ids.erase(order.front()); order.pop_front(); }
			return true;
		}
	};
	struct AcpToolCallState
	{
		std::string id;
		std::string title;
		std::string kind;
		std::string status;
		std::string content;
		std::string args_json;
		std::string permission_review_decision;
		std::string permission_review_reason;
		bool is_sub_agent = false;
		std::string sub_agent_id;
		std::string sub_agent_title;
		std::string approval_status;
		std::string task_id;
		std::string child_activity;
		std::vector<SubAgentChild> sub_agent_children;
		bool sub_agent_children_authoritative = false;
		double stream_watch_started_s = 0.0; // Runtime-only: when the stream watch first saw this call active; -1 when first seen finished.
		double stream_watch_finished_s = 0.0; // Runtime-only: when the stream watch first saw this call finished.
		bool stream_watch_observed = false; // Runtime-only: its terminal result has been fed to the stream watch.
		double declared_timeout_s = 0.0; // Runtime-only: the timeout this call declared for itself; 0 when it declared none.
		std::string input_json; // Runtime-only: the call's latest small native input, for a permission request that repeats none of it.
	};

	struct AcpPlanEntryState
	{
		std::string content;
		std::string priority;
		std::string status;
		bool operator==(const AcpPlanEntryState&) const = default;
	};

	struct AcpModeState
	{
		std::string id;
		std::string name;
		std::string description;
		std::string provider_id;
		bool operator==(const AcpModeState&) const = default;
	};

	struct AcpConfigOptionChoiceState
	{
		std::string value;
		std::string name;
		std::string description;
		bool operator==(const AcpConfigOptionChoiceState&) const = default;
	};

	struct AcpConfigOptionState
	{
		std::string id;
		std::string name;
		std::string description;
		std::string category;
		std::string current_value;
		std::vector<AcpConfigOptionChoiceState> choices;
		bool operator==(const AcpConfigOptionState&) const = default;
	};

	struct AcpCommandState
	{
		std::string name;
		std::string description;
		std::string input_hint;
		bool operator==(const AcpCommandState&) const = default;
	};

	struct AcpModelState
	{
		std::string id;
		std::string name;
		std::string description;
		std::string default_reasoning_effort;
		std::vector<std::string> supported_reasoning_efforts;
		std::vector<std::string> additional_speed_tiers;
		std::optional<std::int64_t> context_window_tokens;
		std::optional<std::int64_t> max_output_tokens;
		bool operator==(const AcpModelState&) const = default;
	};

	struct AcpTurnEventState
	{
		std::string type;
		std::string text;
		std::string tool_call_id;
		std::string request_id_json;
		std::string title;
		int64_t compaction_tokens_before = -1;
		int64_t compaction_tokens_after = -1;
	};

	struct AcpReplayUpdateState
	{
		int message_index = -1;
		int block_index = -1;
		std::string session_update;
		std::string text;
		std::string tool_call_id;
		std::string title;
	};

	struct AcpTokenUsageBreakdownState
	{
		std::int64_t input_tokens = 0;
		std::int64_t cached_input_tokens = 0;
		std::int64_t cache_write_input_tokens = 0;
		std::int64_t output_tokens = 0;
		std::int64_t reasoning_output_tokens = 0;
		std::int64_t total_tokens = 0;
	};

	struct AcpTokenUsageState
	{
		bool available = false;
		bool last_available = true;
		std::string session_id;
		std::int64_t updated_at_ms = 0;
		AcpTokenUsageBreakdownState total;
		AcpTokenUsageBreakdownState last;
		std::int64_t model_context_window = 0;
		// Runtime-only goal baseline from correlated cumulative receipts, separate from display totals.
		std::optional<std::int64_t> goal_cumulative_total;
		std::string goal_cumulative_session_id;
	};

	struct AcpContextUsageState
	{
		bool available = false;
		std::int64_t updated_at_ms = 0;
		std::int64_t used_tokens = 0;
		std::int64_t window_tokens = 0;
	};

	struct AcpRateLimitWindowState
	{
		bool available = false;
		int used_percent = 0;
		std::int64_t resets_at = 0;
		std::int64_t window_duration_minutes = 0;
		// Internal observation time for independently reported windows; zero retains legacy snapshot timing.
		std::int64_t updated_at_ms = 0;
	};

	struct AcpCreditsState
	{
		bool available = false;
		bool has_credits = false;
		bool unlimited = false;
		std::string balance;
	};

	struct AcpSpendControlLimitState
	{
		bool available = false;
		std::string limit;
		std::string used;
		int remaining_percent = 0;
		std::int64_t resets_at = 0;
	};

	struct AcpRateLimitsState
	{
		bool available = false;
		std::int64_t updated_at_ms = 0;
		std::string limit_id;
		std::string limit_name;
		AcpRateLimitWindowState primary;
		AcpRateLimitWindowState secondary;
		AcpCreditsState credits;
		AcpSpendControlLimitState individual_limit;
		bool spend_control_reached_available = false;
		bool spend_control_reached = false;
		std::string plan_type;
		std::string rate_limit_reached_type;
	};

	struct AcpProviderUsageState
	{
		AcpTokenUsageState token_usage;
		AcpContextUsageState context_usage;
		AcpRateLimitsState rate_limits;
	};

	struct AcpDiagnosticEntryState
	{
		std::string time;
		std::string event;
		std::string reason;
		std::string method;
		std::string request_id;
		bool has_code = false;
		int code = 0;
		std::string message;
		std::string detail;
		std::string lifecycle_state;
		bool operator==(const AcpDiagnosticEntryState&) const = default;
	};

	struct AcpPermissionOptionState
	{
		std::string id;
		std::string name;
		std::string kind;
	};

	struct AcpPermissionArgumentState
	{
		std::string name;
		std::string value;
		bool nested = false; // `value` is the JSON text of a list or group.
	};

	struct AcpPendingPermissionState
	{
		std::string request_id_json;
		std::string provider_request_method;
		std::string provider_request_kind;
		std::string codex_approval_payload_json;
		std::string provider_input_json;
		std::string provider_request_params_json;
		std::string tool_call_id;
		std::string title;
		std::string kind;
		std::string status;
		std::string content;
		// Set together for an MCP tool: `content` without the arguments, and the arguments one by one.
		std::string summary;
		std::vector<AcpPermissionArgumentState> arguments;
		std::string safety_risk;
		std::string safety_tier;
		bool safety_requires_approval = false;
		bool version_controlled_workspace = false;
		std::vector<AcpPermissionOptionState> options;
		// Typed native command only; display content and reason text cannot prove execution authority.
		std::string execution_command;
		// Captured from the chat when the request arrives: where admitted reads and automatic edits may reach.
		command_safety::ReadScope read_scope;
		bool content_search = false; // The tool looks for text in files, so its pattern is not a place.
		// A read beyond the workspace that Settings or the agent lets AI Review judge; no rule may approve it.
		bool outside_read_review = false;
		// Transient: an ask rule (or an unresolvable program name) keeps this request for the user, so neither
		// automatic approval nor AI review may answer it.
		bool command_rule_hold = false;
		// One-line notice shown on the approval card when a rule holds the request (a push waiting for approval).
		std::string command_rule_notice;
		// A Computer Use request: only the user, on the computer it would control, may answer it.
		bool desktop_only = false;
	};

	struct AcpUserInputOptionState
	{
		std::string label;
		std::string description;
	};

	struct AcpUserInputQuestionState
	{
		std::string id;
		std::string header;
		std::string question;
		bool is_other = false;
		bool is_multiple = false;
		bool is_secret = false;
		std::vector<AcpUserInputOptionState> options;
	};

	struct AcpPendingUserInputState
	{
		std::string request_id_json;
		std::string provider_input_json;
		std::string item_id;
		std::string status;
		std::string attention_kind;
		std::vector<AcpUserInputQuestionState> questions;
		/// Present only for a UAM `secret_request` card: its display details, never the value.
		nlohmann::json secret_request;
		/// Present only for an agent's `svn_publish` card (#521): {svnPath, commits: [{commit, subject, files}]}, exactly what
		/// Allow approves; the question text stays as the fallback and the accessible description.
		nlohmann::json svn_publish;
		/// An MCP server's form: the whole request may be declined instead of answered.
		bool can_decline = false;
		/// A Computer Use request: answered only on the computer it would control, never from the phone.
		bool desktop_only = false;
	};

	struct PendingModelDiscoveryRetry
	{
		std::string chat_id;
		std::string provider_id;
		std::string workspace_directory;
		std::string execution_host_id = "local";
		/// Held by host admission (background budget or load) rather than a compatibility check; retried each poll.
		bool admission_wait = false;
	};

	struct UamAgentWait;
	struct UamControlBackgroundRead;
	struct ControlAuditSaveTicket;
	struct RemoteOutputAckSaveTicket;

	/// <summary>UAM's isolated AI reviewer judging one UAM tool request under AI Review; the card stays hidden meanwhile.</summary>
	struct UamControlToolReview
	{
		std::shared_ptr<AsyncProcessTaskState> state;
		std::unique_ptr<std::jthread> worker; // Stopped and joined when the request is answered or dropped.
	};

	struct UamControlCapability
	{
		struct PendingApproval
		{
			std::string request_id;
			std::string method;
			std::string reason;
			std::string objective;
			std::string idempotency_key;
			std::string question;
			std::vector<std::string> question_options;
			std::string computer_use_task;
			std::string computer_use_origin;
			std::shared_ptr<const std::uint8_t> computer_use_chat_incarnation;
			std::shared_ptr<const std::uint8_t> computer_use_root_incarnation;
			/// Validated chat_create arguments awaiting the user's decision.
			nlohmann::json chat_create_arguments;
			/// secret_request card state (label, reason, Plan opt-in, delivery in progress); never the value.
			nlohmann::json secret_request;
			/// The caller's structured turn when the card was shown, or -1 when it was shown outside one.
			int turn_serial = -1;
			/// A permission ask rule holds this tool call, which has no card of its own; it runs with these
			/// validated arguments only after the user's Allow.
			bool rule_hold = false;
			nlohmann::json tool_arguments;
			/// An svn_publish card's commits and SVN path, from the preview it was asked from.
			nlohmann::json svn_publish;
			/// Present while UAM's AI reviewer judges this request; the card shows only if it returns no verdict.
			std::shared_ptr<UamControlToolReview> review;
		};

		std::string id;
		std::filesystem::path directory;
		std::filesystem::path provider_configuration_directory;
		bool central_skills_enabled = false;
		std::string chat_id;
		std::string session_chat_id;
		bool mcp_initialized = false;
		std::string mcp_connection_id;
		int64_t mcp_initialized_at_epoch_ms = 0;
		int64_t mcp_heartbeat_at_epoch_ms = 0;
		bool session_control_override_at_launch = false;
		bool root_control_override_at_launch = false;
		std::string provider_id;
		std::string agent_id;
		std::string agent_run_id;
		std::vector<std::string> agent_skills;
		std::vector<std::string> agent_delegates;
		/// Captured from a goal review launch; the capability can never mutate or start broader children.
		bool read_only_at_launch = false;
		/// Tools this session was never offered, fixed at launch (sorted). The manager refuses them itself, so a
		/// request that bypasses the session's own tool server cannot reach them.
		std::vector<std::string> hidden_tools;
		bool hidden_tool_refusal_logged = false; // One diagnostic line per capability, not one per refused request.
		/// Signing key held only by this capability's MCP server process; a request without its signature is refused.
		std::string request_key;
		/// Moved forward only by the user's own activity (UamControlService::RenewForUserActivity), never by tool calls.
		int64_t expires_at_epoch_ms = 0;
		bool expiry_reported = false; // The current expiry was logged and stopped SVN work; cleared on renewal.
		/// When this session last raised its chat's attention flag through `notify`; bounds it to once a minute.
		int64_t last_notify_epoch_ms = 0;
		std::deque<int64_t> request_times_epoch_ms;
		std::unordered_set<std::string> seen_request_ids;
		std::deque<std::string> seen_request_order; // Insertion order, so eviction drops the oldest ID.
		std::unordered_set<std::string> owned_agent_run_ids;
		// When each listed but not yet readable request file was first seen; bounded by kUnreadableRequestGrace.
		std::unordered_map<std::string, std::chrono::steady_clock::time_point> unreadable_request_since;
		// Current-connection cancellation tombstones; overflow refuses new waits until renewal.
		std::unordered_set<std::string> cancelled_wait_ids;
		bool wait_cancellation_overflow = false;
		// chat_create admissions within the caller's current structured turn.
		int chat_create_turn_serial = -1;
		std::size_t chat_create_turn_count = 0;
		// agent_delegate admissions within the caller's current structured turn.
		int delegate_turn_serial = -1;
		std::size_t delegate_turn_count = 0;
		// Latest successful agent_delegate, to answer a retry whose first reply was never collected.
		std::string last_delegate_request_id, last_delegate_arguments;
		nlohmann::json last_delegate_result;
		int last_delegate_turn_serial = -1;
		std::optional<PendingApproval> pending_approval;
		std::string render_check_request_id; // Latest render-checked request; its reply is written asynchronously.
		// Read-only tool replies, sealed when the request ran and written once their audit record is durable.
		struct PendingAuditedReply
		{
			std::string request_id;
			nlohmann::json response;
			UamControlAuditRecord audit;
			std::shared_ptr<ControlAuditSaveTicket> ticket;
		};
		std::vector<PendingAuditedReply> pending_audited_replies;
		std::shared_ptr<UamAgentWait> pending_agent_wait;
		/// The one worktree_status or memory_search read this capability has running off the app thread; empty when none.
		std::string background_read_request_id;
		/// The commits the last svn_publish_preview listed (#521): svn_publish must name exactly these, and its card shows them.
		nlohmann::json svn_publish_preview;
		// Captured by real setup; wait admission cannot adopt a changed host/workspace selection.
		std::optional<ExecutionHost> wait_host_at_launch;
		std::shared_ptr<const std::uint8_t> wait_root_incarnation_at_launch, wait_chat_incarnation_at_launch;
		std::string wait_workspace_at_launch, wait_worktree_at_launch;
		std::string wait_root_workspace_at_launch, wait_root_worktree_at_launch;
	};

	struct AcpPendingSteerState
	{
		int user_message_index = -1;
		int turn_serial = 0;
		std::string provider_turn_id;
	};

	/// <summary>Intent survives asynchronous remote shutdown through final settlement.</summary>
	enum class AcpStopPurpose
	{
		Interrupt,
		ProviderUpdate,
		WorkspaceChange,
		Timeout
	};

	struct MemoryRecallIdentity
	{
		std::filesystem::path data_root;
		std::string workspace;
		std::string chat_id;
		std::string provider_id;
		std::string session_id;
		std::string prompt;
		std::string query;
		std::size_t position = 0;
		int turn_serial = 0;
		int budget = 0;
		std::string memory_level;
		bool small_model_mode = false;
		bool operator==(const MemoryRecallIdentity&) const = default;
	};
	struct MemoryRecallPreparation
	{
		MemoryRecallIdentity identity;
		std::string context;
		std::string error;
		std::stop_source cancel;
		std::atomic<bool> finished{false};
	};
	struct MemoryRecallPreparationLease
	{
		std::shared_ptr<MemoryRecallPreparation> state;
		explicit MemoryRecallPreparationLease(std::shared_ptr<MemoryRecallPreparation> value) : state(std::move(value)) {}
		~MemoryRecallPreparationLease() { if (state != nullptr) state->cancel.request_stop(); }
	};
	struct MemoryRecallTask
	{
		std::shared_ptr<MemoryRecallPreparation> state;
		std::unique_ptr<std::jthread> worker;
	};

	struct RemoteContextPreparation
	{
		std::filesystem::path data_root;
		std::shared_ptr<const std::uint8_t> incarnation;
		std::string ownership;
		std::vector<attached_skills::Span> skill_spans;
		std::string wire_prompt;
		bool skills_prepared = false;
		std::string memory_level = "strict";
		ExecutionHost host;
		std::string workspace;
		std::string prompt;
		int memory_budget = 0;
		bool capture_host_text = false;
		std::string host_text;
		std::string context;
		std::string error;
		std::stop_source cancel;
		std::atomic<bool> finished{false};
	};
	struct RemoteContextTask
	{
		std::shared_ptr<RemoteContextPreparation> state;
		std::unique_ptr<std::jthread> worker;
	};

	/// Captured only by explicit Retry on an already bound remote process.
	/// A replacement process requires a fresh invocation, never scope promotion.
	struct SavedImageRetryRemoteScope
	{
		ExecutionHost host;
		std::string native_session_id, runtime_session_id, process_id, proxy_token, configuration;
		int proxy_protocol = 0;
	};

	/// Invocation-only permission from an explicit saved-row Retry; never serialized or reconstructed.
	struct SavedImageRetryPermission
	{
		std::filesystem::path root;
		std::shared_ptr<const std::uint8_t> incarnation;
		std::string chat_id, provider_id, execution_host_id, chat_created_at;
		int row_index = -1;
		std::string row_created_at, content;
		std::vector<MessageAttachment> attachments;
		std::string queued_id;
		int queued_revision = 0;
		std::optional<SavedImageRetryRemoteScope> remote_scope;
	};

	struct ClaudeInputIdentity
	{
		std::string chat_id;
		std::string provider_id;
		std::string chat_provider_id;
		std::string session_id;
		std::string process_host_id;
		std::string execution_host_id;
		std::string workspace;
		std::string prompt;
		std::string model_id;
		std::string goal_model_id;
		std::string approval_mode;
		std::string computer_use_backend;
		bool computer_use_enabled = false;
		int turn_serial = 0;
		int first_message_index = -1;
		int last_message_index = -1;
		std::vector<MessageAttachment> images;
		std::vector<MessageAttachment> staged_copies;
		std::filesystem::path original_root;
		std::shared_ptr<const std::uint8_t> original_incarnation;
		std::shared_ptr<const SavedImageRetryPermission> saved_image_retry;
		nlohmann::json native_metadata;
		std::string remote_retry_ownership;
		bool operator==(const ClaudeInputIdentity&) const = default;
	};
	struct ClaudeInputPreparation
	{
		ClaudeInputIdentity identity;
		ExecutionHost host;
		nlohmann::json message;
		// Owner-thread seal is distinct from the worker's validated image coverage.
		nlohmann::json sealed_message;
		std::string sealed_method;
		int sealed_request_id = 0;
		std::string error;
		std::stop_source cancel;
		std::atomic<bool> finished{false};
	};
	/// Session lifetime requests cancellation; app ownership keeps the worker off GUI destruction paths.
	struct ClaudeInputPreparationLease
	{
		std::shared_ptr<ClaudeInputPreparation> state;
		explicit ClaudeInputPreparationLease(std::shared_ptr<ClaudeInputPreparation> preparation) : state(std::move(preparation))
		{
		}
		ClaudeInputPreparationLease(const ClaudeInputPreparationLease&) = delete;
		ClaudeInputPreparationLease& operator=(const ClaudeInputPreparationLease&) = delete;
		~ClaudeInputPreparationLease()
		{
			if (state != nullptr)
				state->cancel.request_stop();
		}
	};
	struct ClaudeInputPreparationTask
	{
		std::shared_ptr<ClaudeInputPreparation> state;
		std::unique_ptr<std::jthread> worker;
	};

	/// <summary>What Claude's settings request in flight is for.</summary>
	enum class ClaudeSettingsStep
	{
		SetUltracode,
		CheckUltracode,
		ReadTypedEffort,
	};

	struct AcpSessionState : public platform::StdioProcessPlatformFields
	{
		std::shared_ptr<ManagedInitialRuntimeOwner> managed_initial_owner;
		std::shared_ptr<const char> permission_review_incarnation = std::make_shared<const char>(0);
		bool worktree_launch_pending = false;
		std::shared_ptr<std::stop_source> worktree_launch_cancellation;
		AcpStopPurpose stop_purpose = AcpStopPurpose::Interrupt;
		platform::ProcessStopOutcome stop_outcome = platform::ProcessStopOutcome::Unknown;
		bool local_stop_pending = false;
		std::string goal_command_revision;
		std::string interaction_at;
		std::string interaction_wait_request_id;
		std::string chat_id;
		std::string provider_id;
		std::string process_execution_host_id;
#if defined(UAM_ENABLE_RUNTIME_CUSTOM_ACP) && UAM_ENABLE_RUNTIME_CUSTOM_ACP
		/// The Custom ACP agent the chat named when this process was prepared (#523); never persisted.
		std::string custom_acp_agent_id;
#endif
		/// Volatile shutdown projection fence captured at runtime creation, never native/input authority.
		std::shared_ptr<const std::uint8_t> shutdown_chat_incarnation;
		std::filesystem::path shutdown_data_root;
		/// Catalog ownership captured when this provider process is launched; never persisted.
		std::string model_catalog_scope_key;
		std::string protocol_kind = uam::provider_profile_constants::kProtocolGeminiAcp;
		bool prompt_image_supported = false;
		std::shared_ptr<OpenCodeNativeCompanion> opencode_native_companion;
		bool opencode_v2_native = false; // owned local process only; never persisted
		// Optional guard captured from the actual process adapter, never mutable chat/provider selection.
		const IProviderRuntime* native_pre_dispatch_runtime = nullptr;
		// Ephemeral native query DATA; never serialized or an input permission.
		std::shared_ptr<claude_preinput::Observation> claude_preinput_observation;
		bool claude_manual_compaction_supported = false;
		bool claude_manual_compaction_boundary_seen = false;
		nlohmann::json copilot_native_state = nlohmann::json::object();
		ProviderEventReceiptIndex provider_event_receipts;
		std::string session_id;
		std::string codex_thread_id;
		std::string codex_turn_id;
		/// Codex keeps a turn's effort for later turns; the one a Default turn must replace, or empty.
		std::string codex_kept_effort;
		/// Runtime-only exact original prompt RPC witness; notifications never create it.
		std::string codex_origin_rpc_turn_id;
		int codex_origin_rpc_turn_serial = 0;
		/// Native child identities observed from this process's current parent, never restored from saved tools.
		std::unordered_set<std::string> codex_known_child_thread_ids;
		std::unordered_set<std::string> codex_live_background_thread_ids;
        /// Antigravity reports per-step usage separately from cumulative conversation results.
        int64_t antigravity_input_tokens = 0;
        int64_t antigravity_output_tokens = 0;
        bool antigravity_turn_usage_complete = true;
		bool antigravity_turn_has_usage = false;
		int64_t antigravity_completed_turns = 0;
		std::unordered_set<int64_t> antigravity_completed_steps;
		// Owned manual compaction: the native checkpoint step that completed it, or a checkpoint that failed.
		std::optional<int64_t> antigravity_compaction_checkpoint_step;
		bool antigravity_compaction_checkpoint_failed = false;
		bool antigravity_compaction_answered = false;
		struct AntigravityGoalTurn
		{
			std::string owner_chat_id;
			std::string goal_id;
			std::string revision;
			std::string execution_host_id;
			std::string native_conversation_id;
			std::filesystem::path data_root;
			std::shared_ptr<const std::uint8_t> owner_incarnation;
			int turn_serial = -1;
			int64_t accounted_tokens = 0;
			std::optional<int64_t> result_tokens;
			bool settled = false;
		};
		AntigravityGoalTurn antigravity_goal_turn;
		std::string lifecycle_state = "stopped";
		/// Volatile blocked-transport latch; last_error retains the original failure.
		std::string transport_ownership_error;
		bool running = false;
		bool initialized = false;
		bool session_ready = false;
		bool model_discovery_only = false;
		bool ephemeral_model_discovery = false;
		/// Host admission place of a model discovery process; released when the session is removed.
		std::shared_ptr<host_admission::HeldLease> host_admission_lease;
		bool load_session_supported = false;
		bool resume_session_supported = false;
		bool mcp_http_supported = false;
		bool mcp_sse_supported = false;
		bool processing = false;
		std::shared_ptr<PendingAcpCompaction> pending_compaction;
		bool manual_compaction_pending = false;
		bool context_compaction_in_progress = false;
		// Instructions for the compaction request being built; set only while a runtime that accepts them builds it.
		std::string manual_compaction_instructions;
		bool recovering_remote_turn = false;
		bool recovering_remote_process = false;
		/// The SSH proxy ended before provider setup finished, so a surviving provider process can only be stopped and replaced.
		bool remote_setup_unfinished = false;
		bool waiting_for_permission = false;
		bool waiting_for_user_input = false;
		bool cancel_requested = false;
		double cancel_requested_time_s = 0.0;
		bool inactivity_timeout_pending = false;
		stream_watch::StreamWatch stream_watch; // Runtime-only, reset per turn.
		bool turn_checkpoint_eligible = false;
		/// The isolated worktree's commit when this turn was sent; empty until its preflight finished.
		std::string turn_start_head_sha;
		bool turn_checkpoint_preflight_pending = false;
		/// The process was replaced while a message waited: the worktree is read again before that message is sent.
		bool turn_checkpoint_preflight_due = false;
		bool turn_checkpoint_commit_pending = false;
		int next_request_id = 1;
		int initialize_request_id = 0;
		int session_setup_request_id = 0;
		int startup_model_request_id = 0;
		int reasoning_change_request_id = 0;
		int config_option_change_request_id = 0;
		int mode_change_request_id = 0;
		int model_change_request_id = 0;
		bool awaiting_model_config_options = false;
		int prompt_request_id = 0;
		/// Claude's settings request in flight. Nothing waits for its answer, so a CLI that refuses or ignores it cannot hold up the chat.
		int claude_settings_request_id = 0;
		ClaudeSettingsStep claude_settings_step = ClaudeSettingsStep::SetUltracode;
		std::string claude_typed_effort; // The argument of the typed /effort command that is being read back.
		nlohmann::json claude_reported_effort; // Claude's answer to it, until the chat may take it over.
		std::string claude_quota_delivery_id;
		bool claude_quota_usage_error = false;
		int claude_quota_evidence_turn_serial = 0;
		int64_t claude_quota_reset_epoch_s = 0;
		int64_t claude_quota_observed_epoch_s = 0;
		/// The goal turn that met the limit. The chat shows the goal's wait only while that turn is its last one.
		int goal_limit_turn_serial = 0;
		int cancel_request_id = 0;
		int current_assistant_message_index = -1;
		int turn_first_user_message_index = -1;
		int turn_user_message_index = -1;
		int turn_assistant_message_index = -1;
		int turn_serial = 0;
		std::vector<AcpUnsentPromptRecovery> delivered_prompt_recoveries;
		std::string active_uam_agent_id = "build";
		std::string active_uam_agent_definition_hash;
		std::string active_uam_agent_definition_snapshot;
		std::vector<std::string> active_uam_agent_skills;
		std::vector<std::string> active_uam_agent_delegates;
		std::string active_uam_agent_workspace_access = "write";
		std::string active_uam_agent_instructions;
		std::string active_uam_agent_execution_capability = "uam-prompt-injected";
		/// Runtime-only: the bound agent's own command limits plus those its callers passed down; checked before any
		/// rule, review or automatic approval. An unreadable captured definition is one layer refusing every command.
		std::vector<uam::agent_command_limits::Limits> active_uam_agent_command_limits;
		/// Runtime-only: whether AI Review may judge reads outside the workspace: "review", "ask", or empty for the setting.
		std::string active_uam_agent_outside_reads;
		/// Runtime-only: the running process was launched without provider settings that run commands unasked.
		bool launch_command_ceiling = false;
		std::filesystem::path active_uam_agent_adapter_directory;
		std::string managed_agent_run_id;
		std::unique_ptr<std::jthread> uam_control_relay;
		std::filesystem::path provider_configuration_directory;
		std::string launch_model_options_id;
		bool launch_model_options_captured = false; // Runtime-only: empty captured Default differs from an unknown reattached launch.
		// Runtime-only: the agent whose limits the running process was started with. Empty is unknown, as after an SSH reattach.
		std::string launch_uam_agent_id;
		std::string launch_uam_agent_definition_hash;
		bool remote_control_agent_policy_unknown = false; // A reattached control relay has no trusted root agent snapshot.
		int launch_turn_timeout_seconds = 0; // Runtime-only: request timeout OpenCode actually received at launch; 0 is none or unknown.
		int launch_turn_timeout_setting_seconds = 0; // Runtime-only: turn timeout setting an eligible OpenCode launch used; 0 is not eligible.
		// Runtime-only: a timeout stop the UI presents as its own notice while last_error still equals timeout_stop_error.
		std::string timeout_stop_error, timeout_stop_label;
		int timeout_stop_seconds = 0;
		// Runtime-only: kind "loop" marks a stream-watch repeat stop (#636) with its repeated channel, count and bounded example.
		std::string timeout_stop_kind, timeout_stop_channel, timeout_stop_example;
		int timeout_stop_count = 0;
		std::string provider_protocol_instructions;
		std::string pending_host_instructions_delivery; // Runtime-only: marker to record once this prompt is delivered.
		std::string goal_host_instructions_delivery; // Runtime-only: private goal sessions share the chat, so their marker stays off it.
		// Runtime-only: digest of the finished-goal state this provider process already received, so it is sent once per change.
		std::string terminal_goal_delivery, pending_terminal_goal_delivery;
		std::string uam_control_capability_id;
		bool managed_launch_attempted = false;
		bool managed_cancellation_pending = false;
		bool remote_stop_pending = false;
		bool remote_stop_unconfirmed = false;
		// Runtime-only: when this remote stop first went unconfirmed (empty while none is), and whether it has stayed so long enough to offer the user Treat as stopped.
		std::optional<double> remote_stop_unconfirmed_since_time_s;
		bool remote_stop_force_offered = false;
		bool restart_marker_save_pending = false;
		bool restart_after_remote_stop_cleanup = false;
		int last_settled_turn_serial = 0;
		std::string last_turn_outcome;
		std::string last_turn_error;
		double turn_started_time_s = 0.0;
		bool turn_computer_use_mode = false;
		std::string queued_prompt;
		std::vector<attached_skills::Span> queued_skill_spans;
		std::shared_ptr<RemoteContextPreparation> attached_skill_preparation;
		bool defer_prompt_save = false;
		std::shared_ptr<PendingAcpPromptDelivery> pending_prompt_delivery;
		std::shared_ptr<ManagedParentContinuationLease> managed_parent_continuation;
		std::shared_ptr<PendingLocalAcpLaunch> pending_local_launch;
		std::shared_ptr<PendingLocalSessionReceipt> pending_local_session_receipt;
		std::shared_ptr<PendingAgentInputPreparation> pending_agent_input;
		std::shared_ptr<PendingQueuedHistoryPreparation> pending_queued_history;
		std::string pending_referenced_queue_launch_fingerprint;
		std::deque<AcpQueuedUserPromptState> queued_user_prompts;
		bool queue_held = false;
		// Definite queued write rollback is not dispatchable until its complete history is saved.
		// Survives runtime reset; a committed full save clears it, never a queue-only journal.
		bool queued_rollback_save_pending = false;
		std::shared_ptr<RemoteContextPreparation> remote_context_preparation;
		std::optional<std::size_t> memory_recall_position;
		std::string memory_recall_query;
		std::unique_ptr<MemoryRecallPreparationLease> memory_recall_preparation;
		std::unique_ptr<ClaudeInputPreparationLease> claude_input_preparation;
		std::shared_ptr<const SavedImageRetryPermission> saved_image_retry;
		int saved_image_retry_turn_serial = -1;
		// Counts automatic relaunches after the process died before the queued
		// prompt was delivered. Deliberately survives ResetAcpRuntimeState so a
		// crash-looping provider cannot restart forever; cleared when a new user
		// prompt is sent or a turn completes.
		int crash_restart_attempts = 0;
		bool reconnect_pending = false;
		int reconnect_attempts = 0;
		double reconnect_not_before_time_s = 0.0;
		// First reconnect failure of the turn named beside it: a never-sent remote prompt is given up by elapsed
		// time, not by a few fast attempts, and attempts left over from an earlier turn do not shorten that time.
		double reconnect_first_failure_time_s = 0.0;
		int reconnect_first_failure_turn_serial = -1;
		// Background discovery reattaches made only to stop a helper process, and when the last one started. Kept apart
		// from reconnect_attempts, which stop retries and exits also count, so the number of launches is exact.
		int discovery_cleanup_attaches = 0;
		double discovery_cleanup_last_attach_time_s = 0.0;
		// Set when the user cancels a turn so the goal-loop watchdog does not
		// override an explicit stop; cleared on the next user prompt.
		enum class GoalQueueAdmission { None, Pending, Held, PendingContinuation, HeldContinuation };
		GoalQueueAdmission goal_queue_admission = GoalQueueAdmission::None;
		int goal_queue_admission_turn_serial = 0;
		// Compute pool admission; see compute_pool_gate.cpp. Memory-only: an undelivered turn is re-admitted after restart.
		std::uint64_t compute_pool_ticket = 0;
		int compute_pool_ticket_turn_serial = -1;
		double compute_pool_ticket_seen_s = 0.0;
		int compute_pool_admitted_turn_serial = -1;
		std::string compute_pool_wait_name;
		int compute_pool_wait_in_use = 0;
		int compute_pool_wait_limit = 0;
		// Host admission holds share the compute pool ticket and wait fields; these add its one-line message and
		// whether the user may choose Run anyway. See host_admission_integration.h.
		std::string compute_pool_wait_message;
		bool compute_pool_wait_run_anyway = false;
		// That hold is for the repository check before a routed start; Run anyway starts the check, not the turn.
		bool repository_check_held = false;
		// The user chose Run anyway for the held turn; consumed when a turn is admitted, cleared by Stop.
		bool host_admission_run_anyway = false;
		std::string goal_queue_admission_revision;
		bool goal_resume_suppressed = false;
		std::string goal_turn_kind;
		std::string goal_turn_model_id;
		bool goal_internal_session = false;
		// Provider-switch context was written before this stream reported its native identity.
		bool provider_handoff_identity_pending = false;
		// The last prompt written to a resumed conversation, kept so it can go to a new session when the provider
		// answers that the conversation no longer exists.
		std::string resumed_prompt;
		std::vector<attached_skills::Span> resumed_skill_spans;
		// The next delivered prompt opens a replacement session, and its reply says so.
		bool announce_replacement_session = false;
		bool goal_review_turn = false;
		// The turn_serial of the last goal review: its read-only limit also covers requests arriving after it ended, until a new turn starts.
		int goal_review_ceiling_turn_serial = -1;
		bool goal_review_scheduled = false;
		std::string goal_review_goal_id;
		std::string goal_review_user_prompt;
		std::string goal_review_assistant_text;
		int goal_review_repair_attempts = 0;
		// A finished goal worker turn whose private review waits for the background work the turn left running: starting the
		// review ends the provider process and that work with it. The indexes outlive a provider exit during the wait.
		struct GoalReviewWait
		{
			std::string goal_id;
			std::string goal_turn_kind;
			std::string user_prompt;
			int user_message_index = -1;
			int assistant_message_index = -1;
			std::int64_t charged_tokens = 0; // Already counted for the goal; the review adds only what came later.
			bool ready = false;              // The work is done and the provider stayed quiet, so the review may start.
		};
		std::optional<GoalReviewWait> goal_review_wait;
		std::optional<double> goal_background_work_seen_at; // When an idle check last found background work running.
		// One goal review decision, which can span its single JSON repair turn. Reset whenever no review is pending.
		struct GoalReviewDecisionTiming
		{
			// DecisionService::NowMs() when the review was first queued; 0 when unknown (for example a recovered review).
			std::int64_t started_ms = 0;
			// The invalid first turn of a repaired review and its validated tokens; unknown stays unknown.
			bool repaired = false;
			std::optional<std::int64_t> earlier_tokens;
		} goal_review_decision;
		// Runtime receipt from validated provider usage for the current goal worker or review turn, never reconstructed from turn text.
		struct GoalReviewUsage
		{
			int turn_serial = -1;
			std::optional<std::int64_t> tokens;
			std::optional<std::int64_t> cumulative_baseline;
			std::string session_id;
			bool fresh_session = false;
			bool consumed = false;
		} goal_review_usage;
		bool ignore_session_updates_until_ready = false;
		/// <summary>Gemini answers session/load before streaming its history; setup finishes once that replay is quiet.</summary>
		double load_replay_quiet_until_s = 0.0;
		bool codex_resume_fallback_attempted = false;
		bool acp_resume_fallback_attempted = false;
		std::string stdout_buffer;
		/// Leading bytes of stdout_buffer already known to hold no newline, so a very long line is not searched again on every read.
		std::size_t stdout_searched_bytes = 0;
		std::string stderr_buffer;
		std::string remote_output_delivery_token;
		int remote_runner_protocol_version = 0;
		std::string pending_remote_input_receipt_id;
		// Authored rows of the in-flight remote prompt; the helper receipt for that delivery is their write fact.
		std::vector<std::string> pending_remote_delivery_input_ids;
		std::string pending_remote_output_ack_line;
		// Background save that must make this acknowledgement's delivered cursors durable before it is sent.
		std::shared_ptr<RemoteOutputAckSaveTicket> remote_output_ack_save;
		std::string remote_output_ack_save_line;
		std::uintmax_t pending_remote_stdout_cursor = 0;
		std::uintmax_t pending_remote_stderr_cursor = 0;
		std::uintmax_t remote_consumed_stderr_cursor = 0;
		/// Provider output position reached by the lines already handled; it can be ahead of the last output marker.
		std::uintmax_t remote_consumed_stdout_cursor = 0;
		std::string pending_remote_source_exit_ack_line;
		bool remote_source_exit_reported = false;
		int remote_source_exit_code = -1;
		bool stdout_poll_pending = false;
		bool stderr_poll_pending = false;
		std::string recent_stderr;
		std::string last_error;
		bool has_last_exit_code = false;
		int last_exit_code = 0;
		bool process_exit_observed = false;
		int observed_process_exit_code = -1;
		std::string last_process_id;
		std::vector<std::string> assistant_replay_prefixes;
		std::vector<AcpReplayUpdateState> load_history_replay_updates;
		int load_history_replay_end_message_index = -1;
		std::vector<AcpDiagnosticEntryState> diagnostics;
		std::string pending_assistant_thoughts;
		std::string agent_name;
		std::string agent_title;
		std::string agent_version;
		std::unordered_map<int, std::string> pending_request_methods;
		std::unordered_map<std::string, AcpPendingSteerState> pending_steer_requests;
		std::unordered_map<int, std::function<void()>> pending_local_steer_abandon;
		std::unordered_map<std::string, int> tool_call_message_indices;
		struct OpenCodeChildActivity
		{
			std::string native_session_id;
			std::string status;
			std::string parent_session_id;
			std::string process_id;
		};
		/// Current-process protocol receipts only; saved tool history cannot create live activity.
		std::unordered_map<std::string, OpenCodeChildActivity> opencode_child_activity_by_tool;
		/// Stamped so a state push serializes the live turn's tool calls only after they were opened for writing.
		uam::RevisionedVector<AcpToolCallState> tool_calls;
		RecentIdentitySet claude_seen_child_messages;
		/// <summary>Native parent envelope identities prevent repeated delivery from appending twice.</summary>
		RecentIdentitySet claude_seen_parent_messages;
		/// <summary>Observed tasks owned by this native process, retained across parent turns but never persisted.</summary>
		std::unordered_set<std::string> claude_live_background_task_ids;
		/// <summary>Claude started a parent turn of its own (a background task reported back) and its result has not arrived.
		/// Stream-json results carry no prompt ID, so user input waits for that result instead of sharing its turn.</summary>
		bool claude_self_started_turn = false;
		/// <summary>Queued head ("id:revision") whose settings restart waits for Claude's background tasks; not retried until they end.</summary>
		std::string claude_restart_wait_head;
		std::vector<AcpPlanEntryState> plan_entries;
		std::string plan_summary;
		std::unordered_map<std::string, std::string> codex_agent_message_text_by_item_id;
		std::string codex_last_agent_message_item_id;
		std::unordered_set<std::string> codex_streamed_reasoning_keys;
		/// <summary>Effective reviewer confirmed by this native thread, never inferred from requested settings.</summary>
		std::string codex_approvals_reviewer;
		/// <summary>Native goal support is confirmed by this process, never inferred from slash commands.</summary>
		enum class CodexGoalCapability { Unknown, StateApi, Unsupported };
		CodexGoalCapability codex_goal_capability = CodexGoalCapability::Unknown;
		/// <summary>Volatile receipt ownership binds native execution to the persisted UAM intent.</summary>
		struct CodexGoalOwner
		{
			enum class Action { Probe, ReplaceClear, PreparePaused, InitialTurn, Activate, StopPause, StopClear };
			std::string chat_id;
			std::string thread_id;
			std::string goal_id;
			std::string revision;
			std::string objective;
			std::int64_t token_budget = 0;
			std::int64_t tokens_used_at_start = 0;
			bool user_origin = false;
			bool start_authorized = false;
			bool replace_native = false;
			bool resume_existing = false;
			std::int64_t binding_created_at = 0;
			Action action = Action::Probe;
			std::string execution_host_id = "local";
			std::string process_id;
			/// <summary>Volatile parent identity; persisted IDs cannot authorize a recreated chat.</summary>
			std::shared_ptr<const std::uint8_t> parent_incarnation;
			enum class InitialHistoryState { Unprepared, Pending, Committed };
			InitialHistoryState initial_history_state = InitialHistoryState::Unprepared;
			int initial_history_user_message_index = -1;
			std::string initial_history_user_message_created_at;
			std::shared_ptr<const std::uint8_t> initial_history_incarnation;
			std::string delivery_configuration;
		};
		CodexGoalOwner codex_goal_owner;
		std::unordered_map<std::string, CodexGoalOwner> codex_goal_pending_requests;
		std::optional<CodexGoalOwner> codex_goal_queued_user_action;
		std::optional<CodexGoalOwner> codex_goal_initial_turn_pending;
		bool codex_goal_native_active = false;
		bool codex_goal_auto_continuation_observed = false;
		std::string codex_goal_initial_turn_id;
		int codex_goal_initial_turn_request_id = 0;
		std::int64_t codex_goal_created_at = 0;
		std::int64_t codex_goal_updated_at = 0;
		std::string codex_last_reasoning_section;
		std::vector<AcpCommandState> available_commands;
		std::vector<AcpModeState> available_modes;
		std::string current_mode_id;
		/// The agent's own id for the last mode it reported other than Plan, Accept Edits and autopilot, so leaving those returns to it.
		std::string agent_own_mode_id;
		std::string mode_change_previous_id;
		std::optional<std::string> mode_change_previous_chat_id;
		std::optional<std::string> mode_change_previous_command_safety_tier;
		std::string mode_change_requested_id;
		// Keep paginated discovery separate from the last complete model catalog.
		struct CodexModelDiscoveryState
		{
			std::vector<AcpModelState> models;
			std::unordered_set<std::string> model_ids;
			std::unordered_set<std::string> cursors;
			std::string current_model_id;
		} codex_model_discovery;
		std::vector<AcpModelState> available_models;
		std::vector<AcpConfigOptionState> available_config_options;
		std::string current_model_id;
		AcpProviderUsageState provider_usage;
		std::string pending_startup_model_id;
		std::string reasoning_change_previous_id;
		std::optional<std::string> reasoning_change_previous_chat_id;
		std::string reasoning_change_requested_id;
		std::string config_option_change_id;
		std::string config_option_change_previous_value;
		std::string config_option_change_requested_value;
		std::string model_change_previous_id;
		std::optional<std::string> model_change_previous_chat_id;
		std::string model_change_requested_id;
		/// Stamped for the same reason: a streamed token opens the last event only.
		uam::RevisionedVector<AcpTurnEventState> turn_events;
		/// The state in which the chat last received this turn's tool calls and events. While all of it stands still, streamed
		/// text is appended to the message instead of comparing every tool output and rebuilding every block again.
		struct MessageSyncPoint
		{
			uam::RevisionedVector<AcpToolCallState>::Position tool_calls;
			std::uint64_t turn_events = 0;
			std::uint64_t messages = 0;
			int assistant_message_index = -1;
		};
		MessageSyncPoint message_sync_point;
		std::uint64_t turn_protocol_bytes = 0;
		bool turn_output_warning_emitted = false;
		std::array<std::uint64_t, 60> turn_output_bytes_per_second{};
		std::int64_t turn_output_latest_second = -1;
		AcpPendingPermissionState pending_permission;
		std::deque<AcpPendingPermissionState> queued_permissions;
		AcpPendingUserInputState pending_user_input;
		double wait_started_time_s = 0.0;
		double last_runtime_activity_time_s = 0.0;
		double idle_interaction_started_time_s = 0.0;
		bool wait_is_stale = false;
		std::string wait_stale_reason;
	};

	/// Mutation fence for a captured stop result; never process ownership or replay permission.
	struct AcpStopProjectionOwner
	{
		std::filesystem::path data_root;
		std::shared_ptr<const std::uint8_t> chat_incarnation;
		std::shared_ptr<const char> runtime_incarnation;
		const AcpSessionState* runtime = nullptr; // Comparison only, never dereferenced.
	};

	struct PendingAcpRemoteStop : public platform::StdioProcessPlatformFields
	{
		std::optional<AcpStopProjectionOwner> projection_owner;
		std::string chat_id;
		std::string stderr_tail;
		double deadline_time_s = 0.0;
		bool recoverable_turn = false;
		bool restart_after_stop = false;
	};

	struct AsyncAcpProcessStopTask
	{
		std::optional<AcpStopProjectionOwner> projection_owner;
		// Initial-v2 completion must not fall back to a replacement chat ID/serial.
		std::shared_ptr<ManagedInitialRuntimeOwner> managed_initial_owner;
		std::string chat_id;
		std::string provider_id;
		std::string execution_host_id = "local";
		AcpStopPurpose purpose = AcpStopPurpose::Interrupt;
		int turn_serial = 0;
		std::shared_ptr<platform::ObservedProcessStopResult> result;
		std::shared_ptr<platform::StdioProcessPlatformFields> owned_process;
		bool result_consumed = false;
		std::string native_writer_key;
		bool observe_exit = false;
		bool preserve_queued_prompts = false;
		// Exit deadline for an observed stop whose process has not been seen to exit: app time the wait began,
		// forced stops repeated since, and whether the wait was given up so the chat is no longer held "stopping".
		std::optional<double> exit_wait_started_s;
		int exit_escalations = 0;
		bool exit_abandoned = false;
		double exit_next_force_s = 0.0;
		// The session projection of this stop was finalised (or retired); it is never finalised twice.
		bool settled = false;
		// Optional owned platform dependency; retained through asynchronous stop and exit polling.
		std::shared_ptr<IPlatformProcessService> stop_service;
		std::shared_ptr<std::atomic<bool>> finished;
		std::unique_ptr<std::jthread> worker;
	};

	/// <summary>
	/// Remote Git work on one host. Copies share the counts, so a queued worker reports from its own thread.
	/// Helper setup fences the host first and then counts what runs: a worker that starts after the fence is
	/// refused, so none can launch the helper that is being replaced.
	/// </summary>
	class RemoteVcsActivity
	{
	  public:
		/// Empty while the host is fenced; otherwise held for as long as the work runs.
		std::shared_ptr<void> Hold() const
		{
			m_state->running.fetch_add(1);
			if (m_state->fences.load() == 0) return Token(&State::running);
			m_state->running.fetch_sub(1);
			return {};
		}
		/// Hold for a branch switch, which can take an hour but leaves work outside its folder free to run.
		std::shared_ptr<void> HoldForSwitch() const
		{
			std::shared_ptr<void> running = Hold();
			if (!running) return {};
			m_state->switches.fetch_add(1);
			void* const token = running.get();
			// The switch count goes first, so no other work is ever taken for the switch.
			return std::shared_ptr<void>(token, [running = std::move(running), state = m_state](void*) mutable { state->switches.fetch_sub(1); running.reset(); });
		}
		/// Held from the moment work is queued until it has run or been dropped.
		std::shared_ptr<void> Queue() const { m_state->queued.fetch_add(1); return Token(&State::queued); }
		std::shared_ptr<void> Fence() const { m_state->fences.fetch_add(1); return Token(&State::fences); }
		/// No work is running; queued work does not count.
		bool expired() const { return m_state->running.load() == 0; }
		/// Nothing is running or waiting to run.
		bool idle() const { return expired() && m_state->queued.load() == 0; }
		/// As idle, not counting branch switches.
		bool IdleBesidesSwitches() const { return m_state->queued.load() == 0 && m_state->running.load() <= m_state->switches.load(); }

	  private:
		struct State
		{
			std::atomic<int> running{0};
			std::atomic<int> switches{0};
			std::atomic<int> queued{0};
			std::atomic<int> fences{0};
		};
		std::shared_ptr<void> Token(std::atomic<int> State::* count) const
		{
			return std::shared_ptr<void>(m_state.get(), [state = m_state, count](void*) { ((*state).*count).fetch_sub(1); });
		}
		std::shared_ptr<State> m_state = std::make_shared<State>();
	};

	/// <summary>
	/// Background command execution container for provider CLI version checks.
	/// </summary>
	struct AsyncCommandTask
	{
		bool running = false;
		bool allow_interactive_elevation = false;
		ExecutionHost execution_host;
		std::string command_preview;
		std::shared_ptr<AsyncProcessTaskState> state;
		std::unique_ptr<std::jthread> worker;
	};

	inline void ResetAsyncCommandTask(AsyncCommandTask& task)
	{
		if (task.worker != nullptr)
		{
			task.worker->request_stop();
			task.worker.reset();
		}

		task.running = false;
		task.allow_interactive_elevation = false;
		task.command_preview.clear();
		task.state.reset();
	}

	struct AsyncMemoryExtractionState
	{
		std::atomic<bool> remote_publication_ready{false};
		std::mutex remote_publication_mutex;
		std::condition_variable_any remote_publication_condition;
		bool remote_publication_permitted = false;
		int hydrated_message_count = -1;
		std::string hydrated_messages_digest;
		bool low_signal_skip = false;
		bool hydration_failed = false;
		bool output_prepared = false;
		std::shared_ptr<PreparedMemoryOutput> prepared_output;
		std::string output_error;
		bool remote_applied = false;
		int remote_entry_count = 0;
	};

	struct AsyncMemoryExtractionTask
	{
		/// Host admission place of this background worker; released when the finished task is removed.
		std::shared_ptr<host_admission::HeldLease> host_admission_lease;
		bool running = false;
		std::filesystem::path data_root;
		std::string chat_id;
		std::string command_preview;
		int message_count = 0;
		bool prepared_from_cold = false;
		int source_persisted_message_count = 0;
		std::string source_persisted_messages_digest;
		int scan_start_message_index = -1;
		std::filesystem::path workspace_root;
		std::optional<ExecutionHost> remote_host;
		std::string remote_workspace;
		std::string owner_provider_id;
		std::string memory_level;
		std::shared_ptr<AsyncProcessTaskState> state;
		std::shared_ptr<AsyncMemoryExtractionState> extraction_state;
		std::unique_ptr<std::jthread> worker;
	};

	struct AsyncPermissionReviewTask
	{
		std::shared_ptr<const char> permission_review_incarnation;
		std::string chat_id;
		std::string request_id_json;
		std::string command_preview;
		std::string requested_model_id;
		// Session cache key for this exact reviewer input; empty when the verdict must not be cached.
		std::string cache_key;
		// "approve" or "deny" when this task replays a cached verdict instead of running a worker.
		std::string cached_decision;
		std::shared_ptr<AsyncProcessTaskState> state;
		std::unique_ptr<std::jthread> worker;
	};

	enum class AsyncTurnCheckpointTaskKind
	{
		Preflight,
		Commit,
	};

	struct AsyncTurnCheckpointState
	{
		std::atomic<bool> finished{false};
		bool eligible = false;
		bool ok = false;
		bool changed = false;
		std::string checkpoint_sha;
		std::string parent_sha;
		std::string head_sha; // The worktree's commit when the task finished.
		std::string message;
	};

	struct AsyncTurnCheckpointTask
	{
		AsyncTurnCheckpointTaskKind kind = AsyncTurnCheckpointTaskKind::Preflight;
		std::string chat_id;
		int turn_serial = 0;
		int assistant_message_index = -1;
		std::string expected_message_created_at;
		std::string completed_goal_turn_kind;
		bool completed_review_turn = false;
		bool cancelled = false;
		std::string goal_id;
		// App time after which a finished commit stops retrying to record itself on its message; unset until it first fails.
		std::optional<double> metadata_retry_until_s;
		std::shared_ptr<AsyncTurnCheckpointState> state;
		std::unique_ptr<std::jthread> worker;
	};

	inline void StopAsyncPermissionReviewTask(AsyncPermissionReviewTask& task)
	{
		if (task.worker != nullptr)
		{
			task.worker->request_stop();
			task.worker.reset();
		}
	}

	inline void StopAsyncMemoryExtractionWorker(AsyncMemoryExtractionTask& task)
	{
		if (task.worker != nullptr)
		{
			task.worker->request_stop();
			task.worker.reset();
		}

		task.running = false;
	}

	/// <summary>Worker retry pause for one execution host and provider pair.</summary>
	struct MemoryWorkerBackoff
	{
		double retry_not_before = 0.0;
		int failure_count = 0;
	};

	struct QueuedMemoryExtractionTask
	{
		std::string chat_id;
		int scan_start_message_index = -1;
		bool manual = false;
	};

	struct MemoryActivityState
	{
		int entry_count = 0;
		std::string last_created_at;
		int last_created_count = 0;
		int running_count = 0;
		std::string last_status;
		std::string last_worker_chat_id;
		std::string last_worker_provider_id;
		std::string last_worker_updated_at;
		std::string last_worker_status;
		std::string last_worker_output;
		std::string last_worker_error;
		bool last_worker_timed_out = false;
		bool last_worker_canceled = false;
		bool last_worker_has_exit_code = false;
		int last_worker_exit_code = 0;
	};

	struct CliProviderVersionState
	{
		std::string provider_id;
		ExecutionHost execution_host;
		bool checked = false;
		bool supported = false;
		std::string installed_version;
		std::string selected_version;
		/// "unknown" until a check identifies the installation; npm must never run on a guess.
		std::string install_method = "unknown";
		std::string install_command;
		std::string last_install_status = "none";
		// Number of the latest install asked for, so the page can tell a repeated failure from the same one sent again.
		int install_attempt = 0;
		std::string raw_output;
		std::string message;
		std::string check_error;
		std::string install_output;
		bool verify_failed_install = false;
		// Numeric requested update floor; Homebrew still selects its current latest package.
		std::string requested_minimum_version;

		bool operator==(const CliProviderVersionState&) const = default;
	};

	struct PendingCliUpdate
	{
		std::string provider_id;
		std::string version;
		ExecutionHost execution_host;
		double deadline = 0;
		bool use_own_updater = false;

		bool operator==(const PendingCliUpdate&) const = default;
	};

	struct PendingGoalIterationState
	{
		std::string owner_chat_id;
		std::string goal_id;
		std::string prompt;
		std::string turn_kind;
		int repair_attempts = 0;
	};

	struct ComputerUseHistoryEntry
	{
		std::string time;
		std::string action;
		std::string status;
		std::string detail;
	};

	struct ComputerUseRuntimeState
	{
		std::string state = "stopped";
		std::string target_kind;
		std::string target_id;
		std::string target_process_id;
		std::string target_title;
		std::string target_input_mode;
		/// The app the agent is waiting to use. Shown only until the expiry, which the companion renews while it waits.
		std::string application_request_id;
		std::string application_request_identity;
		std::string application_request_title;
		std::int64_t application_request_expires_at_ms = 0;
		std::vector<ComputerUseHistoryEntry> history;
		std::string fingerprint;
		std::string source_signature;
	};

	/// <summary>Identity of one cold chat action, owned until its UI completion.</summary>
	struct BranchPreparationOwnership
	{
		std::string existing_branch_id;
		std::stop_source cancellation;
	};

	/// <summary>Shared application state for the CEF/React provider CLI release slice.</summary>
	struct PendingChatSaveTask;
	struct PendingAcpCompletedPromptRecoveries;
	struct MemoryActivityRefreshTask;
	struct HiddenAgentChatOwnership
	{
		fs::path data_root;
		std::vector<ChatSession> chats;
	};

	struct DeletionProgress
	{
		std::size_t completed = 0;
		std::size_t total = 0;
		std::string current_label;
	};

	/// <summary>A confirmed deletion that could not finish. Its record on disk keeps the work; this tells the user what is left.</summary>
	struct PendingDeletion
	{
		/// One line per item that could not be removed, with its reason. Shown to the user as it is.
		std::string detail;
		/// Rises with every failed try and is never reused while UAM runs, so each failure is a new notice.
		std::uint64_t attempt = 0;
		bool retrying = false;
		/// Chats still open because the deletion was refused before it removed anything. They stay fenced until the next try.
		std::unordered_set<std::string> open_chat_ids;
	};

	/// Unreachable says nothing about the host's processes; only SessionMissing is the helper's own answer.
	enum class RemoteHostProbeOutcome { Pending, Unreachable, Reachable, SessionMissing };
	/// Contacts the helper; with a session ID, also asks whether that process still exists.
	using RemoteHostProbe = std::function<RemoteHostProbeOutcome(const ExecutionHost&, const std::string& session_id, std::stop_token)>;
	struct RemoteHostProbeTask
	{
		ExecutionHost host;
		std::string session_id;
		std::atomic<RemoteHostProbeOutcome> outcome{RemoteHostProbeOutcome::Pending};
		double retry_at_s = 0.0;
		double delay_s = 0.0;
		std::unique_ptr<std::jthread> worker;
	};

	/// The per-computer reasons behind one routing wait text; shown only while that text is still the chat's wait.
	struct ExecutionRoutingWaitHosts
	{
		std::string text;
		std::vector<ExecutionRoutingSkippedHost> hosts;
		/// The wait is for a repository check that background limits hold, which Run anyway may start.
		bool repository_check_held = false;
	};
	/// How busy one computer is with UAM work, recounted on the app thread about once a second.
	struct ExecutionHostUsage
	{
		/// Chats occupying the computer as routing admission counts them (live work and held reservations).
		std::size_t in_use = 0;
		/// Chats on this computer whose turn waits: for routing on their own computer, or for a compute pool slot.
		std::size_t waiting = 0;
		/// Concurrent sessions allowed by its routing policy; empty when it has none.
		std::optional<std::size_t> limit;
		/// For this computer only: provider processes and terminals UAM is running here.
		std::uint32_t local_processes = 0;
		bool operator==(const ExecutionHostUsage&) const = default;
	};
	/// Test seam: builds the reader that asks one computer for its load on the sampling thread.
	using HostLoadReaderFactoryBuilder = std::function<host_load::ReaderFactory(const ExecutionHost&)>;

	/// An unused worktree that still holds work, or files saved from one whose chat is gone. It stays until the person decides.
	struct WorktreeCleanupQuestion
	{
		/// WorktreeFolderKey of the folder.
		std::string id;
		/// An answer counts only while this and `activity` are what they were when the question was shown.
		std::string state;
		std::string activity;
		std::filesystem::path folder;
		std::filesystem::path source;
		std::string branch_name;
		/// The chat that works in it; empty when none does.
		std::string chat_id;
		std::vector<std::string> changed;
		std::size_t changed_count = 0;
		std::vector<std::string> ignored;
		std::size_t ignored_count = 0;
		std::size_t commits = 0;
		/// The branch lives in UAM's own snapshot of the source folder.
		bool snapshot = false;
		/// More than one chat works in it, so it cannot be removed for one of them.
		bool shared = false;
		/// It holds submodules, which UAM cannot check completely, so the person removes it by hand.
		bool submodules = false;
		bool saved_copy = false;
		bool told = false;
		bool operator==(const WorktreeCleanupQuestion&) const = default;
	};
	/// Changed files saved from a worktree whose folder was removed, and the chats that need it back before they can work.
	struct SavedWorktreeSummary
	{
		std::string id;
		std::filesystem::path folder;
		std::string saved_at;
		std::size_t file_count = 0;
		std::vector<std::string> chat_ids;
		bool operator==(const SavedWorktreeSummary&) const = default;
	};

	struct AppState
	{
		/// True from startup until a chat is chosen for the first time, so earlier saves keep the remembered chat.
		bool chat_selection_pending = false;
		/// True while the desktop window is open but the saved chat list is still loading off the app thread.
		/// Bridge requests wait for it, so no action can see or change the not-yet-loaded chats.
		bool startup_state_loading = false;
		WorkspaceLeaseGate worktree_retention_gate;
		std::vector<WorktreeCleanupQuestion> worktree_cleanup_questions;
		std::vector<SavedWorktreeSummary> saved_worktrees;
		/// Counts answers, so a scan that began before one does not bring its question back.
		std::uint64_t worktree_cleanup_answers = 0;
		std::shared_ptr<StorageRetentionService> storage_retention_service;
		/// Pull request watches for every chat; null in tools and tests that do not create it.
		std::shared_ptr<PrWatchService> pr_watch_service;
		/// Chat follow-up wakes and automation schedules; null in tools and tests that do not create it.
		std::shared_ptr<TimerService> timer_service;
		std::shared_ptr<DataFolderSettingsService> data_folder_settings;
		std::shared_ptr<ExecutionRoutingService> execution_routing_service;
		/// The gate every process start asks before it runs on a computer; null in tools and tests that do not create it.
		std::shared_ptr<host_admission::HostAdmission> host_admission;
		/// Load reading per computer from the host load signal. Unset, or an unknown reading, means slot counts only.
		std::function<host_admission::LoadSample(const std::string& host_id)> host_load_sample;
		/// One-line waits of starts that have no chat status line (background lanes), by admission key, for diagnostics.
		/// Each entry is the wait's message and when it was last asked; PollHostAdmission drops stale ones.
		std::unordered_map<std::string, std::pair<std::string, double>> host_admission_waits;
		double host_admission_next_refresh_s = 0.0;
		std::string host_admission_published;
		std::vector<RepositoryRouteWorkspace> repository_route_workspaces;
		std::filesystem::path repository_route_data_root;
		double repository_route_observed_at_s = -1.0;
		std::shared_ptr<RepositoryRouteTask> repository_route_refresh;
		std::vector<std::shared_ptr<RepositoryRouteTask>> repository_route_tasks;
		std::unordered_map<std::string, std::vector<RepositoryRouteWorkspace>> repository_route_assignments;
		std::shared_ptr<StartupNativeImportService> startup_native_import_service;
		// Weak reservations expire if the async callback is discarded during bridge shutdown.
		std::vector<std::shared_ptr<ClaudeQuotaHistoryTask>> claude_quota_history_tasks;
		std::string claude_quota_dispatch_id;
		std::unordered_map<std::string, std::weak_ptr<BranchPreparationOwnership>> branch_preparations;
		std::unordered_map<std::string, std::string> execution_routing_waits;
		std::unordered_map<std::string, ExecutionRoutingWaitHosts> execution_routing_wait_hosts;
		/// Live load per computer, read off the app thread. Null until the first poll that wants a reading.
		std::shared_ptr<host_load::Sampler> host_load_sampler;
		HostLoadReaderFactoryBuilder host_load_reader;
		/// Settings that show load ask for it; until this time every configured computer is sampled.
		double host_load_interest_until_s = 0.0;
		double host_load_next_poll_s = 0.0;
		/// The load figures last published, as the interface sees them; a change here is what pushes state.
		std::string host_load_published;
		/// Last logged load status per computer, so a status change is logged once.
		std::unordered_map<std::string, std::string> host_load_reported_status;
		std::unordered_map<std::string, ExecutionHostUsage> execution_host_usage;
		/// Automatic chats waiting for any computer, before one is assigned.
		std::size_t execution_routing_unassigned_waiting = 0;
		std::unordered_map<std::string, double> execution_routing_retry_at_by_chat_id;
		std::unordered_set<std::string> execution_routing_reserved_chat_ids;
		std::unordered_set<std::string> execution_routing_restored_unresolved_chat_ids;
		double execution_routing_next_poll_s = 0.0;
		/// One background helper contact per key, retried with a doubling delay. Results apply on the app thread.
		std::unordered_map<std::string, std::shared_ptr<RemoteHostProbeTask>> remote_host_probes;
		/// Test seam: replaces the SSH helper contact made by a recovery probe.
		RemoteHostProbe remote_host_probe;
		std::unordered_map<std::string, std::pair<double, double>> execution_routing_version_check_retry;
		/// The running version check was started by routing, so a user-started check queues behind it instead of being refused.
		bool runtime_cli_version_check_background = false;
		/// When each entry of repository_route_workspaces was last read; a missing entry counts as the last refresh.
		std::vector<double> repository_route_read_at_s;
		fs::path data_root;
		fs::path native_history_chats_dir;
		AppSettings settings;
		// AppState-lifetime publication ordering only; not durable CAS or cross-process authority.
		std::string settings_publication_scope;
		std::uint64_t settings_publication_revision = 0;
		bool memory_settings_uncertain = false;
		std::vector<ChatFolder> folders;
		std::vector<ResourceCollection> resource_collections;
		/// Startup load results for the stores above. An Unrecovered result means the in-memory list is
		/// partial or empty and the store refuses saves until a fresh process reads a valid file.
		uam::io::StoreLoadResult folders_load;
		uam::io::StoreLoadResult resource_collections_load;
		std::vector<ShellAction> shell_actions;
		/// The saved shell actions file existed but could not be read on the last load, so the next save sets it aside first.
		bool shell_actions_unreadable = false;
		std::string shell_action_notification;
		/// Shell actions an earlier run of UAM did not finish. Their request files stay until the user answers for each one.
		std::vector<LeftoverShellAction> leftover_shell_actions;
		std::vector<ProviderProfile> provider_profiles;

		/// Stamped, so a poll or a state push can skip every chat nothing has written since it last looked.
		StampedElements<ChatSession> chats;
		/// The side chat whose cleanup was requested last; its poll removes it ahead of older requests (Dismiss side chat).
		std::string latest_side_cleanup_chat_id;
		HiddenAgentChatOwnership hidden_agent_chat_ownership;
		/// Saved chats of providers this build excludes (see excluded_provider_data.h): never shown or changed, consulted only so
		/// import and deletion respect the native sessions and workspaces they own. Always empty in a build with every provider.
		std::vector<ChatSession> excluded_provider_chats;
		std::vector<AgentRun> agent_runs;
		// Read-only restart metadata, never an execution or capacity inventory.
		std::shared_ptr<const ManagedInitialHistoryCatalogue> managed_initial_history;
		// Real creation tasks protect both IDs until worker retirement and callback settlement.
		std::unordered_map<std::string, std::shared_ptr<PendingManagedInitialMention>> managed_initial_mentions;
		// Real opt-in follow-up preparation, never restored or inferred from saved catalogue data.
		std::unordered_map<std::string, std::shared_ptr<PendingManagedFollowup>> managed_followups;
		// Private volatile origin proof retained only from genuinely completed/reaped owners, never startup-loaded.
		std::unordered_map<std::string, std::shared_ptr<const ManagedFollowupCompletedOwnerWitness>> managed_followup_completed_owners;
		std::unordered_map<std::string, std::shared_ptr<ManagedInitialRuntimeOwner>> managed_initial_runtime_owners;
		// Managed runs whose root was in Plan during a turn: narrowed to Plan once that turn ends (D19, tighten-only).
		// Volatile like the follow-up witnesses above, since native follow-up never outlives this controller lifetime.
		std::unordered_set<std::string> managed_plan_tightening_run_ids;
		// Runs whose narrowing could not be saved: their follow-up witness is withdrawn, so they are not retried each poll.
		std::unordered_set<std::string> managed_plan_tightening_failed_run_ids;
		bool managed_initial_shutdown = false;
		std::vector<UamControlCapability> uam_control_capabilities;
		std::uint64_t compute_pool_next_ticket = 0;
		/// Renders published HTML views to report their runtime errors. Null outside the desktop app.
		std::shared_ptr<html_view::RenderChecker> html_view_render_checker;
		/// The desktop's account allowance cache, read by the usage_report tool without starting a read. Empty outside the desktop app.
		std::weak_ptr<usage::AccountAllowanceService> account_allowances;
		/// A chat_create (or handoff) whose first prompt, or an approved chat_message whose note, is sent after control
		/// requests finish; its reply and audit wait for that send.
		struct UamChatCreateLaunch
		{
			std::string chat_id, task, request_id, capability_id;
			std::filesystem::path directory;
			// Audit owner captured at creation; the capability may be gone when the send settles.
			std::string root_chat_id, provider_id, agent_id, agent_run_id;
			nlohmann::json result;
			/// chat_create, handoff or chat_message; chat_message targets an existing chat that a failed send never removes.
			std::string method = "chat_create";
		};
		std::vector<UamChatCreateLaunch> uam_chat_create_launches;
		std::deque<std::shared_ptr<UamAgentWait>> uam_wait_retirements;
		/// Read-only UAM tool reads running on detached workers; each reply is written once its read finishes.
		std::vector<std::shared_ptr<UamControlBackgroundRead>> uam_control_background_reads;
		std::string uam_control_manager_id;
		std::deque<std::string> queued_agent_run_ids;
		/// Terminal v2 records whose result card a previous process never wrote; the scheduler delivers each once.
		std::deque<AgentRun> managed_result_recoveries;
		std::size_t managed_parent_continuation_cursor = 0;
		/// <summary>Retains cancellation intent across failed ledger writes until polling can retry.</summary>
		std::unordered_set<std::string> pending_agent_run_cancellation_ids;
		/// GUI-only ephemeral admission; native/internal cancellation intent remains independent.
		std::shared_ptr<const std::uint8_t> managed_subagent_control_incarnation = std::make_shared<const std::uint8_t>(0);
		std::unordered_map<std::string, std::shared_ptr<const ManagedSubagentCancellationReceipt>> managed_subagent_cancellation_receipts;
		std::unordered_map<std::string, int64_t> agent_run_deadline_steady_ms;
		/// The previous scheduler poll, so a run's time limit stands still while a person has to answer it.
		int64_t agent_run_last_poll_steady_ms = 0;
		/// A run's result card found its saved parent out of step with memory: when to compare again, and the
		/// parent state seen then, so a save or reload of the parent retries at once.
		struct AgentResultRetry
		{
			int64_t retry_at_steady_ms = 0;
			std::string storage_revision;
			std::size_t message_count = 0;
			std::string updated_at;
			/// The saved parent read at `storage_revision`, so a parent that keeps streaming is compared against it
			/// instead of being read and parsed again on every poll; another revision or an older read reads the file
			/// again. Runs waiting on one parent share it, so one parent-sized copy lives until delivery or pruning.
			std::shared_ptr<const ChatSession> saved_parent;
			int64_t saved_parent_read_steady_ms = 0;
		};
		std::unordered_map<std::string, AgentResultRetry> agent_result_retry_steady_ms;
		int64_t managed_result_recovery_retry_steady_ms = 0;
		std::unordered_map<std::string, int> managed_result_recovery_failures;
		/// Queued runs that routing is refusing right now: since when in total, and since when as invalid.
		std::unordered_map<std::string, int64_t> agent_routing_wait_since_steady_ms, agent_routing_invalid_since_steady_ms;
		std::unordered_set<std::string> agent_routing_held_this_poll;
		/// Child chats re-admitted at startup only to stop a remote helper process a previous UAM process left
		/// running, keyed by chat ID with the steady time at which UAM stops waiting for the confirmation.
		std::unordered_map<std::string, int64_t> agent_startup_stop_deadline_steady_ms;
		std::unordered_map<std::string, std::deque<int64_t>> agent_provider_crash_times_epoch_ms;
		std::unordered_map<std::string, int64_t> agent_provider_circuit_open_until_epoch_ms;
		int selected_chat_index = -1;
		std::uint64_t state_revision = 0;

		std::string composer_text;
		std::string new_chat_folder_id;
		std::string move_chat_pending_id;
		std::string move_chat_original_folder_id;
		std::string move_chat_original_workspace;
		std::string move_chat_target_folder_id;
		std::string move_chat_target_workspace;
		bool move_chat_show_missing_session_warning = false;
		std::unordered_set<std::string> collapsed_branch_chat_ids;
		std::unordered_set<std::string> chats_with_unseen_updates;
		std::unordered_set<std::string> filtered_chat_ids;
		std::string status_line;
		// Earlier-release data roots found at startup that still await Copy / Brand new / Stop.
		std::vector<std::filesystem::path> pending_legacy_data_roots;
		// Ownership of the native-sync failure currently shown in status_line.
		std::string native_chat_refresh_error_target_id;
		std::string native_chat_refresh_error_status;
		std::vector<std::unique_ptr<CliTerminalState>> cli_terminals;
		std::vector<std::unique_ptr<AcpSessionState>> acp_sessions;
		// Bounded pending local sink observations; retiring one never retires input/cleanup authority.
		std::vector<std::shared_ptr<LocalInputWriteObservation>> local_input_write_observations;
		/// Application-owned hooks keep native compaction queries outside runtime and transport state.
		std::function<void(AcpSessionState&, const ChatSession&)> opencode_compaction_before_turn_reset;
		std::function<OpenCodeCompactionGateState(AcpSessionState&, ChatSession&, std::string&)> opencode_compaction_before_dispatch;
		/// Brings the next poll forward when a bridge action started work; unset outside the desktop app.
		std::function<void()> poll_after_action;
		/// Starts removing one stopped side chat off the UI thread; false tries again later. Unset without a bridge.
		std::function<bool(const std::string& chat_id)> delete_side_chat_in_background;
		/// How often each side chat's deletion was tried since it was asked for, so one that keeps failing is tried less and less.
		std::unordered_map<std::string, int> side_cleanup_attempts;
		std::vector<std::unique_ptr<PendingAcpRemoteStop>> pending_acp_remote_stops;
		std::vector<AsyncAcpProcessStopTask> acp_process_stop_tasks;
		std::vector<CliContextPreparationTask> cli_context_preparation_tasks;
		std::unique_ptr<std::jthread> provider_context_cleanup_worker;
		std::shared_ptr<std::atomic<bool>> provider_context_cleanup_finished;
		double provider_context_cleanup_not_before_s = 0.0;
		std::vector<RemoteContextTask> remote_context_tasks;
		std::vector<MemoryRecallTask> memory_recall_tasks;
		std::vector<ClaudeInputPreparationTask> claude_input_tasks;
		std::vector<std::shared_ptr<PendingLocalAcpLaunch>> local_acp_launch_tasks;
		std::vector<std::shared_ptr<PendingAgentInputPreparation>> agent_input_preparation_tasks;
		// Runtime-only discovery contexts; never serialized or persisted as user chats.
		std::vector<ChatSession> model_discovery_chats;
		std::vector<PendingModelDiscoveryRetry> pending_model_discovery_retries;

		std::unordered_map<std::string, std::string> resolved_native_sessions_by_chat_id;
		AsyncCommandTask runtime_cli_version_check_task;
		std::unordered_map<std::string, AsyncCommandTask> runtime_cli_install_tasks;
		std::unordered_map<std::string, PendingCliUpdate> pending_cli_updates;
		std::string runtime_cli_version_provider_id;
		std::deque<std::pair<std::string, std::string>> runtime_cli_version_check_queue;
		bool remote_host_health_changed = false;
		std::vector<AsyncMemoryExtractionTask> memory_extraction_tasks;
		std::vector<AsyncPermissionReviewTask> permission_review_tasks;
		// Stopped reviews whose worker is still ending its provider process. They decide nothing and are joined once done, or at exit.
		std::vector<AsyncPermissionReviewTask> retiring_permission_review_tasks;
		// In-memory, this run only: approve/deny verdicts keyed by the exact reviewer input, reviewer, provider and
		// workspace. Never persisted or logged; bounded by kPermissionReviewCacheLimit, oldest first out.
		std::unordered_map<std::string, std::string> permission_review_cache;
		std::deque<std::string> permission_review_cache_order;
		std::vector<AsyncTurnCheckpointTask> turn_checkpoint_tasks;
		std::deque<PendingGoalIterationState> pending_goal_iterations;
		std::deque<QueuedMemoryExtractionTask> memory_extraction_queue;
		std::unordered_map<std::string, double> memory_idle_started_at_by_chat_id;
		std::unordered_map<std::string, double> memory_retry_not_before_by_chat_id;
		std::unordered_map<std::string, int> memory_failure_count_by_chat_id;
		std::unordered_map<std::string, MemoryWorkerBackoff> memory_worker_backoff_by_key;
		// Retries stop after repeated identical failures until the chat's inputs change, a manual scan or a restart.
		std::unordered_map<std::string, MemoryWorkerFailureStreak> memory_failure_streak_by_chat_id;
		double memory_failure_pause_recheck_at = 0.0;
		std::unordered_map<std::string, CliProviderVersionState> runtime_cli_versions_by_provider_id;
		// Never reset: a version state is recreated when its host's connection changes and must not repeat an attempt number.
		int runtime_cli_install_attempts = 0;
		std::unordered_map<std::string, ComputerUseRuntimeState> computer_use_by_chat_id;
		std::unordered_set<std::string> computer_use_revocation_pending_chat_ids;
		std::string memory_last_status;
		MemoryActivityState memory_activity;
		platform::AsyncNativeChatLoadTask native_chat_load_task;
		std::size_t open_code_history_scan_offset = 0;
		std::unordered_map<std::string, platform::AsyncNativeChatLoadTask> native_chat_load_tasks;
		std::uint64_t terminal_native_history_load_generation = 0;
		std::shared_ptr<TerminalNativeMediaCoordinator> terminal_native_media;

		std::unordered_map<std::string, double> pending_chat_save_at_by_chat_id;
		// When each chat's last background save finished and what it cost; paces whole-transcript rewrites of a stream.
		struct ChatSavePace { double finished_at = 0.0; double cost_seconds = 0.0; };
		std::unordered_map<std::string, ChatSavePace> chat_save_pace_by_chat_id;
		// Consecutive failed transcript saves per chat: told to the user once, then retried with backoff.
		struct ChatSaveFailure { int attempts = 0; double retry_at = 0.0; bool barrier_logged = false; };
		std::unordered_map<std::string, ChatSaveFailure> chat_save_failures_by_chat_id;
		double chat_save_records_pruned_at = 0.0;
		std::unordered_map<std::string, std::shared_ptr<PendingChatSaveTask>> pending_chat_save_tasks;
		std::unordered_map<std::string, std::shared_ptr<PendingAcpCompletedPromptRecoveries>> pending_acp_completed_prompt_recoveries;
		// A failed durable barrier can retain a scoped retry after removing its active task.
		std::unordered_map<std::string, std::weak_ptr<PendingChatSaveTask>> pending_chat_save_retry_owners;
		std::shared_ptr<MemoryActivityRefreshTask> memory_activity_refresh_task;
		std::unordered_map<std::string, double> remote_recovery_hydration_retry_not_before_by_chat_id;
		std::optional<DeletionProgress> deletion_progress;
		std::optional<PendingDeletion> pending_deletion;
		std::uint64_t pending_deletion_attempts = 0;
		std::unordered_set<std::string> worktree_operation_chat_ids;
		/// Workspace folders whose branch is being switched, by switching chat: only these are closed to other chats meanwhile.
		std::unordered_map<std::string, std::filesystem::path> branch_switch_folders;
		std::shared_ptr<const ManagedWorktreeFamily> worktree_cleanup_family;
		std::unordered_map<std::string, std::shared_ptr<ChatBaselinePreparation>> repository_baseline_preparations;
		std::vector<std::shared_ptr<ChatBaselinePreparation>> retired_repository_baseline_preparations;
		struct GitPortRequest
		{
			struct CleanupCommit
			{
				std::string isolation_kind, source, worktree, branch, base, updated_at;
			};
			// Worker-written only after acknowledged publication; read only after Finished.
			std::optional<CleanupCommit> cleanup_commit;
			bool cleanup_completion_owned = false; // Serialized GUI settlement, not worker authority.
			std::vector<std::string> family_fenced_ids;
			enum class WorkerState { Queued, Running, Finished };
			std::atomic<WorkerState> worker_state{WorkerState::Queued};
			std::shared_ptr<WorkspaceLeaseGate::Lease> lease;
			std::weak_ptr<void> handler_lifetime;
			bool lifetime_bound = false;
			bool gui_settled = false;
			int browser_id = -1;
			int64_t query_id = -1;
			std::string frame_id;
			std::filesystem::path root;
			std::shared_ptr<const uint8_t> incarnation;
			std::string workspace, source, worktree, branch, base;
			std::shared_ptr<std::stop_source> cancellation = std::make_shared<std::stop_source>();
		};
		std::unordered_map<std::string, std::shared_ptr<GitPortRequest>> git_port_requests;
		std::unordered_map<std::string, std::shared_ptr<WorktreeLaunchPreparationTask>> worktree_launch_preparations;
		std::unordered_map<std::string, RemoteVcsActivity> remote_vcs_operation_leases_by_host_id;

		std::unique_ptr<ProviderModelCatalogService> provider_model_catalog;
		std::shared_ptr<OpenCodeNativeActivityService> opencode_native_activity;
	};

} // namespace uam
