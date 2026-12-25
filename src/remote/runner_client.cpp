#include <fstream>
#include "common/platform/child_process_priority.h"
#include "common/platform/observed_process_stop.h"
#include "common/utils/io_utils.h"
#include "common/provider/provider_setup_location.h"
#include "common/config/build_features.h"
#include "remote/memory_protocol.h"
#include "remote/runner_client.h"
#include "remote/host_load_protocol.h"
#include "remote/native_history_snapshot.h"

#include "common/config/execution_host_config.h"
#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"
#include "common/utils/base64.h"
#include "common/utils/hash_utils.h"
#include "remote/runner_protocol.h"
#include "common/usage/usage_store.h"
#include "common/usage/antigravity_accounting.h"
#include <unordered_set>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <random>
#include <ranges>
#include <string>
#include <thread>

namespace uam::remote
{
	namespace
	{
		std::string Nonce()
		{
			std::random_device random;
			return std::to_string(static_cast<unsigned long long>(random())) + "-" +
			       std::to_string(static_cast<unsigned long long>(random()));
		}

		std::string ResponseError(const nlohmann::json& response)
		{
			if (!response.is_object()) return "The remote runner returned an invalid response.";
			if (response.contains("error") && response["error"].is_object())
				return response["error"].value("message", "The remote runner rejected the request.");
			return "The remote runner rejected the request.";
		}

		std::string FrameBytes(const nlohmann::json& message)
		{
			const std::string body = message.dump();
			const std::uint32_t size = static_cast<std::uint32_t>(body.size());
			std::string frame(4, '\0');
			frame[0] = static_cast<char>((size >> 24U) & 0xffU);
			frame[1] = static_cast<char>((size >> 16U) & 0xffU);
			frame[2] = static_cast<char>((size >> 8U) & 0xffU);
			frame[3] = static_cast<char>(size & 0xffU);
			frame += body;
			return frame;
		}

		constexpr const char* kShutdownError = "The remote runner request stopped because UAM is closing.";
		// Steady-clock nanoseconds at which waits already under way end; 0 while the app is running.
		std::atomic<std::int64_t> g_shutdownDeadline{0};

		std::int64_t SteadyNanoseconds()
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		bool ShuttingDown()
		{
			return g_shutdownDeadline.load() != 0;
		}

		bool ShutdownDeadlinePassed()
		{
			const std::int64_t deadline = g_shutdownDeadline.load();
			return deadline != 0 && SteadyNanoseconds() >= deadline;
		}

		constexpr std::chrono::steady_clock::time_point kNotQueued = std::chrono::steady_clock::time_point::max();
		thread_local std::chrono::steady_clock::time_point t_queuedAt = kNotQueued;
		std::mutex g_connectFailuresMutex;
		// One entry per bridge command, so it stays as small as the list of hosts and helper versions.
		std::unordered_map<std::string, std::pair<std::chrono::steady_clock::time_point, std::string>> g_connectFailures;

		std::string BridgeKey(const std::vector<std::string>& argv)
		{
			std::string key;
			for (const std::string& argument : argv) key += argument + '\n';
			return key;
		}

		/// sshd closes a connection it will not serve before either side identifies itself; a refused login is never this.
		bool SshDroppedTheHandshake(std::string_view diagnostics)
		{
			return (diagnostics.find("kex_exchange_identification") != std::string_view::npos ||
			        diagnostics.find("ssh_exchange_identification") != std::string_view::npos) &&
			       diagnostics.find("Permission denied") == std::string_view::npos &&
			       diagnostics.find("uthentication") == std::string_view::npos;
		}

		/// Keeps the reason SSH gave and masks what identifies the user: accounts, host names, addresses and paths.
		std::string SanitizeBridgeDiagnostic(std::string_view line)
		{
			std::string sanitized;
			bool host_follows = false;
			while (!line.empty())
			{
				const std::size_t space = line.find(' ');
				std::string_view word = line.substr(0, space);
				line.remove_prefix(space == std::string_view::npos ? line.size() : space + 1);
				if (word.empty()) continue;
				std::string_view core = word;
				const auto wraps = [](char character) { return std::string_view("\"'():,.;[]").find(character) != std::string_view::npos; };
				while (!core.empty() && wraps(core.front())) core.remove_prefix(1);
				while (!core.empty() && wraps(core.back())) core.remove_suffix(1);
				const bool path = core.find('\\') != std::string_view::npos || core.starts_with('/') || core.starts_with('~') ||
				    core.find("/Users/") != std::string_view::npos || core.find("/home/") != std::string_view::npos ||
				    (core.size() > 2 && std::isalpha(static_cast<unsigned char>(core[0])) != 0 && core[1] == ':' && core[2] == '/');
				const bool address = !core.empty() &&
				    ((std::ranges::count(core, '.') == 3 && std::ranges::all_of(core, [](unsigned char character) { return std::isdigit(character) != 0 || character == '.'; })) ||
				     (std::ranges::count(core, ':') >= 2 && std::ranges::all_of(core, [](unsigned char character) { return std::isxdigit(character) != 0 || character == ':' || character == '%'; })));
				const char* mask = core.empty() ? nullptr : host_follows ? "<host>" : core.find('@') != std::string_view::npos ? "<account>" : path ? "<path>" : address ? "<address>" : nullptr;
				host_follows = core == "host" || core == "hostname";
				if (!sanitized.empty()) sanitized += ' ';
				if (mask == nullptr) sanitized += word;
				else
				{
					const std::size_t begin = static_cast<std::size_t>(core.data() - word.data());
					sanitized.append(word.substr(0, begin)).append(mask).append(word.substr(begin + core.size()));
				}
			}
			return sanitized;
		}

		const std::string* ErrorCode(const nlohmann::json& response)
		{
			const auto error = response.find("error");
			if (error == response.end() || !error->is_object()) return nullptr;
			const auto code = error->find("code");
			return code != error->end() && code->is_string() ? &code->get_ref<const std::string&>() : nullptr;
		}

		std::string ChannelCursorKey(std::string_view channel_id, std::string_view direction)
		{
			return std::string(channel_id) + "\n" + std::string(direction);
		}

		/** Validate fields consumed by RunnerClient before any caller updates its cursors. */
		bool ValidResultFields(const nlohmann::json& result)
		{
			if (!result.is_object()) return false;
			for (const char* key : {"dataBase64", "stdoutBase64", "stderrBase64"})
			{
				const auto field = result.find(key);
				if (field != result.end() && !field->is_string()) return false;
			}
			for (const char* key : {"cursor", "stdoutCursor", "stderrCursor", "inputSequence",
			                        "remoteToDesktopCursor", "desktopToRemoteCursor",
			                        "remoteToDesktopWriteSequence", "desktopToRemoteWriteSequence"})
			{
				const auto field = result.find(key);
				if (field != result.end() && !field->is_number_unsigned()) return false;
			}
			const auto running = result.find("running");
			if (running != result.end() && !running->is_boolean()) return false;
			const auto exit_code = result.find("exitCode");
			return exit_code == result.end() || exit_code->is_null() ||
			    (exit_code->is_number_integer() && *exit_code >= std::numeric_limits<int>::min() &&
			     *exit_code <= std::numeric_limits<int>::max());
		}

		// Native OpenCode responses are opaque provider values, not runner transport records.
		// Keep generic object/field validation unchanged for every other request type.
		bool ValidOpenCodeNativeResult(const nlohmann::json& request, const nlohmann::json& result)
		{
			const auto operation = request.find("operation");
			if (operation == request.end() || !operation->is_object()) return false;
			const auto field = operation->find("operation");
			if (field == operation->end() || !field->is_string() || result.dump().size() > 262144) return false;
			const std::string& kind = field->get_ref<const std::string&>();
			if (kind == "permissions" || kind == "messages") return result.is_array();
			if (kind == "reply") return result.is_boolean();
			if (kind == "health" || kind == "configProviders" || kind == "session" || kind == "status" || kind == "enableTask" || kind == "disableTask") return result.is_object();
			return false;
		}
	}

	std::vector<std::string> SshBridgeArgv(const std::string& ssh_alias,
	                                       const std::string& platform,
	                                       const std::string& version,
	                                       const std::string& runner_directory,
	                                       int protocol_version)
	{
		if (!uam::execution_hosts::IsSafeSshAlias(ssh_alias) || version.empty() ||
		    protocol_version < 2 || protocol_version > kRunnerProtocolVersion ||
		    !uam::execution_hosts::IsSafeRunnerDirectory(runner_directory) ||
		    !std::ranges::all_of(version, [](unsigned char character)
		    { return std::isalnum(character) != 0 || character == '-' || character == '_' || character == '.'; }))
			return {};
		std::string command;
		if (platform == "linux" || platform == "macos" || platform == "Linux" ||
		    platform == "Darwin")
		{
			const std::string root = uam::execution_hosts::RunnerDirectory(platform, runner_directory);
			const std::string runner = "~/" + root + "/" + version + "/uam-runner";
			const std::string socket = "~/" + root + "/" +
			                           RunnerEndpointName(version, protocol_version) + ".sock";
			command = runner + " start --socket " + socket + " && exec " +
			          runner + " bridge --socket " + socket;
		}
		else if (platform == "windows" || platform == "Windows")
		{
			const std::string runner = uam::execution_hosts::RunnerDirectory(
			    platform, runner_directory) + "/" + version + "/uam-runner.exe";
			command = "powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass "
			          "-Command \"& (Join-Path $HOME '" + runner +
			          "') start; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }; & "
			          "(Join-Path $HOME '" + runner + "') bridge\"";
		}
		else return {};
		return {"ssh", "-T", "-o", "BatchMode=yes", "-o", "ClearAllForwardings=yes", "-o",
		        "ConnectTimeout=10", "-o", "ServerAliveInterval=15", "-o",
		        "ServerAliveCountMax=2", ssh_alias, std::move(command)};
	}

	void BeginRunnerShutdown(std::chrono::milliseconds wait_budget)
	{
		std::int64_t running = 0;
		(void)g_shutdownDeadline.compare_exchange_strong(running,
		    SteadyNanoseconds() + std::chrono::duration_cast<std::chrono::nanoseconds>(wait_budget).count());
	}

	bool RunnerShutdownStarted()
	{
		return ShuttingDown();
	}

	void ResetRunnerShutdownForTesting()
	{
		g_shutdownDeadline.store(0);
	}

	ScopedRunnerQueuedWork::ScopedRunnerQueuedWork(std::chrono::steady_clock::time_point queued_at)
	    : m_previous(t_queuedAt)
	{
		t_queuedAt = queued_at;
	}

	ScopedRunnerQueuedWork::~ScopedRunnerQueuedWork()
	{
		t_queuedAt = m_previous;
	}

	bool CanAttemptRunnerConnection(const ExecutionHost& host)
	{
		return UAM_ENABLE_SSH && uam::execution_hosts::CanConnectRunner(host) &&
		       !SshBridgeArgv(host.ssh_alias, host.platform, host.runner_version,
		                      host.runner_directory, host.runner_protocol_version).empty();
	}

	bool ValidateRemoteWorkspaceDirectory(IPlatformProcessService& service, const ExecutionHost& host,
	    const std::filesystem::path& directory, std::string* error_out)
	{
		RunnerClient client(service, host);
		DirectoryListing listing;
		return client.ListDirectories(directory, listing, error_out);
	}

	RunnerClient::RunnerClient(IPlatformProcessService& process_service, const ExecutionHost& host)
	    : RunnerClient(process_service, SshBridgeArgv(host.ssh_alias, host.platform, host.runner_version,
	          host.runner_directory, host.runner_protocol_version), host.runner_version, host.runner_protocol_version)
	{
		m_connectionAllowed = CanAttemptRunnerConnection(host);
	}

	RunnerClient::RunnerClient(IPlatformProcessService& process_service,
	                           std::vector<std::string> bridge_argv,
	                           std::string expected_version,
	                           int expected_protocol_version)
	    : m_processService(process_service), m_bridgeArgv(std::move(bridge_argv)),
	      m_expectedVersion(std::move(expected_version)),
	      m_expectedProtocolVersion(expected_protocol_version)
	{
	}

	RunnerClient::~RunnerClient()
	{
		Disconnect();
	}

	bool RunnerClient::Connect(std::string* error_out, std::stop_token stop_token, const std::function<bool()>& interrupt)
	try
	{
		if (stop_token.stop_requested()) return false;
		if (!UAM_ENABLE_SSH) { if (error_out) *error_out = kRunnerConnectUnavailableInBuild; return false; }
		if (!m_connectionAllowed) { if (error_out) *error_out = kRunnerConnectNeedsSetup; return false; }
		if (m_connected) return true;
		if (ShuttingDown())
		{
			if (error_out != nullptr) *error_out = kShutdownError;
			return false;
		}
		const auto canceled = [&] { return stop_token.stop_requested() || m_stopToken.stop_requested() || (interrupt && interrupt()) || (m_commandInterrupt && m_commandInterrupt()); };
		if (canceled())
		{
			if (error_out != nullptr) *error_out = "The remote runner request was canceled.";
			return false;
		}
		if (m_bridgeArgv.empty())
		{
			if (error_out != nullptr) *error_out = "The remote runner bridge command is empty.";
			return false;
		}
		const std::string bridge_key = BridgeKey(m_bridgeArgv);
		// Only work that has not reached its host yet: a reconnect in the middle of a command must really try,
		// because it is how a started command is found again.
		if (!m_everConnected && t_queuedAt != kNotQueued)
		{
			const std::scoped_lock lock(g_connectFailuresMutex);
			const auto failure = g_connectFailures.find(bridge_key);
			if (failure != g_connectFailures.end() && failure->second.first > t_queuedAt)
			{
				if (error_out != nullptr) *error_out = failure->second.second;
				return false;
			}
		}
		const auto record_failure = [&](const std::string& failure)
		{
			const std::scoped_lock lock(g_connectFailuresMutex);
			g_connectFailures[bridge_key] = {std::chrono::steady_clock::now(), failure};
		};
		std::string error;
		std::error_code current_path_error;
		const std::optional<std::filesystem::path> current_path =
		    uam::paths::CurrentPathNoThrow(&current_path_error);
		if (!current_path)
		{
			if (error_out != nullptr)
				*error_out = "The remote runner bridge working directory is unavailable.";
			return false;
		}
		// One deadline covers the wait for a handshake slot, every attempt and the pauses between them.
		// One deadline covers every attempt and the pauses between them.
		m_handshakeEndsAt = std::chrono::steady_clock::now() + m_handshakeDeadline;
		nlohmann::json response;
		for (int attempt = 0;; ++attempt)
		{
			error.clear();
			if (!m_processService.StartStdioProcess(m_bridge, *current_path, m_bridgeArgv, &error))
			{
				if (error.empty()) error = "The remote runner bridge could not start.";
				record_failure(error);
				if (error_out != nullptr) *error_out = error;
				return false;
			}
			m_connected = true;
			m_bridgeClosed = false;
			m_bridgeDiagnostics.clear();
			const std::string nonce = Nonce();
			bool interrupted = false;
			if (Request({{"type", "hello"}, {"protocolVersion", m_expectedProtocolVersion},
			             {"nonce", nonce}},
			            response, &error, canceled, &interrupted) && response.value("nonce", "") == nonce &&
			    response.value("protocolVersion", 0) == m_expectedProtocolVersion &&
			    (m_expectedVersion.empty() ||
			     response.value("runnerVersion", "") == m_expectedVersion) &&
			    response.value("capabilities", nlohmann::json::object())
			        .value("processExecution", false) &&
			    response.value("capabilities", nlohmann::json::object())
			        .value("fileCopy", false) &&
			    !response.value("capabilities", nlohmann::json::object())
			        .value("computerUse", true))
				break;
			// Read before Disconnect: the diagnostics belong to the bridge that just closed.
			const bool dropped = m_bridgeClosed && SshDroppedTheHandshake(m_bridgeDiagnostics);
			Disconnect();
			if (error.empty()) error = "The remote runner handshake is incompatible.";
			// sshd drops handshakes beyond MaxStartups when many connections open at once. Only the handshake
			// was sent, so trying again cannot repeat any work. A timeout, an unreachable host and a refused
			// login are not retried: they would repeat their wait, and repeated logins can lock an account.
			if (attempt < 2 && dropped && !interrupted && !ShuttingDown())
			{
				std::random_device random;
				const auto retry_at = std::chrono::steady_clock::now() + std::chrono::milliseconds((attempt + 1) * (250 + random() % 500));
				if (retry_at < m_handshakeEndsAt)
				{
					while (std::chrono::steady_clock::now() < retry_at && !canceled() && !ShuttingDown())
						std::this_thread::sleep_for(std::chrono::milliseconds(10));
					if (std::chrono::steady_clock::now() >= retry_at) continue;
					interrupted = true;
				}
			}
			// A cancel or a closing app says nothing about the host, so neither may fail other queued work.
			if (!interrupted && !ShuttingDown()) record_failure(error);
			if (error_out != nullptr) *error_out = error;
			return false;
		}
		m_everConnected = true;
		// Later failures must not quote a line from this connection's start, such as a host-key notice.
		DrainBridgeDiagnostics();
		m_bridgeDiagnostics.clear();
		{
			const std::scoped_lock lock(g_connectFailuresMutex);
			g_connectFailures.erase(bridge_key);
		}
		m_directoryBrowsing = response["capabilities"].value("directoryBrowsing", false);
		const auto max_upload = response["capabilities"].find("maxUploadBytes");
		m_maxUploadBytes = max_upload != response["capabilities"].end() && max_upload->is_number_unsigned() ? max_upload->get<std::uintmax_t>() : kLegacyMaxUploadBytes;
		m_safePathInspection = m_expectedProtocolVersion >= 3 && response["capabilities"].value("safePathInspection", false);
		m_contextRead = response["capabilities"].value("contextRead", false);
		m_providerHistoryRead = response["capabilities"].value("providerHistoryRead", false);
		m_providerHistorySessions.clear();
		// The providers this helper lists sessions for; an older helper names none.
		if (const auto listed = response["capabilities"].find("providerHistorySessions"); listed != response["capabilities"].end() && listed->is_array())
			for (const nlohmann::json& provider : *listed)
				if (provider.is_string() && provider.get_ref<const std::string&>() != provider_ids::kExcludedCliProviderId) m_providerHistorySessions.push_back(provider.get<std::string>());
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		m_providerHistoryChildren = response["capabilities"].value("providerHistoryChildren", false);
#endif
		m_workspaceFileRead = response["capabilities"].value("workspaceFileRead", false);
		m_workspaceAttachmentRead = response["capabilities"].value("workspaceAttachmentRead", false);
		m_openCodeNativeControl = response["capabilities"].value("openCodeNativeControl", false);
		m_openCodeTerminalObservation = response["capabilities"].value("openCodeTerminalObservation", false);
		m_usageAccounting = response["capabilities"].value("usageAccounting", false);
		m_usageAccountingStream = response["capabilities"].value("usageAccountingStream", false);
		// A version, not a flag: zero or absent means the helper cannot report its load.
		const auto host_load = response["capabilities"].find("hostLoad");
		m_hostLoadVersion = host_load != response["capabilities"].end() && host_load->is_number_integer() && host_load->get<std::int64_t>() > 0 && host_load->get<std::int64_t>() < 1024
		    ? static_cast<int>(host_load->get<std::int64_t>()) : 0;
		m_projectMemory = response["capabilities"].value("projectMemory", false);
		m_isolatedTextWorkers = response["capabilities"].value("isolatedTextWorkers", false);
		m_secretDrop = response["capabilities"].value("secretDrop", false);
		m_runnerStartup = response["capabilities"].value("runnerStartup", false);
		m_runnerStartupObservation = response["capabilities"].value("runnerStartupObservation", false);
		m_leasedChannelTake = response["capabilities"].value("leasedChannelTake", false);
		m_heldToolNotice = response["capabilities"].value("heldToolNotice", false);
		m_providerNativeContext = response["capabilities"].value("providerNativeContext", false);
		m_centralProviderConfiguration = response["capabilities"].value("centralProviderConfiguration", false);
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		m_geminiThinkingConfiguration = response["capabilities"].value("geminiThinkingConfiguration", false);
#endif
		m_hostInstructionsOnlyConfiguration = response["capabilities"].value("hostInstructionsOnlyConfiguration", false);
		m_providerConfigurationLocation = response["capabilities"].value("providerConfigurationLocation", false);
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		m_claudeTerminalFastConfiguration = response["capabilities"].value("claudeTerminalFastConfiguration", false);
#endif
		m_processOutputAcknowledgement = m_expectedProtocolVersion >= 3 &&
		    response["capabilities"].value("processOutputAcknowledgement", false);
		return true;
	}

	catch (const nlohmann::json::exception&)
	{
		Disconnect();
		if (error_out != nullptr) *error_out = "The remote runner returned malformed handshake fields.";
		return false;
	}

	bool RunnerClient::Request(nlohmann::json request, nlohmann::json& response,
	                           std::string* error_out,
	                           const std::function<bool()>& interrupt,
	                           bool* interrupted_out,
	                           std::optional<std::chrono::steady_clock::time_point> ends_at)
	try
	{
		if (interrupted_out != nullptr) *interrupted_out = false;
		if (!m_connected)
		{
			if (error_out != nullptr) *error_out = "The remote runner is disconnected.";
			return false;
		}
		request["id"] = std::to_string(m_nextRequestId++);
		const std::string request_id = request["id"].get<std::string>();
		const std::string frame = FrameBytes(request);
		if (frame.size() - 4 > kMaxRunnerFrameBytes)
		{
			if (error_out != nullptr) *error_out = "The remote runner request is too large.";
			return false;
		}
		if (m_stopToken.stop_requested() || (interrupt && interrupt()))
		{
			if (interrupted_out != nullptr) *interrupted_out = true;
			if (error_out != nullptr) *error_out = "The remote runner request was canceled.";
			return false;
		}
		std::string error;
		const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		const std::chrono::milliseconds allowed = ends_at ? std::max(std::chrono::milliseconds{0}, std::chrono::ceil<std::chrono::milliseconds>(*ends_at - started)) : m_requestDeadline;
		if (!m_processService.WriteToStdioProcess(m_bridge, frame.data(), frame.size(), &error) ||
		    !(request.value("type", "") == "hello"
		        ? ReadResponse(response, &error, interrupt, interrupted_out, m_handshakeEndsAt, m_handshakeDeadline)
		        : ReadResponse(response, &error, interrupt, interrupted_out, ends_at.value_or(std::chrono::steady_clock::now() + allowed), allowed)))
		{
			if (error_out != nullptr)
				*error_out = error.empty() ? "The remote runner request failed." : error;
			Disconnect();
			return false;
		}
		if (response.value("id", "") != request_id)
		{
			if (error_out != nullptr) *error_out = "The remote runner response id does not match the request.";
			Disconnect();
			return false;
		}
		if (!response.value("ok", false))
		{
			if (error_out != nullptr) *error_out = ResponseError(response);
			return false;
		}
		if (request.value("type", "") != "hello" &&
		    (!response.contains("result") || !(request.value("type", "") == "opencode.native"
		        ? ValidOpenCodeNativeResult(request, response["result"])
		        : ValidResultFields(response["result"]))))
		{
			Disconnect();
			if (error_out != nullptr) *error_out = "The remote runner returned malformed result fields.";
			return false;
		}
		return true;
	}

	catch (const nlohmann::json::exception&)
	{
		Disconnect();
		if (error_out != nullptr) *error_out = "The remote runner returned malformed response fields.";
		return false;
	}

	bool RunnerClient::ReadResponse(nlohmann::json& response, std::string* error_out,
	                                const std::function<bool()>& interrupt,
	                                bool* interrupted_out, std::chrono::steady_clock::time_point deadline_at, std::chrono::milliseconds deadline)
	{
		std::array<char, 16 * 1024> buffer{};
		while (std::chrono::steady_clock::now() < deadline_at)
		{
			if (ShutdownDeadlinePassed())
			{
				if (error_out != nullptr) *error_out = kShutdownError;
				return false;
			}
			if (m_stopToken.stop_requested() || (interrupt && interrupt()) || (m_commandInterrupt && m_commandInterrupt()))
			{
				if (interrupted_out != nullptr) *interrupted_out = true;
				if (error_out != nullptr) *error_out = "The remote runner request was interrupted.";
				return false;
			}
			if (m_received.size() >= 4)
			{
				const auto* header = reinterpret_cast<const unsigned char*>(m_received.data());
				const std::uint32_t size = (static_cast<std::uint32_t>(header[0]) << 24U) |
				                           (static_cast<std::uint32_t>(header[1]) << 16U) |
				                           (static_cast<std::uint32_t>(header[2]) << 8U) |
				                           static_cast<std::uint32_t>(header[3]);
				if (size == 0 || size > kMaxRunnerFrameBytes)
				{
					if (error_out != nullptr) *error_out = "The remote runner returned an invalid frame size.";
					return false;
				}
				if (m_received.size() >= 4 + size)
				{
					response = nlohmann::json::parse(m_received.data() + 4,
					                                 m_received.data() + 4 + size, nullptr, false);
					m_received.erase(0, 4 + size);
					if (!response.is_object())
					{
						if (error_out != nullptr) *error_out = "The remote runner returned invalid JSON.";
						return false;
					}
					return true;
				}
			}

			std::string read_error;
			const std::ptrdiff_t read = m_processService.ReadStdioProcessStdout(
			    m_bridge, buffer.data(), buffer.size(), &read_error);
			if (read > 0)
			{
				m_received.append(buffer.data(), static_cast<std::size_t>(read));
				continue;
			}
			DrainBridgeDiagnostics();
			if (read == 0 || read == -1)
			{
				m_bridgeClosed = true;
				if (error_out != nullptr)
					*error_out = WithBridgeDiagnostics(read_error.empty() ? "The remote runner bridge closed." : read_error);
				return false;
			}
			// Stdout only: stderr is drained above on every pass, and waiting on it too would wake this wait constantly.
			uam::platform::WaitForStdioProcessOutput(m_bridge, std::chrono::milliseconds(5), false);
		}
		// No bridge line here: the bridge is still open, so anything it said earlier is not this timeout's cause.
		if (error_out != nullptr)
			*error_out = "The remote runner did not respond within " + std::to_string((deadline.count() + 999) / 1000) + " seconds.";
		return false;
	}

	void RunnerClient::DrainBridgeDiagnostics()
	{
		std::array<char, 4096> buffer{};
		// ponytail: bounded passes, so a bridge that never stops writing cannot hold the reply loop; the next pass continues.
		for (int pass = 0; pass < 16; ++pass)
		{
			const std::ptrdiff_t read = m_processService.ReadStdioProcessStderr(m_bridge, buffer.data(), buffer.size());
			if (read <= 0) return;
			m_bridgeDiagnostics.append(buffer.data(), static_cast<std::size_t>(read));
			if (m_bridgeDiagnostics.size() > buffer.size())
				m_bridgeDiagnostics.erase(0, m_bridgeDiagnostics.size() - buffer.size());
		}
	}

	std::string RunnerClient::WithBridgeDiagnostics(std::string error)
	{
		std::string line = m_bridgeDiagnostics;
		while (!line.empty() && static_cast<unsigned char>(line.back()) <= ' ') line.pop_back();
		const std::size_t previous_line = line.find_last_of("\r\n");
		if (previous_line != std::string::npos) line.erase(0, previous_line + 1);
		std::erase_if(line, [](unsigned char character) { return character < 32 || character > 126; });
		line = SanitizeBridgeDiagnostic(line);
		if (line.size() > 300) line.resize(300);
		return line.empty() ? error : error + " Bridge reported: " + line;
	}

	bool RunnerClient::ProviderConfigurationLocation(const std::filesystem::path& source, const std::filesystem::path& workspace, std::filesystem::path& target, std::string* error_out, std::stop_token stop_token)
	{
		target = workspace / ".UAM" / "provider-setup" / source.filename();
		if (!Connect(error_out, stop_token)) return false;
		if (!m_providerConfigurationLocation) return true;
		std::string bytes;
		std::string error;
		if (!uam::provider_setup::ReadFile(source / "owner.json", bytes, error)) { if (error_out) *error_out = error; return false; }
		// Host-only setup references no files of its own, so it never needs to live in the workspace.
		const bool prefer_workspace = !nlohmann::json::parse(bytes, nullptr, false).contains("hostInstructionsOnly");
		nlohmann::json response;
		if (!Request({{"type", "configuration.location"}, {"workspace", uam::paths::Utf8PathString(workspace)}, {"digest", uam::paths::Utf8PathString(source.filename())}, {"preferWorkspace", prefer_workspace}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		const std::string chosen = response.value("result", nlohmann::json::object()).value("directory", std::string{});
		if (!uam::provider_setup::IsAbsoluteOnAnyHost(chosen)) { if (error_out) *error_out = "SSH helper returned an invalid launch setup location."; return false; }
		target = uam::paths::PathFromUtf8(chosen);
		return true;
	}

	bool RunnerClient::ProviderContextLocation(const std::filesystem::path& requested, std::filesystem::path& directory, std::string* error_out, std::stop_token stop_token)
	{
		directory = requested;
		if (!Connect(error_out, stop_token)) return false;
		if (!m_providerConfigurationLocation) return true;
		nlohmann::json response;
		if (!Request({{"type", "context.location"}, {"directory", uam::paths::Utf8PathString(requested)}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		const std::string chosen = response.value("result", nlohmann::json::object()).value("directory", std::string{});
		if (!uam::provider_setup::IsAbsoluteOnAnyHost(chosen)) { if (error_out) *error_out = "SSH helper returned an invalid context location."; return false; }
		directory = uam::paths::PathFromUtf8(chosen);
		return true;
	}

	bool RunnerClient::InstallProviderConfiguration(const std::filesystem::path& source, const std::filesystem::path& target, std::string* error_out, std::stop_token stop_token)
	{
		if (!Connect(error_out, stop_token)) return false;
		std::string error;
		if (!m_centralProviderConfiguration)
		{
			// A host-only launch has no Central Setup for the message to name.
			std::string owner;
			const bool host_only = uam::provider_setup::ReadFile(source / "owner.json", owner, error) && nlohmann::json::parse(owner, nullptr, false).contains("hostInstructionsOnly");
			if (error_out) *error_out = host_only ? "Update the SSH helper before launching on a host with host instructions." : "Update the SSH helper before using central provider configuration.";
			return false;
		}
		std::string bytes;
		if (!uam::provider_setup::ReadFile(source / "owner.json", bytes, error)) { if (error_out) *error_out = error; return false; }
		const nlohmann::json manifest = nlohmann::json::parse(bytes, nullptr, false);
		if (!uam::provider_setup::ValidateManifest(manifest, error)) { if (error_out) *error_out = error; return false; }
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		if (manifest.contains("geminiThinking") && !m_geminiThinkingConfiguration)
		{
			if (error_out) *error_out = "Update the SSH helper before using the required Gemini thinking override.";
			return false;
		}
#endif
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		if (manifest.contains("claudeTerminalFastMode") && !m_claudeTerminalFastConfiguration)
		{
			if (error_out) *error_out = "Update the SSH helper before using the required Claude terminal speed override.";
			return false;
		}
#endif
		if (manifest.contains("hostInstructionsOnly") && !m_hostInstructionsOnlyConfiguration)
		{
			if (error_out) *error_out = "Update the SSH helper before launching on a host with host instructions.";
			return false;
		}
		nlohmann::json response;
		if (!Request({{"type", "configuration.prepare"}, {"directory", uam::paths::Utf8PathString(target)}, {"manifest", manifest}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		const nlohmann::json missing = response.value("result", nlohmann::json::object()).value("missing", nlohmann::json());
		if (!missing.is_array()) { if (error_out) *error_out = "SSH helper returned an invalid resource list."; return false; }
		if (missing.empty()) return true;
		for (const nlohmann::json& entry : missing)
		{
			if (!entry.is_string() || !manifest["files"].contains(entry.get<std::string>())) { if (error_out) *error_out = "SSH helper requested an unknown resource."; return false; }
			const std::string name = entry.get<std::string>();
			if (!uam::provider_setup::ReadFile(source / uam::paths::PathFromUtf8(name), bytes, error)) { if (error_out) *error_out = error; return false; }
			if (!UploadFile("configuration-" + Nonce(), target / uam::paths::PathFromUtf8(name), bytes, error_out, stop_token)) return false;
		}
		if (!Request({{"type", "configuration.prepare"}, {"directory", uam::paths::Utf8PathString(target)}, {"manifest", manifest}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		const nlohmann::json verified = response.value("result", nlohmann::json::object()).value("missing", nlohmann::json());
		if (!verified.is_array() || !verified.empty())
		{
			if (error_out) *error_out = "SSH helper could not verify the installed resources.";
			return false;
		}
		return true;
	}

	bool RunnerClient::StartProcess(
	    const std::string& session_id, const std::filesystem::path& working_directory,
	    const std::vector<std::string>& argv,
	    const std::vector<std::pair<std::string, std::string>>& environment,
	    std::string* error_out, bool attach_if_exists, std::string control_token,
	    bool retry_lost_reply, const std::string& configuration_provider, const std::filesystem::path& configuration_directory, const nlohmann::json& session_mcp_servers, bool* configuration_rejected_out)
	{
		if (configuration_rejected_out != nullptr) *configuration_rejected_out = false;
		if (!Connect(error_out)) return false;
		const bool transient_lease = control_token.empty();
		if (transient_lease)
		{
			const auto existing = m_processControlTokens.find(session_id);
			control_token = existing == m_processControlTokens.end() ? Nonce() : existing->second;
		}
		nlohmann::json environment_json = nlohmann::json::object();
		for (const auto& [name, value] : environment) environment_json[name] = value;
		m_processControlTokens[session_id] = control_token;
		nlohmann::json request = {{"type", "process.start"}, {"sessionId", session_id},
		                          {"cwd", uam::paths::Utf8PathString(working_directory)}, {"argv", argv},
		                          {"environment", std::move(environment_json)},
		                          {"attachIfExists", attach_if_exists}};
		if (!configuration_directory.empty())
		{
			request["sessionMcpServers"] = session_mcp_servers;
			request["configurationProvider"] = configuration_provider;
			request["configurationDirectory"] = uam::paths::Utf8PathString(configuration_directory);
		}
		// The class this thread starts processes at; an older helper ignores the field and starts it normally.
		if (const uam::platform::ChildProcessClass process_class = uam::platform::CurrentChildProcessClass(); process_class != uam::platform::ChildProcessClass::UserTurn)
			request["processClass"] = std::string(uam::platform::ChildProcessClassName(process_class));
		if (m_expectedProtocolVersion >= 3) request["controlToken"] = control_token;
		if (m_expectedProtocolVersion >= 3 && transient_lease)
			request["transientLeaseMs"] = 60000;
		nlohmann::json response;
		bool started = Request(request, response, error_out);
		if (!started && retry_lost_reply && !m_connected && Connect(error_out))
		{
			request["attachIfExists"] = true;
			started = Request(std::move(request), response, error_out);
		}
		// Configuration rejection alone cannot rule out a provider surviving a lost start reply.
		if (!started && m_connected && configuration_rejected_out != nullptr &&
		    !configuration_directory.empty() && response.contains("error") && response["error"].is_object())
		{
			const nlohmann::json::const_iterator code = response["error"].find("code");
			if (code != response["error"].end() && code->is_string() &&
			    (*code == "invalid_request" || *code == "configuration_failed"))
			{
				nlohmann::json existence;
				std::string probe_error;
				const bool exists = Request({{"type", "process.poll"}, {"sessionId", session_id},
				    {"controlToken", control_token}, {"acknowledgedOutput", true}}, existence, &probe_error);
				if (!exists && m_connected && existence.contains("error") && existence["error"].is_object())
				{
					const nlohmann::json::const_iterator missing = existence["error"].find("code");
					*configuration_rejected_out = missing != existence["error"].end() && missing->is_string() && *missing == "session_not_found";
				}
			}
		}
		if (started)
			m_processInputSequences[session_id] = response.value(
			    "result", nlohmann::json::object()).value("inputSequence", std::uint64_t{0});
		return started;
	}

	ProcessExecutionResult RunnerClient::ExecuteCommand(const std::string& session_id,
	    const std::filesystem::path& working_directory, const std::vector<std::string>& argv,
	    int timeout_ms, std::stop_token stop_token, std::string_view standard_input,
	    std::string retained_control_token, bool* start_request_attempted_out,
	    const std::function<std::string(std::string_view, int&)>& output_failure)
	{
		if (start_request_attempted_out) *start_request_attempted_out = false;
		ProcessExecutionResult result;
		const bool retained = !retained_control_token.empty();
		const std::chrono::steady_clock::time_point deadline = timeout_ms < 0
		    ? std::chrono::steady_clock::time_point::max()
		    : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
		const auto interrupted = [&]()
		{
			result.canceled = stop_token.stop_requested();
			result.timed_out = !result.canceled && std::chrono::steady_clock::now() >= deadline;
			return result.canceled || result.timed_out;
		};
		if (interrupted()) return result;
		if (m_expectedProtocolVersion < 3)
		{
			result.error = "Remote command execution requires runner protocol 3 or newer.";
			return result;
		}
		// Every wait below, including the start, input and cleanup requests, stops for the caller's cancel or deadline.
		struct CommandInterrupt
		{
			std::function<bool()>& slot;
			~CommandInterrupt() { slot = nullptr; }
		} command_interrupt{m_commandInterrupt};
		m_commandInterrupt = interrupted;
		if (!Connect(&result.error, stop_token))
		{
			if (interrupted()) result.error = result.canceled ? "Remote command canceled." : "Remote command timed out.";
			return result;
		}
		if (!m_processOutputAcknowledgement)
		{
			result.error = "Remote command execution requires acknowledged process output.";
			return result;
		}
		if (interrupted()) return result;
		ProcessPollResult poll;
		bool have_poll = false;
		if (start_request_attempted_out) *start_request_attempted_out = true;
		bool started = StartProcess(session_id, working_directory, argv, {}, &result.error,
		                            false, std::move(retained_control_token), false);
		// Still connected after a failed start means the helper answered and refused it: nothing was started.
		const bool start_refused = !started && m_connected;
		// An uncertain start is recovered only by observing its original ID and token.
		if (!started && !m_connected && !interrupted() && Connect(&result.error, stop_token))
		{
			have_poll = PollProcess(session_id, poll, &result.error, interrupted);
			started = have_poll;
		}
		bool exited = false;
		std::string early_failure;
		std::string unscanned_error_output;
		int failure_reports = 0;
		if (started)
		{
			result.error.clear();
			bool input_written = true;
			for (std::size_t offset = 0; offset < standard_input.size() && input_written; offset += 32768)
			{
				const std::string delivery = session_id + ":stdin:" + std::to_string(offset);
				const std::string_view chunk = standard_input.substr(offset, 32768);
				input_written = !interrupted() && WriteProcess(session_id, chunk, &result.error, delivery);
				if (!input_written && !m_connected && !interrupted() && Connect(&result.error, stop_token))
					input_written = WriteProcess(session_id, chunk, &result.error, delivery);
			}
			if (input_written && !interrupted() && CloseProcessInput(session_id, &result.error))
			{
				while (!interrupted())
				{
					if (!have_poll && !PollProcess(session_id, poll, &result.error, interrupted))
					{
						if (m_connected || interrupted() || !Connect(&result.error, stop_token) ||
						    !PollProcess(session_id, poll, &result.error, interrupted)) break;
					}
					have_poll = false;
					result.error.clear();
					if (!uam::platform::AppendCapturedCommandOutput(result,
					        poll.standard_output.data(), poll.standard_output.size()) ||
					    !uam::platform::AppendCapturedCommandOutput(result,
					        poll.standard_error.data(), poll.standard_error.size())) break;
					const bool acknowledged = AcknowledgeProcessOutput(session_id, poll, &result.error);
					if (!poll.running)
					{
						// The command finished: a cancel or deadline that lands on this last acknowledgement does not change its result.
						result.exit_code = poll.exit_code;
						result.error.clear();
						exited = true;
						break;
					}
					if (output_failure && !poll.standard_error.empty())
					{
						// Only stderr carries provider logs; scanning it alone keeps reply text from matching.
						unscanned_error_output.append(poll.standard_error);
						early_failure = output_failure(unscanned_error_output, failure_reports);
						unscanned_error_output.erase(0, unscanned_error_output.rfind('\n') + 1);
						// Still running after a reported failure: stop it below instead of waiting out the deadline.
						if (!early_failure.empty()) break;
					}
					if (!acknowledged) break;
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
			}
		}
		if (exited) result.canceled = result.timed_out = false;
		else (void)interrupted();
		if (!early_failure.empty()) result.error = std::move(early_failure);
		else if (result.canceled) result.error = "Remote command canceled.";
		else if (result.timed_out) result.error = "Remote command timed out.";
		else if (result.output_truncated)
			result.error = std::string(uam::platform::kCapturedCommandOutputLimitError);
		// Retained mutation records outlive interruption and are removed only after the caller saves settlement.
		if (!retained)
		{
			// An unfinished command still asks the host to stop its worker, but briefly: the helper reclaims an abandoned transient worker itself.
			if (exited) m_commandInterrupt = nullptr;
			else m_commandInterrupt = [cleanup_deadline = std::chrono::steady_clock::now() + m_cleanupLimit] { return std::chrono::steady_clock::now() >= cleanup_deadline; };
			std::string stop_error;
			const bool stopped = exited || StopProcess(session_id, &stop_error);
			// An answer, even an error, settles what the host holds; no answer leaves it unknown.
			const bool stop_answered = stopped || m_connected;
			std::string remove_error;
			const bool removed = RemoveProcess(session_id, &remove_error);
			if (started)
			{
				if (!stopped) result.error += " Remote process stop failed: " + stop_error;
				if (!removed) result.error += " Remote process cleanup failed: " + remove_error;
			}
			// A start the helper refused left nothing behind, so its error stands alone. A start whose reply never
			// came may have run: unless the host then answered the stop, the command may still be running there.
			else if (!start_refused && !stop_answered && !removed)
				result.error += " Its start was not confirmed and the host could not be reached to stop it, so the command may still be running there.";
		}
		result.ok = exited && result.exit_code == 0 && result.error.empty() &&
		    !result.canceled && !result.timed_out && !result.output_truncated;
		return result;
	}

	void RunnerClient::SetProcessControlToken(const std::string& session_id,
	                                          std::string control_token)
	{
		m_processControlTokens[session_id] = std::move(control_token);
	}

	bool RunnerClient::AddProcessControlToken(nlohmann::json& request,
	                                          const std::string& session_id,
	                                          std::string* error_out)
	{
		if (m_expectedProtocolVersion < 3) return true;
		const auto found = m_processControlTokens.find(session_id);
		if (found == m_processControlTokens.end() || found->second.empty())
		{
			if (error_out != nullptr) *error_out = "The remote process control token is unavailable.";
			return false;
		}
		request["controlToken"] = found->second;
		return true;
	}

	bool RunnerClient::WriteProcess(const std::string& session_id, std::string_view bytes,
	                                std::string* error_out, std::string_view delivery_id,
	                                const std::function<bool()>& interrupt)
	{
		nlohmann::json request = {{"type", "process.write"}, {"sessionId", session_id},
		                          {"dataBase64", uam::base64::Encode(bytes)}};
		if (!AddProcessControlToken(request, session_id, error_out)) return false;
		const std::uint64_t sequence = m_processInputSequences[session_id] + 1;
		if (m_expectedProtocolVersion >= 3) request["inputSequence"] = sequence;
		if (m_expectedProtocolVersion >= 3 && !delivery_id.empty())
			request["deliveryId"] = delivery_id;
		nlohmann::json response;
		bool written = Request(request, response, error_out, interrupt);
		if (!written && m_expectedProtocolVersion >= 3 && !m_connected && Connect(error_out, {}, interrupt))
			written = Request(std::move(request), response, error_out, interrupt);
		if (written)
		{
			const std::uint64_t accepted_sequence = response.value(
			    "result", nlohmann::json::object()).value("inputSequence", sequence);
			m_processInputSequences[session_id] = std::max(
			    m_processInputSequences[session_id], accepted_sequence);
		}
		return written;
	}

	void RunnerClient::NoteChannelDesktop(const nlohmann::json& response)
	{
		if (!response.contains("result") || !response["result"].is_object()) return;
		const nlohmann::json& result = response["result"];
		if (!result.contains("desktopIdleMs") || !result["desktopIdleMs"].is_number_integer() ||
		    !result.contains("desktopEpoch") || !result["desktopEpoch"].is_string()) return;
		m_channelDesktopReported = true;
		m_channelDesktopIdleMs = result["desktopIdleMs"].get<std::int64_t>();
		m_channelDesktopEpoch = result["desktopEpoch"].get<std::string>();
	}

	bool RunnerClient::OpenChannel(const std::string& channel_id, std::string* error_out,
	                               bool attach_if_exists, std::int64_t lease_ms, std::stop_token stop_token,
	                               const std::string& desktop_epoch, bool fence_desktop)
	{
		if (!Connect(error_out, stop_token)) return false;
		if (lease_ms != 0 && !m_leasedChannelTake)
		{
			if (error_out != nullptr) *error_out = "The remote runner does not support leased channel handoff.";
			return false;
		}
		nlohmann::json response;
		nlohmann::json open = {{"type", "channel.open"}, {"channelId", channel_id},
		                       {"attachIfExists", attach_if_exists}, {"leaseMs", lease_ms}};
		if (!desktop_epoch.empty()) open["desktopEpoch"] = desktop_epoch;
		if (fence_desktop) open["fenceDesktop"] = true;
		if (!Request(std::move(open), response, error_out, [stop_token] { return stop_token.stop_requested(); })) return false;
		if (m_expectedProtocolVersion >= 3)
		{
			const nlohmann::json& result = response["result"];
			m_channelCursors[ChannelCursorKey(channel_id, "remoteToDesktop")] =
			    result.value("remoteToDesktopCursor", static_cast<std::uintmax_t>(0));
			m_channelCursors[ChannelCursorKey(channel_id, "desktopToRemote")] =
			    result.value("desktopToRemoteCursor", static_cast<std::uintmax_t>(0));
			m_channelWriteSequences[ChannelCursorKey(channel_id, "remoteToDesktop")] =
			    result.value("remoteToDesktopWriteSequence", std::uint64_t{0});
			m_channelWriteSequences[ChannelCursorKey(channel_id, "desktopToRemote")] =
			    result.value("desktopToRemoteWriteSequence", std::uint64_t{0});
		}
		return true;
	}

	bool RunnerClient::TakeChannel(const std::string& channel_id, std::string_view direction,
	                               std::string& bytes, std::string* error_out)
	{
		bytes.clear();
		if (!Connect(error_out)) return false;
		if (!m_leasedChannelTake)
		{
			if (error_out != nullptr) *error_out = "The remote runner does not support leased channel handoff.";
			return false;
		}
		nlohmann::json response;
		// Consumption is destructive: an uncertain response must never be retried.
		if (!Request({{"type", "channel.take"}, {"channelId", channel_id},
		              {"direction", direction}}, response, error_out)) return false;
		const nlohmann::json& result = response["result"];
		if (!result.contains("dataBase64") || !result["dataBase64"].is_string() ||
		    result["dataBase64"].get_ref<const std::string&>().size() > 87384 ||
		    !uam::base64::Decode(result["dataBase64"].get_ref<const std::string&>(), bytes) || bytes.size() > 65536)
		{
			bytes.clear();
			if (error_out != nullptr) *error_out = "The remote runner returned invalid channel handoff bytes.";
			return false;
		}
		return true;
	}

	bool RunnerClient::WriteChannel(const std::string& channel_id,
	                                std::string_view direction, std::string_view bytes,
	                                std::string* error_out, std::stop_token stop_token)
	{
		const std::string sequence_key = ChannelCursorKey(channel_id, direction);
		nlohmann::json request = {{"type", "channel.write"}, {"channelId", channel_id},
		                          {"direction", direction},
		                          {"dataBase64", uam::base64::Encode(bytes)}};
		const std::uint64_t sequence = m_channelWriteSequences[sequence_key] + 1;
		if (m_expectedProtocolVersion >= 3) request["writeSequence"] = sequence;
		nlohmann::json response;
		bool written = Request(request, response, error_out, [stop_token] { return stop_token.stop_requested(); });
		if (!written && m_expectedProtocolVersion >= 3 && !m_connected && Connect(error_out, stop_token))
			written = Request(std::move(request), response, error_out, [stop_token] { return stop_token.stop_requested(); });
		if (written) m_channelWriteSequences[sequence_key] = sequence;
		if (written) NoteChannelDesktop(response);
		return written;
	}

	bool RunnerClient::PollChannel(const std::string& channel_id,
	                               std::string_view direction, std::string& bytes,
	                               std::string* error_out, std::uintmax_t* cursor_out)
	{
		const std::string cursor_key = ChannelCursorKey(channel_id, direction);
		nlohmann::json request = {{"type", "channel.poll"}, {"channelId", channel_id},
		                          {"direction", direction}};
		if (m_expectedProtocolVersion >= 3)
		{
			request["acknowledgedOutput"] = true;
			request["cursor"] = m_channelCursors[cursor_key];
		}
		nlohmann::json response;
		if (!Request(std::move(request), response, error_out)) return false;
		std::string parsed;
		if (!response.contains("result") || !response["result"].is_object() ||
		    !uam::base64::Decode(response["result"].value("dataBase64", ""), parsed))
		{
			if (error_out != nullptr) *error_out = "The runner channel returned invalid data.";
			return false;
		}
		const std::uintmax_t cursor = response["result"].value(
		    "cursor", m_channelCursors[cursor_key] + parsed.size());
		if (cursor_out != nullptr) *cursor_out = cursor;
		bytes = std::move(parsed);
		NoteChannelDesktop(response);
		return true;
	}

	bool RunnerClient::AcknowledgeChannel(const std::string& channel_id,
	                                      std::string_view direction,
	                                      std::uintmax_t cursor,
	                                      std::string* error_out)
	{
		const std::string cursor_key = ChannelCursorKey(channel_id, direction);
		if (m_expectedProtocolVersion < 3)
		{
			m_channelCursors[cursor_key] = cursor;
			return true;
		}
		nlohmann::json request = {{"type", "channel.ack"}, {"channelId", channel_id},
		                          {"direction", direction}, {"cursor", cursor}};
		nlohmann::json response;
		bool acknowledged = Request(request, response, error_out);
		if (!acknowledged && !m_connected && Connect(error_out))
			acknowledged = Request(std::move(request), response, error_out);
		if (!acknowledged) return false;
		m_channelCursors[cursor_key] = cursor;
		return true;
	}

	bool RunnerClient::CloseChannel(const std::string& channel_id, std::string* error_out, std::stop_token stop_token)
	{
		nlohmann::json response;
		return Request({{"type", "channel.close"}, {"channelId", channel_id}}, response,
		               error_out, [stop_token] { return stop_token.stop_requested(); });
	}

	bool RunnerClient::UploadFile(const std::string& upload_id,
	                              const std::filesystem::path& remote_path,
	                              std::string_view bytes, std::string* error_out, std::stop_token stop_token)
	{
		if (!Connect(error_out, stop_token)) return false;
		const auto abort = [&]
		{
			if (stop_token.stop_requested()) return;
			nlohmann::json ignored;
			if (!m_connected) (void)Connect(nullptr, stop_token);
			if (m_connected)
				(void)Request({{"type", "file.abort"}, {"uploadId", upload_id}}, ignored,
				              nullptr, [stop_token] { return stop_token.stop_requested(); });
		};
		std::uint64_t digest = uam::hashing::kFnv1a64OffsetBasis;
		uam::hashing::UpdateFnv1a64(
		    digest, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
		nlohmann::json response;
		if (!Request({{"type", "file.begin"}, {"uploadId", upload_id},
		              {"path", uam::paths::Utf8PathString(remote_path)}, {"size", bytes.size()},
		              {"digest", uam::hashing::Hex64Padded(digest)}},
		             response, error_out, [stop_token] { return stop_token.stop_requested(); }))
		{
			abort();
			return false;
		}
		for (std::size_t offset = 0; offset < bytes.size(); offset += 256 * 1024)
		{
			const std::string_view chunk = bytes.substr(offset, 256 * 1024);
			if (!Request({{"type", "file.write"}, {"uploadId", upload_id},
			              {"dataBase64", uam::base64::Encode(chunk)}}, response, error_out, [stop_token] { return stop_token.stop_requested(); }))
			{
				abort();
				return false;
			}
		}
		if (!Request({{"type", "file.commit"}, {"uploadId", upload_id}}, response,
		             error_out, [stop_token] { return stop_token.stop_requested(); }))
		{
			abort();
			return false;
		}
		// The helper checked size and digest before publishing; this confirms what the host's disk now holds.
		// Helpers from before this field report nothing, and their commit check stands.
		const nlohmann::json& committed = response["result"];
		if (const auto published = committed.find("size"); published != committed.end() &&
		    (!published->is_number_unsigned() || published->get<std::uintmax_t>() != bytes.size()))
		{
			(void)RemoveFile(upload_id, remote_path);
			if (error_out != nullptr)
				*error_out = "The uploaded file is incomplete on the host (" +
				    (published->is_number_unsigned() ? std::to_string(published->get<std::uintmax_t>()) : std::string("unknown")) +
				    " of " + std::to_string(bytes.size()) + " bytes), so it was removed; check the host's free space.";
			return false;
		}
		return true;
	}

	bool RunnerClient::UploadFileFromPath(const std::string& upload_id,
	                                      const std::filesystem::path& remote_path,
	                                      const std::filesystem::path& source,
	                                      const std::function<void(std::uintmax_t, std::uintmax_t)>& progress,
	                                      std::string* error_out, std::stop_token stop_token)
	{
		const auto fail = [error_out](std::string message)
		{
			if (error_out != nullptr) *error_out = std::move(message);
			return false;
		};
		if (!Connect(error_out, stop_token)) return false;
		std::error_code size_error;
		const std::uintmax_t size = std::filesystem::file_size(source, size_error);
		std::ifstream file(source, std::ios::binary);
		if (size_error || !file) return fail("The file could not be opened for upload.");
		if (size > m_maxUploadBytes)
			return fail(m_maxUploadBytes < kMaxUploadBytes && size <= kMaxUploadBytes
			    ? "Update the SSH helper in Settings to attach files over 25 MB to this host."
			    : "The file is larger than the host accepts.");
		const auto interrupt = [stop_token] { return stop_token.stop_requested(); };
		std::string chunk(256 * 1024, '\0');
		const auto read_chunk = [&file, &chunk]
		{
			file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
			return static_cast<std::size_t>(file.gcount());
		};
		std::uint64_t digest = uam::hashing::kFnv1a64OffsetBasis;
		std::uintmax_t hashed = 0;
		for (std::size_t count = read_chunk(); count > 0; count = read_chunk())
		{
			if (interrupt()) return fail("The upload was canceled.");
			uam::hashing::UpdateFnv1a64(digest, reinterpret_cast<const unsigned char*>(chunk.data()), count);
			hashed += count;
		}
		if (file.bad() || hashed != size) return fail("The file changed or could not be read while preparing the upload.");
		file.clear();
		file.seekg(0);
		// Also after a cancel or a dropped connection, so the helper drops the partial temporary file.
		const auto abort = [&] { AbortUpload(upload_id); };
		nlohmann::json response;
		if (!Request({{"type", "file.begin"}, {"uploadId", upload_id}, {"path", uam::paths::Utf8PathString(remote_path)},
		              {"size", size}, {"digest", uam::hashing::Hex64Padded(digest)}}, response, error_out, interrupt))
		{
			abort();
			return false;
		}
		std::uintmax_t sent = 0;
		for (std::size_t count = read_chunk(); count > 0; count = read_chunk())
		{
			if (!Request({{"type", "file.write"}, {"uploadId", upload_id},
			              {"dataBase64", uam::base64::Encode(std::string_view(chunk.data(), count))}}, response, error_out, interrupt))
			{
				abort();
				return false;
			}
			sent += count;
			if (progress) progress(sent, size);
		}
		if (file.bad() || sent != size)
		{
			abort();
			return fail("The file changed or could not be read during the upload.");
		}
		if (!Request({{"type", "file.commit"}, {"uploadId", upload_id}}, response, error_out, interrupt))
		{
			const bool reply_lost = !m_connected;
			abort();
			// A commit whose reply was lost may have published the file. The helper refused a target that already
			// existed at begin, so whatever is there now can only be this copy.
			// Only when the abort reached the host again: another reconnect straight after would fail the same way.
			if (reply_lost && m_connected) (void)RemoveFile(upload_id, remote_path);
			return false;
		}
		const nlohmann::json& committed = response["result"];
		if (const auto published = committed.find("size"); published != committed.end() &&
		    (!published->is_number_unsigned() || published->get<std::uintmax_t>() != size))
		{
			(void)RemoveFile(upload_id, remote_path);
			return fail("The uploaded file was incomplete on the host and was removed; check the host's free space.");
		}
		return true;
	}

	bool RunnerClient::PrepareProviderContext(const std::filesystem::path& directory, std::string* error_out, std::stop_token stop_token)
	{
		nlohmann::json response;
		return Request({{"type", "context.prepare"}, {"directory", uam::paths::Utf8PathString(directory)}}, response, error_out, [stop_token] { return stop_token.stop_requested(); });
	}

	bool RunnerClient::RemoveProviderContext(const std::filesystem::path& directory, std::string* error_out, std::stop_token stop_token)
	{
		nlohmann::json response;
		return Request({{"type", "context.remove"}, {"directory", uam::paths::Utf8PathString(directory)}}, response, error_out, [stop_token] { return stop_token.stop_requested(); });
	}

	bool RunnerClient::ReconnectForCleanup(std::string* error_out)
	{
		if (m_connected) return true;
		const auto budget_spent = [deadline = std::chrono::steady_clock::now() + m_cleanupLimit]
		{ return std::chrono::steady_clock::now() >= deadline; };
		if (Connect(error_out, {}, budget_spent)) return true;
		// A spent budget reads as an interruption, which is not what happened.
		if (error_out != nullptr && budget_spent()) *error_out = "The host could not be reached again to clean up.";
		return false;
	}

	void RunnerClient::AbortUpload(const std::string& upload_id)
	{
		// A host that cannot be reached again in time is left to the helper, which expires a quiet upload itself.
		if (!ReconnectForCleanup()) return;
		nlohmann::json ignored;
		// Bounded by the request deadline, not the cancel that may have ended the transfer.
		(void)Request({{"type", "file.abort"}, {"uploadId", upload_id}}, ignored, nullptr);
	}

	bool RunnerClient::RemoveFile(const std::string& request_id,
	                              const std::filesystem::path& remote_path,
	                              std::string* error_out)
	{
		if (!ReconnectForCleanup(error_out)) return false;
		nlohmann::json request = {{"type", "file.remove"}, {"uploadId", request_id},
		                          {"path", uam::paths::Utf8PathString(remote_path)}};
		nlohmann::json response;
		bool removed = Request(request, response, error_out);
		// Only a transport failure is retried; the reply's error is kept when the host cannot be reached again. A
		// removal that ran before its reply was lost reports remove_failed on the retry, as any failed transport did.
		if (!removed && !m_connected && ReconnectForCleanup())
			removed = Request(std::move(request), response, error_out);
		return removed;
	}

	bool RunnerClient::SweepChatAttachments(const std::string& request_id, const std::filesystem::path& folder, const std::set<std::string>& keep,
	                                        std::size_t& left, std::string* error_out)
	{
		left = 0;
		nlohmann::json response;
		if (!Request({{"type", "file.sweepChatAttachments"}, {"uploadId", request_id}, {"path", uam::paths::Utf8PathString(folder)}, {"keep", keep}}, response, error_out)) return false;
		const auto result = response.find("result");
		if (result != response.end() && result->is_object() && result->contains("left") && (*result)["left"].is_number_unsigned()) left = (*result)["left"].get<std::size_t>();
		return true;
	}

	bool RunnerClient::CopyFile(const std::string& request_id,
	                            const std::filesystem::path& source_path,
	                            const std::filesystem::path& target_path,
	                            const bool overwrite, std::string* error_out)
	{
		nlohmann::json response;
		return Request({{"type", "file.copy"}, {"uploadId", request_id},
		                {"sourcePath", uam::paths::Utf8PathString(source_path)},
		                {"targetPath", uam::paths::Utf8PathString(target_path)}, {"overwrite", overwrite}},
		               response, error_out);
	}

	bool RunnerClient::ConfigureStartup(bool enabled, std::string* error_out, std::stop_token stop_token)
	{
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_runnerStartup || !m_runnerStartupObservation)
		{
			if (error_out != nullptr) *error_out = "Update this host's UAM runner to confirm login startup.";
			return false;
		}
		nlohmann::json response;
		if (!Request({{"type", "startup.configure"}, {"enabled", enabled}}, response, error_out,
		    [stop_token]() { return stop_token.stop_requested(); })) return false;
		const nlohmann::json result = response.value("result", nlohmann::json::object());
		if (!result.is_object() || !result.contains("status") || !result["status"].is_string() ||
		    !result.contains("enabled") || !result["enabled"].is_boolean() ||
		    result["enabled"].get<bool>() != enabled || result["status"].get<std::string>() != (enabled ? "enabled" : "disabled"))
		{
			if (error_out != nullptr) *error_out = "The runner startup registration could not be confirmed; update the host runner.";
			return false;
		}
		return true;
	}

	bool RunnerClient::ObserveStartup(std::string& status, std::string* error_out, std::stop_token stop_token)
	{
		status.clear();
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_runnerStartupObservation)
		{
			if (error_out != nullptr) *error_out = "Update this host's runner to observe login startup.";
			return false;
		}
		nlohmann::json response;
		if (!Request({{"type", "startup.observe"}}, response, error_out,
		    [stop_token]() { return stop_token.stop_requested(); })) return false;
		const nlohmann::json result = response.value("result", nlohmann::json::object());
		if (!result.is_object() || !result.contains("status") || !result["status"].is_string() ||
		    !result.contains("enabled") || !result["enabled"].is_boolean())
		{
			if (error_out != nullptr) *error_out = "The runner returned an invalid startup observation.";
			return false;
		}
		const std::string observed = result["status"].get<std::string>();
		if ((observed != "enabled" && observed != "disabled") || result["enabled"].get<bool>() != (observed == "enabled"))
		{
			if (error_out != nullptr) *error_out = "The runner returned an invalid startup observation.";
			return false;
		}
		status = observed;
		return true;
	}

	bool RunnerClient::PrepareTextWorker(std::string_view id, std::string_view provider, std::filesystem::path& directory, std::string* error_out, std::stop_token stop_token)
	{
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_isolatedTextWorkers) { if (error_out != nullptr) *error_out = "Update this host's runner to run isolated memory workers."; return false; }
		nlohmann::json response;
		if (!Request({{"type", "worker.prepare"}, {"workerId", id}, {"providerId", provider}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		if (!response["result"].contains("directory") || !response["result"]["directory"].is_string()) { if (error_out != nullptr) *error_out = "The runner returned an invalid text worker directory."; return false; }
		directory = paths::PathFromUtf8(response["result"]["directory"].get<std::string>());
		return uam::execution_hosts::IsAbsoluteRemotePath("linux", paths::Utf8PathString(directory)) || uam::execution_hosts::IsAbsoluteRemotePath("windows", paths::Utf8PathString(directory));
	}
	bool RunnerClient::RemoveTextWorker(std::string_view id, std::string* error_out)
	{
		nlohmann::json response;
		return Request({{"type", "worker.remove"}, {"workerId", id}}, response, error_out);
	}

	bool RunnerClient::DropSecret(std::string_view value, std::string& remote_path, std::string* error_out, std::stop_token stop_token)
	{
		remote_path.clear();
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		constexpr const char* kHelperTooOld = "This host's UAM helper is too old to receive secrets; update it in Settings > Remote hosts.";
		if (!m_secretDrop) { if (error_out != nullptr) *error_out = kHelperTooOld; return false; }
		nlohmann::json response;
		// Older helpers do not advertise secretDrop, so they never receive this request.
		if (!Request({{"type", "secret.drop"}, {"dataBase64", uam::base64::Encode(value)}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		const auto path = response["result"].find("path");
		if (path == response["result"].end() || !path->is_string() || path->get_ref<const std::string&>().empty())
		{
			if (error_out != nullptr) *error_out = "The UAM helper returned an invalid secret path.";
			return false;
		}
		remote_path = path->get<std::string>();
		return true;
	}

	bool RunnerClient::ListMemoryEntries(const std::filesystem::path& workspace, std::vector<MemoryLibraryStore::Entry>& entries, std::string* error_out, std::stop_token stop_token)
	{
		entries.clear();
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_projectMemory) { if (error_out != nullptr) *error_out = "Update this host's runner to manage project memory."; return false; }
		nlohmann::json response;
		if (!Request({{"type", "memory.list"}, {"workspace", paths::Utf8PathString(workspace)}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		const nlohmann::json& result = response["result"];
		if (!result.is_object() || !result.contains("entries") || !result["entries"].is_array() || result["entries"].size() > 200) { if (error_out != nullptr) *error_out = "The runner returned invalid project memory."; return false; }
		for (const nlohmann::json& value : result["entries"])
		{
			MemoryLibraryStore::Entry entry;
			if (!DecodeMemoryEntry(value, entry)) { if (error_out != nullptr) *error_out = "The runner returned an invalid memory entry."; entries.clear(); return false; }
			entries.push_back(std::move(entry));
		}
		return true;
	}

	bool RunnerClient::CreateMemoryEntry(const std::filesystem::path& workspace, const MemoryLibraryStore::Draft& draft, MemoryLibraryStore::Entry& created, std::string* error_out, std::stop_token stop_token)
	{
		if (stop_token.stop_requested()) { if (error_out != nullptr) *error_out = "Memory scan canceled."; return false; }
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_projectMemory) { if (error_out != nullptr) *error_out = "Update this host's runner to manage project memory."; return false; }
		nlohmann::json response;
		const nlohmann::json value = {{"category", draft.category}, {"title", draft.title}, {"memory", draft.memory}, {"evidence", draft.evidence}, {"confidence", draft.confidence}, {"sourceChatId", draft.source_chat_id}, {"extractionKey", draft.extraction_key}};
		if (!Request({{"type", "memory.create"}, {"workspace", paths::Utf8PathString(workspace)}, {"draft", value}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		if (!response["result"].contains("entry") || !DecodeMemoryEntry(response["result"]["entry"], created)) { if (error_out != nullptr) *error_out = "The runner returned an invalid created memory entry."; return false; }
		return true;
	}

	bool RunnerClient::DeleteMemoryEntry(const std::filesystem::path& workspace, std::string_view id, std::string* error_out)
	{
		if (!m_connected && !Connect(error_out)) return false;
		if (!m_projectMemory) { if (error_out != nullptr) *error_out = "Update this host's runner to manage project memory."; return false; }
		nlohmann::json response;
		return Request({{"type", "memory.delete"}, {"workspace", paths::Utf8PathString(workspace)}, {"entryId", id}}, response, error_out);
	}

	bool RunnerClient::ReadProjectMemory(const std::filesystem::path& workspace, int budget, std::string& text,
	    std::string* error_out, std::stop_token stop_token)
	{
		text.clear();
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_contextRead)
		{
			if (error_out != nullptr) *error_out = "Update this host's UAM runner to read remote project memory.";
			return false;
		}
		nlohmann::json response;
		if (!Request({{"type", "context.memory"}, {"workspace", uam::paths::Utf8PathString(workspace)}, {"budget", budget}, {"detailReferences", true}},
		    response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		if (!response.contains("result") || !response["result"].is_object() || !response["result"].contains("text") || !response["result"]["text"].is_string() || response["result"]["text"].get_ref<const std::string&>().size() > 65536)
		{
			if (error_out != nullptr) *error_out = "The remote runner returned invalid memory text.";
			return false;
		}
		text = response["result"]["text"].get<std::string>();
		return true;
	}

	bool RunnerClient::ReadWorkspaceFile(const std::string& workspace, const std::string& path, nlohmann::json& file,
	    std::string* error_out, std::stop_token stop_token)
	{
		file = nullptr;
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_workspaceFileRead)
		{
			if (error_out != nullptr) *error_out = "Update this host's UAM runner to inspect workspace files.";
			return false;
		}
		std::string text;
		std::string relative_path;
		std::string fingerprint;
		std::size_t total = 0;
		do
		{
			nlohmann::json request = {{"type", "workspace.file.read"}, {"workspace", workspace}, {"path", path}, {"offset", text.size()}};
			if (!fingerprint.empty()) request["fingerprint"] = fingerprint;
			nlohmann::json response;
			if (!Request(request, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
			const nlohmann::json result = response.value("result", nlohmann::json{});
			std::string chunk;
			if (!result.is_object() || !result.contains("totalBytes") || !result["totalBytes"].is_number_integer() ||
			    result["totalBytes"].get<std::int64_t>() < 0 || result["totalBytes"].get<std::int64_t>() > 1024 * 1024 ||
			    !result.contains("offset") || !result["offset"].is_number_integer() || result["offset"] != text.size() ||
			    !result.contains("path") || !result["path"].is_string() || result["path"].get_ref<const std::string&>().empty() ||
			    result["path"].get_ref<const std::string&>().size() > 16384 ||
			    !result.contains("fingerprint") || !result["fingerprint"].is_string() || result["fingerprint"].get_ref<const std::string&>().size() != 16 ||
			    !result.contains("dataBase64") || !result["dataBase64"].is_string() ||
			    result["dataBase64"].get_ref<const std::string&>().size() > 699052 ||
			    !uam::base64::Decode(result["dataBase64"].get_ref<const std::string&>(), chunk))
			{
				if (error_out != nullptr) *error_out = "The runner returned an invalid file preview.";
				return false;
			}
			const std::size_t next_total = result["totalBytes"].get<std::size_t>();
			if (text.size() > next_total || chunk.size() != std::min<std::size_t>(512 * 1024, next_total - text.size()) ||
			    (!fingerprint.empty() && (result["fingerprint"] != fingerprint || result["path"] != relative_path || next_total != total)))
			{
				if (error_out != nullptr) *error_out = "The file changed while loading.";
				return false;
			}
			total = next_total;
			relative_path = result["path"].get<std::string>();
			fingerprint = result["fingerprint"].get<std::string>();
			text += chunk;
		} while (text.size() < total);
		if (uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(text)) != fingerprint || text.find('\0') != std::string::npos)
		{
			if (error_out != nullptr) *error_out = "The runner returned an invalid file preview.";
			return false;
		}
		file = {{"text", std::move(text)}, {"path", std::move(relative_path)}};
		return true;
	}

	bool RunnerClient::ReadWorkspaceAttachment(const std::string& workspace, const std::string& path, std::string& bytes,
	    std::size_t max_bytes,
	    std::string* error_out, std::stop_token stop_token)
	{
		bytes.clear();
		max_bytes = std::min<std::size_t>(max_bytes, 25 * 1024 * 1024);
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_workspaceAttachmentRead)
		{
			if (error_out != nullptr) *error_out = "Update this host's UAM runner to deliver image attachments.";
			return false;
		}
		std::string text;
		std::string relative_path;
		std::string fingerprint;
		std::size_t total = 0;
		do
		{
			nlohmann::json request = {{"type", "workspace.attachment.read"}, {"workspace", workspace}, {"path", path}, {"offset", text.size()}};
			if (!fingerprint.empty()) request["fingerprint"] = fingerprint;
			nlohmann::json response;
			if (!Request(request, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
			const nlohmann::json result = response.value("result", nlohmann::json{});
			std::string chunk;
			if (!result.is_object() || !result.contains("totalBytes") || !result["totalBytes"].is_number_integer() ||
			    result["totalBytes"].get<std::int64_t>() < 0 || result["totalBytes"].get<std::int64_t>() > static_cast<std::int64_t>(max_bytes) ||
			    !result.contains("offset") || !result["offset"].is_number_integer() || result["offset"] != text.size() ||
			    !result.contains("path") || !result["path"].is_string() || result["path"].get_ref<const std::string&>().empty() ||
			    result["path"].get_ref<const std::string&>().size() > 16384 ||
			    !result.contains("fingerprint") || !result["fingerprint"].is_string() || result["fingerprint"].get_ref<const std::string&>().size() != 16 ||
			    !result.contains("dataBase64") || !result["dataBase64"].is_string() ||
			    result["dataBase64"].get_ref<const std::string&>().size() > 699052 ||
			    !uam::base64::Decode(result["dataBase64"].get_ref<const std::string&>(), chunk))
			{
				if (error_out != nullptr) *error_out = "The runner returned an invalid image attachment.";
				return false;
			}
			const std::size_t next_total = result["totalBytes"].get<std::size_t>();
			if (text.size() > next_total || chunk.size() != std::min<std::size_t>(512 * 1024, next_total - text.size()) ||
			    (!fingerprint.empty() && (result["fingerprint"] != fingerprint || result["path"] != relative_path || next_total != total)))
			{
				if (error_out != nullptr) *error_out = "The image changed while loading.";
				return false;
			}
			total = next_total;
			relative_path = result["path"].get<std::string>();
			fingerprint = result["fingerprint"].get<std::string>();
			text += chunk;
		} while (text.size() < total);
		if (uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(text)) != fingerprint)
		{
			if (error_out != nullptr) *error_out = "The runner returned an invalid image attachment.";
			return false;
		}
		bytes = std::move(text);
		return true;
	}

	bool RunnerClient::QueryOpenCodeNative(const std::string& session_id, const nlohmann::json& operation, nlohmann::json& result,
	    std::string* error_out, std::stop_token stop_token)
	{
		result = nullptr;
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_openCodeNativeControl)
		{ if (error_out != nullptr) *error_out = "Update this host's UAM runner for native OpenCode child permissions."; return false; }
		nlohmann::json request{{"type", "opencode.native"}, {"sessionId", session_id}, {"operation", operation}};
		if (!AddProcessControlToken(request, session_id, error_out)) return false;
		nlohmann::json response;
		if (!Request(std::move(request), response, error_out, [stop_token] { return stop_token.stop_requested(); })) return false;
		if (!response.contains("result") || response["result"].dump().size() > 262144)
		{ if (error_out != nullptr) *error_out = "The native OpenCode response exceeded its bound."; return false; }
		result = std::move(response["result"]);
		return true;
	}

	bool RunnerClient::ObserveOpenCodeTerminal(int port, const std::string& token, const std::string& workspace,
	    const nlohmann::json& operation, nlohmann::json& result, std::string* error_out, std::stop_token stop_token)
	{
		result = nullptr;
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_openCodeTerminalObservation)
		{ if (error_out) *error_out = "Update this host's UAM runner for native OpenCode terminal activity."; return false; }
		nlohmann::json response;
		if (!Request({{"type", "opencode.terminal.observe"}, {"port", port}, {"token", token}, {"workspace", workspace}, {"operation", operation}},
		    response, error_out, [stop_token] { return stop_token.stop_requested(); })) return false;
		if (!response.contains("result") || response["result"].dump().size() > 262144)
		{ if (error_out) *error_out = "The native OpenCode observation exceeded its bound."; return false; }
		result = std::move(response["result"]);
		return true;
	}

	bool RunnerClient::ReadUsageAccountingFile(const std::filesystem::path& path, nlohmann::json& progress, std::string* error_out, std::stop_token stop_token)
	{
		progress = nullptr;
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		std::string error;
		std::filesystem::path temporary = path; temporary += ".download-" + Nonce();
		struct Cleanup
		{
			std::filesystem::path path;
			~Cleanup() { std::error_code ignored; std::filesystem::remove(path, ignored); }
		} cleanup{temporary};
		if (uam::paths::IsLinkOrReparsePointNoThrow(path.parent_path()) || uam::paths::IsLinkOrReparsePointNoThrow(path) || uam::paths::IsLinkOrReparsePointNoThrow(temporary) || !uam::paths::CreateDirectoriesNoThrow(path.parent_path()))
		{ if (error_out) *error_out = "Could not prepare usage cache."; return false; }
		uam::io::AtomicWriteResult staged_result;
		const bool staged = uam::io::WriteAndSyncAtomicTemp(temporary, uam::io::AtomicTempProducer([&](const std::function<bool(std::string_view)>& append)
		{
		if (!m_usageAccountingStream)
		{
			nlohmann::json document;
			if (!ReadUsageAccounting(document, error_out, stop_token)) return false;
			if (document.value("pending", false)) { progress = std::move(document); return true; }
			if (!append(nlohmann::json({{"version", 3}, {"range", document["version"] == 2 ? "all-recorded" : "rolling-90-days"}, {"asOfMs", document["asOfMs"]}, {"metadata", document["metadata"]}}).dump() + "\n")) return false;
			for (const nlohmann::json& fact : document["facts"])
			{
				if (stop_token.stop_requested()) { if (error_out) *error_out = "Usage accounting loading was cancelled."; return false; }
				if (!append(fact.dump() + "\n")) return false;
			}
		}
		else
		{
			std::uint64_t offset = 0, total = 0, hash = uam::hashing::kFnv1a64OffsetBasis;
			std::string fingerprint;
			do
			{
				const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
				const std::function<bool()> interrupted = [stop_token, deadline]() { return stop_token.stop_requested() || std::chrono::steady_clock::now() >= deadline; };
				nlohmann::json request{{"type", "usage.accounting"}, {"format", "jsonl-v3"}, {"offset", offset}};
				if (!fingerprint.empty()) request["fingerprint"] = fingerprint;
				nlohmann::json response;
				if (!Request(request, response, error_out, interrupted, nullptr, deadline)) return false;
				const nlohmann::json result = response.value("result", nlohmann::json{});
				if (result.is_object() && result.contains("pending"))
				{
					if (offset || result["pending"] != true || !result.contains("collectionError") || !result["collectionError"].is_string() || result["collectionError"].get_ref<const std::string&>().size() > 1024)
					{ if (error_out) *error_out = "The runner returned invalid usage progress."; return false; }
					progress = result; return true;
				}
				std::string chunk;
				if (!result.is_object() || result.value("format", nlohmann::json{}) != "jsonl-v3" || !result.contains("totalBytes") || !result["totalBytes"].is_number_integer() || result["totalBytes"] <= 0 || result["totalBytes"] > uam::usage::kMaxExactTokenCount ||
				    !result.contains("offset") || !result["offset"].is_number_integer() || result["offset"] != offset || !result.contains("fingerprint") || !result["fingerprint"].is_string() || result["fingerprint"].get_ref<const std::string&>().size() != 16 ||
				    !result.contains("dataBase64") || !result["dataBase64"].is_string() || result["dataBase64"].get_ref<const std::string&>().size() > 699052 || !uam::base64::Decode(result["dataBase64"].get_ref<const std::string&>(), chunk))
				{ if (error_out) *error_out = "The runner returned invalid streamed accounting."; return false; }
				const std::uint64_t next_total = result["totalBytes"].get<std::uint64_t>();
				if (offset > next_total || chunk.size() != std::min<std::uint64_t>(512 * 1024, next_total - offset) || (!fingerprint.empty() && (result["fingerprint"] != fingerprint || total != next_total)) || chunk.find('\0') != std::string::npos)
				{ if (error_out) *error_out = "Usage accounting changed while loading."; return false; }
				total = next_total; fingerprint = result["fingerprint"].get<std::string>();
				if (!append(chunk)) { if (error_out) *error_out = "Could not save usage cache."; return false; }
				uam::hashing::UpdateFnv1a64(hash, chunk); offset += chunk.size();
			} while (offset < total);
			if (uam::hashing::Hex64Padded(hash) != fingerprint) { if (error_out) *error_out = "The runner returned invalid accounting fingerprint."; return false; }
		}
		return true;
		}), {}, staged_result);
		if (!staged) { if (error_out && error_out->empty()) *error_out = "Could not save usage cache."; return false; }
		if (progress.is_object()) return true;
		const std::function<bool()> cancelled = [stop_token]() { return stop_token.stop_requested(); };
		const std::shared_ptr<const uam::usage::ReceiptSnapshot> snapshot = uam::usage::ReadReceiptSnapshot(temporary, error, cancelled);
		if (!snapshot || !snapshot->Visit([](const uam::usage::AccountingRecord&) { return true; }, error, cancelled))
		{ if (error_out) *error_out = error; return false; }
		if (cancelled()) { if (error_out) *error_out = "Usage accounting loading was cancelled."; return false; }
		const uam::io::AtomicWriteResult published = uam::io::CommitSyncedAtomicTemp(path, temporary);
		if (!published.success) { if (error_out) *error_out = "Could not publish usage cache."; return false; }
		return true;
	}

	bool RunnerClient::ReadHostLoad(uam::platform::HostLoad& load, bool* unsupported_out, std::string* error_out, std::stop_token stop_token)
	{
		load = {};
		if (unsupported_out != nullptr) *unsupported_out = false;
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (m_hostLoadVersion < 1)
		{
			if (unsupported_out != nullptr) *unsupported_out = true;
			if (error_out != nullptr) *error_out = "Update this host's UAM runner to report its load.";
			return false;
		}
		nlohmann::json response;
		if (!Request({{"type", "host.load"}}, response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		if (!HostLoadFromJson(response.value("result", nlohmann::json{}), load))
		{
			if (error_out != nullptr) *error_out = "The runner returned an invalid host load.";
			return false;
		}
		return true;
	}

	bool RunnerClient::ReadUsageAccounting(nlohmann::json& snapshot,
	    std::string* error_out, std::stop_token stop_token)
	{
		snapshot = nullptr;
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_usageAccounting)
		{
			if (error_out != nullptr) *error_out = "Update this host's UAM runner to collect usage accounting.";
			return false;
		}
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		const std::function<bool()> interrupted = [stop_token, deadline]() { return stop_token.stop_requested() || std::chrono::steady_clock::now() >= deadline; };
		std::string text;
		std::string fingerprint;
		std::size_t total = 0;
		do
		{
			nlohmann::json request = {{"type", "usage.accounting"}, {"offset", text.size()}};
			if (!fingerprint.empty()) request["fingerprint"] = fingerprint;
			nlohmann::json response;
			if (!Request(request, response, error_out, interrupted, nullptr, deadline)) return false;
			const nlohmann::json result = response.value("result", nlohmann::json{});
			if (result.is_object() && result.contains("pending"))
			{
				if (!text.empty() || !result["pending"].is_boolean() || result["pending"] != true ||
				    !result.contains("collectionError") || !result["collectionError"].is_string() || result["collectionError"].get_ref<const std::string&>().size() > 1024)
				{ if (error_out) *error_out = "The runner returned invalid usage progress."; return false; }
				snapshot = result; return true;
			}
			std::string chunk;
			if (!result.is_object() || !result.contains("totalBytes") || !result["totalBytes"].is_number_integer() ||
			    result["totalBytes"].get<std::int64_t>() < 0 || result["totalBytes"].get<std::int64_t>() > 64 * 1024 * 1024 ||
			    !result.contains("offset") || !result["offset"].is_number_integer() || result["offset"] != text.size() ||
			    !result.contains("fingerprint") || !result["fingerprint"].is_string() || result["fingerprint"].get_ref<const std::string&>().size() != 16 ||
			    !result.contains("dataBase64") || !result["dataBase64"].is_string() ||
			    result["dataBase64"].get_ref<const std::string&>().size() > 699052 ||
			    !uam::base64::Decode(result["dataBase64"].get_ref<const std::string&>(), chunk))
			{
				if (error_out != nullptr) *error_out = "The runner returned an invalid usage accounting.";
				return false;
			}
			const std::size_t next_total = result["totalBytes"].get<std::size_t>();
			if (text.size() > next_total || chunk.size() != std::min<std::size_t>(512 * 1024, next_total - text.size()) ||
			    (!fingerprint.empty() && (result["fingerprint"] != fingerprint || next_total != total)))
			{
				if (error_out != nullptr) *error_out = "Usage accounting changed while loading.";
				return false;
			}
			total = next_total;
			fingerprint = result["fingerprint"].get<std::string>();
			text += chunk;
		} while (text.size() < total);
		if (uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(text)) != fingerprint || text.find('\0') != std::string::npos)
		{
			if (error_out != nullptr) *error_out = "The runner returned an invalid usage accounting.";
			return false;
		}
		snapshot = nlohmann::json::parse(text, nullptr, false);
		if (!snapshot.is_object() || !snapshot.contains("version") || (snapshot["version"] != 1 && snapshot["version"] != 2) || !snapshot.contains("asOfMs") || !snapshot["asOfMs"].is_number_integer() || snapshot["asOfMs"] <= 0 || snapshot["asOfMs"] >= uam::usage::kMaxExactTokenCount ||
		    !snapshot.contains("metadata") || !snapshot["metadata"].is_object() || !snapshot.contains("facts") || !snapshot["facts"].is_array() || snapshot["facts"].size() > 500000)
		{ if (error_out) *error_out = "The runner returned incompatible usage accounting."; snapshot = {}; return false; }
		const bool lifetime = snapshot["version"] == 2;
		if ((lifetime && (!snapshot.contains("range") || snapshot["range"] != "all-recorded")) || (!lifetime && snapshot.contains("range")))
		{ if (error_out) *error_out = "The runner returned incompatible usage accounting scope."; snapshot = {}; return false; }
		const std::int64_t as_of = snapshot["asOfMs"].get<std::int64_t>();
		const std::int64_t start = lifetime ? 0 : std::max<std::int64_t>(0, as_of / 86400000 * 86400000 - 89LL * 86400000);
		std::unordered_set<std::string> identities;
		for (const nlohmann::json& row : snapshot["facts"])
		{
			if (interrupted()) { if (error_out) *error_out = "Usage accounting loading was cancelled or timed out."; snapshot = {}; return false; }
			const std::optional<uam::usage::AccountingRecord> fact = uam::usage::DecodeAccountingRecord(row);
			if (!fact || ((fact->record.timestamp_ms < start || fact->record.timestamp_ms >= as_of) && !uam::usage::DecodeAntigravityAccountingRecord(fact->record)) || !identities.insert(fact->identity).second)
			{ if (error_out) *error_out = "The runner returned invalid accounting identities."; snapshot = {}; return false; }
		}
		return true;
	}

	bool RunnerClient::ListNativeHistorySessions(const std::string& provider, const std::string& workspace, nlohmann::json& listing, bool* unsupported_out, std::string* error_out, std::stop_token stop_token)
	{
		listing = nullptr;
		if (unsupported_out) *unsupported_out = false;
		if (!Connect(error_out, stop_token)) return false;
		if (std::ranges::find(m_providerHistorySessions, provider) == m_providerHistorySessions.end() || !m_providerHistoryRead)
		{
			if (unsupported_out) *unsupported_out = true;
			if (error_out) error_out->clear();
			return false;
		}
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		nlohmann::json response;
		if (!Request({{"type", "provider.history.sessions"}, {"providerId", provider}, {"workspace", workspace}}, response, error_out,
		    [&]() { return stop_token.stop_requested(); }, nullptr, deadline)) return false;
		const auto result = response.find("result");
		const nlohmann::json* sessions = result != response.end() && result->is_object() && result->contains("sessions") ? &(*result)["sessions"] : nullptr;
		if (sessions == nullptr || !sessions->is_array() || sessions->size() > native_history::kMaxListedSessions ||
		    native_history::String(*result, "providerId") != provider || native_history::String(*result, "workspace") != workspace ||
		    !std::ranges::all_of(*sessions, [](const nlohmann::json& id) { return id.is_string() && native_history::SafeId(id.get_ref<const std::string&>()); }))
		{
			if (error_out) *error_out = "The runner returned an invalid native session list.";
			return false;
		}
		// An older helper reports no change times.
		if (const auto changed = result->find("changedAt"); changed != result->end() && (!changed->is_array() || changed->size() != sessions->size() ||
		    !std::ranges::all_of(*changed, [](const nlohmann::json& time) { return time.is_number_integer(); })))
		{
			if (error_out) *error_out = "The runner returned invalid native session times.";
			return false;
		}
		listing = *result;
		return true;
	}

#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	bool RunnerClient::ListGeminiChildren(const std::string& session, const std::string& workspace, nlohmann::json& listing, std::string* error_out, std::stop_token stop_token)
	{
		listing = nullptr;
		if (!Connect(error_out, stop_token)) return false;
		if (!m_providerHistoryChildren)
		{
			if (error_out) *error_out = "Update this host's UAM runner to browse Gemini subagent conversations.";
			return false;
		}
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		nlohmann::json response;
		if (!Request({{"type", "provider.history.children"}, {"providerId", provider_ids::kGeminiCli}, {"sessionId", session}, {"workspace", workspace}}, response, error_out,
		    [&]() { return stop_token.stop_requested(); }, nullptr, deadline)) return false;
		const auto result = response.find("result");
		if (result == response.end() || !result->is_object())
		{
			if (error_out) *error_out = "The runner returned an invalid child conversation list.";
			return false;
		}
		listing = *result;
		return true;
	}
#endif

	bool RunnerClient::ReadNativeHistory(const std::string& provider, const std::string& session, const std::string& workspace,
	    nlohmann::json& output, std::string* error_out, std::stop_token stop_token, const std::string& agent_id)
	{
		output = nullptr;
		if (!Connect(error_out, stop_token)) return false;
		if (!m_providerHistoryRead)
		{
			if (error_out) *error_out = "Update this host's UAM runner to refresh native provider history.";
			return false;
		}
		std::string token, fingerprint;
		native_history::Snapshot snapshot;
		snapshot.provider = provider; snapshot.session_id = session; snapshot.agent_id = agent_id;
		std::size_t total = 0;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		const auto interrupted = [&]() { return stop_token.stop_requested() || std::chrono::steady_clock::now() >= deadline; };
		const auto finish = [&](bool ok)
		{
			if (!token.empty() && m_connected && !stop_token.stop_requested())
			{
				nlohmann::json released;
				std::string cleanup_error;
				const auto cleanup_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
				(void)Request({{"type", "provider.history.release"}, {"providerId", provider}, {"sessionId", session}, {"agentId", agent_id},
				    {"workspace", workspace}, {"snapshotId", token}}, released, &cleanup_error,
				    [cleanup_deadline, stop_token]() { return stop_token.stop_requested() || std::chrono::steady_clock::now() >= cleanup_deadline; });
			}
			if (!ok) output = nullptr;
			return ok;
		};
		for (;;)
		{
			if (interrupted()) { if (error_out) *error_out = "Native history refresh was cancelled or timed out."; return finish(false); }
			nlohmann::json response;
			if (!Request({{"type", "provider.history.read"}, {"providerId", provider}, {"sessionId", session}, {"agentId", agent_id}, {"workspace", workspace},
			    {"snapshotId", token}, {"fingerprint", fingerprint}, {"offset", snapshot.text.size()}}, response, error_out, interrupted, nullptr, deadline)) return finish(false);
			const auto result = response.find("result");
			if (result == response.end() || !result->is_object()) { if (error_out) *error_out = "The runner returned an invalid native history snapshot."; return finish(false); }
			const auto& value = *result;
			const std::string received_token = native_history::String(value, "snapshotId");
			const std::string received_fingerprint = native_history::String(value, "fingerprint");
			const auto count = value.find("totalBytes"), offset = value.find("offset");
			if (token.empty() && native_history::SafeId(received_token)) token = received_token;
			if (count == value.end() || offset == value.end() || !count->is_number_integer() || !offset->is_number_integer() || *offset < 0 ||
			    *count <= 0 || *count > native_history::kMaxSnapshotBytes || *offset != snapshot.text.size() ||
			    !native_history::SafeId(received_token) || received_token != token || received_fingerprint.size() != 16 ||
			    native_history::String(value, "providerId") != provider || native_history::String(value, "sessionId") != session || native_history::String(value, "agentId") != agent_id)
			{ if (error_out) *error_out = "The runner returned mismatched native history ownership or size."; return finish(false); }
			if (snapshot.text.empty())
			{
				total = count->get<std::size_t>(); fingerprint = received_fingerprint;
				snapshot.workspace = native_history::String(value, "workspace");
				snapshot.workspace_yaml = native_history::String(value, "workspaceYaml");
				if (snapshot.workspace.empty() || snapshot.workspace_yaml.size() > 16 * 1024 || total + snapshot.workspace_yaml.size() > native_history::kMaxSnapshotBytes)
				{ if (error_out) *error_out = "Invalid native history workspace metadata."; return finish(false); }
			}
			else if (count->get<std::size_t>() != total || fingerprint != received_fingerprint || snapshot.workspace != native_history::String(value, "workspace"))
			{ if (error_out) *error_out = "The native history snapshot changed while loading."; return finish(false); }
			std::string chunk;
			if (!base64::Decode(native_history::String(value, "data"), chunk) || chunk.empty() || chunk.size() > native_history::kChunkBytes || chunk.size() > total - snapshot.text.size())
			{ if (error_out) *error_out = "The runner returned an invalid native history chunk."; return finish(false); }
			snapshot.text += chunk;
			if (snapshot.text.size() == total) break;
		}
		if (native_history::Fingerprint(snapshot) != fingerprint)
		{ if (error_out) *error_out = "The native history snapshot fingerprint did not match."; return finish(false); }
		output = {{"providerId", provider}, {"sessionId", session}, {"agentId", agent_id}, {"workspace", std::move(snapshot.workspace)},
		    {"text", std::move(snapshot.text)}, {"workspaceYaml", std::move(snapshot.workspace_yaml)}};
		return finish(true);
	}

	bool RunnerClient::ReadTextFile(const std::filesystem::path& remote_path, std::string& text,
	    std::string* error_out, std::stop_token stop_token, bool allow_linked_ancestors)
	{
		text.clear();
		if (!m_connected && !Connect(error_out, stop_token)) return false;
		if (!m_contextRead)
		{
			if (error_out != nullptr) *error_out = "Update this host's UAM runner to read remote context files.";
			return false;
		}
		nlohmann::json response;
		if (!Request({{"type", "context.read"}, {"path", uam::paths::Utf8PathString(remote_path)}, {"allowLinkedAncestors", allow_linked_ancestors}},
		    response, error_out, [stop_token]() { return stop_token.stop_requested(); })) return false;
		if (!response.contains("result") || !response["result"].is_object() || !response["result"].contains("text") || !response["result"]["text"].is_string() || response["result"]["text"].get_ref<const std::string&>().size() > 256 * 1024)
		{
			if (error_out != nullptr) *error_out = "The remote runner returned invalid context text.";
			return false;
		}
		text = response["result"]["text"].get<std::string>();
		return true;
	}

	bool RunnerClient::ListDirectories(const std::filesystem::path& remote_path,
	                                   DirectoryListing& result,
	                                   std::string* error_out, std::stop_token stop_token)
	{
		if (!Connect(error_out, stop_token)) return false;
		if (!m_directoryBrowsing)
		{
			if (error_out != nullptr)
				*error_out = "This remote helper cannot browse folders; reinstall it from this UAM build.";
			return false;
		}
		nlohmann::json response;
		if (!Request({{"type", "directory.list"}, {"path", uam::paths::Utf8PathString(remote_path)}},
		             response, error_out, [stop_token] { return stop_token.stop_requested(); })) return false;
		if (!response.contains("result") || !response["result"].is_object() ||
		    !response["result"].contains("directories") ||
		    !response["result"]["directories"].is_array() ||
		    response["result"]["directories"].size() > 200)
		{
			if (error_out != nullptr) *error_out = "The remote runner returned an invalid directory listing.";
			return false;
		}

		DirectoryListing parsed;
		const nlohmann::json& value = response["result"];
		if (!value.contains("directory") || !value["directory"].is_string() ||
		    (value.contains("parentDirectory") && !value["parentDirectory"].is_string()) ||
		    (value.contains("truncated") && !value["truncated"].is_boolean()))
		{
			if (error_out != nullptr) *error_out = "The remote runner returned invalid directory metadata.";
			return false;
		}
		parsed.directory = value["directory"].get<std::string>();
		parsed.parent_directory = value.value("parentDirectory", "");
		parsed.truncated = value.value("truncated", false);
		for (const nlohmann::json& entry : value["directories"])
		{
			if (!entry.is_object() || !entry.contains("name") || !entry["name"].is_string() ||
			    !entry.contains("path") || !entry["path"].is_string())
			{
				if (error_out != nullptr) *error_out = "The remote runner returned an invalid directory entry.";
				return false;
			}
			const std::string name = entry.value("name", "");
			const std::string path = entry.value("path", "");
			if (name.empty() || path.empty())
			{
				if (error_out != nullptr) *error_out = "The remote runner returned an empty directory entry.";
				return false;
			}
			parsed.directories.emplace_back(name, path);
		}
		if (parsed.directory.empty())
		{
			if (error_out != nullptr) *error_out = "The remote runner returned an invalid directory path.";
			return false;
		}
		result = std::move(parsed);
		return true;
	}

	bool RunnerClient::InspectPath(const std::string& absolute_path, bool allow_missing_leaf,
	    PathInspection& result, std::string* error_out, std::stop_token stop_token)
	try
	{
		result = {};
		if (!Connect(error_out, stop_token)) return false;
		if (!m_safePathInspection)
		{
			if (error_out != nullptr) *error_out = "Update this SSH helper before creating remote worktrees; safe path inspection is unavailable.";
			return false;
		}
		nlohmann::json response;
		if (!Request({{"type", "path.inspect"}, {"path", absolute_path}, {"allowMissingLeaf", allow_missing_leaf}},
		    response, error_out, [stop_token] { return stop_token.stop_requested(); })) return false;
		const nlohmann::json& proof = response.at("result");
		if (!proof.is_object() || !proof.contains("path") || !proof["path"].is_string() ||
		    !proof.contains("exists") || !proof["exists"].is_boolean() ||
		    !proof.contains("directory") || !proof["directory"].is_boolean() ||
		    !proof.contains("regularFile") || !proof["regularFile"].is_boolean())
			throw nlohmann::json::type_error::create(302, "Invalid path inspection fields.", &proof);
		PathInspection parsed{proof["path"].get<std::string>(), proof["exists"].get<bool>(),
		    proof["directory"].get<bool>(), proof["regularFile"].get<bool>()};
		if (parsed.path.empty() || parsed.path.size() > 4096 ||
		    std::ranges::any_of(parsed.path, [](unsigned char c) { return c < 32 || c == 127; }) ||
		    (!execution_hosts::IsAbsoluteRemotePath("windows", parsed.path) && !execution_hosts::IsAbsoluteRemotePath("linux", parsed.path)) ||
		    (parsed.exists ? parsed.directory == parsed.regular_file : parsed.directory || parsed.regular_file || !allow_missing_leaf))
			throw nlohmann::json::type_error::create(302, "Invalid path inspection proof.", &proof);
		result = std::move(parsed);
		return true;
	}
	catch (const nlohmann::json::exception&)
	{
		if (error_out != nullptr) *error_out = "The SSH helper returned invalid safe path inspection data.";
		return false;
	}

	bool RunnerClient::CloseProcessInput(const std::string& session_id, std::string* error_out)
	{
		nlohmann::json request = {{"type", "process.closeInput"}, {"sessionId", session_id}};
		if (!AddProcessControlToken(request, session_id, error_out)) return false;
		nlohmann::json response;
		bool closed = Request(request, response, error_out);
		if (!closed && m_expectedProtocolVersion >= 3 && !m_connected && Connect(error_out))
			closed = Request(std::move(request), response, error_out);
		return closed;
	}

	bool RunnerClient::PollProcess(const std::string& session_id, ProcessPollResult& result,
	                               std::string* error_out,
	                               const std::function<bool()>& interrupt,
	                               bool* interrupted_out,
	                               const ProcessPollResult* resume_after, bool* missing_out)
	{
		if (missing_out != nullptr) *missing_out = false;
		nlohmann::json request = {{"type", "process.poll"}, {"sessionId", session_id},
		                          {"acknowledgedOutput", m_processOutputAcknowledgement}};
		if (!AddProcessControlToken(request, session_id, error_out)) return false;
		if (m_processOutputAcknowledgement && resume_after != nullptr)
		{
			request["stdoutCursor"] = resume_after->stdout_cursor;
			request["stderrCursor"] = resume_after->stderr_cursor;
		}
		nlohmann::json response;
		if (!Request(std::move(request), response,
		             error_out, interrupt, interrupted_out))
		{
			if (missing_out != nullptr && m_expectedProtocolVersion >= 3 && m_connected &&
			    response.contains("error") && response["error"].is_object())
			{
				const nlohmann::json::const_iterator code = response["error"].find("code");
				*missing_out = code != response["error"].end() && code->is_string() && *code == "session_not_found";
			}
			return false;
		}
		ProcessPollResult parsed;
		const nlohmann::json& value = response["result"];
		parsed.running = value.value("running", false);
		parsed.exit_code = value.contains("exitCode") && value["exitCode"].is_number_integer()
		    ? value["exitCode"].get<int>()
		    : -1;
		if (!uam::base64::Decode(value.value("stdoutBase64", ""), parsed.standard_output) ||
		    !uam::base64::Decode(value.value("stderrBase64", ""), parsed.standard_error))
		{
			if (error_out != nullptr) *error_out = "The remote runner returned invalid process output.";
			return false;
		}
		parsed.stdout_cursor = value.value("stdoutCursor", static_cast<std::uintmax_t>(0));
		parsed.stderr_cursor = value.value("stderrCursor", static_cast<std::uintmax_t>(0));
		if (m_processOutputAcknowledgement &&
		    (parsed.stdout_cursor < parsed.standard_output.size() ||
		     parsed.stderr_cursor < parsed.standard_error.size()))
		{
			if (error_out != nullptr)
				*error_out = "The remote runner returned process cursors before the delivered output.";
			return false;
		}
		parsed.input_sequence = value.value("inputSequence", static_cast<std::uint64_t>(0));
		m_processInputSequences[session_id] = std::max(
		    m_processInputSequences[session_id], parsed.input_sequence);
		parsed.acknowledgement_required = m_processOutputAcknowledgement &&
		    (!parsed.standard_output.empty() || !parsed.standard_error.empty());
		result = std::move(parsed);
		return true;
	}

	bool RunnerClient::AcknowledgeProcessOutput(const std::string& session_id,
	                                            const ProcessPollResult& result,
	                                            std::string* error_out,
	                                            const std::function<bool()>& interrupt)
	{
		if (!result.acknowledgement_required) return true;
		nlohmann::json request = {{"type", "process.ack"}, {"sessionId", session_id},
		                          {"stdoutCursor", result.stdout_cursor},
		                          {"stderrCursor", result.stderr_cursor}};
		if (!AddProcessControlToken(request, session_id, error_out)) return false;
		nlohmann::json response;
		bool acknowledged = Request(request, response, error_out, interrupt);
		if (!acknowledged && !m_connected && Connect(error_out, {}, interrupt))
			acknowledged = Request(std::move(request), response, error_out, interrupt);
		return acknowledged;
	}

	bool RunnerClient::StopProcess(const std::string& session_id, std::string* error_out, bool graceful, std::string* outcome_out)
	{
		if (!Connect(error_out)) return false;
		if (outcome_out != nullptr) *outcome_out = "unknown";
		nlohmann::json request = {{"type", "process.stop"}, {"sessionId", session_id}, {"graceful", graceful}};
		if (!AddProcessControlToken(request, session_id, error_out)) return false;
		nlohmann::json response;
		bool stopped = Request(request, response, error_out);
		if (!stopped && !m_connected && Connect(error_out))
			stopped = Request(std::move(request), response, error_out);
		if (stopped && outcome_out != nullptr)
		{
			const nlohmann::json result = response.value("result", nlohmann::json::object());
			const std::string outcome = result.is_object() && result.contains("stopOutcome") && result["stopOutcome"].is_string() ? result["stopOutcome"].get<std::string>() : "unknown";
			if (outcome == "graceful" || outcome == "forced" || outcome == "failed") *outcome_out = outcome;
		}
		return stopped;
	}

	bool RunnerClient::RemoveProcess(const std::string& session_id, std::string* error_out)
	{
		if (!Connect(error_out)) return false;
		nlohmann::json request = {{"type", "process.remove"}, {"sessionId", session_id}};
		if (!AddProcessControlToken(request, session_id, error_out)) return false;
		nlohmann::json response;
		bool removed = Request(request, response, error_out);
		if (!removed && !m_connected && Connect(error_out))
		{
			removed = Request(std::move(request), response, error_out);
			const std::string* code = removed || !m_connected ? nullptr : ErrorCode(response);
			if (code != nullptr && *code == "session_not_found") removed = true;
		}
		if (removed)
		{
			m_processControlTokens.erase(session_id);
			m_processInputSequences.erase(session_id);
		}
		return removed;
	}

	void RunnerClient::Disconnect()
	{
		if (!m_connected) return;
		m_processService.StopStdioProcess(m_bridge, true);
		m_received.clear();
		m_connected = false;
		m_directoryBrowsing = false;
		m_safePathInspection = false;
		m_contextRead = false;
		m_providerHistoryRead = false;
		m_providerHistorySessions.clear();
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		m_providerHistoryChildren = false;
#endif
		m_workspaceFileRead = false;
		m_workspaceAttachmentRead = false;
		m_openCodeNativeControl = false;
		m_openCodeTerminalObservation = false;
		m_usageAccounting = false; m_usageAccountingStream = false;
		m_hostLoadVersion = 0;
		m_projectMemory = false;
		m_isolatedTextWorkers = false;
		m_secretDrop = false;
		m_runnerStartup = false;
		m_runnerStartupObservation = false;
		m_leasedChannelTake = false;
		m_heldToolNotice = false;
		m_providerNativeContext = false;
		m_centralProviderConfiguration = false;
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		m_geminiThinkingConfiguration = false;
#endif
		m_hostInstructionsOnlyConfiguration = false;
		m_providerConfigurationLocation = false;
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		m_claudeTerminalFastConfiguration = false;
#endif
	}
}
