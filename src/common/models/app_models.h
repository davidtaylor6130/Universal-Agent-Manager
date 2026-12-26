#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

#include "common/provider/runtime/provider_build_config.h"
#include "common/utils/uuid.h"
#include "common/models/provider_option_choices.h"
#include "common/models/revisioned_vector.h"
#include "common/models/stamped_elements.h"
#include "common/security/agent_command_limits.h"
#include "common/security/command_rules.h"

// Inert authored-input provenance. Never delivery, replay, cancellation or ownership authority.
namespace uam::input_provenance
{
	inline bool ValidNativeInputId(std::string_view value)
	{
		return uam::uuid::IsCanonicalUuid(value);
	}

	inline bool ValidOriginRequestId(std::string_view value)
	{
		if (value.empty() || value.size() > 128) return false;
		for (const unsigned char byte : value)
			if (byte < 0x20 || byte > 0x7e) return false;
		return true;
	}
}

/// <summary>
/// Message role marker persisted with each chat message entry.
/// </summary>
enum class MessageRole
{
	User,
	Assistant,
	System
};

/// <summary>One addressable native child with provider-reported metadata.</summary>
struct SubAgentChild
{
	std::string id;
	std::string title;
	std::string status;
	std::optional<std::int64_t> started_at_epoch_ms;
	std::optional<std::int64_t> finished_at_epoch_ms;
	std::optional<std::int64_t> duration_ms;
	bool operator==(const SubAgentChild&) const = default;
};

/// <summary>
/// A single tool call execution record.
/// </summary>
struct ToolCall
{
	std::string id;
	std::string name;
	std::string args_json;
	std::string result_text;
	std::string status;
	bool is_sub_agent = false;
	std::string sub_agent_id;
	std::string sub_agent_title;
	std::string kind;
	std::string approval_status;
	std::string task_id;
	std::string child_activity;
	std::vector<SubAgentChild> sub_agent_children;
	// Native receiver metadata was normalized, including an empty or rejected list.
	bool sub_agent_children_authoritative = false;
	bool operator==(const ToolCall&) const = default;
};

struct MessagePlanEntry
{
	std::string content;
	std::string priority;
	std::string status;
	bool operator==(const MessagePlanEntry&) const = default;
};

struct MessageBlock
{
	std::string type;
	std::string text;
	std::string tool_call_id;
	std::string request_id_json;
	/// Display title for an html_view block; empty for every other block type.
	std::string title;
		int64_t compaction_tokens_before = -1;
		int64_t compaction_tokens_after = -1;
	bool operator==(const MessageBlock&) const = default;
};

namespace uam::native_assets
{
	class InlinePayload;
}

// Source metadata never grants file, provider or preview authority.
enum class AttachmentSource
{
	LegacyPath,
	NativeInlinePending,
	OwnedNativeAsset,
	ProviderUri
};

struct MessageAttachment
{
	std::string id;
	std::string name;
	std::string kind;
	std::string mime_type;
	std::string path;
	std::uintmax_t size_bytes = 0;
	bool copied = false;
	std::string preview_key;
	std::string preview_origin_path;
	AttachmentSource source = AttachmentSource::LegacyPath;
	std::string source_uri;
	std::string origin_execution_host_id;
	std::string native_part_key;
	std::string native_tool_call_id;
	std::string native_source_field;
	std::string native_asset_key;
	std::string content_digest;
	// Runtime-only shared immutable original; repository preparation must consume it.
	std::shared_ptr<const uam::native_assets::InlinePayload> native_inline_payload;
	bool operator==(const MessageAttachment& other) const
	{
		// A validated digest represents original bytes. Allocation/pointer identity
		// and encoded bytes are deliberately absent from semantic comparisons.
		return std::tie(id, name, kind, mime_type, path, size_bytes, copied, preview_key, preview_origin_path, source, source_uri,
		           origin_execution_host_id, native_part_key, native_tool_call_id, native_source_field, native_asset_key, content_digest) ==
		    std::tie(other.id, other.name, other.kind, other.mime_type, other.path, other.size_bytes, other.copied, other.preview_key,
		        other.preview_origin_path, other.source, other.source_uri, other.origin_execution_host_id, other.native_part_key,
		        other.native_tool_call_id, other.native_source_field, other.native_asset_key, other.content_digest);
	}
};

namespace uam
{
	enum class ManagedRunTurnStatus
	{
		Queued, Running, Completed, Failed, Cancelled, Interrupted
	};

	enum class ManagedRunPrincipalKind
	{
		UserRoot, AgentRoot, AgentRun
	};

	enum class ManagedRunContinuity
	{
		Native
	};

	enum class ManagedRunRecoveryDecision
	{
		None, ContinueWithoutReplay
	};

	struct ManagedRunPrincipal
	{
		ManagedRunPrincipalKind kind = ManagedRunPrincipalKind::UserRoot;
		std::string root_chat_id;
		std::string root_birth_id;
		// Both empty for UserRoot/AgentRoot; both required for AgentRun.
		std::string parent_run_id;
		std::string parent_transcript_birth_id;
		bool operator==(const ManagedRunPrincipal&) const = default;
	};

	struct ManagedRunOwnerBinding
	{
		std::string root_birth_id;
		std::string transcript_birth_id;
		// Null for user-created delegation; only original agent_delegate may create it.
		std::optional<ManagedRunPrincipal> delegation_grant;
		bool operator==(const ManagedRunOwnerBinding&) const = default;
	};

	struct ManagedRunExecutionBinding
	{
		// Canonical exact JSON projections, not hashes or renderer-supplied values.
		std::string connection_configuration_json;
		std::string provider_configuration_json;
		std::string execution_host_id;
		std::string workspace_directory;
		std::string workspace_worktree_directory;
		std::string workspace_source_directory;
		std::string routing_mode;
		std::string routing_source_folder_id;
		std::string routing_source_directory;
		std::string effective_model_id;
		// Empty until adapter-owned evidence exists; exact-requested or advertised-resolution.
		std::string model_identity_source;
		std::string reasoning_effort;
		std::string service_tier;
		bool service_tier_explicit = false;
		std::string approval_mode;
		std::string command_safety_tier;
		std::string native_session_id;
		bool operator==(const ManagedRunExecutionBinding&) const = default;
	};

	struct ManagedRunTurnReceipt
	{
		// Initial entry: turn_id == run.id, number == 1, request/predecessor/text empty.
		std::string turn_id;
		std::uint32_t turn_number = 0;
		std::string client_request_id;
		std::string after_turn_id;
		ManagedRunPrincipal principal;
		std::string text;
		ManagedRunContinuity continuity = ManagedRunContinuity::Native;
		ManagedRunRecoveryDecision recovery_decision = ManagedRunRecoveryDecision::None;
		std::string retry_of_turn_id;
		ManagedRunTurnStatus status = ManagedRunTurnStatus::Queued;
		std::string delivery_id;
		bool dispatch_attempted = false;
		int expected_turn_serial = 0;
		int first_user_message_index = -1;
		std::string user_message_created_at;
		int64_t started_at_epoch_ms = 0;
		int64_t finished_at_epoch_ms = 0;
		bool result_required = false;
		bool result_delivered = false;
		int result_delivery_attempts = 0;
		bool audit_pending = false;
		std::string diagnostic_code;
		bool operator==(const ManagedRunTurnReceipt&) const = default;
	};

	struct ManagedRunContinuation
	{
		ManagedRunOwnerBinding owner;
		// May be absent during an initial turn; absence never enables follow-up.
		std::optional<ManagedRunExecutionBinding> execution;
		std::string current_turn_id;
		std::uint32_t current_turn_number = 0;
		std::uint64_t state_revision = 0;
		// Initial entry plus at most 32 follow-ups, in turn-number order.
		std::vector<ManagedRunTurnReceipt> turns;
		// Set once, by Port back or Discard of the parent's worktree; it permanently ends follow-up for a finished run.
		bool followup_retired = false;
		bool operator==(const ManagedRunContinuation&) const = default;
	};

	struct ManagedRunPromptIdentity
	{
		std::string run_id;
		std::string turn_id;
		std::uint32_t turn_number = 0;
		std::string expected_native_session_id;
		ManagedRunContinuity continuity = ManagedRunContinuity::Native;
		bool operator==(const ManagedRunPromptIdentity&) const = default;
	};

	/// Runtime-only immutable metadata for a passive transcript; never dispatched as queued input.
	struct PassiveQueuedPromptArchive
	{
		std::string owner_chat_id;
		std::string canonical_prompts_json;
	};

	/// <summary>
	/// A bounded follow-up prompt persisted until the ACP runtime accepts it for delivery.
	/// </summary>
	struct AcpQueuedUserPromptState
	{
		std::string text;
		std::string uam_agent_id = "build";
		std::string uam_agent_definition_hash;
		std::string uam_agent_definition_snapshot;
		std::string uam_agent_instructions;
		std::vector<std::string> uam_agent_skills;
		std::vector<std::string> uam_agent_delegates;
		std::string uam_agent_workspace_access = "write";
		std::string uam_agent_execution_capability = "uam-prompt-injected";
		std::vector<std::string> markdown_store_files;
		std::vector<std::string> markdown_store_prompt_blocks;
		std::vector<MessageAttachment> attachments;
		bool append_user_message = true;
		/// <summary>Optional exact durable raw row reused by prepared agent input instead of appending it twice.</summary>
		int existing_user_message_index = -1;
		std::string existing_user_message_created_at;
		/// <summary>Expand branch context at dispatch while persisted text still identifies the raw row.</summary>
		bool include_prior_context = false;
		/// <summary>Direct input awaiting admission, distinct from a follow-up queued behind active work.</summary>
		bool direct_admission = false;
		/// <summary>Held because its pre-launch repository baseline failed; explicit receipt Retry re-runs that baseline.</summary>
		bool repository_baseline_hold = false;
		bool prepared_for_delivery = false;
		std::string claude_quota_continuation_id;
		int prepared_user_message_count = 0;
		bool goal_mode = false;
		std::string goal_id;
		bool computer_use_mode = false;
		bool priority_steer = false;
		std::string id;
		int revision = 1;
		std::optional<ManagedRunPromptIdentity> managed_turn;
		/// Optional per-input provenance, independent of queue id/revision; batches may omit it.
		std::optional<std::string> native_input_id;
		std::optional<std::string> origin_request_id;
		bool operator==(const AcpQueuedUserPromptState&) const = default;
	};

	/// Inert policy associated with one definitely unsent authored row; never dispatch authority.
	struct AcpUnsentPromptRecovery
	{
		int version = 1;
		std::string chat_id;
		std::string provider_id;
		int user_message_index = -1;
		std::string user_message_created_at;
		std::string row_witness;
		std::string admission_id;
		int admission_revision = 1;
		std::string uam_agent_id;
		std::string uam_agent_definition_hash;
		std::string uam_agent_definition_snapshot;
		std::string uam_agent_instructions;
		std::vector<std::string> uam_agent_skills;
		std::vector<std::string> uam_agent_delegates;
		std::string uam_agent_workspace_access;
		std::string uam_agent_execution_capability;
		bool operator==(const AcpUnsentPromptRecovery&) const = default;
	};

	/// <summary>
	/// A remote JSON-RPC interaction response retained until the output delivery
	/// containing its request is durably acknowledged.
	/// </summary>
	struct AcpRemoteInteractionResponseState
	{
		std::string request_id_json;
		std::string response_json;
	};

	/// The agent policy bound to one helper-owned provider process.
	struct AcpRemoteLaunchAgentPolicy
	{
		std::string process_control_token;
		std::string agent_id;
		std::string definition_snapshot;
		std::string workspace_access;
		bool operator==(const AcpRemoteLaunchAgentPolicy&) const = default;
	};

	/// <summary>
	/// Outgoing request correlation retained until the provider response is persisted.
	/// </summary>
	struct AcpRemotePendingRequestState
	{
		int request_id = 0;
		std::string method;
		std::string delivery_id;
		std::string payload;
		int user_message_index = -1;
		int turn_serial = 0;
		std::string provider_turn_id;
		bool response_consumed = false;
		bool operator==(const AcpRemotePendingRequestState&) const = default;
	};
}

/// <summary>
/// One persisted chat message payload.
/// </summary>
struct Message
{
	MessageRole role = MessageRole::User;
	std::string content;
	std::string created_at;
	std::string provider;
	int tokens_input = 0;
	int tokens_output = 0;
	double estimated_cost_usd = 0.0;
	int time_to_first_token_ms = 0;
	int processing_time_ms = 0;
	bool interrupted = false;
	std::string stop_reason;
	bool priority_steer = false;
	std::string checkpoint_sha;
	std::string checkpoint_parent_sha;
	/// Isolated Git worktree: its commit when this message was sent (user) or when its turn finished (assistant), so a
	/// branch from here gets the agent's own commits too. Separate from the checkpoint, which is what Roll back turn undoes.
	std::string workspace_head_sha;
	std::vector<ToolCall> tool_calls;
	std::string thoughts;
	std::string plan_summary;
	std::vector<MessagePlanEntry> plan_entries;
	std::vector<MessageBlock> blocks;
	std::vector<std::string> markdown_store_files;
	std::vector<std::string> markdown_store_prompt_blocks;
	std::vector<MessageAttachment> attachments;
	/// <summary>Runtime model used for this response; absent for legacy or unknown history.</summary>
	std::string model_id;
	bool continues_turn = false;
	bool acp_prompt_not_sent = false;
	bool acp_prompt_discarded = false;
	/// A removed row keeps its not-sent marker for history; only an unremoved one can still hold a queue.
	bool AcpPromptAwaitsDecision() const { return acp_prompt_not_sent && !acp_prompt_discarded; }
	/// Native event receipts are saved with their projected message before remote output is acknowledged.
	std::vector<std::string> provider_event_ids;
	/// Output-only authored-row correlation; never execution or control authority.
	std::optional<std::string> managed_origin_run_id;
	/// Inert provenance only; copies retain history, never current action authority.
	std::optional<std::string> native_input_id;
	/// Exact original local stdio entry completed at the OS sink; not provider processing or input authority.
	bool input_write_completed = false;
	// This build dispatched the row, so its delivery is judged only by write facts, receipts and the provider's own
	// completion. Rows without it are older history, where a directly following answer is the only evidence left.
	bool input_delivery_tracked = false;
	std::optional<std::string> origin_request_id;
	bool operator==(const Message&) const = default;
};

/// <summary>
/// Goal status for a thread-level goal.
/// </summary>
enum class GoalStatus
{
	Active,
	Complete,
	Blocked,
	Paused
};

/// <summary>Persists the first objective row; Attempted denotes transport ambiguity rather than provider acceptance.</summary>
struct NativeGoalInitialDelivery
{
	enum class State { Pending, Attempted, Accepted };
	std::int64_t user_message_index = -1;
	std::string user_message_created_at;
	State state = State::Pending;
	std::string turn_id;
	bool operator==(const NativeGoalInitialDelivery&) const = default;
};

/// <summary>Receipt evidence for explicit native resume; creation time is not a unique provider ID or CAS token.</summary>
struct NativeGoalBinding
{
	int version = 1;
	std::string provider_id;
	std::string execution_host_id;
	std::string thread_id;
	std::string uam_chat_id;
	std::string uam_goal_id;
	std::string objective;
	std::int64_t created_at = 0;
	std::int64_t last_updated_at = 0;
	std::int64_t uam_tokens_at_creation = 0;
	std::int64_t uam_budget_at_creation = 0;
	std::optional<std::int64_t> native_token_budget;
	std::int64_t last_native_tokens_used = 0;
	std::optional<NativeGoalInitialDelivery> initial_delivery;
	bool operator==(const NativeGoalBinding&) const = default;
};

/// Who made a goal or attention decision. "model:<id>" is only for a parsed reply from that model;
/// "filter" is a deterministic UAM rule; "fallback" is UAM stopping or accepting a state with no model
/// decision available; "unknown" is a decision saved before sources were recorded; empty means none yet.
inline constexpr char kDecisionSourceModelPrefix[] = "model:";
inline constexpr char kDecisionSourceFilter[] = "filter";
inline constexpr char kDecisionSourceFallback[] = "fallback";
inline constexpr char kDecisionSourceUnknown[] = "unknown";
/// Unrecognized saved values become "unknown" so they can never read as a model review.
std::string NormalizeDecisionSource(std::string_view source);
/// Structured id of the decision backend behind a "model:<id>" source (see app/decision_service.h). The only backend
/// is the chat provider: the goal's reviewer model answering in a private provider session.
inline constexpr char kDecisionBackendChatProvider[] = "chat_provider";
/// The backend id when the source names a model and the id is known; empty for filter, fallback, unknown or none,
/// so a saved or stale backend can never attach to a decision no model made.
std::string NormalizeDecisionBackend(std::string_view source, std::string_view backend);

/// <summary>
/// A thread-level goal that persists the agent across turns until it
/// self-detects completion or gets stuck (>= 3 consecutive blocker turns).
/// Mirrors Codex CLI's /goal mode.
/// </summary>
struct Goal
{
	std::string id;
	std::string objective;                    // user-provided goal text
	GoalStatus status = GoalStatus::Active;
	int64_t token_budget = 0;                // 0 = unlimited
	int64_t tokens_used = 0;
	int blocked_turn_count = 0;              // consecutive turns at same blocker
	std::string last_blocker;                // description of current blocker
	std::string last_blocker_kind;           // machine-readable blocker category
	std::string last_diagnostic;             // durable goal-loop diagnostic reason
	std::string last_decision_source;        // see kDecisionSource*; empty until an automatic decision exists
	std::string last_decision_backend;       // see kDecisionBackend*; read through NormalizeDecisionBackend
	std::vector<std::string> completed_items;
	std::vector<std::string> remaining_items;
	std::string current_step;
	std::string last_verification;
	std::string last_next_prompt;
	int same_next_prompt_count = 0;
	std::string last_assistant_text;             // trimmed text of the last worker turn
	int same_assistant_text_count = 0;           // consecutive identical worker outputs
	int loop_count = 0;
	int unreviewed_resume_count = 0;         // consecutive stalled-loop auto-resumes; only an applied review (or Restart) resets it
	int64_t limit_resets_at_epoch_s = 0;     // an automatic turn reached the provider's usage limit; no resume before this time, 0 = no limit
	int max_iterations = 0;                   // per-goal iteration ceiling; 0 uses only the Settings cap
	std::string created_at;
	std::string updated_at;
	std::string execution_owner = "uam";
	std::string provider_command;
	std::optional<NativeGoalBinding> native_binding;
	std::string worker_model_id;
	std::string reviewer_model_id;
	std::string creator = "user";
	std::string creator_provider_id;
	std::string creator_agent_id;
	std::string creator_run_id;
	std::string creator_request_key_hash;
};

struct UamControlAuditRecord
{
	std::string request_id;
	std::string method;
	std::string result;
	std::string reason;
	std::string provider_id;
	std::string agent_id;
	std::string run_id;
	std::string created_at;
};

struct AgentRun
{
	/// Inert v2 persistence; startup excludes these records until execution integration exists.
	std::optional<uam::ManagedRunContinuation> managed_continuation;
	std::string id;
	std::string root_chat_id;
	std::string parent_run_id;
	std::string resumed_from_run_id;
	std::string transcript_chat_id;
	std::string goal_id;
	std::string agent_id;
	std::string definition_hash;
	std::string definition_snapshot;
	std::string definition_instructions;
	std::vector<std::string> skills_snapshot;
	std::vector<std::string> delegates_snapshot;
	std::string provider_id;
	std::string model_id;
	/// Omitted keeps inheritance; empty explicitly requests provider Default.
	std::optional<std::string> reasoning_effort_override;
	std::string execution_capability;
	std::string task;
	std::string effective_workspace_access;
	/// Command limits of every caller above this run, captured at delegation; the run's own file adds its own.
	std::vector<uam::agent_command_limits::Limits> caller_command_limits;
	std::string status;
	int depth = 1;
	int expected_turn_serial = 0;
	int64_t started_at_epoch_ms = 0;
	/// Zero on older ledgers; otherwise captured at the terminal write, never parsed from local time.
	int64_t finished_at_epoch_ms = 0;
	int64_t deadline_at_epoch_ms = 0;
	std::string created_at;
	std::string started_at;
	std::string finished_at;
	std::string updated_at;
	std::string result_delivery_id;
	bool deliver_result_to_root_chat = false;
	bool root_result_delivered = false;
	int root_result_delivery_attempts = 0;
	std::string result_excerpt;
	std::string diagnostic_code;
	std::string diagnostic;
};

/// <summary>
/// Chat session metadata and message history.
/// </summary>
struct ProviderHandoffCliContext
{
	std::string execution_host_id;
	std::string directory;
	std::string connection_identity;
	bool operator==(const ProviderHandoffCliContext&) const = default;
};

/// <summary>One durable native-session continuation; claimed delivery is never replayed after restart.</summary>
struct ClaudeQuotaContinuation
{
	std::string id;
	std::string state;
	std::string chat_id;
	std::string native_session_id;
	std::string context;
	std::string accepted_message_digest;
	std::string agent_id;
	std::string agent_definition_hash;
	std::string agent_workspace_access;
	std::string agent_execution_capability;
	int64_t observed_at_epoch_s = 0;
	int64_t resets_at_epoch_s = 0;
	int user_message_index = -1;
	std::size_t message_count = 0;
	bool operator==(const ClaudeQuotaContinuation&) const = default;
};

/// <summary>Portable custom icon metadata. PNG values name assets under the data root.</summary>
struct CustomIcon
{
	std::string type;
	std::string value;
	bool operator==(const CustomIcon&) const = default;
};

/// Process-local evidence for an already-owned terminal transcript's normal retirement.
/// It permits result reads only; persistence/catalogue loaders never mint this witness.
struct ManagedTerminalRetirementWitness
{
	struct RunIdentity
	{
		std::string id, root_id, parent_id, transcript_id, provider_id, model_id, definition_hash, created_at;
		std::string agent_id, execution_capability, resumed_from_id, result_delivery_id, workspace_access, definition_snapshot;
		static RunIdentity Capture(const AgentRun& run)
		{
			return {run.id, run.root_chat_id, run.parent_run_id, run.transcript_chat_id, run.provider_id,
			    run.model_id, run.definition_hash, run.created_at, run.agent_id, run.execution_capability,
			    run.resumed_from_run_id, run.result_delivery_id, run.effective_workspace_access, run.definition_snapshot};
		}
		bool operator==(const RunIdentity&) const = default;
	};
	std::shared_ptr<const std::uint8_t> original_birth;
	std::filesystem::path data_root;
	RunIdentity run;
	std::string provider_id, host_id, workspace, worktree, native_session_id, created_at;
};

/// Durable DATA only. Loading this record never reconstructs continuation authority.
struct ManagedParentResultRecord
{
	int version = 1;
	std::string id, stage = "collecting", reason;
	std::string root_id, provider_id, host_id, workspace, native_thread, policy_digest;
	std::string origin_turn, origin_user_digest, payload;
	std::vector<std::string> run_ids, delivered_ids, batch_ids;
	std::string native_request_id, accepted_turn_id;
	bool operator==(const ManagedParentResultRecord&) const = default;
};

/// Append-only canonical parent DATA for one actual internal input; never a runtime execution lease.
struct ManagedParentInputReceipt
{
	int version = 1;
	std::string id, origin_id, root_id, provider_id, host_id, workspace, native_thread;
	std::string origin_turn, payload, native_request_id, accepted_turn_id;
	std::vector<std::string> run_ids;
	bool operator==(const ManagedParentInputReceipt&) const = default;
};

inline constexpr const char* kAwaitingAutomationApprovalError = "This automation chat is waiting for approval; start it from the chat first.";
inline constexpr const char* kAutomationWorktreeRequiredError = "This automation chat needs its own worktree, so it was not started in a shared folder.";

struct ChatSession
{
	/// <summary>Runtime identity retained by copies; a recreated chat receives a fresh tag.</summary>
	std::shared_ptr<const std::uint8_t> metadata_incarnation = std::make_shared<const std::uint8_t>(0);
	/// Runtime-only immutable terminal-retirement proof, distinct from inspection metadata birth.
	std::shared_ptr<const ManagedTerminalRetirementWitness> managed_terminal_retirement_witness;
	/// Ephemeral UI refresh signal only; never persisted or used as execution authority.
	std::uint64_t managed_subagent_revision = 0;
	/// Durable birth witness; empty on legacy/unwitnessed data and never minted by a codec.
	std::string managed_followup_incarnation;
	/// Runtime-only fail-closed marker; preserve raw managed input until its consumer exists.
	bool managed_followup_input_unavailable = false;
	std::string id;
	std::string execution_host_id = "local";
	std::string routing_mode = "explicit";
	std::string routing_source_folder_id;
	std::string routing_source_directory;
	std::string routing_assigned_connection_identity;
	std::string routing_assigned_provider_configuration_identity;
	bool routing_reservation_pending = false;
	/// Helper version of the host when the pending reservation was made. Empty in older data, which is never released automatically.
	std::string routing_reservation_runner_version;
	/// The assigned identities are in the current format. False for data saved before the format changed.
	bool routing_identity_current_format = false;
	std::vector<std::string> routing_inherited_default_fields;
	std::string provider_id;
	std::string native_session_id;
	/// Inert V2 origin/refusal hint, bound to that exact native ID; never resume or input authority.
	std::optional<std::string> opencode_v2_session_id;
	std::optional<ManagedParentResultRecord> managed_parent_result;
	std::vector<ManagedParentInputReceipt> managed_parent_input_receipts;
	/// Codec presence only; an absent legacy key is distinct from a present empty/invalid collection.
	bool managed_parent_input_receipts_present = false;
	ClaudeQuotaContinuation claude_quota_continuation;
	bool native_session_reset_pending = false;
	/// Records this chat's provider session; a linked identity completes any pending native reset.
	void LinkNativeSessionId(std::string session_id)
	{
		native_session_id = std::move(session_id);
		native_session_reset_pending = false;
	}
	// New Claude chats may assign an owned CLI ID on first local or remote launch.
	// Keep the persisted legacy field name; older unbound chats may already have history.
	bool remote_claude_session_unstarted = false;
	// The Claude session UAM last named for a local CLI View launch and the Claude folder it was started in.
	// Only that folder can show whether the session was ever created; see ClaudeNamedSessionKey.
	std::string claude_named_session;
	// Persisted only while a remote structured turn is active. A GUI restart uses
	// this to reattach to the existing runner process without replaying the prompt.
	bool remote_turn_reconnect_pending = false;
	// Conservatively remains true from remote proxy launch until helper process
	// removal is confirmed. This is independent of whether a turn is active.
	bool remote_process_exists = false;
	bool remote_prompt_image_supported = false;
	std::string remote_structured_protocol;
	int remote_opencode_native_port = 0;
	std::string remote_opencode_native_token;
	bool remote_manual_compaction_pending = false;
	std::string remote_manual_compaction_boundary_json;
	// Persisted until a previously requested idle remote stop is confirmed.
	bool remote_stop_cleanup_pending = false;
	// Persisted from a stop-then-restart request until the replacement prompt is
	// durably delivered or the abandoned restart is cleaned up after relaunch.
	bool remote_restart_pending = false;
	bool remote_recovery_enabled = false;
	std::string remote_recovery_state;
	// Capability required to reattach to or control the helper-owned process.
	std::string remote_process_control_token;
	std::optional<uam::AcpRemoteLaunchAgentPolicy> remote_launch_agent_policy;
	std::uintmax_t remote_delivered_stdout_cursor = 0;
	std::uintmax_t remote_delivered_stderr_cursor = 0;
	bool remote_source_exit_pending = false;
	int remote_source_exit_code = -1;
	// Stable for the lifetime of a remote provider session so a replacement GUI
	// bridge can recreate the local side of the provider's existing MCP channel.
	std::string remote_uam_control_channel_id;
	// Responses are retained until the output batch containing their requests is
	// durably acknowledged. One batch can contain multiple interaction requests.
	std::vector<uam::AcpRemoteInteractionResponseState> remote_interaction_responses;
	// Protocol-3 input delivery state. The transport owns the wire envelope and
	// acknowledgement; runtime persists the exact payload and stable delivery id.
	std::string remote_prompt_delivery_session_id;
	std::string remote_prompt_delivery_id;
	std::string remote_prompt_delivery_payload;
	// Native input IDs of the rows this delivery carries. Saved with the marker so the helper's receipt confirms the
	// right rows after a reconnect or an app restart, when the runtime's own copy is gone. Meaningful only beside
	// the delivery ID it was written with.
	std::vector<std::string> remote_prompt_delivery_input_ids;
	std::vector<uam::AcpRemotePendingRequestState> remote_pending_requests;
	int remote_next_request_id = 1;
	std::string remote_active_turn_id;
	int remote_turn_serial = 0;
	int remote_turn_user_message_index = -1;
	std::vector<uam::AcpQueuedUserPromptState> acp_queued_prompts;
	/// Absent is legacy unknown; a version-zero record means malformed-present.
	std::vector<uam::AcpUnsentPromptRecovery> acp_unsent_prompt_recoveries;
	// Null is unknown, distinct from a validated empty archive; shared copies stay immutable.
	std::shared_ptr<const uam::PassiveQueuedPromptArchive> passive_queued_prompt_archive;
	std::string acp_queue_storage_revision;
	// Successful persistence refreshes this stamp; copied snapshots keep their earlier stamp.
	mutable std::string acp_queue_full_save_revision;
	bool acp_queue_storage_error = false;
	bool acp_queue_held = false;
	std::size_t acp_dispatched_queued_prompt_count = 0;
	std::string temporary_parent_chat_id;
	/// <summary>Storage incarnation for temporary children, independent of provider identity.</summary>
	std::string temporary_storage_owner_token;
	bool side_cleanup_requested = false;
	double side_cleanup_retry_time_s = 0.0;
	std::shared_ptr<std::atomic<bool>> side_cleanup_stop_finished;
	std::string parent_chat_id;
	std::string branch_root_chat_id;
	/// Display-only native-child navigation; never branch, resume, permission or execution authority.
	std::string subagent_parent_chat_id;
	/// Exact creation timestamp of the originating UAM parent, preventing ID-reuse attachment.
	std::string subagent_parent_created_at;
	/// Discovery-only, never saved: the native parent session this provider's own child record names.
	/// Native import turns it into the display link above; it grants nothing by itself.
	std::string native_parent_session_id;
	/// Display provenance for a top-level chat started through UAM chat_create; grants no lineage or authority.
	std::string created_by_chat_id;
	/// Hash of the creating request's arguments, so a model retry returns the same chat.
	std::string created_by_request_key;
	/// Token that created this chat through the automation API; the name is a snapshot so revocation keeps the label.
	std::string automation_token_id;
	std::string automation_token_name;
	/// First prompt held until the chat is approved. Non-empty means no provider may launch.
	std::string automation_pending_prompt;
	int automation_max_iterations = 0;
	std::string automation_git_permission;
	bool AwaitsAutomationApproval() const { return !automation_pending_prompt.empty(); }
	/// <summary>Why no provider may start for this chat, or null. Launch can clear a pending worktree it finds impossible.</summary>
	const char* AutomationLaunchRefusal() const
	{
		if (AwaitsAutomationApproval()) return kAwaitingAutomationApprovalError;
		return !automation_token_id.empty() && workspace_isolation_kind.empty() ? kAutomationWorktreeRequiredError : nullptr;
	}
	int branch_from_message_index = -1;
	bool branch_message_edited = false;
	std::string branch_operation_id;
	std::string branch_retry_error;
	std::string folder_id;
	std::string title;
	CustomIcon custom_icon;
	std::string created_at;
	std::string updated_at;
	std::string last_opened_at;
	/// Nonempty until an explicit interaction acknowledges this exact update.
	std::string attention_revision;
	/// Source of the latest attention flag; kept after acknowledgement as its record.
	std::string attention_source;
	/// Set when the user marks the chat done in Active chats; newer activity reopens it.
	std::string settled_at;
	/// Snooze affects sidebar attention only; the provider and queued inputs remain owned.
	std::int64_t snoozed_until_ms = 0;
	std::string last_stop_reason;
	/// Changes only for explicit goal commands, invalidating older completions.
	std::string goal_command_revision;
	std::string goal_pending_continuation_id;
	/// Persisted recency of user input and runtime state events, excluding stream traffic.
	/// Empty for imported history until its first UAM interaction.
	std::string interaction_at;
	bool pinned = false;
	std::vector<std::string> linked_files;
	/// Runtime only: marks each version of this chat in AppState::chats, so an unchanged chat is not summarized again.
	uam::ChangeStamp change_stamp;
	/// Stamped so the transcript digest is recomputed only after the transcript was opened for writing.
	uam::RevisionedVector<Message> messages;
	bool messages_loaded = true;
	std::size_t persisted_message_count = 0;
	std::string persisted_messages_digest;
	std::string workspace_directory;
	std::string workspace_isolation_kind;
	std::string workspace_source_directory;
	std::string workspace_base_ref;
	/// <summary>Absent inherits Settings; empty explicitly starts at HEAD without switching source.</summary>
	std::optional<std::string> git_base_branch_override;
	std::string workspace_branch_name;
	/// <summary>Branch chosen before the first message; created in the worktree when that message is sent.</summary>
	std::string pending_git_branch_name;
	std::string workspace_worktree_directory;
	bool svn_update_pending = false;
	bool imported_read_only = false;
	std::string approval_mode;
	std::string uam_agent_id = "build";
	/// <summary>Which configured Custom ACP agent this chat uses (#523), recorded before its first launch. Empty only on a
	/// chat that has not launched yet, or one from before several agents existed, which uses the migrated agent alone.
	/// Kept in every build, so saving the chat in one without the Custom ACP agent does not lose the choice.</summary>
	std::string custom_acp_agent_id;
	// Provider and definition identity last dispatched as prompt context.
	std::string last_prompt_agent_definition_hash;
	/// <summary>Transcript snapshot carried to a new provider, bound after prompt delivery.</summary>
	std::string provider_handoff_context;
	std::string provider_handoff_session_id;
	std::string host_instructions_delivery; // Native session id and digest of the host text last delivered in a prompt.
	/// <summary>Owned native context locations retained until chat deletion succeeds.</summary>
	std::vector<ProviderHandoffCliContext> provider_handoff_cli_contexts;
	std::string agent_run_id;
	/// Managed child only: the run's root chat and its exact creation time, saved at birth so a finished child stays
	/// recognisable as that root's after its run record expires. Workspace-cleanup lineage only; never display
	/// lineage (see subagent_parent_chat_id), native import, resume, permission or execution authority.
	std::string managed_root_chat_id;
	std::string managed_root_created_at;
	// Fresh, bounded transcript owned by a goal on another visible chat.
	// Empty on ordinary chats and on all legacy data.
	std::string goal_owner_chat_id;
	std::string goal_iteration_goal_id;
	std::string goal_iteration_turn_kind;
	int goal_iteration_repair_attempts = 0;
	bool uam_control_enabled = false;
	bool uam_control_explicitly_disabled = false;
	std::string command_safety_tier = "off";
	// Enablement and the selected OS target are intentionally runtime-only.
	// Only the backend preference is persisted with the chat.
	/// <summary>Launch-only policy snapshot; global consent is persisted in AppSettings.</summary>
	bool computer_use_globally_enabled = true;
	/// <summary>Launch-only: the launched agent has command limits, so provider settings that run commands without
	/// asking UAM are left out and Computer Use is not attached. Never persisted.</summary>
	bool launch_command_ceiling = false;
	/// <summary>Launch-only: the provider's last model list offers this chat's saved reasoning level for its model. Never persisted.</summary>
	bool launch_effort_advertised = false;
	bool computer_use_enabled = false;
	std::string computer_use_backend = "auto";
	std::string computer_use_target_kind = "window";
	std::string computer_use_target_id;
	std::string computer_use_target_process_id;
	std::string computer_use_target_title;
	std::string computer_use_target_input_mode;
	std::string model_id;
	std::string reviewer_model_id;
	std::string reasoning_effort;
	/// Provider options the user chose for this chat (option id to value), such as OpenCode's effort. Sent when the session does not already use them.
	ProviderOptionChoices provider_option_choices;
	std::string service_tier;
	bool service_tier_explicit = false;
	std::string extra_flags;
	bool memory_enabled = true;
	int memory_last_processed_message_count = 0;
	std::string memory_last_processed_at;
	std::vector<Goal> goals;
	std::string active_goal_id;
	std::vector<UamControlAuditRecord> uam_control_audit;
	std::string memory_level = "default";
	bool small_model_mode = false;
};
// Checked here so every build finds it: on Windows a std::map, set, list, deque or unordered container may throw when moved.
static_assert(std::is_nothrow_swappable_v<ChatSession>);

struct MemoryWorkerBinding
{
	std::string worker_provider_id;
	std::string worker_model_id;
	bool operator==(const MemoryWorkerBinding&) const = default;
};

struct EditorFileAssociation
{
	std::string id;
	std::string name;
	std::vector<std::string> extensions;
	std::string editor_preset_id;
	bool operator==(const EditorFileAssociation&) const = default;
};

struct ProviderChatDefaults
{
	std::string model_id;
	std::string approval_mode = "default";
	std::string command_safety_tier = "off";
	bool memory_enabled = true;
	std::string reasoning_effort;
	std::string service_tier;
	std::string memory_level = "strict";
	bool small_model_mode = false;
	std::string reviewer_model_id;
	std::string feature_preference = "uam";
	std::vector<std::string> hidden_model_ids;
	std::vector<std::string> hidden_provider_ids;
	bool operator==(const ProviderChatDefaults&) const = default;
};

/// <summary>
/// User-defined chat folder metadata.
/// </summary>
struct ChatFolder
{
	std::string id;
	std::string title;
	std::string directory;
	bool collapsed = false;
	std::string execution_host_id;
	CustomIcon custom_icon;
	// Transient worker probe; never persisted with workspace metadata.
	std::string availability_directory;
	std::string availability_host_id;
	bool directory_missing = false;
	/// Detected project icon data URL from the same worker probe; null when none. Shared, because the folder list is copied for
	/// each 2 s scan and compared on each state push.
	std::shared_ptr<const std::string> project_icon;
	bool operator==(const ChatFolder&) const = default;
};

struct ResourceReference
{
	std::string id;
	std::string type;
	std::string target;
	std::string label;
	CustomIcon custom_icon;
	bool operator==(const ResourceReference&) const = default;
};

struct ResourceCollection
{
	std::string id;
	std::string name;
	bool collapsed = false;
	std::vector<ResourceReference> references;
	CustomIcon custom_icon;
	/// Empty for a top-level collection; otherwise the containing collection's id. Last so positional initializers stay valid.
	std::string parent_id;
	bool operator==(const ResourceCollection&) const = default;
};

struct ShellAction
{
	std::string id;
	std::string label;
	std::string skill_path;
	std::string provider_id;
	std::string model_id;
	std::vector<std::string> group_path;
	bool accepts_files = true;
	bool accepts_folders = true;
	bool enabled = true;
	bool open_workspace = false;
	/// Set only for a saved entry that failed validation on load: a one-line reason. The entry stays disabled, read-only and in
	/// its place, and is written back from `preserved_json` (its saved form) until the user deletes it.
	std::string invalid_reason;
	std::string preserved_json;
	bool operator==(const ShellAction&) const = default;
};

struct McpSecretReference
{
	std::string name;
	std::string environment_variable;
	std::string value; // Literal value stored in settings; used when environment_variable is empty.
	bool operator==(const McpSecretReference&) const = default;
};

struct McpServerConfiguration
{
	std::string id;
	std::string execution_host_id;
	std::string name;
	std::string workspace_directory;
	std::string transport = "stdio";
	std::string command;
	std::vector<std::string> args;
	std::string url;
	std::vector<McpSecretReference> environment;
	std::vector<McpSecretReference> headers;
	bool enabled = true;
	bool operator==(const McpServerConfiguration&) const = default;
};

struct ExecutionRoutingProviderConfirmation
{
	std::string provider_id;
	std::string connection_identity;
	std::string provider_configuration_identity;
	bool operator==(const ExecutionRoutingProviderConfirmation&) const = default;
};

struct ExecutionRoutingWorkspaceMapping
{
	std::string source_folder_id;
	std::string source_directory;
	std::string destination_folder_id;
	bool operator==(const ExecutionRoutingWorkspaceMapping&) const = default;
};

struct ExecutionRoutingHostPolicy
{
	std::string host_id;
	bool enabled = false;
	std::size_t max_active_turns = 0;
	std::vector<ExecutionRoutingProviderConfirmation> provider_confirmations;
	std::vector<ExecutionRoutingWorkspaceMapping> workspace_mappings;
	bool operator==(const ExecutionRoutingHostPolicy&) const = default;
};

struct ExecutionRoutingSettings
{
	bool enabled = false;
	std::vector<ExecutionRoutingHostPolicy> hosts;
	bool operator==(const ExecutionRoutingSettings&) const = default;
};

struct ExecutionHost
{
	std::string id = "local";
	std::string label = "This computer";
	std::string transport = "local";
	std::string ssh_alias;
	std::string runner_status = "ready";
	std::string runner_version;
	std::string platform;
	std::string architecture;
	std::string last_seen_at;
	std::string runner_directory;
	int runner_protocol_version = 0;
	std::string instruction_file;
	bool startup_enabled = false;
	std::string startup_status = "disabled";
	CustomIcon custom_icon;
	bool cli_updates_as_admin = false;
	/// Absent uses the legacy remote file; an empty value explicitly disables host instructions.
	std::optional<std::string> instruction_text;
	std::optional<std::string> runner_startup_applied;
	std::string runner_startup_error;
	/// Durable installation authority fence; a health handshake cannot clear it.
	bool runner_install_unresolved = false;
	std::string runner_install_nonce;
	std::string runner_install_identity;
	/// SHA-256 of the helper this computer verified and published at installation; empty is unknown.
	std::string runner_sha256;
	/// Display only: the local build label (X.Y.Z-alpha-Q) of the app that installed the helper; empty for release builds or older records.
	/// Never part of SameConnection, paths, sockets or compatibility checks.
	std::string runner_build_label;
	bool operator==(const ExecutionHost&) const = default;
};

struct ComputerUseApplicationRule
{
	std::string identity_kind;
	std::string identity;
	bool operator==(const ComputerUseApplicationRule&) const = default;
};

/// <summary>A provider and host's override of a shared resource default.</summary>
struct ProviderMcpOverride
{
	std::string provider_id;
	std::string execution_host_id;
	std::string server_id;
	bool enabled = true;
	bool is_preference = false;
	bool operator==(const ProviderMcpOverride&) const = default;
};

/// <summary>Resources UAM installs privately for configured provider launches.</summary>
struct CentralProviderConfiguration
{
	bool enabled = false;
	std::string instructions;
	std::vector<std::string> instruction_files;
	std::vector<std::string> skill_directories;
	std::string default_agent_id = "build";
	bool uam_control_enabled = true;
	std::vector<ProviderMcpOverride> mcp_overrides;
	std::vector<std::string> default_skills;
	std::vector<std::string> default_agents;
	bool operator==(const CentralProviderConfiguration&) const = default;
};

/// <summary>A provider's independent runtime availability on one configured execution host.</summary>
struct ProviderAvailabilityOverride
{
	std::string provider_id;
	std::string execution_host_id;
	bool enabled = true;
	bool operator==(const ProviderAvailabilityOverride&) const = default;
};

enum class GitPortMethod { Patch, Merge, Squash };

struct HostScopedSettings
{
	std::optional<std::string> default_new_chat_provider_id;
	std::map<std::string, ProviderChatDefaults> provider_chat_defaults;
	std::optional<std::vector<McpServerConfiguration>> mcp_servers;
	bool operator==(const HostScopedSettings&) const = default;
};

struct ComputePoolMember
{
	std::string provider_id;
	std::string model_id; // Empty covers every model of the provider.
	bool operator==(const ComputePoolMember&) const = default;
};

struct ComputePool
{
	std::string id;
	std::string name;
	int limit = 1;
	std::vector<ComputePoolMember> members;
	bool operator==(const ComputePool&) const = default;
};

/// <summary>Per-computer admission limits; see docs/settings/compute-pools.md#host-limits.</summary>
struct HostAdmissionSettings
{
	/// User turns and agents running at once on this computer; 0 uses the processor count minus two.
	int local_slot_limit = 0;
	/// The same limit for a remote computer that has no routing slot count of its own.
	int remote_slot_limit = 8;
	/// Background processes (model discovery, memory workers, history import, checks) at once per computer.
	int background_budget = 2;
	int soft_cpu_percent = 70;
	int soft_free_memory_percent = 15;
	int hard_cpu_percent = 90;
	int hard_cpu_seconds = 10;
	int hard_free_memory_percent = 10;
	bool operator==(const HostAdmissionSettings&) const = default;
};

/// <summary>Where one SVN repository keeps its main line, branches and tags, as repository-relative folders.</summary>
struct SvnRepositoryLayout
{
	/// Repository root URL or repository UUID.
	std::string repository;
	std::string trunk = "trunk";
	std::string branches = "branches";
	std::string tags = "tags";

	bool operator==(const SvnRepositoryLayout&) const = default;
};

/// <summary>Which system UAM follows for one SVN working copy that also has Git files: `git` or `svn`.</summary>
struct VcsWorkspaceChoice
{
	/// The computer the folder is on: `local` or an SSH host's id.
	std::string execution_host_id;
	std::string directory;
	std::string vcs_type;

	bool operator==(const VcsWorkspaceChoice&) const = default;
};

struct AppSettings
{
	std::string voice_input_mode = "system";
	std::string voice_input_server_base_url = "https://api.openai.com";
	std::string voice_input_server_endpoint = "/v1/audio/transcriptions";
	std::string voice_input_server_model = "whisper-1";
	std::string voice_input_api_key_env = "OPENAI_API_KEY";

	bool computer_use_globally_enabled = true;
	bool computer_use_allowlist_enabled = false;
	std::vector<ComputerUseApplicationRule> computer_use_allowed_applications;
	std::string active_provider_id = provider_build_config::FirstEnabledProviderId();
	std::string provider_extra_flags;
	int cli_idle_timeout_seconds = 600;
	int active_turn_inactivity_timeout_seconds = 1800;
	int tool_call_timeout_seconds = 7200; // Limit for one open tool call that declares no timeout of its own.
	int stream_loop_repeat_limit = 20; // 0 turns stream loop stops off; see stream_watch.h.
	std::string ui_theme = "focus";
	bool show_provider_icons_in_sidebar = true;
	bool show_worktree_path_in_sidebar = true;
	// Manual sidebar order of Pinned and Active chat ids; empty keeps the default (most recent first).
	std::vector<std::string> sidebar_pinned_chat_order;
	std::vector<std::string> sidebar_active_chat_order;
	bool steer_active_turn_on_send = false;
	bool git_enabled = true;
	bool git_auto_worktree = true;
	bool git_snapshot_svn = true;
	bool git_snapshot_plain_folders = true;
	/// Whether Roll back turn starts with undoing the commits made during the turn selected.
	bool git_rollback_undo_commits = true;
	bool git_pull_before_chat = false;
	GitPortMethod git_port_method = GitPortMethod::Patch;
	std::string git_default_base_branch;
	bool worktree_cleanup_enabled = true;
	int worktree_retention_days = 14;
	int backup_log_retention_days = 14;
	int http_cache_clear_interval_days = 0;
	bool svn_enabled = true;
	bool svn_update_before_chat = false;
	/// Repositories that do not use `trunk`/`branches`/`tags`; display only, never used to choose an action's target.
	std::vector<SvnRepositoryLayout> svn_repository_layouts;
	/// Absolute local workspace directories that use SVN through Git (#521); a chat in one works in a mirror worktree.
	std::vector<std::string> svn_git_mirror_workspaces;
	/// Git or SVN for each working copy that has both kinds of files; see vcs_workspace_choices.h.
	std::vector<VcsWorkspaceChoice> vcs_workspace_choices;
	bool confirm_delete_chat = true;
	bool confirm_delete_folder = true;
	bool remember_last_chat = true;
	std::string last_selected_chat_id;
	float ui_scale_multiplier = 1.0f;
	float sidebar_width = 280.0f;
	int window_width = 1440;
	int window_height = 860;
	bool window_maximized = false;
	bool memory_enabled_default = true;
	int memory_idle_delay_seconds = 60;
	int memory_recall_budget_bytes = 2048;
	int goal_max_loop_iterations = 200;
	int goal_token_budget = 0;
	int acp_setup_inactivity_timeout_seconds = 600;
	int acp_turn_output_limit_mib = 1024;
	/// <summary>True from a first run (no settings file yet) until the getting started guide is closed.</summary>
	bool getting_started_pending = false;
	bool update_checks_enabled = true;
	bool automatic_provider_updates = false;
	std::string update_last_checked_at;
	std::map<std::string, std::string> dismissed_update_versions;
	std::map<std::string, MemoryWorkerBinding> memory_worker_bindings;
	std::string permission_reviewer_provider_id;
	/// <summary>Settings key to {saved id of a provider this build excludes, included fallback used instead}. Saving writes the
	/// saved id back while the fallback is still selected, so a build that includes the provider finds the choice again.</summary>
	std::map<std::string, std::pair<std::string, std::string>> excluded_provider_selections;
	std::string permission_reviewer_model_id;
	/// <summary>User allow/ask/deny rules checked before AI review. Empty in a default-constructed value; a settings
	/// file without the key seeds uam::command_rules::DefaultRules() on load.</summary>
	std::vector<uam::command_rules::Rule> permission_command_rules;
	/// <summary>Whether AI Review asks the reviewer model about requests no rule decides; off leaves them for the user.</summary>
	bool permission_ai_review_enabled = true;
	/// <summary>Whether AI Review may judge reads outside the workspace; an agent's own outsideReads choice wins.</summary>
	bool permission_ai_review_outside_reads = false;
	/// <summary>Hidden advanced override, settings key only (permission_remote_commits_without_approval=1): lets pushes,
	/// merges and other remote commits follow the chat's permission level. Off by default, so they ask below YOLO.</summary>
	bool permission_remote_commits_without_approval = false;
	std::string default_new_chat_provider_id = provider_build_config::FirstEnabledProviderId();
	std::map<std::string, ProviderChatDefaults> provider_chat_defaults;
	std::map<std::string, HostScopedSettings> host_scoped_settings;
	std::vector<ProviderAvailabilityOverride> provider_availability;
	std::string markdown_store_directory;
	std::string default_editor_preset_id = "vscode";
	std::string file_explorer_application;
	std::string windows_powershell = "auto";
	int editor_default_groups_version = 0;
	std::vector<EditorFileAssociation> editor_file_associations;
	CentralProviderConfiguration central_provider_configuration;
	std::vector<McpServerConfiguration> mcp_servers;
	std::vector<ExecutionHost> execution_hosts;
	std::vector<ComputePool> compute_pools; // Empty leaves prompt delivery unlimited.
	HostAdmissionSettings host_admission;
	ExecutionRoutingSettings execution_routing;
	std::vector<std::string> favorite_uam_agent_ids;
	/// <summary>Native sessions whose title (the first user message for most providers) starts with one of these, ignoring case, are never offered for import.</summary>
	std::vector<std::string> native_import_excluded_title_prefixes;
	/// <summary>Native sessions whose workspace is one of these folders, or inside one, are never offered for import.</summary>
	std::vector<std::string> native_import_excluded_directories;
	/// <summary>Startup import leaves out native sessions with no recorded activity in this many days (0 = no limit); explicit discovery still lists them.</summary>
	int native_import_startup_max_age_days = 30;
	std::string uam_agent_cycle_shortcut = "shift+tab";
	std::string memory_level_default = "strict";
	bool operator==(const AppSettings&) const = default;
};

/// <summary>
/// In-flight provider command state used by async polling.
/// </summary>
struct ProcessExecutionResult
{
	bool ok = false;
	bool timed_out = false;
	bool canceled = false;
	bool output_truncated = false;
	int exit_code = -1;
	std::string output;
	std::string error;
	// Bounded stderr tail of a structured-stdout worker or a command run for parsing; never logged without a caller-owned filter.
	std::string diagnostic_tail;
};

struct AsyncProcessTaskState
{
	std::atomic<bool> completed{false};
	ProcessExecutionResult result;
	std::optional<bool> remote_helper_connected;
	std::chrono::steady_clock::time_point launch_time;
	std::string provider_id;
	int64_t estimated_input_tokens = 0;
};

/// <summary>
/// Converts a message role enum into persisted text.
/// </summary>
std::string RoleToString(MessageRole role);
/// <summary>
/// Parses persisted message role text into an enum value.
/// </summary>
MessageRole RoleFromString(std::string_view value);
/// <summary>
/// Converts goal status enum into persisted text.
/// </summary>
std::string GoalStatusToString(GoalStatus status);
/// <summary>
/// Parses persisted goal status text into an enum value.
/// </summary>
GoalStatus GoalStatusFromString(std::string_view value);
