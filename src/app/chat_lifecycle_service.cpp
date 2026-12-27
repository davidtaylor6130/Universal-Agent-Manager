#include "app/agent_run_scheduler.h"
#include "chat_lifecycle_service.h"

#include "common/config/build_features.h"
#if UAM_ENABLE_RUNTIME_CUSTOM_ACP
#include "common/provider/custom_acp_config.h"
#endif

#include "core/chat_import_utils.h"

#include "app/chat_domain_service.h"
#include "app/computer_use_service.h"
#include "app/git_worktree_service.h"
#include "app/managed_subagent_control_service.h"
#include "app/vcs_commit_service.h"
#include "app/vcs_provider.h"
#include "app/worktree_launch_preparation_service.h"
#include "app/persistence_coordinator.h"
#include "app/provider_resolution_service.h"
#include "app/runtime_orchestration_services.h"
#include "app/startup_native_import_service.h"
#include "cef/state_serializer.h"
#include "common/chat/chat_branching.h"
#include "common/chat/conversation_handoff.h"
#include "common/chat/chat_ids.h"
#include "common/chat/chat_folder_store.h"
#include "common/chat/chat_repository.h"
#include "common/chat/chat_transcript_snapshot.h"
#include "common/chat/native_chat_identity.h"
#include "common/config/provider_chat_defaults.h"
#include "common/memory/memory_levels.h"
#include "common/paths/app_paths.h"
#include "common/paths/workspace_root.h"
#include "common/provider/custom_acp_chat.h"
#include "common/provider/excluded_provider_data.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_runtime.h"
#include "app/execution_routing_integration.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/runtime/terminal_common.h"
#include "common/runtime/app_time.h"
#include "common/runtime/terminal/terminal_chat_sync.h"
#include "common/runtime/terminal/terminal_identity.h"
#include "common/runtime/terminal/terminal_provider_cli.h"
#include "common/security/permission_change_log.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/io_utils.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <map>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
	/// <summary>Chats one deletion takes, still owned by the live list while its safeguards are checked.</summary>
	struct DeletedChatsSelection
	{
		std::vector<const ChatSession*> chats;
		std::unordered_set<std::string> ids;
	};

	/// <summary>Lookups shared by every check of one request, so a selection costs one pass over the chats and runs.</summary>
	struct DeletionLookup
	{
		std::unordered_map<std::string, const ChatSession*> chats_by_id;
		/// Finished sub-agents' transcripts. They are not in the chat list and only go together with their root chat.
		std::unordered_map<std::string, const ChatSession*> archived_agents_by_id;
		std::unordered_map<std::string, std::vector<std::string>> dependents_by_owner;
		std::unordered_map<std::string, std::vector<const ChatSession*>> chats_by_folder;
		std::unordered_set<std::string> folder_ids;
		std::vector<const AgentRun*> active_runs;
		std::vector<const ChatSession*> unconfirmed_roots;
	};

	bool ContainsDeletedChatId(const std::unordered_set<std::string>& deleted_chat_ids, const std::string& chat_id)
	{
		const std::string normalized_chat_id = uam::strings::Trim(chat_id);
		return !normalized_chat_id.empty() && deleted_chat_ids.contains(normalized_chat_id);
	}

	bool ChatBelongsToFolder(const ChatSession& chat, const std::string& folder_id)
	{
		return uam::strings::TrimmedEquals(chat.folder_id, folder_id);
	}

	bool ChatHasDeletionBlockingRuntime(const uam::AppState& app, const std::string& chat_id, const ChatSession* known_chat = nullptr)
	{
		if (uam::AgentRunScheduler::HasPendingInitialMention(app, chat_id))
			return true;
		for (const uam::CliContextPreparationTask& task : app.cli_context_preparation_tasks)
		{
			if (task.state && task.state->chat_id == chat_id && !task.state->finished.load()) return true;
		}
		const ChatSession* chat = known_chat != nullptr ? known_chat : ChatDomainService().FindChatById(app, chat_id);
		if (chat != nullptr && chat->side_cleanup_stop_finished)
		{
			if (!chat->side_cleanup_stop_finished->load()) return true;
			for (const uam::AsyncAcpProcessStopTask& task : app.acp_process_stop_tasks)
				if (task.finished == chat->side_cleanup_stop_finished && task.observe_exit && (!task.finished->load() || !task.result->exit_confirmed)) return true;
		}
		if (chat != nullptr &&
		    (chat->remote_turn_reconnect_pending || chat->remote_stop_cleanup_pending ||
		     chat->remote_restart_pending) &&
		    chat->execution_host_id != uam::execution_hosts::kLocalHostId &&
		    !chat->imported_read_only)
		{
			return true;
		}
		if (uam::ChatHasRunningRuntime(app, chat_id))
		{
			return true;
		}
		const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat_id);
		return session != nullptr &&
		       (session->remote_stop_pending ||
		        session->remote_stop_unconfirmed ||
		        (session->running &&
		         ((chat != nullptr &&
		           chat->execution_host_id != uam::execution_hosts::kLocalHostId) ||
		          uam::AcpSessionHasBlockingRuntimeWork(*session))) ||
		        session->reconnect_pending || session->recovering_remote_turn);
	}

	bool BeginIdleRemoteStopForDeletion(uam::AppState& app, const std::string& chat_id, const ChatSession* known_chat = nullptr)
	{
		const ChatSession* chat = known_chat != nullptr ? known_chat : ChatDomainService().FindChatById(app, chat_id);
		uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat_id);
		if (chat == nullptr || session == nullptr ||
		    !session->running || session->remote_stop_unconfirmed ||
		    chat->execution_host_id == uam::execution_hosts::kLocalHostId ||
		    uam::AcpSessionHasBlockingRuntimeWork(*session))
		{
			return false;
		}
		(void)uam::StopAcpSession(app, chat_id);
		return true;
	}

	bool FolderHasRunningChat(const uam::AppState& app, const std::string& folder_id)
	{
		return std::ranges::any_of(app.chats, [&app, &folder_id](const ChatSession& chat) {
			return ChatBelongsToFolder(chat, folder_id) && ChatHasDeletionBlockingRuntime(app, chat.id);
		});
	}

	bool SaveChatHistory(uam::AppState& app, const ChatSession& chat)
	{
		const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
		return ProviderRuntime::SaveHistory(provider, app.data_root, chat);
	}

	bool SaveChatHistories(uam::AppState& app, const std::vector<ChatSession>& chats)
	{
		bool all_saved = true;
		for (const ChatSession& chat : chats)
		{
			if (!SaveChatHistory(app, chat))
			{
				all_saved = false;
			}
		}
		return all_saved;
	}

	struct MovedChatsSave
	{
		bool saved = false;
		bool rolled_back = false;
		// Chats whose move reached disk and could not be undone, with the folder ID their file now holds.
		std::unordered_map<std::string, std::string> kept_folder_by_chat_id;
	};

	// Saves each moved chat; if any save fails, puts back every chat that did move. moved[i] and originals[i] are the
	// same chat. The result says which moves stayed on disk so memory can match the files.
	MovedChatsSave SaveMovedChats(uam::AppState& app, const std::vector<ChatSession>& moved, const std::vector<ChatSession>& originals)
	{
		MovedChatsSave outcome;
		std::vector<bool> moved_on_disk(moved.size(), false);
		outcome.saved = true;
		for (std::size_t index = 0; index < moved.size(); ++index)
		{
			moved_on_disk[index] = SaveChatHistories(app, {moved[index]});
			outcome.saved = moved_on_disk[index] && outcome.saved;
		}
		if (outcome.saved) return outcome;
		outcome.rolled_back = true;
		for (std::size_t index = 0; index < moved.size(); ++index)
		{
			// A failed save may still have published the file, so put every chat back. Only a chat whose move is
			// known to be on disk blocks dropping the new workspaces when it cannot be put back.
			if (SaveChatHistories(app, {originals[index]}) || !moved_on_disk[index]) continue;
			outcome.rolled_back = false;
			outcome.kept_folder_by_chat_id[moved[index].id] = moved[index].folder_id;
		}
		return outcome;
	}

	void ApplyKeptChatMoves(std::vector<ChatSession>& chats, const MovedChatsSave& outcome)
	{
		for (ChatSession& chat : chats)
		{
			const auto kept = outcome.kept_folder_by_chat_id.find(chat.id);
			if (kept != outcome.kept_folder_by_chat_id.end()) chat.folder_id = kept->second;
		}
	}

	bool IsTerminalAgentRun(const AgentRun& run)
	{
		return run.status == "completed" || run.status == "failed" ||
		       run.status == "cancelled" || run.status == "interrupted";
	}

	/// <summary>Roots whose saved request is not confirmed yet; a deletion must not rewrite their lineage.</summary>
	std::vector<const ChatSession*> UnconfirmedInitialRoots(const uam::AppState& app)
	{
		std::vector<const ChatSession*> roots;
		if (app.managed_initial_mentions.empty() && app.managed_initial_runtime_owners.empty()) return roots;
		for (const ChatSession& chat : app.chats)
			if (uam::AgentRunScheduler::HasUnconfirmedInitialRootPublication(app, chat)) roots.push_back(&chat);
		return roots;
	}

	/// <summary>A chat, or a finished sub-agent's transcript that is deleted with its root chat.</summary>
	const ChatSession* FindDeletionTarget(const DeletionLookup& lookup, const std::string& id)
	{
		for (const std::unordered_map<std::string, const ChatSession*>* chats : {&lookup.chats_by_id, &lookup.archived_agents_by_id})
			if (const auto found = chats->find(id); found != chats->end()) return found->second;
		return nullptr;
	}

	DeletionLookup BuildDeletionLookup(const uam::AppState& app)
	{
		DeletionLookup lookup;
		lookup.chats_by_id.reserve(app.chats.size());
		for (const ChatSession& chat : app.chats)
		{
			lookup.chats_by_id.emplace(uam::strings::Trim(chat.id), &chat);
			lookup.chats_by_folder[uam::strings::Trim(chat.folder_id)].push_back(&chat);
			const std::string owner = uam::strings::Trim(chat.goal_owner_chat_id);
			if (!owner.empty()) lookup.dependents_by_owner[owner].push_back(chat.id);
			const std::string parent = uam::strings::Trim(chat.temporary_parent_chat_id);
			if (!parent.empty() && parent != owner) lookup.dependents_by_owner[parent].push_back(chat.id);
		}
		if (app.hidden_agent_chat_ownership.data_root == app.data_root)
			for (const ChatSession& chat : app.hidden_agent_chat_ownership.chats)
			{
				if (lookup.chats_by_id.contains(chat.id) || uam::excluded_provider_data::IsExcluded(chat.provider_id)) continue;
				lookup.archived_agents_by_id.emplace(chat.id, &chat);
				// The link saved in the transcript names its root once the run's own record is gone.
				const auto root = lookup.chats_by_id.find(chat.managed_root_chat_id);
				if (root != lookup.chats_by_id.end() && uam::ManagedSubagentControlService::SavedRootLinkMatches(*root->second, chat))
					lookup.dependents_by_owner[root->first].push_back(chat.id);
			}
		for (const AgentRun& run : app.agent_runs)
		{
			if (!IsTerminalAgentRun(run)) lookup.active_runs.push_back(&run);
			const std::string owner = uam::strings::Trim(run.root_chat_id);
			const ChatSession* transcript = FindDeletionTarget(lookup, uam::strings::Trim(run.transcript_chat_id));
			if (!owner.empty() && transcript != nullptr && uam::strings::TrimmedEquals(transcript->agent_run_id, run.id))
				lookup.dependents_by_owner[owner].push_back(transcript->id);
		}
		for (const ChatFolder& folder : app.folders) lookup.folder_ids.insert(uam::strings::Trim(folder.id));
		lookup.unconfirmed_roots = UnconfirmedInitialRoots(app);
		return lookup;
	}

	const ChatSession* FindChat(const DeletionLookup& lookup, const std::string& id)
	{
		const std::unordered_map<std::string, const ChatSession*>::const_iterator found = lookup.chats_by_id.find(id);
		return found == lookup.chats_by_id.end() ? nullptr : found->second;
	}

	void ExpandDependentChatIds(const DeletionLookup& lookup,
	                            std::vector<std::string>& target_chat_ids,
	                            std::unordered_set<std::string>& deleted_chat_ids)
	{
		for (std::size_t owner_index = 0; owner_index < target_chat_ids.size(); ++owner_index)
		{
			const std::unordered_map<std::string, std::vector<std::string>>::const_iterator dependents = lookup.dependents_by_owner.find(target_chat_ids[owner_index]);
			if (dependents == lookup.dependents_by_owner.end()) continue;
			for (const std::string& id : dependents->second)
			{
				if (deleted_chat_ids.insert(id).second) target_chat_ids.push_back(id);
			}
		}
	}

	bool HasActiveDependentAgentRun(const DeletionLookup& lookup,
	                                const std::unordered_set<std::string>& chat_ids)
	{
		return std::ranges::any_of(lookup.active_runs, [&](const AgentRun* run)
		{
			return chat_ids.contains(run->root_chat_id) || chat_ids.contains(run->transcript_chat_id);
		});
	}

	bool DeletionRewritesUnconfirmedInitialRoot(const uam::AppState& app, const std::vector<const ChatSession*>& unconfirmed_roots, const std::unordered_set<std::string>& deleted_ids)
	{
		std::unordered_map<std::string, const ChatSession*> protected_roots;
		for (const ChatSession* chat : unconfirmed_roots)
			if (!deleted_ids.contains(chat->id)) protected_roots.emplace(chat->id, chat);
		if (protected_roots.empty())
			return false;

		// Match the existing deletion normalization exactly without copying transcript bodies.
		// These are the fields read by ChatBranching and its native-history identity lookup.
		std::vector<ChatSession> lineage;
		lineage.reserve(app.chats.size());
		for (const ChatSession& chat : app.chats)
			lineage.push_back(ChatBranching::LineageOnly(chat));
		ChatBranching::ReparentChildrenAfterDeletes(lineage, deleted_ids);
		std::erase_if(lineage, [&](const ChatSession& chat) { return deleted_ids.contains(chat.id); });
		ChatBranching::Normalize(lineage);
		for (const ChatSession& chat : lineage)
		{
			const auto found = protected_roots.find(chat.id);
			if (found == protected_roots.end())
				continue;
			const ChatSession& original = *found->second;
			if (chat.parent_chat_id != original.parent_chat_id || chat.branch_root_chat_id != original.branch_root_chat_id || chat.branch_from_message_index != original.branch_from_message_index)
				return true;
		}
		return false;
	}

	void CaptureDeletionChatLocation(const uam::AppState& app, ChatSession& snapshot)
	{
		const std::string resolved = uam::ResolvedNativeSessionIdForChat(app, snapshot);
		if (!resolved.empty()) snapshot.native_session_id = resolved;
		if (uam::strings::IsBlank(snapshot.workspace_directory) && uam::strings::IsBlank(snapshot.workspace_worktree_directory))
			snapshot.workspace_directory = uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, snapshot));
	}

	DeletedChatsSelection CollectChatsInFolder(const DeletionLookup& lookup,
	                                           const std::unordered_set<std::string>& folder_ids)
	{
		DeletedChatsSelection selection;
		std::vector<std::string> target_chat_ids;
		for (const std::string& folder_id : folder_ids)
		{
			const auto members = lookup.chats_by_folder.find(folder_id);
			if (members == lookup.chats_by_folder.end()) continue;
			for (const ChatSession* chat : members->second)
				if (selection.ids.insert(chat->id).second) target_chat_ids.push_back(chat->id);
		}
		ExpandDependentChatIds(lookup, target_chat_ids, selection.ids);
		selection.chats.reserve(target_chat_ids.size());
		for (const std::string& id : target_chat_ids)
			if (const ChatSession* chat = FindDeletionTarget(lookup, id)) selection.chats.push_back(chat);
		return selection;
	}

	/// <summary>Snapshots the deleted chats and takes over their loaded transcripts instead of copying them. A chat whose
	/// deletion stops before its commit gets its transcript back from RestoreDeletionTranscripts.</summary>
	std::vector<ChatSession> TakeDeletedChats(uam::AppState& app, const std::unordered_set<std::string>& deleted_ids)
	{
		std::vector<ChatSession> taken;
		taken.reserve(deleted_ids.size());
		for (std::size_t index = 0; index < app.chats.size(); ++index)
		{
			if (!deleted_ids.contains(std::as_const(app.chats)[index].id)) continue;
			ChatSession& chat = app.chats[index];
			ChatSession& snapshot = taken.emplace_back(uam::chat_snapshot::CopyWithoutMessages(chat));
			CaptureDeletionChatLocation(app, snapshot);
			if (!chat.messages_loaded) continue;
			// The open window keeps showing this history until the commit, so its count and digest must not change.
			const uam::StateSerializer::ScopedStampedCacheMode stamped(uam::StateSerializer::StampedCacheMode::Trust);
			chat.persisted_messages_digest = uam::StateSerializer::MessageDigest(chat);
			chat.persisted_message_count = chat.messages.size();
			snapshot.messages = std::move(chat.messages);
			chat.messages_loaded = false;
		}
		return taken;
	}

	bool StopChatRuntimes(uam::AppState& app, const std::string& chat_id)
	{
		const bool acp_stopped = StopAcpSession(app, chat_id);
		const bool cli_stopped = uam::StopAndEraseCliTerminalForChat(app, chat_id, false);
		return acp_stopped && cli_stopped && !ChatHasDeletionBlockingRuntime(app, chat_id);
	}

	bool StopChatRuntimes(uam::AppState& app, const std::vector<const ChatSession*>& chats)
	{
		bool stopped = true;
		for (const ChatSession* chat : chats)
			stopped = StopChatRuntimes(app, chat->id) && stopped;
		return stopped;
	}

	void ForgetDeletedChatReferences(uam::AppState& app, const std::unordered_set<std::string>& deleted_chat_ids)
	{
		if (deleted_chat_ids.empty())
		{
			return;
		}

		for (const std::string& deleted_chat_id : deleted_chat_ids)
		{
			uam::CancelChatRepositoryBaseline(app, deleted_chat_id);
			app.resolved_native_sessions_by_chat_id.erase(deleted_chat_id);
			app.chats_with_unseen_updates.erase(deleted_chat_id);
			app.collapsed_branch_chat_ids.erase(deleted_chat_id);
			app.filtered_chat_ids.erase(deleted_chat_id);
		}

		std::unordered_set<std::string> surviving_chat_ids;
		surviving_chat_ids.reserve(app.chats.size());
		for (const ChatSession& chat : app.chats) surviving_chat_ids.insert(chat.id);
		for (auto it = app.resolved_native_sessions_by_chat_id.begin(); it != app.resolved_native_sessions_by_chat_id.end();)
		{
			if (ContainsDeletedChatId(deleted_chat_ids, it->first) ||
			    !surviving_chat_ids.contains(it->first))
			{
				it = app.resolved_native_sessions_by_chat_id.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	bool DeleteNativeHistoryForChatIfNeeded(uam::AppState& app, const ChatSession& chat, std::error_code* error_out = nullptr)
	{
		if (error_out != nullptr)
		{
			error_out->clear();
		}

		const ProviderProfile& chat_provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
		if (!ProviderRuntime::UsesNativeOverlayHistory(chat_provider) || uam::strings::IsBlank(chat.native_session_id))
		{
			return false;
		}

		return ChatHistorySyncService().DeleteNativeSessionFileForChat(app, chat, error_out);
	}

	constexpr std::string_view kDeletionIntentFile = "deletion-transaction.json";
	constexpr std::string_view kDeletionStagingDirectory = ".deletion-transaction";

	struct DeletionIntent
	{
		std::vector<std::string> chat_ids;
		std::vector<std::string> folder_ids;
		std::unordered_set<std::string> retained_native_keys;
		std::vector<uam::NativeDeletionOwner> retained_native_owners;
		bool ownership_finalized = true;
	};

	std::filesystem::path DeletionIntentPath(const std::filesystem::path& data_root)
	{
		return data_root / kDeletionIntentFile;
	}

	std::filesystem::path DeletionStagingRoot(const std::filesystem::path& data_root)
	{
		return data_root / kDeletionStagingDirectory;
	}

	bool ParseDeletionIntent(std::string_view text, DeletionIntent& intent)
	{
		const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
		const auto version = parsed.find("version");
		const auto complete = parsed.find("complete");
		const auto chat_ids = parsed.find("chatIds");
		const auto folder_id = parsed.find("folderId");
		const auto folder_ids = parsed.find("folderIds");
		if (!parsed.is_object() || version == parsed.end() || !version->is_number_integer() ||
		    (*version != 1 && *version != 2) || complete == parsed.end() || !complete->is_boolean() ||
		    !complete->get<bool>() || chat_ids == parsed.end() || !chat_ids->is_array() ||
		    (folder_id != parsed.end() && !folder_id->is_string()) ||
		    (folder_ids != parsed.end() && !folder_ids->is_array()) ||
		    (*version == 2 && folder_ids == parsed.end()))
		{
			return false;
		}

		DeletionIntent decoded;
		std::unordered_set<std::string> seen_chat_ids;
		for (const nlohmann::json& value : *chat_ids)
		{
			if (!value.is_string()) return false;
			const std::string id = uam::strings::Trim(value.get_ref<const std::string&>());
			if (!uam::chat_ids::IsSafeStorageChatId(id) || !seen_chat_ids.insert(id).second) return false;
			decoded.chat_ids.push_back(id);
		}
		if (folder_ids != parsed.end())
		{
			std::unordered_set<std::string> seen;
			for (const nlohmann::json& value : *folder_ids)
			{
				if (!value.is_string()) return false;
				const std::string id = uam::strings::Trim(value.get_ref<const std::string&>());
				if (id.empty() || !seen.insert(id).second) return false;
				decoded.folder_ids.push_back(id);
			}
		}
		else if (folder_id != parsed.end())
		{
			const std::string id = uam::strings::Trim(folder_id->get_ref<const std::string&>());
			if (!id.empty()) decoded.folder_ids.push_back(id);
		}
		if (decoded.chat_ids.empty() && decoded.folder_ids.empty()) return false;
		if (parsed.contains("retainedNativeKeys") || parsed.contains("retainedNativeOwners") || parsed.contains("ownershipFinalized"))
		{
			if (!parsed.contains("retainedNativeKeys") || !parsed["retainedNativeKeys"].is_array() ||
			    !parsed.contains("retainedNativeOwners") || !parsed["retainedNativeOwners"].is_array() ||
			    !parsed.contains("ownershipFinalized") || !parsed["ownershipFinalized"].is_boolean()) return false;
			for (const nlohmann::json& key : parsed["retainedNativeKeys"])
			{
				if (!key.is_string()) return false;
				decoded.retained_native_keys.insert(key.get<std::string>());
			}
			for (const nlohmann::json& owner : parsed["retainedNativeOwners"])
			{
				if (!owner.is_object() || !owner.contains("directory") || !owner["directory"].is_string() ||
				    !owner.contains("sessionId") || !owner["sessionId"].is_string()) return false;
				if (owner.contains("unresolvedSession") && !owner["unresolvedSession"].is_boolean()) return false;
				decoded.retained_native_owners.push_back({owner["directory"].get<std::string>(), owner["sessionId"].get<std::string>(), owner.value("unresolvedSession", false)});
			}
			decoded.ownership_finalized = parsed["ownershipFinalized"].get<bool>();
		}
		intent = std::move(decoded);
		return true;
	}

	bool LoadDeletionIntent(const std::filesystem::path& data_root, DeletionIntent& intent)
	{
		const std::filesystem::path path = DeletionIntentPath(data_root);
		for (const std::filesystem::path& candidate : {path, uam::io::MakeBackupPath(path)})
		{
			std::string text;
			if (uam::io::TryReadTextFile(candidate, text) && ParseDeletionIntent(text, intent)) return true;
		}
		return false;
	}

	void EncodeDeletionOwnership(nlohmann::json& encoded, const std::unordered_set<std::string>& keys,
	                             const std::vector<uam::NativeDeletionOwner>& owners, bool finalized)
	{
		std::vector<std::string> ordered_keys(keys.begin(), keys.end());
		std::ranges::sort(ordered_keys);
		encoded["retainedNativeKeys"] = ordered_keys;
		encoded["retainedNativeOwners"] = nlohmann::json::array();
		for (const uam::NativeDeletionOwner& owner : owners)
			encoded["retainedNativeOwners"].push_back({{"directory", owner.workspace_directory}, {"sessionId", owner.native_session_id}, {"unresolvedSession", owner.unresolved_session}});
		encoded["ownershipFinalized"] = finalized;
	}

	std::string DeletionItemLabel(std::string_view kind, const std::string& title, const std::string& id)
	{
		return std::string(kind) + " \"" + uam::strings::NonEmptyOrFallback(uam::strings::Trim(title), id) + "\"";
	}

	/// <summary>One line per item for the notice; a very large deletion keeps it readable.</summary>
	std::string JoinDeletionFailures(const std::vector<std::string>& failures)
	{
		constexpr std::size_t kMaxLines = 20;
		std::string detail;
		for (std::size_t index = 0; index < std::min(failures.size(), kMaxLines); ++index)
			detail += (index == 0 ? "" : "\n") + failures[index];
		if (failures.size() > kMaxLines) detail += "\nand " + std::to_string(failures.size() - kMaxLines) + " more.";
		return detail;
	}

	void SetPendingDeletion(uam::AppState& app, std::string detail)
	{
		app.pending_deletion = uam::PendingDeletion{uam::strings::NonEmptyOrFallback(std::move(detail), "UAM could not finish removing the deleted items."), ++app.pending_deletion_attempts, false};
	}

	bool DeletionRecordExists(const std::filesystem::path& data_root)
	{
		const std::filesystem::path path = DeletionIntentPath(data_root);
		return uam::paths::PathExistsNoThrow(path) || uam::paths::PathExistsNoThrow(uam::io::MakeBackupPath(path));
	}

	std::string DamagedDeletionRecordDetail(const std::filesystem::path& data_root)
	{
		return "UAM cannot read its record of an unfinished deletion, so it removed nothing. The record was kept at " +
		    uam::paths::Utf8PathString(DeletionIntentPath(data_root)) +
		    ". Chats and workspaces cannot be deleted while it is there; to give up that earlier deletion, move the file elsewhere and choose Try again.";
	}

	/// <summary>Gives the staging folder its own name for a saved file. Saved files are replaced, never edited, so sharing
	/// the content is as good as a copy; a volume without hard links gets a synced copy.</summary>
	bool StageSavedFile(const std::filesystem::path& source, const std::filesystem::path& staged)
	{
		std::error_code error;
		std::filesystem::path native_source, native_staged;
		std::string path_error;
		if (!uam::io::NativeFilePath(source, native_source, path_error) || !uam::io::NativeFilePath(staged, native_staged, path_error)) return false;
		if (!std::filesystem::is_regular_file(native_source, error) || !uam::paths::CreateDirectoriesNoThrow(staged.parent_path())) return false;
		if (!uam::paths::IsLinkOrReparsePointNoThrow(source))
		{
			std::filesystem::create_hard_link(native_source, native_staged, error);
			if (!error) return true;
		}
		uam::io::AtomicWriteResult result;
		return uam::io::WriteAndSyncAtomicTemp(staged, [&source](const std::function<bool(std::string_view)>& sink)
		{
			uam::io::ReadFileStream input;
			if (!uam::io::OpenReadFile(source, input)) return false;
			std::vector<char> buffer(256 * 1024);
			while (input.good())
			{
				input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
				if (input.gcount() > 0 && !sink(std::string_view(buffer.data(), static_cast<std::size_t>(input.gcount())))) return false;
			}
			return input.eof();
		}, {}, result);
	}

	/// <summary>Stages a chat that cannot be opened (too large, damaged or missing) so that it can still be deleted.</summary>
	/// <remarks>The recovery copy is the saved file and its backup exactly as they are, whatever their size. A chat
	/// record without a transcript goes beside it, because an interrupted deletion still needs the chat's provider
	/// session and workspace. Only a file that exists and cannot be copied stops the deletion.</remarks>
	bool StageUnopenableChat(const std::filesystem::path& data_root, const std::filesystem::path& staging_root, const ChatSession& chat)
	{
		const std::filesystem::path primary = AppPaths::UamChatFilePath(data_root, chat.id);
		const std::filesystem::path originals = staging_root / "originals";
		if (!uam::paths::CreateDirectoriesNoThrow(originals)) return false;
		for (const std::filesystem::path& source : {primary, uam::io::MakeBackupPath(primary)})
		{
			std::error_code error;
			const std::filesystem::file_status status = std::filesystem::symlink_status(source, error);
			if (status.type() == std::filesystem::file_type::not_found) continue;
			if (error || !std::filesystem::is_regular_file(status)) return false;
			if (!StageSavedFile(source, originals / source.filename()))
			{
				uam::diagnostics::Write("[deletion] Could not copy the saved file of chat " + chat.id + " before deleting it.");
				return false;
			}
		}
		if (!uam::io::SyncDirectories({originals})) return false;
		ChatSession record = chat;
		record.messages.clear();
		record.messages_loaded = true;
		record.persisted_message_count = 0;
		record.persisted_messages_digest.clear();
		record.memory_last_processed_message_count = 0;
		record.acp_queued_prompts.clear();
		record.acp_dispatched_queued_prompt_count = 0;
		record.acp_queue_storage_error = false;
		record.acp_unsent_prompt_recoveries.clear();
		record.managed_followup_input_unavailable = false;
		record.passive_queued_prompt_archive.reset();
		return ChatRepository::SaveChatIfAbsent(staging_root, record);
	}

	/// <summary>Stages an unloaded transcript through its saved file, whatever its size.</summary>
	bool StageSavedChat(const std::filesystem::path& data_root, const std::filesystem::path& staging_root, const ChatSession& chat)
	{
		const std::filesystem::path staged = AppPaths::UamChatFilePath(staging_root, chat.id);
		const std::filesystem::path primary = AppPaths::UamChatFilePath(data_root, chat.id);
		const bool primary_staged = StageSavedFile(primary, staged);
		// The saved predecessor stays the fallback for a damaged file, in the copy as in the chat folder.
		const bool backup_staged = StageSavedFile(uam::io::MakeBackupPath(primary), uam::io::MakeBackupPath(staged));
		if (!primary_staged && !backup_staged) return false;
		(void)StageSavedFile(AppPaths::UamChatSummaryFilePath(data_root, chat.id), AppPaths::UamChatSummaryFilePath(staging_root, chat.id));
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChatSummaryReadOnly(staging_root, chat.id);
		if (saved && ChatRepository::ChatMetadataFingerprint(staging_root, *saved) == ChatRepository::ChatMetadataFingerprint(staging_root, chat)) return true;
		// Recovery reads the session and workspace from this copy, so it must hold what UAM knows now.
		return ChatRepository::PublishPreparedChatSave(ChatRepository::PrepareChatSave(staging_root, chat), false);
	}

	/// <summary>Stages one deleted chat, whether or not it can be opened.</summary>
	bool StageDeletedChat(const std::filesystem::path& data_root, const std::filesystem::path& staging_root, const ChatSession& chat)
	{
		// Two chats with one ID cannot both be recovered, so the first copy is never replaced.
		if (chat.messages_loaded) return ChatRepository::SaveChatIfAbsent(staging_root, chat) || StageUnopenableChat(data_root, staging_root, chat);
		const std::filesystem::path staged = AppPaths::UamChatFilePath(staging_root, chat.id);
		if (uam::paths::PathExistsNoThrow(staged) || uam::paths::PathExistsNoThrow(uam::io::MakeBackupPath(staged))) return false;
		if (StageSavedChat(data_root, staging_root, chat)) return true;
		// A half-staged copy must not stand in for the record.
		for (const std::filesystem::path& leftover : {staged, uam::io::MakeBackupPath(staged), AppPaths::UamChatSummaryFilePath(staging_root, chat.id)})
		{
			std::error_code error;
			std::filesystem::remove(leftover, error);
			if (error) return false;
		}
		return StageUnopenableChat(data_root, staging_root, chat);
	}

	bool RemoveDeletionTransactionFiles(const std::filesystem::path& data_root)
	{
		const std::filesystem::path intent_path = DeletionIntentPath(data_root);
		std::error_code error;
		std::filesystem::remove(uam::io::MakeBackupPath(intent_path), error);
		if (error) return false;
		std::filesystem::remove(intent_path, error);
		if (error) return false;

		// The deletion is finished once its record is gone. The next start clears recovery copies that stay behind.
		const std::filesystem::path staging_root = DeletionStagingRoot(data_root);
		const std::filesystem::file_status status = std::filesystem::symlink_status(staging_root, error);
		if (!error && std::filesystem::exists(status) && !uam::paths::IsLinkOrReparsePointNoThrow(staging_root)) (void)uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(staging_root);
		return true;
	}

	bool BeginDeletionTransaction(const uam::AppState& app, const std::vector<ChatSession>& deleted_chats, const std::vector<std::string>& folder_ids,
	                              const std::unordered_set<std::string>& retained_keys,
	                              const std::vector<uam::NativeDeletionOwner>& retained_owners)
	{
		const std::filesystem::path intent_path = DeletionIntentPath(app.data_root);
		const std::filesystem::path staging_root = DeletionStagingRoot(app.data_root);
		if (uam::paths::PathExistsNoThrow(intent_path) || uam::paths::PathExistsNoThrow(uam::io::MakeBackupPath(intent_path))) return false;

		std::error_code status_error;
		const std::filesystem::file_status staging_status = std::filesystem::symlink_status(staging_root, status_error);
		if (!status_error && std::filesystem::exists(staging_status))
		{
			if (uam::paths::IsLinkOrReparsePointNoThrow(staging_root) || !uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(staging_root)) return false;
		}
		if (!uam::paths::CreateDirectoriesNoThrow(staging_root)) return false;
		const auto stage_and_record = [&]
		{
			for (const ChatSession& chat : deleted_chats)
				if (!StageDeletedChat(app.data_root, staging_root, chat)) return false;
			if (!folder_ids.empty() && !ChatFolderStore::Save(staging_root, app.folders)) return false;
			// Shared files are already on disk; their new names must be too before the record counts on them.
			if (!uam::io::SyncDirectories({AppPaths::UamChatsRootPath(staging_root), AppPaths::UamChatSummariesRootPath(staging_root), staging_root})) return false;
			nlohmann::json encoded = {
			    {"version", 2},
			    {"complete", true},
			    {"folderIds", folder_ids},
			    {"chatIds", nlohmann::json::array()},
			};
			for (const ChatSession& chat : deleted_chats) encoded["chatIds"].push_back(chat.id);
			EncodeDeletionOwnership(encoded, retained_keys, retained_owners, false);
			return uam::io::WriteTextFileWithBackup(intent_path, encoded.dump());
		};
		// When nothing gets deleted, neither a record nor a second name of a kept chat's file may stay behind.
		try
		{
			if (stage_and_record()) return true;
		}
		catch (...)
		{
			(void)RemoveDeletionTransactionFiles(app.data_root);
			throw;
		}
		(void)RemoveDeletionTransactionFiles(app.data_root);
		return false;
	}

	std::vector<ChatSession> DeletedChatSnapshots(const std::filesystem::path& data_root, const DeletionIntent& intent, const std::vector<ChatSession>& current_chats)
	{
		std::vector<ChatSession> staged = ChatRepository::LoadLocalChatSummaries(DeletionStagingRoot(data_root));
		std::unordered_map<std::string, const ChatSession*> snapshot_by_id;
		for (const ChatSession& chat : current_chats) snapshot_by_id.emplace(chat.id, &chat);
		for (const ChatSession& chat : staged) snapshot_by_id[chat.id] = &chat;
		std::vector<ChatSession> result;
		result.reserve(intent.chat_ids.size());
		for (const std::string& id : intent.chat_ids)
		{
			const auto found = snapshot_by_id.find(id);
			const ChatSession* snapshot = found == snapshot_by_id.end() ? nullptr : found->second;
			if (snapshot != nullptr) result.push_back(*snapshot);
			else
			{
				ChatSession already_deleted;
				already_deleted.id = id;
				result.push_back(std::move(already_deleted));
			}
		}
		return result;
	}

	/// <summary>True when an earlier try already moved this workspace's provider history aside, so only that copy is left to remove.</summary>
	bool NativeWorkspaceHistoryIsSetAside(const std::filesystem::path& data_root, const ChatFolder& folder)
	{
		const nlohmann::json journal = nlohmann::json::parse(uam::io::ReadTextFile(DeletionStagingRoot(data_root) / "native-workspace.json"), nullptr, false);
		const nlohmann::json workspaces = journal.is_object() ? journal.value("workspaces", nlohmann::json::object()) : nlohmann::json::object();
		const auto record = workspaces.find(folder.id);
		if (record == workspaces.end() || !record->is_object() || !record->contains("source") || !(*record)["source"].is_string()) return false;
		const std::filesystem::path source = uam::paths::PathFromUtf8((*record)["source"].get<std::string>());
		return uam::paths::PathExistsNoThrow(source.parent_path().parent_path() / (std::filesystem::path(".uam-deleted-") += source.filename()));
	}

	/// <summary>Copies what decides native ownership, as text only: resolving the paths reads the disk.</summary>
	uam::DeletionOwnershipFacts CaptureDeletionOwnership(const uam::AppState& app, const std::unordered_set<std::string>& deleted_ids,
	                                                     const std::vector<std::string>& deleted_folder_ids, bool include_archived_agents = false)
	{
		uam::DeletionOwnershipFacts facts;
		const auto capture = [&app](const ChatSession& chat)
		{
			uam::DeletionOwnershipFacts::Chat owner{chat.provider_id, chat.execution_host_id, chat.workspace_directory, chat.workspace_worktree_directory,
			    chat.native_session_id, uam::ResolvedNativeSessionIdForChat(app, chat), {}, false};
			if (uam::paths::IsControllerLocalWorkspace(chat) && uam::strings::IsBlank(chat.workspace_directory) && uam::strings::IsBlank(chat.workspace_worktree_directory))
				owner.default_directory = uam::paths::Utf8PathString(uam::paths::ResolveControllerWorkspaceRootPath(app, chat));
			return owner;
		};
		facts.chats.reserve(app.chats.size() + app.excluded_provider_chats.size());
		// An excluded provider's hidden chats are never deleted, so their sessions and workspaces stay owned.
		for (const std::vector<ChatSession>* chats : {&app.chats.items(), &app.excluded_provider_chats})
			for (const ChatSession& chat : *chats)
				if (!deleted_ids.contains(chat.id)) facts.chats.push_back(capture(chat));
		if (include_archived_agents && app.hidden_agent_chat_ownership.data_root == app.data_root)
			for (const ChatSession& chat : app.hidden_agent_chat_ownership.chats)
				if (!deleted_ids.contains(chat.id) && !uam::strings::IsBlank(chat.native_session_id))
				{
					facts.chats.push_back(capture(chat));
					facts.chats.back().session_only = true;
				}
		facts.kept_folders = app.folders;
		std::erase_if(facts.kept_folders, [&](const ChatFolder& folder) { return std::ranges::find(deleted_folder_ids, uam::strings::Trim(folder.id)) != deleted_folder_ids.end(); });
		return facts;
	}

	bool SameDeletionOwnership(const uam::DeletionOwnershipFacts& lhs, const uam::DeletionOwnershipFacts& rhs)
	{
		return lhs.chats == rhs.chats && ChatFolderStore::Serialize(lhs.kept_folders) == ChatFolderStore::Serialize(rhs.kept_folders);
	}

	/// <summary>Retains native ownership without copying unrelated transcript bodies. Adds to the keys already retained.</summary>
	void CollectRetainedDeletionOwnership(const uam::AppState& app, const uam::DeletionOwnershipFacts& facts,
	                                     std::unordered_set<std::string>& native_keys,
	                                     std::unordered_set<std::string>& workspace_keys,
	                                     std::vector<uam::NativeDeletionOwner>& native_owners)
	{
		workspace_keys.clear();
		native_owners.clear();
		// Resolve repeated workspace paths once per collection, never across operations.
		uam::chat_identity::NativeWorkspaceCache workspaces;
		std::map<std::pair<std::string, std::string>, std::string> workspace_cache;
		const std::function<void(const std::string&, const std::string&)> retain_workspace =
		    [&app, &workspace_keys, &workspace_cache](const std::string& host, const std::string& directory)
		{
			const std::pair<std::string, std::string> location(host, directory);
			std::map<std::pair<std::string, std::string>, std::string>::iterator found = workspace_cache.find(location);
			if (found == workspace_cache.end())
				found = workspace_cache.emplace(location, uam::paths::WorkspaceOwnershipKey(app, host, directory)).first;
			workspace_keys.insert(found->second);
		};
		ChatSession linked;
		for (const uam::DeletionOwnershipFacts::Chat& chat : facts.chats)
		{
			linked.provider_id = chat.provider_id;
			linked.execution_host_id = chat.execution_host_id;
			linked.workspace_directory = chat.workspace_directory;
			linked.workspace_worktree_directory = chat.workspace_worktree_directory;
			linked.native_session_id = chat.native_session_id;
			if (!uam::strings::IsBlank(chat.native_session_id)) native_keys.insert(uam::chat_identity::NativeIdentityKeyForHistoryImport(linked, workspaces));
			if (chat.session_only) continue;
			if (!chat.default_directory.empty())
			{
				linked.workspace_directory = chat.default_directory;
				if (!uam::strings::IsBlank(chat.native_session_id)) native_keys.insert(uam::chat_identity::NativeIdentityKeyForHistoryImport(linked, workspaces));
			}
			if (!chat.resolved_native_session_id.empty())
			{
				linked.native_session_id = chat.resolved_native_session_id;
				native_keys.insert(uam::chat_identity::NativeIdentityKeyForHistoryImport(linked, workspaces));
			}
			const std::string& directory = uam::strings::IsBlank(chat.workspace_worktree_directory)
			    ? chat.workspace_directory : chat.workspace_worktree_directory;
			if (!uam::strings::IsBlank(directory))
				retain_workspace(chat.execution_host_id, directory);
			if (uam::paths::IsControllerLocalWorkspace(linked))
			{
				uam::NativeDeletionOwner owner;
				owner.workspace_directory = uam::strings::IsBlank(directory) ? chat.default_directory : directory;
				if (ProviderRuntime::UsesNativeOverlayHistory(ProviderResolutionService().ProviderForChatOrDefault(app, linked)))
				{
					owner.native_session_id = chat.native_session_id;
					owner.unresolved_session = uam::strings::IsBlank(chat.native_session_id) && chat.resolved_native_session_id.empty();
					if (!chat.resolved_native_session_id.empty() && chat.resolved_native_session_id != chat.native_session_id)
						native_owners.push_back({owner.workspace_directory, chat.resolved_native_session_id});
				}
				native_owners.push_back(std::move(owner));
			}
		}
		for (const ChatFolder& folder : facts.kept_folders)
			if (!uam::strings::IsBlank(folder.directory))
			{
				retain_workspace(folder.execution_host_id, folder.directory);
				if (uam::paths::IsControllerLocalWorkspace(folder))
				{
					uam::NativeDeletionOwner owner;
					owner.workspace_directory = folder.directory;
					native_owners.push_back(std::move(owner));
				}
			}
	}

	/// <summary>The Gemini stores one deletion step looked up, with the recorded projects read once for all of them.</summary>
	struct NativeStoreCache
	{
		std::unordered_map<std::string, std::string> by_directory;
		std::optional<std::vector<AppPaths::GeminiProject>> projects;
	};

	std::string NativeDeletionStore(const std::string& directory, NativeStoreCache& cache)
	{
		if (directory.empty()) return {};
		const std::unordered_map<std::string, std::string>::const_iterator found = cache.by_directory.find(directory);
		if (found != cache.by_directory.end()) return found->second;
		if (!cache.projects) cache.projects = AppPaths::ReadGeminiProjects();
		const std::optional<std::filesystem::path> store = AppPaths::ResolveGeminiProjectTmpDir(uam::paths::ExpandTrimmedWorkspacePath(directory), *cache.projects);
		const std::string key = store ? uam::paths::Utf8PathString(*store) : std::string{};
		cache.by_directory.emplace(directory, key);
		return key;
	}

	void CollectRetainedNativeStores(const std::vector<uam::NativeDeletionOwner>& owners,
	                                NativeStoreCache& cache,
	                                std::unordered_set<std::string>& stores,
	                                std::unordered_set<std::string>& sessions)
	{
		for (const uam::NativeDeletionOwner& owner : owners)
		{
			const std::string store = NativeDeletionStore(owner.workspace_directory, cache);
			if (store.empty()) continue;
			stores.insert(store);
			if (!uam::strings::IsBlank(owner.native_session_id))
				sessions.insert(store + "\n" + uam::strings::Trim(owner.native_session_id));
		}
	}

	/// <summary>Resolves physical shared-session ownership on a worker, keeping opaque import keys intact.</summary>
	void ProtectSharedNativeDeletionKeys(const uam::AppState& app, const std::vector<ChatSession>& deleted_chats,
	                                    const std::vector<uam::NativeDeletionOwner>& owners, std::unordered_set<std::string>& retained_keys,
	                                    NativeStoreCache& cache)
	{
		std::unordered_set<std::string> stores;
		std::unordered_set<std::string> sessions;
		CollectRetainedNativeStores(owners, cache, stores, sessions);
		for (const ChatSession& chat : deleted_chats)
		{
			if (!uam::paths::IsControllerLocalWorkspace(chat) ||
			    !ProviderRuntime::UsesNativeOverlayHistory(ProviderResolutionService().ProviderForChatOrDefault(app, chat))) continue;
			const std::string directory = uam::paths::Utf8PathString(uam::paths::ResolveControllerWorkspaceRootPath(app, chat));
			if (sessions.contains(NativeDeletionStore(directory, cache) + "\n" + uam::strings::Trim(chat.native_session_id)))
				retained_keys.insert(uam::chat_identity::NativeIdentityKeyForHistoryImport(chat));
		}
	}

	constexpr std::string_view kTombstonesNotSaved = "UAM could not record which provider sessions were deleted, so nothing was removed.";

	std::string FolderListNotSaved(const std::filesystem::path& data_root)
	{
		return "The workspace list (" + uam::paths::Utf8PathString(data_root / "folders.txt") + ") could not be saved.";
	}

	/// <summary>Takes the deleted chats out of memory and relinks the kept ones. Returns the kept chats whose saved link must
	/// follow, without their messages. Loaded transcripts of deleted chats move to released, because freeing them is slow.</summary>
	std::vector<uam::RelinkedChatSave> RemoveDeletedChats(uam::AppState& app, const std::unordered_set<std::string>& deleted_ids,
	                                                      const std::unordered_set<std::string>& relinked_ids, std::vector<uam::RevisionedVector<Message>>& released)
	{
		struct BranchMetadata
		{
			std::string parent_chat_id;
			std::string branch_root_chat_id;
			int branch_from_message_index = -1;
		};
		std::unordered_map<std::string, BranchMetadata> original_branch_metadata;
		original_branch_metadata.reserve(app.chats.size());
		for (const ChatSession& chat : app.chats)
			original_branch_metadata.emplace(chat.id, BranchMetadata{chat.parent_chat_id, chat.branch_root_chat_id, chat.branch_from_message_index});

		ChatBranching::ReparentChildrenAfterDeletes(app.chats, deleted_ids);
		for (std::size_t index = 0; index < app.chats.size(); ++index)
			if (const ChatSession& chat = std::as_const(app.chats)[index]; !chat.messages.empty() && deleted_ids.contains(chat.id))
				released.push_back(std::move(app.chats[index].messages));
		app.chats.erase_if([&deleted_ids](const ChatSession& chat) { return deleted_ids.contains(chat.id); });
		if (app.hidden_agent_chat_ownership.data_root == app.data_root)
			std::erase_if(app.hidden_agent_chat_ownership.chats, [&deleted_ids](const ChatSession& chat) { return deleted_ids.contains(chat.id); });
		ChatBranching::Normalize(app.chats);
		std::vector<uam::RelinkedChatSave> relinked;
		for (std::size_t index = 0; index < app.chats.size(); ++index)
		{
			const ChatSession& chat = std::as_const(app.chats)[index];
			const std::unordered_map<std::string, BranchMetadata>::const_iterator original = original_branch_metadata.find(chat.id);
			if (!relinked_ids.contains(chat.id) && original != original_branch_metadata.end() && chat.parent_chat_id == original->second.parent_chat_id &&
			    chat.branch_root_chat_id == original->second.branch_root_chat_id &&
			    chat.branch_from_message_index == original->second.branch_from_message_index) continue;
			uam::RelinkedChatSave& save = relinked.emplace_back();
			save.chat = uam::chat_snapshot::CopyWithoutMessages(app.chats[index]);
			save.transcript_in_memory = chat.messages_loaded;
			if (chat.messages_loaded) save.chat.persisted_message_count = std::max(chat.persisted_message_count, chat.messages.size());
			save.chat.messages_loaded = false;
			save.storage_revision = ChatRepository::ChatStorageRevision(app.data_root, chat.id).value_or("");
		}
		return relinked;
	}

	/// <summary>Writes the new branch links into the saved files, keeping the messages saved there. A chat saved again since
	/// the links changed keeps that newer file; its ID goes to newer_saves so that its own next save holds the link. What
	/// stays in relinked needs the messages UAM has in memory, because its saved file lacks them.</summary>
	bool SaveRelinkedChats(const std::filesystem::path& data_root, std::vector<uam::RelinkedChatSave>& relinked,
	                       std::vector<std::string>& newer_saves, std::vector<std::string>& failures)
	{
		bool saved = true;
		std::erase_if(relinked, [&](const uam::RelinkedChatSave& save)
		{
			ChatSaveFailure failure;
			if (ChatRepository::PublishPreparedChatSave(ChatRepository::PrepareChatSave(data_root, save.chat, save.storage_revision, &failure))) return true;
			if (!save.storage_revision.empty() && ChatRepository::ChatStorageRevision(data_root, save.chat.id) != save.storage_revision)
				newer_saves.push_back(save.chat.id);
			else if (save.transcript_in_memory && !save.chat.messages_loaded) return false;
			// Its next accepted save writes the new link. If UAM restarts before that, the chat loads as its own root.
			else if (failure.refused) uam::diagnostics::Write("[deletion] Kept chat " + save.chat.id + " with its earlier branch link: " + failure.reason);
			else
			{
				saved = false;
				failures.push_back(DeletionItemLabel("Chat", save.chat.title, save.chat.id) + " is kept, but its branch link could not be updated.");
			}
			return true;
		});
		return saved;
	}

	/// <summary>Stages the removal of the deleted chats' temporary provider files and attachment copies.</summary>
	bool StageDeletedChatContexts(const uam::AppState& app, const std::vector<ChatSession>& deleted_chats, const std::unordered_set<std::string>& in_use_ids,
	                              const uam::StagedAttachmentReferences& kept, std::vector<std::string>& failures)
	{
		bool saved = true;
		for (const ChatSession& chat : deleted_chats)
		{
			if (!in_use_ids.contains(chat.id) && uam::StageDeletedChatContextCleanup(app, chat, kept)) continue;
			saved = false;
			failures.push_back(DeletionItemLabel("Chat", chat.title, chat.id) + ": its temporary provider files are still in use.");
		}
		return saved;
	}

	bool CommitDeletionMetadataInPlace(uam::AppState& app,
	                                   const DeletionIntent& intent,
	                                   const std::vector<ChatSession>& deleted_chats,
	                                   const std::unordered_set<std::string>& retained_native_keys,
	                                   std::vector<std::string>& failures,
	                                   const std::unordered_set<std::string>& relinked_ids)
	{
		std::vector<std::string> added_tombstones;
		const bool tombstones_saved = ChatHistorySyncService().AddNativeImportTombstones(app.data_root, deleted_chats, added_tombstones, retained_native_keys);
		if (!tombstones_saved) failures.emplace_back(kTombstonesNotSaved);
		std::vector<uam::RevisionedVector<Message>> released;
		std::vector<std::string> newer_saves;
		std::vector<uam::RelinkedChatSave> relinked = RemoveDeletedChats(app, {intent.chat_ids.begin(), intent.chat_ids.end()}, relinked_ids, released);
		bool saved = tombstones_saved && SaveRelinkedChats(app.data_root, relinked, newer_saves, failures);
		if (!intent.folder_ids.empty())
		{
			std::vector<ChatFolder> next_folders = app.folders;
			std::erase_if(next_folders, [&intent](const ChatFolder& folder) { return std::ranges::find(intent.folder_ids, uam::strings::Trim(folder.id)) != intent.folder_ids.end(); });
			if (!ChatFolderStore::Save(app.data_root, next_folders))
			{
				saved = false;
				failures.push_back(FolderListNotSaved(app.data_root));
			}
		}
		// Cleanup staging can resolve a chat's workspace through its folder, so app.folders keeps the deleted ones.
		return saved && StageDeletedChatContexts(app, deleted_chats, {}, uam::CollectStagedAttachmentReferences(app, app.chats), failures);
	}

	bool CleanupDeletionTransaction(uam::AppState& app, const DeletionIntent& intent, const std::vector<ChatSession>& deleted_chats, bool& native_cleanup_failed,
	                                const std::unordered_set<std::string>& retained_native_keys,
	                                const std::unordered_set<std::string>& retained_workspace_keys,
	                                const std::vector<uam::NativeDeletionOwner>& retained_native_owners,
	                                std::string_view storage_reason,
	                                std::vector<std::string>& failures,
	                                const std::function<void(std::size_t, std::size_t, const std::string&)>& progress = {})
	{
		std::size_t completed_items = 0;
		const std::size_t total_items = deleted_chats.size() + intent.folder_ids.size();
		const std::function<void(const std::string&)> complete_item = [&](const std::string& label)
		{
			++completed_items;
			if (progress) progress(completed_items, total_items, label);
		};
		for (const std::string& id : intent.chat_ids)
		{
			uam::DeleteChatRepositoryBaseline(app, id);
			const ChatStorageDeleteResult result = ChatRepository::DeleteChatStorageFiles(app.data_root, id, storage_reason);
			if (!result.Failed()) continue;
			std::error_code reason;
			for (const std::error_code& error : {result.metadata_file_error, result.metadata_backup_file_error, result.summary_file_error, result.summary_backup_file_error, result.queue_file_error,
			         result.message_index_file_error, result.message_index_backup_file_error, result.legacy_directory_error, result.computer_use_directory_error})
				if (!reason) reason = error;
			const auto chat = std::ranges::find(deleted_chats, id, &ChatSession::id);
			failures.push_back(DeletionItemLabel("Chat", chat == deleted_chats.end() ? std::string{} : chat->title, id) + ": its saved files could not be removed" + (reason ? " (" + reason.message() + ")." : "."));
		}
		if (!failures.empty()) return false;

		// Gemini resolves related working directories to one physical project store.
		NativeStoreCache stores_by_directory;
		std::unordered_set<std::string> retained_stores;
		std::unordered_set<std::string> retained_sessions;
		CollectRetainedNativeStores(retained_native_owners, stores_by_directory, retained_stores, retained_sessions);
		native_cleanup_failed = false;
		if (!intent.folder_ids.empty())
		{
			const std::vector<ChatFolder> staged_folders = ChatFolderStore::Load(DeletionStagingRoot(app.data_root));
			const std::unordered_set<std::string> folder_ids(intent.folder_ids.begin(), intent.folder_ids.end());
			for (const ChatFolder& folder : staged_folders)
			{
				if (!folder_ids.contains(uam::strings::Trim(folder.id))) continue;
				if (retained_workspace_keys.contains(uam::paths::WorkspaceOwnershipKey(app, folder.execution_host_id, folder.directory)) ||
				    (uam::paths::IsControllerLocalWorkspace(folder) && retained_stores.contains(NativeDeletionStore(folder.directory, stores_by_directory))))
				{
					// The directory is in use again, so its current history stays; a copy set aside earlier still has to go.
					std::error_code error;
					if (NativeWorkspaceHistoryIsSetAside(app.data_root, folder)) ChatHistorySyncService().DeleteNativeWorkspaceHistoryForFolder(app, folder, &error);
					if (error)
					{
						native_cleanup_failed = true;
						failures.push_back(DeletionItemLabel("Workspace", folder.title, folder.id) + ": its chat history in " + uam::paths::Utf8PathString(AppPaths::GeminiHomePath()) + " could not be removed (" + error.message() + ").");
						continue;
					}
					complete_item(folder.title);
					continue;
				}
				std::error_code error;
				ChatHistorySyncService().DeleteNativeWorkspaceHistoryForFolder(app, folder, &error);
				native_cleanup_failed = native_cleanup_failed || static_cast<bool>(error);
				if (!error) complete_item(folder.title);
				else failures.push_back(DeletionItemLabel("Workspace", folder.title, folder.id) + ": its chat history in " + uam::paths::Utf8PathString(AppPaths::GeminiHomePath()) + " could not be removed (" + error.message() + ").");
			}
		}

		if (native_cleanup_failed) return false;
		for (const ChatSession& chat : deleted_chats)
		{
			if (retained_native_keys.contains(uam::chat_identity::NativeIdentityKeyForHistoryImport(chat)))
			{
				complete_item(chat.title);
				continue;
			}
			const std::string directory = uam::paths::Utf8PathString(uam::paths::ResolveControllerWorkspaceRootPath(app, chat));
			if (uam::paths::IsControllerLocalWorkspace(chat) &&
			    retained_sessions.contains(NativeDeletionStore(directory, stores_by_directory) + "\n" + uam::strings::Trim(chat.native_session_id)))
			{
				complete_item(chat.title);
				continue;
			}
			std::error_code error;
			DeleteNativeHistoryForChatIfNeeded(app, chat, &error);
			native_cleanup_failed = native_cleanup_failed || static_cast<bool>(error);
			if (!error) complete_item(chat.title);
			else failures.push_back(DeletionItemLabel("Chat", chat.title, chat.id) + ": its provider history could not be removed (" + error.message() + ").");
		}
		if (native_cleanup_failed) return false;
		if (RemoveDeletionTransactionFiles(app.data_root)) return true;
		failures.push_back("Everything was removed, but UAM's own deletion record at " + uam::paths::Utf8PathString(DeletionIntentPath(app.data_root)) + " could not be.");
		return false;
	}

	/// <summary>Until a deletion's ownership is final, a chat without a known session may own any session in its provider folder.</summary>
	void RetainUnresolvedNativeSessions(const uam::AppState& app, const std::vector<ChatSession>& deleted_chats, const std::vector<uam::NativeDeletionOwner>& owners,
	                                    std::unordered_set<std::string>& retained_keys, NativeStoreCache& cache)
	{
		std::unordered_set<std::string> retained_stores;
		for (const uam::NativeDeletionOwner& owner : owners)
		{
			if (!owner.unresolved_session) continue;
			const std::string store = NativeDeletionStore(owner.workspace_directory, cache);
			if (!store.empty()) retained_stores.insert(store);
		}
		for (const ChatSession& chat : deleted_chats)
		{
			if (!uam::paths::IsControllerLocalWorkspace(chat) ||
			    !ProviderRuntime::UsesNativeOverlayHistory(ProviderResolutionService().ProviderForChatOrDefault(app, chat))) continue;
			const std::string directory = uam::paths::Utf8PathString(uam::paths::ResolveControllerWorkspaceRootPath(app, chat));
			if (retained_stores.contains(NativeDeletionStore(directory, cache)))
				retained_keys.insert(uam::chat_identity::NativeIdentityKeyForHistoryImport(chat));
		}
	}

	/// <summary>Kept chats whose saved file still names a deleted chat, because an earlier try stopped before saving their new link.</summary>
	std::unordered_set<std::string> ChatsLinkedToDeleted(const std::vector<ChatSession>& saved_chats, const std::vector<std::string>& deleted_chat_ids)
	{
		const std::unordered_set<std::string> deleted_ids(deleted_chat_ids.begin(), deleted_chat_ids.end());
		std::unordered_set<std::string> linked_ids;
		for (const ChatSession& chat : saved_chats)
			if (deleted_ids.contains(chat.parent_chat_id) || deleted_ids.contains(chat.branch_root_chat_id)) linked_ids.insert(chat.id);
		return linked_ids;
	}

	// Recovery commits in place: surviving chats stay summaries, so no transcript is loaded or copied.
	bool CompleteDeletionTransaction(uam::AppState& app,
	                                 const DeletionIntent& intent,
	                                 std::vector<ChatSession>& deleted_chats,
	                                 bool& native_cleanup_failed,
	                                 std::vector<std::string>& failures,
	                                 const std::unordered_set<std::string>& relinked_ids)
	{
		deleted_chats = DeletedChatSnapshots(app.data_root, intent, app.chats);
		std::unordered_set<std::string> retained_native_keys;
		std::unordered_set<std::string> retained_workspace_keys;
		std::vector<uam::NativeDeletionOwner> retained_native_owners;
		const uam::DeletionOwnershipFacts facts = CaptureDeletionOwnership(app, {intent.chat_ids.begin(), intent.chat_ids.end()}, intent.folder_ids);
		CollectRetainedDeletionOwnership(app, facts, retained_native_keys, retained_workspace_keys, retained_native_owners);
		NativeStoreCache native_stores_by_directory;
		retained_native_keys.insert(intent.retained_native_keys.begin(), intent.retained_native_keys.end());
		retained_native_owners.insert(retained_native_owners.end(), intent.retained_native_owners.begin(), intent.retained_native_owners.end());
		ProtectSharedNativeDeletionKeys(app, deleted_chats, retained_native_owners, retained_native_keys, native_stores_by_directory);
		if (!intent.ownership_finalized) RetainUnresolvedNativeSessions(app, deleted_chats, retained_native_owners, retained_native_keys, native_stores_by_directory);
		if (!CommitDeletionMetadataInPlace(app, intent, deleted_chats, retained_native_keys, failures, relinked_ids)) return false;
		return CleanupDeletionTransaction(app, intent, deleted_chats, native_cleanup_failed, retained_native_keys, retained_workspace_keys, retained_native_owners, "deletion_recovery", failures);
	}

	std::string StatusAfterFolderDelete(std::size_t deleted_chat_count, bool native_cleanup_failed)
	{
		std::string status_line = "Workspace deleted with " + std::to_string(deleted_chat_count) + " chat(s)";

		if (native_cleanup_failed)
		{
			status_line += "; some provider history could not be removed";
		}

		return status_line + ".";
	}

	std::string StatusAfterFolderDeletePreconditionFailure(std::string_view failure, bool rollback_saved)
	{
		std::string status_line(failure);
		while (!status_line.empty() && status_line.back() == '.') status_line.pop_back();
		status_line += rollback_saved ? "." : ", and rollback also failed.";
		return status_line;
	}

	struct FolderInput
	{
		std::string title;
		std::string directory;
		std::string execution_host_id;
	};

	bool ValidateFolderInput(uam::AppState& app, const std::string& title,
	                         const std::string& directory,
	                         const std::string& execution_host_id,
	                         FolderInput& input)
	{
		input.title = uam::strings::Trim(title);
		input.directory = uam::strings::Trim(directory);
		input.execution_host_id = uam::strings::NonEmptyOrFallback(
		    uam::strings::Trim(execution_host_id), "local");

		if (input.title.empty())
		{
			app.status_line = "Folder title is required.";
			return false;
		}

		if (input.directory.empty())
		{
			app.status_line = "Folder directory is required.";
			return false;
		}

		const ExecutionHost* host = uam::execution_hosts::Find(
		    app.settings.execution_hosts, input.execution_host_id);
		if (host == nullptr)
		{
			app.status_line = "The selected execution host no longer exists.";
			return false;
		}
		if (host->id != uam::execution_hosts::kLocalHostId &&
		    !uam::execution_hosts::IsAbsoluteRemotePath(host->platform, input.directory))
		{
			app.status_line = "An absolute remote workspace path is required.";
			return false;
		}

		return true;
	}

	std::string AllocateUniqueFolderId(const uam::AppState& app)
	{
		return ChatFolderStore::AllocateId(app.folders);
	}

	void ApplyFolderInput(ChatFolder& folder, const FolderInput& input)
	{
		folder.title = input.title;
		folder.directory = input.directory;
		folder.execution_host_id = input.execution_host_id;
	}

	std::string WorkspaceOwnershipKey(const uam::AppState& app, std::string_view host_id,
	                                  std::string_view directory)
	{
		return uam::paths::WorkspaceOwnershipKey(app, host_id, directory);
	}

	/// <summary>Compares exact workspace ownership, including aliases of local paths that do not exist yet.</summary>
	std::string FolderOwnershipKey(const uam::AppState& app, std::string_view host_id,
	                               std::string_view directory)
	{
		const std::string host = uam::strings::NonEmptyOrFallback(uam::strings::Trim(host_id), std::string(uam::execution_hosts::kLocalHostId));
		if (host == uam::execution_hosts::kLocalHostId)
		{
			std::filesystem::path path = uam::paths::NormalizeExistingOrAbsolutePath(uam::paths::ExpandTrimmedWorkspacePath(directory));
			while (path.has_relative_path() && path.filename().empty()) path = path.parent_path();
			return host + "\n" + uam::paths::Utf8PathString(path);
		}
		const ExecutionHost* execution_host = uam::execution_hosts::Find(app.settings.execution_hosts, host);
		const std::string_view platform = execution_host == nullptr ? std::string_view{} : execution_host->platform;
		const bool windows = platform == "windows" || platform == "Windows";
		std::string path = uam::execution_hosts::NormalizeRemotePath(platform, directory);
		// POSIX permits a distinct double-slash root; do not collapse it into the single-slash root.
		if (!windows && uam::strings::TrimAsciiView(directory) == "//") path = "//";
		std::size_t root_length = 0;
		while (root_length < path.size() && path[root_length] == '/') ++root_length;
		if (windows && root_length == 0 && path.size() >= 3 && path[1] == ':' && path[2] == '/') root_length = 3;
		std::string normalized = !windows && root_length > 2 ? "/" : path.substr(0, root_length);
		std::size_t position = root_length;
		while (position < path.size())
		{
			const std::size_t separator = path.find('/', position);
			const std::size_t end = separator == std::string::npos ? path.size() : separator;
			const std::string_view component(path.data() + position, end - position);
			// Remove only redundant separators and '.', since '..' can traverse a remote symlink.
			if (!component.empty() && component != ".")
			{
				if (!normalized.empty() && normalized.back() != '/') normalized.push_back('/');
				normalized.append(component);
			}
			if (separator == std::string::npos) break;
			position = separator + 1;
		}
		return host + "\n" + normalized;
	}

	/// <summary>Maps a chat's recorded directory from a folder's old root to its new root, keeping the subpath below the root.
	/// Returns nothing for a blank directory or one outside the old root.</summary>
	std::optional<std::string> RepointedFolderDirectory(const uam::AppState& app, std::string_view host_id, std::string_view recorded, std::string_view old_root, std::string_view new_root)
	{
		if (uam::strings::IsBlank(recorded) || uam::strings::IsBlank(old_root))
		{
			return std::nullopt;
		}
		const std::string host = uam::strings::NonEmptyOrFallback(uam::strings::Trim(host_id), std::string(uam::execution_hosts::kLocalHostId));
		if (host == uam::execution_hosts::kLocalHostId)
		{
			if (FolderDirectoryMatches(uam::paths::PathFromUtf8(std::string(recorded)), uam::paths::PathFromUtf8(std::string(old_root))))
			{
				return std::string(new_root);
			}
			const std::optional<std::filesystem::path> relative = FolderDirectoryRelativeSubpath(uam::paths::ExpandTrimmedWorkspacePath(recorded), uam::paths::ExpandTrimmedWorkspacePath(old_root));
			if (!relative.has_value())
			{
				return std::nullopt;
			}
			if (relative->empty())
			{
				return std::string(new_root);
			}
			return uam::paths::Utf8PathString(uam::paths::PathFromUtf8(uam::strings::Trim(new_root)) / *relative);
		}
		// Remote paths are compared in the host's normalised form, never resolved on this computer.
		const std::string old_key = FolderOwnershipKey(app, host, old_root);
		const std::string recorded_key = FolderOwnershipKey(app, host, recorded);
		if (recorded_key == old_key)
		{
			return std::string(new_root);
		}
		std::string prefix = old_key;
		if (prefix.empty() || prefix.back() != '/')
		{
			prefix.push_back('/');
		}
		if (!recorded_key.starts_with(prefix) || recorded_key.size() == prefix.size())
		{
			return std::nullopt;
		}
		// A Windows key is case-folded, so the subpath keeps the recorded spelling of its last components.
		const ExecutionHost* execution_host = uam::execution_hosts::Find(app.settings.execution_hosts, host);
		const bool windows = execution_host != nullptr && (execution_host->platform == "windows" || execution_host->platform == "Windows");
		const std::string_view separators = windows ? std::string_view("/\\") : std::string_view("/");
		std::string target = uam::strings::Trim(new_root);
		if (target.empty())
		{
			return std::nullopt;
		}
		while (target.size() > 1 && (target.back() == '/' || (windows && target.back() == '\\')))
		{
			target.pop_back();
		}
		const auto components = [separators](std::string_view path)
		{
			std::vector<std::string_view> parts;
			std::size_t position = 0;
			while (position <= path.size())
			{
				const std::size_t separator = path.find_first_of(separators, position);
				const std::size_t end = separator == std::string_view::npos ? path.size() : separator;
				const std::string_view part = path.substr(position, end - position);
				if (!part.empty() && part != ".")
					parts.push_back(part);
				if (separator == std::string_view::npos)
					break;
				position = separator + 1;
			}
			return parts;
		};
		const std::vector<std::string_view> relative_parts = components(std::string_view(recorded_key).substr(prefix.size()));
		const std::vector<std::string_view> recorded_parts = components(uam::strings::TrimAsciiView(recorded));
		if (relative_parts.empty() || relative_parts.size() > recorded_parts.size())
		{
			return std::nullopt;
		}
		const char separator = windows && target.find('/') == std::string::npos && target.find('\\') != std::string::npos ? '\\' : '/';
		for (std::size_t index = recorded_parts.size() - relative_parts.size(); index < recorded_parts.size(); ++index)
		{
			if (target.back() != '/' && !(windows && target.back() == '\\'))
				target.push_back(separator);
			target.append(recorded_parts[index]);
		}
		return target;
	}

	bool HasOtherWorkspaceOwner(const uam::AppState& app, const FolderInput& input,
	                            std::string_view excluded_id = {})
	{
		const std::string key = FolderOwnershipKey(app, input.execution_host_id, input.directory);
		return std::ranges::any_of(app.folders, [&](const ChatFolder& folder)
		{
			return folder.id != excluded_id && !uam::strings::IsBlank(folder.directory) &&
			       FolderOwnershipKey(app, folder.execution_host_id, folder.directory) == key;
		});
	}

	std::string WorkspaceTitle(std::string_view directory, std::string_view fallback)
	{
		std::string value(uam::strings::TrimAsciiView(directory));
		while (value.size() > 1 && (value.back() == '/' || value.back() == '\\')) value.pop_back();
		const std::size_t separator = value.find_last_of("/\\");
		const std::string title = uam::strings::Trim(
		    separator == std::string::npos ? value : value.substr(separator + 1));
		return uam::strings::NonEmptyOrFallback(title, std::string(fallback));
	}

	bool IsUnsortedChat(const uam::AppState& app, const ChatSession& chat)
	{
		return uam::strings::IsBlank(chat.folder_id) || ChatDomainService().FindFolderById(app, chat.folder_id) == nullptr;
	}

	std::string RecordedWorkspaceDirectory(const ChatSession& chat)
	{
		const std::string& recorded = uam::paths::HasGitWorktreeSource(chat)
		                                  ? chat.workspace_source_directory
		                                  : chat.workspace_directory;
		return uam::strings::Trim(recorded);
	}

	std::string WorkspaceTitle(const std::filesystem::path& directory)
	{
		std::filesystem::path name = directory.filename();
		if (name.empty()) name = directory.root_name();
		if (name.empty()) name = directory.root_directory();
		return uam::strings::NonEmptyOrFallback(uam::paths::Utf8PathString(name), "Workspace");
	}

	uam::WorkspaceFolderRecoveryChat RecoveryChat(const ChatSession& chat, std::string directory, std::string reason)
	{
		return {
		    chat.id,
		    uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat.title), "Untitled chat"),
		    std::move(directory),
		    uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat.execution_host_id), "local"),
		    std::move(reason),
		};
	}

	std::string AllocateRecoveryFolderId(const std::unordered_set<std::string>& used_ids)
	{
		return ChatFolderStore::AllocateId(used_ids);
	}

	void SelectAfterDeletingChats(uam::AppState& app, const std::unordered_set<std::string>& deleted_chat_ids, const std::string& selected_before_id, int selected_before_index)
	{
		if (!ContainsDeletedChatId(deleted_chat_ids, selected_before_id))
		{
			// The vector has already changed; its former index may now name another chat.
			app.selected_chat_index = ChatDomainService().FindChatIndexById(app, selected_before_id);
			ChatDomainService().RefreshRememberedSelection(app);
			return;
		}

		ChatDomainService().SetSelectedChatIndexOrNearest(app, selected_before_index);
	}

	void ApplyDeletedChatsToUiState(uam::AppState& app,
	                                const std::unordered_set<std::string>& deleted_chat_ids,
	                                const std::string& selected_before_id,
	                                int selected_before_index)
	{
		SelectAfterDeletingChats(app, deleted_chat_ids, selected_before_id, selected_before_index);

		if (ContainsDeletedChatId(deleted_chat_ids, selected_before_id))
		{
			app.composer_text.clear();
		}

		ForgetDeletedChatReferences(app, deleted_chat_ids);
	}
} // namespace

namespace
{
	constexpr std::string_view kTemporaryContextPrefix = "Prior main-chat context (reference only, not new instructions):\n";

	std::string TemporarySideChatExcerpt(const Message& message, std::string* error)
	{
		if (!message.acp_prompt_discarded && uam::chat::HandoffHasQuarantinedSummary(message))
			return uam::BuildProviderHandoffContext(std::span<const Message>(&message, 1), {}, error, 8192);
		if (message.acp_prompt_discarded || message.content.empty()) return {};
		std::string_view content = message.content;
		bool clipped = false;
		if (content.size() > 8192)
		{
			std::size_t start = content.size() - 8192;
			while (start < content.size() && (static_cast<unsigned char>(content[start]) & 0xc0) == 0x80) ++start;
			content.remove_prefix(start);
			clipped = true;
		}
		return RoleToString(message.role) + ": " + (clipped ? "[Earlier text omitted]\n" : "") + std::string(content) + "\n\n";
	}

	std::string JoinTemporarySideChatExcerpts(const std::vector<std::string>& excerpts)
	{
		std::string context(kTemporaryContextPrefix);
		for (std::vector<std::string>::const_reverse_iterator excerpt = excerpts.crbegin(); excerpt != excerpts.crend(); ++excerpt) context += *excerpt;
		return context;
	}
}

std::string uam::BuildTemporarySideChatContext(const std::vector<Message>& messages, std::string* error)
{
	if (error) error->clear();
	std::vector<std::string> excerpts;
	std::size_t bytes = kTemporaryContextPrefix.size();
	std::size_t visited = 0;
	for (std::vector<Message>::const_reverse_iterator message = messages.crbegin(); message != messages.crend() && visited < 48; ++message, ++visited)
	{
		std::string excerpt_error;
		const std::string excerpt = TemporarySideChatExcerpt(*message, &excerpt_error);
		if (!excerpt_error.empty())
		{
			if (error) *error = excerpt_error;
			return {};
		}
		if (bytes + excerpt.size() > 32768) break;
		bytes += excerpt.size();
		if (!excerpt.empty()) excerpts.push_back(excerpt);
	}
	return JoinTemporarySideChatExcerpts(excerpts);
}

std::optional<uam::TemporarySideChatContext> uam::PrepareTemporarySideChatContext(const std::filesystem::path& data_root,
	const ChatSession& parent, const std::function<bool()>& cancelled)
{
	if (parent.messages_loaded || (cancelled && cancelled())) return std::nullopt;
	std::optional<TemporarySideChatContext> context;
	std::vector<std::string> excerpts;
	std::size_t bytes = kTemporaryContextPrefix.size();
	std::optional<std::size_t> before;
	for (std::size_t visited = 0; visited < 48; ++visited)
	{
		// Retain one complete record at a time, rather than hydrating 48 potentially large tool envelopes.
		std::optional<ChatMessagePage> page = ChatRepository::ReadMessagePage(data_root, parent, 1, before, nullptr, cancelled);
		if (!page || (cancelled && cancelled())) return std::nullopt;
		if (context && (page->storage_revision != context->page.storage_revision || page->messages_digest != context->page.messages_digest)) return std::nullopt;
		const std::size_t start = page->start_index;
		std::string excerpt_error;
		const std::string excerpt = page->chat.messages.empty() ? std::string{} : TemporarySideChatExcerpt(page->chat.messages.back(), &excerpt_error);
		if (!excerpt_error.empty()) return std::nullopt;
		page->chat.messages.clear();
		if (!context)
		{
			context.emplace();
			context->page = std::move(*page);
		}
		if (bytes + excerpt.size() > 32768) break;
		bytes += excerpt.size();
		if (!excerpt.empty()) excerpts.push_back(excerpt);
		if (start == 0) break;
		before = start;
	}
	if (cancelled && cancelled()) return std::nullopt;
	context->reference = JoinTemporarySideChatExcerpts(excerpts);
	return context;
}

std::optional<ChatSession> uam::BuildTemporarySideChatCandidate(AppState& app, const std::string& parent_id, const TemporarySideChatContext* prepared, bool defer_context)
{
	ChatSession* parent = ChatDomainService().FindChatById(app, parent_id);
	if (parent == nullptr || !parent->temporary_parent_chat_id.empty() || parent->imported_read_only)
	{
		app.status_line = "Choose an editable main chat to start a side chat.";
		return std::nullopt;
	}
	if (!parent->messages_loaded && !defer_context && (prepared == nullptr || prepared->reference.size() > 32768 ||
		!ChatRepository::MatchesMessagePage(*parent, prepared->page) ||
		ChatRepository::ChatStorageRevision(app.data_root, parent->id) != prepared->page.storage_revision))
	{
		app.status_line = "The main chat changed or is not ready; retry the side chat.";
		return std::nullopt;
	}
	std::string context_error;
	const std::string reference = parent->messages_loaded ? BuildTemporarySideChatContext(parent->messages, &context_error)
	    : (prepared == nullptr ? std::string{} : prepared->reference);
	if (!context_error.empty())
	{
		app.status_line = context_error;
		return std::nullopt;
	}
	ChatSession side = ChatDomainService().CreateNewChat(parent->folder_id, parent->provider_id);
	side.temporary_parent_chat_id = parent->id;
	side.temporary_storage_owner_token = PlatformServicesFactory::Instance().process_service.GenerateUuid();
	if (side.temporary_storage_owner_token.empty()) return std::nullopt;
	// Temporary conversations share the parent's current workspace without owning
	// the ordinary new-chat request to create another branch/worktree on first send.
	side.workspace_isolation_kind.clear();
	side.title = "Side chat: " + parent->title;
	side.execution_host_id = parent->execution_host_id;
	side.workspace_directory = uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, *parent));
	side.model_id = parent->model_id;
	side.approval_mode = parent->approval_mode;
	side.command_safety_tier = parent->command_safety_tier;
	side.reasoning_effort = uam::provider_chat_defaults::ReasoningEffortForStartedChat(parent->reasoning_effort);
	side.provider_option_choices = uam::provider_chat_defaults::OptionChoicesForStartedChat(parent->provider_option_choices);
	side.service_tier = parent->service_tier;
	side.service_tier_explicit = parent->service_tier_explicit;
	side.small_model_mode = parent->small_model_mode;
	side.uam_agent_id = parent->uam_agent_id;
	custom_acp::InheritChatAgent(side, *parent, *parent);
	side.memory_enabled = false;
	side.memory_level = uam::memory_levels::kOff;
	side.provider_handoff_context = reference;
	return side;
}

bool uam::AdoptTemporarySideChat(AppState& app, ChatSession candidate, const std::filesystem::path& saved_root,
	std::string_view saved_revision, const std::shared_ptr<const std::uint8_t>& parent_incarnation, const TemporarySideChatContext* prepared)
{
	if (app.data_root != saved_root || saved_revision.empty() || saved_revision == "missing" ||
		ChatDomainService().FindChatById(app, candidate.id) != nullptr) return false;
	const ChatSession* parent = ChatDomainService().FindChatById(app, candidate.temporary_parent_chat_id);
	if (parent == nullptr || !parent_incarnation || parent->metadata_incarnation != parent_incarnation) return false;
	const std::optional<ChatSession> current = BuildTemporarySideChatCandidate(app, candidate.temporary_parent_chat_id, prepared);
	if (!current || current->folder_id != candidate.folder_id || current->provider_id != candidate.provider_id ||
		current->execution_host_id != candidate.execution_host_id || current->workspace_directory != candidate.workspace_directory ||
		current->model_id != candidate.model_id || current->approval_mode != candidate.approval_mode ||
		current->command_safety_tier != candidate.command_safety_tier || current->reasoning_effort != candidate.reasoning_effort ||
		current->service_tier != candidate.service_tier || current->service_tier_explicit != candidate.service_tier_explicit ||
		current->small_model_mode != candidate.small_model_mode || current->uam_agent_id != candidate.uam_agent_id ||
		current->custom_acp_agent_id != candidate.custom_acp_agent_id ||
		current->provider_handoff_context != candidate.provider_handoff_context ||
		candidate.temporary_storage_owner_token.empty()) return false;
	app.chats.push_back(std::move(candidate));
	return true;
}

bool uam::CreateTemporarySideChat(AppState& app, const std::string& parent_id, std::string* created_id, const TemporarySideChatContext* prepared)
{
	std::optional<ChatSession> side = BuildTemporarySideChatCandidate(app, parent_id, prepared);
	if (!side) return false;
	if (!ChatRepository::SaveChatIfAbsent(app.data_root, *side))
	{
		app.status_line = "Could not save the temporary side chat.";
		return false;
	}
	if (created_id != nullptr) *created_id = side->id;
	app.chats.push_back(std::move(*side));
	return true;
}

bool uam::RequestTemporarySideChatCleanup(AppState& app, const std::string& chat_id)
{
	ChatSession* chat = ChatDomainService().FindChatById(app, chat_id);
	if (chat == nullptr || chat->temporary_parent_chat_id.empty()) return false;
	const bool previous = chat->side_cleanup_requested;
	chat->side_cleanup_requested = true;
	if (!ChatRepository::SaveChat(app.data_root, *chat))
	{
		chat->side_cleanup_requested = previous;
		app.status_line = "Could not save the side-chat cleanup request, so the conversation was kept.";
		return false;
	}
	chat->side_cleanup_retry_time_s = 0.0;
	app.side_cleanup_attempts.erase(chat_id);
	app.latest_side_cleanup_chat_id = chat_id;
	return true;
}

bool uam::PollTemporarySideChatCleanup(AppState& app)
{
	std::vector<std::string> pending;
	const double now = GetAppTimeSeconds();
	for (const ChatSession& chat : app.chats)
		if (!chat.temporary_parent_chat_id.empty() && chat.side_cleanup_requested && chat.side_cleanup_retry_time_s <= now)
			pending.push_back(chat.id);
	// The latest request goes first, so Dismiss side chat removes the dismissed chat even while startup leftovers drain.
	if (const std::vector<std::string>::iterator latest = std::ranges::find(pending, app.latest_side_cleanup_chat_id); latest != pending.end())
		std::rotate(pending.begin(), latest, latest + 1);
	bool changed = false;
	// Each removal is a whole deletion transaction (several passes over every chat, staging and durable writes).
	// Startup flags every leftover side chat at once, so remove one per poll; the rest keep their due time and
	// are taken on later polls (#961).
	constexpr std::size_t kMaxSideChatRemovalsPerPoll = 1;
	std::size_t removals = 0;
	for (const std::string& id : pending)
	{
		if (removals >= kMaxSideChatRemovalsPerPoll) break;
		ChatSession* chat = ChatDomainService().FindChatById(app, id);
		if (chat == nullptr) continue;
		chat->side_cleanup_retry_time_s = now + 5.0;
		if (chat->side_cleanup_stop_finished)
		{
			if (!chat->side_cleanup_stop_finished->load()) continue;
			std::vector<AsyncAcpProcessStopTask>::iterator pending_stop = std::ranges::find_if(app.acp_process_stop_tasks, [&](const AsyncAcpProcessStopTask& task) { return task.finished == chat->side_cleanup_stop_finished; });
			if (pending_stop != app.acp_process_stop_tasks.end() && pending_stop->observe_exit && pending_stop->finished->load() && !pending_stop->result->exit_confirmed)
			{
				const std::shared_ptr<platform::StdioProcessPlatformFields> owned = pending_stop->owned_process;
				const std::shared_ptr<platform::ObservedProcessStopResult> result = pending_stop->result;
				const std::shared_ptr<std::atomic<bool>> finished = pending_stop->finished;
				finished->store(false);
				pending_stop->worker = std::make_unique<std::jthread>([owned, result, finished](std::stop_token) {
					IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
					*result = platform::StopStdioProcessObserved(service, *owned, std::chrono::milliseconds(0));
					if (result->exit_confirmed) service.CloseStdioProcessHandles(*owned);
					finished->store(true);
				});
				app.status_line = "Side-chat stop is not confirmed yet; UAM will retry cleanup.";
				continue;
			}
		}
		if (AcpSessionState* session = FindAcpSessionForChat(app, id); session != nullptr && session->running && chat->execution_host_id == "local")
		{
			QueueAcpProcessStop(app, *session, id, AcpStopPurpose::Interrupt, true);
			session->running = false;
			chat->side_cleanup_stop_finished = app.acp_process_stop_tasks.back().finished;
			(void)StopAcpSession(app, id);
			continue;
		}
		const std::size_t stop_tasks_before = app.acp_process_stop_tasks.size();
		if (!StopAcpSession(app, id)) continue;
		if (app.acp_process_stop_tasks.size() > stop_tasks_before)
		{
			chat->side_cleanup_stop_finished = app.acp_process_stop_tasks.back().finished;
			continue;
		}
		uam::StopAndEraseCliTerminalForChat(app, id, false);
		if (ChatHasDeletionBlockingRuntime(app, id)) continue;
		if (app.pending_deletion) continue; // Only one deletion can be recorded at a time; this one waits for the unfinished one.
		++removals;
		const bool accepted = app.delete_side_chat_in_background ? app.delete_side_chat_in_background(id) : RemoveChatById(app, id);
		changed = accepted || changed;
		if (app.delete_side_chat_in_background && !accepted) continue; // Another deletion is running; nothing was tried.
		// A deletion that keeps failing is tried ever later, up to an hour, because every try reads all kept chats.
		if (ChatSession* kept = ChatDomainService().FindChatById(app, id); kept == nullptr) app.side_cleanup_attempts.erase(id);
		else kept->side_cleanup_retry_time_s = now + std::min(3600.0, 5.0 * (1 << std::min(app.side_cleanup_attempts[id]++, 10)));
	}
	return changed;
}

bool uam::MigrateWorkspaceFolderOwnership(AppState& app, const std::function<void()>& between_saves_for_tests)
{
	const std::vector<ChatFolder> original_folders = app.folders;
	const std::vector<ChatSession> original_chats = app.chats;
	const std::string original_status_line = app.status_line;
	std::vector<ChatSession> changed_chats;
	const std::size_t original_folder_count = app.folders.size();
	std::size_t split_count = 0;
	bool changed = false;
	// Owner resolution canonicalizes paths and probes VCS markers; thousands of chats share a few directories, so
	// resolve each host and directory once. Cleared whenever the folder list changes, which can change owners.
	std::unordered_map<std::string, std::pair<std::string, std::string>> owner_by_location;

	for (std::size_t folder_index = 0; folder_index < original_folder_count; ++folder_index)
	{
		ChatFolder& folder = app.folders[folder_index];
		const std::string folder_id = folder.id;
		const std::string folder_title = folder.title;
		std::unordered_map<std::string, std::vector<std::size_t>> chat_indices_by_owner;
		std::unordered_map<std::string, std::pair<std::string, std::string>> owner_values;
		for (std::size_t chat_index = 0; chat_index < app.chats.size(); ++chat_index)
		{
			const ChatSession& chat = app.chats[chat_index];
			if (!ChatBelongsToFolder(chat, folder_id)) continue;
			const std::string host = uam::strings::NonEmptyOrFallback(
			    uam::strings::Trim(chat.execution_host_id), "local");
			const std::string location = uam::strings::NonEmptyOrFallback(
			    uam::strings::Trim(chat.workspace_directory), folder.directory);
			auto resolved = owner_by_location.find(host + "\n" + location);
			if (resolved == owner_by_location.end())
			{
				std::string directory = location;
				// Use the same validated nested/worktree owner as native import, retaining the chat's cwd.
				if (host == "local")
				{
					const ChatFolder* owner = uam::FindImportedWorkspaceFolder(app.folders, uam::paths::ExpandTrimmedWorkspacePath(directory));
					if (owner != nullptr) directory = owner->directory;
				}
				std::string key = WorkspaceOwnershipKey(app, host, directory);
				resolved = owner_by_location.emplace(host + "\n" + location, std::pair{std::move(directory), std::move(key)}).first;
			}
			const auto& [directory, key] = resolved->second;
			chat_indices_by_owner[key].push_back(chat_index);
			owner_values.try_emplace(key, host, directory);
		}

		std::string primary_key;
		if (uam::strings::IsBlank(folder.execution_host_id))
		{
			for (const auto& [key, indices] : chat_indices_by_owner)
			{
				if (primary_key.empty() || indices.size() > chat_indices_by_owner.at(primary_key).size() ||
				    (indices.size() == chat_indices_by_owner.at(primary_key).size() && key < primary_key))
					primary_key = key;
			}
			if (primary_key.empty())
			{
				folder.execution_host_id = "local";
			}
			else
			{
				folder.execution_host_id = owner_values.at(primary_key).first;
				folder.directory = owner_values.at(primary_key).second;
			}
			owner_by_location.clear();
			changed = true;
		}
		else
		{
			primary_key = WorkspaceOwnershipKey(app, folder.execution_host_id, folder.directory);
		}

		for (const auto& [key, chat_indices] : chat_indices_by_owner)
		{
			if (key == primary_key) continue;
			const auto& [host, directory] = owner_values.at(key);
			auto destination = std::ranges::find_if(app.folders, [&](const ChatFolder& candidate) {
				return candidate.id != folder_id &&
				       WorkspaceOwnershipKey(app, candidate.execution_host_id, candidate.directory) == key;
			});
			if (destination == app.folders.end())
			{
				ChatFolder created;
				created.id = AllocateUniqueFolderId(app);
				if (created.id.empty())
				{
					app.folders = original_folders;
					app.chats = original_chats;
					app.status_line = "Could not split a mixed-machine workspace safely.";
					return false;
				}
				created.title = WorkspaceTitle(directory, folder_title);
				created.directory = directory;
				created.execution_host_id = host;
				app.folders.push_back(std::move(created));
				destination = std::prev(app.folders.end());
				owner_by_location.clear();
			}
			for (const std::size_t chat_index : chat_indices)
			{
				app.chats[chat_index].folder_id = destination->id;
				changed_chats.push_back(app.chats[chat_index]);
			}
			++split_count;
			changed = true;
		}
	}

	if (!changed) return true;
	// Folders first: the new list keeps every existing ID and adds each destination, so whether the process stops
	// here or part-way through the chat saves, every saved chat still names a saved workspace. The next startup
	// finds the destination by ownership and finishes the split. Saving chats first left them naming a workspace
	// that was never written when the process stopped between the two writes.
	if (!ChatFolderStore::Save(app.data_root, app.folders))
	{
		app.folders = original_folders;
		app.chats = original_chats;
		app.status_line = StatusAfterFolderDeletePreconditionFailure(
		    "Could not split a mixed-machine workspace safely", true);
		return false;
	}
	if (between_saves_for_tests) between_saves_for_tests();
	std::vector<ChatSession> original_changed_chats;
	for (const ChatSession& changed_chat : changed_chats)
	{
		// Moves only change folder IDs, so every changed chat has its original; a fresh copy keeps the pairing if not.
		const auto original = std::ranges::find(original_chats, changed_chat.id, &ChatSession::id);
		ChatSession fallback = changed_chat;
		if (original == original_chats.end()) fallback.folder_id.clear();
		original_changed_chats.push_back(original == original_chats.end() ? std::move(fallback) : *original);
	}
	if (const MovedChatsSave outcome = SaveMovedChats(app, changed_chats, original_changed_chats); !outcome.saved)
	{
		// Restore the old folder list only once every moved chat is back; otherwise keep the destinations saved,
		// and keep the chats that stayed moved on disk moved in memory too.
		const bool rollback_saved = outcome.rolled_back && ChatFolderStore::Save(app.data_root, original_folders);
		if (rollback_saved) app.folders = original_folders;
		app.chats = original_chats;
		ApplyKeptChatMoves(app.chats.EditAll(), outcome);
		app.status_line = StatusAfterFolderDeletePreconditionFailure(
		    "Could not split a mixed-machine workspace safely", rollback_saved);
		return false;
	}

	app.status_line = split_count == 0
	    ? original_status_line
	    : "Separated chats that belonged to different workspace machines.";
	return true;
}

uam::WorkspaceFolderRecoveryPreview uam::PreviewUnsortedWorkspaceFolders(const AppState& app)
{
	WorkspaceFolderRecoveryPreview preview;
	for (const ChatSession& chat : app.chats)
	{
		if (!IsUnsortedChat(app, chat)) continue;

		const std::string host_id = uam::strings::NonEmptyOrFallback(
		    uam::strings::Trim(chat.execution_host_id), "local");
		const std::string recorded_directory = RecordedWorkspaceDirectory(chat);
		if (recorded_directory.empty())
		{
			preview.no_location.push_back(RecoveryChat(chat, "", "No workspace location recorded"));
			continue;
		}
		// An imported local copy's location may come from an untrusted bundle; probe only a plain local absolute
		// path. Remote-host imports keep their host-path recovery, which never probes this computer.
		if (chat.imported_read_only && host_id == uam::execution_hosts::kLocalHostId && !uam::paths::IsPlainLocalAbsoluteWorkspacePath(recorded_directory))
		{
			preview.unavailable.push_back(RecoveryChat(chat, recorded_directory, "Imported location is not a plain local path"));
			continue;
		}
		if (host_id != uam::execution_hosts::kLocalHostId)
		{
			const ExecutionHost* host = uam::execution_hosts::Find(
			    app.settings.execution_hosts, host_id);
			if (host == nullptr)
			{
				preview.unavailable.push_back(RecoveryChat(
				    chat, recorded_directory, "Execution computer no longer exists"));
				continue;
			}
			const std::string directory = uam::execution_hosts::NormalizeRemotePath(
			    host->platform, recorded_directory);
			if (!uam::execution_hosts::IsAbsoluteRemotePath(host->platform, directory))
			{
				preview.unavailable.push_back(RecoveryChat(
				    chat, recorded_directory, "Saved remote workspace path is not absolute"));
				continue;
			}
			const std::string key = WorkspaceOwnershipKey(app, host_id, directory);
			auto group = std::ranges::find_if(preview.groups, [&](const WorkspaceFolderRecoveryGroup& candidate) {
				return WorkspaceOwnershipKey(app, candidate.execution_host_id,
				                             candidate.directory) == key;
			});
			if (group == preview.groups.end())
			{
				WorkspaceFolderRecoveryGroup created;
				created.title = WorkspaceTitle(directory, "Workspace");
				created.directory = directory;
				created.execution_host_id = host_id;
				const auto existing = std::ranges::find_if(app.folders, [&](const ChatFolder& folder) {
					return WorkspaceOwnershipKey(app, folder.execution_host_id,
					                             folder.directory) == key;
				});
				if (existing != app.folders.end()) created.existing_folder_id = existing->id;
				preview.groups.push_back(std::move(created));
				group = std::prev(preview.groups.end());
			}
			group->chat_ids.push_back(chat.id);
			continue;
		}

		const std::filesystem::path local_directory =
		    uam::paths::ExpandTrimmedWorkspacePath(recorded_directory);

		std::error_code status_error;
		const std::filesystem::file_status status = std::filesystem::status(local_directory, status_error);
		if (status_error)
		{
			if (status_error == std::errc::no_such_file_or_directory)
			{
				preview.missing.push_back(RecoveryChat(chat, recorded_directory, "Folder not found"));
			}
			else
			{
				preview.unavailable.push_back(RecoveryChat(chat, recorded_directory, status_error.message()));
			}
			continue;
		}
		if (!std::filesystem::exists(status))
		{
			preview.missing.push_back(RecoveryChat(chat, recorded_directory, "Folder not found"));
			continue;
		}
		if (!std::filesystem::is_directory(status))
		{
			preview.unavailable.push_back(RecoveryChat(chat, recorded_directory, "Location is not a folder"));
			continue;
		}

		const ChatFolder* matched_folder = uam::FindImportedWorkspaceFolder(app.folders, local_directory);
		const std::filesystem::path directory = matched_folder != nullptr
		    ? uam::paths::PathFromUtf8(matched_folder->directory)
		    : uam::ResolveImportedWorkspaceFolderDirectory(local_directory);
		const std::string key = WorkspaceOwnershipKey(
		    app, uam::execution_hosts::kLocalHostId, uam::paths::Utf8PathString(directory));
		auto group = std::ranges::find_if(preview.groups, [&](const WorkspaceFolderRecoveryGroup& candidate) {
			return WorkspaceOwnershipKey(app, candidate.execution_host_id,
			                             candidate.directory) == key;
		});
		if (group == preview.groups.end())
		{
			WorkspaceFolderRecoveryGroup created;
			created.title = WorkspaceTitle(directory);
			created.directory = uam::paths::Utf8PathString(directory);
			created.execution_host_id = uam::execution_hosts::kLocalHostId;
			const auto existing = std::ranges::find_if(app.folders, [&](const ChatFolder& folder) {
				return WorkspaceOwnershipKey(app, folder.execution_host_id,
				                             folder.directory) == key;
			});
			if (existing != app.folders.end()) created.existing_folder_id = existing->id;
			preview.groups.push_back(std::move(created));
			group = std::prev(preview.groups.end());
		}
		group->chat_ids.push_back(chat.id);
	}
	return preview;
}

bool uam::RebuildUnsortedWorkspaceFolders(AppState& app, WorkspaceFolderRecoveryResult* result_out,
    const std::function<void()>& between_saves_for_tests)
{
	if (result_out != nullptr) *result_out = {};
	WorkspaceFolderRecoveryPreview preview = PreviewUnsortedWorkspaceFolders(app);
	if (preview.groups.empty())
	{
		app.status_line = "No available workspace folders were found for Unsorted chats.";
		return false;
	}

	std::vector<ChatFolder> next_folders = app.folders;
	const std::vector<ChatSession> original_chats = app.chats;
	std::vector<ChatSession> next_chats = original_chats;
	std::unordered_set<std::string> used_folder_ids;
	for (const ChatFolder& folder : next_folders) used_folder_ids.insert(folder.id);
	std::unordered_map<std::string, std::string> recovered_folder_by_chat_id;

	WorkspaceFolderRecoveryResult result;
	for (const WorkspaceFolderRecoveryGroup& group : preview.groups)
	{
		std::string folder_id = group.existing_folder_id;
		if (folder_id.empty())
		{
			folder_id = AllocateRecoveryFolderId(used_folder_ids);
			if (folder_id.empty())
			{
				app.status_line = "Failed to allocate a workspace folder id.";
				return false;
			}
			used_folder_ids.insert(folder_id);
			ChatFolder folder;
			folder.id = folder_id;
			folder.title = group.title;
			folder.directory = group.directory;
			folder.execution_host_id = group.execution_host_id;
			folder.collapsed = false;
			next_folders.push_back(std::move(folder));
			++result.created_folder_count;
		}
		else
		{
			++result.reused_folder_count;
		}

		for (const std::string& chat_id : group.chat_ids) recovered_folder_by_chat_id[chat_id] = folder_id;
		result.organized_chat_count += group.chat_ids.size();
	}
	for (ChatSession& chat : next_chats)
	{
		const auto recovered = recovered_folder_by_chat_id.find(chat.id);
		if (recovered != recovered_folder_by_chat_id.end()) chat.folder_id = recovered->second;
	}

	std::vector<ChatSession> original_changed_chats;
	std::vector<ChatSession> next_changed_chats;
	for (std::size_t index = 0; index < next_chats.size(); ++index)
	{
		if (next_chats[index].folder_id == original_chats[index].folder_id) continue;
		original_changed_chats.push_back(original_chats[index]);
		next_changed_chats.push_back(next_chats[index]);
	}
	// Folders first, as in MigrateWorkspaceFolderOwnership: the new list only adds workspaces, so stopping between
	// or during these writes never leaves a saved chat naming a workspace that was not saved.
	if (!ChatFolderStore::Save(app.data_root, next_folders))
	{
		app.status_line = StatusAfterFolderDeletePreconditionFailure("Failed to save rebuilt workspace folders.", true);
		return false;
	}
	if (between_saves_for_tests) between_saves_for_tests();
	if (const MovedChatsSave outcome = SaveMovedChats(app, next_changed_chats, original_changed_chats); !outcome.saved)
	{
		// Drop the added workspaces only once every moved chat is back; otherwise keep them saved and in memory,
		// with the chats that stayed moved on disk moved in memory too.
		const bool rollback_saved = outcome.rolled_back && ChatFolderStore::Save(app.data_root, app.folders);
		if (!rollback_saved) app.folders = std::move(next_folders);
		ApplyKeptChatMoves(app.chats.EditAll(), outcome);
		app.status_line = StatusAfterFolderDeletePreconditionFailure("Failed to save reorganized chats", rollback_saved);
		return false;
	}

	app.chats = std::move(next_chats);
	app.folders = std::move(next_folders);
	app.status_line = "Organized " + std::to_string(result.organized_chat_count) + " chat(s) into workspace folders.";
	if (result_out != nullptr) *result_out = result;
	return true;
}

std::size_t uam::LogDanglingWorkspaceFolderReferences(const AppState& app)
{
	std::unordered_set<std::string> saved_ids;
	for (const ChatFolder& folder : app.folders) saved_ids.insert(uam::strings::Trim(folder.id));
	std::map<std::string, std::size_t> chats_by_missing_id;
	std::size_t chat_count = 0;
	for (const ChatSession& chat : app.chats)
	{
		const std::string folder_id = uam::strings::Trim(chat.folder_id);
		if (folder_id.empty() || saved_ids.contains(folder_id)) continue;
		++chats_by_missing_id[folder_id];
		++chat_count;
	}
	if (chat_count == 0) return 0;
	std::vector<std::pair<std::string, std::size_t>> ordered(chats_by_missing_id.begin(), chats_by_missing_id.end());
	std::ranges::stable_sort(ordered, std::greater<>{}, &std::pair<std::string, std::size_t>::second);
	// IDs and counts only: no titles or directories. Bounded so a damaged catalogue cannot flood the log.
	constexpr std::size_t kListedIds = 20;
	std::string listed;
	constexpr std::size_t kListedIdLength = 64;
	for (std::size_t index = 0; index < ordered.size() && index < kListedIds; ++index)
		listed += (index == 0 ? "" : ", ") + ordered[index].first.substr(0, kListedIdLength) + "=" + std::to_string(ordered[index].second);
	if (ordered.size() > kListedIds) listed += ", +" + std::to_string(ordered.size() - kListedIds) + " more";
	uam::diagnostics::Write("[workspaces] " + std::to_string(chat_count) + " saved chat(s) name " +
	    std::to_string(ordered.size()) + " workspace folder ID(s) that no saved workspace has; they count as Unsorted (internal agent and "
	    "side chats included, though the sidebar does not list those) and their saved folder IDs are left unchanged: " + listed + ".");
	return chat_count;
}

bool uam::QueueHoldHasNoInput(const AppState& app, const ChatSession& chat)
{
	const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
	// A storage-problem hold may own journal input that never loaded, so its empty queue proves nothing.
	// Delivery clears a row's not-sent marker first, so an uncertain remote turn can leave no row to see.
	return !ChatHasUncertainRemoteInput(chat) && !chat.acp_queue_storage_error && !chat.managed_followup_input_unavailable && chat.acp_queued_prompts.empty() && chat.acp_dispatched_queued_prompt_count == 0 && !ChatHasActionableUnsentRecovery(chat) &&
	    (session == nullptr || session->queued_user_prompts.empty()) &&
	    // A removed row keeps its not-sent marker for history but no longer holds input.
	    std::ranges::none_of(chat.messages, &Message::AcpPromptAwaitsDecision);
}

namespace
{
	constexpr const char* kQueueStorageRefusal = "This chat's saved queue could not be read, so restart UAM to read it again.";
	constexpr const char* kHeldQueueRefusal = "Resume or discard the held queued input first.";
	constexpr const char* kUnsentRefusal = "Remove or retry the unsent message first.";

	struct ProviderSwitchQueueScan
	{
		bool clearable = false; // Has Resume, Retry or Remove.
		bool stranded = false;  // Has no control the user can reach.
	};

	ProviderSwitchQueueScan ScanProviderSwitchQueue(const uam::AppState& app, const ChatSession& chat)
	{
		const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat.id);
		const bool uncertain = uam::ChatHasUncertainRemoteInput(chat) || uam::AcpRemoteRecoveryIsDisconnected(app, chat);
		ProviderSwitchQueueScan scan;
		scan.stranded = chat.acp_dispatched_queued_prompt_count != 0;
		const auto classify = [&](const uam::AcpQueuedUserPromptState& prompt, const bool dispatched)
		{
			// A direct receipt only has its controls while delivery is settled; see SerializePromptAdmissionQueues.
			const bool clearable = !prompt.claude_quota_continuation_id.empty() ||
			    (!dispatched && !prompt.prepared_for_delivery && (!prompt.direct_admission || !uncertain));
			(clearable ? scan.clearable : scan.stranded) = true;
		};
		for (std::size_t index = 0; index < chat.acp_queued_prompts.size(); ++index)
			classify(chat.acp_queued_prompts[index], index < chat.acp_dispatched_queued_prompt_count);
		if (session != nullptr)
			for (const uam::AcpQueuedUserPromptState& prompt : session->queued_user_prompts) classify(prompt, false);
		return scan;
	}
}

bool uam::AcpRemoteRecoveryIsDisconnected(const AppState& app, const ChatSession& chat)
{
	const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
	return session != nullptr && chat.execution_host_id != execution_hosts::kLocalHostId && !session->running &&
	    !session->remote_stop_pending && !session->local_stop_pending && !session->pending_local_launch &&
	    (session->recovering_remote_turn || session->recovering_remote_process || session->remote_stop_unconfirmed);
}

const char* uam::ProviderSwitchRefusalReason(const AppState& app, const ChatSession& chat)
{
	// A storage-problem hold may own journal input that never loaded; releasing it would overwrite that journal.
	if (chat.acp_queue_storage_error || chat.managed_followup_input_unavailable) return kQueueStorageRefusal;
	const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
	const bool held = chat.acp_queue_held || (session != nullptr && session->queue_held);
	const bool disconnected = AcpRemoteRecoveryIsDisconnected(app, chat);
	const ProviderSwitchQueueScan scan = ScanProviderSwitchQueue(app, chat);
	if ((held || disconnected) && scan.clearable) return kHeldQueueRefusal;
	// Remove is unavailable while a recovery runs, the old helper is stopping or a dispatched prompt is unresolved, so that row must not trap the chat.
	if (!disconnected && !ChatIsRetiringRemoteHelper(chat) && !scan.stranded && ChatHasUnsentAcpPrompt(app, chat)) return kUnsentRefusal;
	return nullptr;
}

bool uam::ProviderSwitchQueueHasClearableInput(const AppState& app, const ChatSession& chat)
{
	return ScanProviderSwitchQueue(app, chat).clearable;
}

uam::ProviderSwitchOverride uam::ProviderSwitchOverrideNeeded(const AppState& app, const ChatSession& chat)
{
	// Ordinary active work is refused first and can be stopped, so it must not unlock the rail; dispatched counts are normal then.
	const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
	if (session != nullptr && AcpSessionHasActiveTurn(*session) && !AcpRemoteRecoveryIsDisconnected(app, chat)) return ProviderSwitchOverride::None;
	if (ChatHasBusyCliTerminal(app, chat.id) || AcpEmptyHeldSendPending(app, chat.id)) return ProviderSwitchOverride::None;
	if (ScanProviderSwitchQueue(app, chat).stranded) return ProviderSwitchOverride::StrandedInput;
	// The earlier switch already gave that turn up, so there is nothing left to warn about.
	if (ChatIsRetiringRemoteHelper(chat)) return ProviderSwitchOverride::None;
	// A helper with no turn and no delivery markers ran no prompt, so there is nothing that could run twice.
	if (AcpRemoteRecoveryIsDisconnected(app, chat) && (ChatHasUncertainRemoteInput(chat) || AcpSessionHasActiveTurn(*session))) return ProviderSwitchOverride::Disconnected;
	// An unacknowledged interaction answer is uncertain for a switch, though it does not change which rows Remove may touch.
	return ChatHasUncertainRemoteInput(chat) || !chat.remote_interaction_responses.empty() ? ProviderSwitchOverride::Warn : ProviderSwitchOverride::None;
}

const char* uam::NativeResetRefusalReason(const AppState& app, const ChatSession& chat)
{
	const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
	if (!chat.acp_queue_held && (session == nullptr || !session->queue_held)) return nullptr;
	if (chat.acp_queue_storage_error || chat.managed_followup_input_unavailable) return kQueueStorageRefusal;
	if (!chat.acp_queued_prompts.empty() || chat.acp_dispatched_queued_prompt_count != 0 || (session != nullptr && !session->queued_user_prompts.empty()))
		return ScanProviderSwitchQueue(app, chat).clearable ? kHeldQueueRefusal : "Change the chat's provider and accept the warning to clear its held input.";
	if (ChatHasUnsentAcpPrompt(app, chat) || ChatHasActionableUnsentRecovery(chat)) return kUnsentRefusal;
	// The old turn may already have run this row; a handoff would send it again.
	if (ChatHasUncertainRemoteInput(chat) && std::ranges::any_of(chat.messages, &Message::AcpPromptAwaitsDecision))
		return "Wait for the latest message to settle, or change the chat's provider and accept the warning.";
	return nullptr;
}

bool uam::QueueHoldBlocksNativeReset(const AppState& app, const ChatSession& chat)
{
	return NativeResetRefusalReason(app, chat) != nullptr;
}

void uam::ReleaseQueueHoldAfterNativeReset(AppState& app, ChatSession& chat)
{
	if (ChatHasUncertainRemoteInput(chat)) return; // The hold still protects a delivery nobody has settled.
	chat.acp_queue_held = false;
	if (AcpSessionState* session = FindAcpSessionForChat(app, chat.id)) session->queue_held = false;
}

uam::ChatProviderSwitchResult uam::SwitchChatProvider(AppState& app, std::string_view chat_id, std::string_view provider_id, const bool allow_uncertain_delivery)
{
	const ProviderProfile* provider = ProviderProfileStore::FindById(app.provider_profiles, provider_id);
	if (provider == nullptr || !ProviderRuntime::IsRuntimeEnabled(*provider))
	{
		return ChatProviderSwitchResult::UnsupportedProvider;
	}

	ChatSession* chat = ChatDomainService().FindChatById(app, std::string(chat_id));
	if (chat == nullptr)
	{
		return ChatProviderSwitchResult::ChatNotFound;
	}
	if (uam::provider_ids::NormalizeCliProviderAliasOrSelf(chat->provider_id) == provider->id)
	{
		return ChatProviderSwitchResult::Unchanged;
	}
	AcpSessionState* session = FindAcpSessionForChat(app, chat->id);
	// A disconnected recovery retries forever and Stop refuses it, so only the uncertainty decision below can end it.
	const bool disconnected_recovery = AcpRemoteRecoveryIsDisconnected(app, *chat);
	if (session != nullptr && AcpSessionHasActiveTurn(*session) && !disconnected_recovery)
	{
		if (session->queue_held && ScanProviderSwitchQueue(app, *chat).clearable)
		{
			app.status_line = kHeldQueueRefusal;
			return ChatProviderSwitchResult::QueueHeld;
		}
		return ChatProviderSwitchResult::ActiveRuntime;
	}
	if (ChatHasBusyCliTerminal(app, chat->id) || AcpEmptyHeldSendPending(app, chat->id))
	{
		return ChatProviderSwitchResult::ActiveRuntime;
	}
	std::string hydration_warning;
	if (!ChatRepository::HydrateChatMessages(app.data_root, *chat, &hydration_warning))
	{
		app.status_line = "Could not change provider because the complete chat history could not be loaded";
		if (!hydration_warning.empty())
		{
			app.status_line += ": " + hydration_warning;
		}
		return ChatProviderSwitchResult::SaveFailed;
	}

	std::string handoff_error;
	std::string handoff_context = BuildProviderHandoffContext(*chat, {}, &handoff_error);
	if (!handoff_error.empty())
	{
		app.status_line = handoff_error;
		return ChatProviderSwitchResult::SaveFailed;
	}
	if (const char* refusal = ProviderSwitchRefusalReason(app, *chat))
	{
		app.status_line = refusal;
		return ChatProviderSwitchResult::QueueHeld;
	}
	const bool uncertain_delivery = ProviderSwitchOverrideNeeded(app, *chat) != ProviderSwitchOverride::None;
	if (uncertain_delivery && !allow_uncertain_delivery)
	{
		app.status_line = "UAM cannot confirm whether the provider received this chat's latest message. Switching may run that prompt twice. Accept this in the switch dialog in the desktop app.";
		return ChatProviderSwitchResult::UncertainDelivery;
	}
	if (!disconnected_recovery && !EnsureAcpStopProgress(app, chat->id)) return ChatProviderSwitchResult::RuntimeStopping;
	const bool remote_session = chat->execution_host_id != uam::execution_hosts::kLocalHostId;
	if (session != nullptr && session->running && remote_session && !StopAcpSession(app, chat->id))
		return ChatProviderSwitchResult::RuntimeStopping;
	if (!StopAndEraseCliTerminalForChat(app, chat->id, false)) return ChatProviderSwitchResult::RuntimeStopping;
	const ChatSession previous_chat = *chat;
	const auto previous_resolved_native_session = app.resolved_native_sessions_by_chat_id.find(chat->id);
	const bool had_previous_resolved_native_session = previous_resolved_native_session != app.resolved_native_sessions_by_chat_id.end();
	const std::string previous_resolved_native_session_id = had_previous_resolved_native_session ? previous_resolved_native_session->second : std::string{};
	const std::string previous_provider_id = ProviderResolutionService().ProviderForChatOrDefault(app, *chat).id;
	for (Message& message : chat->messages)
	{
		if (message.role == MessageRole::Assistant && uam::strings::IsBlank(message.provider))
		{
			message.provider = previous_provider_id;
		}
	}
	chat->provider_handoff_context = std::move(handoff_context);
	chat->provider_handoff_session_id.clear();
	chat->provider_id = provider->id;
	chat->provider_option_choices.clear();
	uam::provider_chat_defaults::ApplyToChat(app.settings, *chat);
	// The chat keeps its own permission level and memory; only model, reasoning and speed come from the new provider's defaults.
	uam::provider_chat_defaults::KeepPermissionLevel(*chat, previous_chat);
	chat->memory_level = previous_chat.memory_level;
	chat->memory_enabled = previous_chat.memory_enabled;
	for (Goal& goal : chat->goals)
	{
		if (goal.execution_owner != "provider")
		{
			continue;
		}
		if (uam::strings::IsBlank(provider->native_goal_command))
		{
			goal.execution_owner = "uam";
			goal.provider_command.clear();
		}
		else
		{
			goal.provider_command = uam::strings::Trim(provider->native_goal_command);
		}
	}
	chat->native_session_id.clear();
	// Stops legacy-ID load normalization from resuming the previous provider's session as this one's.
	chat->native_session_reset_pending = true;
	// An earlier choice belongs to a session this chat has left. Moving to Custom ACP records the first agent in Settings now.
	chat->custom_acp_agent_id.clear();
#if UAM_ENABLE_RUNTIME_CUSTOM_ACP
	// Not BindCustomAcpChatAgent: replies from before the chat last left Custom ACP must not map it to the migrated agent.
	if (provider->id == provider_ids::kCustomAcp)
		if (const std::vector<custom_acp::AgentConfig> agents = custom_acp::ActiveAgents(); !agents.empty()) chat->custom_acp_agent_id = agents.front().id;
#endif
	chat->acp_queue_held = false; // Refused above if it held input; the runtime and its hold are erased after the save.
	if (uncertain_delivery) AbandonUncertainRemoteTurn(app, *chat, previous_chat.provider_id);
	// An automatic assignment records the provider's identity, so an old one would refuse every later admission as changed ownership.
	if (!chat->routing_assigned_provider_configuration_identity.empty())
		chat->routing_assigned_provider_configuration_identity = ExecutionRoutingProviderIdentity(app, *provider, chat->execution_host_id);
	// The old helper owns the runner slot for this chat, so it needs a confirmed stop before any new launch.
	const bool retire_remote_helper = remote_session && chat->remote_process_exists;
	if (retire_remote_helper) chat->remote_stop_cleanup_pending = true;
	else if (remote_session) ForgetStoppedRemoteProcess(*chat);
	// The confirmed stop clears any queue it does not hold, so input still queued behind that helper stays held for Resume or Remove.
	if (retire_remote_helper && !chat->acp_queued_prompts.empty()) chat->acp_queue_held = true;
	chat->computer_use_enabled = false;
	chat->computer_use_target_kind = "window";
	chat->computer_use_target_id.clear();
	chat->computer_use_target_process_id.clear();
	chat->computer_use_target_title.clear();
	chat->computer_use_target_input_mode.clear();
	ChatHistorySyncService().ForgetResolvedNativeSessionForChat(app, chat->id);
	chat->updated_at = uam::time::TimestampNow();

	if (!ChatHistorySyncService().SaveChatWithStatus(app, *chat, "Chat provider updated.", "Chat provider changed in UI, but failed to save."))
	{
		*chat = previous_chat;
		if (had_previous_resolved_native_session)
		{
			app.resolved_native_sessions_by_chat_id[chat->id] = previous_resolved_native_session_id;
		}
		else
		{
			app.resolved_native_sessions_by_chat_id.erase(chat->id);
		}
		return ChatProviderSwitchResult::SaveFailed;
	}
	uam::permission_log::RecordChange(previous_chat, *chat, uam::permission_log::kSourceSwitch);

	(void)ComputerUseService::SetControlState(app, chat->id, "stopped");
	if (session != nullptr && session->running) (void)StopAcpSession(app, chat->id);
	std::erase_if(app.acp_sessions, [&](const auto& session) { return session != nullptr && session->chat_id == chat->id; });
	StopAndEraseCliTerminalForChat(app, chat->id, false);
	if (app.execution_routing_service) (void)app.execution_routing_service->Release(chat->id, true); // Admission records it again with the new identity.
	if (uncertain_delivery) BlockActiveGoalForAbandonedTurn(app, *chat);
	if (retire_remote_helper) RetireRemoteHelper(app, *chat);
	return ChatProviderSwitchResult::Changed;
}

bool uam::BranchFromMessageAndRetry(AppState& app, const std::string& source_chat_id, int message_index, const std::optional<std::string>& replacement_content, std::string* branch_id_out, std::string* error_out, const std::optional<std::string>& operation_id, std::string* warning_out, const std::optional<std::vector<std::string>>& retained_attachment_ids, const ChatSession* prepared_source, const ChatSession* prepared_existing_branch, bool select_chat, bool regenerate)
{
	return BranchFromMessageAndRetry(app, source_chat_id, message_index, replacement_content, branch_id_out, error_out, operation_id, warning_out, retained_attachment_ids, prepared_source, prepared_existing_branch, nullptr, std::nullopt, select_chat, regenerate);
}

bool uam::BranchFromMessageAndRetry(AppState& app, const std::string& source_chat_id, int message_index, const std::optional<std::string>& replacement_content, std::string* branch_id_out, std::string* error_out, const std::optional<std::string>& operation_id, std::string* warning_out, const std::optional<std::vector<std::string>>& retained_attachment_ids, const ChatSession* prepared_source, const ChatSession* prepared_existing_branch, uam::PreparedBranchOriginals* prepared_originals, const std::optional<std::vector<std::string>>& retained_markdown_store_files, bool select_chat, bool regenerate)
{
	if (branch_id_out != nullptr) branch_id_out->clear();
	if (error_out != nullptr) error_out->clear();
	if (warning_out != nullptr) warning_out->clear();
	// A regenerating branch is new provider work: refuse before saving a branch that could only fail to send.
	if (const ChatSession* source = prepared_source != nullptr ? prepared_source : ChatDomainService().FindChatById(app, source_chat_id);
	    regenerate && source != nullptr && !ProviderResolutionService().ChatProviderIsAvailable(app, *source))
	{
		if (error_out != nullptr) *error_out = ProviderResolutionService().ChatProviderUnavailableReason(app, *source);
		return false;
	}
	const std::string previous_selected_chat_id = ChatDomainService().SelectedChatId(app);
	bool reused_existing_branch = false;
	std::string created_branch_id;
	if (!ChatDomainService().CreateBranchFromMessage(app, source_chat_id, message_index, replacement_content, operation_id, &reused_existing_branch, retained_attachment_ids, prepared_source, prepared_existing_branch, prepared_originals, retained_markdown_store_files, select_chat, &created_branch_id))
	{
		if (error_out != nullptr)
		{
			*error_out = app.status_line;
		}
		return false;
	}

	const ChatSession* branch = ChatDomainService().FindChatById(app, created_branch_id);
	if (branch == nullptr)
	{
		if (error_out != nullptr)
		{
			*error_out = "Branch was created but could not be found.";
		}
		return false;
	}
	const std::string branch_id = branch->id;
	if (branch_id_out != nullptr)
	{
		*branch_id_out = branch_id;
	}
	if (!regenerate) return true;
	if (reused_existing_branch)
	{
		if (branch->branch_retry_error.empty()) return true;
		uam::diagnostics::Write("[chat-branch] Branch exists, but regeneration did not start: " + branch->branch_retry_error);
		app.status_line = "The branch exists, but regeneration did not start.";
		if (warning_out != nullptr) *warning_out = app.status_line;
		if (error_out != nullptr) *error_out = app.status_line;
		return false;
	}
	const ChatSession branch_snapshot = *branch;
	std::string retry_error;
	if (RetryLastAcpPrompt(app, branch_id, &retry_error))
	{
		return true;
	}
	if (operation_id.has_value() && !uam::strings::Trim(*operation_id).empty())
	{
		const std::string failure = uam::strings::NonEmptyOrFallback(retry_error, "Regeneration could not start.");
		if (ChatSession* failed_branch = ChatDomainService().FindChatById(app, branch_id); failed_branch != nullptr)
		{
			failed_branch->branch_retry_error = failure;
			(void)SaveChatHistories(app, {*failed_branch});
		}
		uam::diagnostics::Write("[chat-branch] Branch was created, but regeneration could not start: " + failure);
		app.status_line = "Branch was created, but regeneration could not start.";
		if (warning_out != nullptr) *warning_out = app.status_line;
		if (error_out != nullptr) *error_out = app.status_line;
		return false;
	}

	if (!StopChatRuntimes(app, branch_id))
	{
		app.status_line = "Branch cleanup is waiting for its runtime to stop.";
		if (error_out != nullptr) *error_out = app.status_line;
		return false;
	}
	std::erase_if(app.acp_sessions, [&branch_id](const auto& session) { return session != nullptr && session->chat_id == branch_id; });
	const ChatStorageDeleteResult storage_delete = ChatRepository::DeleteChatStorageFiles(app.data_root, branch_id, "branch_retry_cleanup");
	if (storage_delete.Failed())
	{
		const bool history_restored = SaveChatHistories(app, {branch_snapshot});
		app.status_line = retry_error + " Branch cleanup failed, so the branch was kept." +
		                  (history_restored ? "" : " Its local history could not be restored.");
		if (error_out != nullptr)
		{
			*error_out = app.status_line;
		}
		return false;
	}

	if (select_chat) ChatDomainService().SelectChatById(app, previous_selected_chat_id);
	if (!PersistenceCoordinator().SaveSettings(app))
	{
		const bool history_restored = SaveChatHistories(app, {branch_snapshot});
		if (select_chat) ChatDomainService().SelectChatById(app, branch_id);
		ChatDomainService().RefreshRememberedSelection(app);
		app.status_line = retry_error + " Branch selection rollback failed, so the branch was kept." +
		                  (history_restored ? "" : " Its local history could not be restored.");
		if (error_out != nullptr)
		{
			*error_out = app.status_line;
		}
		return false;
	}
	std::string worktree_cleanup_error;
	if (!uam::IsolationProviderFor(app, branch_snapshot).RemoveUnusedBranchIsolation(app, branch_snapshot, &worktree_cleanup_error))
	{
		const bool history_restored = SaveChatHistories(app, {branch_snapshot});
		if (select_chat) ChatDomainService().SelectChatById(app, branch_id);
		(void)PersistenceCoordinator().SaveSettings(app);
		app.status_line = retry_error + " Branch worktree contains changes or could not be removed, so the branch was kept: " +
		                  worktree_cleanup_error + (history_restored ? "" : " Its local history could not be restored.");
		if (error_out != nullptr) *error_out = app.status_line;
		return false;
	}

	app.chats.erase_if([&branch_id](const ChatSession& chat) { return chat.id == branch_id; });
	if (select_chat) ChatDomainService().SelectChatById(app, previous_selected_chat_id);
	else
	{
		app.selected_chat_index = ChatDomainService().FindChatIndexById(app, previous_selected_chat_id);
		ChatDomainService().RefreshRememberedSelection(app);
	}
	app.status_line = retry_error;
	if (error_out != nullptr)
	{
		*error_out = retry_error;
	}
	return false;
}

bool RemoveChatsByIds(uam::AppState& app, const std::vector<std::string>& chat_ids)
{
	uam::WorkspaceDeletionTask task;
	if (!uam::PrepareChatDeletion(app, chat_ids, task)) return false;
	if (!uam::StageWorkspaceDeletion(task))
	{
		uam::RestoreDeletionTranscripts(app, task);
		app.status_line = task.snapshot.status_line.empty()
		    ? "Failed to create a durable chat deletion transaction."
		    : task.snapshot.status_line;
		return false;
	}
	uam::CommitWorkspaceDeletion(app, task);
	if (task.commit_rejected) return false;
	const bool completed = uam::CleanupWorkspaceDeletion(task);
	app.status_line = task.snapshot.status_line;
	uam::PublishDeletionOutcome(app, task, completed);
	return true;
}

namespace
{
	/// <summary>True when the recorded deletion finished; otherwise says what is left.</summary>
	bool FinishRecordedDeletion(uam::AppState& app, std::string& detail)
	{
		DeletionIntent intent;
		if (!LoadDeletionIntent(app.data_root, intent))
		{
			detail = DamagedDeletionRecordDetail(app.data_root);
			return false;
		}

		uam::AppState recovery;
		recovery.data_root = app.data_root;
		recovery.settings = app.settings;
		recovery.provider_profiles = app.provider_profiles;
		// Summaries only: loading every transcript here exhausted memory on large histories (#1232).
		recovery.chats = ChatRepository::LoadLocalChatSummaries(app.data_root);
		const std::unordered_set<std::string> relinked_ids = ChatsLinkedToDeleted(recovery.chats, intent.chat_ids);
		ChatBranching::Normalize(recovery.chats); // As every load does, so only links this deletion changes are saved.
		uam::io::StoreLoadResult folders_load;
		recovery.folders = ChatFolderStore::Load(app.data_root, &folders_load, uam::io::StoreFenceMode::Arm);
		if (folders_load.Unrecovered() && !intent.folder_ids.empty())
		{
			detail = "The deleted workspaces are hidden but not removed yet. " + folders_load.warning;
			return false;
		}
		std::vector<ChatSession> deleted_chats;
		std::vector<std::string> failures;
		bool native_cleanup_failed = false;
		if (!CompleteDeletionTransaction(recovery, intent, deleted_chats, native_cleanup_failed, failures, relinked_ids))
		{
			detail = JoinDeletionFailures(failures);
			return false;
		}
		return true;
	}
} // namespace

bool uam::RecoverPendingDeletionTransaction(AppState& app)
{
	if (!DeletionRecordExists(app.data_root))
	{
		const std::filesystem::path staging_root = DeletionStagingRoot(app.data_root);
		std::error_code error;
		const std::filesystem::file_status status = std::filesystem::symlink_status(staging_root, error);
		if (!error && std::filesystem::exists(status) && !uam::paths::IsLinkOrReparsePointNoThrow(staging_root)) (void)uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(staging_root);
		app.pending_deletion.reset();
		return true;
	}

	std::string detail;
	try
	{
		if (FinishRecordedDeletion(app, detail))
		{
			app.pending_deletion.reset();
			app.status_line = "Recovered and completed an interrupted deletion transaction.";
			return true;
		}
	}
	catch (const std::exception& error)
	{
		uam::diagnostics::Write(std::string("[deletion] Finishing an earlier deletion stopped: ") + error.what());
	}
	const PendingDeletionItems pending = ReadPendingDeletionItems(app.data_root);
	uam::diagnostics::Write("[deletion] An earlier deletion is still unfinished; UAM starts without its " + std::to_string(pending.chat_ids.size()) +
	    " chat(s) and " + std::to_string(pending.folder_ids.size()) + " workspace(s).");
	SetPendingDeletion(app, std::move(detail));
	return false;
}

uam::PendingDeletionItems uam::ReadPendingDeletionItems(const std::filesystem::path& data_root)
{
	PendingDeletionItems items;
	DeletionIntent intent;
	if (!DeletionRecordExists(data_root) || !LoadDeletionIntent(data_root, intent)) return items;
	items.chat_ids.insert(intent.chat_ids.begin(), intent.chat_ids.end());
	items.folder_ids.insert(intent.folder_ids.begin(), intent.folder_ids.end());
	return items;
}

void uam::HidePendingDeletionChats(const std::filesystem::path& data_root, std::vector<ChatSession>& chats)
{
	const PendingDeletionItems pending = ReadPendingDeletionItems(data_root);
	if (pending.chat_ids.empty()) return;
	ChatBranching::ReparentChildrenAfterDeletes(chats, pending.chat_ids);
	std::erase_if(chats, [&pending](const ChatSession& chat) { return pending.chat_ids.contains(chat.id); });
}

void uam::HidePendingDeletionFolders(const std::filesystem::path& data_root, std::vector<ChatFolder>& folders)
{
	const PendingDeletionItems pending = ReadPendingDeletionItems(data_root);
	if (!pending.folder_ids.empty()) std::erase_if(folders, [&pending](const ChatFolder& folder) { return pending.folder_ids.contains(uam::strings::Trim(folder.id)); });
}

std::vector<ChatSession> uam::ReadPendingDeletionChats(const std::filesystem::path& data_root)
{
	return DeletionRecordExists(data_root) ? ChatRepository::LoadLocalChatSummariesReadOnly(DeletionStagingRoot(data_root)) : std::vector<ChatSession>{};
}

std::vector<ChatFolder> uam::ReadPendingDeletionFolders(const std::filesystem::path& data_root)
{
	const PendingDeletionItems pending = ReadPendingDeletionItems(data_root);
	if (pending.folder_ids.empty()) return {};
	std::vector<ChatFolder> folders = ChatFolderStore::Load(DeletionStagingRoot(data_root));
	std::erase_if(folders, [&pending](const ChatFolder& folder) { return !pending.folder_ids.contains(uam::strings::Trim(folder.id)); });
	return folders;
}

bool RemoveChatById(uam::AppState& app, const std::string& chat_id)
{
	return RemoveChatsByIds(app, {chat_id});
}

bool DeleteFolderById(uam::AppState& app, const std::string& folder_id)
{
	return DeleteFoldersByIds(app, {folder_id});
}

namespace
{
	/// <summary>Checks the live safeguards of a workspace deletion and stops its idle runtimes. Copies nothing.</summary>
	bool CheckWorkspaceDeletion(uam::AppState& app, const DeletionLookup& lookup, const std::vector<std::string>& folder_ids, DeletedChatsSelection& deleted)
	{
		// Refuse before the deletion transaction is written: a committed intent whose folder save is
		// refused would otherwise be replayed, and refused again, at every startup.
		if (ChatFolderStore::IsSaveFenced(app.data_root))
		{
			app.status_line = "Workspaces can't be deleted until folders.txt is repaired and UAM restarts.";
			return false;
		}

		std::unordered_set<std::string> target_folder_ids;
		for (const std::string& requested_id : folder_ids)
		{
			const std::string id = uam::strings::Trim(requested_id);
			if (id.empty())
			{
				app.status_line = "Folder id is required.";
				return false;
			}
			target_folder_ids.insert(id);
		}
		if (target_folder_ids.empty())
		{
			app.status_line = "Folder id is required.";
			return false;
		}
		for (const std::string& id : target_folder_ids)
		{
			if (!lookup.folder_ids.contains(id))
			{
				app.status_line = "Folder no longer exists.";
				return false;
			}
		}
		deleted = CollectChatsInFolder(lookup, target_folder_ids);
		if (DeletionRewritesUnconfirmedInitialRoot(app, lookup.unconfirmed_roots, deleted.ids))
		{
			app.status_line = "Wait for the saved request to be confirmed before deleting its ancestor.";
			return false;
		}
		for (const std::string& id : deleted.ids)
		{
			CancelWorktreeLaunchPreparation(app, id);
			CancelGitPortRequest(app, id);
			if (app.worktree_operation_chat_ids.contains(id))
			{
				app.status_line = "Wait for the chat worktree operation to finish.";
				return false;
			}
			if (app.pending_chat_save_at_by_chat_id.contains(id))
			{
				app.status_line = "Wait for chat history to finish saving.";
				return false;
			}
		}
		if (HasActiveDependentAgentRun(lookup, deleted.ids))
		{
			app.status_line = "Wait for managed agent runs in this folder to finish or cancel them first.";
			return false;
		}
		for (const std::string& chat_id : deleted.ids)
		{
			const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat_id);
			if (session != nullptr && session->remote_stop_unconfirmed)
			{
				app.status_line = uam::strings::NonEmptyOrFallback(
				    session->last_error, "Remote stop could not be confirmed.");
				return false;
			}
		}
		bool remote_stop_started = false;
		for (const ChatSession* chat : deleted.chats)
		{
			if (uam::VcsWorkingCopyBeingSwitched(app, *chat))
			{
				app.status_line = "Wait for the chat worktree operation to finish.";
				return false;
			}
			const std::string host_id = uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat->execution_host_id), "local");
			const auto lease = app.remote_vcs_operation_leases_by_host_id.find(host_id);
			if (lease != app.remote_vcs_operation_leases_by_host_id.end() && !lease->second.IdleBesidesSwitches())
			{
				app.status_line = "Wait for the workspace operation to finish.";
				return false;
			}
			remote_stop_started = BeginIdleRemoteStopForDeletion(app, chat->id, chat) || remote_stop_started;
		}
		if (remote_stop_started)
		{
			app.status_line = "Remote runtimes in this folder are stopping; retry deletion after they finish.";
			return false;
		}
		if (std::ranges::any_of(deleted.chats, [&app](const ChatSession* chat)
		    { return ChatHasDeletionBlockingRuntime(app, chat->id, chat); }))
		{
			app.status_line = "Cannot delete a folder while one of its chats has a running runtime.";
			return false;
		}
		StopChatRuntimes(app, deleted.chats);
		return true;
	}

	/// <summary>Checks the live safeguards of a chat deletion and stops its idle runtimes. Copies nothing.</summary>
	bool CheckChatDeletion(uam::AppState& app, const DeletionLookup& lookup, const std::vector<std::string>& chat_ids, DeletedChatsSelection& deleted)
	{
		std::vector<std::string> target_chat_ids;
		for (const std::string& requested_id : chat_ids)
		{
			const std::string id = uam::strings::Trim(requested_id);
			if (!id.empty() && deleted.ids.insert(id).second) target_chat_ids.push_back(id);
		}
		const std::size_t requested_count = target_chat_ids.size();
		ExpandDependentChatIds(lookup, target_chat_ids, deleted.ids);
		if (target_chat_ids.empty())
		{
			app.status_line = "Chat id is required.";
			return false;
		}
		if (DeletionRewritesUnconfirmedInitialRoot(app, lookup.unconfirmed_roots, deleted.ids))
		{
			app.status_line = "Wait for the saved request to be confirmed before deleting its ancestor.";
			return false;
		}
		if (HasActiveDependentAgentRun(lookup, deleted.ids))
		{
			app.status_line = "Wait for the selected managed agent run to finish or cancel it first.";
			return false;
		}
		for (std::size_t index = 0; index < target_chat_ids.size(); ++index)
		{
			const std::string& id = target_chat_ids[index];
			const ChatSession* chat = index < requested_count ? FindChat(lookup, id) : FindDeletionTarget(lookup, id);
			if (chat == nullptr)
			{
				app.status_line = "A selected chat no longer exists.";
				return false;
			}
			deleted.chats.push_back(chat);
			CancelWorktreeLaunchPreparation(app, id);
			CancelGitPortRequest(app, id);
			if (app.worktree_operation_chat_ids.contains(id) || uam::VcsWorkingCopyBeingSwitched(app, *chat))
			{
				app.status_line = "Wait for the chat worktree operation to finish.";
				return false;
			}
			if (app.pending_chat_save_at_by_chat_id.contains(id))
			{
				app.status_line = "Wait for chat history to finish saving.";
				return false;
			}
			const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, id);
			if (session != nullptr && session->remote_stop_unconfirmed)
			{
				app.status_line = uam::strings::NonEmptyOrFallback(session->last_error, "Remote stop could not be confirmed.");
				return false;
			}
			if (BeginIdleRemoteStopForDeletion(app, id, chat))
			{
				app.status_line = "The remote runtime is stopping; retry deletion after it finishes.";
				return false;
			}
			if (ChatHasDeletionBlockingRuntime(app, id, chat))
			{
				app.status_line = "Cannot delete chats while a selected runtime is still running.";
				return false;
			}
			const std::string host_id = uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat->execution_host_id), "local");
			const auto lease = app.remote_vcs_operation_leases_by_host_id.find(host_id);
			if (lease != app.remote_vcs_operation_leases_by_host_id.end() && !lease->second.IdleBesidesSwitches())
			{
				app.status_line = "Wait for the workspace operation to finish.";
				return false;
			}
		}
		if (!StopChatRuntimes(app, deleted.chats))
		{
			app.status_line = "Deletion is waiting for its runtime to stop; retry after it finishes.";
			return false;
		}
		return true;
	}

	/// <summary>Captures what the workers need: metadata of the deleted chats, their loaded transcripts and ownership facts.</summary>
	void CaptureDeletionTask(uam::AppState& app, std::unordered_set<std::string> deleted_ids, uam::WorkspaceDeletionTask& task)
	{
		task.deleted_ids = std::move(deleted_ids);
		task.snapshot.data_root = app.data_root;
		task.snapshot.settings = app.settings;
		task.snapshot.provider_profiles = app.provider_profiles;
		task.snapshot.folders = app.folders;
		std::vector<ChatSession> deleted = TakeDeletedChats(app, task.deleted_ids);
		if (app.hidden_agent_chat_ownership.data_root == app.data_root)
			for (const ChatSession& chat : app.hidden_agent_chat_ownership.chats)
				if (task.deleted_ids.contains(chat.id) && std::ranges::find(deleted, chat.id, &ChatSession::id) == deleted.end())
				{
					CaptureDeletionChatLocation(app, deleted.emplace_back(chat));
					task.archived_agent_ids.insert(chat.id);
				}
		task.snapshot.chats = std::move(deleted);
		task.ownership = CaptureDeletionOwnership(app, task.deleted_ids, task.folder_ids);
	}

	bool NativeHistoryLoadingBlocksDeletion(uam::AppState& app)
	{
		if (app.startup_native_import_service == nullptr || !app.startup_native_import_service->ImportPending()) return false;
		app.status_line = "Wait for native history loading to finish.";
		return true;
	}
} // namespace

bool uam::PrepareWorkspaceDeletion(AppState& app, const std::vector<std::string>& folder_ids, WorkspaceDeletionTask& task)
{
	DeletedChatsSelection deleted;
	if (NativeHistoryLoadingBlocksDeletion(app) || !CheckWorkspaceDeletion(app, BuildDeletionLookup(app), folder_ids, deleted)) return false;
	std::unordered_set<std::string> seen;
	for (const std::string& id : folder_ids)
		if (seen.insert(uam::strings::Trim(id)).second) task.folder_ids.push_back(uam::strings::Trim(id));
	CaptureDeletionTask(app, std::move(deleted.ids), task);
	return true;
}

bool uam::PrepareChatDeletion(AppState& app, const std::vector<std::string>& chat_ids, WorkspaceDeletionTask& task)
{
	DeletedChatsSelection deleted;
	if (NativeHistoryLoadingBlocksDeletion(app) || !CheckChatDeletion(app, BuildDeletionLookup(app), chat_ids, deleted)) return false;
	task.deleting_chats = true;
	CaptureDeletionTask(app, std::move(deleted.ids), task);
	return true;
}

namespace
{
	using CheckDeletionGroup = bool (*)(uam::AppState&, const DeletionLookup&, const std::vector<std::string>&, DeletedChatsSelection&);
	using PrepareDeletionGroup = bool (*)(uam::AppState&, const std::vector<std::string>&, uam::WorkspaceDeletionTask&);
	using DeletionGroup = std::pair<std::string, std::vector<std::string>>;

	// Admits each group atomically, so one blocked chat family or workspace cannot block the rest of a selection.
	// ponytail: checks stop idle runtimes, so those of admitted groups are already stopped if the union is then refused.
	bool PrepareDeletionGroups(uam::AppState& app, const DeletionLookup& lookup, const std::vector<DeletionGroup>& groups, CheckDeletionGroup check, PrepareDeletionGroup prepare,
	                           const std::function<std::string(const std::string&)>& label, uam::WorkspaceDeletionTask& task)
	{
		if (NativeHistoryLoadingBlocksDeletion(app)) return false;
		const std::string previous_status = app.status_line;
		std::vector<std::string> admitted;
		std::vector<uam::DeletionRejection> rejected;
		for (const auto& [key, ids] : groups)
		{
			DeletedChatsSelection checked;
			if (check(app, lookup, ids, checked)) admitted.insert(admitted.end(), ids.begin(), ids.end());
			else rejected.push_back({key, app.status_line});
		}
		if (admitted.empty())
		{
			// A single group keeps its own safeguard message unchanged.
			if (rejected.size() > 1)
			{
				std::string message = "None of the selected items could be deleted.";
				for (const uam::DeletionRejection& item : rejected) message += " " + label(item.id) + ": " + item.error;
				app.status_line = message;
			}
			return false;
		}
		if (!prepare(app, admitted, task)) return false;
		// Refusals are reported per item in the reply, not as the shared status line.
		app.status_line = previous_status;
		task.rejected = std::move(rejected);
		return true;
	}
} // namespace

bool uam::PrepareChatDeletionBatch(AppState& app, const std::vector<std::string>& chat_ids, WorkspaceDeletionTask& task)
{
	const DeletionLookup lookup = BuildDeletionLookup(app);
	std::vector<DeletionGroup> families;
	std::unordered_map<std::string, std::size_t> family_by_root;
	for (const std::string& requested_id : chat_ids)
	{
		const std::string id = uam::strings::Trim(requested_id);
		if (id.empty()) continue;
		const ChatSession* chat = FindChat(lookup, id);
		// Rows represent branch families; a family is deleted together or not at all, and reported by its root.
		const std::string root = chat == nullptr ? id : uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat->branch_root_chat_id),
		    uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat->parent_chat_id), id));
		const auto [entry, inserted] = family_by_root.emplace(root, families.size());
		if (inserted) families.push_back({root, {}});
		families[entry->second].second.push_back(id);
	}
	if (families.empty())
	{
		app.status_line = "Chat id is required.";
		return false;
	}
	return PrepareDeletionGroups(app, lookup, families, &CheckChatDeletion, &uam::PrepareChatDeletion, [&lookup](const std::string& id)
	    {
		    const ChatSession* chat = FindChat(lookup, id);
		    return "\"" + (chat == nullptr || chat->title.empty() ? id : chat->title) + "\"";
	    }, task);
}

bool uam::PrepareWorkspaceDeletionBatch(AppState& app, const std::vector<std::string>& folder_ids, WorkspaceDeletionTask& task)
{
	std::vector<DeletionGroup> groups;
	std::unordered_set<std::string> seen;
	for (const std::string& requested_id : folder_ids)
	{
		const std::string id = uam::strings::Trim(requested_id);
		if (!id.empty() && seen.insert(id).second) groups.push_back({id, {id}});
	}
	if (groups.empty())
	{
		app.status_line = "Folder id is required.";
		return false;
	}
	return PrepareDeletionGroups(app, BuildDeletionLookup(app), groups, &CheckWorkspaceDeletion, &uam::PrepareWorkspaceDeletion, [&app](const std::string& id)
	    {
		    const ChatFolder* folder = ChatDomainService().FindFolderById(app, id);
		    return "\"" + (folder == nullptr || folder->title.empty() ? id : folder->title) + "\"";
	    }, task);
}

void uam::PublishDeletionOutcome(AppState& app, WorkspaceDeletionTask& task, bool completed)
{
	task.outcome_published = true;
	// These chats were saved while their new link was being written, from a copy taken before it changed.
	for (const std::string& id : task.newer_relinked_saves)
		if (ChatDomainService().FindChatById(app, id) != nullptr) app.pending_chat_save_at_by_chat_id.try_emplace(id, GetAppTimeSeconds());
	if (completed) app.pending_deletion.reset();
	else
	{
		SetPendingDeletion(app, task.failure_detail);
		if (task.commit_rejected) app.pending_deletion->open_chat_ids = task.deleted_ids;
	}
}

void uam::SettleStoppedDeletion(AppState& app, WorkspaceDeletionTask& task)
{
	if (task.outcome_published) return;
	if (!task.committed)
	{
		// Another try that stopped keeps the notice it started from.
		if (app.pending_deletion || !DeletionRecordExists(app.data_root)) return;
		// Every earlier record has a notice, so one that cannot be read right now is this deletion's. The next start may read it.
		DeletionIntent intent;
		if (LoadDeletionIntent(app.data_root, intent) && (intent.folder_ids != task.folder_ids ||
		    std::unordered_set<std::string>(intent.chat_ids.begin(), intent.chat_ids.end()) != task.deleted_ids)) return;
		task.commit_rejected = true;
		task.failure_detail = "Nothing was deleted yet: the deletion stopped before it finished.";
		(void)ChatHistorySyncService().RemoveNativeImportTombstones(app.data_root, task.added_tombstones);
	}
	PublishDeletionOutcome(app, task, false);
}

bool uam::PreparePendingDeletionRetry(AppState& app, WorkspaceDeletionTask& task)
{
	if (app.startup_native_import_service != nullptr && app.startup_native_import_service->ImportPending())
	{
		app.status_line = "Wait for native history loading to finish.";
		return false;
	}
	if (!DeletionRecordExists(app.data_root))
	{
		// Nothing is waiting any more, so chats the record still held can be used again.
		if (app.pending_deletion)
			for (const std::string& id : app.pending_deletion->open_chat_ids) app.worktree_operation_chat_ids.erase(id);
		app.pending_deletion.reset();
		return false;
	}
	DeletionIntent intent;
	if (!LoadDeletionIntent(app.data_root, intent))
	{
		app.status_line = "UAM still cannot read its record of the unfinished deletion.";
		return false;
	}
	if (!intent.folder_ids.empty() && ChatFolderStore::IsSaveFenced(app.data_root))
	{
		app.status_line = "Workspaces can't be deleted until folders.txt is repaired and UAM restarts.";
		return false;
	}
	// A refused deletion leaves its workspaces open, so they can have gained chats the user never agreed to delete.
	for (const ChatSession& chat : app.chats)
	{
		const std::string folder_id = uam::strings::Trim(chat.folder_id);
		if (std::ranges::find(intent.folder_ids, folder_id) == intent.folder_ids.end() || std::ranges::find(intent.chat_ids, chat.id) != intent.chat_ids.end() ||
		    ChatDomainService().FindFolderById(app, folder_id) == nullptr) continue;
		app.status_line = DeletionItemLabel("Chat", chat.title, chat.id) + " was added to the workspace after you deleted it. Move it to another workspace, then try again.";
		return false;
	}
	task.resume_pending = true;
	task.deleting_chats = intent.folder_ids.empty();
	task.folder_ids = intent.folder_ids;
	task.deleted_ids = {intent.chat_ids.begin(), intent.chat_ids.end()};
	task.snapshot.data_root = app.data_root;
	task.snapshot.settings = app.settings;
	task.snapshot.provider_profiles = app.provider_profiles;
	task.snapshot.folders = app.folders;
	// Only a deletion that was never committed still has its chats open.
	for (std::size_t index = 0; index < app.chats.size(); ++index)
	{
		const ChatSession& chat = std::as_const(app.chats)[index];
		if (!task.deleted_ids.contains(chat.id)) continue;
		if (ChatHasDeletionBlockingRuntime(app, chat.id, &chat) || app.pending_chat_save_at_by_chat_id.contains(chat.id))
		{
			app.status_line = "Wait for " + DeletionItemLabel("chat", chat.title, chat.id) + " to stop and finish saving.";
			return false;
		}
		// The record already holds the transcript, so only the current metadata is needed.
		ChatSession& snapshot = task.snapshot.chats.emplace_back(uam::chat_snapshot::CopyWithoutMessages(app.chats[index]));
		snapshot.messages_loaded = false;
		CaptureDeletionChatLocation(app, snapshot);
	}
	// Archived agent chats are not in the sidebar list but still own their provider sessions, as recovery at startup sees them.
	task.ownership = CaptureDeletionOwnership(app, task.deleted_ids, task.folder_ids, true);
	return true;
}

void uam::RestoreDeletionTranscripts(AppState& app, WorkspaceDeletionTask& task)
{
	for (ChatSession& snapshot : task.snapshot.chats.EditAll())
	{
		if (!snapshot.messages_loaded) continue;
		ChatSession* chat = ChatDomainService().FindChatById(app, snapshot.id);
		if (chat == nullptr || chat->metadata_incarnation != snapshot.metadata_incarnation || chat->created_at != snapshot.created_at) continue;
		chat->messages = std::move(snapshot.messages);
		chat->messages_loaded = true;
		chat->persisted_message_count = snapshot.persisted_message_count;
		chat->persisted_messages_digest = snapshot.persisted_messages_digest;
		snapshot.messages_loaded = false;
	}
}

void uam::ResolveDeletionOwnership(WorkspaceDeletionTask& task)
{
	// Keys stay retained once an earlier phase saw them owned.
	CollectRetainedDeletionOwnership(task.snapshot, task.ownership, task.retained_native_keys, task.retained_workspace_keys, task.retained_native_owners);
	NativeStoreCache native_stores_by_directory;
	ProtectSharedNativeDeletionKeys(task.snapshot, task.snapshot.chats, task.retained_native_owners, task.retained_native_keys, native_stores_by_directory);
}

bool uam::StageWorkspaceDeletion(WorkspaceDeletionTask& task)
{
	if (task.resume_pending)
	{
		NativeStoreCache native_stores_by_directory;
		DeletionIntent intent;
		if (!LoadDeletionIntent(task.snapshot.data_root, intent))
		{
			task.snapshot.status_line = "UAM could not read its record of the unfinished deletion.";
			return false;
		}
		task.snapshot.chats = DeletedChatSnapshots(task.snapshot.data_root, intent, task.snapshot.chats);
		// The open chats already show the new links, so only their files tell which ones an earlier try could not save.
		task.relinked_ids = ChatsLinkedToDeleted(ChatRepository::LoadLocalChatSummariesReadOnly(task.snapshot.data_root), intent.chat_ids);
		for (ChatFolder& folder : ChatFolderStore::Load(DeletionStagingRoot(task.snapshot.data_root)))
			if (std::ranges::find(task.snapshot.folders, folder.id, &ChatFolder::id) == task.snapshot.folders.end()) task.snapshot.folders.push_back(std::move(folder));
		CollectRetainedDeletionOwnership(task.snapshot, task.ownership, task.retained_native_keys, task.retained_workspace_keys, task.retained_native_owners);
		task.retained_native_keys.insert(intent.retained_native_keys.begin(), intent.retained_native_keys.end());
		task.retained_native_owners.insert(task.retained_native_owners.end(), intent.retained_native_owners.begin(), intent.retained_native_owners.end());
		ProtectSharedNativeDeletionKeys(task.snapshot, task.snapshot.chats, task.retained_native_owners, task.retained_native_keys, native_stores_by_directory);
		if (!intent.ownership_finalized) RetainUnresolvedNativeSessions(task.snapshot, task.snapshot.chats, task.retained_native_owners, task.retained_native_keys, native_stores_by_directory);
		return true;
	}
	// UAM keeps only the session and place of a finished sub-agent in memory; its file holds the rest of its record.
	for (ChatSession& chat : task.snapshot.chats.EditAll())
	{
		if (!task.archived_agent_ids.contains(chat.id)) continue;
		std::optional<ChatSession> saved = ChatRepository::LoadLocalChatSummaryReadOnly(task.snapshot.data_root, chat.id);
		if (!saved) continue;
		saved->native_session_id = chat.native_session_id;
		saved->workspace_directory = chat.workspace_directory;
		chat = std::move(*saved);
	}
	ResolveDeletionOwnership(task);
	if (!BeginDeletionTransaction(task.snapshot, task.snapshot.chats, task.folder_ids, task.retained_native_keys, task.retained_native_owners))
	{
		task.snapshot.status_line = task.deleting_chats
		    ? "Failed to create a durable chat deletion transaction."
		    : "Failed to create a durable workspace deletion transaction.";
		return false;
	}
	return true;
}

bool uam::RecordDeletionOwnership(WorkspaceDeletionTask& task)
{
	const std::filesystem::path& data_root = task.snapshot.data_root;
	ResolveDeletionOwnership(task);
	nlohmann::json encoded = {{"version", 2}, {"complete", true}, {"folderIds", task.folder_ids},
	    {"chatIds", std::vector<std::string>(task.deleted_ids.begin(), task.deleted_ids.end())}};
	EncodeDeletionOwnership(encoded, task.retained_native_keys, task.retained_native_owners, true);
	const std::filesystem::path intent_path = DeletionIntentPath(data_root);
	std::error_code backup_error;
	const std::filesystem::file_status backup_status = std::filesystem::symlink_status(uam::io::MakeBackupPath(intent_path), backup_error);
	const bool invalid_backup = backup_error && backup_error != std::errc::no_such_file_or_directory;
	if (invalid_backup || (std::filesystem::exists(backup_status) && !std::filesystem::is_regular_file(backup_status)) ||
	    !uam::io::WriteTextFileWithBackup(intent_path, encoded.dump()))
	{
		task.ownership_failed = true;
		return false;
	}
	// Imports must already find the deleted sessions when the chats leave the list.
	std::vector<std::string> added;
	std::vector<std::string> owned_again;
	std::ranges::copy_if(task.added_tombstones, std::back_inserter(owned_again), [&task](const std::string& key) { return task.retained_native_keys.contains(key); });
	task.tombstones_saved = ChatHistorySyncService().RemoveNativeImportTombstones(data_root, owned_again) &&
	    ChatHistorySyncService().AddNativeImportTombstones(data_root, task.snapshot.chats, added, task.retained_native_keys);
	std::erase_if(task.added_tombstones, [&task](const std::string& key) { return task.retained_native_keys.contains(key); });
	task.added_tombstones.insert(task.added_tombstones.end(), added.begin(), added.end());
	if (!task.folder_ids.empty()) task.prepared_folders = ChatFolderStore::PrepareSave(data_root, task.ownership.kept_folders);
	task.ownership_recorded = true;
	return true;
}

uam::DeletionCommitStep uam::AdvanceDeletionCommit(AppState& app, WorkspaceDeletionTask& task)
{
	const auto reject = [&app, &task](const char* status, std::string detail)
	{
		task.commit_rejected = true;
		RestoreDeletionTranscripts(app, task);
		(void)ChatHistorySyncService().RemoveNativeImportTombstones(app.data_root, task.added_tombstones);
		app.worktree_operation_chat_ids.insert(task.deleted_ids.begin(), task.deleted_ids.end());
		app.status_line = status;
		task.failure_detail = std::move(detail);
		PublishDeletionOutcome(app, task, false);
		return DeletionCommitStep::Rejected;
	};
	// A real protected survivor may have appeared while the worker staged selected ancestors.
	// Preserve the existing transaction and commit-rejected recovery boundary; do not reparent or save it.
	if (DeletionRewritesUnconfirmedInitialRoot(app, UnconfirmedInitialRoots(app), task.deleted_ids))
		return reject("Deletion is pending because a surviving chat's saved request is still unconfirmed.",
		    "Nothing was deleted yet: a chat that is kept is still waiting for its saved request to be confirmed.");
	if (task.ownership_failed)
		return reject("Could not save the deletion, so nothing was deleted yet.",
		    "Nothing was deleted yet: UAM could not save its deletion record at " + uam::paths::Utf8PathString(DeletionIntentPath(app.data_root)) + ".");
	// A chat or workspace that changed while a worker ran can own a session the record would let go.
	DeletionOwnershipFacts current = CaptureDeletionOwnership(app, task.deleted_ids, task.folder_ids);
	if (!task.ownership_recorded || !SameDeletionOwnership(current, task.ownership))
	{
		task.ownership = std::move(current);
		task.ownership_recorded = false;
		return DeletionCommitStep::RecordOwnership;
	}

	task.committed = true;
	const std::string selected_chat_id = ChatDomainService().SelectedChatId(app);
	const int previous_selected_chat_index = app.selected_chat_index;
	if (!task.tombstones_saved) task.commit_failures.emplace_back(kTombstonesNotSaved);
	for (const ChatSession& chat : task.snapshot.chats)
		if (CliProviderContextInUse(app, chat)) task.context_in_use_ids.insert(chat.id);
	task.relinked_saves = RemoveDeletedChats(app, task.deleted_ids, task.relinked_ids, task.released_transcripts);
	// A chat with a save under way or a queued message writes the link with its own save, which owns its queue file.
	std::erase_if(task.relinked_saves, [&app](const RelinkedChatSave& save)
	{
		if (!app.pending_chat_save_at_by_chat_id.contains(save.chat.id) && !app.pending_chat_save_tasks.contains(save.chat.id) &&
		    (save.chat.acp_queue_storage_revision.empty() || save.chat.acp_queue_storage_error)) return false;
		app.pending_chat_save_at_by_chat_id.try_emplace(save.chat.id, GetAppTimeSeconds());
		return true;
	});
	if (!task.folder_ids.empty())
	{
		app.folders = std::move(current.kept_folders);
		if (!ChatFolderStore::PublishPreparedSave(task.prepared_folders)) task.commit_failures.push_back(FolderListNotSaved(app.data_root));
	}
	task.kept_attachments = CollectStagedAttachmentReferences(app, app.chats);
	ApplyDeletedChatsToUiState(app, task.deleted_ids, selected_chat_id, previous_selected_chat_index);
	if (std::ranges::find(task.folder_ids, uam::strings::Trim(app.new_chat_folder_id)) != task.folder_ids.end())
		app.new_chat_folder_id.clear();
	app.status_line = task.deleting_chats ? "Chats deleted; cleaning up history." : "Workspaces deleted; cleaning up history.";
	return DeletionCommitStep::Committed;
}

bool uam::NeedsRelinkedTranscripts(const WorkspaceDeletionTask& task)
{
	return task.committed && std::ranges::any_of(task.relinked_saves, &RelinkedChatSave::transcript_in_memory);
}

void uam::SupplyRelinkedTranscripts(const AppState& app, WorkspaceDeletionTask& task)
{
	for (RelinkedChatSave& save : task.relinked_saves)
	{
		save.transcript_in_memory = false;
		const ChatSession* chat = ChatDomainService().FindChatById(app, save.chat.id);
		if (chat == nullptr || !chat->messages_loaded) continue;
		save.chat.messages = chat->messages;
		save.chat.messages_loaded = true;
	}
}

bool uam::PersistCommittedDeletion(WorkspaceDeletionTask& task)
{
	if (!task.committed || task.metadata_persisted) return true;
	task.released_transcripts.clear();
	std::vector<std::string>& failures = task.commit_failures;
	if (!task.folder_ids.empty()) (void)uam::io::SyncDirectories({task.snapshot.data_root});
	if (task.tombstones_saved) (void)SaveRelinkedChats(task.snapshot.data_root, task.relinked_saves, task.newer_relinked_saves, failures);
	else task.relinked_saves.clear();
	if (!task.relinked_saves.empty()) return false;
	task.metadata_persisted = true;
	// Cleanup staging can resolve a chat's workspace through its folder, which the snapshot still holds.
	if (failures.empty()) (void)StageDeletedChatContexts(task.snapshot, task.snapshot.chats, task.context_in_use_ids, task.kept_attachments, failures);
	for (ChatSession& chat : task.snapshot.chats.EditAll())
	{
		chat.messages = uam::RevisionedVector<Message>();
		chat.messages_loaded = false;
	}
	task.metadata_saved = failures.empty();
	task.failure_detail = JoinDeletionFailures(failures);
	return true;
}

void uam::CommitWorkspaceDeletion(AppState& app, WorkspaceDeletionTask& task)
{
	DeletionCommitStep step = AdvanceDeletionCommit(app, task);
	while (step == DeletionCommitStep::RecordOwnership)
	{
		(void)RecordDeletionOwnership(task);
		step = AdvanceDeletionCommit(app, task);
	}
	if (step != DeletionCommitStep::Committed) return;
	while (!PersistCommittedDeletion(task)) SupplyRelinkedTranscripts(app, task);
}

bool uam::CleanupWorkspaceDeletion(WorkspaceDeletionTask& task)
{
	if (!PersistCommittedDeletion(task)) return false;
	bool native_cleanup_failed = false;
	std::vector<std::string> failures;
	const DeletionIntent intent{{task.deleted_ids.begin(), task.deleted_ids.end()}, task.folder_ids};
	const bool completed = task.metadata_saved && CleanupDeletionTransaction(task.snapshot, intent, task.snapshot.chats, native_cleanup_failed, task.retained_native_keys, task.retained_workspace_keys, task.retained_native_owners, "user_deletion", failures, task.progress);
	if (!failures.empty()) task.failure_detail = JoinDeletionFailures(failures);
	task.snapshot.status_line = completed
	    ? (task.deleting_chats
	        ? std::to_string(task.deleted_ids.size()) + " chat(s) deleted." +
	            (native_cleanup_failed ? " Some provider-native history could not be removed." : std::string())
	        : StatusAfterFolderDelete(task.deleted_ids.size(), native_cleanup_failed))
	    : (task.deleting_chats
	        ? "Chats were deleted and hidden, but some of their files could not be removed yet."
	        : "Workspaces were deleted and hidden, but some of their files could not be removed yet.");
	return completed;
}

bool DeleteFoldersByIds(uam::AppState& app, const std::vector<std::string>& folder_ids)
{
	uam::WorkspaceDeletionTask task;
	if (!uam::PrepareWorkspaceDeletion(app, folder_ids, task)) return false;
	if (!uam::StageWorkspaceDeletion(task))
	{
		uam::RestoreDeletionTranscripts(app, task);
		app.status_line = task.snapshot.status_line;
		return false;
	}
	uam::CommitWorkspaceDeletion(app, task);
	if (task.commit_rejected) return false;
	const bool completed = uam::CleanupWorkspaceDeletion(task);
	app.status_line = task.snapshot.status_line;
	uam::PublishDeletionOutcome(app, task, completed);
	return true;
}

bool CreateFolder(uam::AppState& app, const std::string& title,
	const std::string& directory, std::string* created_folder_id,
	const std::string& execution_host_id)
{
	if (created_folder_id != nullptr)
	{
		created_folder_id->clear();
	}

	FolderInput input;
	if (!ValidateFolderInput(app, title, directory, execution_host_id, input))
	{
		return false;
	}
	if (HasOtherWorkspaceOwner(app, input))
	{
		app.status_line = "A workspace folder already exists for this directory on the selected computer.";
		return false;
	}

	ChatFolder folder;
	folder.id = AllocateUniqueFolderId(app);
	if (folder.id.empty())
	{
		app.status_line = "Failed to allocate a unique folder id.";
		return false;
	}

	ApplyFolderInput(folder, input);
	folder.collapsed = false;

	const std::string previous_new_chat_folder_id = app.new_chat_folder_id;
	app.folders.push_back(std::move(folder));
	app.new_chat_folder_id = app.folders.back().id;

	if (!ChatFolderStore::Save(app.data_root, app.folders))
	{
		app.folders.pop_back();
		app.new_chat_folder_id = previous_new_chat_folder_id;
		app.status_line = "Failed to persist the new folder.";
		return false;
	}

	if (created_folder_id != nullptr)
	{
		*created_folder_id = app.folders.back().id;
	}

	app.status_line = "Folder created.";
	return true;
}

bool RenameFolderById(uam::AppState& app, const std::string& folder_id, const std::string& title, const std::string& directory)
{
	const std::string target_folder_id = uam::strings::Trim(folder_id);
	if (target_folder_id.empty())
	{
		app.status_line = "Folder id is required.";
		return false;
	}

	const int folder_index = ChatDomainService().FindFolderIndexById(app, target_folder_id);

	if (folder_index < 0)
	{
		app.status_line = "Folder no longer exists.";
		return false;
	}

	ChatFolder& folder = app.folders[folder_index];
	FolderInput input;
	if (!ValidateFolderInput(app, title, directory,
	        uam::strings::NonEmptyOrFallback(folder.execution_host_id, "local"), input))
	{
		return false;
	}

	const ChatFolder original = folder;
	const std::string original_status_line = app.status_line;
	const bool directory_changed = FolderOwnershipKey(app, original.execution_host_id, original.directory) !=
	                               FolderOwnershipKey(app, input.execution_host_id, input.directory);
	// Existing duplicate records remain editable until an explicit consolidation is approved.
	if (directory_changed && HasOtherWorkspaceOwner(app, input, target_folder_id))
	{
		app.status_line = "A workspace folder already exists for this directory on the selected computer.";
		return false;
	}
	// Remapping either way would give the files a switch is replacing another user, or none.
	if (directory_changed && (uam::VcsFolderBeingSwitched(app, original.execution_host_id, uam::paths::PathFromUtf8(original.directory)) ||
	                          uam::VcsFolderBeingSwitched(app, input.execution_host_id, uam::paths::PathFromUtf8(input.directory))))
	{
		app.status_line = "A branch switch is running in this directory. Wait for it to finish, or cancel it, before changing the folder.";
		return false;
	}
	if (directory_changed && FolderHasRunningChat(app, target_folder_id))
	{
		app.status_line = "Cannot change a folder directory while one of its chats has a running runtime.";
		return false;
	}

	// Only chats in this folder whose recorded directory is the old root or below it change; every other chat,
	// in this folder or any other, is neither rewritten nor saved, so its save state cannot block the change.
	struct RepointedChat
	{
		std::size_t index = 0;
		ChatSession original;
	};
	std::vector<RepointedChat> repointed_chats;
	const auto restore_repointed_chats = [&app, &repointed_chats]()
	{
		for (auto entry = repointed_chats.rbegin(); entry != repointed_chats.rend(); ++entry)
		{
			app.chats[entry->index] = entry->original;
		}
	};
	const auto save_original_repointed_chats = [&app, &repointed_chats](std::size_t count)
	{
		bool all_saved = true;
		for (std::size_t position = 0; position < count && position < repointed_chats.size(); ++position)
		{
			all_saved = SaveChatHistory(app, repointed_chats[position].original) && all_saved;
		}
		return all_saved;
	};
	std::size_t chats_left_elsewhere = 0;
	std::vector<std::string> reset_chat_ids;
	std::vector<std::string> worktree_chat_titles;
	if (directory_changed)
	{
		const bool roots_nested = RepointedFolderDirectory(app, original.execution_host_id, input.directory, original.directory, input.directory).has_value() || RepointedFolderDirectory(app, original.execution_host_id, original.directory, input.directory, input.directory).has_value();
		for (std::size_t index = 0; index < app.chats.size(); ++index)
		{
			ChatSession& chat = app.chats[index];
			if (!ChatBelongsToFolder(chat, target_folder_id))
			{
				continue;
			}
			const std::string& host = original.execution_host_id;
			const auto in_new_root = [&](const std::string& recorded) { return RepointedFolderDirectory(app, host, recorded, input.directory, input.directory).has_value(); };
			// A directory already at or inside the new root stays. When one root contains the other, only the
			// old root itself follows, so a narrowed or widened folder never invents a nested path and the move reverses.
			const auto repoint = [&](const std::string& recorded, bool recorded_in_new_root) -> std::optional<std::string>
			{
				std::optional<std::string> repointed = RepointedFolderDirectory(app, host, recorded, original.directory, input.directory);
				if (!repointed.has_value() || *repointed == recorded)
					return std::nullopt;
				if (roots_nested)
					return *repointed == input.directory ? repointed : std::nullopt;
				return recorded_in_new_root ? std::nullopt : repointed;
			};
			const bool directory_in_new_root = in_new_root(chat.workspace_directory);
			const bool source_in_new_root = in_new_root(chat.workspace_source_directory);
			const std::optional<std::string> repointed_directory = repoint(chat.workspace_directory, directory_in_new_root);
			const std::optional<std::string> repointed_source_directory = repoint(chat.workspace_source_directory, source_in_new_root);
			// A worktree chat belongs to the workspace through its source directory, not its worktree path.
			const bool worktree_source = uam::paths::HasGitWorktreeSource(chat);
			const bool left_in_new_root = worktree_source ? source_in_new_root : directory_in_new_root;
			const std::string& associated_directory = worktree_source ? chat.workspace_source_directory : chat.workspace_directory;
			if (!repointed_directory.has_value() && !repointed_source_directory.has_value() && !left_in_new_root && !uam::strings::IsBlank(associated_directory))
			{
				++chats_left_elsewhere;
			}
			if (!repointed_directory.has_value() && !repointed_source_directory.has_value())
			{
				continue;
			}
			// A worktree on the host stays linked to the folder it was made from, and its saved record names that folder.
			if (original.execution_host_id != uam::execution_hosts::kLocalHostId &&
			    (uam::paths::IsGitWorktreeIsolated(chat) || uam::IsWorktreeLaunchPreparationPending(app, chat.id) ||
			     uam::HasRemoteWorktreeRecord(app.data_root, chat)))
			{
				worktree_chat_titles.push_back("\"" + uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat.title), "Untitled chat") + "\"");
				continue;
			}
			repointed_chats.push_back({index, chat});
			if (repointed_directory.has_value())
			{
				if (original.execution_host_id != uam::execution_hosts::kLocalHostId)
				{
					std::string warning;
					if (!ChatRepository::HydrateChatMessages(app.data_root, chat, &warning) ||
					    !uam::chat::BuildConversationHandoff(chat, chat.provider_handoff_context, &warning))
					{
						restore_repointed_chats();
						uam::diagnostics::Write("[workspace-move] Chat context could not be prepared: " + warning);
						app.status_line = "The workspace was kept because its chat context could not be prepared.";
						return false;
					}
					if (const char* refusal = uam::NativeResetRefusalReason(app, chat))
					{
						const std::string blocking_title = chat.title;
						restore_repointed_chats();
						std::string action = refusal;
						if (!action.empty()) action[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(action[0])));
						app.status_line = "The workspace was kept; in \"" + blocking_title + "\", " + action;
						return false;
					}
					chat.native_session_id.clear();
					chat.native_session_reset_pending = true;
					chat.provider_handoff_session_id.clear();
					if (!uam::ChatHasUncertainRemoteInput(chat)) chat.acp_queue_held = false; // Saved with the reset.
					reset_chat_ids.push_back(chat.id);
				}
				chat.workspace_directory = *repointed_directory;
			}
			if (repointed_source_directory.has_value())
			{
				chat.workspace_source_directory = *repointed_source_directory;
			}
		}
		if (!worktree_chat_titles.empty())
		{
			restore_repointed_chats();
			std::string named = worktree_chat_titles.front();
			for (std::size_t index = 1; index < worktree_chat_titles.size() && index < 3; ++index) named += ", " + worktree_chat_titles[index];
			if (worktree_chat_titles.size() > 3) named += " and " + std::to_string(worktree_chat_titles.size() - 3) + " more";
			app.status_line = "The workspace was kept because these chats have a worktree made from the current folder on the host: " + named + ". Add the new folder as another workspace for new chats, or delete these chats first.";
			return false;
		}
		// An idle terminal still belongs to the old directory's session; one that survives could relink it after the reset.
		// A refusal or failed save below keeps the folder and chats, but terminals already stopped stay closed.
		for (const std::string& chat_id : reset_chat_ids)
		{
			if (StopAndEraseCliTerminalForChat(app, chat_id, false)) continue;
			restore_repointed_chats();
			app.status_line = "The workspace was kept because a chat's CLI terminal could not be stopped.";
			return false;
		}
		for (std::size_t position = 0; position < repointed_chats.size(); ++position)
		{
			const ChatSession& chat = app.chats[repointed_chats[position].index];
			if (SaveChatHistory(app, chat))
			{
				continue;
			}
			const std::string failed_title = uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat.title), "Untitled chat");
			const bool rollback_saved = save_original_repointed_chats(position);
			restore_repointed_chats();
			app.status_line = "The workspace was kept because the chat \"" + failed_title + "\" could not be saved with the new directory" + (rollback_saved ? "." : ", and rollback also failed.");
			return false;
		}
	}
	ApplyFolderInput(folder, input);

	if (!ChatFolderStore::Save(app.data_root, app.folders))
	{
		folder = original;
		if (directory_changed)
		{
			const bool rollback_saved = save_original_repointed_chats(repointed_chats.size());
			restore_repointed_chats();
			app.status_line = StatusAfterFolderDeletePreconditionFailure("Failed to persist folder settings.", rollback_saved);
		}
		else
		{
			app.status_line = uam::strings::NonEmptyOrFallback(original_status_line, "Failed to persist folder settings.");
		}
		return false;
	}

	// Only chats reset above passed the hydrated hold check; other folder chats keep their holds and terminals.
	for (const std::string& chat_id : reset_chat_ids)
	{
		ChatSession* chat = ChatDomainService().FindChatById(app, chat_id);
		if (chat == nullptr) continue;
		app.resolved_native_sessions_by_chat_id.erase(chat_id);
		ReleaseQueueHoldAfterNativeReset(app, *chat);
	}

	app.status_line = "Folder settings saved.";
	if (chats_left_elsewhere > 0)
	{
		app.status_line += chats_left_elsewhere == 1 ? " 1 chat in this workspace uses a directory outside the old folder and was left unchanged." : " " + std::to_string(chats_left_elsewhere) + " chats in this workspace use directories outside the old folder and were left unchanged.";
	}
	return true;
}

std::string ResolveRequestedNewChatFolderId(uam::AppState& app, const std::string& requested_folder_id)
{
	ChatDomainService().EnsureNewChatFolderSelection(app);
	const std::string target_folder_id = uam::strings::Trim(requested_folder_id);

	if (target_folder_id.empty())
	{
		app.status_line = "A workspace folder is required to create a chat.";
		return "";
	}

	if (ChatDomainService().FindFolderById(app, target_folder_id) == nullptr)
	{
		app.status_line = "Selected workspace folder no longer exists.";
		return "";
	}

	app.new_chat_folder_id = target_folder_id;
	ChatDomainService().EnsureNewChatFolderSelection(app);
	return ChatDomainService().FolderForNewChat(app);
}
