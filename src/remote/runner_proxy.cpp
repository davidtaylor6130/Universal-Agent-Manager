#include "common/platform/child_process_priority.h"
#include "common/provider/provider_setup_location.h"
#include "common/provider/provider_setup.h"
#include "remote/runner_proxy.h"

#include "common/config/execution_host_config.h"
#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"
#include "common/utils/base64.h"
#include "common/utils/env_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/string_utils.h"
#include "common/provider/provider_native_context.h"
#include "common/provider/opencode_native_http.h"
#include "remote/runner_client.h"
#include "common/runtime/structured_framing.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <streambuf>
#include <optional>
#include <string>
#include <thread>

#ifndef UAM_REMOTE_RUNNER_VERSION
#define UAM_REMOTE_RUNNER_VERSION "development"
#endif

#if defined(__APPLE__) || defined(__linux__)
#include <fcntl.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <unistd.h>
#if defined(__APPLE__)
namespace uam::platform_macos_impl
{
	IPlatformProcessService& GetMacProcessService();
}
#else
namespace uam::platform_linux_impl
{
	IPlatformProcessService& GetLinuxProcessService();
}
#endif
#elif defined(_WIN32)
#include "common/platform/platform_services_windows_impl_internal.h"
#include <fcntl.h>
#include <io.h>
#include <windows.h>
namespace uam::platform_windows_impl
{
	IPlatformProcessService& GetWindowsProcessService();
}
#endif

namespace uam::remote
{
	namespace
	{
		bool IsControlField(std::string_view value, std::size_t max_size)
		{
			return !value.empty() && value.size() <= max_size &&
			       std::ranges::all_of(value, [](unsigned char character)
			       {
				       return std::isalnum(character) != 0 || character == '-' ||
				              character == '_' || character == '.';
			       });
		}

		IPlatformProcessService& ProxyProcessService()
		{
#if defined(__APPLE__)
			return uam::platform_macos_impl::GetMacProcessService();
#elif defined(_WIN32)
			return uam::platform_windows_impl::GetWindowsProcessService();
#else
			return uam::platform_linux_impl::GetLinuxProcessService();
#endif
		}

		struct DecodedProxySpec
		{
			std::string session_id;
			std::filesystem::path working_directory;
			std::vector<std::string> argv;
			std::vector<std::pair<std::string, std::string>> environment;
			nlohmann::json session_mcp_servers = nlohmann::json::array();
			std::string configuration_provider;
			std::filesystem::path configuration_directory;
			std::string context_provider_id;
			std::filesystem::path context_directory;
			bool attach_only = false;
			bool transient_process = false;
			uam::platform::ChildProcessClass process_class = uam::platform::ChildProcessClass::UserTurn;
			std::string delivery_token;
			std::uintmax_t delivered_stdout_cursor = 0;
			std::uintmax_t delivered_stderr_cursor = 0;
		};

#if defined(_WIN32)
		class WindowsPipeInput
		{
		  public:
			/// Appends what is waiting, one read per call. A full buffer that holds a complete line leaves the rest in the
			/// pipe until the caller has used that line; without one, no later read could complete it.
			void Drain(std::string& output)
			{
				if (m_closed || m_failed) return;
				if (output.size() >= kMaxProxyInputBytes)
				{
					m_failed = output.find('\n') == std::string::npos;
					return;
				}
				HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
				DWORD available = 0;
				if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr))
				{
					const DWORD error = GetLastError();
					m_closed = error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED;
					m_failed = !m_closed;
					return;
				}
				if (available == 0) return;
				std::array<char, 16 * 1024> buffer{};
				const DWORD requested = std::min<DWORD>(available, static_cast<DWORD>(std::min<std::size_t>(
				    buffer.size(), kMaxProxyInputBytes - output.size())));
				DWORD read = 0;
				if (!ReadFile(input, buffer.data(), requested, &read, nullptr))
				{
					const DWORD error = GetLastError();
					m_closed = error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED;
					m_failed = !m_closed;
					return;
				}
				if (read == 0) m_closed = true;
				else output.append(buffer.data(), read);
			}

			bool Closed() const { return m_closed; }
			bool Failed() const { return m_failed; }

		  private:
			bool m_closed = false;
			bool m_failed = false;
		};
#endif

		std::optional<DecodedProxySpec> DecodeProxySpec(std::string_view encoded)
		{
			std::string decoded;
			if (!uam::base64::Decode(encoded, decoded)) return std::nullopt;
			const nlohmann::json spec = nlohmann::json::parse(decoded, nullptr, false);
			if (!spec.is_object() || !spec.contains("sessionId") || !spec["sessionId"].is_string() ||
			    !spec.contains("cwd") || !spec["cwd"].is_string() || !spec.contains("argv") ||
			    !spec["argv"].is_array() || !spec.contains("environment") ||
			    !spec["environment"].is_object())
				return std::nullopt;
			DecodedProxySpec result;
			try
			{
				result.session_id = spec["sessionId"].get<std::string>();
				result.working_directory = uam::paths::PathFromUtf8(spec["cwd"].get<std::string>());
				result.argv = spec["argv"].get<std::vector<std::string>>();
				for (const auto& [name, value] : spec["environment"].items())
					result.environment.emplace_back(name, value.get<std::string>());
				result.session_mcp_servers = spec.value("sessionMcpServers", nlohmann::json::array());
				if (!result.session_mcp_servers.is_array()) return std::nullopt;
				result.configuration_provider = spec.value("configurationProvider", "");
				result.configuration_directory = uam::paths::PathFromUtf8(spec.value("configurationDirectory", ""));
				result.context_provider_id = spec.value("contextProviderId", "");
				result.context_directory = uam::paths::PathFromUtf8(spec.value("contextDirectory", ""));
				result.attach_only = spec.value("attachOnly", false);
				result.transient_process = spec.value("transientProcess", false);
				if (spec.contains("processClass") && spec["processClass"].is_string())
					result.process_class = uam::platform::ParseChildProcessClass(spec["processClass"].get_ref<const std::string&>());
				result.delivery_token = spec.value("deliveryToken", "");
				result.delivered_stdout_cursor = spec.value(
				    "deliveredStdoutCursor", static_cast<std::uintmax_t>(0));
				result.delivered_stderr_cursor = spec.value(
				    "deliveredStderrCursor", static_cast<std::uintmax_t>(0));
			}
			catch (...)
			{
				return std::nullopt;
			}
			if (result.session_id.empty() || result.argv.empty() ||
			    result.working_directory.empty())
				return std::nullopt;
			return result;
		}

		bool WriteAndAcknowledgeProcessOutput(RunnerClient& client,
		                                      const std::string& session_id,
		                                      const ProcessPollResult& polled,
		                                      std::string& error)
		{
			if (!polled.standard_output.empty())
			{
				std::cout.write(polled.standard_output.data(),
				                static_cast<std::streamsize>(polled.standard_output.size()));
				std::cout.flush();
				if (!std::cout)
				{
					error = "Remote process stdout could not be delivered.";
					return false;
				}
			}
			if (!polled.standard_error.empty())
			{
				std::cerr.write(polled.standard_error.data(),
				                static_cast<std::streamsize>(polled.standard_error.size()));
				std::cerr.flush();
				if (!std::cerr)
				{
					error = "Remote process stderr could not be delivered.";
					return false;
				}
			}
			return client.AcknowledgeProcessOutput(session_id, polled, &error);
		}


#if defined(__APPLE__) || defined(_WIN32)
		/// One tool server on one channel connection. Returns when either side fails or the owner stops the relay.
		void RunLocalMcpRelayOnce(std::stop_token stop_token, IPlatformProcessService& process_service,
		                          RunnerClient& channel, const DecodedProxySpec& spec, bool resumed, std::string& error)
		{
			// Each tool server gets its own name on the channel, so the host knows when the one it sent calls to is gone.
			std::string epoch = process_service.GenerateUuid();
			if (epoch.empty()) epoch = "relay-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
			channel.Disconnect();
			if (!channel.OpenChannel(spec.session_id, &error, true, 0, {}, epoch)) return;
			std::vector<std::pair<std::string, std::string>> environment = spec.environment;
			if (resumed) environment.emplace_back(kUamControlResumedEnvironment, "1");
			if (channel.SupportsHeldToolNotice()) environment.emplace_back(kUamControlHeldNoticeEnvironment, "1");
			uam::platform::StdioProcessPlatformFields process;
			if (!process_service.StartStdioProcess(process, spec.working_directory, spec.argv,
			                                       &error, environment))
			{
				if (error.empty()) error = "UAM control MCP could not start.";
				return;
			}
			std::array<char, 16 * 1024> buffer{};
			std::optional<std::uintmax_t> pending_input_cursor;
			bool running = true;
			while (!stop_token.stop_requested())
			{
				const std::ptrdiff_t output = process_service.ReadStdioProcessStdout(
				    process, buffer.data(), buffer.size(), &error);
				if (output > 0 && !channel.WriteChannel(
				                      spec.session_id, "desktopToRemote",
				                      std::string_view(buffer.data(), static_cast<std::size_t>(output)),
				                      &error))
					break;
				const std::ptrdiff_t diagnostics = process_service.ReadStdioProcessStderr(
				    process, buffer.data(), buffer.size(), &error);
				if (diagnostics > 0)
				{
					std::cerr.write(buffer.data(), static_cast<std::streamsize>(diagnostics));
					std::cerr.flush();
				}
				if (process.stdin_writer != nullptr && process.stdin_writer->FailureOrStall(&error))
				{
					std::cerr << error << '\n';
					break;
				}
				if (pending_input_cursor &&
				    (process.stdin_writer == nullptr || process.stdin_writer->PendingBytes() == 0))
				{
					if (!channel.AcknowledgeChannel(spec.session_id, "remoteToDesktop",
					                                *pending_input_cursor, &error)) break;
					pending_input_cursor.reset();
				}
				// Exit can precede pipe EOF. Drain once more after observing it.
				if (!running && output <= 0 && diagnostics <= 0) break;
				int exit_code = -1;
				if (running) running = !process_service.PollStdioProcessExited(process, &exit_code);
				if (!running) continue;
				if (pending_input_cursor)
				{
					// Keep draining output while input is backpressured, without replaying it.
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
					continue;
				}
				std::string input;
				std::uintmax_t input_cursor = 0;
				if (!channel.PollChannel(spec.session_id, "remoteToDesktop", input, &error,
				                         &input_cursor))
				{
					// Same tool server, new connection. The host refuses this when it already failed this server's calls.
					channel.Disconnect();
					if (!channel.OpenChannel(spec.session_id, &error, true, 0, {}, epoch)) break;
					continue;
				}
				if (!input.empty() && !process_service.WriteToStdioProcess(
				                          process, input.data(), input.size(), &error))
					break;
				if (!input.empty()) pending_input_cursor = input_cursor;
				if (output <= 0 && input.empty())
					std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
			if (running) process_service.StopStdioProcess(process, true);
			process_service.CloseStdioProcessHandles(process);
			// The channel belongs to the provider session, not this disposable relay.
			// A replacement proxy can attach and resume at the acknowledged cursors.
		}

		void RunLocalMcpRelay(std::stop_token stop_token, const std::string& ssh_alias,
		                      const std::string& platform, const std::string& version,
		                      const std::string& runner_directory,
		                      int protocol_version, DecodedProxySpec spec)
		{
			auto& process_service = ProxyProcessService();
			RunnerClient channel(process_service, SshBridgeArgv(
			                         ssh_alias, platform, version, runner_directory,
			                         protocol_version),
			                     version, protocol_version);
			// The owner stops this relay and joins it, on the UI thread in the app: no wait here may outlast the stop.
			channel.SetStopToken(stop_token);
			// ponytail: retried for as long as the owner keeps this relay, at most one SSH connect per 30 s once backed
			// off; the owner (session or proxy) ending is the bound. Add an attempt cap if idle hosts ever mind.
			std::chrono::milliseconds backoff{1000};
			bool reported = false;
			for (bool resumed = false; !stop_token.stop_requested(); resumed = true)
			{
				const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
				std::string error;
				RunLocalMcpRelayOnce(stop_token, process_service, channel, spec, resumed, error);
				if (stop_token.stop_requested()) break; // A relay its owner stopped has nothing to report.
				if (std::chrono::steady_clock::now() - started > std::chrono::minutes(1))
				{
					backoff = std::chrono::milliseconds(1000);
					reported = false;
				}
				// One line per outage: the proxy's last stderr line also settles a stop, so this must not repeat.
				if (!reported) std::cerr << "UAM tool relay stopped and is reconnecting: " << (error.empty() ? "the tool server exited." : error) << '\n';
				reported = true;
				for (std::chrono::milliseconds waited{0}; waited < backoff && !stop_token.stop_requested(); waited += std::chrono::milliseconds(100))
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
				backoff = std::min(backoff * 2, std::chrono::milliseconds(30000));
			}
		}
#endif
	}

	std::filesystem::path PackagedRunnerPath()
	{
#if defined(__APPLE__)
		std::uint32_t size = 0;
		(void)_NSGetExecutablePath(nullptr, &size);
		std::string buffer(size, '\0');
		if (_NSGetExecutablePath(buffer.data(), &size) != 0) return {};
		buffer.resize(std::char_traits<char>::length(buffer.c_str()));
		const std::filesystem::path executable = std::filesystem::weakly_canonical(buffer);
		if (executable.parent_path().filename() == "MacOS")
			return executable.parent_path().parent_path() / "Resources" / "remote" / "uam-runner";
		return executable.parent_path() / "uam-runner";
#elif defined(_WIN32)
		std::array<wchar_t, 32768> buffer{};
		const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
		if (size == 0 || size == buffer.size()) return {};
		const std::filesystem::path executable(std::wstring_view(buffer.data(), size));
		return executable.parent_path() / "remote" / "uam-runner.exe";
#else
		return {};
#endif
	}

	PackagedRunnerChecksums ReadPackagedRunnerChecksums(const std::filesystem::path& root)
	{
		PackagedRunnerChecksums values;
		if (root.empty()) return values;
		for (const char* target : {"linux-arm64", "linux-x86_64", "windows-x86_64"})
			if (const auto checksum = uam::io::ReadFirstTextFileLine(root / target / "uam-runner.sha256"))
				values[target] = uam::strings::Trim(*checksum);
		return values;
	}

	namespace
	{
		PackagedRunnerChecksums& PackagedRunnerChecksumCache()
		{
			// ponytail: packaged resources are immutable while the app runs, so read the checksums once; only tests replace them.
			static PackagedRunnerChecksums checksums = ReadPackagedRunnerChecksums(PackagedRunnerPath().parent_path());
			return checksums;
		}
	}

	std::string PackagedRunnerSha256(std::string_view platform, std::string_view architecture)
	{
		const PackagedRunnerChecksums& checksums = PackagedRunnerChecksumCache();
		const auto found = checksums.find(std::string(platform) + "-" + std::string(architecture));
		return found == checksums.end() ? std::string{} : found->second;
	}

	PackagedRunnerChecksums SetPackagedRunnerChecksumsForTesting(PackagedRunnerChecksums checksums)
	{
		return std::exchange(PackagedRunnerChecksumCache(), std::move(checksums));
	}

	std::string BuildProcessProxySpec(
	    const std::string& session_id, const std::filesystem::path& working_directory,
	    const std::vector<std::string>& argv,
	    const std::vector<std::pair<std::string, std::string>>& environment,
	    bool attach_only, const std::string& delivery_token,
	    std::uintmax_t delivered_stdout_cursor,
	    std::uintmax_t delivered_stderr_cursor, const std::string& context_provider_id,
	    const std::string& context_directory, const std::string& configuration_provider, const std::string& configuration_directory, const nlohmann::json& session_mcp_servers, bool transient_process)
	{
		nlohmann::json environment_json = nlohmann::json::object();
		for (const auto& [name, value] : environment) environment_json[name] = value;
		nlohmann::json spec{
		    {"sessionId", session_id}, {"cwd", uam::paths::Utf8PathString(working_directory)}, {"argv", argv},
		    {"environment", std::move(environment_json)}, {"attachOnly", attach_only},
		    {"transientProcess", transient_process},
		    {"deliveryToken", delivery_token},
		    {"deliveredStdoutCursor", delivered_stdout_cursor},
		    {"deliveredStderrCursor", delivered_stderr_cursor},
		    {"sessionMcpServers", session_mcp_servers}, {"configurationProvider", configuration_provider}, {"configurationDirectory", configuration_directory},
		    {"contextProviderId", context_provider_id}, {"contextDirectory", context_directory},
		};
		// Built where the provider is launched, so the scope that lowers the local proxy also lowers the remote process.
		if (const uam::platform::ChildProcessClass process_class = uam::platform::CurrentChildProcessClass(); process_class != uam::platform::ChildProcessClass::UserTurn)
			spec["processClass"] = std::string(uam::platform::ChildProcessClassName(process_class));
		return uam::base64::Encode(spec.dump());
	}

	std::vector<std::string> BuildRemoteTerminalSshArgv(
	    const std::string& ssh_alias, const std::string& platform,
	    const std::string& version, const std::filesystem::path& working_directory,
	    const std::vector<std::string>& argv, const std::string& runner_directory,
	    const std::string& launch_channel_id)
	{
		if (!uam::execution_hosts::IsSafeSshAlias(ssh_alias) || argv.empty() ||
		    (!launch_channel_id.empty() && !IsControlField(launch_channel_id, 128)) ||
		    !uam::execution_hosts::IsAbsoluteRemotePath(platform,
		        uam::paths::Utf8PathString(working_directory)))
			return {};
		if (SshBridgeArgv(ssh_alias, platform, version, runner_directory).empty()) return {};
		std::string command;
		if (platform == "linux" || platform == "macos" || platform == "Linux" ||
		    platform == "Darwin")
		{
			const std::string runner = "~/" + uam::execution_hosts::RunnerDirectory(
			    platform, runner_directory) + "/" + version + "/uam-runner";
			command = runner + " terminal " + (launch_channel_id.empty()
			    ? BuildProcessProxySpec("terminal", working_directory, argv, {})
			    : "--channel " + launch_channel_id + " --socket ~/" +
			      uam::execution_hosts::RunnerDirectory(platform, runner_directory) + "/" +
			      RunnerEndpointName(version) + ".sock");
		}
		else if (platform == "windows" || platform == "Windows")
		{
			command = "powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass "
			          "-Command \"$env:PATH = (Join-Path $HOME '.local/bin') + ';' + $env:PATH; "
			          "& (Join-Path $HOME '" + uam::execution_hosts::RunnerDirectory(
			              platform, runner_directory) + "/" + version +
			          "/uam-runner.exe') terminal " + (launch_channel_id.empty()
			              ? "'" + BuildProcessProxySpec("terminal", working_directory, argv, {}) + "'"
			              : "--channel " + launch_channel_id) + "\"";
		}
		else return {};
		return {"ssh", "-tt", "-o", "BatchMode=yes", "-o", "ClearAllForwardings=yes",
		        "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=15", "-o",
		        "ServerAliveCountMax=3", ssh_alias, std::move(command)};
	}

	std::string BuildRemoteMcpControlLine(
	    const std::string& channel_id, const std::filesystem::path& working_directory,
	    const std::vector<std::string>& argv,
	    const std::vector<std::pair<std::string, std::string>>& environment)
	{
		if (channel_id.empty() || argv.empty() || !working_directory.is_absolute()) return {};
		return std::string(kRemoteMcpControlPrefix) +
		       BuildProcessProxySpec(channel_id, working_directory, argv, environment) + "\n";
	}

	std::string BuildRemoteInputDeliveryLine(
	    std::string_view delivery_token, std::string_view delivery_id,
	    std::string_view payload)
	{
		if (!IsControlField(delivery_token, kMaxRemoteDeliveryTokenBytes) || !IsControlField(delivery_id, kMaxRemoteDeliveryIdBytes) ||
		    payload.empty() || payload.size() > kMaxRemoteInputDeliveryBytes)
			return {};
		return std::string(kRemoteInputDeliveryPrefix) + std::string(delivery_token) + " " +
		       std::string(delivery_id) + " " + uam::base64::Encode(payload) + "\n";
	}

	namespace
	{
	#if defined(__APPLE__) || defined(__linux__)
		void AddInteractiveCliPaths()
		{
			const char* home = std::getenv("HOME");
			if (home == nullptr || *home == '\0') return;
			std::string path = std::getenv("PATH") != nullptr ? std::getenv("PATH") : "/usr/bin:/bin";
			const std::filesystem::path home_path(home);
			const auto append = [&](const std::filesystem::path& directory)
			{
				std::error_code error;
				if (std::filesystem::is_directory(directory, error))
				{
					if (!path.empty()) path.push_back(':');
					path += directory.string();
				}
			};
			for (const char* relative : {".local/bin", ".npm-global/bin", ".volta/bin",
			                             ".asdf/shims", ".bun/bin", ".nvm/current/bin"})
				append(home_path / relative);
			const std::filesystem::path nvm_versions = home_path / ".nvm/versions/node";
			std::error_code error;
			for (std::filesystem::directory_iterator it(nvm_versions, error), end;
			     !error && it != end; it.increment(error))
				append(it->path() / "bin");
			(void)setenv("PATH", path.c_str(), 1);
		}
	#endif

		int RunTerminalProcessInternal(const std::string& encoded_spec, bool private_launch)
		{
			std::optional<DecodedProxySpec> spec = DecodeProxySpec(encoded_spec);
			if (!spec || (!private_launch && (!spec->environment.empty() || !spec->context_provider_id.empty() || !spec->configuration_provider.empty() || !spec->session_mcp_servers.empty())) ||
			    !spec->working_directory.is_absolute() ||
			    uam::paths::Utf8PathString(spec->working_directory).find('\0') != std::string::npos ||
			    spec->argv.front().empty()) return 2;
			if (!spec->context_provider_id.empty())
			{
				if (!spec->context_directory.is_absolute() ||
				    (!uam::provider_setup::IsManagedWorkspaceResource(spec->context_directory, "context", spec->working_directory) && !uam::provider_setup::IsHelperContextResource(spec->context_directory)) ||
				    (spec->context_provider_id != uam::provider_ids::kCodexCli && spec->context_provider_id != uam::provider_ids::kClaudeCli &&
				     spec->context_provider_id != uam::provider_ids::kOpenCodeCli && spec->context_provider_id != uam::provider_ids::kGeminiCli && spec->context_provider_id != uam::provider_ids::kCopilotCli)) return 2;
				std::string error;
				if (!uam::provider_native_context::ConfigureEnvironment(spec->context_provider_id, spec->context_directory, spec->environment, error, spec->working_directory, true, &ProxyProcessService(), &spec->argv))
				{
					std::cerr << error << "\n";
					return 70;
				}
			}
			if (!spec->configuration_directory.empty())
			{
				const std::filesystem::path& directory = spec->configuration_directory;
				if (!uam::provider_setup::IsAllowedConfigurationDirectory(directory, spec->working_directory)) return 2;
				std::string error;
				if (!uam::provider_setup::Apply(spec->configuration_provider, directory, spec->working_directory, spec->argv, spec->environment, error, spec->session_mcp_servers))
				{ std::cerr << error << '\n'; return 70; }
			}
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
			if (private_launch)
			{
#if defined(_WIN32)
				(void)uam::opencode_native::RemoveConflictingTerminalObserver(spec->argv, spec->environment, "windows");
#else
				(void)uam::opencode_native::RemoveConflictingTerminalObserver(spec->argv, spec->environment, "posix");
#endif
			}
#endif
			for (const std::string& argument : spec->argv)
				if (argument.find('\0') != std::string::npos) return 2;
			for (const std::pair<std::string, std::string>& entry : spec->environment)
				if (entry.first.empty() || entry.first.find_first_of("=\0", 0, 2) != std::string::npos ||
				    entry.second.find('\0') != std::string::npos) return 2;
#if defined(_WIN32)
			const uam::platform_windows_impl::WindowsLaunchCommand launch =
			    uam::platform_windows_impl::BuildWindowsLaunchCommand(spec->argv);
			std::wstring command = uam::platform_windows_impl::WideFromUtf8(launch.command_line);
			std::vector<wchar_t> environment;
			if (!uam::platform_windows_impl::BuildEnvironmentBlock(spec->environment, environment, nullptr))
				return 2;
			STARTUPINFOW startup{};
			startup.cb = sizeof(startup);
			startup.dwFlags = STARTF_USESTDHANDLES;
			startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
			startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
			startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
			PROCESS_INFORMATION process{};
			if (command.empty() || !CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
			    CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
			    environment.empty() ? nullptr : environment.data(), spec->working_directory.c_str(),
			    &startup, &process)) return 70;
			HANDLE job = nullptr;
			std::string job_error;
			if (!uam::platform_windows_impl::CreateKillOnCloseJobForProcess(
			        process.hProcess, &job, &job_error))
			{
				TerminateProcess(process.hProcess, 70);
				CloseHandle(process.hThread);
				CloseHandle(process.hProcess);
				return 70;
			}
			(void)ResumeThread(process.hThread);
			CloseHandle(process.hThread);
			(void)WaitForSingleObject(process.hProcess, INFINITE);
			DWORD exit_code = 70;
			(void)GetExitCodeProcess(process.hProcess, &exit_code);
			CloseHandle(process.hProcess);
			CloseHandle(job);
			return static_cast<int>(exit_code);
#elif !defined(__APPLE__) && !defined(__linux__)
			(void)encoded_spec;
			std::cerr << "Remote terminal execution is not yet available on this platform.\n";
			return 70;
#else
			if (chdir(spec->working_directory.c_str()) != 0) return 2;
			for (const std::pair<std::string, std::string>& entry : spec->environment)
				if (setenv(entry.first.c_str(), entry.second.c_str(), 1) != 0) return 70;
			AddInteractiveCliPaths();
			std::vector<char*> native_arguments;
			native_arguments.reserve(spec->argv.size() + 1);
			for (std::string& argument : spec->argv) native_arguments.push_back(argument.data());
			native_arguments.push_back(nullptr);
			execvp(native_arguments.front(), native_arguments.data());
			return 70;
#endif
		}
	}

	int RunTerminalProcess(const std::string& encoded_spec)
	{
		return RunTerminalProcessInternal(encoded_spec, false);
	}

	int RunTerminalProcessFromChannel(const std::string& channel_id,
	                                  const std::filesystem::path& socket_path)
	{
		if (!IsControlField(channel_id, 128)) return 2;
		IPlatformProcessService& service = ProxyProcessService();
		std::vector<std::string> bridge = {
		    uam::paths::Utf8PathString(service.ResolveCurrentExecutablePath()), "bridge"};
#if defined(__APPLE__) || defined(__linux__)
		if (socket_path.empty()) return 2;
		bridge.insert(bridge.end(), {"--socket", uam::paths::Utf8PathString(socket_path)});
#else
		if (!socket_path.empty()) return 2;
#endif
		RunnerClient client(service, std::move(bridge), UAM_REMOTE_RUNNER_VERSION);
		std::string encoded_spec;
		std::string error;
		const bool claimed = client.TakeChannel(channel_id, "desktopToRemote", encoded_spec, &error);
		client.Disconnect();
		if (!claimed)
		{
			// Never echo the private launch payload or retry a possibly consumed handoff.
			std::cerr << "Remote terminal launch could not be claimed; start the terminal again.\n";
			return 70;
		}
		return RunTerminalProcessInternal(encoded_spec, true);
	}

	namespace
	{
		std::string ShimErrorReply(const nlohmann::json& id, bool tool_call, std::string_view text)
		{
			nlohmann::json reply{{"jsonrpc", "2.0"}, {"id", id}};
			if (tool_call)
				reply["result"] = {{"content", nlohmann::json::array({{{"type", "text"}, {"text", nlohmann::json{{"error", text}}.dump()}}})}, {"isError", true}};
			else reply["error"] = {{"code", -32000}, {"message", text}};
			return reply.dump() + '\n';
		}

		/// Splits complete lines off `buffer`; a line that outgrows `limit` is passed through unread.
		template <typename Line, typename Raw>
		void TakeShimLines(std::string& buffer, std::string_view bytes, std::size_t limit, Line line, Raw raw)
		{
			buffer.append(bytes);
			std::size_t start = 0;
			for (std::size_t end = buffer.find('\n'); end != std::string::npos; end = buffer.find('\n', start))
			{
				line(std::string_view(buffer).substr(start, end - start));
				start = end + 1;
			}
			buffer.erase(0, start);
			if (buffer.size() > limit)
			{
				raw(buffer);
				buffer.clear();
			}
		}
	}

	std::string RemoteMcpShimFilter::FromProvider(std::string_view bytes, bool desktop_live, std::string& replies)
	{
		std::string forward;
		TakeShimLines(m_fromProvider, bytes, 512 * 1024, [&](std::string_view line)
		{
			const nlohmann::json message = nlohmann::json::parse(line, nullptr, false);
			const bool request = message.is_object() && message.contains("id") && message.contains("method") && message["method"].is_string();
			if (request)
			{
				const bool tool_call = message["method"] == "tools/call";
				if (!desktop_live)
				{
					replies += ShimErrorReply(message["id"], tool_call, "UAM desktop is not connected, so this call was not sent. Retry when UAM is open and connected to this host.");
					return;
				}
				const std::string name = tool_call && message.contains("params") && message["params"].is_object() && message["params"].contains("name") && message["params"]["name"].is_string()
				    ? message["params"]["name"].get<std::string>() : std::string{};
				// These always wait for the user. The desktop says so when it holds any other call (kUamControlHeldNotice).
				const bool card = name == "user_question" || name == "goal_create" || name == "chat_create" || name == "computer_use_request" ||
				    name == "secret_request" || name == "chat_message" || name == "handoff";
				m_pending[message["id"].dump()] = {message["id"], {}, tool_call, card, false};
			}
			// The tool server sends no reply for a call its provider cancelled, so stop waiting for one.
			else if (message.is_object() && message.value("method", nlohmann::json{}) == "notifications/cancelled" &&
			         message.contains("params") && message["params"].is_object() && message["params"].contains("requestId"))
				m_pending.erase(message["params"]["requestId"].dump());
			forward.append(line).push_back('\n');
		}, [&](const std::string& raw) { forward += raw; });
		return forward;
	}

	void RemoteMcpShimFilter::Sent(const std::string& epoch)
	{
		for (auto& [key, pending] : m_pending)
			if (!pending.sent)
			{
				pending.sent = true;
				pending.epoch = epoch;
			}
	}

	std::string RemoteMcpShimFilter::FromDesktop(std::string_view bytes)
	{
		std::string visible;
		TakeShimLines(m_fromDesktop, bytes, 1024 * 1024, [&](std::string_view line)
		{
			// The tool server writes whole JSON lines; anything else is the tail of a server that was replaced.
			const nlohmann::json message = nlohmann::json::parse(line, nullptr, false);
			if (!message.is_object()) return;
			if (message.value("method", nlohmann::json{}) == nlohmann::json(kUamControlHeldNotice))
			{
				if (message.contains("params") && message["params"].is_object() && message["params"].contains("requestId"))
					if (const auto held = m_pending.find(message["params"]["requestId"].dump()); held != m_pending.end()) held->second.card = true;
				return;
			}
			if (message.contains("id") && !message.contains("method"))
			{
				const std::string key = message["id"].dump();
				if (const auto failed = std::ranges::find(m_failed, key); failed != m_failed.end())
				{
					m_failed.erase(failed);
					return;
				}
				m_pending.erase(key);
			}
			visible.append(line).push_back('\n');
		}, [&](const std::string& raw) { visible += raw; });
		return visible;
	}

	void RemoteMcpShimFilter::Fail(const std::string& key, std::string& replies)
	{
		const Pending& pending = m_pending.at(key);
		replies += ShimErrorReply(pending.id, pending.tool_call, "The UAM desktop connection was lost before this call finished. It may not have run: check its effect before retrying.");
		m_failed.push_back(key);
		if (m_failed.size() > 256) m_failed.pop_front();
		m_pending.erase(key);
	}

	bool RemoteMcpShimFilter::Observe(bool desktop_live, const std::string& epoch, std::string& replies)
	{
		// The helper already dropped what a replaced tool server had not read, so a fence still owed for it would only
		// lock out its healthy replacement. With no earlier server named, nothing was dropped and the fence stays owed.
		// ponytail: a reopen after a lost connection still fences before the new name is known; that costs the
		// replacement one restart, and only when both the fence request and the connection failed.
		if (m_fenceOwed && !m_fenceEpoch.empty() && epoch != m_fenceEpoch) m_fenceOwed = false;
		std::vector<std::string> replaced;
		bool waiting = false, card = false;
		for (auto& [key, pending] : m_pending)
		{
			if (!pending.sent) continue;
			// Sent before any desktop attached: the first one to attach receives it.
			if (pending.epoch.empty()) pending.epoch = epoch;
			if (pending.epoch != epoch) replaced.push_back(key);
			else
			{
				waiting = true;
				card = card || pending.card;
			}
		}
		// The host already dropped what a replaced tool server had not read, so these cannot run later.
		for (const std::string& key : replaced) Fail(key, replies);
		if (desktop_live || !waiting || card) return m_fenceOwed;
		for (auto it = m_pending.begin(); it != m_pending.end();)
		{
			const std::string key = (it++)->first;
			if (m_pending.at(key).sent) Fail(key, replies);
		}
		m_fenceOwed = true;
		m_fenceEpoch = epoch;
		return true;
	}

	nlohmann::json BuildRemoteMcpServer(const std::string& channel, const std::string& platform, const std::string& version, const std::string& directory, int protocol)
	{
		const std::string root = uam::execution_hosts::RunnerDirectory(platform, directory);
		if (platform == "windows" || platform == "Windows")
			return {{"name", "uam-control"}, {"command", "powershell.exe"}, {"args", nlohmann::json::array({"-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", "& (Join-Path $HOME '" + root + "/" + version + "/uam-runner.exe') mcp --channel '" + channel + "'"})}, {"env", nlohmann::json::array()}};
		return {{"name", "uam-control"}, {"command", "/bin/sh"}, {"args", nlohmann::json::array({"-c", "exec \"$HOME/" + root + "/" + version + "/uam-runner\" mcp --channel \"$1\" --socket \"$HOME/" + root + "/" + RunnerEndpointName(version, protocol) + ".sock\"", "uam-control", channel})}, {"env", nlohmann::json::array()}};
	}

	void RunLocalMcpRelayFromSpec(std::stop_token stop, const std::string& alias, const std::string& platform, const std::string& version, const std::string& runner_directory, int protocol, const std::string& encoded_spec)
	{
#if defined(__APPLE__) || defined(_WIN32)
		const std::optional<DecodedProxySpec> spec = DecodeProxySpec(encoded_spec);
		if (spec) RunLocalMcpRelay(stop, alias, platform, version, runner_directory, protocol, *spec);
#else
		(void)stop; (void)alias; (void)platform; (void)version; (void)runner_directory; (void)protocol; (void)encoded_spec;
#endif
	}

	std::string RemoteProcessCheckCommand(const std::string& platform, const std::string& version, const std::string& session_id,
	    const std::string& workspace, bool check_helper, const std::string& proc_root)
	{
		const auto token_text = [](const std::string& value, std::string_view extra)
		{
			return !value.empty() && std::ranges::all_of(value, [extra](unsigned char character)
			    { return std::isalnum(character) != 0 || extra.find(static_cast<char>(character)) != std::string_view::npos; });
		};
		if (!token_text(version, "-_.") || !token_text(session_id, "-_")) return {};
		const auto replace_all = [](std::string text, std::string_view from, const std::string& to)
		{
			for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
			return text;
		};
		if (platform == "linux" || platform == "Linux")
		{
			// Fail closed: without an absolute workspace the check for unmarked survivors cannot run.
			if (workspace.empty() || workspace.front() != '/' || workspace.find('\0') != std::string::npos || workspace.find('\n') != std::string::npos) return {};
			const auto quoted = [](const std::string& value)
			{
				std::string result = "'";
				for (const char character : value) result += character == '\'' ? std::string("'\\''") : std::string(1, character);
				return result + "'";
			};
			// Read-only: it reads the process table and resolves folder names; it creates, changes and signals nothing.
			// Exit 3 means it could not tell, and nothing is concluded from that. Rules, for this account's live processes:
			// - a helper of this version (binary deleted or folder renamed with the version kept) is a running helper;
			// - a process carrying this session's marker is a survivor;
			// - an unmarked process working in the workspace or below it is a survivor (an older helper set no marker);
			// - a process marked for another session belongs to that session and is ignored;
			// - a process that hides its details from its own account cannot be judged: only the SSH server's own session
			//   process (sshd) and systemd's per-user PAM holder (sd-pam), present on every systemd login, are known to be harmless.
			std::string script = R"SH(LC_ALL=C; export LC_ALL; R=@R@; w=@W@; readlink "$R/self/exe" >/dev/null 2>&1 || exit 3; w=$(d=$w; t=; while [ -n "$d" ] && ! cd "$d" 2>/dev/null; do t="/${d##*/}$t"; d=${d%/*}; done; [ -n "$d" ] || cd / || exit 3; r=$(pwd -P) || exit 3; printf '%s' "${r%/}$t") || exit 3; [ -n "$w" ] || w=/; for p in "$R"/[0-9]*; do [ -O "$p" ] || continue; [ -r "$p/status" ] || continue; grep -q '^State:[[:space:]]*Z' "$p/status" 2>/dev/null && continue; [ "${p##*/}" = "$$" ] && continue; if l=$(readlink "$p/exe" 2>/dev/null); then @HELPER_EXE@ else [ -d "$p" ] || continue; case "$(sed -n 's/^Name:[[:space:]]*//p' "$p/status" 2>/dev/null)" in sshd*|'(sd-pam)') continue;; uam-runner*) @HELPER_NAME@;; *) [ -d "$p" ] && exit 3; continue;; esac; fi; e=$(tr '\000' '\n' < "$p/environ" 2>/dev/null) || { [ -d "$p" ] && exit 3; continue; }; case "
$e
" in *"
@M@=@S@
"*) echo UAM_SESSION_PROCESS_RUNNING; exit 0;; *"
@M@="*) continue;; esac; c=$(readlink "$p/cwd" 2>/dev/null) || { [ -d "$p" ] && exit 3; continue; }; c=${c% (deleted)}; case "$c" in "$w"|"${w%/}"/*) echo UAM_SESSION_PROCESS_RUNNING; exit 0;; esac; done; echo @TOKEN@)SH";
			script = replace_all(std::move(script), "@HELPER_EXE@", check_helper
			    ? "case \"$l\" in *" + version + "*/uam-runner|*" + version + "*\"/uam-runner (deleted)\") echo UAM_HELPER_RUNNING; exit 0;; esac;" : std::string(":;"));
			script = replace_all(std::move(script), "@HELPER_NAME@", check_helper ? std::string("echo UAM_HELPER_RUNNING; exit 0") : std::string("continue"));
			script = replace_all(std::move(script), "@M@", std::string(kRemoteSessionEnvironment));
			script = replace_all(std::move(script), "@S@", session_id);
			script = replace_all(std::move(script), "@TOKEN@", std::string(kRemoteHelperNotRunningToken));
			script = replace_all(std::move(script), "@R@", quoted(proc_root));
			return replace_all(std::move(script), "@W@", quoted(workspace));
		}
		if ((platform == "windows" || platform == "Windows") && check_helper)
		{
			// A Windows helper's processes end with it (kill-on-close job), so the helper check alone settles it there.
			// A process whose path cannot be read, such as another account's helper, counts as running.
			const std::string script = "$p=@(Get-CimInstance Win32_Process -Filter \"Name='uam-runner.exe'\" -ErrorAction Stop | Where-Object { "
			    "-not $_.ExecutablePath -or $_.ExecutablePath -like '*" + version + "*\\uam-runner.exe' -or $_.ExecutablePath -like '*" + version +
			    "*/uam-runner.exe' }); if ($p.Count -gt 0) { 'UAM_HELPER_RUNNING' } else { '" + std::string(kRemoteHelperNotRunningToken) + "' }";
			std::string utf16_le;
			for (const char character : script) { utf16_le.push_back(character); utf16_le.push_back('\0'); }
			return "powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " + uam::base64::Encode(utf16_le);
		}
		return {};
	}

	namespace
	{
		/// One bounded SSH command; returns the check's whole trimmed output after a clean exit, or empty when nothing is known.
		std::string RunRemoteProcessCheck(IPlatformProcessService& service, const std::string& ssh_alias, const std::string& command)
		{
			const std::optional<std::filesystem::path> directory = uam::paths::CurrentPathNoThrow();
			if (command.empty() || !directory) return {};
			uam::platform::StdioProcessPlatformFields probe;
			std::string error;
			if (!service.StartStdioProcess(probe, *directory, {"ssh", "-T", "-o", "BatchMode=yes", "-o", "ClearAllForwardings=yes", "-o", "ConnectTimeout=10",
			        // Keepalives end the command by itself if this proxy is killed while it runs.
			        "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=2", ssh_alias, command}, &error))
				return {};
			service.CloseStdioProcessInput(probe);
			std::string output;
			std::array<char, 256> buffer{};
			int exit_code = -1;
			bool exited = false;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (output.size() < 4096 && std::chrono::steady_clock::now() < deadline)
			{
				const std::ptrdiff_t count = service.ReadStdioProcessStdout(probe, buffer.data(), buffer.size(), &error);
				if (count > 0) { output.append(buffer.data(), static_cast<std::size_t>(count)); continue; }
				if (exited) break; // one more read after the exit drained the pipe
				exited = service.PollStdioProcessExited(probe, &exit_code);
				if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			if (!exited) service.StopStdioProcess(probe, true);
			service.CloseStdioProcessHandles(probe);
			return exited && exit_code == 0 ? std::string(uam::strings::TrimAsciiView(output)) : std::string();
		}

		/// Remembers the last complete line this process wrote to stderr, which is the line the app reads its outcome from.
		class LastStderrLine final : public std::streambuf
		{
		  public:
			LastStderrLine() : m_target(std::cerr.rdbuf(this)) {}
			~LastStderrLine() override { std::cerr.rdbuf(m_target); }
			const std::string& Line() const { return m_last; }
		  protected:
			int_type overflow(int_type value) override
			{
				if (traits_type::eq_int_type(value, traits_type::eof())) return traits_type::not_eof(value);
				const char character = traits_type::to_char_type(value);
				if (character == '\n') { if (!uam::strings::TrimAsciiView(m_current).empty()) m_last = std::string(uam::strings::TrimAsciiView(m_current)); m_current.clear(); }
				else m_current.push_back(character);
				return m_target->sputc(character);
			}
			int sync() override { return m_target->pubsync(); }
		  private:
			std::streambuf* m_target;
			std::string m_current;
			std::string m_last;
		};

		/// What an attach learned that decides whether the host must be asked about surviving processes.
		struct ProxyAttachFacts
		{
			bool attach_only = false;
			bool bridge_failed = false;
			std::string session_id;
			std::string workspace;
		};

		int RunProcessProxyOnce(const std::string& ssh_alias, const std::string& platform, const std::string& version,
		    const std::string& runner_directory, int protocol_version, ProxyAttachFacts& facts);
	}

	int RunProcessProxy(const std::string& ssh_alias, const std::string& platform,
	                    const std::string& version, const std::string& runner_directory,
	                    int protocol_version)
	{
		LastStderrLine last_line;
		ProxyAttachFacts facts;
		const int exit_code = RunProcessProxyOnce(ssh_alias, platform, version, runner_directory, protocol_version, facts);
		std::cerr.flush();
		// The helper's "does not exist" is only its own memory: on Linux a process can outlive the helper that started it,
		// and a restarted helper has no record of it. So the host's process table is asked before that line stands, and
		// when the helper could not be reached at all. A clean table leaves or adds the settling line; anything else adds
		// a line that settles nothing.
		const bool linux_host = platform == "linux" || platform == "Linux";
		const bool absent_answer = linux_host && last_line.Line() == "The remote process does not exist.";
		if (exit_code != 70 || !facts.attach_only || (!facts.bridge_failed && !absent_answer)) return exit_code;
		const std::string result = RunRemoteProcessCheck(ProxyProcessService(), ssh_alias, RemoteProcessCheckCommand(platform, version, facts.session_id,
		    facts.workspace, facts.bridge_failed));
		if (result == kRemoteHelperNotRunningToken) { if (facts.bridge_failed) std::cerr << kRemoteHelperNotRunningLine << '\n'; }
		else if (result == "UAM_SESSION_PROCESS_RUNNING") std::cerr << kRemoteSessionProcessRunningLine << '\n';
		else if (result == "UAM_HELPER_RUNNING") std::cerr << kRemoteHelperUnreachableLine << '\n';
		else if (absent_answer) std::cerr << kRemoteProcessUncheckedLine << '\n';
		std::cerr.flush();
		return exit_code;
	}

	namespace
	{
	int RunProcessProxyOnce(const std::string& ssh_alias, const std::string& platform,
	                    const std::string& version, const std::string& runner_directory,
	                    int protocol_version, ProxyAttachFacts& facts)
	{
#if !defined(__APPLE__) && !defined(_WIN32)
		(void)ssh_alias;
		std::cerr << "Remote process proxy is not yet available on this platform.\n";
		return 70;
#else
		#if defined(_WIN32)
		(void)_setmode(_fileno(stdin), _O_BINARY);
		(void)_setmode(_fileno(stdout), _O_BINARY);
		(void)_setmode(_fileno(stderr), _O_BINARY);
		#endif
		if (!uam::execution_hosts::IsSafeSshAlias(ssh_alias))
		{
			std::cerr << "Use one exact alias from ~/.ssh/config.\n";
			return 2;
		}
		if (!uam::execution_hosts::IsSafeRunnerDirectory(runner_directory))
		{
			std::cerr << "The remote runner folder is invalid.\n";
			return 2;
		}
		if (protocol_version < 2 || protocol_version > kRunnerProtocolVersion)
		{
			std::cerr << "The remote runner protocol is unsupported.\n";
			return 2;
		}
		const auto encoded = uam::env::GetNonEmptyString(kRemoteProcessSpecEnvironment);
#if defined(_WIN32)
		(void)_putenv_s(kRemoteProcessSpecEnvironment, "");
#else
		(void)unsetenv(kRemoteProcessSpecEnvironment);
#endif
		const std::optional<DecodedProxySpec> spec = encoded ? DecodeProxySpec(*encoded) : std::nullopt;
		if (!spec)
		{
			std::cerr << "Remote process specification is missing or invalid.\n";
			return 2;
		}
		// The process the controller asked for keeps its class on the remote computer as well.
		const uam::platform::ScopedChildProcessClass process_class(spec->process_class);
		if (spec->transient_process && protocol_version < 3)
		{
			std::cerr << "Transient remote processes require runner protocol 3.\n";
			return 2;
		}

		auto& process_service = ProxyProcessService();
		RunnerClient client(process_service,
		                    SshBridgeArgv(ssh_alias, platform, version, runner_directory,
		                                  protocol_version),
		                    version, protocol_version);
		std::string error;
		const std::string& session_id = spec->session_id;
		facts.attach_only = spec->attach_only;
		facts.session_id = session_id;
		facts.workspace = uam::paths::Utf8PathString(spec->working_directory);
		std::optional<ProcessPollResult> prefetched_poll;
		// The newest cursor the app is known to hold: its saved cursor on attach, then each acknowledged batch.
		// Only durable delivery (a delivery token) keeps it; otherwise the proxy acknowledges output itself.
		std::optional<ProcessPollResult> delivered_cursor;
		#if defined(_WIN32)
		WindowsPipeInput windows_input;
		#else
		const int previous_flags = fcntl(STDIN_FILENO, F_GETFL, 0);
		if (previous_flags < 0 || fcntl(STDIN_FILENO, F_SETFL, previous_flags | O_NONBLOCK) < 0)
		{
			std::cerr << "Remote process proxy could not configure stdin.\n";
			return 70;
		}
		std::array<char, 16 * 1024> input{};
		#endif
		std::string pending_input;
		const auto read_proxy_input = [&]() -> int
		{
		#if defined(_WIN32)
			windows_input.Drain(pending_input);
			if (windows_input.Failed()) return -1;
			return windows_input.Closed() ? 0 : 1;
		#else
			const ssize_t count = read(STDIN_FILENO, input.data(), input.size());
			if (count > 0) pending_input.append(input.data(), static_cast<std::size_t>(count));
			if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
			return count == 0 ? 0 : 1;
		#endif
		};
		// The app gives up on this proxy when its input stops moving, and a large prompt does not fit in the pipe. So input
		// is taken while the host is slow to answer; it is used, and any read failure reported, by the loop below.
		const std::function<bool()> take_input = [&]
		{
			(void)read_proxy_input();
			return false;
		};
		if (!client.Connect(&error, {}, take_input))
		{
			std::cerr << (error.empty() ? "Remote process could not start." : error) << '\n';
			facts.bridge_failed = true;
			return 70;
		}
		std::filesystem::path configuration_directory;
		if (!spec->attach_only && !spec->configuration_directory.empty())
		{
			if (!client.ProviderConfigurationLocation(spec->configuration_directory, spec->working_directory, configuration_directory, &error) ||
			    !client.InstallProviderConfiguration(spec->configuration_directory, configuration_directory, &error))
			{
				std::cerr << error << '\n';
				std::cerr << kRemoteStartupFailurePrefix << spec->delivery_token << " configuration\n";
				return kRemoteConfigurationStartupFailureExitCode;
			}
		}
		if (protocol_version >= 3)
			client.SetProcessControlToken(session_id, spec->delivery_token);
		bool configuration_rejected = false;
		if (spec->attach_only)
		{
			ProcessPollResult persisted;
			persisted.stdout_cursor = spec->delivered_stdout_cursor;
			persisted.stderr_cursor = spec->delivered_stderr_cursor;
			const bool resume_persisted_output = !spec->delivery_token.empty() ||
			    persisted.stdout_cursor != 0 || persisted.stderr_cursor != 0;
			ProcessPollResult existing;
			if (!client.PollProcess(session_id, existing, &error, take_input, nullptr,
			                        resume_persisted_output ? &persisted : nullptr))
			{
				std::cerr << (error.empty() ? "The remote process is no longer available." : error) << '\n';
				return 70;
			}
			if (!spec->delivery_token.empty()) delivered_cursor = persisted;
			std::cout << R"({"jsonrpc":"2.0","method":"uam/remoteAttached"})" << '\n';
			std::cout.flush();
			prefetched_poll = std::move(existing);
		}
		else if (!client.StartProcess(session_id, spec->working_directory, spec->argv,
		                              spec->environment, &error, false,
		                              // Empty selects a lease while retaining the token seeded above.
		                              spec->transient_process ? std::string{} : spec->delivery_token, true, spec->configuration_provider, configuration_directory, spec->session_mcp_servers, &configuration_rejected))
		{
			std::cerr << (error.empty() ? "Remote process could not start." : error) << '\n';
			if (configuration_rejected)
			{
				std::cerr << kRemoteStartupFailurePrefix << spec->delivery_token << " configuration\n";
				return kRemoteConfigurationStartupFailureExitCode;
			}
			return 70;
		}

		bool input_closed = false;
		const bool native_framing = std::ranges::find(spec->argv, "--headless") != spec->argv.end() &&
		    std::ranges::find(spec->argv, "--stdio") != spec->argv.end();
		std::optional<std::jthread> mcp_relay;
		bool stop_completed = false;
		std::string pending_stdout;
		std::string pending_stderr;
		std::uintmax_t pending_stdout_base = 0;
		bool pending_stdout_base_set = false;
		ProcessPollResult latest_cursor;
		bool has_latest_cursor = false;
		std::optional<ProcessPollResult> awaiting_output_ack;
		std::size_t awaiting_stdout_bytes = 0;
		bool source_exited = false;
		bool input_rejected_after_exit = false;
		int source_exit_code = -1;
		bool source_exit_announced = false;
		bool source_exit_acknowledged = false;
		bool source_output_drained = false;
		std::optional<ProcessPollResult> source_status_cursor;
		std::chrono::steady_clock::time_point next_source_status_poll{};
		bool legacy_exit_observed = false;
		int legacy_exit_code = -1;
		int legacy_quiet_polls = 0;
		std::chrono::steady_clock::time_point legacy_drain_deadline{};
		const auto expected_output_ack = [&](const ProcessPollResult& delivery)
		{
			return std::string(kRemoteOutputAckPrefix) + spec->delivery_token + " " +
			       std::to_string(delivery.stdout_cursor) + " " +
			       std::to_string(delivery.stderr_cursor) + "\n";
		};
		const auto queue_output_delivery = [&](std::size_t stdout_bytes,
		                                       bool terminate_partial_line)
		{
			ProcessPollResult delivery = latest_cursor;
			delivery.stdout_cursor = pending_stdout_base + stdout_bytes;
			delivery.standard_output.assign(pending_stdout.data(), stdout_bytes);
			if (terminate_partial_line) delivery.standard_output.push_back('\n');
			delivery.standard_error = pending_stderr;
			delivery.acknowledgement_required = true;
			if (!delivery.standard_output.empty())
			{
				std::cout.write(delivery.standard_output.data(),
				                static_cast<std::streamsize>(delivery.standard_output.size()));
			}
			if (!delivery.standard_error.empty())
			{
				std::cerr.write(delivery.standard_error.data(),
				                static_cast<std::streamsize>(delivery.standard_error.size()));
				std::cerr.flush();
			}
			std::cout << kRemoteOutputMarkerPrefix << spec->delivery_token << ' '
			          << delivery.stdout_cursor << ' ' << delivery.stderr_cursor << '\n';
			std::cout.flush();
			if (!std::cout || !std::cerr)
			{
				error = "Remote process output could not be delivered.";
				return false;
			}
			awaiting_stdout_bytes = stdout_bytes;
			awaiting_output_ack = std::move(delivery);
			source_status_cursor.reset();
			return true;
		};
		const auto write_remote = [&](std::string_view bytes)
		{
			while (!bytes.empty())
			{
				const std::size_t size = std::min<std::size_t>(bytes.size(), 256 * 1024);
				if (!client.WriteProcess(session_id, bytes.substr(0, size), &error)) return false;
				bytes.remove_prefix(size);
			}
			return true;
		};
		const auto write_remote_delivery = [&](std::string_view bytes,
		                                       std::string_view delivery_id)
		{
			const std::size_t chunk_count =
			    (bytes.size() + 256 * 1024 - 1) / (256 * 1024);
			for (std::size_t chunk_index = 0; chunk_index < chunk_count; ++chunk_index)
			{
				const std::size_t size = std::min<std::size_t>(bytes.size(), 256 * 1024);
				const std::string chunk_delivery_id = std::string(delivery_id) + "." +
				    std::to_string(chunk_index) + "." + std::to_string(chunk_count);
				if (!client.WriteProcess(session_id, bytes.substr(0, size), &error,
				                         chunk_delivery_id, take_input))
					return false;
				bytes.remove_prefix(size);
			}
			return true;
		};
		const auto stop_owned_process = [&]
		{
			std::string outcome;
			if (!client.StopProcess(session_id, &error, true, &outcome)) return false;
			bool drained = false;
			bool unterminated_stdout = false;
			// A batch already written to the app but not yet acknowledged (the app stops before it acknowledges,
			// as model discovery does on its answer) is delivered: the drain starts after it, never at the runner's
			// last acknowledged cursor, which would write the same lines again. With nothing awaiting, it starts at
			// the app's own cursor, which after a reattach can be ahead of the runner's (the app saved it but its
			// acknowledgement never arrived). Every later poll resumes after the previous one, because an empty poll
			// needs no acknowledgement and would otherwise fall back too.
			std::optional<ProcessPollResult> drain_cursor = awaiting_output_ack ? awaiting_output_ack : delivered_cursor;
			for (int batch = 0; batch < 256; ++batch)
			{
				ProcessPollResult final_output;
				if (!client.PollProcess(session_id, final_output, &error, {}, nullptr,
				        drain_cursor ? &*drain_cursor : nullptr)) break;
				std::cout << final_output.standard_output << std::flush;
				if (!final_output.standard_output.empty())
					unterminated_stdout = final_output.standard_output.back() != '\n';
				std::cerr << final_output.standard_error << std::flush;
				if (!client.AcknowledgeProcessOutput(session_id, final_output, &error)) break;
				if (!final_output.running && final_output.standard_output.empty() && final_output.standard_error.empty())
				{
					drained = true;
					break;
				}
				drain_cursor = std::move(final_output);
			}
			// Native Stop cleanup projects complete lines, including the final EOF fragment.
			if (drained && unterminated_stdout) std::cout << '\n' << std::flush;
			if (!client.RemoveProcess(session_id, &error)) return false;
			if (!drained) outcome = "failed";
			std::cerr << kRemoteStopOutcomePrefix << spec->delivery_token << ' ' << outcome << '\n';
			return true;
		};
		const auto stop_while_polling = [&]
		{
			if (input_closed || stop_completed) return stop_completed;
			(void)read_proxy_input();
			const std::size_t stop = pending_input.find(kRemoteStopControlLine);
			if (stop != std::string::npos &&
			    (stop == 0 || pending_input[stop - 1] == '\n'))
			{
				if (!stop_owned_process())
					return true;
				stop_completed = true;
				return true;
			}
			return false;
		};
		RunnerClient poll_client(process_service,
		                         SshBridgeArgv(ssh_alias, platform, version,
		                                       runner_directory, protocol_version), version,
		                         protocol_version);
		if (protocol_version >= 3)
			poll_client.SetProcessControlToken(session_id, spec->delivery_token);
		// The poll channel's bridge can take long to start; honor a stop that arrives meanwhile.
		bool poll_interrupted = false;
		if (!poll_client.Connect(&error, {}, stop_while_polling))
		{
			if (stop_completed) return 0;
			std::cerr << (error.empty() ? "Remote process polling could not start." : error) << '\n';
			return 70;
		}
		RunnerClient* poll_channel = &poll_client;
		ProcessPollResult first_poll;
		if (prefetched_poll.has_value())
		{
			// The attach probe already supplied the first durable batch.
		}
		else if (poll_client.PollProcess(session_id, first_poll, &error, stop_while_polling, &poll_interrupted))
		{
			prefetched_poll = std::move(first_poll);
		}
		else if (poll_interrupted && stop_completed) return 0;
		else if (error.find("does not exist") != std::string::npos)
		{
			// bridge-direct is an isolated test/development transport. Production
			// bridges share the resident runner service and use the independent
			// polling channel so an explicit stop can interrupt a blocked poll.
			poll_channel = &client;
			error.clear();
		}
		else
		{
			std::cerr << (error.empty() ? "Remote process polling could not start." : error) << '\n';
			return 70;
		}
		for (;;)
		{
			if (!input_closed)
			{
				const int input_state = read_proxy_input();
				if (input_state < 0)
				{
					std::cerr << "Remote process proxy could not read stdin.\n";
					return 70;
				}
				while (!pending_input.empty())
				{
					if (native_framing && pending_input.front() != '\x1e')
					{
						const auto frame = uam::structured_framing::Read(pending_input, kMaxRemoteNativeFrameBytes);
						if (frame.status == uam::structured_framing::Status::Incomplete) break;
						if (frame.status == uam::structured_framing::Status::Invalid)
						{
							std::cerr << "Remote native protocol input framing is invalid.\n";
							return 70;
						}
						if (!input_rejected_after_exit && !write_remote(std::string_view(pending_input).substr(0, frame.consumed_bytes)))
						{
							std::cerr << error << '\n';
							return 70;
						}
						pending_input.erase(0, frame.consumed_bytes);
						continue;
					}
					const std::size_t newline = pending_input.find('\n');
					if (newline == std::string::npos) break;
					const std::string line = pending_input.substr(0, newline + 1);
					pending_input.erase(0, newline + 1);
					if (line == kRemoteStopControlLine)
					{
						if (!stop_owned_process())
						{
							std::cerr << error << '\n';
							return 70;
						}
						return 0;
					}
					if (awaiting_output_ack.has_value() &&
					    line == expected_output_ack(*awaiting_output_ack))
					{
						if (!poll_channel->AcknowledgeProcessOutput(
						        session_id, *awaiting_output_ack, &error, take_input))
						{
							std::cerr << error << '\n';
							return 70;
						}
						pending_stdout.erase(0, awaiting_stdout_bytes);
						pending_stdout_base = awaiting_output_ack->stdout_cursor;
						delivered_cursor = awaiting_output_ack;
						pending_stdout_base_set = true;
						pending_stderr.clear();
						awaiting_output_ack.reset();
						awaiting_stdout_bytes = 0;
						continue;
					}
					if (source_exit_announced &&
					    line == std::string(kRemoteSourceExitAckPrefix) +
					                spec->delivery_token + " " +
					                std::to_string(source_exit_code) + "\n")
					{
						// Completion can be acknowledged before the final output batch. Keep
						// its helper-owned spool until every delivered byte is acknowledged.
						source_exit_acknowledged = true;
						continue;
					}
					if (line.starts_with(kRemoteSourceExitAckPrefix)) continue;
					// Rejected input is never acknowledged or replayed. Keep reading only
					// to drain provider output and complete its authenticated exit handshake.
					if (input_rejected_after_exit) continue;
					if (line.starts_with(kRemoteInputDeliveryPrefix))
					{
						if (protocol_version < 3)
						{
							std::cerr << "This remote helper cannot acknowledge input delivery.\n";
							return 70;
						}
						std::string_view fields(
						    line.data() + kRemoteInputDeliveryPrefix.size(),
						    line.size() - kRemoteInputDeliveryPrefix.size() - 1);
						const std::size_t token_end = fields.find(' ');
						const std::size_t id_end = token_end == std::string_view::npos
						    ? std::string_view::npos : fields.find(' ', token_end + 1);
						if (token_end == std::string_view::npos || id_end == std::string_view::npos ||
						    fields.substr(0, token_end) != spec->delivery_token)
						{
							std::cerr << "Remote input delivery authority is invalid.\n";
							return 70;
						}
						const std::string delivery_id(fields.substr(
						    token_end + 1, id_end - token_end - 1));
						std::string payload;
						if (!IsControlField(delivery_id, kMaxRemoteDeliveryIdBytes) ||
						    !uam::base64::Decode(fields.substr(id_end + 1), payload) ||
						    payload.empty() || payload.size() > kMaxRemoteInputDeliveryBytes)
						{
							std::cerr << (error.empty()
							    ? "Remote input delivery is invalid.\n" : error + "\n");
							return 70;
						}
						if (!write_remote_delivery(payload, delivery_id))
						{
							if (error == "The remote process has exited.")
							{
								input_rejected_after_exit = true;
								continue;
							}
							std::cerr << error << '\n';
							return 70;
						}
						std::cout << kRemoteInputReceiptPrefix << spec->delivery_token << ' '
						          << delivery_id << '\n';
						std::cout.flush();
						if (!std::cout) return 70;
						continue;
					}
					if (line.starts_with(kRemoteMcpControlPrefix))
					{
						const std::string_view encoded_mcp(line.data() + kRemoteMcpControlPrefix.size(),
						                                   line.size() - kRemoteMcpControlPrefix.size() - 1);
						std::optional<DecodedProxySpec> mcp_spec = DecodeProxySpec(encoded_mcp);
						if (!mcp_spec)
						{
							std::cerr << "Remote UAM control specification is invalid.\n";
							return 70;
						}
						mcp_relay.reset();
						mcp_relay.emplace(RunLocalMcpRelay, ssh_alias, platform, version,
						                  runner_directory, protocol_version,
						                  std::move(*mcp_spec));
						continue;
					}
					if (!write_remote(line))
					{
						if (error == "The remote process has exited.")
						{
							input_rejected_after_exit = true;
							continue;
						}
						std::cerr << error << '\n';
						return 70;
					}
				}
				if (!native_framing && !input_rejected_after_exit && !pending_input.starts_with('\x1e') &&
				    pending_input.size() > kRemoteStopControlLine.size() &&
				    !write_remote(std::exchange(pending_input, {})))
				{
					if (error == "The remote process has exited.")
						input_rejected_after_exit = true;
					else
					{
						std::cerr << error << '\n';
						return 70;
					}
				}
				if (input_state == 0)
				{
					// The desktop transport disappearing is a detach, never permission to
					// terminate helper-owned work. Only the explicit stop control line above
					// may close or terminate the remote provider.
					return 0;
				}
			}
			if (awaiting_output_ack.has_value() && !source_exited &&
			    std::chrono::steady_clock::now() >= next_source_status_poll)
			{
				ProcessPollResult observed;
				bool interrupted = false;
				if (!poll_channel->PollProcess(session_id, observed, &error,
				        poll_channel == &poll_client ? stop_while_polling : std::function<bool()>{},
				        &interrupted, source_status_cursor ? &*source_status_cursor : &latest_cursor))
				{
					if (interrupted && stop_completed) return 0;
					std::cerr << (error.empty() ? "Remote process status polling failed." : error) << '\n';
					return 70;
				}
				// This probe cursor only scans for source death. Polling never ACKs
				// bytes; normal delivery retains its original cursor and reads them later.
				source_status_cursor = std::move(observed);
				if (!source_status_cursor->running)
				{
					source_exited = true;
					source_exit_code = source_status_cursor->exit_code;
				}
				next_source_status_poll = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
			}
			if (source_exited && !source_exit_announced && !spec->delivery_token.empty() &&
			    (awaiting_output_ack.has_value() || (pending_stdout.empty() && pending_stderr.empty())))
			{
				std::cout << kRemoteSourceExitPrefix << spec->delivery_token << ' ' << source_exit_code << '\n';
				std::cout.flush();
				if (!std::cout) return 70;
				source_exit_announced = true;
			}
			if (awaiting_output_ack.has_value())
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				continue;
			}
			if (source_exited)
			{
				if (source_output_drained && (!pending_stdout.empty() || !pending_stderr.empty()))
				{
					if (native_framing && !pending_stdout.empty())
					{
						std::size_t verified = 0;
						while (verified < pending_stdout.size())
						{
							const auto frame = uam::structured_framing::Read(std::string_view(pending_stdout).substr(verified));
							if (frame.status != uam::structured_framing::Status::Complete)
							{
								std::cerr << "Remote native protocol exited with an incomplete frame.\n";
								return 70;
							}
							verified += frame.consumed_bytes;
						}
					}
					if (!queue_output_delivery(pending_stdout.size(), !native_framing && !pending_stdout.empty()))
					{
						std::cerr << error << '\n';
						return 70;
					}
					continue;
				}
				if (source_output_drained)
				{
					if (!spec->delivery_token.empty() && !source_exit_acknowledged)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(10));
						continue;
					}
					if (!client.RemoveProcess(session_id, &error))
					{
						std::cerr << error << '\n';
						return 70;
					}
					return source_exit_code < 0 ? 70 : source_exit_code;
				}
			}

			ProcessPollResult polled;
			bool poll_interrupted = false;
			const bool polled_ok = prefetched_poll.has_value()
			                           ? (polled = std::move(*prefetched_poll), prefetched_poll.reset(), true)
			                           : poll_channel->PollProcess(
			                                 session_id, polled, &error,
			                                 poll_channel == &poll_client ? stop_while_polling
			                                                              : std::function<bool()>{},
			                                 &poll_interrupted,
			                                 has_latest_cursor ? &latest_cursor : nullptr);
			if (!polled_ok)
			{
				if (poll_interrupted && stop_completed) return 0;
				std::cerr << (error.empty() ? "Remote process polling failed." : error) << '\n';
				return 70;
			}
			const bool durable_delivery = !spec->delivery_token.empty() &&
			    (polled.acknowledgement_required || has_latest_cursor ||
			     !pending_stdout.empty() || !pending_stderr.empty());
				if (!durable_delivery)
				{
					if (UsesDurableRemoteOutputHandshake(
					        protocol_version, spec->delivery_token) && !polled.running)
				{
					source_exited = true;
					source_output_drained = true;
					source_exit_code = polled.exit_code;
					continue;
				}
				if (!WriteAndAcknowledgeProcessOutput(*poll_channel, session_id, polled, error))
				{
					std::cerr << error << '\n';
					return 70;
				}
				if (!polled.running)
				{
					if (protocol_version < 3)
					{
						if (!legacy_exit_observed)
						{
							legacy_exit_observed = true;
							legacy_exit_code = polled.exit_code;
							legacy_drain_deadline = std::chrono::steady_clock::now() +
							                        std::chrono::milliseconds(250);
						}
						if (polled.standard_output.empty() && polled.standard_error.empty())
							++legacy_quiet_polls;
						else
							legacy_quiet_polls = 0;
						if (legacy_quiet_polls < 3 &&
						    std::chrono::steady_clock::now() < legacy_drain_deadline)
						{
							std::this_thread::sleep_for(std::chrono::milliseconds(10));
							continue;
						}
					}
					(void)client.RemoveProcess(session_id);
					const int exit_code = legacy_exit_observed ? legacy_exit_code : polled.exit_code;
					return exit_code < 0 ? 70 : exit_code;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				continue;
			}
			if (!pending_stdout_base_set)
			{
				pending_stdout_base = polled.stdout_cursor - polled.standard_output.size();
				pending_stdout_base_set = true;
			}
			pending_stdout += polled.standard_output;
			pending_stderr += polled.standard_error;
			latest_cursor = polled;
			has_latest_cursor = true;
			if (!polled.running)
			{
				source_exited = true;
				source_output_drained = true;
				source_exit_code = polled.exit_code;
			}
			std::size_t complete_stdout_bytes = 0;
			if (native_framing)
			{
				while (complete_stdout_bytes < pending_stdout.size())
				{
					const auto frame = uam::structured_framing::Read(std::string_view(pending_stdout).substr(complete_stdout_bytes));
					if (frame.status == uam::structured_framing::Status::Incomplete) break;
					if (frame.status == uam::structured_framing::Status::Invalid)
					{
						std::cerr << "Remote native protocol output framing is invalid.\n";
						return 70;
					}
					complete_stdout_bytes += frame.consumed_bytes;
				}
			}
			else if (const std::size_t newline = pending_stdout.rfind('\n'); newline != std::string::npos)
				complete_stdout_bytes = newline + 1;
			if (complete_stdout_bytes != 0 || !pending_stderr.empty())
			{
				if (!queue_output_delivery(complete_stdout_bytes, false))
				{
					std::cerr << error << '\n';
					return 70;
				}
				continue;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
#endif
	}
	}

	namespace
	{
		bool ShimDesktopLive(const RunnerClient& channel)
		{
			// A helper that does not report the desktop keeps the plain pipe behaviour.
			return !channel.ChannelDesktopReported() ||
			       (channel.ChannelDesktopIdleMs() >= 0 && channel.ChannelDesktopIdleMs() <= kRemoteMcpDesktopSilenceLimitMs);
		}

		/// Sends provider bytes through the gate. False only when the channel write failed.
		bool ShimForward(RunnerClient& channel, RemoteMcpShimFilter& filter, const std::string& channel_id,
		                 std::string_view bytes, std::string& replies, std::string& error)
		{
			const std::string forward = filter.FromProvider(bytes, ShimDesktopLive(channel), replies);
			constexpr std::size_t kChunk = 128 * 1024;
			for (std::size_t offset = 0; offset < forward.size(); offset += kChunk)
			{
				if (!channel.WriteChannel(channel_id, "remoteToDesktop", std::string_view(forward).substr(offset, kChunk), &error)) return false;
				// The first accepted chunk decides which tool server owns these calls.
				if (offset == 0) filter.Sent(channel.ChannelDesktopEpoch());
			}
			return true;
		}

		/// Fails calls the desktop can no longer answer, and fences the channel so they cannot run later.
		void ShimObserve(RunnerClient& channel, RemoteMcpShimFilter& filter, const std::string& channel_id, std::string& replies)
		{
			if (!channel.ChannelDesktopReported()) return;
			// A failed fence is retried on the next pass: the failed calls stay buffered until the helper drops them.
			if (filter.Observe(ShimDesktopLive(channel), channel.ChannelDesktopEpoch(), replies) &&
			    channel.OpenChannel(channel_id, nullptr, true, 0, {}, {}, true))
				filter.Fenced();
		}

		/// Reopens the shim's channel after a lost connection, fencing it first when a fence is still owed.
		bool ShimReopen(RunnerClient& channel, RemoteMcpShimFilter& filter, const std::string& channel_id, std::string& error)
		{
			channel.Disconnect();
			if (!channel.OpenChannel(channel_id, &error, true, 0, {}, {}, filter.FenceOwed())) return false;
			filter.Fenced();
			return true;
		}
	}

	int RunRemoteMcpShim(const std::string& channel_id,
	                     const std::filesystem::path& socket_path)
	{
#if !defined(__APPLE__) && !defined(__linux__)
		(void)channel_id;
		(void)socket_path;
		return 70;
#else
		auto& process_service =
#if defined(__APPLE__)
		    uam::platform_macos_impl::GetMacProcessService();
#else
		    uam::platform_linux_impl::GetLinuxProcessService();
#endif
		const std::filesystem::path executable = process_service.ResolveCurrentExecutablePath();
		RunnerClient channel(process_service,
		                     {executable.string(), "bridge", "--socket", socket_path.string()},
		                     UAM_REMOTE_RUNNER_VERSION);
		std::string error;
		if (!channel.OpenChannel(channel_id, &error, true))
		{
			std::cerr << error << '\n';
			return 70;
		}
		const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
		if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) < 0)
		{
			(void)channel.CloseChannel(channel_id);
			return 70;
		}
		std::array<char, 16 * 1024> input{};
		RemoteMcpShimFilter filter;
		std::string replies; // Outlives one pass: a failed poll must not lose an answer already made here.
		for (;;)
		{
			const ssize_t count = read(STDIN_FILENO, input.data(), input.size());
			if (count > 0 && !ShimForward(channel, filter, channel_id,
			                              std::string_view(input.data(), static_cast<std::size_t>(count)), replies, error))
			{
				// WriteChannel already retries the same sequence; reopening could replay accepted bytes.
				break;
			}
			if (count == 0)
			{
				(void)channel.CloseChannel(channel_id);
				return 0;
			}
			if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
			std::string output;
			std::uintmax_t output_cursor = 0;
			if (!channel.PollChannel(channel_id, "desktopToRemote", output, &error,
			                         &output_cursor))
			{
				if (!ShimReopen(channel, filter, channel_id, error)) break;
				continue;
			}
			// Replies first: one that arrived with the news of a replaced tool server is still the real answer.
			std::string visible = filter.FromDesktop(output);
			ShimObserve(channel, filter, channel_id, replies);
			visible += replies;
			replies.clear();
			if (!visible.empty())
			{
				std::cout.write(visible.data(), static_cast<std::streamsize>(visible.size()));
				std::cout.flush();
				if (!std::cout)
					break;
			}
			if (!output.empty() && !channel.AcknowledgeChannel(
			                           channel_id, "desktopToRemote", output_cursor, &error))
				break;
			if (count < 0 && output.empty())
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		(void)channel.CloseChannel(channel_id);
		if (!error.empty()) std::cerr << error << '\n';
		return 70;
#endif
	}

	int RunRemoteMcpShim(const std::string& channel_id)
	{
#if !defined(_WIN32)
		(void)channel_id;
		return 70;
#else
		auto& process_service = uam::platform_windows_impl::GetWindowsProcessService();
		const std::filesystem::path executable = process_service.ResolveCurrentExecutablePath();
		RunnerClient channel(process_service, {uam::paths::Utf8PathString(executable), "bridge"},
		                     UAM_REMOTE_RUNNER_VERSION);
		std::string error;
		if (!channel.OpenChannel(channel_id, &error, true)) return 70;
		WindowsPipeInput input;
		bool input_failed = false;
		std::string pending;
		RemoteMcpShimFilter filter;
		std::string replies; // Outlives one pass: a failed poll must not lose an answer already made here.
		for (;;)
		{
			input.Drain(pending);
			if (input.Failed())
			{
				input_failed = true;
				break;
			}
			if (!pending.empty() && !ShimForward(channel, filter, channel_id, pending, replies, error))
			{
				// WriteChannel already retries the same sequence; reopening could replay accepted bytes.
				input_failed = true;
				break;
			}
			pending.clear();
			std::string output;
			std::uintmax_t output_cursor = 0;
			if (!channel.PollChannel(channel_id, "desktopToRemote", output, &error,
			                         &output_cursor))
			{
				if (!ShimReopen(channel, filter, channel_id, error))
				{
					input_failed = true;
					break;
				}
				continue;
			}
			// Replies first: one that arrived with the news of a replaced tool server is still the real answer.
			std::string visible = filter.FromDesktop(output);
			ShimObserve(channel, filter, channel_id, replies);
			visible += replies;
			replies.clear();
			std::size_t offset = 0;
			while (offset < visible.size())
			{
				DWORD written = 0;
				if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), visible.data() + offset,
				               static_cast<DWORD>(visible.size() - offset), &written,
				               nullptr) || written == 0)
				{
					input_failed = true;
					break;
				}
				offset += written;
			}
			if (input_failed) break;
			if (!output.empty() && !channel.AcknowledgeChannel(
			                           channel_id, "desktopToRemote", output_cursor, &error))
			{
				input_failed = true;
				break;
			}
			if (input.Closed() && pending.empty()) break;
			if (pending.empty() && output.empty()) Sleep(50);
		}
		(void)channel.CloseChannel(channel_id);
		return !input_failed && error.empty() ? 0 : 70;
#endif
	}
}
