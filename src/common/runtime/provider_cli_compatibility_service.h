#pragma once

#include <string>
#include <string_view>
#include <vector>
#include <tuple>

namespace uam
{
	struct AppState;
}

struct ExecutionHost;
/// <summary>Applies the host's opt-in elevation policy only to remote npm updates.</summary>
std::vector<std::string> BuildRemoteCliCommandArgv(const ExecutionHost& host, const std::string& command, bool installing, std::string_view install_manager);

struct CliProviderVersionOption
{
	std::string version;
	bool preferred = false;
};

class ProviderCliCompatibilityService
{
 public:
	void StartVersionCheck(uam::AppState& app, bool force, bool include_remote = false) const;
	bool StartProviderVersionCheck(uam::AppState& app, std::string_view provider_id, bool force, std::string_view execution_host_id = {}, std::string* error_out = nullptr) const;
	void CheckReenabledProvider(uam::AppState& app, std::string_view provider_id, std::string_view execution_host_id) const;
	/// Providers whose version on one computer has been checked.
	std::vector<std::string> CheckedProvidersOnHost(const uam::AppState& app, std::string_view execution_host_id) const;
	/// Checks these providers on one computer again, for when a helper install has dropped what was known there.
	/// False while that computer's helper may not be contacted.
	bool RecheckProvidersOnHost(uam::AppState& app, const std::vector<std::string>& provider_ids, std::string_view execution_host_id) const;
	bool StartInstallProviderVersion(uam::AppState& app, std::string_view provider_id, std::string_view version, std::string* error_out = nullptr, std::string_view execution_host_id = {}, bool stop_sessions = false, bool prepare_only = false, bool allow_interactive_elevation = false, bool use_own_updater = false) const;
	void StartInstallProviderVersions(uam::AppState& app, const std::vector<std::tuple<std::string, std::string, std::string>>& targets, bool allow_interactive_elevation = false) const;
	void Poll(uam::AppState& app) const;
	std::vector<CliProviderVersionOption> SupportedVersionsForProvider(std::string_view provider_id) const;
	std::string PreferredVersionForProvider(std::string_view provider_id) const;
	bool IsSupportedVersionForProvider(std::string_view provider_id, std::string_view version) const;
	std::string CompatibilityStatusForProvider(std::string_view provider_id, std::string_view version) const;
	std::string VerifiedVersionForProvider(std::string_view provider_id) const;
	std::string VerifiedAtForProvider(std::string_view provider_id) const;
	std::string VersionProbeCommandForProvider(std::string_view provider_id) const;
	std::string InstallCommandForProviderVersion(std::string_view provider_id, std::string_view version) const;
};

std::string BuildCliProviderVersionProbeCommandForTests(std::string_view provider_id);
std::string BuildCliProviderInstallCommandForTests(std::string_view provider_id, std::string_view version);
std::string BuildCliProviderInstallCommandForMethodForTests(std::string_view provider_id, std::string_view version, std::string_view install_method);
/// <summary>Compares provider semantic versions from their reported agent string.</summary>
bool CliProviderVersionAtLeast(std::string_view version, std::string_view minimum);
std::string ExtractCliProviderSemverVersionForTests(std::string_view output);
std::string ExtractCliProviderInstallMethodForTests(std::string_view output);
bool CliProviderVersionOutputIndicatesMissingCommandForTests(std::string_view output);
bool ProviderCliInstallBlockedByActiveRuntimeForTests(const uam::AppState& app, std::string_view provider_id);
/// <summary>Defers new provider work until the matching machine's installer is consumed.</summary>
std::string ProviderCliLaunchBlockReason(const uam::AppState& app, std::string_view provider_id, std::string_view execution_host_id = {});

/// <summary>Returns the npm package name for a CLI provider id, or empty if unknown.</summary>
std::string GetNpmPackageNameForProvider(std::string_view provider_id);

/// <summary>Identifies one provider installation; local keys remain canonical provider IDs.</summary>
std::string CliProviderVersionStateKey(std::string_view provider_id, std::string_view execution_host_id = {});

/// <summary>Removes UAM's internal marker lines (probe CLI path, running state, PIDs, npm maintenance status and interactive-update markers) for display.</summary>
std::string StripProviderCliProbeMarkers(std::string output);

/// <summary>Tests the same remote installation identity check used before mutation.</summary>
bool ValidateRemoteCliInstallProbeForTests(std::string_view previous, std::string_view current, std::string_view platform, std::string* error);
std::string BuildInstallAwareCliProbeForTests(std::string_view provider_id, std::string_view platform);

/// <summary>A UAM-owned session that uses a provider installation on one computer, including an idle process.</summary>
struct ProviderCliBlockingChat
{
	std::string provider_id;
	std::string execution_host_id;
	std::string chat_id;

	bool operator==(const ProviderCliBlockingChat&) const = default;
};
/// <summary>Every such session, for readers that ask about many installations at once.</summary>
std::vector<ProviderCliBlockingChat> ProviderCliBlockingChats(const uam::AppState& app);

/// <summary>Lists UAM-owned sessions using one provider installation, including idle processes.</summary>
std::vector<std::string> ProviderCliBlockingChatIds(const uam::AppState& app, std::string_view provider_id, std::string_view execution_host_id = {});
std::vector<std::string> ProviderCliBlockingChatIds(const std::vector<ProviderCliBlockingChat>& blocking, std::string_view provider_id, std::string_view execution_host_id);

/// <summary>Builds one safe npm transaction from curated provider package/version pairs.</summary>
std::string BuildBulkNpmInstallCommand(const std::vector<std::pair<std::string, std::string>>& targets);

std::string BuildBulkHomebrewUpgradeCommand(const std::vector<std::pair<std::string, std::string>>& targets);

/// <summary>Builds one guarded Linux npm transaction; interactive sudo reads only from the native terminal.</summary>
std::string BuildLinuxNpmMaintenanceScript(const std::string& command,
    const std::vector<std::pair<std::string, std::string>>& probes,
    std::string_view nonce, bool elevated, bool interactive);
