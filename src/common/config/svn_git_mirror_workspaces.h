#pragma once

#include "common/paths/path_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

/// The workspaces that use SVN through Git (#521): absolute local directories, one per SVN workspace the person turned
/// the mode on for in Settings. A chat whose source folder is one of them, or inside one, works in a mirror worktree.
namespace uam::svn_git_mirror
{
	inline constexpr std::size_t kMaxWorkspaces = 64;
	inline constexpr std::size_t kMaxDirectoryBytes = 4096;

	/// False, leaving `workspaces` unchanged, unless `value` is an array of at most 64 distinct absolute directories.
	inline bool ParseWorkspaces(const nlohmann::json& value, std::vector<std::string>& workspaces)
	{
		if (!value.is_array() || value.size() > kMaxWorkspaces) return false;
		std::vector<std::string> parsed;
		for (const auto& item : value)
		{
			if (!item.is_string()) return false;
			const std::string directory = item.get<std::string>();
			if (directory.empty() || directory.size() > kMaxDirectoryBytes ||
			    std::ranges::any_of(directory, [](unsigned char ch) { return ch < 32 || ch == 127; }) ||
			    !uam::paths::PathFromUtf8(directory).is_absolute()) return false;
			if (std::ranges::find(parsed, directory) == parsed.end()) parsed.push_back(directory);
		}
		workspaces = std::move(parsed);
		return true;
	}

	inline nlohmann::json ToJson(const std::vector<std::string>& workspaces) { return nlohmann::json(workspaces); }

	/// True when `source` is one of the workspaces or inside one, compared lexically.
	inline bool UsesMirror(const std::vector<std::string>& workspaces, const std::filesystem::path& source)
	{
		const std::filesystem::path normal = source.lexically_normal();
		return std::ranges::any_of(workspaces, [&](const std::string& directory)
		{
			const std::filesystem::path root = uam::paths::PathFromUtf8(directory).lexically_normal();
			const std::filesystem::path relative = normal.lexically_relative(root);
			return !relative.empty() && *relative.begin() != "..";
		});
	}
}
