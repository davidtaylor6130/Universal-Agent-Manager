#include "common/chat/staged_attachment_folder.h"
#include "common/provider/provider_setup_location.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_text_worker.h"
#include "remote/memory_protocol.h"
#include "remote/runner_protocol.h"
#include "remote/runner_state.h"
#include "common/platform/child_process_priority.h"
#include "common/platform/observed_process_stop.h"

#include "common/paths/path_utils.h"
#include "common/usage/usage_collector.h"
#include "common/paths/workspace_file_reader.h"
#include "common/provider/provider_native_context.h"
#include "common/provider/opencode_native_http.h"
#include "remote/runner_startup.h"
#include "remote/runner_startup_observation.h"

#include "common/memory/memory_categories.h"
#include "common/memory/memory_recall_preview.h"
#include "common/utils/string_utils.h"
#include "common/platform/platform_services.h"
#include "common/utils/base64.h"
#include "common/secrets/secret_drop.h"
#include "common/secrets/secret_redactor.h"
#include "common/utils/env_utils.h"
#include "common/utils/hash_utils.h"
#include "common/utils/io_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(__APPLE__)
namespace uam::platform_macos_impl
{
	IPlatformProcessService& GetMacProcessService();
}
#elif defined(_WIN32)
namespace uam::platform_windows_impl
{
	IPlatformProcessService& GetWindowsProcessService();
}
#elif defined(__linux__)
namespace uam::platform_linux_impl
{
	IPlatformProcessService& GetLinuxProcessService();
}
#endif

namespace uam::remote
{
	namespace
	{
		inline constexpr std::size_t kMaxSessionIdBytes = 128;
		inline constexpr std::size_t kMaxWorkingDirectoryBytes = 4096;

		// Bounded paths may exceed Windows MAX_PATH; std::filesystem needs the extended spelling for those.
		std::filesystem::path FileSystemPath(const std::filesystem::path& path)
		{
			std::filesystem::path native;
			std::string ignored;
			return uam::io::NativeFilePath(path, native, ignored) ? native : path;
		}
		inline constexpr std::size_t kMaxArgumentCount = 256;
		inline constexpr std::size_t kMaxArgumentBytes = 32 * 1024;
		inline constexpr std::size_t kMaxEnvironmentEntries = 128;
		inline constexpr std::size_t kMaxEnvironmentValueBytes = 32 * 1024;
		inline constexpr std::size_t kMaxWriteBytes = 256 * 1024;
		inline constexpr std::size_t kMaxReadBytesPerStream = 256 * 1024;
		inline constexpr auto kInitialIdleDrainDelay = std::chrono::milliseconds(10);
		inline constexpr auto kMaximumIdleDrainDelay = std::chrono::milliseconds(100);
		inline constexpr std::size_t kMaxChannelBytes = 1024 * 1024;
		inline constexpr std::size_t kMaxRememberedInputDeliveries = 64;
		inline constexpr std::int64_t kMaxTransientLeaseMs = 60000;
		inline constexpr std::size_t kMaxListedDirectories = 200;
		inline constexpr std::uintmax_t kSpoolReclaimThreshold = 1024ull * 1024ull;
		// Copying happens under the process mutex, so a larger unacknowledged tail waits for the client to catch up (or for the 1 GiB path).
		inline constexpr std::uintmax_t kSpoolReclaimMaxCopyBytes = 8ull * 1024ull * 1024ull;
		inline constexpr auto kSpoolReclaimRetryDelay = std::chrono::seconds(5);
		inline constexpr std::string_view kSpoolPrefix = "uam-runner-spool-";
		inline constexpr std::string_view kSpoolOwnerLock = ".owner-lock";

		bool InspectNativePath(const std::string& text, bool allow_missing_leaf,
		    nlohmann::json& proof, std::string& error)
		try
		{
			error = "The path must be absolute and contain no links, device names or ambiguous components.";
			if (text.empty() || text.size() > kMaxWorkingDirectoryBytes ||
			    std::ranges::any_of(text, [](unsigned char c) { return c < 32 || c == 127; })) return false;
			(void)nlohmann::json(text).dump();
			std::filesystem::path path = uam::paths::PathFromUtf8(text);
			if (!path.is_absolute()) return false;
			for (const std::filesystem::path& component : path.relative_path())
			{
				if (component == "." || component == "..") return false;
#if defined(_WIN32)
				const std::wstring name = component.native();
				if (!name.empty() && (name.back() == L'.' || name.back() == L' ' ||
				    name.find_first_of(L":*?\"<>|") != std::wstring::npos)) return false;
				std::wstring stem = name.substr(0, name.find(L'.'));
				for (wchar_t& c : stem) if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
				if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
				    stem == L"CONIN$" || stem == L"CONOUT$" || stem == L"CLOCK$" ||
				    (stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
				     ((stem[3] >= L'1' && stem[3] <= L'9') || stem[3] == L'\u00b9' || stem[3] == L'\u00b2' || stem[3] == L'\u00b3'))) return false;
#endif
			}
			path = path.lexically_normal();
			while (path != path.root_path() && path.filename().empty()) path = path.parent_path();
			bool exists = true, directory = true, regular_file = false;
#if defined(_WIN32)
			path.make_preferred();
			const std::wstring root_name = path.root_name().native();
			const bool drive = root_name.size() == 2 && root_name[1] == L':' &&
			    ((root_name[0] >= L'A' && root_name[0] <= L'Z') || (root_name[0] >= L'a' && root_name[0] <= L'z'));
			const bool unc = root_name.size() > 2 && root_name.starts_with(L"\\\\") &&
			    root_name.find_first_of(L":*?\"<>|", 2) == std::wstring::npos;
			if (!drive && !unc) return false;
			std::vector<std::filesystem::path> components;
			for (const std::filesystem::path& component : path.relative_path()) components.push_back(component);
			std::filesystem::path current = path.root_path();
			std::size_t next_component = 0;
			if (unc)
			{
				if (components.empty() || root_name == L"\\\\." || root_name == L"\\\\..") return false;
				current /= components.front();
				next_component = 1;
			}
			std::vector<uam::workspace_files::detail::OwnedFile> handles;
			for (;;)
			{
				const bool final = next_component == components.size();
				// Only the entry's kind and name are read, which a folder the account may not list still answers.
				uam::workspace_files::detail::OwnedFile handle = uam::workspace_files::detail::Open(current, true, FILE_READ_ATTRIBUTES);
				const DWORD opened_error = handle ? ERROR_SUCCESS : GetLastError();
				if (!handle)
				{
					if (final && !handles.empty() && allow_missing_leaf && opened_error == ERROR_FILE_NOT_FOUND)
					{ exists = directory = false; break; }
					return false;
				}
				BY_HANDLE_FILE_INFORMATION info{};
				if (GetFileType(handle.get()) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle.get(), &info) ||
				    (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return false;
				directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
				regular_file = !directory;
				if (!final && !directory) return false;
				std::wstring actual = uam::workspace_files::detail::FinalPath(handle.get());
				if (actual.starts_with(L"\\\\?\\UNC\\")) actual = L"\\\\" + actual.substr(8);
				else if (actual.starts_with(L"\\\\?\\")) actual.erase(0, 4);
				// FinalPath trims separators; restore a drive root before comparing absolute paths.
				if (drive && actual.size() == 2 && actual[1] == L':') actual += L'\\';
				const std::wstring expected = current.native();
				if (actual.empty() || CompareStringOrdinal(actual.data(), static_cast<int>(actual.size()),
				    expected.data(), static_cast<int>(expected.size()), TRUE) != CSTR_EQUAL) return false;
				handles.push_back(std::move(handle));
				if (final)
				{
					path = std::filesystem::path(actual);
					break;
				}
				current /= components[next_component++];
			}
#else
			// An account can pass through a folder it may not list (mode 711), so parents are opened for search only.
#if defined(O_PATH)
			constexpr int kParentFlags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#elif defined(O_SEARCH)
			constexpr int kParentFlags = O_SEARCH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#else
			constexpr int kParentFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#endif
			struct OwnedDirectory
			{
				int descriptor = -1;
				~OwnedDirectory() { if (descriptor >= 0) close(descriptor); }
			} parent{open(path.root_path().c_str(), kParentFlags)};
			if (parent.descriptor < 0) return false;
			const std::filesystem::path relative = path.relative_path();
			for (std::filesystem::path::const_iterator item = relative.begin(); item != relative.end(); ++item)
			{
				const bool final = std::next(item) == relative.end();
				struct stat info{};
				if (fstatat(parent.descriptor, item->c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
				{
					if (final && allow_missing_leaf && errno == ENOENT) { exists = directory = false; break; }
					return false;
				}
				directory = S_ISDIR(info.st_mode);
				regular_file = S_ISREG(info.st_mode);
				if ((!directory && !regular_file) || (!final && !directory)) return false;
				if (final) break;
				const int next = openat(parent.descriptor, item->c_str(), kParentFlags);
				if (next < 0) return false;
				struct stat opened{};
				if (fstat(next, &opened) != 0 || opened.st_dev != info.st_dev || opened.st_ino != info.st_ino)
				{ close(next); return false; }
				close(parent.descriptor);
				parent.descriptor = next;
			}
#endif
			proof = {{"path", uam::paths::Utf8PathString(path)}, {"exists", exists},
			    {"directory", directory}, {"regularFile", regular_file}};
			return true;
		}
		catch (const std::exception&)
		{
			error = "The remote path could not be inspected safely.";
			return false;
		}

		IPlatformProcessService& ProcessService()
		{
#if defined(__APPLE__)
			return uam::platform_macos_impl::GetMacProcessService();
#elif defined(_WIN32)
			return uam::platform_windows_impl::GetWindowsProcessService();
#elif defined(__linux__)
			return uam::platform_linux_impl::GetLinuxProcessService();
#else
#error "Remote process execution is implemented only on macOS, Windows, and Linux."
#endif
		}

		std::int64_t LeaseClockMilliseconds()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(
			           std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		void RenewLease(RunnerState::Process& process)
		{
			if (!process.transient_lease) return;
			process.lease_deadline_ms.store(
			    LeaseClockMilliseconds() + process.lease_duration_ms,
			    std::memory_order_release);
		}

		bool CleanupProcess(const std::shared_ptr<RunnerState::Process>& process, bool nonblocking = false)
		{
			bool observed = false;
			{
				std::unique_lock lock(process->mutex, std::defer_lock);
				if (nonblocking)
				{
					if (!lock.try_lock()) return false;
				}
				else lock.lock();
				process->drainer.request_stop();
				int exit_code = -1;
				observed = ProcessService().PollStdioProcessExited(process->fields, &exit_code);
				if (!observed)
				{
					ProcessService().TerminateStdioProcess(process->fields, true);
					observed = ProcessService().PollStdioProcessExited(process->fields, &exit_code);
				}
				if (observed) process->exited.store(true, std::memory_order_release);
			}
			if (process->drainer.joinable()) process->drainer.join();
			if (!observed) return false;
			ProcessService().CloseStdioProcessHandles(process->fields);
			std::error_code stdout_error;
			std::error_code stderr_error;
			std::filesystem::remove(process->stdout_spool, stdout_error);
			std::filesystem::remove(process->stderr_spool, stderr_error);
			return !stdout_error && !stderr_error;
		}

		bool IsBoundedText(std::string_view value, std::size_t maximum, bool allow_empty = false)
		{
			return (allow_empty || !value.empty()) && value.size() <= maximum &&
			       value.find('\0') == std::string_view::npos;
		}

		bool IsSessionId(std::string_view value)
		{
			return IsBoundedText(value, kMaxSessionIdBytes) &&
			       std::ranges::all_of(value, [](unsigned char character)
			       { return std::isalnum(character) != 0 || character == '-' || character == '_'; });
		}

		bool IsEnvironmentName(std::string_view value)
		{
			if (value.empty() || value.size() > 128 ||
			    !(std::isalpha(static_cast<unsigned char>(value.front())) != 0 || value.front() == '_'))
				return false;
			return std::ranges::all_of(value.substr(1), [](unsigned char character)
			{ return std::isalnum(character) != 0 || character == '_'; });
		}

		nlohmann::json ProcessError(const nlohmann::json& request, std::string code,
		                           std::string message)
		{
			return {{"id", request.value("id", nlohmann::json(nullptr))}, {"type", "error"},
			        {"ok", false},
			        {"error", {{"code", std::move(code)}, {"message", std::move(message)}}}};
		}

		nlohmann::json ProcessSuccess(const nlohmann::json& request, nlohmann::json result)
		{
			return {{"id", request["id"]}, {"type", request["type"]}, {"ok", true},
			        {"result", std::move(result)}};
		}

		bool ParseStart(const nlohmann::json& request, std::string& session_id,
		                std::filesystem::path& working_directory,
		                std::vector<std::string>& arguments,
		                std::vector<std::pair<std::string, std::string>>& environment,
		                std::string& error)
		{
			if (!request.contains("sessionId") || !request["sessionId"].is_string() ||
			    !IsSessionId(request["sessionId"].get_ref<const std::string&>()))
			{
				error = "A portable bounded sessionId is required.";
				return false;
			}
			session_id = request["sessionId"].get<std::string>();
			if (!request.contains("cwd") || !request["cwd"].is_string())
			{
				error = "An absolute working directory is required.";
				return false;
			}
			const std::string cwd = request["cwd"].get<std::string>();
			working_directory = uam::paths::PathFromUtf8(cwd);
			if (!IsBoundedText(cwd, kMaxWorkingDirectoryBytes) || !working_directory.is_absolute())
			{
				error = "The working directory must be an absolute bounded path.";
				return false;
			}
			if (!request.contains("argv") || !request["argv"].is_array() ||
			    request["argv"].empty() || request["argv"].size() > kMaxArgumentCount)
			{
				error = "argv must be a non-empty bounded array.";
				return false;
			}
			for (const nlohmann::json& value : request["argv"])
			{
				if (!value.is_string() ||
				    !IsBoundedText(value.get_ref<const std::string&>(), kMaxArgumentBytes, !arguments.empty()))
				{
					error = "argv requires a non-empty executable and bounded argument strings.";
					return false;
				}
				arguments.push_back(value.get<std::string>());
			}
			if (!request.contains("environment")) return true;
			if (!request["environment"].is_object() ||
			    request["environment"].size() > kMaxEnvironmentEntries)
			{
				error = "environment must be a bounded object.";
				return false;
			}
			for (const auto& [name, value] : request["environment"].items())
			{
				if (!IsEnvironmentName(name) || !value.is_string() ||
				    !IsBoundedText(value.get_ref<const std::string&>(),
				                   kMaxEnvironmentValueBytes, true))
				{
					error = "Environment entries must use safe names and bounded string values.";
					return false;
				}
				environment.emplace_back(name, value.get<std::string>());
			}
			return true;
		}

		std::string ReadAvailable(RunnerState::Process& process, bool standard_error,
		                          std::string& error)
		{
			std::string output;
			std::array<char, 16 * 1024> buffer{};
			while (output.size() < kMaxReadBytesPerStream)
			{
				const std::size_t available = kMaxReadBytesPerStream - output.size();
				const std::size_t request_size = std::min(buffer.size(), available);
				const std::ptrdiff_t read = standard_error
				    ? ProcessService().ReadStdioProcessStderr(
				          process.fields, buffer.data(), request_size, &error)
				    : ProcessService().ReadStdioProcessStdout(
				          process.fields, buffer.data(), request_size, &error);
				if (read > 0)
				{
					output.append(buffer.data(), static_cast<std::size_t>(read));
					continue;
				}
				if (read == -2 || read == 0) break;
				if (error.empty()) error = "Remote process output could not be read.";
				break;
			}
			return output;
		}

		bool ReplaceSpool(const std::filesystem::path& temporary,
		                  const std::filesystem::path& path, std::string& error)
		{
#if defined(_WIN32)
			if (!MoveFileExW(temporary.c_str(), path.c_str(),
			                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			{
				error = "Acknowledged remote process output could not be reclaimed.";
				return false;
			}
#else
			std::error_code replace_error;
			std::filesystem::rename(temporary, path, replace_error);
			if (replace_error)
			{
				error = "Acknowledged remote process output could not be reclaimed.";
				return false;
			}
#endif
			return true;
		}

		bool ReclaimSpoolPrefix(const std::filesystem::path& path, std::ofstream& append_stream,
		                        std::uintmax_t& base_cursor, std::uintmax_t acknowledged_cursor,
		                        std::string& error)
		{
			if (acknowledged_cursor <= base_cursor) return true;
			append_stream.close();
			std::error_code size_error;
			const std::uintmax_t size = std::filesystem::file_size(path, size_error);
			if (size_error || acknowledged_cursor - base_cursor > size)
			{
				error = "Remote process output spool could not be reclaimed.";
				return false;
			}
			const std::uintmax_t prefix = acknowledged_cursor - base_cursor;
			std::filesystem::path temporary = path;
			temporary += ".compact";
#if defined(_WIN32)
			// The suffix can cross MAX_PATH even when the original spool is short.
			std::filesystem::path native_temporary;
			if (!uam::io::NativeFilePath(temporary, native_temporary, error)) return false;
			temporary = std::move(native_temporary);
#endif
			std::ifstream input(path, std::ios::binary);
			std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
			if (!input || !output)
			{
				error = "Acknowledged remote process output could not be reclaimed.";
				return false;
			}
			input.seekg(static_cast<std::streamoff>(prefix));
			std::array<char, 64 * 1024> buffer{};
			while (input)
			{
				input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
				const std::streamsize count = input.gcount();
				if (count > 0) output.write(buffer.data(), count);
			}
			output.close();
			if (input.bad() || !output)
			{
				std::error_code cleanup_error;
				std::filesystem::remove(temporary, cleanup_error);
				error = "Acknowledged remote process output could not be reclaimed.";
				return false;
			}
			input.close();
			if (!ReplaceSpool(temporary, path, error))
			{
				std::error_code cleanup_error;
				std::filesystem::remove(temporary, cleanup_error);
				return false;
			}
			base_cursor = acknowledged_cursor;
			append_stream.open(path, std::ios::binary | std::ios::app);
			if (!append_stream)
			{
				error = "Remote process output spool could not be reopened.";
				return false;
			}
			return true;
		}

		bool AppendSpool(const std::filesystem::path& path, std::ofstream& stream,
		                 std::string_view bytes, std::uintmax_t& base_cursor,
		                 std::uintmax_t acknowledged_cursor, std::uintmax_t max_bytes,
		                 std::string& error)
		{
			if (bytes.empty()) return true;
			if (!stream.is_open())
			{
				// A failed reclaim may have left the stream closed; reopen rather than fail the process.
				stream.clear();
				stream.open(path, std::ios::binary | std::ios::app);
			}
			std::error_code size_error;
			const std::uintmax_t size = std::filesystem::file_size(path, size_error);
			if (size_error)
			{
				error = "Remote process output spool could not be read.";
				return false;
			}
			if (bytes.size() > max_bytes - std::min(size, max_bytes) &&
			    !ReclaimSpoolPrefix(path, stream, base_cursor, acknowledged_cursor, error))
				return false;
			const std::uintmax_t remaining_size = std::filesystem::file_size(path, size_error);
			if (size_error || bytes.size() > max_bytes - std::min(remaining_size, max_bytes))
			{
				error = "Remote process output exceeded the disconnect spool limit.";
				return false;
			}
			stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
			stream.flush();
			if (!stream)
			{
				// ponytail: a full disk is the cause seen in practice; the stream does not say which write error it hit.
				error = "Remote process output could not be saved on the host; its disk may be full.";
				return false;
			}
			return true;
		}

		/// <summary>Drops the acknowledged prefix once it outweighs the bytes that must be rewritten, so total copying stays linear in output. Opportunistic: on failure the spool is unchanged and the 1 GiB path in AppendSpool still applies.</summary>
		bool ReclaimAcknowledgedSpool(const std::filesystem::path& path, std::ofstream& stream,
		                              std::uintmax_t& base_cursor, std::uintmax_t acknowledged_cursor)
		{
			if (acknowledged_cursor < base_cursor || acknowledged_cursor - base_cursor < kSpoolReclaimThreshold) return true;
			std::error_code size_error;
			const std::uintmax_t size = std::filesystem::file_size(path, size_error);
			const std::uintmax_t prefix = acknowledged_cursor - base_cursor;
			if (size_error || prefix > size || size - prefix > prefix || size - prefix > kSpoolReclaimMaxCopyBytes) return true;
			std::string ignored;
			if (ReclaimSpoolPrefix(path, stream, base_cursor, acknowledged_cursor, ignored)) return true;
			if (!stream.is_open()) stream.open(path, std::ios::binary | std::ios::app);
			return false;
		}

		std::string ReadSpool(const std::filesystem::path& path, std::uintmax_t logical_offset,
		                      std::uintmax_t base_cursor, std::uintmax_t& end_offset,
		                      std::string& error)
		{
			std::ifstream stream(path, std::ios::binary);
			if (!stream)
			{
				error = "Remote process output spool could not be opened.";
				return {};
			}
			stream.seekg(static_cast<std::streamoff>(logical_offset - base_cursor));
			std::string output(kMaxReadBytesPerStream, '\0');
			stream.read(output.data(), static_cast<std::streamsize>(output.size()));
			output.resize(static_cast<std::size_t>(stream.gcount()));
			end_offset = logical_offset + output.size();
			return output;
		}

		bool SpoolHasUnread(const std::filesystem::path& path, std::uintmax_t logical_offset,
		                    std::uintmax_t base_cursor)
		{
			std::error_code error;
			const std::uintmax_t size = std::filesystem::file_size(path, error);
			return !error && logical_offset < base_cursor + size;
		}

		/// <summary>A running process, or an exit or output a reconnecting client has not yet received, must not be discarded by a stop.</summary>
		bool ProcessStillOwed(RunnerState::Process& process)
		{
			if (!process.exited.load(std::memory_order_acquire)) return true;
			std::scoped_lock lock(process.mutex);
			if (!process.spool_error.empty()) return false; // Polling can only report this failure; nothing more can be delivered.
			return !process.exit_reported.load(std::memory_order_acquire) ||
			       SpoolHasUnread(process.stdout_spool, process.stdout_offset, process.stdout_base_cursor) ||
			       SpoolHasUnread(process.stderr_spool, process.stderr_offset, process.stderr_base_cursor);
		}

		/// <summary>Takes the OS lock that marks this spool live. It is published under its final name only once held, so a sweep can never see it unheld by a starting helper; descriptors stay out of children.</summary>
		std::intptr_t AcquireSpoolOwnerLock(const std::filesystem::path& directory)
		{
			const std::filesystem::path path = directory / kSpoolOwnerLock;
#if defined(_WIN32)
			const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			return file == INVALID_HANDLE_VALUE ? -1 : reinterpret_cast<std::intptr_t>(file);
#else
			std::filesystem::path pending = path;
			pending += ".pending";
			const int descriptor = open(pending.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
			if (descriptor < 0) return -1;
			if (flock(descriptor, LOCK_EX | LOCK_NB) != 0 || rename(pending.c_str(), path.c_str()) != 0)
			{
				(void)close(descriptor);
				(void)unlink(pending.c_str());
				return -1;
			}
			return descriptor;
#endif
		}

		void ReleaseSpoolOwnerLock(std::intptr_t& lock)
		{
			if (lock == -1) return;
#if defined(_WIN32)
			(void)CloseHandle(reinterpret_cast<HANDLE>(lock));
#else
			(void)close(static_cast<int>(lock));
#endif
			lock = -1;
		}

		/// <summary>True only for a spool carrying an owner lock this user can take: the lock dies with its holder. No lock file means a helper predating it, or one still publishing it, so that spool is left alone.</summary>
		bool SpoolOwnerIsGone(const std::filesystem::path& directory)
		{
			const std::filesystem::path path = directory / kSpoolOwnerLock;
#if defined(_WIN32)
			const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE) return false;
			(void)CloseHandle(file);
			return true;
#else
			const int descriptor = open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
			if (descriptor < 0) return false;
			struct stat info{};
			const bool gone = fstat(descriptor, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid() &&
			                  flock(descriptor, LOCK_EX | LOCK_NB) == 0;
			(void)close(descriptor);
			return gone;
#endif
		}

		void StartDrainer(RunnerState::Process& process)
		{
			process.drainer = std::jthread([&process](std::stop_token stop_token)
			{
				auto idle_delay = kInitialIdleDrainDelay;
				std::mutex idle_mutex;
				std::condition_variable_any idle_wake;
				bool exit_observed = false;
				int exit_code = -1;
				auto reclaim_after = std::chrono::steady_clock::now();
				std::ofstream stdout_stream(process.stdout_spool,
				                            std::ios::binary | std::ios::app);
				std::ofstream stderr_stream(process.stderr_spool,
				                            std::ios::binary | std::ios::app);
				if (!stdout_stream || !stderr_stream)
				{
					std::scoped_lock lock(process.mutex);
					process.spool_error = "Remote process output could not be saved on the host; its disk may be full.";
					ProcessService().TerminateStdioProcess(process.fields, true);
					process.exited.store(true, std::memory_order_release);
					return;
				}
					while (!stop_token.stop_requested())
					{
						if (process.transient_lease &&
						    LeaseClockMilliseconds() >= process.lease_deadline_ms.load(
						        std::memory_order_acquire))
						{
							process.lease_terminating.store(true, std::memory_order_release);
							std::scoped_lock lock(process.mutex);
							ProcessService().TerminateStdioProcess(process.fields, true);
							process.exit_code.store(-1, std::memory_order_release);
							process.exited.store(true, std::memory_order_release);
							return;
						}
						const bool exit_was_observed = exit_observed;
					std::string output_error;
					std::string stdout_bytes;
					std::string stderr_bytes;
					{
						std::scoped_lock lock(process.mutex);
						stdout_bytes = ReadAvailable(process, false, output_error);
						stderr_bytes = ReadAvailable(process, true, output_error);
						if (!exit_observed)
							exit_observed =
							    ProcessService().PollStdioProcessExited(process.fields, &exit_code);
					}
					bool spool_ok = output_error.empty();
					if (spool_ok)
					{
						std::scoped_lock lock(process.mutex);
						if (const auto now = std::chrono::steady_clock::now(); now >= reclaim_after)
						{
							const bool stdout_reclaimed = ReclaimAcknowledgedSpool(process.stdout_spool, stdout_stream, process.stdout_base_cursor, process.stdout_offset);
							const bool stderr_reclaimed = ReclaimAcknowledgedSpool(process.stderr_spool, stderr_stream, process.stderr_base_cursor, process.stderr_offset);
							if (!stdout_reclaimed || !stderr_reclaimed) reclaim_after = now + kSpoolReclaimRetryDelay;
						}
						spool_ok = AppendSpool(process.stdout_spool, stdout_stream, stdout_bytes,
						                       process.stdout_base_cursor, process.stdout_offset,
						                       process.max_spool_bytes, output_error) &&
						           AppendSpool(process.stderr_spool, stderr_stream, stderr_bytes,
						                       process.stderr_base_cursor, process.stderr_offset,
						                       process.max_spool_bytes, output_error);
					}
					if (!spool_ok)
					{
						std::scoped_lock lock(process.mutex);
						process.spool_error = std::move(output_error);
						ProcessService().TerminateStdioProcess(process.fields, true);
						process.exited.store(true, std::memory_order_release);
						return;
					}
					if (exit_observed && exit_was_observed &&
					    stdout_bytes.empty() && stderr_bytes.empty())
					{
						process.exit_code.store(exit_code, std::memory_order_release);
						process.exited.store(true, std::memory_order_release);
						return;
					}
					if (stdout_bytes.empty() && stderr_bytes.empty())
					{
						// Wake for stop requests and at the lease deadline, so stop and lease cleanup never wait out an idle backoff.
						auto delay = idle_delay;
						if (process.transient_lease)
							delay = std::clamp(std::chrono::milliseconds(process.lease_deadline_ms.load(std::memory_order_acquire) - LeaseClockMilliseconds()),
							                   std::chrono::milliseconds(0), idle_delay);
						std::unique_lock wait_lock(idle_mutex);
						(void)idle_wake.wait_for(wait_lock, stop_token, delay, [] { return false; });
						idle_delay = std::min(idle_delay * 2, kMaximumIdleDrainDelay);
					}
					else
					{
						idle_delay = kInitialIdleDrainDelay;
					}
				}
			});
		}
	}

	RunnerState::RunnerState(std::uintmax_t max_spool_bytes_per_stream, std::shared_ptr<uam::usage::Collector> usage_history, std::filesystem::path spool_root)
	    : m_usageHistory(std::move(usage_history)), m_maxSpoolBytesPerStream(max_spool_bytes_per_stream)
	{
		std::error_code error;
#if defined(_WIN32)
		// Windows can clean Temp while the detached runner service is still alive.
		if (spool_root.empty()) spool_root = ProcessService().ResolveCurrentExecutablePath().parent_path();
#else
		if (spool_root.empty()) spool_root = std::filesystem::temp_directory_path(error);
#endif
		const std::string identity = ProcessService().GenerateUuid();
		if (error || spool_root.empty() || identity.empty()) return;
		const std::filesystem::path directory = spool_root / (std::string(kSpoolPrefix) + identity);
#if defined(_WIN32)
		std::string path_error;
		if (!uam::io::NativeFilePath(directory, m_spoolDirectory, path_error))
		{
			m_spoolDirectory.clear();
			return;
		}
#else
		m_spoolDirectory = directory;
#endif
		(void)EnsureSpoolDirectory(); // A failure is reported, after another try, by the first request that needs the folder.
	}

	bool RunnerState::EnsureSpoolDirectory()
	{
		if (m_spoolDirectory.empty()) return false;
		std::error_code error;
		if (m_spoolLock != -1 && std::filesystem::exists(m_spoolDirectory / kSpoolOwnerLock, error)) return true;
#if defined(_WIN32)
		const bool present = std::filesystem::is_directory(std::filesystem::symlink_status(m_spoolDirectory, error));
#else
		struct stat info{};
		const bool present = lstat(m_spoolDirectory.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == geteuid();
#endif
		if (!present)
		{
			if (!std::filesystem::create_directory(m_spoolDirectory, error) || error) return false;
			std::filesystem::permissions(m_spoolDirectory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
			if (error)
			{
				// Remove only this newly created empty directory.
				std::error_code cleanup_error;
				std::filesystem::remove(m_spoolDirectory, cleanup_error);
				return false;
			}
		}
		ReleaseSpoolOwnerLock(m_spoolLock); // It marked the removed folder.
		m_spoolLock = AcquireSpoolOwnerLock(m_spoolDirectory);
		return true; // Without a lock file the folder still works; a later helper only leaves it alone.
	}

	RunnerState::~RunnerState()
	{
		for (auto& [session_id, process] : m_processes)
		{
			(void)session_id;
			CleanupProcess(process);
		}
		for (const auto& [session_id, process] : m_retiringProcesses)
		{
			(void)session_id;
			CleanupProcess(process);
		}
		for (const auto& [upload_id, upload] : m_uploads)
		{
			(void)upload_id;
			std::error_code remove_error;
			std::filesystem::remove(upload->temporary, remove_error);
		}
		ReleaseSpoolOwnerLock(m_spoolLock); // Windows cannot delete the directory while its lock file is open.
		std::error_code cleanup_error;
		if (!m_spoolDirectory.empty())
			std::filesystem::remove_all(m_spoolDirectory, cleanup_error);
	}

	void RunnerState::ConfirmResponseDelivered(const nlohmann::json& request, const nlohmann::json& response)
	{
		if (!response.value("ok", false) || !request.contains("sessionId") || !request["sessionId"].is_string() ||
		    !request.contains("controlToken") || !request["controlToken"].is_string()) return;
		const std::string type = request.value("type", "");
		const auto result = response.find("result");
		const bool reports_exit = type == "process.stop" ||
		    (type == "process.poll" && result != response.end() && result->is_object() && result->contains("exitCode") && !(*result)["exitCode"].is_null());
		if (!reports_exit) return;
		std::scoped_lock lock(m_stateMutex);
		const auto found = m_processes.find(request["sessionId"].get<std::string>());
		if (found == m_processes.end() || found->second->control_token != request["controlToken"].get_ref<const std::string&>() ||
		    !found->second->exited.load(std::memory_order_acquire)) return;
		found->second->exit_reported.store(true, std::memory_order_release);
	}

	void RunnerState::RemoveOrphanedSpools()
	{
		if (m_spoolDirectory.empty()) return;
		std::vector<std::filesystem::path> roots{m_spoolDirectory.parent_path()};
#if !defined(_WIN32)
		std::error_code temporary_error;
		const std::filesystem::path temporary = std::filesystem::temp_directory_path(temporary_error);
		if (!temporary_error && temporary != roots.front()) roots.push_back(temporary);
#endif
		for (const std::filesystem::path& root : roots)
		{
			std::error_code error;
			std::filesystem::directory_iterator entry(root, std::filesystem::directory_options::skip_permission_denied, error);
			for (; !error && entry != std::filesystem::directory_iterator{}; entry.increment(error))
			{
				const std::filesystem::path path = entry->path();
				std::error_code status_error;
				if (!uam::paths::Utf8PathString(path.filename()).starts_with(kSpoolPrefix) || path == m_spoolDirectory ||
				    !std::filesystem::is_directory(entry->symlink_status(status_error)) || status_error || !SpoolOwnerIsGone(path)) continue;
				std::error_code remove_error; // A file still in use on Windows keeps its folder until a later start.
				std::filesystem::remove_all(path, remove_error);
			}
		}
	}

	bool RunnerState::HasManagedProcesses()
	{
		SweepExpiredTransientProcesses();
		std::scoped_lock lock(m_stateMutex);
		return std::ranges::any_of(m_processes, [](const auto& entry) { return ProcessStillOwed(*entry.second); }) ||
		       !m_retiringProcesses.empty() || !m_textWorkers.empty() || std::any_of(m_channels.begin(), m_channels.end(),
		    [](const std::pair<const std::string, Channel>& entry) { return entry.second.expires_at_ms != 0; });
	}

	std::uint32_t RunnerState::LiveProcessCount()
	{
		SweepExpiredTransientProcesses();
		std::scoped_lock lock(m_stateMutex);
		const auto live = [](const std::pair<const std::string, std::shared_ptr<Process>>& entry)
		{ return entry.second && !entry.second->exited.load(std::memory_order_acquire); };
		return static_cast<std::uint32_t>(std::ranges::count_if(m_processes, live) + std::ranges::count_if(m_retiringProcesses, live));
	}

	void RunnerState::SweepIdleUploads(const std::int64_t now)
	{
		std::vector<std::pair<std::string, std::shared_ptr<Upload>>> idle;
		{
			std::scoped_lock lock(m_stateMutex);
			for (const auto& [upload_id, upload] : m_uploads)
			{
				// A request holding the upload is using it now, so it is not idle.
				std::unique_lock upload_lock(upload->mutex, std::try_to_lock);
				if (!upload_lock.owns_lock() || upload->state != Upload::State::Active ||
				    now - upload->last_activity_ms < kIdleUploadExpiryMs) continue;
				// Writes, commits and aborts now refuse it, and the record keeps its id taken until it is gone.
				upload->state = Upload::State::Finishing;
				idle.emplace_back(upload_id, upload);
			}
		}
		for (const auto& [upload_id, upload] : idle)
		{
			std::error_code remove_error;
			std::filesystem::remove(upload->temporary, remove_error);
			{
				// A removal that failed stays for the next sweep, as a failed file.abort stays for another abort.
				std::scoped_lock upload_lock(upload->mutex);
				upload->state = remove_error ? Upload::State::Active : Upload::State::Finished;
			}
			if (remove_error) continue;
			std::scoped_lock lock(m_stateMutex);
			const auto found = m_uploads.find(upload_id);
			if (found != m_uploads.end() && found->second == upload) m_uploads.erase(found);
		}
	}

	void RunnerState::SweepExpiredTransientProcesses()
	{
		std::vector<std::pair<std::string, std::shared_ptr<Process>>> expired;
		const std::int64_t now = LeaseClockMilliseconds();
		SweepIdleUploads(now);
		{
			std::scoped_lock lock(m_stateMutex);
			std::erase_if(m_channels, [now](const std::pair<const std::string, Channel>& entry)
			{
				return entry.second.expires_at_ms != 0 && now >= entry.second.expires_at_ms;
			});
			for (auto iterator = m_processes.begin(); iterator != m_processes.end();)
			{
				const std::shared_ptr<Process>& process = iterator->second;
				if (process->transient_lease &&
				    now >= process->lease_deadline_ms.load(std::memory_order_acquire))
				{
					m_retiringProcesses.emplace(iterator->first, process);
					iterator = m_processes.erase(iterator);
				}
				else
				{
					++iterator;
				}
			}
			expired.assign(m_retiringProcesses.begin(), m_retiringProcesses.end());
		}
		for (const auto& [session_id, process] : expired)
		{
			{
				std::scoped_lock lock(m_stateMutex);
				const auto found = m_retiringProcesses.find(session_id);
				bool expected = false;
				if (found == m_retiringProcesses.end() || found->second != process ||
				    !process->retirement_cleanup_active.compare_exchange_strong(expected, true)) continue;
			}
			struct CleanupClaim
			{
				std::atomic<bool>& active;
				~CleanupClaim() { active.store(false, std::memory_order_release); }
			} claim{process->retirement_cleanup_active};
			// The drainer's own bounded lease kill holds the mutex; wait for it rather than report the dying process as live.
			if (!CleanupProcess(process, !process->lease_terminating.load(std::memory_order_acquire))) continue;
			std::scoped_lock lock(m_stateMutex);
			const auto found = m_retiringProcesses.find(session_id);
			if (found != m_retiringProcesses.end() && found->second == process)
				m_retiringProcesses.erase(found);
		}
		std::scoped_lock lock(m_stateMutex);
		std::erase_if(m_nativeHistorySnapshots, [](const auto& entry) { return std::chrono::steady_clock::now() >= entry.second->expires; });
		for (auto iterator = m_textWorkers.begin(); iterator != m_textWorkers.end();)
		{
			if (now >= iterator->second.expires_at_ms && !m_processes.contains(iterator->first) && !m_retiringProcesses.contains(iterator->first))
			{
				std::error_code error;
				std::filesystem::remove_all(iterator->second.directory, error);
				if (!error) iterator = m_textWorkers.erase(iterator);
				else ++iterator;
			}
			else ++iterator;
		}
	}

	nlohmann::json RunnerState::HandleStartupRequest(const nlohmann::json& request, std::string_view runner_version)
	{
		const bool observing = request.value("type", "") == "startup.observe";
		if (!observing && (!request.contains("enabled") || !request["enabled"].is_boolean()))
			return ProcessError(request, "invalid_request", "A runner startup boolean is required.");
		const bool enabled = !observing && request["enabled"].get<bool>();
		const std::filesystem::path executable = ProcessService().ResolveCurrentExecutablePath();
		const std::optional<std::filesystem::path> home = env::GetUserHomePath();
		if (!home || !executable.is_absolute()) return ProcessError(request, "startup_failed", "The runner user paths are unavailable.");
		std::string error;
#if defined(__linux__)
		const std::filesystem::path socket = executable.parent_path().parent_path() / (RunnerEndpointName(runner_version) + ".sock");
		if (!observing && !ConfigureLinuxRunnerStartup(ProcessService(), *home, executable, socket, enabled, error))
			return ProcessError(request, "startup_failed", error);
#elif defined(_WIN32)
		if (!observing && !ConfigureWindowsRunnerStartup(executable, enabled, error)) return ProcessError(request, "startup_failed", error);
#else
		(void)runner_version; (void)enabled;
		return ProcessError(request, "unsupported", "Runner login registration supports Linux systemd user sessions and Windows.");
#endif
		std::string observed;
#if defined(__linux__)
		observed = ObserveLinuxRunnerStartup(ProcessService(), *home, executable, socket, error);
#elif defined(_WIN32)
		observed = ObserveWindowsRunnerStartup(executable, error);
#endif
		if (observed.empty()) return ProcessError(request, "startup_unconfirmed", error);
		return ProcessSuccess(request, {{"enabled", observed == "enabled"}, {"status", observed}});
	}

	nlohmann::json RunnerState::HandleProcessRequest(const nlohmann::json& request)
	{
		SweepExpiredTransientProcesses();
		std::unique_lock state_lock(m_stateMutex);
		const std::string type = request["type"].get<std::string>();
		if (type == "path.inspect")
		{
			state_lock.unlock();
			if (!request.contains("path") || !request["path"].is_string() ||
			    !request.contains("allowMissingLeaf") || !request["allowMissingLeaf"].is_boolean())
				return ProcessError(request, "invalid_request", "An absolute path and missing-leaf boolean are required.");
			nlohmann::json proof;
			std::string error;
			if (!InspectNativePath(request["path"].get<std::string>(), request["allowMissingLeaf"].get<bool>(), proof, error))
				return ProcessError(request, "unsafe_path", error);
			return ProcessSuccess(request, std::move(proof));
		}
		if (type == "secret.drop")
		{
			state_lock.unlock();
			// Never echo or log this request: its payload is a user secret.
			if (!request.contains("dataBase64") || !request["dataBase64"].is_string())
				return ProcessError(request, "invalid_request", "A base64 secret is required.");
			std::string value;
			struct WipeOnExit
			{
				std::string& value;
				~WipeOnExit() { volatile char* bytes = value.data(); for (std::size_t index = 0; index < value.size(); ++index) bytes[index] = '\0'; }
			} wipe{value};
			if (!uam::base64::Decode(request["dataBase64"].get_ref<const std::string&>(), value) || value.empty() ||
			    value.size() > uam::secrets::kMaxSecretBytes || value.find_first_of(std::string_view("\0\n\r", 3)) != std::string::npos)
				return ProcessError(request, "invalid_request", "The secret must be 1 to 8192 bytes without NUL or line breaks.");
			state_lock.lock();
			const bool private_folder = EnsureSpoolDirectory();
			state_lock.unlock();
			if (!private_folder) return ProcessError(request, "secret_unavailable", "The helper's private folder is unavailable.");
#if defined(_WIN32)
			constexpr std::chrono::seconds ttl = uam::secrets::kWindowsDropTtl;
#else
			constexpr std::chrono::seconds ttl = uam::secrets::kDropTtl;
#endif
			// The per-helper spool is owner-only and removed with this state, so earlier helpers' drops go with their spools.
			const uam::secrets::DropResult drop = uam::secrets::Drop(m_spoolDirectory / "secrets", value, ttl);
			if (!drop.ok) return ProcessError(request, "secret_unavailable", drop.error);
			return ProcessSuccess(request, {{"path", drop.path}});
		}
		if (type == "usage.accounting")
		{
			const bool streamed = request.value("format", nlohmann::json{}) == "jsonl-v3";
			if ((request.contains("format") && !streamed) || (request.contains("offset") && (!request["offset"].is_number_integer() || request["offset"] < 0 || request["offset"] > (streamed ? uam::usage::kMaxExactTokenCount : 64 * 1024 * 1024))) ||
			    (request.contains("fingerprint") && (!request["fingerprint"].is_string() || request["fingerprint"].get_ref<const std::string&>().size() != 16)))
				return ProcessError(request, "invalid_request", "Choose a valid usage accounting offset and snapshot.");
			if (!m_usageHistory)
			{
				const std::optional<std::filesystem::path> home = env::GetUserHomePath();
				if (!home || !home->is_absolute()) return ProcessError(request, "usage_unavailable", "The runner user data directory is unavailable.");
				// Resolve history on its worker; remote clients cannot supply provider or cache paths.
				// Collection parks after ten minutes without a usage request, so an unattended helper idles near zero CPU.
				m_usageHistory = std::make_shared<uam::usage::Collector>(*home / ".uam" / "runner-usage", true, std::chrono::minutes(10));
			}
			const std::shared_ptr<uam::usage::Collector> history = m_usageHistory;
			state_lock.unlock();
			nlohmann::json result = streamed ? history->ExportReceipts(request.value("offset", std::uint64_t{0}), request.value("fingerprint", std::string{})) : history->ExportAccounting(request.value("offset", std::size_t{0}), request.value("fingerprint", std::string{}));
			if (result.contains("error")) return ProcessError(request, "usage_snapshot_changed", result["error"].get<std::string>());
			return ProcessSuccess(request, std::move(result));
		}
		if (type == "worker.prepare" || type == "worker.remove")
		{
			if (!request.contains("workerId") || !request["workerId"].is_string()) return ProcessError(request, "invalid_request", "A text worker identity is required.");
			const std::string id = request["workerId"].get<std::string>();
			if (id.size() < 16 || id.size() > 64 || !std::ranges::all_of(id, [](unsigned char ch) { return std::isalnum(ch) || ch == '-'; })) return ProcessError(request, "invalid_request", "The text worker identity is invalid.");
			if (type == "worker.remove")
			{
				if (m_processes.contains(id)) return ProcessError(request, "worker_busy", "Stop and remove the owned text worker process before removing its files.");
				const auto found = m_textWorkers.find(id);
				if (found == m_textWorkers.end()) return ProcessSuccess(request, nlohmann::json::object());
				std::error_code error;
				std::filesystem::remove_all(found->second.directory, error);
				if (error) return ProcessError(request, "cleanup_failed", "The owned text worker files could not be removed.");
				m_textWorkers.erase(found);
				return ProcessSuccess(request, nlohmann::json::object());
			}
			if (!request.contains("providerId") || !request["providerId"].is_string()) return ProcessError(request, "invalid_request", "A text worker provider is required.");
			const std::string provider = request["providerId"].get<std::string>();
			if (uam::provider_ids::NormalizeCliProviderAlias(provider).empty()) return ProcessError(request, "invalid_request", "The text worker provider is unsupported.");
			if (m_textWorkers.contains(id))
			{
				const TextWorker& worker = m_textWorkers.at(id);
				if (worker.provider_id != provider) return ProcessError(request, "worker_conflict", "This worker identity belongs to another provider.");
				return ProcessSuccess(request, {{"directory", uam::paths::Utf8PathString(worker.directory)}});
			}
			if (m_textWorkers.size() >= 16 || !EnsureSpoolDirectory()) return ProcessError(request, "worker_unavailable", "A private text worker directory is unavailable.");
			const std::filesystem::path directory = m_spoolDirectory / ("worker-" + id);
			std::error_code error;
			if (!std::filesystem::create_directory(directory, error) || error) return ProcessError(request, "worker_conflict", "The text worker directory already exists or cannot be created.");
			std::filesystem::permissions(directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
			ProviderProfile profile; profile.id = provider;
			std::vector<std::string> arguments = {"cli", "run"};
			if (error || !uam::provider_workers::ApplyWorkerIsolationPolicy(profile, directory, arguments))
			{
				std::filesystem::remove_all(directory, error);
				return ProcessError(request, "worker_unavailable", "The private text worker safety policy could not be written.");
			}
			m_textWorkers.emplace(id, TextWorker{directory, provider, LeaseClockMilliseconds() + 150000});
			return ProcessSuccess(request, {{"directory", uam::paths::Utf8PathString(directory)}});
		}
		if (type == "memory.list" || type == "memory.create" || type == "memory.delete")
		{
			state_lock.unlock();
			std::lock_guard memory_lock(m_memoryMutex);
			if (!request.contains("workspace") || !request["workspace"].is_string()) return ProcessError(request, "invalid_request", "An absolute workspace is required.");
			const std::string workspace_text = request["workspace"].get<std::string>();
			const std::filesystem::path workspace = uam::paths::PathFromUtf8(workspace_text);
			if (!IsBoundedText(workspace_text, kMaxWorkingDirectoryBytes) || !workspace.is_absolute()) return ProcessError(request, "invalid_request", "An absolute bounded workspace is required.");
			std::error_code ec;
			if (!std::filesystem::is_directory(workspace, ec) || ec) return ProcessError(request, "not_found", "The remote workspace no longer exists.");
			const std::filesystem::path root = workspace / ".UAM";
			for (const std::string& category : uam::memory::SupportedCategories())
			{
				// Root-name fragments such as C: and UNC server names are not absolute ancestors.
				const std::filesystem::path category_path = root / category;
				std::filesystem::path ancestor = category_path.root_path();
				for (const std::filesystem::path& part : category_path.relative_path())
				{
					ancestor /= part;
					const std::filesystem::file_status status = std::filesystem::symlink_status(ancestor, ec);
					if (ec == std::errc::no_such_file_or_directory) { ec.clear(); break; }
					if (ec || std::filesystem::is_symlink(status)) return ProcessError(request, "unsafe_path", "Project memory cannot use linked or inaccessible directories.");
				}
			}
			std::size_t file_count = 0;
			for (const std::string& category : uam::memory::SupportedCategories())
			{
				const std::filesystem::path directory = root / category;
				if (!std::filesystem::exists(directory, ec) && !ec) continue;
				std::filesystem::directory_iterator iterator(directory, ec);
				for (; !ec && iterator != std::filesystem::directory_iterator{}; iterator.increment(ec))
				{
					const std::filesystem::file_status status = iterator->symlink_status(ec);
					if (ec || std::filesystem::is_symlink(status)) return ProcessError(request, "unsafe_path", "Project memory cannot contain linked files.");
					if (iterator->path().extension() != ".md" || !uam::paths::ValidUtf8PathString(iterator->path().filename())) continue;
					if (!std::filesystem::is_regular_file(status) || ++file_count > 200 || iterator->file_size(ec) > 256 * 1024 || ec)
						return ProcessError(request, "too_large", "Project memory must contain at most 200 regular bounded markdown files.");
				}
				if (ec) return ProcessError(request, "read_failed", "Project memory cannot be listed.");
			}
			MemoryLibraryStore::Scope scope;
			scope.scope_type = "folder";
			scope.root_path = root;
			std::string error;
			if (type == "memory.list")
			{
				const std::vector<MemoryLibraryStore::Entry> entries = MemoryLibraryStore::ListEntries(scope, &error);
				if (!error.empty()) return ProcessError(request, "read_failed", error);
				if (entries.size() > 200) return ProcessError(request, "too_large", "Project memory contains more than 200 entries.");
				nlohmann::json values = nlohmann::json::array();
				for (const MemoryLibraryStore::Entry& entry : entries) values.push_back(EncodeMemoryEntry(entry));
				return ProcessSuccess(request, {{"entries", values}});
			}
			if (type == "memory.delete")
			{
				if (!request.contains("entryId") || !request["entryId"].is_string()) return ProcessError(request, "invalid_request", "A memory entry is required.");
				const std::string id = request["entryId"].get<std::string>();
				const std::filesystem::path relative = uam::paths::PathFromUtf8(id);
				if (id.size() > 256 || relative.is_absolute() || relative.has_root_name() || relative.extension() != ".md" ||
				    !uam::memory::IsSupportedCategory(uam::paths::PortablePathString(relative.parent_path())) || relative.filename() == "..")
					return ProcessError(request, "invalid_request", "The memory entry must belong to a supported project category.");
				if (std::filesystem::is_symlink(std::filesystem::symlink_status(root / relative, ec)) || ec) return ProcessError(request, "unsafe_path", "The memory entry cannot be linked or inaccessible.");
				return MemoryLibraryStore::DeleteEntry(scope, id, &error) ? ProcessSuccess(request, nlohmann::json::object()) : ProcessError(request, "write_failed", error);
			}
			if (!request.contains("draft") || !request["draft"].is_object()) return ProcessError(request, "invalid_request", "A memory draft is required.");
			const nlohmann::json& value = request["draft"];
			for (const char* field : {"category", "title", "memory", "evidence", "confidence", "sourceChatId"})
				if (!value.contains(field) || !value[field].is_string() || value[field].get_ref<const std::string&>().size() > 8192) return ProcessError(request, "invalid_request", "The memory draft contains invalid text.");
			MemoryLibraryStore::Draft draft;
			draft.category = value["category"].get<std::string>(); draft.title = value["title"].get<std::string>();
			draft.memory = value["memory"].get<std::string>(); draft.evidence = value["evidence"].get<std::string>();
			draft.confidence = value["confidence"].get<std::string>(); draft.source_chat_id = value["sourceChatId"].get<std::string>();
			if (value.contains("extractionKey"))
			{
				if (!value["extractionKey"].is_string() || value["extractionKey"].get_ref<const std::string&>().size() > 256) return ProcessError(request, "invalid_request", "The extraction receipt is invalid.");
				draft.extraction_key = value["extractionKey"].get<std::string>();
			}
			MemoryLibraryStore::Entry created;
			return MemoryLibraryStore::CreateEntry(scope, draft, &created, &error)
			    ? ProcessSuccess(request, {{"entry", EncodeMemoryEntry(created)}}) : ProcessError(request, "write_failed", error);
		}
		if (type == "context.memory")
		{
			state_lock.unlock();
			if (!request.contains("workspace") || !request["workspace"].is_string())
				return ProcessError(request, "invalid_request", "An absolute workspace is required.");
			const std::string workspace_text = request["workspace"].get<std::string>();
			const std::filesystem::path workspace = uam::paths::PathFromUtf8(workspace_text);
			if (!IsBoundedText(workspace_text, kMaxWorkingDirectoryBytes) || !workspace.is_absolute())
				return ProcessError(request, "invalid_request", "An absolute bounded workspace is required.");
			const int requested_budget = request.value("budget", 8192);
			if (request.contains("detailReferences") && !request["detailReferences"].is_boolean())
				return ProcessError(request, "invalid_request", "Memory detail references must be boolean.");
			const bool detail_references = request.value("detailReferences", false);
			if (requested_budget < 512 || requested_budget > 65536)
				return ProcessError(request, "invalid_request", "The memory budget must be between 512 and 65536 bytes.");
			std::vector<std::filesystem::path> files;
			for (const std::string& category : uam::memory::SupportedCategories())
			{
				const std::filesystem::path directory = workspace / ".UAM" / category;
				const std::filesystem::path native_directory = FileSystemPath(directory);
				std::error_code error;
				if (!std::filesystem::exists(native_directory, error) && !error) continue;
				if (error || !std::filesystem::is_directory(native_directory, error))
					return ProcessError(request, "read_failed", "Remote project memory cannot be opened.");
				std::filesystem::directory_iterator iterator(native_directory, error);
				for (; !error && iterator != std::filesystem::directory_iterator{}; iterator.increment(error))
				{
					if (iterator->path().extension() != ".md") continue;
					// The memory list leaves such a file out too: nothing can name it in an answer.
					if (!uam::paths::ValidUtf8PathString(iterator->path().filename())) continue;
					if (files.size() == 200) return ProcessError(request, "too_large", "Remote project memory contains more than 200 files.");
					files.push_back(directory / iterator->path().filename()); // Keep the caller's spelling for references.
				}
				if (error) return ProcessError(request, "read_failed", "Remote project memory cannot be listed.");
			}
			std::ranges::sort(files);
			// A link above the workspace is the user's own path, so read through the real one; context.read still refuses links inside it.
			std::error_code resolved_error;
			const std::filesystem::path resolved_workspace = std::filesystem::canonical(FileSystemPath(workspace), resolved_error);
			std::string text;
			std::vector<std::pair<std::string, std::string>> rows;
			std::size_t fact_bytes = 0;
			for (const std::filesystem::path& file : files)
			{
				const std::filesystem::path read_path = resolved_error ? file : resolved_workspace / file.lexically_relative(workspace);
				const nlohmann::json response = HandleProcessRequest({{"id", request["id"]}, {"type", "context.read"}, {"path", uam::paths::Utf8PathString(read_path)}});
				// Its path and size passed; damaged text shows a replacement mark here as it does in the memory list.
				const bool damaged_text = !response.value("ok", false) && response["error"].value("code", "") == "invalid_text";
				if (!response.value("ok", false) && !damaged_text) return response;
				std::istringstream content(damaged_text ? uam::io::ReadTextFile(FileSystemPath(read_path)) : response["result"].value("text", ""));
				const std::string preview = WithValidUtf8(uam::memory::ReadFactPreview(content)).get<std::string>();
				if (preview.empty() || preview.find('\0') != std::string::npos) continue;
				std::string row = "- " + preview;
				const std::string path = uam::paths::Utf8PathString(file);
				if (fact_bytes + row.size() + 1 > static_cast<std::size_t>(requested_budget)) break;
				fact_bytes += row.size() + 1;
				const bool reference_allowed = detail_references && uam::provider_setup::NoSymlinks(read_path) &&
				    uam::memory::IsSafeDetailReference(path);
				rows.emplace_back(std::move(row), reference_allowed ? " [details: " + path + "]" : "");
			}
			std::size_t remaining = static_cast<std::size_t>(requested_budget) - fact_bytes;
			for (const auto& [row, reference] : rows)
			{
				text += row;
				if (reference.size() <= remaining) { text += reference; remaining -= reference.size(); }
				text += '\n';
			}
			return ProcessSuccess(request, {{"text", text}});
		}
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
		if (type == "opencode.terminal.observe")
		{
			// The random credential is delivered only to this TUI through its private launch channel.
			// This endpoint exposes bounded read-only routes; ACP mutation authority remains separate.
			if (!request.contains("port") || !request["port"].is_number_integer() ||
			    !request.contains("token") || !request["token"].is_string() ||
			    !request.contains("workspace") || !request["workspace"].is_string() ||
			    !request.contains("operation") || !request["operation"].is_object())
				return ProcessError(request, "invalid_request", "A private native terminal observation is required.");
			const std::string workspace = request["workspace"].get<std::string>();
			const nlohmann::json operation = request["operation"];
			if (!operation.contains("operation") || !operation["operation"].is_string() ||
			    !IsBoundedText(workspace, kMaxWorkingDirectoryBytes) || !paths::PathFromUtf8(workspace).is_absolute())
				return ProcessError(request, "invalid_request", "An absolute bounded terminal workspace is required.");
			const std::string kind = operation["operation"].get<std::string>();
			if (kind != "session" && kind != "status" && kind != "messages")
				return ProcessError(request, "unsupported_operation", "Terminal observation only permits native read operations.");
			const auto port = request["port"].get<std::int64_t>();
			if (port < 1024 || port > 65535) return ProcessError(request, "invalid_request", "The native terminal port is invalid.");
			const opencode_native::Endpoint endpoint{static_cast<int>(port), request["token"].get<std::string>()};
			if (!opencode_native::ValidEndpoint(endpoint)) return ProcessError(request, "invalid_request", "The native terminal authority is invalid.");
			state_lock.unlock();
			nlohmann::json result;
			std::string error;
			if (!opencode_native::Query(ProcessService(), endpoint, workspace, operation, result, error))
				return ProcessError(request, "native_observation_unavailable", error);
			return ProcessSuccess(request, std::move(result));
		}
#endif
		if (type == "workspace.file.read" || type == "workspace.attachment.read")
		{
			const bool attachment = type == "workspace.attachment.read";
			state_lock.unlock();
			if (!request.contains("workspace") || !request["workspace"].is_string() ||
			    !request.contains("path") || !request["path"].is_string() ||
			    !IsBoundedText(request["workspace"].get_ref<const std::string&>(), kMaxWorkingDirectoryBytes) ||
			    !IsBoundedText(request["path"].get_ref<const std::string&>(), 16384))
				return ProcessError(request, "invalid_request", "Choose a bounded workspace file path.");
			const uam::workspace_files::TextFile file = uam::workspace_files::Read(
			    uam::paths::PathFromUtf8(request["workspace"].get_ref<const std::string&>()), request["path"].get_ref<const std::string&>(), attachment);
			if (!file.ok) return ProcessError(request, "file_preview_failed", file.error);
			if (request.contains("offset") && (!request["offset"].is_number_integer() ||
			    request["offset"].get<std::int64_t>() < 0 || request["offset"].get<std::int64_t>() > static_cast<std::int64_t>(file.text.size())))
				return ProcessError(request, "invalid_request", "The file preview offset is invalid.");
			const std::size_t offset = request.value("offset", std::size_t{0});
			const std::string fingerprint = uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(file.text));
			if (request.contains("fingerprint") && (!request["fingerprint"].is_string() || request["fingerprint"] != fingerprint))
				return ProcessError(request, "file_preview_changed", "The file changed while loading.");
			// Base64 chunks stay inside the existing frame limit, even for JSON-escaped source text.
			const std::string_view chunk(file.text.data() + offset, std::min<std::size_t>(512 * 1024, file.text.size() - offset));
			return ProcessSuccess(request, {{"dataBase64", uam::base64::Encode(chunk)}, {"path", file.path},
			    {"offset", offset}, {"totalBytes", file.text.size()}, {"fingerprint", fingerprint}});
		}
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		if (type == "provider.history.children")
		{
			const std::string provider = native_history::String(request, "providerId");
			const std::string session = native_history::String(request, "sessionId");
			const std::string workspace = native_history::String(request, "workspace");
			if (provider == uam::provider_ids::kExcludedCliProviderId || provider != uam::provider_ids::kGeminiCli || !native_history::SafeId(session) || !IsBoundedText(workspace, kMaxWorkingDirectoryBytes) ||
			    !execution_hosts::IsAbsoluteRemotePath(native_history::Platform(), workspace))
				return ProcessError(request, "invalid_request", "The native child listing request is invalid.");
			state_lock.unlock();
			native_history::GeminiChildListing listing;
			std::string list_error;
			bool ok = false;
			try { ok = native_history::ListGeminiChildren(session, workspace, listing, list_error, {}, native_history::kMaxSnapshotBytes); }
			catch (const std::exception&) { list_error = "The native child journals could not be read safely."; }
			if (!ok) return ProcessError(request, "history_unavailable", list_error);
			nlohmann::json children = nlohmann::json::array();
			for (const auto& child : listing.children)
				children.push_back({{"agentId", child.agent_id}, {"preview", child.preview}, {"startedAt", child.started_at}, {"updatedAt", child.updated_at}, {"messages", child.messages}});
			return ProcessSuccess(request, {{"providerId", provider}, {"sessionId", session}, {"workspace", workspace}, {"children", std::move(children)},
			    {"unreadable", listing.unreadable}, {"truncated", listing.truncated}});
		}
#endif

		if (type == "provider.history.sessions")
		{
			const std::string provider = native_history::String(request, "providerId");
			const std::string workspace = native_history::String(request, "workspace");
			if (provider == uam::provider_ids::kExcludedCliProviderId || (provider != uam::provider_ids::kClaudeCli && provider != uam::provider_ids::kCopilotCli && provider != uam::provider_ids::kGeminiCli) ||
			    !IsBoundedText(workspace, kMaxWorkingDirectoryBytes) || !execution_hosts::IsAbsoluteRemotePath(native_history::Platform(), workspace))
				return ProcessError(request, "invalid_request", "The native session listing request is invalid.");
			state_lock.unlock();
			native_history::SessionListing listing;
			std::string list_error;
			bool ok = false;
			// This connection answers one request at a time and has no cancel request, so the listing ends on its own
			// deadline, inside the desktop's wait; past it the reply is the partial list, marked truncated.
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(native_history::kSessionListingSeconds);
			try { ok = native_history::ListSessions(provider, workspace, listing, list_error, {}, deadline); }
			catch (const std::exception&) { list_error = "The native sessions could not be listed safely."; }
			if (!ok) return ProcessError(request, "history_unavailable", list_error);
			return ProcessSuccess(request, {{"providerId", provider}, {"workspace", workspace}, {"sessions", listing.session_ids}, {"changedAt", listing.changed_at}, {"truncated", listing.truncated}});
		}

		if (type == "provider.history.read" || type == "provider.history.release")
		{
			const std::string provider = native_history::String(request, "providerId");
			const std::string session = native_history::String(request, "sessionId");
			const std::string agent = native_history::String(request, "agentId");
			const std::string workspace = native_history::String(request, "workspace");
			std::string token = native_history::String(request, "snapshotId");
			const bool existing_snapshot = !token.empty();
			// The excluded-provider placeholder equals every excluded provider's id, so it is never a valid request.
			if (provider == uam::provider_ids::kExcludedCliProviderId || (provider != uam::provider_ids::kClaudeCli && provider != uam::provider_ids::kCopilotCli && provider != uam::provider_ids::kGeminiCli) ||
			    !native_history::SafeId(session) || (!agent.empty() && (!native_history::SafeId(agent) || (provider != uam::provider_ids::kClaudeCli && provider != uam::provider_ids::kGeminiCli))) || !IsBoundedText(workspace, kMaxWorkingDirectoryBytes) ||
			    !execution_hosts::IsAbsoluteRemotePath(native_history::Platform(), workspace) ||
			    (!token.empty() && !native_history::SafeId(token)))
				return ProcessError(request, "invalid_request", "An exact provider, native session and workspace are required.");
			std::shared_ptr<native_history::Snapshot> snapshot;
			if (!token.empty())
			{
				const auto found = m_nativeHistorySnapshots.find(token);
				if (found == m_nativeHistorySnapshots.end()) return ProcessError(request, "snapshot_expired", "The native history snapshot expired; refresh to retry.");
				snapshot = found->second;
				if (snapshot->provider != provider || snapshot->session_id != session || snapshot->agent_id != agent || !native_history::SameWorkspace(snapshot->workspace, workspace))
					return ProcessError(request, "identity_mismatch", "Native history snapshot ownership does not match.");
			}
			if (type == "provider.history.release")
			{
				if (snapshot) m_nativeHistorySnapshots.erase(token);
				return ProcessSuccess(request, {{"released", true}});
			}
			const auto offset_field = request.find("offset");
			if (offset_field == request.end() || !offset_field->is_number_integer() || *offset_field < 0 || *offset_field > native_history::kMaxSnapshotBytes)
				return ProcessError(request, "invalid_request", "A bounded native history offset is required.");
			const std::size_t offset = offset_field->get<std::size_t>();
			if (!snapshot)
			{
				if (offset != 0 || !native_history::String(request, "fingerprint").empty()) return ProcessError(request, "invalid_request", "A new native snapshot starts at offset zero.");
				if (m_nativeHistorySnapshots.size() >= native_history::kMaxSnapshots) return ProcessError(request, "history_busy", "Two native history reads are already running; retry shortly.");
				token = ProcessService().GenerateUuid();
				if (!native_history::SafeId(token)) return ProcessError(request, "snapshot_failed", "Could not allocate a native history snapshot.");
				snapshot = std::make_shared<native_history::Snapshot>();
				snapshot->provider = provider; snapshot->session_id = session; snapshot->agent_id = agent; snapshot->workspace = workspace;
				snapshot->expires = std::chrono::steady_clock::now() + std::chrono::seconds(60);
				m_nativeHistorySnapshots.emplace(token, snapshot);
				state_lock.unlock();
				native_history::Snapshot loaded;
				std::string load_error;
				bool ok = false;
				try { ok = native_history::Load(provider, session, workspace, loaded, load_error, agent); }
				catch (const std::exception&) { load_error = "The native transcript could not be read safely."; }
				state_lock.lock();
				const auto reserved = m_nativeHistorySnapshots.find(token);
				if (!ok || reserved == m_nativeHistorySnapshots.end() || reserved->second != snapshot)
				{
					m_nativeHistorySnapshots.erase(token);
					return ProcessError(request, "history_unavailable", load_error.empty() ? "The native snapshot expired while loading." : load_error);
				}
				loaded.expires = std::chrono::steady_clock::now() + std::chrono::seconds(60);
				*snapshot = std::move(loaded);
			}
			if (!snapshot->ready || offset > snapshot->text.size() ||
			    (existing_snapshot && native_history::String(request, "fingerprint") != snapshot->fingerprint))
				return ProcessError(request, "snapshot_changed", "The native history snapshot identity or offset changed.");
			const std::size_t count = std::min(native_history::kChunkBytes, snapshot->text.size() - offset);
			return ProcessSuccess(request, {{"providerId", provider}, {"sessionId", session}, {"agentId", agent}, {"workspace", snapshot->workspace},
			    {"snapshotId", token}, {"fingerprint", snapshot->fingerprint}, {"offset", offset}, {"totalBytes", snapshot->text.size()},
			    {"data", base64::Encode(std::string_view(snapshot->text).substr(offset, count))},
			    {"workspaceYaml", offset == 0 ? WithValidUtf8(snapshot->workspace_yaml) : nlohmann::json(std::string{})}});
		}
		if (type == "context.read")
		{
			state_lock.unlock();
			if (!request.contains("path") || !request["path"].is_string())
				return ProcessError(request, "invalid_request", "An absolute context file path is required.");
			const std::string path_text = request["path"].get<std::string>();
			std::filesystem::path path = uam::paths::PathFromUtf8(path_text);
			if (!IsBoundedText(path_text, kMaxWorkingDirectoryBytes) || !path.is_absolute())
				return ProcessError(request, "invalid_request", "An absolute bounded context file path is required.");
			std::error_code error;
			const std::filesystem::path requested_path = path;
			const bool linked_ancestors = request.value("allowLinkedAncestors", false);
			const auto problem = [&]
			{
				constexpr uam::provider_setup::ResourceUse use{"This file", "Restore it on the host, or change its path in UAM."};
				return linked_ancestors ? uam::provider_setup::PathProblemBehindLinkedParent(requested_path, use) : uam::provider_setup::PathProblem(path, use);
			};
			// Host instruction files may sit behind a link above them; the file itself must still not be a link.
			if (linked_ancestors)
			{
				std::error_code resolve_error;
				const std::filesystem::path parent = std::filesystem::canonical(FileSystemPath(path.parent_path()), resolve_error);
				if (!resolve_error) path = parent / path.filename();
			}
			// Begin with the complete root so drive-relative and incomplete UNC names are never probed.
			std::filesystem::path ancestor = path.root_path();
			for (const std::filesystem::path& part : path.relative_path())
			{
				ancestor /= part;
				if (std::filesystem::is_symlink(std::filesystem::symlink_status(FileSystemPath(ancestor), error)))
					return ProcessError(request, "unsafe_path", problem());
				if (error == std::errc::no_such_file_or_directory) return ProcessError(request, "not_found", problem());
				if (error) return ProcessError(request, "read_failed", problem());
			}
			const std::filesystem::path native_path = FileSystemPath(path);
			if (!std::filesystem::is_regular_file(native_path, error) || error)
				return ProcessError(request, "not_found", problem());
			const std::uintmax_t size = std::filesystem::file_size(native_path, error);
			if (error) return ProcessError(request, "read_failed", problem());
			if (size > 256 * 1024)
				return ProcessError(request, "too_large", "This file is larger than 256 KiB: " + uam::paths::Utf8PathString(requested_path) + ". Shorten it, then try again.");
			std::ifstream input(native_path, std::ios::binary);
			std::string text(static_cast<std::size_t>(size), '\0');
			if (!input) return ProcessError(request, "read_failed", problem());
			if ((size != 0 && !input.read(text.data(), static_cast<std::streamsize>(size))) || input.peek() != std::char_traits<char>::eof())
				return ProcessError(request, "read_failed", "This file changed while UAM was reading it: " + uam::paths::Utf8PathString(requested_path) + ". Try again.");
			if (text.find('\0') != std::string::npos)
				return ProcessError(request, "invalid_text", "Context files must contain text without NUL bytes.");
			try { (void)nlohmann::json(text).dump(); }
			catch (const nlohmann::json::exception&)
			{ return ProcessError(request, "invalid_text", "Context files must contain valid UTF-8 text."); }
			return ProcessSuccess(request, {{"text", text}});
		}
		if (type == "directory.list")
		{
			state_lock.unlock();
			if (!request.contains("path") || !request["path"].is_string())
				return ProcessError(request, "invalid_request", "An absolute directory path is required.");
			const std::string path_text = request["path"].get<std::string>();
			const std::filesystem::path requested = path_text.empty()
			    ? uam::env::GetUserHomePath().value_or(std::filesystem::path{})
			    : uam::paths::PathFromUtf8(path_text);
			const std::string resolved_path = uam::paths::Utf8PathString(requested);
			if (!IsBoundedText(path_text, kMaxWorkingDirectoryBytes, true) ||
			    !IsBoundedText(resolved_path, kMaxWorkingDirectoryBytes) || !requested.is_absolute())
				return ProcessError(request, "invalid_request", "An absolute bounded directory path is required.");

			std::error_code error;
			const std::filesystem::file_status status = std::filesystem::status(requested, error);
			if (error == std::errc::permission_denied)
				return ProcessError(request, "permission_denied", "Permission denied while opening the remote directory.");
			if (error || !std::filesystem::exists(status))
				return ProcessError(request, "not_found", "The remote directory does not exist.");
			if (!std::filesystem::is_directory(status))
				return ProcessError(request, "not_directory", "The selected remote path is not a directory.");

			std::filesystem::path directory = requested.lexically_normal();
			// "/srv/x/" normalizes to itself; drop the trailing separator so the directory and its parent are distinct.
			if (directory.has_relative_path() && directory.filename().empty()) directory = directory.parent_path();
			std::vector<std::pair<std::string, std::string>> directories;
			bool truncated = false;
			std::filesystem::directory_iterator iterator(directory, error);
			if (error == std::errc::permission_denied)
				return ProcessError(request, "permission_denied", "Permission denied while listing the remote directory.");
			if (error)
				return ProcessError(request, "list_failed", "The remote directory could not be listed.");
			const std::filesystem::directory_iterator end;
			for (; iterator != end && !error; iterator.increment(error))
			{
				const std::filesystem::directory_entry& entry = *iterator;
				std::error_code entry_error;
				if (!entry.is_directory(entry_error) || entry_error) continue;
				std::optional<std::string> name = uam::paths::ValidUtf8PathString(entry.path().filename());
				if (!name) continue; // It could not be shown or opened again, and must not cost the listing.
				if (directories.size() == kMaxListedDirectories)
				{
					truncated = true;
					break;
				}
				directories.emplace_back(std::move(*name),
				                         uam::paths::Utf8PathString(entry.path().lexically_normal()));
			}
			if (error == std::errc::permission_denied)
				return ProcessError(request, "permission_denied", "Permission denied while listing the remote directory.");
			if (error)
				return ProcessError(request, "list_failed", "The remote directory could not be listed.");
			std::ranges::sort(directories, [](const auto& left, const auto& right)
			{ return left.first < right.first; });
			nlohmann::json entries = nlohmann::json::array();
			for (const auto& [name, path] : directories)
				entries.push_back({{"name", name}, {"path", path}});
			const std::filesystem::path parent = directory.parent_path();
			return ProcessSuccess(request,
			                      {{"directory", uam::paths::Utf8PathString(directory)},
			                       {"parentDirectory", parent == directory
			                                               ? ""
			                                               : uam::paths::Utf8PathString(parent)},
			                       {"directories", std::move(entries)},
			                       {"truncated", truncated}});
		}
		if (type == "configuration.location")
		{
			if (!request.contains("workspace") || !request["workspace"].is_string() || !request.contains("digest") || !request["digest"].is_string() ||
			    !request.contains("preferWorkspace") || !request["preferWorkspace"].is_boolean() ||
			    !IsBoundedText(request["workspace"].get_ref<const std::string&>(), kMaxWorkingDirectoryBytes) || !uam::paths::PathFromUtf8(request["workspace"].get<std::string>()).is_absolute())
				return ProcessError(request, "invalid_request", "The launch setup location request is invalid.");
			state_lock.unlock();
			std::filesystem::path directory;
			std::string error;
			if (!uam::provider_setup::ResolveConfigurationLocation(uam::paths::PathFromUtf8(request["workspace"].get<std::string>()), request["digest"].get<std::string>(), request["preferWorkspace"].get<bool>(), directory, error))
				return ProcessError(request, "configuration_failed", error);
			return ProcessSuccess(request, {{"directory", uam::paths::Utf8PathString(directory)}});
		}
		if (type == "configuration.prepare")
		{
			if (!request.contains("directory") || !request["directory"].is_string() || !request.contains("manifest"))
				return ProcessError(request, "invalid_request", "Central resource request is invalid.");
			const std::filesystem::path directory = uam::paths::PathFromUtf8(request["directory"].get<std::string>());
			if ((directory.parent_path().filename() != "provider-setup" || directory.parent_path().parent_path().filename() != ".UAM") && !uam::provider_setup::IsHelperOwnedResource(directory))
				return ProcessError(request, "invalid_request", "Central resources must use the workspace's managed folder.");
			std::string error;
			std::vector<std::string> missing;
			if (!uam::provider_setup::Prepare(directory, request["manifest"], missing, error))
				return ProcessError(request, "configuration_failed", error);
			return ProcessSuccess(request, {{"missing", missing}});
		}
		if (type == "context.location")
		{
			const std::string directory_text = request.value("directory", "");
			const std::filesystem::path directory = uam::paths::PathFromUtf8(directory_text);
			const std::string token = uam::paths::Utf8PathString(directory.filename());
			if (!IsBoundedText(directory_text, kMaxWorkingDirectoryBytes) || !directory.is_absolute() || token.size() != 16 ||
			    directory.parent_path().filename() != "context" || directory.parent_path().parent_path().filename() != ".UAM" ||
			    !std::ranges::all_of(token, [](unsigned char c) { return std::isxdigit(c) != 0; }))
				return ProcessError(request, "invalid_request", "The provider context directory is invalid.");
			state_lock.unlock();
			std::filesystem::path chosen;
			std::string error;
			if (!uam::provider_setup::ResolveContextLocation(directory, chosen, error)) return ProcessError(request, "context_cleanup_pending", error);
			return ProcessSuccess(request, {{"directory", uam::paths::Utf8PathString(chosen)}});
		}
		if (type == "context.prepare" || type == "context.remove")
		{
			const std::string directory_text = request.value("directory", "");
			const std::filesystem::path directory = uam::paths::PathFromUtf8(directory_text);
			const std::string token = uam::paths::Utf8PathString(directory.filename());
			if (!IsBoundedText(directory_text, kMaxWorkingDirectoryBytes) || !directory.is_absolute() || token.size() != 16 ||
			    directory.parent_path().filename() != "context" || directory.parent_path().parent_path().filename() != ".UAM" ||
			    !std::ranges::all_of(token, [](unsigned char c) { return std::isxdigit(c) != 0; }))
				return ProcessError(request, "invalid_request", "The provider context directory is invalid.");
			state_lock.unlock();
			std::string error;
			bool completed = true;
			if (type == "context.prepare") completed = uam::provider_native_context::PrepareOwnedContext(directory, error);
			else
			{
				// Saved cleanup records the workspace path; the context may also be in the helper's folder.
				std::filesystem::path helper_context_root;
				std::string helper_context_error;
				std::error_code location_error;
				const bool helper_has_copy = uam::provider_setup::HelperContextRoot(helper_context_root, helper_context_error) && std::filesystem::exists(helper_context_root / directory.filename(), location_error);
				if (helper_has_copy) completed = uam::provider_native_context::RemoveOwnedContext(helper_context_root / directory.filename(), true, error);
				if (completed && (!helper_has_copy || std::filesystem::exists(directory, location_error)))
					completed = uam::provider_native_context::RemoveOwnedContext(directory, true, error);
			}
			if (!completed) return ProcessError(request, "context_cleanup_pending", error.empty() ? "Provider context storage is unavailable." : error);
			return ProcessSuccess(request, nlohmann::json::object());
		}
		if (type.starts_with("file."))
		{
			if (!request.contains("uploadId") || !request["uploadId"].is_string() ||
			    !IsSessionId(request["uploadId"].get_ref<const std::string&>()))
				return ProcessError(request, "invalid_request",
				                    "A portable bounded uploadId is required.");
			const std::string upload_id = request["uploadId"].get<std::string>();
			if (type == "file.copy")
			{
				if (!request.contains("sourcePath") || !request["sourcePath"].is_string() ||
				    !request.contains("targetPath") || !request["targetPath"].is_string())
					return ProcessError(request, "invalid_request", "Source and target file paths are required.");
				const std::string source_text = request["sourcePath"].get<std::string>();
				const std::string target_text = request["targetPath"].get<std::string>();
				const std::filesystem::path source = uam::paths::PathFromUtf8(source_text);
				const std::filesystem::path target = uam::paths::PathFromUtf8(target_text);
				if (!IsBoundedText(source_text, kMaxWorkingDirectoryBytes) ||
				    !IsBoundedText(target_text, kMaxWorkingDirectoryBytes) ||
				    !source.is_absolute() || !target.is_absolute())
					return ProcessError(request, "invalid_request", "The source or target file path is invalid.");
				state_lock.unlock();
				std::error_code error;
				if (!std::filesystem::is_regular_file(source, error) || error)
					return ProcessError(request, "not_found", "The source file does not exist.");
				const auto options = request.value("overwrite", false)
				    ? std::filesystem::copy_options::overwrite_existing
				    : std::filesystem::copy_options::none;
				// Git compares file times with its index's own time, so a copied index must keep it.
				const std::filesystem::file_time_type written = std::filesystem::last_write_time(source, error);
				if (error || !std::filesystem::copy_file(source, target, options, error) || error)
					return ProcessError(request, "copy_failed", "The file could not be copied.");
				std::filesystem::last_write_time(target, written, error);
				if (error) return ProcessError(request, "copy_failed", "The file could not be copied.");
				return ProcessSuccess(request, {{"path", target_text}});
			}
			if (type == "file.remove")
			{
				if (!request.contains("path") || !request["path"].is_string())
					return ProcessError(request, "invalid_request", "A file path is required.");
				const std::string path_text = request["path"].get<std::string>();
				const std::filesystem::path path = uam::paths::PathFromUtf8(path_text);
				if (!IsBoundedText(path_text, kMaxWorkingDirectoryBytes) || !path.is_absolute())
					return ProcessError(request, "invalid_request", "The file path is invalid.");
				state_lock.unlock();
				std::error_code error;
				if (!std::filesystem::is_regular_file(path, error) || error ||
				    !std::filesystem::remove(path, error) || error)
					return ProcessError(request, "remove_failed", "The staged file could not be removed.");
				return ProcessSuccess(request, nlohmann::json::object());
			}
			if (type == "file.sweepChatAttachments")
			{
				// Only `<workspace>/.UAM/attachments/<chat id>`: its regular files except `keep`, then the folder once empty.
				if (!request.contains("path") || !request["path"].is_string() || !request.contains("keep") || !request["keep"].is_array() || request["keep"].size() > 4096)
					return ProcessError(request, "invalid_request", "A chat attachment folder and its kept names are required.");
				const std::string path_text = request["path"].get<std::string>();
				const std::filesystem::path folder = uam::paths::PathFromUtf8(path_text);
				std::set<std::string> keep;
				for (const nlohmann::json& name : request["keep"])
				{
					if (!name.is_string() || !IsBoundedText(name.get_ref<const std::string&>(), 1024)) return ProcessError(request, "invalid_request", "A kept attachment name is invalid.");
					keep.insert(name.get<std::string>());
				}
				if (!IsBoundedText(path_text, kMaxWorkingDirectoryBytes) || !uam::staged_attachment_folder::IsChatFolder(folder))
					return ProcessError(request, "invalid_request", "Only a chat's own attachment folder can be swept.");
				state_lock.unlock();
				std::size_t left = 0;
				if (!uam::staged_attachment_folder::Sweep(folder, keep, left))
					return ProcessError(request, "sweep_failed", "The chat's attachment folder could not be read.");
				return ProcessSuccess(request, {{"left", left}});
			}
			if (type == "file.begin")
			{
				if (m_uploads.contains(upload_id))
					return ProcessError(request, "upload_exists",
					                    "An upload already uses this uploadId.");
				if (!request.contains("path") || !request["path"].is_string() ||
				    !request.contains("size") ||
				    (!request["size"].is_number_unsigned() &&
				     (!request["size"].is_number_integer() ||
				      request["size"].get<std::int64_t>() < 0)) ||
				    !request.contains("digest") || !request["digest"].is_string())
					return ProcessError(request, "invalid_request",
					                    "Upload path, size, and digest are required.");
				const std::string path_text = request["path"].get<std::string>();
				const std::uintmax_t size = request["size"].is_number_unsigned()
				    ? request["size"].get<std::uintmax_t>()
				    : static_cast<std::uintmax_t>(request["size"].get<std::int64_t>());
				const std::string digest = request["digest"].get<std::string>();
				const std::filesystem::path target = uam::paths::PathFromUtf8(path_text);
				if (!IsBoundedText(path_text, kMaxWorkingDirectoryBytes) || !target.is_absolute() ||
				    size > kMaxUploadBytes || digest.size() != 16 ||
				    !std::ranges::all_of(digest, [](unsigned char character)
				    { return std::isxdigit(character) != 0 && !std::isupper(character); }))
					return ProcessError(request, "invalid_request", "Upload metadata is invalid.");
				auto upload = std::make_shared<Upload>();
				upload->target = target;
				upload->temporary = target.parent_path() / (".uam-upload-" + upload_id + ".tmp");
				upload->expected_size = size;
				upload->digest = uam::hashing::kFnv1a64OffsetBasis;
				upload->expected_digest = digest;
				std::unique_lock upload_lock(upload->mutex);
				m_uploads.emplace(upload_id, upload);
				state_lock.unlock();
				const auto abandon_upload = [&upload, &upload_lock, &upload_id, this]
				{
					std::error_code remove_error;
					std::filesystem::remove(upload->temporary, remove_error);
					upload->state = Upload::State::Finished;
					upload_lock.unlock();
					std::scoped_lock lock(m_stateMutex);
					const auto found = m_uploads.find(upload_id);
					if (found != m_uploads.end() && found->second == upload)
						m_uploads.erase(found);
				};
				std::error_code error;
				std::filesystem::create_directories(target.parent_path(), error);
				if (error || std::filesystem::exists(target, error) || error)
				{
					abandon_upload();
					return ProcessError(request, "target_unavailable",
					                    "The upload target already exists or cannot be created.");
				}
				// Refuse before the first byte rather than fill the disk and fail at the end. An unreadable figure does not block.
				const std::filesystem::space_info space = std::filesystem::space(target.parent_path(), error);
				if (!error && space.available != static_cast<std::uintmax_t>(-1) && space.available < size)
				{
					abandon_upload();
					return ProcessError(request, "insufficient_space",
					                    "The host does not have enough free space for this file.");
				}
				error.clear();
				std::ofstream stream(upload->temporary, std::ios::binary | std::ios::trunc);
				if (!stream)
				{
					abandon_upload();
					return ProcessError(request, "target_unavailable",
					                    "The upload temporary file could not be created.");
				}
				std::filesystem::permissions(
				    upload->temporary, std::filesystem::perms::owner_read |
				                   std::filesystem::perms::owner_write,
				    std::filesystem::perm_options::replace, error);
				upload->state = Upload::State::Active;
				upload->last_activity_ms = LeaseClockMilliseconds();
				return ProcessSuccess(request, {{"uploadId", upload_id}});
			}
			const auto found = m_uploads.find(upload_id);
			if (found == m_uploads.end())
				return ProcessError(request, "upload_not_found", "The upload does not exist.");
			const std::shared_ptr<Upload> upload_pointer = found->second;
			Upload& upload = *upload_pointer;
			std::unique_lock upload_lock(upload.mutex);
			if (upload.state == Upload::State::Starting)
				return ProcessError(request, "upload_starting", "The upload is still starting.");
			if (upload.state != Upload::State::Active)
				return ProcessError(request, "upload_finished", "The upload is already finishing or finished.");
			const auto finish_upload = [&upload, &upload_lock, &upload_id, &upload_pointer, this]
			{
				upload.state = Upload::State::Finished;
				upload_lock.unlock();
				std::scoped_lock lock(m_stateMutex);
				const auto current = m_uploads.find(upload_id);
				if (current != m_uploads.end() && current->second == upload_pointer)
					m_uploads.erase(current);
			};
			if (type == "file.abort")
			{
				upload.state = Upload::State::Finishing;
				state_lock.unlock();
				std::error_code error;
				std::filesystem::remove(upload.temporary, error);
				if (error)
				{
					upload.state = Upload::State::Active;
					return ProcessError(request, "abort_failed", "Upload temporary data could not be removed.");
				}
				finish_upload();
				return ProcessSuccess(request, nlohmann::json::object());
			}
			if (type == "file.commit")
			{
				if (upload.received_size != upload.expected_size ||
				    uam::hashing::Hex64Padded(upload.digest) != upload.expected_digest)
					return ProcessError(request, "digest_mismatch",
					                    "Upload size or digest verification failed.");
				upload.state = Upload::State::Finishing;
				state_lock.unlock();
				std::error_code error;
				std::filesystem::rename(upload.temporary, upload.target, error);
				if (error)
				{
					upload.state = Upload::State::Active;
					return ProcessError(request, "commit_failed", "Upload could not be committed.");
				}
				const std::string path = uam::paths::Utf8PathString(upload.target);
				// The published file's size as the host's filesystem reports it, for the desktop to confirm.
				const std::uintmax_t published_size = std::filesystem::file_size(upload.target, error);
				finish_upload();
				if (error) return ProcessSuccess(request, {{"path", path}});
				return ProcessSuccess(request, {{"path", path}, {"size", published_size}});
			}
			state_lock.unlock();
			if (type == "file.write")
			{
				if (!request.contains("dataBase64") || !request["dataBase64"].is_string())
					return ProcessError(request, "invalid_request", "dataBase64 is required.");
				std::string decoded;
				if (!uam::base64::Decode(request["dataBase64"].get_ref<const std::string&>(), decoded) ||
				    decoded.size() > kMaxWriteBytes ||
				    decoded.size() > upload.expected_size - upload.received_size)
					return ProcessError(request, "invalid_request", "Upload data is invalid or too large.");
				std::ofstream stream(upload.temporary, std::ios::binary | std::ios::app);
				stream.write(decoded.data(), static_cast<std::streamsize>(decoded.size()));
				if (!stream)
					return ProcessError(request, "write_failed", "Upload data could not be written.");
				uam::hashing::UpdateFnv1a64(upload.digest,
				    reinterpret_cast<const unsigned char*>(decoded.data()), decoded.size());
				upload.received_size += decoded.size();
				upload.last_activity_ms = LeaseClockMilliseconds();
				return ProcessSuccess(request, {{"acceptedBytes", decoded.size()}});
			}
			return ProcessError(request, "unsupported_request", "Unknown runner file request.");
		}
		if (type.starts_with("channel."))
		{
			if (!request.contains("channelId") || !request["channelId"].is_string() ||
			    !IsSessionId(request["channelId"].get_ref<const std::string&>()))
				return ProcessError(request, "invalid_request",
				                    "A portable bounded channelId is required.");
			const std::string channel_id = request["channelId"].get<std::string>();
			if (type == "channel.open")
			{
				if (request.contains("leaseMs") && !request["leaseMs"].is_number_integer())
					return ProcessError(request, "invalid_request", "The channel lease must be an integer.");
				const std::int64_t lease_ms = request.value("leaseMs", std::int64_t{0});
				if (lease_ms < 0 || lease_ms > 60000)
					return ProcessError(request, "invalid_request", "The channel lease must be between 0 and 60000 milliseconds.");
				const bool attached = m_channels.contains(channel_id);
				if ((lease_ms != 0 && request.value("attachIfExists", false)) ||
				    (attached && (lease_ms != 0 || m_channels.at(channel_id).expires_at_ms != 0)))
					return ProcessError(request, "channel_exists", "Leased channel IDs cannot be attached or reopened.");
				if (lease_ms != 0 && std::count_if(m_channels.begin(), m_channels.end(),
				    [](const std::pair<const std::string, Channel>& entry) { return entry.second.expires_at_ms != 0; }) >= 64)
					return ProcessError(request, "channel_full", "The leased channel limit was reached.");
				if (attached && !request.value("attachIfExists", false))
					return ProcessError(request, "channel_exists",
					                    "A runner channel already uses this channelId.");
				if (request.contains("desktopEpoch") && (!request["desktopEpoch"].is_string() || !IsSessionId(request["desktopEpoch"].get_ref<const std::string&>())))
					return ProcessError(request, "invalid_request", "The desktop epoch is invalid.");
				const std::pair<std::unordered_map<std::string, Channel>::iterator, bool> opened = m_channels.try_emplace(channel_id);
				const std::unordered_map<std::string, Channel>::iterator channel = opened.first;
				if (lease_ms != 0) channel->second.expires_at_ms = LeaseClockMilliseconds() + lease_ms;
				Channel& state = channel->second;
				if (opened.second) state.desktop_seen_ms = LeaseClockMilliseconds();
				const auto drop_undelivered = [&state]
				{
					state.remote_to_desktop.base_cursor += state.remote_to_desktop.bytes.size();
					state.remote_to_desktop.bytes.clear();
				};
				if (request.value("fenceDesktop", false))
				{
					// The shim reported its waiting calls as failed: nothing it sent may reach a desktop afterwards.
					drop_undelivered();
					// Only a desktop that names its tool server can clear a fence. One that never named one (from before
					// desktop epochs) is not fenced, or it would be refused until restarted; dropping its unread calls is
					// enough, and any desktop that does name a server replaces it anyway.
					state.desktop_fenced = !state.desktop_epoch.empty();
				}
				if (request.contains("desktopEpoch"))
				{
					const std::string& epoch = request["desktopEpoch"].get_ref<const std::string&>();
					if (epoch == state.desktop_epoch && state.desktop_fenced)
						return ProcessError(request, "channel_fenced", "This desktop connection was replaced; reconnect with a new tool server.");
					if (epoch != state.desktop_epoch)
					{
						// A new desktop tool server never receives what was sent to the previous one, and a reply the
						// previous one left unfinished is ended so it cannot merge with the next reply.
						if (!state.desktop_epoch.empty()) drop_undelivered();
						if (state.desktop_output_mid_line && state.desktop_to_remote.bytes.size() < kMaxChannelBytes)
							state.desktop_to_remote.bytes.push_back('\n');
						state.desktop_output_mid_line = false;
						state.desktop_epoch = epoch;
						state.desktop_fenced = false;
					}
					state.desktop_seen_ms = LeaseClockMilliseconds();
				}
				return ProcessSuccess(request, {{"channelId", channel_id}, {"attached", attached},
				    {"remoteToDesktopCursor", channel->second.remote_to_desktop.base_cursor},
				    {"desktopToRemoteCursor", channel->second.desktop_to_remote.base_cursor},
				    {"remoteToDesktopWriteSequence", channel->second.remote_to_desktop.write_sequence},
				    {"desktopToRemoteWriteSequence", channel->second.desktop_to_remote.write_sequence}});
			}
			const auto found = m_channels.find(channel_id);
			if (found == m_channels.end())
				return ProcessError(request, "channel_not_found", "The runner channel does not exist.");
			if (found->second.expires_at_ms != 0 && LeaseClockMilliseconds() >= found->second.expires_at_ms)
			{
				m_channels.erase(found);
				return ProcessError(request, "channel_not_found", "The leased channel has expired.");
			}
			if (type == "channel.close")
			{
				m_channels.erase(found);
				return ProcessSuccess(request, nlohmann::json::object());
			}
			if (!request.contains("direction") || !request["direction"].is_string())
				return ProcessError(request, "invalid_request", "A channel direction is required.");
			const std::string direction = request["direction"].get<std::string>();
			ChannelBuffer* buffer = direction == "remoteToDesktop"
			                          ? &found->second.remote_to_desktop
			                          : direction == "desktopToRemote"
			                              ? &found->second.desktop_to_remote
			                              : nullptr;
			if (buffer == nullptr)
				return ProcessError(request, "invalid_request", "The channel direction is invalid.");
			// The desktop reads remoteToDesktop and writes desktopToRemote; the shim does the opposite.
			const bool desktop_request = (direction == "desktopToRemote") == (type == "channel.write");
			if (desktop_request && found->second.desktop_fenced)
				return ProcessError(request, "channel_fenced", "This desktop connection was replaced; reconnect with a new tool server.");
			if (desktop_request) found->second.desktop_seen_ms = LeaseClockMilliseconds();
			const auto with_desktop = [&](nlohmann::json result)
			{
				result["desktopEpoch"] = found->second.desktop_epoch;
				result["desktopIdleMs"] = found->second.desktop_fenced ? std::int64_t{-1} : std::max<std::int64_t>(0, LeaseClockMilliseconds() - found->second.desktop_seen_ms);
				return result;
			};
			if (type == "channel.take")
			{
				if (found->second.expires_at_ms == 0)
					return ProcessError(request, "invalid_request", "Only leased channels support one-shot handoff.");
				const std::string encoded = uam::base64::Encode(buffer->bytes);
				m_channels.erase(found);
				return ProcessSuccess(request, {{"dataBase64", encoded}});
			}
			if (found->second.expires_at_ms != 0 && type != "channel.write")
				return ProcessError(request, "invalid_request", "Leased channel bytes must be consumed with channel.take.");
			if (type == "channel.write")
			{
				if (!request.contains("dataBase64") || !request["dataBase64"].is_string())
					return ProcessError(request, "invalid_request", "dataBase64 is required.");
				std::string decoded;
				if (!uam::base64::Decode(request["dataBase64"].get_ref<const std::string&>(), decoded))
					return ProcessError(request, "invalid_request", "dataBase64 is invalid.");
				const bool sequenced = request.contains("writeSequence");
				std::uint64_t write_sequence = 0;
				std::uint64_t write_digest = uam::hashing::kFnv1a64OffsetBasis;
				uam::hashing::UpdateFnv1a64(
				    write_digest, reinterpret_cast<const unsigned char*>(decoded.data()), decoded.size());
				if (sequenced)
				{
					if (!request["writeSequence"].is_number_unsigned())
						return ProcessError(request, "invalid_request", "The channel write sequence is invalid.");
					write_sequence = request["writeSequence"].get<std::uint64_t>();
					if (write_sequence == buffer->write_sequence)
					{
						if (decoded.size() != buffer->write_size || write_digest != buffer->write_digest)
							return ProcessError(request, "input_conflict", "The channel write sequence was reused with different bytes.");
						return ProcessSuccess(request, {{"acceptedBytes", decoded.size()},
						                                {"writeSequence", write_sequence}, {"duplicate", true}});
					}
					if (write_sequence != buffer->write_sequence + 1)
						return ProcessError(request, "input_sequence_gap", "The channel write sequence is not contiguous.");
				}
				if (found->second.expires_at_ms != 0 &&
				    decoded.size() > 65536 - found->second.remote_to_desktop.bytes.size() - found->second.desktop_to_remote.bytes.size())
					return ProcessError(request, "channel_full", "The leased channel payload limit is 64 KiB.");
				if (decoded.size() > kMaxWriteBytes ||
				    decoded.size() > kMaxChannelBytes - buffer->bytes.size())
					return ProcessError(request, "channel_full", "The channel buffer limit was reached.");
				buffer->bytes.append(decoded);
				if (desktop_request && !decoded.empty()) found->second.desktop_output_mid_line = decoded.back() != '\n';
				if (sequenced)
				{
					buffer->write_sequence = write_sequence;
					buffer->write_digest = write_digest;
					buffer->write_size = decoded.size();
				}
				return ProcessSuccess(request, with_desktop({{"acceptedBytes", decoded.size()},
				                                             {"writeSequence", buffer->write_sequence}}));
			}
			if (type == "channel.poll")
			{
				const bool acknowledged = request.value("acknowledgedOutput", false);
				std::uintmax_t cursor = buffer->base_cursor;
				if (acknowledged && request.contains("cursor"))
				{
					if (!request["cursor"].is_number_unsigned())
						return ProcessError(request, "invalid_request", "The channel cursor is invalid.");
					cursor = request["cursor"].get<std::uintmax_t>();
					if (cursor < buffer->base_cursor ||
					    cursor > buffer->base_cursor + buffer->bytes.size())
						return ProcessError(request, "invalid_request", "The channel cursor is invalid.");
				}
				const std::size_t offset = static_cast<std::size_t>(cursor - buffer->base_cursor);
				const std::size_t size = std::min(buffer->bytes.size() - offset,
				                                  kMaxReadBytesPerStream);
				const std::string bytes = buffer->bytes.substr(offset, size);
				const std::uintmax_t end_cursor = cursor + size;
				if (!acknowledged)
				{
					buffer->bytes.erase(0, offset + size);
					buffer->base_cursor = end_cursor;
				}
				return ProcessSuccess(request, with_desktop({{"dataBase64", uam::base64::Encode(bytes)},
				                                             {"cursor", end_cursor}}));
			}
			if (type == "channel.ack")
			{
				if (!request.contains("cursor") || !request["cursor"].is_number_unsigned())
					return ProcessError(request, "invalid_request", "The channel cursor is required.");
				const std::uintmax_t cursor = request["cursor"].get<std::uintmax_t>();
				if (cursor < buffer->base_cursor ||
				    cursor > buffer->base_cursor + buffer->bytes.size())
					return ProcessError(request, "invalid_request", "The channel cursor is invalid.");
				buffer->bytes.erase(0, static_cast<std::size_t>(cursor - buffer->base_cursor));
				buffer->base_cursor = cursor;
				return ProcessSuccess(request, {{"cursor", cursor}});
			}
			return ProcessError(request, "unsupported_request", "Unknown runner channel request.");
		}
		if (type == "process.start")
		{
			std::string session_id;
			std::filesystem::path working_directory;
			std::vector<std::string> arguments;
			std::vector<std::pair<std::string, std::string>> environment;
			std::string error;
			std::string protocol_instructions;
			if (!ParseStart(request, session_id, working_directory, arguments, environment,
			                error))
				return ProcessError(request, "invalid_request", std::move(error));
			if (request.contains("configurationDirectory"))
			{
				if (!request["configurationDirectory"].is_string() || !request.contains("configurationProvider") || !request["configurationProvider"].is_string())
					return ProcessError(request, "invalid_request", "Central launch configuration is invalid.");
				const std::filesystem::path directory = uam::paths::PathFromUtf8(request["configurationDirectory"].get<std::string>());
				if (!uam::provider_setup::IsAllowedConfigurationDirectory(directory, working_directory))
					return ProcessError(request, "invalid_request", "Central resource folder does not belong to this workspace.");
				if (!uam::provider_setup::Apply(request["configurationProvider"].get<std::string>(), directory, working_directory, arguments, environment, error, request.value("sessionMcpServers", nlohmann::json::array()), &protocol_instructions))
					return ProcessError(request, "configuration_failed", error);
			}
			if (!request.contains("controlToken") || !request["controlToken"].is_string() ||
			    !IsBoundedText(request["controlToken"].get_ref<const std::string&>(), 256) ||
			    request["controlToken"].get_ref<const std::string&>().empty())
				return ProcessError(request, "invalid_request",
				                    "A bounded process control token is required.");
			const std::string control_token = request["controlToken"].get<std::string>();
			std::int64_t transient_lease_ms = 0;
			if (request.contains("transientLeaseMs"))
			{
				if (!request["transientLeaseMs"].is_number_integer())
					return ProcessError(request, "invalid_request",
					                    "The transient process lease is invalid.");
				transient_lease_ms = request["transientLeaseMs"].get<std::int64_t>();
				if (transient_lease_ms <= 0 || transient_lease_ms > kMaxTransientLeaseMs)
					return ProcessError(request, "invalid_request",
					                    "The transient process lease is out of range.");
			}
			if (const auto retiring = m_retiringProcesses.find(session_id); retiring != m_retiringProcesses.end())
				return ProcessError(request, retiring->second->control_token == control_token ? "process_retiring" : "unauthorized", "The remote process cleanup is not yet confirmed.");
			if (const auto existing = m_processes.find(session_id); existing != m_processes.end())
			{
				if (existing->second->control_token != control_token)
					return ProcessError(request, "unauthorized",
					                    "The remote process control token is invalid.");
				if (!request.value("attachIfExists", false))
					return ProcessError(request, "session_exists",
					                    "A remote process already uses this sessionId.");
				Process& process = *existing->second;
				if (process.working_directory != working_directory ||
				    process.arguments != arguments || process.environment != environment ||
				    process.provider_protocol_instructions != protocol_instructions)
					return ProcessError(request, "session_conflict",
					                    "The existing remote process does not match this launch request.");
				if (!process.ready.load(std::memory_order_acquire))
					return ProcessError(request, "session_starting",
					                    "The existing remote process is still starting.");
				std::scoped_lock process_lock(process.mutex);
				RenewLease(process);
				const bool exited = process.exited.load(std::memory_order_acquire);
				return ProcessSuccess(request,
				                      {{"sessionId", session_id}, {"running", !exited},
				                       {"attached", true},
				                       {"inputSequence", process.input_sequence}});
			}
			auto process = std::make_shared<Process>();
			process->max_spool_bytes = m_maxSpoolBytesPerStream;
			process->working_directory = working_directory;
			process->arguments = arguments;
			process->environment = environment;
			process->control_token = control_token;
			process->provider_protocol_instructions = std::move(protocol_instructions);
			process->transient_lease = transient_lease_ms > 0;
			process->lease_duration_ms = transient_lease_ms;
			RenewLease(*process);
			if (!EnsureSpoolDirectory())
				return ProcessError(request, "spool_unavailable",
				                    "The remote process output spool is unavailable.");
			process->stdout_spool = m_spoolDirectory / (session_id + ".stdout");
			process->stderr_spool = m_spoolDirectory / (session_id + ".stderr");
#if defined(_WIN32)
			// Store native paths so all reads, compaction, and cleanup use the same spelling.
			std::filesystem::path native_stdout;
			std::filesystem::path native_stderr;
			std::string path_error;
			if (!uam::io::NativeFilePath(process->stdout_spool, native_stdout, path_error) ||
			    !uam::io::NativeFilePath(process->stderr_spool, native_stderr, path_error))
				return ProcessError(request, "spool_unavailable",
				                    "The remote process output spool could not be created.");
			process->stdout_spool = std::move(native_stdout);
			process->stderr_spool = std::move(native_stderr);
#endif
			m_processes.emplace(session_id, process);
			state_lock.unlock();
			const auto abandon_start = [&]
			{
				std::scoped_lock lock(m_stateMutex);
				const auto found = m_processes.find(session_id);
				if (found != m_processes.end() && found->second == process)
					m_processes.erase(found);
			};
			try
			{
				{
					std::ofstream stdout_file(process->stdout_spool, std::ios::binary);
					std::ofstream stderr_file(process->stderr_spool, std::ios::binary);
					if (!stdout_file || !stderr_file)
					{
						abandon_start();
						return ProcessError(request, "spool_unavailable",
						                    "The remote process output spool could not be created.");
					}
				}
				// The marker is launch-only: the saved environment still compares equal to a repeated start request.
				auto marked_environment = environment;
				marked_environment.emplace_back(std::string(kRemoteSessionEnvironment), session_id);
				// Agent and background work from the controller starts lowered here too; anything else keeps normal priority.
				const uam::platform::ScopedChildProcessClass process_class(uam::platform::ParseChildProcessClass(
				    request.contains("processClass") && request["processClass"].is_string() ? request["processClass"].get_ref<const std::string&>() : std::string_view()));
				if (!ProcessService().StartStdioProcess(process->fields, working_directory,
				                                                arguments, &error, marked_environment))
				{
					abandon_start();
					return ProcessError(request, "start_failed",
					                    error.empty() ? "The remote process could not start." : error);
				}
				// Restart the lease once running; a slow spawn must not consume it before the first renewal.
				RenewLease(*process);
				StartDrainer(*process);
				process->ready.store(true, std::memory_order_release);
				return ProcessSuccess(request, {{"sessionId", session_id}, {"running", true},
				                                {"inputSequence", 0}});
			}
			catch (...)
			{
				// The program may already run, and a start that never finishes can be neither used nor stopped: retire it, which ends it and frees its session.
				{
					std::scoped_lock lock(m_stateMutex);
					if (const auto found = m_processes.find(session_id); found != m_processes.end() && found->second == process)
						m_retiringProcesses.insert(m_processes.extract(found));
				}
				SweepExpiredTransientProcesses();
				throw;
			}
		}

		if (!request.contains("sessionId") || !request["sessionId"].is_string() ||
		    !IsSessionId(request["sessionId"].get_ref<const std::string&>()))
			return ProcessError(request, "invalid_request",
			                    "A portable bounded sessionId is required.");
		const std::string session_id = request["sessionId"].get<std::string>();
		if (const auto retiring = m_retiringProcesses.find(session_id); retiring != m_retiringProcesses.end())
			return ProcessError(request, request.contains("controlToken") && request["controlToken"].is_string() && request["controlToken"].get_ref<const std::string&>() == retiring->second->control_token ? "process_retiring" : "unauthorized", "The remote process cleanup is not yet confirmed.");
		const auto found = m_processes.find(session_id);
		if (found == m_processes.end())
			return ProcessError(request, "session_not_found", "The remote process does not exist.");
		const std::shared_ptr<Process> process_pointer = found->second;
		Process& process = *process_pointer;
		if (!request.contains("controlToken") || !request["controlToken"].is_string() ||
		    request["controlToken"].get_ref<const std::string&>() != process.control_token)
			return ProcessError(request, "unauthorized",
			                    "The remote process control token is invalid.");
		if (!process.ready.load(std::memory_order_acquire))
			return ProcessError(request, "session_starting",
			                    "The remote process is still starting.");
		RenewLease(process);
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
		if (type == "opencode.native")
		{
			if (process.exited.load(std::memory_order_acquire) || !request.contains("operation") || !request["operation"].is_object())
				return ProcessError(request, "invalid_request", "Native OpenCode control requires a running owned process and typed operation.");
			opencode_native::Endpoint endpoint;
			for (const auto& item : process.environment)
				if (item.first == "OPENCODE_SERVER_PASSWORD") endpoint.token = item.second;
			bool acp = false, loopback = false;
			for (std::size_t index = 0; index < process.arguments.size(); ++index)
			{
				if (process.arguments[index] == "acp") acp = true;
				if (index + 1 >= process.arguments.size()) continue;
				if (process.arguments[index] == "--hostname") loopback = process.arguments[index + 1] == "127.0.0.1";
				if (process.arguments[index] == "--port")
				{
					const std::string& port = process.arguments[index + 1];
					if (port.empty() || port.size() > 5 || !std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; }))
						return ProcessError(request, "invalid_native_endpoint", "The owned native OpenCode server port is invalid.");
					endpoint.port = std::stoi(port);
				}
			}
			if (!acp || !loopback || !opencode_native::ValidEndpoint(endpoint))
				return ProcessError(request, "invalid_native_endpoint", "This process has no authenticated native OpenCode companion.");
			const std::string workspace = uam::paths::Utf8PathString(process.working_directory);
			state_lock.unlock();
			nlohmann::json result;
			std::string error;
			if (!opencode_native::Query(ProcessService(), endpoint, workspace, request["operation"], result, error))
				return ProcessError(request, "native_control_failed", error);
			return ProcessSuccess(request, std::move(result));
		}
#endif
		if (type == "process.remove")
		{
			if (!process.exited.load(std::memory_order_acquire))
				return ProcessError(request, "process_running",
				                    "Stop the remote process before removing it.");
			m_processes.erase(found);
			state_lock.unlock();
			process.drainer.request_stop();
			if (process.drainer.joinable()) process.drainer.join();
			{
				std::scoped_lock lock(process.mutex);
				ProcessService().CloseStdioProcessHandles(process.fields);
				std::error_code remove_error;
				std::filesystem::remove(process.stdout_spool, remove_error);
				std::filesystem::remove(process.stderr_spool, remove_error);
			}
			return ProcessSuccess(request, nlohmann::json::object());
		}
		state_lock.unlock();

		if (type == "process.write")
		{
			if (!request.contains("dataBase64") || !request["dataBase64"].is_string())
				return ProcessError(request, "invalid_request", "dataBase64 is required.");
			std::string decoded;
			if (!uam::base64::Decode(request["dataBase64"].get_ref<const std::string&>(), decoded) ||
			    decoded.size() > kMaxWriteBytes)
				return ProcessError(request, "invalid_request", "Process input is invalid or too large.");
			const bool sequenced = request.contains("inputSequence");
			const bool delivered = request.contains("deliveryId");
			std::uint64_t input_sequence = 0;
			std::uint64_t input_digest = uam::hashing::kFnv1a64OffsetBasis;
			uam::hashing::UpdateFnv1a64(
			    input_digest, reinterpret_cast<const unsigned char*>(decoded.data()), decoded.size());
			std::string error;
			std::scoped_lock lock(process.mutex);
			std::string delivery_id;
			if (delivered)
			{
				if (!request["deliveryId"].is_string() ||
				    !IsBoundedText(request["deliveryId"].get_ref<const std::string&>(), 128))
					return ProcessError(request, "invalid_request",
					                    "The process input delivery id is invalid.");
				delivery_id = request["deliveryId"].get<std::string>();
				const auto remembered = process.input_deliveries.find(delivery_id);
				if (remembered != process.input_deliveries.end())
				{
					if (decoded.size() != remembered->second.size ||
					    input_digest != remembered->second.digest)
						return ProcessError(request, "input_conflict",
						                    "The process input delivery id was reused with different bytes.");
					return ProcessSuccess(request, {{"acceptedBytes", decoded.size()},
					                                {"inputSequence", remembered->second.sequence},
					                                {"deliveryId", delivery_id}, {"duplicate", true}});
				}
			}
			// An accepted delivery can outlive its provider. Acknowledge only its
			// remembered bytes above; fresh input must never reach an exited process.
			if (process.exited.load(std::memory_order_acquire))
				return ProcessError(request, "process_exited", "The remote process has exited.");
			if (sequenced)
			{
				if (!request["inputSequence"].is_number_unsigned())
					return ProcessError(request, "invalid_request", "Process input sequence is invalid.");
				input_sequence = request["inputSequence"].get<std::uint64_t>();
				if (input_sequence == process.input_sequence)
				{
					if (decoded.size() != process.input_size || input_digest != process.input_digest)
						return ProcessError(request, "input_conflict", "Process input sequence was reused with different bytes.");
					return ProcessSuccess(request, {{"acceptedBytes", decoded.size()},
					                                {"inputSequence", input_sequence}, {"duplicate", true}});
				}
				if (input_sequence != process.input_sequence + 1)
					return ProcessError(request, "input_sequence_gap", "Process input sequence is not contiguous.");
			}
			std::string prepared_input;
			uam::codex::SetupInputState next_setup_input;
			const bool preparing_setup = !process.provider_protocol_instructions.empty() && !process.provider_setup_input.configured;
			if (preparing_setup && !uam::codex::PrepareSetupInput(process.provider_protocol_instructions, process.provider_setup_input,
			                                                   decoded, prepared_input, next_setup_input, error))
				return ProcessError(request, "invalid_request", std::move(error));
			const std::string& input_bytes = preparing_setup ? prepared_input : decoded;
			if (!input_bytes.empty() && !ProcessService().WriteToStdioProcess(process.fields, input_bytes.data(), input_bytes.size(), &error))
				return ProcessError(request, "write_failed", std::move(error));
			if (preparing_setup) process.provider_setup_input = std::move(next_setup_input);
			if (sequenced)
			{
				process.input_sequence = input_sequence;
				process.input_digest = input_digest;
				process.input_size = decoded.size();
			}
			if (delivered)
			{
				process.input_deliveries.emplace(
				    delivery_id, Process::InputDelivery{input_digest, decoded.size(),
				                                        process.input_sequence});
				process.input_delivery_order.push_back(delivery_id);
				while (process.input_delivery_order.size() > kMaxRememberedInputDeliveries)
				{
					process.input_deliveries.erase(process.input_delivery_order.front());
					process.input_delivery_order.pop_front();
				}
			}
			return ProcessSuccess(request, {{"acceptedBytes", decoded.size()},
			                                {"inputSequence", process.input_sequence},
			                                {"deliveryId", delivery_id}});
		}

		if (type == "process.closeInput")
		{
			std::scoped_lock lock(process.mutex);
			if (!process.provider_setup_input.pending.empty())
				return ProcessError(request, "invalid_request", "Codex startup input contains an incomplete request.");
			ProcessService().CloseStdioProcessInput(process.fields);
			return ProcessSuccess(request, nlohmann::json::object());
		}

		if (type == "process.stop")
		{
			const bool graceful = request.value("graceful", false); // Read first: a wrong type must not cost the process its drainer.
			process.drainer.request_stop();
			if (process.drainer.joinable()) process.drainer.join();
			std::string outcome = "forced";
			int exit_code = -1;
			{
				std::scoped_lock lock(process.mutex);
				if (graceful)
				{
					platform::ObservedProcessStopResult result;
					if (process.exited.load(std::memory_order_acquire))
					{
						result.exit_confirmed = true;
						result.exit_code = process.exit_code.load(std::memory_order_acquire);
						result.outcome = result.exit_code == 0 ? platform::ProcessStopOutcome::Graceful : platform::ProcessStopOutcome::Failed;
					}
					else result = platform::StopStdioProcessObserved(ProcessService(), process.fields);
					exit_code = result.exit_code;
					outcome = result.outcome == platform::ProcessStopOutcome::Graceful ? "graceful" :
					          result.outcome == platform::ProcessStopOutcome::Forced ? "forced" : "failed";
					// Preserve bytes drained during the exclusive stop operation in the native spool.
					std::ofstream stdout_stream(process.stdout_spool, std::ios::binary | std::ios::app);
					std::ofstream stderr_stream(process.stderr_spool, std::ios::binary | std::ios::app);
					std::string output_error;
					if (!AppendSpool(process.stdout_spool, stdout_stream, result.standard_output, process.stdout_base_cursor, process.stdout_offset, process.max_spool_bytes, output_error) ||
					    !AppendSpool(process.stderr_spool, stderr_stream, result.standard_error, process.stderr_base_cursor, process.stderr_offset, process.max_spool_bytes, output_error))
					{
						process.spool_error = output_error;
						outcome = "failed";
					}
					if (!result.exit_confirmed)
					{
						StartDrainer(process);
						return ProcessError(request, "stop_unconfirmed", "Owned process shutdown could not be confirmed.");
					}
				}
				else ProcessService().TerminateStdioProcess(process.fields, true);
				process.exit_code.store(exit_code, std::memory_order_release);
				process.exited.store(true, std::memory_order_release);
			}
			return ProcessSuccess(request, {{"sessionId", session_id}, {"running", false}, {"stopOutcome", outcome}, {"exitCode", exit_code}});
		}

		if (type == "process.poll")
		{
			const bool acknowledged_output = request.value("acknowledgedOutput", false);
			bool spool_ended = false;
			std::string output_error;
			std::string standard_output;
			std::string standard_error;
			std::uintmax_t stdout_cursor = 0;
			std::uintmax_t stderr_cursor = 0;
			std::uint64_t input_sequence = 0;
			bool output_pending = false;
			bool exited = false;
			int exit_code = -1;
			{
				std::scoped_lock lock(process.mutex);
				if (!process.spool_error.empty())
				{
					// A graceful stop can record a spool failure and still leave the process running; only an exit is final.
					spool_ended = process.exited.load(std::memory_order_acquire);
					// The running case must not read as a legacy final line, which clients treat as the process gone.
					output_error = process.spool_error + (spool_ended ? std::string(kRemoteSpoolEndedSuffix) : std::string(" The process is still running."));
				}
				if (output_error.empty())
				{
					std::uintmax_t stdout_offset = process.stdout_offset;
					std::uintmax_t stderr_offset = process.stderr_offset;
					if (acknowledged_output &&
					    (request.contains("stdoutCursor") || request.contains("stderrCursor")))
					{
						if (!request.contains("stdoutCursor") ||
						    !request["stdoutCursor"].is_number_unsigned() ||
						    !request.contains("stderrCursor") ||
						    !request["stderrCursor"].is_number_unsigned())
							return ProcessError(request, "invalid_request",
							                    "Both process output cursors are required.");
						stdout_offset = request["stdoutCursor"].get<std::uintmax_t>();
						stderr_offset = request["stderrCursor"].get<std::uintmax_t>();
						std::error_code stdout_size_error;
						std::error_code stderr_size_error;
						const std::uintmax_t stdout_size =
						    std::filesystem::file_size(process.stdout_spool, stdout_size_error);
						const std::uintmax_t stderr_size =
						    std::filesystem::file_size(process.stderr_spool, stderr_size_error);
						if (stdout_size_error || stderr_size_error ||
						    stdout_offset < process.stdout_base_cursor ||
						    stderr_offset < process.stderr_base_cursor ||
						    stdout_offset > process.stdout_base_cursor + stdout_size ||
						    stderr_offset > process.stderr_base_cursor + stderr_size)
							return ProcessError(request, "invalid_request",
							                    "Process output resume cursor is invalid.");
					}
					standard_output = ReadSpool(process.stdout_spool, stdout_offset,
						                            process.stdout_base_cursor, stdout_cursor, output_error);
					standard_error = ReadSpool(process.stderr_spool, stderr_offset,
						                           process.stderr_base_cursor, stderr_cursor, output_error);
					if (!acknowledged_output)
					{
						process.stdout_offset = stdout_cursor;
						process.stderr_offset = stderr_cursor;
					}
				}
				output_pending = SpoolHasUnread(process.stdout_spool, stdout_cursor,
				                                 process.stdout_base_cursor) ||
				                 SpoolHasUnread(process.stderr_spool, stderr_cursor,
				                                 process.stderr_base_cursor);
				input_sequence = process.input_sequence;
				exited = process.exited.load(std::memory_order_acquire);
				exit_code = process.exit_code.load(std::memory_order_acquire);
			}
			if (spool_ended)
			{
				// Nothing more can be delivered. Drop the record and its spool files now: on a full disk they are UAM's
				// to free, a later attach hears that the process is gone, and a new launch of the session starts cleanly.
				// Held throughout, so a new start of the session cannot open its spool files before these are removed.
				// The drainer never takes this lock, so joining it here cannot deadlock.
				std::scoped_lock relock(m_stateMutex);
				if (const auto current = m_processes.find(session_id); current != m_processes.end() && current->second == process_pointer)
				{
					m_processes.erase(current); // Only one concurrent poll gets here.
					if (process.drainer.joinable()) process.drainer.join(); // It returned when it recorded the failure.
					std::scoped_lock lock(process.mutex);
					ProcessService().CloseStdioProcessHandles(process.fields);
					std::error_code remove_error;
					std::filesystem::remove(process.stdout_spool, remove_error);
					std::filesystem::remove(process.stderr_spool, remove_error);
				}
			}
			if (!output_error.empty())
				return ProcessError(request, "read_failed", std::move(output_error));
			return ProcessSuccess(request,
			                      {{"sessionId", session_id},
			                       {"running", !exited || output_pending},
			                       {"outputPending", output_pending},
				                       {"exitCode", exited && !output_pending ? nlohmann::json(exit_code)
				                                                   : nlohmann::json(nullptr)},
				                       {"stdoutCursor", stdout_cursor},
				                       {"stderrCursor", stderr_cursor},
					                       {"inputSequence", input_sequence},
				                       {"stdoutBase64", uam::base64::Encode(standard_output)},
				                       {"stderrBase64", uam::base64::Encode(standard_error)}});
		}

		if (type == "process.ack")
		{
			if (!request.contains("stdoutCursor") || !request["stdoutCursor"].is_number_unsigned() ||
			    !request.contains("stderrCursor") || !request["stderrCursor"].is_number_unsigned())
				return ProcessError(request, "invalid_request", "Process output cursors are required.");
			const std::uintmax_t stdout_cursor = request["stdoutCursor"].get<std::uintmax_t>();
			const std::uintmax_t stderr_cursor = request["stderrCursor"].get<std::uintmax_t>();
			std::scoped_lock lock(process.mutex);
			std::error_code stdout_error;
			std::error_code stderr_error;
			const std::uintmax_t stdout_size = std::filesystem::file_size(process.stdout_spool, stdout_error);
			const std::uintmax_t stderr_size = std::filesystem::file_size(process.stderr_spool, stderr_error);
			const std::uintmax_t stdout_end = process.stdout_base_cursor + stdout_size;
			const std::uintmax_t stderr_end = process.stderr_base_cursor + stderr_size;
			if (stdout_error || stderr_error || stdout_cursor > stdout_end ||
			    stderr_cursor > stderr_end)
				return ProcessError(request, "invalid_request", "Process output cursor is invalid.");
			process.stdout_offset = std::max(process.stdout_offset,
			                                 std::min(stdout_cursor, stdout_end));
			process.stderr_offset = std::max(process.stderr_offset,
			                                 std::min(stderr_cursor, stderr_end));
			return ProcessSuccess(request, {{"stdoutCursor", stdout_cursor},
			                                {"stderrCursor", stderr_cursor}});
		}

		return ProcessError(request, "unsupported_request", "Unknown remote process request.");
	}
}
