#include "common/chat/chat_branching.h"

#include "common/chat/native_chat_identity.h"

#include "common/utils/string_utils.h"

#include <optional>
#include <unordered_map>
#include <utility>
#include <unordered_set>
#include <vector>

namespace
{
	constexpr int kRootBranchMessageIndex = -1;
	constexpr int kFirstBranchMessageIndex = 0;

	std::unordered_map<std::string, std::size_t> BuildIndexById(const std::vector<ChatSession>& chats)
	{
		std::unordered_map<std::string, std::size_t> index_by_id;
		index_by_id.reserve(chats.size());

		for (std::size_t i = 0; i < chats.size(); ++i)
		{
			if (!chats[i].id.empty())
			{
				index_by_id[chats[i].id] = i;
			}
		}

		return index_by_id;
	}

	std::string ResolveRootId(const std::vector<ChatSession>& chats, const std::unordered_map<std::string, std::size_t>& index_by_id, std::size_t start_index)
	{
		std::size_t cursor = start_index;
		std::unordered_set<std::string> seen;

		while (cursor < chats.size() && !chats[cursor].parent_chat_id.empty())
		{
			const std::string& parent_id = chats[cursor].parent_chat_id;

			if (!seen.insert(parent_id).second)
			{
				break;
			}

			const auto it = index_by_id.find(parent_id);

			if (it == index_by_id.end())
			{
				break;
			}

			cursor = it->second;
		}

		return (cursor < chats.size()) ? chats[cursor].id : chats[start_index].id;
	}

	void SetBranchRootForSubtree(std::vector<ChatSession>& chats, std::string_view subtree_root_id, std::string_view new_root_id)
	{
		if (subtree_root_id.empty() || new_root_id.empty())
		{
			return;
		}

		std::vector<std::string> stack;
		stack.emplace_back(subtree_root_id);
		std::unordered_set<std::string> visited;

		while (!stack.empty())
		{
			const std::string current_id = stack.back();
			stack.pop_back();

			if (!visited.insert(current_id).second)
			{
				continue;
			}

			for (ChatSession& chat : chats)
			{
				if (chat.id == current_id)
				{
					chat.branch_root_chat_id = new_root_id;

					if (chat.parent_chat_id.empty())
					{
						chat.branch_from_message_index = kRootBranchMessageIndex;
					}
				}

				if (chat.parent_chat_id == current_id && !chat.id.empty())
				{
					stack.push_back(chat.id);
				}
			}
		}
	}

	/// <summary>Runs a change of the branch links on a copy of the links, then writes back the ones it changed. A chat
	/// that is only read keeps its stamp, so what was worked out for it stays valid.</summary>
	template <class Change> void ChangeLinks(uam::StampedElements<ChatSession>& chats, Change&& change)
	{
		std::vector<ChatSession> links;
		links.reserve(chats.size());
		for (const ChatSession& chat : chats) links.push_back(ChatBranching::LineageOnly(chat));
		change(links);
		for (std::size_t index = 0; index < links.size(); ++index)
		{
			const ChatSession& current = std::as_const(chats)[index];
			ChatSession& link = links[index];
			if (current.parent_chat_id == link.parent_chat_id && current.branch_root_chat_id == link.branch_root_chat_id &&
			    current.branch_from_message_index == link.branch_from_message_index) continue;
			ChatSession& chat = chats[index];
			chat.parent_chat_id = std::move(link.parent_chat_id);
			chat.branch_root_chat_id = std::move(link.branch_root_chat_id);
			chat.branch_from_message_index = link.branch_from_message_index;
		}
	}

} // namespace

void ChatBranching::Normalize(uam::StampedElements<ChatSession>& chats)
{
	ChangeLinks(chats, [](std::vector<ChatSession>& links) { Normalize(links); });
}

void ChatBranching::ReparentChildrenAfterDeletes(uam::StampedElements<ChatSession>& chats, const std::unordered_set<std::string>& deleted_ids)
{
	ChangeLinks(chats, [&deleted_ids](std::vector<ChatSession>& links) { ReparentChildrenAfterDeletes(links, deleted_ids); });
}

void ChatBranching::Normalize(std::vector<ChatSession>& chats)
{
	std::unordered_map<std::string, std::size_t> index_by_id = BuildIndexById(chats);
	// Resolving a workspace path reads the disk, so owners are compared only for the rare chat whose parent is missing.
	std::optional<std::unordered_multimap<std::string, const ChatSession*>> chats_by_native_session;
	uam::chat_identity::NativeWorkspaceCache workspaces;
	const auto native_owner_id = [&](const ChatSession& identity) -> std::string
	{
		if (!chats_by_native_session)
		{
			chats_by_native_session.emplace();
			for (const ChatSession& chat : chats)
				if (uam::strings::StartsWith(chat.id, "chat-") && !uam::strings::IsBlank(chat.native_session_id))
					chats_by_native_session->emplace(uam::strings::Trim(chat.native_session_id), &chat);
		}
		const std::string key = uam::chat_identity::NativeIdentityKeyForHistoryImport(identity, workspaces);
		std::string owner;
		const auto [first, last] = chats_by_native_session->equal_range(uam::strings::Trim(identity.native_session_id));
		for (auto candidate = first; candidate != last; ++candidate)
		{
			if (candidate->second->id == owner || uam::chat_identity::NativeIdentityKeyForHistoryImport(*candidate->second, workspaces) != key) continue;
			// Two deliberately separate UAM chats can share a native session. Never guess.
			if (!owner.empty()) return {};
			owner = candidate->second->id;
		}
		return owner;
	};

	for (ChatSession& chat : chats)
	{
		if (chat.id.empty())
		{
			continue;
		}

		chat.parent_chat_id = uam::strings::Trim(chat.parent_chat_id);
		chat.branch_root_chat_id = uam::strings::Trim(chat.branch_root_chat_id);

		if (chat.parent_chat_id == chat.id)
		{
			chat.parent_chat_id.clear();
		}

		if (!chat.parent_chat_id.empty() && !index_by_id.contains(chat.parent_chat_id))
		{
			// Branches created from an imported chat may reference its native ID.
			// Reattach to the retained UAM owner in the same provider/host/workspace
			// before missing-parent repair turns them into independent roots.
			ChatSession parent_identity;
			parent_identity.provider_id = chat.provider_id;
			parent_identity.execution_host_id = chat.execution_host_id;
			parent_identity.workspace_directory = chat.workspace_directory;
			parent_identity.workspace_worktree_directory = chat.workspace_worktree_directory;
			parent_identity.native_session_id = chat.parent_chat_id;
			const std::string owner = native_owner_id(parent_identity);
			chat.parent_chat_id = owner != chat.id ? owner : "";
		}
	}

	index_by_id = BuildIndexById(chats);

	for (std::size_t i = 0; i < chats.size(); ++i)
	{
		std::size_t cursor = i;
		std::unordered_set<std::string> seen;
		while (cursor < chats.size() && !chats[cursor].parent_chat_id.empty())
		{
			seen.insert(chats[cursor].id);
			const auto parent = index_by_id.find(chats[cursor].parent_chat_id);
			if (parent == index_by_id.end())
			{
				break;
			}
			if (seen.contains(chats[parent->second].id))
			{
				chats[cursor].parent_chat_id.clear();
				break;
			}
			cursor = parent->second;
		}
	}

	for (std::size_t i = 0; i < chats.size(); ++i)
	{
		ChatSession& chat = chats[i];

		if (chat.id.empty())
		{
			continue;
		}

		if (chat.parent_chat_id.empty())
		{
			chat.branch_root_chat_id = chat.id;
			chat.branch_from_message_index = kRootBranchMessageIndex;
			continue;
		}

		const std::string resolved_root = ResolveRootId(chats, index_by_id, i);
		chat.branch_root_chat_id = uam::strings::NonEmptyOrFallback(resolved_root, chat.id);

		if (chat.branch_from_message_index < 0)
		{
			chat.branch_from_message_index = kFirstBranchMessageIndex;
		}
	}
}

ChatSession ChatBranching::LineageOnly(const ChatSession& chat)
{
	ChatSession copy;
	copy.id = chat.id;
	copy.parent_chat_id = chat.parent_chat_id;
	copy.branch_root_chat_id = chat.branch_root_chat_id;
	copy.branch_from_message_index = chat.branch_from_message_index;
	copy.provider_id = chat.provider_id;
	copy.native_session_id = chat.native_session_id;
	copy.execution_host_id = chat.execution_host_id;
	copy.workspace_directory = chat.workspace_directory;
	copy.workspace_worktree_directory = chat.workspace_worktree_directory;
	return copy;
}

bool ChatBranching::SavedLineageNormalizesToCurrent(const std::vector<ChatSession>& chats, std::string_view chat_id,
    const std::string& parent_chat_id, const std::string& branch_root_chat_id, int branch_from_message_index)
{
	std::vector<ChatSession> lineage;
	lineage.reserve(chats.size());
	const ChatSession* current = nullptr;
	std::size_t target = 0;
	for (const ChatSession& chat : chats)
	{
		ChatSession& copy = lineage.emplace_back(LineageOnly(chat));
		if (chat.id != chat_id) continue;
		if (current != nullptr) return false;
		current = &chat;
		target = lineage.size() - 1;
		copy.parent_chat_id = parent_chat_id;
		copy.branch_root_chat_id = branch_root_chat_id;
		copy.branch_from_message_index = branch_from_message_index;
	}
	if (current == nullptr) return false;
	Normalize(lineage);
	const ChatSession& normalized = lineage[target];
	return normalized.parent_chat_id == current->parent_chat_id && normalized.branch_root_chat_id == current->branch_root_chat_id &&
	    normalized.branch_from_message_index == current->branch_from_message_index;
}

void ChatBranching::ReparentChildrenAfterDelete(std::vector<ChatSession>& chats, std::string_view deleted_chat_id)
{
	const std::string normalized_deleted_chat_id = uam::strings::Trim(deleted_chat_id);
	if (normalized_deleted_chat_id.empty())
	{
		return;
	}

	Normalize(chats);

	std::unordered_map<std::string, std::size_t> index_by_id = BuildIndexById(chats);
	const auto deleted_it = index_by_id.find(normalized_deleted_chat_id);

	if (deleted_it == index_by_id.end())
	{
		return;
	}

	const ChatSession& deleted_chat = chats[deleted_it->second];
	const std::string parent_id = deleted_chat.parent_chat_id;

	std::vector<std::string> direct_child_ids;

	for (const ChatSession& chat : chats)
	{
		if (chat.parent_chat_id == normalized_deleted_chat_id && !chat.id.empty())
		{
			direct_child_ids.push_back(chat.id);
		}
	}

	for (const std::string& child_id : direct_child_ids)
	{
		const auto child_it = index_by_id.find(child_id);

		if (child_it == index_by_id.end())
		{
			continue;
		}

		ChatSession& child = chats[child_it->second];
		child.parent_chat_id = parent_id;

		if (parent_id.empty())
		{
			child.branch_from_message_index = kRootBranchMessageIndex;
			SetBranchRootForSubtree(chats, child.id, child.id);
			continue;
		}

		const auto parent_it = index_by_id.find(parent_id);

		if (parent_it != index_by_id.end())
		{
			const ChatSession& parent_chat = chats[parent_it->second];
			child.branch_root_chat_id = uam::strings::NonEmptyOrFallback(parent_chat.branch_root_chat_id, parent_chat.id);
		}
	}

	Normalize(chats);
}

void ChatBranching::ReparentChildrenAfterDeletes(std::vector<ChatSession>& chats, const std::unordered_set<std::string>& deleted_ids)
{
	Normalize(chats);
	const std::unordered_map<std::string, std::size_t> index_by_id = BuildIndexById(chats);
	for (ChatSession& chat : chats)
	{
		if (deleted_ids.contains(chat.id)) continue;
		while (deleted_ids.contains(chat.parent_chat_id))
		{
			chat.parent_chat_id = chats[index_by_id.at(chat.parent_chat_id)].parent_chat_id;
		}
		if (chat.parent_chat_id.empty()) chat.branch_from_message_index = kRootBranchMessageIndex;
	}
}
