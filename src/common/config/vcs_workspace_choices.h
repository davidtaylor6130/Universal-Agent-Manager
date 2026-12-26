#pragma once

#include "common/config/execution_host_config.h"
#include "common/config/svn_git_mirror_workspaces.h"
#include "common/models/app_models.h"
#include "common/paths/path_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Which system UAM follows where one folder has both Git and SVN files. Nothing is guessed: until the person chooses,
/// UAM follows neither. SVN through Git is the third answer and lives only in `svn_git_mirror_workspaces`.
namespace uam::vcs_choice
{
	inline constexpr std::size_t kMaxChoices = 256;
	inline constexpr std::string_view kGit = "git";
	inline constexpr std::string_view kSvn = "svn";
	inline constexpr std::string_view kSvnThroughGit = "svn-git";

	/// False, leaving `choices` unchanged, unless `value` is an array of at most 256 absolute folders, each on one
	/// computer and with `git` or `svn`. A folder named twice keeps its last choice.
	inline bool ParseChoices(const nlohmann::json& value, std::vector<VcsWorkspaceChoice>& choices)
	{
		if (!value.is_array() || value.size() > kMaxChoices) return false;
		const auto text = [](const nlohmann::json& item, const char* key)
		{
			const auto found = item.find(key);
			return found != item.end() && found->is_string() ? found->get<std::string>() : std::string();
		};
		const auto unsafe = [](const std::string& item) { return std::ranges::any_of(item, [](unsigned char ch) { return ch < 32 || ch == 127; }); };
		std::vector<VcsWorkspaceChoice> parsed;
		for (const auto& item : value)
		{
			if (!item.is_object()) return false;
			VcsWorkspaceChoice choice{text(item, "executionHostId"), text(item, "directory"), text(item, "vcsType")};
			if (choice.execution_host_id.empty()) choice.execution_host_id = execution_hosts::kLocalHostId;
			const std::string& directory = choice.directory;
			// An SSH host's folder follows that host's own path rules, so both spellings are accepted there.
			const bool absolute = choice.execution_host_id == execution_hosts::kLocalHostId ? paths::PathFromUtf8(directory).is_absolute()
			    : directory.starts_with('/') || directory.starts_with("\\\\") || (directory.size() > 2 && directory[1] == ':' && (directory[2] == '/' || directory[2] == '\\'));
			if (!absolute || directory.size() > svn_git_mirror::kMaxDirectoryBytes || unsafe(directory) || choice.execution_host_id.size() > 64 ||
			    unsafe(choice.execution_host_id) || (choice.vcs_type != kGit && choice.vcs_type != kSvn)) return false;
			std::erase_if(parsed, [&](const VcsWorkspaceChoice& other)
			    { return other.execution_host_id == choice.execution_host_id && other.directory == directory; });
			parsed.push_back(std::move(choice));
		}
		choices = std::move(parsed);
		return true;
	}

	inline nlohmann::json ToJson(const std::vector<VcsWorkspaceChoice>& choices)
	{
		nlohmann::json value = nlohmann::json::array();
		for (const VcsWorkspaceChoice& choice : choices)
			value.push_back({{"executionHostId", choice.execution_host_id}, {"directory", choice.directory}, {"vcsType", choice.vcs_type}});
		return value;
	}

	/// Whether two paths lead to one folder on this computer; a link and its target do.
	inline bool SameLocalFolder(const std::filesystem::path& left, const std::filesystem::path& right)
	{
		std::error_code error;
		return left.lexically_normal() == right.lexically_normal() || std::filesystem::equivalent(left, right, error);
	}

	/// Whether `folder` is `parent` or inside it once links are followed.
	inline bool IsInsideRealFolder(const std::filesystem::path& folder, const std::filesystem::path& parent)
	{
		std::error_code folder_error, parent_error;
		const std::filesystem::path relative = std::filesystem::canonical(folder, folder_error).lexically_relative(std::filesystem::canonical(parent, parent_error));
		return !folder_error && !parent_error && !relative.empty() && *relative.begin() != "..";
	}

	/// Removes older answers for a folder on this computer that was just answered again. `previous` is what was saved before,
	/// so an answer it lacks is the new one. An older one may name the folder by another path, such as a link, which the
	/// screens cannot see. Reads the disk only when there is a new answer.
	inline void DropReplacedAnswers(const AppSettings& previous, AppSettings& settings)
	{
		const std::vector<VcsWorkspaceChoice> choices = settings.vcs_workspace_choices;
		const std::vector<std::string> mirrored = settings.svn_git_mirror_workspaces;
		const auto older_choice = [&](const VcsWorkspaceChoice& choice)
		{ return choice.execution_host_id == execution_hosts::kLocalHostId && std::ranges::find(previous.vcs_workspace_choices, choice) != previous.vcs_workspace_choices.end(); };
		const auto older_mirror = [&](const std::string& directory)
		{ return std::ranges::find(previous.svn_git_mirror_workspaces, directory) != previous.svn_git_mirror_workspaces.end(); };
		for (const VcsWorkspaceChoice& choice : choices)
		{
			if (choice.execution_host_id != execution_hosts::kLocalHostId || older_choice(choice)) continue;
			const std::filesystem::path answered = paths::PathFromUtf8(choice.directory);
			std::erase_if(settings.vcs_workspace_choices, [&](const VcsWorkspaceChoice& other) { return older_choice(other) && SameLocalFolder(paths::PathFromUtf8(other.directory), answered); });
			std::erase_if(settings.svn_git_mirror_workspaces, [&](const std::string& other) { return older_mirror(other) && IsInsideRealFolder(paths::PathFromUtf8(other), answered); });
		}
		for (const std::string& directory : mirrored)
		{
			if (older_mirror(directory)) continue;
			std::erase_if(settings.svn_git_mirror_workspaces, [&](const std::string& other) { return older_mirror(other) && SameLocalFolder(paths::PathFromUtf8(other), paths::PathFromUtf8(directory)); });
			// A plain choice for the working copy around the folder would win over SVN through Git.
			std::erase_if(settings.vcs_workspace_choices, [&](const VcsWorkspaceChoice& other) { return older_choice(other) && IsInsideRealFolder(paths::PathFromUtf8(directory), paths::PathFromUtf8(other.directory)); });
		}
	}

	/// The Git and SVN files that both claim one folder. `directory` is the SVN working copy, the key of the saved choice.
	struct Conflict
	{
		std::filesystem::path directory;
		std::filesystem::path git_path;
		std::filesystem::path svn_path;
	};

	/// Empty for one system, and for a Git repository inside an SVN working copy: the nearer repository owns its files.
	/// An SVN working copy with a repository in its own folder or in any folder around it is a conflict.
	inline std::optional<Conflict> FindConflict(const std::filesystem::path& start)
	{
		const auto find = [](const std::filesystem::path& from) -> std::optional<Conflict>
		{
			const auto probe = [](const std::filesystem::path& directory)
			{
				paths::VcsMarkers found = paths::ProbeVcsMarkers(directory);
				// An empty .git folder is not a repository to Git either.
				std::error_code error;
				if (found.git && std::filesystem::is_empty(directory / ".git", error) && !error && paths::IsDirectoryNoThrow(directory / ".git")) found.git = false;
				return found;
			};
			const paths::NearestVcsRoot nearest = paths::FindNearestVcsRoot(from, paths::VcsRootKinds::GitOrSvn, probe);
			if (!nearest.svn) return std::nullopt;
			const paths::NearestVcsRoot git = paths::FindNearestVcsRoot(nearest.root, paths::VcsRootKinds::GitOnly, probe);
			if (!git.git) return std::nullopt;
			return Conflict{nearest.root, git.root / ".git", nearest.root / ".svn"};
		};
		if (const std::optional<Conflict> written = find(start)) return written;
		// A linked folder can hide a working copy from its written path, but the systems' own clients follow the link.
		std::error_code error;
		const std::filesystem::path physical = std::filesystem::canonical(start, error);
		return error || physical == start ? std::nullopt : find(physical);
	}

	enum class Follow { NoConflict, Undecided, Git, Svn, SvnThroughGit };

	inline std::string_view FollowId(const Follow follow)
	{
		return follow == Follow::Git ? kGit : follow == Follow::Svn ? kSvn : follow == Follow::SvnThroughGit ? kSvnThroughGit : std::string_view{};
	}

	inline bool FollowsSvn(const Follow follow) { return follow == Follow::Svn || follow == Follow::SvnThroughGit; }

	/// The saved choice for a folder on one computer; `same` compares a saved folder with the working copy's. Two rows can name
	/// one folder by different paths, and the later row is the newer choice.
	template <typename Same>
	inline Follow SavedChoice(const std::vector<VcsWorkspaceChoice>& choices, std::string_view host_id, const Same& same)
	{
		const auto found = std::find_if(choices.rbegin(), choices.rend(), [&](const VcsWorkspaceChoice& choice)
		    { return choice.execution_host_id == host_id && same(choice.directory); });
		return found == choices.rend() ? Follow::Undecided : found->vcs_type == kGit ? Follow::Git : Follow::Svn;
	}

	struct Decision
	{
		Follow follow = Follow::NoConflict;
		std::optional<Conflict> conflict;
	};

	/// Decides for a folder on this computer. With one system switched off in Settings the other is followed, so there is
	/// nothing to ask. A saved choice wins over SVN through Git, so choosing plain SVN ends the connection.
	inline Decision Decide(const AppSettings& settings, const std::filesystem::path& source)
	{
		Decision decision{Follow::NoConflict, FindConflict(source)};
		if (!decision.conflict) return decision;
		if (!settings.git_enabled || !settings.svn_enabled)
		{
			decision.follow = settings.git_enabled ? Follow::Git : Follow::Svn;
			return decision;
		}
		const std::filesystem::path& directory = decision.conflict->directory;
		decision.follow = SavedChoice(settings.vcs_workspace_choices, execution_hosts::kLocalHostId, [&](const std::string& saved)
		{ return SameLocalFolder(paths::PathFromUtf8(saved), directory); });
		// The working copy itself counts too: a workspace opened through a link has a different path, on either side.
		if (decision.follow == Follow::Undecided && (svn_git_mirror::UsesMirror(settings.svn_git_mirror_workspaces, source) ||
		    svn_git_mirror::UsesMirror(settings.svn_git_mirror_workspaces, directory) ||
		    std::ranges::any_of(settings.svn_git_mirror_workspaces, [&](const std::string& saved) { return IsInsideRealFolder(source, paths::PathFromUtf8(saved)); })))
			decision.follow = Follow::SvnThroughGit;
		return decision;
	}

	/// True when a new isolated chat from `source` works through UAM's Git mirror of the SVN working copy.
	inline bool UsesSvnThroughGit(const AppSettings& settings, const std::filesystem::path& source)
	{
		const Follow follow = Decide(settings, source).follow;
		return follow == Follow::SvnThroughGit || (follow == Follow::NoConflict && svn_git_mirror::UsesMirror(settings.svn_git_mirror_workspaces, source));
	}

	/// The one description of an unanswered conflict: the files, and that UAM follows neither system.
	inline std::string UndecidedMessage(const std::string& git_path, const std::string& svn_path)
	{
		return "This workspace has both Git (" + git_path + ") and SVN (" + svn_path + ") files, and UAM does not know which to follow.";
	}

	inline std::string UndecidedMessage(const Conflict& conflict)
	{
		return UndecidedMessage(paths::Utf8PathString(conflict.git_path), paths::Utf8PathString(conflict.svn_path));
	}

	/// UndecidedMessage for an action that was refused, with what to do next.
	inline std::string UndecidedRefusal(const std::string& message)
	{
		return message + " Choose Git, SVN or SVN through Git in UAM on the computer, then try again.";
	}
}
