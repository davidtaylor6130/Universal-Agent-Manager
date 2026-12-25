#pragma once

#include "common/platform/host_load.h"
#include "common/platform/platform_state_fields.h"
#include "remote/runner_protocol.h"
#include "common/memory/memory_library_store.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <stop_token>
#include <unordered_map>
#include <utility>
#include <vector>

class IPlatformProcessService;
struct ProcessExecutionResult;
struct ExecutionHost;

namespace uam::remote
{
	struct ProcessPollResult
	{
		bool running = false;
		int exit_code = -1;
		std::string standard_output;
		std::string standard_error;
		std::uintmax_t stdout_cursor = 0;
		std::uintmax_t stderr_cursor = 0;
		bool acknowledgement_required = false;
		std::uint64_t input_sequence = 0;
	};

	struct DirectoryListing
	{
		std::string directory;
		std::string parent_directory;
		std::vector<std::pair<std::string, std::string>> directories;
		bool truncated = false;
	};

	struct PathInspection
	{
		std::string path;
		bool exists = false;
		bool directory = false;
		bool regular_file = false;
	};

	std::vector<std::string> SshBridgeArgv(const std::string& ssh_alias,
	                                       const std::string& platform,
	                                       const std::string& version,
	                                       const std::string& runner_directory = {},
	                                       int protocol_version = kRunnerProtocolVersion);

	/// Cached health may be stale; the connection handshake still validates the installed helper.
	bool CanAttemptRunnerConnection(const ExecutionHost& host);

	bool ValidateRemoteWorkspaceDirectory(IPlatformProcessService& service, const ExecutionHost& host,
	    const std::filesystem::path& directory, std::string* error_out = nullptr);

	/// Quit must not wait on a remote host: from this call no new connection starts, and every wait already
	/// under way in the process ends at one shared instant, wait_budget from now, however many are waiting.
	void BeginRunnerShutdown(std::chrono::milliseconds wait_budget = std::chrono::seconds(2));
	/// True from BeginRunnerShutdown on: waiting for a host to come back is then pointless.
	bool RunnerShutdownStarted();
	void ResetRunnerShutdownForTesting();

	/// Work queued before its host's latest connection failure fails with that error at once, on this
	/// thread, instead of repeating the same wait for every queued request; a later successful connection
	/// clears the failure.
	class ScopedRunnerQueuedWork
	{
	  public:
		explicit ScopedRunnerQueuedWork(std::chrono::steady_clock::time_point queued_at);
		~ScopedRunnerQueuedWork();
		ScopedRunnerQueuedWork(const ScopedRunnerQueuedWork&) = delete;
		ScopedRunnerQueuedWork& operator=(const ScopedRunnerQueuedWork&) = delete;

	  private:
		std::chrono::steady_clock::time_point m_previous;
	};

	inline constexpr const char* kRunnerConnectUnavailableInBuild = "Remote execution is not included in this build.";
	inline constexpr const char* kRunnerConnectNeedsSetup = "Set up the SSH helper again in Settings to use this host.";

	/// <summary>Connect's own fixed refusals tell the user what to do; anything else is transport detail for the log.</summary>
	inline std::string RunnerConnectErrorForUser(const std::string& error, const char* fallback)
	{
		return error == kRunnerConnectUnavailableInBuild || error == kRunnerConnectNeedsSetup ? error : std::string(fallback);
	}

	class RunnerClient
	{
	  public:
		/// Ordinary saved-host clients enforce installation admission before starting a bridge.
		RunnerClient(IPlatformProcessService& process_service, const ExecutionHost& host);
		/// Explicit transport access for bootstrap/recovery and runner-side owned proxy channels.
		RunnerClient(IPlatformProcessService& process_service,
		             std::vector<std::string> bridge_argv,
		             std::string expected_version = {},
		             int expected_protocol_version = kRunnerProtocolVersion);
		RunnerClient(IPlatformProcessService& process_service, std::initializer_list<std::string> bridge_argv,
		    std::string expected_version = {}, int expected_protocol_version = kRunnerProtocolVersion)
		    : RunnerClient(process_service, std::vector<std::string>(bridge_argv), std::move(expected_version), expected_protocol_version) {}
		~RunnerClient();
		RunnerClient(const RunnerClient&) = delete;
		RunnerClient& operator=(const RunnerClient&) = delete;

		/// interrupt is polled while the handshake waits, like PollProcess interrupts.
		bool Connect(std::string* error_out = nullptr, std::stop_token stop_token = {}, const std::function<bool()>& interrupt = {});
		bool IsConnected() const { return m_connected; }
		/// Ends every wait on this client, the handshake included, once stop is requested. A thread that is stopped and then
		/// joined must set this: a join on the UI thread otherwise lasts as long as the host stays silent.
		void SetStopToken(std::stop_token stop_token) { m_stopToken = std::move(stop_token); }
		/// The handshake covers the SSH connection, the remote shell and helper start; a request covers one reply.
		void SetDeadlines(std::chrono::milliseconds handshake, std::chrono::milliseconds request, std::chrono::milliseconds cleanup = std::chrono::seconds(5))
		{
			m_handshakeDeadline = handshake;
			m_requestDeadline = request;
			m_cleanupLimit = cleanup;
		}
		/// <summary>Asks the helper where this bundle should install; a helper that cannot choose keeps the workspace folder.</summary>
		bool ProviderConfigurationLocation(const std::filesystem::path& source, const std::filesystem::path& workspace, std::filesystem::path& target, std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// <summary>Asks the helper where handoff context can live; a helper that cannot choose keeps the requested folder.</summary>
		bool ProviderContextLocation(const std::filesystem::path& requested, std::filesystem::path& directory, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool InstallProviderConfiguration(const std::filesystem::path& source, const std::filesystem::path& target, std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// The helper's tool relay understands kUamControlHeldNotice; an older one would pass it on to the provider.
		bool SupportsHeldToolNotice() const { return m_heldToolNotice; }
		bool SupportsProviderNativeContext() const { return m_providerNativeContext; }
		bool PrepareProviderContext(const std::filesystem::path& directory, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool RemoveProviderContext(const std::filesystem::path& directory, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool StartProcess(const std::string& session_id,
		                  const std::filesystem::path& working_directory,
		                  const std::vector<std::string>& argv,
		                  const std::vector<std::pair<std::string, std::string>>& environment,
		                  std::string* error_out = nullptr,
		                  bool attach_if_exists = false,
		                  std::string control_token = {},
		                  bool retry_lost_reply = true, const std::string& configuration_provider = {}, const std::filesystem::path& configuration_directory = {}, const nlohmann::json& session_mcp_servers = nlohmann::json::array(), bool* configuration_rejected_out = nullptr);
		/// A nonempty retained token requires saved intent; caller owns stop/removal after durable settlement.
		ProcessExecutionResult ExecuteCommand(const std::string& session_id,
		    const std::filesystem::path& working_directory,
		    const std::vector<std::string>& argv, int timeout_ms,
		    std::stop_token stop_token = {}, std::string_view standard_input = {},
		    std::string retained_control_token = {}, bool* start_request_attempted_out = nullptr,
		    const std::function<std::string(std::string_view, int&)>& output_failure = {});
		void SetProcessControlToken(const std::string& session_id,
		                            std::string control_token);
		bool WriteProcess(const std::string& session_id, std::string_view bytes,
		                  std::string* error_out = nullptr,
		                  std::string_view delivery_id = {},
		                  const std::function<bool()>& interrupt = {});
		bool CloseProcessInput(const std::string& session_id, std::string* error_out = nullptr);
		bool PollProcess(const std::string& session_id, ProcessPollResult& result,
		                 std::string* error_out = nullptr,
		                 const std::function<bool()>& interrupt = {},
		                 bool* interrupted_out = nullptr,
		                 const ProcessPollResult* resume_after = nullptr,
		                 bool* missing_out = nullptr);
		/// The helper keeps process output until it is acknowledged, so a repeated request neither loses nor repeats any.
		bool SupportsProcessOutputAcknowledgement() const { return m_processOutputAcknowledgement; }
		bool AcknowledgeProcessOutput(const std::string& session_id,
		                              const ProcessPollResult& result,
		                              std::string* error_out = nullptr,
		                              const std::function<bool()>& interrupt = {});
		bool StopProcess(const std::string& session_id, std::string* error_out = nullptr, bool graceful = false, std::string* outcome_out = nullptr);
		bool RemoveProcess(const std::string& session_id, std::string* error_out = nullptr);
		/// <summary>Leased handoffs require a fresh, never-reused UUID and attach_if_exists=false.</summary>
		/// <remarks>The desktop relay names its tool server with <paramref name="desktop_epoch"/>; the provider-side
		/// shim passes <paramref name="fence_desktop"/> after failing its waiting calls.</remarks>
		bool OpenChannel(const std::string& channel_id, std::string* error_out = nullptr,
		                 bool attach_if_exists = true, std::int64_t lease_ms = 0, std::stop_token stop_token = {},
		                 const std::string& desktop_epoch = {}, bool fence_desktop = false);
		/// Desktop presence from the latest channel reply: -1 when unknown (older helper) or fenced.
		std::int64_t ChannelDesktopIdleMs() const { return m_channelDesktopIdleMs; }
		bool ChannelDesktopReported() const { return m_channelDesktopReported; }
		const std::string& ChannelDesktopEpoch() const { return m_channelDesktopEpoch; }
		bool TakeChannel(const std::string& channel_id, std::string_view direction,
		                 std::string& bytes, std::string* error_out = nullptr);
		bool WriteChannel(const std::string& channel_id, std::string_view direction,
		                  std::string_view bytes, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool PollChannel(const std::string& channel_id, std::string_view direction,
		                 std::string& bytes, std::string* error_out = nullptr,
		                 std::uintmax_t* cursor_out = nullptr);
		bool AcknowledgeChannel(const std::string& channel_id, std::string_view direction,
		                        std::uintmax_t cursor, std::string* error_out = nullptr);
		bool CloseChannel(const std::string& channel_id, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool UploadFile(const std::string& upload_id,
		                const std::filesystem::path& remote_path,
		                std::string_view bytes, std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// Streams a controller file to the host in bounded chunks without holding it in memory. The file is read twice:
		/// once for the digest the helper verifies at commit, once to send. `progress` receives (sent, total) per chunk.
		bool UploadFileFromPath(const std::string& upload_id,
		                        const std::filesystem::path& remote_path,
		                        const std::filesystem::path& source,
		                        const std::function<void(std::uintmax_t, std::uintmax_t)>& progress = {},
		                        std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// Reconnects within the cleanup budget when the connection is already down, and once more if it drops during the request.
		bool RemoveFile(const std::string& request_id,
		                const std::filesystem::path& remote_path,
		                std::string* error_out = nullptr);
		/// Removes the regular files in `<workspace>/.UAM/attachments/<chat id>` except `keep`, then the folder once
		/// empty; `left` counts entries not removed. A helper from before this request refuses it and stays connected.
		bool SweepChatAttachments(const std::string& request_id, const std::filesystem::path& folder, const std::set<std::string>& keep,
		                          std::size_t& left, std::string* error_out = nullptr);
		bool CopyFile(const std::string& request_id,
		              const std::filesystem::path& source_path,
		              const std::filesystem::path& target_path, bool overwrite,
		              std::string* error_out = nullptr);
		bool ConfigureStartup(bool enabled, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool ObserveStartup(std::string& status, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool PrepareTextWorker(std::string_view id, std::string_view provider, std::filesystem::path& directory, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool RemoveTextWorker(std::string_view id, std::string* error_out = nullptr);
		/// Hands value to the helper's read-once drop; remote_path is the only thing an agent receives. Errors never contain the value.
		bool DropSecret(std::string_view value, std::string& remote_path, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool ListMemoryEntries(const std::filesystem::path& workspace, std::vector<MemoryLibraryStore::Entry>& entries, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool CreateMemoryEntry(const std::filesystem::path& workspace, const MemoryLibraryStore::Draft& draft, MemoryLibraryStore::Entry& created, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool DeleteMemoryEntry(const std::filesystem::path& workspace, std::string_view id, std::string* error_out = nullptr);
		bool ReadProjectMemory(const std::filesystem::path& workspace, int budget, std::string& text,
		                       std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool ReadWorkspaceFile(const std::string& workspace, const std::string& path, nlohmann::json& file,
		                       std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// Bounded binary workspace snapshot; chunks must retain a single path, size and content fingerprint.
		bool ReadWorkspaceAttachment(const std::string& workspace, const std::string& path, std::string& bytes,
		    std::size_t max_bytes, std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// Typed HTTP control reaches only the authenticated server belonging to this owned native process.
		bool QueryOpenCodeNative(const std::string& session_id, const nlohmann::json& operation, nlohmann::json& result,
		    std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// Read-only native TUI observation uses its own private launch-channel password, never an ACP endpoint.
		bool ObserveOpenCodeTerminal(int port, const std::string& token, const std::string& workspace,
		    const nlohmann::json& operation, nlohmann::json& result, std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// <summary>Fetches one immutable accounting snapshot; pending collection returns a pending object.</summary>
		bool ReadUsageAccountingFile(const std::filesystem::path& path, nlohmann::json& progress, std::string* error_out = nullptr, std::stop_token stop_token = {});
		bool ReadUsageAccounting(nlohmann::json& snapshot, std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// <summary>Reads the host's processor count, load, memory and this helper's live process count.</summary>
		/// <remarks>A helper without the `hostLoad` capability sets <paramref name="unsupported_out"/> and returns false
		/// without a request: its load is unknown, never idle.</remarks>
		bool ReadHostLoad(uam::platform::HostLoad& load, bool* unsupported_out = nullptr, std::string* error_out = nullptr, std::stop_token stop_token = {});
		int HostLoadVersion() const { return m_hostLoadVersion; }
		bool ReadTextFile(const std::filesystem::path& remote_path, std::string& text,
		                  std::string* error_out = nullptr, std::stop_token stop_token = {}, bool allow_linked_ancestors = false);
		/// Reads one exact immutable native transcript, releasing its bounded runner snapshot on success or cancellation.
		bool ReadNativeHistory(const std::string& provider, const std::string& session, const std::string& workspace,
		    nlohmann::json& snapshot, std::string* error_out = nullptr, std::stop_token stop_token = {}, const std::string& agent_id = {});
		/// Lists the root sessions Claude Code, Gemini or Copilot stored for one workspace on this host. `changedAt`, when
		/// the helper reports it, holds each session file's last write in epoch seconds, 0 for unknown. A helper
		/// without the call reports `unsupported_out` and no error: its histories are simply not listed.
		bool ListNativeHistorySessions(const std::string& provider, const std::string& workspace, nlohmann::json& listing, bool* unsupported_out = nullptr, std::string* error_out = nullptr, std::stop_token stop_token = {});
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		/// Lists the attested Gemini child journals stored under one exact parent session on this host.
		bool ListGeminiChildren(const std::string& session, const std::string& workspace, nlohmann::json& listing, std::string* error_out = nullptr, std::stop_token stop_token = {});
#endif
		bool ListDirectories(const std::filesystem::path& remote_path,
		                     DirectoryListing& result,
		                     std::string* error_out = nullptr, std::stop_token stop_token = {});
		/// Read-only native path snapshot without links; recheck before mutation, and allow only a missing final leaf.
		bool InspectPath(const std::string& absolute_path, bool allow_missing_leaf,
		                 PathInspection& result, std::string* error_out = nullptr,
		                 std::stop_token stop_token = {});
		void Disconnect();

	  private:
		void NoteChannelDesktop(const nlohmann::json& response);
		std::int64_t m_channelDesktopIdleMs = -1;
		bool m_channelDesktopReported = false;
		std::string m_channelDesktopEpoch;
		/// `ends_at` replaces the ordinary request deadline for work the helper may take longer over, such as reading history.
		bool Request(nlohmann::json request, nlohmann::json& response,
		             std::string* error_out,
		             const std::function<bool()>& interrupt = {},
		             bool* interrupted_out = nullptr,
		             std::optional<std::chrono::steady_clock::time_point> ends_at = std::nullopt);
		bool ReadResponse(nlohmann::json& response, std::string* error_out,
		                  const std::function<bool()>& interrupt,
		                  bool* interrupted_out, std::chrono::steady_clock::time_point deadline_at, std::chrono::milliseconds deadline);
		/// Keeps the bridge's stderr pipe from filling and retains a bounded tail for failure messages.
		void DrainBridgeDiagnostics();
		std::string WithBridgeDiagnostics(std::string error);
		bool AddProcessControlToken(nlohmann::json& request,
		                            const std::string& session_id,
		                            std::string* error_out);
		/// The connection lost to a failed request comes back first: a transfer that failed on the transport has
		/// already disconnected. Bounded by the cleanup budget rather than a user's cancel, so a cancel still cleans up.
		bool ReconnectForCleanup(std::string* error_out = nullptr);
		/// Asks the helper to drop a partial upload's temporary file, reconnecting first when needed.
		void AbortUpload(const std::string& upload_id);

		IPlatformProcessService& m_processService;
		std::vector<std::string> m_bridgeArgv;
		uam::platform::StdioProcessPlatformFields m_bridge;
		std::string m_received;
		std::string m_bridgeDiagnostics;
		/// Polled by every wait while ExecuteCommand owns the client, so its inner requests need no parameter each.
		std::function<bool()> m_commandInterrupt;
		std::stop_token m_stopToken;
		std::chrono::milliseconds m_handshakeDeadline = std::chrono::seconds(45);
		std::chrono::milliseconds m_requestDeadline = std::chrono::seconds(15);
		std::chrono::milliseconds m_cleanupLimit = std::chrono::seconds(5);
		std::chrono::steady_clock::time_point m_handshakeEndsAt;
		bool m_bridgeClosed = false;
		bool m_everConnected = false;
		std::string m_expectedVersion;
		int m_expectedProtocolVersion = kRunnerProtocolVersion;
		std::uint64_t m_nextRequestId = 1;
		bool m_connected = false;
		bool m_connectionAllowed = true;
		bool m_directoryBrowsing = false;
		std::uintmax_t m_maxUploadBytes = kLegacyMaxUploadBytes;
		bool m_safePathInspection = false;
		bool m_contextRead = false;
		bool m_providerHistoryRead = false;
		std::vector<std::string> m_providerHistorySessions;
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		bool m_providerHistoryChildren = false;
#endif
		bool m_workspaceFileRead = false;
		bool m_workspaceAttachmentRead = false;
		bool m_openCodeNativeControl = false;
		bool m_openCodeTerminalObservation = false;
		bool m_usageAccounting = false;
		bool m_usageAccountingStream = false;
		int m_hostLoadVersion = 0;
		bool m_projectMemory = false;
		bool m_isolatedTextWorkers = false;
		bool m_secretDrop = false;
		bool m_runnerStartup = false;
		bool m_runnerStartupObservation = false;
		bool m_leasedChannelTake = false;
		bool m_heldToolNotice = false;
		bool m_providerNativeContext = false;
		bool m_centralProviderConfiguration = false;
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		bool m_geminiThinkingConfiguration = false;
#endif
		bool m_hostInstructionsOnlyConfiguration = false;
		bool m_providerConfigurationLocation = false;
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		bool m_claudeTerminalFastConfiguration = false;
#endif
		bool m_processOutputAcknowledgement = false;
		std::unordered_map<std::string, std::string> m_processControlTokens;
		std::unordered_map<std::string, std::uint64_t> m_processInputSequences;
		std::unordered_map<std::string, std::uintmax_t> m_channelCursors;
		std::unordered_map<std::string, std::uint64_t> m_channelWriteSequences;
	};
}
