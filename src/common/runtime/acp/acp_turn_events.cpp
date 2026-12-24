#include "common/runtime/acp/acp_session_internal.h"

#include "common/runtime/acp/acp_stream_types.h"
#include "common/provider/provider_ids.h"
#include "common/chat/html_view.h"

#include <algorithm>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace uam::acp_detail
{

void AppendContextCompactionEvent(AppState& app, AcpSessionState& session, ChatSession& chat, const std::string& summary, const std::string& identity, int64_t tokens_before, int64_t tokens_after)
{
	session.context_compaction_in_progress = false;
	for (AcpTurnEventState& event : session.turn_events)
	{
		if (event.type == "context_compaction" && !identity.empty() && event.request_id_json == identity)
		{
			if (!summary.empty()) event.text = summary;
			if (tokens_before >= 0) event.compaction_tokens_before = tokens_before;
			if (tokens_after >= 0) event.compaction_tokens_after = tokens_after;
			SyncCurrentAssistantMessageBlocksFromTurnEvents(chat, session);
			ScheduleChatSave(app, chat, 0.0);
			return;
		}
	}
	AcpTurnEventState event;
	event.type = "context_compaction";
	event.text = summary;
	event.request_id_json = identity;
	event.compaction_tokens_before = tokens_before;
	event.compaction_tokens_after = tokens_after;
	session.turn_events.push_back(std::move(event));
	EnsureAssistantMessage(chat, session);
	SyncCurrentAssistantMessageBlocksFromTurnEvents(chat, session);
	ScheduleChatSave(app, chat, 0.0);
}

void AppendReplacementSessionEvent(AcpSessionState& session, ChatSession& chat)
{
	AcpTurnEventState event;
	event.type = "session_replaced";
	event.text = std::string(RuntimeDisplayName(session)) + " no longer has this conversation. Continuing in a new session from UAM's saved copy.";
	session.turn_events.push_back(std::move(event));
	EnsureAssistantMessage(chat, session);
	SyncCurrentAssistantMessageBlocksFromTurnEvents(chat, session);
}

bool MessageBlocksEqual(const std::vector<MessageBlock>& lhs, const std::vector<MessageBlock>& rhs)
{
	if (lhs.size() != rhs.size())
	{
		return false;
	}
	for (std::size_t i = 0; i < lhs.size(); ++i)
	{
		if (lhs[i].type != rhs[i].type || lhs[i].text != rhs[i].text || lhs[i].tool_call_id != rhs[i].tool_call_id || lhs[i].request_id_json != rhs[i].request_id_json || lhs[i].title != rhs[i].title || lhs[i].compaction_tokens_before != rhs[i].compaction_tokens_before || lhs[i].compaction_tokens_after != rhs[i].compaction_tokens_after)
		{
			return false;
		}
	}
	return true;
}

bool PersistableTurnEvent(const AcpTurnEventState& event)
{
	if (event.type == "context_compaction" || event.type == "context_compaction_interrupted" || event.type == "session_replaced") return true;
	if (event.type == uam::html_view::kBlockType) return !event.text.empty() && !event.request_id_json.empty();
	if (event.type == "context_compaction_summary") return !event.text.empty() && event.request_id_json.starts_with("opencode-message:");
	if (uam::acp_stream_types::IsTextTurnEventType(event.type))
	{
		return !event.text.empty();
	}
	if (event.type == uam::acp_stream_types::kTurnEventToolCall)
	{
		return !event.tool_call_id.empty();
	}
	if (event.type == uam::acp_stream_types::kTurnEventPermissionRequest)
	{
		return !event.request_id_json.empty();
	}
	if (event.type == uam::acp_stream_types::kTurnEventUserInputRequest)
	{
		return !event.request_id_json.empty();
	}
	return event.type == uam::acp_stream_types::kTurnEventPlan;
}

bool CanMergeTurnEventWithLastBlock(const AcpTurnEventState& event, const std::vector<MessageBlock>& blocks)
{
	return (uam::acp_stream_types::IsTextTurnEventType(event.type) || event.type == "context_compaction_summary") && !blocks.empty() &&
	    blocks.back().type == event.type && blocks.back().request_id_json == event.request_id_json;
}

namespace
{
	MessageBlock MessageBlockFromTurnEvent(const AcpTurnEventState& event)
	{
		MessageBlock block;
		block.type = event.type;
		block.text = event.text;
		block.tool_call_id = event.tool_call_id;
		block.request_id_json = event.request_id_json;
		block.title = event.title;
		block.compaction_tokens_before = event.compaction_tokens_before;
		block.compaction_tokens_after = event.compaction_tokens_after;
		return block;
	}
}

std::vector<MessageBlock> MessageBlocksFromTurnEvents(const AcpSessionState& session)
{
	std::vector<MessageBlock> blocks;
	blocks.reserve(session.turn_events.size());
	// One block per tool call and per request, however often its event is repeated.
	std::set<std::pair<std::string_view, std::string_view>> shown;
	for (const AcpTurnEventState& event : session.turn_events)
	{
		if (!PersistableTurnEvent(event))
		{
			continue;
		}

		if (CanMergeTurnEventWithLastBlock(event, blocks))
		{
			blocks.back().text += event.text;
			continue;
		}

		const bool tool_call = event.type == uam::acp_stream_types::kTurnEventToolCall;
		if (tool_call || event.type == uam::acp_stream_types::kTurnEventPermissionRequest || event.type == uam::acp_stream_types::kTurnEventUserInputRequest)
			if (!shown.emplace(event.type, tool_call ? event.tool_call_id : event.request_id_json).second) continue;

		blocks.push_back(MessageBlockFromTurnEvent(event));
	}
	return blocks;
}

void AppendTurnTextToMessageBlocks(Message& message, const AcpSessionState& session, const std::string& text)
{
	const AcpTurnEventState& event = session.turn_events.back();
	if (!PersistableTurnEvent(event)) return;
	if (CanMergeTurnEventWithLastBlock(event, message.blocks)) message.blocks.back().text += text;
	else message.blocks.push_back(MessageBlockFromTurnEvent(event));
}

namespace
{
	void RestoreToolCallsFromMessage(AcpSessionState& session, const Message& message, int owner)
	{
		for (const ToolCall& tool_call : message.tool_calls)
		{
			if (!tool_call.id.empty() && owner >= 0)
			{
				const std::pair<std::unordered_map<std::string, int>::iterator, bool> inserted = session.tool_call_message_indices.emplace(tool_call.id, owner);
				if (!inserted.second)
				{
					inserted.first->second = -1; // Duplicate IDs have no unambiguous transcript owner.
					continue;
				}
			}
			session.tool_calls.push_back({
			    .id = tool_call.id,
			    .title = tool_call.name,
			    .kind = tool_call.kind.empty() ? tool_call.name : tool_call.kind,
			    .status = tool_call.status,
			    .content = tool_call.result_text,
			    .args_json = tool_call.args_json,
			    .is_sub_agent = tool_call.is_sub_agent,
			    .sub_agent_id = tool_call.sub_agent_id,
			    .sub_agent_title = tool_call.sub_agent_title,
			    .approval_status = tool_call.approval_status,
			    .task_id = tool_call.task_id,
			    .child_activity = tool_call.child_activity,
			    .sub_agent_children = tool_call.sub_agent_children,
			    .sub_agent_children_authoritative = tool_call.sub_agent_children_authoritative,
			    // A call still open after a reattach holds the turn from the reattach; its real start is unknown.
			    .stream_watch_started_s = uam::acp_statuses::IsActiveStatus(tool_call.status) ? GetAppTimeSeconds() : -1.0,
			    .stream_watch_observed = true, // Restored history is never new loop evidence after a reattach.
			});
			if (AcpToolCallState& restored = session.tool_calls.back(); restored.stream_watch_started_s > 0.0)
				restored.declared_timeout_s = ProviderRuntimeRegistry::ResolveById(session.provider_id)
				    .AcpToolDeclaredTimeoutSeconds(restored.kind, nlohmann::json::parse(restored.args_json, nullptr, false));
		}
	}
}

void RestoreTurnEventsFromMessageBlocks(AcpSessionState& session, const Message& message)
{
	session.tool_calls.clear();
	session.tool_call_message_indices.clear();
	session.tool_calls.reserve(message.tool_calls.size());
	RestoreToolCallsFromMessage(session, message, session.current_assistant_message_index);
	session.turn_events.clear();
	session.turn_events.reserve(message.blocks.empty()
	                                ? message.tool_calls.size() + 2
	                                : message.blocks.size());
	if (message.blocks.empty())
	{
		if (!message.thoughts.empty())
		{
			session.turn_events.push_back(
			    {.type = uam::acp_stream_types::kTurnEventThought,
			     .text = message.thoughts});
		}
		for (const ToolCall& tool_call : message.tool_calls)
		{
			session.turn_events.push_back(
			    {.type = uam::acp_stream_types::kTurnEventToolCall,
			     .tool_call_id = tool_call.id});
		}
		if (!message.content.empty())
		{
			session.turn_events.push_back(
			    {.type = uam::acp_stream_types::kTurnEventAssistantText,
			     .text = message.content});
		}
		return;
	}
	for (const MessageBlock& block : message.blocks)
	{
		AcpTurnEventState event;
		event.type = block.type;
		event.text = block.text;
		event.tool_call_id = block.tool_call_id;
		event.request_id_json = block.request_id_json;
		event.title = block.title;
		event.compaction_tokens_before = block.compaction_tokens_before;
		event.compaction_tokens_after = block.compaction_tokens_after;
		session.turn_events.push_back(std::move(event));
	}
}

void RestoreRemoteAcpTranscript(AcpSessionState& session, const ChatSession& chat)
{
	int last_user = -1;
	int last_assistant = -1;
	int start = chat.remote_turn_user_message_index;
	const bool valid_anchor = start >= 0 && start < static_cast<int>(chat.messages.size()) &&
	    chat.messages[static_cast<std::size_t>(start)].role == MessageRole::User;
	if (!valid_anchor) start = -1;
	for (int index = std::max(0, start); index < static_cast<int>(chat.messages.size()); ++index)
	{
		const Message& message = chat.messages[static_cast<std::size_t>(index)];
		if (message.role == MessageRole::User)
		{
			last_user = index;
			if (index > start && !message.priority_steer) start = index;
		}
	}
	// Legacy saves have no proof that earlier steers belong to this active turn.
	if (!valid_anchor) start = last_user;
	if (start < 0) start = last_user;
	session.turn_user_message_index = start;
	session.current_assistant_message_index = -1;
	session.turn_assistant_message_index = -1;
	session.tool_calls.clear();
	session.tool_call_message_indices.clear();
	session.turn_events.clear();
	if (start < 0) return;
	for (int index = start + 1; index < static_cast<int>(chat.messages.size()); ++index)
		if (chat.messages[static_cast<std::size_t>(index)].role == MessageRole::Assistant) last_assistant = index;
	session.turn_assistant_message_index = last_assistant;
	if (last_assistant > last_user)
	{
		session.current_assistant_message_index = last_assistant;
		RestoreTurnEventsFromMessageBlocks(session, chat.messages[static_cast<std::size_t>(last_assistant)]);
	}
	for (int index = start + 1; index < static_cast<int>(chat.messages.size()); ++index)
	{
		const Message& message = chat.messages[static_cast<std::size_t>(index)];
		if (message.role == MessageRole::Assistant && index != session.current_assistant_message_index)
			RestoreToolCallsFromMessage(session, message, index);
	}
}

bool SyncMessageBlocksFromTurnEvents(Message& message, const AcpSessionState& session)
{
	if (session.turn_events.empty())
	{
		return false;
	}

	std::vector<MessageBlock> blocks = MessageBlocksFromTurnEvents(session);
	if (blocks.empty() || MessageBlocksEqual(message.blocks, blocks))
	{
		return false;
	}

	message.blocks = std::move(blocks);
	return true;
}

Message* CurrentAssistantMessage(ChatSession& chat, const AcpSessionState& session)
{
	const int index = session.current_assistant_message_index;
	if (index < 0 || index >= static_cast<int>(chat.messages.size()))
	{
		return nullptr;
	}

	Message& message = chat.messages[static_cast<std::size_t>(index)];
	return message.role == MessageRole::Assistant ? &message : nullptr;
}

const Message* CurrentAssistantMessage(const ChatSession& chat, const AcpSessionState& session)
{
	const int index = session.current_assistant_message_index;
	if (index < 0 || index >= static_cast<int>(chat.messages.size()))
	{
		return nullptr;
	}

	const Message& message = chat.messages[static_cast<std::size_t>(index)];
	return message.role == MessageRole::Assistant ? &message : nullptr;
}

bool SyncCurrentAssistantMessageBlocksFromTurnEvents(ChatSession& chat, AcpSessionState& session)
{
	Message* message = CurrentAssistantMessage(chat, session);
	if (message == nullptr)
	{
		return false;
	}

	if (SyncMessageBlocksFromTurnEvents(*message, session))
	{
		chat.updated_at = AcpTimestampNow();
		return true;
	}
	return false;
}

void AppendAssistantTextTurnEvent(AcpSessionState& session, const std::string& chunk, const std::string& identity)
{
	const bool summary = provider_ids::NormalizeCliProviderAlias(session.provider_id) == provider_ids::kOpenCodeCli && identity.starts_with("opencode-message:") &&
	    std::ranges::any_of(session.turn_events.items(), [&](const AcpTurnEventState& event)
	    { return event.type == "context_compaction_summary" && event.request_id_json == identity; });
	const std::string type = summary ? "context_compaction_summary" : uam::acp_stream_types::kTurnEventAssistantText;
	if (!summary) session.stream_watch.ObserveText(stream_watch::Channel::Text, chunk);
	if (!session.turn_events.empty() && session.turn_events.back().type == type &&
	    session.turn_events.back().request_id_json == identity)
	{
		session.turn_events.back().text += chunk;
		return;
	}

	AcpTurnEventState event;
	event.type = type;
	event.text = chunk;
	event.request_id_json = identity;
	session.turn_events.push_back(std::move(event));
}

bool AppendThoughtTurnEvent(AcpSessionState& session, const std::string& chunk)
{
	if (chunk.empty())
	{
		return false;
	}
	session.stream_watch.ObserveText(stream_watch::Channel::Thought, chunk);

	if (!session.turn_events.empty() && session.turn_events.back().type == uam::acp_stream_types::kTurnEventThought)
	{
		session.turn_events.back().text += chunk;
		return false;
	}

	AcpTurnEventState event;
	event.type = uam::acp_stream_types::kTurnEventThought;
	event.text = chunk;
	session.turn_events.push_back(std::move(event));
	return true;
}

bool HasTurnToolEvent(const AcpSessionState& session, const std::string& tool_call_id)
{
	return std::ranges::any_of(session.turn_events, [&](const AcpTurnEventState& event) { return event.type == uam::acp_stream_types::kTurnEventToolCall && event.tool_call_id == tool_call_id; });
}

void AppendToolTurnEventIfNeeded(AcpSessionState& session, const std::string& tool_call_id)
{
	if (tool_call_id.empty() || HasTurnToolEvent(session, tool_call_id))
	{
		return;
	}
	const std::unordered_map<std::string, int>::const_iterator owner = session.tool_call_message_indices.find(tool_call_id);
	if (owner != session.tool_call_message_indices.end() &&
	    owner->second != session.current_assistant_message_index) return;

	AcpTurnEventState event;
	event.type = uam::acp_stream_types::kTurnEventToolCall;
	event.tool_call_id = tool_call_id;
	session.turn_events.push_back(std::move(event));
}

void AppendPermissionTurnEventIfNeeded(AcpSessionState& session, const std::string& request_id_json, const std::string& tool_call_id)
{
	if (request_id_json.empty())
	{
		return;
	}

	const bool exists = std::ranges::any_of(session.turn_events, [&](const AcpTurnEventState& event) { return event.type == uam::acp_stream_types::kTurnEventPermissionRequest && event.request_id_json == request_id_json; });
	if (exists)
	{
		return;
	}

	if (!tool_call_id.empty())
	{
		AppendToolTurnEventIfNeeded(session, tool_call_id);
	}

	AcpTurnEventState event;
	event.type = uam::acp_stream_types::kTurnEventPermissionRequest;
	event.request_id_json = request_id_json;
	event.tool_call_id = tool_call_id;
	session.turn_events.push_back(std::move(event));
}

void AppendUserInputTurnEventIfNeeded(AcpSessionState& session, const std::string& request_id_json, const std::string& item_id)
{
	if (request_id_json.empty())
	{
		return;
	}

	const bool exists = std::ranges::any_of(session.turn_events, [&](const AcpTurnEventState& event) { return event.type == uam::acp_stream_types::kTurnEventUserInputRequest && event.request_id_json == request_id_json; });
	if (exists)
	{
		return;
	}

	AcpTurnEventState event;
	event.type = uam::acp_stream_types::kTurnEventUserInputRequest;
	event.request_id_json = request_id_json;
	event.tool_call_id = item_id;
	session.turn_events.push_back(std::move(event));
}

void AppendPlanTurnEventIfNeeded(AcpSessionState& session)
{
	const bool exists = std::ranges::any_of(session.turn_events, [](const AcpTurnEventState& event) { return event.type == uam::acp_stream_types::kTurnEventPlan; });
	if (exists)
	{
		return;
	}

	AcpTurnEventState event;
	event.type = uam::acp_stream_types::kTurnEventPlan;
	session.turn_events.push_back(std::move(event));
}

} // namespace uam::acp_detail

namespace uam
{

bool AppendAcpHtmlView(AcpSessionState& session, ChatSession& chat, const std::string& view_id, const std::string& title, const std::string& html)
{
	if (view_id.empty() || html.empty()) return false;
	if (std::ranges::any_of(session.turn_events, [&](const AcpTurnEventState& event) { return event.type == html_view::kBlockType && event.request_id_json == view_id; }))
		return false;
	AcpTurnEventState event;
	event.type = std::string(html_view::kBlockType);
	event.text = html;
	event.request_id_json = view_id;
	event.title = title;
	session.turn_events.push_back(std::move(event));
	acp_detail::EnsureAssistantMessage(chat, session);
	(void)acp_detail::SyncCurrentAssistantMessageBlocksFromTurnEvents(chat, session);
	return true;
}

void RemoveAcpHtmlView(AcpSessionState& session, ChatSession& chat, const std::string& view_id)
{
	session.turn_events.erase_if([&](const AcpTurnEventState& event) { return event.type == html_view::kBlockType && event.request_id_json == view_id; });
	for (Message& message : chat.messages)
		std::erase_if(message.blocks, [&](const MessageBlock& block) { return block.type == html_view::kBlockType && block.request_id_json == view_id; });
}

} // namespace uam
