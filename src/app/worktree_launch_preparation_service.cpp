#include "app/worktree_launch_preparation_service.h"
#include "common/platform/background_thread_priority.h"

#include "app/agent_run_ledger.h"
#include "app/chat_domain_service.h"
#include "app/svn_history.h"
#include "app/managed_subagent_control_service.h"
#include "app/vcs_commit_service.h"
#include "app/vcs_provider.h"
#include "common/chat/chat_repository.h"
#include "common/config/vcs_workspace_choices.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/hash_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/time_utils.h"
#include "common/utils/shell_escape.h"
#include "common/utils/string_utils.h"
#include "remote/runner_client.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <iterator>
#include <thread>
#include <sstream>

namespace uam
{
	namespace
	{
		// ponytail: one bound for the whole remote worker; every helper request is already bounded, this stops their sum.
		constexpr std::chrono::minutes kRemotePreparationDeadline{5};

		/// What a local chat's workspace is prepared from: `git`, `svn`, `svn-git` or, with one system and no mirror, empty.
		std::string LaunchFollows(const AppSettings& settings, const std::filesystem::path& source)
		{
			const vcs_choice::Follow follow = vcs_choice::Decide(settings, source).follow;
			return std::string(follow == vcs_choice::Follow::NoConflict && vcs_choice::UsesSvnThroughGit(settings, source) ? vcs_choice::kSvnThroughGit : vcs_choice::FollowId(follow));
		}

		bool PhysicalWorkspaceFieldsMatch(const ChatSession& a, const ChatSession& b)
		{
			return a.workspace_isolation_kind == b.workspace_isolation_kind && a.workspace_source_directory == b.workspace_source_directory &&
			    a.workspace_worktree_directory == b.workspace_worktree_directory && a.workspace_branch_name == b.workspace_branch_name &&
			    a.workspace_base_ref == b.workspace_base_ref;
		}

		bool WorkspaceFieldsMatch(const ChatSession& a, const ChatSession& b)
		{
			return PhysicalWorkspaceFieldsMatch(a, b) && a.git_base_branch_override == b.git_base_branch_override && a.svn_update_pending == b.svn_update_pending;
		}

		void CaptureFollows(const AppSettings& settings, WorktreeLaunchPreparationTask& task)
		{
			task.vcs_workspace_choices = settings.vcs_workspace_choices;
			task.svn_git_mirror_workspaces = settings.svn_git_mirror_workspaces;
			task.follows = LaunchFollows(settings, paths::PathFromUtf8(task.resolved_source));
		}

		/// Asked on every poll, so the folders are read again only after a remembered choice changed.
		bool FollowsChanged(const AppSettings& settings, const WorktreeLaunchPreparationTask& task)
		{
			return (settings.vcs_workspace_choices != task.vcs_workspace_choices || settings.svn_git_mirror_workspaces != task.svn_git_mirror_workspaces) &&
			    LaunchFollows(settings, paths::PathFromUtf8(task.resolved_source)) != task.follows;
		}

		bool Owns(const AppState& app, const ChatSession& chat, const WorktreeLaunchPreparationTask& task)
		{
			if (task.remote_host)
			{
				const ExecutionHost* host = execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id);
				if (!host || !execution_hosts::SameConnection(*host, *task.remote_host) || !remote::CanAttemptRunnerConnection(*host)) return false;
			}
			if (app.data_root != task.data_root || chat.id != task.original.id || chat.created_at != task.original.created_at ||
			    chat.metadata_incarnation != task.original.metadata_incarnation ||
			    chat.provider_id != task.original.provider_id || chat.execution_host_id != task.original.execution_host_id ||
			    chat.native_session_id != task.original.native_session_id || chat.routing_mode != task.original.routing_mode || chat.imported_read_only != task.original.imported_read_only ||
			    chat.agent_run_id != task.original.agent_run_id || chat.goal_owner_chat_id != task.original.goal_owner_chat_id ||
			    chat.temporary_parent_chat_id != task.original.temporary_parent_chat_id ||
			    chat.workspace_directory != task.original.workspace_directory || chat.folder_id != task.original.folder_id) return false;
			if ((!task.remote_host && (app.settings.git_snapshot_svn != task.snapshot_svn || app.settings.git_snapshot_plain_folders != task.snapshot_plain_folders ||
			        FollowsChanged(app.settings, task))) ||
			    app.settings.git_enabled != task.git_enabled || app.settings.git_auto_worktree != task.automatic_worktree ||
			    app.settings.git_default_base_branch != task.base_branch || app.settings.git_pull_before_chat != task.pull_before_chat ||
			    app.settings.svn_enabled != task.svn_enabled || app.settings.svn_update_before_chat != task.svn_update_before_chat) return false;
			if (task.merged)
			{
				if (!task.prepared || !WorkspaceFieldsMatch(chat, task.prepared->metadata)) return false;
				if (task.remote_host)
				{
					ChatSession source = CaptureVcsChatContext(chat);
					source.workspace_isolation_kind.clear();
					source.workspace_worktree_directory.clear();
					if (!execution_hosts::RemotePathsMatch(task.remote_host->platform,
					        paths::Utf8PathString(paths::ResolveWorkspaceRootPath(app, source)), task.prepared->metadata.workspace_directory)) return false;
				}
				return true;
			}
			return WorkspaceFieldsMatch(chat, task.original) && (task.update_only || (app.settings.git_enabled && (app.settings.git_auto_worktree || task.explicit_create))) &&
			    paths::Utf8PathString(paths::ResolveWorkspaceRootPath(app, chat)) == task.resolved_source;
		}

		/// Update before new chat runs only where SVN is followed; a workspace that follows Git leaves its working copy alone.
		bool UpdatesSvnFirst(const AppSettings& settings, const ChatSession& chat, const std::filesystem::path& source)
		{
			return chat.svn_update_pending && settings.svn_enabled && settings.svn_update_before_chat && vcs_choice::Decide(settings, source).follow != vcs_choice::Follow::Git;
		}

		std::filesystem::path SvnCheckoutRoot(const std::filesystem::path& source)
		{
			const paths::NearestVcsRoot nearest = paths::FindNearestVcsRoot(paths::NormalizeExistingOrAbsolutePath(source));
			return nearest.svn ? nearest.root : std::filesystem::path{};
		}

		bool PrepareSvnUpdate(const std::filesystem::path& root, const ChatSession& metadata, bool validate_only,
		    std::string& error, std::stop_token stop)
		{
			const std::filesystem::path source = paths::NormalizeExistingOrAbsolutePath(paths::PathFromUtf8(metadata.workspace_directory));
			const std::filesystem::path directory = root / ".svn-launch";
			const std::filesystem::path receipt = directory / (hashing::Hex64(hashing::Fnv1a64(metadata.id)) + ".json");
			const std::filesystem::path checkout = SvnCheckoutRoot(source);
			if (checkout.empty())
			{
				if (paths::PathExistsNoThrow(receipt)) { error = "The saved SVN update no longer matches this workspace."; return false; }
				return true;
			}
			if (!paths::IsDirectoryNoThrow(source) || paths::IsLinkOrReparsePointNoThrow(checkout / ".svn"))
			{ error = "The SVN workspace is unavailable or unsafe."; return false; }
			bool command_uncertain = false;
			ProcessExecutionResult last;
			// Reads get the same two-minute bound as the commit panel: ten seconds was too short for a large working copy.
			// `step` names the command in the message, so a slow status is not reported as a slow update.
			const auto command = [&](const char* step, const std::filesystem::path& cwd, std::vector<std::string> arguments, std::string& output, const int timeout = svn_history::kReadTimeoutMs)
			{
				arguments.insert(arguments.end(), {"--non-interactive", "--", "."});
				const ProcessExecutionResult& result = last = RunSvn(cwd, arguments, timeout, stop);
				command_uncertain = stop.stop_requested() || result.canceled || result.timed_out || result.output_truncated;
				if (stop.stop_requested() || result.canceled) { error = std::string(step) + " was canceled; open the chat again to retry."; return false; }
				if (result.timed_out) { error = std::string(step) + " timed out; check the working copy and the connection to the repository, then retry."; return false; }
				// A broken svn:externals definition fails the update (E205011) after the working copy itself was updated.
				const bool finished = arguments.front() == "update" ? svn_history::UpdateFinished(result) : result.ok && result.exit_code == 0;
				if (!finished || result.output_truncated)
				{
					// Carry svn's own E-code (for example E155004, which needs svn cleanup) through the existing error; missing
					// credentials get the shared advice on saving them, which a Finder launch cannot prompt for.
					LogSvnFailure(result, arguments.front(), paths::Utf8PathString(checkout));
					if (const std::string message = SvnFailureMessage(result, {}); message.starts_with("SVN needs your credentials."))
					{
						error = "SVN preparation failed. " + message;
						return false;
					}
					const std::string detail = SvnFailureSummary(result);
					error = detail.empty() ? std::string(step) + " failed; check the working copy and sign-in, then retry."
					    : std::string(step) + " failed (" + detail + "); check the working copy and sign-in, then retry.";
					return false;
				}
				// Status columns are positional, so leading spaces must survive; info values are trimmed below.
				output = result.output;
				return true;
			};
			std::string checkout_root, url, uuid;
			const auto info = [&](const char* item, std::string& value)
			{
				const bool ok = command("SVN info", checkout, {"info", "--show-item", item}, value);
				value = strings::Trim(value);
				return ok;
			};
			if (!info("wc-root", checkout_root) || !info("url", url) || !info("repos-uuid", uuid) || url.empty() || uuid.empty() ||
			    paths::NormalizeExistingOrAbsolutePath(paths::PathFromUtf8(checkout_root)) != checkout)
			{ if (error.empty()) error = "SVN checkout ownership could not be verified."; return false; }
			if (paths::IsLinkOrReparsePointNoThrow(root) || paths::IsLinkOrReparsePointNoThrow(directory) || paths::IsLinkOrReparsePointNoThrow(receipt))
			{ error = "SVN update ownership storage is unsafe."; return false; }
			// Status and update cover the chat's folder, as the commit panel's Update does, not the whole checkout around it:
			// other chats may be working elsewhere in the same checkout.
			// svn reports an untracked folder as updated ("At revision N.") without changing anything, so it is refused.
			std::string kind;
			if (!command("SVN info", source, {"info", "--show-item", "kind"}, kind))
			{
				if (svn_history::NotVersioned(last))
					error = "The chat's folder is not under version control in this SVN checkout, so it cannot be updated. Add it to SVN or turn off Update before new chat.";
				return false;
			}
			std::string status;
			const auto conflicts = [](const std::string& value)
			{
				return std::ranges::any_of(ParseSvnStatusOutput(value), [](const VcsChangedFile& file) { return svn_history::IsConflicted(file); });
			};
			if (!command("SVN status", source, {"status"}, status)) return false;
			if (conflicts(status)) { error = "Resolve SVN conflicts before starting the chat."; return false; }
			if (svn_history::UnfinishedSwitch(status, [&] { return RunSvn(source, svn_history::kRevisionListing, svn_history::kReadTimeoutMs, stop).output; })) { error = std::string(svn_history::kUnfinishedSwitch); return false; }
			const auto locked = [](const std::string& value)
			{
				std::istringstream lines(value);
				std::string line;
				while (std::getline(lines, line))
					if (line.size() > 2 && line[2] == 'L') return true;
				return false;
			};
			const nlohmann::json identity = {{"version", 1}, {"chatId", metadata.id}, {"createdAt", metadata.created_at},
			    {"source", paths::Utf8PathString(source)}, {"checkout", paths::Utf8PathString(checkout)}, {"url", url}, {"uuid", uuid}};
			std::error_code ec;
			if (std::filesystem::exists(receipt, ec))
			{
				std::string text;
				try
				{
					if (!io::TryReadTextFile(receipt, text, 64 * 1024))
					{ error = "The saved SVN update receipt exceeded its size limit."; return false; }
					nlohmann::json saved = nlohmann::json::parse(text);
					const std::string state = saved.value("state", "");
					saved.erase("state");
					// An update that did not finish is run again, so the working copy may have been switched or relocated since.
					if (state != "complete") saved["url"] = url;
					if (saved != identity)
					{ error = "The saved SVN update belongs to a different workspace, so the working copy was left as is."; return false; }
					if (state == "complete") return true;
					if (validate_only) { error = "An interrupted SVN update needs working-copy verification before another update."; return false; }
					// Fresh info, status, conflict and lock checks verify the working copy, so an interrupted ("started")
					// update is retried like a failed one instead of blocking every later update.
					if (state != "failed" && locked(status))
					{ error = "An interrupted SVN update left the working copy locked; run svn cleanup, then retry."; return false; }
				}
				catch (const std::exception&) { error = "The saved SVN update receipt could not be verified."; return false; }
			}
			if (ec || validate_only) { error = "The completed SVN update receipt is unavailable."; return false; }
			const auto save_receipt = [&](const char* state)
			{
				nlohmann::json record = identity;
				record["state"] = state;
				return io::WriteTextFile(receipt, record.dump());
			};
			if (stop.stop_requested()) { error = "SVN update was canceled."; return false; }
			if (!save_receipt("started")) { error = "Could not record SVN update ownership."; return false; }
			std::string output;
			if (!command("SVN update", source, {"update", "--accept", "postpone"}, output, svn_history::kUpdateTimeoutMs))
			{
				if (!command_uncertain) (void)save_receipt("failed");
				return false;
			}
			// Externals that could not be updated do not stop the chat; the commit panel's Update names them.
			if (const std::size_t externals = svn_history::ExternalUpdateWarnings(output).size(); externals > 0)
				diagnostics::Write("[worktree-prep] chat_id=" + metadata.id + " event=svn_update_externals_skipped count=" + std::to_string(externals));
			if (!command("SVN status", source, {"status"}, status)) return false;
			if (conflicts(status))
			{ (void)save_receipt("failed"); error = "Resolve the conflicts left by the SVN update before starting the chat."; return false; }
			if (!save_receipt("complete"))
			{ error = "SVN updated but UAM could not record it; check the working copy before retrying."; return false; }
			return true;
		}

		bool RecordIntent(const std::filesystem::path& root, const std::filesystem::path& receipt,
		    const std::string& chat_id, const std::string& created_at, const nlohmann::json& policy, const GitWorktreeCreationIntent& intent, std::string& error)
		{
			if (paths::IsLinkOrReparsePointNoThrow(root) || paths::IsLinkOrReparsePointNoThrow(receipt.parent_path()) ||
			    paths::IsLinkOrReparsePointNoThrow(receipt)) { error = "Workspace ownership storage is unsafe."; return false; }
			for (const std::filesystem::path& artifact : {intent.worktree, intent.managed_repository ? intent.repository : intent.worktree})
			{
				if (!paths::IsSameOrInsideRoot(root, artifact)) { error = "Workspace artifacts are outside owned storage."; return false; }
				const std::filesystem::path owned_root = paths::AbsolutePathNoThrow(root).lexically_normal();
				for (std::filesystem::path path = paths::AbsolutePathNoThrow(artifact).lexically_normal(); path != owned_root && !path.empty(); path = path.parent_path())
				{
					if (paths::IsLinkOrReparsePointNoThrow(path)) { error = "Workspace artifact storage is unsafe."; return false; }
					if (path == path.parent_path()) { error = "Workspace ownership root could not be validated."; return false; }
				}
			}
			const nlohmann::json record = {{"chatId", chat_id}, {"createdAt", created_at},
			    {"source", paths::Utf8PathString(intent.source)}, {"repository", paths::Utf8PathString(intent.repository)},
			    {"worktree", paths::Utf8PathString(intent.worktree)}, {"branch", intent.branch}, {"baseSha", intent.base_sha},
			    {"managedRepository", intent.managed_repository}, {"launchPolicy", policy}};
			if (!io::WriteTextFile(receipt, record.dump())) { error = "Could not record workspace ownership."; return false; }
			return true;
		}

		bool ReferencesPreparedWorkspace(const ChatSession& other, const ChatSession& prepared, std::string_view remote_platform = {})
		{
			if (!paths::IsGitWorktreeIsolated(prepared) || prepared.workspace_worktree_directory.empty()) return false;
			if (other.id == prepared.id) return false;
			if (!paths::IsControllerLocalWorkspace(prepared))
			{
				if (other.execution_host_id != prepared.execution_host_id) return false;
				const std::string worktree = execution_hosts::NormalizeRemotePath(remote_platform, prepared.workspace_worktree_directory);
				for (const std::string* path : {&other.workspace_directory, &other.workspace_worktree_directory, &other.workspace_source_directory})
				{
					const std::string reference = execution_hosts::NormalizeRemotePath(remote_platform, *path);
					if (!reference.empty() && (reference == worktree || reference.starts_with(worktree + "/"))) return true;
				}
				return false;
			}
			if (!paths::IsControllerLocalWorkspace(other)) return false;
			const std::filesystem::path worktree = paths::PathFromUtf8(prepared.workspace_worktree_directory);
			for (const std::string* path : {&other.workspace_directory, &other.workspace_worktree_directory, &other.workspace_source_directory})
				if (!path->empty() && paths::IsSameOrInsideRoot(worktree, paths::PathFromUtf8(*path))) return true;
			return false;
		}

		/// A chat that only names this worktree as its workspace and has nothing at work, such as an idle or imported chat, does not use it.
		/// A delegated child must also be a finished run of this parent. Its lineage comes from the
		/// run ledger; restart-inert v2 runs are absent from the live ledger, so the worker's read-only observation supplies them.
		/// Once no readable record names the child, its expired run leaves only the root link saved at its birth.
		/// Terminal status alone is not settlement: retained input, a runtime with live work, a save or a helper process still protects the worktree.
		bool SettledReference(const AppState& app, const ChatSession& parent, const ChatSession& reference, const PreparedLaunchWorktree& prepared)
		{
			if (reference.execution_host_id != parent.execution_host_id || !reference.workspace_worktree_directory.empty()) return false;
			const std::vector<AgentRun>& observed_runs = prepared.reference_runs;
			const auto same_run = [&reference](const AgentRun& run) { return run.id == reference.agent_run_id; };
			const auto live = std::ranges::find_if(app.agent_runs, same_run);
			const auto observed = std::ranges::find_if(observed_runs, same_run);
			const AgentRun* run = live != app.agent_runs.end() ? &*live : observed != observed_runs.end() ? &*observed : nullptr;
			const auto names_chat = [&reference](const AgentRun& other) { return other.transcript_chat_id == reference.id; };
			const auto named_by_run = [&] { return std::ranges::any_of(app.agent_runs, names_chat) || std::ranges::any_of(observed_runs, names_chat); };
			if (reference.agent_run_id.empty())
			{
				// A run that names this chat owns it, even when the chat's own link to the run is missing.
				if (named_by_run()) return false;
			}
			else if (!run)
			{
				if (!prepared.reference_runs_complete || !ManagedSubagentControlService::SavedRootLinkMatches(parent, reference) ||
				    named_by_run() || app.managed_followups.contains(reference.agent_run_id) || app.managed_initial_runtime_owners.contains(reference.agent_run_id)) return false;
			}
			else if (run->root_chat_id != parent.id || run->transcript_chat_id != reference.id ||
			    (run->status != "completed" && run->status != "failed" && run->status != "cancelled" && run->status != "interrupted")) return false;
			const ChatSession* live_chat = ChatDomainService().FindChatById(app, reference.id);
			const ChatSession& chat = live_chat ? *live_chat : reference;
			const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
			if (session && !AcpSessionHasNoLiveWork(*session)) return false;
			// A follow-up being prepared is input for this child before its run record says so.
			if (AcpStopInProgress(app, chat.id) || AcpStopExitUnobserved(app, chat.id) || app.managed_followups.contains(chat.agent_run_id)) return false;
			// Only the runtime attached to the saved helper process can say that process is idle.
			const bool idle_process_observed = session && session->running && !chat.remote_process_control_token.empty() &&
			    session->remote_output_delivery_token == chat.remote_process_control_token;
			// The same saved-state settlement Port back and Discard require, plus the live claims only this owner sees.
			if (!ManagedSubagentControlService::ChildInputSettled(chat, idle_process_observed) || app.worktree_operation_chat_ids.contains(chat.id) ||
			    app.pending_chat_save_at_by_chat_id.contains(chat.id) || app.pending_chat_save_tasks.contains(chat.id)) return false;
			return std::ranges::none_of(app.cli_terminals, [&chat](const auto& terminal)
			    { return terminal && terminal->running && (terminal->attached_chat_id == chat.id || terminal->frontend_chat_id == chat.id); });
		}

		/// Names each saved launch setting that no longer matches, in the words Settings uses; empty when all match.
		std::string ChangedLaunchPolicy(nlohmann::json saved, const nlohmann::json& expected)
		{
			// Receipts predating these controls used the enabled defaults.
			if (saved.is_object())
			{
				if (!saved.contains("snapshotSvn")) saved["snapshotSvn"] = true;
				if (!saved.contains("snapshotPlainFolders")) saved["snapshotPlainFolders"] = true;
				// Git was always used where both Git and SVN files were found, and SVN through Git was not.
				if (!saved.contains("follows"))
				{
					const std::string follows = expected.at("follows").get<std::string>();
					saved["follows"] = follows == vcs_choice::kGit || follows == vcs_choice::kSvn ? std::string(vcs_choice::kGit) : std::string();
				}
			}
			if (saved == expected) return {};
			std::string names;
			for (const auto& [key, label] : std::initializer_list<std::pair<const char*, const char*>>{{"requestedSource", "workspace folder"},
			    {"baseBranch", "default base branch"}, {"baseOverride", "starting branch"}, {"pullBeforeChat", "Pull before first chat"}, {"gitEnabled", "Git"},
			    {"automaticWorktree", "automatic worktrees"}, {"snapshotSvn", "SVN snapshots"}, {"snapshotPlainFolders", "plain-folder snapshots"}, {"follows", "version control system"}})
			{
				if (saved.is_object() && saved.contains(key) && expected.contains(key) && saved.at(key) == expected.at(key)) continue;
				std::string was;
				if (saved.is_object() && saved.contains(key))
				{
					const nlohmann::json& value = saved.at(key);
					if (value.is_boolean()) was = value.get<bool>() ? "on" : "off";
					else if (value.is_string() && !value.get_ref<const std::string&>().empty()) was = "\"" + value.get<std::string>() + "\"";
					else if (value.is_string() || value.is_null()) was = "not set";
				}
				names += (names.empty() ? "" : ", ") + std::string(label) + (was.empty() ? "" : " (was " + was + ")");
			}
			return names.empty() ? std::string("launch settings") : names;
		}

		bool ArchiveFailedReceipt(const std::filesystem::path& root, const std::filesystem::path& receipt, std::string& error)
		{
			const std::filesystem::path archived = paths::PathFromUtf8(paths::Utf8PathString(receipt) + ".failed");
			if (!paths::IsSameOrInsideRoot(root, receipt) || paths::IsLinkOrReparsePointNoThrow(receipt) ||
			    paths::IsLinkOrReparsePointNoThrow(receipt.parent_path()) || paths::PathExistsNoThrow(archived))
			{ error = "The failed SSH worktree receipt could not be safely archived."; return false; }
			std::error_code ec;
			std::filesystem::rename(receipt, archived, ec);
			if (ec) { error = "Could not archive the failed SSH worktree record, so its files were kept."; return false; }
			return true;
		}

		bool RecoverOwnedWorkspace(const std::filesystem::path& root, const std::vector<ChatSession>& live_chats,
		    ChatSession& metadata, const nlohmann::json& policy, bool uses_original_folder, std::filesystem::path& receipt, bool& found, std::shared_ptr<const platform::PublishedFileChangeWitness>& resumed_intent, std::string& error, std::string& notice, std::stop_token stop)
		{
			const std::filesystem::path directory = root / ".worktree-launch";
			std::error_code scan_error;
			if (!std::filesystem::exists(directory, scan_error)) return !scan_error;
			if (paths::IsLinkOrReparsePointNoThrow(directory)) return false;
			const std::string prefix = hashing::Hex64(hashing::Fnv1a64(metadata.id)) + "-";
			try
			{
				std::optional<std::filesystem::directory_entry> matching;
				for (const auto& entry : std::filesystem::directory_iterator(directory))
				{
					if (!entry.path().filename().string().starts_with(prefix) || entry.path().extension() != ".json") continue;
					// Reject the second match immediately, before reading or progressing either journal.
					if (matching) return false;
					matching = entry;
				}
				if (!matching) return true;
				const std::filesystem::directory_entry& entry = *matching;
				{
					if (found || paths::IsLinkOrReparsePointNoThrow(entry.path())) return false;
					found = true;
					std::string receipt_text;
					if (!io::TryReadTextFile(entry.path(), receipt_text, 64 * 1024))
					{
						error = "Could not read the interrupted workspace record, so the workspace was kept.";
						return false;
					}
					const auto witness = platform::PublishedFileChangeWitness::Capture(entry.path());
					const auto held_bytes = witness ? witness->ReadBounded(64 * 1024, stop) : std::nullopt;
					if (!held_bytes || *held_bytes != receipt_text) return false;
					const nlohmann::json record = nlohmann::json::parse(receipt_text);
					if (record.at("chatId") != metadata.id || record.at("createdAt") != metadata.created_at) return false;
					// A folder that now gets no copy does not need one that never finished: no agent ever ran in it. Its record and
					// files are set aside, never deleted, so the chat can start and a copy can still be asked for later.
					if (uses_original_folder && record.at("managedRepository").get<bool>() &&
					    (record.at("branch").get<std::string>().empty() ||
					     GitWorktreeService().WorkspaceCreationUnfinished(paths::PathFromUtf8(record.at("worktree").get<std::string>()), stop)))
					{
						std::string ignored;
						if (stop.stop_requested() || !witness->Current()) return false;
						if (!ArchiveFailedReceipt(root, entry.path(), ignored))
						{
							error = "The record of an unfinished copy of this folder could not be set aside, so its files were kept.";
							return false;
						}
						for (const char* artifact : {"worktree", "repository"})
						{
							const std::filesystem::path unfinished = paths::PathFromUtf8(record.at(artifact).get<std::string>());
							if (!paths::IsSameOrInsideRoot(root, unfinished) || !paths::PathExistsNoThrow(unfinished)) continue;
							const std::filesystem::path aside = paths::PathFromUtf8(paths::Utf8PathString(unfinished) + ".interrupted-" + time::SteadyEpochNanosecondsTokenNow());
							std::error_code move_error;
							std::filesystem::rename(unfinished, aside, move_error);
							notice = "An unfinished copy of this folder was kept at " + paths::Utf8PathString(move_error ? unfinished : aside) + ".";
						}
						found = false;
						return true;
					}
					const ChatSession requested = metadata;
					// This chat's own intent whose creation failed protects nothing once its leftovers are settled, so it is
					// archived and preparation starts again instead of refusing every retry. Anything finished or holding work stays refused.
					bool in_progress = false;
					const auto discard = [&]()
					{
						std::string ignored;
						if (stop.stop_requested() || !witness->Current()) return false;
						const FailedWorkspaceIntent outcome = GitWorktreeService().ClearFailedWorkspaceIntent(root, entry.path(), receipt_text, requested, notice, stop);
						in_progress = outcome == FailedWorkspaceIntent::InProgress;
						if (outcome != FailedWorkspaceIntent::Cleared || !ArchiveFailedReceipt(root, entry.path(), ignored)) return false;
						metadata = requested;
						found = false;
						error.clear();
						return true;
					};
					const auto refuse = [&]()
					{
						if (in_progress) error = "An earlier UAM session may still be creating this chat's worktree; nothing was changed, so wait a minute and retry.";
						return false;
					};
					const std::string changed = ChangedLaunchPolicy(record.at("launchPolicy"), policy);
					if (!changed.empty() ||
					    !paths::IsSameOrInsideRoot(paths::PathFromUtf8(record.at("source").get<std::string>()), paths::PathFromUtf8(metadata.workspace_directory)))
					{
						if (discard()) return true;
						if (!in_progress) error = "This chat's kept worktree used different settings (" + (changed.empty() ? std::string("workspace folder") : changed) +
						    "); restore them or turn off automatic worktrees, then retry.";
						return refuse();
					}
					const std::string branch = record.at("branch").get<std::string>();
					const std::string base = record.at("baseSha").get<std::string>();
					if (branch.empty() && base.empty())
					{
						if (!GitWorktreeService().ValidateUncreatedWorkspaceIntent(root, entry.path(), metadata, error, stop)) return discard() || refuse();
						ChatSession planned = metadata;
						planned.workspace_isolation_kind = paths::kGitWorktreeIsolationKind;
						planned.workspace_worktree_directory = record.at("worktree").get<std::string>();
						const auto references = [&](const ChatSession& other) { return ReferencesPreparedWorkspace(other, planned); };
						const auto persisted = ChatRepository::LoadLocalChatSummariesReadOnly(root);
						if (std::any_of(live_chats.begin(), live_chats.end(), references) || std::any_of(persisted.begin(), persisted.end(), references) ||
						    !witness->Current() || stop.stop_requested()) return false;
						// Resume this exact owner's journal; no artifact or receipt is removed or accepted as ready.
						receipt = entry.path();
						resumed_intent = witness;
						found = false;
						return true;
					}
					metadata.workspace_isolation_kind = paths::kGitWorktreeIsolationKind;
					metadata.workspace_source_directory = record.at("source").get<std::string>();
					metadata.workspace_worktree_directory = record.at("worktree").get<std::string>();
					metadata.workspace_branch_name = record.at("branch").get<std::string>();
					metadata.workspace_base_ref = record.at("baseSha").get<std::string>();
					// A worktree still carrying Git's creation lock was interrupted mid-checkout and is never accepted as ready.
					const auto valid = [&]()
					{
						return !metadata.workspace_branch_name.empty() && !metadata.workspace_base_ref.empty() &&
						    !GitWorktreeService().WorkspaceCreationUnfinished(paths::PathFromUtf8(metadata.workspace_worktree_directory), stop) &&
						    GitWorktreeService().ValidatePreparedWorkspace(root, entry.path(), metadata, error, stop);
					};
					if (!valid())
					{
						if (discard()) return true;
						// An earlier session's `git worktree add` may be about to finish: give it a few seconds before asking for a retry.
						bool finished = false;
						for (int attempt = 0; in_progress && !finished && attempt < 5 && !stop.stop_requested(); ++attempt)
						{
							std::this_thread::sleep_for(std::chrono::seconds(1));
							finished = valid();
						}
						if (!finished) return refuse();
						error.clear();
					}
					const auto references = [&](const ChatSession& other) { return ReferencesPreparedWorkspace(other, metadata); };
					const std::vector<ChatSession> persisted = ChatRepository::LoadLocalChatSummariesReadOnly(root);
					if (std::any_of(live_chats.begin(), live_chats.end(), references) ||
					    std::any_of(persisted.begin(), persisted.end(), references)) return false;
					receipt = entry.path();
					metadata.updated_at = time::TimestampNow();
				}
				return true;
			}
			catch (const std::exception&) { return false; }
		}

		bool RemoteRecordIntent(const std::filesystem::path& root, const std::filesystem::path& receipt,
		    const ChatSession& chat, const ExecutionHost& host, const nlohmann::json& policy,
		    const GitWorktreeCreationIntent& intent, std::string& error)
		{
			if (paths::IsLinkOrReparsePointNoThrow(root) || paths::IsLinkOrReparsePointNoThrow(receipt.parent_path()) ||
			    paths::IsLinkOrReparsePointNoThrow(receipt) || !paths::IsSameOrInsideRoot(root, receipt))
			{ error = "SSH worktree ownership storage is unsafe."; return false; }
			const nlohmann::json record = {{"chatId", chat.id}, {"createdAt", chat.created_at}, {"remoteHost", RemoteWorktreeHostIdentity(host)},
			    {"stableHost", RemoteWorktreeStableHostIdentity(host)}, {"operationState", intent.operation_state},
			    {"requestedSource", policy.at("requestedSource")}, {"source", paths::Utf8PathString(intent.source)},
			    {"repository", paths::Utf8PathString(intent.repository)}, {"worktree", paths::Utf8PathString(intent.worktree)},
			    {"branch", intent.branch}, {"baseSha", intent.base_sha}, {"operationId", intent.operation_id},
			    {"controlToken", intent.control_token}, {"launchPolicy", policy}};
			if (!io::WriteTextFile(receipt, record.dump()))
			{ error = "Could not save SSH worktree ownership before creation."; return false; }
			// The durable failed state permits process cleanup even if archival must be retried.
			if (intent.operation_state == "failed") (void)ArchiveFailedReceipt(root, receipt, error);
			return true;
		}

		GitWorktreeOperationResult PrepareRemoteLaunch(AppState& snapshot, ChatSession& metadata,
		    const std::shared_ptr<WorktreeLaunchPreparationTask>& task)
		{
			GitWorktreeOperationResult result;
			const ExecutionHost& host = *task->remote_host;
			const nlohmann::json policy = {{"version", 1}, {"requestedSource", metadata.workspace_directory},
			    {"baseBranch", task->base_branch}, {"pullBeforeChat", task->pull_before_chat}, {"gitEnabled", task->git_enabled},
			    {"automaticWorktree", task->automatic_worktree}, {"explicitCreate", task->explicit_create},
			    {"baseOverride", metadata.git_base_branch_override ? nlohmann::json(*metadata.git_base_branch_override) : nlohmann::json(nullptr)}};
			const std::filesystem::path directory = task->data_root / ".worktree-launch";
			const std::string prefix = hashing::Hex64(hashing::Fnv1a64(metadata.id)) + "-";
			bool found = false;
			std::error_code ec;
			if (paths::IsLinkOrReparsePointNoThrow(directory)) { result.message = "SSH worktree ownership storage is unsafe."; return result; }
			if (std::filesystem::exists(directory, ec))
			{
				for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(directory))
				{
					if (!entry.path().filename().string().starts_with(prefix) || entry.path().extension() != ".json") continue;
					std::string bytes;
					if (paths::IsLinkOrReparsePointNoThrow(entry.path()) || !io::TryReadTextFile(entry.path(), bytes, 64 * 1024))
					{ result.message = "The SSH worktree ownership receipt is ambiguous or unreadable."; return result; }
					nlohmann::json saved = nlohmann::json::parse(bytes);
					if (saved.at("chatId") != metadata.id || saved.at("createdAt") != metadata.created_at)
					{ result.message = "The saved SSH worktree belongs to a different chat, host or creation policy."; return result; }
					if (saved.value("operationState", "pending") == "failed")
					{
						if (!ArchiveFailedReceipt(task->data_root, entry.path(), result.message)) return result;
						continue;
					}
					if (found || saved.at("stableHost") != RemoteWorktreeStableHostIdentity(host) || saved.at("requestedSource") != metadata.workspace_directory)
					{ result.message = "The saved SSH worktree belongs to a different chat, host or creation policy, or is ambiguous."; return result; }
					if (!paths::IsGitWorktreeIsolated(metadata) && saved.at("launchPolicy") != policy)
					{ result.message = "The saved SSH worktree was made with different settings, so its files were kept."; return result; }
					found = true;
					if (paths::IsGitWorktreeIsolated(metadata) && (saved.at("source") != metadata.workspace_source_directory ||
					    saved.at("worktree") != metadata.workspace_worktree_directory || saved.at("branch") != metadata.workspace_branch_name || saved.at("baseSha") != metadata.workspace_base_ref))
					{ result.message = "The saved SSH worktree metadata changed."; return result; }
					metadata.workspace_isolation_kind = paths::kGitWorktreeIsolationKind;
					metadata.workspace_source_directory = saved.at("source").get<std::string>();
					metadata.workspace_worktree_directory = saved.at("worktree").get<std::string>();
					metadata.workspace_branch_name = saved.at("branch").get<std::string>();
					metadata.workspace_base_ref = saved.at("baseSha").get<std::string>();
					task->receipt_file = entry.path();
					bool definite_failure = false;
					if (!GitWorktreeService().ValidateRemotePreparedWorkspace(host, task->data_root, entry.path(), metadata, result.message, task->cancellation->get_token(), &definite_failure))
					{
						if (definite_failure)
						{
							std::string receipt_error;
							(void)ArchiveFailedReceipt(task->data_root, entry.path(), receipt_error);
							if (!receipt_error.empty()) result.message += " " + receipt_error;
						}
						return result;
					}
				}
			}
			if (ec) { result.message = "The SSH worktree ownership storage could not be inspected."; return result; }
			if (found)
			{
				metadata.updated_at = time::TimestampNow();
				result.ok = true;
				result.message = "Verified the saved SSH Git worktree.";
				return result;
			}
			if (paths::IsGitWorktreeIsolated(metadata))
			{ result.message = "The SSH worktree has no UAM record, so its files were kept."; return result; }
			const GitWorktreeIntentRecorder record = [task, policy, metadata](const GitWorktreeCreationIntent& intent, std::string& error)
			{ return RemoteRecordIntent(task->data_root, task->receipt_file, metadata, *task->remote_host, policy, intent, error); };
			return IsolationProviderFor(snapshot, metadata).PrepareIsolation(snapshot, metadata, record, task->cancellation->get_token(), task->explicit_create);
		}

		void BeginSave(AppState& app, ChatSession& chat, const std::shared_ptr<WorktreeLaunchPreparationTask>& task)
		{
			task->saving = true;
			task->saved.reset();
			task->error.clear();
			task->error_reported = false;
			const std::weak_ptr<WorktreeLaunchPreparationTask> owner = task;
			task->save_ticket = ScheduleWorkspaceChatSave(app, chat, [&app, owner](bool saved)
			{
				if (const std::shared_ptr<WorktreeLaunchPreparationTask> task = owner.lock())
				{
					task->saving = false;
					task->saved = saved;
					if (!saved)
					{
						(void)RevokeWorkspaceChatSave(app, task->save_ticket);
						task->error = "Could not save the prepared workspace; open the chat again to retry.";
					}
				}
			});
			if (!task->save_ticket)
			{
				task->saving = false;
				task->saved = false;
				task->error = "Could not schedule the workspace save; open the chat again to retry.";
			}
		}

		void RestoreUnpublishedWorkspace(AppState& app, ChatSession& chat, const std::shared_ptr<WorktreeLaunchPreparationTask>& task)
		{
			if (!task->merged || !task->prepared || app.data_root != task->data_root ||
			    chat.id != task->original.id || chat.created_at != task->original.created_at ||
			    chat.metadata_incarnation != task->original.metadata_incarnation ||
			    chat.workspace_directory != task->original.workspace_directory || chat.folder_id != task->original.folder_id ||
			    !PhysicalWorkspaceFieldsMatch(chat, task->prepared->metadata)) return;
			const WorkspaceChatSaveRevocation revoked = RevokeWorkspaceChatSave(app, task->save_ticket);
			const bool preserve_save = revoked == WorkspaceChatSaveRevocation::ForeignNewer ||
			    (revoked != WorkspaceChatSaveRevocation::OwnedRevoked && app.pending_chat_save_at_by_chat_id.contains(chat.id));
			chat.workspace_isolation_kind = task->original.workspace_isolation_kind;
			chat.workspace_source_directory = task->original.workspace_source_directory;
			chat.workspace_worktree_directory = task->original.workspace_worktree_directory;
			chat.workspace_branch_name = task->original.workspace_branch_name;
			chat.workspace_base_ref = task->original.workspace_base_ref;
			chat.svn_update_pending = task->original.svn_update_pending;
			task->merged = false;
			if (preserve_save) acp_detail::ScheduleChatSave(app, chat, 0.0);
		}

		WorktreeLaunchPreparationResult RevalidateWorkspace(AppState& app, const ChatSession& chat, const std::shared_ptr<WorktreeLaunchPreparationTask>& task, bool save_after)
		{
			if (task->worker.valid()) return {WorktreeLaunchPreparationState::Pending, {}, task->cancellation};
			if (task->remote_host)
			{
				task->remote_host_lease = app.remote_vcs_operation_leases_by_host_id[chat.execution_host_id].Hold();
			}
			const std::shared_ptr<WorkspaceLeaseGate::Lease> lease = app.worktree_retention_gate.TryAcquireMutation();
			if (!lease) return {WorktreeLaunchPreparationState::Pending, {}, {}};
			task->lease = lease;
			task->cancellation = std::make_shared<std::stop_source>();
			task->retry_save_validation = save_after;
			task->error.clear();
			task->error_reported = false;
			task->saved.reset();
			PreparedLaunchWorktree prepared = *task->prepared;
			// A chat that works in its original folder has no copy to validate.
			const bool no_copy = task->update_only || !paths::IsGitWorktreeIsolated(prepared.metadata);
			if (!task->merged) task->prepared.reset();
			std::packaged_task<PreparedLaunchWorktree()> validation([root = task->data_root, receipt = task->receipt_file, prepared = std::move(prepared), cancellation = task->cancellation, no_copy, svn_update = !task->remote_host && UpdatesSvnFirst(app.settings, task->original, paths::PathFromUtf8(task->resolved_source)), lease = lease, host = task->remote_host]() mutable
			{
				// The packaged_task keeps its captures until thread exit, after the future is ready; release the lease when the body returns (#647).
				const std::shared_ptr<WorkspaceLeaseGate::Lease> held_lease = std::move(lease);
				prepared.operation.ok = host
				    ? GitWorktreeService().ValidateRemotePreparedWorkspace(*host, root, receipt, prepared.metadata, prepared.operation.message, cancellation->get_token())
				    : no_copy
				    ? (!svn_update || PrepareSvnUpdate(root, prepared.metadata, true, prepared.operation.message, cancellation->get_token()))
				    : GitWorktreeService().ValidatePreparedWorkspace(root, receipt, prepared.metadata, prepared.operation.message, cancellation->get_token());
				// Keep a specific cause (such as a worktree switched off its branch); it says how to recover.
				if (!prepared.operation.ok && prepared.operation.message.empty())
					prepared.operation.message = "The prepared workspace's owner changed, so the workspace was kept.";
				return prepared;
			});
			if (task->remote_host) task->worker_deadline = std::chrono::steady_clock::now() + kRemotePreparationDeadline;
			task->worker = validation.get_future();
			app.worktree_operation_chat_ids.insert(chat.id);
			try { uam::platform::StartBackgroundThread(std::move(validation)).detach(); }
			catch (const std::exception&)
			{
				task->lease.reset();
				task->remote_host_lease.reset();
				app.worktree_operation_chat_ids.erase(chat.id);
				task->retry_save_validation = false;
				task->error = "Could not validate the prepared workspace.";
			}
			return {WorktreeLaunchPreparationState::Pending, {}, task->cancellation};
		}

	}

	bool IsWorktreeLaunchPreparationPending(const AppState& app, const std::string& chat_id)
	{
		const std::unordered_map<std::string, std::shared_ptr<WorktreeLaunchPreparationTask>>::const_iterator found = app.worktree_launch_preparations.find(chat_id);
		return found != app.worktree_launch_preparations.end() &&
		    !(found->second->saved.value_or(false) && found->second->error.empty() && !found->second->cancellation->stop_requested());
	}

	bool HasRemoteWorktreeRecord(const std::filesystem::path& data_root, const ChatSession& chat)
	{
		const std::string prefix = hashing::Hex64(hashing::Fnv1a64(chat.id)) + "-";
		std::error_code error;
		// A failed attempt's record is renamed and holds nothing.
		for (std::filesystem::directory_iterator entry(data_root / ".worktree-launch", error), end; !error && entry != end; entry.increment(error))
			if (entry->path().extension() == ".json" && uam::paths::Utf8PathString(entry->path().filename()).starts_with(prefix)) return true;
		return false;
	}

	bool IsWorktreeLaunchPreparationRunning(const AppState& app, const std::string& chat_id)
	{
		const auto found = app.worktree_launch_preparations.find(chat_id);
		return found != app.worktree_launch_preparations.end() && (found->second->worker.valid() || found->second->saving);
	}

	void CancelWorktreeLaunchPreparation(AppState& app, const std::string& chat_id, const std::shared_ptr<std::stop_source>& expected)
	{
		const std::unordered_map<std::string, std::shared_ptr<WorktreeLaunchPreparationTask>>::iterator found = app.worktree_launch_preparations.find(chat_id);
		if (found != app.worktree_launch_preparations.end() && (!expected || found->second->cancellation == expected)) found->second->cancellation->request_stop();
	}

	bool PollWorktreeLaunchPreparations(AppState& app)
	{
		bool changed = false;
		for (std::unordered_map<std::string, std::shared_ptr<WorktreeLaunchPreparationTask>>::iterator iterator = app.worktree_launch_preparations.begin(); iterator != app.worktree_launch_preparations.end();)
		{
			const std::shared_ptr<WorktreeLaunchPreparationTask> task = iterator->second;
			ChatSession* chat = ChatDomainService().FindChatById(app, iterator->first);
			const bool owned = chat != nullptr && Owns(app, *chat, *task);
			if (!owned) task->cancellation->request_stop();
			if (task->worker.valid())
			{
				// An unanswered helper (for example across a host reboot) ends in the ordinary visible cancellation, never an endless wait.
				if (task->remote_host && !task->cancellation->stop_requested() && std::chrono::steady_clock::now() >= task->worker_deadline)
				{
					diagnostics::Write("[worktree-prep] chat_id=" + iterator->first + " event=deadline_expired action=cancel");
					task->cancellation->request_stop();
					changed = true;
				}
				if (task->worker.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { ++iterator; continue; }
				try { task->prepared = task->worker.get(); }
				catch (const std::exception&) { task->error = "Workspace preparation failed; open the chat again to retry."; }
				// The save worker excludes active Git operations; the lease still guards the unsaved workspace.
				app.worktree_operation_chat_ids.erase(iterator->first);
				changed = true;
			}
			if (!owned && task->merged && chat != nullptr && task->prepared &&
			    chat->git_base_branch_override != task->original.git_base_branch_override && !(task->saved && *task->saved))
			{
				// Restore only the old task's unchanged physical fields; the save flow preserves newer receipts.
				RestoreUnpublishedWorkspace(app, *chat, task);
			}
			if (!owned && task->merged && chat != nullptr && app.data_root == task->data_root &&
			    chat->metadata_incarnation == task->original.metadata_incarnation && task->prepared && WorkspaceFieldsMatch(*chat, task->prepared->metadata) &&
			    !(task->saved && *task->saved))
			{
				if (!task->saving)
				{
					task->error = "The prepared workspace changed before it was saved; open the chat again to retry.";
					task->lease.reset();
				task->remote_host_lease.reset();
				}
				++iterator;
				continue;
			}
			if (owned && task->cancellation->stop_requested() && !task->merged && task->prepared && task->prepared->operation.ok)
			{
				// Keep the receipt and result for an explicit retry; cancellation cannot publish metadata.
				task->lease.reset();
				task->remote_host_lease.reset();
				app.worktree_operation_chat_ids.erase(iterator->first);
				++iterator;
				continue;
			}
			if (!owned || (task->cancellation->stop_requested() && !task->merged))
			{
				// The worker's durable intent retains artifact locations; cancellation never removes branches or directories.
				task->lease.reset();
				task->remote_host_lease.reset();
				app.worktree_operation_chat_ids.erase(iterator->first);
				iterator = app.worktree_launch_preparations.erase(iterator);
				changed = true;
				continue;
			}
			if (task->retry_save_validation && task->prepared)
			{
				task->retry_save_validation = false;
				if (!task->prepared->operation.ok)
				{
					RestoreUnpublishedWorkspace(app, *chat, task);
					task->error = task->prepared->operation.message;
				}
				else BeginSave(app, *chat, task);
			}
			if (task->prepared && !task->merged && task->error.empty())
			{
				if (task->prepared->operation.ok && (task->remote_host || !task->update_only))
				{
					const std::string_view platform = task->remote_host ? std::string_view(task->remote_host->platform) : std::string_view{};
					std::vector<std::string> blockers;
					const auto admit = [&](const ChatSession& other)
					{
						if (!ReferencesPreparedWorkspace(other, task->prepared->metadata, platform) || std::ranges::find(blockers, other.id) != blockers.end()) return;
						// Idle chats and finished children of this chat keep their saved workspace field; they no longer use the worktree.
						if (task->remote_host && SettledReference(app, *chat, other, *task->prepared)) return;
						blockers.push_back(other.id);
					};
					for (const ChatSession& other : app.chats) admit(other);
					for (const ChatSession& other : task->prepared->references) admit(other);
					if (!blockers.empty())
					{
						std::string named;
						for (std::size_t index = 0; index < blockers.size() && index < 3; ++index) named += (index ? ", " : "") + blockers[index];
						if (blockers.size() > 3) named += " and " + std::to_string(blockers.size() - 3) + " more";
						task->prepared->operation.ok = false;
						task->prepared->operation.message = "Other chats still use this workspace (" + named + "); stop them or let them finish, then retry.";
						diagnostics::Write("[worktree-prep] chat_id=" + chat->id + " event=reference_refused blockers=" + named);
					}
				}
				if (!task->prepared->operation.ok) task->error = task->prepared->operation.message.empty() ? "Workspace preparation failed; open the chat again to retry." : task->prepared->operation.message;
				else
				{
					const ChatSession& metadata = task->prepared->metadata;
					chat->workspace_isolation_kind = metadata.workspace_isolation_kind;
					chat->workspace_source_directory = metadata.workspace_source_directory;
					chat->workspace_worktree_directory = metadata.workspace_worktree_directory;
					chat->workspace_branch_name = metadata.workspace_branch_name;
					chat->workspace_base_ref = metadata.workspace_base_ref;
					chat->svn_update_pending = metadata.svn_update_pending;
					chat->updated_at = metadata.updated_at;
					task->merged = true;
					BeginSave(app, *chat, task);
				}
			}
			if (!task->error.empty() || (task->saved && *task->saved))
			{
				task->lease.reset();
				task->remote_host_lease.reset();
				app.worktree_operation_chat_ids.erase(iterator->first);
			}
			++iterator;
		}
		return changed;
	}

	bool WorktreeLaunchWaitsForChatSave(const AppState& app, const ChatSession& chat)
	{
		return app.pending_chat_save_at_by_chat_id.contains(chat.id) &&
		    (chat.workspace_isolation_kind == paths::kPendingGitWorktreeIsolationKind || paths::IsGitWorktreeIsolated(chat));
	}

	WorktreeLaunchPreparationResult PrepareWorktreeForLaunch(AppState& app, ChatSession& chat, bool explicit_create)
	{
		(void)PollWorktreeLaunchPreparations(app);
		std::string scope_error;
		if (!ValidatePendingGitBaseOverrideScope(app, chat, scope_error))
			return {WorktreeLaunchPreparationState::Failed, scope_error, {}};
		if (app.worktree_operation_chat_ids.contains(chat.id) && !app.worktree_launch_preparations.contains(chat.id))
			return {WorktreeLaunchPreparationState::Pending, {}, {}};
		// A chat created or moved here since the switch began has no operation of its own, yet its files are being replaced.
		if (VcsWorkingCopyBeingSwitched(app, chat)) return {WorktreeLaunchPreparationState::Pending, {}, {}};
		const std::unordered_map<std::string, std::shared_ptr<WorktreeLaunchPreparationTask>>::iterator found = app.worktree_launch_preparations.find(chat.id);
		if (found != app.worktree_launch_preparations.end())
		{
			const std::shared_ptr<WorktreeLaunchPreparationTask> task = found->second;
			if (!task->merged && task->cancellation->stop_requested() && task->prepared && task->prepared->operation.ok)
			{
				return RevalidateWorkspace(app, chat, task, false);
			}
			if (task->merged && task->cancellation->stop_requested()) task->cancellation = std::make_shared<std::stop_source>();
			if (task->saved && *task->saved && task->error.empty())
			{
				if (explicit_create && task->remote_host && !paths::IsGitWorktreeIsolated(chat))
				{
					// An automatic plain-folder result cannot satisfy an explicit isolation request.
					app.worktree_launch_preparations.erase(found);
					return PrepareWorktreeForLaunch(app, chat, true);
				}
				const std::shared_ptr<std::stop_source> cancellation = task->cancellation;
				// Local tasks retire here, so publish the warning once, on the owner after durable success.
				if (!task->remote_host && task->prepared && !task->prepared->operation.status.warning.empty())
					app.status_line = task->prepared->operation.status.warning;
				if (!task->remote_host) app.worktree_launch_preparations.erase(found);
				return {WorktreeLaunchPreparationState::Ready, {}, cancellation};
			}
			if (!task->error.empty())
			{
				if (task->merged && task->error_reported)
				{
					if (app.data_root != task->data_root || chat.created_at != task->original.created_at ||
					    chat.metadata_incarnation != task->original.metadata_incarnation ||
					    chat.workspace_directory != task->original.workspace_directory || chat.folder_id != task->original.folder_id)
						return {WorktreeLaunchPreparationState::Failed, "The prepared workspace no longer belongs to this chat.", task->cancellation};
					if (!task->remote_host && (task->snapshot_svn != app.settings.git_snapshot_svn || task->snapshot_plain_folders != app.settings.git_snapshot_plain_folders))
						return {WorktreeLaunchPreparationState::Failed, "Snapshot settings changed while the workspace was prepared, so its files were kept.", task->cancellation};
					task->git_enabled = app.settings.git_enabled;
					task->automatic_worktree = app.settings.git_auto_worktree;
					task->snapshot_svn = app.settings.git_snapshot_svn;
					task->snapshot_plain_folders = app.settings.git_snapshot_plain_folders;
					task->base_branch = app.settings.git_default_base_branch;
					task->pull_before_chat = app.settings.git_pull_before_chat;
					task->svn_enabled = app.settings.svn_enabled;
					task->svn_update_before_chat = app.settings.svn_update_before_chat;
					// A chat keeps the copy it already has, whatever is chosen afterwards.
					if (!task->remote_host) CaptureFollows(app.settings, *task);
					task->original.provider_id = chat.provider_id;
					task->original.execution_host_id = chat.execution_host_id;
					task->original.native_session_id = chat.native_session_id;
					task->original.imported_read_only = chat.imported_read_only;
					task->original.agent_run_id = chat.agent_run_id;
					task->original.goal_owner_chat_id = chat.goal_owner_chat_id;
					task->original.temporary_parent_chat_id = chat.temporary_parent_chat_id;
					return RevalidateWorkspace(app, chat, task, true);
				}
				task->error_reported = true;
				if (!task->merged) app.worktree_launch_preparations.erase(found);
				return {WorktreeLaunchPreparationState::Failed, task->error, task->cancellation};
			}
			return {WorktreeLaunchPreparationState::Pending, {}, task->cancellation};
		}
		if (WorktreeLaunchWaitsForChatSave(app, chat))
			return {WorktreeLaunchPreparationState::Pending, {}, {}};
		// Without its folder a provider would start somewhere else or in an empty one.
		if (SavedChangesInPlaceOfWorktree(app.data_root, chat)) return {WorktreeLaunchPreparationState::Failed, std::string(kWorktreeReducedMessage), {}};
		const bool remote_workspace = !paths::IsControllerLocalWorkspace(chat);
		if (remote_workspace && explicit_create && !app.settings.git_enabled)
			return {WorktreeLaunchPreparationState::Failed, "Git is disabled in Settings.", {}};
		if ((chat.workspace_isolation_kind != paths::kPendingGitWorktreeIsolationKind && !chat.svn_update_pending &&
		     !(remote_workspace && (explicit_create || paths::IsGitWorktreeIsolated(chat)))) ||
		    chat.imported_read_only || !chat.agent_run_id.empty() || !chat.goal_owner_chat_id.empty() || !chat.temporary_parent_chat_id.empty()) return {};
		const bool snapshot_disabled = !chat.git_base_branch_override && !ManagedSnapshotDisabledReason(app, chat).empty();
		if (snapshot_disabled)
		{
			const std::string error = explicit_create ? ManagedSnapshotDisabledReason(app, chat) : ManagedSnapshotBypassError(app, chat);
			if (!error.empty()) return {WorktreeLaunchPreparationState::Failed, error, {}};
		}
		if ((!app.settings.git_enabled || (!app.settings.git_auto_worktree && !explicit_create)) && !chat.svn_update_pending && !(remote_workspace && paths::IsGitWorktreeIsolated(chat)))
		{
			chat.workspace_isolation_kind.clear();
			return {};
		}

		if (snapshot_disabled && !chat.svn_update_pending)
		{
			if (chat.workspace_isolation_kind == paths::kPendingGitWorktreeIsolationKind) chat.workspace_isolation_kind.clear();
			return {};
		}
		const bool local_source = !remote_workspace && !paths::IsGitWorktreeIsolated(chat);
		const std::filesystem::path local_directory = local_source ? paths::ResolveWorkspaceRootPath(app, chat) : std::filesystem::path{};
		if (local_source && (UpdatesSvnFirst(app.settings, chat, local_directory) || (app.settings.git_auto_worktree && chat.workspace_isolation_kind == paths::kPendingGitWorktreeIsolationKind)))
			if (const vcs_choice::Decision decision = vcs_choice::Decide(app.settings, local_directory); decision.follow == vcs_choice::Follow::Undecided)
				return {WorktreeLaunchPreparationState::Failed, vcs_choice::UndecidedRefusal(vcs_choice::UndecidedMessage(*decision.conflict)), {}};
		if (app.worktree_operation_chat_ids.contains(chat.id)) return {WorktreeLaunchPreparationState::Failed, "Wait for the chat's workspace operation to finish.", {}};
		if (app.data_root.empty()) return {WorktreeLaunchPreparationState::Failed, "Chat storage is unavailable.", {}};
		const ExecutionHost* remote_host = remote_workspace ? execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id) : nullptr;
		if (remote_workspace && (!remote_host || remote_host->runner_protocol_version < 3 || !remote::CanAttemptRunnerConnection(*remote_host)))
		{
			// Isolation is never dropped silently. The host record names the installed helper and changes only when UAM installs one,
			// so this is re-evaluated on every attempt and clears as soon as the helper is updated.
			const std::string label = remote_host ? strings::NonEmptyOrFallback(strings::Trim(remote_host->label), remote_host->id) : std::string();
			return {WorktreeLaunchPreparationState::Failed, !remote_host ? "This chat's SSH host no longer exists, so its isolated worktree cannot be prepared."
			    : remote_host->runner_protocol_version > 0 && remote_host->runner_protocol_version < 3
			    ? "The SSH helper on " + label + " is too old for isolated worktrees; update it, then retry."
			    : "The SSH helper on " + label + " is not ready for isolated worktrees; install or reconnect it, then retry.", {}};
		}
		if (remote_workspace && chat.svn_update_pending)
			return {WorktreeLaunchPreparationState::Failed, "SSH worktree preparation does not support SVN.", {}};
		if (UpdatesSvnFirst(app.settings, chat, local_directory))
		{
			const std::filesystem::path checkout = SvnCheckoutRoot(paths::NormalizeExistingOrAbsolutePath(paths::ResolveWorkspaceRootPath(app, chat)));
			if (!checkout.empty())
				for (const auto& [id, operation] : app.worktree_launch_preparations)
					if (id != chat.id && operation->lease && operation->follows != vcs_choice::kGit && operation->svn_enabled && operation->svn_update_before_chat && operation->original.svn_update_pending &&
					    SvnCheckoutRoot(paths::PathFromUtf8(operation->resolved_source)) == checkout)
						return {WorktreeLaunchPreparationState::Pending, {}, {}};
		}
		const std::shared_ptr<WorkspaceLeaseGate::Lease> lease = app.worktree_retention_gate.TryAcquireMutation();
		if (!lease) return {WorktreeLaunchPreparationState::Pending, {}, {}};
		const std::shared_ptr<WorktreeLaunchPreparationTask> task = std::make_shared<WorktreeLaunchPreparationTask>();
		task->data_root = app.data_root;
		task->original = CaptureVcsChatContext(chat);
		task->original.created_at = chat.created_at;
		task->original.metadata_incarnation = chat.metadata_incarnation;
		task->original.native_session_id = chat.native_session_id;
		task->original.agent_run_id = chat.agent_run_id;
		task->original.goal_owner_chat_id = chat.goal_owner_chat_id;
		task->original.temporary_parent_chat_id = chat.temporary_parent_chat_id;
		task->original.title = chat.title;
		task->original.uam_agent_id = chat.uam_agent_id;
		task->original.workspace_base_ref = chat.workspace_base_ref;
		task->resolved_source = paths::Utf8PathString(paths::ResolveWorkspaceRootPath(app, chat));
		task->base_branch = app.settings.git_default_base_branch;
		task->pull_before_chat = app.settings.git_pull_before_chat;
		task->git_enabled = app.settings.git_enabled;
		task->automatic_worktree = app.settings.git_auto_worktree;
		task->snapshot_svn = app.settings.git_snapshot_svn;
		task->snapshot_plain_folders = app.settings.git_snapshot_plain_folders;
		task->svn_enabled = app.settings.svn_enabled;
		task->svn_update_before_chat = app.settings.svn_update_before_chat;
		if (!remote_workspace) CaptureFollows(app.settings, *task);
		task->update_only = snapshot_disabled || chat.workspace_isolation_kind != paths::kPendingGitWorktreeIsolationKind || !task->git_enabled || !task->automatic_worktree;
		task->explicit_create = remote_workspace && explicit_create;
		if (remote_host)
		{
			task->remote_host = *remote_host;
			task->remote_host_lease = app.remote_vcs_operation_leases_by_host_id[chat.execution_host_id].Hold();
			task->worker_deadline = std::chrono::steady_clock::now() + kRemotePreparationDeadline;
		}
		task->lease = lease;
		task->receipt_file = task->data_root / ".worktree-launch" / (hashing::Hex64(hashing::Fnv1a64(chat.id)) + "-" + time::SteadyEpochNanosecondsTokenNow() + ".json");
		AppSettings settings;
		settings.git_enabled = app.settings.git_enabled;
		settings.svn_enabled = app.settings.svn_enabled;
		settings.svn_update_before_chat = app.settings.svn_update_before_chat;
		settings.git_auto_worktree = app.settings.git_auto_worktree;
		settings.git_snapshot_svn = app.settings.git_snapshot_svn;
		settings.git_snapshot_plain_folders = app.settings.git_snapshot_plain_folders;
		settings.git_default_base_branch = app.settings.git_default_base_branch;
		settings.git_pull_before_chat = app.settings.git_pull_before_chat;
		settings.svn_git_mirror_workspaces = app.settings.svn_git_mirror_workspaces;
		settings.vcs_workspace_choices = app.settings.vcs_workspace_choices;
		if (remote_host) settings.execution_hosts = {*remote_host};
		ChatSession metadata = task->original;
		metadata.workspace_directory = task->resolved_source;
		if (remote_workspace && paths::IsGitWorktreeIsolated(chat))
		{
			ChatSession source = task->original;
			source.workspace_isolation_kind.clear();
			source.workspace_worktree_directory.clear();
			metadata.workspace_directory = paths::Utf8PathString(paths::ResolveWorkspaceRootPath(app, source));
		}
		std::vector<ChatSession> live_chats;
		live_chats.reserve(app.chats.size());
		for (const ChatSession& other : app.chats) live_chats.push_back(CaptureVcsChatContext(other));
		std::packaged_task<PreparedLaunchWorktree()> worker([task, explicit_create, live_chats = std::move(live_chats), root = task->data_root, settings = std::move(settings), metadata = std::move(metadata), cancellation = task->cancellation, lease = lease]() mutable
		{
			// The packaged_task keeps its captures until thread exit, after the future is ready; release the lease when the body returns (#647).
			const std::shared_ptr<WorkspaceLeaseGate::Lease> held_lease = std::move(lease);
			AppState snapshot;
			snapshot.data_root = root;
			snapshot.settings = std::move(settings);
			if (task->remote_host)
			{
				GitWorktreeOperationResult operation = PrepareRemoteLaunch(snapshot, metadata, task);
				if (!operation.ok) return PreparedLaunchWorktree{std::move(operation), std::move(metadata)};
				// Reference admission runs on the owner, which alone sees live runtimes, queues and saves.
				auto ledger = AgentRunLedger::LoadAllReadOnly(root);
				// An orphaned record still names a chat that may use this folder.
				std::ranges::move(ledger.orphans, std::back_inserter(ledger.runs));
				return PreparedLaunchWorktree{std::move(operation), std::move(metadata), ChatRepository::LoadLocalChatSummariesReadOnly(root), std::move(ledger.runs), ledger.errors.empty()};
			}
			std::string update_error;
			if (UpdatesSvnFirst(snapshot.settings, metadata, paths::PathFromUtf8(metadata.workspace_directory)) &&
			    !PrepareSvnUpdate(root, metadata, false, update_error, cancellation->get_token()))
				return PreparedLaunchWorktree{GitWorktreeOperationResult{.message = update_error}, std::move(metadata)};
			metadata.svn_update_pending = false;
			if (task->update_only)
			{
				if (metadata.workspace_isolation_kind == paths::kPendingGitWorktreeIsolationKind) metadata.workspace_isolation_kind.clear();
				return PreparedLaunchWorktree{GitWorktreeOperationResult{.ok = true}, std::move(metadata)};
			}
			const nlohmann::json policy = {{"version", 1}, {"requestedSource", metadata.workspace_directory}, {"baseBranch", snapshot.settings.git_default_base_branch},
			    {"pullBeforeChat", snapshot.settings.git_pull_before_chat}, {"gitEnabled", snapshot.settings.git_enabled},
			    {"automaticWorktree", snapshot.settings.git_auto_worktree},
			    {"snapshotSvn", snapshot.settings.git_snapshot_svn}, {"snapshotPlainFolders", snapshot.settings.git_snapshot_plain_folders}, {"follows", task->follows},
			    {"baseOverride", metadata.git_base_branch_override ? nlohmann::json(*metadata.git_base_branch_override) : nlohmann::json(nullptr)}};
			bool recovered = false;
			std::shared_ptr<const platform::PublishedFileChangeWitness> resumed_intent;
			GitWorktreeOperationResult recovery;
			std::string recovery_notice;
			const bool uses_original_folder = !explicit_create && !metadata.git_base_branch_override && PlainFolderHoldsGitRepositories(snapshot, metadata);
			if (!RecoverOwnedWorkspace(root, live_chats, metadata, policy, uses_original_folder, task->receipt_file, recovered, resumed_intent, recovery.message, recovery_notice, cancellation->get_token()))
			{
				if (recovery.message.empty()) recovery.message = "Could not verify who owns the interrupted workspace, so it was kept.";
				return PreparedLaunchWorktree{std::move(recovery), std::move(metadata)};
			}
			if (recovered)
			{
				recovery.ok = true;
				return PreparedLaunchWorktree{std::move(recovery), std::move(metadata)};
			}
			if (uses_original_folder)
			{
				metadata.workspace_isolation_kind.clear();
				GitWorktreeOperationResult original{.ok = true};
				original.status.warning = "This folder contains Git repositories, so the chat works in the original folder instead of a copy.";
				if (!recovery_notice.empty()) original.status.warning += " " + recovery_notice;
				return PreparedLaunchWorktree{std::move(original), std::move(metadata)};
			}
			const GitWorktreeIntentRecorder record = [root, receipt = task->receipt_file, policy, id = metadata.id, created = metadata.created_at, witness = std::move(resumed_intent)](const GitWorktreeCreationIntent& intent, std::string& error) mutable
			{
				if (witness && !witness->Current()) { error = "Workspace records changed before preparation, so its files were kept."; return false; }
				if (!RecordIntent(root, receipt, id, created, policy, intent, error)) return false;
				witness = platform::PublishedFileChangeWitness::Capture(receipt);
				if (!witness) { error = "Workspace ownership journal could not be retained after preparation."; return false; }
				return true;
			};
			GitWorktreeOperationResult operation = IsolationProviderFor(snapshot, metadata).PrepareIsolation(snapshot, metadata, record, cancellation->get_token());
			// Tell the user where a kept leftover went, alongside any warning of the new creation.
			if (operation.ok && !recovery_notice.empty())
				operation.status.warning = operation.status.warning.empty() ? recovery_notice : operation.status.warning + " " + recovery_notice;
			return PreparedLaunchWorktree{std::move(operation), std::move(metadata)};
		});
		task->worker = worker.get_future();
		app.worktree_launch_preparations.emplace(chat.id, task);
		app.worktree_operation_chat_ids.insert(chat.id);
		try { uam::platform::StartBackgroundThread(std::move(worker)).detach(); }
		catch (const std::exception&)
		{
			app.worktree_launch_preparations.erase(chat.id);
			app.worktree_operation_chat_ids.erase(chat.id);
			return {WorktreeLaunchPreparationState::Failed, "Could not start workspace preparation.", {}};
		}
		return {WorktreeLaunchPreparationState::Pending, {}, task->cancellation};
	}
}
