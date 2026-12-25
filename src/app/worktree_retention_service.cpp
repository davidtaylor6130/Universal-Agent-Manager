#include "app/worktree_retention_service.h"

#include "app/startup_native_import_service.h"
#include "common/chat/chat_repository.h"
#include "common/paths/path_utils.h"
#include "common/paths/app_paths.h"
#include "common/paths/workspace_root.h"
#include "common/platform/platform_services.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/hash_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/shell_escape.h"
#include "common/vcs/git_command.h"
#include "common/utils/string_utils.h"

#include <deque>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <unordered_set>

namespace uam
{
	namespace
	{
		constexpr std::string_view kManagedSnapshotPrefix = "managed-repository-";

		std::string ManagedSnapshotName(const std::string& chat_id)
		{
			return std::string(kManagedSnapshotPrefix) + hashing::Hex64(hashing::Fnv1a64(chat_id));
		}

		bool IsManagedSnapshotName(const std::string& name)
		{
			// A key drops its leading zeros, so it can be shorter than 16 digits.
			return name.size() > kManagedSnapshotPrefix.size() && name.size() <= kManagedSnapshotPrefix.size() + 16 && name.starts_with(kManagedSnapshotPrefix) &&
			    name.find_first_not_of("0123456789abcdef", kManagedSnapshotPrefix.size()) == std::string::npos;
		}

		/// What the person has been told about and chose to keep, by folder key: `{ folder, activity, kept }`.
		std::filesystem::path AnswersPath(const std::filesystem::path& data_root) { return data_root / "worktrees" / "cleanup-answers.json"; }

		std::mutex& AnswersMutex()
		{
			static std::mutex mutex;
			return mutex;
		}

		nlohmann::json LoadAnswers(const std::filesystem::path& data_root)
		{
			std::string text;
			if (!io::TryReadTextFile(AnswersPath(data_root), text)) return nlohmann::json::object();
			nlohmann::json answers = nlohmann::json::parse(text, nullptr, false);
			return answers.is_object() ? answers : nlohmann::json::object();
		}

		/// Marks `question` told, or drops it when the person keeps the folder and has not used it since.
		bool StillAsks(const nlohmann::json& answers, WorktreeCleanupQuestion& question)
		{
			const auto found = answers.find(question.id);
			if (found == answers.end() || !found->is_object() || !found->contains("activity") || (*found)["activity"] != question.activity) return true;
			question.told = true;
			return !found->contains("kept") || (*found)["kept"] != true;
		}

		bool SaveAnswers(const std::filesystem::path& data_root, const std::vector<WorktreeCleanupQuestion>& questions, const bool kept)
		{
			const std::lock_guard<std::mutex> lock(AnswersMutex());
			nlohmann::json answers = LoadAnswers(data_root);
			for (auto it = answers.begin(); it != answers.end();)
			{
				const std::string folder = it->is_object() && it->contains("folder") && (*it)["folder"].is_string() ? (*it)["folder"].get<std::string>() : std::string();
				if (folder.empty() || !paths::PathExistsNoThrow(paths::PathFromUtf8(folder))) it = answers.erase(it);
				else ++it;
			}
			for (const WorktreeCleanupQuestion& question : questions)
			{
				// Being told again never undoes a decision to keep.
				WorktreeCleanupQuestion known = question;
				if (!kept && !StillAsks(answers, known)) continue;
				answers[question.id] = {{"folder", paths::Utf8PathString(question.folder)}, {"activity", question.activity}, {"kept", kept}};
			}
			return paths::CreateDirectoriesNoThrow(data_root / "worktrees") && io::AtomicWriteFile(AnswersPath(data_root), answers.dump(2) + "\n");
		}

		/// Commits that go with a saved copy because no branch holds them any more. Empty when that could not be found out.
		std::optional<std::size_t> CommitsOnlyInCopy(const SavedWorktreeChanges& saved, std::stop_token stop)
		{
			if (!paths::PathExistsNoThrow(saved.repository)) return 0;
			const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand(
			    vcs::HardenedGitShellCommandInDirectory(saved.repository, "--no-optional-locks rev-list --count " + saved.head_sha + " --not --branches --remotes"), 5000, stop);
			const std::string count = strings::Trim(result.output);
			if (!result.ok || result.exit_code != 0 || result.timed_out || result.canceled || count.empty() || count.size() > 9 || count.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
			return static_cast<std::size_t>(std::stoul(count));
		}

		std::string SavedCopyState(const SavedWorktreeChanges& saved, const std::size_t commits) { return saved.files_tree + saved.staged_tree + std::to_string(commits); }

		/// The local folder a chat works in; empty when it has none here. A side chat works in its parent's worktree without owning it.
		std::filesystem::path ChatWorkFolder(const ChatSession& chat, bool& owns)
		{
			owns = paths::IsGitWorktreeIsolated(chat) && !chat.workspace_worktree_directory.empty();
			return paths::IsControllerLocalWorkspace(chat) ? paths::PathFromUtf8(owns ? chat.workspace_worktree_directory : chat.workspace_directory) : std::filesystem::path();
		}

		std::string ActivityText(const std::filesystem::file_time_type time) { return std::to_string(static_cast<std::int64_t>(time.time_since_epoch().count())); }
	}

	WorktreeRetentionService::~WorktreeRetentionService() { Stop(); }

	void WorktreeRetentionService::Stop()
	{
		m_stop.request_stop();
		m_policyStop.request_stop();
		if (m_worker.valid())
		{
			try { (void)m_worker.get(); }
			catch (const std::exception& exception) { diagnostics::Write("[retention] Cleanup stopped with an error: " + std::string(exception.what())); }
		}
		m_candidates.clear();
	}

	bool WorktreeRetentionService::Capture(const AppState& app, Snapshot& snapshot)
	{
		if (app.data_root.empty() || !app.settings.git_enabled || !app.settings.worktree_cleanup_enabled ||
		    app.settings.worktree_retention_days < 1 || app.settings.worktree_retention_days > 3650 || !app.worktree_operation_chat_ids.empty() ||
		    (app.startup_native_import_service && app.startup_native_import_service->ImportPending())) return false;
		// An unrecovered workspace or collection load leaves the protected set incomplete; never prune from it.
		if (app.folders_load.Unrecovered() || app.resource_collections_load.Unrecovered()) return false;
		snapshot.data_root = app.data_root;
		snapshot.retention_days = app.settings.worktree_retention_days;
		std::unordered_set<std::string> chat_ids, running;
		for (const std::unique_ptr<AcpSessionState>& session : app.acp_sessions) if (session) running.insert(session->chat_id);
		for (const std::unique_ptr<CliTerminalState>& terminal : app.cli_terminals)
			if (terminal) running.insert({terminal->frontend_chat_id, terminal->attached_chat_id});
		for (const ChatSession& chat : app.chats)
		{
			chat_ids.insert(chat.id);
			if (!paths::IsControllerLocalWorkspace(chat)) continue;
			for (const std::string* path : {&chat.workspace_directory, &chat.workspace_worktree_directory, &chat.workspace_source_directory})
				if (!path->empty()) snapshot.protected_paths.push_back(paths::PathFromUtf8(*path));
			bool owns = false;
			const std::filesystem::path folder = ChatWorkFolder(chat, owns);
			if (running.contains(chat.id))
			{
				for (const std::string* path : {&chat.workspace_directory, &chat.workspace_worktree_directory})
					if (!path->empty()) snapshot.running_folders.push_back(paths::PathFromUtf8(*path));
			}
			else if (!folder.empty()) snapshot.chat_worktrees.push_back({chat.id, folder, owns});
		}
		// Archived agent transcripts are deliberately excluded from the sidebar catalogue.
		for (const AgentRun& run : app.agent_runs)
		{
			// A deleted chat took its agents' transcripts along; any that is still stored is found on disk.
			if (run.transcript_chat_id.empty() || chat_ids.contains(run.transcript_chat_id) || !chat_ids.contains(run.root_chat_id)) continue;
			if (snapshot.agent_transcript_ids.size() >= 4096) return false;
			snapshot.agent_transcript_ids.push_back(run.transcript_chat_id);
		}
		for (const ChatFolder& folder : app.folders)
		{
			if (!paths::IsControllerLocalWorkspace(folder) || folder.directory.empty()) continue;
			snapshot.protected_paths.push_back(paths::PathFromUtf8(folder.directory));
			snapshot.workspace_folders.push_back(paths::PathFromUtf8(folder.directory));
		}
		for (const std::unique_ptr<AcpSessionState>& session : app.acp_sessions)
		{
			if (!session) continue;
			// An orphaned provider may still own its cwd while shutdown is pending.
			if (!chat_ids.contains(session->chat_id)) return false;
			if (!session->provider_configuration_directory.empty()) snapshot.protected_paths.push_back(session->provider_configuration_directory);
			if (!session->active_uam_agent_adapter_directory.empty()) snapshot.protected_paths.push_back(session->active_uam_agent_adapter_directory);
		}
		for (const std::unique_ptr<CliTerminalState>& terminal : app.cli_terminals)
		{
			if (!terminal) continue;
			if (!chat_ids.contains(terminal->frontend_chat_id) && !chat_ids.contains(terminal->attached_chat_id)) return false;
			if (!terminal->codex_activity_cwd.empty()) snapshot.protected_paths.push_back(terminal->codex_activity_cwd);
		}
		if (!app.settings.markdown_store_directory.empty()) snapshot.protected_paths.push_back(paths::PathFromUtf8(app.settings.markdown_store_directory));
		for (const ResourceCollection& collection : app.resource_collections)
			for (const ResourceReference& reference : collection.references)
				if (reference.type == "file" || reference.type == "desktop-app") snapshot.protected_paths.push_back(paths::PathFromUtf8(reference.target));
		for (const std::string& id : chat_ids) snapshot.protected_snapshot_names.insert(ManagedSnapshotName(id));
		for (const std::string& id : snapshot.agent_transcript_ids) snapshot.protected_snapshot_names.insert(ManagedSnapshotName(id));
		snapshot.known_chat_ids = std::move(chat_ids);
		return true;
	}

	bool WorktreeRetentionService::ProtectStoredWorkspaces(const Snapshot& snapshot,
	    std::vector<std::filesystem::path>& protected_paths, std::unordered_set<std::string>& protected_snapshot_names, std::stop_token stop)
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		const std::filesystem::path root = AppPaths::UamChatsRootPath(snapshot.data_root);
		if (paths::IsLinkOrReparsePointNoThrow(snapshot.data_root) || paths::IsLinkOrReparsePointNoThrow(root)) return false;
		std::unordered_set<std::string> unresolved(snapshot.agent_transcript_ids.begin(), snapshot.agent_transcript_ids.end());
		std::error_code error;
		std::filesystem::directory_iterator iterator(root, error), end;
		if (error == std::errc::no_such_file_or_directory) return unresolved.empty() && !stop.stop_requested();
		std::size_t visited = 0;
		for (; !error && iterator != end; iterator.increment(error))
		{
			if (++visited > 262144 || stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) return false;
			if (iterator->path().extension() != ".json") continue;
			if (paths::IsLinkOrReparsePointNoThrow(iterator->path()) || !iterator->is_regular_file(error) || error) return false;
			const std::string id = paths::Utf8PathString(iterator->path().stem());
			protected_snapshot_names.insert(ManagedSnapshotName(id));
			if (snapshot.known_chat_ids.contains(id)) continue;
			const std::optional<ChatSession> chat = ChatRepository::LoadLocalChatSummaryReadOnly(snapshot.data_root, id);
			if (!chat) return false;
			unresolved.erase(id);
			if (!paths::IsControllerLocalWorkspace(*chat)) continue;
			for (const std::string* path : {&chat->workspace_directory, &chat->workspace_worktree_directory, &chat->workspace_source_directory})
				if (!path->empty()) protected_paths.push_back(paths::PathFromUtf8(*path));
		}
		return !error && unresolved.empty() && !stop.stop_requested() && std::chrono::steady_clock::now() < deadline;
	}

	bool WorktreeRetentionService::ProtectProcessWorkspace(const std::filesystem::path& data_root,
	    std::vector<std::filesystem::path>& protected_paths)
	{
		std::error_code error;
		const std::filesystem::path cwd = std::filesystem::current_path(error);
		if (error) return false;
		const std::filesystem::path executable = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath();
		if (executable.empty()) return false;
		for (const std::filesystem::path& path : {cwd, executable})
			if (paths::IsSameOrInsideRoot(data_root / "worktrees", path)) protected_paths.push_back(path);
		return true;
	}

	std::vector<std::filesystem::path> WorktreeRetentionService::OtherProtectedPaths(const Snapshot& snapshot,
	    const std::vector<std::filesystem::path>& protected_paths, const std::filesystem::path& folder)
	{
		std::vector<std::filesystem::path> others = snapshot.running_folders;
		const std::string key = WorktreeFolderKey(folder);
		for (const std::filesystem::path& path : protected_paths) if (WorktreeFolderKey(path) != key) others.push_back(path);
		others.insert(others.end(), snapshot.workspace_folders.begin(), snapshot.workspace_folders.end());
		return others;
	}

	std::size_t WorktreeRetentionService::PrunePortPatches(const Snapshot& snapshot, std::stop_token stop)
	{
		// A patch is written for every port; after a failed apply its path is shown so it can be applied by hand within the retention period.
		const std::filesystem::path patches = snapshot.data_root / "worktrees" / "patches";
		if (paths::IsLinkOrReparsePointNoThrow(snapshot.data_root / "worktrees") || paths::IsLinkOrReparsePointNoThrow(patches)) return 0;
		const std::filesystem::file_time_type cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * snapshot.retention_days);
		std::size_t removed = 0, visited = 0;
		std::error_code error;
		for (std::filesystem::directory_iterator it(patches, error), end; !error && it != end && ++visited <= 4096 && !stop.stop_requested(); it.increment(error))
		{
			std::error_code entry_error;
			if (it->path().extension() != ".patch" || !std::filesystem::is_regular_file(it->symlink_status(entry_error)) || entry_error) continue;
			const std::filesystem::file_time_type modified = std::filesystem::last_write_time(it->path(), entry_error);
			if (entry_error || modified >= cutoff) continue;
			if (std::filesystem::remove(it->path(), entry_error)) ++removed;
		}
		return removed;
	}

	WorktreeRetentionService::Result WorktreeRetentionService::Discover(const Snapshot& snapshot, std::stop_token stop)
	{
		Result result;
		// Looking through large folders takes a while; this runs a few times a day and keeps nobody waiting.
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
		std::size_t visited = 0;
		std::vector<std::filesystem::path> protected_paths = snapshot.protected_paths;
		std::unordered_set<std::string> protected_snapshot_names = snapshot.protected_snapshot_names;
		if (!ProtectProcessWorkspace(snapshot.data_root, protected_paths) || !ProtectStoredWorkspaces(snapshot, protected_paths, protected_snapshot_names, stop)) return result;
		if (const std::size_t patches = PrunePortPatches(snapshot, stop); patches > 0)
			diagnostics::Write("[retention] Removed " + std::to_string(patches) + " port patch file(s) older than the retention period.");
		const GitWorktreeService worktrees;
		const nlohmann::json answers = LoadAnswers(snapshot.data_root);
		std::unordered_map<std::string, std::string> chat_by_folder;
		std::unordered_map<std::string, std::vector<std::string>> chats_by_folder;
		for (const ChatWorktree& chat : snapshot.chat_worktrees)
		{
			const std::string folder_key = WorktreeFolderKey(chat.folder);
			if (chat.owns) chat_by_folder.emplace(folder_key, chat.chat_id);
			chats_by_folder[folder_key].push_back(chat.chat_id);
		}
		const std::filesystem::path storage = snapshot.data_root / "worktrees";
		if (paths::IsLinkOrReparsePointNoThrow(storage) || paths::IsLinkOrReparsePointNoThrow(snapshot.data_root)) return result;
		std::error_code error;
		for (std::filesystem::directory_iterator bucket_iterator(storage, error), end; !error && bucket_iterator != end; bucket_iterator.increment(error))
		{
			if (++visited >= 4096 || stop.stop_requested() || std::chrono::steady_clock::now() >= deadline || result.candidates.size() >= 32) break;
			const std::filesystem::path bucket = bucket_iterator->path();
			const std::string key = paths::Utf8PathString(bucket.filename());
			if (key.empty() || key.size() > 16 || key.find_first_not_of("0123456789abcdef") != std::string::npos ||
			    paths::IsLinkOrReparsePointNoThrow(bucket) || !paths::IsDirectoryNoThrow(bucket)) continue;
			std::deque<std::pair<std::filesystem::path, int>> directories{{bucket, 0}};
			while (!directories.empty() && visited < 4096 && result.candidates.size() < 32 && !stop.stop_requested() && std::chrono::steady_clock::now() < deadline)
			{
				const std::pair<std::filesystem::path, int> directory = std::move(directories.front());
				directories.pop_front();
				std::error_code list_error;
				for (std::filesystem::directory_iterator iterator(directory.first, list_error), directory_end; !list_error && iterator != directory_end; iterator.increment(list_error))
				{
					if (++visited >= 4096 || stop.stop_requested() || std::chrono::steady_clock::now() >= deadline || result.candidates.size() >= 32) break;
					const std::filesystem::path path = iterator->path();
					if (paths::IsLinkOrReparsePointNoThrow(path) || !paths::IsDirectoryNoThrow(path)) continue;
					const std::string name = paths::Utf8PathString(path.filename());
					if (directory.second == 0 && name.starts_with(kManagedSnapshotTombstonePrefix))
					{
						// A snapshot whose deletion was interrupted; nothing uses it once renamed.
						(void)paths::RemoveTreeWithoutFollowingLinksNoThrow(path);
						continue;
					}
					if (directory.second == 0 && ReturnCheckedWorktree(path)) continue;
					if (directory.second == 0 && IsWorktreeTombstoneName(name))
					{
						(void)FinishWorktreeTombstone(path, stop);
						continue;
					}
					if (directory.second == 0 && IsManagedSnapshotName(name))
					{
						// A plain-folder snapshot of a chat that no longer exists, once its last linked worktree is gone.
						GitWorktreeRetentionCandidate candidate;
						if (!protected_snapshot_names.contains(name) &&
						    worktrees.InspectManagedSnapshotRetentionCandidate(snapshot.data_root, path, protected_paths, candidate, stop, snapshot.retention_days))
							result.candidates.push_back({path, std::move(candidate), true});
						continue;
					}
					if (!paths::PathExistsNoThrow(path / ".git"))
					{
						if (directory.second < 2) directories.emplace_back(path, directory.second + 1);
						continue;
					}
					const std::filesystem::file_status marker = std::filesystem::symlink_status(path / ".git", list_error);
					if (list_error || !std::filesystem::is_regular_file(marker)) { list_error.clear(); continue; }
					const std::filesystem::file_time_type modified = std::filesystem::last_write_time(path / ".git", list_error);
					if (list_error || modified >= std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * snapshot.retention_days)) { list_error.clear(); continue; }
					// Recover the original source even after its last sidebar folder was deleted. NUL records preserve quoted/Unicode paths.
					const ProcessExecutionResult registration = PlatformServicesFactory::Instance().process_service.ExecuteCommandForParsing(
					    vcs::HardenedGitShellCommandInDirectory(path, "--no-optional-locks worktree list --porcelain -z"), 2000, stop);
					if (!registration.ok || registration.exit_code != 0 || registration.timed_out || registration.canceled || registration.output_truncated) continue;
					std::size_t offset = 0;
					while (offset < registration.output.size())
					{
						const std::size_t record_end = registration.output.find('\0', offset);
						if (record_end == std::string::npos) break;
						const std::string_view record(registration.output.data() + offset, record_end - offset);
						offset = record_end + 1;
						if (!record.starts_with("worktree ")) continue;
						const std::filesystem::path source = paths::PathFromUtf8(std::string(record.substr(9)));
						// A plain-folder snapshot's repository lives in this bucket; its worktrees follow the same rules.
						const std::string source_name = paths::Utf8PathString(source.filename());
						const bool managed_source = IsManagedSnapshotName(source_name) && paths::Utf8PathString(source.parent_path().filename()) == key;
						const auto chat = chat_by_folder.find(WorktreeFolderKey(path));
						const bool owned = chat != chat_by_folder.end();
						if ((managed_source ? protected_snapshot_names.contains(source_name) && !owned : hashing::Hex64(hashing::Fnv1a64(paths::NormalizedPortablePathString(source))) != key) ||
						    paths::IsSameOrInsideRoot(path, source)) continue;
						GitWorktreeRetentionCandidate candidate;
						GitWorktreeUnsavedWork work;
						if (!worktrees.InspectRetentionCandidate(snapshot.data_root, source, path, owned ? OtherProtectedPaths(snapshot, protected_paths, path) : protected_paths,
						        candidate, stop, snapshot.retention_days, &work)) break;
						if (!work.Any())
						{
							if (!owned) result.candidates.push_back({source, std::move(candidate)});
							break;
						}
						std::filesystem::file_time_type activity = candidate.activity_at;
						if (owned)
						{
							// A conversation that changed no file still used its worktree.
							for (const std::string& user : chats_by_folder[chat->first])
							{
								std::error_code time_error;
								const std::filesystem::file_time_type saved = std::filesystem::last_write_time(AppPaths::UamChatFilePath(snapshot.data_root, user), time_error);
								if (!time_error) activity = std::max(activity, saved);
							}
							if (activity >= std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * snapshot.retention_days)) break;
						}
						// Only ignored files: left alone without a question.
						if (work.changed_count == 0 && work.commits == 0) break;
						WorktreeCleanupQuestion question;
						question.id = WorktreeFolderKey(path);
						question.state = work.state;
						question.activity = ActivityText(activity);
						question.folder = candidate.directory;
						question.source = source;
						question.branch_name = candidate.branch_name;
						question.chat_id = owned ? chat->second : std::string();
						question.changed = std::move(work.changed);
						question.changed_count = work.changed_count;
						question.ignored = std::move(work.ignored);
						question.ignored_count = work.ignored_count;
						question.commits = work.commits;
						question.snapshot = managed_source;
						question.submodules = work.submodules;
						question.shared = owned && chats_by_folder[chat->first].size() > 1;
						if (StillAsks(answers, question)) result.questions.push_back(std::move(question));
						break;
					}
				}
			}
		}
		// Files saved from a worktree stay while any chat can put them back. After that they are asked about like the worktree they came from.
		RemoveAbandonedSavedWorktreeWork(snapshot.data_root, stop);
		std::unordered_set<std::string> used;
		for (const std::filesystem::path& path : protected_paths) used.insert(WorktreeFolderKey(path));
		for (const SavedWorktreeChanges& saved : ListSavedWorktreeChanges(snapshot.data_root))
		{
			std::error_code time_error;
			const std::filesystem::file_time_type saved_at = std::filesystem::last_write_time(saved.folder / "copy.json", time_error);
			if (used.contains(saved.id) || time_error || saved_at >= std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * snapshot.retention_days)) continue;
			const std::optional<std::size_t> commits = CommitsOnlyInCopy(saved, stop);
			if (!commits) continue;
			WorktreeCleanupQuestion question;
			question.id = "saved-" + saved.id;
			question.state = SavedCopyState(saved, *commits);
			question.commits = *commits;
			question.changed = saved.files;
			question.activity = ActivityText(saved_at);
			question.folder = saved.folder;
			question.source = saved.repository;
			question.branch_name = saved.branch_name;
			question.changed_count = saved.file_count;
			question.saved_copy = true;
			if (StillAsks(answers, question)) result.questions.push_back(std::move(question));
		}
		std::ranges::sort(result.questions, {}, &WorktreeCleanupQuestion::folder);
		result.discovered = visited < 4096 && result.candidates.size() < 32 && std::chrono::steady_clock::now() < deadline;
		return result;
	}

	bool WorktreeRetentionService::RefreshQuestionChats(AppState& app)
	{
		if (std::ranges::all_of(app.worktree_cleanup_questions, &WorktreeCleanupQuestion::saved_copy)) return false;
		struct Users
		{
			std::string owner;
			std::size_t count = 0;
		};
		std::unordered_map<std::string, Users> users_by_folder;
		std::map<std::filesystem::path, std::string> keys;
		for (const ChatSession& chat : app.chats)
		{
			bool owns = false;
			const std::filesystem::path folder = ChatWorkFolder(chat, owns);
			// Every worktree asked about is in UAM's own folder. Resolving others could wait for a drive that is offline.
			if (folder.empty() || paths::Utf8PathString(folder).find("worktrees") == std::string::npos) continue;
			std::string& key = keys[folder];
			if (key.empty()) key = WorktreeFolderKey(folder);
			Users& users = users_by_folder[key];
			++users.count;
			if (owns && users.owner.empty()) users.owner = chat.id;
		}
		std::vector<WorktreeCleanupQuestion> questions = app.worktree_cleanup_questions;
		std::erase_if(questions, [&](WorktreeCleanupQuestion& question)
		{
			if (question.saved_copy) return false;
			const Users& users = users_by_folder[question.id];
			question.chat_id = users.owner;
			question.shared = users.count > 1;
			// Only a chat that does not own the folder is left in it, so there is nobody to ask, as in a scan.
			return users.owner.empty() && users.count != 0;
		});
		if (questions == app.worktree_cleanup_questions) return false;
		app.worktree_cleanup_questions = std::move(questions);
		return true;
	}

	bool WorktreeRetentionService::RefreshSavedWorktrees(AppState& app)
	{
		std::vector<SavedWorktreeSummary> saved;
		for (SavedWorktreeChanges& copy : ListSavedWorktreeChanges(app.data_root))
			if (!paths::PathExistsNoThrow(copy.worktree / ".git")) saved.push_back({copy.id, std::move(copy.folder), std::move(copy.saved_at), copy.file_count, {}});
		if (!saved.empty())
			for (const ChatSession& chat : app.chats)
			{
				if (!paths::IsControllerLocalWorkspace(chat)) continue;
				const std::string key = WorktreeFolderKey(paths::PathFromUtf8(paths::IsGitWorktreeIsolated(chat) ? chat.workspace_worktree_directory : chat.workspace_directory));
				for (SavedWorktreeSummary& copy : saved) if (copy.id == key) copy.chat_ids.push_back(chat.id);
			}
		if (saved == app.saved_worktrees) return false;
		app.saved_worktrees = std::move(saved);
		return true;
	}

	std::shared_ptr<WorktreeRetentionService::AnswerTask> WorktreeRetentionService::Begin(AppState& app, const WorktreeCleanupAnswer answer,
	    const std::string& id, const std::string& state, std::string& error)
	{
		const std::shared_ptr<AnswerTask> task = std::make_shared<AnswerTask>();
		task->answer = answer;
		// The chats may have changed since the question was made or last shown.
		if (answer == WorktreeCleanupAnswer::Remove || answer == WorktreeCleanupAnswer::SaveChanges) (void)RefreshQuestionChats(app);
		for (const WorktreeCleanupQuestion& question : app.worktree_cleanup_questions)
			if ((answer == WorktreeCleanupAnswer::Told && id.empty()) || (question.id == id && question.state == state)) task->questions.push_back(question);
		if (task->questions.empty()) { error = "This worktree changed since you were asked. It was kept."; return {}; }
		const std::shared_ptr<Snapshot> snapshot = std::make_shared<Snapshot>();
		snapshot->data_root = app.data_root;
		task->snapshot = snapshot;
		if (answer == WorktreeCleanupAnswer::Told || answer == WorktreeCleanupAnswer::Keep) return task;
		const WorktreeCleanupQuestion& question = task->questions.front();
		constexpr const char* busy = "UAM is busy with another worktree. Try again shortly.";
		if (question.ignored_count > question.ignored.size())
		{
			error = "This worktree holds too many ignored files to name them all here. Remove it yourself if none of them matter.";
			return {};
		}
		if (question.submodules)
		{
			error = "The whole worktree was kept. It holds submodules, which UAM cannot check completely. Remove it yourself if nothing in them matters.";
			return {};
		}
		if (!Capture(app, *snapshot)) { error = busy; return {}; }
		if (question.saved_copy)
		{
			if (answer != WorktreeCleanupAnswer::Remove) { error = "These files are already saved."; return {}; }
		}
		else if (question.chat_id.empty() && answer == WorktreeCleanupAnswer::SaveChanges)
		{
			error = "No chat uses this worktree, so there is nowhere to put its files back from.";
			return {};
		}
		else if (!question.chat_id.empty())
		{
			for (const ChatWorktree& chat : snapshot->chat_worktrees) if (WorktreeFolderKey(chat.folder) == question.id) task->chat_ids.push_back(chat.chat_id);
			if (std::ranges::find(task->chat_ids, question.chat_id) == task->chat_ids.end()) { error = "The chat is using this worktree, so it was kept."; return {}; }
			if (std::ranges::any_of(task->chat_ids, [&](const std::string& chat) { return app.pending_chat_save_at_by_chat_id.contains(chat) || app.pending_chat_save_tasks.contains(chat); })) { error = busy; return {}; }
			if (std::ranges::any_of(snapshot->running_folders, [&](const std::filesystem::path& folder) { return WorktreeFolderKey(folder) == question.id; })) { error = "A chat is using this worktree, so it was kept."; return {}; }
			if (answer == WorktreeCleanupAnswer::Remove && task->chat_ids.size() > 1) { error = "More than one chat uses this worktree. Delete the other chats first."; return {}; }
			if (answer == WorktreeCleanupAnswer::Remove) { task->discard_chat_id = question.chat_id; return task; }
		}
		task->lease = app.worktree_retention_gate.TryAcquireCleanup();
		if (!task->lease) { error = busy; return {}; }
		return task;
	}

	std::shared_ptr<WorktreeRetentionService::AnswerTask> WorktreeRetentionService::BeginRestore(AppState& app, const ChatSession& chat, std::string& error)
	{
		const std::shared_ptr<AnswerTask> task = std::make_shared<AnswerTask>();
		task->answer = WorktreeCleanupAnswer::Restore;
		task->saved = SavedChangesInPlaceOfWorktree(app.data_root, chat);
		if (!task->saved) { error = "This chat has no saved worktree to restore."; return {}; }
		task->lease = app.worktree_retention_gate.TryAcquireMutation();
		if (!task->lease) { error = "UAM is busy with another worktree. Try again shortly."; return {}; }
		const std::shared_ptr<Snapshot> snapshot = std::make_shared<Snapshot>();
		snapshot->data_root = app.data_root;
		task->snapshot = snapshot;
		for (const ChatSession& other : app.chats)
			if (paths::IsControllerLocalWorkspace(other) &&
			    WorktreeFolderKey(paths::PathFromUtf8(paths::IsGitWorktreeIsolated(other) ? other.workspace_worktree_directory : other.workspace_directory)) == task->saved->id) task->chat_ids.push_back(other.id);
		if (std::ranges::any_of(task->chat_ids, [&](const std::string& id) { return app.worktree_operation_chat_ids.contains(id); })) { error = "Wait for the chat's workspace operation to finish."; return {}; }
		return task;
	}

	bool WorktreeRetentionService::StillAsShown(const AnswerTask& task)
	{
		const WorktreeCleanupQuestion& question = task.questions.front();
		GitWorktreeRetentionCandidate candidate;
		GitWorktreeUnsavedWork work;
		return GitWorktreeService().InspectRetentionCandidate(task.snapshot->data_root, question.source, question.folder,
		    OtherProtectedPaths(*task.snapshot, task.snapshot->protected_paths, question.folder), candidate, {}, task.snapshot->retention_days, &work) && work.state == question.state;
	}

	bool WorktreeRetentionService::Run(AnswerTask& task, std::string& error, const GitWorktreeService& worktrees, std::stop_token stop)
	{
		const std::shared_ptr<WorkspaceLeaseGate::Lease> lease = std::move(task.lease);
		const std::filesystem::path& data_root = task.snapshot->data_root;
		if (task.answer == WorktreeCleanupAnswer::Told || task.answer == WorktreeCleanupAnswer::Keep)
		{
			if (SaveAnswers(data_root, task.questions, task.answer == WorktreeCleanupAnswer::Keep)) return true;
			error = "Your answer could not be saved. The worktree stays.";
			return false;
		}
		if (task.answer == WorktreeCleanupAnswer::Restore)
		{
			const bool restored = worktrees.RestoreSavedWorktree(data_root, *task.saved, error, stop);
			diagnostics::Write(std::string("[retention] ") + (restored ? "Restored " : "Could not restore ") + paths::Utf8PathString(task.saved->worktree) + (restored ? "." : ": " + error));
			return restored;
		}
		const WorktreeCleanupQuestion& question = task.questions.front();
		error = "This worktree changed since you were asked, or could not be checked. It was kept.";
		// Chats stored but not listed count too, and may have started using the folder since the question was made.
		std::vector<std::filesystem::path> protected_paths = task.snapshot->protected_paths;
		std::unordered_set<std::string> protected_snapshot_names = task.snapshot->protected_snapshot_names;
		if (!ProtectProcessWorkspace(data_root, protected_paths) || !ProtectStoredWorkspaces(*task.snapshot, protected_paths, protected_snapshot_names, stop)) return false;
		if (question.saved_copy)
		{
			for (const SavedWorktreeChanges& saved : ListSavedWorktreeChanges(data_root))
			{
				const std::optional<std::size_t> commits = saved.folder == question.folder ? CommitsOnlyInCopy(saved, stop) : std::nullopt;
				if (!commits || SavedCopyState(saved, *commits) != question.state ||
				    std::ranges::any_of(protected_paths, [&](const std::filesystem::path& path) { return WorktreeFolderKey(path) == saved.id; })) continue;
				if (!RemoveSavedWorktreeChanges(saved)) { error = "The saved files could not be deleted."; return false; }
				error.clear();
				return true;
			}
			return false;
		}
		if (!question.chat_id.empty()) protected_paths = OtherProtectedPaths(*task.snapshot, protected_paths, question.folder);
		GitWorktreeRetentionCandidate candidate;
		GitWorktreeUnsavedWork work;
		if (!worktrees.InspectRetentionCandidate(data_root, question.source, question.folder, protected_paths, candidate, stop, task.snapshot->retention_days, &work) || work.state != question.state) return false;
		std::filesystem::path tombstone;
		const bool removed = task.answer == WorktreeCleanupAnswer::SaveChanges
		    ? worktrees.SaveChangesAndRemoveWorktree(data_root, question.source, candidate, protected_paths, *lease, task.snapshot->retention_days, question.state, tombstone, error, stop)
		    : worktrees.RemoveRetentionCandidate(data_root, question.source, candidate, protected_paths, *lease, stop, task.snapshot->retention_days, &tombstone, question.state);
		diagnostics::Write(std::string("[retention] ") + (removed ? task.answer == WorktreeCleanupAnswer::SaveChanges ? "Saved the changed files of and removed " : "Removed as answered " : "Kept ") +
		    paths::Utf8PathString(question.folder) + (removed ? "; branch " + question.branch_name + " remains." : ": " + error));
		if (removed) { error.clear(); task.tombstone = tombstone; }
		return removed;
	}

	void WorktreeRetentionService::Finish(AppState& app, const AnswerTask& task, const bool done)
	{
		if (done)
		{
			++app.worktree_cleanup_answers;
			for (const WorktreeCleanupQuestion& answered : task.questions)
				if (task.answer == WorktreeCleanupAnswer::Told)
				{
					for (WorktreeCleanupQuestion& question : app.worktree_cleanup_questions) if (question.id == answered.id && question.activity == answered.activity) question.told = true;
				}
				else std::erase_if(app.worktree_cleanup_questions, [&](const WorktreeCleanupQuestion& question) { return question.id == answered.id; });
		}
		(void)RefreshSavedWorktrees(app);
	}

	bool WorktreeRetentionService::Poll(AppState& app, std::chrono::steady_clock::time_point now)
	{
		if (m_stop.stop_requested()) return false;
		bool changed = false;
		if (m_policyRoot != app.data_root || m_policyDays != app.settings.worktree_retention_days ||
		    m_policyEnabled != app.settings.worktree_cleanup_enabled || m_policyGitEnabled != app.settings.git_enabled)
		{
			m_policyStop.request_stop();
			m_candidates.clear();
			if (m_policyRoot != app.data_root) ReturnCheckedWorktrees(app.data_root);
			m_policyRoot = app.data_root;
			m_policyDays = app.settings.worktree_retention_days;
			m_policyEnabled = app.settings.worktree_cleanup_enabled;
			m_policyGitEnabled = app.settings.git_enabled;
			++m_policyRevision;
			// Changing the age or switching cleanup off takes the questions back; the next scan asks again where it still applies.
			changed = !app.worktree_cleanup_questions.empty();
			app.worktree_cleanup_questions.clear();
			changed = RefreshSavedWorktrees(app) || changed;
			if (m_policyRevision > 1) m_nextScan = now;
			m_nextCapture = {};
		}
		if (app.chats.size() < m_chatCount) changed = RefreshQuestionChats(app) || changed;
		m_chatCount = app.chats.size();
		if (m_worker.valid())
		{
			if (m_worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return changed;
			try
			{
				Result result = m_worker.get();
				if (!m_removing && m_workerRevision == m_policyRevision)
				{
					m_candidates = std::move(result.candidates);
					if (m_workerAnswers != app.worktree_cleanup_answers) m_nextScan = now;
					else if (!result.discovered)
					{
						// Only part was looked at: what was asked about elsewhere stays.
						for (WorktreeCleanupQuestion& question : app.worktree_cleanup_questions)
							if (paths::PathExistsNoThrow(question.folder) && std::ranges::none_of(result.questions, [&](const WorktreeCleanupQuestion& found) { return found.id == question.id; })) result.questions.push_back(question);
						std::ranges::sort(result.questions, {}, &WorktreeCleanupQuestion::folder);
					}
					if (m_workerAnswers == app.worktree_cleanup_answers && result.questions != app.worktree_cleanup_questions)
					{
						app.worktree_cleanup_questions = std::move(result.questions);
						changed = true;
					}
					// A chat may have been deleted while the scan ran.
					changed = RefreshQuestionChats(app) || changed;
					changed = RefreshSavedWorktrees(app) || changed;
				}
			}
			catch (const std::exception& exception) { diagnostics::Write("[retention] Cleanup failed: " + std::string(exception.what())); }
			m_removing = false;
		}
		if (!app.settings.git_enabled || !app.settings.worktree_cleanup_enabled) return changed;
		Snapshot snapshot;
		if (m_candidates.empty() && now < m_nextScan) return changed;
		const std::array<std::size_t, 5> capture_shape{app.chats.size(), app.acp_sessions.size(), app.cli_terminals.size(),
		    app.agent_runs.size(), app.worktree_operation_chat_ids.size()};
		if (now < m_nextCapture && capture_shape == m_refusedCaptureShape) return changed;
		std::shared_ptr<WorkspaceLeaseGate::Lease> lease;
		if (!m_candidates.empty())
		{
			lease = app.worktree_retention_gate.TryAcquireCleanup();
			if (!lease) return changed;
		}
		if (!Capture(app, snapshot))
		{
			m_nextCapture = now + std::chrono::seconds(30);
			m_refusedCaptureShape = capture_shape;
			return changed;
		}
		try
		{
			m_policyStop = std::stop_source();
			m_workerRevision = m_policyRevision;
			if (m_candidates.empty())
			{
				m_nextScan = now + std::chrono::hours(6);
				m_workerAnswers = app.worktree_cleanup_answers;
				m_worker = std::async(std::launch::async, [snapshot = std::move(snapshot), stop = m_policyStop.get_token()]() { return Discover(snapshot, stop); });
			}
			else
			{
				Candidate candidate = std::move(m_candidates.back());
				m_candidates.pop_back();
				m_removing = true;
				m_worker = std::async(std::launch::async, [snapshot = std::move(snapshot), candidate = std::move(candidate), lease = std::move(lease), stop = m_policyStop.get_token()]() mutable
				{
					std::shared_ptr<WorkspaceLeaseGate::Lease> active = std::move(lease);
					Result result;
					std::filesystem::path tombstone;
					std::unordered_set<std::string> protected_snapshot_names = snapshot.protected_snapshot_names;
					if (ProtectProcessWorkspace(snapshot.data_root, snapshot.protected_paths) && ProtectStoredWorkspaces(snapshot, snapshot.protected_paths, protected_snapshot_names, stop))
					{
						// A snapshot (or a snapshot's worktree) whose chat reappeared since discovery is kept.
						const std::filesystem::path& snapshot_path = candidate.managed_snapshot ? candidate.worktree.directory : candidate.source;
						const std::string snapshot_name = paths::Utf8PathString(snapshot_path.filename());
						if (IsManagedSnapshotName(snapshot_name) && protected_snapshot_names.contains(snapshot_name))
							result.removed = false;
						else if (!candidate.managed_snapshot)
							result.removed = GitWorktreeService().RemoveRetentionCandidate(snapshot.data_root, candidate.source, candidate.worktree, snapshot.protected_paths, *active, stop, snapshot.retention_days, &tombstone);
						else
							result.removed = GitWorktreeService().RemoveManagedSnapshotRetentionCandidate(snapshot.data_root, candidate.worktree, snapshot.protected_paths, *active, stop, snapshot.retention_days);
					}
					// Once moved aside, the files are nobody's workspace, so deleting them must not keep chats waiting.
					active.reset();
					if (!tombstone.empty()) (void)FinishWorktreeTombstone(tombstone, stop);
					if (candidate.managed_snapshot)
						diagnostics::Write(std::string("[retention] ") + (result.removed ? "Removed plain-folder snapshot " : "Preserved plain-folder snapshot ") +
						    paths::Utf8PathString(candidate.worktree.directory) + (result.removed ? "." : " after validation or removal failed."));
					else
						diagnostics::Write(std::string("[retention] ") + (result.removed ? "Removed " : "Preserved ") +
						    paths::Utf8PathString(candidate.worktree.directory) + "; branch " + candidate.worktree.branch_name +
						    (result.removed ? " remains." : " remains after validation or removal failed."));
					return result;
				});
			}
		}
		catch (const std::exception& exception)
		{
			m_removing = false;
			diagnostics::Write("[retention] Cleanup could not start: " + std::string(exception.what()));
		}
		return changed;
	}
}
