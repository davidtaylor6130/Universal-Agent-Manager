#pragma once

#include "common/models/app_models.h"
#include "common/platform/platform_services.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

/// <summary>Process helpers shared by the Git worktree and VCS commit services. Each text helper's name says which
/// streams it returns: Git and SVN put their failure detail on stderr, so error messages use the OutputAndError forms.</summary>
namespace uam::vcs_command
{
	inline constexpr int kVcsCommandTimeoutMs = 120000;
	/// <summary>A merge, its abort or its commit rewrites the working tree and can run long on a large repository; a stop still ends it.</summary>
	inline constexpr int kVcsMergeTimeoutMs = 15 * 60 * 1000;

	/// <summary>`output` is standard output alone; a warning on standard error is in `diagnostic_tail` and never parsed.</summary>
	inline ProcessExecutionResult RunCommand(const std::string& command, int timeout_ms = kVcsCommandTimeoutMs, std::stop_token stop_token = {})
	{
		return PlatformServicesFactory::Instance().process_service.ExecuteCommandForParsing(command, timeout_ms, stop_token);
	}

	inline bool CommandSucceeded(const ProcessExecutionResult& result)
	{
		return result.ok && !result.timed_out && !result.canceled && result.exit_code == 0;
	}

	/// <summary>Trimmed stdout, then trimmed stderr on its own line. A local command's stderr is in `diagnostic_tail` and a remote
	/// one's in `error`, which also says why a local command could not run.</summary>
	inline std::string CommandOutputAndError(const ProcessExecutionResult& result)
	{
		return strings::JoinNonEmpty(std::array{strings::Trim(result.output), strings::Trim(result.diagnostic_tail), strings::Trim(result.error)}, "\n");
	}

	/// <summary>CommandOutputAndError, or the fallback when both streams are empty.</summary>
	inline std::string CommandOutputAndErrorOr(const ProcessExecutionResult& result, const std::string& fallback)
	{
		return strings::NonEmptyOrFallback(CommandOutputAndError(result), fallback);
	}

	/// <summary>Trimmed stdout only, or the fallback when it is empty; stderr is dropped.</summary>
	inline std::string CommandStdoutOr(const ProcessExecutionResult& result, const std::string& fallback)
	{
		return strings::NonEmptyOrFallback(strings::Trim(result.output), fallback);
	}

	/// <summary>A full SHA-1 or SHA-256 Git object id.</summary>
	inline bool IsGitObjectId(std::string_view value)
	{
		return (value.size() == 40 || value.size() == 64) && std::ranges::all_of(value, [](unsigned char ch) { return std::isxdigit(ch) != 0; });
	}

	/// <summary>The paths of a Git command run with `-z`.</summary>
	inline std::vector<std::string> GitPathList(std::string_view output)
	{
		std::vector<std::string> paths;
		while (!output.empty())
		{
			const std::size_t end = output.find('\0');
			const std::string_view path = output.substr(0, end);
			if (!path.empty()) paths.emplace_back(path);
			if (end == std::string_view::npos) break;
			output.remove_prefix(end + 1);
		}
		return paths;
	}

	/// <summary>One path of `git diff --raw --no-renames -z`. A side without the path has mode 000000 and an all-zero id.</summary>
	struct GitRawChange
	{
		static constexpr std::string_view kSubmoduleMode = "160000";
		std::string old_mode;
		std::string new_mode;
		std::string old_id;
		std::string new_id;
		char status = 0;
		std::string path;

		bool Submodule() const { return old_mode == kSubmoduleMode || new_mode == kSubmoduleMode; }
	};

	inline std::vector<GitRawChange> ParseGitRawDiff(std::string_view output)
	{
		std::vector<GitRawChange> changes;
		const std::vector<std::string> fields = GitPathList(output);
		for (std::size_t index = 0; index + 1 < fields.size(); index += 2)
		{
			// `:<old mode> <new mode> <old id> <new id> <status>`
			std::istringstream header(fields[index].substr(fields[index].rfind(':') + 1));
			GitRawChange change;
			header >> change.old_mode >> change.new_mode >> change.old_id >> change.new_id >> change.status;
			change.path = fields[index + 1];
			changes.push_back(std::move(change));
		}
		return changes;
	}

	/// <summary>`names` for a sentence, naming at most ten.</summary>
	inline std::string NameSome(const std::vector<std::string>& names)
	{
		constexpr std::size_t kNamed = 10;
		std::string text;
		for (std::size_t index = 0; index < std::min(names.size(), kNamed); ++index) text += (index == 0 ? "" : ", ") + names[index];
		if (names.size() > kNamed) text += " and " + std::to_string(names.size() - kNamed) + " more";
		return text;
	}
}
