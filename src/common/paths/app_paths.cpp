#include "common/paths/app_paths.h"
#include "common/provider/gemini_history_paths.h"

#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"
#include "common/utils/env_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/string_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	namespace fs = std::filesystem;

	std::string ToComparableComponent(std::string_view value)
	{
#if defined(_WIN32) || defined(__APPLE__) || defined(__MACH__)
		return uam::strings::ToLowerAscii(value);
#else
		return std::string(value);
#endif
	}

	fs::path NormalizePathForCompare(const fs::path& path)
	{
		const fs::path expanded = PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(uam::paths::PortablePathString(path));
		return PlatformServicesFactory::Instance().path_service.CanProbeDirectoryWithoutPrompt(expanded)
		           ? uam::paths::NormalizeExistingPath(expanded)
		           : uam::paths::AbsolutePathNoThrow(expanded).lexically_normal();
	}

	bool PathComponentEquals(const fs::path& lhs, const fs::path& rhs)
	{
		return ToComparableComponent(uam::paths::PortablePathString(lhs)) == ToComparableComponent(uam::paths::PortablePathString(rhs));
	}

	bool PathsEquivalent(const fs::path& lhs, const fs::path& rhs)
	{
		if (lhs.has_root_path() != rhs.has_root_path())
		{
			return false;
		}

		auto lhs_it = lhs.begin();
		auto rhs_it = rhs.begin();
		for (; lhs_it != lhs.end() && rhs_it != rhs.end(); ++lhs_it, ++rhs_it)
		{
			if (!PathComponentEquals(*lhs_it, *rhs_it))
			{
				return false;
			}
		}
		return lhs_it == lhs.end() && rhs_it == rhs.end();
	}

	bool PathHasPrefix(const fs::path& path, const fs::path& prefix)
	{
		auto path_it = path.begin();
		auto prefix_it = prefix.begin();

		for (; prefix_it != prefix.end(); ++prefix_it)
		{
			if (path_it == path.end())
			{
				return false;
			}

			if (!PathComponentEquals(*path_it, *prefix_it))
			{
				return false;
			}

			++path_it;
		}

		return true;
	}

	fs::path WithoutTrailingSeparators(fs::path path)
	{
		while (path.has_relative_path() && path.filename().empty())
		{
			path = path.parent_path();
		}
		return path;
	}

	std::optional<fs::path> SubpathBelow(const fs::path& path, const fs::path& root)
	{
		if (path.empty() || root.empty() || path.has_root_path() != root.has_root_path() || !PathHasPrefix(path, root))
		{
			return std::nullopt;
		}
		auto path_it = path.begin();
		for (auto root_it = root.begin(); root_it != root.end(); ++root_it)
		{
			++path_it;
		}
		fs::path relative;
		for (; path_it != path.end(); ++path_it)
		{
			if (!path_it->empty())
			{
				relative /= *path_it;
			}
		}
		return relative;
	}

	fs::path LexicalPathForCompare(const fs::path& path)
	{
		const fs::path expanded = PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(uam::paths::PortablePathString(path));
		return WithoutTrailingSeparators(uam::paths::AbsolutePathNoThrow(expanded).lexically_normal());
	}

	std::size_t SharedPathDepth(const fs::path& lhs, const fs::path& rhs)
	{
		auto lhs_it = lhs.begin();
		auto rhs_it = rhs.begin();
		std::size_t depth = 0;

		while (lhs_it != lhs.end() && rhs_it != rhs.end() && PathComponentEquals(*lhs_it, *rhs_it))
		{
			++depth;
			++lhs_it;
			++rhs_it;
		}

		return depth;
	}

	using ProjectMapping = std::pair<fs::path, std::string>;
	using ProjectMappings = std::vector<ProjectMapping>;
	constexpr std::size_t kExactPathMatchDepth = std::numeric_limits<std::size_t>::max();

	void AppendProjectMappingsFromJson(const nlohmann::json& value, ProjectMappings& mappings)
	{
		if (value.is_array())
		{
			for (const nlohmann::json& item : value)
			{
				AppendProjectMappingsFromJson(item, mappings);
			}
			return;
		}

		if (!value.is_object())
		{
			return;
		}

		for (auto it = value.begin(); it != value.end(); ++it)
		{
			const std::string key = it.key();
			const std::optional<std::string> mapped_tmp_name = key == "projects" ? std::nullopt : uam::nlohmann_json::TrimmedStringScalarValue(it.value());
			if (!key.empty() && mapped_tmp_name)
			{
				mappings.emplace_back(fs::path(key), *mapped_tmp_name);
				continue;
			}

			AppendProjectMappingsFromJson(it.value(), mappings);
		}
	}

	ProjectMappings ReadProjectMappings(const fs::path& gemini_home)
	{
		ProjectMappings mappings;
		const fs::path projects_file = gemini_home / "projects.json";

		if (!uam::paths::PathExistsNoThrow(projects_file))
		{
			return mappings;
		}

		const std::string text = uam::io::ReadTextFile(projects_file);

		if (text.empty())
		{
			return mappings;
		}

		const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
		if (root.is_discarded())
		{
			return mappings;
		}

		AppendProjectMappingsFromJson(root, mappings);
		return mappings;
	}

} // namespace

std::filesystem::path AppPaths::SettingsFilePath(const std::filesystem::path& data_root)
{
	return data_root / "settings.txt";
}

std::filesystem::path AppPaths::ChatsRootPath(const std::filesystem::path& data_root)
{
	return data_root / "chats";
}

std::filesystem::path AppPaths::ChatPath(const std::filesystem::path& data_root, std::string_view chat_id)
{
	return ChatsRootPath(data_root) / std::string(chat_id);
}

std::filesystem::path AppPaths::DefaultDataRootPath()
{
#if defined(_WIN32)

	if (const std::optional<std::filesystem::path> local_app_data = uam::env::GetTrimmedPath("LOCALAPPDATA"))
	{
		return *local_app_data / "Universal Agent Manager";
	}

	if (const std::optional<std::filesystem::path> app_data = uam::env::GetTrimmedPath("APPDATA"))
	{
		return *app_data / "Universal Agent Manager";
	}

	if (const std::optional<std::filesystem::path> home = uam::env::GetUserHomePath())
	{
		return *home / "AppData" / "Local" / "Universal Agent Manager";
	}

#endif

	if (const std::optional<std::filesystem::path> home = uam::env::GetUserHomePath())
	{
#if defined(__APPLE__)
		return *home / "Library" / "Application Support" / "Universal Agent Manager";
#else
		return *home / ".universal_agent_manager";
#endif
	}

	if (const std::optional<std::filesystem::path> temp = uam::paths::TempDirectoryPathNoThrow())
	{
		return *temp / "universal_agent_manager_data";
	}

	return std::filesystem::path("data");
}

std::filesystem::path AppPaths::GeminiHomePath()
{
	return uam::gemini::HistoryHomePath();
}

namespace
{
	/// <summary>Visits every recorded Gemini project as its store and workspace, until visit returns true.</summary>
	template <typename Visit>
	void VisitGeminiProjects(const Visit& visit)
	{
		const fs::path gemini_home = AppPaths::GeminiHomePath();
		const fs::path tmp_root = gemini_home / "tmp";
		if (!uam::paths::IsDirectoryNoThrow(tmp_root)) return;

		std::error_code ec;
		for (fs::directory_iterator it(tmp_root, ec), end; !ec && it != end; it.increment(ec))
		{
			if (!uam::paths::IsDirectoryEntryNoThrow(*it)) continue;
			const fs::path project_root_file = it->path() / ".project_root";
			if (!uam::paths::PathExistsNoThrow(project_root_file)) continue;
			const std::string recorded = uam::strings::Trim(uam::io::ReadTextFile(project_root_file));
			if (!recorded.empty() && visit(it->path(), fs::path(recorded))) return;
		}
		for (const ProjectMapping& entry : ReadProjectMappings(gemini_home))
			if (const fs::path store = tmp_root / entry.second; uam::paths::IsDirectoryNoThrow(store) && visit(store, entry.first)) return;
	}

	/// <summary>Keeps the store of the workspace itself, or else of its closest parent or subfolder.</summary>
	struct ClosestGeminiProject
	{
		fs::path project;
		std::optional<fs::path> store;
		std::size_t depth = 0;

		/// <summary>True once the workspace itself is found, so nothing closer can follow.</summary>
		bool Consider(const fs::path& candidate, const fs::path& recorded)
		{
			if (PathsEquivalent(recorded, project))
			{
				store = candidate;
				return true;
			}
			if (!PathHasPrefix(recorded, project) && !PathHasPrefix(project, recorded)) return false;
			if (const std::size_t shared = SharedPathDepth(recorded, project); shared > depth)
			{
				depth = shared;
				store = candidate;
			}
			return false;
		}
	};
} // namespace

std::optional<std::filesystem::path> AppPaths::ResolveGeminiProjectTmpDir(const std::filesystem::path& project_root)
{
	ClosestGeminiProject closest{NormalizePathForCompare(project_root)};
	VisitGeminiProjects([&closest](const fs::path& store, const fs::path& recorded) { return closest.Consider(store, NormalizePathForCompare(recorded)); });
	return closest.store;
}

std::vector<AppPaths::GeminiProject> AppPaths::ReadGeminiProjects()
{
	std::vector<GeminiProject> projects;
	VisitGeminiProjects([&projects](const fs::path& store, const fs::path& recorded)
	{
		projects.push_back({store, NormalizePathForCompare(recorded)});
		return false;
	});
	return projects;
}

std::optional<std::filesystem::path> AppPaths::ResolveGeminiProjectTmpDir(const std::filesystem::path& project_root, const std::vector<GeminiProject>& projects)
{
	ClosestGeminiProject closest{NormalizePathForCompare(project_root)};
	for (const GeminiProject& project : projects)
		if (closest.Consider(project.store, project.normalized_root)) break;
	return closest.store;
}

std::filesystem::path AppPaths::UamChatsRootPath(const std::filesystem::path& data_root)
{
	return ChatsRootPath(data_root);
}

std::filesystem::path AppPaths::UamChatFilePath(const std::filesystem::path& data_root, std::string_view chat_id)
{
	std::string filename(chat_id);
	filename += ".json";
	return UamChatsRootPath(data_root) / filename;
}

std::filesystem::path AppPaths::UamChatSummariesRootPath(const std::filesystem::path& data_root)
{
	return data_root / "chat-summaries";
}

std::filesystem::path AppPaths::UamChatSummaryFilePath(const std::filesystem::path& data_root, std::string_view chat_id)
{
	std::string filename(chat_id);
	filename += ".json";
	return UamChatSummariesRootPath(data_root) / filename;
}

bool FolderDirectoryMatches(const std::filesystem::path& lhs, const std::filesystem::path& rhs)
{
	return PathsEquivalent(NormalizePathForCompare(lhs), NormalizePathForCompare(rhs));
}

std::filesystem::path FolderDirectoryCompareKey(const std::filesystem::path& directory)
{
	return NormalizePathForCompare(directory);
}

bool FolderDirectoryKeysMatch(const std::filesystem::path& lhs_key, const std::filesystem::path& rhs_key)
{
	return PathsEquivalent(lhs_key, rhs_key);
}

std::optional<std::filesystem::path> FolderDirectoryRelativeSubpath(const std::filesystem::path& path, const std::filesystem::path& root)
{
	if (path.empty() || root.empty())
	{
		return std::nullopt;
	}
	if (std::optional<fs::path> relative = SubpathBelow(LexicalPathForCompare(path), LexicalPathForCompare(root)))
	{
		return relative;
	}
	return SubpathBelow(WithoutTrailingSeparators(NormalizePathForCompare(path)), WithoutTrailingSeparators(NormalizePathForCompare(root)));
}
