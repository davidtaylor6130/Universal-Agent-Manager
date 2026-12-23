#include "app/managed_parent_continuation_service.h"
#include "common/provider/codex/cli/codex_acp_message_handlers.h"
#include "app/agent_run_scheduler.h"
#include "common/runtime/acp/acp_goal_loop.h"
#include "common/paths/path_utils.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_session_runtime.h"

#include "cef/cef_push.h"
#include "common/runtime/acp/acp_attention_kind.h"
#include "common/runtime/acp/acp_content.h"
#include "common/runtime/acp/acp_permissions.h"
#include "common/runtime/acp/acp_json_rpc.h"
#include "common/runtime/acp/acp_protocol_methods.h"
#include "common/runtime/acp/acp_statuses.h"
#include "common/runtime/acp/acp_tool_items.h"
#include "common/provider/codex/cli/codex_mcp_elicitation.h"
#include "common/provider/codex/cli/codex_tool_item.h"
#include "common/provider/codex/cli/codex_thread_id.h"
#include "common/provider/codex/codex_options.h"
#include "common/provider/runtime/provider_runtime_internal.h"
#include "common/utils/string_utils.h"
#include "common/utils/sensitive_text.h"
#include "common/utils/time_utils.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_set>
#include <string_view>
#include <vector>

namespace uam::acp_detail
{

namespace
{

std::string CodexItemContent(const nlohmann::json& item)
{
	const std::string type = JsonDiagnosticStringValue(item, "type");
	if (type == uam::acp_tool_items::kCommandExecution)
	{
		return JsonDiagnosticStringValue(item, "aggregatedOutput");
	}
	if (type == uam::acp_tool_items::kAgentMessage)
	{
		return JsonDiagnosticStringValue(item, uam::acp_content::kTextField);
	}
	if (type == uam::acp_tool_items::kPlan)
	{
		return JsonDiagnosticStringValue(item, uam::acp_content::kTextField);
	}
	if (uam::acp_tool_items::UsesWholeItemAsContent(type))
	{
		return item.dump();
	}
	return "";
}

std::string CodexReasoningPartText(const nlohmann::json& value)
{
	if (value.is_string())
	{
		return value.get_ref<const std::string&>();
	}
	if (value.is_object())
	{
		return JsonDiagnosticStringValue(value, uam::acp_content::kTextField);
	}
	return value.is_null() ? "" : value.dump();
}

std::string CodexReasoningKey(const std::string& item_id, const std::string& section, int index)
{
	if (item_id.empty())
	{
		return "";
	}
	if (index < 0)
	{
		return item_id + "\n" + section;
	}
	return item_id + "\n" + section + "\n" + std::to_string(index);
}

int JsonIntValueOr(const nlohmann::json& object, const char* key, int fallback)
{
	if (!object.is_object())
	{
		return fallback;
	}
	return uam::nlohmann_json::IntFieldStrict(object, key).value_or(fallback);
}

std::optional<std::int64_t> JsonNonNegativeInt64Field(const nlohmann::json& object, const char* key)
{
	const nlohmann::json* value = uam::nlohmann_json::FindField(object, key);
	if (value == nullptr)
	{
		return std::nullopt;
	}
	if (value->is_number_unsigned())
	{
		const std::uint64_t parsed = value->get<std::uint64_t>();
		if (parsed <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
		{
			return static_cast<std::int64_t>(parsed);
		}
		return std::nullopt;
	}
	if (value->is_number_integer())
	{
		const std::int64_t parsed = value->get<std::int64_t>();
		return parsed >= 0 ? std::optional<std::int64_t>{parsed} : std::nullopt;
	}
	return std::nullopt;
}

bool ParseCodexTokenUsageBreakdown(const nlohmann::json& object, AcpTokenUsageBreakdownState& parsed)
{
	const std::optional<std::int64_t> total_tokens = JsonNonNegativeInt64Field(object, "totalTokens");
	if (!object.is_object() || !total_tokens)
	{
		return false;
	}

	AcpTokenUsageBreakdownState next;
	next.input_tokens = JsonNonNegativeInt64Field(object, "inputTokens").value_or(0);
	next.cached_input_tokens = JsonNonNegativeInt64Field(object, "cachedInputTokens").value_or(0);
	next.cache_write_input_tokens = JsonNonNegativeInt64Field(object, "cacheWriteInputTokens").value_or(0);
	next.output_tokens = JsonNonNegativeInt64Field(object, "outputTokens").value_or(0);
	next.reasoning_output_tokens = JsonNonNegativeInt64Field(object, "reasoningOutputTokens").value_or(0);
	next.total_tokens = *total_tokens;
	parsed = next;
	return true;
}

void HandleCodexTokenUsageUpdated(AcpSessionState& session, const nlohmann::json& params)
{
	const std::string thread_id = JsonDiagnosticStringValue(params, "threadId");
	if (!session.codex_thread_id.empty() && !thread_id.empty() && thread_id != session.codex_thread_id)
	{
		return;
	}

	const nlohmann::json* token_usage = uam::nlohmann_json::FindObjectField(params, "tokenUsage");
	if (token_usage == nullptr)
	{
		return;
	}
	const nlohmann::json* total = uam::nlohmann_json::FindObjectField(*token_usage, "total");
	const nlohmann::json* last = uam::nlohmann_json::FindObjectField(*token_usage, "last");
	AcpTokenUsageBreakdownState parsed_total;
	AcpTokenUsageBreakdownState parsed_last;
	if (total == nullptr || last == nullptr ||
	    !ParseCodexTokenUsageBreakdown(*total, parsed_total) ||
	    !ParseCodexTokenUsageBreakdown(*last, parsed_last))
	{
		return;
	}

	session.provider_usage.token_usage.available = true;
	session.provider_usage.token_usage.session_id = session.session_id;
	session.provider_usage.token_usage.updated_at_ms = uam::time::SystemEpochMillisecondsNow();
	session.provider_usage.token_usage.total = parsed_total;
	session.provider_usage.token_usage.last = parsed_last;
	session.provider_usage.token_usage.model_context_window = JsonNonNegativeInt64Field(*token_usage, "modelContextWindow").value_or(0);
	const std::string turn_id = JsonDiagnosticStringValue(params, "turnId");
	if (!thread_id.empty() && thread_id == session.session_id && !turn_id.empty() && turn_id == session.codex_turn_id)
		RecordGoalReviewCumulativeUsage(session, parsed_total.total_tokens);
}

void MergeCodexRateLimitWindow(AcpRateLimitWindowState& window, const nlohmann::json* update)
{
	if (update == nullptr || !update->is_object())
	{
		return;
	}
	if (uam::nlohmann_json::FindField(*update, "usedPercent") != nullptr)
	{
		const std::optional<int> used_percent = uam::nlohmann_json::IntFieldStrict(*update, "usedPercent");
		if (used_percent && *used_percent >= 0 && *used_percent <= 100)
		{
			window.available = true;
			window.used_percent = *used_percent;
		}
	}
	if (const nlohmann::json* resets_at = uam::nlohmann_json::FindField(*update, "resetsAt"))
	{
		if (resets_at->is_null())
		{
			window.resets_at = 0;
		}
		else if (const std::optional<std::int64_t> parsed = JsonNonNegativeInt64Field(*update, "resetsAt"))
		{
			window.resets_at = *parsed;
		}
	}
	if (const nlohmann::json* duration = uam::nlohmann_json::FindField(*update, "windowDurationMins"))
	{
		if (duration->is_null())
		{
			window.window_duration_minutes = 0;
		}
		else if (const std::optional<std::int64_t> parsed = JsonNonNegativeInt64Field(*update, "windowDurationMins"))
		{
			window.window_duration_minutes = *parsed;
		}
	}
}

void MergeCodexCredits(AcpCreditsState& credits, const nlohmann::json* update)
{
	if (update == nullptr)
	{
		return;
	}
	const std::optional<bool> has_credits = uam::nlohmann_json::BoolFieldStrict(*update, "hasCredits");
	const std::optional<bool> unlimited = uam::nlohmann_json::BoolFieldStrict(*update, "unlimited");
	if (!has_credits || !unlimited)
	{
		return;
	}

	credits.available = true;
	credits.has_credits = *has_credits;
	credits.unlimited = *unlimited;
	if (const nlohmann::json* balance = uam::nlohmann_json::FindField(*update, "balance"))
	{
		if (balance->is_null())
		{
			credits.balance.clear();
		}
		else if (balance->is_string())
		{
			credits.balance = uam::nlohmann_json::TrimmedStringValue(*update, {"balance"});
		}
	}
}

void MergeCodexSpendControlLimit(AcpSpendControlLimitState& limit, const nlohmann::json* update)
{
	if (update == nullptr)
	{
		return;
	}
	const std::string configured_limit = uam::nlohmann_json::TrimmedStringValue(*update, {"limit"});
	const std::string used = uam::nlohmann_json::TrimmedStringValue(*update, {"used"});
	const std::optional<int> remaining_percent = uam::nlohmann_json::IntFieldStrict(*update, "remainingPercent");
	const std::optional<std::int64_t> resets_at = JsonNonNegativeInt64Field(*update, "resetsAt");
	if (configured_limit.empty() || used.empty() || !remaining_percent || *remaining_percent < 0 || *remaining_percent > 100 || !resets_at)
	{
		return;
	}

	limit.available = true;
	limit.limit = configured_limit;
	limit.used = used;
	limit.remaining_percent = *remaining_percent;
	limit.resets_at = *resets_at;
}

void MergeCodexNullableString(std::string& target, const nlohmann::json& update, const char* key)
{
	const nlohmann::json* value = uam::nlohmann_json::FindField(update, key);
	if (value == nullptr)
	{
		return;
	}
	if (value->is_null())
	{
		target.clear();
	}
	else if (value->is_string())
	{
		target = uam::nlohmann_json::TrimmedStringValue(update, {key});
	}
}

template <typename State>
void MergeCodexNullableObject(State& target, const nlohmann::json& update, const char* key, void (*merge)(State&, const nlohmann::json*))
{
	const nlohmann::json* value = uam::nlohmann_json::FindField(update, key);
	if (value == nullptr)
	{
		return;
	}
	if (value->is_null())
	{
		target = State{};
	}
	else if (value->is_object())
	{
		merge(target, value);
	}
}

void MergeCodexRateLimitSnapshotImpl(AcpSessionState& session, const nlohmann::json& update)
{
	AcpRateLimitsState& rate_limits = session.provider_usage.rate_limits;
	MergeCodexNullableString(rate_limits.limit_id, update, "limitId");
	MergeCodexNullableString(rate_limits.limit_name, update, "limitName");
	MergeCodexNullableObject(rate_limits.primary, update, "primary", MergeCodexRateLimitWindow);
	MergeCodexNullableObject(rate_limits.secondary, update, "secondary", MergeCodexRateLimitWindow);
	MergeCodexNullableObject(rate_limits.credits, update, "credits", MergeCodexCredits);
	MergeCodexNullableObject(rate_limits.individual_limit, update, "individualLimit", MergeCodexSpendControlLimit);
	if (const nlohmann::json* reached = uam::nlohmann_json::FindField(update, "spendControlReached"))
	{
		if (reached->is_null())
		{
			rate_limits.spend_control_reached_available = false;
			rate_limits.spend_control_reached = false;
		}
		else if (reached->is_boolean())
		{
			rate_limits.spend_control_reached_available = true;
			rate_limits.spend_control_reached = reached->get<bool>();
		}
	}
	MergeCodexNullableString(rate_limits.plan_type, update, "planType");
	MergeCodexNullableString(rate_limits.rate_limit_reached_type, update, "rateLimitReachedType");
	rate_limits.available = !rate_limits.limit_id.empty() || !rate_limits.limit_name.empty() || rate_limits.primary.available || rate_limits.secondary.available || rate_limits.credits.available || rate_limits.individual_limit.available || rate_limits.spend_control_reached_available || !rate_limits.plan_type.empty() || !rate_limits.rate_limit_reached_type.empty();
	rate_limits.updated_at_ms = uam::time::SystemEpochMillisecondsNow();
}

void HandleCodexRateLimitsUpdated(AcpSessionState& session, const nlohmann::json& params)
{
	if (const nlohmann::json* update = uam::nlohmann_json::FindObjectField(params, "rateLimits"))
	{
		MergeCodexRateLimitSnapshotImpl(session, *update);
	}
}

bool CodexReasoningWasStreamed(const AcpSessionState& session, const std::string& item_id, const std::string& section, int index)
{
	if (item_id.empty())
	{
		return false;
	}
	const std::string wildcard_key = CodexReasoningKey(item_id, section, -1);
	const std::string indexed_key = CodexReasoningKey(item_id, section, index);
	return session.codex_streamed_reasoning_keys.contains(wildcard_key) || session.codex_streamed_reasoning_keys.contains(indexed_key);
}

std::string CodexCompletedReasoningSectionText(const AcpSessionState& session, const nlohmann::json& item, const char* key, const std::string& item_id, const std::string& section)
{
	if (!item.is_object())
	{
		return "";
	}
	const auto it = item.find(key);
	if (it == item.end() || it->is_null())
	{
		return "";
	}
	if (!it->is_array())
	{
		if (CodexReasoningWasStreamed(session, item_id, section, 0))
		{
			return "";
		}
		return JsonDiagnosticStringValue(item, key);
	}

	std::vector<std::string> reasoning_parts;
	for (std::size_t i = 0; i < it->size(); ++i)
	{
		if (CodexReasoningWasStreamed(session, item_id, section, static_cast<int>(i)))
		{
			continue;
		}
		const std::string text = CodexReasoningPartText((*it)[i]);
		if (text.empty())
		{
			continue;
		}
		reasoning_parts.push_back(text);
	}
	return uam::strings::JoinNonEmpty(reasoning_parts, "\n");
}

bool AppendCodexReasoningThought(ChatSession& chat, AcpSessionState& session, const std::string& item_id, const std::string& section, const std::string& text, int index, bool streamed)
{
	if (text.empty())
	{
		return false;
	}

	if (streamed && !item_id.empty())
	{
		session.codex_streamed_reasoning_keys.insert(CodexReasoningKey(item_id, section, index));
	}

	std::string chunk = text;
	if (session.codex_last_reasoning_section != section)
	{
		chunk = (session.codex_last_reasoning_section.empty() ? "### " : "\n\n### ") + section + "\n" + text;
		session.codex_last_reasoning_section = section;
	}

	(void)EnsureAssistantMessage(chat, session);
	return AppendThoughtChunk(chat, session, chunk);
}

bool HandleCodexCompletedReasoningItem(ChatSession& chat, AcpSessionState& session, const nlohmann::json& item)
{
	const std::string item_id = JsonDiagnosticStringValue(item, "id");
	bool changed = false;
	const std::string raw_content = CodexCompletedReasoningSectionText(session, item, "content", item_id, "Reasoning");
	if (!raw_content.empty())
	{
		changed |= AppendCodexReasoningThought(chat, session, item_id, "Reasoning", raw_content, -1, false);
	}

	const std::string summary = CodexCompletedReasoningSectionText(session, item, "summary", item_id, "Summary");
	if (!summary.empty())
	{
		changed |= AppendCodexReasoningThought(chat, session, item_id, "Summary", summary, -1, false);
	}
	return changed;
}

std::string CodexStreamedAgentMessageDelta(AcpSessionState& session, const std::string& item_id, const std::string& delta)
{
	if (delta.empty())
	{
		return "";
	}
	if (!item_id.empty())
	{
		session.codex_agent_message_text_by_item_id[item_id] += delta;
	}
	return delta;
}

std::string CodexCompletedAgentMessageDelta(AcpSessionState& session, const std::string& item_id, const std::string& text)
{
	if (text.empty())
	{
		return "";
	}
	if (item_id.empty())
	{
		return text;
	}

	std::string& streamed_text = session.codex_agent_message_text_by_item_id[item_id];
	if (streamed_text.empty())
	{
		streamed_text = text;
		return text;
	}
	if (text == streamed_text || uam::strings::StartsWith(streamed_text, text))
	{
		return "";
	}
	if (uam::strings::StartsWith(text, streamed_text))
	{
		const std::string suffix = text.substr(streamed_text.size());
		streamed_text = text;
		return suffix;
	}

	streamed_text = text;
	return text;
}

bool CurrentAssistantMessageHasContent(const ChatSession& chat, const AcpSessionState& session)
{
	const Message* message = CurrentAssistantMessage(chat, session);
	return message != nullptr && !message->content.empty();
}

std::string AppendCodexAgentMessageText(ChatSession& chat, AcpSessionState& session, const std::string& item_id, const std::string& delta)
{
	if (delta.empty())
	{
		return "";
	}

	std::string chunk = delta;
	if (!item_id.empty() && !session.codex_last_agent_message_item_id.empty() && session.codex_last_agent_message_item_id != item_id && CurrentAssistantMessageHasContent(chat, session) && !StartsWithLineBreak(delta))
	{
		chunk = "\n\n" + delta;
	}
	if (!item_id.empty())
	{
		session.codex_last_agent_message_item_id = item_id;
	}
	return AppendAssistantChunk(chat, session, chunk);
}

void RemoveCodexPlanDeltaEntryForItem(AcpSessionState& session, const std::string& item_id)
{
	if (item_id.empty())
	{
		return;
	}
	std::erase_if(session.plan_entries, [&](const AcpPlanEntryState& entry) { return entry.priority == item_id; });
}

/// <summary>Normalizes an observed native UUID without manufacturing an identity for missing or malformed data.</summary>
static std::string CodexChildThreadKey(const std::string& value)
{
	return uam::codex::ThreadIdKey(value);
}

/// <summary>Tracks only the current parent's reported receivers; saved collaboration tool text is never proof of live work.</summary>
static void ObserveCodexNativeChildren(AcpSessionState& session, const nlohmann::json& item)
{
	const std::string parent = CodexChildThreadKey(session.codex_thread_id);
	if (!session.running || parent.empty() || CodexChildThreadKey(JsonDiagnosticStringValue(item, "senderThreadId")) != parent) return;
	std::unordered_set<std::string> receivers;
	for (const nlohmann::json& receiver : JsonArrayValue(item, "receiverThreadIds"))
	{
		if (!receiver.is_string()) continue;
		const std::string child = CodexChildThreadKey(receiver.get<std::string>());
		if (!child.empty() && child != parent) receivers.insert(child);
	}
	const nlohmann::json states = JsonObjectValue(item, "agentsStates");
	for (nlohmann::json::const_iterator entry = states.cbegin(); entry != states.cend(); ++entry)
	{
		const std::string child = CodexChildThreadKey(entry.key());
		if (!receivers.contains(child) || !entry.value().is_object()) continue;
		const std::string status = JsonDiagnosticStringValue(entry.value(), "status");
		if (status == "pendingInit" || status == "running")
		{
			session.codex_known_child_thread_ids.insert(child);
			session.codex_live_background_thread_ids.insert(child);
		}
		else if (status == "interrupted" || status == "completed" || status == "errored" || status == "shutdown" || status == "notFound")
		{
			session.codex_known_child_thread_ids.insert(child);
			session.codex_live_background_thread_ids.erase(child);
		}
	}
}

void HandleCodexToolItem(AcpSessionState& session, ChatSession& chat, const nlohmann::json& item, bool completed, bool current_parent_scope)
{
	const std::string item_id = JsonDiagnosticStringValue(item, "id");
	const std::string type = JsonDiagnosticStringValue(item, "type");
	if (item_id.empty())
	{
		return;
	}
	if (type == uam::acp_tool_items::kAgentMessage)
	{
		const std::string content = CodexItemContent(item);
		if (!content.empty())
		{
			AppendCodexAgentMessageText(chat, session, item_id, CodexCompletedAgentMessageDelta(session, item_id, content));
		}
		return;
	}
	if (type == uam::acp_tool_items::kReasoning)
	{
		(void)HandleCodexCompletedReasoningItem(chat, session, item);
		return;
	}
	if (type == uam::acp_tool_items::kPlan)
	{
		session.plan_summary = CodexItemContent(item);
		RemoveCodexPlanDeltaEntryForItem(session, item_id);
		AppendPlanTurnEventIfNeeded(session);
		(void)SyncAcpPlanToAssistantMessage(chat, session, true);
		return;
	}
	if (!uam::acp_tool_items::IsCodexToolItemType(type))
	{
		return;
	}

	AcpToolCallState& tool_call = UpsertToolCall(session, item_id);
	tool_call.title = uam::codex::ToolItemTitle(item);
	const std::string arguments = uam::codex::ToolItemArguments(item);
	if (!arguments.empty())
		tool_call.args_json = arguments;
	tool_call.kind = type;
	tool_call.status = JsonDiagnosticStringValueOr(item, "status", completed ? uam::acp_statuses::kCompleted : uam::acp_statuses::ExistingOrPending(tool_call.status));
	if (tool_call.status == "inProgress")
	{
		tool_call.status = uam::acp_statuses::kInProgress;
	}
	const std::string content = uam::codex::ToolItemContent(item);
	if (!content.empty())
	{
		tool_call.content = content;
	}
	ApplySubAgentMetadata(tool_call, item, ProviderRuntimeRegistry::ResolveById(session.provider_id));
	if (type == uam::acp_tool_items::kCollabAgentToolCall)
	{
		if (current_parent_scope) ObserveCodexNativeChildren(session, item);
	}
	AppendToolTurnEventIfNeeded(session, item_id);
	(void)SyncAcpToolCallsToAssistantMessage(chat, session, false);
}

/// <summary>The running call an MCP approval is about. Codex names only the server and the arguments, so a server's own
/// running call is used, preferring the one with the same arguments; empty when none is running.</summary>
std::string ActiveMcpToolCallId(const AcpSessionState& session, const nlohmann::json& params)
{
	const std::string server = JsonDiagnosticStringValue(params, "serverName");
	const nlohmann::json arguments = JsonObjectValue(JsonObjectValue(params, "_meta"), "tool_params");
	std::string running;
	for (const AcpToolCallState& tool : session.tool_calls)
	{
		if (tool.kind != uam::acp_tool_items::kMcpToolCall || !uam::acp_statuses::IsActiveStatus(tool.status)) continue;
		const nlohmann::json item = nlohmann::json::parse(tool.content, nullptr, false);
		if (JsonDiagnosticStringValue(item, "server") != server) continue;
		if (JsonObjectValue(item, "arguments") == arguments) return tool.id;
		running = tool.id;
	}
	return running;
}

void HandleCodexPendingPermission(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message, const std::string& kind)
{
	if (uam::AcpSessionHasPendingCancel(session))
	{
		AppendIgnoredRequestDuringCancelDiagnostic(session, message, "ignored_permission_during_cancel", "Ignoring permission request while a turn cancel is pending.");
		return;
	}

	const nlohmann::json params = JsonObjectValue(message, "params");
	const bool mcp_tool = kind == uam::acp_permissions::kCodexMcpToolRequestKind;
	AcpPendingPermissionState pending;
	pending.request_id_json = JsonRpcIdToStableString(JsonRpcIdOrNull(message));
	pending.provider_request_method = JsonDiagnosticStringValue(message, "method");
	pending.provider_request_kind = kind;
	pending.codex_approval_payload_json = params.dump();
	pending.tool_call_id = mcp_tool ? ActiveMcpToolCallId(session, params) : JsonDiagnosticStringValueOr(params, "itemId", pending.request_id_json);
	pending.status = uam::acp_statuses::kPending;

	if (kind == uam::acp_permissions::kCodexCommandRequestKind)
	{
		pending.title = "Command approval";
		pending.kind = uam::acp_tool_items::kCommandExecution;
		pending.content = JsonDiagnosticStringValueOr(params, "command", JsonDiagnosticStringValue(params, "reason"));
		if (const nlohmann::json* command = uam::nlohmann_json::FindStringField(params, "command"))
			pending.execution_command = command->get_ref<const std::string&>();
		if (const nlohmann::json* cwd = uam::nlohmann_json::FindStringField(params, "cwd"))
			pending.read_scope.cwd = uam::paths::PathFromUtf8(cwd->get_ref<const std::string&>());
		const nlohmann::json decisions = JsonArrayValue(params, "availableDecisions");
		if (decisions.is_array())
		{
			for (const nlohmann::json& decision : decisions)
			{
				if (!decision.is_string())
				{
					continue;
				}
				const std::string_view id = decision.get_ref<const std::string&>();
				pending.options.push_back(AcpPermissionOptionState{std::string(id), uam::acp_permissions::CodexDecisionLabel(id), uam::acp_permissions::kDecisionOptionKind});
			}
		}
	}
	else if (kind == uam::acp_permissions::kCodexFileRequestKind)
	{
		pending.title = "File change approval";
		pending.kind = uam::acp_tool_items::kFileChange;
		pending.content = JsonDiagnosticStringValueOr(params, "reason", JsonDiagnosticStringValue(params, "grantRoot"));
		// The approval names only the item; its observed changes say which files it writes.
		const auto item = std::ranges::find(session.tool_calls, pending.tool_call_id, &AcpToolCallState::id);
		if (item != session.tool_calls.end())
		{
			const nlohmann::json observed = nlohmann::json::parse(item->content, nullptr, false);
			if (observed.is_object() && observed.contains("changes")) pending.provider_input_json = nlohmann::json{{"changes", observed["changes"]}}.dump();
		}
	}
	else if (mcp_tool)
	{
		const nlohmann::json meta = JsonObjectValue(params, "_meta");
		pending.title = "MCP tool approval";
		pending.kind = uam::acp_tool_items::kMcpToolCall;
		pending.desktop_only = uam::codex::elicitation::FromComputerUse(params);
		pending.content = JsonDiagnosticStringValueOr(params, "message", JsonDiagnosticStringValue(params, "serverName"));
		if (const std::string description = JsonDiagnosticStringValue(meta, "tool_description"); !description.empty()) pending.content += "\n\n" + description;
		if (const nlohmann::json* arguments = uam::nlohmann_json::FindObjectField(meta, "tool_params"); arguments != nullptr && !arguments->empty())
		{
			pending.summary = pending.content;
			pending.arguments = uam::codex::elicitation::Arguments(*arguments);
			pending.content += "\n";
			for (const AcpPermissionArgumentState& argument : pending.arguments)
				pending.content += "\n" + argument.name + ": " + ::uam::provider_runtime_internal::ReplaceAll(argument.value, "\n", "\n    ");
			pending.provider_input_json = arguments->dump();
		}
		pending.options.push_back(AcpPermissionOptionState{uam::acp_permissions::kAcceptDecision, uam::acp_permissions::CodexDecisionLabel(uam::acp_permissions::kAcceptDecision), uam::acp_permissions::kDecisionOptionKind});
		if (uam::codex::elicitation::OffersSessionApproval(params))
			pending.options.push_back(AcpPermissionOptionState{uam::acp_permissions::kAcceptForSessionDecision, uam::acp_permissions::CodexDecisionLabel(uam::acp_permissions::kAcceptForSessionDecision), uam::acp_permissions::kDecisionOptionKind});
		pending.options.push_back(AcpPermissionOptionState{uam::acp_permissions::kDeclineDecision, uam::acp_permissions::CodexDecisionLabel(uam::acp_permissions::kDeclineDecision), uam::acp_permissions::kDecisionOptionKind});
	}
	else
	{
		pending.title = "Permission approval";
		pending.kind = uam::acp_permissions::kPermissionsToolKind;
		pending.content = JsonDiagnosticStringValue(params, "reason");
	}

	if (pending.options.empty())
	{
		pending.options.push_back(AcpPermissionOptionState{uam::acp_permissions::kAcceptDecision, "Allow", uam::acp_permissions::kDecisionOptionKind});
		pending.options.push_back(AcpPermissionOptionState{uam::acp_permissions::kDeclineDecision, "Deny", uam::acp_permissions::kDecisionOptionKind});
	}
	// Codex skips an MCP call and carries on with the turn for Deny and Cancel alike, so that card offers only Deny.
	if (!mcp_tool) pending.options.push_back(AcpPermissionOptionState{uam::acp_permissions::kCancelledOptionId, "Cancel", uam::acp_permissions::kCancelOptionKind});

	ApplyCommandSafetyDecision(app, chat, pending); // Before replay: saved responses are checked against the captured scope.
	if (ReplayPersistedInteractionResponseIfMatched(app, session, chat, message, &pending)) return;

	// An MCP call keeps the row Codex already gave it, with the tool's own name and arguments.
	if (!pending.tool_call_id.empty() && !mcp_tool)
	{
		AcpToolCallState& tracked_tool_call = UpsertToolCall(session, pending.tool_call_id);
		tracked_tool_call.title = pending.title;
		tracked_tool_call.kind = pending.kind;
		tracked_tool_call.status = pending.status;
		tracked_tool_call.content = pending.content;
	}
	AppendPermissionTurnEventIfNeeded(session, pending.request_id_json, pending.tool_call_id);
	QueueAcpPermission(app, session, chat, std::move(pending));
}

std::string CodexUserInputContent(const AcpPendingUserInputState& pending)
{
	std::vector<std::string> question_blocks;
	question_blocks.reserve(pending.questions.size());
	for (const AcpUserInputQuestionState& question : pending.questions)
	{
		std::string question_block;
		if (!question.header.empty())
		{
			question_block = question.header + "\n";
		}
		question_block += question.question;
		question_blocks.push_back(question_block);
	}
	return uam::strings::Join(question_blocks, "\n\n");
}

void HandleCodexUserInputRequest(AcpSessionState& session, const nlohmann::json& message)
{
	if (uam::AcpSessionHasPendingCancel(session))
	{
		AppendIgnoredRequestDuringCancelDiagnostic(session, message, "ignored_user_input_during_cancel", "Ignoring user input request while a turn cancel is pending.");
		return;
	}

	const nlohmann::json params = JsonObjectValue(message, "params");
	AcpPendingUserInputState pending;
	pending.request_id_json = JsonRpcIdToStableString(JsonRpcIdOrNull(message));
	pending.item_id = JsonDiagnosticStringValue(params, "itemId");
	pending.status = uam::acp_statuses::kPending;
	pending.attention_kind = NormalizeAcpAttentionKind(JsonDiagnosticStringValueOr(params, "attentionKind", JsonDiagnosticStringValueOr(params, "inputKind", JsonDiagnosticStringValue(params, "kind"))), "question");

	const nlohmann::json questions = JsonArrayValue(params, "questions");
	if (questions.is_array())
	{
		for (const nlohmann::json& question_json : questions)
		{
			if (!question_json.is_object())
			{
				continue;
			}

			AcpUserInputQuestionState question;
			question.id = JsonDiagnosticStringValue(question_json, "id");
			question.header = JsonDiagnosticStringValue(question_json, "header");
			question.question = JsonDiagnosticStringValue(question_json, "question");
			question.is_other = JsonBooleanValueOr(question_json, "isOther", false);
			question.is_secret = JsonBooleanValueOr(question_json, "isSecret", false);

			const nlohmann::json options = JsonArrayValue(question_json, "options");
			if (options.is_array())
			{
				for (const nlohmann::json& option_json : options)
				{
					if (!option_json.is_object())
					{
						continue;
					}

					AcpUserInputOptionState option;
					option.label = JsonDiagnosticStringValue(option_json, "label");
					option.description = JsonDiagnosticStringValue(option_json, "description");
					if (!option.label.empty() || !option.description.empty())
					{
						question.options.push_back(std::move(option));
					}
				}
			}

			if (!question.id.empty())
			{
				pending.questions.push_back(std::move(question));
			}
		}
	}

	if (!pending.item_id.empty())
	{
		AcpToolCallState& tracked_tool_call = UpsertToolCall(session, pending.item_id);
		tracked_tool_call.title = "User input";
		tracked_tool_call.kind = uam::acp_tool_items::kUserInput;
		tracked_tool_call.status = pending.status;
		tracked_tool_call.content = CodexUserInputContent(pending);
	}

	AppendUserInputTurnEventIfNeeded(session, pending.request_id_json, pending.item_id);
	session.pending_user_input = std::move(pending);
	session.waiting_for_user_input = true;
	BeginAcpPendingWait(session, kAcpLifecycleWaitingUserInput);
}

/// <summary>Answers or shows an MCP server's request to the user: a tool approval uses the ordinary permission flow and a
/// form or web page uses the question card. Anything UAM cannot show is declined, with a row in the chat that says so.</summary>
void HandleCodexMcpElicitation(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message)
{
	const nlohmann::json params = JsonObjectValue(message, "params");
	const auto answer = [&](const char* action)
	{ (void)WriteAcpMessage(session, uam::acp_json_rpc::SuccessResponse(JsonRpcIdOrNull(message), uam::codex::elicitation::Result(action))); };
	if (uam::AcpSessionHasPendingCancel(session))
	{
		AppendIgnoredRequestDuringCancelDiagnostic(session, message, "cancelled_elicitation_during_cancel", "Cancelled an MCP server request while a turn cancel is pending.");
		answer(uam::acp_permissions::kCancelDecision);
		return;
	}
	// Waiting for an answer marks the chat busy until its turn ends, so a request outside a turn would leave it busy for good.
	const bool turn_open = uam::AcpSessionHasActiveTurn(session) || session.recovering_remote_turn ||
	    CodexGoalOwnsNativeTurn(session, chat, JsonDiagnosticStringValue(params, "threadId"));
	if (turn_open && uam::codex::elicitation::IsToolApproval(params))
	{
		HandleCodexPendingPermission(app, session, chat, message, uam::acp_permissions::kCodexMcpToolRequestKind);
		return;
	}
	AcpPendingUserInputState pending;
	if (turn_open) pending.questions = uam::codex::elicitation::Questions(params);
	const std::string request_id = JsonRpcIdToStableString(JsonRpcIdOrNull(message));
	const bool other_question_open = session.waiting_for_user_input && session.pending_user_input.request_id_json != request_id;
	if (pending.questions.empty() || other_question_open)
	{
		AcpToolCallState& declined = UpsertToolCall(session, "mcp-request-" + request_id);
		declined.title = "MCP server request declined";
		declined.kind = uam::acp_tool_items::kUserInput;
		declined.status = uam::acp_statuses::kFailed;
		declined.content = JsonDiagnosticStringValueOr(params, "serverName", "An MCP server") + " asked: " + JsonDiagnosticStringValue(params, "message") + "\n\n" +
		    (!turn_open ? "UAM declined it because no turn was running." : other_question_open ? "UAM declined it because another question was still waiting for an answer." : "UAM declined it because it cannot show this kind of request.");
		AppendToolTurnEventIfNeeded(session, declined.id);
		answer(uam::acp_permissions::kDeclineDecision);
	}
	else
	{
		pending.request_id_json = request_id;
		pending.provider_input_json = params.dump();
		pending.status = uam::acp_statuses::kPending;
		pending.attention_kind = "question";
		pending.can_decline = pending.questions.front().id != uam::codex::elicitation::kActionId; // The other requests list Decline as an answer.
		pending.desktop_only = uam::codex::elicitation::FromComputerUse(params);
		AppendUserInputTurnEventIfNeeded(session, pending.request_id_json, pending.item_id);
		session.pending_user_input = std::move(pending);
		session.waiting_for_user_input = true;
		BeginAcpPendingWait(session, kAcpLifecycleWaitingUserInput);
	}
	(void)SyncAcpToolCallsToAssistantMessage(chat, session, false);
	(void)SyncCurrentAssistantMessageBlocksFromTurnEvents(chat, session);
	SaveChatQuietly(app, chat);
}

} // anonymous namespace

void MergeCodexRateLimitSnapshot(AcpSessionState& session, const nlohmann::json& snapshot)
{
	if (snapshot.is_object())
	{
		session.provider_usage.rate_limits = AcpRateLimitsState{};
		MergeCodexRateLimitSnapshotImpl(session, snapshot);
	}
}

void HandleCodexMessage(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message, CefRefPtr<CefBrowser> browser)
{
	const std::string method = JsonDiagnosticStringValue(message, "method");
	const nlohmann::json params = JsonObjectValue(message, "params");

	if (method == "mcpServer/startupStatus/updated" && !message.contains("id"))
	{
		// Observe only this pipe's fixed UAM server status; never admit a turn or bind an identity.
		if (!session.running || !session.initialized ||
		    session.remote_source_exit_reported || session.last_process_id.empty() ||
		    session.provider_id != "codex-cli" || chat.provider_id != session.provider_id ||
		    chat.id != session.chat_id) return;
		const auto thread = params.find("threadId");
		const auto name = params.find("name");
		const auto status = params.find("status");
		if (thread == params.end() || !thread->is_string() || name == params.end() ||
		    !name->is_string() || name->get_ref<const std::string&>() != "uam-control" ||
		    status == params.end() || !status->is_string()) return;
		for (const char* field : {"error", "failureReason"})
		{
			const auto ignored = params.find(field);
			if (ignored != params.end() && !ignored->is_null() && !ignored->is_string()) return;
		}
		const std::string& native = thread->get_ref<const std::string&>();
		const std::string& state = status->get_ref<const std::string&>();
		if (!uam::codex::IsValidThreadId(native) ||
		    (state != "starting" && state != "ready" && state != "failed" && state != "cancelled")) return;
		const bool bound = !session.session_id.empty();
		if (bound)
		{
			if (uam::codex::ThreadIdKey(native) != uam::codex::ThreadIdKey(session.session_id) ||
			    uam::codex::ThreadIdKey(native) != uam::codex::ThreadIdKey(session.codex_thread_id)) return;
		}
		else
		{
			const auto pending = session.pending_request_methods.find(session.session_setup_request_id);
			if (session.session_ready || !session.codex_thread_id.empty() || session.session_setup_request_id == 0 ||
			    pending == session.pending_request_methods.end() || pending->second != uam::acp_methods::kThreadStart) return;
		}
		const std::string detail = "server=uam-control status=" + state +
		    (bound ? " owned_thread_match=1 scope=bound_thread" : " owned_thread_match=0 scope=unbound_current_process");
		if (!session.diagnostics.empty())
		{
			const auto& previous = session.diagnostics.back();
			if (previous.reason == "codex_uam_mcp_startup" && previous.method == method && previous.detail == detail) return;
		}
		AppendAcpDiagnostic(session, "notification", "codex_uam_mcp_startup", method, "", false, 0, "", detail);
		return;
	}
	// Native metadata can only revoke provisional managed proof, never supply omitted setup fields.
	try
	{
		if (session.managed_initial_owner && !session.session_id.empty())
		{
			bool valid = true;
			const auto raw_text = [&valid](const nlohmann::json& object, const char* key, std::size_t maximum) -> std::string_view
			{
				const auto field = object.find(key);
				if (field == object.end()) return {};
				if (!field->is_string()) { valid = false; return {}; }
				const auto& text = field->get_ref<const std::string&>();
				if (text.empty() || text.size() > maximum || text.find('\0') != std::string::npos) { valid = false; return {}; }
				return text;
			};
			if (method == "thread/started")
			{
				const auto thread = params.find("thread");
				if (thread != params.end() && thread->is_object() && raw_text(*thread, "id", 160) == session.session_id)
				{
					const auto cwd = raw_text(*thread, "cwd", 4096);
					if (thread->contains("modelProvider") && raw_text(*thread, "modelProvider", 160) != "openai") valid = false;
					AgentRunScheduler::InitialExecutionProofObserved(session, session.session_id, {}, cwd, valid);
				}
			}
			if (raw_text(params, "threadId", 160) == session.session_id)
			{
				if (method == "model/rerouted" || method == "model/verification")
					AgentRunScheduler::InitialExecutionProofObserved(session, {}, {}, {}, false); // Unknown routing/verification variants stay unavailable.
				if (method == "thread/settings/updated")
				{
					const auto settings = params.find("threadSettings");
					if (settings == params.end() || !settings->is_object()) AgentRunScheduler::InitialExecutionProofObserved(session, {}, {}, {}, false);
					else
					{
						const auto model = raw_text(*settings, "model", 160);
						const auto cwd = raw_text(*settings, "cwd", 4096);
						if ((settings->contains("modelProvider") && raw_text(*settings, "modelProvider", 160) != "openai") || (settings->contains("approvalPolicy") && (*settings)["approvalPolicy"] != "on-request") || (settings->contains("approvalsReviewer") && (*settings)["approvalsReviewer"] != "user") || (settings->contains("sandboxPolicy") && (*settings)["sandboxPolicy"] != nlohmann::json({{"type", "readOnly"}, {"networkAccess", false}}))) valid = false;
						std::string_view collaboration_model, effective_mode;
						if (const auto collaboration = settings->find("collaborationMode"); collaboration != settings->end())
						{
							if (!collaboration->is_object() || raw_text(*collaboration, "mode", 64) != "plan" || !collaboration->contains("settings") || !(*collaboration)["settings"].is_object()) valid = false;
							else
							{
								effective_mode = raw_text(*collaboration, "mode", 64);
								collaboration_model = raw_text((*collaboration)["settings"], "model", 160);
								if (collaboration_model.empty()) valid = false;
							}
						}
						AgentRunScheduler::InitialExecutionProofObserved(session, session.session_id, model, cwd, valid);
						AgentRunScheduler::InitialExecutionProofObserved(session, {}, collaboration_model, {}, valid);
						const bool complete_policy = valid && !model.empty() && !cwd.empty() && settings->contains("modelProvider") && (*settings)["modelProvider"] == "openai" && settings->contains("approvalPolicy") && (*settings)["approvalPolicy"] == "on-request" && settings->contains("approvalsReviewer") && (*settings)["approvalsReviewer"] == "user" && settings->contains("sandboxPolicy") && (*settings)["sandboxPolicy"] == nlohmann::json({{"type", "readOnly"}, {"networkAccess", false}});
						(void)AgentRunScheduler::InitialResumeSetupExecutionObserved(app, session, chat, {}, session.session_id, model, cwd, complete_policy, effective_mode, collaboration_model, settings->contains("collaborationMode"));
					}
				}
			}
		}
	}
	catch (...)
	{
		AgentRunScheduler::InitialExecutionProofObserved(session, {}, {}, {}, false);
	}
	if (method == "thread/goal/updated")
	{
		if (JsonDiagnosticStringValue(params, "threadId") != session.session_id) return;
		const bool preparing = !session.codex_goal_native_active &&
			((session.codex_goal_initial_turn_pending.has_value() &&
			 CodexGoalReceiptMatchesOwner(session, chat, *session.codex_goal_initial_turn_pending, session.session_id)) || CodexGoalOwnsNativeTurn(session, chat, session.session_id));
		const nlohmann::json native_goal = JsonObjectValue(params, "goal");
		// A newer replacement loses our receipt binding; preserve the replacement without sending controls.
		if (CodexGoalReceiptMatchesOwner(session, chat, session.codex_goal_owner, session.session_id, false) &&
			!session.codex_goal_owner.goal_id.empty() && session.codex_goal_created_at > 0 &&
			native_goal.contains("createdAt") && native_goal["createdAt"].is_number_integer() &&
			native_goal.contains("updatedAt") && native_goal["updatedAt"].is_number_integer() &&
			native_goal["updatedAt"].get<std::int64_t>() >= session.codex_goal_updated_at &&
			JsonDiagnosticStringValue(native_goal, "threadId") == session.session_id &&
			(native_goal["createdAt"].get<std::int64_t>() != session.codex_goal_created_at ||
			 JsonDiagnosticStringValue(native_goal, "objective") != session.codex_goal_owner.objective))
		{
			const std::string goal_id = session.codex_goal_owner.goal_id;
			session.codex_goal_owner = {};
			session.codex_goal_native_active = false;
			session.codex_goal_initial_turn_pending.reset();
			session.codex_goal_queued_user_action.reset();
			for (std::pair<const std::string, AcpSessionState::CodexGoalOwner>& pending : session.codex_goal_pending_requests)
				pending.second.start_authorized = false;
			// Retire ownership before pausing UAM intent so GoalService cannot clear foreign state.
			session.codex_goal_pending_requests.clear();
			(void)GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Paused);
			if (Goal* goal = GoalService::FindGoalById(app, chat.id, goal_id); goal != nullptr)
			{
				goal->native_binding.reset();
				goal->last_diagnostic = "native_goal_binding_replaced";
				GoalService::RecordDecision(*goal, DecisionAttribution::Fallback());
			}
			session.goal_resume_suppressed = true;
			SaveChatQuietly(app, chat);
			return;
		}
		if (ApplyCodexNativeGoalReceipt(session, chat, native_goal,
			preparing ? CodexGoalReceiptMode::Preparing : CodexGoalReceiptMode::Running))
		{
			if (chat.active_goal_id.empty())
			{
				if (JsonDiagnosticStringValue(native_goal, "status") == "active")
					(void)StopCodexNativeGoal(session, chat, false, {}, false);
				if (session.codex_turn_id.empty()) session.processing = false;
			}
			SaveChatQuietly(app, chat);
		}
		return;
	}
	if (method == "thread/goal/cleared")
	{
		if (CodexGoalReceiptMatchesOwner(session, chat, session.codex_goal_owner, JsonDiagnosticStringValue(params, "threadId")))
		{
			const std::string goal_id = session.codex_goal_owner.goal_id;
			(void)GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Paused);
			if (Goal* goal = GoalService::FindGoalById(app, chat.id, goal_id); goal != nullptr)
			{
				goal->native_binding.reset();
				goal->last_diagnostic = "native_goal_cleared";
				GoalService::RecordDecision(*goal, DecisionAttribution::Fallback());
			}
			session.codex_goal_owner = {};
			SaveChatQuietly(app, chat);
		}
		return;
	}
	if (!message.contains("id"))
	{
		const std::string thread_id = JsonDiagnosticStringValue(params, "threadId");
		const std::string child = CodexChildThreadKey(thread_id);
		if (session.codex_known_child_thread_ids.contains(child) &&
		    (method == "thread/status/changed" || method == "thread/closed"))
		{
			if (method == "thread/closed")
			{
				session.codex_known_child_thread_ids.erase(child);
				session.codex_live_background_thread_ids.erase(child);
			}
			else
			{
				const nlohmann::json status = JsonObjectValue(params, "status");
				const std::string type = JsonDiagnosticStringValue(status, "type");
				if (type == "active" && status.contains("activeFlags") && status["activeFlags"].is_array())
					session.codex_live_background_thread_ids.insert(child);
				else if (type == "idle" || type == "systemError")
					session.codex_live_background_thread_ids.erase(child);
			}
			return;
		}
		if (!session.codex_thread_id.empty() && !thread_id.empty() && thread_id != session.codex_thread_id) return;
		if ((method == uam::acp_methods::kTurnStarted || method == uam::acp_methods::kTurnCompleted) &&
		    ManagedParentContinuationService::ObserveNativeTurnNotification(app, session, chat, thread_id,
		        (JsonObjectValue(params, "turn").contains("id") && JsonObjectValue(params, "turn")["id"].is_string()) ?
		            JsonObjectValue(params, "turn")["id"].get<std::string>() : std::string{}, method == uam::acp_methods::kTurnStarted) == ManagedNativeTurnObservation::Quarantined) return;
		const std::string turn_id = method == uam::acp_methods::kTurnCompleted
		    ? JsonDiagnosticStringValue(JsonObjectValue(params, "turn"), "id")
		    : JsonDiagnosticStringValue(params, "turnId");
		if (method != uam::acp_methods::kTurnStarted && !session.codex_turn_id.empty() &&
		    !turn_id.empty() && turn_id != session.codex_turn_id) return;
	}
	const bool permission_request = method == uam::acp_methods::kItemCommandExecutionRequestApproval ||
	                                method == uam::acp_methods::kItemFileChangeRequestApproval ||
	                                method == uam::acp_methods::kItemPermissionsRequestApproval;
	if ((permission_request || method == uam::acp_methods::kItemToolRequestUserInput || method == uam::acp_methods::kMcpServerElicitationRequest) &&
	    ReplayPersistedInteractionResponseIfMatched(app, session, chat, message))
		return;
	const bool pending_cancel = uam::AcpSessionHasPendingCancel(session);
	if (method == "guardianWarning")
	{
		if (session.codex_thread_id.empty() || JsonDiagnosticStringValue(params, "threadId") != session.codex_thread_id) return;
		const std::string warning = JsonDiagnosticStringValue(params, "message");
		if (warning.empty()) return;
		const bool sensitive = uam::sensitive::LooksSensitiveText(warning);
		AppendAcpDiagnostic(session, "permission_review", sensitive ? "native_review_warning_redacted" : "native_review_warning",
		    method, "", false, 0, sensitive ? std::string{} : CapDiagnosticString(warning, 512));
		return;
	}
	if (method == "thread/settings/updated")
	{
		if (session.codex_thread_id.empty() || JsonDiagnosticStringValue(params, "threadId") != session.codex_thread_id) return;
		session.codex_approvals_reviewer = uam::codex::NormalizeApprovalsReviewer(JsonDiagnosticStringValue(JsonObjectValue(params, "threadSettings"), "approvalsReviewer"));
		return;
	}
	const bool cancel_boundary = pending_cancel &&
	    (method == uam::acp_methods::kTurnStarted || method == uam::acp_methods::kTurnCompleted);
	const bool native_goal_turn = CodexGoalOwnsNativeTurn(session, chat, JsonDiagnosticStringValue(params, "threadId"));
	// A queued steer keeps the session active, but late output still belongs to the cancelled turn.
	// Keep its lifecycle notifications so a deferred interrupt can be sent and settled normally.
	if (!permission_request && method != uam::acp_methods::kItemToolRequestUserInput &&
	    ((!uam::AcpSessionHasActiveTurn(session) && !native_goal_turn) || pending_cancel) && !cancel_boundary &&
	    (method.rfind("item/", 0) == 0 || method.rfind("turn/", 0) == 0 || method == uam::acp_methods::kError))
	{
		return;
	}

	if (method == uam::acp_methods::kTurnStarted)
	{
		if (native_goal_turn &&
			session.codex_turn_id.empty() && session.codex_goal_initial_turn_request_id == 0 && session.prompt_request_id == 0 && session.queued_prompt.empty())
		{
			// Native goals own subsequent turns; do not reuse the previous answer's message indices.
			session.processing = true;
			session.current_assistant_message_index = -1;
			session.turn_first_user_message_index = -1;
			session.turn_user_message_index = -1;
			session.turn_assistant_message_index = -1;
			session.turn_serial += 1;
			chat.last_stop_reason.clear(); // A new turn must not inherit the previous turn's stop reason.
			session.goal_command_revision = chat.goal_command_revision;
			session.turn_started_time_s = GetAppTimeSeconds();
			session.last_runtime_activity_time_s = session.turn_started_time_s;
			ResetAcpTurnStreamState(session);
		}
		// Codex marks live turns explicitly; an answer may repeat resumed history.
		session.assistant_replay_prefixes.clear();
		session.load_history_replay_updates.clear();
		const nlohmann::json turn = JsonObjectValue(params, "turn");
		if (turn.is_object())
		{
			session.codex_turn_id = JsonDiagnosticStringValueOr(turn, "id", session.codex_turn_id);
			if (session.codex_goal_native_active && !session.codex_goal_initial_turn_id.empty() &&
				session.codex_turn_id != session.codex_goal_initial_turn_id && native_goal_turn)
				session.codex_goal_auto_continuation_observed = true;
		}
		session.lifecycle_state = kAcpLifecycleProcessing;
		(void)SendDeferredCodexInterruptIfReady(app, session, chat);
		return;
	}
	if (method == uam::acp_methods::kTurnCompleted)
	{
		if (session.manual_compaction_pending)
		{
			const nlohmann::json turn = JsonObjectValue(params, "turn");
			// Ignore a previous turn's late completion until the maintenance turn starts.
			if (session.codex_turn_id.empty() || JsonDiagnosticStringValue(turn, "id") != session.codex_turn_id) return;
			const nlohmann::json error = JsonObjectValue(turn, "error");
			if (uam::acp_statuses::IsFailedStatus(JsonDiagnosticStringValue(turn, "status")) || !error.empty())
				session.last_error = CodexTurnErrorMessage(error);
			std::erase_if(session.pending_request_methods, [](const std::pair<const int, std::string>& request)
			{
				return request.second == uam::acp_methods::kThreadCompactStart;
			});
			session.pending_request_methods.erase(session.cancel_request_id);
			session.manual_compaction_pending = false;
			session.context_compaction_in_progress = false;
			session.processing = false;
			session.inactivity_timeout_pending = false;
			session.cancel_requested_time_s = 0.0;
			session.cancel_requested = false;
			session.cancel_request_id = 0;
			session.codex_turn_id.clear();
			session.lifecycle_state = kAcpLifecycleReady;
			// A maintenance operation must not complete a goal or checkpoint a user turn.
			(void)DrainNextQueuedAcpUserPrompt(app, session, chat);
			return;
		}

		const bool completed_cancelled_turn = uam::AcpSessionHasPendingCancel(session);
		if (completed_cancelled_turn && session.inactivity_timeout_pending)
		{
			FinalizeAcpTurnInactivityTimeout(app, session, chat);
			if (browser)
			{
				uam::PushStreamDone(browser, chat.id);
			}
			return;
		}
		if (completed_cancelled_turn)
		{
			session.pending_request_methods.erase(session.cancel_request_id);
			session.cancel_request_id = 0;
			session.cancel_requested = false;
			session.cancel_requested_time_s = 0.0;
		}
		const nlohmann::json turn = JsonObjectValue(params, "turn");
		const nlohmann::json error = JsonObjectValue(turn, "error");
		const std::string turn_status = JsonDiagnosticStringValue(turn, "status");
		if (!completed_cancelled_turn && ((error.is_object() && !error.empty()) || uam::acp_statuses::IsFailedStatus(turn_status)))
		{
			nlohmann::json error_params = {
			    {"willRetry", false},
			    {"threadId", JsonDiagnosticStringValue(params, "threadId")},
			    {"turnId", JsonDiagnosticStringValue(params, "turnId")},
			};
			if (JsonDiagnosticStringValue(error_params, "turnId").empty() && turn.is_object())
			{
				error_params["turnId"] = JsonDiagnosticStringValue(turn, "id");
			}
			const nlohmann::json normalized_error = error.is_object() ? error : nlohmann::json::object();
			const std::string error_message = CodexTurnErrorMessage(normalized_error);
			const std::string detail = CodexTurnErrorDetails(session, error_params, normalized_error);
			AppendAcpDiagnostic(session, "notification", "codex_turn_completed_error", method, "", false, 0, error_message, detail);
			(void)FinalizeActiveAcpToolCallsAsFailed(chat, session);
			AcpFailureDetails failure;
			failure.method = method;
			failure.message = error_message;
			failure.has_detail = !detail.empty();
			FailAcpTurnOrSession(session, &chat,
			                     FormatAcpFailureMessage(session, failure));
			SaveChatQuietly(app, chat);
			MarkAcpChatUnseenIfBackground(app, chat);
			return;
		}
		if (!completed_cancelled_turn)
		{
			(void)SyncAcpToolCallsToAssistantMessage(chat, session, true);
		}
		if (!completed_cancelled_turn && turn_status == "completed" && !session.codex_turn_id.empty() &&
		    JsonDiagnosticStringValue(params, "threadId") == session.codex_thread_id && JsonDiagnosticStringValue(turn, "id") == session.codex_turn_id)
		{
			if (turn.contains("id") && turn["id"].is_string())
				ManagedParentContinuationService::ObserveNormalCompletion(app, session, chat, turn["id"].get<std::string>());
			RecordCompletedAcpPromptRecoveries(app, session, chat);
			// codex_turn_id follows every turn/started, including a native goal's own turn. Only the turn that this
			// prompt's turn/start reply named, in this UAM turn, is the prompt's completion.
			if (!session.codex_origin_rpc_turn_id.empty() && JsonDiagnosticStringValue(turn, "id") == session.codex_origin_rpc_turn_id &&
			    session.codex_origin_rpc_turn_serial == session.turn_serial) (void)ConfirmTurnInputReceived(session, chat);
		}
		CompletePromptTurnAndHandleGoalLoop(app, session, chat, kAcpLifecycleReady, browser, !completed_cancelled_turn);
		StartPendingCodexNativeGoalTurn(app, session, chat);
		if (!completed_cancelled_turn && CodexGoalOwnsNativeTurn(session, chat, session.session_id))
		{
			session.processing = true;
			session.lifecycle_state = kAcpLifecycleProcessing;
		}
		if (browser)
		{
			uam::PushStreamDone(browser, chat.id);
		}
		SaveChatQuietly(app, chat);
		MarkAcpChatUnseenIfBackground(app, chat);
		return;
	}
	if (method == uam::acp_methods::kItemAgentMessageDelta)
	{
		const std::string item_id = JsonDiagnosticStringValue(params, "itemId");
		const std::string delta = CodexStreamedAgentMessageDelta(session, item_id, JsonDiagnosticStringValue(params, "delta"));
		const std::string appended = AppendCodexAgentMessageText(chat, session, item_id, delta);
		if (browser && !appended.empty())
		{
			uam::PushStreamToken(browser, chat.id, session.current_assistant_message_index, appended);
		}
		ScheduleChatSave(app, chat, 0.5, true);
		return;
	}
	if (method == uam::acp_methods::kItemReasoningTextDelta)
	{
		const std::string delta = JsonDiagnosticStringValue(params, "delta");
		if (AppendCodexReasoningThought(chat, session, JsonDiagnosticStringValue(params, "itemId"), "Reasoning", delta, JsonIntValueOr(params, "contentIndex", -1), true))
		{
			ScheduleChatSave(app, chat, 0.5, true);
		}
		return;
	}
	if (method == uam::acp_methods::kItemReasoningSummaryTextDelta)
	{
		const std::string delta = JsonDiagnosticStringValue(params, "delta");
		if (AppendCodexReasoningThought(chat, session, JsonDiagnosticStringValue(params, "itemId"), "Summary", delta, JsonIntValueOr(params, "summaryIndex", -1), true))
		{
			ScheduleChatSave(app, chat, 0.5, true);
		}
		return;
	}
	if (method == uam::acp_methods::kItemReasoningSummaryPartAdded)
	{
		return;
	}
	if (method == uam::acp_methods::kItemPlanDelta)
	{
		const std::string item_id = JsonDiagnosticStringValue(params, "itemId");
		if (item_id.empty())
		{
			return;
		}
		AcpPlanEntryState* entry = nullptr;
		for (AcpPlanEntryState& existing : session.plan_entries)
		{
			if (existing.priority == item_id)
			{
				entry = &existing;
				break;
			}
		}
		if (entry == nullptr)
		{
			AcpPlanEntryState created;
			created.priority = item_id;
			created.status = uam::acp_statuses::kPending;
			session.plan_entries.push_back(std::move(created));
			entry = &session.plan_entries.back();
		}
		entry->content += JsonDiagnosticStringValue(params, "delta");
		AppendPlanTurnEventIfNeeded(session);
		(void)SyncAcpPlanToAssistantMessage(chat, session, true);
		ScheduleChatSave(app, chat, 0.0);
		return;
	}
	if (method == uam::acp_methods::kTurnPlanUpdated)
	{
		session.plan_summary = JsonDiagnosticStringValue(params, "explanation");
		const nlohmann::json plan = JsonArrayValue(params, "plan");
		if (plan.is_array())
		{
			session.plan_entries.clear();
			for (const nlohmann::json& step : plan)
			{
				if (!step.is_object())
				{
					continue;
				}
				AcpPlanEntryState entry;
				entry.content = JsonDiagnosticStringValue(step, "step");
				entry.status = JsonDiagnosticStringValue(step, "status");
				session.plan_entries.push_back(std::move(entry));
			}
		}
		AppendPlanTurnEventIfNeeded(session);
		if (SyncAcpPlanToAssistantMessage(chat, session, true))
		{
			ScheduleChatSave(app, chat, 0.0);
		}
		return;
	}
	if (method == "thread/compacted")
	{
		session.context_compaction_in_progress = false;
		const std::string prefix = "codex-compaction:" + JsonDiagnosticStringValue(params, "turnId") + ":";
		if (std::ranges::none_of(session.turn_events, [&prefix](const AcpTurnEventState& event)
		    { return event.type == "context_compaction" && event.request_id_json.starts_with(prefix); }))
			AppendContextCompactionEvent(app, session, chat, "", prefix);
		return;
	}
	if (uam::acp_methods::IsCodexItemLifecycleMethod(method))
	{
		const nlohmann::json item = JsonObjectValue(params, "item");
		if (JsonDiagnosticStringValue(item, "type") == "contextCompaction")
		{
			session.context_compaction_in_progress = method == "item/started";
			if (method == "item/completed")
			{
				const std::string prefix = "codex-compaction:" + JsonDiagnosticStringValue(params, "turnId") + ":";
				const std::string identity = prefix + JsonDiagnosticStringValue(item, "id");
				for (AcpTurnEventState& event : session.turn_events)
					if (event.type == "context_compaction" && event.request_id_json == prefix) event.request_id_json = identity;
				AppendContextCompactionEvent(app, session, chat, JsonDiagnosticStringValue(item, "summary"), identity);
			}
			return;
		}
		HandleCodexToolItem(session, chat, item, method == uam::acp_methods::kItemCompleted,
		    !session.codex_thread_id.empty() && JsonDiagnosticStringValue(params, "threadId") == session.codex_thread_id);
		ScheduleChatSave(app, chat, 0.0);
		return;
	}
	if (uam::acp_methods::IsCodexToolOutputDeltaMethod(method))
	{
		const std::string item_id = JsonDiagnosticStringValue(params, "itemId");
		if (!item_id.empty())
		{
			AcpToolCallState& tool_call = UpsertToolCall(session, item_id);
			const bool is_file_change = uam::acp_methods::IsCodexFileChangeOutputDeltaMethod(method);
			if (tool_call.title.empty())
			{
				tool_call.title = is_file_change ? "File changes" : "Command output";
			}
			if (tool_call.kind.empty())
			{
				tool_call.kind = is_file_change ? uam::acp_tool_items::kFileChange : uam::acp_tool_items::kCommandExecution;
			}
			if (tool_call.status.empty())
			{
				tool_call.status = uam::acp_statuses::kRunning;
			}
			tool_call.content += JsonDiagnosticStringValue(params, "delta");
			AppendToolTurnEventIfNeeded(session, item_id);
			(void)SyncAcpToolCallsToAssistantMessage(chat, session, false);
			ScheduleChatSave(app, chat, 0.5, true);
		}
		return;
	}
	if (method == uam::acp_methods::kItemCommandExecutionRequestApproval)
	{
		HandleCodexPendingPermission(app, session, chat, message, uam::acp_permissions::kCodexCommandRequestKind);
		return;
	}
	if (method == uam::acp_methods::kItemFileChangeRequestApproval)
	{
		HandleCodexPendingPermission(app, session, chat, message, uam::acp_permissions::kCodexFileRequestKind);
		return;
	}
	if (method == uam::acp_methods::kItemPermissionsRequestApproval)
	{
		HandleCodexPendingPermission(app, session, chat, message, uam::acp_permissions::kCodexPermissionsRequestKind);
		return;
	}
	if (method == uam::acp_methods::kMcpServerElicitationRequest)
	{
		HandleCodexMcpElicitation(app, session, chat, message);
		return;
	}
	if (method == uam::acp_methods::kItemToolRequestUserInput)
	{
		HandleCodexUserInputRequest(session, message);
		(void)SyncAcpToolCallsToAssistantMessage(chat, session, false);
		(void)SyncCurrentAssistantMessageBlocksFromTurnEvents(chat, session);
		SaveChatQuietly(app, chat);
		return;
	}
	if (method == uam::acp_methods::kError)
	{
		const nlohmann::json error = JsonObjectValue(params, "error");
		const std::string error_message = CodexTurnErrorMessage(error);
		const std::string detail = CodexTurnErrorDetails(session, params, error);
		const bool will_retry = JsonBooleanValueOr(params, "willRetry", false);
		AppendAcpDiagnostic(session, "notification", will_retry ? "codex_turn_error_retrying" : "codex_turn_error", method, "", false, 0, error_message, detail);
		if (will_retry)
		{
			session.lifecycle_state = kAcpLifecycleProcessing;
			return;
		}
		AcpFailureDetails failure;
		failure.method = "turn";
		failure.message = error_message;
		failure.has_detail = !detail.empty();
		if (session.manual_compaction_pending)
		{
			// A streamed error precedes turn/completed; keep maintenance ownership until then.
			session.last_error = FormatAcpFailureMessage(session, failure);
			session.lifecycle_state = kAcpLifecycleError;
			MarkAcpChatUnseenIfBackground(app, chat);
			return;
		}
		(void)FinalizeActiveAcpToolCallsAsFailed(chat, session);
		FailAcpTurnOrSession(session, &chat,
		                     FormatAcpFailureMessage(session, failure));
		SaveChatQuietly(app, chat);
		MarkAcpChatUnseenIfBackground(app, chat);
		return;
	}
	if (method == uam::acp_methods::kThreadTokenUsageUpdated)
	{
		HandleCodexTokenUsageUpdated(session, params);
		return;
	}
	if (method == uam::acp_methods::kAccountRateLimitsUpdated)
	{
		HandleCodexRateLimitsUpdated(session, params);
		return;
	}
	if (uam::acp_methods::IsIgnoredCodexAppServerMethod(method))
	{
		return;
	}

	if (uam::nlohmann_json::FindField(message, "id") != nullptr)
	{
		const nlohmann::json request_id = JsonRpcIdOrNull(message);
		AppendAcpDiagnostic(session, "request", "unsupported_method", method, JsonRpcIdToStableString(request_id), true, -32601, "UAM Codex app-server client does not implement method: " + method);
		SendJsonRpcError(session, request_id, -32601, "UAM Codex app-server client does not implement method: " + method);
	}
}

} // namespace uam::acp_detail
