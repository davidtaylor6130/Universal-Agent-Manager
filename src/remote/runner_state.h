#pragma once

#include "common/platform/platform_state_fields.h"
#include "common/provider/provider_setup_input.h"
#include "remote/native_history_snapshot.h"

#include <nlohmann/json_fwd.hpp>

#include <memory>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uam::usage { class Collector; }

namespace uam::remote
{
	/// An upload with no write for this long is dropped with its temporary file. A connected client sends its next
	/// chunk within a request deadline, so only an upload whose client is gone (a dropped connection it could not
	/// reach again to abort, or a desktop that ended) stays quiet this long.
	inline constexpr std::int64_t kIdleUploadExpiryMs = 10 * 60 * 1000;

	inline constexpr std::uintmax_t kMaxSpoolBytesPerStream = 1024ull * 1024ull * 1024ull;

	class RunnerState
	{
	  public:
		/// The spool folder is created inside `spool_root`: by default beside the executable on Windows and in the system temporary folder elsewhere.
		explicit RunnerState(std::uintmax_t max_spool_bytes_per_stream = kMaxSpoolBytesPerStream, std::shared_ptr<uam::usage::Collector> usage_history = {},
		                     std::filesystem::path spool_root = {});
		~RunnerState();
		RunnerState(const RunnerState&) = delete;
		RunnerState& operator=(const RunnerState&) = delete;

		nlohmann::json HandleProcessRequest(const nlohmann::json& request);
		nlohmann::json HandleStartupRequest(const nlohmann::json& request, std::string_view runner_version);
		bool HasManagedProcesses();
		/// <summary>Processes this helper started that have not exited yet, for every desktop connected to it. Retiring processes count until they exit.</summary>
		std::uint32_t LiveProcessCount();
		/// <summary>Removes spools whose owning helper is provably gone, beside this one and in the system temporary folder older helpers used. Call with the service endpoint lock held; failures are tolerated.</summary>
		void RemoveOrphanedSpools();
		/// <summary>Call after a response frame was written: a written exit report stops the exit counting as owed.</summary>
		void ConfirmResponseDelivered(const nlohmann::json& request, const nlohmann::json& response);

		// Kept public only so the translation unit's drain helpers stay small; it is
		// never exposed by the protocol.
		struct Process
		{
			struct InputDelivery
			{
				std::uint64_t digest = 0;
				std::size_t size = 0;
				std::uint64_t sequence = 0;
			};
			uam::platform::StdioProcessPlatformFields fields;
			std::filesystem::path stdout_spool;
			std::filesystem::path stderr_spool;
			std::filesystem::path working_directory;
			std::vector<std::string> arguments;
			std::vector<std::pair<std::string, std::string>> environment;
			std::string control_token;
			std::string provider_protocol_instructions;
			uam::codex::SetupInputState provider_setup_input;
			std::uintmax_t stdout_offset = 0;
			std::uintmax_t stderr_offset = 0;
			std::uintmax_t stdout_base_cursor = 0;
			std::uintmax_t stderr_base_cursor = 0;
			std::uintmax_t max_spool_bytes = kMaxSpoolBytesPerStream;
			std::uint64_t input_sequence = 0;
			std::uint64_t input_digest = 0;
			std::size_t input_size = 0;
			std::unordered_map<std::string, InputDelivery> input_deliveries;
			std::deque<std::string> input_delivery_order;
			bool transient_lease = false;
			std::int64_t lease_duration_ms = 0;
			std::atomic<std::int64_t> lease_deadline_ms{0};
			std::mutex mutex;
			std::jthread drainer;
			std::atomic<bool> retirement_cleanup_active{false};
			/// Set by the drainer before it terminates an expired lease under the process mutex.
			std::atomic<bool> lease_terminating{false};
			std::atomic<bool> ready{false};
			std::atomic<bool> exited{false};
			/// Set once a response carrying this process's exit was written; until then a reconnect can still need it.
			std::atomic<bool> exit_reported{false};
			std::atomic<int> exit_code{-1};
			std::string spool_error;
		};
		struct ChannelBuffer
		{
			std::string bytes;
			std::uintmax_t base_cursor = 0;
			std::uint64_t write_sequence = 0;
			std::uint64_t write_digest = 0;
			std::size_t write_size = 0;
		};
		struct Channel
		{
			std::int64_t expires_at_ms = 0;
			ChannelBuffer remote_to_desktop;
			ChannelBuffer desktop_to_remote;
			/// Which desktop tool server serves this channel and when it was last heard, so the provider-side
			/// shim can answer a call itself instead of waiting on a desktop that is gone.
			std::string desktop_epoch;
			std::int64_t desktop_seen_ms = 0;
			/// Set by the shim after it failed its waiting calls: the desktop must reopen with a new epoch.
			bool desktop_fenced = false;
			bool desktop_output_mid_line = false;
		};
		struct Upload
		{
			enum class State
			{
				Starting,
				Active,
				Finishing,
				Finished
			};

			std::mutex mutex;
			std::filesystem::path target;
			std::filesystem::path temporary;
			std::uintmax_t expected_size = 0;
			std::uintmax_t received_size = 0;
			std::uint64_t digest = 0;
			std::string expected_digest;
			State state = State::Starting;
			/// Lease-clock time of the begin or the last write, for kIdleUploadExpiryMs.
			std::int64_t last_activity_ms = 0;
		};

	  private:
		friend struct RunnerStateRetirementTestAccess;
		void SweepExpiredTransientProcesses();
		void SweepIdleUploads(std::int64_t now);
		/// <summary>Creates the private spool folder with its owner lock, again if something removed it. Call with m_stateMutex held.</summary>
		bool EnsureSpoolDirectory();
		std::mutex m_stateMutex;
		std::shared_ptr<uam::usage::Collector> m_usageHistory;
		std::mutex m_memoryMutex;
		struct TextWorker
		{
			std::filesystem::path directory;
			std::string provider_id;
			std::int64_t expires_at_ms = 0;
		};
		std::unordered_map<std::string, TextWorker> m_textWorkers;
		std::filesystem::path m_spoolDirectory;
		/// Held for this state's life (POSIX descriptor or Windows HANDLE, -1 when absent); it is how another helper proves this spool is live.
		std::intptr_t m_spoolLock = -1;
		std::uintmax_t m_maxSpoolBytesPerStream;
		std::unordered_map<std::string, std::shared_ptr<Process>> m_processes;
		std::unordered_map<std::string, std::shared_ptr<Process>> m_retiringProcesses;
		std::unordered_map<std::string, Channel> m_channels;
		std::unordered_map<std::string, std::shared_ptr<Upload>> m_uploads;
		std::unordered_map<std::string, std::shared_ptr<native_history::Snapshot>> m_nativeHistorySnapshots;
	};
}
