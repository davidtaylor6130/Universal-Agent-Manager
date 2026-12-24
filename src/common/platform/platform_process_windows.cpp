#include "common/platform/cef_sandbox_folder_access.h"
#include "common/platform/data_root_lock.h"
#include "platform_services_windows_impl_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <vector>
#include "common/platform/powershell_selection.h"
#include "remote/remote_workspace_terminal.h"

using namespace uam::platform_windows_impl;

namespace uam::platform_windows_impl
{

	namespace
	{
		class ScopedThreadAttributeList
		{
		  public:
			~ScopedThreadAttributeList()
			{
				if (m_attributes != nullptr)
				{
					DeleteProcThreadAttributeList(m_attributes);
					HeapFree(GetProcessHeap(), 0, m_attributes);
				}
			}

			bool Initialize(const std::vector<HANDLE>& inherited_handles, std::string* error_out)
			{
				SIZE_T bytes = 0;
				(void)InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
				if (bytes == 0)
				{
					if (error_out != nullptr)
					{
						*error_out = "Failed to size the stdio process attribute list: " + FormatWindowsError(GetLastError()) + ".";
					}
					return false;
				}

				m_attributes = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, bytes));
				if (m_attributes == nullptr)
				{
					if (error_out != nullptr)
					{
						*error_out = "Failed to allocate the stdio process attribute list.";
					}
					return false;
				}
				if (!InitializeProcThreadAttributeList(m_attributes, 1, 0, &bytes))
				{
					if (error_out != nullptr)
					{
						*error_out = "Failed to initialize the stdio process attribute list: " + FormatWindowsError(GetLastError()) + ".";
					}
					HeapFree(GetProcessHeap(), 0, m_attributes);
					m_attributes = nullptr;
					return false;
				}
				// Windows retains this buffer until the attribute list is destroyed.
				m_inherited_handles = inherited_handles;
				if (!UpdateProcThreadAttribute(m_attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, m_inherited_handles.data(), m_inherited_handles.size() * sizeof(HANDLE), nullptr, nullptr))
				{
					if (error_out != nullptr)
					{
						*error_out = "Failed to restrict inherited stdio handles: " + FormatWindowsError(GetLastError()) + ".";
					}
					return false;
				}
				return true;
			}

			LPPROC_THREAD_ATTRIBUTE_LIST Get() const
			{
				return m_attributes;
			}

			ScopedThreadAttributeList() = default;
			ScopedThreadAttributeList(const ScopedThreadAttributeList&) = delete;
			ScopedThreadAttributeList& operator=(const ScopedThreadAttributeList&) = delete;

		  private:
			LPPROC_THREAD_ATTRIBUTE_LIST m_attributes = nullptr;
			std::vector<HANDLE> m_inherited_handles;
		};

		HANDLE CreatePreloadedStdinFile(std::string_view input, std::string* error_out)
		{
			std::wstring temp_directory(static_cast<std::size_t>(MAX_PATH) + 1, L'\0');
			for (;;)
			{
				const DWORD length = GetTempPathW(static_cast<DWORD>(temp_directory.size()), temp_directory.data());
				if (length == 0)
				{
					if (error_out != nullptr)
					{
						*error_out = "Failed to locate the temporary directory: " + FormatWindowsError(GetLastError()) + ".";
					}
					return INVALID_HANDLE_VALUE;
				}
				if (length < temp_directory.size())
				{
					temp_directory.resize(static_cast<std::size_t>(length));
					break;
				}
				temp_directory.resize(static_cast<std::size_t>(length) + 1);
			}

			SECURITY_ATTRIBUTES security{};
			security.nLength = sizeof(security);
			security.bInheritHandle = TRUE;

			static std::atomic<unsigned long long> serial{0};
			HANDLE input_file = INVALID_HANDLE_VALUE;
			std::wstring input_path;
			for (int attempt = 0; attempt < 16; ++attempt)
			{
				input_path = temp_directory + L"uam-provider-worker-stdin-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(serial.fetch_add(1, std::memory_order_relaxed)) + L".tmp";
				input_file = CreateFileW(input_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_DELETE, &security, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
				if (input_file != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS)
				{
					break;
				}
			}

			if (input_file == INVALID_HANDLE_VALUE)
			{
				if (error_out != nullptr)
				{
					*error_out = "Failed to create private provider worker input: " + FormatWindowsError(GetLastError()) + ".";
				}
				return INVALID_HANDLE_VALUE;
			}

			// Windows has no unnamed regular-file handle suitable for redirected stdin.
			// Mark this private file for deletion before writing the prompt; the inherited
			// handle remains readable while its directory entry cannot be reopened.
			if (!DeleteFileW(input_path.c_str()))
			{
				const DWORD delete_error = GetLastError();
				CloseInvalidHandleIfOpen(input_file);
				DeleteFileW(input_path.c_str());
				if (error_out != nullptr)
				{
					*error_out = "Failed to secure provider worker input: " + FormatWindowsError(delete_error) + ".";
				}
				return INVALID_HANDLE_VALUE;
			}

			std::size_t offset = 0;
			while (offset < input.size())
			{
				const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(input.size() - offset, static_cast<std::size_t>(MAXDWORD)));
				DWORD written = 0;
				if (!WriteFile(input_file, input.data() + offset, chunk, &written, nullptr) || written == 0)
				{
					const DWORD write_error = GetLastError();
					CloseInvalidHandleIfOpen(input_file);
					if (error_out != nullptr)
					{
						*error_out = "Failed to prepare provider worker input: " + FormatWindowsError(write_error) + ".";
					}
					return INVALID_HANDLE_VALUE;
				}
				offset += static_cast<std::size_t>(written);
			}

			LARGE_INTEGER beginning{};
			if (!SetFilePointerEx(input_file, beginning, nullptr, FILE_BEGIN))
			{
				const DWORD seek_error = GetLastError();
				CloseInvalidHandleIfOpen(input_file);
				if (error_out != nullptr)
				{
					*error_out = "Failed to rewind provider worker input: " + FormatWindowsError(seek_error) + ".";
				}
				return INVALID_HANDLE_VALUE;
			}

			return input_file;
		}
	} // namespace

class WindowsProcessService final : public IPlatformProcessService
{
  public:
	std::vector<std::string> ExecutableSearchDirectories() const override
	{
		// The refreshed Win32 PATH that BuildWindowsLaunchCommand resolves against, not the CRT's ANSI copy.
		RefreshProcessPathFromRegistry();
		std::vector<std::string> directories;
		const std::string path = GetWindowsEnvironmentVariableUtf8(L"PATH");
		for (std::size_t start = 0; start <= path.size();)
		{
			const std::size_t end = path.find(';', start);
			std::string entry = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
			if (!entry.empty()) directories.push_back(std::move(entry));
			if (end == std::string::npos) break;
			start = end + 1;
		}
		return directories;
	}

	bool EmbeddedBrowserUsesMockKeychain() const override
	{
		return false;
	}

	uam::platform::StandardInputReadResult ReadStandardInput(char* buffer, std::size_t capacity) const override
	{
		using uam::platform::StandardInputReadStatus;
		const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
		if (buffer == nullptr || capacity == 0 || input == nullptr || input == INVALID_HANDLE_VALUE ||
		    GetFileType(input) != FILE_TYPE_PIPE) return {}; // Console/other handles unsupported.
		DWORD available = 0;
		if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr))
		{
			const DWORD error = GetLastError();
			if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_NO_DATA)
				return {StandardInputReadStatus::EndOfStream, 0};
			return {};
		}
		if (available == 0) return {StandardInputReadStatus::Pending, 0};
		const DWORD wanted = static_cast<DWORD>(std::min<std::size_t>(capacity, available));
		DWORD count = 0;
		if (!ReadFile(input, buffer, wanted, &count, nullptr))
		{
			const DWORD error = GetLastError();
			if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_NO_DATA)
				return {StandardInputReadStatus::EndOfStream, 0};
			return {};
		}
		return {count == 0 ? StandardInputReadStatus::EndOfStream : StandardInputReadStatus::Data,
		        static_cast<std::size_t>(count)};
	}

	uam::platform::StandardInputReadResult ReadFiniteStandardInput(char* buffer,
	    std::size_t capacity, std::size_t maximum_input_bytes) const override
	{
		using uam::platform::StandardInputReadStatus;
		const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
		if (buffer == nullptr || capacity == 0 || input == nullptr || input == INVALID_HANDLE_VALUE) return {};
		const DWORD type = GetFileType(input);
		if (type == FILE_TYPE_PIPE) return ReadStandardInput(buffer, capacity);
		if (type != FILE_TYPE_DISK) return {}; // Never block on console/character/unknown handles.
		BY_HANDLE_FILE_INFORMATION info{};
		LARGE_INTEGER size{};
		if (!GetFileInformationByHandle(input, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
		    !GetFileSizeEx(input, &size) || size.QuadPart < 0 ||
		    static_cast<unsigned long long>(size.QuadPart) > maximum_input_bytes) return {};
		// StartStdioProcessWithInput supplies a private synchronous regular file.
		// Bound every read; neither this operation nor its pipe fallback takes ownership.
		const DWORD wanted = static_cast<DWORD>(std::min<std::size_t>(capacity, MAXDWORD));
		DWORD count = 0;
		if (!ReadFile(input, buffer, wanted, &count, nullptr))
			return GetLastError() == ERROR_HANDLE_EOF ?
			    uam::platform::StandardInputReadResult{StandardInputReadStatus::EndOfStream, 0} :
			    uam::platform::StandardInputReadResult{};
		return {count == 0 ? StandardInputReadStatus::EndOfStream : StandardInputReadStatus::Data,
		        static_cast<std::size_t>(count)};
	}

	bool SupportsDetachedProcesses() const override
	{
		return true;
	}

	bool PopulateLocalTime(const std::time_t timestamp, std::tm* tm_out) const override
	{
		if (tm_out == nullptr)
		{
			return false;
		}

		return localtime_s(tm_out, &timestamp) == 0;
	}

	std::string BuildShellCommandWithWorkingDirectory(const std::filesystem::path& working_directory, const std::string& command) const override
	{
		return "cd /d " + uam::shell::EscapeArg(uam::paths::Utf8PathString(working_directory)) + " && " + command;
	}

	bool CaptureCommandOutput(const std::string& command, std::string* output_out, int* raw_status_out, std::string* error_out = nullptr) const override
	{
		const ProcessExecutionResult result = ExecuteCommand(command);

		if (output_out != nullptr)
		{
			*output_out = result.output;
		}

		if (raw_status_out != nullptr)
		{
			*raw_status_out = result.exit_code;
		}

		if (error_out != nullptr)
		{
			*error_out = result.error;
		}

		return !result.timed_out && !result.canceled && result.error.empty();
	}

	int NormalizeCapturedCommandExitCode(int raw_status) const override
	{
		if (raw_status == STILL_ACTIVE)
		{
			return -1;
		}
		return raw_status;
	}

	ProcessExecutionResult ExecuteCommand(const std::string& command, int timeout_ms = -1, std::stop_token stop_token = {}) const override
	{
		return ExecuteCapturedCommand(command, timeout_ms, stop_token, false);
	}

	ProcessExecutionResult ExecuteCommandForParsing(const std::string& command, int timeout_ms = -1, std::stop_token stop_token = {}) const override
	{
		return ExecuteCapturedCommand(command, timeout_ms, stop_token, true);
	}

  private:
	/// Reads what standard error holds now, at most one read budget, so a flood cannot hold up the output pipe.
	static void DrainDiagnosticPipe(HANDLE pipe, ProcessExecutionResult& result)
	{
		if (pipe == INVALID_HANDLE_VALUE) return;
		std::array<char, 4096> buffer{};
		for (std::size_t drained = 0; drained < uam::platform::kCapturedCommandReadBudgetBytes;)
		{
			DWORD available = 0;
			DWORD bytes_read = 0;
			if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) return;
			if (!ReadFile(pipe, buffer.data(), std::min(available, static_cast<DWORD>(buffer.size())), &bytes_read, nullptr) || bytes_read == 0) return;
			uam::platform::AppendDiagnosticTail(result, buffer.data(), static_cast<std::size_t>(bytes_read));
			drained += bytes_read;
		}
	}

	ProcessExecutionResult ExecuteCapturedCommand(const std::string& command, int timeout_ms, std::stop_token stop_token, const bool separate_error) const
	{
		ProcessExecutionResult result;
		RefreshProcessPathFromRegistry();
		std::vector<wchar_t> environment_block;
		if (!BuildEnvironmentBlock({}, environment_block, &result.error, true))
		{
			return result;
		}
		SECURITY_ATTRIBUTES sa{};
		sa.nLength = sizeof(sa);
		sa.bInheritHandle = TRUE;

		HANDLE stdout_read = INVALID_HANDLE_VALUE;
		HANDLE stdout_write = INVALID_HANDLE_VALUE;
		HANDLE stderr_read = INVALID_HANDLE_VALUE;
		HANDLE stderr_write = INVALID_HANDLE_VALUE;

		if (!CreatePipe(&stdout_read, &stdout_write, &sa, 0) || (separate_error && !CreatePipe(&stderr_read, &stderr_write, &sa, 0)))
		{
			CloseInvalidHandleIfOpen(stdout_read);
			CloseInvalidHandleIfOpen(stdout_write);
			result.error = "Failed to create command output pipe.";
			return result;
		}

		SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
		if (separate_error) SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);
		const std::wstring command_w = WideFromUtf8("cmd.exe /D /V:OFF /S /C \"" + command + "\"");

		if (command_w.empty())
		{
			CloseInvalidHandleIfOpen(stdout_read);
			CloseInvalidHandleIfOpen(stderr_read);
			CloseInvalidHandleIfOpen(stdout_write);
			CloseInvalidHandleIfOpen(stderr_write);
			result.error = "Failed to encode command line.";
			return result;
		}

		std::vector<wchar_t> command_line(command_w.begin(), command_w.end());
		command_line.push_back(L'\0');

		ScopedThreadAttributeList attribute_list;
		if (!attribute_list.Initialize(separate_error ? std::vector<HANDLE>{stdout_write, stderr_write} : std::vector<HANDLE>{stdout_write}, &result.error))
		{
			CloseInvalidHandleIfOpen(stdout_read);
			CloseInvalidHandleIfOpen(stderr_read);
			CloseInvalidHandleIfOpen(stdout_write);
			CloseInvalidHandleIfOpen(stderr_write);
			return result;
		}

		STARTUPINFOEXW startup_info{};
		startup_info.StartupInfo.cb = sizeof(startup_info);
		startup_info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		startup_info.StartupInfo.hStdInput = INVALID_HANDLE_VALUE;
		startup_info.StartupInfo.hStdOutput = stdout_write;
		startup_info.StartupInfo.hStdError = separate_error ? stderr_write : stdout_write;
		startup_info.lpAttributeList = attribute_list.Get();

		PROCESS_INFORMATION process_info{};
		const DWORD creation_flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | ChildProcessPriorityCreationFlags();
		const BOOL created = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE, creation_flags, environment_block.data(), nullptr, &startup_info.StartupInfo, &process_info);
		CloseInvalidHandleIfOpen(stdout_write);
		CloseInvalidHandleIfOpen(stderr_write);

		if (!created)
		{
			const DWORD launch_error = GetLastError();
			CloseInvalidHandleIfOpen(stdout_read);
			CloseInvalidHandleIfOpen(stderr_read);
			result.error = "Failed to launch command (Win32 error " + std::to_string(launch_error) + ").";
			return result;
		}

		HANDLE job_object = nullptr;
		std::string job_error;
		if (!CreateKillOnCloseJobForProcess(process_info.hProcess, &job_object, &job_error))
		{
			TerminateProcessAndWaitBriefly(process_info.hProcess, 1);
			CloseInvalidHandleIfOpen(stdout_read);
			CloseInvalidHandleIfOpen(stderr_read);
			CloseInvalidHandleIfOpen(process_info.hProcess);
			CloseInvalidHandleIfOpen(process_info.hThread);
			result.error = uam::strings::NonEmptyOrFallback(job_error, "Failed to protect command process tree.");
			return result;
		}
		if (ResumeThread(process_info.hThread) == static_cast<DWORD>(-1))
		{
			const DWORD resume_error = GetLastError();
			TerminateProcessTreeAndWaitBriefly(job_object, process_info.hProcess, 1);
			CloseInvalidHandleIfOpen(stdout_read);
			CloseInvalidHandleIfOpen(stderr_read);
			CloseHandle(job_object);
			CloseInvalidHandleIfOpen(process_info.hProcess);
			CloseInvalidHandleIfOpen(process_info.hThread);
			result.error = "Failed to resume command: " + FormatWindowsError(resume_error) + ".";
			return result;
		}

		std::array<char, 4096> buffer{};
		const auto deadline = (timeout_ms >= 0) ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)) : std::chrono::steady_clock::time_point::max();
		bool process_finished = false;
		bool pipe_closed = false;

		while (!process_finished || !pipe_closed)
		{
			DWORD available = 0;
			std::size_t bytes_drained = 0;

			if (!pipe_closed && PeekNamedPipe(stdout_read, nullptr, 0, nullptr, &available, nullptr))
			{
				while (available > 0 && bytes_drained < uam::platform::kCapturedCommandReadBudgetBytes)
				{
					DWORD bytes_read = 0;
					const std::size_t budget_remaining = uam::platform::kCapturedCommandReadBudgetBytes - bytes_drained;
					const DWORD to_read = static_cast<DWORD>(std::min<std::size_t>(std::min<std::size_t>(buffer.size(), available), budget_remaining));

					if (!ReadFile(stdout_read, buffer.data(), to_read, &bytes_read, nullptr))
					{
						pipe_closed = true;
						break;
					}

					if (bytes_read == 0)
					{
						pipe_closed = true;
						break;
					}

					if (!uam::platform::AppendCapturedCommandOutput(result, buffer.data(), static_cast<std::size_t>(bytes_read)))
					{
						result.error = std::string(uam::platform::kCapturedCommandOutputLimitError);
						TerminateProcessTreeAndWaitBriefly(job_object, process_info.hProcess, 1);
						process_finished = true;
						pipe_closed = true;
						break;
					}
					bytes_drained += bytes_read;
					available -= bytes_read;
				}
			}
			else if (!pipe_closed)
			{
				pipe_closed = true;
			}

			DrainDiagnosticPipe(stderr_read, result);

			const DWORD wait_result = WaitForSingleObject(process_info.hProcess, 0);

			if (wait_result == WAIT_OBJECT_0)
			{
				process_finished = true;
			}

			if (!process_finished && stop_token.stop_requested())
			{
				result.canceled = true;
				result.error = "Command canceled.";
				TerminateProcessTreeAndWaitBriefly(job_object, process_info.hProcess, 1);
				process_finished = true;
			}

			if (!process_finished && timeout_ms >= 0 && std::chrono::steady_clock::now() >= deadline)
			{
				result.timed_out = true;
				result.error = "Command timed out.";
				TerminateProcessTreeAndWaitBriefly(job_object, process_info.hProcess, 1);
				process_finished = true;
			}

			if (process_finished && available == 0)
			{
				// The process may have written and exited after the initial peek. Check again
				// after observing its exit so that its final output is drained before closing.
				DWORD remaining = 0;
				if (!PeekNamedPipe(stdout_read, nullptr, 0, nullptr, &remaining, nullptr) || remaining == 0)
				{
					pipe_closed = true;
				}
			}

			if (process_finished && pipe_closed)
			{
				break;
			}

			if (bytes_drained == 0)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
		}

		DrainDiagnosticPipe(stderr_read, result);
		DWORD exit_code = 1;
		GetExitCodeProcess(process_info.hProcess, &exit_code);
		CloseInvalidHandleIfOpen(stdout_read);
		CloseInvalidHandleIfOpen(stderr_read);
		CloseHandle(job_object);
		CloseInvalidHandleIfOpen(process_info.hProcess);
		CloseInvalidHandleIfOpen(process_info.hThread);

		if (!result.timed_out && !result.canceled && !result.output_truncated)
		{
			result.exit_code = static_cast<int>(exit_code);
			result.ok = result.error.empty() && result.exit_code == 0;
		}

		return result;
	}

  public:
	bool StartStdioProcess(uam::platform::StdioProcessPlatformFields& process, const std::filesystem::path& working_directory, const std::vector<std::string>& argv, std::string* error_out = nullptr, const std::vector<std::pair<std::string, std::string>>& environment_overrides = {}) const override
	{
		return StartStdioProcessInternal(process, working_directory, argv, nullptr, false, environment_overrides, error_out);
	}

	bool StartStdioProcessWithInput(uam::platform::StdioProcessPlatformFields& process, const std::filesystem::path& working_directory, const std::vector<std::string>& argv, std::string_view standard_input, std::string* error_out = nullptr, const std::vector<std::pair<std::string, std::string>>& environment_overrides = {}) const override
	{
		return StartStdioProcessInternal(process, working_directory, argv, &standard_input, true, environment_overrides, error_out);
	}

  private:
	bool StartStdioProcessInternal(uam::platform::StdioProcessPlatformFields& process, const std::filesystem::path& working_directory, const std::vector<std::string>& argv, const std::string_view* preloaded_input, bool merge_output, const std::vector<std::pair<std::string, std::string>>& environment_overrides, std::string* error_out) const
	{
		if (argv.empty() || uam::strings::IsBlank(argv.front()))
		{
			if (error_out != nullptr)
			{
				*error_out = "Stdio process command is empty.";
			}
			return false;
		}

		SECURITY_ATTRIBUTES sa{};
		sa.nLength = sizeof(sa);
		sa.bInheritHandle = TRUE;

		HANDLE stdin_read = INVALID_HANDLE_VALUE;
		HANDLE stdin_write = INVALID_HANDLE_VALUE;
		HANDLE stdout_read = INVALID_HANDLE_VALUE;
		HANDLE stdout_write = INVALID_HANDLE_VALUE;
		HANDLE stderr_read = INVALID_HANDLE_VALUE;
		HANDLE stderr_write = INVALID_HANDLE_VALUE;

		if (preloaded_input != nullptr)
		{
			stdin_read = CreatePreloadedStdinFile(*preloaded_input, error_out);
			if (stdin_read == INVALID_HANDLE_VALUE)
			{
				return false;
			}
		}
		else if (!CreatePipe(&stdin_read, &stdin_write, &sa, 0))
		{
			if (error_out != nullptr)
			{
				*error_out = "Failed to create stdio process input pipe.";
			}
			return false;
		}

		// The default anonymous pipe holds about 4 KiB, so a child writing a large burst blocks once per 4 KiB until the
		// parent's next poll; bounded stop and exit drains then expire before its final output. Match the 64 KiB macOS/Linux pipe.
		constexpr DWORD kOutputPipeBytes = 64 * 1024;
		if (!CreatePipe(&stdout_read, &stdout_write, &sa, kOutputPipeBytes) ||
		    (!merge_output && !CreatePipe(&stderr_read, &stderr_write, &sa, kOutputPipeBytes)))
		{
			if (error_out != nullptr)
			{
				*error_out = "Failed to create stdio process output pipes.";
			}
			CloseStdioPipeHandles(stdin_read, stdin_write, stdout_read, stdout_write, stderr_read, stderr_write);
			return false;
		}

		if (stdin_write != INVALID_HANDLE_VALUE)
		{
			SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);
		}
		SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
		if (stderr_read != INVALID_HANDLE_VALUE)
		{
			SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);
		}

		const WindowsLaunchCommand launch = BuildWindowsLaunchCommand(argv);
		const std::wstring command_w = WideFromUtf8(launch.command_line);
		if (command_w.empty() || !WindowsLaunchFitsCmdLimit(launch, error_out))
		{
			if (error_out != nullptr && command_w.empty())
			{
				*error_out = "Failed to encode stdio command line.";
			}
			CloseStdioPipeHandles(stdin_read, stdin_write, stdout_read, stdout_write, stderr_read, stderr_write);
			return false;
		}

		std::vector<wchar_t> command_line(command_w.begin(), command_w.end());
		command_line.push_back(L'\0');
		const std::wstring working_directory_w = working_directory.empty() ? std::wstring() : working_directory.wstring();
		// CEF's bootstrap.exe moves UAM's own helper processes into the app folder before UAM's code runs, so name
		// the chosen directory for the helper's entry point to restore (see cef_sandbox_folder_access.h).
		std::vector<std::pair<std::string, std::string>> launch_environment = environment_overrides;
		uam::platform::AddLaunchWorkingDirectory(launch_environment, argv.front(), working_directory, ResolveCurrentExecutablePath());
		std::vector<wchar_t> environment_block;
		if (!BuildEnvironmentBlock(launch_environment, environment_block, error_out, true))
		{
			CloseStdioPipeHandles(stdin_read, stdin_write, stdout_read, stdout_write, stderr_read, stderr_write);
			return false;
		}

		std::vector<HANDLE> inherited_handles = {stdin_read, stdout_write};
		if (!merge_output)
		{
			inherited_handles.push_back(stderr_write);
		}
		ScopedThreadAttributeList attribute_list;
		if (!attribute_list.Initialize(inherited_handles, error_out))
		{
			CloseStdioPipeHandles(stdin_read, stdin_write, stdout_read, stdout_write, stderr_read, stderr_write);
			return false;
		}

		STARTUPINFOEXW startup_info{};
		startup_info.StartupInfo.cb = sizeof(startup_info);
		startup_info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		startup_info.StartupInfo.hStdInput = stdin_read;
		startup_info.StartupInfo.hStdOutput = stdout_write;
		startup_info.StartupInfo.hStdError = merge_output ? stdout_write : stderr_write;
		startup_info.lpAttributeList = attribute_list.Get();

		PROCESS_INFORMATION process_info{};
		const DWORD creation_flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | ChildProcessPriorityCreationFlags();
		const wchar_t* working_directory_arg = working_directory.empty() ? nullptr : working_directory_w.c_str();
		const BOOL created = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE, creation_flags, environment_block.empty() ? nullptr : environment_block.data(), working_directory_arg, &startup_info.StartupInfo, &process_info);

		CloseStdioChildPipeEnds(stdin_read, stdout_write, stderr_write);

		if (!created)
		{
			const DWORD launch_error = GetLastError();
			if (error_out != nullptr)
			{
				*error_out = "Failed to start stdio process. " + FormatWindowsError(launch_error) + ". Command: " + launch.diagnostic_command_line + "." + WindowsLaunchDiagnosticSuffix(launch);
			}
			CloseStdioParentPipeEnds(stdin_write, stdout_read, stderr_read);
			return false;
		}

		HANDLE job = nullptr;
		std::string job_error;
		if (!CreateKillOnCloseJobForProcess(process_info.hProcess, &job, &job_error))
		{
			if (error_out != nullptr)
			{
				*error_out = uam::strings::NonEmptyOrFallback(job_error, "Failed to protect stdio process tree.");
			}
			TerminateProcessAndWaitBriefly(process_info.hProcess, 1);
			CloseInvalidHandleIfOpen(process_info.hThread);
			CloseInvalidHandleIfOpen(process_info.hProcess);
			CloseStdioParentPipeEnds(stdin_write, stdout_read, stderr_read);
			return false;
		}

		const DWORD resumed = ResumeThread(process_info.hThread);
		if (resumed == static_cast<DWORD>(-1))
		{
			const DWORD resume_error = GetLastError();
			TerminateProcessTreeAndWaitBriefly(job, process_info.hProcess, 1);
			CloseHandle(job);
			CloseInvalidHandleIfOpen(process_info.hThread);
			CloseInvalidHandleIfOpen(process_info.hProcess);
			CloseStdioParentPipeEnds(stdin_write, stdout_read, stderr_read);
			if (error_out != nullptr)
			{
				*error_out = "Failed to resume stdio process: " + FormatWindowsError(resume_error) + ".";
			}
			return false;
		}

		process.stdin_write = stdin_write;
		process.stdout_read = stdout_read;
		process.stderr_read = stderr_read;
		process.process_info = process_info;
		process.job_object = job;

		return true;
	}

  public:
	void CloseStdioProcessHandles(uam::platform::StdioProcessPlatformFields& process) const override
	{
		process.stdin_writer.reset();
		CloseInvalidHandleIfOpen(process.stdin_write);
		CloseInvalidHandleIfOpen(process.stdout_read);
		CloseInvalidHandleIfOpen(process.stderr_read);
		if (process.job_object != nullptr)
		{
			CloseHandle(process.job_object);
			process.job_object = nullptr;
		}
		CloseInvalidHandleIfOpen(process.process_info.hThread);
		CloseInvalidHandleIfOpen(process.process_info.hProcess);
		process.process_info.dwProcessId = 0;
		process.process_info.dwThreadId = 0;
	}

	bool WriteToStdioProcess(uam::platform::StdioProcessPlatformFields& process, const char* bytes, std::size_t len, std::string* error_out = nullptr) const override
	{
		if (bytes == nullptr || len == 0)
		{
			return true;
		}
		if (process.stdin_write == INVALID_HANDLE_VALUE)
		{
			if (error_out != nullptr)
			{
				*error_out = "stdin pipe handle is closed.";
			}
			return false;
		}

		if (process.stdin_writer == nullptr)
		{
			process.stdin_writer = CreateAsyncHandleWriter(process.stdin_write, error_out);
		}
		return process.stdin_writer != nullptr && process.stdin_writer->Enqueue(bytes, len, error_out);
	}

	bool WriteToStdioProcessObserved(uam::platform::StdioProcessPlatformFields& process,
	    const char* bytes, std::size_t len,
	    std::shared_ptr<const uam::platform::AsyncByteWriter::EnqueueReceipt>& receipt_out,
	    std::string* error_out = nullptr) const override
	{
		receipt_out.reset();
		if (bytes == nullptr || len == 0)
		{
			if (error_out) *error_out = "An observed input write requires nonempty bytes.";
			return false;
		}
		if (process.stdin_write == INVALID_HANDLE_VALUE)
		{
			if (error_out) *error_out = "stdin pipe handle is closed.";
			return false;
		}
		if (process.stdin_writer == nullptr)
			process.stdin_writer = CreateAsyncHandleWriter(process.stdin_write, error_out);
		const std::shared_ptr<uam::platform::AsyncByteWriter> writer = process.stdin_writer;
		return writer != nullptr && writer->EnqueueObserved(bytes, len, receipt_out, error_out);
	}

	void CloseStdioProcessInput(uam::platform::StdioProcessPlatformFields& process) const override
	{
		if (process.stdin_writer != nullptr && !process.stdin_writer->Flush(uam::platform::kAsyncInputCloseDrainTimeout))
		{
			TerminateStdioProcess(process, true);
		}
		process.stdin_writer.reset();
		CloseInvalidHandleIfOpen(process.stdin_write);
	}

	void TerminateStdioProcess(uam::platform::StdioProcessPlatformFields& process, bool fast_exit) const override
	{
		if (process.process_info.hProcess == INVALID_HANDLE_VALUE)
		{
			return;
		}

		TerminateProcessTree(process.job_object, process.process_info.hProcess, 1);
		WaitForSingleObject(process.process_info.hProcess, fast_exit ? 80 : 600);
	}

	void StopStdioProcess(uam::platform::StdioProcessPlatformFields& process, bool fast_exit) const override
	{
		TerminateStdioProcess(process, fast_exit);
		CloseStdioProcessHandles(process);
	}

	void StopStdioProcessTree(uam::platform::StdioProcessPlatformFields& process, std::chrono::milliseconds budget) const override
	{
		// A job's active-process count drops before a killed process has closed its handles, so wait on each member.
		std::vector<HANDLE> members;
		if (process.job_object != nullptr)
		{
			constexpr DWORD kMaxMembers = 64;
			std::vector<ULONG_PTR> buffer((sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) / sizeof(ULONG_PTR)) + kMaxMembers);
			auto* ids = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buffer.data());
			if (QueryInformationJobObject(process.job_object, JobObjectBasicProcessIdList, ids, static_cast<DWORD>(buffer.size() * sizeof(ULONG_PTR)), nullptr))
				for (DWORD index = 0; index < ids->NumberOfProcessIdsInList; ++index)
					if (HANDLE member = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(ids->ProcessIdList[index])); member != nullptr)
						members.push_back(member);
		}
		const auto deadline = std::chrono::steady_clock::now() + budget;
		const auto remaining_ms = [deadline]
		{
			const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
			return static_cast<DWORD>(std::max<long long>(0, left));
		};
		if (process.process_info.hProcess != INVALID_HANDLE_VALUE)
		{
			TerminateProcessTree(process.job_object, process.process_info.hProcess, 1);
			(void)WaitForSingleObject(process.process_info.hProcess, remaining_ms());
		}
		for (HANDLE member : members)
		{
			(void)WaitForSingleObject(member, remaining_ms());
			CloseHandle(member);
		}
		CloseStdioProcessHandles(process);
	}

	std::ptrdiff_t ReadStdioProcessStdout(uam::platform::StdioProcessPlatformFields& process, char* buffer, std::size_t buffer_size, std::string* error_out = nullptr) const override
	{
		return ReadPipeNonBlocking(process.stdout_read, buffer, buffer_size, error_out);
	}

	std::ptrdiff_t ReadStdioProcessStderr(uam::platform::StdioProcessPlatformFields& process, char* buffer, std::size_t buffer_size, std::string* error_out = nullptr) const override
	{
		return ReadPipeNonBlocking(process.stderr_read, buffer, buffer_size, error_out);
	}

	bool PollStdioProcessExited(uam::platform::StdioProcessPlatformFields& process, int* exit_code_out = nullptr) const override
	{
		if (process.process_info.hProcess == INVALID_HANDLE_VALUE)
		{
			if (exit_code_out != nullptr)
			{
				*exit_code_out = -1;
			}
			return true;
		}

		if (WaitForSingleObject(process.process_info.hProcess, 0) != WAIT_OBJECT_0)
		{
			return false;
		}

		if (exit_code_out != nullptr)
		{
			DWORD exit_code = 0;
			if (GetExitCodeProcess(process.process_info.hProcess, &exit_code))
			{
				*exit_code_out = static_cast<int>(exit_code);
			}
			else
			{
				*exit_code_out = -1;
			}
		}
		return true;
	}

	std::filesystem::path ResolveCurrentExecutablePath() const override
	{
		std::wstring buffer(512, L'\0');
		while (buffer.size() <= 32768)
		{
			const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
			if (length == 0)
				return {};
			if (length < buffer.size())
			{
				buffer.resize(static_cast<std::size_t>(length));
				return std::filesystem::path(buffer);
			}
			buffer.resize(buffer.size() * 2);
		}
		return {};
	}

	std::unique_ptr<uam::platform::DataRootLock> TryAcquireDataRootLock(const std::filesystem::path& data_root, std::string* error_out = nullptr) const override
	{
		return uam::platform::AnchoredDataRootLock::TryAcquire(data_root, error_out);
	}

	uintmax_t NativeGeminiSessionMaxFileBytes() const override
	{
		return 12ULL * 1024ULL * 1024ULL;
	}

	std::size_t NativeGeminiSessionMaxMessages() const override
	{
		return 12000;
	}

	std::string GenerateUuid() const override
	{
		GUID guid;
		if (CoCreateGuid(&guid) != S_OK)
		{
			return "";
		}
		char uuid[37];
		const unsigned int d4_0 = guid.Data4[0];
		const unsigned int d4_1 = guid.Data4[1];
		const unsigned int d4_2 = guid.Data4[2];
		const unsigned int d4_3 = guid.Data4[3];
		const unsigned int d4_4 = guid.Data4[4];
		const unsigned int d4_5 = guid.Data4[5];
		const unsigned int d4_6 = guid.Data4[6];
		const unsigned int d4_7 = guid.Data4[7];
		sprintf_s(uuid, sizeof(uuid), "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", guid.Data1, guid.Data2, guid.Data3, d4_0, d4_1, d4_2, d4_3, d4_4, d4_5, d4_6, d4_7);
		return std::string(uuid);
	}

	void SetKeepSystemAwake(const bool keep_awake) const override
	{
		// ES_CONTINUOUS alone clears the requirement; repeated calls are cheap.
		SetThreadExecutionState(keep_awake ? (ES_CONTINUOUS | ES_SYSTEM_REQUIRED) : ES_CONTINUOUS);
	}

	bool LaunchTerminalCommand(const std::vector<std::string>& argv, std::string* error_out, std::string_view powershell_preference) const override
	{
		if (argv.empty())
		{
			if (error_out != nullptr) *error_out = "The terminal command is empty.";
			return false;
		}
		const std::optional<std::string> windows_powershell = ResolveInstalledPowerShellPath(false);
		const std::optional<std::string> pwsh = ResolveInstalledPowerShellPath(true);
		const std::string selected = uam::powershell::Select(powershell_preference, windows_powershell.has_value(), pwsh.has_value(), error_out);
		if (selected.empty()) return false;
		const std::wstring executable = WideFromUtf8(selected == "pwsh.exe" ? *pwsh : *windows_powershell);
		const std::string encoded_arguments = "-NoLogo -NoProfile -NoExit -EncodedCommand " + uam::remote::WindowsTerminalEncodedCommand(argv);
		const std::wstring arguments(encoded_arguments.begin(), encoded_arguments.end());
		SHELLEXECUTEINFOW launch{};
		launch.cbSize = sizeof(launch);
		launch.fMask = SEE_MASK_NOCLOSEPROCESS;
		launch.lpVerb = L"open";
		launch.lpFile = executable.c_str();
		launch.lpParameters = arguments.c_str();
		launch.nShow = SW_SHOWNORMAL;
		if (!ShellExecuteExW(&launch))
		{
			if (error_out != nullptr) *error_out = "Windows could not open the SSH terminal (error " + std::to_string(GetLastError()) + ").";
			return false;
		}
		if (launch.hProcess != nullptr) CloseHandle(launch.hProcess);
		return true;
	}

	bool LaunchShellAt(const std::filesystem::path& working_directory, std::string* error_out = nullptr) const override
	{
		if (working_directory.empty())
		{
			if (error_out != nullptr)
			{
				*error_out = "Working directory is empty.";
			}
			return false;
		}

		const std::wstring working_directory_w = working_directory.wstring();
		SHELLEXECUTEINFOW shim{};
		shim.cbSize = sizeof(SHELLEXECUTEINFOW);
		shim.fMask = SEE_MASK_NOCLOSEPROCESS;
		shim.hwnd = nullptr;
		shim.lpVerb = L"open";
		shim.lpFile = L"cmd.exe";
		shim.lpParameters = nullptr;
		shim.lpDirectory = working_directory_w.c_str();
		shim.nShow = SW_SHOWNORMAL;

		if (!ShellExecuteExW(&shim))
		{
			if (error_out != nullptr)
			{
				*error_out = "Failed to launch terminal.";
			}
			return false;
		}

		if (shim.hProcess != nullptr)
		{
			WaitForSingleObject(shim.hProcess, 2000);
			CloseHandle(shim.hProcess);
		}

		return true;
	}
};

IPlatformProcessService& GetWindowsProcessService()
{
	static WindowsProcessService instance;
	return instance;
}

} // namespace uam::platform_windows_impl
