#pragma once

#include "common/models/app_models.h"

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace uam::computer_use
{
	inline constexpr const char* kMcpServerName = "uam-computer";
	inline constexpr const char* kMcpServerFlag = "--uam-computer-use-mcp";
	inline constexpr const char* kBackendAuto = "auto";
	inline constexpr const char* kBackendProvider = "provider";
	inline constexpr const char* kBackendUam = "uam";
	/// Limit for control.json, which UAM and the companion both read and write; it lists every app the user answered for.
	inline constexpr std::size_t kMaxControlBytes = 64 * 1024;
	/// The companion's open question about one app, beside control.json. UAM shows it as the chat's approval card.
	inline constexpr const char* kApplicationRequestFile = "approval.json";
	/// Lists of application identities in control.json, written by UAM when the user answers that card.
	inline constexpr const char* kApprovedApplicationsField = "approvedApplications";
	inline constexpr const char* kDeniedApplicationsField = "deniedApplications";
	/// Why the companion itself stopped, beside the "stopped" state in control.json. Absent when UAM or the user stopped it.
	inline constexpr const char* kStopReasonField = "reason";
	/// How often UAM paused the current grant, in control.json.
	inline constexpr const char* kPauseCountField = "pauseCount";

	std::string BackendPreference(std::string_view value);
	bool ProviderBackendAvailable(std::string_view provider_id);
	bool AvailableForChat(const ChatSession& chat);
	/// <summary>Launch-time attachment: also never on Plan, read-only or goal-review launches, which are mapped to Plan.</summary>
	bool AttachableForLaunch(const ChatSession& chat);
	std::string EffectiveBackend(const ChatSession& chat);
	bool UsesUamBackend(const ChatSession& chat);
	bool IsPortableMcpChatId(std::string_view value);

	std::vector<std::string> McpServerArguments(const ChatSession& chat);
	std::string ResolveMcpExecutablePath(const std::filesystem::path& executable);
	std::string McpExecutablePath();
	nlohmann::json AcpMcpServers(const ChatSession& chat);
	std::string ClaudeMcpConfig(const ChatSession& chat);
	void AppendCodexMcpLaunchArguments(std::vector<std::string>& argv, const ChatSession& chat);
	void AppendClaudeMcpLaunchArguments(std::vector<std::string>& argv, const ChatSession& chat);
	void AppendGeminiMcpLaunchArguments(std::vector<std::string>& argv, const ChatSession& chat);
} // namespace uam::computer_use
