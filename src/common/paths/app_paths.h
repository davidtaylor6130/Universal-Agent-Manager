#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// <summary>
/// Resolves canonical file-system paths used by the application.
/// </summary>
class AppPaths
{
  public:
	/// <summary>Returns the settings file path for a data root.</summary>
	static std::filesystem::path SettingsFilePath(const std::filesystem::path& data_root);
	/// <summary>Returns the chat root directory for a data root.</summary>
	static std::filesystem::path ChatsRootPath(const std::filesystem::path& data_root);
	/// <summary>Returns the on-disk folder path for a specific chat id.</summary>
	static std::filesystem::path ChatPath(const std::filesystem::path& data_root, std::string_view chat_id);
	/// <summary>Returns the preferred default data root path for this platform.</summary>
	static std::filesystem::path DefaultDataRootPath();
	/// <summary>Returns the user's Gemini home directory.</summary>
	static std::filesystem::path GeminiHomePath();
	/// <summary>Resolves Gemini's per-project temp directory for a workspace, when available.</summary>
	static std::optional<std::filesystem::path> ResolveGeminiProjectTmpDir(const std::filesystem::path& project_root);
	struct GeminiProject
	{
		std::filesystem::path store;
		std::filesystem::path normalized_root;
	};
	/// <summary>Reads every recorded project once, for work that resolves many workspaces: a home can hold thousands.</summary>
	static std::vector<GeminiProject> ReadGeminiProjects();
	static std::optional<std::filesystem::path> ResolveGeminiProjectTmpDir(const std::filesystem::path& project_root, const std::vector<GeminiProject>& projects);
	/// <summary>Returns the UAM chat files root directory (separate from native history).</summary>
	static std::filesystem::path UamChatsRootPath(const std::filesystem::path& data_root);
	/// <summary>Returns the UAM chat JSON file path for a specific chat id.</summary>
	static std::filesystem::path UamChatFilePath(const std::filesystem::path& data_root, std::string_view chat_id);
	/// <summary>Returns the lightweight chat-summary cache directory.</summary>
	static std::filesystem::path UamChatSummariesRootPath(const std::filesystem::path& data_root);
	/// <summary>Returns the lightweight summary cache path for a specific chat id.</summary>
	static std::filesystem::path UamChatSummaryFilePath(const std::filesystem::path& data_root, std::string_view chat_id);
};

bool FolderDirectoryMatches(const std::filesystem::path& lhs, const std::filesystem::path& rhs);
/// <summary>Resolved comparison form; FolderDirectoryMatches(a, b) equals FolderDirectoryKeysMatch(FolderDirectoryCompareKey(a), FolderDirectoryCompareKey(b)).</summary>
std::filesystem::path FolderDirectoryCompareKey(const std::filesystem::path& directory);
bool FolderDirectoryKeysMatch(const std::filesystem::path& lhs_key, const std::filesystem::path& rhs_key);
/// <summary>Returns the subpath of `path` below the directory `root` (empty when they name the same directory), or nothing when `path` is outside `root`.
/// Compares spelled paths first, keeping the recorded subpath spelling, then their resolved forms.</summary>
std::optional<std::filesystem::path> FolderDirectoryRelativeSubpath(const std::filesystem::path& path, const std::filesystem::path& root);
