#pragma once

#include "common/models/app_models.h"
#include "common/provider/custom_acp_config.h"
#include "common/provider/provider_ids.h"

#include <algorithm>

/// Which Custom ACP agent a chat belongs to (#523). Header-only and in every build: a build without the Custom ACP agent
/// still branches and saves these chats, and must not lose their agent.
namespace uam::custom_acp
{
	/// <summary>True when the chat has already run with a Custom ACP agent: it has a native session, a reply from such an
	/// agent, or saved messages that are not loaded. Replies from a provider the chat used before a switch do not
	/// count.</summary>
	inline bool ChatStarted(const ChatSession& chat)
	{
		return !chat.native_session_id.empty() || (!chat.messages_loaded && chat.persisted_message_count > 0) ||
		    std::ranges::any_of(chat.messages, [](const Message& message)
		    {
			    return message.role == MessageRole::Assistant && (message.provider.empty() || message.provider == uam::provider_ids::kCustomAcpSavedId);
		    });
	}

	/// <summary>Gives a chat made from another Custom ACP chat (a branch, side chat or child chat) the same agent. A
	/// source that ran before chats recorded their agent passes on kMigratedAgentId, the only agent it can have used.
	/// `source_history` is the source with its messages when `source` itself has not loaded them.</summary>
	inline void InheritChatAgent(ChatSession& chat, const ChatSession& source, const ChatSession& source_history)
	{
		if (chat.provider_id != uam::provider_ids::kCustomAcpSavedId || source.provider_id != uam::provider_ids::kCustomAcpSavedId) return;
		chat.custom_acp_agent_id = source.custom_acp_agent_id;
		if (chat.custom_acp_agent_id.empty() && ChatStarted(source_history)) chat.custom_acp_agent_id = kMigratedAgentId;
	}
} // namespace uam::custom_acp
