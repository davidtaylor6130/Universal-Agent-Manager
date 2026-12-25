#include "common/runtime/acp/acp_session_internal.h"

#include "common/runtime/acp/acp_statuses.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <string>
#include <vector>

namespace uam::acp_detail
{

bool ConfirmTurnInputReceived(const AcpSessionState& session, ChatSession& chat)
{
	// Called only where a provider has proved it completed this turn's own prompt. Even then nothing is confirmed
	// while a helper receipt is still owed (the receipt is the only proof for that delivery), for a cancelled turn,
	// or for a prompt that has not left the queue. A stale marker is acceptable; a falsely confirmed loss is not.
	if (!session.processing || session.cancel_requested || uam::AcpSessionHasPendingCancel(session) || !session.queued_prompt.empty() ||
	    !chat.remote_prompt_delivery_id.empty()) return false;
	// A goal turn carries no authored row of its own, and without a recorded first row the turn's rows are not known.
	// A restored internal turn saves no anchor, and the restore then falls back to the last user row: its completion
	// must not confirm that unrelated row.
	if (session.goal_internal_session || !session.goal_turn_kind.empty() || session.turn_first_user_message_index < 0) return false;
	bool changed = false;
	const int last = session.turn_user_message_index;
	// Read through const access: touching the list any other way restamps it even when no row changes.
	const auto& rows = std::as_const(chat).messages;
	for (int index = session.turn_first_user_message_index;
	     index <= last && index < static_cast<int>(rows.size()); ++index)
	{
		const Message& row = rows[static_cast<std::size_t>(index)];
		// A row held back as unsent or removed was not part of what the provider answered.
		if (row.role != MessageRole::User || row.input_write_completed || row.acp_prompt_not_sent || row.acp_prompt_discarded ||
		    !row.native_input_id || !input_provenance::ValidNativeInputId(*row.native_input_id)) continue;
		// Same rule as the helper receipt: an ID shared by two rows identifies neither.
		if (std::ranges::count_if(rows, [&row](const Message& other) { return other.role == MessageRole::User && other.native_input_id == row.native_input_id; }) != 1) continue;
		chat.messages[static_cast<std::size_t>(index)].input_write_completed = true;
		changed = true;
	}
	return changed;
}

Message& EnsureAssistantMessage(ChatSession& chat, AcpSessionState& session)
{
	if (Message* message = CurrentAssistantMessage(chat, session))
	{
		return *message;
	}

	Message message;
	message.role = MessageRole::Assistant;
	message.provider = MessageProviderId(session);
	message.model_id = session.current_model_id;
	message.created_at = AcpTimestampNow();
	chat.messages.push_back(std::move(message));
	session.current_assistant_message_index = static_cast<int>(chat.messages.size()) - 1;
	session.turn_assistant_message_index = session.current_assistant_message_index;
	return chat.messages.back();
}

namespace
{
	/// <summary>The messages are as the last sync left them, and so is the message the turn is writing to.</summary>
	bool MessagesUntouchedSinceSync(const ChatSession& chat, const AcpSessionState& session)
	{
		const AcpSessionState::MessageSyncPoint& point = session.message_sync_point;
		return point.messages != 0 && point.messages == chat.messages.revision() && point.assistant_message_index == session.current_assistant_message_index;
	}

	/// <summary>The current message holds everything the turn has so far, so text that arrives now only has to be appended.</summary>
	bool MessageHoldsTurn(const ChatSession& chat, const AcpSessionState& session)
	{
		return MessagesUntouchedSinceSync(chat, session) && session.current_assistant_message_index >= 0 &&
		    session.message_sync_point.tool_calls.revision == session.tool_calls.revision() && session.message_sync_point.turn_events == session.turn_events.revision();
	}

	/// <summary>Call after the last write of an update, or the next one finds the state touched and compares everything again.</summary>
	void RememberMessageSync(const ChatSession& chat, AcpSessionState& session)
	{
		session.message_sync_point = {session.tool_calls.position(), session.turn_events.revision(), chat.messages.revision(), session.current_assistant_message_index};
		// Blocks no event of this turn accounts for are replaced by the first event that does, not extended.
		const Message* const message = CurrentAssistantMessage(chat, session);
		if (message != nullptr && !message->blocks.empty() && std::ranges::none_of(session.turn_events.items(), PersistableTurnEvent)) session.message_sync_point = {};
	}
}

bool AppendThoughtChunk(ChatSession& chat, AcpSessionState& session, const std::string& chunk)
{
	if (chunk.empty())
	{
		return false;
	}

	const bool holds_turn = MessageHoldsTurn(chat, session);
	const bool starts_new_block = AppendThoughtTurnEvent(session, chunk);
	Message& message = EnsureAssistantMessage(chat, session);
	AppendThoughtText(message.thoughts, chunk, starts_new_block);
	if (holds_turn)
	{
		AppendTurnTextToMessageBlocks(message, session, chunk);
		RememberMessageSync(chat, session);
	}
	else (void)SyncMessageBlocksFromTurnEvents(message, session);
	chat.updated_at = AcpTimestampNow();
	return true;
}

std::string AppendAssistantChunk(ChatSession& chat, AcpSessionState& session, const std::string& chunk, const std::string& identity)
{
	if (chunk.empty())
	{
		return "";
	}

	// Identified native chunks are incremental; explicit load replay was consumed by the caller.
	std::string delta;
	if (identity.empty())
	{
		const Message* const current_message = CurrentAssistantMessage(std::as_const(chat), session);
		const std::string no_text;
		delta = AssistantDeltaForIncomingText(session, current_message == nullptr ? no_text : current_message->content, chunk);
	}
	else delta = chunk;
	if (delta.empty())
	{
		return "";
	}

	const bool holds_turn = MessageHoldsTurn(chat, session);
	Message& message = EnsureAssistantMessage(chat, session);
	if (!session.pending_assistant_thoughts.empty())
	{
		AppendThoughtText(message.thoughts, session.pending_assistant_thoughts, !message.thoughts.empty());
		session.pending_assistant_thoughts.clear();
	}
	message.content += delta;
	if (!holds_turn) (void)SyncAcpToolCallsToAssistantMessage(chat, session, false);
	chat.updated_at = AcpTimestampNow();
	if (session.turn_assistant_message_index < 0)
	{
		session.turn_assistant_message_index = session.current_assistant_message_index;
	}
	AppendAssistantTextTurnEvent(session, delta, identity);
	if (holds_turn) AppendTurnTextToMessageBlocks(message, session, delta);
	else (void)SyncCurrentAssistantMessageBlocksFromTurnEvents(chat, session);
	RememberMessageSync(chat, session);
	// Quarantined summary chunks are saved above, but must not enter the plain-text fast stream.
	const std::vector<AcpTurnEventState>& events = session.turn_events.items();
	return !events.empty() && events.back().type == "context_compaction_summary" ? std::string{} : delta;
}

ToolCall PersistedToolCallFromAcpToolCall(const AcpToolCallState& tool_call)
{
	ToolCall persisted;
	persisted.id = tool_call.id;
	persisted.name = uam::strings::NonEmptyOrFallback(tool_call.title, uam::strings::NonEmptyOrFallback(tool_call.kind, tool_call.id));
	persisted.kind = tool_call.kind;
	persisted.approval_status = tool_call.approval_status;
	persisted.task_id = tool_call.task_id;
	persisted.child_activity = tool_call.child_activity;
	persisted.status = tool_call.status;
	persisted.args_json = tool_call.args_json;
	persisted.result_text = tool_call.content;
	if (!tool_call.permission_review_reason.empty())
	{
		if (!persisted.result_text.empty()) persisted.result_text += "\n\n";
		const std::string& decision = tool_call.permission_review_decision;
		persisted.result_text += decision.starts_with("rule ")
		    ? "Permission rule (" + decision.substr(5) + "): " + tool_call.permission_review_reason
		    : "AI Review (" + decision + "): " + tool_call.permission_review_reason;
	}
	persisted.is_sub_agent = tool_call.is_sub_agent;
	persisted.sub_agent_id = tool_call.sub_agent_id;
	persisted.sub_agent_title = tool_call.sub_agent_title;
	persisted.sub_agent_children = tool_call.sub_agent_children;
	persisted.sub_agent_children_authoritative = tool_call.sub_agent_children_authoritative;
	return persisted;
}

void ApplyPersistedToolCall(AcpToolCallState& tool_call, const ToolCall& persisted)
{
	tool_call.title = persisted.name;
	tool_call.kind = persisted.kind;
	tool_call.status = persisted.status;
	tool_call.args_json = persisted.args_json;
	tool_call.content = persisted.result_text;
	tool_call.is_sub_agent = persisted.is_sub_agent;
	tool_call.sub_agent_id = persisted.sub_agent_id;
	tool_call.sub_agent_title = persisted.sub_agent_title;
	tool_call.sub_agent_children = persisted.sub_agent_children;
	tool_call.sub_agent_children_authoritative = persisted.sub_agent_children_authoritative;
	tool_call.approval_status = persisted.approval_status;
	tool_call.task_id = persisted.task_id;
	tool_call.child_activity = persisted.child_activity;
}

bool SyncAcpToolCallsToAssistantMessage(ChatSession& chat, AcpSessionState& session, bool create_if_missing)
{
	if (session.tool_calls.empty())
	{
		return false;
	}

	bool changed = false;
	bool every_call_placed = true;
	const double now = GetAppTimeSeconds();
	const bool untouched = MessagesUntouchedSinceSync(chat, session);
	const bool blocks_current = untouched && session.message_sync_point.turn_events == session.turn_events.revision();
	// Read without opening either list: a turn's finished tool outputs are neither copied nor compared again for an update
	// of its newest call. The call before the first one opened is looked at once more, because a later call settles it.
	const std::vector<AcpToolCallState>& tool_calls = session.tool_calls.items();
	const std::vector<Message>& messages = chat.messages.items();
	const std::size_t kept = untouched ? session.tool_calls.UnchangedPrefix(session.message_sync_point.tool_calls) : 0;
	for (std::size_t index = kept == 0 ? 0 : kept - 1; index < tool_calls.size(); ++index)
	{
		const AcpToolCallState& tool_call = tool_calls[index];
		if (tool_call.id.empty()) continue;
		// Every provider's tool calls reach this sink. Feed each finished call to the stream watch once, after a later
		// call has started, so a result that arrives in a later update is the one hashed.
		const bool finished = !uam::strings::IsBlank(tool_call.status) && !uam::acp_statuses::IsActiveStatus(tool_call.status);
		// The start also bounds an open call for the turn inactivity decision, so a call restored on reattach is stamped too.
		if (tool_call.stream_watch_started_s == 0.0) session.tool_calls[index].stream_watch_started_s = finished ? -1.0 : now;
		if (!tool_call.stream_watch_observed)
		{
			if (finished && tool_call.stream_watch_finished_s == 0.0) session.tool_calls[index].stream_watch_finished_s = now;
			if (finished && index + 1 < tool_calls.size())
			{
				session.tool_calls[index].stream_watch_observed = true;
				const double duration = tool_call.stream_watch_started_s < 0.0 ? -1.0 : tool_call.stream_watch_finished_s - tool_call.stream_watch_started_s;
				session.stream_watch.ObserveTool(uam::strings::NonEmptyOrFallback(tool_call.title, tool_call.kind), tool_call.args_json, tool_call.content,
				                                 duration, tool_call.stream_watch_finished_s);
			}
		}
		int owner_index = -1;
		if (const auto owner = session.tool_call_message_indices.find(tool_call.id); owner != session.tool_call_message_indices.end())
		{
			owner_index = owner->second;
			if (owner_index < 0 || owner_index >= static_cast<int>(messages.size()) ||
			    messages[static_cast<std::size_t>(owner_index)].role != MessageRole::Assistant) continue;
		}
		else
		{
			if (CurrentAssistantMessage(std::as_const(chat), session) == nullptr)
			{
				if (!create_if_missing)
				{
					every_call_placed = false;
					continue;
				}
				(void)EnsureAssistantMessage(chat, session);
			}
			owner_index = session.current_assistant_message_index;
			session.tool_call_message_indices.emplace(tool_call.id, owner_index);
		}
		ToolCall persisted = PersistedToolCallFromAcpToolCall(tool_call);
		const std::vector<ToolCall>& saved = messages[static_cast<std::size_t>(owner_index)].tool_calls;
		const std::size_t position = static_cast<std::size_t>(std::ranges::find(saved, persisted.id, &ToolCall::id) - saved.begin());
		if (position < saved.size() && saved[position] == persisted) continue;
		std::vector<ToolCall>& updated = chat.messages[static_cast<std::size_t>(owner_index)].tool_calls;
		if (position < updated.size()) updated[position] = std::move(persisted);
		else updated.push_back(std::move(persisted));
		changed = true;
	}
	// Earlier segments retain their own blocks when a late tool result arrives after a steer.
	if (Message* message = blocks_current ? nullptr : CurrentAssistantMessage(chat, session))
		changed |= SyncMessageBlocksFromTurnEvents(*message, session);
	if (changed)
	{
		chat.updated_at = AcpTimestampNow();
	}
	if (every_call_placed) RememberMessageSync(chat, session);
	else session.message_sync_point = {};
	return changed;
}

namespace
{
	bool FinalizeActiveAcpToolCalls(ChatSession& chat, AcpSessionState& session, const char* status)
	{
		bool changed = false;
		for (AcpToolCallState& tool_call : session.tool_calls)
		{
			if (uam::acp_statuses::IsActiveStatus(tool_call.status))
			{
				tool_call.status = status;
				changed = true;
			}
		}
		// Completed tools retained after a turn must not create another assistant on stop.
		return SyncAcpToolCallsToAssistantMessage(chat, session, changed) || changed;
	}
}

bool FinalizeActiveAcpToolCallsAsCancelled(ChatSession& chat, AcpSessionState& session)
{
	return FinalizeActiveAcpToolCalls(chat, session, uam::acp_statuses::kCancelled);
}

bool FinalizeActiveAcpToolCallsAsFailed(ChatSession& chat, AcpSessionState& session)
{
	return FinalizeActiveAcpToolCalls(chat, session, uam::acp_statuses::kFailed);
}

MessagePlanEntry PersistedPlanEntryFromAcpPlanEntry(const AcpPlanEntryState& entry)
{
	MessagePlanEntry persisted;
	persisted.content = entry.content;
	persisted.priority = entry.priority;
	persisted.status = entry.status;
	return persisted;
}

std::vector<MessagePlanEntry> PersistedPlanEntriesFromAcpPlanEntries(const std::vector<AcpPlanEntryState>& entries)
{
	std::vector<MessagePlanEntry> persisted;
	persisted.reserve(entries.size());
	for (const AcpPlanEntryState& entry : entries)
	{
		persisted.push_back(PersistedPlanEntryFromAcpPlanEntry(entry));
	}
	return persisted;
}

bool MessagePlanEntriesEqual(const std::vector<MessagePlanEntry>& lhs, const std::vector<MessagePlanEntry>& rhs)
{
	if (lhs.size() != rhs.size())
	{
		return false;
	}
	for (std::size_t i = 0; i < lhs.size(); ++i)
	{
		if (lhs[i].content != rhs[i].content || lhs[i].priority != rhs[i].priority || lhs[i].status != rhs[i].status)
		{
			return false;
		}
	}
	return true;
}

bool SyncAcpPlanToAssistantMessage(ChatSession& chat, AcpSessionState& session, bool create_if_missing)
{
	if (uam::strings::IsBlank(session.plan_summary) && session.plan_entries.empty())
	{
		return false;
	}

	Message* message = CurrentAssistantMessage(chat, session);
	if (message == nullptr)
	{
		if (!create_if_missing)
		{
			return false;
		}
		message = &EnsureAssistantMessage(chat, session);
	}

	const std::vector<MessagePlanEntry> persisted_entries = PersistedPlanEntriesFromAcpPlanEntries(session.plan_entries);
	bool changed = false;
	if (message->plan_summary != session.plan_summary || !MessagePlanEntriesEqual(message->plan_entries, persisted_entries))
	{
		message->plan_summary = session.plan_summary;
		message->plan_entries = persisted_entries;
		changed = true;
	}
	changed |= SyncMessageBlocksFromTurnEvents(*message, session);
	if (changed)
	{
		chat.updated_at = AcpTimestampNow();
	}
	return changed;
}

} // namespace uam::acp_detail
