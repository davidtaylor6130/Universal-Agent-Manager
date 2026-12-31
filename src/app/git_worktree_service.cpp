#include "app/managed_subagent_control_service.h"
#include <nlohmann/json.hpp>
#include "app/git_worktree_service.h"
#include "app/chat_domain_service.h"
#include "app/worktree_launch_preparation_service.h"

#include "app/provider_resolution_service.h"
#include "app/svn_history.h"
#include "app/vcs_commit_service.h"
#include "app/vcs_command.h"
#include "common/chat/chat_repository.h"
#include "common/chat/native_chat_identity.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/platform/platform_services.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/terminal/terminal_identity.h"
#include "common/utils/env_utils.h"
#include "common/utils/hash_utils.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/io_utils.h"
#include "common/utils/shell_escape.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"
#include "common/vcs/git_command.h"
#include "common/config/vcs_workspace_choices.h"
#include "app/svn_git_mirror_service.h"
#include "remote/runner_client.h"

#include <array>
#include <atomic>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <optional>
#include <chrono>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <set>
#include <stdexcept>
#include <vector>

namespace uam
{
	GitTurnRollbackSnapshot CaptureGitTurnRollbackSnapshot(const ChatSession& chat, int message_index)
	{
		GitTurnRollbackSnapshot snapshot;
		snapshot.chat_id = chat.id;
		snapshot.native_identity_key = uam::chat_identity::NativeIdentityKeyForHistoryImport(chat);
		snapshot.provider_id = chat.provider_id;
		snapshot.execution_host_id = chat.execution_host_id;
		snapshot.workspace_directory = chat.workspace_directory;
		snapshot.workspace_isolation_kind = chat.workspace_isolation_kind;
		snapshot.workspace_source_directory = chat.workspace_source_directory;
		snapshot.workspace_base_ref = chat.workspace_base_ref;
		snapshot.workspace_branch_name = chat.workspace_branch_name;
		snapshot.workspace_worktree_directory = chat.workspace_worktree_directory;
		snapshot.updated_at = chat.updated_at;
		snapshot.message_count = chat.messages_loaded ? chat.messages.size() : chat.persisted_message_count;
		snapshot.persisted_messages_digest = snapshot.updated_at + ":" + std::to_string(snapshot.message_count);
		snapshot.message_index = message_index;
		if (chat.messages_loaded && message_index >= 0 && message_index < static_cast<int>(chat.messages.size()))
		{
			snapshot.checkpoint_sha = chat.messages[message_index].checkpoint_sha;
			snapshot.checkpoint_parent_sha = chat.messages[message_index].checkpoint_parent_sha;
		}
		return snapshot;
	}

	bool MatchesGitTurnRollbackSnapshot(const ChatSession& chat, const GitTurnRollbackSnapshot& snapshot)
	{
		const std::size_t message_count = chat.messages_loaded ? chat.messages.size() : chat.persisted_message_count;
		return chat.id == snapshot.chat_id &&
		    uam::chat_identity::NativeIdentityKeyForHistoryImport(chat) == snapshot.native_identity_key &&
		    chat.provider_id == snapshot.provider_id &&
		    chat.execution_host_id == snapshot.execution_host_id &&
		    chat.workspace_directory == snapshot.workspace_directory &&
		    chat.workspace_isolation_kind == snapshot.workspace_isolation_kind &&
		    chat.workspace_source_directory == snapshot.workspace_source_directory &&
		    chat.workspace_base_ref == snapshot.workspace_base_ref &&
		    chat.workspace_branch_name == snapshot.workspace_branch_name &&
		    chat.workspace_worktree_directory == snapshot.workspace_worktree_directory &&
		    chat.updated_at == snapshot.updated_at && message_count == snapshot.message_count &&
		    chat.updated_at + ":" + std::to_string(message_count) == snapshot.persisted_messages_digest &&
		    (snapshot.checkpoint_sha.empty() ||
		     (!chat.messages_loaded || (snapshot.message_index >= 0 &&
		      snapshot.message_index < static_cast<int>(chat.messages.size()) &&
		      chat.messages[snapshot.message_index].checkpoint_sha == snapshot.checkpoint_sha &&
		      chat.messages[snapshot.message_index].checkpoint_parent_sha == snapshot.checkpoint_parent_sha)));
	}

	namespace
	{
		/// The turn has no checkpoint left, and a branch from here on starts at the commit the worktree went back to.
		void RecordTurnRollback(ChatSession& chat, const int message_index, const std::string& checkpoint_sha, const std::string& head_sha)
		{
			chat.messages[message_index].checkpoint_sha.clear();
			chat.messages[message_index].checkpoint_parent_sha.clear();
			for (std::size_t index = static_cast<std::size_t>(message_index); index < chat.messages.size(); ++index)
				if (chat.messages[index].workspace_head_sha == checkpoint_sha) chat.messages[index].workspace_head_sha = head_sha;
		}
	}

	bool ApplyGitTurnRollbackSnapshot(ChatSession& live_chat, const GitTurnRollbackSnapshot& before,
	                                  const ChatSession& persisted_after, const std::string& checkpoint_sha, const std::string& head_sha)
	{
		if (checkpoint_sha.empty() || !MatchesGitTurnRollbackSnapshot(live_chat, before) ||
		    persisted_after.messages_loaded || persisted_after.id != before.chat_id ||
		    uam::chat_identity::NativeIdentityKeyForHistoryImport(persisted_after) != before.native_identity_key ||
		    persisted_after.provider_id != before.provider_id ||
		    persisted_after.execution_host_id != before.execution_host_id ||
		    persisted_after.workspace_directory != before.workspace_directory ||
		    persisted_after.workspace_isolation_kind != before.workspace_isolation_kind ||
		    persisted_after.workspace_source_directory != before.workspace_source_directory ||
		    persisted_after.workspace_base_ref != before.workspace_base_ref ||
		    persisted_after.workspace_branch_name != before.workspace_branch_name ||
		    persisted_after.workspace_worktree_directory != before.workspace_worktree_directory ||
		    persisted_after.persisted_message_count != before.message_count ||
		    persisted_after.persisted_messages_digest != persisted_after.updated_at + ":" +
		        std::to_string(persisted_after.persisted_message_count))
			return false;

		if (live_chat.messages_loaded)
		{
			if (before.message_index < 0 || before.message_index >= static_cast<int>(live_chat.messages.size()) ||
			    live_chat.messages[before.message_index].checkpoint_sha != checkpoint_sha)
				return false;
			RecordTurnRollback(live_chat, before.message_index, checkpoint_sha, head_sha);
		}
		else if (!live_chat.messages.empty())
		{
			return false;
		}

		live_chat.updated_at = persisted_after.updated_at;
		live_chat.persisted_message_count = persisted_after.persisted_message_count;
		live_chat.persisted_messages_digest = persisted_after.persisted_messages_digest;
		return true;
	}

	namespace
	{
		using vcs_command::CommandOutputAndError;
		using vcs_command::CommandOutputAndErrorOr;
		using vcs_command::CommandSucceeded;
		using vcs_command::GitPathList;
		using vcs_command::GitRawChange;
		using vcs_command::IsGitObjectId;
		using vcs_command::kVcsCommandTimeoutMs;
		using vcs_command::RunCommand;
		constexpr std::uintmax_t kMaxManagedSnapshotBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
		constexpr std::size_t kMaxManagedSnapshotFiles = 100000;
		constexpr std::string_view kRemoteWorkspaceUnsupported =
		    "Local Git worktrees are unavailable for remote workspaces.";

		struct SnapshotFile
		{
			std::filesystem::path source;
			std::filesystem::path relative;
			std::uintmax_t size = 0;
			std::filesystem::file_time_type modified_at;
			std::filesystem::path link_target;
			bool directory_link = false;
		};

		std::string BuildGitCommandInDirectory(const std::filesystem::path& cwd, const std::string& args)
		{
			return uam::vcs::HardenedGitShellCommandInDirectory(cwd, args);
		}

		bool GitCommand(const std::filesystem::path& cwd, const std::string& args, std::string* error_out = nullptr, std::stop_token stop_token = {})
		{
			if (error_out != nullptr)
			{
				error_out->clear();
			}

			const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(cwd, args), kVcsCommandTimeoutMs, stop_token);
			if (CommandSucceeded(result))
			{
				return true;
			}

			if (error_out != nullptr)
			{
				*error_out = CommandOutputAndError(result);
			}
			return false;
		}

		bool GitOutput(const std::filesystem::path& cwd, const std::string& args, std::string* output_out, std::string* error_out = nullptr, std::stop_token stop_token = {})
		{
			if (output_out != nullptr)
			{
				output_out->clear();
			}
			if (error_out != nullptr)
			{
				error_out->clear();
			}

			const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(cwd, args), kVcsCommandTimeoutMs, stop_token);
			if (!CommandSucceeded(result))
			{
				if (error_out != nullptr)
				{
					*error_out = CommandOutputAndError(result);
				}
				return false;
			}
			if (output_out != nullptr)
			{
				*output_out = uam::strings::Trim(result.output);
			}
			return true;
		}

		/// A Git command that may reach a server but never prompts or runs user hooks; the environment affects only this child command.
		std::string UnattendedGitCommand(const std::filesystem::path& repository, const std::string& arguments)
		{
#if defined(_WIN32)
			const std::string environment = "set \"GIT_TERMINAL_PROMPT=0\" && set \"GIT_ASKPASS=\" && set \"SSH_ASKPASS=\" && set \"SSH_ASKPASS_REQUIRE=never\" && set \"GIT_SSH_COMMAND=ssh -oBatchMode=yes -oStrictHostKeyChecking=yes\" && ";
			const std::string hooks = "NUL";
#else
			const std::string environment = "GIT_TERMINAL_PROMPT=0 GIT_ASKPASS='' SSH_ASKPASS='' SSH_ASKPASS_REQUIRE=never GIT_SSH_COMMAND='ssh -oBatchMode=yes -oStrictHostKeyChecking=yes' ";
			const std::string hooks = "/dev/null";
#endif
			return environment + BuildGitCommandInDirectory(repository, "-c credential.interactive=false -c core.askPass= -c core.hooksPath=" + uam::shell::EscapeArg(hooks) + " " + arguments);
		}

		bool PullCheckedOutBase(const std::filesystem::path& repository, const std::string& configured_base, std::string& error, std::string& warning, std::stop_token stop)
		{
			std::string branch, tracking, dirty;
			if (!GitOutput(repository, "symbolic-ref --quiet --short HEAD", &branch, &error, stop))
			{ error = "Pull before chat needs a checked-out branch; check one out or turn off Pull before first chat."; return false; }
			const std::string local_ref = "refs/heads/" + branch;
			if (!GitOutput(repository, "for-each-ref --format=" + uam::shell::EscapeArg("%(refname):%(upstream)") +
			    " -- " + uam::shell::EscapeArg(local_ref), &tracking, &error, stop)) return false;
			const std::string tracking_prefix = local_ref + ":";
			if (tracking.empty())
			{
				const ProcessExecutionResult reference = RunCommand(BuildGitCommandInDirectory(repository,
				    "show-ref --verify --quiet " + uam::shell::EscapeArg(local_ref)), kVcsCommandTimeoutMs, stop);
				// An unborn symbolic branch has no ref or upstream; worktree creation still validates its base commit.
				if (!reference.timed_out && !reference.canceled && reference.exit_code == 1 && uam::strings::Trim(reference.output).empty()) return true;
			}
			if (!tracking.starts_with(tracking_prefix) || tracking.find('\n') != std::string::npos)
			{ error = "Pull before chat could not verify local branch tracking metadata."; return false; }
			// Pull is optional for a local-only branch. A failed Git lookup never authorizes this bypass.
			if (uam::strings::Trim(tracking.substr(tracking_prefix.size())).empty()) return true;
			if (!configured_base.empty() && configured_base != branch)
			{ error = "Local copy is on " + branch + ", not " + configured_base + "."; return false; }
			const auto checked_output = [&](const std::string& arguments, std::string& output)
			{
				const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(repository, arguments), kVcsCommandTimeoutMs, stop);
				if (stop.stop_requested() || !CommandSucceeded(result) || result.output_truncated || !result.error.empty())
				{ error = CommandOutputAndErrorOr(result, "Could not verify whether optional pull is safe."); return false; }
				output = strings::Trim(result.output);
				return true;
			};
			if (!checked_output("status --porcelain --untracked-files=no", dirty)) return false;
			if (!dirty.empty())
			{
				warning = "Pull was skipped because the source has uncommitted changes, which were kept but not copied.";
				return true;
			}
			for (const std::string_view marker : {"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "rebase-merge", "rebase-apply", "sequencer"})
			{
				std::string path;
				if (!checked_output("rev-parse --path-format=absolute --git-path " + uam::shell::EscapeArg(std::string(marker)), path) || path.empty()) return false;
				std::error_code marker_error;
				const auto status = std::filesystem::symlink_status(paths::PathFromUtf8(path), marker_error);
				if (marker_error && marker_error != std::errc::no_such_file_or_directory)
				{ error = "Could not inspect the source Git operation state before optional pull."; return false; }
				if (!marker_error && std::filesystem::exists(status))
				{
					warning = "Pull was skipped because a Git operation is in progress in the source, which was left untouched.";
					return true;
				}
			}
			// Automatic preparation never prompts or runs user hooks.
			const std::string command = UnattendedGitCommand(repository, "pull --ff-only --no-rebase --no-autostash --recurse-submodules=no");
			const ProcessExecutionResult result = RunCommand(command, kVcsCommandTimeoutMs, stop);
			if (!CommandSucceeded(result))
			{ error = CommandOutputAndErrorOr(result, "Pull before chat failed; no chat workspace was created."); return false; }
			return true;
		}

		bool IsVerifiedUnbornRepository(const std::filesystem::path& repository, std::stop_token stop)
		{
			std::string symbolic;
			if (!GitOutput(repository, "symbolic-ref --quiet HEAD", &symbolic, nullptr, stop) ||
			    !symbolic.starts_with("refs/heads/") || symbolic.size() <= 11 || symbolic.find('\n') != std::string::npos) return false;
			const auto absent = [&](const std::string& arguments)
			{
				const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(repository, arguments), kVcsCommandTimeoutMs, stop);
				return !stop.stop_requested() && !result.timed_out && !result.canceled && !result.output_truncated &&
				    result.exit_code == 1 && result.output.empty() && result.error.empty();
			};
			if (!absent("show-ref --verify --quiet " + shell::EscapeArg(symbolic)) ||
			    !absent("rev-parse --verify --quiet HEAD^{commit}")) return false;
			std::string again;
			return GitOutput(repository, "symbolic-ref --quiet HEAD", &again, nullptr, stop) && again == symbolic;
		}

		std::filesystem::path EffectiveSourceWorkspace(const AppState& app, const ChatSession& chat)
		{
			if (uam::paths::HasGitWorktreeSource(chat))
			{
				return PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(uam::strings::Trim(chat.workspace_source_directory));
			}

			ChatSession source_chat = chat;
			source_chat.workspace_isolation_kind.clear();
			source_chat.workspace_worktree_directory.clear();
			return uam::paths::ResolveWorkspaceRootPath(app, source_chat);
		}

		/// True when the chat works with SVN. Where Git files claim the source too, an isolated chat keeps the system its
		/// copy was made from and any other chat follows the saved choice.
		bool ChatUsesSvn(const AppState& app, const ChatSession& chat)
		{
			const std::filesystem::path source = EffectiveSourceWorkspace(app, chat);
			if (!uam::paths::FindNearestVcsRoot(source).svn) return false;
			const vcs_choice::Follow follow = vcs_choice::Decide(app.settings, source).follow;
			if (follow == vcs_choice::Follow::NoConflict) return true;
			return uam::paths::IsGitWorktreeIsolated(chat) ? DescribeLocalSnapshotSource(app, chat) == LocalSnapshotSourceKind::Svn : vcs_choice::FollowsSvn(follow);
		}

		enum class LocalSnapshotSource { Unknown, Git, Svn, Plain };

		/// Stricter than the default probe: does not follow links, counts bare repositories, ignores empty .git folders,
		/// and stops with an unknown result when a marker's status cannot be read, so such a source is never treated as plain.
		paths::VcsMarkers ProbeSnapshotSourceMarkers(const std::filesystem::path& directory)
		{
			paths::VcsMarkers found;
			bool markers[5]{};
			std::filesystem::file_status git_status;
			const char* names[] = {".git", "HEAD", "objects", "refs", "config"};
			for (std::size_t index = 0; index < 5; ++index)
			{
				std::error_code error;
				const std::filesystem::file_status status = std::filesystem::symlink_status(directory / names[index], error);
				if (error && error != std::errc::no_such_file_or_directory) { found.stop = true; return found; }
				markers[index] = std::filesystem::exists(status);
				if (index == 0) git_status = status;
			}
			// An empty .git directory is not a repository to Git either, so it must not turn every folder below it
			// into one. An unreadable one keeps strict Git validation and its metadata error.
			if (markers[0] && std::filesystem::is_directory(git_status))
			{
				std::error_code error;
				markers[0] = !std::filesystem::is_empty(directory / ".git", error) || error;
			}
			// Broken Git markers and bare repositories must retain normal Git validation.
			if (markers[0] || (markers[1] && markers[2]) || ((markers[1] || markers[2]) && markers[3] && markers[4])) { found.git = true; return found; }
			std::error_code error;
			const std::filesystem::file_status status = std::filesystem::symlink_status(directory / ".svn", error);
			if (error && error != std::errc::no_such_file_or_directory) { found.stop = true; return found; }
			found.svn = std::filesystem::exists(status);
			return found;
		}

		LocalSnapshotSource ClassifyLocalSnapshotSource(const std::filesystem::path& source)
		{
			std::error_code source_error;
			const std::filesystem::path physical = std::filesystem::canonical(source, source_error);
			if (source_error || !paths::IsDirectoryNoThrow(physical)) return LocalSnapshotSource::Unknown;
			// Any enclosing Git repository outranks an SVN marker nearer the source; FollowedSnapshotSource applies the saved choice.
			const paths::NearestVcsRoot nearest = paths::FindNearestVcsRoot(physical, paths::VcsRootKinds::GitOnly, &ProbeSnapshotSourceMarkers);
			if (nearest.stop) return LocalSnapshotSource::Unknown;
			if (nearest.git) return LocalSnapshotSource::Git;
			return nearest.svn ? LocalSnapshotSource::Svn : LocalSnapshotSource::Plain;
		}

		/// What a new copy of `source` is made from: the followed system where both Git and SVN files claim the folder.
		LocalSnapshotSource FollowedSnapshotSource(const AppSettings& settings, const std::filesystem::path& source)
		{
			const LocalSnapshotSource found = ClassifyLocalSnapshotSource(source);
			return found == LocalSnapshotSource::Git && vcs_choice::FollowsSvn(vcs_choice::Decide(settings, source).follow) ? LocalSnapshotSource::Svn : found;
		}

		std::filesystem::path WorktreeRootForChat(const AppState& app, const std::filesystem::path& source_root, const std::string& relative_name)
		{
			const std::string normalized_source_root = uam::paths::NormalizedPortablePathString(source_root);
			const std::string repo_key = uam::hashing::Hex64(uam::hashing::Fnv1a64(normalized_source_root));
			const std::filesystem::path root = app.data_root / "worktrees" / repo_key;
			return relative_name.empty() ? root : root / uam::paths::PathFromUtf8(relative_name);
		}

		/// Keeps Git's Windows administrative path within its startup limit without changing the branch ref.
		bool PhysicalWorktreeRootForChat(const AppState& app, const std::filesystem::path& source_root,
		    const std::string& relative_name, std::filesystem::path& path, std::string& error)
		{
			path = WorktreeRootForChat(app, source_root, relative_name);
#if defined(_WIN32)
			constexpr std::size_t kMaxGitAdministrativePathBytes = 220;
			// Git checks GIT_DIR on its real path (8.3 aliases and junctions expanded), so budget that spelling.
			std::error_code canonical_error;
			std::filesystem::path absolute = std::filesystem::weakly_canonical(uam::paths::AbsolutePathNoThrow(path), canonical_error);
			if (canonical_error) absolute = uam::paths::AbsolutePathNoThrow(path);
			if (uam::paths::Utf8PathString(absolute / ".git").size() > kMaxGitAdministrativePathBytes)
			{
				const std::filesystem::path parent = absolute.parent_path();
				const std::size_t fixed_bytes = uam::paths::Utf8PathString(parent / "x" / ".git").size() - 1;
				const std::string digest = uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(relative_name));
				// At least one readable byte, a separator and the complete stable digest must fit.
				if (fixed_bytes + 1 + 1 + digest.size() > kMaxGitAdministrativePathBytes)
				{
					error = "The data directory path is too long for a Windows Git worktree; choose a shorter one.";
					return false;
				}
				std::string leaf = uam::paths::Utf8PathString(path.filename());
				std::size_t length = std::min(leaf.size(), kMaxGitAdministrativePathBytes - fixed_bytes - 1 - digest.size());
				while (length > 0 && length < leaf.size() && (static_cast<unsigned char>(leaf[length]) & 0xc0) == 0x80) --length;
				if (length == 0)
				{
					error = "The data directory path is too long for the worktree name; choose a shorter one.";
					return false;
				}
				leaf.resize(length);
				path = path.parent_path() / uam::paths::PathFromUtf8(leaf + "-" + digest);
			}
#endif
			return true;
		}

		std::filesystem::path ManagedRepositoryRoot(const AppState& app, const std::filesystem::path& source_root, const std::string& chat_id)
		{
			const std::string normalized_source_root = uam::paths::NormalizedPortablePathString(source_root);
			const std::string repo_key = uam::hashing::Hex64(uam::hashing::Fnv1a64(normalized_source_root));
			return app.data_root / "worktrees" / repo_key / ("managed-repository-" + uam::hashing::Hex64(uam::hashing::Fnv1a64(chat_id)));
		}

		bool PathIsWithin(const std::filesystem::path& candidate, const std::filesystem::path& parent)
		{
			const std::filesystem::path normalized_candidate = uam::paths::AbsolutePathNoThrow(candidate).lexically_normal();
			const std::filesystem::path normalized_parent = uam::paths::AbsolutePathNoThrow(parent).lexically_normal();
			auto candidate_part = normalized_candidate.begin();
			for (auto parent_part = normalized_parent.begin(); parent_part != normalized_parent.end(); ++parent_part, ++candidate_part)
			{
				if (candidate_part == normalized_candidate.end() || *candidate_part != *parent_part)
				{
					return false;
				}
			}
			return true;
		}

		/// `<data root>/worktrees/<hex key>/managed-repository-<hex key>`: a plain-folder snapshot that UAM owns. Keys drop leading zeros.
		bool IsManagedSnapshotRepository(const std::filesystem::path& data_root, const std::filesystem::path& repository)
		{
			const auto is_key = [](const std::string& value) { return !value.empty() && value.size() <= 16 && value.find_first_not_of("0123456789abcdef") == std::string::npos; };
			const std::string name = uam::paths::Utf8PathString(repository.filename());
			constexpr std::string_view prefix = "managed-repository-";
			std::error_code error;
			return name.starts_with(prefix) && is_key(name.substr(prefix.size())) && is_key(uam::paths::Utf8PathString(repository.parent_path().filename())) &&
			    std::filesystem::equivalent(repository.parent_path().parent_path(), data_root / "worktrees", error) && !error;
		}

		/// Every directory from `path` up to the data root is real; canonical containment alone would accept an internal link.
		bool OwnedAncestorsAreRealDirectories(const std::filesystem::path& path, const std::filesystem::path& data_root)
		{
			const std::filesystem::path root = uam::paths::AbsolutePathNoThrow(data_root).lexically_normal();
			for (std::filesystem::path current = path; ; current = current.parent_path())
			{
				if (!uam::paths::IsDirectoryNoThrow(current) || uam::paths::IsLinkOrReparsePointNoThrow(current)) return false;
				if (current == root) return true;
				if (current == current.parent_path()) return false;
			}
		}

		/// True when `path` contains, is inside or is the same file as any protected path, or that cannot be verified.
		bool OverlapsProtectedPath(const std::filesystem::path& path, const std::vector<std::filesystem::path>& protected_paths)
		{
			const auto missing = [](const std::filesystem::path& place)
			{
				std::error_code error;
				return std::filesystem::status(place, error).type() == std::filesystem::file_type::not_found;
			};
			for (const std::filesystem::path& protected_path : protected_paths)
			{
				if (protected_path.empty()) continue;
				std::error_code reference_error;
				const std::filesystem::path reference = std::filesystem::weakly_canonical(protected_path, reference_error);
				if (reference_error) return true;
				const std::filesystem::path resolved = std::filesystem::canonical(path, reference_error);
				if (reference_error || PathIsWithin(reference, resolved) || PathIsWithin(resolved, reference)) return true;
				// File identity also protects alternate casing on case-insensitive volumes.
				for (const std::pair<std::filesystem::path, std::filesystem::path>& pair :
				    {std::make_pair(reference, resolved), std::make_pair(resolved, reference)})
				{
					for (std::filesystem::path parent = pair.first; ; parent = parent.parent_path())
					{
						if (std::filesystem::equivalent(parent, pair.second, reference_error)) return true;
						// A Mac reports a missing file as not supported, like one it could not read, so its status tells which it was.
						if (reference_error && reference_error != std::errc::no_such_file_or_directory && !missing(parent) && !missing(pair.second)) return true;
						reference_error.clear();
						if (parent == parent.parent_path()) break;
					}
				}
			}
			return false;
		}

		bool IsExcludedSnapshotPath(const std::filesystem::path& relative)
		{
			for (const std::filesystem::path& part : relative)
			{
				const std::string name = uam::strings::ToLowerAscii(uam::paths::Utf8PathString(part));
				if (name == ".git" || name == ".svn" || name == ".hg" || name == ".uam")
				{
					return true;
				}
			}
			return false;
		}

		bool HasUnsafeSnapshotName(const std::filesystem::path& relative)
		{
			const std::string value = uam::paths::PortablePathString(relative);
			return value.empty() || relative.is_absolute() || value == ".." || value.starts_with("../") || value.find('\n') != std::string::npos || value.find('\r') != std::string::npos || value.find('\0') != std::string::npos;
		}

		/// svn:ignore and global-ignores items ('I' rows). Fails closed: unknown ignore rules must not copy ignored content.
		bool SvnIgnoredSnapshotPaths(const std::filesystem::path& source_root, std::set<std::filesystem::path>& ignored, std::string& error, std::stop_token stop)
		{
			ignored.clear();
			const ProcessExecutionResult listed = RunSvn(source_root, {"status", "--no-ignore", "--non-interactive", "--", "."}, kVcsCommandTimeoutMs, stop);
			// svn exits 0 with only a warning (e.g. W155007 "not a working copy"); that status is incomplete too.
			if (!CommandSucceeded(listed) || listed.output_truncated || listed.output.find("svn: warning: W") != std::string::npos)
			{
				const std::string detail = SvnFailureSummary(listed);
				error = "Could not read the SVN ignore rules, so no managed snapshot was created" + (detail.empty() ? std::string(".") : " (" + detail + ").");
				return false;
			}
			for (const VcsChangedFile& file : ParseSvnStatusOutput(listed.output, paths::Utf8PathString(source_root)))
				if (file.status.front() == 'I') ignored.insert(paths::PathFromUtf8(file.path).lexically_normal());
			return true;
		}

		/// A nested Git repository's ignored items (.venv, node_modules, build output) inside a plain-folder snapshot.
		/// Git owns its ignore rules. A nested folder Git cannot read as a repository (broken or foreign-owned) is
		/// copied whole as before and listed in unreadable; an incomplete listing fails closed.
		bool AddNestedGitIgnoredPaths(const std::filesystem::path& directory, const std::filesystem::path& relative, std::set<std::filesystem::path>& ignored,
		    std::vector<std::filesystem::path>& unreadable, std::string& error)
		{
			std::error_code ec;
			const auto marker = std::filesystem::symlink_status(directory / ".git", ec);
			if (marker.type() == std::filesystem::file_type::not_found || ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) return true;
			// Git ignores an empty .git folder, as the source classifier does.
			if (!ec && std::filesystem::is_directory(marker) && std::filesystem::is_empty(directory / ".git", ec) && !ec) return true;
			// The nested repository's config is source content; the hardened builder keeps its monitor, hooks and pager off.
			const auto listed = ec ? ProcessExecutionResult{} : RunCommand(BuildGitCommandInDirectory(directory,
			    "--no-optional-locks ls-files --others --ignored --exclude-standard --directory -z"));
			// ok is false for any non-zero exit; a launch, timeout or capture failure sets error and still fails closed.
			if (!ec && !listed.timed_out && !listed.canceled && !listed.output_truncated && listed.error.empty() && listed.exit_code > 0)
			{ unreadable.push_back(relative); return true; }
			if (!CommandSucceeded(listed) || listed.output_truncated || !listed.error.empty() || (!listed.output.empty() && listed.output.back() != '\0'))
			{
				error = "Could not read the Git ignore rules of nested repository " + paths::PortablePathString(relative) + ", so no managed snapshot was created.";
				return false;
			}
			for (std::size_t start = 0; start < listed.output.size();)
			{
				const std::size_t end = listed.output.find('\0', start);
				std::string entry = listed.output.substr(start, end - start);
				start = end + 1;
				if (entry.ends_with('/')) entry.pop_back();
				const std::filesystem::path item = paths::PathFromUtf8(entry);
				std::error_code item_error;
				// Only prune what exists; a stray diagnostic line can never name a real path.
				if (entry.empty() || std::filesystem::symlink_status(directory / item, item_error).type() == std::filesystem::file_type::not_found) continue;
				if (HasUnsafeSnapshotName(item)) { error = "Source workspace contains an unsafe path."; return false; }
				ignored.insert((relative / item).lexically_normal());
			}
			return true;
		}

		/// SVN's own ignore patterns as Git exclude lines. Fails closed like the listing above.
		bool SvnIgnoreRules(const std::filesystem::path& source_root, std::vector<std::string>& rules, std::string& error, std::stop_token stop)
		{
			rules = SvnIgnoreRulesAsGitExcludes(source_root, {}, [&](const std::vector<std::string>& args)
			{
				if (!error.empty()) return std::string();
				const ProcessExecutionResult result = RunSvn(source_root, args, kVcsCommandTimeoutMs, stop);
				// W200017: no path has the property (svn 1.15 also with -R).
				if (CommandSucceeded(result) && !result.output_truncated) return result.output;
				if (CommandOutputAndError(result).find("W200017") != std::string::npos) return std::string();
				const std::string detail = SvnFailureSummary(result);
				error = "Could not read the SVN ignore rules, so no managed snapshot was created" + (detail.empty() ? std::string(".") : " (" + detail + ").");
				return std::string();
			});
			return error.empty();
		}

		/// One path, exactly, as a Git exclude line.
		std::string ExcludeLine(const std::filesystem::path& path)
		{
			const std::string name = paths::PortablePathString(path);
			const std::size_t kept = name.find_last_not_of(' ') + 1;
			std::string line = "/";
			for (std::size_t index = 0; index < name.size(); ++index)
			{
				const char ch = name[index];
				// Git drops unescaped trailing spaces and treats these characters as globs.
				if (ch == '\\' || ch == '*' || ch == '?' || ch == '[' || index >= kept) line += '\\';
				line += ch;
			}
			return line;
		}

		/// Keeps what SVN ignores untracked in the managed repository, so later checkpoints and ports skip it too: the ignored
		/// items there now and, by pattern, those made later. Runs after the baseline is committed, because SVN's patterns
		/// never apply to a file or folder that is versioned.
		bool WriteSnapshotExcludes(const std::filesystem::path& repository, const std::set<std::filesystem::path>& ignored, const std::vector<std::string>& rules, std::string& error, std::stop_token stop)
		{
			if (ignored.empty() && rules.empty()) return true;
			std::string text;
			for (const std::string& rule : rules) text += rule + "\n";
			for (const std::filesystem::path& path : ignored) text += ExcludeLine(path) + "\n";
			std::error_code ec;
			const std::filesystem::path exclude = repository / ".git" / "info" / "exclude";
			const auto write = [&]
			{
				if (paths::CreateDirectoriesNoThrow(exclude.parent_path(), &ec) && io::WriteTextFile(exclude, WithSvnExceptionList(text))) return true;
				error = "Could not record SVN ignore rules for the managed snapshot.";
				return false;
			};
			if (!write()) return false;
			// Git would skip a new file in a versioned folder whose name matches a pattern; SVN does not.
			const ProcessExecutionResult matched = RunCommand(BuildGitCommandInDirectory(repository, "ls-files --cached --ignored --exclude-standard -z"), kVcsCommandTimeoutMs, stop);
			if (!CommandSucceeded(matched) || matched.output_truncated)
			{
				error = "Could not check SVN ignore rules for the managed snapshot.";
				return false;
			}
			std::set<std::filesystem::path> folders;
			for (const std::string& file : GitPathList(matched.output))
				for (std::filesystem::path folder = paths::PathFromUtf8(file).parent_path(); !folder.empty(); folder = folder.parent_path()) folders.insert(folder);
			if (folders.empty()) return true;
			for (const std::filesystem::path& folder : folders) text += "!" + ExcludeLine(folder) + "/\n";
			return write();
		}

		/// `git clone` does not take a repository's own ignore rules along, so a branched chat's snapshot gets its parent's.
		bool CopySnapshotExcludes(const std::filesystem::path& parent, const std::filesystem::path& repository, std::string& error)
		{
			const std::filesystem::path rules = parent / ".git" / "info" / "exclude";
			if (!uam::paths::PathExistsNoThrow(rules)) return true;
			std::error_code ec;
			if (paths::CreateDirectoriesNoThrow(repository / ".git" / "info", &ec) &&
			    std::filesystem::copy_file(rules, repository / ".git" / "info" / "exclude", std::filesystem::copy_options::overwrite_existing, ec)) return true;
			error = "Could not copy the source chat's ignore rules to the new snapshot.";
			return false;
		}

		/// The folder of the repository a checkout belongs to: its own, or for a linked worktree the one its `.git` file names.
		std::filesystem::path RepositoryOfCheckout(const std::filesystem::path& checkout)
		{
			std::string pointer;
			if (uam::paths::IsDirectoryNoThrow(checkout / ".git")) return checkout;
			if (!io::TryReadTextFile(checkout / ".git", pointer, 64 * 1024) || !pointer.starts_with("gitdir: ")) return {};
			// Git writes a relative name when `worktree.useRelativePaths` is on.
			const std::filesystem::path linked = (checkout / paths::PathFromUtf8(uam::strings::Trim(pointer.substr(8)))).lexically_normal();
			return linked.parent_path().filename() == "worktrees" ? linked.parent_path().parent_path().parent_path() : std::filesystem::path();
		}

		/// The exclude file of a copy of an SVN working copy: SVN's rules, UAM's list of exceptions to them, and what a person or
		/// agent added since. Git takes the last rule that matches, so the added ones win from UAM's list.
		struct SvnExcludeFile
		{
			std::string text, svn_rules, added_rules;
			bool has_list = false;
		};

		bool ReadSvnExcludeFile(const std::filesystem::path& path, SvnExcludeFile& file)
		{
			file = {};
			if (!io::TryReadTextFile(path, file.text, 16 * 1024 * 1024)) return false;
			bool listed = false;
			for (std::size_t start = 0, next = 0; start < file.text.size(); start = next)
			{
				next = std::min(file.text.find('\n', start), file.text.size() - 1) + 1;
				const std::string_view line = std::string_view(file.text).substr(start, next - start);
				const std::string_view rule = line.substr(0, line.find_last_not_of("\r\n") + 1);
				if (!file.has_list && rule == kSvnExceptionsHeading) file.has_list = listed = true;
				else if (listed && rule == kSvnExceptionsEnd) listed = false;
				// A line in UAM's list that UAM did not write is somebody's rule.
				else if (!listed || !rule.starts_with("!/")) (file.has_list ? file.added_rules : file.svn_rules) += line;
			}
			return true;
		}

		/// The person's own ignore list for every repository, where their Git looks for it. Empty without one.
		std::filesystem::path PersonalGitIgnoreFile(const std::filesystem::path& worktree, std::stop_token stop)
		{
			std::string name;
			std::filesystem::path file;
			if (GitOutput(worktree, "config --type=path --get core.excludesFile", &name, nullptr, stop)) file = paths::PathFromUtf8(name);
			else if (const auto config_home = uam::env::GetTrimmedPath("XDG_CONFIG_HOME")) file = *config_home / "git" / "ignore";
			// Git itself names its home folder, which on Windows is not always the profile folder.
			else if (GitOutput(worktree, "-c " + uam::shell::EscapeArg("uam.ignores=~/.config/git/ignore") + " config --type=path --get uam.ignores", &name, nullptr, stop)) file = paths::PathFromUtf8(name);
			if (file.empty()) return {};
			std::error_code ec;
			file = worktree / file;
			return std::filesystem::is_regular_file(file, ec) ? file : std::filesystem::path();
		}
	}

	bool ShowNewFilesOnlyGitIgnores(const std::filesystem::path& worktree, std::string* error_out, std::stop_token stop)
	{
		const std::filesystem::path repository = RepositoryOfCheckout(worktree);
		std::string config;
		if (!IsManagedSnapshotRepository(repository.parent_path().parent_path().parent_path(), repository) || !io::TryReadTextFile(repository / ".git" / "config", config, 64 * 1024) || config.find("\tignorecase = true\n") == std::string::npos) return true;
		const std::filesystem::path info = repository / ".git" / "info", exclude = info / "exclude";
		SvnExcludeFile file;
		if (!uam::paths::PathExistsNoThrow(exclude)) return true;
		const auto failed = [&] { if (error_out != nullptr) *error_out = "Could not check which new files SVN's ignore rules cover."; return false; };
		if (!ReadSvnExcludeFile(exclude, file)) return failed();
		// Without a place for the list it is no copy of an SVN working copy.
		if (!file.has_list) return true;
		const std::string rules = file.svn_rules;
		// The exceptions are found anew each time: a later `build` in the place of an earlier `Build` is ignored again.
		static std::atomic<unsigned> trials{0};
		const std::string number = std::to_string(trials++);
		const std::filesystem::path trial = info / ("exclude.trial-" + number), list = info / ("exclude.list-" + number);
		const auto quoted = [](const std::filesystem::path& path) { return uam::shell::EscapeArg(uam::paths::Utf8PathString(uam::paths::AbsolutePathNoThrow(path))); };
		// Into a file, because the object files of a large project are more than UAM reads from a command.
		const auto ignored = [&](const char* ignore_case, const std::filesystem::path& by, std::vector<std::string>& paths)
		{
			std::string names;
			if (!CommandSucceeded(RunCommand(BuildGitCommandInDirectory(worktree, "--no-optional-locks -c core.ignorecase=" + std::string(ignore_case) +
			    " ls-files --others --ignored --directory -z --exclude-from=" + quoted(by) + " > " + quoted(list)), kVcsCommandTimeoutMs, stop)) ||
			    !io::TryReadTextFile(list, names, 256 * 1024 * 1024)) return false;
			paths = GitPathList(names);
			return true;
		};
		std::string exceptions;
		std::set<std::string> excepted, opened;
		// The outermost folder that has no exception yet, and nothing below it before the next look: Git does not look inside an
		// ignored folder, and what a rule of SVN covers inside it must stay ignored.
		const auto except = [&](const std::string& path)
		{
			for (std::size_t end = path.find('/'); ; end = path.find('/', end + 1))
			{
				const std::string part = path.substr(0, end);
				if (opened.contains(part)) return;
				if (excepted.insert(part).second)
				{
					opened.insert(part);
					std::string line = "!" + ExcludeLine(paths::PathFromUtf8(part));
					// A name can hold a line break, which a rule cannot; `?` stands for any one character.
					std::ranges::replace_if(line, [](const char ch) { return ch == '\n' || ch == '\r'; }, '?');
					exceptions += line + "\n";
					return;
				}
				if (end == std::string::npos || end + 1 == path.size()) return;
			}
		};
		const bool found = [&]
		{
			// UAM's exceptions would win from the person's own list, so what that covers, such as `node_modules`, gets none.
			std::vector<std::string> by_person;
			bool person_read = false;
			// Look again until nothing is new.
			for (std::size_t before = std::string::npos; before != excepted.size();)
			{
				before = excepted.size();
				opened.clear();
				std::vector<std::string> by_git, by_svn;
				if (!io::WriteTextFile(trial, rules + exceptions) || !ignored("true", trial, by_git)) return false;
				if (by_git.empty()) return true;
				if (!ignored("false", trial, by_svn)) return false;
				if (by_git == by_svn) return true;
				if (!person_read)
				{
					const std::filesystem::path personal = PersonalGitIgnoreFile(worktree, stop);
					if (!personal.empty() && !ignored("true", personal, by_person)) return false;
					person_read = true;
				}
				std::set<std::string> stays(by_svn.begin(), by_svn.end());
				stays.insert(by_person.begin(), by_person.end());
				for (const std::string& path : by_git)
				{
					bool covered = stays.contains(path);
					for (std::size_t end = path.find('/'); !covered && end != std::string::npos; end = path.find('/', end + 1)) covered = stays.contains(path.substr(0, end + 1));
					if (!covered) except(path);
				}
			}
			return true;
		}();
		std::error_code ec;
		std::filesystem::remove(trial, ec);
		std::filesystem::remove(list, ec);
		if (!found) return failed();
		// Read again, so a rule that a person or agent added in the meantime stays.
		if (!ReadSvnExcludeFile(exclude, file)) return failed();
		if (!file.has_list) return true;
		const std::string updated = file.svn_rules + std::string(kSvnExceptionsHeading) + "\n" + exceptions + std::string(kSvnExceptionsEnd) + "\n" + file.added_rules;
		return updated == file.text || io::WriteTextFile(exclude, updated) || failed();
	}

	namespace
	{
		/// The settings every managed snapshot repository needs, for a new one and for one cloned from a parent chat's.
		bool ConfigureSnapshotRepository(const std::filesystem::path& repository, std::string& error, std::stop_token stop = {})
		{
			return GitCommand(repository, "config user.email uam@local.invalid", &error, stop) && GitCommand(repository, "config user.name UAM", &error, stop) &&
			    GitCommand(repository, "config core.autocrlf false", &error, stop) && GitCommand(repository, "config core.symlinks true", &error, stop);
		}

		/// Marks a copy made from an SVN working copy, so it stays one when Git files claim its source folder as well.
		bool MarkSvnSnapshot(const std::filesystem::path& repository, std::string& error, std::stop_token stop = {})
		{
			return GitCommand(repository, "config uam.source svn", &error, stop);
		}

		/// True for a copy with that mark, or one on UAM's mirror of the working copy. Reads one small file, no subprocess.
		bool IsSvnSnapshot(const std::filesystem::path& repository)
		{
			std::string config;
			return io::TryReadTextFile(repository / ".git" / "config", config, 64 * 1024) &&
			    (config.find("[remote \"svn\"]") != std::string::npos || config.find("\tsource = svn\n") != std::string::npos);
		}

		/// The folder inside the surrounding repository that a snapshot's patch belongs to, as `git apply` options. Without
		/// it Git skips every file of a patch applied below a repository's own folder and still reports success.
		bool SnapshotPatchFolder(const std::filesystem::path& source, std::string& options, std::string& error)
		{
			options.clear();
			std::string root, folder;
			if (!GitOutput(source, "rev-parse --show-toplevel", &root) || !GitOutput(source, "rev-parse --show-prefix", &folder) || folder.empty()) return true;
			std::error_code ec;
			if (!std::filesystem::equivalent(uam::paths::PathFromUtf8(root) / uam::paths::PathFromUtf8(folder), source, ec) || ec)
			{ error = "The source folder could not be located in the Git repository around it, so nothing was ported."; return false; }
			options = "--directory=" + uam::shell::EscapeArg(folder) + " ";
			return true;
		}

		/// A plain `git rebase` (or `git pull --rebase`) in a chat on the SVN mirror brings pulled SVN revisions in.
		void SetSvnMirrorUpstream(const std::filesystem::path& repository, const std::string& upstream_ref, const std::string& branch)
		{
			(void)GitCommand(repository, "branch --set-upstream-to=" + uam::shell::EscapeArg(upstream_ref.substr(std::string_view("refs/remotes/").size())) + " " + uam::shell::EscapeArg(branch));
		}

		/// skipped_links lists links left out because they leave the workspace; unreadable_repositories lists nested
		/// folders copied whole because Git could not read their ignore rules.
		bool CollectSnapshotFiles(const AppState& app, const std::filesystem::path& source_root, bool source_is_git, std::vector<SnapshotFile>& files, std::string& error,
		    const std::set<std::filesystem::path>& svn_ignored, std::vector<std::filesystem::path>& skipped_links, std::vector<std::filesystem::path>& unreadable_repositories, std::stop_token stop)
		{
			files.clear();
			skipped_links.clear();
			unreadable_repositories.clear();
			error.clear();
			// Nested ignores only prune the walk. The copied .gitignore files keep them untracked in the managed
			// repository; a folder listed whole by --directory must not exclude files an agent adds there later.
			std::set<std::filesystem::path> ignored = svn_ignored;
			if (!uam::paths::IsDirectoryNoThrow(source_root))
			{ error = "The source folder is unavailable; restore it, then retry."; return false; }
			if (!app.data_root.empty() && PathIsWithin(source_root, app.data_root))
			{ error = "Source workspace cannot be inside UAM's managed data directory."; return false; }

			std::error_code root_error;
			const auto physical_source = std::filesystem::canonical(source_root, root_error);
			if (root_error) { error = "Source workspace could not be resolved."; return false; }
			std::uintmax_t total_bytes = 0;
			std::set<std::filesystem::path> collected_paths, inspected_parents;
			const auto collect = [&](const std::filesystem::path& path, const std::filesystem::path& relative, bool* directory = nullptr)
			{
				if (directory) *directory = false;
				if (stop.stop_requested()) { error = "Workspace preparation was canceled."; return false; }
				if (HasUnsafeSnapshotName(relative))
				{ error = "Source workspace contains an unsafe path."; return false; }
				if (IsExcludedSnapshotPath(relative) || (!app.data_root.empty() && PathIsWithin(path, app.data_root))) return true;
				if (!collected_paths.insert(relative).second) return true;
				// A staged path may survive replacement of one of its parent directories.
				// Inspect parents before opening any leaf, including an ignored replacement link.
				for (auto ancestor = relative.parent_path(); !ancestor.empty(); ancestor = ancestor.parent_path())
				{
					// Walk only authored relative ancestors; stored roots may end in a
					// separator or contain ./ without changing the physical workspace.
					const auto parent = source_root / ancestor;
					if (inspected_parents.contains(parent)) break;
					std::error_code parent_error;
					const auto status = std::filesystem::symlink_status(parent, parent_error);
					if (source_is_git && (parent_error == std::errc::no_such_file_or_directory || parent_error == std::errc::not_a_directory)) return true;
					if (parent_error || !std::filesystem::is_directory(status) || paths::IsLinkOrReparsePointNoThrow(parent))
					{
						diagnostics::Write("[Worktree snapshot] Source file parent changed or contains a symbolic link: " + paths::PortablePathString(relative));
						error = "A source folder changed or is a symbolic link, so no snapshot was made.";
						return false;
					}
					inspected_parents.insert(parent);
				}
				std::error_code ec;
				const auto status = std::filesystem::symlink_status(path, ec);
				// Snapshot current working files, not deleted entries left in an unborn index.
				if (source_is_git && (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory || status.type() == std::filesystem::file_type::not_found)) return true;
				if (ec)
				{
					diagnostics::Write("[Worktree snapshot] Failed to inspect source path " + paths::PortablePathString(relative) + ": " + ec.message());
					error = "Could not inspect a source file, so no snapshot was made.";
					return false;
				}
				SnapshotFile file{path, relative};
				if (std::filesystem::is_symlink(status))
				{
					file.link_target = std::filesystem::read_symlink(path, ec);
					if (ec || file.link_target.empty())
					{
						diagnostics::Write("[Worktree snapshot] Source symbolic link cannot be isolated: " + paths::PortablePathString(relative));
						error = "A source symbolic link could not be copied, so no snapshot was made.";
						return false;
					}
					const bool absolute = file.link_target.has_root_name() || file.link_target.has_root_directory();
					const auto resolved = absolute ? std::filesystem::path() : std::filesystem::weakly_canonical(path.parent_path() / file.link_target, ec);
					// Never recreate a link that reaches outside the copy; leave it out and warn instead of failing the
					// whole snapshot (a virtualenv's interpreter link is the common case).
					if (absolute || ec || !PathIsWithin(resolved, physical_source) || IsExcludedSnapshotPath(resolved.lexically_relative(physical_source)) ||
					    (!app.data_root.empty() && PathIsWithin(resolved, app.data_root)))
					{ skipped_links.push_back(relative); return true; }
					// Copy the link node, including a dangling internal link; never open its target.
					file.size = paths::Utf8PathString(file.link_target).size();
					file.directory_link = std::filesystem::is_directory(resolved, ec);
					if (ec && ec != std::errc::no_such_file_or_directory)
					{
						diagnostics::Write("[Worktree snapshot] Could not inspect symbolic link target type: " + paths::PortablePathString(relative));
						error = "Could not inspect a source symbolic link, so no snapshot was made.";
						return false;
					}
				}
				else if (std::filesystem::is_directory(status)) { if (directory) *directory = true; return true; }
				else if (!std::filesystem::is_regular_file(status))
				{
					diagnostics::Write("[Worktree snapshot] Source workspace contains an unsupported file type: " + paths::PortablePathString(relative));
					error = "The source folder contains an unsupported file type, so no snapshot was made.";
					return false;
				}
				else
				{
					file.size = std::filesystem::file_size(path, ec);
					if (!ec) file.modified_at = std::filesystem::last_write_time(path, ec);
					std::ifstream readable(path, std::ios::binary);
					if (ec || !readable)
					{
						diagnostics::Write("[Worktree snapshot] Source file is unreadable: " + paths::PortablePathString(relative));
						error = "A source file could not be read, so no snapshot was made.";
						return false;
					}
				}
				total_bytes += file.size;
				if (files.size() >= kMaxManagedSnapshotFiles || total_bytes > kMaxManagedSnapshotBytes)
				{ error = "Source workspace exceeds the managed snapshot limit (100000 files or 2 GiB)."; return false; }
				files.push_back(std::move(file));
				return true;
			};
			const auto collect_directory = [&](const std::filesystem::path& root)
			{
				std::error_code ec;
				std::filesystem::recursive_directory_iterator it(root, ec), end;
				while (!ec && it != end)
				{
					const auto path = it->path();
					// relative() resolves links and can replace their authored path with their target.
					const auto relative = path.lexically_relative(source_root);
					bool directory = false;
					if (IsExcludedSnapshotPath(relative) || ignored.contains(relative.lexically_normal()) || (!app.data_root.empty() && PathIsWithin(path, app.data_root))) it.disable_recursion_pending();
					// Read a nested repository's ignore rules before descending into it.
					else if (!collect(path, relative, &directory) || (directory && !AddNestedGitIgnoredPaths(path, relative, ignored, unreadable_repositories, error))) return false;
					it.increment(ec);
				}
				if (ec)
				{
					diagnostics::Write("[Worktree snapshot] Failed to enumerate source workspace: " + ec.message());
					error = "Could not list the source folder, so no snapshot was made.";
					return false;
				}
				return true;
			};
			if (source_is_git)
			{
				// Git owns ignore rules, including ignored dependency caches. Preserve staged paths too.
				const auto listed = RunCommand(BuildGitCommandInDirectory(source_root,
				    "--no-optional-locks ls-files --cached --others --exclude-standard --full-name -z -- ."));
				if (!CommandSucceeded(listed) || listed.output_truncated || !listed.error.empty())
				{ error = "Could not enumerate source files for the isolation baseline."; return false; }
				std::set<std::filesystem::path> seen;
				std::size_t start = 0;
				while (start < listed.output.size())
				{
					const auto end = listed.output.find('\0', start);
					if (end == std::string::npos)
					{ error = "Source file enumeration was incomplete."; return false; }
					const auto relative = paths::PathFromUtf8(listed.output.substr(start, end - start));
					if (seen.insert(relative).second)
					{
						bool directory = false;
						// An untracked directory listed whole is a nested repository.
						if (!collect(source_root / relative, relative, &directory) ||
						    (directory && (!AddNestedGitIgnoredPaths(source_root / relative, relative, ignored, unreadable_repositories, error) || !collect_directory(source_root / relative)))) return false;
					}
					start = end + 1;
				}
				return true;
			}
			return collect_directory(source_root);
		}

		bool CopySnapshotFiles(const std::vector<SnapshotFile>& files, const std::filesystem::path& repository, std::string& error, std::stop_token stop)
		{
			std::error_code ec;
			for (const SnapshotFile& file : files)
			{
				if (stop.stop_requested()) { error = "Workspace preparation was canceled."; return false; }
				const std::filesystem::path target = repository / file.relative;
				if (!file.link_target.empty())
				{
					const auto unchanged = [&]()
					{
						std::error_code status_error, target_error;
						return std::filesystem::is_symlink(std::filesystem::symlink_status(file.source, status_error)) && !status_error &&
						    std::filesystem::read_symlink(file.source, target_error) == file.link_target && !target_error;
					};
					if (!unchanged() || !paths::CreateDirectoriesNoThrow(target.parent_path(), &ec))
					{
						diagnostics::Write("[Worktree snapshot] Source symbolic link changed before snapshot: " + paths::PortablePathString(file.relative));
						error = "A source symbolic link changed during the snapshot; try again.";
						return false;
					}
					if (file.directory_link) std::filesystem::create_directory_symlink(file.link_target, target, ec);
					else std::filesystem::create_symlink(file.link_target, target, ec);
					if (ec || !unchanged())
					{
						diagnostics::Write("[Worktree snapshot] Could not preserve source symbolic link: " + paths::PortablePathString(file.relative));
						error = "A source symbolic link could not be copied into the snapshot.";
						return false;
					}
					continue;
				}
				if (!uam::paths::CreateDirectoriesNoThrow(target.parent_path(), &ec) || !std::filesystem::copy_file(file.source, target, std::filesystem::copy_options::none, ec))
				{
					diagnostics::Write("[Worktree snapshot] Failed to snapshot source file " + uam::paths::PortablePathString(file.relative) + ": " + ec.message());
					error = "A source file could not be copied into the snapshot.";
					return false;
				}
				const std::uintmax_t current_size = std::filesystem::file_size(file.source, ec);
				const std::filesystem::file_time_type current_modified_at = std::filesystem::last_write_time(file.source, ec);
				if (ec || current_size != file.size || current_modified_at != file.modified_at)
				{
					diagnostics::Write("[Worktree snapshot] Source changed while its baseline was being created: " + uam::paths::PortablePathString(file.relative));
					error = "Source files changed during the snapshot; try again.";
					return false;
				}
			}
			return true;
		}

		/// Produces a portable path component that is also safe in a Git branch ref.
		std::string WorktreeNameComponent(const std::string& value)
		{
			std::string safe;
			for (const unsigned char ch : uam::strings::Trim(value))
			{
				if (uam::strings::IsAsciiAlnum(ch) || ch >= 128 || ch == '_')
				{
					safe.push_back(ch < 128 ? static_cast<char>(std::tolower(ch)) : static_cast<char>(ch));
				}
				else if (!safe.empty() && safe.back() != '-')
				{
					safe.push_back('-');
				}
			}
			if (safe.size() > 80)
			{
				std::size_t length = 80;
				while ((static_cast<unsigned char>(safe[length]) & 0xc0) == 0x80) --length;
				safe.resize(length);
			}
			while (!safe.empty() && safe.back() == '-') safe.pop_back();
			if (safe == "con" || safe == "prn" || safe == "aux" || safe == "nul" ||
			    (safe.size() == 4 && (safe.starts_with("com") || safe.starts_with("lpt")) &&
			     safe.back() >= '1' && safe.back() <= '9')) safe.insert(0, "chat-");
			return safe;
		}

		/// Uses the chat label, falling back to its ID only when no useful label exists.
		std::string BranchNameForChat(const ChatSession& chat)
		{
			const std::string title = uam::strings::Trim(chat.title);
			const bool placeholder = title == "New Session" || title == "Untitled Chat" ||
			    title == "Untitled chat" || (!chat.created_at.empty() && title == "Chat " + chat.created_at);
			const std::string label = placeholder ? std::string() : WorktreeNameComponent(title);
			return uam::strings::NonEmptyOrFallback(WorktreeNameComponent(chat.uam_agent_id), "agents") + "/" +
			    uam::strings::NonEmptyOrFallback(label, uam::strings::NonEmptyOrFallback(WorktreeNameComponent(chat.id), "chat"));
		}

		std::filesystem::path SavedWorktreesRoot(const std::filesystem::path& data_root) { return data_root / "worktrees" / "saved"; }

		/// Folders that other chats work in, also when nothing is there now: a removed worktree can come back to its place.
		std::set<std::string> WorktreeFoldersOfOtherChats(const AppState& app, const std::string& chat_id, const bool every_chat_in_memory, std::stop_token stop)
		{
			std::set<std::string> folders;
			const auto add = [&](const ChatSession& other)
			{
				if (other.id == chat_id || !uam::paths::IsControllerLocalWorkspace(other)) return;
				for (const std::string* directory : {&other.workspace_worktree_directory, &other.workspace_directory})
					// Only UAM's own folders matter. Resolving others could wait for a drive that is offline.
					if (directory->find("worktrees") != std::string::npos) folders.insert(*directory);
			};
			for (const std::vector<ChatSession>* chats : {&app.chats.items(), &app.excluded_provider_chats, &app.hidden_agent_chat_ownership.chats})
				for (const ChatSession& other : *chats) add(other);
			// Async operation snapshots contain only the target chat; consult persisted metadata too.
			if (!every_chat_in_memory)
				for (const ChatSession& other : ChatRepository::LoadLocalChatSummariesReadOnly(app.data_root, stop)) add(other);
			std::set<std::string> keys;
			for (const std::string& directory : folders) keys.insert(WorktreeFolderKey(uam::paths::PathFromUtf8(directory)));
			return keys;
		}

		/// Avoids filesystem and branch collisions, and places that saved changes or another chat return to, without adding IDs to readable names.
		/// `every_chat_in_memory` is for the app's own state on its own thread, which must not wait for every stored chat to be read.
		bool ChooseWorktreeName(const AppState& app, const std::filesystem::path& source,
		    const std::filesystem::path& repository, const ChatSession& chat, std::string& name,
		    std::filesystem::path& worktree, std::string& error, const bool every_chat_in_memory, std::stop_token stop = {})
		{
			std::string refs;
			if (!GitOutput(repository, "for-each-ref refs/heads", &refs, &error, stop)) return false;
			std::vector<std::string> branches;
			std::istringstream lines(refs);
			std::string ref;
			while (std::getline(lines, ref))
			{
				// Git's default output separates the object fields from the full ref with a tab.
				const std::size_t separator = ref.find('\t');
				const std::string full_ref = separator == std::string::npos ? std::string() : uam::strings::Trim(ref.substr(separator + 1));
				if (!full_ref.starts_with("refs/heads/"))
				{
					error = "Could not read Git branch names for worktree creation.";
					return false;
				}
				branches.push_back(full_ref.substr(std::string_view("refs/heads/").size()));
			}
			const std::string preferred = BranchNameForChat(chat);
			const std::size_t separator = preferred.find('/');
			const std::string agent = preferred.substr(0, separator);
			std::string prefix = agent;
			for (int suffix = 2; suffix < 10000; ++suffix)
			{
				const std::filesystem::path parent = WorktreeRootForChat(app, source, prefix);
				if (std::find(branches.begin(), branches.end(), prefix) == branches.end() &&
				    (!uam::paths::PathExistsNoThrow(parent) || uam::paths::IsDirectoryNoThrow(parent))) break;
				prefix = agent + "-" + std::to_string(suffix);
			}
			const std::string base = prefix + preferred.substr(separator);
			const std::set<std::string> other_chats = WorktreeFoldersOfOtherChats(app, chat.id, every_chat_in_memory, stop);
			const auto awaited = [&](const std::filesystem::path& path)
			{
				const std::string key = WorktreeFolderKey(path);
				return other_chats.contains(key) || uam::paths::PathExistsNoThrow(SavedWorktreesRoot(app.data_root) / key);
			};
			for (int suffix = 1; suffix < 10000; ++suffix)
			{
				name = base + (suffix == 1 ? "" : "-" + std::to_string(suffix));
				if (!PhysicalWorktreeRootForChat(app, source, name, worktree, error)) return false;
				bool collision = uam::paths::PathExistsNoThrow(worktree) ||
				    uam::paths::PathExistsNoThrow(WorktreeRootForChat(app, source, name)) || awaited(worktree);
				for (const std::string& branch : branches)
				{
					if (branch == name || branch.starts_with(name + "/") || name.starts_with(branch + "/")) collision = true;
				}
				if (!collision) return true;
			}
			error = "Could not find an available worktree name for this chat.";
			return false;
		}

		/// Staged attachment copies are chat input, not work to commit. They stay visible to providers, unlike git-ignored files.
		std::string OutsideAttachmentCopies()
		{
			return " -- . " + uam::shell::EscapeArg(":(exclude).UAM/attachments");
		}

		/// An exclude pathspec makes `git add` fail when the folder is itself git-ignored, so stage everything and unstage the copies.
		bool StageOutsideAttachmentCopies(const std::filesystem::path& repo, std::string* error_out, std::stop_token stop_token = {})
		{
			return ShowNewFilesOnlyGitIgnores(repo, error_out, stop_token) && GitCommand(repo, "add -A", error_out, stop_token) && GitCommand(repo, "reset -q -- .UAM/attachments", error_out, stop_token);
		}

		/// Every changed, new or conflicted file that no commit in `repo` holds yet, attachment copies aside.
		bool UncommittedFiles(const std::filesystem::path& repo, std::vector<std::string>& files, std::string& error, std::stop_token stop_token = {})
		{
			const ProcessExecutionResult status = RunCommand(BuildGitCommandInDirectory(repo, "status --porcelain=v1 -z --no-renames --untracked-files=all" + OutsideAttachmentCopies()), kVcsCommandTimeoutMs, stop_token);
			if (!CommandSucceeded(status) || status.output_truncated)
			{
				error = CommandOutputAndErrorOr(status, "Could not read the worktree's uncommitted files.");
				return false;
			}
			// `XY <path>` per entry; `--no-renames` keeps every entry to one path.
			for (const std::string& entry : GitPathList(status.output))
				if (entry.size() > 3) files.push_back(entry.substr(3));
			return true;
		}

		bool IsDirty(const std::filesystem::path& repo, bool* dirty_out, std::string* error_out = nullptr, std::stop_token stop_token = {}, const std::string& pathspec = {})
		{
			if (dirty_out != nullptr)
			{
				*dirty_out = false;
			}

			std::string status;
			if (!ShowNewFilesOnlyGitIgnores(repo, error_out, stop_token)) return false;
			// Named, so `status.showUntrackedFiles=no` in the user's own Git settings never hides new files.
			if (!GitOutput(repo, "status --porcelain --untracked-files=normal" + pathspec, &status, error_out, stop_token))
			{
				return false;
			}
			if (dirty_out != nullptr)
			{
				*dirty_out = !uam::strings::IsBlank(status);
			}
			return true;
		}

		/// Git only warns about a folder it cannot open, so a status that lists nothing does not show what such a folder holds.
		/// A stopped check counts as unreadable: nothing may be removed on its account.
		bool HasUnreadableFolder(const std::filesystem::path& directory, std::stop_token stop_token = {})
		{
			std::error_code error;
			for (std::filesystem::recursive_directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error))
				if (stop_token.stop_requested()) return true;
			return static_cast<bool>(error);
		}

		bool FilesHaveSameContents(const std::filesystem::path& lhs, const std::filesystem::path& rhs)
		{
			std::error_code ec;
			const bool lhs_exists = uam::paths::PathExistsNoThrow(lhs);
			const bool rhs_exists = uam::paths::PathExistsNoThrow(rhs);
			if (lhs_exists != rhs_exists)
			{
				return false;
			}
			if (!lhs_exists)
			{
				return true;
			}
			if (!std::filesystem::is_regular_file(lhs, ec) || ec || !std::filesystem::is_regular_file(rhs, ec) || ec)
			{
				return false;
			}
			if (std::filesystem::file_size(lhs, ec) != std::filesystem::file_size(rhs, ec) || ec)
			{
				return false;
			}
			std::ifstream left(lhs, std::ios::binary);
			std::ifstream right(rhs, std::ios::binary);
			char left_buffer[8192];
			char right_buffer[8192];
			while (left && right)
			{
				left.read(left_buffer, sizeof(left_buffer));
				right.read(right_buffer, sizeof(right_buffer));
				if (left.gcount() != right.gcount() || !std::equal(left_buffer, left_buffer + left.gcount(), right_buffer))
				{
					return false;
				}
			}
			return left.eof() && right.eof();
		}

		/// `git diff` against `args` as one entry per path, never shortened by a rename, a quoted name or a submodule setting.
		bool GitRawDiff(const std::filesystem::path& repository, const std::string& args, std::vector<GitRawChange>& changes, std::string& error)
		{
			const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(repository, "-c diff.relative=false diff --raw --no-renames --no-abbrev -z --ignore-submodules=none " + args));
			if (!CommandSucceeded(result) || result.output_truncated)
			{
				error = result.output_truncated ? "The chat's changes are too many to port as one patch." : CommandOutputAndErrorOr(result, "Git could not list the chat's changes.");
				return false;
			}
			changes = vcs_command::ParseGitRawDiff(result.output);
			return true;
		}

		/// Where the chat's branch and the source folder's branch last shared a commit: everything after it on the chat's
		/// side is the chat's own work. The commit the chat started from is not used, as the source may lack it or have moved on.
		bool SharedPortBase(const std::filesystem::path& source, const std::filesystem::path& worktree, std::string& base, std::string& error, std::stop_token stop = {})
		{
			std::string source_sha;
			if (!GitOutput(source, "rev-parse HEAD", &source_sha, &error, stop)) return false;
			if (GitOutput(worktree, "merge-base " + uam::shell::EscapeArg(source_sha) + " HEAD", &base, &error, stop) && IsGitObjectId(base)) return true;
			if (error.empty()) error = "The chat's branch and the source folder's branch share no commit, so its changes cannot be ported back.";
			return false;
		}

		/// Replaces a file's text in place, so its permissions stay.
		bool RewriteFile(const std::filesystem::path& path, const std::string& text)
		{
			std::ofstream file(path, std::ios::binary | std::ios::trunc);
			file << text;
			file.close();
			return !file.fail();
		}

		/// A source file whose expanded SVN keywords are contracted while the patch applies, as the mirror stores them.
		struct ContractedSourceFile
		{
			std::filesystem::path path;
			std::string original;
			std::string contracted;
		};

		/// True when the source file still holds what the chat's branch started from, read from Git: an SVN mirror's
		/// repository has no checked-out copy to compare with.
		bool SourceMatchesMirror(const std::filesystem::path& repository, const std::filesystem::path& source, const GitRawChange& change, std::vector<ContractedSourceFile>& contracted)
		{
			const std::filesystem::path path = source / uam::paths::PathFromUtf8(change.path);
			std::error_code ec;
			const std::filesystem::file_status status = std::filesystem::symlink_status(path, ec);
			if (!std::filesystem::exists(status)) return status.type() == std::filesystem::file_type::not_found && change.old_mode == "000000";
			if (change.old_mode == "000000") return false;
			const bool link = change.old_mode == "120000";
			if (link != std::filesystem::is_symlink(status) || (!link && !std::filesystem::is_regular_file(status))) return false;
			// By object id first, so a file too large to capture still compares.
			std::string id;
			if (!link && GitOutput(repository, "hash-object --no-filters -- " + uam::shell::EscapeArg(uam::paths::Utf8PathString(path)), &id) && id == change.old_id) return true;
			const ProcessExecutionResult stored = RunCommand(BuildGitCommandInDirectory(repository, "cat-file blob " + uam::shell::EscapeArg(change.old_id)));
			if (link) return CommandSucceeded(stored) && uam::paths::PortablePathString(std::filesystem::read_symlink(path, ec)) == stored.output && !ec;
			const ProcessExecutionResult keywords = RunSvn(source, {"propget", "svn:keywords", "--non-interactive", "--", change.path + "@"}, kVcsCommandTimeoutMs);
			ContractedSourceFile file{path, {}, {}};
			if (!CommandSucceeded(stored) || !CommandSucceeded(keywords) || !uam::io::TryReadTextFile(path, file.original)) return false;
			file.contracted = file.original;
			if (!ContractSvnKeywords(file.contracted, keywords.output) || file.contracted != stored.output) return false;
			contracted.push_back(std::move(file));
			return true;
		}

		bool ManagedSourceHasConflicts(const std::filesystem::path& repository, const std::filesystem::path& source, const std::vector<GitRawChange>& changes, const bool mirror, std::vector<ContractedSourceFile>& contracted, std::string& error)
		{
			for (const GitRawChange& change : changes)
			{
				const std::filesystem::path relative = uam::paths::PathFromUtf8(change.path);
				if (HasUnsafeSnapshotName(relative) || IsExcludedSnapshotPath(relative))
				{
					diagnostics::Write("[Worktree port] Chat changes contain an unsafe path: " + change.path);
					error = "The chat changes include an unsafe file path.";
					return true;
				}
				if (mirror ? !SourceMatchesMirror(repository, source, change, contracted) : !FilesHaveSameContents(repository / relative, source / relative))
				{
					error = "Source changed after the isolation baseline at " + uam::paths::PortablePathString(relative) + "; resolve that conflict before porting.";
					return true;
				}
			}
			return false;
		}

		/// The folders `tree` tracks files in, or the submodules it names.
		bool TrackedFolders(const std::filesystem::path& worktree, const std::string& tree, const bool submodules, std::vector<std::string>& folders)
		{
			const ProcessExecutionResult listed = RunCommand(BuildGitCommandInDirectory(worktree, "ls-tree -r -d -z " + uam::shell::EscapeArg(tree)));
			if (!CommandSucceeded(listed) || listed.output_truncated) return false;
			for (const std::string& entry : GitPathList(listed.output))
			{
				// `<mode> <type> <id>\t<path>`
				const std::size_t tab = entry.find('\t');
				if (tab != std::string::npos && entry.starts_with(GitRawChange::kSubmoduleMode) == submodules) folders.push_back(entry.substr(tab + 1));
			}
			return true;
		}

		/// Names what a patch cannot carry: nested repositories and submodule work. Empty when the staged changes are complete.
		std::string UnportableWork(const std::filesystem::path& worktree, const std::vector<GitRawChange>& staged, const bool snapshot)
		{
			std::vector<GitRawChange> unstaged;
			std::string error;
			// Everything is staged by now, so what still differs is work inside a submodule.
			if (!GitRawDiff(worktree, "-- . " + uam::shell::EscapeArg(":(exclude).UAM/attachments"), unstaged, error)) return error;
			std::set<std::string> names;
			for (const GitRawChange& change : staged) if (change.Submodule()) names.insert(change.path);
			for (const GitRawChange& change : unstaged) names.insert(change.path);
			// A repository made in a folder whose files are tracked here looks like ordinary edits to Git.
			std::string tree;
			std::vector<std::string> folders;
			if (!GitOutput(worktree, "write-tree", &tree, &error) || !TrackedFolders(worktree, tree, false, folders)) return error.empty() ? "The worktree could not be checked for nested repositories." : error;
			for (const std::string& folder : folders) if (uam::paths::PathExistsNoThrow(worktree / uam::paths::PathFromUtf8(folder) / ".git")) names.insert(folder);
			if (names.empty()) return {};
			return "The worktree has nested repositories or submodule changes that a patch cannot carry: " + vcs_command::NameSome({names.begin(), names.end()}) +
			    ". Nothing was ported and the worktree was kept. Move a nested repository out of the worktree" +
			    (snapshot ? ", then try again." : "; for submodule changes, commit them and port with Merge or Squash.");
		}

		/// What a port leaves behind: ignored files the source folder does not already hold, submodule folders with anything
		/// in them, whose own branches and files Git does not list, and commits that only a branch or stash removed with the
		/// worktree holds. False when they could not be listed.
		bool WorkNotPorted(const std::filesystem::path& worktree, const std::filesystem::path& source, const std::string& branch, const std::string& base, const bool snapshot, std::vector<std::string>& left)
		{
			const ProcessExecutionResult ignored = RunCommand(BuildGitCommandInDirectory(worktree, "ls-files --others --ignored --exclude-standard --directory --no-empty-directory -z"));
			if (!CommandSucceeded(ignored) || ignored.output_truncated) return false;
			// UAM puts copies of chat input and provider setup here; anything else in the folder counts.
			const auto uam_copy = [](const std::string& path)
			{
				return std::ranges::any_of(std::array{".UAM/attachments/", ".UAM/attached-skills/", ".UAM/provider-setup/", ".UAM/context/"}, [&](const std::string_view folder) { return path.starts_with(folder); });
			};
			std::error_code ec;
			for (const std::string& path : GitPathList(ignored.output))
			{
				if (path == ".UAM/")
				{
					for (std::filesystem::directory_iterator it(worktree / ".UAM", ec), end; !ec && it != end; it.increment(ec))
						if (const std::string child = path + uam::paths::Utf8PathString(it->path().filename()); !uam_copy(child + "/")) left.push_back(child);
					if (ec) return false;
					continue;
				}
				const std::filesystem::path relative = uam::paths::PathFromUtf8(path);
				if (!uam_copy(path) && !(uam::paths::PathExistsNoThrow(source / relative) && FilesHaveSameContents(worktree / relative, source / relative))) left.push_back(path);
			}
			std::vector<std::string> submodules;
			if (!TrackedFolders(worktree, "HEAD", true, submodules)) return false;
			for (const std::string& path : submodules)
			{
				const std::filesystem::directory_iterator content(worktree / uam::paths::PathFromUtf8(path), ec);
				if (!ec && content != std::filesystem::directory_iterator()) left.push_back(path);
			}
			// A snapshot's repository goes with its worktree; a real one only loses the chat's own branch.
			if (!snapshot && branch.empty()) return true;
			std::string refs;
			if (!GitOutput(worktree, "for-each-ref --no-merged=HEAD " + (snapshot ? std::string("refs/heads refs/stash") : uam::shell::EscapeArg("refs/heads/" + branch)), &refs)) return false;
			std::istringstream lines(refs);
			for (std::string line; std::getline(lines, line);)
			{
				// `<id> <type>\t<ref>`
				constexpr std::string_view heads = "refs/heads/";
				const std::string ref = uam::strings::Trim(line.substr(std::min(line.size(), line.find('\t') + 1)));
				// A branch still at the commit the chat started from, such as a snapshot's own, holds none of its work.
				if (ref.empty() || line.starts_with(base + " ")) continue;
				left.push_back(ref.starts_with(heads) ? "branch " + ref.substr(heads.size()) : "stashed changes");
			}
			return true;
		}

		/// Local files in the source folder that stand where the patch needs a folder, or in a folder it turns into a file.
		/// Git's own check passes over both, and applying then stops half-way with files already removed.
		std::vector<std::string> FilesInPatchWay(const std::filesystem::path& source, const std::vector<GitRawChange>& changes)
		{
			std::set<std::string> removed, in_the_way;
			for (const GitRawChange& change : changes) if (change.new_mode == "000000") removed.insert(change.path);
			std::error_code ec;
			for (const GitRawChange& change : changes)
			{
				if (change.new_mode == "000000") continue;
				for (std::size_t slash = change.path.find('/'); slash != std::string::npos; slash = change.path.find('/', slash + 1))
				{
					const std::string parent = change.path.substr(0, slash);
					const std::filesystem::file_status status = std::filesystem::symlink_status(source / uam::paths::PathFromUtf8(parent), ec);
					if (std::filesystem::is_directory(status)) continue;
					if (std::filesystem::exists(status) && !removed.contains(parent)) in_the_way.insert(parent);
					break;
				}
				const std::filesystem::path target = source / uam::paths::PathFromUtf8(change.path);
				if (!std::filesystem::is_directory(std::filesystem::symlink_status(target, ec))) continue;
				for (std::filesystem::recursive_directory_iterator it(target, ec), end; !ec && it != end; it.increment(ec))
				{
					const std::string inside = uam::paths::PortablePathString(it->path().lexically_relative(source));
					if (!std::filesystem::is_directory(it->symlink_status(ec)) && !removed.contains(inside)) in_the_way.insert(inside);
				}
			}
			return {in_the_way.begin(), in_the_way.end()};
		}

		bool SaveChat(AppState& app, const ChatSession& chat, std::string* error_out)
		{
			const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
			if (!ProviderRuntime::SaveHistory(provider, app.data_root, chat))
			{
				if (error_out != nullptr)
				{
					*error_out = uam::strings::NonEmptyOrFallback(app.status_line, "Failed to persist chat worktree metadata.");
				}
				return false;
			}
			return true;
		}

		std::filesystem::path PatchPathForChat(const AppState& app, const std::string& chat_id)
		{
			return app.data_root / "worktrees" / "patches" / (chat_id + "-" + uam::time::SystemEpochMicrosecondsTokenNow() + ".patch");
		}

		std::filesystem::path TrimmedPathOrEmpty(std::string_view value)
		{
			const std::string_view trimmed = uam::strings::TrimAsciiView(value);
			return trimmed.empty() ? std::filesystem::path() : uam::paths::PathFromUtf8(trimmed);
		}

		std::filesystem::path SourcePathFromStatusOrChat(const AppState& app, const ChatSession& chat, const GitWorktreeStatus& status)
		{
			const std::filesystem::path source_directory = TrimmedPathOrEmpty(status.source_directory);
			return source_directory.empty() ? EffectiveSourceWorkspace(app, chat) : source_directory;
		}

		std::filesystem::path WorktreePathFromStatus(const GitWorktreeStatus& status)
		{
			return TrimmedPathOrEmpty(status.worktree_directory);
		}

		std::string BranchNameFromStatusOrChat(const GitWorktreeStatus& status, const ChatSession& chat)
		{
			return uam::strings::NonEmptyOrFallback(uam::strings::Trim(status.branch_name), uam::strings::Trim(chat.workspace_branch_name));
		}

		/** Refuse destructive mutations while another local chat references this worktree. */
		bool RefuseSharedWorktreeMutation(const AppState& app, const ChatSession& chat,
		    const std::filesystem::path& worktree, std::string* error_out, bool family_cleanup = false)
		{
			if (worktree.empty()) return false;
			const auto family = family_cleanup ? app.worktree_cleanup_family : nullptr;
			if (family && (!ManagedSubagentControlService::WorktreeFamilyContains(*family, chat) ||
			    !ManagedSubagentControlService::ValidateWorktreeFamily(*family, error_out)))
			{
				if (error_out && error_out->empty()) *error_out = "Cleanup candidate no longer matches its admitted family.";
				return true;
			}

			std::error_code physical_error;
			const std::filesystem::path physical = std::filesystem::weakly_canonical(worktree, physical_error);
			if (physical_error)
			{
				if (error_out != nullptr) *error_out = "Could not verify worktree references; its files were left untouched.";
				return true;
			}
			const auto references_worktree = [&](const ChatSession& other)
			{
				if (other.id == chat.id || !uam::paths::IsControllerLocalWorkspace(other)) return false;
				if (family && ManagedSubagentControlService::WorktreeFamilyContains(*family, other)) return false;
				for (const std::string* directory : {&other.workspace_directory, &other.workspace_worktree_directory, &other.workspace_source_directory})
				{
					if (directory->empty()) continue;
					std::error_code reference_error;
					const std::filesystem::path reference = std::filesystem::weakly_canonical(uam::paths::PathFromUtf8(*directory), reference_error);
					if (reference_error) continue;
					if (PathIsWithin(reference, physical)) return true;
				}
				return false;
			};
			// Async operation snapshots contain only the target chat; consult persisted metadata too.
			const std::vector<ChatSession> persisted = ChatRepository::LoadLocalChatSummariesReadOnly(app.data_root);
			if ((family && std::ranges::any_of(family->UnrelatedReferences(), references_worktree)) ||
			    std::any_of(app.chats.begin(), app.chats.end(), references_worktree) ||
			    std::any_of(persisted.begin(), persisted.end(), references_worktree))
			{
				if (error_out != nullptr) *error_out = "Another chat uses this worktree, so its files and branch were left untouched.";
				return true;
			}
			return false;
		}

		/// Git's administrative backlink proves ownership even after checkout changes the path's original branch label.
		bool VerifiedBranchSelectionWorkspace(const AppState& app, const ChatSession& chat, std::filesystem::path& worktree, std::string& error)
		{
			if (!app.settings.git_enabled || !paths::IsControllerLocalWorkspace(chat) || !paths::IsGitWorktreeIsolated(chat) ||
			    chat.imported_read_only || !chat.agent_run_id.empty() || !chat.goal_owner_chat_id.empty() || !chat.temporary_parent_chat_id.empty())
			{ error = "Choose an editable local Git worktree."; return false; }
			error = "Could not verify the linked worktree ownership.";
			const std::filesystem::path source = EffectiveSourceWorkspace(app, chat);
			if (ChatUsesSvn(app, chat)) { error = "Branch switching is unavailable for SVN."; return false; }
			const ChatFolder* folder = ChatDomainService().FindFolderById(app, chat.folder_id);
			std::error_code ec;
			const std::filesystem::path original = std::filesystem::canonical(source, ec);
			if (ec || !folder || std::filesystem::canonical(paths::PathFromUtf8(folder->directory), ec) != original || ec)
			{ error = "The Git source no longer matches the chat workspace."; return false; }
			worktree = paths::AbsolutePathNoThrow(paths::PathFromUtf8(chat.workspace_worktree_directory)).lexically_normal();
			const std::filesystem::path bucket = paths::AbsolutePathNoThrow(WorktreeRootForChat(app, source, "")).lexically_normal();
			if (worktree == bucket || !PathIsWithin(worktree, bucket))
			{ error = "The worktree is outside its owned repository directory."; return false; }
			for (std::filesystem::path current = worktree; ; current = current.parent_path())
			{
				if (paths::IsLinkOrReparsePointNoThrow(current) || !paths::IsDirectoryNoThrow(current))
				{ error = "The worktree ownership path changed."; return false; }
				if (current == paths::AbsolutePathNoThrow(app.data_root).lexically_normal()) break;
				if (current == current.parent_path()) return false;
			}
			const std::filesystem::path marker = worktree / ".git";
			if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(marker, ec)) || ec || paths::IsLinkOrReparsePointNoThrow(marker))
			{ error = "The workspace is not an owned linked Git worktree."; return false; }
			std::string common, expected_common, admin, top, actual_branch;
			if (!GitOutput(worktree, "rev-parse --path-format=absolute --git-common-dir", &common, &error) ||
			    !GitOutput(source, "rev-parse --path-format=absolute --git-common-dir", &expected_common, &error) ||
			    !GitOutput(worktree, "rev-parse --absolute-git-dir", &admin, &error) ||
			    !GitOutput(worktree, "rev-parse --show-toplevel", &top, &error) ||
			    !GitOutput(worktree, "symbolic-ref --quiet --short HEAD", &actual_branch, &error)) return false;
			const std::filesystem::path common_path = std::filesystem::canonical(paths::PathFromUtf8(common), ec);
			if (ec) return false;
			const std::filesystem::path expected_path = std::filesystem::canonical(paths::PathFromUtf8(expected_common), ec);
			if (ec) return false;
			const std::filesystem::path top_path = std::filesystem::canonical(paths::PathFromUtf8(top), ec);
			if (ec) return false;
			const std::filesystem::path physical_worktree = std::filesystem::canonical(worktree, ec);
			if (ec || common_path != expected_path || top_path != physical_worktree || actual_branch != chat.workspace_branch_name)
			{ error = "The worktree repository or recorded branch changed."; return false; }
			const std::filesystem::path admin_path = std::filesystem::canonical(paths::PathFromUtf8(admin), ec);
			if (ec || admin_path.parent_path() != common_path / "worktrees" || paths::IsLinkOrReparsePointNoThrow(paths::PathFromUtf8(admin))) return false;
			const std::filesystem::path backlink = admin_path / "gitdir";
			if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(backlink, ec)) || ec ||
			    paths::IsLinkOrReparsePointNoThrow(backlink) || std::filesystem::file_size(backlink, ec) > 8192 || ec) return false;
			const std::filesystem::path back_path = std::filesystem::canonical(paths::PathFromUtf8(strings::Trim(io::ReadTextFile(backlink))), ec);
			if (ec) return false;
			const std::filesystem::path marker_path = std::filesystem::canonical(marker, ec);
			if (ec || back_path != marker_path) { error = "The Git administrative backlink changed."; return false; }
			error.clear();
			return true;
		}

		bool OriginalWorktreeBranchPath(const AppState& app, const std::filesystem::path& source,
		    const std::filesystem::path& worktree, const std::string& branch, const std::string& chat_id)
		{
			std::filesystem::path physical;
			std::string error;
			const std::filesystem::path actual = paths::AbsolutePathNoThrow(worktree).lexically_normal();
			if (actual == paths::AbsolutePathNoThrow(WorktreeRootForChat(app, source, chat_id)).lexically_normal()) return false;
			return actual == paths::AbsolutePathNoThrow(WorktreeRootForChat(app, source, branch)).lexically_normal() ||
			    (PhysicalWorktreeRootForChat(app, source, branch, physical, error) && actual == paths::AbsolutePathNoThrow(physical).lexically_normal());
		}

		struct LinkedWorktree
		{
			std::filesystem::path path;
			std::string branch;
			bool locked = false;
			bool prunable = false;
		};

		bool ListLinkedWorktrees(const std::filesystem::path& repository, std::vector<LinkedWorktree>& linked, std::stop_token stop)
		{
			linked.clear();
			std::string text;
			if (!GitOutput(repository, "worktree list --porcelain", &text, nullptr, stop)) return false;
			std::istringstream lines(text);
			std::string line;
			while (std::getline(lines, line))
			{
				if (!line.empty() && line.back() == '\r') line.pop_back();
				if (line.starts_with("worktree ")) linked.push_back({paths::PathFromUtf8(line.substr(9)), {}, false, false});
				else if (linked.empty()) continue;
				else if (line.starts_with("branch ")) linked.back().branch = line.substr(7);
				else if (line == "locked" || line.starts_with("locked ")) linked.back().locked = true;
				else if (line == "prunable" || line.starts_with("prunable ")) linked.back().prunable = true;
			}
			return true;
		}

		bool SamePhysicalPath(const std::filesystem::path& left, const std::filesystem::path& right)
		{
			std::error_code left_error, right_error;
			const std::filesystem::path a = std::filesystem::weakly_canonical(left, left_error);
			const std::filesystem::path b = std::filesystem::weakly_canonical(right, right_error);
			return !left_error && !right_error && uam::paths::NormalizedPortablePathString(a) == uam::paths::NormalizedPortablePathString(b);
		}

		/// Removes a worktree UAM owns, its files and its Git record. Git drops its record even when one file cannot be deleted,
		/// or is stopped after `.git` is gone; either way it refuses the folder from then on, so UAM finishes what is left.
		bool RemoveOwnedWorktree(const std::filesystem::path& data_root, const std::filesystem::path& repository, const std::filesystem::path& worktree, std::string* error_out)
		{
			const std::string remove = "worktree remove --force " + uam::shell::EscapeArg(uam::paths::Utf8PathString(worktree));
			std::string error;
			if (GitCommand(repository, remove, &error)) return true;
			if (error_out != nullptr) *error_out = error;
			const std::filesystem::path root = uam::paths::AbsolutePathNoThrow(data_root / "worktrees").lexically_normal();
			const std::filesystem::path folder = uam::paths::AbsolutePathNoThrow(worktree).lexically_normal();
			if (folder == root || !PathIsWithin(folder, root) || !OwnedAncestorsAreRealDirectories(folder, data_root)) return false;
			std::vector<LinkedWorktree> linked;
			if (!ListLinkedWorktrees(repository, linked, {})) return false;
			const bool listed = std::ranges::any_of(linked, [&](const LinkedWorktree& known) { return SamePhysicalPath(known.path, folder); });
			// A folder whose `.git` still leads to a repository is a worktree of another one, or one Git refuses for its own reason.
			const std::filesystem::path marker = folder / ".git";
			std::error_code ec;
			const std::filesystem::file_status marker_status = std::filesystem::symlink_status(marker, ec);
			if (std::filesystem::exists(marker_status))
			{
				if (listed || !std::filesystem::is_regular_file(marker_status)) return false;
				const std::string link = uam::strings::Trim(uam::io::ReadTextFile(marker));
				if (!link.starts_with("gitdir: ") || uam::paths::PathExistsNoThrow(folder / uam::paths::PathFromUtf8(link.substr(8)))) return false;
			}
			else if (ec && ec != std::errc::no_such_file_or_directory) return false;
			if (!uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(folder, &ec))
			{
				if (error_out != nullptr) *error_out = "Could not delete " + uam::paths::PortablePathString(folder) + ": " + ec.message();
				return false;
			}
			// With the folder gone, Git accepts dropping a record it still had. Pruning instead would also drop the user's own
			// worktrees on a disk that is not connected.
			return !listed || GitCommand(repository, remove, error_out);
		}

		bool IsInState(const std::filesystem::path& worktree, const std::string& state);
		bool MoveWorktreeAside(const std::filesystem::path& data_root, const std::filesystem::path& repository, const std::filesystem::path& worktree,
		    const std::function<bool(const std::filesystem::path&)>& unchanged, std::filesystem::path& tombstone, std::stop_token stop);

		/// Returns the chat to its source folder and removes its worktree, or with `keep_worktree` leaves the worktree and its
		/// branch on disk for the files only it holds. With `answered_state`, what the person was shown and agreed to lose, only a worktree
		/// still in that state is removed, and its branch stays.
		bool ClearWorktreeIsolation(AppState& app, ChatSession& chat, const GitWorktreeStatus& status, std::string* error_out,
		    const std::function<void(GitWorktreeCleanupStage)>& observe, const bool keep_worktree = false, const std::string& answered_state = {})
		{
			const bool keep_branch = !answered_state.empty();
			std::filesystem::path tombstone;
			const std::filesystem::path source = SourcePathFromStatusOrChat(app, chat, status);
			const std::filesystem::path repository = status.managed_repository ? ManagedRepositoryRoot(app, source, chat.id) : source;
			const std::filesystem::path worktree = WorktreePathFromStatus(status);
			const std::filesystem::path managed_root = app.data_root / "worktrees";
			if (RefuseSharedWorktreeMutation(app, chat, worktree, error_out, true)) return false;

			if (status.managed_repository && !PathIsWithin(repository, managed_root))
			{
				if (error_out != nullptr)
				{
					*error_out = "Refusing to remove a managed repository outside UAM's data directory.";
				}
				return false;
			}

			// Ordinary callers need a durable retry association before removing files.
			// Family workers already retain a validated primary and summary revision.
			if (!app.worktree_cleanup_family && !SaveChat(app, chat, error_out))
			{
				return false;
			}

			ChatSession cleared_chat = chat;
			cleared_chat.workspace_isolation_kind.clear();
			cleared_chat.workspace_source_directory.clear();
			cleared_chat.workspace_base_ref.clear();
			cleared_chat.workspace_branch_name.clear();
			cleared_chat.workspace_worktree_directory.clear();
			cleared_chat.updated_at = uam::time::TimestampNow();
			// Preserve the saved association until Git has completed. It is the durable retry
			// authority if cancellation, command failure or conditional publication interrupts cleanup.
			const auto current = [&]
			{
				return !app.worktree_cleanup_family || ManagedSubagentControlService::ValidateWorktreeFamily(*app.worktree_cleanup_family, error_out);
			};
			const auto interrupted = [&]
			{
				if (error_out)
				{
					diagnostics::Write("[Worktree] Discard cleanup was interrupted: " + *error_out);
					*error_out = "Worktree cleanup did not finish and the chat keeps its worktree; retry Discard to finish.";
				}
				return false;
			};
			if (!current()) return false;
			if (observe) observe(GitWorktreeCleanupStage::BeforeWorktreeRemoval);
			if (!current()) return false;
			if (keep_branch && !MoveWorktreeAside(app.data_root, repository, uam::paths::AbsolutePathNoThrow(worktree).lexically_normal(),
			        [&](const std::filesystem::path& moved) { return IsInState(moved, answered_state); }, tombstone, {}))
			{
				if (error_out != nullptr) *error_out = "This worktree is in use or changed since you were asked. It was kept.";
				return false;
			}
			if (!keep_branch && !keep_worktree && !worktree.empty() && uam::paths::PathExistsNoThrow(worktree) &&
			    !RemoveOwnedWorktree(app.data_root, repository, worktree, error_out))
				return interrupted();
			if (observe) observe(GitWorktreeCleanupStage::AfterWorktreeRemoval);
			if (!current()) return interrupted();
			const std::string branch_name = BranchNameFromStatusOrChat(status, chat);
			if (!keep_worktree && !keep_branch && !branch_name.empty() && OriginalWorktreeBranchPath(app, source, worktree, branch_name, chat.id))
			{
				// An already absent owned branch is an idempotent retry, not a reason to hide a
				// different Git error (including a branch checked out by another worktree).
				const auto branch = RunCommand(BuildGitCommandInDirectory(repository, "show-ref --verify --quiet " + uam::shell::EscapeArg("refs/heads/" + branch_name)));
				if (!CommandSucceeded(branch) && (branch.timed_out || branch.canceled || branch.output_truncated || !branch.error.empty() || branch.exit_code != 1))
				{
					if (error_out) *error_out = CommandOutputAndError(branch);
					return interrupted();
				}
				if (CommandSucceeded(branch) && !GitCommand(repository, "branch -D " + uam::shell::EscapeArg(branch_name), error_out)) return interrupted();
			}
			if (observe) observe(GitWorktreeCleanupStage::AfterBranchRemoval);
			if (!current()) return interrupted();
			if (!(app.worktree_cleanup_family ? ManagedSubagentControlService::PublishWorktreeCleanup(*app.worktree_cleanup_family, cleared_chat, error_out) : SaveChat(app, cleared_chat, error_out)))
			{
				if (error_out)
				{
					diagnostics::Write("[Worktree] Discard cleanup finished but the chat could not be saved: " + *error_out);
					*error_out = "Git cleanup finished but the chat could not be saved; check it before retrying Discard.";
				}
				return false;
			}
			if (observe) observe(GitWorktreeCleanupStage::AfterMetadataPublication);
			if (!tombstone.empty()) (void)FinishWorktreeTombstone(tombstone);

			// Metadata commit is the completion boundary. A snapshot is retired only afterward,
			// under the same recognized tombstone name used by retention. Failed retirement
			// leaves a complete unreferenced baseline for ordinary retention, never a partial one.
			if ((keep_worktree || keep_branch) && status.managed_repository)
			{
				// The kept worktree or branch needs its repository, whose folder name the chat's next snapshot would need too.
				const std::filesystem::path kept = ManagedRepositoryRoot(app, source, chat.id + "-" + uam::time::SystemEpochMicrosecondsTokenNow());
				std::error_code ec;
				std::filesystem::rename(repository, kept, ec);
				std::string repair_error = ec.message();
				if (ec || !GitCommand(kept, "worktree repair", &repair_error)) diagnostics::Write("[Worktree] Could not move the repository of a kept worktree: " + repair_error);
			}
			else if (status.managed_repository && uam::paths::PathExistsNoThrow(repository))
			{
				const auto tombstone = repository.parent_path() / (std::string(kManagedSnapshotTombstonePrefix) +
				    uam::paths::Utf8PathString(repository.filename()).substr(std::string_view("managed-repository-").size()));
				std::error_code ec;
				if (!uam::paths::PathExistsNoThrow(tombstone))
				{
					std::filesystem::rename(repository, tombstone, ec);
					if (!ec) (void)uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(tombstone);
				}
			}

			chat = std::move(cleared_chat);
			return true;
		}

		void PopulateSourceRepositoryStatus(GitWorktreeStatus& status, const std::filesystem::path& source_candidate)
		{
			std::string repo_root;
			std::string git_error;
			if (GitOutput(source_candidate, "rev-parse --show-toplevel", &repo_root, &git_error))
			{
				status.is_git_repository = true;
				status.source_directory = repo_root;
				bool source_dirty = false;
				if (IsDirty(uam::paths::PathFromUtf8(repo_root), &source_dirty))
				{
					status.source_dirty = source_dirty;
				}
				return;
			}

			(void)git_error;
		}

		void PopulateIsolatedWorktreeStatus(GitWorktreeStatus& status)
		{
			if (!status.isolated)
			{
				return;
			}

			const std::filesystem::path worktree_path = TrimmedPathOrEmpty(status.worktree_directory);
			status.worktree_missing = status.worktree_directory.empty() || !uam::paths::PathExistsNoThrow(worktree_path);
			if (status.worktree_missing)
			{
				return;
			}

			bool worktree_dirty = false;
			if (IsDirty(worktree_path, &worktree_dirty, nullptr, {}, OutsideAttachmentCopies()))
			{
				status.worktree_dirty = worktree_dirty;
			}
		}

		void CompleteSuccessfulResult(GitWorktreeOperationResult& result, const GitWorktreeStatus& status, const std::string& message)
		{
			result.ok = true;
			result.message = message;
			result.status = status;
		}


		/// A UAM-owned snapshot (plain folder, SVN working copy or unborn repository) has no shared history with its
		/// source, so merge and squash cannot stage it there; it ports back only as a patch. Other refusals stay refusals.
		bool RequiresPatchPort(const GitWorktreeStatus& status)
		{
			return status.managed_repository;
		}

		std::string WithPatchPortNotice(std::string message)
		{
			return message + " " + std::string(kSnapshotPatchPortNotice);
		}
	} // namespace

	LocalSnapshotSourceKind DescribeLocalSnapshotSource(const AppState& app, const ChatSession& chat, std::filesystem::path* source_out)
	{
		if (!uam::paths::IsControllerLocalWorkspace(chat) || !uam::paths::HasGitWorktreeSource(chat)) return LocalSnapshotSourceKind::None;
		const std::filesystem::path source = EffectiveSourceWorkspace(app, chat);
		const std::filesystem::path managed = ManagedRepositoryRoot(app, source, chat.id);
		if (!uam::paths::IsDirectoryNoThrow(managed) || uam::paths::IsLinkOrReparsePointNoThrow(managed)) return LocalSnapshotSourceKind::None;
		if (source_out != nullptr) *source_out = source;
		const LocalSnapshotSource kind = ClassifyLocalSnapshotSource(source);
		// Git files beside the working copy, added before or after the copy was made, do not change what it came from.
		return kind == LocalSnapshotSource::Svn || (kind == LocalSnapshotSource::Git && IsSvnSnapshot(managed)) ? LocalSnapshotSourceKind::Svn : LocalSnapshotSourceKind::Folder;
	}

	std::string RemoteWorktreeHostIdentity(const ExecutionHost& host)
	{
		return nlohmann::json::array({host.id, host.transport, host.ssh_alias, host.platform, host.architecture,
		    host.runner_version, host.runner_protocol_version, host.runner_directory, host.instruction_file,
		    host.instruction_text ? nlohmann::json(*host.instruction_text) : nlohmann::json(nullptr)}).dump();
	}

	std::string RemoteWorktreeStableHostIdentity(const ExecutionHost& host)
	{
		return nlohmann::json::array({host.id, host.transport, host.ssh_alias, host.platform}).dump();
	}

	namespace
	{
		std::string RemoteOperationToken()
		{
			return PlatformServicesFactory::Instance().process_service.GenerateUuid();
		}

		ExecutionHost CapturedRemoteWorktreeHost(const nlohmann::json& receipt)
		{
			const nlohmann::json identity = nlohmann::json::parse(receipt.at("remoteHost").get<std::string>());
			if (!identity.is_array() || identity.size() != 10) throw std::runtime_error("Invalid captured SSH worktree host");
			ExecutionHost host;
			host.id = identity.at(0).get<std::string>();
			host.transport = identity.at(1).get<std::string>();
			host.ssh_alias = identity.at(2).get<std::string>();
			host.platform = identity.at(3).get<std::string>();
			host.architecture = identity.at(4).get<std::string>();
			host.runner_version = identity.at(5).get<std::string>();
			host.runner_protocol_version = identity.at(6).get<int>();
			host.runner_directory = identity.at(7).get<std::string>();
			host.instruction_file = identity.at(8).get<std::string>();
			if (!identity.at(9).is_null()) host.instruction_text = identity.at(9).get<std::string>();
			return host;
		}

		void RemoveSettledRemoteWorktreeProcess(remote::RunnerClient& client, const std::string& operation_id, const std::string& token)
		{
			for (int attempt = 0; attempt < 2; ++attempt)
			{
				client.SetProcessControlToken(operation_id, token);
				std::string error;
				if (client.RemoveProcess(operation_id, &error)) return;
				client.SetProcessControlToken(operation_id, token);
				remote::ProcessPollResult process;
				bool missing = false;
				if (client.Connect(&error) && !client.PollProcess(operation_id, process, &error, {}, nullptr, nullptr, &missing) && missing) return;
			}
			diagnostics::Write("[SSH worktree] Workspace receipt is settled, but its exited helper record could not be removed. The recorded ownership token was preserved.");
		}

		bool RemoteGit(remote::RunnerClient& client, const ExecutionHost& host, const std::string& directory,
		    std::vector<std::string> arguments, std::string& output, std::string& error, std::stop_token stop,
		    int expected_exit = 0, const std::string& operation_id = {}, int* observed_exit_out = nullptr, const std::string& retained_control_token = {}, bool* start_request_attempted_out = nullptr)
		{
			if (observed_exit_out) *observed_exit_out = -1;
			const std::vector<std::string> argv = vcs::HardenedGitArgv(arguments, vcs::IsWindowsHostPlatform(host.platform));
			const ProcessExecutionResult result = client.ExecuteCommand(
			    operation_id.empty() ? "worktree-read-" + RemoteOperationToken() : operation_id,
			    paths::PathFromUtf8(directory), argv, 120000, stop, {}, retained_control_token, start_request_attempted_out);
			if (observed_exit_out && !result.canceled && !result.timed_out) *observed_exit_out = result.exit_code;
			if (result.canceled || result.timed_out || result.output_truncated || !result.error.empty() || result.exit_code != expected_exit || result.output.size() > 256 * 1024)
			{
				// Git's own message arrives with the command's output.
				const std::string printed = strings::Trim(strings::Utf8Prefix(result.output, 2000));
				error = strings::NonEmptyOrFallback(result.error, result.exit_code == expected_exit || printed.empty() ? "Remote Git could not verify this workspace." : printed);
				return false;
			}
			output = strings::Trim(result.output);
			return true;
		}

		bool InspectRemoteDirectory(remote::RunnerClient& client, const std::string& path, std::string& canonical,
		    std::string& error, std::stop_token stop)
		{
			remote::PathInspection inspected;
			if (!client.InspectPath(path, false, inspected, &error, stop)) return false;
			if (!inspected.exists || !inspected.directory)
			{ error = "The remote workspace is not a safe existing directory."; return false; }
			canonical = inspected.path;
			return true;
		}

		std::string RemoteParent(const ExecutionHost& host, std::string path)
		{
			if (host.platform == "windows" || host.platform == "Windows") std::ranges::replace(path, '\\', '/');
			const std::size_t separator = path.find_last_of('/');
			if (separator == std::string::npos) return {};
			if (separator == 0 || (separator == 2 && path[1] == ':')) return path.substr(0, separator + 1);
			return path.substr(0, separator);
		}

		/// `git_root` and `svn_root` are the nearest folders holding each system's files, or empty. The walk ends at Git, so
		/// both are set only when the SVN working copy lies in the repository's folder and both claim its files.
		bool FindRemoteVcsRoots(remote::RunnerClient& client, const ExecutionHost& host,
		    const std::string& source, std::string& git_root, std::string& svn_root, std::string& error, std::stop_token stop)
		{
			git_root.clear();
			svn_root.clear();
			std::string directory = source;
			for (int depth = 0; depth < 256 && !stop.stop_requested(); ++depth)
			{
				remote::PathInspection marker, svn, head, objects;
				if (!client.InspectPath(execution_hosts::JoinRemotePath(host.platform, directory, ".git"), true, marker, &error, stop)) return false;
				if (svn_root.empty())
				{
					if (!client.InspectPath(execution_hosts::JoinRemotePath(host.platform, directory, ".svn"), true, svn, &error, stop)) return false;
					if (svn.exists) svn_root = directory;
				}
				if (marker.exists) { git_root = directory; return true; }
				// Bare repositories also count as Git; broken metadata must never become a plain-folder fallback.
				if (!client.InspectPath(execution_hosts::JoinRemotePath(host.platform, directory, "HEAD"), true, head, &error, stop) ||
				    !client.InspectPath(execution_hosts::JoinRemotePath(host.platform, directory, "objects"), true, objects, &error, stop)) return false;
				if (head.exists && objects.exists) { git_root = directory; return true; }
				if (head.exists || objects.exists)
				{
					remote::PathInspection refs, config;
					if (!client.InspectPath(execution_hosts::JoinRemotePath(host.platform, directory, "refs"), true, refs, &error, stop) ||
					    !client.InspectPath(execution_hosts::JoinRemotePath(host.platform, directory, "config"), true, config, &error, stop)) return false;
					if (refs.exists && config.exists) { git_root = directory; return true; }
				}
				const std::string normalized = execution_hosts::NormalizeRemotePath(host.platform, directory);
				const std::string parent = RemoteParent(host, directory);
				const std::size_t server_end = normalized.find('/', 2);
				const bool share_root = normalized.starts_with("//") && server_end != std::string::npos && normalized.find('/', server_end + 1) == std::string::npos;
				if (parent.empty() || execution_hosts::RemotePathsMatch(host.platform, parent, directory) || share_root) return true;
				directory = parent;
			}
			error = "The remote workspace ancestry could not be safely inspected.";
			return false;
		}

		bool RemoteGitIdentity(remote::RunnerClient& client, const ExecutionHost& host, const std::string& source,
		    const std::string& common, const ChatSession& chat, std::string& error, std::stop_token stop)
		{
			std::string directory, output;
			if (!IsGitObjectId(chat.workspace_base_ref) || chat.workspace_branch_name.empty() ||
			    !InspectRemoteDirectory(client, source, directory, error, stop) || !execution_hosts::RemotePathsMatch(host.platform, directory, source) ||
			    !InspectRemoteDirectory(client, common, directory, error, stop) || !execution_hosts::RemotePathsMatch(host.platform, directory, common) ||
			    !InspectRemoteDirectory(client, chat.workspace_worktree_directory, directory, error, stop) ||
			    !execution_hosts::RemotePathsMatch(host.platform, directory, chat.workspace_worktree_directory)) return false;
			remote::PathInspection marker;
			if (!client.InspectPath(execution_hosts::JoinRemotePath(host.platform, directory, ".git"), false, marker, &error, stop) || !marker.regular_file)
			{ if (error.empty()) error = "The remote worktree Git marker is unavailable."; return false; }
			if (!RemoteGit(client, host, directory, {"rev-parse", "--show-toplevel"}, output, error, stop) ||
			    !execution_hosts::RemotePathsMatch(host.platform, output, directory) ||
			    !RemoteGit(client, host, directory, {"rev-parse", "--path-format=absolute", "--git-common-dir"}, output, error, stop) ||
			    !execution_hosts::RemotePathsMatch(host.platform, output, common) ||
			    !RemoteGit(client, host, source, {"rev-parse", "--path-format=absolute", "--git-common-dir"}, output, error, stop) ||
			    !execution_hosts::RemotePathsMatch(host.platform, output, common) ||
			    !RemoteGit(client, host, directory, {"rev-parse", "--symbolic-full-name", "HEAD"}, output, error, stop)) return false;
			// An agent can switch the worktree away from its own branch. That branch is the one cleanup deletes, so another
			// branch is never adopted; the user is told exactly how to restore it instead of the chat waiting silently.
			if (output != "refs/heads/" + chat.workspace_branch_name)
			{
				const std::string current = output.starts_with("refs/heads/") ? output.substr(11) : "a detached HEAD";
				error = "This chat's worktree " + directory + " is on " + current + " instead of its own branch " + chat.workspace_branch_name +
				    ". Switch it back with `git switch " + chat.workspace_branch_name + "` in that folder, then retry.";
				return false;
			}
			std::string head, reference, admin;
			if (!RemoteGit(client, host, directory, {"rev-parse", "HEAD"}, head, error, stop) || !IsGitObjectId(head) ||
			    !RemoteGit(client, host, source, {"rev-parse", "--verify", "--end-of-options", "refs/heads/" + chat.workspace_branch_name}, reference, error, stop) || reference != head ||
			    !RemoteGit(client, host, directory, {"merge-base", "--is-ancestor", chat.workspace_base_ref, "HEAD"}, output, error, stop) ||
			    !RemoteGit(client, host, directory, {"rev-parse", "--absolute-git-dir"}, admin, error, stop) ||
			    !InspectRemoteDirectory(client, admin, output, error, stop) ||
			    !execution_hosts::RemotePathsMatch(host.platform, RemoteParent(host, output), execution_hosts::JoinRemotePath(host.platform, common, "worktrees"))) return false;
			remote::PathInspection backlink;
			if (!client.InspectPath(execution_hosts::JoinRemotePath(host.platform, admin, "gitdir"), false, backlink, &error, stop) || !backlink.regular_file ||
			    !client.ReadTextFile(paths::PathFromUtf8(backlink.path), output, &error, stop) ||
			    !execution_hosts::RemotePathsMatch(host.platform, strings::Trim(output), marker.path)) return false;
			if (!RemoteGit(client, host, source, {"worktree", "list", "--porcelain"}, output, error, stop)) return false;
			std::istringstream lines(output);
			std::string line;
			int matches = 0;
			bool target = false, branch_matches = false, head_matches = false, unavailable = false, unsafe_target = false;
			const auto finish = [&]()
			{
				if (target && unavailable) unsafe_target = true;
				if (target && branch_matches && head_matches && !unavailable) ++matches;
				target = branch_matches = head_matches = unavailable = false;
			};
			while (std::getline(lines, line))
			{
				if (line.empty()) { finish(); continue; }
				if (line.starts_with("worktree ")) target = execution_hosts::RemotePathsMatch(host.platform, line.substr(9), directory);
				if (line.starts_with("HEAD ")) head_matches = line.substr(5) == head;
				if (line.starts_with("branch ")) branch_matches = line.substr(7) == "refs/heads/" + chat.workspace_branch_name;
				if (line == "locked" || line.starts_with("locked ") || line == "prunable" || line.starts_with("prunable ")) unavailable = true;
			}
			finish();
			if (unsafe_target) { error = "The remote worktree is busy or locked, so its files were kept."; return false; }
			if (matches != 1) { error = "The remote worktree registration changed."; return false; }
			return true;
		}

		GitWorktreeOperationResult PrepareRemoteWorktree(AppState& snapshot, ChatSession& chat,
		    const GitWorktreeIntentRecorder& record, std::stop_token stop, bool explicit_create)
		{
			GitWorktreeOperationResult result;
			const ExecutionHost* host = execution_hosts::Find(snapshot.settings.execution_hosts, chat.execution_host_id);
			if (!host || !remote::CanAttemptRunnerConnection(*host) || host->runner_protocol_version < 3)
			{ result.message = "Remote worktrees require an available protocol-3 SSH helper."; return result; }
			if (!record) { result.message = "Remote worktrees require owned asynchronous preparation."; return result; }
			if (chat.svn_update_pending)
			{ result.message = "SSH worktree creation supports existing Git repositories only; SVN preparation is unavailable."; return result; }
			remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
			    *host);
			std::string requested, source, common, output;
			RemoteVcsDecision decision;
			if (!InspectRemoteDirectory(client, chat.workspace_directory, requested, result.message, stop) ||
			    !DecideRemoteVcs(client, *host, snapshot.settings, requested, decision, result.message, stop)) return result;
			if (decision.follow == vcs_choice::Follow::Undecided)
			{
				result.message = vcs_choice::UndecidedRefusal(vcs_choice::UndecidedMessage(decision.git_path, decision.svn_path));
				return result;
			}
			if (decision.git_root.empty() || vcs_choice::FollowsSvn(decision.follow))
			{
				if (explicit_create || chat.git_base_branch_override || chat.workspace_isolation_kind != paths::kPendingGitWorktreeIsolationKind ||
				    !chat.workspace_source_directory.empty() || !chat.workspace_worktree_directory.empty() || !chat.workspace_branch_name.empty() || !chat.workspace_base_ref.empty())
				{ result.message = "Creating an SSH Git worktree requires a Git repository."; return result; }
				chat.workspace_isolation_kind.clear();
				chat.updated_at = time::TimestampNow();
				result.ok = true;
				result.status.source_directory = requested;
				result.message = "Git preparation skipped for an ordinary SSH workspace.";
				return result;
			}
			if (!RemoteGit(client, *host, requested, {"rev-parse", "--show-toplevel"}, output, result.message, stop) ||
			    !InspectRemoteDirectory(client, output, source, result.message, stop) ||
			    !RemoteGit(client, *host, source, {"rev-parse", "--path-format=absolute", "--git-common-dir"}, output, result.message, stop) ||
			    !InspectRemoteDirectory(client, output, common, result.message, stop)) return result;
			remote::PathInspection marker;
			if (!client.InspectPath(execution_hosts::JoinRemotePath(host->platform, source, ".git"), false, marker, &result.message, stop) ||
			    (!marker.regular_file && !marker.directory)) return result;
			const std::string base = strings::Trim(chat.git_base_branch_override.value_or(snapshot.settings.git_default_base_branch));
			int base_exit = -1;
			if (!base.empty() && !RemoteGit(client, *host, source, {"check-ref-format", "--branch", base}, output, result.message, stop, 0, {}, &base_exit))
			{ if (base_exit > 0) result.message = "The default Git base branch is invalid."; return result; }
			if (!RemoteGit(client, *host, source, {"rev-parse", "--verify", "--end-of-options", (base.empty() ? "HEAD" : "refs/heads/" + base) + "^{commit}"}, output, result.message, stop, 0, {}, &base_exit))
			{
				std::string branch, ignored;
				if (base_exit <= 0) return result;
				if (RemoteGit(client, *host, source, {"symbolic-ref", "--quiet", "HEAD"}, branch, ignored, stop) &&
				    RemoteGit(client, *host, source, {"show-ref", "--verify", "--quiet", branch}, output, ignored, stop, 1))
					result.message = "This repository has no commits yet, and a chat's worktree starts from one. Make a first commit in " + source + " on the host, then send again.";
				else if (!base.empty()) result.message = "The default base branch " + base + " is missing in " + source + " on the host; create it there or clear it in Git settings.";
				return result;
			}
			if (!IsGitObjectId(output)) return result;
			GitWorktreeCreationIntent intent;
			intent.source = paths::PathFromUtf8(source);
			intent.repository = paths::PathFromUtf8(common);
			intent.base_sha = output;
			intent.operation_id = "worktree-create-" + RemoteOperationToken();
			intent.control_token = RemoteOperationToken();
			if (intent.operation_id == "worktree-create-" || intent.control_token.empty())
			{ result.message = "Could not allocate remote worktree ownership."; return result; }
			const std::string suffix = hashing::Hex64(hashing::Fnv1a64(chat.id + ":" + intent.operation_id));
			intent.branch = "uam/" + suffix;
			intent.worktree = paths::PathFromUtf8(execution_hosts::JoinRemotePath(host->platform, RemoteParent(*host, source), "uam-worktree-" + suffix));
			remote::PathInspection target;
			if (!client.InspectPath(paths::Utf8PathString(intent.worktree), true, target, &result.message, stop) || target.exists ||
			    !RemoteGit(client, *host, source, {"show-ref", "--verify", "--quiet", "refs/heads/" + intent.branch}, output, result.message, stop, 1))
			{ if (result.message.empty()) result.message = "The remote worktree destination or branch is occupied."; return result; }
			if (stop.stop_requested() || !record(intent, result.message)) return result;
			client.SetProcessControlToken(intent.operation_id, intent.control_token);
			if (!client.InspectPath(paths::Utf8PathString(intent.worktree), true, target, &result.message, stop) || target.exists)
			{
				if (result.message.empty()) result.message = "The remote destination changed before Git started, so its files were kept.";
				intent.operation_state = "failed";
				std::string receipt_error;
				if (!record(intent, receipt_error)) diagnostics::Write("[SSH worktree] Could not record the failed worktree intent: " + receipt_error);
				return result;
			}
			int observed_exit = -1;
			bool start_request_attempted = false;
			if (!RemoteGit(client, *host, source, {"worktree", "add", "-b", intent.branch, "--", paths::Utf8PathString(intent.worktree), intent.base_sha}, output, result.message, stop, 0, intent.operation_id, &observed_exit, intent.control_token, &start_request_attempted))
			{
				std::string inspection_error;
				if (!start_request_attempted || (observed_exit > 0 && client.InspectPath(paths::Utf8PathString(intent.worktree), true, target, &inspection_error, stop) && !target.exists))
				{
					intent.operation_state = "failed";
					std::string receipt_error;
					if (record(intent, receipt_error) && start_request_attempted)
						RemoveSettledRemoteWorktreeProcess(client, intent.operation_id, intent.control_token);
					if (!receipt_error.empty()) diagnostics::Write("[SSH worktree] Could not record the failed worktree intent: " + receipt_error);
				}
				return result;
			}
			chat.workspace_isolation_kind = paths::kGitWorktreeIsolationKind;
			chat.workspace_source_directory = source;
			chat.workspace_worktree_directory = paths::Utf8PathString(intent.worktree);
			chat.workspace_branch_name = intent.branch;
			chat.workspace_base_ref = intent.base_sha;
			chat.updated_at = time::TimestampNow();
			if (!RemoteGitIdentity(client, *host, source, common, chat, result.message, stop)) return result;
			intent.operation_state = "completed";
			if (!record(intent, result.message)) return result;
			RemoveSettledRemoteWorktreeProcess(client, intent.operation_id, intent.control_token);
			result.ok = true;
			result.message = "Created an isolated SSH Git worktree.";
			result.status = {.is_git_repository = true, .isolated = true, .source_directory = source,
			    .worktree_directory = chat.workspace_worktree_directory, .branch_name = chat.workspace_branch_name, .base_ref = chat.workspace_base_ref};
			if (snapshot.settings.git_pull_before_chat)
			{
				result.status.warning = "Pull before chat was skipped because SSH pulling is unavailable; the current Git base was used.";
				diagnostics::Write("[SSH worktree] " + result.status.warning);
			}
			return result;
		}
	}

	bool DecideRemoteVcs(remote::RunnerClient& client, const ExecutionHost& host, const AppSettings& settings, const std::string& directory,
	    RemoteVcsDecision& decision, std::string& error, std::stop_token stop)
	{
		decision = {};
		std::string start;
		if (!InspectRemoteDirectory(client, directory, start, error, stop) ||
		    !FindRemoteVcsRoots(client, host, start, decision.git_root, decision.svn_root, error, stop)) return false;
		decision.follow = FollowedRemoteSystem(host, settings, decision);
		if (decision.follow == vcs_choice::Follow::NoConflict) return true;
		decision.git_path = execution_hosts::JoinRemotePath(host.platform, decision.git_root, ".git");
		decision.svn_path = execution_hosts::JoinRemotePath(host.platform, decision.svn_root, ".svn");
		return true;
	}

	vcs_choice::Follow FollowedRemoteSystem(const ExecutionHost& host, const AppSettings& settings, const RemoteVcsDecision& decision)
	{
		if (decision.git_root.empty() || decision.svn_root.empty() || !settings.git_enabled || !settings.svn_enabled) return vcs_choice::Follow::NoConflict;
		return vcs_choice::SavedChoice(settings.vcs_workspace_choices, host.id,
		    [&](const std::string& saved) { return execution_hosts::RemotePathsMatch(host.platform, saved, decision.svn_root); });
	}

	bool GitWorktreeService::ValidateRemotePreparedWorkspace(const ExecutionHost& host, const std::filesystem::path& root,
	    const std::filesystem::path& receipt, const ChatSession& metadata, std::string& error, std::stop_token stop, bool* definite_failure_out) const
	{
		if (definite_failure_out) *definite_failure_out = false;
		try
		{
			if (host.runner_protocol_version < 3 || !remote::CanAttemptRunnerConnection(host) ||
			    !paths::IsSameOrInsideRoot(root, receipt) || paths::IsLinkOrReparsePointNoThrow(receipt) || paths::IsLinkOrReparsePointNoThrow(receipt.parent_path())) return false;
			if (metadata.workspace_isolation_kind.empty() && metadata.workspace_source_directory.empty() && metadata.workspace_worktree_directory.empty() &&
			    metadata.workspace_branch_name.empty() && metadata.workspace_base_ref.empty() && !metadata.git_base_branch_override && !paths::PathExistsNoThrow(receipt))
			{
				remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
				    host);
				std::string source, git_root, svn_root;
				// Preparation leaves a folder without a worktree when it has no Git files or follows its SVN working copy.
				return InspectRemoteDirectory(client, metadata.workspace_directory, source, error, stop) &&
				    FindRemoteVcsRoots(client, host, source, git_root, svn_root, error, stop) && (git_root.empty() || !svn_root.empty());
			}
			std::string bytes;
			if (!io::TryReadTextFile(receipt, bytes, 64 * 1024)) return false;
			nlohmann::json saved = nlohmann::json::parse(bytes);
			if (saved.at("stableHost") != RemoteWorktreeStableHostIdentity(host) || saved.at("chatId") != metadata.id ||
			    saved.at("createdAt") != metadata.created_at || saved.at("source") != metadata.workspace_source_directory ||
			    saved.at("worktree") != metadata.workspace_worktree_directory || saved.at("branch") != metadata.workspace_branch_name ||
			    saved.at("baseSha") != metadata.workspace_base_ref || !paths::IsGitWorktreeIsolated(metadata)) return false;
			const std::string operation_id = saved.at("operationId").get<std::string>();
			const std::string token = saved.at("controlToken").get<std::string>();
			const std::string state = saved.value("operationState", "pending");
			if (state != "pending" && state != "completed")
			{ error = "The SSH worktree operation has no verified completion."; return false; }
			if (operation_id.empty() || operation_id.size() > 128 || token.empty() || token.size() > 128 ||
			    std::ranges::any_of(operation_id + token, [](unsigned char c) { return !std::isalnum(c) && c != '-'; })) return false;
			const std::string suffix = hashing::Hex64(hashing::Fnv1a64(metadata.id + ":" + operation_id));
			const std::string expected = execution_hosts::JoinRemotePath(host.platform, RemoteParent(host, metadata.workspace_source_directory), "uam-worktree-" + suffix);
			if (metadata.workspace_branch_name != "uam/" + suffix || !execution_hosts::RemotePathsMatch(host.platform, expected, metadata.workspace_worktree_directory)) return false;
			const ExecutionHost captured = CapturedRemoteWorktreeHost(saved);
			if (RemoteWorktreeStableHostIdentity(captured) != RemoteWorktreeStableHostIdentity(host)) return false;
			const ExecutionHost& inspection_host = state == "completed" ? host : captured;
			if (inspection_host.runner_protocol_version < 3 || !remote::CanAttemptRunnerConnection(inspection_host)) return false;
			remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
			    inspection_host);
			remote::ProcessPollResult process;
			if (!client.Connect(&error, stop)) return false;
			if (state == "pending")
			{
				client.SetProcessControlToken(operation_id, token);
				const bool observed = client.PollProcess(operation_id, process, &error, [stop]() { return stop.stop_requested(); });
				if (!observed || process.running || process.exit_code < 0)
				{ error = "The earlier remote worktree operation has not finished, so its files were kept."; return false; }
				if (process.exit_code != 0)
				{
					remote::PathInspection target;
					std::string inspection_error;
					error = "The earlier remote Git operation failed, so its files and branch were kept.";
					if (client.InspectPath(metadata.workspace_worktree_directory, true, target, &inspection_error, stop) && !target.exists)
					{
						saved["operationState"] = "failed";
						if (!io::WriteTextFile(receipt, saved.dump()))
						{ error = "The earlier remote Git operation failed and could not be recorded, so its files and branch were kept."; return false; }
						if (definite_failure_out) *definite_failure_out = true;
						RemoveSettledRemoteWorktreeProcess(client, operation_id, token);
					}
					return false;
				}
			}
			error.clear();
			if (!RemoteGitIdentity(client, inspection_host, metadata.workspace_source_directory, saved.at("repository").get<std::string>(), metadata, error, stop))
			{ if (error.empty()) error = "The saved SSH worktree no longer matches its owned receipt."; return false; }
			if (state == "pending")
			{
				saved["operationState"] = "completed";
				if (!io::WriteTextFile(receipt, saved.dump()))
				{ error = "Could not save the SSH worktree result, so its files were kept."; return false; }
				RemoveSettledRemoteWorktreeProcess(client, operation_id, token);
			}
			return true;
		}
		catch (const std::exception&) { error = "The SSH worktree ownership receipt could not be verified."; return false; }
	}

	GitWorktreeStatus GitWorktreeService::Status(const AppState& app, const ChatSession& chat) const
	{
		GitWorktreeStatus status;
		if (!uam::paths::IsControllerLocalWorkspace(chat))
		{
			const ExecutionHost* host = execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id);
			if (!host || host->runner_protocol_version < 3 || !remote::CanAttemptRunnerConnection(*host))
			{ status.error = "SSH Git worktrees require an available protocol-3 helper."; return status; }
			remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
			    *host);
			const std::string requested = paths::HasGitWorktreeSource(chat) ? chat.workspace_source_directory : paths::Utf8PathString(paths::ResolveWorkspaceRootPath(app, chat));
			std::string source, output;
			if (!InspectRemoteDirectory(client, requested, source, status.error, {}) ||
			    !RemoteGit(client, *host, source, {"rev-parse", "--show-toplevel"}, output, status.error, {}) ||
			    !InspectRemoteDirectory(client, output, status.source_directory, status.error, {})) return status;
			status.is_git_repository = true;
			if (!RemoteGit(client, *host, status.source_directory, {"status", "--porcelain"}, output, status.error, {})) return status;
			status.source_dirty = !output.empty();
			status.isolated = paths::IsGitWorktreeIsolated(chat);
			status.worktree_directory = chat.workspace_worktree_directory;
			status.branch_name = chat.workspace_branch_name;
			status.base_ref = chat.workspace_base_ref;
			if (status.isolated)
			{
				remote::PathInspection worktree;
				if (!client.InspectPath(status.worktree_directory, true, worktree, &status.error)) return status;
				if (!worktree.exists) { status.worktree_missing = true; return status; }
				if (!worktree.directory) { status.error = "The remote worktree is not a directory."; return status; }
				if (!RemoteGit(client, *host, worktree.path, {"status", "--porcelain"}, output, status.error, {})) return status;
				status.worktree_dirty = !output.empty();
			}
			return status;
		}
		status.isolated = uam::paths::IsGitWorktreeIsolated(chat);
		status.source_directory = uam::strings::Trim(chat.workspace_source_directory);
		status.worktree_directory = uam::strings::Trim(chat.workspace_worktree_directory);
		status.branch_name = uam::strings::Trim(chat.workspace_branch_name);
		status.base_ref = uam::strings::Trim(chat.workspace_base_ref);

		const std::filesystem::path source_candidate = EffectiveSourceWorkspace(app, chat);
		status.is_svn_workspace = app.settings.svn_enabled && ChatUsesSvn(app, chat);
		if (!app.settings.git_enabled)
		{
			status.warning = "Git is disabled in Settings.";
			status.worktree_missing = status.isolated && !uam::paths::IsDirectoryNoThrow(TrimmedPathOrEmpty(chat.workspace_worktree_directory));
			return status;
		}
		const vcs_choice::Decision decision = status.isolated ? vcs_choice::Decision{} : vcs_choice::Decide(app.settings, source_candidate);
		if (decision.follow == vcs_choice::Follow::Undecided)
		{
			status.warning = vcs_choice::UndecidedMessage(*decision.conflict);
			return status;
		}
		// The Git files around a followed SVN working copy, or around the source of an SVN copy, are not this chat's.
		if (!vcs_choice::FollowsSvn(decision.follow) && !(status.isolated && DescribeLocalSnapshotSource(app, chat) == LocalSnapshotSourceKind::Svn))
			PopulateSourceRepositoryStatus(status, source_candidate);
		if (status.isolated && status.is_git_repository)
		{
			// A verified unborn source can have an owned snapshot baseline while remaining a Git repository.
			const std::filesystem::path managed = ManagedRepositoryRoot(app, source_candidate, chat.id);
			std::string common;
			if (paths::IsDirectoryNoThrow(managed) && !paths::IsLinkOrReparsePointNoThrow(managed))
			{
				if (GitOutput(paths::PathFromUtf8(status.worktree_directory), "rev-parse --path-format=absolute --git-common-dir", &common) &&
				    paths::NormalizeExistingOrAbsolutePath(paths::PathFromUtf8(common)) == paths::NormalizeExistingOrAbsolutePath(managed / ".git"))
					status.managed_repository = true;
				else if (!paths::PathExistsNoThrow(paths::PathFromUtf8(status.worktree_directory)))
				{
					std::string source_head, baseline;
					if (!GitOutput(source_candidate, "rev-parse --verify HEAD", &source_head) && !status.base_ref.empty() &&
					    GitOutput(managed, "rev-parse --verify " + shell::EscapeArg(status.base_ref + "^{commit}"), &baseline))
						status.managed_repository = true;
				}
			}
		}
		if (status.isolated && !status.is_git_repository)
		{
			status.managed_repository = uam::paths::IsDirectoryNoThrow(ManagedRepositoryRoot(app, source_candidate, chat.id));
			if (!status.managed_repository)
			{
				status.error = "The UAM-managed repository for this isolated workspace is missing.";
			}
		}

		PopulateIsolatedWorktreeStatus(status);
		return status;
	}

	bool GitWorktreeService::ListChatBranches(const AppState& app, const ChatSession& chat, std::vector<GitChatBranch>& branches, bool& svn, std::string& error) const
	{
		branches.clear();
		svn = paths::IsControllerLocalWorkspace(chat) && ChatUsesSvn(app, chat);
		if (svn) return true;
		std::filesystem::path worktree;
		if (!VerifiedBranchSelectionWorkspace(app, chat, worktree, error)) return false;
		std::string refs;
		if (!GitOutput(worktree, "for-each-ref --sort=-committerdate " + shell::EscapeArg("--format=%(refname)") + " refs/heads", &refs, &error)) return false;
		std::istringstream lines(refs);
		std::string ref;
		while (std::getline(lines, ref))
		{
			ref = strings::Trim(ref);
			if (!ref.starts_with("refs/heads/")) { error = "Could not read local Git branches."; return false; }
			const std::string name = ref.substr(11);
			branches.push_back({name, name == chat.workspace_branch_name});
		}
		return true;
	}

		bool GitWorktreeService::ValidateChatBranchSelection(const AppState& app, const ChatSession& chat,
		    const std::string& branch, bool create, std::string& error) const
		{
		if (branch.empty() || branch.size() > 255 || branch.front() == '-' || branch == "HEAD" ||
		    std::ranges::any_of(branch, [](unsigned char c) { return c < 32 || c == 127; }))
		{ error = "Choose a valid local Git branch name."; return false; }
		std::filesystem::path worktree;
		if (!VerifiedBranchSelectionWorkspace(app, chat, worktree, error) ||
		    RefuseSharedWorktreeMutation(app, chat, worktree, &error)) return false;
		std::string checked;
		if (!GitOutput(worktree, "check-ref-format --branch " + shell::EscapeArg(branch), &checked, &error) || checked != branch)
		{ error = "Choose a literal local Git branch name."; return false; }
		// `switch -c` keeps the files as they are, so only switching to an existing branch needs a clean worktree.
		bool dirty = false;
		if (!create && !IsDirty(worktree, &dirty, &error, {}, OutsideAttachmentCopies())) return false;
		if (dirty) { error = "Commit or discard worktree changes before switching branches."; return false; }

			const ProcessExecutionResult ref = RunCommand(BuildGitCommandInDirectory(worktree,
			    "show-ref --verify --quiet " + shell::EscapeArg("refs/heads/" + branch)), 10000);
			if ((!ref.ok && ref.exit_code != 1) || ref.timed_out || ref.canceled || ref.output_truncated || !ref.error.empty() || (ref.exit_code != 0 && ref.exit_code != 1))
			{ error = "Could not verify the selected local branch."; return false; }
			if ((create && ref.exit_code == 0) || (!create && ref.exit_code == 1))
			{ error = create ? "That local branch already exists." : "The selected local branch no longer exists."; return false; }
			std::string worktrees;
			if (!GitOutput(worktree, "worktree list --porcelain", &worktrees, &error)) return false;
			if (!create && branch != chat.workspace_branch_name &&
			    ("\n" + worktrees + "\n").find("\nbranch refs/heads/" + branch + "\n") != std::string::npos)
			{ error = "The selected branch is already checked out in another worktree."; return false; }
			return true;
		}

	bool GitWorktreeService::BranchCreationWaitsForFirstMessage(const ChatSession& chat)
	{
		return chat.messages_loaded
		    ? std::ranges::none_of(chat.messages, [](const Message& message) { return message.role == MessageRole::User; })
		    : chat.persisted_message_count == 0;
	}

	std::string GitWorktreeService::PendingBranchSendRefusal(const ChatSession& chat)
	{
		if (chat.pending_git_branch_name.empty() || !BranchCreationWaitsForFirstMessage(chat)) return {};
		return "The chat's new branch " + chat.pending_git_branch_name + " is created when its first message is typed in UAM, so it cannot receive other messages yet.";
	}

	bool GitWorktreeService::SwitchChatBranch(AppState& app, ChatSession& chat, const std::string& branch, bool create, std::string& error) const
	{
		if (chat.acp_queue_held || !chat.acp_queued_prompts.empty())
		{ error = "Finish or resolve queued input before switching branches."; return false; }
		if (AcpStopExitUnobserved(app, chat.id)) { error = kAcpProcessExitUnobservedMessage; return false; }
		if (AcpStopInProgress(app, chat.id) || IsWorktreeLaunchPreparationPending(app, chat.id) || app.git_port_requests.contains(chat.id) ||
		    app.pending_chat_save_at_by_chat_id.contains(chat.id) || app.pending_chat_save_tasks.contains(chat.id))
		{ error = "Wait for the chat runtime and history save to finish."; return false; }
		for (const std::unique_ptr<AcpSessionState>& session : app.acp_sessions)
			if (session && session->chat_id == chat.id && (session->running || session->local_stop_pending || session->remote_stop_pending || session->queue_held || !session->queued_user_prompts.empty()))
			{ error = "Stop the chat runtime before switching branches."; return false; }
		for (const std::unique_ptr<CliTerminalState>& terminal : app.cli_terminals)
			if (terminal && terminal->running && CliTerminalMatchesChatId(*terminal, chat.id))
			{ error = "Stop the chat terminal before switching branches."; return false; }
		if (!ValidateChatBranchSelection(app, chat, branch, create, error)) return false;
		const std::filesystem::path worktree = paths::PathFromUtf8(chat.workspace_worktree_directory);
		if (!create && branch == chat.workspace_branch_name) return true;
		const std::optional<std::string> revision = ChatRepository::ChatStorageRevision(app.data_root, chat.id);
		const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, chat.id, true);
		if (!revision || !persisted || ChatRepository::ChatStorageRevision(app.data_root, chat.id) != revision ||
		    persisted->workspace_worktree_directory != chat.workspace_worktree_directory || persisted->workspace_branch_name != chat.workspace_branch_name ||
		    persisted->workspace_source_directory != chat.workspace_source_directory || persisted->workspace_base_ref != chat.workspace_base_ref ||
		    persisted->provider_id != chat.provider_id || persisted->execution_host_id != chat.execution_host_id ||
		    persisted->native_session_id != chat.native_session_id || persisted->updated_at != chat.updated_at)
		{ error = "Chat metadata changed before branch switching."; return false; }
		const std::string previous_branch = chat.workspace_branch_name;
		if (!GitCommand(worktree, std::string("switch --no-guess --no-overwrite-ignore ") + (create ? "-c " : "") + shell::EscapeArg(branch), &error)) return false;
		ChatSession switched = *persisted;
		switched.workspace_branch_name = branch;
		switched.pending_git_branch_name.clear();
		switched.updated_at = time::TimestampNow();
		// Preserve the original integration base and history; checkout only changes the active branch.
		const std::shared_ptr<PreparedChatSave> prepared = ChatRepository::PrepareChatSave(app.data_root, switched, *revision);
		if (!prepared || ChatRepository::ChatStorageRevision(app.data_root, chat.id) != revision ||
		    !ChatRepository::PublishPreparedChatSave(prepared, true, nullptr,
		        [&app, &chat, &revision]() { return ChatRepository::ChatStorageRevision(app.data_root, chat.id) == revision; }))
		{
			error = "Failed to persist branch selection.";
			std::string rollback_error;
			if (!GitCommand(worktree, "switch --no-guess --no-overwrite-ignore " + shell::EscapeArg(previous_branch), &rollback_error))
				error = "Could not save the chat or restore its previous branch; check the worktree before retrying.";
			return false;
		}
		chat.workspace_branch_name = switched.workspace_branch_name;
		chat.pending_git_branch_name.clear();
		chat.updated_at = switched.updated_at;
		return true;
	}

	bool ValidatePendingGitBaseOverrideScope(const AppState& app, const ChatSession& chat, std::string& error)
	{
		if (chat.workspace_isolation_kind != paths::kPendingGitWorktreeIsolationKind || !chat.git_base_branch_override) return true;
		if (!app.settings.git_enabled || !app.settings.git_auto_worktree ||
		    chat.imported_read_only || !chat.agent_run_id.empty() || !chat.goal_owner_chat_id.empty() ||
		    !chat.temporary_parent_chat_id.empty() || !chat.native_session_id.empty() || chat.routing_mode != "explicit")
		{
			error = "The selected Git base requires a new chat with automatic worktree creation.";
			return false;
		}
		return true;
	}

	std::string ManagedSnapshotDisabledReason(const AppState& app, const ChatSession& chat)
	{
		if ((app.settings.git_snapshot_svn && app.settings.git_snapshot_plain_folders) ||
		    !paths::IsControllerLocalWorkspace(chat) || paths::IsGitWorktreeIsolated(chat)) return {};
		const LocalSnapshotSource source = FollowedSnapshotSource(app.settings, EffectiveSourceWorkspace(app, chat));
		// SVN through Git replaces the snapshot for its workspaces, so its own switch decides (#521).
		if (source == LocalSnapshotSource::Svn && !app.settings.git_snapshot_svn &&
		    !uam::vcs_choice::UsesSvnThroughGit(app.settings, EffectiveSourceWorkspace(app, chat)))
			return "Managed Git snapshots for SVN workspaces are disabled in VCS settings.";
		if (source == LocalSnapshotSource::Plain && !app.settings.git_snapshot_plain_folders)
			return "Managed Git snapshots for plain folders are disabled in VCS settings.";
		return {};
	}

	bool PlainFolderHoldsGitRepositories(const AppState& app, const ChatSession& chat)
	{
		if (!paths::IsControllerLocalWorkspace(chat) || paths::IsGitWorktreeIsolated(chat)) return false;
		const std::filesystem::path source = EffectiveSourceWorkspace(app, chat);
		if (FollowedSnapshotSource(app.settings, source) != LocalSnapshotSource::Plain) return false;
		// ponytail: direct children only; walk deeper if people keep repositories below grouping folders.
		std::error_code error;
		for (std::filesystem::directory_iterator entry(source, error), end; !error && entry != end; entry.increment(error))
			if (paths::IsDirectoryNoThrow(entry->path()) && ProbeSnapshotSourceMarkers(entry->path()).git) return true;
		return false;
	}

	std::string ManagedSnapshotBypassError(const AppState& app, const ChatSession& chat)
	{
		if (!chat.workspace_source_directory.empty() || !chat.workspace_worktree_directory.empty() ||
		    !chat.workspace_branch_name.empty() || !chat.workspace_base_ref.empty())
			return "This chat still owns a snapshot, so the original folder was not used and its files were kept.";
		const std::filesystem::path directory = app.data_root / ".worktree-launch";
		std::error_code error;
		const std::filesystem::file_status status = std::filesystem::symlink_status(directory, error);
		if (error == std::errc::no_such_file_or_directory || status.type() == std::filesystem::file_type::not_found) return {};
		if (error || !std::filesystem::is_directory(status)) return "Could not check snapshot ownership, so the files were kept.";
		const std::string prefix = hashing::Hex64(hashing::Fnv1a64(chat.id)) + "-";
		std::filesystem::directory_iterator iterator(directory, error), end;
		while (!error && iterator != end)
		{
			const std::filesystem::path receipt = iterator->path();
			if (receipt.filename().string().starts_with(prefix) && receipt.extension() == ".json")
				return "An interrupted snapshot must be resolved before using the original folder; its files were kept.";
			iterator.increment(error);
		}
		return error ? "Could not check snapshot ownership, so the files were kept." : std::string{};
	}

	bool GitWorktreeService::PrepareForFirstLaunch(AppState& app, ChatSession& chat, std::string* error_out) const
	{
		std::string scope_error;
		if (!ValidatePendingGitBaseOverrideScope(app, chat, scope_error))
		{ if (error_out) *error_out = scope_error; return false; }
		if (chat.workspace_isolation_kind != uam::paths::kPendingGitWorktreeIsolationKind ||
		    !uam::paths::IsControllerLocalWorkspace(chat) || chat.imported_read_only ||
		    !chat.agent_run_id.empty() || !chat.goal_owner_chat_id.empty() ||
		    !chat.temporary_parent_chat_id.empty()) return true;
		if (!app.settings.git_enabled || !app.settings.git_auto_worktree ||
		    (!chat.git_base_branch_override && !ManagedSnapshotDisabledReason(app, chat).empty()))
		{
			if (!ManagedSnapshotDisabledReason(app, chat).empty())
			{
				const std::string ownership_error = ManagedSnapshotBypassError(app, chat);
				if (!ownership_error.empty()) { if (error_out) *error_out = ownership_error; return false; }
			}
			// Only an uncreated default is cleared; existing isolated paths remain owned.
			chat.workspace_isolation_kind.clear();
			return true;
		}
		const GitWorktreeOperationResult result = CreateForChat(app, chat);
		if (!result.ok && error_out != nullptr)
		{
			*error_out = result.message.empty() ? std::string("Could not create this chat's worktree.") : result.message;
		}
		return result.ok;
	}

	GitWorktreeOperationResult GitWorktreeService::CreateForChat(AppState& app, ChatSession& chat) const
	{
		return CreateForChatCore(app, chat, true, {}, {});
	}

	GitWorktreeOperationResult GitWorktreeService::PrepareForChat(AppState& snapshot, ChatSession& metadata, const GitWorktreeIntentRecorder& record, std::stop_token stop, bool explicit_create) const
	{
		if (!record) return {.message = "Workspace ownership recording is required."};
		if (!paths::IsControllerLocalWorkspace(metadata)) return PrepareRemoteWorktree(snapshot, metadata, record, stop, explicit_create);
		if (!explicit_create && !metadata.git_base_branch_override && !ManagedSnapshotDisabledReason(snapshot, metadata).empty())
		{
			const std::string ownership_error = ManagedSnapshotBypassError(snapshot, metadata);
			if (!ownership_error.empty()) return {.message = ownership_error};
			if (metadata.workspace_isolation_kind == paths::kPendingGitWorktreeIsolationKind) metadata.workspace_isolation_kind.clear();
			return {.ok = true};
		}
		return CreateForChatCore(snapshot, metadata, false, record, stop, !explicit_create);
	}

	bool GitWorktreeService::ValidateUncreatedWorkspaceIntent(const std::filesystem::path& root, const std::filesystem::path& receipt, const ChatSession& metadata, std::string& error, std::stop_token stop) const
	{
		try
		{
			if (stop.stop_requested() || !root.is_absolute() || !paths::IsControllerLocalWorkspace(metadata) ||
			    metadata.workspace_isolation_kind != paths::kPendingGitWorktreeIsolationKind ||
			    paths::IsLinkOrReparsePointNoThrow(root) || paths::IsLinkOrReparsePointNoThrow(receipt) ||
			    receipt.parent_path() != root / ".worktree-launch") return false;
			const auto witness = platform::PublishedFileChangeWitness::Capture(receipt);
			const auto bytes = witness ? witness->ReadBounded(64 * 1024, stop) : std::nullopt;
			if (!bytes) return false;
			const nlohmann::json record = nlohmann::json::parse(*bytes);
			if (!record.is_object() || record.size() != 9 || record.at("chatId") != metadata.id ||
			    record.at("createdAt") != metadata.created_at || !record.at("branch").get<std::string>().empty() ||
			    !record.at("baseSha").get<std::string>().empty()) return false;
			const std::filesystem::path source = paths::PathFromUtf8(record.at("source").get<std::string>());
			std::error_code ec;
			const std::filesystem::path physical_source = std::filesystem::canonical(source, ec);
			if (ec || physical_source != source || !paths::IsDirectoryNoThrow(source)) return false;
			const std::filesystem::path requested = std::filesystem::canonical(paths::PathFromUtf8(metadata.workspace_directory), ec);
			if (ec || !paths::IsSameOrInsideRoot(source, requested)) return false;
			const bool managed = record.at("managedRepository").get<bool>();
			if (!managed)
			{
				std::string top;
				if (!GitOutput(requested, "rev-parse --show-toplevel", &top, &error, stop) ||
				    paths::NormalizeExistingOrAbsolutePath(paths::PathFromUtf8(top)) != source) return false;
			}
			else if (requested != source) return false;
			AppState snapshot;
			snapshot.data_root = root;
			std::filesystem::path preferred;
			if (!PhysicalWorktreeRootForChat(snapshot, source, BranchNameForChat(metadata), preferred, error)) return false;
			const std::filesystem::path worktree = paths::PathFromUtf8(record.at("worktree").get<std::string>());
			const std::filesystem::path repository = paths::PathFromUtf8(record.at("repository").get<std::string>());
			if (worktree != preferred || repository != (managed ? ManagedRepositoryRoot(snapshot, source, metadata.id) : source)) return false;
			if (!managed && paths::IsLinkOrReparsePointNoThrow(repository / ".git")) return false;
			const auto absent = [&](const std::filesystem::path& path)
			{
				std::error_code error;
				const auto status = std::filesystem::symlink_status(path, error);
				return error == std::errc::no_such_file_or_directory || (!error && status.type() == std::filesystem::file_type::not_found);
			};
			if (!absent(worktree) || (managed && !absent(repository))) return false;
			std::vector<std::filesystem::path> artifacts{worktree, receipt};
			if (managed) artifacts.push_back(repository);
			const std::filesystem::path owned = paths::AbsolutePathNoThrow(root).lexically_normal();
			for (const auto& artifact : artifacts)
			{
				if (!paths::IsSameOrInsideRoot(root, artifact)) return false;
				for (auto path = paths::AbsolutePathNoThrow(artifact).lexically_normal(); ; path = path.parent_path())
				{
					if (paths::IsLinkOrReparsePointNoThrow(path)) return false;
					if (path == owned) break;
					if (path.empty() || path == path.parent_path()) return false;
				}
			}
			return !stop.stop_requested() && witness->Current();
		}
		catch (const std::exception&) { return false; }
	}

	namespace
	{
		// Journals written before this moment belong to an earlier process, whose `git worktree add` may still be running.
		// Whole seconds in a 64-bit value: the clock's own representation can be 128 bits wide, which is not portably atomic.
		long long FileTimeSeconds(std::filesystem::file_time_type time) { return static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(time.time_since_epoch()).count()); }
		std::atomic<long long> g_workspace_intent_epoch{FileTimeSeconds(std::filesystem::file_time_type::clock::now())};
		constexpr std::chrono::seconds kWorkspaceIntentQuietPeriod{60};

		/// True only when every file under the directory is byte-identical to the base commit, so removing it loses nothing.
		/// Missing files are expected after an interrupted checkout; any changed, added or unreadable entry answers false.
		bool DirectoryHoldsOnlyBaseFiles(const std::filesystem::path& repository, const std::filesystem::path& directory, const std::string& base, std::stop_token stop)
		{
			const std::string scope = "--no-optional-locks -c core.quotePath=false --work-tree=" + uam::shell::EscapeArg(uam::paths::Utf8PathString(directory)) + " ";
			const auto read = [&](const std::string& arguments, std::string& output)
			{
				const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(repository, scope + arguments), kVcsCommandTimeoutMs, stop);
				if (stop.stop_requested() || !CommandSucceeded(result) || result.output_truncated) return false;
				output = result.output;
				return true;
			};
			std::string changed, present, tracked;
			if (!read("diff --no-renames --name-status " + uam::shell::EscapeArg(base) + " --", changed) ||
			    !read("ls-files --others", present) || !read("ls-tree -r --name-only " + uam::shell::EscapeArg(base), tracked)) return false;
			const auto each = [](const std::string& text, const std::function<bool(const std::string&)>& accept)
			{
				std::istringstream lines(text);
				std::string line;
				while (std::getline(lines, line))
				{
					if (!line.empty() && line.back() == '\r') line.pop_back();
					if (!line.empty() && !accept(line)) return false;
				}
				return true;
			};
			std::set<std::string> base_files;
			(void)each(tracked, [&](const std::string& line) { base_files.insert(line); return true; });
			return each(changed, [](const std::string& line) { return line.starts_with("D\t"); }) &&
			    each(present, [&](const std::string& line) { return base_files.contains(line); });
		}
	}

	std::filesystem::file_time_type SetWorkspaceIntentProcessEpochForTests(std::filesystem::file_time_type epoch)
	{
		return std::filesystem::file_time_type(std::chrono::duration_cast<std::filesystem::file_time_type::duration>(std::chrono::seconds(g_workspace_intent_epoch.exchange(FileTimeSeconds(epoch)))));
	}

	bool GitWorktreeService::WorkspaceCreationUnfinished(const std::filesystem::path& worktree, std::stop_token stop) const
	{
		// Git holds this lock from registering a new worktree until its checkout completes.
		std::string lock;
		return !GitOutput(worktree, "rev-parse --path-format=absolute --git-path locked", &lock, nullptr, stop) || lock.empty() ||
		    uam::paths::PathExistsNoThrow(uam::paths::PathFromUtf8(lock));
	}

	FailedWorkspaceIntent GitWorktreeService::ClearFailedWorkspaceIntent(const std::filesystem::path& root, const std::filesystem::path& receipt, const std::string& receipt_text, const ChatSession& metadata, std::string& notice, std::stop_token stop) const
	{
		try
		{
			const nlohmann::json record = nlohmann::json::parse(receipt_text);
			if (record.at("chatId") != metadata.id || record.at("createdAt") != metadata.created_at) return FailedWorkspaceIntent::Preserved;
			const std::filesystem::path source = paths::PathFromUtf8(record.at("source").get<std::string>());
			const std::filesystem::path repository = paths::PathFromUtf8(record.at("repository").get<std::string>());
			const std::filesystem::path worktree = paths::PathFromUtf8(record.at("worktree").get<std::string>());
			const std::string branch = record.at("branch").get<std::string>();
			const std::string base = record.at("baseSha").get<std::string>();
			const auto absent = [](const std::filesystem::path& path)
			{
				std::error_code error;
				const auto status = std::filesystem::symlink_status(path, error);
				return error == std::errc::no_such_file_or_directory || (!error && status.type() == std::filesystem::file_type::not_found);
			};
			if (worktree.empty() || !paths::IsSameOrInsideRoot(root, worktree)) return FailedWorkspaceIntent::Preserved;
			if (record.at("managedRepository").get<bool>())
			{
				AppState snapshot;
				snapshot.data_root = root;
				// ponytail: a leftover managed repository or its worktree is never removed here, so a crash mid-snapshot stays refused; resume or remove it once the owner decides.
				return repository == ManagedRepositoryRoot(snapshot, source, metadata.id) && absent(worktree) && absent(repository) ? FailedWorkspaceIntent::Cleared : FailedWorkspaceIntent::Preserved;
			}
			if (repository != source) return FailedWorkspaceIntent::Preserved;
			const bool directory = !absent(worktree);
			// Without a recorded branch, creation never reached `git worktree add`, so an occupied target is not this chat's.
			if (branch.empty()) return directory ? FailedWorkspaceIntent::Preserved : FailedWorkspaceIntent::Cleared;
			if (base.empty()) return FailedWorkspaceIntent::Preserved;
			const std::string branch_ref = "refs/heads/" + branch;
			std::vector<LinkedWorktree> linked;
			if (!ListLinkedWorktrees(repository, linked, stop)) return FailedWorkspaceIntent::Preserved;
			const auto names_intent = [&](const LinkedWorktree& candidate) { return candidate.branch == branch_ref || SamePhysicalPath(candidate.path, worktree); };
			const auto entry = std::ranges::find_if(linked, names_intent);
			// A registered worktree that Git finished creating, or the branch checked out elsewhere, is never a failed creation.
			if (entry != linked.end() && (!SamePhysicalPath(entry->path, worktree) || !(entry->locked || entry->prunable))) return FailedWorkspaceIntent::Preserved;
			const bool registered = entry != linked.end();

			std::error_code time_error;
			const std::filesystem::file_time_type written = std::filesystem::last_write_time(receipt, time_error);
			if (time_error) return FailedWorkspaceIntent::Preserved;
			if (FileTimeSeconds(written) < g_workspace_intent_epoch.load())
			{
				// ponytail: activity is judged from the journal and the first 5000 entries; a silent longer stall is treated as dead. Track the Git process itself if that ever misfires.
				std::filesystem::file_time_type newest = written;
				std::error_code walk_error;
				int seen = 0;
				if (directory)
					for (std::filesystem::recursive_directory_iterator entries(worktree, std::filesystem::directory_options::skip_permission_denied, walk_error), end; !walk_error && entries != end && seen < 5000; entries.increment(walk_error), ++seen)
					{
						std::error_code entry_error;
						const std::filesystem::file_time_type modified = entries->last_write_time(entry_error);
						if (!entry_error && modified > newest) newest = modified;
					}
				if (std::filesystem::file_time_type::clock::now() - newest < kWorkspaceIntentQuietPeriod) return FailedWorkspaceIntent::InProgress;
			}

			// A branch left by a failed `git worktree add` holds no work while it still names the recorded base.
			const ProcessExecutionResult reference = RunCommand(BuildGitCommandInDirectory(repository, "rev-parse --verify --quiet --end-of-options " + shell::EscapeArg(branch_ref)), kVcsCommandTimeoutMs, stop);
			if (stop.stop_requested() || reference.timed_out || reference.canceled || reference.output_truncated) return FailedWorkspaceIntent::Preserved;
			const std::string head = strings::Trim(reference.output);
			const bool branch_exists = reference.exit_code != 1;
			if (branch_exists ? !(CommandSucceeded(reference) && head == base) : !head.empty()) return FailedWorkspaceIntent::Preserved;

			if (directory)
			{
				const std::filesystem::path owned = paths::AbsolutePathNoThrow(root).lexically_normal();
				for (std::filesystem::path path = paths::AbsolutePathNoThrow(worktree).lexically_normal(); path != owned; path = path.parent_path())
					if (paths::IsLinkOrReparsePointNoThrow(path) || path.empty() || path == path.parent_path()) return FailedWorkspaceIntent::Preserved;
				if (DirectoryHoldsOnlyBaseFiles(repository, worktree, base, stop))
				{
					if (registered) (void)GitCommand(repository, "worktree remove --force --force " + shell::EscapeArg(paths::Utf8PathString(worktree)));
					else (void)paths::RemoveAllNoThrow(worktree);
				}
				if (!absent(worktree))
				{
					// Anything UAM cannot prove unchanged is kept: moved beside its planned path, never deleted.
					const std::filesystem::path aside = paths::PathFromUtf8(paths::Utf8PathString(worktree) + ".interrupted-" + time::SteadyEpochNanosecondsTokenNow());
					std::error_code move_error;
					std::filesystem::rename(worktree, aside, move_error);
					if (move_error) return FailedWorkspaceIntent::Preserved;
					notice = "An interrupted worktree with changed files was kept at " + paths::Utf8PathString(aside) + ", and a new one was created.";
				}
			}
			// The retry picks its own branch, so one that still names the base and that no worktree uses is removed.
			if (branch_exists && ListLinkedWorktrees(repository, linked, {}) && std::ranges::none_of(linked, [&](const LinkedWorktree& candidate) { return candidate.branch == branch_ref; }))
				(void)GitCommand(repository, "update-ref -d " + shell::EscapeArg(branch_ref) + " " + shell::EscapeArg(base));
			return FailedWorkspaceIntent::Cleared;
		}
		catch (const std::exception&) { return FailedWorkspaceIntent::Preserved; }
	}

	bool GitWorktreeService::ValidatePreparedWorkspace(const std::filesystem::path& root, const std::filesystem::path& receipt, const ChatSession& metadata, std::string& error, std::stop_token stop) const
	{
		try
		{
			if (uam::paths::IsLinkOrReparsePointNoThrow(receipt) || !uam::paths::IsSameOrInsideRoot(root, receipt)) return false;
			std::string receipt_text;
			if (!uam::io::TryReadTextFile(receipt, receipt_text, 64 * 1024))
			{
				error = "Could not read the prepared workspace record, so the workspace was kept.";
				return false;
			}
			const nlohmann::json record = nlohmann::json::parse(receipt_text);
			const std::filesystem::path repository = uam::paths::PathFromUtf8(record.at("repository").get<std::string>());
			const std::filesystem::path worktree = uam::paths::PathFromUtf8(metadata.workspace_worktree_directory);
			AppState snapshot;
			snapshot.data_root = root;
			const std::filesystem::path source = uam::paths::PathFromUtf8(metadata.workspace_source_directory);
			const std::filesystem::path expected_repository = record.at("managedRepository").get<bool>() ? ManagedRepositoryRoot(snapshot, source, metadata.id) : source;
			if (repository != expected_repository || metadata.workspace_isolation_kind != uam::paths::kGitWorktreeIsolationKind) return false;
			if (record.at("chatId") != metadata.id || record.at("createdAt") != metadata.created_at ||
			    record.at("source") != metadata.workspace_source_directory || record.at("worktree") != metadata.workspace_worktree_directory ||
			    record.at("branch") != metadata.workspace_branch_name || record.at("baseSha") != metadata.workspace_base_ref ||
			    !uam::paths::IsSameOrInsideRoot(root, worktree)) return false;
			if (uam::paths::IsLinkOrReparsePointNoThrow(root) || uam::paths::IsLinkOrReparsePointNoThrow(repository) ||
			    uam::paths::IsLinkOrReparsePointNoThrow(repository / ".git") || uam::paths::IsLinkOrReparsePointNoThrow(worktree / ".git")) return false;
			const std::filesystem::path owned_root = uam::paths::NormalizeExistingOrAbsolutePath(root);
			std::vector<std::filesystem::path> owned_artifacts{worktree, receipt};
			if (record.at("managedRepository").get<bool>()) owned_artifacts.push_back(repository);
			for (const std::filesystem::path& artifact : owned_artifacts)
			{
				for (std::filesystem::path path = uam::paths::AbsolutePathNoThrow(artifact); !path.empty(); path = path.parent_path())
				{
					if (uam::paths::IsLinkOrReparsePointNoThrow(path)) return false;
					if (uam::paths::NormalizeExistingOrAbsolutePath(path) == owned_root) break;
					if (path == path.parent_path() || !uam::paths::IsSameOrInsideRoot(root, path)) return false;
				}
			}

			std::string common, expected_common, top_level, branch, head, reference;
			if (!GitOutput(worktree, "rev-parse --path-format=absolute --git-common-dir", &common, &error, stop) ||
			    !GitOutput(repository, "rev-parse --path-format=absolute --git-common-dir", &expected_common, &error, stop) ||
			    !GitOutput(worktree, "rev-parse --show-toplevel", &top_level, &error, stop) ||
			    !GitOutput(worktree, "symbolic-ref --short HEAD", &branch, &error, stop) ||
			    !GitOutput(worktree, "rev-parse HEAD", &head, &error, stop) ||
			    !GitOutput(repository, "rev-parse --verify --end-of-options " + uam::shell::EscapeArg("refs/heads/" + metadata.workspace_branch_name), &reference, &error, stop)) return false;
			return uam::paths::NormalizeExistingOrAbsolutePath(uam::paths::PathFromUtf8(common)) == uam::paths::NormalizeExistingOrAbsolutePath(uam::paths::PathFromUtf8(expected_common)) &&
			    uam::paths::NormalizeExistingOrAbsolutePath(uam::paths::PathFromUtf8(top_level)) == uam::paths::NormalizeExistingOrAbsolutePath(worktree) &&
			    branch == metadata.workspace_branch_name && head == metadata.workspace_base_ref && reference == head;
		}
		catch (const std::exception&) { error = "Prepared workspace ownership could not be verified."; return false; }
	}

	GitWorktreeOperationResult GitWorktreeService::CreateForChatCore(AppState& app, ChatSession& chat, bool persist, const GitWorktreeIntentRecorder& record, std::stop_token stop, bool automatic_unborn_snapshot) const
	{
		GitWorktreeOperationResult result;
		std::string pull_warning, snapshot_warning;
		if (!ValidatePendingGitBaseOverrideScope(app, chat, result.message)) return result;
		if (stop.stop_requested()) { result.message = "Workspace preparation was canceled."; return result; }
		if (!app.settings.git_enabled) { result.message = "Git is disabled in Settings."; return result; }
		if (!uam::paths::IsControllerLocalWorkspace(chat))
		{
			result.message = std::string(kRemoteWorkspaceUnsupported);
			return result;
		}
		result.status = Status(app, chat);
		if (!result.status.isolated)
		{
			if (const vcs_choice::Decision decision = vcs_choice::Decide(app.settings, EffectiveSourceWorkspace(app, chat)); decision.follow == vcs_choice::Follow::Undecided)
			{ result.message = vcs_choice::UndecidedRefusal(vcs_choice::UndecidedMessage(*decision.conflict)); return result; }
		}
		if (result.status.isolated)
		{
			CompleteSuccessfulResult(result, result.status, "Chat already has an isolated Git worktree.");
			return result;
		}
		const std::filesystem::path source_root = result.status.is_git_repository ? uam::paths::PathFromUtf8(result.status.source_directory) : EffectiveSourceWorkspace(app, chat);
		const bool unborn_source = result.status.is_git_repository && automatic_unborn_snapshot && app.settings.git_auto_worktree &&
		    !chat.git_base_branch_override && uam::strings::Trim(app.settings.git_default_base_branch).empty() &&
		    IsVerifiedUnbornRepository(source_root, stop);
		if (unborn_source && !app.settings.git_snapshot_plain_folders)
		{ result.message = "This repository has no commits; make a first commit or turn on plain-folder snapshots in Git settings."; return result; }
		const bool managed_repository = !result.status.is_git_repository || unborn_source;
		LocalSnapshotSource source_kind = LocalSnapshotSource::Unknown;
		if (managed_repository && !unborn_source)
		{
			source_kind = FollowedSnapshotSource(app.settings, source_root);
			if (source_kind == LocalSnapshotSource::Git || source_kind == LocalSnapshotSource::Unknown)
			{
				result.message = source_kind == LocalSnapshotSource::Git ? "Source Git metadata could not be verified, so no snapshot was created." : "The source folder is unavailable; restore it, then retry.";
				return result;
			}
			result.message = ManagedSnapshotDisabledReason(app, chat);
			if (!result.message.empty()) return result;
		}
		const std::filesystem::path repository = managed_repository ? ManagedRepositoryRoot(app, source_root, chat.id) : source_root;
		const std::string selected_base = uam::strings::Trim(chat.git_base_branch_override.value_or(app.settings.git_default_base_branch));
		std::string override_head;
		if (chat.git_base_branch_override)
		{
			std::string attached_branch;
			if (!app.settings.git_auto_worktree || managed_repository ||
			    !GitOutput(repository, "symbolic-ref --quiet --short HEAD", &attached_branch, &result.message, stop) || attached_branch.empty() ||
			    chat.git_base_branch_override->size() > 255 || std::ranges::any_of(*chat.git_base_branch_override, [](unsigned char c) { return c < 32 || c == 127; }) ||
			    (!selected_base.empty() && !GitCommand(repository, "check-ref-format --branch " + uam::shell::EscapeArg(selected_base), &result.message, stop)))
			{ result.message = "A Git base override requires an attached local Git workspace and automatic worktrees."; return result; }
			const std::string reference = selected_base.empty() ? "HEAD" : "refs/heads/" + selected_base;
			if (!GitOutput(repository, "rev-parse --verify --end-of-options " + uam::shell::EscapeArg(reference + "^{commit}"), &override_head, &result.message, stop)) return result;
		}
		if (record && !managed_repository && app.settings.git_pull_before_chat)
		{
			std::string common_directory;
			if (!GitOutput(repository, "rev-parse --path-format=absolute --git-common-dir", &common_directory, &result.message, stop)) return result;
			// A directly selected UAM snapshot is still owned storage, even in a new chat.
			const bool owned_baseline = !app.data_root.empty() && PathIsWithin(paths::NormalizeExistingOrAbsolutePath(paths::PathFromUtf8(common_directory)), paths::NormalizeExistingOrAbsolutePath(app.data_root / "worktrees"));
			if (!owned_baseline && !PullCheckedOutBase(repository, selected_base, result.message, pull_warning, stop)) return result;
		}
		if (chat.git_base_branch_override && record && app.settings.git_pull_before_chat)
		{
			const std::string reference = selected_base.empty() ? "HEAD" : "refs/heads/" + selected_base;
			if (!GitOutput(repository, "rev-parse --verify --end-of-options " + uam::shell::EscapeArg(reference + "^{commit}"), &override_head, &result.message, stop)) return result;
		}
		std::filesystem::path preferred_worktree;
		if (!PhysicalWorktreeRootForChat(app, source_root, BranchNameForChat(chat), preferred_worktree, result.message)) return result;
		GitWorktreeCreationIntent intent{source_root, repository, preferred_worktree, {}, {}, managed_repository};
		if (record && !record(intent, result.message)) return result;
		// Once owned mutation begins, finish bookkeeping; cancellation only revokes publication.
		// Only the first SVN through Git import and a new snapshot of a folder, which can take long, still stop: their
		// failure paths remove what they made.
		const std::stop_token import_stop = stop;
		if (record) stop = {};
		std::string head;
		// SVN through Git (#521): the chat's managed repository is a shared clone of the UAM-owned mirror of the working
		// copy, starting at the checkout's committed revision; nothing is copied from the checkout.
		const bool svn_mirror = managed_repository && source_kind == LocalSnapshotSource::Svn && !unborn_source &&
		    uam::vcs_choice::UsesSvnThroughGit(app.settings, source_root);
		std::string svn_mirror_upstream;
		if (svn_mirror)
		{
			if (uam::paths::PathExistsNoThrow(repository))
			{
				result.message = "A managed snapshot folder for this chat already exists.";
				return result;
			}
			std::error_code ec;
			if (!uam::paths::CreateDirectoriesNoThrow(repository.parent_path(), &ec))
			{
				result.message = "Could not create the snapshot folder for this chat.";
				return result;
			}
			const SvnGitMirrorChatRepository created = CreateSvnGitMirrorChatRepository({app.data_root, source_root, {}, import_stop}, repository, CreateSvnGitMirrorRunner());
			if (!created.ok)
			{
				if (!created.diagnostic.empty()) diagnostics::Write("[Worktree] SVN mirror: " + created.diagnostic);
				(void)uam::paths::RemoveAllNoThrow(repository);
				result.message = created.error;
				return result;
			}
			override_head = created.start_commit;
			svn_mirror_upstream = created.upstream_remote_ref;
			snapshot_warning = created.warning;
		}
		else if (managed_repository)
		{
			std::vector<SnapshotFile> files;
			std::set<std::filesystem::path> svn_ignored;
			std::vector<std::filesystem::path> skipped_links, unreadable_repositories;
			std::vector<std::string> svn_rules;
			if (source_kind == LocalSnapshotSource::Svn && (!SvnIgnoredSnapshotPaths(source_root, svn_ignored, result.message, stop) || !SvnIgnoreRules(source_root, svn_rules, result.message, stop))) return result;
			if (!CollectSnapshotFiles(app, source_root, unborn_source, files, result.message, svn_ignored, skipped_links, unreadable_repositories, import_stop))
			{
				return result;
			}
			const auto names = [](const std::vector<std::filesystem::path>& listed)
			{
				std::string text;
				for (std::size_t index = 0; index < std::min<std::size_t>(listed.size(), 3); ++index)
					text += (index ? ", " : "") + paths::PortablePathString(listed[index]);
				if (listed.size() > 3) text += " and " + std::to_string(listed.size() - 3) + " more";
				return text;
			};
			if (!skipped_links.empty())
				snapshot_warning = "Links pointing outside the workspace were not copied (" + names(skipped_links) + ")";
			if (!unreadable_repositories.empty())
				snapshot_warning += std::string(snapshot_warning.empty() ? "Ignored files" : ", and ignored files") + " in unreadable nested repositories were copied (" + names(unreadable_repositories) + ")";
			if (!snapshot_warning.empty()) snapshot_warning += ".";
			if (unborn_source && !IsVerifiedUnbornRepository(source_root, stop))
			{ result.message = "The source repository changed before its isolation baseline was created."; return result; }
			if (uam::paths::PathExistsNoThrow(repository))
			{
				diagnostics::Write("[Worktree] Managed repository path already exists: " + uam::paths::Utf8PathString(repository));
				result.message = "A managed snapshot folder for this chat already exists.";
				return result;
			}
			std::error_code ec;
			if (!uam::paths::CreateDirectoriesNoThrow(repository, &ec))
			{
				diagnostics::Write("[Worktree] Failed to create managed repository directory: " + ec.message());
				result.message = "Could not create the snapshot folder for this chat.";
				return result;
			}
			auto cleanup_managed_repository = [&repository]()
			{
				std::error_code cleanup_error;
				uam::paths::RemoveAllNoThrow(repository, &cleanup_error);
			};
			if (!GitCommand(repository, "init", &result.message, import_stop) ||
			    !ConfigureSnapshotRepository(repository, result.message, import_stop) ||
			    (source_kind == LocalSnapshotSource::Svn && !MarkSvnSnapshot(repository, result.message, import_stop)) ||
			    !CopySnapshotFiles(files, repository, result.message, import_stop) ||
			    !GitCommand(repository, "add -A", &result.message, import_stop) ||
			    !GitCommand(repository, "-c commit.gpgsign=false commit --allow-empty -m " + uam::shell::EscapeArg("UAM isolation baseline"), &result.message, import_stop) ||
			    !WriteSnapshotExcludes(repository, svn_ignored, svn_rules, result.message, import_stop))
			{
				cleanup_managed_repository();
				return result;
			}
		}

		const std::string base_branch = managed_repository ? std::string() : selected_base;
		if (!base_branch.empty() && (base_branch.size() > 255 ||
		    std::ranges::any_of(base_branch, [](unsigned char c) { return c < 32 || c == 127; }) ||
		    !GitCommand(repository, "check-ref-format --branch " + uam::shell::EscapeArg(base_branch), &result.message, stop)))
		{
			result.message = "The default Git base branch is invalid.";
			return result;
		}
		const std::string base_ref = base_branch.empty() ? "HEAD" : "refs/heads/" + base_branch;
		head = override_head;
		if (head.empty() && !GitOutput(repository, "rev-parse --verify --end-of-options " + uam::shell::EscapeArg(base_ref + "^{commit}"), &head, &result.message, stop))
		{
			if (!base_branch.empty())
			{
				result.message = "The default base branch " + base_branch + " is missing; create it or clear it in Git settings.";
				return result;
			}
			std::string head_ref;
			if (!managed_repository && GitOutput(repository, "symbolic-ref -q HEAD", &head_ref, nullptr, stop) && !head_ref.empty())
			{
				const ProcessExecutionResult reference = RunCommand(BuildGitCommandInDirectory(repository, "show-ref --verify --quiet " + uam::shell::EscapeArg(head_ref)), kVcsCommandTimeoutMs, stop);
				if (!reference.timed_out && !reference.canceled && reference.exit_code == 1)
				{
					result.message = "Make a first commit before creating a worktree for this repository.";
				}
			}
			if (managed_repository)
			{
				std::error_code cleanup_error;
				uam::paths::RemoveAllNoThrow(repository, &cleanup_error);
			}
			return result;
		}

		std::string branch_name;
		std::filesystem::path worktree_root;
		if (!ChooseWorktreeName(app, source_root, repository, chat, branch_name, worktree_root, result.message, false, stop))
		{
			if (managed_repository) (void)uam::paths::RemoveAllNoThrow(repository);
			return result;
		}
		if (uam::paths::PathExistsNoThrow(worktree_root))
		{
			diagnostics::Write("[Worktree] Worktree path already exists: " + uam::paths::Utf8PathString(worktree_root));
			result.message = "A worktree folder for this chat already exists.";
			if (managed_repository)
			{
				std::error_code cleanup_error;
				uam::paths::RemoveAllNoThrow(repository, &cleanup_error);
			}
			return result;
		}
		intent.worktree = worktree_root;
		intent.branch = branch_name;
		intent.base_sha = head;
		if (stop.stop_requested() || (record && !record(intent, result.message))) return result;
		std::error_code ec;
		if (!uam::paths::CreateDirectoriesNoThrow(worktree_root.parent_path(), &ec))
		{
			result.message = "Failed to create worktree parent directory.";
			if (managed_repository)
			{
				std::error_code cleanup_error;
				uam::paths::RemoveAllNoThrow(repository, &cleanup_error);
			}
			return result;
		}

		// A snapshot's checkout writes every file a second time, so it still stops too.
		const ProcessExecutionResult add_result = RunCommand(BuildGitCommandInDirectory(repository, "worktree add -b " + uam::shell::EscapeArg(branch_name) + " " + uam::shell::EscapeArg(uam::paths::Utf8PathString(worktree_root)) + " " + uam::shell::EscapeArg(head)), kVcsCommandTimeoutMs, managed_repository && !svn_mirror ? import_stop : stop);
		if (!CommandSucceeded(add_result))
		{
			result.message = CommandOutputAndErrorOr(add_result, "Failed to create Git worktree.");
			if (managed_repository)
			{
				std::error_code cleanup_error;
				// This path was free a moment ago, so whatever is there is this checkout's.
				uam::paths::RemoveAllNoThrow(worktree_root, &cleanup_error);
				uam::paths::RemoveAllNoThrow(repository, &cleanup_error);
			}
			return result;
		}

		if (svn_mirror) SetSvnMirrorUpstream(repository, svn_mirror_upstream, branch_name);
		const std::string previous_isolation_kind = chat.workspace_isolation_kind;
		chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		chat.workspace_source_directory = uam::paths::Utf8PathString(source_root);
		chat.workspace_base_ref = head;
		chat.workspace_branch_name = branch_name;
		chat.workspace_worktree_directory = uam::paths::Utf8PathString(worktree_root);
		chat.updated_at = uam::time::TimestampNow();

		std::string save_error;
		if (persist && !SaveChat(app, chat, &save_error))
		{
			result.message = save_error;
			GitCommand(repository, "worktree remove --force " + uam::shell::EscapeArg(uam::paths::Utf8PathString(worktree_root)));
			GitCommand(repository, "branch -D " + uam::shell::EscapeArg(branch_name));
			if (managed_repository)
			{
				std::error_code cleanup_error;
				uam::paths::RemoveAllNoThrow(repository, &cleanup_error);
			}
			chat.workspace_isolation_kind = previous_isolation_kind;
			chat.workspace_source_directory.clear();
			chat.workspace_base_ref.clear();
			chat.workspace_branch_name.clear();
			chat.workspace_worktree_directory.clear();
			return result;
		}

		const std::string message = svn_mirror ? "Created a Git worktree on the SVN mirror at the working copy's revision; Pull and Publish cross to SVN."
		    : managed_repository ? "Created an isolated Git worktree from a local UAM-managed baseline." : result.status.source_dirty ? "Created an isolated Git worktree from HEAD; uncommitted source changes were not copied." : "Created isolated Git worktree.";
		CompleteSuccessfulResult(result, Status(app, chat), message);
		if (!pull_warning.empty()) result.status.warning = std::move(pull_warning);
		else if (!snapshot_warning.empty()) result.status.warning = std::move(snapshot_warning);
		else if (result.status.source_dirty && !result.status.managed_repository)
			result.status.warning = "Your uncommitted changes were kept in the source folder and not copied into the new worktree.";
		return result;
	}

	GitWorktreeOperationResult GitWorktreeService::CreateBranchForChat(const AppState& app, const ChatSession& source, ChatSession& branch, const std::string& checkpoint_sha) const
	{
		GitWorktreeOperationResult result;
		if (!app.settings.git_enabled) { result.message = "Git is disabled in Settings."; return result; }
		if (!uam::paths::IsControllerLocalWorkspace(source) || !uam::paths::IsControllerLocalWorkspace(branch))
		{
			result.message = std::string(kRemoteWorkspaceUnsupported);
			return result;
		}
		if (!uam::paths::HasGitWorktreeSource(source) || !uam::paths::HasGitWorktreeDirectory(source) ||
		    !uam::paths::IsDirectoryNoThrow(uam::paths::PathFromUtf8(source.workspace_worktree_directory)))
		{
			result.message = "The source chat's isolated worktree is unavailable.";
			return result;
		}
		if (!IsGitObjectId(checkpoint_sha))
		{
			result.message = "The branch checkpoint is missing or invalid.";
			return result;
		}

		const std::filesystem::path source_root = uam::paths::PathFromUtf8(source.workspace_source_directory);
		const std::filesystem::path parent_managed_repository = ManagedRepositoryRoot(app, source_root, source.id);
		const bool managed_repository = uam::paths::IsDirectoryNoThrow(parent_managed_repository);
		const std::filesystem::path parent_repository = managed_repository ? parent_managed_repository : source_root;
		if (!GitCommand(parent_repository, "cat-file -e " + uam::shell::EscapeArg(checkpoint_sha + "^{commit}"), &result.message))
		{
			result.base_unavailable = true;
			result.message = "The branch checkpoint is no longer available in the source repository.";
			return result;
		}

		const std::filesystem::path repository = managed_repository ? ManagedRepositoryRoot(app, source_root, branch.id) : parent_repository;
		std::string branch_name;
		std::filesystem::path worktree;
		if (!ChooseWorktreeName(app, source_root, parent_repository, branch, branch_name, worktree, result.message, true)) return result;
		if (uam::paths::PathExistsNoThrow(repository) && managed_repository)
		{
			result.message = "The branch's managed repository path already exists.";
			return result;
		}
		if (uam::paths::PathExistsNoThrow(worktree))
		{
			result.message = "The branch worktree path already exists.";
			return result;
		}
		std::error_code ec;
		if (!uam::paths::CreateDirectoriesNoThrow(worktree.parent_path(), &ec))
		{
			diagnostics::Write("[Worktree] Failed to create the branch worktree directory: " + ec.message());
			result.message = "Could not create the worktree folder for this branch.";
			return result;
		}
		std::string svn_mirror_upstream;
		const SvnGitMirrorRunner mirror_run = CreateSvnGitMirrorRunner();
		if (managed_repository && !SvnGitMirrorOfChatRepository({app.data_root}, parent_repository, mirror_run).empty())
		{
			// A chat on the SVN mirror branches into another one, so the branch can pull and publish like its parent.
			const SvnGitMirrorChatRepository created = BranchSvnGitMirrorChatRepository({app.data_root, source_root}, parent_repository, source.workspace_branch_name, checkpoint_sha, repository, mirror_run);
			if (!created.ok)
			{
				if (!created.diagnostic.empty()) diagnostics::Write("[Worktree] SVN mirror: " + created.diagnostic);
				(void)uam::paths::RemoveAllNoThrow(repository, &ec);
				result.message = created.error;
				return result;
			}
			svn_mirror_upstream = created.upstream_remote_ref;
		}
		else if (managed_repository)
		{
			const ProcessExecutionResult clone = RunCommand(uam::vcs::HardenedGitShellCommand("clone --no-hardlinks --quiet --origin origin " +
			    uam::shell::EscapeArg(uam::paths::Utf8PathString(parent_repository)) + " " +
			    uam::shell::EscapeArg(uam::paths::Utf8PathString(repository))));
			if (!CommandSucceeded(clone) ||
			    !GitCommand(repository, "remote remove origin", &result.message) ||
			    !ConfigureSnapshotRepository(repository, result.message) ||
			    (IsSvnSnapshot(parent_repository) && !MarkSvnSnapshot(repository, result.message)) ||
			    !CopySnapshotExcludes(parent_repository, repository, result.message))
			{
				if (!CommandSucceeded(clone)) result.message = CommandOutputAndErrorOr(clone, "Failed to clone the source chat's managed repository.");
				(void)uam::paths::RemoveAllNoThrow(repository, &ec);
				return result;
			}
		}

		const ProcessExecutionResult add = RunCommand(BuildGitCommandInDirectory(repository,
		    "worktree add -b " + uam::shell::EscapeArg(branch_name) + " " +
		    uam::shell::EscapeArg(uam::paths::Utf8PathString(worktree)) + " " +
		    uam::shell::EscapeArg(checkpoint_sha)));
		if (!CommandSucceeded(add))
		{
			result.message = CommandOutputAndErrorOr(add, "Failed to create the branch worktree.");
			(void)GitCommand(repository, "worktree remove --force " + uam::shell::EscapeArg(uam::paths::Utf8PathString(worktree)));
			(void)GitCommand(repository, "branch -D " + uam::shell::EscapeArg(branch_name));
			if (managed_repository) (void)uam::paths::RemoveAllNoThrow(repository, &ec);
			return result;
		}

		if (!svn_mirror_upstream.empty()) SetSvnMirrorUpstream(repository, svn_mirror_upstream, branch_name);
		branch.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		branch.workspace_source_directory = uam::paths::Utf8PathString(source_root);
		branch.workspace_worktree_directory = uam::paths::Utf8PathString(worktree);
		branch.workspace_branch_name = branch_name;
		branch.workspace_base_ref = checkpoint_sha;
		CompleteSuccessfulResult(result, Status(app, branch), "Created an isolated branch at the selected message's checkpoint.");
		return result;
	}

	std::string WorktreeFolderKey(const std::filesystem::path& worktree)
	{
		std::error_code ec;
		const std::filesystem::path resolved = std::filesystem::weakly_canonical(worktree, ec);
		return uam::hashing::Hex64(uam::hashing::Fnv1a64(uam::paths::NormalizedPortablePathString(ec ? uam::paths::AbsolutePathNoThrow(worktree).lexically_normal() : resolved)));
	}

	namespace
	{
		constexpr std::size_t kNamedWorktreeFiles = 50;

		/// Git names an ignored folder or a nested repository without looking inside, so UAM does. False when it cannot see everything.
		bool ReadFolderFiles(const std::filesystem::path& root, std::string& state, std::size_t& files, std::filesystem::file_time_type& newest,
		    const std::chrono::steady_clock::time_point deadline, std::stop_token stop)
		{
			std::vector<std::filesystem::path> folders{root};
			std::vector<std::string> found;
			while (!folders.empty())
			{
				const std::filesystem::path folder = std::move(folders.back());
				folders.pop_back();
				std::error_code error;
				for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
				{
					if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) return false;
					const std::filesystem::path path = it->path();
					if (uam::paths::IsLinkOrReparsePointNoThrow(path)) 
					{
						// Named by its place and target, never by where the worktree is, so the same link reads the same after a move.
						std::error_code target_error;
						++files;
						found.push_back(uam::paths::PortablePathString(path.lexically_relative(root)) + "->" + uam::paths::PortablePathString(std::filesystem::read_symlink(path, target_error)));
						continue;
					}
					const bool folder_entry = std::filesystem::is_directory(it->symlink_status(error));
					if (error) return false;
					const std::filesystem::file_time_type modified = std::filesystem::last_write_time(path, error);
					if (error) return false;
					newest = std::max(newest, modified);
					std::string entry = uam::paths::PortablePathString(path.lexically_relative(root)) + ":" + std::to_string(static_cast<std::int64_t>(modified.time_since_epoch().count()));
					if (folder_entry) folders.push_back(path);
					else
					{
						++files;
						if (std::filesystem::is_regular_file(it->symlink_status(error))) entry += ":" + std::to_string(std::filesystem::file_size(path, error));
						if (error) return false;
					}
					found.push_back(std::move(entry));
				}
				if (error) return false;
			}
			std::ranges::sort(found);
			for (const std::string& entry : found) state += "\n" + entry;
			return true;
		}

		/// Adds the files below `folder` that Git was told to overlook but that are on the disk, whatever was written in them since. A list
		/// too long to read at once is read folder by folder. With `deleted`, also those whose deletion Git overlooks; a sparse checkout
		/// leaves out `skip-worktree` files by itself. False when it could not be read.
		bool ReadOverlookedFiles(const std::filesystem::path& worktree, const std::filesystem::path& folder, std::vector<std::string>& found,
		    const std::chrono::steady_clock::time_point deadline, std::stop_token stop, const bool only_direct = false, const bool deleted = false)
		{
			const int remaining_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
			if (remaining_ms <= 0 || stop.stop_requested()) return false;
			const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(folder, "--no-optional-locks ls-files -v -z" +
			    (only_direct ? " -- " + uam::shell::EscapeArg(":(glob)*") : std::string())), remaining_ms, stop);
			if (result.output_truncated && !only_direct)
			{
				if (!ReadOverlookedFiles(worktree, folder, found, deadline, stop, true, deleted)) return false;
				std::error_code error;
				for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
					if (it->path().filename() != ".git" && !uam::paths::IsLinkOrReparsePointNoThrow(it->path()) && uam::paths::IsDirectoryNoThrow(it->path()) &&
					    !uam::paths::PathExistsNoThrow(it->path() / ".git") && !ReadOverlookedFiles(worktree, it->path(), found, deadline, stop, false, deleted)) return false;
				return !error;
			}
			if (!CommandSucceeded(result) || result.output_truncated) return false;
			for (const std::string& entry : GitPathList(result.output))
			{
				if (entry.size() < 3 || (entry[0] != 'S' && (entry[0] < 'a' || entry[0] > 'z'))) continue;
				const std::filesystem::path file = folder / uam::paths::PathFromUtf8(entry.substr(2));
				if (uam::paths::PathExistsNoThrow(file) || (deleted && entry[0] != 'S' && entry[0] != 's')) found.push_back(uam::paths::PortablePathString(file.lexically_relative(worktree)));
			}
			return true;
		}

		/// Reads what a worktree holds beyond its last commit, and in `state` exactly what it is now: branch, commit and every named file.
		/// `newest` is raised to the newest time among those files. False when anything could not be read.
		bool ReadUnsavedFiles(const std::filesystem::path& worktree, GitWorktreeUnsavedWork& work,
		    std::filesystem::file_time_type& newest, const int timeout_ms, std::stop_token stop)
		{
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
			const ProcessExecutionResult branch = RunCommand(BuildGitCommandInDirectory(worktree, "symbolic-ref HEAD"), timeout_ms, stop);
			const ProcessExecutionResult head = RunCommand(BuildGitCommandInDirectory(worktree, "rev-parse HEAD"), timeout_ms, stop);
			std::vector<std::string> overlooked;
			if (!CommandSucceeded(branch) || !CommandSucceeded(head) || HasUnreadableFolder(worktree, stop) || !ReadOverlookedFiles(worktree, worktree, overlooked, deadline, stop)) return false;
			// Git removes ignored files with a clean worktree, so they count as work here.
			const ProcessExecutionResult status = RunCommand(BuildGitCommandInDirectory(worktree, "--no-optional-locks status --porcelain=v1 -z --no-renames --untracked-files=all --ignored=matching --ignore-submodules=none"), timeout_ms, stop);
			if (!CommandSucceeded(status) || status.output_truncated) return false;
			std::string state = branch.output + '\n' + head.output + '\n' + status.output;
			std::vector<std::string> entries = GitPathList(status.output);
			for (const std::string& name : overlooked)
			{
				entries.push_back(" M " + name);
				state += "\n" + name;
			}
			for (const std::string& entry : entries)
			{
				if (entry.size() <= 3) continue;
				const bool ignored = entry.starts_with("!!");
				std::vector<std::string>& names = ignored ? work.ignored : work.changed;
				const std::string name = entry.substr(3);
				++(ignored ? work.ignored_count : work.changed_count);
				const bool named = names.size() < kNamedWorktreeFiles;
				if (named) names.push_back(name);
				const std::filesystem::path file = worktree / uam::paths::PathFromUtf8(name);
				std::error_code error;
				const std::filesystem::file_status type = std::filesystem::symlink_status(file, error);
				if (std::filesystem::is_directory(type))
				{
					std::size_t files = 0;
					if (!ReadFolderFiles(file, state, files, newest, deadline, stop)) return false;
					if (named) names.back() += " (" + std::to_string(files) + (files == 1 ? " file)" : " files)");
				}
				if (type.type() == std::filesystem::file_type::not_found) continue;
				if (error) return false;
				if (std::filesystem::is_symlink(type)) continue;
				const std::filesystem::file_time_type modified = std::filesystem::last_write_time(file, error);
				if (error) return false;
				newest = std::max(newest, modified);
				state += "\n" + std::to_string(static_cast<std::int64_t>(modified.time_since_epoch().count()));
				if (std::filesystem::is_regular_file(type)) state += ":" + std::to_string(std::filesystem::file_size(file, error));
				if (error) return false;
			}
			work.state = uam::hashing::Hex64(uam::hashing::Fnv1a64(state));
			return true;
		}
	}

	namespace
	{
		bool IsInState(const std::filesystem::path& worktree, const std::string& state)
		{
			GitWorktreeUnsavedWork found;
			std::filesystem::file_time_type newest{};
			return ReadUnsavedFiles(worktree, found, newest, 30000, {}) && found.state == state;
		}
	}

	bool GitWorktreeService::InspectRetentionCandidate(const std::filesystem::path& data_root,
	    const std::filesystem::path& source_root, const std::filesystem::path& worktree,
	    const std::vector<std::filesystem::path>& protected_paths, GitWorktreeRetentionCandidate& candidate,
	    std::stop_token stop_token, int retention_days, GitWorktreeUnsavedWork* work) const
	{
		candidate = {};
		if (work != nullptr) *work = {};
		if (stop_token.stop_requested() || retention_days < 1 || retention_days > 3650 || data_root.empty() || source_root.empty() || worktree.empty()) return false;
		std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		const std::function<bool(const std::filesystem::path&, const std::string&, std::string&)> query = [&stop_token, &deadline](const std::filesystem::path& directory, const std::string& arguments, std::string& output)
		{
			const int remaining_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
			if (remaining_ms <= 0 || stop_token.stop_requested()) return false;
			const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(directory, "--no-optional-locks " + arguments), std::min(2000, remaining_ms), stop_token);
			if (!CommandSucceeded(result) || result.output_truncated) return false;
			output = uam::strings::Trim(result.output);
			return true;
		};
		std::string repository_root;
		if (!query(source_root, "rev-parse --show-toplevel", repository_root)) return false;
		// A plain-folder snapshot's worktrees share the bucket of the folder it copied, which holds the snapshot repository itself.
		const std::filesystem::path repository_path = uam::paths::PathFromUtf8(repository_root);
		const std::filesystem::path bucket = IsManagedSnapshotRepository(data_root, repository_path) ? data_root / "worktrees" / repository_path.parent_path().filename() : data_root / "worktrees" /
		    uam::hashing::Hex64(uam::hashing::Fnv1a64(uam::paths::NormalizedPortablePathString(repository_path)));
		const std::filesystem::path absolute = uam::paths::AbsolutePathNoThrow(worktree).lexically_normal();
		const std::filesystem::path owned_root = uam::paths::AbsolutePathNoThrow(bucket).lexically_normal();
		if (absolute == owned_root || !PathIsWithin(absolute, owned_root)) return false;
		if (!OwnedAncestorsAreRealDirectories(absolute, data_root) || OverlapsProtectedPath(absolute, protected_paths)) return false;
		std::error_code error;
		const std::filesystem::file_status marker_status = std::filesystem::symlink_status(absolute / ".git", error);
		if (error || !std::filesystem::is_regular_file(marker_status) || uam::paths::IsLinkOrReparsePointNoThrow(absolute / ".git")) return false;

		std::string common_output;
		std::string expected_common_output;
		std::string admin_output;
		if (!query(absolute, "rev-parse --path-format=absolute --git-common-dir", common_output) ||
		    !query(source_root, "rev-parse --path-format=absolute --git-common-dir", expected_common_output) ||
		    !query(absolute, "rev-parse --absolute-git-dir", admin_output)) return false;
		const std::filesystem::path common = std::filesystem::canonical(uam::paths::PathFromUtf8(common_output), error);
		if (error) return false;
		const std::filesystem::path expected_common = std::filesystem::canonical(uam::paths::PathFromUtf8(expected_common_output), error);
		if (error || common != expected_common) return false;
		const std::filesystem::path admin = std::filesystem::canonical(uam::paths::PathFromUtf8(admin_output), error);
		if (error || admin.parent_path() != common / "worktrees" || uam::paths::IsLinkOrReparsePointNoThrow(uam::paths::PathFromUtf8(admin_output))) return false;
		if (std::filesystem::exists(admin / "locked", error) || error) return false;
		const std::filesystem::path gitdir_file = admin / "gitdir";
		if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(gitdir_file, error)) || error ||
		    std::filesystem::file_size(gitdir_file, error) > 8192 || error) return false;
		const std::filesystem::path back_pointer = std::filesystem::canonical(
		    uam::paths::PathFromUtf8(uam::strings::Trim(uam::io::ReadTextFile(gitdir_file))), error);
		if (error || back_pointer != std::filesystem::canonical(absolute / ".git", error) || error) return false;
		GitWorktreeRetentionCandidate inspected;
		inspected.directory = absolute;
		inspected.administrative_directory = admin;
		if (!query(absolute, "symbolic-ref --short HEAD", inspected.branch_name) ||
		    !query(absolute, "rev-parse HEAD", inspected.head_sha)) return false;
		const std::filesystem::file_time_type cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * retention_days);
		inspected.activity_at = std::filesystem::file_time_type::min();
		const std::vector<std::filesystem::path> activity_paths = {
		    absolute, absolute / ".git", admin / "HEAD", admin / "index", admin / "logs" / "HEAD",
		    common / "refs" / "heads" / uam::paths::PathFromUtf8(inspected.branch_name),
		    common / "logs" / "refs" / "heads" / uam::paths::PathFromUtf8(inspected.branch_name)};
		for (const std::filesystem::path& path : activity_paths)
		{
			const std::filesystem::file_status status = std::filesystem::symlink_status(path, error);
			if (error == std::errc::no_such_file_or_directory) { error.clear(); continue; }
			if (error || uam::paths::IsLinkOrReparsePointNoThrow(path)) return false;
			if (!std::filesystem::exists(status)) continue;
			const std::filesystem::file_time_type modified = std::filesystem::last_write_time(path, error);
			if (error || modified >= cutoff) return false;
			inspected.activity_at = std::max(inspected.activity_at, modified);
		}
		GitWorktreeUnsavedWork found;
		std::string commits;
		// Editing a file changes neither Git's own files nor the top folder, so the changed files' times count as use too.
		if (!ReadUnsavedFiles(absolute, found, inspected.activity_at, 15000, stop_token) || inspected.activity_at >= cutoff) return false;
		deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		if (!query(absolute, "rev-list --count HEAD --not " + uam::shell::EscapeArg("--exclude=" + inspected.branch_name) + " --branches --remotes", commits) ||
		    commits.empty() || commits.size() > 9 || commits.find_first_not_of("0123456789") != std::string::npos || stop_token.stop_requested()) return false;
		found.commits = static_cast<std::size_t>(std::stoul(commits));
		if (work == nullptr && found.Any()) return false;
		// Git keeps the repositories of submodules in use here, does not move such a worktree, and says nothing about their ignored files.
		found.submodules = uam::paths::PathExistsNoThrow(admin / "modules");
		if (work != nullptr) *work = std::move(found);
		candidate = std::move(inspected);
		return true;
	}

	namespace
	{
		constexpr std::string_view kWorktreeCheckPrefix = "checking-worktree-";
		constexpr const char* kMovedFromFile = "uam-moved-from";

		/// Held while a worktree is away from its place to be checked, so a scan never mistakes it for one left by an earlier run.
		std::mutex& WorktreeCheckMutex()
		{
			static std::mutex mutex;
			return mutex;
		}

		/// Git moves a worktree in one step. It is checked once more at a name no scan deletes, because moving does not look at the files,
		/// and only one that `unchanged` accepts gets the name that a later scan recognises and finishes deleting. Otherwise it goes back.
		bool MoveWorktreeAside(const std::filesystem::path& data_root, const std::filesystem::path& repository, const std::filesystem::path& worktree,
		    const std::function<bool(const std::filesystem::path&)>& unchanged, std::filesystem::path& tombstone, std::stop_token stop)
		{
			const std::filesystem::path root = uam::paths::AbsolutePathNoThrow(data_root / "worktrees").lexically_normal();
			if (worktree == root || !PathIsWithin(worktree, root)) return false;
			const std::filesystem::path bucket = root / *worktree.lexically_relative(root).begin();
			const std::string token = uam::time::SystemEpochMicrosecondsTokenNow();
			const std::filesystem::path checked = bucket / (std::string(kWorktreeCheckPrefix) + token), aside = bucket / (std::string(kWorktreeTombstonePrefix) + token);
			const auto quoted = [](const std::filesystem::path& path) { return " " + uam::shell::EscapeArg(uam::paths::Utf8PathString(path)); };
			const std::unique_lock<std::mutex> lock(WorktreeCheckMutex());
			std::string admin;
			if (!GitOutput(worktree, "rev-parse --absolute-git-dir", &admin, nullptr, stop) ||
			    !uam::io::AtomicWriteFile(uam::paths::PathFromUtf8(admin) / kMovedFromFile, uam::paths::Utf8PathString(worktree)) ||
			    !CommandSucceeded(RunCommand(BuildGitCommandInDirectory(repository, "worktree move" + quoted(worktree) + quoted(checked)), 30000, stop))) return false;
			if (!unchanged(checked) || !GitCommand(repository, "worktree move" + quoted(checked) + quoted(aside)))
			{
				// Another program may hold a file open for a moment. If it stays away, ReturnCheckedWorktrees tries again.
				for (int attempt = 0; attempt < 10; ++attempt)
				{
					if (GitCommand(repository, "worktree move" + quoted(checked) + quoted(worktree))) return false;
					std::this_thread::sleep_for(std::chrono::milliseconds(200));
				}
				diagnostics::Write("[Worktree] Could not put back " + uam::paths::Utf8PathString(checked) + " to " + uam::paths::Utf8PathString(worktree) + ".");
				return false;
			}
			tombstone = aside;
			return true;
		}

		std::string SavedWorktreeRef(const std::string& id) { return "refs/uam/saved/" + id; }

		std::optional<SavedWorktreeChanges> ReadSavedWorktreeChanges(const std::filesystem::path& folder)
		{
			const std::string id = uam::paths::Utf8PathString(folder.filename());
			std::string text;
			if (id.empty() || id.size() > 16 || id.find_first_not_of("0123456789abcdef") != std::string::npos ||
			    uam::paths::IsLinkOrReparsePointNoThrow(folder) || !uam::io::TryReadTextFile(folder / "copy.json", text)) return std::nullopt;
			const nlohmann::json value = nlohmann::json::parse(text, nullptr, false);
			if (!value.is_object()) return std::nullopt;
			const auto field = [&](const char* name) { return value.contains(name) && value[name].is_string() ? value[name].get<std::string>() : std::string(); };
			SavedWorktreeChanges saved;
			saved.id = id;
			saved.folder = folder;
			saved.worktree = uam::paths::PathFromUtf8(field("worktree"));
			saved.repository = uam::paths::PathFromUtf8(field("repository"));
			saved.branch_name = field("branch");
			saved.head_sha = field("commit");
			saved.files_tree = field("filesTree");
			saved.staged_tree = field("stagedTree");
			saved.saved_at = field("savedAt");
			saved.worktree_token = field("worktreeToken");
			if (value.contains("files") && value["files"].is_array())
				for (const nlohmann::json& name : value["files"]) if (name.is_string()) saved.files.push_back(name.get<std::string>());
			saved.file_count = value.value("fileCount", nlohmann::json(0)).is_number_unsigned() ? value["fileCount"].get<std::size_t>() : 0;
			if (saved.worktree.empty() || saved.repository.empty() || saved.branch_name.empty() || !IsGitObjectId(saved.head_sha) ||
			    !IsGitObjectId(saved.files_tree) || !IsGitObjectId(saved.staged_tree) || WorktreeFolderKey(saved.worktree) != id) return std::nullopt;
			return saved;
		}

		/// A copy gets its description last and loses it first, so without one nothing can or needs to be put back from it. False when that is unknown.
		bool SavedCopyIsGone(const std::filesystem::path& folder)
		{
			std::error_code ec;
			return std::filesystem::symlink_status(folder / "copy.json", ec).type() == std::filesystem::file_type::not_found;
		}

		/// Kept in a worktree's Git record and in the copy made from it. The folder alone does not tell whose copy it is: another worktree can have stood there.
		constexpr const char* kWorktreeTokenFile = "uam-worktree-token";

		std::string ReadWorktreeToken(const std::filesystem::path& worktree)
		{
			std::string admin, token;
			if (!uam::paths::PathExistsNoThrow(worktree / ".git") || !GitOutput(worktree, "rev-parse --absolute-git-dir", &admin) ||
			    !uam::io::TryReadTextFile(uam::paths::PathFromUtf8(admin) / kWorktreeTokenFile, token)) return {};
			return uam::strings::Trim(token);
		}

		bool WriteWorktreeToken(const std::filesystem::path& worktree, const std::string& token)
		{
			std::string admin;
			return GitOutput(worktree, "rev-parse --absolute-git-dir", &admin) && uam::io::AtomicWriteFile(uam::paths::PathFromUtf8(admin) / kWorktreeTokenFile, token + "\n");
		}

		/// The copy that an interrupted save or restore of this very worktree left. Never one saved from another worktree.
		std::optional<SavedWorktreeChanges> LeftoverCopyOfWorktree(const std::filesystem::path& data_root, const std::filesystem::path& worktree)
		{
			std::optional<SavedWorktreeChanges> copy = ReadSavedWorktreeChanges(SavedWorktreesRoot(data_root) / WorktreeFolderKey(worktree));
			if (copy && (copy->worktree_token.empty() || ReadWorktreeToken(worktree) != copy->worktree_token)) copy.reset();
			return copy;
		}

		/// One entry of a worktree, compared by everything UAM must be able to put back.
		struct WorktreeEntry
		{
			bool directory = false;
			std::uintmax_t size = 0;
			std::filesystem::file_time_type modified;
			std::filesystem::perms permissions = std::filesystem::perms::none;
			bool operator==(const WorktreeEntry&) const = default;
		};
		using WorktreeEntries = std::map<std::string, WorktreeEntry>;

		/// Lists every file and folder of a worktree. False, with the reason, when one is of a kind that cannot be put back exactly.
		bool ListWorktreeEntries(const std::filesystem::path& root, WorktreeEntries& entries, std::string& error, std::stop_token stop)
		{
			entries.clear();
			std::vector<std::filesystem::path> folders{root};
			while (!folders.empty())
			{
				const std::filesystem::path folder = std::move(folders.back());
				folders.pop_back();
				std::error_code ec;
				for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
				{
					if (stop.stop_requested()) { error = "Saving was stopped."; return false; }
					const std::filesystem::path path = it->path();
					const std::string name = uam::paths::PortablePathString(path.lexically_relative(root));
					if (name == ".git") continue;
					if (path.filename() == ".git") { error = "It holds another repository in " + uam::paths::PortablePathString(folder.lexically_relative(root)) + "."; return false; }
					const std::filesystem::file_status status = std::filesystem::symlink_status(path, ec);
					if (ec) break;
					WorktreeEntry entry;
					entry.directory = std::filesystem::is_directory(status);
					if (uam::paths::IsLinkOrReparsePointNoThrow(path)) { error = name + " is a link."; return false; }
					if (!entry.directory && !std::filesystem::is_regular_file(status)) { error = name + " is not an ordinary file."; return false; }
					entry.permissions = status.permissions();
					if (entry.directory) folders.push_back(path);
					else
					{
						entry.size = std::filesystem::file_size(path, ec);
						if (!ec) entry.modified = std::filesystem::last_write_time(path, ec);
						if (ec) break;
					}
					entries.emplace(name, entry);
				}
				if (ec) { error = "A folder could not be read: " + uam::paths::PortablePathString(folder) + "."; return false; }
			}
			return true;
		}

		/// The first thing that differs between a worktree and the one rebuilt from its saved copy; empty when they are the same.
		std::string RebuiltDifference(const std::filesystem::path& worktree, const WorktreeEntries& original, const std::filesystem::path& rebuilt_root, const WorktreeEntries& rebuilt, std::stop_token stop)
		{
			for (const auto& [name, entry] : original)
			{
				const auto found = rebuilt.find(name);
				if (found == rebuilt.end()) return entry.directory ? "the empty folder " + name : name;
				if (entry.directory != found->second.directory || entry.size != found->second.size) return name;
				if (entry.permissions != found->second.permissions) return "the permissions of " + name;
				if (stop.stop_requested()) return "everything, because saving was stopped";
				const std::filesystem::path relative = uam::paths::PathFromUtf8(name);
				if (!entry.directory && !FilesHaveSameContents(worktree / relative, rebuilt_root / relative)) return name;
			}
			for (const auto& [name, entry] : rebuilt) if (!original.contains(name)) return name;
			return {};
		}

		/// Applies both saved patches to a clean checkout of the commit they were made from, and checks the result against the saved
		/// trees. An empty `staged_tree` is filled in instead, for the save to compare with the worktree itself.
		bool RebuildWorktree(const std::filesystem::path& checkout, const std::filesystem::path& patches, const std::string& files_tree, std::string& staged_tree, std::string& error, std::stop_token stop)
		{
			// The person's own whitespace settings would change what is written, or refuse it.
			const auto apply = [&](const char* target, const char* name)
			{
				const std::filesystem::path patch = uam::paths::AbsolutePathNoThrow(patches / name);
				std::error_code ec;
				const std::uintmax_t size = std::filesystem::file_size(patch, ec);
				if (ec) { error = "A saved file is missing: " + uam::paths::PortablePathString(patch); return false; }
				return size == 0 || GitCommand(checkout, std::string("-c apply.whitespace=nowarn -c apply.ignoreWhitespace=no apply -p1 ") + target + " " + uam::shell::EscapeArg(uam::paths::Utf8PathString(patch)), &error, stop);
			};
			const auto tree_is = [&](const std::string& expected)
			{
				std::string tree;
				if (!GitOutput(checkout, "write-tree", &tree, &error, stop)) return false;
				if (expected.empty()) staged_tree = tree;
				if (expected.empty() || tree == expected) return true;
				error = "The saved changes do not rebuild the same files.";
				return false;
			};
			if (!apply("--index", "files.patch") || !tree_is(files_tree) || !GitCommand(checkout, "read-tree HEAD", &error, stop) ||
			    !apply("--cached", "staged.patch") || !tree_is(staged_tree)) return false;
			(void)GitCommand(checkout, "update-index -q --refresh", nullptr, stop);
			return true;
		}

		/// Rewrites a patch Git wrote so that it is on the disk before anything is removed.
		bool SyncPatch(const std::filesystem::path& path)
		{
			constexpr std::uintmax_t kLargestPatch = 512ULL * 1024 * 1024;
			std::error_code ec;
			std::string text;
			const std::uintmax_t size = std::filesystem::file_size(path, ec);
			return !ec && size <= kLargestPatch && uam::io::TryReadBinaryFile(path, text) && text.size() == size && uam::io::AtomicWriteFile(path, text);
		}

		/// Removes a checkout UAM made for a save or restore, with its Git record.
		bool RemoveScratchCheckout(const std::filesystem::path& checkout)
		{
			return !uam::paths::PathExistsNoThrow(checkout) || FinishWorktreeTombstone(checkout);
		}
	}

	namespace
	{
		/// Something may have created the folder while its worktree was away. Its files are kept beside it, never merged or deleted.
		bool MakeRoomForWorktree(const std::filesystem::path& place)
		{
			if (!uam::paths::PathExistsNoThrow(place)) return true;
			if (uam::paths::PathExistsNoThrow(place / ".git")) return false;
			std::error_code ec;
			bool files = uam::paths::IsLinkOrReparsePointNoThrow(place) || !uam::paths::IsDirectoryNoThrow(place);
			if (!files)
				for (std::filesystem::recursive_directory_iterator it(place, ec), end; !ec && it != end && !files; it.increment(ec)) files = !it->is_directory(ec) || it->is_symlink(ec);
			if (ec) return false;
			if (!files) return uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(place);
			std::filesystem::path beside = place;
			beside += "-found-" + uam::time::SystemEpochMicrosecondsTokenNow();
			std::filesystem::rename(place, beside, ec);
			diagnostics::Write("[Worktree] Files found at the place of a worktree are now in " + uam::paths::Utf8PathString(beside) + ".");
			return !ec;
		}
	}

	void ReturnCheckedWorktrees(const std::filesystem::path& data_root)
	{
		const std::filesystem::path root = data_root / "worktrees";
		if (data_root.empty() || uam::paths::IsLinkOrReparsePointNoThrow(root)) return;
		std::vector<std::filesystem::path> away;
		std::error_code ec;
		for (std::filesystem::directory_iterator bucket(root, ec), end; !ec && bucket != end; bucket.increment(ec))
		{
			if (uam::paths::IsLinkOrReparsePointNoThrow(bucket->path()) || !uam::paths::IsDirectoryNoThrow(bucket->path())) continue;
			std::error_code list_error;
			for (std::filesystem::directory_iterator it(bucket->path(), list_error); !list_error && it != end; it.increment(list_error))
				if (uam::paths::Utf8PathString(it->path().filename()).starts_with(kWorktreeCheckPrefix)) away.push_back(it->path());
		}
		for (const std::filesystem::path& folder : away) (void)ReturnCheckedWorktree(folder, true);
	}

	bool ReturnCheckedWorktree(const std::filesystem::path& folder, const bool make_room)
	{
		if (!uam::paths::Utf8PathString(folder.filename()).starts_with(kWorktreeCheckPrefix)) return false;
		const std::unique_lock<std::mutex> lock(WorktreeCheckMutex(), std::try_to_lock);
		std::string admin, common, from;
		if (!lock.owns_lock() || !uam::paths::PathExistsNoThrow(folder / ".git") || !GitOutput(folder, "rev-parse --absolute-git-dir", &admin) ||
		    !GitOutput(folder, "rev-parse --path-format=absolute --git-common-dir", &common) ||
		    !uam::io::TryReadTextFile(uam::paths::PathFromUtf8(admin) / kMovedFromFile, from)) return true;
		const std::filesystem::path place = uam::paths::PathFromUtf8(from);
		if (!PathIsWithin(place, folder.parent_path()) || (make_room ? !MakeRoomForWorktree(place) : uam::paths::PathExistsNoThrow(place))) return true;
		std::string error;
		const bool returned = uam::paths::CreateDirectoriesNoThrow(place.parent_path()) && GitCommand(uam::paths::PathFromUtf8(common), "worktree move " +
		    uam::shell::EscapeArg(uam::paths::Utf8PathString(folder)) + " " + uam::shell::EscapeArg(uam::paths::Utf8PathString(place)), &error);
		diagnostics::Write(returned ? "[Worktree] Put back " + uam::paths::Utf8PathString(place) + " after an interrupted removal." : "[Worktree] Could not put back " + uam::paths::Utf8PathString(folder) + ": " + error);
		return true;
	}

	std::vector<SavedWorktreeChanges> ListSavedWorktreeChanges(const std::filesystem::path& data_root)
	{
		std::vector<SavedWorktreeChanges> saved;
		const std::filesystem::path root = SavedWorktreesRoot(data_root);
		if (data_root.empty() || uam::paths::IsLinkOrReparsePointNoThrow(root)) return saved;
		std::error_code ec;
		for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
			if (std::optional<SavedWorktreeChanges> found = ReadSavedWorktreeChanges(it->path())) saved.push_back(std::move(*found));
		return saved;
	}

	std::optional<SavedWorktreeChanges> SavedChangesInPlaceOfWorktree(const std::filesystem::path& data_root, const ChatSession& chat)
	{
		if (data_root.empty() || !uam::paths::IsControllerLocalWorkspace(chat)) return std::nullopt;
		// A side chat works in its parent's worktree without owning it.
		const std::filesystem::path worktree = TrimmedPathOrEmpty(uam::paths::IsGitWorktreeIsolated(chat) ? chat.workspace_worktree_directory : chat.workspace_directory);
		// A folder that something created at the empty place since is not the worktree.
		if (worktree.empty() || uam::paths::PathExistsNoThrow(worktree / ".git")) return std::nullopt;
		return ReadSavedWorktreeChanges(SavedWorktreesRoot(data_root) / WorktreeFolderKey(worktree));
	}

	bool RemoveSavedWorktreeChanges(const SavedWorktreeChanges& saved)
	{
		// Without its description the copy is no longer offered, so an interrupted deletion never leaves half of one to restore.
		std::error_code ec;
		std::filesystem::remove(saved.folder / "copy.json", ec);
		if (ec || !uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(saved.folder)) return false;
		if (uam::paths::PathExistsNoThrow(saved.repository)) (void)GitCommand(saved.repository, "update-ref -d " + SavedWorktreeRef(saved.id));
		return true;
	}

	void RemoveAbandonedSavedWorktreeWork(const std::filesystem::path& data_root, std::stop_token stop_token)
	{
		const std::filesystem::path root = SavedWorktreesRoot(data_root);
		if (data_root.empty() || uam::paths::IsLinkOrReparsePointNoThrow(root)) return;
		const std::filesystem::file_time_type cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);
		std::error_code ec;
		std::vector<std::filesystem::path> abandoned;
		for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
		{
			const std::string name = uam::paths::Utf8PathString(it->path().filename()), extension = uam::paths::Utf8PathString(it->path().extension());
			const bool unfinished = name.find_first_not_of("0123456789abcdef") == std::string::npos && SavedCopyIsGone(it->path());
			std::error_code time_error;
			if ((extension == ".partial" || extension == ".restoring" || unfinished) && std::filesystem::last_write_time(it->path(), time_error) < cutoff && !time_error) abandoned.push_back(it->path());
		}
		for (const std::filesystem::path& folder : abandoned)
			if (!stop_token.stop_requested() && RemoveScratchCheckout(folder / "checkout")) (void)uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(folder);
	}

	bool GitWorktreeService::RemoveRetentionCandidate(const std::filesystem::path& data_root,
	    const std::filesystem::path& source_root, const GitWorktreeRetentionCandidate& candidate,
	    const std::vector<std::filesystem::path>& protected_paths, const WorkspaceLeaseGate::Lease& lease,
	    std::stop_token stop_token, int retention_days, std::filesystem::path* tombstone_out, const std::string& answered_state) const
	{
		if (!lease.IsExclusive() || stop_token.stop_requested()) return false;
		GitWorktreeRetentionCandidate current;
		GitWorktreeUnsavedWork work;
		if (!InspectRetentionCandidate(data_root, source_root, candidate.directory, protected_paths, current, stop_token, retention_days, &work) || (answered_state.empty() && work.Any()) ||
		    current.administrative_directory != candidate.administrative_directory || current.branch_name != candidate.branch_name ||
		    current.head_sha != candidate.head_sha || current.activity_at != candidate.activity_at || (!answered_state.empty() && work.state != answered_state)) return false;
		std::filesystem::path tombstone;
		// The person chose to lose what is in it, which includes a copy left by a save that did not finish.
		const std::optional<SavedWorktreeChanges> copy = answered_state.empty() ? std::nullopt : LeftoverCopyOfWorktree(data_root, current.directory);
		if (!MoveWorktreeAside(data_root, source_root, current.directory, [&](const std::filesystem::path& moved) { return IsInState(moved, work.state); }, tombstone, stop_token)) return false;
		if (copy) (void)RemoveSavedWorktreeChanges(*copy);
		if (tombstone_out != nullptr) *tombstone_out = tombstone;
		else (void)FinishWorktreeTombstone(tombstone, stop_token);
		return true;
	}

	bool GitWorktreeService::SaveChangesAndRemoveWorktree(const std::filesystem::path& data_root, const std::filesystem::path& source_root,
	    const GitWorktreeRetentionCandidate& candidate, const std::vector<std::filesystem::path>& protected_paths,
	    const WorkspaceLeaseGate::Lease& lease, int retention_days, const std::string& answered_state,
	    std::filesystem::path& tombstone, std::string& error, std::stop_token stop_token) const
	{
		constexpr std::string_view changed_since = "The worktree changed since you were asked, so nothing was removed.";
		error = changed_since;
		if (!lease.IsExclusive() || answered_state.empty()) return false;
		GitWorktreeRetentionCandidate current;
		GitWorktreeUnsavedWork work;
		if (!InspectRetentionCandidate(data_root, source_root, candidate.directory, protected_paths, current, stop_token, retention_days, &work) || work.state != answered_state) return false;
		if (work.ignored_count != 0)
		{
			error = "Ignored files cannot be saved this way: " + vcs_command::NameSome(work.ignored) + ". The whole worktree was kept.";
			return false;
		}
		for (const char* unfinished : {"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "BISECT_LOG", "rebase-merge", "rebase-apply", "sequencer", "config.worktree"})
			if (uam::paths::PathExistsNoThrow(current.administrative_directory / unfinished))
			{
				error = "A Git operation is unfinished in it (" + std::string(unfinished) + "). The whole worktree was kept.";
				return false;
			}
		const std::filesystem::path& worktree = current.directory;
		const std::string id = WorktreeFolderKey(worktree);
		const std::filesystem::path root = uam::paths::AbsolutePathNoThrow(SavedWorktreesRoot(data_root)).lexically_normal();
		const std::filesystem::path partial = root / (id + ".partial"), checkout = partial / "checkout", folder = root / id;
		if (uam::paths::PathExistsNoThrow(folder / "copy.json") && !LeftoverCopyOfWorktree(data_root, worktree))
		{
			error = "Files saved from another worktree that stood in this folder are still kept in " + uam::paths::PortablePathString(folder) + ". The whole worktree was kept.";
			return false;
		}
		const auto status = [&](const std::filesystem::path& directory, std::string& text)
		{
			const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(directory, "--no-optional-locks status --porcelain=v1 -z --no-renames --untracked-files=all"), kVcsCommandTimeoutMs, stop_token);
			text = result.output;
			return CommandSucceeded(result) && !result.output_truncated;
		};
		const auto clear_partial = [&] { return RemoveScratchCheckout(checkout) && uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(partial); };
		const auto patch_argument = [&](const char* name) { return "--output=" + uam::shell::EscapeArg(uam::paths::Utf8PathString(partial / name)) + " HEAD"; };
		constexpr const char* kPatch = "diff --binary --unified=3 --inter-hunk-context=0 --cached ";
		WorktreeEntries before, rebuilt, after;
		std::string staged_tree;
		const auto same_index = [&](const std::filesystem::path& directory)
		{
			std::string head, branch;
			return GitOutput(directory, "rev-parse HEAD", &head) && head == current.head_sha && GitOutput(directory, "symbolic-ref --short HEAD", &branch) && branch == current.branch_name &&
			    CommandSucceeded(RunCommand(BuildGitCommandInDirectory(directory, "--no-optional-locks diff-index --cached --quiet " + staged_tree + " --"), kVcsCommandTimeoutMs, stop_token));
		};
		const bool saved = [&]
		{
			if (!ListWorktreeEntries(worktree, before, error, stop_token)) return false;
			error = "The changed files could not be saved.";
			if (!clear_partial() || !uam::paths::CreateDirectoriesNoThrow(partial) || !OwnedAncestorsAreRealDirectories(partial, data_root) ||
			    !GitCommand(source_root, "worktree add --detach " + uam::shell::EscapeArg(uam::paths::Utf8PathString(checkout)) + " " + current.head_sha, &error, stop_token)) return false;
			// The second checkout's own index takes in the worktree's files, so the worktree's index, and what is staged in it, is never written.
			std::string files_tree;
			const std::string from_worktree = "--work-tree=" + uam::shell::EscapeArg(uam::paths::Utf8PathString(worktree)) + " ";
			if (!GitCommand(checkout, from_worktree + "add -A", &error, stop_token) || !GitOutput(checkout, "write-tree", &files_tree, &error, stop_token) ||
			    !GitCommand(checkout, kPatch + patch_argument("files.patch"), &error, stop_token) ||
			    !GitCommand(worktree, "--no-optional-locks " + (kPatch + patch_argument("staged.patch")), &error, stop_token)) return false;
			if (!SyncPatch(partial / "files.patch") || !SyncPatch(partial / "staged.patch")) { error = "The changed files could not be written, or are too large."; return false; }
			if (!GitCommand(checkout, "read-tree HEAD", &error, stop_token)) return false;
			(void)GitCommand(checkout, "update-index -q --refresh", nullptr, stop_token);
			// From here the copy has to prove itself: rebuilt on a clean checkout, it must match the worktree file for file.
			if (!RebuildWorktree(checkout, partial, files_tree, staged_tree, error, stop_token)) return false;
			std::string expected_status, rebuilt_status;
			if (!same_index(worktree) ||
			    !status(worktree, expected_status) || !status(checkout, rebuilt_status) || expected_status != rebuilt_status)
			{
				error = "What is staged in it cannot be saved exactly.";
				return false;
			}
			if (!ListWorktreeEntries(checkout, rebuilt, error, stop_token)) return false;
			if (const std::string difference = RebuiltDifference(worktree, before, checkout, rebuilt, stop_token); !difference.empty())
			{
				error = "This cannot be saved exactly: " + difference + ".";
				return false;
			}
			if (!ListWorktreeEntries(worktree, after, error, stop_token)) return false;
			if (after != before) { error = changed_since; return false; }
			error = "The saved copy could not be stored.";
			if (!RemoveScratchCheckout(checkout) || !GitCommand(source_root, "update-ref " + SavedWorktreeRef(id) + " " + current.head_sha, &error, stop_token)) return false;
			std::string token = ReadWorktreeToken(worktree);
			if (token.empty())
			{
				token = PlatformServicesFactory::Instance().process_service.GenerateUuid();
				if (token.empty() || !WriteWorktreeToken(worktree, token)) return false;
			}
			// A copy already here is from a save of this worktree that stopped before removing it, and this one replaces it.
			std::error_code ec;
			std::filesystem::remove(folder / "copy.json", ec);
			if (ec || !uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(folder)) return false;
			std::filesystem::rename(partial, folder, ec);
			const nlohmann::json copy = {{"version", 1}, {"worktree", uam::paths::Utf8PathString(worktree)}, {"repository", uam::paths::Utf8PathString(uam::paths::AbsolutePathNoThrow(source_root))},
			    {"branch", current.branch_name}, {"commit", current.head_sha}, {"filesTree", files_tree}, {"stagedTree", staged_tree},
			    {"fileCount", work.changed_count}, {"files", work.changed}, {"savedAt", uam::time::IsoUtcTimestampNow()}, {"worktreeToken", token}};
			return !ec && uam::io::AtomicWriteFile(folder / "copy.json", copy.dump(2) + "\n") && ReadSavedWorktreeChanges(folder).has_value();
		}();
		if (!saved)
		{
			(void)clear_partial();
			error += error.ends_with('.') ? " The whole worktree was kept." : ". The whole worktree was kept.";
			return false;
		}
		if (m_cleanup_hook_for_tests) m_cleanup_hook_for_tests(GitWorktreeCleanupStage::BeforeWorktreeRemoval);
		const auto unchanged = [&](const std::filesystem::path& moved)
		{
			std::string ignored;
			return same_index(moved) && ListWorktreeEntries(moved, after, ignored, {}) && after == before;
		};
		if (!MoveWorktreeAside(data_root, source_root, worktree, unchanged, tombstone, stop_token))
		{
			// The folder is back or never left, so the copy is not needed; if it is gone after all, the copy is what remains of it.
			if (uam::paths::PathExistsNoThrow(worktree / ".git"))
				if (const std::optional<SavedWorktreeChanges> copy = ReadSavedWorktreeChanges(folder)) (void)RemoveSavedWorktreeChanges(*copy);
			error = "The worktree is in use or changed while it was being saved, so nothing was removed.";
			return false;
		}
		error.clear();
		return true;
	}

	bool GitWorktreeService::RestoreSavedWorktree(const std::filesystem::path& data_root, const SavedWorktreeChanges& saved, std::string& error, std::stop_token stop_token) const
	{
		const std::string place = uam::paths::PortablePathString(saved.worktree);
		const std::filesystem::path owned = uam::paths::AbsolutePathNoThrow(data_root / "worktrees").lexically_normal();
		if (!PathIsWithin(saved.worktree, owned) || saved.worktree == owned) { error = "The saved changes belong to a folder outside UAM's worktrees."; return false; }
		if (uam::paths::PathExistsNoThrow(saved.worktree / ".git")) { error = "Something is already at " + place + ". Move it away, then try again."; return false; }
		std::string head;
		if (!GitOutput(saved.repository, "rev-parse --verify --quiet " + uam::shell::EscapeArg("refs/heads/" + saved.branch_name + "^{commit}"), &head, nullptr, stop_token))
		{
			// The saved ref still holds the commit when the branch was deleted meanwhile.
			if (!GitCommand(saved.repository, "branch --no-track " + uam::shell::EscapeArg(saved.branch_name) + " " + saved.head_sha, &error, stop_token)) return false;
			head = saved.head_sha;
		}
		const std::string by_hand = " The saved files are in " + uam::paths::PortablePathString(saved.folder) + ".";
		if (head != saved.head_sha)
		{
			error = "Branch " + saved.branch_name + " has moved since the files were saved. Move it back to " + saved.head_sha.substr(0, 12) + ", then try again." + by_hand;
			return false;
		}
		std::vector<LinkedWorktree> linked;
		if (!ListLinkedWorktrees(saved.repository, linked, stop_token)) { error = "The repository of this worktree could not be read." + by_hand; return false; }
		// Built beside the saved copy and moved into place in one step, so a folder at the old place is always a complete one.
		const std::filesystem::path scratch = uam::paths::AbsolutePathNoThrow(SavedWorktreesRoot(data_root) / (saved.id + ".restoring")).lexically_normal(), checkout = scratch / "checkout";
		for (const LinkedWorktree& other : linked)
			if (other.branch == "refs/heads/" + saved.branch_name && uam::paths::PathExistsNoThrow(other.path) && !SamePhysicalPath(other.path, checkout))
			{
				error = "Branch " + saved.branch_name + " is open in " + uam::paths::PortablePathString(other.path) + ". Close it there, then try again.";
				return false;
			}
		const auto clear = [&] { return RemoveScratchCheckout(checkout) && uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(scratch); };
		error = "The worktree could not be put back.";
		std::string staged_tree = saved.staged_tree;
		// Forced only past a record of this branch whose folder is gone, which the check above leaves.
		const bool restored = clear() && uam::paths::CreateDirectoriesNoThrow(scratch) && OwnedAncestorsAreRealDirectories(scratch, data_root) &&
		    GitCommand(saved.repository, "worktree add --force " + uam::shell::EscapeArg(uam::paths::Utf8PathString(checkout)) + " " + uam::shell::EscapeArg(saved.branch_name), &error, stop_token) &&
		    GitOutput(checkout, "rev-parse HEAD", &head, &error, stop_token) && head == saved.head_sha &&
		    RebuildWorktree(checkout, saved.folder, saved.files_tree, staged_tree, error, stop_token) &&
		    // Should UAM stop before the copy is removed, the worktree still knows it as its own.
		    (saved.worktree_token.empty() || WriteWorktreeToken(checkout, saved.worktree_token)) &&
		    MakeRoomForWorktree(saved.worktree) && uam::paths::CreateDirectoriesNoThrow(saved.worktree.parent_path()) && OwnedAncestorsAreRealDirectories(saved.worktree.parent_path(), data_root) &&
		    GitCommand(saved.repository, "worktree move " + uam::shell::EscapeArg(uam::paths::Utf8PathString(checkout)) + " " + uam::shell::EscapeArg(uam::paths::Utf8PathString(saved.worktree)), &error);
		if (!restored)
		{
			(void)clear();
			error += " Nothing was changed." + by_hand;
			return false;
		}
		(void)uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(scratch);
		(void)RemoveSavedWorktreeChanges(saved);
		error.clear();
		return true;
	}

	bool IsWorktreeTombstoneName(std::string_view name)
	{
		return name.size() >= kWorktreeTombstonePrefix.size() + 16 && name.starts_with(kWorktreeTombstonePrefix) &&
		    name.find_first_not_of("0123456789", kWorktreeTombstonePrefix.size()) == std::string_view::npos;
	}

	bool FinishWorktreeTombstone(const std::filesystem::path& tombstone, std::stop_token stop_token)
	{
		// Git's record goes first, so the branch is free for use elsewhere even when the files take several scans.
		const std::filesystem::path marker = tombstone / ".git";
		std::error_code error;
		if (std::filesystem::is_regular_file(std::filesystem::symlink_status(marker, error)))
		{
			const std::string link = uam::strings::Trim(uam::io::ReadTextFile(marker));
			const std::filesystem::path admin = link.starts_with("gitdir: ") ? tombstone / uam::paths::PathFromUtf8(link.substr(8)) : std::filesystem::path();
			// Only the record that points back at this folder, in a repository's own list of worktrees.
			if (!admin.empty() && uam::paths::IsDirectoryNoThrow(admin) && uam::paths::Utf8PathString(admin.parent_path().filename()) == "worktrees" &&
			    SamePhysicalPath(admin / uam::paths::PathFromUtf8(uam::strings::Trim(uam::io::ReadTextFile(admin / "gitdir"))), marker))
				(void)uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(admin);
		}
		// Quitting stops the deletion between folders; the next scan goes on.
		const std::function<bool(const std::filesystem::path&, int)> remove = [&](const std::filesystem::path& folder, const int depth)
		{
			std::vector<std::filesystem::path> entries;
			std::error_code list_error;
			for (std::filesystem::directory_iterator it(folder, list_error), end; !list_error && it != end; it.increment(list_error)) entries.push_back(it->path());
			bool complete = !list_error;
			for (const std::filesystem::path& entry : entries)
			{
				if (stop_token.stop_requested()) return false;
				if (depth < 4 && uam::paths::IsDirectoryNoThrow(entry) && !uam::paths::IsLinkOrReparsePointNoThrow(entry)) complete = remove(entry, depth + 1) && complete;
				else complete = uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(entry) && complete;
			}
			return complete && uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(folder);
		};
		return !uam::paths::IsLinkOrReparsePointNoThrow(tombstone) && remove(tombstone, 0);
	}

	namespace
	{
		/// False when `git`, of a repository without a checkout of its own, holds a hook or another file that somebody added.
		bool HoldsOnlyWhatGitWrites(const std::filesystem::path& git)
		{
			static constexpr std::array<std::string_view, 14> kKnown{"FETCH_HEAD", "HEAD", "ORIG_HEAD", "branches", "config", "description", "gc.log", "hooks", "info", "logs", "objects", "packed-refs", "refs", "worktrees"};
			std::error_code error;
			for (std::filesystem::directory_iterator it(git, error), end; !error && it != end; it.increment(error))
				if (std::ranges::find(kKnown, uam::paths::Utf8PathString(it->path().filename())) == kKnown.end()) return false;
			if (error) return false;
			for (std::filesystem::directory_iterator it(git / "hooks", error), end; !error && it != end; it.increment(error))
				if (it->path().extension() != ".sample") return false;
			return !error || error == std::errc::no_such_file_or_directory;
		}
	}

	bool GitWorktreeService::InspectManagedSnapshotRetentionCandidate(const std::filesystem::path& data_root,
	    const std::filesystem::path& repository, const std::vector<std::filesystem::path>& protected_paths,
	    GitWorktreeRetentionCandidate& candidate, std::stop_token stop_token, int retention_days) const
	{
		candidate = {};
		if (stop_token.stop_requested() || retention_days < 1 || retention_days > 3650 || data_root.empty() || repository.empty()) return false;
		const std::filesystem::path absolute = uam::paths::AbsolutePathNoThrow(repository).lexically_normal();
		if (!IsManagedSnapshotRepository(data_root, absolute) || !OwnedAncestorsAreRealDirectories(absolute, data_root) ||
		    OverlapsProtectedPath(absolute, protected_paths)) return false;
		const std::filesystem::path git = absolute / ".git";
		std::error_code error;
		if (!std::filesystem::is_directory(std::filesystem::symlink_status(git, error)) || error || uam::paths::IsLinkOrReparsePointNoThrow(git)) return false;
		// File times first: a snapshot kept for its commits costs no Git process on later scans.
		GitWorktreeRetentionCandidate inspected;
		const std::filesystem::file_time_type cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * retention_days);
		inspected.activity_at = std::filesystem::file_time_type::min();
		for (const std::filesystem::path& path : {absolute, git, git / "HEAD", git / "index", git / "logs" / "HEAD", git / "refs" / "heads", git / "packed-refs", git / "worktrees"})
		{
			const std::filesystem::file_status path_status = std::filesystem::symlink_status(path, error);
			if (error == std::errc::no_such_file_or_directory || (!error && !std::filesystem::exists(path_status))) { error.clear(); continue; }
			if (error || uam::paths::IsLinkOrReparsePointNoThrow(path)) return false;
			const std::filesystem::file_time_type modified = std::filesystem::last_write_time(path, error);
			if (error || modified >= cutoff) return false;
			inspected.activity_at = std::max(inspected.activity_at, modified);
		}
		// A snapshot holds a whole folder copy, so its status gets a longer budget than a linked worktree's.
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		const auto query = [&](const std::string& arguments, std::string& output)
		{
			const int remaining_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
			if (remaining_ms <= 0 || stop_token.stop_requested()) return false;
			const ProcessExecutionResult result = RunCommand(BuildGitCommandInDirectory(absolute, "--no-optional-locks " + arguments), std::min(10000, remaining_ms), stop_token);
			if (!CommandSucceeded(result) || result.output_truncated) return false;
			output = uam::strings::Trim(result.output);
			return true;
		};
		std::string top, common, worktrees, status, commits;
		if (!query("rev-parse --show-toplevel", top) || !query("rev-parse --path-format=absolute --git-common-dir", common)) return false;
		const std::filesystem::path canonical = std::filesystem::canonical(absolute, error);
		if (error || std::filesystem::canonical(uam::paths::PathFromUtf8(top), error) != canonical || error ||
		    std::filesystem::canonical(uam::paths::PathFromUtf8(common), error) != std::filesystem::canonical(git, error) || error) return false;
		// The snapshot is the only checkout left: any linked worktree, even a stale one, keeps it until that worktree is resolved.
		if (!query("worktree list --porcelain -z", worktrees)) return false;
		std::size_t checkouts = 0;
		for (std::size_t at = 0; (at = worktrees.find("worktree ", at)) != std::string::npos; at += 9)
			if (at == 0 || worktrees[at - 1] == '\0') ++checkouts;
		if (checkouts != 1) return false;
		// Branches and commits are kept: the checkout must still be at its single snapshot commit, and no ref
		// (an agent branch with checkpoints, a stash) may hold commits beyond it. An SVN chat's repository never checks
		// anything out, so its HEAD has no commit; there a commit that is not in SVN yet keeps it.
		const SvnGitMirrorRunner read_config = [&query](const SvnGitMirrorCommand& command, std::string& output)
		{
			return query(uam::shell::JoinEscapedArgs(command.args), output);
		};
		const bool svn_chat = !query("rev-list --count HEAD", commits) && !SvnGitMirrorOfChatRepository({data_root}, absolute, read_config).empty();
		if (!svn_chat && commits != "1") return false;
		// Where a chat started is recorded only to compare with, and its chat is gone.
		const std::string names = "rev-list --count " + uam::shell::EscapeArg("--exclude=refs/uam/chat-baselines/*") + " --all ";
		if (!svn_chat && (!query(names + "--not HEAD", commits) || commits != "0")) return false;
		if (svn_chat)
		{
			// In SVN is what the mirror has from SVN now, not what this repository saw there once. A commit that only a reflog
			// still names was made here and is nowhere else.
			if (!query("-c " + uam::shell::EscapeArg("core.alternateRefsPrefixes=refs/uam-svn/upstream refs/uam-svn/start") + " " + names + "--reflog --not --alternate-refs", commits) || commits != "0") return false;
			// Nothing was copied here from the person's folder, so a file beside .git was put here also when an SVN ignore rule hides it.
			if (!query("status --porcelain --ignored --untracked-files=normal", status) || !status.empty()) return false;
			if (!HoldsOnlyWhatGitWrites(git)) return false;
		}
		// Changed files saved from one of its worktrees need this repository to be put back. A reference whose copy is gone, or
		// was never finished because UAM stopped, holds nothing.
		std::string saved_refs;
		if (!query("for-each-ref refs/uam/saved", saved_refs)) return false;
		std::istringstream saved_lines(saved_refs);
		for (std::string line; std::getline(saved_lines, line);)
			if (!SavedCopyIsGone(SavedWorktreesRoot(data_root) / uam::strings::Trim(line.substr(line.rfind('/') + 1)))) return false;
		// Ignored files in the snapshot are copies of the source folder's own (dependencies, build output): agents work in the
		// linked worktree, so only tracked changes and new untracked files count as unsaved work here.
		if (!query("status --porcelain --untracked-files=normal", status) || !status.empty() || HasUnreadableFolder(absolute, stop_token)) return false;
		if (!svn_chat && (!query("rev-parse HEAD", inspected.head_sha) || !IsGitObjectId(inspected.head_sha))) return false;
		if (stop_token.stop_requested()) return false;
		inspected.directory = absolute;
		inspected.administrative_directory = git;
		candidate = std::move(inspected);
		return true;
	}

	bool GitWorktreeService::RemoveManagedSnapshotRetentionCandidate(const std::filesystem::path& data_root,
	    const GitWorktreeRetentionCandidate& candidate, const std::vector<std::filesystem::path>& protected_paths,
	    const WorkspaceLeaseGate::Lease& lease, std::stop_token stop_token, int retention_days) const
	{
		if (!lease.IsExclusive() || stop_token.stop_requested()) return false;
		GitWorktreeRetentionCandidate current;
		if (!InspectManagedSnapshotRetentionCandidate(data_root, candidate.directory, protected_paths, current, stop_token, retention_days) ||
		    current.directory != candidate.directory || current.head_sha != candidate.head_sha || current.activity_at != candidate.activity_at) return false;
		// Renamed out of the snapshot name first, so a file held open mid-delete leaves a tombstone that a later scan finishes,
		// never a half-deleted folder that still looks like a snapshot.
		const std::filesystem::path tombstone = candidate.directory.parent_path() / (std::string(kManagedSnapshotTombstonePrefix) +
		    uam::paths::Utf8PathString(candidate.directory.filename()).substr(std::string_view("managed-repository-").size()));
		std::error_code error;
		std::filesystem::rename(candidate.directory, tombstone, error);
		if (error) return false;
		(void)uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(tombstone);
		return true;
	}

	bool GitWorktreeService::RemoveUnusedBranchWorktree(const AppState& app, const ChatSession& branch, std::string* error_out) const
	{
		if (error_out != nullptr) error_out->clear();
		if (!uam::paths::IsGitWorktreeIsolated(branch)) return true;
		if (!uam::paths::IsControllerLocalWorkspace(branch) ||
		    uam::strings::IsBlank(branch.workspace_source_directory) ||
		    uam::strings::IsBlank(branch.workspace_worktree_directory) ||
		    uam::strings::IsBlank(branch.workspace_branch_name) || !IsGitObjectId(branch.workspace_base_ref))
		{
			if (error_out != nullptr) *error_out = "Branch worktree metadata is incomplete; it was left untouched.";
			return false;
		}
		const std::filesystem::path source_root = uam::paths::PathFromUtf8(branch.workspace_source_directory);
		const std::filesystem::path worktree = uam::paths::PathFromUtf8(branch.workspace_worktree_directory);
		if (RefuseSharedWorktreeMutation(app, branch, worktree, error_out)) return false;
		const bool original_branch_path = OriginalWorktreeBranchPath(app, source_root, worktree, branch.workspace_branch_name, branch.id);
		std::filesystem::path verified;
		std::string path_error;
		if ((!original_branch_path && !VerifiedBranchSelectionWorkspace(app, branch, verified, path_error)) ||
		    !PathIsWithin(worktree, WorktreeRootForChat(app, source_root, "")) ||
		    !paths::IsDirectoryNoThrow(worktree) || paths::IsLinkOrReparsePointNoThrow(worktree))
		{
			if (error_out != nullptr) *error_out = "Branch worktree path is unavailable or unexpected; it was left untouched.";
			return false;
		}

		bool dirty = false;
		std::string error;
		std::string head;
		if (!IsDirty(worktree, &dirty, &error, {}, OutsideAttachmentCopies()) || !GitOutput(worktree, "rev-parse HEAD", &head, &error))
		{
			if (error_out != nullptr) *error_out = uam::strings::NonEmptyOrFallback(error, "Could not inspect branch worktree.");
			return false;
		}
		std::string actual_branch;
		if (!GitOutput(worktree, "symbolic-ref --short HEAD", &actual_branch, &error) ||
		    actual_branch != branch.workspace_branch_name)
		{
			if (error_out != nullptr) *error_out = "Branch worktree no longer has the expected branch; it was left untouched.";
			return false;
		}
		if (dirty || head != branch.workspace_base_ref || HasUnreadableFolder(worktree))
		{
			if (error_out != nullptr) *error_out = "Branch worktree contains changes; it was left untouched.";
			return false;
		}
		const std::filesystem::path managed_repository = ManagedRepositoryRoot(app, source_root, branch.id);
		const bool managed = uam::paths::IsDirectoryNoThrow(managed_repository);
		const std::filesystem::path repository = managed ? managed_repository : source_root;
		if (!GitCommand(repository, "worktree remove " + uam::shell::EscapeArg(uam::paths::Utf8PathString(worktree)), &error))
		{
			if (error_out != nullptr) *error_out = uam::strings::NonEmptyOrFallback(error, "Failed to remove unused branch worktree.");
			return false;
		}
		// A selected branch can predate this chat; only its original branch/path pair owns deletion.
		if (original_branch_path) (void)GitCommand(repository, "branch -D " + uam::shell::EscapeArg(branch.workspace_branch_name));
		std::error_code ec;
		if (managed && !uam::paths::RemoveAllNoThrow(repository, &ec))
		{
			diagnostics::Write("[Worktree] Failed to remove the unused branch's managed repository: " + ec.message());
			if (error_out != nullptr) *error_out = "Could not remove the unused branch's snapshot folder.";
			return false;
		}
		return true;
	}

	GitWorktreeOperationResult GitWorktreeService::DiscardChatChanges(AppState& app, ChatSession& chat, const std::string& answered_state) const
	{
		GitWorktreeOperationResult result;
		if (!app.settings.git_enabled) { result.message = "Git is disabled in Settings."; return result; }
		if (!uam::paths::IsControllerLocalWorkspace(chat))
		{
			result.message = std::string(kRemoteWorkspaceUnsupported);
			return result;
		}
		result.status = Status(app, chat);
		if (!result.status.isolated)
		{
			result.message = "Chat does not have an isolated Git worktree.";
			return result;
		}

		if (RefuseSharedWorktreeMutation(app, chat, WorktreePathFromStatus(result.status), &result.message, true)) return result;

		// Also a copy whose folder is still there, left by a save or restore that did not finish. One saved from another chat's worktree stays.
		const std::filesystem::path worktree = WorktreePathFromStatus(result.status);
		const bool away = !uam::paths::PathExistsNoThrow(worktree / ".git");
		std::optional<SavedWorktreeChanges> saved = away ? SavedChangesInPlaceOfWorktree(app.data_root, chat) : LeftoverCopyOfWorktree(app.data_root, worktree);
		if (saved && away)
		{
			// A snapshot repository belongs to one chat. Chats of the same Git repository are told apart by their branch.
			const std::filesystem::path source = SourcePathFromStatusOrChat(app, chat, result.status);
			if (!SamePhysicalPath(saved->repository, result.status.managed_repository ? ManagedRepositoryRoot(app, source, chat.id) : source) ||
			    (!result.status.managed_repository && saved->branch_name != chat.workspace_branch_name)) saved.reset();
		}
		std::string save_error;
		if (!ClearWorktreeIsolation(app, chat, result.status, &save_error, m_cleanup_hook_for_tests, false, answered_state))
		{
			result.message = save_error;
			return result;
		}
		// Discarding asks about every change of this chat, so the ones saved from its folder go too.
		if (saved) (void)RemoveSavedWorktreeChanges(*saved);

		CompleteSuccessfulResult(result, Status(app, chat), "Discarded chat worktree changes and returned to the source workspace.");
		return result;
	}

	namespace
	{
		bool SamePortPath(const std::filesystem::path& left, const std::filesystem::path& right)
		{
			std::error_code left_error, right_error;
			const std::filesystem::path a = std::filesystem::canonical(left, left_error);
			const std::filesystem::path b = std::filesystem::canonical(right, right_error);
			return !left_error && !right_error && a == b;
		}

		/// Refuses a folder with a half-done merge, rebase or cherry-pick: a port would carry its conflict markers as ordinary changes.
		bool GitOperationsFinished(const std::filesystem::path& directory, std::string& error)
		{
			const std::string folder = uam::paths::PortablePathString(directory);
			for (const std::string_view marker : {"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "rebase-merge", "rebase-apply", "sequencer", "index.lock"})
			{
				std::string path;
				if (!GitOutput(directory, "rev-parse --path-format=absolute --git-path " + uam::shell::EscapeArg(std::string(marker)), &path, &error)) return false;
				if (!uam::paths::PathExistsNoThrow(uam::paths::PathFromUtf8(path))) continue;
				error = "A Git operation such as a merge or rebase is not finished in " + folder + ". Finish or abort it, then port again. Nothing was ported and the worktree was kept.";
				return false;
			}
			// Applying a stash can stop at a conflict without leaving any of those files.
			const ProcessExecutionResult conflicts = RunCommand(BuildGitCommandInDirectory(directory, "diff --name-only --diff-filter=U -z"));
			if (!CommandSucceeded(conflicts))
			{
				error = CommandOutputAndErrorOr(conflicts, "The worktree could not be checked for conflicts.");
				return false;
			}
			const std::vector<std::string> files = GitPathList(conflicts.output);
			if (!files.empty()) error = "These files in " + folder + " are still in conflict: " + vcs_command::NameSome(files) + ". Resolve and stage them, then port again. Nothing was ported and the worktree was kept.";
			return files.empty();
		}

		/// Adds the edits in files Git was told to overlook, which no patch carries and the source folder does not hold either. False when
		/// they could not be listed.
		bool OverlookedEdits(const std::filesystem::path& worktree, const std::filesystem::path& source, std::vector<std::string>& left)
		{
			std::vector<std::string> overlooked;
			if (!ReadOverlookedFiles(worktree, worktree, overlooked, std::chrono::steady_clock::now() + std::chrono::milliseconds(kVcsCommandTimeoutMs), {}, false, true)) return false;
			if (overlooked.empty()) return true;
			// An index of its own, read from the last commit, has no such marks.
			std::string index;
			if (!GitOutput(worktree, "rev-parse --path-format=absolute --git-path uam-port-index", &index)) return false;
#if defined(_WIN32)
			const std::string environment = "set \"GIT_INDEX_FILE=" + index + "\" && ";
#else
			const std::string environment = "GIT_INDEX_FILE=" + uam::shell::EscapeArg(index) + " ";
#endif
			const ProcessExecutionResult read = RunCommand(environment + BuildGitCommandInDirectory(worktree, "read-tree HEAD"));
			const ProcessExecutionResult changed = RunCommand(environment + BuildGitCommandInDirectory(worktree, "--no-optional-locks diff --name-only --no-renames --ignore-submodules=all -z"));
			std::error_code ec;
			std::filesystem::remove(uam::paths::PathFromUtf8(index), ec);
			if (!CommandSucceeded(read) || !CommandSucceeded(changed) || changed.output_truncated) return false;
			const std::vector<std::string> listed = GitPathList(changed.output);
			const std::set<std::string> names(listed.begin(), listed.end());
			for (const std::string& file : overlooked)
			{
				const std::filesystem::path relative = uam::paths::PathFromUtf8(file);
				if (names.contains(file) && !FilesHaveSameContents(worktree / relative, source / relative)) left.push_back(file);
			}
			return true;
		}

		GitWorktreeOperationResult StageCommittedPort(AppState& app, const ChatSession& chat, GitWorktreeOperationResult result, std::stop_token stop)
		{
			if (stop.stop_requested()) { result.message = "Port operation was canceled before staging."; return result; }
			const std::shared_ptr<WorkspaceLeaseGate::Lease> lease = app.worktree_retention_gate.TryAcquireMutation();
			if (!lease) { result.message = "Workspace cleanup is still finishing; try porting again shortly."; return result; }
			if (chat.imported_read_only || result.status.managed_repository || result.status.is_svn_workspace || !result.status.is_git_repository)
			{ result.message = "Merge and squash require an owned local Git worktree."; return result; }
			const std::filesystem::path source = SourcePathFromStatusOrChat(app, chat, result.status);
			const std::filesystem::path worktree = WorktreePathFromStatus(result.status);
			const std::filesystem::path bucket = WorktreeRootForChat(app, source, {});
			if (!PathIsWithin(uam::paths::AbsolutePathNoThrow(worktree).lexically_normal(), uam::paths::AbsolutePathNoThrow(bucket).lexically_normal()) ||
			    worktree == bucket || uam::paths::IsLinkOrReparsePointNoThrow(worktree / ".git"))
			{ result.message = "Workspace ownership could not be validated."; return result; }
			for (std::filesystem::path path = uam::paths::AbsolutePathNoThrow(worktree).lexically_normal(); ; path = path.parent_path())
			{
				if (uam::paths::IsLinkOrReparsePointNoThrow(path)) { result.message = "Workspace storage contains a link."; return result; }
				if (path == uam::paths::AbsolutePathNoThrow(app.data_root).lexically_normal()) break;
				if (path == path.parent_path()) { result.message = "Workspace ownership root is invalid."; return result; }
			}
			std::string source_branch, worktree_branch, source_sha, worktree_sha, source_common, worktree_common, top, dirty;
			if (!GitOutput(source, "symbolic-ref --quiet --short HEAD", &source_branch, &result.message) ||
			    !GitOutput(worktree, "symbolic-ref --quiet --short HEAD", &worktree_branch, &result.message) || worktree_branch != chat.workspace_branch_name ||
			    !GitOutput(source, "rev-parse HEAD", &source_sha, &result.message) ||
			    !GitOutput(worktree, "rev-parse HEAD", &worktree_sha, &result.message) ||
			    !GitOutput(source, "rev-parse --path-format=absolute --git-common-dir", &source_common, &result.message) ||
			    !GitOutput(worktree, "rev-parse --path-format=absolute --git-common-dir", &worktree_common, &result.message) ||
			    !SamePortPath(uam::paths::PathFromUtf8(source_common), uam::paths::PathFromUtf8(worktree_common)) ||
			    !GitOutput(worktree, "rev-parse --show-toplevel", &top, &result.message) ||
			    !SamePortPath(uam::paths::PathFromUtf8(top), worktree) ||
			    chat.workspace_base_ref.empty())
			{ result.message = "Workspace branch, baseline or repository ownership changed."; return result; }
			std::vector<std::string> uncommitted;
			if (!UncommittedFiles(worktree, uncommitted, result.message, stop)) return result;
			if (!uncommitted.empty())
			{ result.message = "Merge and squash port only what is committed on the chat's branch. Commit or remove these files in its worktree first: " + vcs_command::NameSome(uncommitted) + "."; return result; }
			for (const std::filesystem::path& directory : {source, worktree})
			{
				if (!GitOutput(directory, "status --porcelain --untracked-files=no", &dirty, &result.message) || !dirty.empty())
				{ result.message = "Commit the tracked workspace changes before merge or squash."; return result; }
				if (!GitOperationsFinished(directory, result.message)) return result;
			}
			std::string common_base;
			if (!SharedPortBase(source, worktree, common_base, result.message, stop)) return result;
			constexpr std::string_view kNothingToPort = "The chat has no committed changes to port. Nothing was staged, and its worktree was kept.";
			if (common_base == worktree_sha)
			{ result.ok = true; result.message = kNothingToPort; return result; }
			result.message = GitMergeOverwriteRefusal(LocalGitRunner(source, stop), worktree_sha);
			if (!result.message.empty()) return result;
			const std::filesystem::path receipt_root = app.data_root / ".worktree-ports";
			if (uam::paths::IsLinkOrReparsePointNoThrow(receipt_root) || !uam::paths::CreateDirectoriesNoThrow(receipt_root))
			{ result.message = "Could not create safe port operation storage."; return result; }
			const std::string method = app.settings.git_port_method == GitPortMethod::Merge ? "merge" : "squash";
			result.operation_receipt = receipt_root / (uam::hashing::Hex64(uam::hashing::Fnv1a64(chat.id)) + "-" +
			    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json");
			nlohmann::json receipt = {{"chatId", chat.id}, {"createdAt", chat.created_at}, {"method", method}, {"source", uam::paths::Utf8PathString(source)},
			    {"worktree", uam::paths::Utf8PathString(worktree)}, {"sourceBranch", source_branch}, {"sourceSha", source_sha}, {"worktreeBranch", worktree_branch}, {"worktreeSha", worktree_sha}, {"state", "intent"}};
			if (!uam::io::WriteTextFile(result.operation_receipt, receipt.dump()))
			{ result.message = "Could not record the port operation before changing Git."; return result; }
			if (stop.stop_requested()) { receipt["state"] = "canceled"; (void)uam::io::WriteTextFile(result.operation_receipt, receipt.dump()); result.message = "Port operation was canceled before staging."; return result; }
			// Only this bounded child disables prompts and hooks; merge stages changes without creating a user commit.
#if defined(_WIN32)
			const std::string environment = "set \"GIT_TERMINAL_PROMPT=0\" && set \"GIT_ASKPASS=\" && set \"SSH_ASKPASS=\" && ";
			const std::string hooks = "NUL";
#else
			const std::string environment = "GIT_TERMINAL_PROMPT=0 GIT_ASKPASS='' SSH_ASKPASS='' ";
			const std::string hooks = "/dev/null";
#endif
			const ProcessExecutionResult operation = RunCommand(environment + BuildGitCommandInDirectory(source,
			    "-c credential.interactive=false -c core.askPass= -c core.hooksPath=" + uam::shell::EscapeArg(hooks) +
			    " merge " + (method == "merge" ? "--no-ff --no-verify-signatures --no-commit " : "--squash --ff --no-verify-signatures --no-commit ") + uam::shell::EscapeArg(worktree_sha)), kVcsCommandTimeoutMs, stop);
			std::string conflicts;
			const bool inspected = GitOutput(source, "diff --name-only --diff-filter=U", &conflicts, &result.message);
			// A squash whose changes are all in the source already stages nothing and leaves no merge to commit.
			std::string staged;
			const bool nothing_staged = CommandSucceeded(operation) && method == "squash" && GitOutput(source, "diff --cached --name-only", &staged) && staged.empty();
			result.port_state = nothing_staged ? "unchanged" : CommandSucceeded(operation) ? "staged" : inspected && !conflicts.empty() ? "conflicts" : operation.canceled || operation.timed_out ? "interrupted" : "failed";
			receipt["state"] = result.port_state;
			receipt["conflicts"] = conflicts;
			if (!uam::io::WriteTextFile(result.operation_receipt, receipt.dump()))
			{ result.message = "Git finished but its result could not be saved; check the source folder."; return result; }
			result.ok = CommandSucceeded(operation);
			result.message = nothing_staged ? std::string(kNothingToPort) : result.ok ? "Changes are staged in the source folder; review and commit them to finish." :
			    result.port_state == "conflicts" ? "Porting left conflicts to resolve in the source folder; the chat worktree was kept." : CommandOutputAndErrorOr(operation, "Git refused to stage the port operation.");
			return result;
		}
	}

	void CancelGitPortRequest(AppState& app, const std::string& chat_id)
	{
		const std::unordered_map<std::string, std::shared_ptr<AppState::GitPortRequest>>::const_iterator request = app.git_port_requests.find(chat_id);
		if (request != app.git_port_requests.end()) request->second->cancellation->request_stop();
	}

	bool SettleGitWorktreeCleanupRequest(AppState& app, const std::string& chat_id,
	    const std::shared_ptr<AppState::GitPortRequest>& request)
	{
		if (!request || request->family_fenced_ids.empty()) return false;
		if (request->gui_settled)
		{
			const auto owner = app.git_port_requests.find(chat_id);
			const auto* chat = ChatDomainService().FindChatById(app, chat_id);
			if (!request->cleanup_completion_owned || (owner != app.git_port_requests.end() && owner->second != request) ||
			    !chat || app.data_root != request->root || chat->metadata_incarnation != request->incarnation || chat->workspace_directory != request->workspace) return false;
			const auto& committed = request->cleanup_commit;
			return chat->workspace_source_directory == (committed ? committed->source : request->source) &&
			    chat->workspace_worktree_directory == (committed ? committed->worktree : request->worktree) &&
			    chat->workspace_branch_name == (committed ? committed->branch : request->branch) &&
			    chat->workspace_base_ref == (committed ? committed->base : request->base);
		}
		if (request->worker_state.load() != AppState::GitPortRequest::WorkerState::Finished) return false;
		const auto owner = app.git_port_requests.find(chat_id);
		if (owner == app.git_port_requests.end() || owner->second != request) return false;
		auto* chat = ChatDomainService().FindChatById(app, chat_id);
		request->cleanup_completion_owned = chat && app.data_root == request->root && chat->metadata_incarnation == request->incarnation &&
		    chat->workspace_directory == request->workspace && chat->workspace_source_directory == request->source &&
		    chat->workspace_worktree_directory == request->worktree && chat->workspace_branch_name == request->branch && chat->workspace_base_ref == request->base;
		if (request->cleanup_completion_owned && request->cleanup_commit)
		{
			const auto& committed = *request->cleanup_commit;
			chat->workspace_isolation_kind = committed.isolation_kind;
			chat->workspace_source_directory = committed.source;
			chat->workspace_worktree_directory = committed.worktree;
			chat->workspace_branch_name = committed.branch;
			chat->workspace_base_ref = committed.base;
			chat->updated_at = committed.updated_at;
		}
		request->gui_settled = true;
		request->lease.reset();
		for (const auto& id : request->family_fenced_ids) app.worktree_operation_chat_ids.erase(id);
		app.git_port_requests.erase(owner);
		return request->cleanup_completion_owned;
	}

	void PollGitPortRequests(AppState& app)
	{
		for (std::unordered_map<std::string, std::shared_ptr<AppState::GitPortRequest>>::iterator iterator = app.git_port_requests.begin(); iterator != app.git_port_requests.end();)
		{
			const ChatSession* chat = ChatDomainService().FindChatById(app, iterator->first);
			const std::shared_ptr<AppState::GitPortRequest> request = iterator->second;
			if ((request->lifetime_bound && request->handler_lifetime.expired()) || !chat || app.data_root != request->root || chat->metadata_incarnation != request->incarnation ||
			    chat->workspace_directory != request->workspace || chat->workspace_source_directory != request->source ||
			    chat->workspace_worktree_directory != request->worktree || chat->workspace_branch_name != request->branch || chat->workspace_base_ref != request->base)
				request->cancellation->request_stop();
			if (request->cancellation->stop_requested())
			{
				// A canceled queued request cannot subsequently win the worker's start transition.
				AppState::GitPortRequest::WorkerState queued = AppState::GitPortRequest::WorkerState::Queued;
				(void)request->worker_state.compare_exchange_strong(queued, AppState::GitPortRequest::WorkerState::Finished);
			}
			if (request->worker_state.load() == AppState::GitPortRequest::WorkerState::Finished && !request->family_fenced_ids.empty())
			{
				const std::string chat_id = iterator->first;
				++iterator; // Settlement removes only the captured map entry; no iterator reuse.
				(void)SettleGitWorktreeCleanupRequest(app, chat_id, request);
				continue;
			}
			if (request->worker_state.load() == AppState::GitPortRequest::WorkerState::Finished)
			{
				request->gui_settled = true;
				request->lease.reset();
				app.worktree_operation_chat_ids.erase(iterator->first);
				for (const auto& id : request->family_fenced_ids) app.worktree_operation_chat_ids.erase(id);
				iterator = app.git_port_requests.erase(iterator);
				continue;
			}
			++iterator;
		}
	}

	GitWorktreeOperationResult GitWorktreeService::PortCommittedChanges(AppState& app, const ChatSession& chat, std::stop_token stop) const
	{
		GitWorktreeOperationResult result;
		if (!app.settings.git_enabled || !uam::paths::IsControllerLocalWorkspace(chat) || app.settings.git_port_method == GitPortMethod::Patch)
		{ result.message = "Staged porting requires an enabled local Git merge or squash method."; return result; }
		result.status = Status(app, chat);
		if (!result.status.isolated || result.status.worktree_missing) { result.message = "An owned isolated worktree is required."; return result; }
		// The caller reruns a snapshot through PortChatChanges' patch path; nothing is staged or recorded here.
		if (!chat.imported_read_only && RequiresPatchPort(result.status))
		{
			result.requires_patch_port = true;
			result.message = std::string(kSnapshotPatchPortNotice);
			return result;
		}
		return StageCommittedPort(app, chat, std::move(result), stop);
	}

	GitWorktreeOperationResult GitWorktreeService::PortChatChanges(AppState& app, ChatSession& chat) const
	{
		GitWorktreeOperationResult result;
		if (!app.settings.git_enabled) { result.message = "Git is disabled in Settings."; return result; }
		if (!uam::paths::IsControllerLocalWorkspace(chat))
		{
			result.message = std::string(kRemoteWorkspaceUnsupported);
			return result;
		}
		result.status = Status(app, chat);
		if (!result.status.isolated || result.status.worktree_missing)
		{
			result.message = "Chat does not have an available isolated Git worktree.";
			return result;
		}

		// Merge and squash need history shared with the source; a snapshot falls back to the patch path and says so.
		const bool patch_fallback = app.settings.git_port_method != GitPortMethod::Patch && RequiresPatchPort(result.status);
		if (app.settings.git_port_method != GitPortMethod::Patch && !patch_fallback) return StageCommittedPort(app, chat, std::move(result), {});

		// Every outcome of a fallback, including a refusal before the patch is written, names why a patch was used.
		const auto port_as_patch = [&]() -> GitWorktreeOperationResult
		{
			if (RefuseSharedWorktreeMutation(app, chat, WorktreePathFromStatus(result.status), &result.message, true)) return result;

			const std::filesystem::path source = SourcePathFromStatusOrChat(app, chat, result.status);
			const std::filesystem::path worktree = WorktreePathFromStatus(result.status);
			std::string base_ref = uam::strings::Trim(result.status.base_ref);
			if (base_ref.empty())
			{
				result.message = "Isolation baseline is missing.";
				return result;
			}
			const std::filesystem::path repository = result.status.managed_repository ? ManagedRepositoryRoot(app, source, chat.id) : source;
			if (!result.status.managed_repository)
			{
				bool source_dirty = false;
				if (!IsDirty(source, &source_dirty, &result.message))
				{
					return result;
				}
				if (source_dirty)
				{
					result.message = "Commit, stash or discard the source folder's uncommitted changes before porting chat changes.";
					return result;
				}
				if (!SharedPortBase(source, worktree, base_ref, result.message)) return result;
			}
			// An SVN mirror's repository has nothing checked out, so it has no index.
			const bool mirror = result.status.managed_repository && !uam::paths::PathExistsNoThrow(repository / ".git" / "index");
			if (mirror)
			{
				// Rebasing onto pulled SVN revisions moves the chat's starting point past the recorded one. Only a branch that
				// tracks SVN shows where to: another one could be the chat's own and hold work that is not in SVN.
				std::string upstream, pulled;
				if (GitOutput(worktree, "rev-parse --symbolic-full-name " + uam::shell::EscapeArg("@{upstream}"), &upstream) && upstream.starts_with("refs/remotes/svn/") &&
				    GitOutput(worktree, "merge-base HEAD " + uam::shell::EscapeArg(upstream), &pulled) && IsGitObjectId(pulled)) base_ref = pulled;
			}

			// Before anything is staged: the reset below would end an open merge.
			if (!GitOperationsFinished(worktree, result.message)) return result;
			// Whatever the outcome, the worktree's index goes back to the chat's own commit.
			std::string reset_error;
			const auto reset_index = [&] { return GitCommand(worktree, "reset --mixed HEAD", &reset_error); };
			if (!StageOutsideAttachmentCopies(worktree, &result.message))
			{
				(void)reset_index();
				return result;
			}
			// The shell sends Git's output straight to the patch file, so its size is not limited to what UAM can capture. Git
			// fails when it cannot write all of that output; with --output= it would report success on a full disk.
			const std::filesystem::path patch_path = uam::paths::AbsolutePathNoThrow(PatchPathForChat(app, chat.id));
			const std::string patch_argument = uam::shell::EscapeArg(uam::paths::Utf8PathString(patch_path));
			const auto remove_patch = [&] { std::error_code ec; std::filesystem::remove(patch_path, ec); };
			std::vector<ContractedSourceFile> contracted;
			const bool complete = [&]
			{
				std::vector<GitRawChange> staged;
				if (!GitRawDiff(worktree, "--cached " + uam::shell::EscapeArg(base_ref), staged, result.message)) return false;
				result.message = UnportableWork(worktree, staged, result.status.managed_repository);
				if (!result.message.empty()) return false;
				if (const std::vector<std::string> in_the_way = FilesInPatchWay(source, staged); !in_the_way.empty())
				{
					result.message = "Files in the source folder are in the way of the chat's changes: " + vcs_command::NameSome(in_the_way) + ". Move or rename them, then try again.";
					return false;
				}
				if (result.status.managed_repository && ManagedSourceHasConflicts(repository, source, staged, mirror, contracted, result.message)) return false;
				if (!uam::paths::CreateDirectoriesNoThrow(patch_path.parent_path()))
				{
					result.message = "Failed to write patch file.";
					return false;
				}
				const ProcessExecutionResult written = RunCommand(BuildGitCommandInDirectory(worktree, "diff --binary --unified=3 --inter-hunk-context=0 --cached " + uam::shell::EscapeArg(base_ref) + " > " + patch_argument));
				if (CommandSucceeded(written)) return true;
				remove_patch();
				result.message = CommandOutputAndErrorOr(written, "Git could not write the chat's changes as a patch.");
				return false;
			}();
			if (!reset_index() && complete)
			{
				remove_patch();
				result.message = reset_error;
				return result;
			}
			if (!complete) return result;

			// Removing the worktree deletes what the patch does not carry, so it stays when it holds any such work.
			const auto return_to_source = [&](const std::string& message)
			{
				std::vector<std::string> left;
				// Only a branch made for this worktree is removed with it.
				std::string branch = BranchNameFromStatusOrChat(result.status, chat);
				if (!OriginalWorktreeBranchPath(app, source, worktree, branch, chat.id)) branch.clear();
				const bool listed = WorkNotPorted(worktree, source, branch, uam::strings::Trim(result.status.base_ref), result.status.managed_repository, left) &&
				    OverlookedEdits(worktree, source, left);
				const bool keep_worktree = !listed || !left.empty();
				std::string save_error;
				if (!ClearWorktreeIsolation(app, chat, result.status, &save_error, m_cleanup_hook_for_tests, keep_worktree))
				{
					result.message = save_error;
					return;
				}
				CompleteSuccessfulResult(result, Status(app, chat), message + (!keep_worktree ? std::string() :
				    " Its worktree was kept because " + (listed ? "it holds work that was not ported: " + vcs_command::NameSome(left) : std::string("it could not be checked for work that was not ported")) +
				    ". Delete " + uam::paths::PortablePathString(worktree) + " when you no longer need it."));
			};

			std::error_code patch_error;
			const std::uintmax_t patch_size = std::filesystem::file_size(patch_path, patch_error);
			if (patch_error)
			{
				result.message = "Failed to write patch file.";
				return result;
			}
			if (patch_size == 0)
			{
				remove_patch();
				return_to_source("There were no chat changes to port, so UAM returned to the source folder.");
				return result;
			}

			std::string patch_folder;
			if (result.status.managed_repository && !SnapshotPatchFolder(source, patch_folder, result.message)) return result;
			// Expanded keywords are not in the patch's text; SVN sees no change in a file with contracted ones.
			std::size_t rewritten = 0;
			const auto restore_keywords = [&]
			{
				for (std::size_t index = 0; index < rewritten; ++index) (void)RewriteFile(contracted[index].path, contracted[index].original);
			};
			for (; rewritten < contracted.size(); ++rewritten)
			{
				if (RewriteFile(contracted[rewritten].path, contracted[rewritten].contracted)) continue;
				result.message = "Could not update " + uam::paths::PortablePathString(contracted[rewritten].path) + " for porting.";
				++rewritten;
				restore_keywords();
				return result;
			}
			// The user's own whitespace settings would change what is written, or refuse it.
			const std::string apply = "-c apply.whitespace=nowarn -c apply.ignoreWhitespace=no apply -p1 ";
			if (result.status.managed_repository)
			{
				const ProcessExecutionResult check_result = RunCommand(BuildGitCommandInDirectory(source, "-c core.autocrlf=false " + apply + "--check " + patch_folder + patch_argument));
				if (!CommandSucceeded(check_result))
				{
					restore_keywords();
					result.patch_path = patch_path;
					result.message = CommandOutputAndErrorOr(check_result, "Chat changes cannot be applied cleanly to the source workspace.");
					return result;
				}
			}
			if (app.worktree_cleanup_family && !ManagedSubagentControlService::ValidateWorktreeFamily(*app.worktree_cleanup_family, &result.message)) { restore_keywords(); return result; }
			ProcessExecutionResult apply_result = RunCommand(BuildGitCommandInDirectory(source, (result.status.managed_repository ? "-c core.autocrlf=false " + apply + patch_folder : apply + "--3way ") + patch_argument));
			if (!CommandSucceeded(apply_result))
			{
				restore_keywords();
				result.patch_path = patch_path;
				result.message = CommandOutputAndErrorOr(apply_result, "Failed to apply patch to source workspace.");
				return result;
			}

			return_to_source("Applied chat worktree changes and returned to the source workspace.");
			if (result.ok) result.patch_path = patch_path;
			return result;
		};
		GitWorktreeOperationResult ported = port_as_patch();
		if (patch_fallback && !ported.message.empty()) ported.message = WithPatchPortNotice(ported.message);
		return ported;
	}

	bool GitWorktreeService::CanCheckpointTurn(const AppState& app, const ChatSession& chat, std::string* reason_out, std::stop_token stop_token) const
	{
		if (reason_out != nullptr) reason_out->clear();
		if (!app.settings.git_enabled) { if (reason_out != nullptr) *reason_out = "Git is disabled in Settings."; return false; }
		if (!uam::paths::IsControllerLocalWorkspace(chat))
		{
			if (reason_out != nullptr) *reason_out = std::string(kRemoteWorkspaceUnsupported);
			return false;
		}
		if (!uam::paths::IsGitWorktreeIsolated(chat))
		{
			if (reason_out != nullptr) *reason_out = "Automatic checkpoints require an available UAM isolated Git worktree.";
			return false;
		}
		const std::filesystem::path worktree = TrimmedPathOrEmpty(chat.workspace_worktree_directory);
		if (worktree.empty() || !uam::paths::IsDirectoryNoThrow(worktree))
		{
			if (reason_out != nullptr) *reason_out = "Automatic checkpoints require an available UAM isolated Git worktree.";
			return false;
		}
		bool dirty = false;
		std::string error;
		if (!IsDirty(worktree, &dirty, &error, stop_token, OutsideAttachmentCopies()))
		{
			if (reason_out != nullptr) *reason_out = uam::strings::NonEmptyOrFallback(error, "Failed to inspect the isolated worktree.");
			return false;
		}
		if (dirty)
		{
			if (reason_out != nullptr) *reason_out = "The isolated worktree already had changes before this turn, so UAM will not absorb them into an automatic checkpoint.";
			return false;
		}
		return true;
	}

	std::string GitWorktreeService::WorktreeHead(const AppState& app, const ChatSession& chat, std::stop_token stop_token) const
	{
		std::string head;
		if (!app.settings.git_enabled || !uam::paths::IsControllerLocalWorkspace(chat) || !uam::paths::IsGitWorktreeIsolated(chat)) return head;
		const std::filesystem::path worktree = TrimmedPathOrEmpty(chat.workspace_worktree_directory);
		if (worktree.empty() || !uam::paths::IsDirectoryNoThrow(worktree)) return head;
		return GitOutput(worktree, "rev-parse HEAD", &head, nullptr, stop_token) && IsGitObjectId(head) ? head : std::string();
	}

	namespace
	{
		constexpr std::string_view kCheckpointSubjectPrefix = "UAM checkpoint: ";
		constexpr std::string_view kCheckpointAuthorEmail = "uam@local.invalid";

		/// `commit` is an `<author email> <subject>` line. A chat branched from another inherits checkpoints that name the other
		/// chat, so any ID counts when UAM itself is the author.
		bool IsTurnCheckpoint(const std::string_view commit, const std::string& chat_id)
		{
			const std::size_t space = commit.find(' ');
			const std::string_view author = commit.substr(0, space);
			const std::string_view subject = space == std::string_view::npos ? std::string_view() : commit.substr(space + 1);
			return subject.starts_with(kCheckpointSubjectPrefix) &&
			    (author == kCheckpointAuthorEmail || subject.substr(kCheckpointSubjectPrefix.size()).starts_with(chat_id + " turn "));
		}

		/// A finished turn's own commits: from where it started to where it ended, UAM's checkpoint of the rest aside.
		struct TurnCommits
		{
			std::string end; ///< The last commit that UAM did not make.
			std::vector<std::string> named; ///< The newest of them, for people to read.
			std::vector<std::string> ids; ///< All of them on the chat's own line of history, newest first; a merged branch counts as its merge.
		};

		bool ReadTurnCommits(const std::filesystem::path& worktree, const std::string& chat_id, const std::string& start, const std::string& checkpoint, TurnCommits& commits, std::string* error)
		{
			std::string commit;
			if (!GitOutput(worktree, "show -s --no-show-signature --format=" + uam::shell::EscapeArg("%ae %s") + " " + uam::shell::EscapeArg(checkpoint), &commit, error)) return false;
			commits.end = checkpoint;
			if (IsTurnCheckpoint(commit, chat_id) && !GitOutput(worktree, "rev-parse --verify " + uam::shell::EscapeArg(checkpoint + "^1"), &commits.end, error)) return false;
			if (commits.end == start) return true;
			std::string listed, line_of_history;
			const std::string range = uam::shell::EscapeArg(start + ".." + commits.end);
			if (!GitOutput(worktree, "log --first-parent --max-count=50 --no-show-signature --no-decorate --no-color --oneline " + range, &listed, error) ||
			    !GitOutput(worktree, "rev-list --first-parent " + range, &line_of_history, error)) return false;
			std::istringstream lines(listed);
			for (std::string line; std::getline(lines, line);)
				if (!uam::strings::Trim(line).empty()) commits.named.push_back(uam::strings::Trim(line));
			std::istringstream ids(line_of_history);
			for (std::string id; std::getline(ids, id);)
				if (id = uam::strings::Trim(id); IsGitObjectId(id)) commits.ids.push_back(id);
			return true;
		}

		constexpr std::string_view kPushedUnknown = "UAM could not check whether the commits were pushed.";
		constexpr std::string_view kPublishedToSvn = "Already published to SVN.";

		/// Why others can already have one of these commits (newest first, one line of history); empty when nothing says so.
		/// Undoing such a commit would only make the two histories differ.
		std::string PublishedReason(const std::filesystem::path& data_root, const std::filesystem::path& worktree, const std::vector<std::string>& ids)
		{
			std::string refs, remotes;
			if (ids.empty() || !GitOutput(worktree, "for-each-ref --format=" + uam::shell::EscapeArg("%(refname)") + " --contains " + uam::shell::EscapeArg(ids.back()) + " refs/remotes", &refs) ||
			    !GitOutput(worktree, "remote", &remotes)) return std::string(kPushedUnknown);
			if (!refs.empty()) return std::string(refs.starts_with("refs/remotes/svn") ? kPublishedToSvn : "Already pushed.");
			// A commit SVN has can wait for a Pull before the chat's own references show it.
			if (SvnGitMirrorPublished({data_root}, worktree, ids, CreateSvnGitMirrorRunner())) return std::string(kPublishedToSvn);
			std::istringstream names(remotes);
			for (std::string name; std::getline(names, name);)
			{
				name = uam::strings::Trim(name);
				if (name.empty()) continue;
				// A clone of a single branch keeps no reference for what is pushed to another, so the server has to be asked.
				const std::string fetched = RunCommand(BuildGitCommandInDirectory(worktree, "config --get-all " + uam::shell::EscapeArg("remote." + name + ".fetch"))).output;
				if (fetched.find("refs/heads/*:") != std::string::npos || fetched.find("refs/uam-svn/") != std::string::npos) continue;
				const ProcessExecutionResult heads = RunCommand(UnattendedGitCommand(worktree, "ls-remote --heads -- " + uam::shell::EscapeArg(name)), 10000);
				if (!CommandSucceeded(heads) || heads.output_truncated) return std::string(kPushedUnknown);
				if (std::ranges::any_of(ids, [&](const std::string& id) { return heads.output.find(id) != std::string::npos; })) return "Already pushed.";
			}
			return {};
		}

		std::string UndoTurnCommitsRefusal(const std::filesystem::path& data_root, const std::filesystem::path& worktree, const std::string& start, const TurnCommits& commits)
		{
			if (!CommandSucceeded(RunCommand(BuildGitCommandInDirectory(worktree, "merge-base --is-ancestor " + uam::shell::EscapeArg(start) + " " + uam::shell::EscapeArg(commits.end))))) return std::string(kPushedUnknown);
			return PublishedReason(data_root, worktree, commits.ids);
		}

		std::string CountOfCommits(const std::size_t count) { return count == 1 ? "1 commit" : std::to_string(count) + " commits"; }
	}

	GitTurnCheckpointResult GitWorktreeService::CreateTurnCheckpoint(AppState& app, ChatSession& chat, int assistant_message_index, std::stop_token stop_token, bool persist_chat, const std::string& turn_start_sha) const
	{
		GitTurnCheckpointResult result;
		if (!app.settings.git_enabled) { result.message = "Git is disabled in Settings."; return result; }
		if (!uam::paths::IsControllerLocalWorkspace(chat))
		{
			result.message = std::string(kRemoteWorkspaceUnsupported);
			return result;
		}
		if (assistant_message_index < 0 || assistant_message_index >= static_cast<int>(chat.messages.size()) || chat.messages[assistant_message_index].role != MessageRole::Assistant)
		{
			result.message = "The completed assistant turn is unavailable for checkpointing.";
			return result;
		}
		Message& message = chat.messages[assistant_message_index];
		if (!message.checkpoint_sha.empty())
		{
			result.ok = true;
			result.checkpoint_sha = message.checkpoint_sha;
			result.parent_sha = message.checkpoint_parent_sha;
			result.message = "This turn already has a checkpoint.";
			return result;
		}
		if (!uam::paths::IsGitWorktreeIsolated(chat))
		{
			result.message = "Automatic checkpoints require an available UAM isolated Git worktree.";
			return result;
		}
		const std::filesystem::path worktree = TrimmedPathOrEmpty(chat.workspace_worktree_directory);
		if (worktree.empty() || !uam::paths::IsDirectoryNoThrow(worktree))
		{
			result.message = "Automatic checkpoints require an available UAM isolated Git worktree.";
			return result;
		}
		// Preflight was clean, but a user can stage work while the provider runs.
		// Skip the automatic commit rather than consume their current index.
		std::string staged_paths;
		if (!GitOutput(worktree, "diff --cached --name-only -z --", &staged_paths, &result.message, stop_token)) return result;
		if (!staged_paths.empty())
		{
			result.ok = true;
			result.message = "Automatic checkpoint skipped because staged changes exist; your staging was kept.";
			return result;
		}

		bool dirty = false;
		if (!IsDirty(worktree, &dirty, &result.message, stop_token, OutsideAttachmentCopies())) return result;
		if (!GitOutput(worktree, "rev-parse HEAD", &result.parent_sha, &result.message, stop_token) || !IsGitObjectId(result.parent_sha))
		{
			return result;
		}
		const std::string head_sha = result.parent_sha;
		// Commits made during the turn belong to it, so rolling back can offer to undo them. Not when the turn rewrote history
		// or left the chat's branch: then where it started is no longer behind it.
		std::string branch;
		const bool committed = IsGitObjectId(turn_start_sha) && turn_start_sha != head_sha &&
		    GitOutput(worktree, "symbolic-ref --quiet --short HEAD", &branch, nullptr, stop_token) && branch == chat.workspace_branch_name &&
		    CommandSucceeded(RunCommand(BuildGitCommandInDirectory(worktree, "merge-base --is-ancestor " + uam::shell::EscapeArg(turn_start_sha) + " " + uam::shell::EscapeArg(head_sha)), kVcsCommandTimeoutMs, stop_token));
		if (!dirty && !committed)
		{
			result.ok = true;
			result.parent_sha.clear();
			result.message = "The completed turn did not change the isolated worktree.";
			return result;
		}
		if (committed) result.parent_sha = turn_start_sha;
		const auto undo_checkpoint = [&] { if (dirty) (void)GitCommand(worktree, "reset --mixed " + uam::shell::EscapeArg(head_sha)); };
		if (!dirty) result.checkpoint_sha = head_sha;
		if (dirty && !StageOutsideAttachmentCopies(worktree, &result.message, stop_token))
		{
			undo_checkpoint();
			result.message = uam::strings::NonEmptyOrFallback(result.message, "Automatic checkpoint staging was cancelled or failed.");
			return result;
		}
		const std::string commit_message = std::string(kCheckpointSubjectPrefix) + chat.id + " turn " + std::to_string(assistant_message_index);
		if (dirty && (!GitCommand(worktree, "-c user.name=UAM -c user.email=" + std::string(kCheckpointAuthorEmail) + " -c commit.gpgsign=false commit -m " + uam::shell::EscapeArg(commit_message), &result.message, stop_token) ||
		    !GitOutput(worktree, "rev-parse HEAD", &result.checkpoint_sha, &result.message, stop_token) || !IsGitObjectId(result.checkpoint_sha)))
		{
			undo_checkpoint();
			result.message = uam::strings::NonEmptyOrFallback(result.message, "Automatic checkpoint creation was cancelled or failed.");
			return result;
		}

		message.checkpoint_sha = result.checkpoint_sha;
		message.checkpoint_parent_sha = result.parent_sha;
		chat.updated_at = uam::time::TimestampNow();
		if (persist_chat && !SaveChat(app, chat, &result.message))
		{
			message.checkpoint_sha.clear();
			message.checkpoint_parent_sha.clear();
			undo_checkpoint();
			return result;
		}
		result.ok = true;
		result.changed = true;
		result.message = dirty ? "Created an automatic checkpoint for this completed turn." : "Recorded this completed turn's commits as its rollback point.";
		return result;
	}

	GitTurnCheckpointResult GitWorktreeService::PreviewTurnRollback(const AppState& app, const ChatSession& chat, int assistant_message_index) const
	{
		GitTurnCheckpointResult result;
		if (!app.settings.git_enabled) { result.message = "Git is disabled in Settings."; return result; }
		if (!uam::paths::IsControllerLocalWorkspace(chat))
		{
			result.message = std::string(kRemoteWorkspaceUnsupported);
			return result;
		}
		if (assistant_message_index < 0 || assistant_message_index >= static_cast<int>(chat.messages.size()))
		{
			result.message = "The requested turn is unavailable.";
			return result;
		}
		const Message& message = chat.messages[assistant_message_index];
		result.checkpoint_sha = message.checkpoint_sha;
		result.parent_sha = message.checkpoint_parent_sha;
		if (!IsGitObjectId(result.checkpoint_sha) || !IsGitObjectId(result.parent_sha))
		{
			result.message = "This turn has no valid rollback checkpoint.";
			return result;
		}
		const GitWorktreeStatus status = Status(app, chat);
		if (!status.isolated || status.worktree_missing)
		{
			result.message = "The isolated worktree is unavailable.";
			return result;
		}
		std::string head;
		const std::filesystem::path worktree = WorktreePathFromStatus(status);
		if (!GitOutput(worktree, "rev-parse HEAD", &head, &result.message)) return result;
		if (head != result.checkpoint_sha)
		{
			result.message = "Newer commits or changes exist; roll back the newest checkpoint first or fix the worktree manually.";
			return result;
		}
		bool dirty = false;
		if (!IsDirty(worktree, &dirty, &result.message, {}, OutsideAttachmentCopies())) return result;
		if (dirty)
		{
			result.message = "Save or discard the worktree's uncommitted changes before rolling back.";
			return result;
		}
		const auto changes_since = [&](const std::string& base, std::string& changes)
		{
			const ProcessExecutionResult diff = RunCommand(BuildGitCommandInDirectory(worktree, "-c core.quotePath=false diff --numstat --no-color " + uam::shell::EscapeArg(base) + " " + uam::shell::EscapeArg(result.checkpoint_sha)));
			if (!CommandSucceeded(diff))
			{
				result.message = CommandOutputAndErrorOr(diff, "Failed to preview the checkpoint rollback.");
				return false;
			}
			changes = diff.output;
			return true;
		};
		if (!changes_since(result.parent_sha, result.diff)) return result;
		for (int index = assistant_message_index - 1; index >= 0; --index)
		{
			if (chat.messages[index].workspace_head_sha.empty()) continue;
			result.reaches_turn_start = chat.messages[index].workspace_head_sha == result.parent_sha;
			break;
		}
		TurnCommits commits;
		if (!ReadTurnCommits(worktree, chat.id, result.parent_sha, result.checkpoint_sha, commits, &result.message)) return result;
		// UAM's own checkpoint is a commit like any other once it was pushed or published with the branch. Not knowing, as when
		// offline, is no reason to keep it: undoing it loses nothing that the turn's diff does not show.
		if (commits.end != result.checkpoint_sha)
			if (const std::string published = PublishedReason(app.data_root, worktree, {result.checkpoint_sha}); !published.empty() && published != kPushedUnknown)
			{
				result.message = published + " This turn can no longer be rolled back.";
				return result;
			}
		if (!commits.ids.empty())
		{
			result.commits = std::move(commits.named);
			result.commit_count = commits.ids.size();
			result.undo_commits_blocked = UndoTurnCommitsRefusal(app.data_root, worktree, result.parent_sha, commits);
			if (commits.end != result.checkpoint_sha && !changes_since(commits.end, result.diff_keeping_commits)) return result;
		}
		result.ok = true;
		result.changed = true;
		result.message = "Rollback preview is ready.";
		return result;
	}

	GitTurnCheckpointResult GitWorktreeService::RollbackTurn(AppState& app, ChatSession& chat, int assistant_message_index, bool undo_commits) const
	{
		GitTurnCheckpointResult result = PreviewTurnRollback(app, chat, assistant_message_index);
		if (!result.ok) return result;
		const GitWorktreeStatus status = Status(app, chat);
		const std::filesystem::path worktree = WorktreePathFromStatus(status);
		if (RefuseSharedWorktreeMutation(app, chat, worktree, &result.message))
		{
			result.ok = false;
			result.changed = false;
			return result;
		}

		const bool keep_commits = !result.commits.empty() && !undo_commits;
		if (!result.commits.empty() && undo_commits && !result.undo_commits_blocked.empty())
		{
			result.ok = result.changed = false;
			result.message = "The commits made during this turn cannot be undone. " + result.undo_commits_blocked;
			return result;
		}
		result.head_sha = result.parent_sha;
		if (keep_commits)
		{
			TurnCommits commits;
			if (!ReadTurnCommits(worktree, chat.id, result.parent_sha, result.checkpoint_sha, commits, &result.message) || commits.end == result.checkpoint_sha)
			{
				result.ok = result.changed = false;
				if (commits.end == result.checkpoint_sha) result.message = "This turn left only commits, so there is nothing to roll back while they are kept.";
				return result;
			}
			result.head_sha = commits.end;
		}

		// A file the turn stopped tracking is only on disk now, and resetting would put its old content over it.
		if (std::string refusal = GitResetOverwriteRefusal(LocalGitRunner(worktree, {}), result.head_sha); !refusal.empty())
		{
			result.ok = result.changed = false;
			result.message = std::move(refusal);
			return result;
		}
		if (!GitCommand(worktree, "reset --hard " + uam::shell::EscapeArg(result.head_sha), &result.message))
		{
			result.ok = false;
			return result;
		}
		const std::vector<Message> before = chat.messages;
		RecordTurnRollback(chat, assistant_message_index, result.checkpoint_sha, result.head_sha);
		chat.updated_at = uam::time::TimestampNow();
		if (!SaveChat(app, chat, &result.message))
		{
			chat.messages = before;
			(void)GitCommand(worktree, "reset --hard " + uam::shell::EscapeArg(result.checkpoint_sha));
			result.ok = false;
			return result;
		}
		result.ok = true;
		const std::string count = CountOfCommits(result.commit_count);
		result.message = result.commits.empty() ? (result.reaches_turn_start ? "Rolled the isolated worktree back to before this turn." : "Rolled back the changes this turn left uncommitted.")
		    : keep_commits ? "Rolled back this turn's uncommitted changes. " + count + " made during it " + (result.commit_count == 1 ? "was" : "were") + " kept."
		    : "Rolled the isolated worktree back to before this turn and undid " + count + " made during it.";
		return result;
	}
} // namespace uam
