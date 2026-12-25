#pragma once

#include "common/config/provider_chat_defaults.h"
#include "common/memory/memory_levels.h"
#include "common/models/app_models.h"
#include "common/state/app_state.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uam::memory_policy
{
	/// <summary>The environment-scoped provider policy, then the current concrete app default.</summary>
	inline std::string ResolveSettings(const AppSettings& settings, const ChatSession& chat)
	{
		const ProviderChatDefaults defaults = provider_chat_defaults::ForProvider(settings, chat.provider_id, chat.execution_host_id);
		const std::string provider_level = memory_levels::NormalizeSelection(defaults.memory_level, defaults.memory_enabled);
		if (provider_level != memory_levels::kDefault) return provider_level;
		return memory_levels::Normalize(settings.memory_level_default, settings.memory_enabled_default);
	}

	/// <summary>Resolve the chat's own explicit policy, then the settings. A sub-agent chat needs the overloads below.</summary>
	inline std::string Resolve(const AppSettings& settings, const ChatSession& chat)
	{
		const std::string selected = memory_levels::NormalizeSelection(chat.memory_level, chat.memory_enabled);
		return selected != memory_levels::kDefault ? selected : ResolveSettings(settings, chat);
	}

	/// <summary>Finds chats by ID during one pass over the chat list; indexed on first use, valid while that list is unchanged.</summary>
	class ChatLookup
	{
	  public:
		explicit ChatLookup(const std::vector<ChatSession>& chats) : m_chats(chats) {}

		const ChatSession* operator()(std::string_view id) const
		{
			if (m_index.empty())
				for (const ChatSession& chat : m_chats) m_index.emplace(chat.id, &chat);
			const auto found = m_index.find(id);
			return found == m_index.end() ? nullptr : found->second;
		}

	  private:
		const std::vector<ChatSession>& m_chats;
		mutable std::unordered_map<std::string_view, const ChatSession*> m_index;
	};

	/// <summary>
	/// The level in force. A sub-agent chat follows its parent's current level, so turning the parent Off also covers
	/// what it handed over. Hidden sub-agent and goal chats have no level control, so theirs always comes from the parent;
	/// once the parent is gone, their saved level creates memories only while the settings do. A sub-agent chat shown in
	/// the chat list follows its parent until it is given a level of its own.
	/// </summary>
	template <class FindChat>
	std::string Resolve(const AppSettings& settings, const ChatSession& chat, const FindChat& find_chat)
	{
		constexpr int kMaxNestedParents = 16; // Also ends a damaged parent loop.
		const ChatSession* source = &chat;
		for (int depth = 0; depth < kMaxNestedParents; ++depth)
		{
			const std::string selected = memory_levels::NormalizeSelection(source->memory_level, source->memory_enabled);
			const bool managed = !source->agent_run_id.empty();
			const bool hidden = managed || !source->goal_owner_chat_id.empty();
			if (!hidden && (source->subagent_parent_chat_id.empty() || selected != memory_levels::kDefault)) break;
			const std::string& parent_id = managed ? source->managed_root_chat_id : hidden ? source->goal_owner_chat_id : source->subagent_parent_chat_id;
			const std::string& parent_created_at = managed ? source->managed_root_created_at : source->subagent_parent_created_at;
			const ChatSession* parent = parent_id.empty() ? nullptr : find_chat(parent_id);
			// Goal chats were saved without their owner's creation time.
			if (parent == nullptr || (!parent_created_at.empty() && parent->created_at != parent_created_at))
			{
				const std::string own = Resolve(settings, *source);
				const std::string allowed = hidden ? ResolveSettings(settings, *source) : own;
				return memory_levels::AllowsCreation(own) && !memory_levels::AllowsCreation(allowed) ? allowed : own;
			}
			source = parent;
		}
		return Resolve(settings, *source);
	}

	inline std::string Resolve(const AppState& app, const ChatSession& chat)
	{
		return Resolve(app.settings, chat, [&app](std::string_view id) -> const ChatSession*
		{
			for (const ChatSession& candidate : app.chats)
				if (candidate.id == id) return &candidate;
			return nullptr;
		});
	}

	/// <summary>
	/// Give a separate chat made from another one the same memory choice. Set the target's provider and host first: when its
	/// own provider policy or missing parent would give another level, the source's level in force becomes its own.
	/// </summary>
	inline void CopyToSeparateChat(const AppState& app, const ChatSession& source, ChatSession& target)
	{
		const std::string in_force = Resolve(app, source);
		target.memory_level = memory_levels::NormalizeSelection(source.memory_level, source.memory_enabled);
		target.memory_enabled = memory_levels::IsEnabled(target.memory_level);
		if (Resolve(app.settings, target) != in_force) target.memory_level = in_force;
		target.memory_enabled = memory_levels::IsEnabled(target.memory_level);
	}
} // namespace uam::memory_policy
