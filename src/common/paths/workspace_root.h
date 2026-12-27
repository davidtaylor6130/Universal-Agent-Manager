#pragma once

#include "common/paths/path_utils.h"
#include "common/config/execution_host_config.h"
#include "common/platform/platform_services.h"
#include "common/state/app_state.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>

namespace uam::paths
{
	inline constexpr const char* kGitWorktreeIsolationKind = "gitWorktree";
	inline constexpr const char* kPendingGitWorktreeIsolationKind = "pendingGitWorktree";

	inline const ChatFolder* FindWorkspaceFolderById(const uam::AppState& app, std::string_view folder_id)
	{
		const std::string_view normalized_folder_id = uam::strings::TrimAsciiView(folder_id);
		const auto found = std::ranges::find_if(app.folders, [&normalized_folder_id](const ChatFolder& folder) {
			return uam::strings::TrimmedEquals(folder.id, normalized_folder_id);
		});
		return found == app.folders.end() ? nullptr : &*found;
	}

	inline bool IsGitWorktreeIsolated(const ChatSession& chat)
	{
		return uam::strings::TrimmedEquals(chat.workspace_isolation_kind, kGitWorktreeIsolationKind);
	}

	inline bool HasGitWorktreeSource(const ChatSession& chat)
	{
		return IsGitWorktreeIsolated(chat) && !uam::strings::IsBlank(chat.workspace_source_directory);
	}

	inline bool HasGitWorktreeDirectory(const ChatSession& chat)
	{
		return IsGitWorktreeIsolated(chat) && !uam::strings::IsBlank(chat.workspace_worktree_directory);
	}

	inline std::string RemoteWorkspaceDirectory(const ChatSession& chat)
	{
		return uam::strings::Trim(IsGitWorktreeIsolated(chat)
		    ? chat.workspace_worktree_directory : chat.workspace_directory);
	}

	inline bool IsControllerLocalWorkspace(const ChatSession& chat)
	{
		return uam::strings::NonEmptyOrFallback(
		           uam::strings::Trim(chat.execution_host_id),
		           std::string(uam::execution_hosts::kLocalHostId)) ==
		       uam::execution_hosts::kLocalHostId;
	}

	inline bool IsControllerLocalWorkspace(const ChatFolder& folder)
	{
		return uam::strings::NonEmptyOrFallback(
		           uam::strings::Trim(folder.execution_host_id),
		           std::string(uam::execution_hosts::kLocalHostId)) ==
		       uam::execution_hosts::kLocalHostId;
	}

	inline std::filesystem::path ExpandTrimmedWorkspacePath(std::string_view raw_path)
	{
		const std::string_view trimmed = uam::strings::TrimAsciiView(raw_path);
		return trimmed.empty() ? std::filesystem::path{} : PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(std::string(trimmed));
	}

	inline std::string LocalWorkspaceOwnershipKey(std::string_view directory)
	{
		return std::string(uam::execution_hosts::kLocalHostId) + "\n" +
		       uam::paths::Utf8PathString(uam::paths::NormalizeExistingOrAbsolutePath(ExpandTrimmedWorkspacePath(directory)));
	}

	inline std::string WorkspaceOwnershipKey(const uam::AppState& app,
	                                         std::string_view host_id,
	                                         std::string_view directory)
	{
		const std::string host = uam::strings::NonEmptyOrFallback(
		    uam::strings::Trim(host_id), std::string(uam::execution_hosts::kLocalHostId));
		if (host == uam::execution_hosts::kLocalHostId)
		{
			return LocalWorkspaceOwnershipKey(directory);
		}
		const ExecutionHost* execution_host = uam::execution_hosts::Find(
		    app.settings.execution_hosts, host);
		return host + "\n" + uam::execution_hosts::NormalizeRemotePath(
		                          execution_host == nullptr ? std::string_view{}
		                                                    : execution_host->platform,
		                          directory);
	}

	inline std::filesystem::path ResolveWorkspaceRootPath(const uam::AppState& app, const ChatSession& chat)
	{
		if (chat.imported_read_only)
		{
			return {};
		}
		if (!IsControllerLocalWorkspace(chat))
		{
			if (IsGitWorktreeIsolated(chat))
				return PathFromUtf8(RemoteWorkspaceDirectory(chat));
			if (!uam::strings::IsBlank(chat.workspace_directory))
				return PathFromUtf8(RemoteWorkspaceDirectory(chat));
			if (const ChatFolder* folder = FindWorkspaceFolderById(app, chat.folder_id); folder != nullptr &&
			    folder->execution_host_id == chat.execution_host_id)
				return PathFromUtf8(uam::strings::Trim(folder->directory));
			return {};
		}

		std::filesystem::path workspace_root;

		if (IsGitWorktreeIsolated(chat))
		{
			workspace_root = ExpandTrimmedWorkspacePath(chat.workspace_worktree_directory);
		}

		if (workspace_root.empty())
		{
			workspace_root = ExpandTrimmedWorkspacePath(chat.workspace_directory);
		}

		if (const ChatFolder* folder = FindWorkspaceFolderById(app, chat.folder_id); folder != nullptr && workspace_root.empty())
		{
			workspace_root = ExpandTrimmedWorkspacePath(folder->directory);
		}

		if (workspace_root.empty())
		{
			workspace_root = uam::paths::CurrentPathOrEmpty();
		}

		return uam::paths::AbsolutePathNoThrow(workspace_root);
	}

	/// <summary>The folder a controller-local isolated chat was prepared from, or empty. Path arithmetic only, so a UI-thread
	/// caller can fence it; a UAM local snapshot leaves the source's SVN metadata behind, so SVN commands for the chat run here.</summary>
	inline std::filesystem::path LocalIsolationSourcePath(const ChatSession& chat)
	{
		if (!IsControllerLocalWorkspace(chat) || !HasGitWorktreeSource(chat)) return {};
		return uam::paths::AbsolutePathNoThrow(ExpandTrimmedWorkspacePath(chat.workspace_source_directory));
	}

	/// Where a worktree chat's attachments were staged before its worktree existed. The Git
	/// source directory is only a fallback: it is the repository top level, not the workspace.
	inline std::string PreIsolationWorkspaceDirectory(const uam::AppState& app, const ChatSession& chat)
	{
		if (!IsGitWorktreeIsolated(chat)) return {};
		std::string directory = uam::strings::Trim(chat.workspace_directory);
		if (const ChatFolder* folder = FindWorkspaceFolderById(app, chat.folder_id); directory.empty() && folder != nullptr)
			directory = uam::strings::Trim(folder->directory);
		if (directory.empty()) directory = uam::strings::Trim(chat.workspace_source_directory);
		return IsControllerLocalWorkspace(chat) ? Utf8PathString(ExpandTrimmedWorkspacePath(directory)) : directory;
	}

	inline std::filesystem::path ResolveControllerWorkspaceRootPath(
	    const uam::AppState& app, const ChatSession& chat)
	{
		return IsControllerLocalWorkspace(chat) ? ResolveWorkspaceRootPath(app, chat)
		                                        : std::filesystem::path{};
	}
} // namespace uam::paths
