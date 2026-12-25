#include "app/agent_run_scheduler.h"
#include "common/runtime/acp/acp_polling.h"
#include "common/secrets/secret_redactor.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/acp/acp_session_update_handler.h"

#include "app/chat_domain_service.h"
#include "app/goal_service.h"
#include "common/config/execution_host_config.h"
#include "common/platform/platform_services.h"
#include "common/config/settings_normalization.h"
#include "common/paths/workspace_root.h"
#include "common/runtime/acp/acp_protocol_methods.h"
#include "common/runtime/acp/acp_statuses.h"
#include "common/runtime/structured_framing.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/string_utils.h"
#include "remote/runner_proxy.h"

#include <utility>
#include <charconv>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <limits>
#include <sstream>
#include <string>

namespace uam::acp_detail
{
	namespace
	{
		using PollClock = std::chrono::steady_clock;
		constexpr auto kAcpStdoutTimePerPoll = std::chrono::milliseconds(4);
		constexpr auto kAcpStderrTimePerPoll = std::chrono::milliseconds(2);
		constexpr std::size_t kAcpStderrChunksPerPoll = 16;
		constexpr std::uint64_t kBytesPerMiB = 1024ull * 1024;
		constexpr double kFatalTransportReconnectDelaySeconds = 0.25;
		constexpr std::string_view kRemoteAttachedMethod = "uam/remoteAttached";
		// The proxy writes this line itself, so it is not part of the provider's output.
		constexpr std::string_view kRemoteAttachedLine = R"({"jsonrpc":"2.0","method":"uam/remoteAttached"})";

		void SettleRemoteMaintenance(AppState& app, AcpSessionState& session, ChatSession& chat)
		{
			if (!chat.remote_manual_compaction_pending || session.manual_compaction_pending || session.pending_compaction || session.recovering_remote_process)
				return;
			chat.remote_manual_compaction_pending = false;
			chat.remote_manual_compaction_boundary_json.clear();
			if (!session.processing)
			{
				session.recovering_remote_turn = false;
				chat.remote_turn_reconnect_pending = false;
			}
			// The same later output-cursor save must succeed before the runner is acknowledged.
			(void)SaveChatQuietly(app, chat);
		}

		void ReactivateConfirmedRemoteGoal(AppState& app, const ChatSession& chat)
		{
			if (chat.goal_iteration_goal_id.empty()) return;
			const std::string owner_chat_id = uam::strings::NonEmptyOrFallback(
			    chat.goal_owner_chat_id, chat.id);
			ChatSession* owner = ChatDomainService().FindChatById(app, owner_chat_id);
			if (owner == nullptr) return;

			Goal* matched = nullptr;
			for (Goal& goal : owner->goals)
			{
				if (goal.status != GoalStatus::Blocked ||
				    !goal.last_blocker.ends_with(" process exited during an active turn."))
					continue;
				if (goal.id != chat.goal_iteration_goal_id)
					continue;
				if (matched != nullptr) return;
				matched = &goal;
			}
			if (matched != nullptr && GoalService::SetActiveGoal(app, owner_chat_id, matched->id))
			{
				SaveChatQuietly(app, *owner);
			}
		}

		/// <summary>Preserves failure text even when it aliases fields cleared during recovery.</summary>
		void InvalidateAcpTransportImpl(
		    AppState& app,
		    AcpSessionState& session,
		    ChatSession& chat,
		    std::string message,
		    bool recover_remote_disconnect = false,
		    bool hold_for_explicit_recovery = false)
		{
			// One rejected failure owns this transport until explicit Stop or owned replacement.
			if (!session.transport_ownership_error.empty())
				return;
			std::string ownership_error;
			if (session.running && !ValidateAcpRestartOwnership(app, session, chat, &ownership_error))
			{
				session.transport_ownership_error = std::move(ownership_error);
				session.last_error = std::move(message);
				session.lifecycle_state = kAcpLifecycleError;
				return;
			}
			if (hold_for_explicit_recovery)
			{
				session.queue_held = chat.acp_queue_held = true;
				session.reconnect_pending = false;
				session.reconnect_not_before_time_s = 0.0;
			}
			const bool remote_helper_owned =
			    chat.execution_host_id != uam::execution_hosts::kLocalHostId &&
			    (chat.remote_process_exists || chat.remote_turn_reconnect_pending);
			if (recover_remote_disconnect && remote_helper_owned)
			{
				const bool active_turn = uam::AcpSessionHasActiveTurn(session);
				if (session.running) QueueAcpProcessStop(app, session, session.chat_id);
				MarkAcpProcessExited(session, &chat, false, 0, active_turn);
				session.processing = active_turn;
				session.recovering_remote_turn = active_turn && chat.remote_turn_reconnect_pending;
				session.recovering_remote_process = true;
				session.reconnect_pending = true;
				session.reconnect_not_before_time_s =
				    GetAppTimeSeconds() + kFatalTransportReconnectDelaySeconds;
				session.last_error = message;
				session.lifecycle_state = kAcpLifecycleStarting;
				AppendAcpDiagnostic(session, "reconnect", "remote_transport_recovery_scheduled",
				                    "", "", false, 0, message);
				MarkAcpChatUnseenIfBackground(app, chat);
				SaveChatQuietly(app, chat);
				return;
			}
			// An undelivered turn waits for the fresh transport as the same turn: its own messages, attachments and,
			// for a goal review, the same private review.
			const AcpTurnSnapshot turn = CaptureAcpTurn(session);
			// A sub-agent is never started again, so its turn ends here.
			const bool restore_turn = turn.undelivered && session.managed_agent_run_id.empty();
			const bool model_discovery_only = session.model_discovery_only;
			std::deque<AcpQueuedUserPromptState> queued_prompts = std::move(session.queued_user_prompts);
			(void)FinalizeActiveAcpToolCallsAsFailed(chat, session);
			FailAcpTurnOrSession(session, &chat, message);
			bool restart_safe = true;
			if (session.running)
			{
				restart_safe = StopAcpProcessForRestart(app, session, chat);
			}
			if (session.restart_marker_save_pending)
			{
				session.queued_user_prompts = std::move(queued_prompts);
				if (restore_turn) RestoreAcpTurn(session, chat, turn);
				session.last_error = message;
				session.lifecycle_state = kAcpLifecycleError;
				MarkAcpChatUnseenIfBackground(app, chat);
				return;
			}
			session.running = false;
			ResetAcpRuntimeState(app, session, chat);
			if (model_discovery_only)
			{
				session.model_discovery_only = false;
				session.session_id.clear();
				session.codex_thread_id.clear();
				if (app.provider_model_catalog != nullptr)
				{
					app.provider_model_catalog->RememberRefreshFailure(session.provider_id,
					    message, uam::paths::PortablePathString(uam::paths::ResolveWorkspaceRootPath(app, chat)), chat.execution_host_id, session.model_catalog_scope_key);
				}
			}
			session.queued_user_prompts = std::move(queued_prompts);
			if (restore_turn) RestoreAcpTurn(session, chat, turn);
			session.last_error = message;
			session.lifecycle_state = kAcpLifecycleError;
			if (!hold_for_explicit_recovery && (turn.undelivered || !session.queued_user_prompts.empty()) && session.managed_agent_run_id.empty() &&
			    restart_safe)
			{
				if (model_discovery_only)
				{
					// The waiting message has not had its own start yet.
					session.reconnect_pending = true;
					session.reconnect_not_before_time_s = GetAppTimeSeconds() + kFatalTransportReconnectDelaySeconds;
				}
				else
				{
					RecordAcpStartupFailure(app, session, chat, message);
					if (!session.reconnect_pending) return;
				}
				AppendAcpDiagnostic(session, "reconnect", "scheduled_after_transport_failure", "", "", false, 0,
				                    "Queued prompts will resume on a fresh structured transport.");
			}
			MarkAcpChatUnseenIfBackground(app, chat);
			SaveChatQuietly(app, chat, hold_for_explicit_recovery ? AcpChatSavePurpose::PreserveQueuedIntent : AcpChatSavePurpose::SettleFailedDirect);
		}

		bool StopForAcpOutputSafety(
		    AppState& app,
		    AcpSessionState& session,
		    ChatSession& chat,
		    const std::string& reason,
		    const std::string& message)
		{
			if (!session.transport_ownership_error.empty())
				return false;
			AppendAcpDiagnostic(session, "read", reason, "", "", false, 0, message);
			InvalidateAcpTransport(app, session, chat, message);
			return true;
		}

		bool TurnOutputFlooded(AcpSessionState& session, std::uint64_t bytes)
		{
			const std::int64_t now_second = std::chrono::duration_cast<std::chrono::seconds>(
			    PollClock::now().time_since_epoch()).count();
			if (session.turn_output_latest_second < 0 || now_second < session.turn_output_latest_second ||
			    now_second - session.turn_output_latest_second >=
			        static_cast<std::int64_t>(session.turn_output_bytes_per_second.size()))
			{
				session.turn_output_bytes_per_second.fill(0);
			}
			else
			{
				for (std::int64_t second = session.turn_output_latest_second + 1;
				     second <= now_second; ++second)
				{
					session.turn_output_bytes_per_second[static_cast<std::size_t>(second) %
					                                     session.turn_output_bytes_per_second.size()] = 0;
				}
			}
			session.turn_output_latest_second = now_second;
			session.turn_output_bytes_per_second[static_cast<std::size_t>(now_second) %
			                                     session.turn_output_bytes_per_second.size()] += bytes;

			std::uint64_t total = 0;
			for (const std::uint64_t bucket : session.turn_output_bytes_per_second)
			{
				total += bucket;
			}
			return total > kAcpOutputFloodBytesPerMinute;
		}

		struct BufferedStdoutResult
		{
			bool changed = false;
			std::size_t lines = 0;
		};

		struct RemoteOutputMarker
		{
			std::string ack_line;
			std::uintmax_t stdout_cursor = 0;
			std::uintmax_t stderr_cursor = 0;
		};

		std::optional<RemoteOutputMarker> ParseRemoteOutputMarker(
		    const AcpSessionState& session, std::string_view line)
		{
			if (session.remote_output_delivery_token.empty()) return std::nullopt;
			const std::string expected = std::string(uam::remote::kRemoteOutputMarkerPrefix) +
			                             session.remote_output_delivery_token + " ";
			if (!line.starts_with(expected)) return std::nullopt;
			line.remove_prefix(expected.size());
			const std::size_t separator = line.find(' ');
			if (separator == std::string_view::npos) return std::nullopt;
			std::uintmax_t stdout_cursor = 0;
			std::uintmax_t stderr_cursor = 0;
			const auto stdout_result = std::from_chars(
			    line.data(), line.data() + separator, stdout_cursor);
			const auto stderr_result = std::from_chars(
			    line.data() + separator + 1, line.data() + line.size(), stderr_cursor);
			if (stdout_result.ec != std::errc{} ||
			    stdout_result.ptr != line.data() + separator ||
			    stderr_result.ec != std::errc{} ||
			    stderr_result.ptr != line.data() + line.size())
				return std::nullopt;
			return RemoteOutputMarker{
			    .ack_line = std::string(uam::remote::kRemoteOutputAckPrefix) +
			                session.remote_output_delivery_token + " " +
			                std::to_string(stdout_cursor) + " " +
			                std::to_string(stderr_cursor) + "\n",
			    .stdout_cursor = stdout_cursor,
			    .stderr_cursor = stderr_cursor,
			};
		}

		std::optional<int> ParseRemoteSourceExit(
		    const AcpSessionState& session, std::string_view line)
		{
			if (session.remote_output_delivery_token.empty()) return std::nullopt;
			const std::string expected = std::string(uam::remote::kRemoteSourceExitPrefix) +
			                             session.remote_output_delivery_token + " ";
			if (!line.starts_with(expected)) return std::nullopt;
			line.remove_prefix(expected.size());
			int exit_code = -1;
			const auto parsed = std::from_chars(line.data(), line.data() + line.size(), exit_code);
			if (parsed.ec != std::errc{} || parsed.ptr != line.data() + line.size())
				return std::nullopt;
			return exit_code;
		}

		std::optional<std::string> ParseRemoteInputReceipt(
		    const AcpSessionState& session, std::string_view line)
		{
			if (session.remote_output_delivery_token.empty()) return std::nullopt;
			const std::string expected =
			    std::string(uam::remote::kRemoteInputReceiptPrefix) +
			    session.remote_output_delivery_token + " ";
			if (!line.starts_with(expected)) return std::nullopt;
			line.remove_prefix(expected.size());
			if (line.empty() || line.find(' ') != std::string_view::npos || line.size() > 256)
				return std::nullopt;
			return std::string(line);
		}

		/// <summary>Counts handled provider output. Outside a turn its position is kept on the chat at once: if the connection
		/// drops before the marker is acknowledged, the helper must not send a finished answer again into the next turn.</summary>
		void RecordRemoteOutputPosition(AcpSessionState& session, ChatSession& chat, std::size_t bytes)
		{
			if (session.remote_output_delivery_token.empty() || !chat.remote_process_exists) return;
			session.remote_consumed_stdout_cursor += bytes;
			// A waiting request is still replayed on purpose, and an unfinished turn is replayed up to its saved position.
			if (session.processing || session.prompt_request_id != 0 || uam::AcpSessionIsWaitingForInput(session) ||
			    session.claude_self_started_turn || session.remote_source_exit_reported) return;
			chat.remote_delivered_stdout_cursor = std::max(chat.remote_delivered_stdout_cursor, session.remote_consumed_stdout_cursor);
		}

		BufferedStdoutResult ProcessBufferedAcpStdout(
		    AppState& app,
		    AcpSessionState& session,
		    ChatSession& chat,
		    CefRefPtr<CefBrowser> browser,
		    std::size_t max_lines,
		    PollClock::time_point deadline)
		{
			BufferedStdoutResult result;
			std::size_t consumed = 0;
			// A line that ends the process stops this batch. Output drained after a stop starts with the process already
			// ended, so it keeps going to the line and time limits instead of handling one line per poll.
			const bool was_running = session.running;
			// The first line ignores the time budget: a pass that consumed nothing must mean no line can be consumed,
			// which remote-stop drains rely on to end instead of retrying it forever.
			while (session.transport_ownership_error.empty() && result.lines < max_lines && (result.lines == 0 || PollClock::now() < deadline))
			{
				if (session.protocol_kind == uam::provider_profile_constants::kProtocolCopilotSdk && consumed < session.stdout_buffer.size() && session.stdout_buffer[consumed] != '\x1e')
				{
					const std::string_view buffered(session.stdout_buffer.data() + consumed, session.stdout_buffer.size() - consumed);
					const auto frame = uam::structured_framing::Read(buffered, kMaxAcpStdoutLineBytes - 8196);
					if (frame.status == uam::structured_framing::Status::Incomplete)
						break;
					if (frame.status == uam::structured_framing::Status::Invalid)
					{
						session.stdout_buffer.clear();
						result.changed = StopForAcpOutputSafety(app, session, chat, "invalid_native_frame", "Copilot returned an invalid or oversized native protocol frame.");
						return result;
					}
					const std::string body(buffered.substr(frame.body_offset, frame.body_bytes));
					consumed += frame.consumed_bytes;
					++result.lines;
					result.changed = ProcessAcpLine(app, session, chat, body, browser) || result.changed;
					if (was_running && !session.running)
						break;
					if (body != kRemoteAttachedLine) RecordRemoteOutputPosition(session, chat, frame.consumed_bytes);
					continue;
				}
				const std::size_t newline_pos = FindBufferedAcpNewline(session, consumed);
				if (newline_pos == std::string::npos)
				{
					session.stdout_searched_bytes = session.stdout_buffer.size();
					break;
				}

				const std::string line = session.stdout_buffer.substr(consumed, newline_pos - consumed);
				consumed = newline_pos + 1;
				++result.lines;
				if (const std::optional<RemoteOutputMarker> marker =
				        ParseRemoteOutputMarker(session, line))
				{
					session.remote_consumed_stdout_cursor = marker->stdout_cursor;
					session.pending_remote_stdout_cursor = marker->stdout_cursor;
					session.pending_remote_stderr_cursor = marker->stderr_cursor;
					session.pending_remote_output_ack_line = marker->ack_line;
					result.changed = true;
					continue;
				}
				if (const std::optional<int> source_exit =
				        ParseRemoteSourceExit(session, line))
				{
					session.remote_source_exit_reported = true;
					session.remote_source_exit_code = *source_exit;
					// Persist the death and resolved wait in the same save as delivered output.
					chat.remote_source_exit_pending = true;
					chat.remote_source_exit_code = *source_exit;
					if (session.waiting_for_permission || session.waiting_for_user_input)
					{
						(void)FinalizeActiveAcpToolCallsAsFailed(chat, session);
						// Keep turn correlation until retained final output has been projected.
						session.last_error = std::string(RuntimeDisplayName(session)) +
						    " exited before the pending interaction could be answered.";
						ResetAcpPendingInteractionState(session);
					}
					session.pending_remote_source_exit_ack_line =
					    std::string(uam::remote::kRemoteSourceExitAckPrefix) +
					    session.remote_output_delivery_token + " " +
					    std::to_string(*source_exit) + "\n";
					result.changed = true;
					continue;
				}
				if (const std::optional<std::string> input_receipt =
				        ParseRemoteInputReceipt(session, line))
				{
					for (AcpRemotePendingRequestState& request : chat.remote_pending_requests)
					{
						if (request.delivery_id != *input_receipt) continue;
						// Provider correlation survives the helper's transport acknowledgment.
						std::string payload = std::move(request.payload);
						request.payload.clear();
						if (!SaveChatQuietly(app, chat)) request.payload = std::move(payload);
						break;
					}
					session.pending_remote_input_receipt_id = *input_receipt;
					result.changed = true;
					continue;
				}
				result.changed = ProcessAcpLine(app, session, chat, line, browser) || result.changed;
				if (was_running && !session.running)
				{
					break;
				}
				if (line != kRemoteAttachedLine) RecordRemoteOutputPosition(session, chat, line.size() + 1);
			}

			if (consumed != 0)
			{
				session.stdout_buffer.erase(0, consumed);
				session.stdout_searched_bytes = session.stdout_searched_bytes > consumed ? session.stdout_searched_bytes - consumed : 0;
			}
			return result;
		}
	} // namespace

	void InvalidateAcpTransport(
	    AppState& app,
	    AcpSessionState& session,
	    ChatSession& chat,
	    const std::string& message)
	{
		if ((AcpSessionHasActiveTurn(session) || AcpSessionHasPendingCancel(session)) &&
		    ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHoldUnconfirmedInput(app, session, chat, message)) return;
		InvalidateAcpTransportImpl(app, session, chat, message);
	}

	void RecoverDisconnectedRemoteAcpTransport(
	    AppState& app,
	    AcpSessionState& session,
	    ChatSession& chat,
	    const std::string& message)
	{
		if ((AcpSessionHasActiveTurn(session) || AcpSessionHasPendingCancel(session)) &&
		    ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHoldUnconfirmedInput(app, session, chat, message)) return;
		InvalidateAcpTransportImpl(app, session, chat, message, true);
	}

	void HoldAcpTransportForExplicitRecovery(AppState& app, AcpSessionState& session,
	    ChatSession& chat, const std::string& message)
	{
		InvalidateAcpTransportImpl(app, session, chat, message, false, true);
	}

	bool HoldAcpUnconfirmedCancellationIfTimedOut(AppState& app, AcpSessionState& session,
	    ChatSession& chat, double now_seconds)
	{
		return AcpSessionHasPendingCancel(session) && session.cancel_requested_time_s > 0.0 &&
		    now_seconds - session.cancel_requested_time_s >= kAcpCancelTimeoutSeconds &&
		    ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHoldUnconfirmedInput(app, session, chat,
		        "The provider did not confirm the cancellation in time.");
	}

std::size_t ProcessBufferedAcpStdoutForTests(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser, std::size_t max_lines)
{
	return ProcessBufferedAcpStdout(app, session, chat, browser, max_lines, PollClock::time_point::max()).lines;
}

bool AppendAcpStdoutChunk(AcpSessionState& session, std::string_view chunk)
{
	if (chunk.size() > kMaxAcpStdoutLineBytes || session.stdout_buffer.size() > kMaxAcpStdoutLineBytes - chunk.size())
	{
		session.stdout_buffer.clear();
		return false;
	}
	// The buffer was emptied since the last search, so nothing of the new content has been searched yet.
	if (session.stdout_searched_bytes > session.stdout_buffer.size()) session.stdout_searched_bytes = 0;
	session.stdout_buffer.append(chunk);
	return true;
}

std::size_t ProcessBufferedAcpStdoutAfterStop(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser, std::size_t max_lines)
{
	return ProcessBufferedAcpStdout(app, session, chat, browser, max_lines, PollClock::now() + kAcpStdoutTimePerPoll).lines;
}

namespace
{
	/// A secret the provider echoed in pieces (streamed deltas) only becomes whole in the accumulated transcript,
	/// so the newest entries are scrubbed again after every line, before anything reads or saves them. Only the
	/// tail can complete a match: this line's bytes plus the longest pattern.
	struct SecretTranscriptScrub
	{
		AcpSessionState& session;
		ChatSession& chat;
		std::size_t line_bytes;
		~SecretTranscriptScrub()
		{
			if (!uam::secrets::Active()) return;
			const std::size_t window = line_bytes + uam::secrets::MaxPatternBytes();
			// Opening the lists would make the next push and the next token look at the whole turn again, so look first.
			bool found = false;
			VisitNewestText(std::as_const(session), std::as_const(chat), [&found, window](const std::string& text) { found = found || uam::secrets::TailHoldsSecret(text, window); });
			if (found) VisitNewestText(session, chat, [window](std::string& text) { (void)uam::secrets::ScrubTail(text, window); });
		}

		template <class Session, class Chat, class Visit>
		static void VisitNewestText(Session& session, Chat& chat, const Visit& visit)
		{
			// ponytail: the newest few entries are the only ones a delta can extend; older ones were scrubbed when newest.
			const auto newest = [](const auto& items, std::size_t count) { return items.size() > count ? items.size() - count : 0; };
			for (std::size_t index = newest(session.turn_events, 4); index < session.turn_events.size(); ++index)
			{
				auto& event = session.turn_events[index];
				visit(event.text);
				visit(event.title);
			}
			for (std::size_t index = newest(session.tool_calls, 8); index < session.tool_calls.size(); ++index)
			{
				auto& tool = session.tool_calls[index];
				visit(tool.title);
				visit(tool.content);
				visit(tool.args_json);
			}
			visit(session.pending_assistant_thoughts);
			for (std::size_t index = newest(chat.messages, 3); index < chat.messages.size(); ++index)
			{
				auto& message = chat.messages[index];
				visit(message.content);
				visit(message.thoughts);
				visit(message.plan_summary);
				for (std::size_t block = newest(message.blocks, 4); block < message.blocks.size(); ++block)
				{
					visit(message.blocks[block].text);
					visit(message.blocks[block].title);
				}
				for (std::size_t tool = newest(message.tool_calls, 8); tool < message.tool_calls.size(); ++tool)
				{
					visit(message.tool_calls[tool].args_json);
					visit(message.tool_calls[tool].result_text);
				}
			}
		}
	};
}

bool ProcessAcpLine(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& line, CefRefPtr<CefBrowser> browser)
{
	const std::string trimmed = uam::strings::Trim(line);
	const SecretTranscriptScrub scrub_after_line{session, chat, line.size()};
	if (trimmed.empty())
	{
		return false;
	}
	if (session.processing)
	{
		const std::uint64_t bytes = static_cast<std::uint64_t>(line.size());
		const std::uint64_t limit_mib = static_cast<std::uint64_t>(std::clamp(
		    app.settings.acp_turn_output_limit_mib,
		    uam::settings::kMinAcpTurnOutputLimitMiB,
		    uam::settings::kMaxAcpTurnOutputLimitMiB));
		const std::uint64_t limit_bytes = limit_mib * kBytesPerMiB;
		if (bytes > limit_bytes - std::min(session.turn_protocol_bytes, limit_bytes))
		{
			return StopForAcpOutputSafety(
			    app, session, chat, "turn_output_limit_exceeded",
			    "The provider exceeded UAM's " + std::to_string(limit_mib) +
			        " MiB output limit for one turn.");
		}
		session.turn_protocol_bytes += bytes;
		if (TurnOutputFlooded(session, bytes))
		{
			return StopForAcpOutputSafety(
			    app, session, chat, "turn_output_flood",
			    "The provider emitted more than 256 MiB of structured output within 60 seconds.");
		}
		if (!session.turn_output_warning_emitted && session.turn_protocol_bytes >= limit_bytes / 2)
		{
			session.turn_output_warning_emitted = true;
			AppendAcpDiagnostic(
			    session, "read", "turn_output_warning", "", "", false, 0,
			    "Provider turn output reached half of the configured " + std::to_string(limit_mib) +
			        " MiB safety ceiling.");
		}
	}
	nlohmann::json message;
	try
	{
		message = nlohmann::json::parse(trimmed);
	}
	catch (const std::exception& ex)
	{
		const IProviderRuntime* const guard = session.native_pre_dispatch_runtime;
		const bool observed_decode_failure = guard && guard->OnAcpPreDispatch(app, session, chat, nullptr);
		const std::string error_message = observed_decode_failure ? "Invalid structured data during native process observation." :
		    std::string("Invalid JSON from ") + RuntimeDisplayName(session) + ": " + ex.what();
		AppendAcpDiagnostic(session, "parse", "invalid_json", "", "", false, 0, error_message,
		    observed_decode_failure ? std::string{} : CapDiagnosticString(uam::secrets::Scrub(trimmed), kMaxAcpDiagnosticDetailBytes));
		InvalidateAcpTransport(app, session, chat, error_message);
		return true;
	}
	// Secrets typed into UAM are removed from every string value before any handler, transcript, push or log sees it.
	(void)uam::secrets::ScrubJsonStrings(message);
	// The guard belongs to the captured process adapter, not mutable chat/provider
	// metadata. It must precede reconnect, usage and every other shared projection.
	if (const IProviderRuntime* guard = session.native_pre_dispatch_runtime;
	    guard && guard->OnAcpPreDispatch(app, session, chat, &message)) return true;
	if (JsonDiagnosticStringValue(message, "method") == kRemoteAttachedMethod)
	{
		if (!session.recovering_remote_turn && !session.recovering_remote_process) return true;
		const bool remote_process_attach_pending = session.recovering_remote_process;
		AppendAcpDiagnostic(session, "reconnect", "remote_attached", std::string(kRemoteAttachedMethod),
		                    "", false, 0, "Reattached to the existing remote turn.");
		if (session.remote_stop_unconfirmed)
		{
			session.recovering_remote_turn = false;
			session.recovering_remote_process = false;
			(void)uam::StopAcpSession(app, chat.id);
			return true;
		}
		if (session.remote_setup_unfinished)
		{
			session.recovering_remote_turn = false;
			session.recovering_remote_process = false;
			AppendAcpDiagnostic(session, "reconnect", "remote_setup_restarted", "", "", false, 0,
			                    "The connection dropped during provider setup; replacing the half-started process.");
			(void)StopAcpProcessForRestart(app, session, chat);
			return true;
		}
		if (remote_process_attach_pending) session.last_error.clear();
		session.recovering_remote_process = false;
		ReactivateConfirmedRemoteGoal(app, chat);
		session.reconnect_attempts = 0;
		session.reconnect_first_failure_turn_serial = -1; // Reattached: a later failure starts a new budget.
		return true;
	}

	// Retained output may include another unanswered request. Its source is dead,
	// so project ordinary final output but never reopen a wait or auto-answer it.
	if (session.remote_source_exit_reported)
	{
		const std::string method = JsonDiagnosticStringValue(message, "method");
		const bool interaction = method == uam::acp_methods::kSessionRequestPermission ||
		    method == uam::acp_methods::kItemCommandExecutionRequestApproval ||
		    method == uam::acp_methods::kItemFileChangeRequestApproval ||
		    method == uam::acp_methods::kItemPermissionsRequestApproval ||
		    method == uam::acp_methods::kItemToolRequestUserInput ||
		    method == uam::acp_methods::kMcpServerElicitationRequest ||
		    (JsonDiagnosticStringValue(message, "type") == "control_request" &&
		     JsonDiagnosticStringValue(JsonObjectValue(message, "request"), "subtype") == "can_use_tool");
		if (interaction)
		{
			AppendAcpDiagnostic(session, "process_exit", "unanswerable_interaction", method,
			                    "", true, session.remote_source_exit_code,
			                    "Discarded an interaction request from the confirmed exited provider.");
			return true;
		}
	}

	{
		// Standard context updates must survive provider-specific notification interception.
		if (uam::nlohmann_json::StringViewOrEmpty(message, "method") == uam::acp_methods::kSessionUpdate)
		{
			const nlohmann::json* standard_params = uam::nlohmann_json::FindObjectField(message, "params");
			const nlohmann::json* standard_update = standard_params ? uam::nlohmann_json::FindObjectField(*standard_params, "update") : nullptr;
			if (standard_update && uam::nlohmann_json::StringViewOrEmpty(*standard_update, "sessionUpdate") == "usage_update")
			{
				HandleSessionUpdate(app, session, chat, *standard_params, browser);
				RetireRemoteAcpRequests(app, session, chat);
				MarkAcpRuntimeActivity(session);
				return true;
			}
		}
		const IProviderRuntime& poll_runtime = ProviderRuntimeRegistry::ResolveById(session.provider_id);
		if (poll_runtime.OnAcpHandleMessage(app, session, chat, message, browser))
		{
			SettleRemoteMaintenance(app, session, chat);
			RetireRemoteAcpRequests(app, session, chat);
			return true;
		}

		if (uam::nlohmann_json::FindField(message, "method") != nullptr)
		{
			const std::string method = JsonDiagnosticStringValue(message, "method");
			try
			{
				if (method == uam::acp_methods::kSessionUpdate)
				{
					HandleSessionUpdate(app, session, chat, JsonObjectValue(message, "params"), browser);
				}
				else
				{
					HandleAcpRequest(app, session, chat, message);
				}
				RetireRemoteAcpRequests(app, session, chat);
				MarkAcpRuntimeActivity(session);
			}
			catch (const std::exception& ex)
			{
				const std::string error_message = std::string("ACP protocol message handling failed: ") + ex.what();
				AppendAcpDiagnostic(session, "parse", "protocol_message_error", method, "", false, 0,
				                    error_message, CapDiagnosticString(message.dump(), kMaxAcpDiagnosticDetailBytes));
				InvalidateAcpTransport(app, session, chat, "UAM could not handle a message from the provider.");
			}
			return true;
		}

		if (uam::nlohmann_json::FindField(message, "id") != nullptr)
		{
			try
			{
				HandleAcpResponse(app, session, chat, message);
				SettleRemoteMaintenance(app, session, chat);
				RetireRemoteAcpRequests(app, session, chat);
				MarkAcpRuntimeActivity(session);
			}
			catch (const std::exception& ex)
			{
				const std::string error_message = std::string("ACP response handling failed: ") + ex.what();
				AppendAcpDiagnostic(session, "parse", "protocol_response_error", "", JsonRpcIdToDiagnosticString(message["id"]), false, 0,
				                    error_message, CapDiagnosticString(message.dump(), kMaxAcpDiagnosticDetailBytes));
				InvalidateAcpTransport(app, session, chat, "UAM could not handle a response from the provider.");
			}
			return true;
		}

		AppendAcpDiagnostic(session, "message", "ignored_without_method_or_id", "", "", false, 0, "", CapDiagnosticString(message.dump(), kMaxAcpDiagnosticDetailBytes));
		return false;
	}
}

bool DrainStdout(AppState& app, AcpSessionState& session, ChatSession& chat, CefRefPtr<CefBrowser> browser)
{
	if (!session.transport_ownership_error.empty())
		return false;
	if (!session.running)
	{
		return false;
	}
	bool changed = false;
	if (!session.pending_remote_input_receipt_id.empty() &&
	    session.pending_remote_input_receipt_id == chat.remote_prompt_delivery_id)
	{
		const std::string old_session_id = chat.remote_prompt_delivery_session_id;
		const std::string old_delivery_id = chat.remote_prompt_delivery_id;
		const std::string old_payload = chat.remote_prompt_delivery_payload;
		// The IDs saved with this marker stand in when a reconnect or restart dropped the runtime's copy.
		const std::vector<std::string> input_ids = session.pending_remote_delivery_input_ids.empty()
		    ? chat.remote_prompt_delivery_input_ids : session.pending_remote_delivery_input_ids;
		chat.remote_prompt_delivery_session_id.clear();
		chat.remote_prompt_delivery_id.clear();
		chat.remote_prompt_delivery_payload.clear();
		chat.remote_prompt_delivery_input_ids.clear();
		if (SaveChatQuietly(app, chat))
		{
			session.pending_remote_input_receipt_id.clear();
			// The helper wrote this exact delivery to the provider: that is the remote input-write fact (#628).
			// Only rows with one unique matching native input ID settle; unknown or duplicate IDs stay unconfirmed.
			for (const std::string& input_id : input_ids)
			{
				Message* exact = nullptr;
				int matches = 0;
				for (Message& row : chat.messages)
					if (row.role == MessageRole::User && row.native_input_id == input_id && ++matches == 1) exact = &row;
				if (matches == 1 && !exact->input_write_completed)
				{
					exact->input_write_completed = true;
					ScheduleChatSave(app, chat, 0.0);
				}
			}
			session.pending_remote_delivery_input_ids.clear();
			changed = true;
		}
		else
		{
			chat.remote_prompt_delivery_session_id = old_session_id;
			chat.remote_prompt_delivery_id = old_delivery_id;
			chat.remote_prompt_delivery_payload = old_payload;
			chat.remote_prompt_delivery_input_ids = input_ids;
			app.status_line = "The remote prompt is waiting to be saved locally.";
			return true;
		}
	}
	session.stdout_poll_pending = false;
	std::size_t bytes_read = 0;
	std::size_t lines_processed = 0;
	const PollClock::time_point deadline = PollClock::now() + kAcpStdoutTimePerPoll;
	std::array<char, 8192> buffer{};
	while (bytes_read < kAcpStdoutBytesPerPoll && lines_processed < kAcpStdoutLinesPerPoll && PollClock::now() < deadline)
	{
		const BufferedStdoutResult buffered = ProcessBufferedAcpStdout(
		    app, session, chat, browser, kAcpStdoutLinesPerPoll - lines_processed, deadline);
		changed = buffered.changed || changed;
		lines_processed += buffered.lines;
		if (!session.transport_ownership_error.empty())
			return changed;
		if (!session.running)
		{
			return true;
		}
		if (lines_processed >= kAcpStdoutLinesPerPoll || PollClock::now() >= deadline)
		{
			break;
		}

		std::string read_error;
		const std::size_t read_capacity = std::min(buffer.size(), kAcpStdoutBytesPerPoll - bytes_read);
		const std::ptrdiff_t read_bytes = PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(session, buffer.data(), read_capacity, &read_error);
		if (read_bytes > 0)
		{
			bytes_read += static_cast<std::size_t>(read_bytes);
			if (ChatIsRetiringRemoteHelper(chat)) continue; // The old provider's output must not reach the new session's chat.
			if (!AppendAcpStdoutChunk(session, std::string_view(buffer.data(), static_cast<std::size_t>(read_bytes))))
			{
				const std::string message = std::string(RuntimeDisplayName(session)) + " emitted an oversized structured response without a newline.";
				AppendAcpDiagnostic(session, "parse", "stdout_line_too_large", "", "", false, 0, message);
				InvalidateAcpTransport(app, session, chat, message);
				return true;
			}
			continue;
		}

		if (read_bytes == -2)
		{
			session.stdout_poll_pending = false;
			break;
		}

		if (read_bytes == 0)
		{
			session.stdout_poll_pending = false;
			break;
		}

		const std::string message = read_error.empty() ? ("Failed to read " + std::string(RuntimeDisplayName(session)) + " stdout.") : ("Failed to read " + std::string(RuntimeDisplayName(session)) + " stdout: " + read_error);
		AppendAcpDiagnostic(session, "read", "stdout_read_failed", "", "", false, 0, message);
		RecoverDisconnectedRemoteAcpTransport(app, session, chat, message);
		changed = true;
		if (!session.transport_ownership_error.empty())
			return changed;
		break;
	}
	if (bytes_read >= kAcpStdoutBytesPerPoll || lines_processed >= kAcpStdoutLinesPerPoll || PollClock::now() >= deadline)
	{
		session.stdout_poll_pending = true;
	}
	if (!session.pending_remote_output_ack_line.empty())
	{
		// A permission or user-input request is actionable runtime state. Do not ACK
		// its bytes until the wait is resolved, so a crash forces runner replay.
		if (session.waiting_for_permission || session.waiting_for_user_input)
			return changed;
		if (session.remote_consumed_stderr_cursor < session.pending_remote_stderr_cursor)
		{
			session.stderr_poll_pending = true;
			return changed;
		}
		// A background save made this batch durable; acknowledge it now. The helper sends nothing more until then.
		bool durable = false;
		if (session.remote_output_ack_save)
		{
			const std::optional<bool> saved = PollRemoteOutputAckSave(session.remote_output_ack_save);
			if (!saved && session.remote_output_ack_save_line == session.pending_remote_output_ack_line)
				return changed;
			durable = saved.value_or(false) && session.remote_output_ack_save_line == session.pending_remote_output_ack_line &&
			    chat.remote_delivered_stdout_cursor == session.pending_remote_stdout_cursor &&
			    chat.remote_delivered_stderr_cursor == session.pending_remote_stderr_cursor;
			session.remote_output_ack_save.reset();
			session.remote_output_ack_save_line.clear();
		}
		if (!durable)
		{
			const std::uintmax_t old_stdout_cursor = chat.remote_delivered_stdout_cursor;
			const std::uintmax_t old_stderr_cursor = chat.remote_delivered_stderr_cursor;
			const std::vector<uam::AcpRemoteInteractionResponseState> old_responses =
			    chat.remote_interaction_responses;
			const std::vector<AcpRemotePendingRequestState> old_requests = chat.remote_pending_requests;
			std::erase_if(chat.remote_pending_requests, [](const AcpRemotePendingRequestState& request)
			    { return request.response_consumed; });
			chat.remote_delivered_stdout_cursor = session.pending_remote_stdout_cursor;
			chat.remote_delivered_stderr_cursor = session.pending_remote_stderr_cursor;
			std::erase_if(chat.remote_interaction_responses,
				          [](const AcpRemoteInteractionResponseState& response)
				          {
					          // Native HTTP decisions are retired only by their own confirmed HTTP
					          // receipt; an unrelated ACP stdout acknowledgment does not deliver them.
					          const auto id = nlohmann::json::parse(response.request_id_json, nullptr, false);
					          return !id.is_string() || !id.get_ref<const std::string&>().starts_with("opencode-native:");
				          });
			// Mid-turn, the whole-transcript write runs on the background saver and the acknowledgement waits for it.
			// A crash before then leaves the batch unacknowledged, so the helper replays it, as it would after a failed save.
			if (BackgroundChatSaveCovers(app, chat))
			{
				(void)StampChatSaveState(app, chat);
				if (chat.remote_delivered_stdout_cursor == session.pending_remote_stdout_cursor &&
				    chat.remote_delivered_stderr_cursor == session.pending_remote_stderr_cursor &&
				    (session.remote_output_ack_save = ScheduleRemoteOutputAckSave(app, chat)))
				{
					session.remote_output_ack_save_line = session.pending_remote_output_ack_line;
					return true;
				}
			}
			if (!SaveChatQuietly(app, chat))
			{
				chat.remote_delivered_stdout_cursor = old_stdout_cursor;
				chat.remote_delivered_stderr_cursor = old_stderr_cursor;
				chat.remote_interaction_responses = old_responses;
				chat.remote_pending_requests = old_requests;
				app.status_line = "Remote output is waiting for a successful local save.";
				return true;
			}
		}
		std::string write_error;
		if (!PlatformServicesFactory::Instance().process_service.WriteToStdioProcess(
		        session, session.pending_remote_output_ack_line.data(),
		        session.pending_remote_output_ack_line.size(), &write_error))
		{
			const std::string message = "Failed to acknowledge persisted remote output: " +
			    uam::strings::NonEmptyOrFallback(write_error, "unknown transport error");
			AppendAcpDiagnostic(session, "write", "remote_output_ack_failed", "", "",
			                    false, 0, message);
			RecoverDisconnectedRemoteAcpTransport(app, session, chat, "Lost the remote connection while confirming saved output.");
			return true;
		}
		session.pending_remote_output_ack_line.clear();
		session.pending_remote_stdout_cursor = 0;
		session.pending_remote_stderr_cursor = 0;
		changed = true;
	}
	if (!session.pending_remote_source_exit_ack_line.empty())
	{
		chat.remote_source_exit_pending = true;
		chat.remote_source_exit_code = session.remote_source_exit_code;
		if (!SaveChatQuietly(app, chat))
		{
			app.status_line = "Remote completion is waiting for a successful local save.";
			return true;
		}
		std::string write_error;
		if (!PlatformServicesFactory::Instance().process_service.WriteToStdioProcess(
		        session, session.pending_remote_source_exit_ack_line.data(),
		        session.pending_remote_source_exit_ack_line.size(), &write_error))
		{
			AppendAcpDiagnostic(session, "write", "remote_completion_ack_failed", "", "", false, 0,
			    "Failed to acknowledge persisted remote completion: " +
			    uam::strings::NonEmptyOrFallback(write_error, "unknown transport error"));
			RecoverDisconnectedRemoteAcpTransport(app, session, chat, "Lost the remote connection while confirming the turn finished.");
			return true;
		}
		session.pending_remote_source_exit_ack_line.clear();
		changed = true;
	}
	return changed;
}

bool DrainStderr(AppState& app, AcpSessionState& session, ChatSession& chat)
{
	if (!session.transport_ownership_error.empty())
		return false;
	bool changed = false;
	session.stderr_poll_pending = false;
	std::size_t bytes_read = 0;
	std::size_t chunks_read = 0;
	const PollClock::time_point deadline = PollClock::now() + kAcpStderrTimePerPoll;
	std::array<char, 4096> buffer{};
	while (bytes_read < kAcpStderrBytesPerPoll && chunks_read < kAcpStderrChunksPerPoll && PollClock::now() < deadline)
	{
		std::string read_error;
		const std::size_t read_capacity = std::min(buffer.size(), kAcpStderrBytesPerPoll - bytes_read);
		const std::ptrdiff_t read_result = PlatformServicesFactory::Instance().process_service.ReadStdioProcessStderr(session, buffer.data(), read_capacity, &read_error);
		if (read_result > 0)
		{
			bytes_read += static_cast<std::size_t>(read_result);
			++chunks_read;
			AppendRecentStderr(session, std::string(buffer.data(), static_cast<std::size_t>(read_result)));
			const std::uintmax_t read_count = static_cast<std::uintmax_t>(read_result);
			session.remote_consumed_stderr_cursor +=
			    std::min(read_count,
			             std::numeric_limits<std::uintmax_t>::max() -
			                 session.remote_consumed_stderr_cursor);
			changed = true;
			continue;
		}

		if (read_result == -2 || read_result == 0)
		{
			session.stderr_poll_pending = false;
			break;
		}

		const std::string message = read_error.empty() ? ("Failed to read " + std::string(RuntimeDisplayName(session)) + " stderr.") : ("Failed to read " + std::string(RuntimeDisplayName(session)) + " stderr: " + read_error);
		AppendAcpDiagnostic(session, "read", "stderr_read_failed", "", "", false, 0, message);
		RecoverDisconnectedRemoteAcpTransport(app, session, chat, message);
		changed = true;
		break;
	}
	if (bytes_read >= kAcpStderrBytesPerPoll || chunks_read >= kAcpStderrChunksPerPoll || PollClock::now() >= deadline)
	{
		session.stderr_poll_pending = true;
	}
	return changed;
}

bool SettleClaudeBackgroundTasks(AcpSessionState& session, ChatSession* chat, const char* status)
{
	if (session.claude_live_background_task_ids.empty()) return false;
	const auto settle_child = [&session, status](const std::string& task_id, std::string& current_status)
	{
		if (!session.claude_live_background_task_ids.contains(task_id) ||
		    (!uam::acp_statuses::IsActiveStatus(current_status) && current_status != "paused")) return false;
		current_status = status;
		return true;
	};
	bool changed = false;
	// Read through const access and write only the rows that settle: opening the stamped tool calls or the
	// transcript for writing restamps them, and the next state push would rebuild or rehash them for nothing.
	const auto& tool_calls = std::as_const(session.tool_calls);
	for (std::size_t index = 0; index < tool_calls.size(); ++index)
	{
		std::string settled = tool_calls[index].status;
		if (!settle_child(tool_calls[index].task_id, settled)) continue;
		session.tool_calls[index].status = std::move(settled);
		changed = true;
	}
	if (chat != nullptr)
	{
		const auto& messages = std::as_const(chat->messages);
		for (std::size_t message_index = 0; message_index < messages.size(); ++message_index)
			for (std::size_t tool_index = 0; tool_index < messages[message_index].tool_calls.size(); ++tool_index)
			{
				const ToolCall& tool = messages[message_index].tool_calls[tool_index];
				std::string settled = tool.status;
				if (!settle_child(tool.task_id, settled)) continue;
				chat->messages[message_index].tool_calls[tool_index].status = std::move(settled);
				changed = true;
			}
		if (changed) chat->updated_at = AcpTimestampNow();
	}
	session.claude_live_background_task_ids.clear();
	return true;
}

void MarkAcpProcessExited(AcpSessionState& session, ChatSession* chat,
	                      bool has_exit_code, int exit_code,
	                      bool preserve_active_turn)
{
	session.pending_compaction.reset();
	// A delivered handoff whose identity never arrived stays unbound and is resent to the next session,
	// unless the turn is preserved for a reconnect that can still report that identity.
	if (!preserve_active_turn) session.provider_handoff_identity_pending = false;
	if (has_exit_code)
	{
		session.has_last_exit_code = true;
		session.last_exit_code = exit_code;
	}
	const bool active_turn = uam::AcpSessionHasActiveTurn(session);
	if (active_turn && !preserve_active_turn)
		AgentRunScheduler::InitialTurnSettled(session, "failed", session.last_error);
	std::ostringstream detail;
	bool has_detail = false;
	if (has_exit_code)
	{
		detail << "exit_code=" << exit_code;
		has_detail = true;
	}
	if (!session.recent_stderr.empty())
	{
		if (has_detail)
		{
			detail << "\n";
		}
		detail << "stderr_tail=" << RecentStderrTail(session);
		has_detail = true;
	}
	const std::string pending_summary = PendingRequestSummary(session);
	if (!pending_summary.empty())
	{
		if (has_detail)
		{
			detail << "\n";
		}
		detail << "pending_requests=" << pending_summary;
	}
	AppendAcpDiagnostic(session, "process_exit", active_turn ? "active_turn" : "idle", "", "", has_exit_code, exit_code, "", detail.str());
	const bool remote_process = !session.process_execution_host_id.empty()
	    ? session.process_execution_host_id != uam::execution_hosts::kLocalHostId
	    : chat != nullptr && !uam::paths::IsControllerLocalWorkspace(*chat);
	// A proxy exit alone does not establish that its runner-owned native process exited.
	if (!remote_process || session.remote_source_exit_reported) uam::ClearExitedProcessChildren(session);
	if ((!remote_process || session.remote_source_exit_reported) && !session.claude_live_background_task_ids.empty())
	{
		(void)SettleClaudeBackgroundTasks(session, chat, uam::acp_statuses::kFailed);
	}
	// Nothing was given to a process that had not finished its setup, so it holds no turn that a reattach could continue.
	if (remote_process && chat != nullptr && !session.session_ready && !session.remote_source_exit_reported &&
	    !session.recovering_remote_turn && !session.recovering_remote_process &&
	    session.prompt_request_id == 0 && chat->remote_prompt_delivery_id.empty() && !chat->remote_turn_reconnect_pending)
		session.remote_setup_unfinished = true;
	session.running = false;
	session.initialized = false;
	session.session_ready = false;
	if (!remote_process || session.remote_source_exit_reported) session.claude_self_started_turn = false;
	if (active_turn && !preserve_active_turn)
	{
		const std::string message = uam::strings::NonEmptyOrFallback(session.last_error, std::string(RuntimeDisplayName(session)) + " process exited during an active turn.");
		FailAcpTurnOrSession(session, chat, message);
	}
	else if (!active_turn)
	{
		session.lifecycle_state = kAcpLifecycleStopped;
	}
	if (!preserve_active_turn) session.processing = false;
	session.stdout_poll_pending = false;
	session.stderr_poll_pending = false;
	session.stdout_buffer.clear();
	session.stderr_buffer.clear();
	if (!preserve_active_turn)
	{
		session.prompt_request_id = 0;
		session.cancel_request_id = 0;
		session.pending_request_methods.clear();
		session.current_assistant_message_index = -1;
		session.pending_assistant_thoughts.clear();
		ResetAcpPendingInteractionState(session);
	}
	PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(session);
}

} // namespace uam::acp_detail
