#pragma once

#include "common/paths/path_utils.h"
#include "common/utils/env_utils.h"

#include <filesystem>
#include <optional>
#include <string>

/// The Claude folder this process and the local Claude CLI use, or none when the home folder is unknown.
inline std::optional<std::filesystem::path> LocalClaudeFolder()
{
	if (const std::optional<std::filesystem::path> configured = uam::env::GetTrimmedPath("CLAUDE_CONFIG_DIR")) return configured;
	const std::optional<std::filesystem::path> home = uam::env::GetUserHomePath();
	return home ? std::optional(*home / ".claude") : std::nullopt;
}

/// Ties a session UAM named to the folder that would hold its transcript, so a later start with another folder proves nothing.
inline std::string ClaudeNamedSessionKey(const std::string& session_id)
{
	const std::optional<std::filesystem::path> folder = LocalClaudeFolder();
	return folder ? session_id + " " + uam::paths::Utf8PathString(*folder) : std::string{};
}
