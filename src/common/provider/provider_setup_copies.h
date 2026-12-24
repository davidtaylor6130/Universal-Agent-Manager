#pragma once

#include "common/paths/path_utils.h"
#include "common/provider/provider_setup.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/string_utils.h"

#include <array>
#include <chrono>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <stop_token>
#include <thread>

/// <summary>Upkeep of the copies UAM writes for launches: a deleted memory leaves every setup copy at once, and Automatic cleanup removes copies no launch has used for its chosen age.</summary>
namespace uam::provider_setup_copies
{
	inline constexpr std::string_view kRemovalPrefix = ".removing-";

	/// <summary>Launches hold this shared while they read memories and install or apply a copy; upkeep takes it alone, so it never sees or removes a half-prepared copy.</summary>
	inline std::shared_mutex& Mutex()
	{
		static std::shared_mutex mutex;
		return mutex;
	}

	/// <summary>A link above the data folder is the user's own path; links below it stay refused.</summary>
	inline std::filesystem::path ResolvedDataRoot(const std::filesystem::path& data_root)
	{
		std::filesystem::path resolved_data_root = data_root;
		if (!provider_setup::NoSymlinks(data_root))
		{
			std::error_code error;
			const std::filesystem::path resolved = std::filesystem::weakly_canonical(data_root, error);
			if (!error) resolved_data_root = resolved;
		}
		return resolved_data_root;
	}

	/// <summary>The folder holding every setup copy.</summary>
	inline std::filesystem::path Root(const std::filesystem::path& data_root)
	{
		return ResolvedDataRoot(data_root) / "runtime" / "provider-setup";
	}

	inline bool IsCopyName(std::string_view name)
	{
		return name.size() == 16 && name.find_first_not_of("0123456789abcdef") == std::string_view::npos;
	}

	/// <summary>Folders directly inside the copies folder that UAM names itself; a link is never followed.</summary>
	inline std::vector<std::filesystem::path> OwnedFolders(const std::filesystem::path& root)
	{
		std::vector<std::filesystem::path> folders;
		if (!provider_setup::NoSymlinks(root)) return folders;
		std::error_code error;
		for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error))
		{
			const std::string name = paths::ValidUtf8PathString(it->path().filename()).value_or("");
			std::error_code type_error;
			if ((IsCopyName(name) || name.starts_with(kRemovalPrefix)) && !paths::IsLinkOrReparsePointNoThrow(it->path()) &&
			    std::filesystem::is_directory(it->symlink_status(type_error)))
				folders.push_back(it->path());
		}
		return folders;
	}

	/// <summary>Removes one deleted memory and its index line from every copy, including copies in use. Call after the memory's own file is gone.</summary>
	/// <param name="scope">"global" or "workspace", as copies store it.</param>
	/// <param name="workspace_memory_root">The deleted workspace memory's root, so another workspace's memory with the same name stays.</param>
	/// <param name="relative">The memory's portable path below its root.</param>
	inline bool RemoveMemory(const std::filesystem::path& data_root, const std::string& scope,
	    const std::filesystem::path& workspace_memory_root, const std::string& relative)
	{
		static std::mutex serial;
		const std::lock_guard<std::mutex> lock(serial);
		// A launch that read the memory before it was deleted finishes installing its copy first.
		// Never queue for the lock: a waiting writer would also hold up new launches, some of which start on the window thread.
		while (!Mutex().try_lock()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
		Mutex().unlock();
		const std::string name = "memory/" + scope + "/" + relative;
		if (!provider_setup::SafeRelativePath(name)) return false;
		const std::string line_end = ": " + scope + "/" + relative;
		bool complete = true;
		for (const std::filesystem::path& copy : OwnedFolders(Root(data_root)))
		{
			const std::filesystem::path file = copy / paths::PathFromUtf8(name);
			const std::filesystem::path index = copy / "memory" / "index.md";
			std::string error, listed;
			const bool has_index = paths::PathExistsNoThrow(index) && provider_setup::ReadFile(index, listed, error, copy);
			std::string kept;
			for (std::size_t at = 0; at < listed.size();)
			{
				const std::size_t end = std::min(listed.find('\n', at), listed.size());
				const std::string_view line = std::string_view(listed).substr(at, end - at);
				if (!line.starts_with("- ") || !line.ends_with(line_end)) kept.append(listed, at, end - at + 1);
				at = end + 1;
			}
			const bool has_file = provider_setup::NoSymlinks(file, copy) && paths::PathExistsNoThrow(file);
			if (!has_file && (!has_index || kept == listed)) continue;
			if (scope == "workspace")
			{
				// Copies made before UAM recorded the workspace match by name alone: losing an old copy's detail is safer than keeping a deleted memory.
				std::string owner;
				const nlohmann::json manifest = provider_setup::ReadFile(copy / "owner.json", owner, error, copy) ? nlohmann::json::parse(owner, nullptr, false) : nlohmann::json();
				if (manifest.is_object() && manifest.contains("memoryWorkspace") && manifest["memoryWorkspace"].is_string())
				{
					std::error_code compare_error;
					const std::filesystem::path recorded = paths::PathFromUtf8(manifest["memoryWorkspace"].get<std::string>());
					if (paths::NormalizeExistingPath(recorded) != paths::NormalizeExistingPath(workspace_memory_root) &&
					    !std::filesystem::equivalent(recorded, workspace_memory_root, compare_error)) continue;
				}
			}
			std::error_code remove_error;
			if (has_file && !std::filesystem::remove(file, remove_error) && remove_error) complete = false;
			if (has_index && kept != listed && !provider_setup::WriteRuntimeFile(index, kept, error, true, copy)) complete = false;
		}
		if (!complete) diagnostics::Write("[Memory] A deleted memory could not be removed from an installed setup copy.");
		return complete;
	}

	/// <summary>When a launch last used the copy. Every launch refreshes this time, also when it reuses the copy unchanged.</summary>
	inline std::filesystem::file_time_type LastUsed(const std::filesystem::path& copy, std::error_code& error)
	{
		const std::filesystem::file_time_type used = std::filesystem::last_write_time(copy / "owner.json", error);
		if (!error) return used;
		error.clear();
		return std::filesystem::last_write_time(copy, error);
	}

	/// <summary>Records that a launch is about to use this copy. A missing copy is made afresh by the caller.</summary>
	inline void MarkUsed(const std::filesystem::path& copy)
	{
		const std::shared_lock<std::shared_mutex> lock(Mutex());
		if (paths::IsLinkOrReparsePointNoThrow(copy) || !paths::IsDirectoryNoThrow(copy)) return;
		const std::filesystem::path owner = copy / "owner.json";
		std::error_code ignored;
		std::filesystem::last_write_time(paths::PathExistsNoThrow(owner) ? owner : copy, std::filesystem::file_time_type::clock::now(), ignored);
	}

	/// <summary>Removes setup, custom agent and attached skill copies that no running provider uses and no launch has used for the given age. Every launch writes the copy it needs again.</summary>
	/// <param name="in_use">Folder names of the copies held by running chats and CLI Views.</param>
	inline std::size_t RemoveUnused(const std::filesystem::path& data_root, const std::set<std::string>& in_use, std::chrono::hours unused_age,
	    std::stop_token stop = {}, std::filesystem::file_time_type now = std::filesystem::file_time_type::clock::now())
	{
		std::size_t removed = 0;
		const auto unused = [&](const std::filesystem::path& copy)
		{
			std::error_code error;
			const std::filesystem::file_time_type used = LastUsed(copy, error);
			return !error && used < now && now - used >= unused_age;
		};
		const std::filesystem::path resolved = ResolvedDataRoot(data_root);
		std::vector<std::filesystem::path> folders;
		for (const std::filesystem::path& root : std::array{resolved / "runtime" / "provider-setup", resolved / "runtime" / "agent-adapters", resolved / "attached-skills"})
			for (std::filesystem::path& folder : OwnedFolders(root)) folders.push_back(std::move(folder));
		for (const std::filesystem::path& folder : folders)
		{
			if (stop.stop_requested()) break;
			std::filesystem::path target = folder;
			const std::string name = paths::Utf8PathString(folder.filename());
			if (IsCopyName(name))
			{
				if (in_use.contains(name) || !unused(folder)) continue;
				target = folder.parent_path() / (std::string(kRemovalPrefix) + name);
				// The name is freed in one step, so a launch either refreshed the copy first or installs a new one.
				// While a launch is being prepared the copy waits for the next run.
				const std::unique_lock<std::shared_mutex> lock(Mutex(), std::try_to_lock);
				if (!lock.owns_lock() || !unused(folder) || paths::PathExistsNoThrow(target) || !paths::RenameNoThrow(folder, target)) continue;
			}
			if (paths::RemoveTreeWithoutFollowingLinksNoThrow(target)) ++removed;
		}
		if (removed > 0) diagnostics::Write("[central-config] Removed " + std::to_string(removed) + " unused setup cop" + (removed == 1 ? "y." : "ies."));
		return removed;
	}
}
