#pragma once

#include "common/state/app_state.h"
#include "common/config/approval_modes.h"
#include "common/config/settings_normalization.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/acp/acp_statuses.h"
#include "common/security/command_safety.h"

#include <algorithm>
#include <optional>

namespace uam
{
	/// Fences against the chat incarnation current when the stop is issued, so a still-owned
	/// runtime always settles; only a later replacement chat or runtime is refused.
	inline std::optional<AcpStopProjectionOwner> CaptureAcpStopProjectionOwner(const AcpSessionState& session, const ChatSession* chat)
	{
		if (!session.shutdown_chat_incarnation) return {};
		return AcpStopProjectionOwner{session.shutdown_data_root, chat ? chat->metadata_incarnation : session.shutdown_chat_incarnation,
		    session.permission_review_incarnation, &session};
	}

	inline bool AcpStopProjectionStillOwned(const AppState& app, const AcpSessionState* session, const ChatSession* chat,
	    const std::optional<AcpStopProjectionOwner>& owner)
	{
		return !owner || (session && chat && owner->runtime == session && owner->data_root == app.data_root &&
		    owner->chat_incarnation == chat->metadata_incarnation && owner->runtime_incarnation == session->permission_review_incarnation);
	}

	/// <summary>Native Claude auto realizes UAM automatic mode without restarting each prepared turn.</summary>
	inline bool AcpSessionMatchesPermissionMode(const AcpSessionState& session, std::string_view desired_mode, std::string_view safety_tier)
	{
		return session.current_mode_id == desired_mode ||
		    (session.provider_id == provider_ids::kClaudeCli && session.current_mode_id == approval_modes::kProviderAutoApprovalMode &&
		     desired_mode == approval_modes::kDefaultApprovalMode && command_safety::ParseTier(safety_tier) == command_safety::Tier::AiReview);
	}

	enum class AcpTurnInactivityRecoveryAction
	{
		None,
		Cancel,
		Stop,
	};

/// <summary>The next newline in the unread provider output, skipping bytes an earlier search already covered.</summary>
inline std::size_t FindBufferedAcpNewline(const AcpSessionState& session, std::size_t from = 0)
{
	return session.stdout_buffer.find('\n', std::max(from, session.stdout_searched_bytes));
}

/// The chat's own setting that a provider option repeats.
enum class AcpChatSetting
{
	None,
	Model,
	Mode,
};

/// A chat already stores its model and mode, so an option for either is never saved or sent as a provider option: the
/// two would keep replacing each other. Only the first model option is the chat's model.
inline AcpChatSetting ChatSettingOfConfigOption(const std::vector<AcpConfigOptionState>& options, std::string_view id)
{
	const auto model = std::ranges::find_if(options, [](const AcpConfigOptionState& option) { return option.category == "model" || option.id == "model"; });
	if (model != options.end() ? model->id == id : id == "model") return AcpChatSetting::Model;
	if (id == "mode" || std::ranges::any_of(options, [&](const AcpConfigOptionState& option) { return option.id == id && option.category == "mode"; })) return AcpChatSetting::Mode;
	return AcpChatSetting::None;
}

inline bool AcpSessionIsWaitingForInput(const AcpSessionState& session)
{
	return session.waiting_for_permission || session.waiting_for_user_input;
}

/// The latest time until which an open tool call keeps a quiet turn alive, and whether that call declared no timeout.
struct AcpOpenToolCallDeadline
{
	double time_s = 0.0;
	bool undeclared = false;
};

/// A tool call that declares its own timeout is not counted as inactive until that has passed, and the normal timer
/// then counts from there; one that declares none gets the tool-call limit from its start. Several open calls use the
/// latest deadline. Every deadline is finite, so a hung command still stops.
inline AcpOpenToolCallDeadline AcpOpenToolCallDeadlineFor(const AcpSessionState& session, double timeout_seconds, double tool_call_limit_seconds)
{
	AcpOpenToolCallDeadline latest;
	if (tool_call_limit_seconds <= 0.0) return latest;
	for (const AcpToolCallState& tool : session.tool_calls)
	{
		if (tool.stream_watch_started_s <= 0.0 || !acp_statuses::IsActiveStatus(tool.status)) continue;
		const bool undeclared = tool.declared_timeout_s <= 0.0;
		const double time_s = tool.stream_watch_started_s +
		    (undeclared ? tool_call_limit_seconds : std::min(tool.declared_timeout_s, static_cast<double>(settings::kMaxActiveTurnInactivityTimeoutSeconds)) + timeout_seconds);
		if (time_s > latest.time_s) latest = {time_s, undeclared};
	}
	return latest;
}

/// tool_call_limit_seconds 0 ignores open tool calls.
inline AcpTurnInactivityRecoveryAction AcpTurnInactivityRecovery(const AcpSessionState& session, double now_seconds, double timeout_seconds, double cancel_grace_seconds = 5.0, double tool_call_limit_seconds = 0.0)
{
	if (session.inactivity_timeout_pending)
	{
		return session.cancel_requested_time_s > 0.0 && now_seconds - session.cancel_requested_time_s >= cancel_grace_seconds ? AcpTurnInactivityRecoveryAction::Stop : AcpTurnInactivityRecoveryAction::None;
	}
	if (!session.running || !session.processing || session.cancel_requested || AcpSessionIsWaitingForInput(session) || !session.queued_prompt.empty())
	{
		return AcpTurnInactivityRecoveryAction::None;
	}
	const double latest_activity = std::max(session.turn_started_time_s, session.last_runtime_activity_time_s);
	if (latest_activity <= 0.0 || now_seconds - latest_activity < timeout_seconds) return AcpTurnInactivityRecoveryAction::None;
	return now_seconds >= AcpOpenToolCallDeadlineFor(session, timeout_seconds, tool_call_limit_seconds).time_s ? AcpTurnInactivityRecoveryAction::Cancel : AcpTurnInactivityRecoveryAction::None;
}

/// Forgets the child work of a provider process that is confirmed gone, so nothing keeps waiting for it.
inline void ClearExitedProcessChildren(AcpSessionState& session)
{
	session.codex_known_child_thread_ids.clear();
	session.codex_live_background_thread_ids.clear();
	if (session.copilot_native_state.is_object()) session.copilot_native_state.erase("liveAgents");
}

inline bool AcpSessionHasActiveTurn(const AcpSessionState& session)
{
	return session.processing ||
	       AcpSessionIsWaitingForInput(session) ||
	       !session.queued_prompt.empty() ||
	       !session.queued_user_prompts.empty() ||
	       session.prompt_request_id != 0;
}

/// A native reset waiting on the previous helper's confirmed stop: that helper must never receive input or project output.
inline bool ChatIsRetiringRemoteHelper(const ChatSession& chat)
{
	return chat.native_session_reset_pending && chat.remote_stop_cleanup_pending;
}

inline bool AcpSessionHasCancelableWork(const AcpSessionState& session)
{
	return AcpSessionHasActiveTurn(session) || session.cancel_request_id != 0;
}

inline bool AcpSessionHasPendingCancel(const AcpSessionState& session)
{
	return session.cancel_requested || session.cancel_request_id != 0;
}

inline bool AcpSessionHasPendingRuntimeRequest(const AcpSessionState& session)
{
	return session.initialize_request_id != 0 || session.session_setup_request_id != 0 || session.startup_model_request_id != 0 || session.reasoning_change_request_id != 0 || session.config_option_change_request_id != 0 || session.mode_change_request_id != 0 || session.model_change_request_id != 0 || session.awaiting_model_config_options || session.prompt_request_id != 0 || session.cancel_request_id != 0;
}

inline bool AcpSessionHasDeferredUserQueueOnly(const AcpSessionState& session)
{
	return !session.running &&
	       session.reconnect_pending &&
	       !session.queued_user_prompts.empty() &&
	       !session.processing &&
	       session.queued_prompt.empty() &&
	       !AcpSessionIsWaitingForInput(session) &&
	       !AcpSessionHasPendingRuntimeRequest(session);
}

inline bool AcpSessionHasBlockingRuntimeWork(const AcpSessionState& session)
{
	return session.pending_compaction != nullptr || AcpSessionHasActiveTurn(session) || session.claude_self_started_turn || AcpSessionHasPendingRuntimeRequest(session) ||
	    ProviderRuntimeRegistry::ResolveById(session.provider_id).AcpBackgroundTaskCount(session) > 0;
}

/// <summary>
/// Whether a finished managed child's retained session holds no work of its own. Unlike the idle-shutdown rule it accepts a
/// session that belongs to an agent run and one that has already stopped: the child keeps both after its run ends. The
/// caller checks the chat's saved claims and any process stop still in progress.
/// </summary>
inline bool AcpSessionHasNoLiveWork(const AcpSessionState& session)
{
	if (session.model_discovery_only || session.reconnect_pending || session.recovering_remote_turn || session.recovering_remote_process ||
	    session.local_stop_pending || session.remote_stop_pending || session.remote_stop_unconfirmed || session.restart_marker_save_pending ||
	    session.managed_cancellation_pending || AcpSessionHasActiveTurn(session) || AcpSessionHasPendingCancel(session) || session.claude_self_started_turn ||
	    session.queue_held || session.queued_rollback_save_pending || session.pending_prompt_delivery || session.pending_agent_input ||
	    session.pending_local_launch || session.pending_local_session_receipt || session.pending_queued_history || session.worktree_launch_pending ||
	    session.managed_parent_continuation || session.pending_compaction || session.manual_compaction_pending || session.context_compaction_in_progress ||
	    session.turn_checkpoint_preflight_pending || session.turn_checkpoint_commit_pending || session.goal_review_scheduled ||
	    !session.pending_steer_requests.empty() || !session.claude_live_background_task_ids.empty() || !session.codex_live_background_thread_ids.empty()) return false;
	// Provider requests and a provider's own agent list can outlive a stopped process, so they mean work only while one runs.
	return !session.running || (session.session_ready && session.lifecycle_state == "ready" && session.pending_request_methods.empty() && !AcpSessionHasBlockingRuntimeWork(session));
}

/// <summary>Only ready, unblocked structured sessions may enter the idle grace period.</summary>
inline bool AcpSessionCanIdleShutdown(const AcpSessionState& session, const ChatSession& chat)
{
	return session.running && session.session_ready && session.lifecycle_state == "ready" &&
	    !session.model_discovery_only && !session.reconnect_pending &&
	    !session.recovering_remote_turn && !session.recovering_remote_process &&
	    !session.local_stop_pending && !session.remote_stop_pending && !session.remote_stop_unconfirmed &&
	    session.managed_agent_run_id.empty() && !session.goal_review_scheduled &&
	    session.claude_live_background_task_ids.empty() &&
	    !AcpSessionHasBlockingRuntimeWork(session) &&
	    !chat.remote_turn_reconnect_pending && !chat.remote_restart_pending &&
	    !chat.remote_stop_cleanup_pending && chat.acp_queued_prompts.empty() &&
	    chat.remote_pending_requests.empty() && chat.remote_interaction_responses.empty() &&
	    chat.remote_prompt_delivery_id.empty();
}

inline std::optional<double> AcpIdleShutdownDeadlineSeconds(const AppState& app, const AcpSessionState& session, const ChatSession& chat)
{
	if (!AcpSessionCanIdleShutdown(session, chat) || session.idle_interaction_started_time_s <= 0.0) return std::nullopt;
	return session.idle_interaction_started_time_s + 60.0 + app.settings.cli_idle_timeout_seconds;
}

} // namespace uam
