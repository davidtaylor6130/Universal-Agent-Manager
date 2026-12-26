#include "app/host_admission_integration.h"
#include "common/platform/background_thread_priority.h"
#include "common/platform/child_process_priority.h"
#include "provider_cli_compatibility_service.h"
#include "common/runtime/cli_version_parser.h"

#include "app/chat_domain_service.h"
#include "app/provider_resolution_service.h"
#include "common/platform/platform_services.h"
#include "common/config/execution_host_config.h"
#include "common/config/provider_availability.h"
#include "common/paths/path_utils.h"
#include "remote/runner_client.h"
#include "remote/runner_proxy.h"
#include "remote/cli_maintenance_lock.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_profile.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/terminal/terminal_lifecycle.h"
#include "common/runtime/terminal/terminal_chat_sync.h"
#include "common/runtime/terminal/terminal_identity.h"
#include "common/state/app_state.h"
#include "common/utils/range_utils.h"
#include "common/utils/base64.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_set>
#include <vector>

namespace
{
	constexpr const char* kLatestVersion = "latest";
	constexpr std::string_view kInteractiveInstallMarker = "[UAM INTERACTIVE NPM UPDATE] ";
	constexpr std::string_view kInteractiveConsentMarker = "Explicit interactive npm elevation allowed";
	constexpr std::string_view kInteractivePreparedMarker = "[UAM INTERACTIVE NPM PREPARED] ";
	constexpr const char* kCommandFailurePrefix = "Failed to run command: ";
	constexpr const char* kProviderCliTimedOutSuffix = "\n\n[Provider CLI command timed out]";
	constexpr const char* kProviderCliCanceledSuffix = "\n\n[Provider CLI command canceled]";
	constexpr const char* kProviderCliFailureMarker = "[Provider CLI command failed: ";
	constexpr const char* kProviderCliExitCodeMarker = "[Provider CLI exited with code ";
	constexpr int kProviderCliVersionProbeTimeoutMs = 30000;
	constexpr int kProviderCliInstallTimeoutMs = 15 * 60 * 1000;
	constexpr std::string_view kProviderCliPathMarker = "[UAM CLI PATH] ";
	constexpr std::string_view kProviderCliRunningMarker = "[UAM CLI RUNNING] ";
	constexpr std::string_view kProviderCliPidMarker = "[UAM CLI PIDS] ";
	constexpr auto kSafeVersionTokenPunctuation = std::to_array<char>({
	    '.',
	    '_',
	    '-',
	});

	struct ResolvedProviderCliPolicy
	{
		std::string provider_id;
		const ProviderCliPolicy& policy;
	};

	struct OptionalProviderCliPolicy
	{
		std::string provider_id;
		const ProviderCliPolicy* policy = nullptr;
	};

	const ProviderCliPolicy* FindProviderCliPolicy(std::string_view provider_id)
	{
		return ProviderRuntimeRegistry::ResolveById(provider_id).CliVersionPolicy();
	}

	const ProviderCliPolicy& ProviderCliPolicyOrUnsupported(std::string_view provider_id)
	{
		if (const ProviderCliPolicy* policy = FindProviderCliPolicy(provider_id))
		{
			return *policy;
		}
		static constexpr ProviderCliPolicy unsupported;
		return unsupported;
	}

	std::string InstallManager(std::string_view method)
	{
		if (method.starts_with("homebrew-")) return "homebrew";
		// An installation of unknown origin shares no package manager with another provider.
		return method == "winget" || method == "npm" ? std::string(method) : std::string();
	}

	std::string LocalPlatform()
	{
#if defined(_WIN32)
		return "windows";
#elif defined(__APPLE__)
		return "macos";
#else
		return "linux";
#endif
	}

	bool IsReadyCliHost(const ExecutionHost& host)
	{
		return host.id == uam::execution_hosts::kLocalHostId ||
		       (uam::remote::CanAttemptRunnerConnection(host) &&
		        host.runner_protocol_version >= 3 && !host.runner_version.empty() &&
		        uam::execution_hosts::IsPortableId(host.id) &&
		        uam::execution_hosts::IsSafeSshAlias(host.ssh_alias) &&
		        uam::execution_hosts::IsSafeRunnerDirectory(host.runner_directory) &&
		        (host.platform == "windows" || host.platform == "macos" || host.platform == "linux"));
	}

	/// The next queued check whose computer takes background work now. The others keep their place and the poll asks again,
	/// so a busy or unreachable computer does not hold up the rest.
	std::optional<std::pair<std::string, std::string>> TakeQueuedVersionCheck(uam::AppState& app)
	{
		if (app.runtime_cli_version_check_task.running) return std::nullopt;
		auto& queue = app.runtime_cli_version_check_queue;
		std::unordered_set<std::string> held;
		const auto next = std::ranges::find_if(queue, [&app, &held](const std::pair<std::string, std::string>& target)
		{
			if (held.contains(target.second)) return false;
			if (uam::AdmitBackgroundStart(app, "version-check:" + target.first + "@" + target.second, target.second, false).admitted) return true;
			held.insert(target.second);
			return false;
		});
		if (next == queue.end()) return std::nullopt;
		std::pair<std::string, std::string> target = *next;
		queue.erase(next);
		return target;
	}

	std::string BuildInstallAwareProbeCommand(const ProviderCliPolicy& policy, std::string_view platform);
	bool ValidateRemoteInstallProbe(std::string_view previous, std::string_view current, std::string_view platform, std::string* error);

	ProcessExecutionResult RunCliCommand(const ExecutionHost& host, const std::string& provider_id,
	    const std::string& command, bool installing, int timeout_ms, std::stop_token stop_token,
	    const std::string& previous_probe, const std::string& install_manager,
	    const std::vector<std::pair<std::string, std::string>>& additional_probes, std::optional<bool>* remote_connected_out, bool allow_interactive_elevation)
	{
		if (remote_connected_out != nullptr) *remote_connected_out = std::nullopt;
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		if (host.id == uam::execution_hosts::kLocalHostId)
			return service.ExecuteCommand(command, timeout_ms, stop_token);
		ProcessExecutionResult result;
		if (stop_token.stop_requested())
		{
			result.canceled = true;
			result.error = "Remote CLI command was canceled.";
			return result;
		}
		uam::remote::RunnerClient client(service,
		    host);
		const auto finish = [&]() -> ProcessExecutionResult
		{
			if (remote_connected_out != nullptr && !result.canceled)
				*remote_connected_out = client.IsConnected();
			return std::move(result);
		};
		uam::remote::DirectoryListing home;
		if (!client.ListDirectories({}, home, &result.error, stop_token)) return finish();
		if (!uam::execution_hosts::IsAbsoluteRemotePath(host.platform, home.directory))
		{
			result.error = "The SSH helper returned an invalid home directory.";
			return finish();
		}
		if (installing)
		{
			std::vector<std::pair<std::string, std::string>> probes = additional_probes;
			probes.insert(probes.begin(), {provider_id, previous_probe});
			for (const auto& [probe_provider, previous_output] : probes)
			{
				const ProviderCliPolicy* policy = FindProviderCliPolicy(probe_provider);
				if (policy == nullptr) { result.error = "The provider update policy is unavailable."; return finish(); }
				const std::string probe_command = BuildInstallAwareProbeCommand(*policy, host.platform);
				const std::vector<std::string> probe_argv = host.platform == "windows"
				    ? std::vector<std::string>{"cmd.exe", "/d", "/s", "/c", probe_command}
				    : std::vector<std::string>{"sh", "-lc", probe_command};
				result = client.ExecuteCommand("cli-check-" + service.GenerateUuid(), uam::paths::PathFromUtf8(home.directory), probe_argv, kProviderCliVersionProbeTimeoutMs, stop_token);
				if (!result.ok || result.exit_code != 0 || result.output_truncated || stop_token.stop_requested())
				{
					if (result.error.empty()) result.error = "Could not recheck the installed CLI, so no update was started.";
					result.ok = false;
					return finish();
				}
				if (!ValidateRemoteInstallProbe(previous_output, result.output, host.platform, &result.error))
				{
					result.ok = false;
					return finish();
				}
			}
		}
		std::vector<std::string> argv = BuildRemoteCliCommandArgv(host, command, installing, install_manager);
		if (host.platform == "linux" && installing && install_manager == "npm")
		{
			std::vector<std::pair<std::string, std::string>> probes = additional_probes;
			probes.insert(probes.begin(), {provider_id, previous_probe});
			const std::string nonce = service.GenerateUuid();
			const std::string script = BuildLinuxNpmMaintenanceScript(command, probes, nonce,
			    host.cli_updates_as_admin, host.cli_updates_as_admin && allow_interactive_elevation);
			if (script.empty()) { result.ok = false; result.error = "The npm update installation could not be validated."; return finish(); }
			argv = {"sh", "-lc", script};
			if (host.cli_updates_as_admin && allow_interactive_elevation)
			{
				result.ok = true;
				result.exit_code = 0;
				result.output = std::string(kInteractivePreparedMarker);
				return finish();
			}
		}
		else if (!installing && host.platform == "linux")
		{
			argv = {"sh", "-lc", uam::remote::LinuxCliMaintenanceStatusScript() + command};
		}
		if (argv.empty())
		{
			result.ok = false;
			result.error = "CLI update elevation only supports npm on Linux SSH hosts; turn it off for this installer.";
			return finish();
		}
		// The fixed install ID excludes a second installer while an uncertain old lease remains.
		const std::string process_id = installing ? "cli-update-" + (install_manager.empty() || install_manager == "winget" ? provider_id : install_manager) : "cli-check-" + service.GenerateUuid();
		result = client.ExecuteCommand(process_id, uam::paths::PathFromUtf8(home.directory), argv, timeout_ms, stop_token);
		if (installing && install_manager == "npm" && host.platform == "linux" && !host.cli_updates_as_admin && result.exit_code != 0 && result.output.find("EACCES") != std::string::npos)
			result.error = "System npm needs administrator permission; enable sudo updates for this host or update it manually.";
		return finish();
	}

	void StartAsyncCommandTask(uam::AsyncCommandTask& task, const ExecutionHost& host, const std::string& provider_id, const std::string& command, bool installing, int timeout_ms, const std::string& previous_probe = {}, const std::string& install_manager = {},
	    const std::vector<std::pair<std::string, std::string>>& additional_probes = {}, bool allow_interactive_elevation = false)
	{
		uam::ResetAsyncCommandTask(task);
		task.running = true;
		task.allow_interactive_elevation = installing && allow_interactive_elevation && host.cli_updates_as_admin && host.platform == "linux";
		task.execution_host = host;
		task.command_preview = command;
		task.state = std::make_shared<AsyncProcessTaskState>();
		std::shared_ptr<AsyncProcessTaskState> state = task.state;
		task.worker = std::make_unique<std::jthread>(
		    [host, provider_id, command, installing, timeout_ms, previous_probe, install_manager, additional_probes, state, allow_interactive_elevation](std::stop_token stop_token)
		    {
		    	uam::platform::LowerCurrentThreadToBackgroundPriority();
			    // A version check is background work; an install or update the user started keeps normal priority.
			    const uam::platform::ScopedChildProcessClass check_children(installing ? uam::platform::ChildProcessClass::UserTurn : uam::platform::ChildProcessClass::Background);
			    state->result = RunCliCommand(host, provider_id, command, installing, timeout_ms,
			        stop_token, previous_probe, install_manager, additional_probes, &state->remote_helper_connected, allow_interactive_elevation);

			    if (!state->result.error.empty() && state->result.output.empty())
			    {
				    std::string message;
				    message.reserve(std::string_view(kCommandFailurePrefix).size() + command.size() + 2 + state->result.error.size());
				    message.append(kCommandFailurePrefix);
				    message.append(command);
				    message.append("\n\n");
				    message.append(state->result.error);
				    state->result.output = std::move(message);
			    }
			    else
			    {
				    if (state->result.output.empty())
				    {
					    state->result.output = "(Provider CLI returned no output.)";
				    }

				    if (state->result.timed_out)
				    {
					    state->result.output += kProviderCliTimedOutSuffix;
				    }
				    else if (state->result.canceled)
				    {
					    state->result.output += kProviderCliCanceledSuffix;
				    }
				    else if (!state->result.error.empty())
				    {
					    state->result.output += "\n\n" + std::string(kProviderCliFailureMarker) + state->result.error + "]";
				    }
				    else if (state->result.exit_code != 0)
				    {
					    state->result.output += "\n\n" + std::string(kProviderCliExitCodeMarker) + std::to_string(state->result.exit_code) + "]";
				    }
			    }

			    state->completed.store(true, std::memory_order_release);
		    });
	}

	bool TryConsumeAsyncCommandTaskOutput(uam::AsyncCommandTask& task, std::string& output_out,
	    std::optional<bool>* remote_connected_out)
	{
		if (remote_connected_out != nullptr) *remote_connected_out = std::nullopt;
		if (!task.running)
		{
			return false;
		}

		if (task.state == nullptr)
		{
			uam::ResetAsyncCommandTask(task);
			output_out.clear();
			return true;
		}

		if (!task.state->completed.load(std::memory_order_acquire))
		{
			return false;
		}

		// Bulk package transactions share the result across provider tasks.
		output_out = task.state->result.output;
		if (remote_connected_out != nullptr)
			*remote_connected_out = task.state->remote_helper_connected;
		uam::ResetAsyncCommandTask(task);
		return true;
	}

	using uam::cli_versions::ExtractSemverVersion;

	int CompareSemverComponent(std::string_view lhs, std::string_view rhs)
	{
		lhs.remove_prefix(std::min(lhs.find_first_not_of('0'), lhs.size()));
		rhs.remove_prefix(std::min(rhs.find_first_not_of('0'), rhs.size()));
		if (lhs.size() != rhs.size())
		{
			return lhs.size() < rhs.size() ? -1 : 1;
		}
		return lhs.compare(rhs);
	}

	bool SemverAtLeast(std::string_view version, std::string_view minimum)
	{
		const std::optional<std::string> parsed_version = ExtractSemverVersion(version);
		const std::optional<std::string> parsed_minimum = ExtractSemverVersion(minimum);
		if (!parsed_version || !parsed_minimum)
		{
			return false;
		}

		std::size_t version_start = 0;
		std::size_t minimum_start = 0;
		for (int component = 0; component < 3; ++component)
		{
			const std::size_t version_end = parsed_version->find('.', version_start);
			const std::size_t minimum_end = parsed_minimum->find('.', minimum_start);
			const int comparison = CompareSemverComponent(std::string_view(*parsed_version).substr(version_start, version_end - version_start), std::string_view(*parsed_minimum).substr(minimum_start, minimum_end - minimum_start));
			if (comparison != 0)
			{
				return comparison > 0;
			}
			version_start = version_end == std::string::npos ? parsed_version->size() : version_end + 1;
			minimum_start = minimum_end == std::string::npos ? parsed_minimum->size() : minimum_end + 1;
		}
		return true;
	}

	bool OutputContainsNonZeroExit(std::string_view output)
	{
		return uam::strings::Contains(output, kProviderCliExitCodeMarker);
	}

	bool OutputIndicatesCommandFailure(std::string_view output)
	{
		return uam::strings::StartsWith(output, kCommandFailurePrefix) || OutputContainsNonZeroExit(output) || uam::strings::Contains(output, kProviderCliTimedOutSuffix) || uam::strings::Contains(output, kProviderCliCanceledSuffix) || uam::strings::Contains(output, kProviderCliFailureMarker);
	}

	bool OutputIndicatesCommandMissing(std::string_view output)
	{
		constexpr auto kMissingCommandNeedles = std::to_array<std::string_view>({
		    "not found",
		    "not recognized",
		    "no such file or directory",
		});
		return uam::strings::ContainsAnyCaseInsensitive(output, kMissingCommandNeedles);
	}

	std::string ProviderTitleMessage(std::string_view prefix, std::string_view provider_title, std::string_view suffix)
	{
		std::string message;
		message.reserve(prefix.size() + provider_title.size() + suffix.size());
		message.append(prefix);
		message.append(provider_title);
		message.append(suffix);
		return message;
	}

	std::string UnparsedVersionOutputMessage(std::string_view provider_title, std::string_view output)
	{
		if (OutputIndicatesCommandMissing(output))
		{
			return ProviderTitleMessage("", provider_title, " is not installed or not on PATH.");
		}
		return ProviderTitleMessage("Could not parse ", provider_title, " version output.");
	}

	bool FailProviderCliInstall(std::string* error_out, std::string message)
	{
		if (error_out != nullptr)
		{
			*error_out = std::move(message);
		}
		return false;
	}

	bool IsSafeVersionToken(std::string_view value)
	{
		if (value.empty() || value.size() > 80 || value.front() == '-')
		{
			return false;
		}
		return std::ranges::all_of(value, [](char ch) {
			return uam::strings::IsAsciiAlnum(static_cast<unsigned char>(ch)) ||
			       uam::ranges::Contains(kSafeVersionTokenPunctuation, ch);
		});
	}

	ResolvedProviderCliPolicy ResolveProviderCliPolicy(std::string_view provider_id)
	{
		const std::string normalized_provider_id = uam::provider_ids::CanonicalCliProviderLookupId(provider_id);
		return {normalized_provider_id, ProviderCliPolicyOrUnsupported(normalized_provider_id)};
	}

	OptionalProviderCliPolicy ResolveKnownProviderCliPolicy(std::string_view provider_id)
	{
		const std::string normalized_provider_id = uam::provider_ids::NormalizeCliProviderAlias(provider_id);
		if (normalized_provider_id.empty())
		{
			return {uam::provider_ids::CanonicalCliProviderLookupId(provider_id), nullptr};
		}

		return {normalized_provider_id, FindProviderCliPolicy(normalized_provider_id)};
	}

	std::string BuildNpmGlobalInstallCommand(std::string_view package_name, std::string_view version)
	{
		constexpr std::string_view kNpmGlobalInstallPrefix = "npm install -g ";
		std::string command;
		command.reserve(kNpmGlobalInstallPrefix.size() + package_name.size() + 1 + version.size());
		command.append(kNpmGlobalInstallPrefix);
		command.append(package_name);
		command.push_back('@');
		command.append(version);
		return command;
	}

	std::string BuildHomebrewUpgradeCommand(const ProviderCliPolicy& policy)
	{
		if (policy.homebrew_package.empty())
		{
			return "";
		}
		return policy.homebrew_cask
		           ? "brew upgrade --cask " + std::string(policy.homebrew_package)
		           : "brew upgrade " + std::string(policy.homebrew_package);
	}

	std::string BuildWingetUpgradeCommand(const ProviderCliPolicy& policy, std::string_view version)
	{
		if (policy.winget_package.empty())
		{
			return "";
		}
		std::string command = "winget upgrade --id " + std::string(policy.winget_package) + " --exact --source winget --accept-source-agreements --accept-package-agreements";
		if (version != kLatestVersion)
		{
			command += " --version " + std::string(version);
		}
		return command;
	}

	std::string BuildInstallCommand(const ProviderCliPolicy& policy, std::string_view version, std::string_view install_method)
	{
		if (install_method == "homebrew-formula" || install_method == "homebrew-cask")
		{
			return BuildHomebrewUpgradeCommand(policy);
		}
		if (install_method == "winget")
		{
			return BuildWingetUpgradeCommand(policy, version);
		}
		if (install_method == "npm")
		{
			return BuildNpmGlobalInstallCommand(policy.npm_package, version);
		}
		return std::string(policy.self_update_command);
	}

	/** npm only when the probe confirmed the command is the global npm package; every other installation is unknown. */
	std::string InstallMethodFromProbeOutput(std::string_view output)
	{
		const std::size_t marker = output.find(kProviderCliPathMarker);
		// A probe that never ran reports its own script text, which names the npm package path.
		if (marker == std::string_view::npos || output.starts_with(kCommandFailurePrefix))
		{
			return "unknown";
		}
		const std::size_t line_end = output.find('\n', marker);
		const std::string_view path_line = output.substr(marker, line_end == std::string_view::npos ? output.size() - marker : line_end - marker);
		if (uam::strings::Contains(path_line, "Caskroom/"))
		{
			return "homebrew-cask";
		}
		if (uam::strings::Contains(path_line, "Cellar/"))
		{
			return "homebrew-formula";
		}
		if (uam::strings::ContainsCaseInsensitive(path_line, "\\WinGet\\") || uam::strings::ContainsCaseInsensitive(path_line, "/WinGet/"))
		{
			return "winget";
		}
		// The probe keeps a node_modules target only for npm's own global package. The command path says nothing:
		// a project's node_modules/.bin can be on PATH too.
		const std::string_view target = path_line.substr(std::min(path_line.find('|'), path_line.size()));
		return uam::strings::Contains(target, "node_modules/") || uam::strings::Contains(target, "node_modules\\") ? "npm" : "unknown";
	}

	std::string_view ProbeIdentity(std::string_view output)
	{
		const std::size_t marker = output.find(kProviderCliPathMarker);
		if (marker == std::string_view::npos) return {};
		const std::size_t begin = marker + kProviderCliPathMarker.size();
		return uam::strings::TrimAsciiView(output.substr(begin, output.find('\n', begin) - begin));
	}

	bool ProbeConfirmsMissingCli(std::string_view output)
	{
		return ProbeIdentity(output).starts_with('|') && OutputIndicatesCommandMissing(output);
	}

	std::optional<bool> ProbeRemoteCliRunning(std::string_view output)
	{
		const std::size_t marker = output.find(kProviderCliRunningMarker);
		if (marker == std::string_view::npos) return std::nullopt;
		const std::size_t begin = marker + kProviderCliRunningMarker.size();
		const std::string_view value = uam::strings::TrimAsciiView(output.substr(begin, output.find('\n', begin) - begin));
		if (value == "0") return false;
		if (value == "1") return true;
		return std::nullopt;
	}

	bool ValidateRemoteInstallIdentity(std::string_view previous, std::string_view current, std::string_view platform, std::string* error)
	{
		const std::string_view identity = ProbeIdentity(previous);
		const std::size_t separator = identity.find('|');
		const std::string method = InstallMethodFromProbeOutput(previous);
		if (identity.empty() || separator == std::string_view::npos ||
		    !uam::execution_hosts::IsAbsoluteRemotePath(platform, identity.substr(0, separator)) ||
		    method == "unknown" || identity != ProbeIdentity(current) ||
		    method != InstallMethodFromProbeOutput(current) ||
		    OutputIndicatesCommandFailure(current))
		{
			return FailProviderCliInstall(error, "The CLI installation changed or is unknown, so no update was started; check again.");
		}
		return true;
	}

	bool ValidateRemoteInstallProbe(std::string_view previous, std::string_view current, std::string_view platform, std::string* error)
	{
		if (!ValidateRemoteInstallIdentity(previous, current, platform, error)) return false;
		const std::optional<bool> remote_cli_running = ProbeRemoteCliRunning(current);
		if (!remote_cli_running.has_value())
		{
			return FailProviderCliInstall(error, "Could not check for running provider CLIs, so no update was started; check again.");
		}
		if (*remote_cli_running)
		{
			std::string detail;
			const std::size_t marker = current.find(kProviderCliPidMarker);
			if (marker != std::string_view::npos)
			{
				const std::size_t begin = marker + kProviderCliPidMarker.size();
				const std::string_view pids = uam::strings::TrimAsciiView(current.substr(begin, current.find('\n', begin) - begin));
				if (!pids.empty() && pids.size() <= 512 && std::ranges::all_of(pids, [](char value) { return (value >= '0' && value <= '9') || value == ','; }))
				{
					detail = " (PIDs " + std::string(pids) + ")";
				}
			}
			return FailProviderCliInstall(error, "Stop the provider CLI still running on the remote host" + detail + "; no update was started.");
		}
		return true;
	}

	std::string EraseMarkerLines(std::string output, std::initializer_list<std::string_view> markers)
	{
		for (const std::string_view marker_text : markers)
		{
			for (std::size_t marker = output.find(marker_text); marker != std::string::npos; marker = output.find(marker_text))
			{
				const std::size_t line_end = output.find('\n', marker);
				output.erase(marker, line_end == std::string::npos ? output.size() - marker : line_end - marker + 1);
			}
		}
		return output;
	}

	std::string StripProbePathLine(std::string output)
	{
		return EraseMarkerLines(std::move(output), {kProviderCliPathMarker, kProviderCliRunningMarker, kProviderCliPidMarker, uam::remote::kCliMaintenanceMarker});
	}

	std::string BuildInstallAwareProbeCommand(const ProviderCliPolicy& policy, std::string_view platform)
	{
		if (policy.version_probe_command.empty() || policy.executable_name.empty())
		{
			return "";
		}
		if (platform != "windows")
		{
		// Only npm's own global link identifies npm ownership; a yarn, bun or project node_modules link does not.
		// Linux SSH maintenance compares the prefix as text; elsewhere -ef also accepts a linked prefix, as Node version managers use.
		std::string command = "uam_cli_path=$(command -v " + std::string(policy.executable_name) + " 2>/dev/null || true); ";
		command += "uam_cli_target=$(readlink \"$uam_cli_path\" 2>/dev/null || true); ";
		command += "case \"$uam_cli_target\" in *node_modules/" + std::string(policy.npm_package) + "/*) "
		    "uam_npm_prefix=$(npm prefix -g 2>/dev/null); "
		    "if [ ! \"$uam_cli_path\" " + std::string(platform == "linux" ? "=" : "-ef") + " \"$uam_npm_prefix/bin/" + std::string(policy.executable_name) + "\" ]; then uam_cli_target=''; fi;; "
		    "*Cellar/*|*Caskroom/*) ;; *node_modules/*) uam_cli_target='';; esac; ";
		command += "printf '[UAM CLI PATH] %s|%s\\n' \"$uam_cli_path\" \"$uam_cli_target\"; ";
		command += "uam_cli_running=unknown; if command -v ps >/dev/null 2>&1; then uam_ps_output=$(ps -eo pid=,comm=,args= 2>/dev/null); uam_ps_status=$?; if [ $uam_ps_status -eq 0 ] && [ -n \"$uam_ps_output\" ]; then uam_cli_running=$(printf '%s\\n' \"$uam_ps_output\" | awk -v self=\"$$\" -v exe='" + std::string(policy.executable_name) + "' -v pkg='node_modules/" + std::string(policy.npm_package) + "/' '$1 != self { base=$2; sub(\".*/\",\"\",base); if (base == exe || (base == \"node\" && index($0,pkg)))  { found=1; if (count++ < 32) pids=pids (pids ? \",\" : \"\") $1 } } END { print found ? 1 : 0; if (found) print \"[UAM CLI PIDS] \" pids }'); if [ $? -ne 0 ]; then uam_cli_running=unknown; fi; fi; fi; ";
		command += "printf '[UAM CLI RUNNING] %s\\n' \"$uam_cli_running\"; ";
		command += policy.version_probe_command;
		return command;
		}
		{
			std::string package_path(policy.npm_package);
			std::ranges::replace(package_path, '/', '\\');
			// Only npm's real global shim plus its installed package identifies npm ownership.
			std::string script =
			    "$ErrorActionPreference='Stop';$ProgressPreference='SilentlyContinue';$p=(Get-Command '" + std::string(policy.executable_name) +
			    "' -CommandType Application -ErrorAction SilentlyContinue|Select-Object -First 1).Source;";
			// cmd.exe reports a missing command in the Windows display language, so the probe says it in fixed words.
			script += "if(-not $p){Write-Output '[UAM CLI PATH] |';Write-Output '" + std::string(policy.executable_name) + " was not found on PATH';exit 0};";
			// Windows PowerShell turns any npm warning on stderr into an error under Stop, so npm alone runs under Continue.
			script += "$t='';try{if($p -and [IO.Path]::GetExtension($p) -eq '.cmd'){"
			    "$ErrorActionPreference='Continue';$prefix=(& npm.cmd prefix -g 2>$null|Select-Object -Last 1);$ErrorActionPreference='Stop';"
			    "if($LASTEXITCODE -eq 0 -and $prefix -and "
			    "[IO.Path]::GetDirectoryName($p).TrimEnd('\\') -eq $prefix.Trim().TrimEnd('\\')){"
			    "$pkg=Join-Path $prefix.Trim() 'node_modules\\" + package_path + "';"
			    "if((Test-Path -LiteralPath (Join-Path $pkg 'package.json')) -and "
			    "(Get-Content -LiteralPath $p -Raw).Contains('node_modules\\" + package_path + "\\')){$t=$pkg}}}}catch{};"
			    "$pids='';$running='unknown';try{$blocking=@(Get-Process -Name '" + std::string(policy.executable_name) + "' -ErrorAction SilentlyContinue|ForEach-Object{$_.Id});$blocking+="
			    "@(Get-CimInstance Win32_Process -Filter \"Name='node.exe'\" -ErrorAction Stop|Where-Object{$_.CommandLine -like '*node_modules\\" + package_path + "\\*'}|ForEach-Object{$_.ProcessId});$running=if($blocking.Count -gt 0){'1'}else{'0'};$pids=($blocking|Sort-Object -Unique|Select-Object -First 32)-join ','}catch{};"
			    "Write-Output ('[UAM CLI PATH] '+$p+'|'+$t);Write-Output ('[UAM CLI RUNNING] '+$running);"
			    "if($pids){Write-Output ('[UAM CLI PIDS] '+$pids)};& cmd.exe /d /c '" + std::string(policy.version_probe_command) + "';exit $LASTEXITCODE";
			std::string utf16_le;
			utf16_le.reserve(script.size() * 2);
			for (const char character : script)
			{
				utf16_le.push_back(character);
				utf16_le.push_back('\0');
			}
			return "powershell.exe -NoLogo -NoProfile -NonInteractive -EncodedCommand " + uam::base64::Encode(utf16_le);
		}
	}

	std::string ProviderTitle(const uam::AppState& app, std::string_view provider_id)
	{
		const ResolvedProviderCliPolicy resolved = ResolveProviderCliPolicy(provider_id);
		if (const ProviderProfile* profile = ProviderProfileStore::FindById(app.provider_profiles, resolved.provider_id); profile != nullptr && !profile->title.empty())
		{
			return profile->title;
		}
		return std::string(resolved.policy.fallback_title.empty() ? std::string_view(resolved.provider_id) : resolved.policy.fallback_title);
	}

	bool AcpSessionHasProviderInstallBlockingWork(const uam::AppState& app, const uam::AcpSessionState& session, bool local)
	{
		if (local && uam::provider_ids::IsCliProviderAliasOf(session.provider_id, uam::provider_ids::kCopilotCli) &&
		    uam::AcpSessionHasDeferredUserQueueOnly(session) &&
		    !ProviderRuntimeRegistry::ResolveById(uam::provider_ids::kCopilotCli).LocalCliCompatibilityError(app).empty())
		{
			return false;
		}
		return uam::AcpSessionHasBlockingRuntimeWork(session);
	}

	bool ProviderHasActiveRuntimeWork(const uam::AppState& app, std::string_view provider_id, std::string_view host_id = "local")
	{
		const bool acp_has_work = std::ranges::any_of(app.acp_sessions, [&app, provider_id, host_id](const auto& session) {
			if (session == nullptr || !uam::provider_ids::IsCliProviderAliasOf(session->provider_id, provider_id)) return false;
			const ChatSession* chat = ChatDomainService().FindChatById(app, session->chat_id);
			if (chat == nullptr)
			{
				const auto found = std::ranges::find(app.model_discovery_chats, session->chat_id, &ChatSession::id);
				if (found != app.model_discovery_chats.end()) chat = &*found;
			}
			return (chat == nullptr || chat->execution_host_id == host_id) &&
			       AcpSessionHasProviderInstallBlockingWork(app, *session, chat != nullptr && chat->execution_host_id == "local");
		});
		if (acp_has_work)
		{
			return true;
		}

		return std::ranges::any_of(app.cli_terminals, [&app, provider_id, host_id](const auto& terminal) {
			if (terminal == nullptr || (!terminal->native_session_setup_cancel &&
			    (!terminal->running || !uam::CliTerminalHasActiveTurn(*terminal))))
			{
				return false;
			}

			const ChatSession* chat = uam::FindChatForCliTerminal(app, *terminal);
			if (chat == nullptr || chat->execution_host_id != host_id)
			{
				return false;
			}

			const ProviderProfile& terminal_provider = ProviderResolutionService().ProviderForChatOrDefault(app, *chat);
			return uam::provider_ids::IsCliProviderAliasOf(terminal_provider.id, provider_id);
		});
	}

} // namespace

std::vector<ProviderCliBlockingChat> ProviderCliBlockingChats(const uam::AppState& app)
{
	std::vector<ProviderCliBlockingChat> blocking;
	for (const auto& session : app.acp_sessions)
	{
		if (!session) continue;
		const ChatSession* chat = ChatDomainService().FindChatById(app, session->chat_id);
		if (!chat)
		{
			const auto found = std::ranges::find(app.model_discovery_chats, session->chat_id, &ChatSession::id);
			if (found != app.model_discovery_chats.end()) chat = &*found;
		}
		const std::string host_id = chat ? chat->execution_host_id : "local";
		if (session->running || AcpSessionHasProviderInstallBlockingWork(app, *session, host_id == "local") || uam::AcpStopInProgress(app, session->chat_id))
			blocking.push_back({session->provider_id, host_id, session->chat_id});
	}
	for (const uam::AsyncAcpProcessStopTask& task : app.acp_process_stop_tasks)
	{
		if (task.finished && !task.finished->load()) blocking.push_back({task.provider_id, task.execution_host_id, task.chat_id});
	}
	for (const auto& terminal : app.cli_terminals)
	{
		if (!terminal || (!terminal->running && !terminal->native_session_setup_cancel)) continue;
		if (const ChatSession* chat = uam::FindChatForCliTerminal(app, *terminal))
			blocking.push_back({ProviderResolutionService().ProviderForChatOrDefault(app, *chat).id, chat->execution_host_id, chat->id});
	}
	return blocking;
}

std::vector<std::string> ProviderCliBlockingChatIds(const std::vector<ProviderCliBlockingChat>& blocking, std::string_view provider_id, std::string_view execution_host_id)
{
	const std::string_view host_id = execution_host_id.empty() ? "local" : execution_host_id;
	std::vector<std::string> ids;
	for (const ProviderCliBlockingChat& chat : blocking)
	{
		if (chat.execution_host_id == host_id && uam::provider_ids::IsCliProviderAliasOf(chat.provider_id, provider_id) && std::ranges::find(ids, chat.chat_id) == ids.end())
			ids.push_back(chat.chat_id);
	}
	return ids;
}

std::vector<std::string> ProviderCliBlockingChatIds(const uam::AppState& app, std::string_view provider_id, std::string_view execution_host_id)
{
	return ProviderCliBlockingChatIds(ProviderCliBlockingChats(app), provider_id, execution_host_id);
}

std::string ProviderCliLaunchBlockReason(const uam::AppState& app, std::string_view provider_id, std::string_view execution_host_id)
{
	const std::string key = CliProviderVersionStateKey(provider_id, execution_host_id);
	if (app.pending_cli_updates.contains(key)) return "This provider is stopping for an update; retry when it finishes.";
	const auto installation = app.runtime_cli_versions_by_provider_id.find(key);
	if (installation != app.runtime_cli_versions_by_provider_id.end() && installation->second.last_install_status == "awaiting-verification")
		return "This provider update needs a fresh check on this machine before new work can start.";
	const auto task = app.runtime_cli_install_tasks.find(key);
	return task != app.runtime_cli_install_tasks.end() && task->second.running
	    ? "This provider is being updated on this machine; retry when it finishes." : "";
}

bool CliProviderVersionAtLeast(std::string_view version, std::string_view minimum)
{
	return SemverAtLeast(version, minimum);
}

std::string CliProviderVersionStateKey(std::string_view provider_id, std::string_view execution_host_id)
{
	const std::string normalized = uam::provider_ids::CanonicalCliProviderLookupId(provider_id);
	return execution_host_id.empty() || execution_host_id == uam::execution_hosts::kLocalHostId
	    ? normalized : std::string(execution_host_id) + "/" + normalized;
}

void ProviderCliCompatibilityService::StartVersionCheck(uam::AppState& app, bool force, bool include_remote) const
{
	// A check routing started in the background delays this sweep; it never cancels it.
	if (app.runtime_cli_version_check_task.running && !app.runtime_cli_version_check_background) return;
	app.runtime_cli_version_check_queue.clear();
	std::vector<ExecutionHost> hosts{uam::execution_hosts::LocalHost()};
	if (include_remote)
	{
		for (const ExecutionHost& host : app.settings.execution_hosts)
			if (host.id != uam::execution_hosts::kLocalHostId && IsReadyCliHost(host)) hosts.push_back(host);
	}
	for (const ExecutionHost& host : hosts)
	{
		for (const ProviderProfile& profile : app.provider_profiles)
		{
			const std::string provider_id = uam::provider_ids::CanonicalCliProviderLookupId(profile.id);
			const std::pair<std::string, std::string> target{provider_id, host.id};
			// Like a build-excluded provider, one disabled on a computer is not probed there; re-enabling checks it again.
			if (FindProviderCliPolicy(provider_id) == nullptr || !uam::provider_availability::IsEnabled(app.settings, provider_id, host.id) ||
			    std::ranges::find(app.runtime_cli_version_check_queue, target) != app.runtime_cli_version_check_queue.end()) continue;
			uam::CliProviderVersionState& state = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider_id, host.id)];
			if (!force && state.checked && uam::execution_hosts::SameConnection(state.execution_host, host)) continue;
			if (!uam::execution_hosts::SameConnection(state.execution_host, host)) state = {};
			state.provider_id = provider_id;
			state.execution_host = host;
			// A prior failure stands while the provider waits; the check's result replaces it.
			state.message = ProviderTitleMessage("Waiting to check installed ", ProviderTitle(app, provider_id), " version...");
			app.runtime_cli_version_check_queue.push_back(target);
		}
	}
	while (const std::optional<std::pair<std::string, std::string>> target = TakeQueuedVersionCheck(app))
		StartProviderVersionCheck(app, target->first, true, target->second);
}

void ProviderCliCompatibilityService::CheckReenabledProvider(uam::AppState& app, std::string_view provider_id, std::string_view execution_host_id) const
{
	// Sweeps skipped this pair while it was disabled, so its installed version may have changed: probe it once more.
	const std::string id = uam::provider_ids::CanonicalCliProviderLookupId(provider_id);
	const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, execution_host_id);
	if (host == nullptr || FindProviderCliPolicy(id) == nullptr) return;
	if (!app.runtime_cli_version_check_task.running) { StartProviderVersionCheck(app, id, true, host->id); return; }
	// The running probe's completion drains the queue, which only starts pairs that already have a state entry.
	uam::CliProviderVersionState& state = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(id, host->id)];
	if (!uam::execution_hosts::SameConnection(state.execution_host, *host)) state = {};
	state.provider_id = id;
	state.execution_host = *host;
	const std::pair<std::string, std::string> target{id, host->id};
	if (std::ranges::find(app.runtime_cli_version_check_queue, target) == app.runtime_cli_version_check_queue.end()) app.runtime_cli_version_check_queue.push_back(target);
}

std::vector<std::string> ProviderCliCompatibilityService::CheckedProvidersOnHost(const uam::AppState& app, std::string_view execution_host_id) const
{
	std::vector<std::string> ids;
	for (const auto& [key, state] : app.runtime_cli_versions_by_provider_id)
		if (state.checked && state.execution_host.id == execution_host_id) ids.push_back(state.provider_id);
	return ids;
}

bool ProviderCliCompatibilityService::RecheckProvidersOnHost(uam::AppState& app, const std::vector<std::string>& provider_ids, std::string_view execution_host_id) const
{
	const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, execution_host_id);
	if (host == nullptr || !IsReadyCliHost(*host)) return false;
	for (const std::string& provider_id : provider_ids)
		if (uam::provider_availability::IsEnabled(app.settings, provider_id, execution_host_id)) CheckReenabledProvider(app, provider_id, execution_host_id);
	return true;
}

bool ProviderCliCompatibilityService::StartProviderVersionCheck(uam::AppState& app, std::string_view provider_id,
    bool force, std::string_view execution_host_id, std::string* error_out) const
{
	const std::string normalized_provider_id = uam::provider_ids::CanonicalCliProviderLookupId(provider_id);
	const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, execution_host_id);
	if (host == nullptr || !IsReadyCliHost(*host))
		return FailProviderCliInstall(error_out, "The selected SSH helper is unavailable; reconnect it and check again.");
	const auto installation = app.runtime_cli_versions_by_provider_id.find(CliProviderVersionStateKey(normalized_provider_id, host->id));
	const bool awaiting_verification = installation != app.runtime_cli_versions_by_provider_id.end() &&
	    installation->second.last_install_status == "awaiting-verification";
	// A check routing started in the background delays a requested check; every other refusal still applies to it.
	const bool behind_background_check = app.runtime_cli_version_check_task.running && app.runtime_cli_version_check_background;
	if ((app.runtime_cli_version_check_task.running && !behind_background_check) || (!awaiting_verification && !ProviderCliLaunchBlockReason(app, normalized_provider_id, host->id).empty()))
		return FailProviderCliInstall(error_out, "A provider CLI command is already running.");
	const ProviderCliPolicy* policy = FindProviderCliPolicy(normalized_provider_id);
	if (policy == nullptr)
		return FailProviderCliInstall(error_out, "Provider CLI version checks are not supported for this provider.");
	const std::string key = CliProviderVersionStateKey(normalized_provider_id, host->id);
	uam::CliProviderVersionState& state = app.runtime_cli_versions_by_provider_id[key];
	if (!force && state.checked && uam::execution_hosts::SameConnection(state.execution_host, *host)) return true;
	const std::string command = BuildInstallAwareProbeCommand(*policy, host->id == "local" ? LocalPlatform() : host->platform);
	if (command.empty()) return FailProviderCliInstall(error_out, "Provider CLI version checks are not supported for this provider.");
	if (!uam::execution_hosts::SameConnection(state.execution_host, *host)) state = {};
	state.provider_id = normalized_provider_id;
	state.execution_host = *host;
	if (behind_background_check)
	{
		// Queued like a provider waiting in a sweep; the running check's completion starts it.
		state.message = ProviderTitleMessage("Waiting to check installed ", ProviderTitle(app, normalized_provider_id), " version...");
		const std::pair<std::string, std::string> target{normalized_provider_id, host->id};
		if (std::ranges::find(app.runtime_cli_version_check_queue, target) == app.runtime_cli_version_check_queue.end()) app.runtime_cli_version_check_queue.push_back(target);
		return true;
	}
	// A prior failure stands until this check completes; clearing it now would read as a confirmed-missing CLI.
	state.message = ProviderTitleMessage("Checking installed ", ProviderTitle(app, normalized_provider_id), " version...");
	app.runtime_cli_version_provider_id = normalized_provider_id;
	app.runtime_cli_version_check_background = false;
	StartAsyncCommandTask(app.runtime_cli_version_check_task, *host, normalized_provider_id, command, false, kProviderCliVersionProbeTimeoutMs);
	return true;
}

bool ProviderCliCompatibilityService::StartInstallProviderVersion(uam::AppState& app, std::string_view provider_id, std::string_view version, std::string* error_out, std::string_view execution_host_id, bool stop_sessions, bool prepare_only, bool allow_interactive_elevation, bool use_own_updater) const
{
	const OptionalProviderCliPolicy resolved = ResolveKnownProviderCliPolicy(provider_id);
	const std::string unsupported_provider_id = uam::strings::NonEmptyOrFallback(resolved.provider_id, uam::strings::TrimAsciiView(provider_id));
	std::string_view trimmed_version = uam::strings::TrimAsciiView(version);
	if (resolved.policy == nullptr || ProviderProfileStore::FindById(app.provider_profiles, resolved.provider_id) == nullptr)
	{
		uam::diagnostics::Write("[provider-cli] Unsupported provider for CLI install: " + unsupported_provider_id);
		return FailProviderCliInstall(error_out, "This provider does not support CLI updates.");
	}
	if (resolved.policy->npm_package.empty() && resolved.policy->homebrew_package.empty() && resolved.policy->winget_package.empty())
		return FailProviderCliInstall(error_out, "UAM can only check this CLI's version; update it with its own installer.");
	if (!IsSupportedVersionForProvider(resolved.provider_id, trimmed_version))
	{
		constexpr std::string_view kUnsupportedVersionPrefix = "Unsupported CLI version: ";
		std::string message;
		message.reserve(kUnsupportedVersionPrefix.size() + trimmed_version.size());
		message.append(kUnsupportedVersionPrefix);
		message.append(trimmed_version);
		return FailProviderCliInstall(error_out, std::move(message));
	}
	const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, execution_host_id);
	if (host == nullptr || !IsReadyCliHost(*host))
		return FailProviderCliInstall(error_out, "The selected SSH helper is unavailable; reconnect it and check again.");
	if (!ProviderCliLaunchBlockReason(app, resolved.provider_id, host->id).empty())
		return FailProviderCliInstall(error_out, "This provider CLI install is already running.");
	if (app.runtime_cli_version_check_task.running && app.runtime_cli_version_provider_id == resolved.provider_id &&
	    app.runtime_cli_version_check_task.execution_host.id == host->id)
		return FailProviderCliInstall(error_out, "This provider CLI version check is already running.");

	uam::CliProviderVersionState& provider_state = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(resolved.provider_id, host->id)];
	if (host->id != "local" && (!provider_state.checked || provider_state.installed_version.empty() ||
	    !uam::execution_hosts::SameConnection(provider_state.execution_host, *host)))
		return FailProviderCliInstall(error_out, "Check this machine's installed CLI version before updating.");
	if (host->id != "local" && provider_state.install_method != "npm" && provider_state.install_method != "homebrew-formula" &&
	    provider_state.install_method != "homebrew-cask" && provider_state.install_method != "winget")
		return FailProviderCliInstall(error_out, "Could not tell how this CLI was installed; update it with its own installer.");
	const bool local_unknown = host->id == uam::execution_hosts::kLocalHostId && provider_state.install_method == "unknown";
	if (local_unknown && provider_state.installed_version.empty())
		return FailProviderCliInstall(error_out, "Check this computer's installed CLI version before updating.");
	// npm would add a second copy beside this CLI, so only its own updater may run, and only once the user confirmed it.
	if (local_unknown && (!use_own_updater || resolved.policy->self_update_command.empty()))
		return FailProviderCliInstall(error_out, "This CLI did not come from npm; update it with its own installer.");
	if (use_own_updater && !local_unknown)
		return FailProviderCliInstall(error_out, "This CLI's installation changed, so no update was started; check it again.");
	// Cached process activity can be stale. RunCliCommand checks current activity before installing.
	if (host->id != "local" &&
	    (provider_state.install_method != InstallMethodFromProbeOutput(provider_state.raw_output) ||
	     !ValidateRemoteInstallIdentity(provider_state.raw_output, provider_state.raw_output, host->platform, error_out)))
		return FailProviderCliInstall(error_out, "Check this machine's CLI installation again before updating.");
	for (const auto& [key, task] : app.runtime_cli_install_tasks)
	{
		const auto installed = app.runtime_cli_versions_by_provider_id.find(key);
		if (!use_own_updater && task.running && task.execution_host.id == host->id && installed != app.runtime_cli_versions_by_provider_id.end() &&
		    InstallManager(installed->second.install_method) == InstallManager(provider_state.install_method))
			return FailProviderCliInstall(error_out, "This machine's package manager is updating another provider; retry when it finishes.");
	}
	// Homebrew and a CLI's own updater move to their current release; they do not install the requested pin.
	const std::string_view install_version = use_own_updater || InstallManager(provider_state.install_method) == "homebrew"
	    ? std::string_view(kLatestVersion) : trimmed_version;
	const std::string requested_minimum = install_version == kLatestVersion && trimmed_version != kLatestVersion
	    ? std::string(trimmed_version) : std::string{};
	const std::string command = BuildInstallCommand(*resolved.policy, install_version, provider_state.install_method);
	if (command.empty())
	{
		return FailProviderCliInstall(error_out, "Provider CLI installs are not supported for this provider.");
	}

	if (host->id != "local" && BuildRemoteCliCommandArgv(*host, command, true, InstallManager(provider_state.install_method)).empty())
		return FailProviderCliInstall(error_out, "CLI update elevation only supports npm on Linux SSH hosts; turn it off for this installer.");

	const auto blocking = ProviderCliBlockingChatIds(app, resolved.provider_id, host->id);
	if (!blocking.empty())
	{
		if (!stop_sessions) return FailProviderCliInstall(error_out, "Provider sessions are running; stop them and retry the update.");
		app.pending_cli_updates[CliProviderVersionStateKey(resolved.provider_id, host->id)] =
		    {resolved.provider_id, std::string(trimmed_version), *host, std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() + 30.0, use_own_updater};
		provider_state.provider_id = resolved.provider_id;
		provider_state.execution_host = *host;
		provider_state.selected_version.assign(install_version);
		provider_state.requested_minimum_version.assign(requested_minimum);
		provider_state.last_install_status = "running";
		provider_state.install_attempt = ++app.runtime_cli_install_attempts;
		provider_state.message = "Stopping provider sessions before installing the update.";
		provider_state.install_output = allow_interactive_elevation ? std::string(kInteractiveConsentMarker) : "";
		for (const std::string& chat_id : blocking)
		{
			(void)uam::StopAcpSession(app, chat_id, uam::AcpStopPurpose::ProviderUpdate);
			if (auto* terminal = uam::FindCliTerminalForChat(app, chat_id))
			{
				terminal->should_launch = false;
				uam::StopCliTerminal(*terminal, false, uam::CliTerminalStopMode::Graceful);
			}
		}
		return true;
	}

	provider_state.provider_id = resolved.provider_id;
	provider_state.execution_host = *host;
	provider_state.selected_version.assign(install_version);
	provider_state.requested_minimum_version.assign(requested_minimum);
	provider_state.install_command = command;
	provider_state.install_output.clear();
	provider_state.last_install_status = "running";
	provider_state.install_attempt = ++app.runtime_cli_install_attempts;
	if (prepare_only) return true;
	StartAsyncCommandTask(app.runtime_cli_install_tasks[CliProviderVersionStateKey(resolved.provider_id, host->id)], *host, resolved.provider_id, command, true, kProviderCliInstallTimeoutMs, provider_state.raw_output, InstallManager(provider_state.install_method), {}, allow_interactive_elevation);
	app.status_line = ProviderTitleMessage("Running ", ProviderTitle(app, resolved.provider_id), " install command...");
	return true;
}

std::string BuildBulkNpmInstallCommand(const std::vector<std::pair<std::string, std::string>>& targets)
{
	std::string command = "npm install -g";
	std::unordered_set<std::string> seen;
	for (const auto& [provider, version] : targets)
	{
		const std::string id = uam::provider_ids::CanonicalCliProviderLookupId(provider);
		if (!seen.insert(id).second || !ProviderCliCompatibilityService().IsSupportedVersionForProvider(id, version)) return {};
		const std::string package = GetNpmPackageNameForProvider(id);
		if (package.empty()) return {};
		command += " " + package + "@" + std::string(uam::strings::TrimAsciiView(version));
	}
	return targets.empty() ? "" : command;
}

std::string BuildBulkHomebrewUpgradeCommand(const std::vector<std::pair<std::string, std::string>>& targets)
{
	std::string packages;
	bool all_casks = true;
	bool all_formulas = true;
	std::unordered_set<std::string> seen;
	for (const auto& [provider, method] : targets)
	{
		const std::string id = uam::provider_ids::CanonicalCliProviderLookupId(provider);
		const ProviderCliPolicy* policy = FindProviderCliPolicy(id);
		if (!seen.insert(id).second || !policy || policy->homebrew_package.empty() ||
		    (method != "homebrew-cask" && method != "homebrew-formula")) return {};
		packages += " " + std::string(policy->homebrew_package);
		all_casks = all_casks && method == "homebrew-cask";
		all_formulas = all_formulas && method == "homebrew-formula";
	}
	if (targets.empty()) return {};
	return "brew upgrade" + std::string(all_casks ? " --cask" : all_formulas ? " --formula" : "") + packages;
}

void ProviderCliCompatibilityService::StartInstallProviderVersions(uam::AppState& app,
    const std::vector<std::tuple<std::string, std::string, std::string>>& targets, bool allow_interactive_elevation) const
{
	std::unordered_map<std::string, std::vector<std::string>> groups;
	for (const auto& [provider, version, host_id] : targets)
	{
		// Updates never offers a provider disabled on that computer; this keeps automatic and Install-all requests from updating it.
		if (!uam::provider_availability::IsEnabled(app.settings, provider, host_id)) continue;
		std::string error;
		if (!StartInstallProviderVersion(app, provider, version, &error, host_id, false, true, allow_interactive_elevation))
		{
			uam::CliProviderVersionState& state = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider, host_id)];
			state.provider_id = uam::provider_ids::CanonicalCliProviderLookupId(provider);
			if (const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, host_id)) state.execution_host = *host;
			state.last_install_status = "failed";
			state.install_attempt = ++app.runtime_cli_install_attempts;
			state.message = error;
			continue;
		}
		const std::string key = CliProviderVersionStateKey(provider, host_id);
		const uam::CliProviderVersionState& state = app.runtime_cli_versions_by_provider_id.at(key);
		const std::string manager = InstallManager(state.install_method);
		// Winget owns individual installer jobs; npm and brew share one mutable prefix.
		groups[state.execution_host.id + "/" + manager + (manager == "winget" ? "/" + state.provider_id : "")].push_back(key);
	}
	for (const auto& [group_id, keys] : groups)
	{
		std::vector<std::pair<std::string, std::string>> packages;
		std::vector<std::pair<std::string, std::string>> methods;
		std::vector<std::pair<std::string, std::string>> probes;
		for (const std::string& key : keys)
		{
			uam::CliProviderVersionState& state = app.runtime_cli_versions_by_provider_id.at(key);
			packages.emplace_back(state.provider_id, state.selected_version);
			methods.emplace_back(state.provider_id, state.install_method);
			if (key != keys.front()) probes.emplace_back(state.provider_id, state.raw_output);
			state.verify_failed_install = keys.size() > 1;
		}
		uam::CliProviderVersionState& leader_state = app.runtime_cli_versions_by_provider_id.at(keys.front());
		const std::string manager = InstallManager(leader_state.install_method);
		const std::string command = manager == "npm" ? BuildBulkNpmInstallCommand(packages) :
		    manager == "homebrew" ? BuildBulkHomebrewUpgradeCommand(methods) : leader_state.install_command;
		uam::AsyncCommandTask& leader = app.runtime_cli_install_tasks[keys.front()];
		StartAsyncCommandTask(leader, leader_state.execution_host, leader_state.provider_id, command, true,
		    kProviderCliInstallTimeoutMs, leader_state.raw_output, manager, probes, allow_interactive_elevation);
		for (std::size_t index = 1; index < keys.size(); ++index)
		{
			uam::AsyncCommandTask& task = app.runtime_cli_install_tasks[keys[index]];
			task.running = true;
			task.allow_interactive_elevation = leader.allow_interactive_elevation;
			task.execution_host = leader.execution_host;
			task.command_preview = command;
			task.state = leader.state;
		}
	}
}

void ProviderCliCompatibilityService::Poll(uam::AppState& app) const
{
	const auto host_matches = [&app](const ExecutionHost& captured)
	{
		const ExecutionHost* current = uam::execution_hosts::Find(app.settings.execution_hosts, captured.id);
		return current != nullptr && uam::execution_hosts::SameConnection(captured, *current);
	};
	const auto apply_remote_health = [&app](const ExecutionHost& captured,
	    const std::optional<bool>& connected)
	{
		if (captured.id == uam::execution_hosts::kLocalHostId || !connected) return;
		auto current = std::ranges::find_if(app.settings.execution_hosts,
		    [&captured](const ExecutionHost& host) { return host.id == captured.id; });
		if (current == app.settings.execution_hosts.end()) return;
		const ExecutionHost previous = *current;
		if (uam::execution_hosts::ApplyHealthObservation(*current, captured, *connected,
		        uam::time::IsoUtcTimestampNow()) && *current != previous)
			app.remote_host_health_changed = true;
	};
	std::erase_if(app.runtime_cli_versions_by_provider_id, [&host_matches](const auto& entry)
	{
		return entry.second.execution_host.id != uam::execution_hosts::kLocalHostId &&
		       !host_matches(entry.second.execution_host);
	});
	for (auto it = app.pending_cli_updates.begin(); it != app.pending_cli_updates.end();)
	{
		const std::string key = it->first;
		const uam::PendingCliUpdate pending = it->second;
		const bool stopped = ProviderCliBlockingChatIds(app, pending.provider_id, pending.execution_host.id).empty();
		if (host_matches(pending.execution_host) && !stopped && std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() < pending.deadline) { ++it; continue; }
		it = app.pending_cli_updates.erase(it);
		std::string error;
		if (!host_matches(pending.execution_host)) error = "Machine configuration changed; check its CLI version again.";
		else if (!stopped) error = "Could not confirm provider sessions stopped, so the update was not installed.";
		else if (StartInstallProviderVersion(app, pending.provider_id, pending.version, &error, pending.execution_host.id, false, false,
		    app.runtime_cli_versions_by_provider_id[key].install_output == kInteractiveConsentMarker, pending.use_own_updater)) continue;
		auto& state = app.runtime_cli_versions_by_provider_id[key];
		state.last_install_status = "failed";
		state.message = error;
	}

	std::string output;

	const ExecutionHost check_host = app.runtime_cli_version_check_task.execution_host;
	std::optional<bool> check_connected;
	if (TryConsumeAsyncCommandTaskOutput(app.runtime_cli_version_check_task, output, &check_connected))
	{
		app.runtime_cli_version_check_background = false;
		apply_remote_health(check_host, check_connected);
		const std::string provider_id = uam::provider_ids::CanonicalCliProviderLookupId(app.runtime_cli_version_provider_id);
		if (host_matches(check_host))
		{
			uam::CliProviderVersionState& provider_state = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider_id, check_host.id)];
			const bool interactive_verification = provider_state.last_install_status == "awaiting-verification";
			const std::string previous_probe = provider_state.raw_output;
			const bool confirmed_missing = ProbeConfirmsMissingCli(output);
			// With no CLI on this computer there is no copy to duplicate, so a first install may use npm.
			provider_state.install_method = confirmed_missing && check_host.id == uam::execution_hosts::kLocalHostId ? "npm" : InstallMethodFromProbeOutput(output);
			const std::string probe_output = output;
			output = StripProbePathLine(std::move(output));
			provider_state.checked = true;
			provider_state.raw_output = check_host.id == "local" ? output : probe_output;
			provider_state.installed_version.clear();
			provider_state.supported = false;

			const bool command_failed = OutputIndicatesCommandFailure(output);

			const std::optional<std::string> parsed = command_failed ? std::nullopt : ExtractSemverVersion(output);
			const bool requested_minimum_unmet = parsed && !provider_state.requested_minimum_version.empty() &&
			    !SemverAtLeast(*parsed, provider_state.requested_minimum_version);
			const std::string minimum_version_error = requested_minimum_unmet
			    ? "The installer finished, but the requested minimum version " + provider_state.requested_minimum_version + " was not installed." : "";

			if (command_failed && !confirmed_missing)
			{
				provider_state.message = ProviderTitleMessage("Could not check ", ProviderTitle(app, provider_id), " version.");
			}
			else if (parsed)
			{
				provider_state.installed_version = *parsed;
				const bool minimum_verification_failed = !interactive_verification && provider_state.selected_version == "latest" &&
				    !provider_state.install_output.empty() && provider_state.last_install_status == "succeeded" && requested_minimum_unmet;
				if (minimum_verification_failed)
				{
					provider_state.last_install_status = "failed";
					provider_state.install_output += "\n" + minimum_version_error;
				}
				if (!interactive_verification && provider_state.selected_version != "latest" && !provider_state.install_output.empty())
				{
					if (provider_state.installed_version == provider_state.selected_version) provider_state.last_install_status = "succeeded";
					else if (provider_state.last_install_status == "succeeded")
					{
						provider_state.last_install_status = "failed";
						provider_state.install_output += "\nThe installer finished, but the selected version was not installed.";
					}
				}

				const std::string compatibility = CompatibilityStatusForProvider(provider_id, provider_state.installed_version);
				provider_state.supported = compatibility != "known-incompatible" && compatibility != "unavailable";

				if (compatibility == "verified")
				{
					provider_state.message = ProviderTitleMessage("Installed ", ProviderTitle(app, provider_id), " version matches UAM's last verified build.");
				}
				else if (compatibility == "untested-newer")
				{
					provider_state.message = ProviderTitleMessage("Installed ", ProviderTitle(app, provider_id), " version is newer than UAM's last verified build; it remains available for use.");
				}
				else if (compatibility == "untested")
				{
					provider_state.message = ProviderTitleMessage("Installed ", ProviderTitle(app, provider_id), " version has not been verified by this UAM build; it remains available for use.");
				}
				else if (compatibility == "provider-managed")
				{
					provider_state.message = ProviderTitleMessage("Installed ", ProviderTitle(app, provider_id), " compatibility is managed by the provider.");
				}
				else
				{
					provider_state.message = ProviderTitleMessage("Installed ", ProviderTitle(app, provider_id), " version is known to be incompatible with this UAM build.");
				}
				const ProviderCliPolicy& policy = ResolveProviderCliPolicy(provider_id).policy;
				if (policy.protocol_version_refusal != nullptr)
					if (std::string refusal = policy.protocol_version_refusal(provider_state.installed_version); !refusal.empty()) provider_state.message = std::move(refusal);
				if (minimum_verification_failed) provider_state.message = minimum_version_error;
			}
			else
			{
				provider_state.message = UnparsedVersionOutputMessage(ProviderTitle(app, provider_id), output);
			}
			if (interactive_verification)
			{
				const std::size_t nonce_end = provider_state.install_output.find('\n', kInteractiveInstallMarker.size());
				const std::string nonce = provider_state.install_output.starts_with(kInteractiveInstallMarker)
				    ? provider_state.install_output.substr(kInteractiveInstallMarker.size(), nonce_end - kInteractiveInstallMarker.size()) : "";
				const std::string completion = std::string(uam::remote::kCliMaintenanceMarker) + "completed " + nonce + " ";
				std::optional<int> receipt_status;
				if (!nonce.empty() && probe_output.starts_with(completion))
				{
					const std::string_view code = std::string_view(probe_output).substr(completion.size(), probe_output.find('\n') - completion.size());
					int exit_code = -1;
					const auto [end, error] = std::from_chars(code.data(), code.data() + code.size(), exit_code);
					if (error == std::errc{} && end == code.data() + code.size() && exit_code >= 0 && exit_code <= 255) receipt_status = exit_code;
				}
				std::string identity_error;
				if (receipt_status && *receipt_status != 0)
				{
					provider_state.last_install_status = "failed";
					provider_state.message = "The terminal update failed; review its output in the terminal.";
				}
				else if (receipt_status == 0 && parsed && !requested_minimum_unmet &&
				    ValidateRemoteInstallProbe(previous_probe, probe_output, check_host.platform, &identity_error) &&
				    (provider_state.selected_version == "latest" || *parsed == provider_state.selected_version))
				{
					provider_state.last_install_status = "succeeded";
					provider_state.message = "Update verified on this host.";
				}
				else if (receipt_status == 0 && parsed && requested_minimum_unmet &&
				    ValidateRemoteInstallProbe(previous_probe, probe_output, check_host.platform, &identity_error))
				{
					provider_state.last_install_status = "failed";
					provider_state.message = minimum_version_error;
					provider_state.install_output += "\n" + minimum_version_error;
				}
				else
				{
					provider_state.raw_output = previous_probe;
					provider_state.message = "Update not verified; finish it in the terminal and check this host again.";
				}
			}
			provider_state.check_error = (command_failed || !parsed) && !confirmed_missing ? provider_state.message : "";
		}

		while (const std::optional<std::pair<std::string, std::string>> target = TakeQueuedVersionCheck(app))
		{
			const auto queued = app.runtime_cli_versions_by_provider_id.find(CliProviderVersionStateKey(target->first, target->second));
			if (queued == app.runtime_cli_versions_by_provider_id.end() || !host_matches(queued->second.execution_host) ||
			    !uam::provider_availability::IsEnabled(app.settings, target->first, target->second)) continue;
			StartProviderVersionCheck(app, target->first, true, target->second);
		}
	}

	for (auto& [key, task] : app.runtime_cli_install_tasks)
	{
		const ExecutionHost install_host = task.execution_host;
		const bool interactive_allowed = task.allow_interactive_elevation;
		const std::string install_command = task.command_preview;
		const std::shared_ptr<AsyncProcessTaskState> original_state = task.state;
		std::optional<bool> install_connected;
		if (TryConsumeAsyncCommandTaskOutput(task, output, &install_connected))
		{
			apply_remote_health(install_host, install_connected);
			if (!host_matches(install_host))
			{
				app.status_line = "Machine configuration changed; check its CLI version again.";
				continue;
			}
			const std::string provider_id = key.substr(key.find_last_of('/') == std::string::npos ? 0 : key.find_last_of('/') + 1);
			uam::CliProviderVersionState& provider_state = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider_id, install_host.id)];
			if (interactive_allowed && output == kInteractivePreparedMarker && install_host.cli_updates_as_admin && install_host.platform == "linux")
			{
				std::vector<std::pair<std::string, std::string>> probes;
				probes.emplace_back(provider_id, provider_state.raw_output);
				for (const auto& [other_key, other_task] : app.runtime_cli_install_tasks)
				{
					if (other_key == key || other_task.state != original_state) continue;
					const auto other = app.runtime_cli_versions_by_provider_id.find(other_key);
					if (other != app.runtime_cli_versions_by_provider_id.end() && host_matches(other->second.execution_host))
						probes.emplace_back(other->second.provider_id, other->second.raw_output);
				}
				const std::string nonce = PlatformServicesFactory::Instance().process_service.GenerateUuid();
				const std::string script = BuildLinuxNpmMaintenanceScript(install_command, probes, nonce, true, true);
				const std::vector<std::string> terminal = script.empty() ? std::vector<std::string>{} :
				    uam::remote::BuildRemoteTerminalSshArgv(install_host.ssh_alias, install_host.platform,
				        install_host.runner_version, std::filesystem::path("/"), {"sh", "-lc", script}, install_host.runner_directory);
				if (terminal.empty()) output = std::string(kCommandFailurePrefix) + "The native update command could not be validated.";
				else
				{
					task.running = true;
					task.allow_interactive_elevation = true;
					task.execution_host = install_host;
					task.command_preview = install_command;
					task.state = std::make_shared<AsyncProcessTaskState>();
					const std::shared_ptr<AsyncProcessTaskState> launch_state = task.state;
					task.worker = std::make_unique<std::jthread>([terminal, nonce, launch_state, powershell = app.settings.windows_powershell](std::stop_token stop)
					{
						if (stop.stop_requested())
						{
							launch_state->result.canceled = true;
							launch_state->result.output = std::string(kCommandFailurePrefix) + "The native update terminal launch was canceled.";
						}
						else if (PlatformServicesFactory::Instance().process_service.LaunchTerminalCommand(terminal, &launch_state->result.error, powershell))
						{
							launch_state->result.ok = true;
							launch_state->result.exit_code = 0;
							launch_state->result.output = std::string(kInteractiveInstallMarker) + nonce + "\nComplete the update in the terminal, then check this host's CLI version.";
						}
						else launch_state->result.output = std::string(kCommandFailurePrefix) + "The native update terminal could not be opened." + (launch_state->result.error.empty() ? "" : " " + launch_state->result.error);
						launch_state->completed.store(true, std::memory_order_release);
					});
					for (auto& [other_key, other_task] : app.runtime_cli_install_tasks)
					{
						if (other_key != key && other_task.state == original_state)
						{
							other_task.running = true;
							other_task.allow_interactive_elevation = true;
							other_task.state = launch_state;
						}
					}
					continue;
				}
			}
			if (!interactive_allowed && (output.starts_with(kInteractivePreparedMarker) || output.starts_with(kInteractiveInstallMarker)))
				output = std::string(kCommandFailurePrefix) + "The installer returned an unexpected maintenance status.";
			provider_state.install_output = output;

			if (interactive_allowed && output.starts_with(kInteractiveInstallMarker))
			{
				provider_state.last_install_status = "awaiting-verification";
				provider_state.message = "Complete the update in the terminal, then check this host's CLI version.";
				app.status_line = provider_state.message;
				continue;
			}
			if (OutputIndicatesCommandFailure(output))
			{
				app.status_line = "Provider CLI update command failed; review its output in Updates.";
				provider_state.message = "Update command failed.";
				provider_state.last_install_status = "failed";
				if (provider_state.verify_failed_install) app.runtime_cli_version_check_queue.emplace_back(provider_id, install_host.id);
			}
			else
			{
				app.status_line = "Provider CLI update completed; rechecking the installed version.";
				provider_state.message = app.status_line;
				provider_state.last_install_status = "succeeded";
				app.runtime_cli_version_check_queue.emplace_back(provider_id, install_host.id);
			}
		}
	}
	while (const std::optional<std::pair<std::string, std::string>> target = TakeQueuedVersionCheck(app))
		StartProviderVersionCheck(app, target->first, true, target->second);

}

std::vector<CliProviderVersionOption> ProviderCliCompatibilityService::SupportedVersionsForProvider(std::string_view provider_id) const
{
	const ResolvedProviderCliPolicy resolved = ResolveProviderCliPolicy(provider_id);
	std::vector<CliProviderVersionOption> versions;
	if (resolved.policy.preferred_version != nullptr)
	{
		versions.reserve(resolved.policy.fallback_version == nullptr ? 1 : 2);
		versions.push_back({resolved.policy.preferred_version, true});
	}
	if (resolved.policy.fallback_version != nullptr)
	{
		const bool duplicate = resolved.policy.preferred_version != nullptr && std::string_view(resolved.policy.fallback_version) == std::string_view(resolved.policy.preferred_version);
		if (!duplicate)
		{
			versions.push_back({resolved.policy.fallback_version, false});
		}
	}
	return versions;
}

std::string ProviderCliCompatibilityService::PreferredVersionForProvider(std::string_view provider_id) const
{
	const ResolvedProviderCliPolicy resolved = ResolveProviderCliPolicy(provider_id);
	return resolved.policy.preferred_version == nullptr ? std::string() : std::string(resolved.policy.preferred_version);
}

bool ProviderCliCompatibilityService::IsSupportedVersionForProvider(std::string_view provider_id, std::string_view version) const
{
	const ResolvedProviderCliPolicy resolved = ResolveProviderCliPolicy(provider_id);
	std::string_view trimmed_version = uam::strings::TrimAsciiView(version);
	if (resolved.policy.provider_id.empty() || !IsSafeVersionToken(trimmed_version))
	{
		return false;
	}

	switch (resolved.policy.version_policy)
	{
		case ProviderCliVersionPolicy::MinimumSemver:
			return trimmed_version == kLatestVersion || (resolved.policy.minimum_version != nullptr && SemverAtLeast(trimmed_version, resolved.policy.minimum_version));
		case ProviderCliVersionPolicy::AnySafeToken:
			return true;
	}
	return false;
}

std::string ProviderCliCompatibilityService::CompatibilityStatusForProvider(std::string_view provider_id, std::string_view version) const
{
	const ResolvedProviderCliPolicy resolved = ResolveProviderCliPolicy(provider_id);
	const std::string_view trimmed_version = uam::strings::TrimAsciiView(version);
	if (trimmed_version.empty())
	{
		return "unavailable";
	}
	if (resolved.policy.provider_managed)
	{
		return "provider-managed";
	}
	if (!IsSupportedVersionForProvider(resolved.provider_id, trimmed_version))
	{
		return "known-incompatible";
	}
	if (resolved.policy.fallback_version == nullptr)
	{
		return "untested";
	}
	if (trimmed_version == resolved.policy.fallback_version || (resolved.policy.verified_protocol_version != nullptr && resolved.policy.verified_protocol_version(trimmed_version)))
	{
		return "verified";
	}
	return SemverAtLeast(trimmed_version, resolved.policy.fallback_version) ? "untested-newer" : "untested";
}

std::string ProviderCliCompatibilityService::VerifiedVersionForProvider(std::string_view provider_id) const
{
	const ResolvedProviderCliPolicy resolved = ResolveProviderCliPolicy(provider_id);
	return resolved.policy.fallback_version == nullptr ? std::string() : std::string(resolved.policy.fallback_version);
}

std::string ProviderCliCompatibilityService::VerifiedAtForProvider(std::string_view provider_id) const
{
	const ProviderCliPolicy& policy = ResolveProviderCliPolicy(provider_id).policy;
	return policy.fallback_version == nullptr || policy.verified_at == nullptr ? std::string() : std::string(policy.verified_at);
}



std::string ProviderCliCompatibilityService::VersionProbeCommandForProvider(std::string_view provider_id) const
{
	return std::string(ResolveProviderCliPolicy(provider_id).policy.version_probe_command);
}

std::string ProviderCliCompatibilityService::InstallCommandForProviderVersion(std::string_view provider_id, std::string_view version) const
{
	const OptionalProviderCliPolicy resolved = ResolveKnownProviderCliPolicy(provider_id);
	std::string_view trimmed_version = uam::strings::TrimAsciiView(version);
	if (resolved.policy == nullptr || !IsSupportedVersionForProvider(resolved.provider_id, trimmed_version))
	{
		return "";
	}
	return BuildNpmGlobalInstallCommand(resolved.policy->npm_package, trimmed_version);
}

std::string BuildCliProviderVersionProbeCommandForTests(std::string_view provider_id)
{
	return ProviderCliCompatibilityService().VersionProbeCommandForProvider(provider_id);
}

std::string BuildCliProviderInstallCommandForTests(std::string_view provider_id, std::string_view version)
{
	return ProviderCliCompatibilityService().InstallCommandForProviderVersion(provider_id, version);
}

std::string BuildCliProviderInstallCommandForMethodForTests(std::string_view provider_id, std::string_view version, std::string_view install_method)
{
	const OptionalProviderCliPolicy resolved = ResolveKnownProviderCliPolicy(provider_id);
	const std::string_view trimmed_version = uam::strings::TrimAsciiView(version);
	if (resolved.policy == nullptr || !ProviderCliCompatibilityService().IsSupportedVersionForProvider(resolved.provider_id, trimmed_version))
	{
		return "";
	}
	return BuildInstallCommand(*resolved.policy, trimmed_version, install_method);
}

std::string ExtractCliProviderSemverVersionForTests(std::string_view output)
{
	const std::optional<std::string> parsed = ExtractSemverVersion(output);
	return parsed.value_or("");
}

std::string StripProviderCliProbeMarkers(std::string output)
{
	// Display only: the stored install output keeps the interactive-update markers, which carry the update nonce.
	return EraseMarkerLines(StripProbePathLine(std::move(output)), {kInteractiveInstallMarker, kInteractivePreparedMarker, kInteractiveConsentMarker});
}

std::string ExtractCliProviderInstallMethodForTests(std::string_view output)
{
	return InstallMethodFromProbeOutput(output);
}

bool CliProviderVersionOutputIndicatesMissingCommandForTests(std::string_view output)
{
	return OutputIndicatesCommandMissing(output);
}

bool ProviderCliInstallBlockedByActiveRuntimeForTests(const uam::AppState& app, std::string_view provider_id)
{
	return ProviderHasActiveRuntimeWork(app, provider_id);
}

std::string GetNpmPackageNameForProvider(std::string_view provider_id)
{
	if (const ProviderCliPolicy* policy = FindProviderCliPolicy(provider_id))
	{
		return std::string(policy->npm_package);
	}
	return "";
}

bool ValidateRemoteCliInstallProbeForTests(std::string_view previous, std::string_view current, std::string_view platform, std::string* error)
{
	return ValidateRemoteInstallProbe(previous, current, platform, error);
}

std::string BuildInstallAwareCliProbeForTests(std::string_view provider_id, std::string_view platform)
{
	return BuildInstallAwareProbeCommand(ResolveProviderCliPolicy(provider_id).policy, platform);
}

std::vector<std::string> BuildRemoteCliCommandArgv(const ExecutionHost& host, const std::string& command, bool installing, std::string_view install_manager)
{
	if (installing && host.cli_updates_as_admin)
	{
		if (host.transport != "ssh" || host.platform != "linux" || install_manager != "npm" || !command.starts_with("npm install -g ")) return {};
		// Background SSH commands cannot collect a sudo password; never fall back to an unelevated install.
		return {"sh", "-lc", "command -v sudo >/dev/null 2>&1 || { echo 'sudo is unavailable on this host.' >&2; exit 1; }; "
		    "uam_update_prefix=$(npm prefix -g) || exit $?; "
		    "case \"$uam_update_prefix\" in /*) ;; *) echo 'Could not identify the existing npm installation prefix.' >&2; exit 1;; esac; "
		    "exec sudo -n -- npm --prefix \"$uam_update_prefix\" " + command.substr(4)};
	}
	return host.platform == "windows"
	    ? std::vector<std::string>{"cmd.exe", "/d", "/s", "/c", command}
	    : std::vector<std::string>{"sh", "-lc", command};
}

std::string BuildLinuxNpmMaintenanceScript(const std::string& command,
    const std::vector<std::pair<std::string, std::string>>& probes,
    std::string_view nonce, bool elevated, bool interactive)
{
	if (!command.starts_with("npm install -g ") || probes.empty() || (interactive && !elevated)) return {};
	std::string checks;
	std::string prefix;
	std::vector<std::pair<std::string, std::string>> targets;
	std::string_view packages(command);
	packages.remove_prefix(std::string_view("npm install -g ").size());
	for (std::size_t index = 0; index < probes.size(); ++index)
	{
		const std::size_t space = packages.find(' ');
		const std::string_view package = packages.substr(0, space);
		const auto selected = std::ranges::find_if(probes, [package](const auto& probe)
		{
			const ProviderCliPolicy* policy = FindProviderCliPolicy(probe.first);
			return policy != nullptr && !policy->npm_package.empty() && package.starts_with(std::string(policy->npm_package) + "@");
		});
		if (selected == probes.end()) return {};
		const auto& [provider, previous] = *selected;
		const ProviderCliPolicy* policy = FindProviderCliPolicy(provider);
		if (policy == nullptr || policy->npm_package.empty() || InstallMethodFromProbeOutput(previous) != "npm") return {};
		const std::string_view identity = ProbeIdentity(previous);
		if (identity.size() > 8192 || std::ranges::any_of(identity, [](unsigned char character) { return character < 0x20 || character == 0x7f; })) return {};
		const std::size_t separator = identity.find('|');
		const std::string suffix = "/bin/" + std::string(policy->executable_name);
		if (separator == std::string_view::npos || !identity.substr(0, separator).ends_with(suffix)) return {};
		const std::string selected_prefix(identity.substr(0, separator - suffix.size()));
		if (!uam::execution_hosts::IsAbsoluteRemotePath("linux", selected_prefix) || (!prefix.empty() && prefix != selected_prefix)) return {};
		prefix = selected_prefix;
		const std::string package_prefix = std::string(policy->npm_package) + "@";
		if (!package.starts_with(package_prefix)) return {};
		targets.emplace_back(provider, package.substr(package_prefix.size()));
		packages = space == std::string_view::npos ? std::string_view{} : packages.substr(space + 1);
		checks += "uam_probe=$(sh -c " + uam::remote::LinuxCliMaintenanceArgument(BuildInstallAwareProbeCommand(*policy, "linux")) + ") || exit 74; "
		    "uam_identity=$(printf '%s\\n' \"$uam_probe\" | sed -n 's/^\\[UAM CLI PATH\\] //p'); "
		    "uam_running=$(printf '%s\\n' \"$uam_probe\" | sed -n 's/^\\[UAM CLI RUNNING\\] //p'); "
		    "test \"$uam_identity\" = " + uam::remote::LinuxCliMaintenanceArgument(identity) + " && test \"$uam_running\" = 0 || "
		    "{ echo 'The selected CLI changed or still has running work. No update was started.' >&2; exit 74; }; ";
	}
	if (!packages.empty() || BuildBulkNpmInstallCommand(targets) != command) return {};
	const std::string provider_checks = checks;
	checks += "uam_update_prefix=$(npm prefix -g) || exit 74; test \"$uam_update_prefix\" = " + uam::remote::LinuxCliMaintenanceArgument(prefix) +
	    " || { echo 'The selected npm prefix changed. No update was started.' >&2; exit 74; }; ";
	if (elevated)
	{
		checks += "uam_npm=$(command -v npm) || exit 74; case \"$uam_npm\" in /*) ;; *) exit 74;; esac; "
		    "uam_admin_prefix=$(sudo " + std::string(interactive ? "" : "-n ") + "-- \"$uam_npm\" prefix -g) || exit 74; "
		    "test \"$uam_admin_prefix\" = \"$uam_update_prefix\" || { echo 'Elevated npm identifies another prefix. No update was started.' >&2; exit 74; }; " + provider_checks +
		    "sudo " + std::string(interactive ? "" : "-n ") + "-- \"$uam_npm\" --prefix \"$uam_update_prefix\" " + command.substr(4);
	}
	else checks += "npm --prefix \"$uam_update_prefix\" " + command.substr(4);
	return uam::remote::WrapLinuxCliMaintenanceCommand(checks, nonce);
}
