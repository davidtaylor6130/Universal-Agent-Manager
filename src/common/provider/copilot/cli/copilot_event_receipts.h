#pragma once

#include "common/state/app_state.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

namespace uam::copilot::receipts
{
	/// Streamed pieces that a later event repeats in full. Every other content event is final.
	inline bool IsPartial(std::string_view type)
	{
		return type.ends_with("_delta") || type == "tool.execution_partial_result" || type == "tool.execution_progress" || type == "tool.shell_output";
	}

	/// The saved receipts of every message, looked up at once. Rebuilt when the messages were loaded or replaced elsewhere.
	inline ProviderEventReceiptIndex& Index(AcpSessionState& session, const ChatSession& chat)
	{
		ProviderEventReceiptIndex& index = session.provider_event_receipts;
		std::size_t count = 0;
		for (const Message& message : chat.messages) count += message.provider_event_ids.size();
		if (index.message_count != chat.messages.size() || index.receipt_count != count)
		{
			index.saved.clear();
			for (const Message& message : chat.messages) index.saved.insert(message.provider_event_ids.begin(), message.provider_event_ids.end());
			index.message_count = chat.messages.size();
			index.receipt_count = count;
		}
		return index;
	}

	inline bool Contains(AcpSessionState& session, const ChatSession& chat, const std::string& event_id)
	{
		return Index(session, chat).saved.contains(session.session_id + ":" + event_id);
	}

	inline void Record(AcpSessionState& session, const ChatSession& chat, Message& message, const std::string& event_id, std::string_view type)
	{
		ProviderEventReceiptIndex& index = Index(session, chat);
		const std::string receipt = session.session_id + ":" + event_id;
		if (!index.saved.insert(receipt).second) return;
		message.provider_event_ids.push_back(receipt);
		++index.receipt_count;
		if (IsPartial(type)) index.partial.insert(receipt);
	}

	/// The turn is over, so its streamed pieces need no receipt once nothing can send them again.
	inline void SettlePartials(AcpSessionState& session, const ChatSession& chat)
	{
		ProviderEventReceiptIndex& index = session.provider_event_receipts;
		if (index.partial.empty()) return;
		index.settled_partial.merge(index.partial);
		index.partial.clear();
		index.settled_cursor = chat.remote_delivered_stdout_cursor;
	}

	/// Drops the receipts of settled streamed pieces and returns whether the chat changed. A remote helper sends output
	/// again after a restart until UAM has saved and acknowledged it, so there they are kept until a later acknowledgement.
	inline bool DropSettledPartials(AcpSessionState& session, ChatSession& chat)
	{
		ProviderEventReceiptIndex& index = session.provider_event_receipts;
		if (index.settled_partial.empty()) return false;
		if (!session.remote_output_delivery_token.empty() &&
		    (!session.pending_remote_output_ack_line.empty() || chat.remote_delivered_stdout_cursor == index.settled_cursor)) return false;
		std::size_t dropped = 0;
		const auto settled = [&](const std::string& receipt) { return index.settled_partial.contains(receipt); };
		for (std::size_t i = 0; i < chat.messages.size(); ++i)
			if (std::ranges::any_of(std::as_const(chat.messages)[i].provider_event_ids, settled)) // Unchanged messages are not marked as edited.
				dropped += std::erase_if(chat.messages[i].provider_event_ids, settled);
		for (const std::string& receipt : index.settled_partial) index.saved.erase(receipt);
		index.settled_partial.clear();
		index.receipt_count -= std::min(index.receipt_count, dropped);
		return dropped > 0;
	}
}
