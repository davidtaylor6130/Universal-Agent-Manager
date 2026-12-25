#include "app/agent_run_scheduler.h"
#include "chat_domain_service.h"

#include "core/chat_import_utils.h"

#include "app/goal_service.h"
#include "app/git_worktree_service.h"
#include "app/vcs_provider.h"
#include "app/persistence_coordinator.h"
#include "app/provider_resolution_service.h"
#include "common/chat/chat_branching.h"
#include "common/chat/branch_native_assets.h"
#include "common/chat/chat_ids.h"
#include "common/chat/chat_repository.h"
#include "common/chat/native_chat_identity.h"
#include "common/memory/memory_policy.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/provider/custom_acp_chat.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/terminal_common.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/terminal/terminal_chat_sync.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"
#include "common/utils/history_timestamp_order.h"

#include <algorithm>
#include <iterator>
#include <functional>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>

namespace
{
	namespace chat_identity = uam::chat_identity;

	constexpr std::string_view kPlaceholderNewChatTitle = "New Session";
	constexpr std::string_view kFallbackBranchChatTitle = "Branch Chat";
	constexpr int kFirstUserMessageTitleMaxChars = 48;
	constexpr int kBranchTitleMessageMaxChars = 40;
	constexpr std::size_t kMaxBranchOperationIdLength = 128;
	constexpr int kEstimatedOutputCharsPerToken = 4;
	constexpr double kTokensPerMillion = 1000000.0;
	constexpr double kCostPerMillionInputTokens = 0.075;
	constexpr double kCostPerMillionOutputTokens = 0.30;

	bool SelectBranchSkills(const Message& source, const std::optional<std::vector<std::string>>& retained, std::vector<std::string>& files, std::vector<std::string>& blocks)
	{
		if (!retained)
		{
			files = source.markdown_store_files;
			blocks = source.markdown_store_prompt_blocks;
			return true;
		}
		if (retained->empty())
			return true;
		// An empty block is a missing snapshot; any missing snapshot refuses every retention.
		if (retained->size() > 128 || source.markdown_store_files.size() != source.markdown_store_prompt_blocks.size() || std::ranges::any_of(source.markdown_store_prompt_blocks, &std::string::empty))
			return false;
		std::set<std::string> selected;
		for (const auto& file : *retained)
			if (file.empty() || file.size() > 16384 || !selected.insert(file).second || std::ranges::count(source.markdown_store_files, file) != 1)
				return false;
		for (std::size_t index = 0; index < source.markdown_store_files.size(); ++index)
			if (selected.contains(source.markdown_store_files[index]))
			{
				files.push_back(source.markdown_store_files[index]);
				blocks.push_back(source.markdown_store_prompt_blocks[index]);
			}
		return true;
	}

	bool BranchSkillPrefixMatches(const std::vector<Message>& source, const std::vector<Message>& branch, int message_index, const std::vector<std::string>& selected_files, const std::vector<std::string>& selected_blocks)
	{
		if (message_index < 0 || static_cast<std::size_t>(message_index) >= source.size() || static_cast<std::size_t>(message_index) >= branch.size())
			return false;
		for (int row = 0; row <= message_index; ++row)
		{
			const auto& expected_files = row == message_index ? selected_files : source[static_cast<std::size_t>(row)].markdown_store_files;
			const auto& expected_blocks = row == message_index ? selected_blocks : source[static_cast<std::size_t>(row)].markdown_store_prompt_blocks;
			if (branch[static_cast<std::size_t>(row)].markdown_store_files != expected_files || branch[static_cast<std::size_t>(row)].markdown_store_prompt_blocks != expected_blocks)
				return false;
		}
		return true;
	}

	bool ShouldAutoReplaceTitleFromFirstUserMessage(const ChatSession& chat, const MessageRole role)
	{
		return chat.messages.empty() && role == MessageRole::User && uam::strings::Trim(chat.title) == kPlaceholderNewChatTitle;
	}

	void AutoReplaceTitleFromFirstUserMessage(ChatSession& chat, const std::string& text)
	{
		const std::string maybe_title = uam::strings::TrimAndElide(text, kFirstUserMessageTitleMaxChars);

		if (!maybe_title.empty())
		{
			chat.title = maybe_title;
		}
	}

	void ApplyMessageAnalytics(Message& message, const ChatDomainService::MessageAnalytics& analytics)
	{
		const auto bounded_non_negative_int = [](int64_t value)
		{
			return static_cast<int>(std::clamp<int64_t>(value, 0, std::numeric_limits<int>::max()));
		};
		const int64_t estimated_output_tokens = std::max<int64_t>(0, analytics.output_chars / kEstimatedOutputCharsPerToken);

		message.provider = analytics.provider;
		message.tokens_input = bounded_non_negative_int(analytics.input_tokens);
		message.tokens_output = bounded_non_negative_int(estimated_output_tokens);
		message.time_to_first_token_ms = bounded_non_negative_int(analytics.time_to_first_token_ms);
		message.processing_time_ms = bounded_non_negative_int(analytics.processing_time_ms);
		message.interrupted = analytics.interrupted;
		message.estimated_cost_usd = (static_cast<double>(message.tokens_input) * kCostPerMillionInputTokens + static_cast<double>(message.tokens_output) * kCostPerMillionOutputTokens) / kTokensPerMillion;
	}

	void AppendMessage(ChatSession& chat, const MessageRole role, const std::string& text, const ChatDomainService::MessageAnalytics* analytics = nullptr)
	{
		const bool should_auto_replace_title = ShouldAutoReplaceTitleFromFirstUserMessage(chat, role);
		const std::string timestamp = uam::time::TimestampNow();

		Message message;
		message.role = role;
		message.content = text;
		message.created_at = timestamp;
		if (analytics != nullptr)
		{
			ApplyMessageAnalytics(message, *analytics);
		}

		chat.messages.push_back(std::move(message));
		chat.updated_at = timestamp;
		if (role == MessageRole::User)
		{
			chat.interaction_at = uam::time::InteractionTimestampNow();
			chat.snoozed_until_ms = 0;
		}

		if (should_auto_replace_title)
		{
			AutoReplaceTitleFromFirstUserMessage(chat, text);
		}
	}

	std::string_view RecentChatTimestamp(const ChatSession& chat)
	{
		// Recency = last message activity (updated_at), NOT selection time.
		// Ordering by last_opened_at floated the just-selected chat to the top,
		// reordering the sidebar on every click. See issue #49.
		return chat.updated_at.empty() ? std::string_view(chat.created_at) : std::string_view(chat.updated_at);
	}

	bool IsValidChatIndex(const std::vector<ChatSession>& chats, int index)
	{
		return index >= 0 && index < static_cast<int>(chats.size());
	}

	template <typename AppStateT> auto SelectedChatOrNull(AppStateT& app) -> decltype(&app.chats[app.selected_chat_index])
	{
		if (!IsValidChatIndex(app.chats, app.selected_chat_index))
		{
			return nullptr;
		}

		return &app.chats[app.selected_chat_index];
	}

	template <typename Range> auto FindById(Range& values, const std::string& id)
	{
		return std::ranges::find_if(values, [&](const auto& value) { return uam::strings::TrimmedEqualsNonEmpty(value.id, id); });
	}

	template <typename Range> int FindIndexById(Range& values, const std::string& id)
	{
		const auto found = FindById(values, id);
		return found == values.end() ? -1 : static_cast<int>(std::ranges::distance(values.begin(), found));
	}

	/// <summary>
	/// The chat's place in the list, or -1. Most lookups ask for the same few chats while the list stands still, so the
	/// place found last time is tried first; it only counts if that chat still sits there.
	/// </summary>
	int IndexOfChat(const uam::AppState& app, const std::string& chat_id)
	{
		constexpr std::size_t kMaxRememberedPlaces = 16384;
		thread_local std::unordered_map<std::string, std::size_t> places;
		const std::vector<ChatSession>& chats = app.chats.items();
		if (chat_id.empty() || chats.empty()) return -1;
		const auto known = places.find(chat_id);
		if (known != places.end() && known->second < chats.size() && chats[known->second].id == chat_id) return static_cast<int>(known->second);
		const int index = FindIndexById(chats, chat_id);
		if (index < 0)
		{
			if (known != places.end()) places.erase(known);
			return -1;
		}
		if (known != places.end()) known->second = static_cast<std::size_t>(index);
		else
		{
			if (places.size() >= kMaxRememberedPlaces) places.clear();
			places.emplace(chat_id, static_cast<std::size_t>(index));
		}
		return index;
	}

	template <typename Range> auto* PointerOrNull(Range& values, decltype(values.begin()) found)
	{
		return found == values.end() ? nullptr : &*found;
	}

	std::string BranchTitleFromMessage(const std::string& message)
	{
		const std::string title = uam::strings::TrimAndElide(message, kBranchTitleMessageMaxChars);
		return title.empty() ? std::string(kFallbackBranchChatTitle) : "Branch: " + title;
	}

	std::string NativeDeduplicationKeyOrEmpty(const ChatSession& chat)
	{
		return uam::strings::IsBlank(chat.native_session_id) ? std::string{} : chat_identity::NativeIdentityKeyForLocalDeduplication(chat);
	}

	void RegisterChatIndexes(const ChatSession& chat,
	                         std::size_t index,
	                         std::unordered_map<std::string, std::size_t>& index_by_id,
	                         std::unordered_map<std::string, std::size_t>& index_by_native_identity)
	{
		index_by_id[chat.id] = index;

		const std::string native_key = NativeDeduplicationKeyOrEmpty(chat);
		if (!native_key.empty())
		{
			index_by_native_identity[native_key] = index;
		}
	}

	void UnregisterChatIndexes(const ChatSession& chat,
	                           std::unordered_map<std::string, std::size_t>& index_by_id,
	                           std::unordered_map<std::string, std::size_t>& index_by_native_identity)
	{
		index_by_id.erase(chat.id);

		const std::string native_key = NativeDeduplicationKeyOrEmpty(chat);
		if (!native_key.empty())
		{
			index_by_native_identity.erase(native_key);
		}
	}

	void ReplaceDedupedChat(ChatSession& existing,
	                        ChatSession&& candidate,
	                        std::size_t index,
	                        std::unordered_map<std::string, std::size_t>& index_by_id,
	                        std::unordered_map<std::string, std::size_t>& index_by_native_identity)
	{
		UnregisterChatIndexes(existing, index_by_id, index_by_native_identity);
		existing = std::move(candidate);
		RegisterChatIndexes(existing, index, index_by_id, index_by_native_identity);
	}

	bool IsLaterNativeSessionMatch(const ChatSession& candidate, const ChatSession& existing)
	{
		const std::string_view candidate_recent = RecentChatTimestamp(candidate);
		const std::string_view existing_recent = RecentChatTimestamp(existing);
		if (candidate_recent != existing_recent)
		{
			return candidate_recent > existing_recent;
		}

		if (candidate.updated_at != existing.updated_at)
		{
			return candidate.updated_at > existing.updated_at;
		}

		if (candidate.created_at != existing.created_at)
		{
			return candidate.created_at > existing.created_at;
		}

		return candidate.id > existing.id;
	}

	std::size_t EffectiveMessageCount(const ChatSession& chat)
	{
		return chat.messages_loaded ? chat.messages.size() : chat.persisted_message_count;
	}
} // namespace

std::string ChatDomainService::NewFolderId() const
{
	const std::string uuid = PlatformServicesFactory::Instance().process_service.GenerateUuid();
	return uam::chat_ids::NewFolderId(uuid);
}

int ChatDomainService::FindFolderIndexById(const uam::AppState& app, const std::string& folder_id) const
{
	return FindIndexById(app.folders, uam::strings::Trim(folder_id));
}

const ChatFolder* ChatDomainService::FindFolderById(const uam::AppState& app, const std::string& folder_id) const
{
	return PointerOrNull(app.folders, FindById(app.folders, uam::strings::Trim(folder_id)));
}

ChatFolder* ChatDomainService::FindFolderById(uam::AppState& app, const std::string& folder_id) const
{
	return const_cast<ChatFolder*>(FindFolderById(static_cast<const uam::AppState&>(app), folder_id));
}

void ChatDomainService::EnsureNewChatFolderSelection(uam::AppState& app) const
{
	app.new_chat_folder_id = uam::strings::Trim(app.new_chat_folder_id);
	if (!app.new_chat_folder_id.empty() && FindFolderById(app, app.new_chat_folder_id) == nullptr)
	{
		app.new_chat_folder_id.clear();
	}
}

void ChatDomainService::NormalizeChatFolderAssignments(uam::AppState& app) const
{
	for (ChatSession& chat : app.chats.EditAll())
	{
		if (!chat.folder_id.empty() || uam::strings::IsBlank(chat.workspace_directory))
		{
			continue;
		}
		// An imported local copy's location may come from an untrusted bundle; probe only a plain local absolute
		// path. Remote-host imports keep their host-path matching, which never probes this computer.
		if (chat.imported_read_only && uam::paths::IsControllerLocalWorkspace(chat) && !uam::paths::IsPlainLocalAbsoluteWorkspacePath(uam::strings::Trim(chat.workspace_directory))) continue;

		if (uam::paths::IsControllerLocalWorkspace(chat))
		{
			if (const ChatFolder* folder = uam::FindImportedWorkspaceFolder(app.folders, uam::paths::ExpandTrimmedWorkspacePath(chat.workspace_directory)))
			{
				chat.folder_id = folder->id;
				continue;
			}
		}

		const std::string chat_key = uam::paths::WorkspaceOwnershipKey(
		    app, chat.execution_host_id, chat.workspace_directory);

		for (const ChatFolder& folder : app.folders)
		{
			if (uam::paths::WorkspaceOwnershipKey(
			        app, folder.execution_host_id, folder.directory) == chat_key)
			{
				chat.folder_id = folder.id;
				break;
			}
		}
	}

	const bool any_expanded_with_chats = std::ranges::any_of(app.folders, [&](const ChatFolder& folder) { return !folder.collapsed && CountChatsInFolder(app, folder.id) > 0; });

	if (!any_expanded_with_chats)
	{
		std::ranges::for_each(app.folders,
		                      [&](ChatFolder& folder)
		                      {
			                      if (CountChatsInFolder(app, folder.id) > 0)
			                      {
				                      folder.collapsed = false;
			                      }
		                      });
	}

	EnsureNewChatFolderSelection(app);
}

std::string ChatDomainService::FolderForNewChat(const uam::AppState& app) const
{
	const std::string target_folder_id = uam::strings::Trim(app.new_chat_folder_id);
	if (!target_folder_id.empty() && FindFolderById(app, target_folder_id) != nullptr)
	{
		return target_folder_id;
	}

	return "";
}

int ChatDomainService::CountChatsInFolder(const uam::AppState& app, const std::string& folder_id) const
{
	const std::string target_folder_id = uam::strings::Trim(folder_id);
	return static_cast<int>(std::ranges::count_if(app.chats, [&](const ChatSession& chat) { return uam::strings::TrimmedEquals(chat.folder_id, target_folder_id); }));
}

std::string ChatDomainService::FolderTitleOrFallback(const ChatFolder& folder) const
{
	return uam::strings::TrimOrFallback(folder.title, "Untitled Folder");
}

std::string ChatDomainService::ChatTitleOrFallback(const ChatSession& chat) const
{
	return uam::strings::TrimOrFallback(chat.title, "Untitled Chat");
}

int ChatDomainService::FindChatIndexById(const uam::AppState& app, const std::string& chat_id) const
{
	return IndexOfChat(app, uam::strings::Trim(chat_id));
}

const ChatSession* ChatDomainService::FindChatById(const uam::AppState& app, const std::string& chat_id) const
{
	const int index = IndexOfChat(app, uam::strings::Trim(chat_id));
	return index < 0 ? nullptr : &app.chats[static_cast<std::size_t>(index)];
}

ChatSession* ChatDomainService::FindChatById(uam::AppState& app, const std::string& chat_id) const
{
	const ChatSession* chat = FindChatById(static_cast<const uam::AppState&>(app), chat_id);
	return chat != nullptr ? &app.chats.Edit(*chat) : nullptr;
}

const ChatSession* ChatDomainService::FindChatByNativeSessionId(const uam::AppState& app, const std::string& native_session_id) const
{
	const std::string target_native_session_id = uam::strings::Trim(native_session_id);
	if (target_native_session_id.empty())
	{
		return nullptr;
	}

	const ChatSession* best_match = nullptr;
	int best_priority = 3;

	for (const auto& entry : app.resolved_native_sessions_by_chat_id)
	{
		if (uam::strings::Trim(entry.second) == target_native_session_id)
		{
			if (const ChatSession* resolved_chat = FindChatById(app, entry.first); resolved_chat != nullptr)
			{
				if (best_match == nullptr || best_priority > 0 || (best_priority == 0 && IsLaterNativeSessionMatch(*resolved_chat, *best_match)))
				{
					best_match = resolved_chat;
					best_priority = 0;
				}
			}
		}
	}

	for (const ChatSession& chat : app.chats)
	{
		if (uam::strings::Trim(chat.native_session_id) == target_native_session_id)
		{
			if (best_match == nullptr || best_priority > 1 ||
			    (best_priority == 0 && IsLaterNativeSessionMatch(chat, *best_match)) ||
			    (best_priority == 1 && IsLaterNativeSessionMatch(chat, *best_match)))
			{
				best_match = &chat;
				best_priority = 1;
			}
		}
	}

	return best_match;
}

ChatSession* ChatDomainService::FindChatByNativeSessionId(uam::AppState& app, const std::string& native_session_id) const
{
	const ChatSession* chat = FindChatByNativeSessionId(static_cast<const uam::AppState&>(app), native_session_id);
	return chat != nullptr ? &app.chats.Edit(*chat) : nullptr;
}

ChatSession* ChatDomainService::SelectedChat(uam::AppState& app) const
{
	return SelectedChatOrNull(app);
}

const ChatSession* ChatDomainService::SelectedChat(const uam::AppState& app) const
{
	return SelectedChatOrNull(app);
}

std::string ChatDomainService::SelectedChatId(const uam::AppState& app) const
{
	const ChatSession* selected = SelectedChat(app);
	return (selected != nullptr) ? uam::strings::Trim(selected->id) : "";
}

std::string ChatDomainService::SelectedChatProviderId(const uam::AppState& app) const
{
	const ChatSession* selected = SelectedChat(app);
	return (selected != nullptr) ? uam::strings::Trim(selected->provider_id) : "";
}

void ChatDomainService::SetSelectedChatIndexOrNearest(uam::AppState& app, int preferred_index) const
{
	if (app.chats.empty())
	{
		app.selected_chat_index = -1;
		RefreshRememberedSelection(app);
		return;
	}

	const int last_index = static_cast<int>(app.chats.size()) - 1;
	app.selected_chat_index = std::clamp(preferred_index, 0, last_index);
	RefreshRememberedSelection(app);
}

void ChatDomainService::SelectRememberedOrFirstChat(uam::AppState& app) const
{
	int preferred_index = 0;

	app.settings.last_selected_chat_id = uam::strings::Trim(app.settings.last_selected_chat_id);
	if (app.settings.remember_last_chat && !app.settings.last_selected_chat_id.empty())
	{
		preferred_index = FindChatIndexById(app, app.settings.last_selected_chat_id);
	}

	app.chat_selection_pending = false;
	SetSelectedChatIndexOrNearest(app, preferred_index);
}

void ChatDomainService::SortChatsByRecent(uam::AppState& app) const
{
	app.chats.Arrange([this](std::vector<ChatSession>& chats) { SortChatsByRecent(chats); });
}

void ChatDomainService::SortChatsByRecent(std::vector<ChatSession>& chats) const
{
	std::ranges::sort(chats,
	                  [](const ChatSession& a, const ChatSession& b)
	                  {
		                  const std::string_view a_recent = RecentChatTimestamp(a);
		                  const std::string_view b_recent = RecentChatTimestamp(b);
		                  if (a_recent != b_recent)
		                  {
			                  return a_recent > b_recent;
		                  }

		                  if (a.updated_at != b.updated_at)
		                  {
			                  return a.updated_at > b.updated_at;
		                  }

		                  return a.created_at > b.created_at;
	                  });
}

bool ChatDomainService::ShouldReplaceChatForDuplicateId(const ChatSession& candidate, const ChatSession& existing) const
{
	// An imported provider copy must not replace the UAM chat that owns it,
	// even when the imported transcript is newer or contains injected messages.
	if (!uam::strings::IsBlank(candidate.native_session_id) &&
	    chat_identity::NativeIdentityKeyForHistoryImport(candidate) == chat_identity::NativeIdentityKeyForHistoryImport(existing))
	{
		const bool candidate_owned = uam::strings::StartsWith(candidate.id, "chat-");
		const bool existing_owned = uam::strings::StartsWith(existing.id, "chat-");
		if (candidate_owned != existing_owned) return candidate_owned;
	}

	const std::size_t candidate_message_count = EffectiveMessageCount(candidate);
	const std::size_t existing_message_count = EffectiveMessageCount(existing);
	if (candidate_message_count != existing_message_count)
	{
		return candidate_message_count > existing_message_count;
	}

	if (candidate.messages_loaded != existing.messages_loaded)
	{
		return candidate.messages_loaded;
	}

	if (candidate.updated_at != existing.updated_at)
	{
		const auto updated_order = uam::time::CompareHistoryTimestamps(candidate.updated_at, existing.updated_at).order;
		if (updated_order != uam::time::HistoryTimestampOrder::Equal)
		{
			return updated_order == uam::time::HistoryTimestampOrder::After;
		}
	}

	if (candidate.created_at != existing.created_at)
	{
		const auto created_order = uam::time::CompareHistoryTimestamps(candidate.created_at, existing.created_at).order;
		if (created_order != uam::time::HistoryTimestampOrder::Equal)
		{
			return created_order == uam::time::HistoryTimestampOrder::After;
		}
	}

	if (candidate.linked_files.size() != existing.linked_files.size())
	{
		return candidate.linked_files.size() > existing.linked_files.size();
	}

	if (candidate.provider_id != existing.provider_id)
	{
		return !uam::strings::IsBlank(candidate.provider_id);
	}

	if (candidate.parent_chat_id != existing.parent_chat_id)
	{
		return !uam::strings::IsBlank(candidate.parent_chat_id);
	}

	if (candidate.branch_root_chat_id != existing.branch_root_chat_id)
	{
		return !uam::strings::IsBlank(candidate.branch_root_chat_id);
	}

	if (candidate.branch_from_message_index != existing.branch_from_message_index)
	{
		return candidate.branch_from_message_index > existing.branch_from_message_index;
	}

	return false;
}

std::vector<ChatSession> ChatDomainService::DeduplicateChatsById(std::vector<ChatSession> chats) const
{
	std::vector<ChatSession> deduped;
	deduped.reserve(chats.size());
	std::unordered_map<std::string, std::size_t> index_by_id;
	std::unordered_map<std::string, std::size_t> index_by_native_identity;
	index_by_id.reserve(chats.size());
	index_by_native_identity.reserve(chats.size());

	for (ChatSession& chat : chats)
	{
		chat.id = uam::strings::Trim(chat.id);

		if (chat.id.empty())
		{
			continue;
		}

		const std::string native_key = NativeDeduplicationKeyOrEmpty(chat);
		const bool has_native_identity = !native_key.empty();

		if (has_native_identity)
		{
			const auto native_it = index_by_native_identity.find(native_key);

			if (native_it != index_by_native_identity.end())
			{
				ChatSession& existing = deduped[native_it->second];

				if (ShouldReplaceChatForDuplicateId(chat, existing))
				{
					ReplaceDedupedChat(existing, std::move(chat), native_it->second, index_by_id, index_by_native_identity);
				}

				continue;
			}

			const auto id_it = index_by_id.find(chat.id);
			if (id_it != index_by_id.end())
			{
				ChatSession& existing = deduped[id_it->second];
				const std::string existing_native_key = NativeDeduplicationKeyOrEmpty(existing);

				if (!existing_native_key.empty() && existing_native_key == native_key)
				{
					if (ShouldReplaceChatForDuplicateId(chat, existing))
					{
						ReplaceDedupedChat(existing, std::move(chat), id_it->second, index_by_id, index_by_native_identity);
					}

					continue;
				}

				chat.id = chat.id + "--" + chat_identity::NativeIdentityKeyHash(native_key);
				while (index_by_id.contains(chat.id))
				{
					chat.id.push_back('_');
				}
			}

			const std::size_t next_index = deduped.size();
			RegisterChatIndexes(chat, next_index, index_by_id, index_by_native_identity);
			deduped.push_back(std::move(chat));
			continue;
		}

		const auto it = index_by_id.find(chat.id);

		if (it == index_by_id.end())
		{
			const std::size_t next_index = deduped.size();
			RegisterChatIndexes(chat, next_index, index_by_id, index_by_native_identity);
			deduped.push_back(std::move(chat));
			continue;
		}

		ChatSession& existing = deduped[it->second];

		if (ShouldReplaceChatForDuplicateId(chat, existing))
		{
			ReplaceDedupedChat(existing, std::move(chat), it->second, index_by_id, index_by_native_identity);
		}
	}

	SortChatsByRecent(deduped);
	return deduped;
}

void ChatDomainService::RefreshRememberedSelection(uam::AppState& app) const
{
	if (!app.settings.remember_last_chat)
	{
		app.settings.last_selected_chat_id.clear();
		return;
	}

	// Before startup has chosen a chat, nothing selected says nothing about the last one.
	if (app.chat_selection_pending && app.selected_chat_index < 0) return;
	app.settings.last_selected_chat_id = SelectedChatId(app);
}

void ChatDomainService::SelectChatById(uam::AppState& app, const std::string& chat_id) const
{
	const std::string target_chat_id = uam::strings::Trim(chat_id);
	const std::string previous_id = SelectedChatId(app);
	app.selected_chat_index = FindChatIndexById(app, target_chat_id);


	if (previous_id != target_chat_id)
	{
		app.composer_text.clear();
	}

	RefreshRememberedSelection(app);
}

ChatSession ChatDomainService::CreateNewChat(const std::string& folder_id, const std::string& provider_id, bool automatic_worktree, std::optional<std::string> git_base_branch_override) const
{
	ChatSession chat;
	chat.id = uam::chat_ids::NewChatId();
	chat.provider_id = uam::strings::Trim(provider_id);
	chat.remote_claude_session_unstarted = true;
	chat.parent_chat_id.clear();
	chat.branch_root_chat_id = chat.id;
	chat.branch_from_message_index = -1;
	chat.folder_id = uam::strings::Trim(folder_id);
	chat.created_at = uam::time::TimestampNow();
	chat.updated_at = chat.created_at;
	chat.interaction_at = uam::time::InteractionTimestampNow();
	chat.last_opened_at = chat.created_at;
	chat.title = "Chat " + chat.created_at;
	chat.git_base_branch_override = std::move(git_base_branch_override);
	if (automatic_worktree) chat.workspace_isolation_kind = uam::paths::kPendingGitWorktreeIsolationKind;
	return chat;
}

ChatDomainService::BranchHistoryIdentity ChatDomainService::CaptureBranchHistoryIdentity(const ChatSession& chat) const
{
	return {
	    .chat_id = chat.id,
	    .updated_at = chat.updated_at,
	    .provider_id = chat.provider_id,
	    .execution_host_id = chat.execution_host_id,
	    .native_identity_key = uam::chat_identity::NativeIdentityKeyForHistoryImport(chat),
	    .workspace_directory = chat.workspace_directory,
	    .workspace_isolation_kind = chat.workspace_isolation_kind,
	    .workspace_source_directory = chat.workspace_source_directory,
	    .workspace_base_ref = chat.workspace_base_ref,
	    .workspace_branch_name = chat.workspace_branch_name,
	    .workspace_worktree_directory = chat.workspace_worktree_directory,
	    .message_count = chat.messages_loaded ? chat.messages.size() : chat.persisted_message_count,
	    .messages_digest = chat.persisted_messages_digest,
	};
}

bool ChatDomainService::MatchesBranchHistoryIdentity(const ChatSession& chat, const BranchHistoryIdentity& identity) const
{
	const std::size_t message_count = chat.messages_loaded ? chat.messages.size() : chat.persisted_message_count;
	return chat.id == identity.chat_id && chat.updated_at == identity.updated_at &&
	       chat.provider_id == identity.provider_id && chat.execution_host_id == identity.execution_host_id &&
	       uam::chat_identity::NativeIdentityKeyForHistoryImport(chat) == identity.native_identity_key &&
	       chat.workspace_directory == identity.workspace_directory &&
	       chat.workspace_isolation_kind == identity.workspace_isolation_kind &&
	       chat.workspace_source_directory == identity.workspace_source_directory &&
	       chat.workspace_base_ref == identity.workspace_base_ref && chat.workspace_branch_name == identity.workspace_branch_name &&
	       chat.workspace_worktree_directory == identity.workspace_worktree_directory &&
	       message_count == identity.message_count && chat.persisted_messages_digest == identity.messages_digest;
}

std::optional<ChatSession> ChatDomainService::LoadBranchHistoryDetached(const std::filesystem::path& data_root,
	                                                                     const BranchHistoryIdentity& identity) const
{
	if (identity.chat_id.empty() || identity.messages_digest.empty()) return std::nullopt;
	std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(data_root, identity.chat_id, true);
	if (!loaded || !loaded->messages_loaded || !MatchesBranchHistoryIdentity(*loaded, identity)) return std::nullopt;
	return loaded;
}

std::shared_ptr<uam::BranchPreparationOwnership> ChatDomainService::BeginBranchPreparation(uam::AppState& app, const std::string& source_id, const std::string& existing_branch_id) const
{
	if (uam::AgentRunScheduler::HasPendingInitialMention(app, source_id) || uam::AgentRunScheduler::HasPendingInitialMention(app, existing_branch_id))
		return nullptr;
	if (FindChatById(app, source_id) == nullptr || !app.branch_preparations[source_id].expired()) return nullptr;
	const std::shared_ptr<uam::BranchPreparationOwnership> ownership = std::make_shared<uam::BranchPreparationOwnership>();
	ownership->existing_branch_id = existing_branch_id;
	app.branch_preparations[source_id] = ownership;
	return ownership;
}

bool ChatDomainService::ConsumeBranchPreparation(uam::AppState& app, const std::string& source_id, const std::shared_ptr<uam::BranchPreparationOwnership>& ownership) const
{
	const std::unordered_map<std::string, std::weak_ptr<uam::BranchPreparationOwnership>>::iterator pending = app.branch_preparations.find(source_id);
	if (ownership == nullptr || pending == app.branch_preparations.end() || pending->second.lock() != ownership) return false;
	app.branch_preparations.erase(pending);
	return true;
}

void ChatDomainService::CancelBranchPreparations(uam::AppState& app, const std::string& chat_id) const
{
	std::erase_if(app.branch_preparations, [&chat_id](const std::pair<const std::string, std::weak_ptr<uam::BranchPreparationOwnership>>& pending)
	{
		const std::shared_ptr<uam::BranchPreparationOwnership> ownership = pending.second.lock();
		const bool cancel = ownership == nullptr || pending.first == chat_id || ownership->existing_branch_id == chat_id;
		if (cancel && ownership != nullptr) ownership->cancellation.request_stop();
		return cancel;
	});
}

std::shared_ptr<ChatDomainService::ColdHistoryPreparation> ChatDomainService::BeginColdHistoryPreparation(uam::AppState& app, const std::string& chat_id) const
{
	const ChatSession* chat = FindChatById(app, chat_id);
	if (uam::AgentRunScheduler::HasPendingInitialMention(app, chat_id))
		return nullptr;
	if (chat == nullptr || chat->messages_loaded || app.worktree_operation_chat_ids.contains(chat_id) ||
	    app.pending_chat_save_at_by_chat_id.contains(chat_id)) return nullptr;
	const std::optional<std::string> revision = ChatRepository::ChatStorageRevision(app.data_root, chat_id);
	if (!revision) return nullptr;
	const std::shared_ptr<uam::BranchPreparationOwnership> ownership = BeginBranchPreparation(app, chat_id, "");
	if (!ownership) return nullptr;
	const std::shared_ptr<ColdHistoryPreparation> preparation = std::make_shared<ColdHistoryPreparation>();
	preparation->data_root = app.data_root;
	preparation->identity = CaptureBranchHistoryIdentity(*chat);
	preparation->snapshot = *chat;
	preparation->storage_revision = *revision;
	preparation->ownership = ownership;
	return preparation;
}

bool ChatDomainService::LoadColdHistoryPreparation(ColdHistoryPreparation& preparation, std::string& error) const
{
	if (preparation.ownership->cancellation.stop_requested()) return false;
	if (ChatRepository::ChatStorageRevision(preparation.data_root, preparation.identity.chat_id) != preparation.storage_revision ||
	    !ChatRepository::HydrateChatMessages(preparation.data_root, preparation.snapshot, &error) ||
	    preparation.ownership->cancellation.stop_requested() ||
	    !MatchesBranchHistoryIdentity(preparation.snapshot, preparation.identity) ||
	    ChatRepository::ChatStorageRevision(preparation.data_root, preparation.identity.chat_id) != preparation.storage_revision) return false;
	return true;
}

bool ChatDomainService::CompleteColdHistoryPreparation(uam::AppState& app, ColdHistoryPreparation& preparation) const
{
	if (!ConsumeBranchPreparation(app, preparation.identity.chat_id, preparation.ownership) ||
	    preparation.ownership->cancellation.stop_requested() || app.data_root != preparation.data_root ||
	    app.worktree_operation_chat_ids.contains(preparation.identity.chat_id) ||
	    app.pending_chat_save_at_by_chat_id.contains(preparation.identity.chat_id) ||
	    ChatRepository::ChatStorageRevision(app.data_root, preparation.identity.chat_id) != preparation.storage_revision) return false;
	ChatSession* current = FindChatById(app, preparation.identity.chat_id);
	if (current == nullptr || !MatchesPreparedBranchHistory(*current, preparation.identity, false, &preparation.snapshot)) return false;
	if (current->messages_loaded) return true;
	return ChatRepository::AdoptHydratedMessagesIfUnchanged(*current, std::move(preparation.snapshot),
	    preparation.identity.message_count, preparation.identity.messages_digest);
}

bool ChatDomainService::MatchesPreparedBranchHistory(const ChatSession& current, const BranchHistoryIdentity& identity, bool was_loaded, const ChatSession* loaded) const
{
	return MatchesBranchHistoryIdentity(current, identity) &&
	       (!was_loaded || current.messages_loaded) &&
	       (was_loaded || (loaded != nullptr && loaded->messages_loaded && MatchesBranchHistoryIdentity(*loaded, identity) &&
	                       (!current.messages_loaded || current.messages == loaded->messages)));
}

bool ChatDomainService::CreateBranchFromMessage(uam::AppState& app, const std::string& source_chat_id, int message_index, const std::optional<std::string>& replacement_content, const std::optional<std::string>& operation_id, bool* reused_existing_branch, const std::optional<std::vector<std::string>>& retained_attachment_ids, const ChatSession* prepared_source, const ChatSession* prepared_existing_branch, bool select_chat, std::string* branch_id_out) const
{
	return CreateBranchFromMessage(app, source_chat_id, message_index, replacement_content, operation_id, reused_existing_branch, retained_attachment_ids, prepared_source, prepared_existing_branch, nullptr, std::nullopt, select_chat, branch_id_out);
}

bool ChatDomainService::CreateBranchFromMessage(uam::AppState& app, const std::string& source_chat_id, int message_index, const std::optional<std::string>& replacement_content, const std::optional<std::string>& operation_id, bool* reused_existing_branch, const std::optional<std::vector<std::string>>& retained_attachment_ids, const ChatSession* prepared_source, const ChatSession* prepared_existing_branch, uam::PreparedBranchOriginals* prepared_originals, const std::optional<std::vector<std::string>>& retained_markdown_store_files, bool select_chat, std::string* branch_id_out) const
{
	if (branch_id_out != nullptr) branch_id_out->clear();
	if (reused_existing_branch != nullptr) *reused_existing_branch = false;
	if (uam::AgentRunScheduler::HasPendingInitialMention(app, source_chat_id))
	{
		app.status_line = "Wait for the delegated request to finish saving before branching.";
		return false;
	}
	const std::string normalized_operation_id = operation_id.has_value() ? uam::strings::Trim(*operation_id) : std::string();
	if (normalized_operation_id.size() > kMaxBranchOperationIdLength)
	{
		app.status_line = "Branch operation ID is too long.";
		return false;
	}
	const int source_index = FindChatIndexById(app, source_chat_id);

	if (source_index < 0)
	{
		app.status_line = "Branch source chat no longer exists.";
		return false;
	}

	const ChatSession& source = app.chats[source_index];
	const std::vector<Message>* source_messages = source.messages_loaded ? &source.messages.items() : nullptr;
	if (source_messages == nullptr && prepared_source != nullptr)
	{
		const BranchHistoryIdentity expected = CaptureBranchHistoryIdentity(source);
		if (prepared_source->messages_loaded && MatchesBranchHistoryIdentity(*prepared_source, expected))
			source_messages = &prepared_source->messages.items();
		else
		{
			app.status_line = "The source chat changed while loading; retry the branch.";
			return false;
		}
	}
	if (source_messages == nullptr)
	{
		std::string hydrate_warning;
		if (!ChatRepository::HydrateChatMessages(app.data_root, app.chats[source_index], &hydrate_warning))
		{
			app.status_line = uam::strings::NonEmptyOrFallback(hydrate_warning, "Failed to load branch source messages.");
			return false;
		}
		source_messages = &std::as_const(app.chats[source_index]).messages.items();
	}

	if (message_index < 0 || message_index >= static_cast<int>(source_messages->size()))
	{
		app.status_line = "Branch source message is no longer valid.";
		return false;
	}

	if ((*source_messages)[message_index].role != MessageRole::User)
	{
		app.status_line = "Branching is currently supported for user messages only.";
		return false;
	}

	const auto& selected_message = (*source_messages)[message_index];
	std::vector<std::string> selected_skill_files, selected_skill_blocks;
	if (!SelectBranchSkills(selected_message, retained_markdown_store_files, selected_skill_files, selected_skill_blocks))
	{
		app.status_line = "Skill selection must contain unique files with captured prompt snapshots from the source message.";
		return false;
	}
	if (retained_markdown_store_files && prepared_source != nullptr && source.messages_loaded && (prepared_source->id != source.id || !prepared_source->messages_loaded || !BranchSkillPrefixMatches(*source_messages, prepared_source->messages, message_index, selected_message.markdown_store_files, selected_message.markdown_store_prompt_blocks)))
	{
		app.status_line = "The source chat's skills changed while preparing; retry the branch.";
		return false;
	}
	std::vector<MessageAttachment> selected_attachments = selected_message.attachments;
	if (retained_attachment_ids.has_value())
	{
		std::set<std::string> retained;
		for (const std::string& attachment_id : *retained_attachment_ids)
		{
			const std::size_t matches = std::ranges::count((*source_messages)[message_index].attachments, attachment_id, &MessageAttachment::id);
			if (attachment_id.empty() || !retained.insert(attachment_id).second || matches != 1)
			{
				app.status_line = "Attachment selection must contain unique IDs from the source message.";
				return false;
			}
		}
		std::erase_if(selected_attachments, [&retained](const MessageAttachment& attachment) { return !retained.contains(attachment.id); });
	}
	if (!normalized_operation_id.empty())
	{
		for (const ChatSession& existing_summary : app.chats)
		{
			if (existing_summary.branch_operation_id == normalized_operation_id)
			{
				ChatSession* existing = FindChatById(app, existing_summary.id);
				if (existing == nullptr) continue;
				const ChatSession* existing_history = existing->messages_loaded ? existing : nullptr;
				if (existing_history == nullptr && prepared_existing_branch != nullptr)
				{
					const BranchHistoryIdentity expected = CaptureBranchHistoryIdentity(*existing);
					if (prepared_existing_branch->messages_loaded && MatchesBranchHistoryIdentity(*prepared_existing_branch, expected))
						existing_history = prepared_existing_branch;
					else
					{
						app.status_line = "The existing branch changed while loading; retry the branch.";
						return false;
					}
				}
				ChatSession hydrated_existing;
				if (existing_history == nullptr)
				{
					hydrated_existing = *existing;
					if (!ChatRepository::HydrateChatMessages(app.data_root, hydrated_existing, nullptr))
					{
						app.status_line = "The existing branch history could not be loaded.";
						return false;
					}
					existing_history = &hydrated_existing;
				}
				const bool same_request = existing->parent_chat_id == source_chat_id && existing->branch_from_message_index == message_index && existing->branch_message_edited == replacement_content.has_value() && (!replacement_content.has_value() || (message_index < static_cast<int>(existing_history->messages.size()) && existing_history->messages[message_index].content == *replacement_content)) && message_index < static_cast<int>(existing_history->messages.size()) && uam::BranchRequestAttachmentsEquivalent(selected_attachments, existing_history->messages[message_index].attachments, source.id, existing->id) && BranchSkillPrefixMatches(*source_messages, existing_history->messages, message_index, selected_skill_files, selected_skill_blocks);
				if (!same_request)
				{
					app.status_line = "Branch operation ID was already used for a different branch request.";
					return false;
				}
				if (select_chat) SelectChatById(app, existing->id);
				if (branch_id_out != nullptr) *branch_id_out = existing->id;
				if (reused_existing_branch != nullptr) *reused_existing_branch = true;
				return true;
			}
		}
	}
	if (uam::ChatHasActiveAcpSession(app, source.id) || uam::ChatHasBusyCliTerminal(app, source.id))
	{
		app.status_line = "Wait for the active turn to finish before branching.";
		return false;
	}
	if (app.worktree_operation_chat_ids.contains(source.id))
	{
		app.status_line = "Wait for the source chat's worktree operation to finish before branching.";
		return false;
	}

	if (replacement_content.has_value() && uam::strings::IsBlank(*replacement_content) && selected_attachments.empty() && (!retained_markdown_store_files || selected_skill_files.empty()))
	{
		app.status_line = "Edited message content is required.";
		return false;
	}
	// Matches the browser preview: an unedited blank input needs retained context.
	if (!replacement_content.has_value() && uam::strings::IsBlank(selected_message.content) && selected_attachments.empty() && selected_skill_files.empty())
	{
		app.status_line = "Branch message content or context is required.";
		return false;
	}

	if (prepared_originals && (!prepared_originals->MatchesRequest(app.data_root, source.id, message_index, retained_attachment_ids, retained_markdown_store_files) || FindChatById(app, prepared_originals->FinalBranchId()) != nullptr || ChatRepository::ChatStorageRevision(app.data_root, prepared_originals->FinalBranchId()) != std::optional<std::string>("missing")))
	{
		app.status_line = "The prepared branch changed; retry the branch.";
		return false;
	}
	ChatSession branch = CreateNewChat(source.folder_id, source.provider_id);
	if (prepared_originals)
		branch.id = prepared_originals->FinalBranchId();
	branch.native_session_id.clear();
	branch.parent_chat_id = source.id;
	// A branch keeps chat_create provenance so it cannot bypass the depth-1 rule; the retry key stays with the original.
	branch.created_by_chat_id = source.created_by_chat_id;
	// A branch of an automation chat stays under its token, cap and Git policy; the approval hold is never copied.
	branch.automation_token_id = source.automation_token_id;
	branch.automation_token_name = source.automation_token_name;
	branch.automation_max_iterations = source.automation_max_iterations;
	branch.automation_git_permission = source.automation_git_permission;
	branch.branch_root_chat_id = uam::strings::NonEmptyOrFallback(source.branch_root_chat_id, source.id);
	branch.branch_from_message_index = message_index;
	branch.branch_message_edited = replacement_content.has_value();
	branch.branch_operation_id = normalized_operation_id;
	branch.linked_files = source.linked_files;
	branch.execution_host_id = source.execution_host_id;
	branch.model_id = source.model_id;
	branch.reviewer_model_id = source.reviewer_model_id;
	branch.reasoning_effort = source.reasoning_effort;
	branch.provider_option_choices = source.provider_option_choices;
	branch.service_tier = source.service_tier;
	branch.service_tier_explicit = source.service_tier_explicit;
	branch.extra_flags = source.extra_flags;
	branch.approval_mode = source.approval_mode;
	branch.uam_agent_id = source.uam_agent_id;
	uam::custom_acp::InheritChatAgent(branch, source, source.messages_loaded ? source : *prepared_source);
	branch.command_safety_tier = source.command_safety_tier;
	branch.computer_use_backend = source.computer_use_backend;
	uam::memory_policy::CopyToSeparateChat(app, source, branch);
	branch.small_model_mode = source.small_model_mode;
	branch.imported_read_only = source.imported_read_only;
	branch.active_goal_id.clear();
	if (source.goal_owner_chat_id.empty())
	{
		for (const Goal& source_goal : source.goals)
		{
			Goal branch_goal = source_goal;
			branch_goal.id.clear();
			for (int attempt = 0; attempt < 4 && branch_goal.id.empty(); ++attempt)
			{
				const std::string candidate = uam::GoalService::GenerateGoalId();
				if (candidate.empty()) continue;
				const bool id_in_use = std::ranges::any_of(app.chats, [&candidate](const ChatSession& chat)
				{
					return std::ranges::any_of(chat.goals, [&candidate](const Goal& goal)
					{
						return goal.id == candidate;
					});
				});
				const bool id_already_cloned = std::ranges::any_of(branch.goals, [&candidate](const Goal& goal)
				{
					return goal.id == candidate;
				});
				if (!id_in_use && !id_already_cloned) branch_goal.id = candidate;
			}
			if (branch_goal.id.empty())
			{
				app.status_line = "Failed to create independent goal snapshots for the branch.";
				return false;
			}
			if (branch_goal.status == GoalStatus::Active) branch_goal.status = GoalStatus::Paused;
			branch.goals.push_back(std::move(branch_goal));
		}
	}
	const bool branch_from_git_worktree = uam::paths::IsGitWorktreeIsolated(source);
	if (!branch_from_git_worktree) branch.workspace_isolation_kind = source.workspace_isolation_kind;
	branch.workspace_directory = branch_from_git_worktree ? source.workspace_source_directory : uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, source));
	branch.acp_unsent_prompt_recoveries.clear();
	branch.messages.assign(source_messages->begin(), source_messages->begin() + message_index + 1);
	branch.messages.back().attachments = std::move(selected_attachments);
	branch.messages.back().markdown_store_files = std::move(selected_skill_files);
	branch.messages.back().markdown_store_prompt_blocks = std::move(selected_skill_blocks);
	if (replacement_content.has_value())
	{
		branch.messages.back().content = *replacement_content;
	}
	const Message& original_input = (*source_messages)[static_cast<std::size_t>(message_index)];
	Message& branch_input = branch.messages.back();
	if (branch_input.content != original_input.content || branch_input.attachments != original_input.attachments ||
	    branch_input.markdown_store_files != original_input.markdown_store_files || branch_input.markdown_store_prompt_blocks != original_input.markdown_store_prompt_blocks)
		branch_input.input_write_completed = false;
		branch_input.input_delivery_tracked = false; // A copy in a branch was never dispatched from it.
	// Asset-bearing default calls are worker/test-only. The only production CEF
	// caller supplies a bounded-worker prepared token, including for cold history.
	std::unique_ptr<uam::PreparedBranchOriginals> synchronous_originals;
	const ChatSession& asset_source = source.messages_loaded ? source : *prepared_source;
	if (!prepared_originals && uam::BranchPrefixHasOwnedOriginals(asset_source, message_index))
	{
		synchronous_originals = uam::PreparedBranchOriginals::Prepare(app.data_root, asset_source, branch.id, message_index, retained_attachment_ids, app.status_line, {}, retained_markdown_store_files);
		if (!synchronous_originals)
			return false;
		prepared_originals = synchronous_originals.get();
	}
	if (prepared_originals && !prepared_originals->MatchesSource(asset_source))
	{
		app.status_line = "The source chat's attachments or skills changed while preparing; retry the branch.";
		return false;
	}
	if (prepared_originals && !prepared_originals->ApplyTo(branch, app.status_line))
		return false;
	std::string original_ack_warning;
	std::string branch_base_warning;
	branch.updated_at = uam::time::TimestampNow();
	branch.interaction_at = uam::time::InteractionTimestampNow();
	branch.last_opened_at = branch.updated_at;
	branch.title = BranchTitleFromMessage(branch.messages.back().content);
	if (branch_from_git_worktree)
	{
		// Newest first: where the worktree was when this message was sent, or else when the turn before it finished. Anything
		// but the first can miss commits, so the branch then says so.
		std::vector<std::string> starts;
		std::size_t exact_starts = 0;
		bool passed_a_turn = false;
		for (int index = message_index; index >= 0; --index)
		{
			const Message& message = (*source_messages)[index];
			const bool finished_turn = message.role == MessageRole::Assistant;
			if (finished_turn && index == message_index) continue;
			const std::string& recorded = !message.workspace_head_sha.empty() || !finished_turn ? message.workspace_head_sha : message.checkpoint_sha;
			if (!recorded.empty()) starts.push_back(recorded);
			passed_a_turn = passed_a_turn || finished_turn;
			if (!passed_a_turn) exact_starts = starts.size();
		}
		starts.push_back(source.workspace_base_ref);
		if (!passed_a_turn) exact_starts = starts.size();
		uam::GitWorktreeOperationResult created;
		std::size_t used = 0;
		for (; used < starts.size(); ++used)
		{
			created = uam::IsolationProviderFor(app, source).CreateBranchIsolation(app, source, branch, starts[used]);
			if (created.ok || !created.base_unavailable) break;
		}
		if (created.ok && used >= exact_starts)
			branch_base_warning = " UAM has no record of the exact commit for this message, so commits made just before it may be missing from the new branch.";
		if (!created.ok)
		{
			app.status_line = created.message;
			return false;
		}
	}

	const ProviderProfile& branch_provider = ProviderResolutionService().ProviderForChatOrDefault(app, branch);
	if (!ProviderRuntime::SaveHistory(branch_provider, app.data_root, branch))
	{
		std::string cleanup_error;
		if (branch_from_git_worktree && !uam::IsolationProviderFor(app, branch).RemoveUnusedBranchIsolation(app, branch, &cleanup_error))
		{
			uam::diagnostics::Write("[chat-branch] Could not remove the unsaved branch's worktree: " + cleanup_error);
			app.status_line = "Failed to save branch chat; its isolated worktree was kept.";
		}
		else app.status_line = "Failed to save branch chat.";
		return false;
	}

	if (prepared_originals)
	{
		prepared_originals->NotePrimaryAcknowledged();
		if (synchronous_originals && !synchronous_originals->AcknowledgeOriginals(original_ack_warning))
			original_ack_warning = " Attached originals were kept, but their save could not be fully confirmed.";
	}
	const std::string previous_selected_chat_id = SelectedChatId(app);
	app.chats.push_back(branch);
	ChatBranching::Normalize(app.chats);
	SortChatsByRecent(app);
	// Reindex the existing selection before comparing IDs after the sort.
	app.selected_chat_index = FindChatIndexById(app, previous_selected_chat_id);
	if (select_chat) SelectChatById(app, branch.id);
	else RefreshRememberedSelection(app);
	if (!PersistenceCoordinator().SaveSettings(app))
	{
		std::string cleanup_error;
		if (branch_from_git_worktree && !uam::IsolationProviderFor(app, branch).RemoveUnusedBranchIsolation(app, branch, &cleanup_error))
		{
			uam::diagnostics::Write("[chat-branch] Could not remove the unselected branch's worktree: " + cleanup_error);
			app.status_line = "Could not save the branch selection, and the branch was kept because its worktree could not be removed.";
			return false;
		}
		app.chats.erase_if([&branch](const ChatSession& chat) { return chat.id == branch.id; });
		if (select_chat) SelectChatById(app, previous_selected_chat_id);
		else
		{
			app.selected_chat_index = FindChatIndexById(app, previous_selected_chat_id);
			RefreshRememberedSelection(app);
		}
		(void)ChatRepository::DeleteChatStorageFiles(app.data_root, branch.id, "branch_settings_rollback");
		app.status_line = "Failed to persist branch selection.";
		return false;
	}

	const ChatSession* selected_branch = SelectedChat(app);
	if (select_chat && selected_branch != nullptr && ProviderResolutionService().ChatUsesCliOutput(app, *selected_branch))
	{
		uam::MarkSelectedCliTerminalForLaunch(app);
	}

	if (branch_id_out != nullptr) *branch_id_out = branch.id;
	app.status_line = replacement_content.has_value() ? "Edited message opened in a new branch." : "Chat reverted in a new branch.";
	app.status_line += branch_base_warning + original_ack_warning;
	return true;
}

void ChatDomainService::AddMessage(ChatSession& chat, const MessageRole role, const std::string& text) const
{
	AppendMessage(chat, role, text);
}

void ChatDomainService::AddMessageWithAnalytics(ChatSession& chat, const MessageRole role, const std::string& text, const MessageAnalytics& analytics) const
{
	AppendMessage(chat, role, text, &analytics);
}

void ChatDomainService::MarkChatNeedsAttention(uam::AppState& app, const std::string& chat_id, bool background_save_queued) const
{
	ChatSession* chat = FindChatById(app, chat_id);
	if (chat == nullptr) return;
	if (const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat_id))
		chat->interaction_at = uam::time::LatestInteractionTimestamp(chat->interaction_at, session->interaction_at);
	const std::string root_id = uam::strings::NonEmptyOrFallback(chat->branch_root_chat_id, chat->parent_chat_id);
	if (!root_id.empty() && root_id != chat_id)
	{
		ChatSession* root = FindChatById(app, root_id);
		if (root != nullptr && root->snoozed_until_ms != 0)
		{
			root->snoozed_until_ms = 0;
			if (!app.data_root.empty()) app.pending_chat_save_at_by_chat_id[root_id] = 0.0;
		}
	}
	chat->snoozed_until_ms = 0;
	chat->attention_revision = uam::chat_ids::NewChatId();
	// ponytail: every trigger (turn end, failure, permission, tool update) is a UAM rule; a model-backed attention decision (#363) adds a source argument.
	chat->attention_source = kDecisionSourceFilter;
	app.chats_with_unseen_updates.insert(chat_id);
	// Runs from provider output on the poll thread: never fall back to a synchronous full transcript save.
	// A caller that has just queued an ordinary background save of this chat leaves these fields to that save.
	if (app.data_root.empty() || background_save_queued) return;
	if (!ChatRepository::SaveLastOpenedAt(app.data_root, *chat, false))
		app.pending_chat_save_at_by_chat_id[chat_id] = 0.0;
}

bool ChatDomainService::AcknowledgeChatAttention(uam::AppState& app, const std::string& chat_id, const std::string& revision) const
{
	ChatSession* chat = FindChatById(app, chat_id);
	if (chat == nullptr) return false;
	if (revision.empty() || AttentionRevision(app, *chat) != revision) return true;
	const std::string previous_revision = chat->attention_revision;
	const std::string previous_opened = chat->last_opened_at;
	chat->attention_revision.clear();
	chat->last_opened_at = uam::time::LaterHistoryTimestamp(uam::time::TimestampNow(), chat->updated_at);
	if (!app.data_root.empty() && !ChatRepository::SaveLastOpenedAt(app.data_root, *chat))
	{
		chat->attention_revision = previous_revision;
		chat->last_opened_at = previous_opened;
		return false;
	}
	app.chats_with_unseen_updates.erase(chat_id);
	return true;
}

bool ChatDomainService::ValidateChatSnooze(const uam::AppState& app, const std::string& chat_id, const std::int64_t until_ms, std::string* error_out) const
{
	const std::function<bool(const char*)> fail = [error_out](const char* error)
	{
		if (error_out != nullptr) *error_out = error;
		return false;
	};
	if (FindChatById(app, chat_id) == nullptr) return fail("Chat no longer exists.");
	if (until_ms != 0 && (until_ms <= uam::time::SystemEpochMillisecondsNow() || until_ms > 8'640'000'000'000'000LL))
		return fail("Choose a future wake time.");
	if (until_ms != 0)
	{
		for (const ChatSession& candidate : app.chats)
		{
			const std::string root = uam::strings::NonEmptyOrFallback(candidate.branch_root_chat_id,
			    uam::strings::NonEmptyOrFallback(candidate.parent_chat_id, candidate.id));
			if (candidate.id != chat_id && root != chat_id) continue;
			const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, candidate.id);
			if (!candidate.acp_queued_prompts.empty() || (session != nullptr &&
			    (session->waiting_for_permission || session->waiting_for_user_input || !session->queued_prompt.empty())))
				return fail("Respond to pending requests or queued messages before snoozing.");
		}
	}
	return true;
}

bool ChatDomainService::SetChatSnoozedUntil(uam::AppState& app, const std::string& chat_id, const std::int64_t until_ms, std::string* error_out) const
{
	if (!ValidateChatSnooze(app, chat_id, until_ms, error_out)) return false;
	ChatSession* chat = FindChatById(app, chat_id);
	const std::int64_t previous = chat->snoozed_until_ms;
	const std::string previous_settled = chat->settled_at;
	const std::string previous_interaction = chat->interaction_at;
	chat->snoozed_until_ms = until_ms;
	if (until_ms == 0 && previous != 0)
	{
		chat->settled_at.clear();
		chat->interaction_at = uam::time::InteractionTimestampNow();
	}
	if (until_ms == previous) return true;
	if (!app.data_root.empty() && !ChatRepository::SaveLastOpenedAt(app.data_root, *chat))
	{
		chat->snoozed_until_ms = previous;
		chat->settled_at = previous_settled;
		chat->interaction_at = previous_interaction;
		if (error_out != nullptr) *error_out = "Could not save the wake time.";
		return false;
	}
	return true;
}

bool ChatDomainService::SetChatSettled(uam::AppState& app, const std::string& chat_id, const bool settled) const
{
	ChatSession* chat = FindChatById(app, chat_id);
	if (chat == nullptr) return false;
	const std::string previous = chat->settled_at;
	chat->settled_at = settled ? uam::time::LatestInteractionTimestamp(uam::time::InteractionTimestampNow(), chat->interaction_at) : "";
	if (chat->settled_at == previous) return true;
	if (!app.data_root.empty() && !ChatRepository::SaveLastOpenedAt(app.data_root, *chat))
	{
		chat->settled_at = previous;
		return false;
	}
	return true;
}

std::string ChatDomainService::AttentionRevision(const uam::AppState& app, const ChatSession& chat) const
{
	if (!chat.attention_revision.empty()) return chat.attention_revision;
	// Selection stamps local time while native imports carry ISO UTC; compare instants, not strings (#629).
	if (app.chats_with_unseen_updates.contains(chat.id) ||
	    (!chat.last_opened_at.empty() && uam::time::HistoryTimestampIsAfter(chat.updated_at, chat.last_opened_at)))
		return "legacy:" + chat.updated_at;
	return "";
}
