#pragma once

#include "common/models/app_models.h"
#include "common/platform/async_byte_writer.h"

#include <chrono>
#include <filesystem>
#include <ctime>
#include <optional>
#include <cstddef>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace uam
{
	struct CliTerminalState;

	namespace platform
	{
		inline constexpr std::size_t kCapturedCommandMaxOutputBytes = 4 * 1024 * 1024;
		inline constexpr std::size_t kCapturedCommandReadBudgetBytes = 64 * 1024;
		inline constexpr std::string_view kCapturedCommandOutputLimitError = "Command output exceeded the 4 MiB safety limit.";

		inline bool AppendCapturedCommandOutput(ProcessExecutionResult& result, const char* bytes, std::size_t len)
		{
			const std::size_t remaining = result.output.size() < kCapturedCommandMaxOutputBytes ? kCapturedCommandMaxOutputBytes - result.output.size() : 0;
			const std::size_t accepted = len < remaining ? len : remaining;
			result.output.append(bytes, accepted);
			if (accepted != len)
			{
				result.output_truncated = true;
			}
			return !result.output_truncated;
		}

		/// Keeps the end of standard error, where the reason for a failure is.
		inline void AppendDiagnosticTail(ProcessExecutionResult& result, const char* bytes, std::size_t len)
		{
			constexpr std::size_t kMaxDiagnosticTail = 4096;
			result.diagnostic_tail.append(bytes, len);
			if (result.diagnostic_tail.size() > kMaxDiagnosticTail) result.diagnostic_tail.erase(0, result.diagnostic_tail.size() - kMaxDiagnosticTail);
		}

		enum class StandardInputReadStatus { Data, Pending, EndOfStream, Error };
		struct StandardInputReadResult
		{
			StandardInputReadStatus status = StandardInputReadStatus::Error;
			std::size_t size = 0;
		};

		struct StdioProcessPlatformFields;

		class DataRootLock
		{
		  public:
			virtual ~DataRootLock() = default;
			// Legacy implementations cannot establish current transition ownership.
			virtual bool Current() const { return false; }
		};
	} // namespace platform
} // namespace uam

enum class PlatformPathBrowseTarget
{
	Directory,
	File,
};

/// <summary>
/// Platform terminal runtime abstraction boundary.
/// </summary>
class IPlatformTerminalRuntime
{
  public:
	virtual ~IPlatformTerminalRuntime() = default;
	virtual bool IsAvailable() const = 0;
	virtual bool StartCliTerminalProcess(uam::CliTerminalState& terminal, const std::filesystem::path& working_directory, const std::vector<std::string>& argv, std::string* error_out = nullptr, const std::vector<std::pair<std::string, std::string>>& environment_overrides = {}) const = 0;
	virtual void CloseCliTerminalHandles(uam::CliTerminalState& terminal) const = 0;
	virtual bool WriteToCliTerminal(uam::CliTerminalState& terminal, const char* bytes, std::size_t len) const = 0;
	virtual void StopCliTerminalProcess(uam::CliTerminalState& terminal, bool fast_exit) const = 0;
	/// <summary>Asks the terminal's process to end without waiting or closing handles, so the poll still drains its final
	/// output and observes the exit. Never types into the provider: its composer may hold the user's unsent draft.</summary>
	virtual void RequestCliTerminalProcessExit(uam::CliTerminalState&) const {}
	virtual void ResizeCliTerminal(uam::CliTerminalState& terminal) const = 0;
	// Returns: >0 bytes read, 0 process exited, -2 no data available, -1 read failure.
	virtual std::ptrdiff_t ReadCliTerminalOutput(uam::CliTerminalState& terminal, char* buffer, std::size_t buffer_size) const = 0;
	virtual bool HasReadableTerminalOutputHandle(const uam::CliTerminalState& terminal) const = 0;
	/// <summary>Blocks for at most timeout_ms until the terminal has output to read. Platforms that need no wait return false.</summary>
	virtual bool WaitForCliTerminalOutput(const uam::CliTerminalState&, int) const { return false; }
	virtual bool PollCliTerminalProcessExited(uam::CliTerminalState& terminal) const = 0;
	virtual bool SupportsAsyncNativeGeminiHistoryRefresh() const = 0;
};

/// <summary>
/// Platform process spawning/service abstraction boundary.
/// </summary>
class IPlatformProcessService
{
  public:
	virtual ~IPlatformProcessService() = default;
	virtual bool SupportsDetachedProcesses() const = 0;
	/// <summary>The folders StartStdioProcess searches for a bare program name, in order, as UTF-8 paths. Empty means the
	/// platform searches only this process's PATH.</summary>
	virtual std::vector<std::string> ExecutableSearchDirectories() const { return {}; }
	virtual bool PopulateLocalTime(std::time_t timestamp, std::tm* tm_out) const = 0;
	virtual std::string BuildShellCommandWithWorkingDirectory(const std::filesystem::path& working_directory, const std::string& command) const = 0;
	virtual bool CaptureCommandOutput(const std::string& command, std::string* output_out, int* raw_status_out, std::string* error_out = nullptr) const = 0;
	virtual int NormalizeCapturedCommandExitCode(int raw_status) const = 0;
	virtual ProcessExecutionResult ExecuteCommand(const std::string& command, int timeout_ms = -1, std::stop_token stop_token = {}) const = 0;
	/// <summary>ExecuteCommand for output that is parsed: `output` is standard output alone, and the end of standard error is in
	/// `diagnostic_tail`, so a warning never becomes part of the parsed text.</summary>
	virtual ProcessExecutionResult ExecuteCommandForParsing(const std::string& command, int timeout_ms = -1, std::stop_token stop_token = {}) const
	{
		return ExecuteCommand(command, timeout_ms, stop_token);
	}
	/// Nonblocking redirected-stdin read for the process's sole input consumer. Never owns/closes stdin.
	/// Unsupported services return Error; there is no hidden reader thread or console read.
	virtual uam::platform::StandardInputReadResult ReadStandardInput(char*, std::size_t) const
	{
		return {};
	}
	/// Opt-in finite worker input: the sole consumer may read bounded preloaded regular-file stdin.
	/// Pipes retain ReadStandardInput's nonblocking behavior; never owns/closes stdin or reads a console.
	/// Callers also enforce their aggregate byte/deadline limits across reads.
	virtual uam::platform::StandardInputReadResult ReadFiniteStandardInput(char* buffer,
	    std::size_t capacity, std::size_t maximum_input_bytes) const
	{
		(void)maximum_input_bytes;
		return ReadStandardInput(buffer, capacity);
	}
	virtual bool StartStdioProcess(uam::platform::StdioProcessPlatformFields& process, const std::filesystem::path& working_directory, const std::vector<std::string>& argv, std::string* error_out = nullptr, const std::vector<std::pair<std::string, std::string>>& environment_overrides = {}) const = 0;
	// Starts with immutable, preloaded stdin and merged stdout/stderr. This avoids
	// blocking the caller while a child delays or refuses to consume stdin.
	virtual bool StartStdioProcessWithInput(uam::platform::StdioProcessPlatformFields& process, const std::filesystem::path& working_directory, const std::vector<std::string>& argv, std::string_view standard_input, std::string* error_out = nullptr, const std::vector<std::pair<std::string, std::string>>& environment_overrides = {}) const = 0;
	virtual void CloseStdioProcessHandles(uam::platform::StdioProcessPlatformFields& process) const = 0;
	virtual bool WriteToStdioProcess(uam::platform::StdioProcessPlatformFields& process, const char* bytes, std::size_t len, std::string* error_out = nullptr) const = 0;
	/// Opt-in exact sink-write observation. True means accepted by the legacy write, not completed or provider-processed.
	/// A null receipt is a supported unobserved legacy write; never retry merely because no receipt was produced.
	/// The opaque receipt binds the actual writer only; callers retain and validate process/row ownership separately.
	virtual bool WriteToStdioProcessObserved(uam::platform::StdioProcessPlatformFields& process,
	    const char* bytes, std::size_t len,
	    std::shared_ptr<const uam::platform::AsyncByteWriter::EnqueueReceipt>& receipt_out,
	    std::string* error_out = nullptr) const
	{
		receipt_out.reset();
		return WriteToStdioProcess(process, bytes, len, error_out);
	}
	virtual void CloseStdioProcessInput(uam::platform::StdioProcessPlatformFields& process) const = 0;
	// Stops and reaps the process tree while leaving output handles open for a final drain.
	virtual void TerminateStdioProcess(uam::platform::StdioProcessPlatformFields& process, bool fast_exit) const = 0;
	virtual void StopStdioProcess(uam::platform::StdioProcessPlatformFields& process, bool fast_exit) const = 0;
	/// <summary>
	/// Stops the process and waits, up to the budget, until every process of its tree has exited before closing its
	/// handles, so none still holds its working folder or files (#1213). Use it only off the UI poll thread. Windows
	/// ends a job's processes asynchronously; elsewhere StopStdioProcess already reaps the child.
	/// </summary>
	virtual void StopStdioProcessTree(uam::platform::StdioProcessPlatformFields& process, std::chrono::milliseconds budget) const
	{
		(void)budget;
		StopStdioProcess(process, true);
	}
	virtual std::ptrdiff_t ReadStdioProcessStdout(uam::platform::StdioProcessPlatformFields& process, char* buffer, std::size_t buffer_size, std::string* error_out = nullptr) const = 0;
	virtual std::ptrdiff_t ReadStdioProcessStderr(uam::platform::StdioProcessPlatformFields& process, char* buffer, std::size_t buffer_size, std::string* error_out = nullptr) const = 0;
	virtual bool PollStdioProcessExited(uam::platform::StdioProcessPlatformFields& process, int* exit_code_out = nullptr) const = 0;
	virtual std::filesystem::path ResolveCurrentExecutablePath() const = 0;
	virtual std::unique_ptr<uam::platform::DataRootLock> TryAcquireDataRootLock(const std::filesystem::path& data_root, std::string* error_out = nullptr) const = 0;
	virtual uintmax_t NativeGeminiSessionMaxFileBytes() const = 0;
	virtual std::size_t NativeGeminiSessionMaxMessages() const = 0;
	virtual std::string GenerateUuid() const = 0;
	virtual bool LaunchShellAt(const std::filesystem::path& working_directory, std::string* error_out = nullptr) const = 0;
	/// <summary>Open a real terminal with typed argv; never interpolate credentials or remote paths into a controller shell.</summary>
	/// <remarks>Windows hosts the terminal in the PowerShell chosen by <paramref name="powershell_preference"/> (see powershell_selection.h).</remarks>
	virtual bool LaunchTerminalCommand(const std::vector<std::string>&, std::string* error_out = nullptr, std::string_view /*powershell_preference*/ = "auto") const
	{
		if (error_out != nullptr) *error_out = "Opening a command terminal is unavailable on this platform.";
		return false;
	}
	/// Holds (or releases) an OS power assertion so idle system sleep and App Nap
	/// style timer throttling cannot pause active agent turns or goal loops when
	/// the display sleeps. Safe to call repeatedly with the same value.
	virtual void SetKeepSystemAwake(bool keep_awake) const = 0;
	virtual bool EmbeddedBrowserUsesMockKeychain() const = 0;
};

/// <summary>
/// Platform-native file dialog abstraction boundary.
/// </summary>
class IPlatformFileDialogService
{
  public:
	virtual ~IPlatformFileDialogService() = default;
	virtual bool SupportsNativeDialogs() const = 0;
	virtual bool BrowsePath(PlatformPathBrowseTarget target, const std::filesystem::path& initial_path, std::string* selected_path_out, std::string* error_out = nullptr) const = 0;
	virtual bool OpenFolderInFileManager(const std::filesystem::path& folder_path, std::string* error_out = nullptr, const std::filesystem::path& application_path = {}) const = 0;
	virtual bool OpenFolderInEditorPreset(const std::filesystem::path& folder_path, const std::string& editor_preset_id, std::string* error_out = nullptr) const = 0;
	virtual bool RevealPathInFileManager(const std::filesystem::path& file_path, std::string* error_out = nullptr) const = 0;
	/// <summary>Selects an existing item in its folder and never opens anything: unlike RevealPathInFileManager, a
	/// missing item is refused rather than answered by opening its parent folder, which could be an app bundle.
	/// Platforms without a select-only reveal refuse.</summary>
	virtual bool SelectPathInFileManager(const std::filesystem::path& path, std::string* error_out = nullptr) const
	{
		(void)path;
		if (error_out != nullptr) *error_out = "Showing an item in the file manager is unavailable on this platform.";
		return false;
	}
	virtual bool OpenFileInTextEditor(const std::filesystem::path& file_path, std::string* error_out = nullptr) const = 0;
	/// <summary>Opens one existing file with the OS default application (a browser for .html).</summary>
	virtual bool OpenFileWithDefaultApplication(const std::filesystem::path& file_path, std::string* error_out = nullptr) const
	{
		(void)file_path;
		if (error_out != nullptr) *error_out = "Opening files is unavailable on this platform.";
		return false;
	}
};

/// <summary>
/// Platform path/default-location abstraction boundary.
/// </summary>
class IPlatformPathService
{
  public:
	virtual ~IPlatformPathService() = default;
	virtual std::filesystem::path DefaultDataRootPath() const = 0;
	virtual std::optional<std::filesystem::path> ResolveUserHomePath() const = 0;
	virtual std::filesystem::path ExpandLeadingTildePath(const std::string& raw_path) const = 0;
	virtual bool CanProbeDirectoryWithoutPrompt(const std::filesystem::path& path) const = 0;
	virtual bool EnsureHiddenDirectory(const std::filesystem::path& path, std::error_code* error_out = nullptr) const = 0;
};

enum class DictationEventType
{
	Interim,
	Final,
	Error,
	End,
};

struct DictationEvent
{
	DictationEventType type = DictationEventType::End;
	std::string text;
	std::string dictation_id{};
};

struct DictationOptions
{
	std::string mode = "system";
	std::string server_url;
	std::string server_model;
	std::string server_api_key;
	std::string locale;
	std::string dictation_id;
};

/// <summary>
/// Platform speech-to-text boundary. Implementations queue events from their
/// native callback threads; the application drains them on the CEF UI thread.
/// </summary>
class IPlatformDictationService
{
  public:
	virtual ~IPlatformDictationService() = default;
	virtual bool Start(const DictationOptions& options, std::string* error_out = nullptr) = 0;
	/// Stops the matching recording; an empty ID forces application shutdown cleanup.
	virtual void Stop(std::string_view dictation_id = {}) = 0;
	virtual bool IsRunning() const = 0;
	virtual std::vector<DictationEvent> PollEvents() = 0;
};

/// <summary>
/// Aggregated platform services used by core/orchestration code.
/// </summary>
struct PlatformServices
{
	IPlatformTerminalRuntime& terminal_runtime;
	IPlatformProcessService& process_service;
	IPlatformFileDialogService& file_dialog_service;
	IPlatformPathService& path_service;
	IPlatformDictationService& dictation_service;
};

/// <summary>
/// Creates and owns platform service implementations.
/// </summary>
class PlatformServicesFactory
{
  public:
	static PlatformServices& Instance();
};
