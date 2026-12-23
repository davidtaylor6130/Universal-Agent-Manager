#include "remote/runner_service_windows.h"
#include "remote/runner_endpoint_identity.h"

#include "common/utils/hash_utils.h"
#include "common/utils/env_utils.h"
#include "remote/runner_protocol.h"
#include "remote/runner_state.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <array>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <aclapi.h>
#include <sddl.h>
#include <windows.h>

namespace uam::remote
{
	namespace
	{
		class Handle
		{
		  public:
			explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : m_value(value) {}
			~Handle() { if (m_value != INVALID_HANDLE_VALUE) CloseHandle(m_value); }
			Handle(const Handle&) = delete;
			Handle& operator=(const Handle&) = delete;
			HANDLE Get() const { return m_value; }
			HANDLE Release() { return std::exchange(m_value, INVALID_HANDLE_VALUE); }
		  private:
			HANDLE m_value;
		};

		std::wstring CurrentUserSid()
		{
			HANDLE raw_token = nullptr;
			if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) return {};
			Handle token(raw_token);
			DWORD bytes = 0;
			(void)GetTokenInformation(token.Get(), TokenUser, nullptr, 0, &bytes);
			if (bytes == 0) return {};
			std::vector<unsigned char> buffer(bytes);
			if (!GetTokenInformation(token.Get(), TokenUser, buffer.data(), bytes, &bytes)) return {};
			LPWSTR sid = nullptr;
			if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid,
			                           &sid)) return {};
			std::wstring value(sid);
			LocalFree(sid);
			return value;
		}

		/// <summary>True when the pipe is owned by the current user. The service sets itself as owner, and another account
		/// cannot give its pipe this user as owner, whatever either side's elevation.</summary>
		bool PipeOwnedByCurrentUser(HANDLE pipe)
		{
			PSID owner = nullptr;
			PSECURITY_DESCRIPTOR descriptor = nullptr;
			if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS)
				return false;
			LPWSTR text = nullptr;
			const bool converted = owner != nullptr && ConvertSidToStringSidW(owner, &text);
			const bool matches = converted && std::wstring(text) == CurrentUserSid();
			if (text != nullptr) LocalFree(text);
			LocalFree(descriptor);
			return matches;
		}

		/// <summary>Directory file identity stays stable across case, short-path and junction aliases.</summary>
		std::string InstallationIdentity()
		{
			std::array<wchar_t, 32768> executable{};
			const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
			if (length == 0 || length >= executable.size()) return {};
			const std::filesystem::path root = std::filesystem::path(std::wstring(executable.data(), length)).parent_path().parent_path();
			Handle directory(CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES,
			    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
			if (directory.Get() == INVALID_HANDLE_VALUE) return {};
			BY_HANDLE_FILE_INFORMATION info{};
			if (!GetFileInformationByHandle(directory.Get(), &info)) return {};
			return std::to_string(info.dwVolumeSerialNumber) + ":" + std::to_string(info.nFileIndexHigh) + ":" + std::to_string(info.nFileIndexLow);
		}

		std::wstring EndpointName(std::string_view runner_version, std::wstring_view kind)
		{
			const std::wstring sid = CurrentUserSid();
			const std::string scope = uam::env::GetNonEmptyString("UAM_RUNNER_SERVICE_NAMESPACE").value_or("");
			const std::string suffix = WindowsRunnerEndpointDigest(
			    std::string_view(reinterpret_cast<const char*>(sid.data()), sid.size() * sizeof(wchar_t)),
			    runner_version, kRunnerProtocolVersion, scope.empty() ? InstallationIdentity() : "", scope);
			if (suffix.empty()) return {};
			return std::wstring(kind) +
			       std::wstring(suffix.begin(), suffix.end());
		}

		bool StopRequested(HANDLE stop_event)
		{
			return stop_event != nullptr && WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0;
		}

		bool WaitForOverlappedIo(HANDLE pipe, OVERLAPPED& operation, DWORD& transferred,
		                         HANDLE stop_event)
		{
			const std::array<HANDLE, 2> events = {operation.hEvent, stop_event};
			const DWORD wait = WaitForMultipleObjects(
			    stop_event == nullptr ? 1 : static_cast<DWORD>(events.size()), events.data(),
			    FALSE, INFINITE);
			if (wait == WAIT_OBJECT_0)
				return GetOverlappedResult(pipe, &operation, &transferred, FALSE) != FALSE;
			if (stop_event != nullptr && wait == WAIT_OBJECT_0 + 1)
			{
				(void)CancelIoEx(pipe, &operation);
				(void)GetOverlappedResult(pipe, &operation, &transferred, TRUE);
			}
			return false;
		}

		bool ReadExact(HANDLE pipe, char* bytes, std::size_t size, DWORD* error_out = nullptr,
		               HANDLE stop_event = nullptr)
		{
			std::size_t offset = 0;
			while (offset < size)
			{
				if (StopRequested(stop_event)) return false;
				Handle event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
				if (event.Get() == nullptr)
				{
					if (error_out != nullptr) *error_out = GetLastError();
					return false;
				}
				OVERLAPPED operation{};
				operation.hEvent = event.Get();
				DWORD read = 0;
				if (!ReadFile(pipe, bytes + offset,
				              static_cast<DWORD>(std::min<std::size_t>(size - offset, MAXDWORD)),
				              &read, &operation))
				{
					const DWORD error = GetLastError();
					if (error != ERROR_IO_PENDING ||
					    !WaitForOverlappedIo(pipe, operation, read, stop_event))
					{
						if (error_out != nullptr)
							*error_out = error == ERROR_IO_PENDING ? GetLastError() : error;
						return false;
					}
				}
				if (read == 0)
				{
					if (error_out != nullptr) *error_out = ERROR_BROKEN_PIPE;
					return false;
				}
				offset += read;
			}
			return true;
		}

		bool WriteExact(HANDLE pipe, const char* bytes, std::size_t size,
		                HANDLE stop_event = nullptr)
		{
			std::size_t offset = 0;
			while (offset < size)
			{
				if (StopRequested(stop_event)) return false;
				Handle event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
				if (event.Get() == nullptr) return false;
				OVERLAPPED operation{};
				operation.hEvent = event.Get();
				DWORD written = 0;
				if (!WriteFile(pipe, bytes + offset,
				               static_cast<DWORD>(std::min<std::size_t>(size - offset, MAXDWORD)),
				               &written, &operation))
				{
					if (GetLastError() != ERROR_IO_PENDING ||
					    !WaitForOverlappedIo(pipe, operation, written, stop_event)) return false;
				}
				if (written == 0) return false;
				offset += written;
			}
			return true;
		}

		FrameReadResult ReadPipeFrame(HANDLE pipe, nlohmann::json& message,
		                              HANDLE stop_event = nullptr)
		{
			std::array<unsigned char, 4> header{};
			DWORD error = ERROR_SUCCESS;
			if (!ReadExact(pipe, reinterpret_cast<char*>(header.data()), header.size(), &error,
			               stop_event))
				return error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED
				    ? FrameReadResult::EndOfStream : FrameReadResult::Error;
			const std::uint32_t size = (static_cast<std::uint32_t>(header[0]) << 24U) |
			                           (static_cast<std::uint32_t>(header[1]) << 16U) |
			                           (static_cast<std::uint32_t>(header[2]) << 8U) |
			                           static_cast<std::uint32_t>(header[3]);
			if (size == 0 || size > kMaxRunnerFrameBytes) return FrameReadResult::Error;
			std::string body(size, '\0');
			if (!ReadExact(pipe, body.data(), body.size(), nullptr, stop_event))
				return FrameReadResult::Error;
			message = nlohmann::json::parse(body, nullptr, false);
			return message.is_object() ? FrameReadResult::Ok : FrameReadResult::Error;
		}

		bool WritePipeBody(HANDLE pipe, const std::string& body, HANDLE stop_event = nullptr)
		{
			if (body.empty()) return false;
			const std::uint32_t size = static_cast<std::uint32_t>(body.size());
			const std::array<unsigned char, 4> header = {
			    static_cast<unsigned char>((size >> 24U) & 0xffU),
			    static_cast<unsigned char>((size >> 16U) & 0xffU),
			    static_cast<unsigned char>((size >> 8U) & 0xffU),
			    static_cast<unsigned char>(size & 0xffU)};
			return WriteExact(pipe, reinterpret_cast<const char*>(header.data()), header.size(), stop_event) &&
			       WriteExact(pipe, body.data(), body.size(), stop_event);
		}

		bool WritePipeFrame(HANDLE pipe, const nlohmann::json& message)
		{
			return WritePipeBody(pipe, EncodeFrameBody(message));
		}

		Handle ConnectPipe(std::string_view runner_version)
		{
			const std::wstring name = RunnerServicePipeName(runner_version);
			for (int attempt = 0; attempt < 20; ++attempt)
			{
				// Identification level only: the service can read who connected but cannot act as this user.
				HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
				                          FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
				if (pipe != INVALID_HANDLE_VALUE)
				{
					Handle connected(pipe);
					if (PipeOwnedByCurrentUser(connected.Get())) return Handle(connected.Release());
					SetLastError(ERROR_ACCESS_DENIED);
					return Handle();
				}
				const DWORD error = GetLastError();
				if (error == ERROR_PIPE_BUSY)
					(void)WaitNamedPipeW(name.c_str(), 250);
				else if (error == ERROR_FILE_NOT_FOUND)
					Sleep(10);
				else
					break;
			}
			return Handle();
		}

		bool WakeServer(std::string_view runner_version)
		{
			Handle wake = ConnectPipe(runner_version);
			return wake.Get() != INVALID_HANDLE_VALUE;
		}

		struct ClientThread
		{
			std::shared_ptr<std::atomic<bool>> done;
			std::jthread thread;
		};
	}

	std::wstring RunnerServicePipeName(std::string_view runner_version)
	{
		return EndpointName(runner_version, L"\\\\.\\pipe\\uam-runner-");
	}

	int RunRunnerService(std::string_view runner_version)
	{
		const HANDLE singleton_handle = CreateMutexW(nullptr, TRUE,
		    EndpointName(runner_version, L"Local\\uam-runner-").c_str());
		if (singleton_handle == nullptr) return 2;
		Handle singleton(singleton_handle);
		if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
		const std::wstring sid = CurrentUserSid();
		if (sid.empty()) return 2;
		PSECURITY_DESCRIPTOR descriptor = nullptr;
		const std::wstring sddl = L"O:" + sid + L"D:P(A;;GA;;;" + sid + L")"; // Clients check this owner.
		if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
		        sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return 2;
		struct DescriptorGuard { PSECURITY_DESCRIPTOR value; ~DescriptorGuard() { LocalFree(value); } }
		    descriptor_guard{descriptor};
		SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
		RunnerState state;
		state.RemoveOrphanedSpools(); // This helper holds the endpoint lock from here on.
		std::atomic<bool> stopping{false};
		std::mutex dispatch_mutex;
		Handle stop_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
		if (stop_event.Get() == nullptr) return 2;
		std::vector<ClientThread> clients;
		const std::wstring pipe_name = RunnerServicePipeName(runner_version);
		const auto create_instance = [&](DWORD first_instance)
		{
			return CreateNamedPipeW(pipe_name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | first_instance,
			    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
			    PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, &security);
		};
		// The first instance must be new, and each replacement is created before an accepted instance is handed off or
		// reused, so the pipe name always has one of this service's instances and another process cannot claim it.
		std::optional<Handle> listener;
		listener.emplace(create_instance(FILE_FLAG_FIRST_PIPE_INSTANCE));
		if (listener->Get() == INVALID_HANDLE_VALUE) return 2;
		while (!stopping.load(std::memory_order_acquire))
		{
			Handle connected_event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
			if (connected_event.Get() == nullptr) return 2;
			OVERLAPPED connected_operation{};
			connected_operation.hEvent = connected_event.Get();
			BOOL connected = ConnectNamedPipe(listener->Get(), &connected_operation);
			if (!connected)
			{
				const DWORD connect_error = GetLastError();
				if (connect_error == ERROR_IO_PENDING)
				{
					DWORD transferred = 0;
					connected = GetOverlappedResult(listener->Get(), &connected_operation,
					                                &transferred, TRUE);
				}
				// A client that connected and closed before this call (every `start` probe does) is not a service failure.
				else if (connect_error == ERROR_NO_DATA)
				{
					(void)DisconnectNamedPipe(listener->Get()); // Ready the same instance for the next client.
					continue;
				}
				else
					connected = connect_error == ERROR_PIPE_CONNECTED;
			}
			if (!connected) return 2;
			if (stopping.load(std::memory_order_acquire)) break;
			std::erase_if(clients, [](const ClientThread& client)
			{
				return client.done->load(std::memory_order_acquire);
			});
			const HANDLE next = create_instance(0);
			if (next == INVALID_HANDLE_VALUE) return 2;
			const HANDLE accepted = listener->Release();
			listener.emplace(next);
			auto done = std::make_shared<std::atomic<bool>>(false);
			const auto serve = [&, pipe = accepted, done]
			{
				Handle client(pipe);
				try
				{
					for (;;)
					{
						nlohmann::json request;
						if (ReadPipeFrame(client.Get(), request, stop_event.Get()) != FrameReadResult::Ok) break;
						const std::string type = RunnerRequestType(request);
						std::string body;
						if (type == "service.shutdown")
						{
							std::scoped_lock dispatch_lock(dispatch_mutex);
							const nlohmann::json answer = AnswerRunnerRequest(request, [&]() -> nlohmann::json
							{
								if (state.HasManagedProcesses())
									return {{"id", request.value("id", "")}, {"type", "service.shutdown"}, {"ok", false},
									        {"error", {{"code", "processes_active"},
									                   {"message", "Runner service still owns remote processes."}}}};
								return {{"id", request.value("id", "")}, {"type", "service.shutdown"}, {"ok", true},
								        {"result", nlohmann::json::object()}};
							}, body);
							(void)WritePipeBody(client.Get(), body);
							if (!answer.value("ok", false)) continue;
							// Publish shutdown only after its reply is written; the stop event cancels clients.
							stopping.store(true, std::memory_order_release);
							(void)SetEvent(stop_event.Get());
							(void)WakeServer(runner_version);
							break;
						}
						const nlohmann::json response = AnswerRunnerRequest(request, [&]() -> nlohmann::json
						{
							if (type != "process.start" && type != "channel.open")
								return HandleRunnerRequest(request, runner_version, &state);
							std::scoped_lock dispatch_lock(dispatch_mutex);
							if (stopping.load(std::memory_order_acquire))
								return {{"id", request.value("id", "")}, {"type", "error"}, {"ok", false},
								        {"error", {{"code", "service_stopping"},
								                   {"message", "Runner service is stopping."}}}};
							return HandleRunnerRequest(request, runner_version, &state);
						}, body);
						if (!WritePipeBody(client.Get(), body, stop_event.Get())) break;
						// The answer that was sent: an error in place of an exit report leaves that exit owed.
						state.ConfirmResponseDelivered(request, response);
					}
				}
				catch (...)
				{
					// Only this bridge ends. Escaping the thread would end the helper and every process it owns.
				}
				done->store(true, std::memory_order_release);
			};
			try
			{
				clients.push_back({done, std::jthread(serve)});
			}
			catch (const std::system_error&)
			{
				(void)CloseHandle(accepted); // Windows is out of threads: refuse this bridge, which can connect again, and keep every session.
			}
		}
		return 0;
	}

	int StartRunnerService(std::string_view runner_version)
	{
		Handle existing = ConnectPipe(runner_version);
		if (existing.Get() != INVALID_HANDLE_VALUE) return 0;
		std::wstring executable(32768, L'\0');
		const DWORD size = GetModuleFileNameW(nullptr, executable.data(),
		                                      static_cast<DWORD>(executable.size()));
		if (size == 0 || size == executable.size()) return 2;
		executable.resize(size);
		std::wstring command = L"\"" + executable + L"\" serve";
		STARTUPINFOW startup{};
		startup.cb = sizeof(startup);
		PROCESS_INFORMATION process{};
		// Detaching the console does not escape the SSH session's process job.
		if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE,
		                    CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP |
		                        CREATE_BREAKAWAY_FROM_JOB,
		                    nullptr, nullptr, &startup, &process)) return 2;
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
		// A deadline, not an attempt count: each connect waits up to five seconds on a service that has stopped listening.
		for (const ULONGLONG deadline = GetTickCount64() + 10000; GetTickCount64() < deadline;)
		{
			Handle ready = ConnectPipe(runner_version);
			if (ready.Get() != INVALID_HANDLE_VALUE) return 0;
			Sleep(50);
		}
		return 2;
	}

	int StopRunnerService(std::string_view runner_version)
	{
		{
			Handle service = ConnectPipe(runner_version);
			if (service.Get() == INVALID_HANDLE_VALUE) return 0;
			if (!WritePipeFrame(service.Get(), {{"id", "stop"}, {"type", "service.shutdown"}}))
				return 2;
			nlohmann::json response;
			if (ReadPipeFrame(service.Get(), response) != FrameReadResult::Ok)
			{ std::cerr << "The runner shutdown reply was not confirmed; check its sessions and retry.\n"; return 2; }
			if (!response.value("ok", false))
			{
				std::cerr << response.value("error", nlohmann::json::object()).value("message", "The runner cannot stop safely.") << '\n';
				return 2;
			}
		}
		for (int attempt = 0; attempt < 200; ++attempt)
		{
			Handle remaining = ConnectPipe(runner_version);
			if (remaining.Get() == INVALID_HANDLE_VALUE) return 0;
			Sleep(10);
		}
		return 2;
	}

	bool EnableRunnerBinaryStdio()
	{
		if (_setmode(_fileno(stdin), _O_BINARY) == -1 ||
		    _setmode(_fileno(stdout), _O_BINARY) == -1)
		{
			std::cerr << "Runner bridge could not enable binary stdio.\n";
			return false;
		}
		return true;
	}

	int RunRunnerBridge(std::string_view runner_version)
	{
		if (!EnableRunnerBinaryStdio()) return 2;
		// The bridge waits on the service without reading stdin, and a service reply can stall indefinitely (a full
		// disk, a hung request). Win32-OpenSSH keeps the session process alive while its child runs and does not end
		// that child when the client drops, and such sessions have been seen spinning a core each for hours. So once
		// the client's end of stdin is gone during such a wait, the bridge ends at once: the service owns every
		// process, nothing is lost. A client that half-closes stdin and still expects its reply is not supported;
		// no UAM client does. Between requests the bridge's own stdin read sees the closure itself, and the watcher
		// never peeks then: beside a read on an overlapped handle, a peek could corrupt it.
		struct ClientWatch
		{
			std::mutex mutex;
			bool waiting = false;
		};
		const auto watch = std::make_shared<ClientWatch>();
		std::thread([watch]
		{
			const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
			for (;; Sleep(250))
			{
				const std::scoped_lock lock(watch->mutex);
				if (!watch->waiting || PeekNamedPipe(input, nullptr, 0, nullptr, nullptr, nullptr)) continue;
				const DWORD error = GetLastError();
				if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED)
					TerminateProcess(GetCurrentProcess(), 0);
				return; // Not a pipe (an interactive console): nothing to watch.
			}
		}).detach();
		const auto set_waiting = [&watch](bool waiting)
		{
			const std::scoped_lock lock(watch->mutex);
			watch->waiting = waiting;
		};
		Handle service = ConnectPipe(runner_version);
		if (service.Get() == INVALID_HANDLE_VALUE)
		{
			std::cerr << "Runner service pipe is unavailable (Windows error " << GetLastError()
			          << ").\n";
			return 2;
		}
		for (;;)
		{
			nlohmann::json request;
			std::string error;
			const FrameReadResult input = ReadFrame(std::cin, request, &error);
			if (input == FrameReadResult::EndOfStream) return 0;
			if (input != FrameReadResult::Ok)
			{
				std::cerr << (error.empty() ? "Runner bridge input frame is invalid." : error) << '\n';
				return 2;
			}
			set_waiting(true);
			if (!WritePipeFrame(service.Get(), request))
			{
				std::cerr << "Runner bridge could not write to the service pipe (Windows error "
				          << GetLastError() << ").\n";
				return 2;
			}
			nlohmann::json response;
			if (ReadPipeFrame(service.Get(), response) != FrameReadResult::Ok)
			{
				std::cerr << "Runner bridge could not read from the service pipe (Windows error "
				          << GetLastError() << ").\n";
				return 2;
			}
			set_waiting(false);
			if (!WriteFrame(std::cout, response, &error))
			{
				std::cerr << (error.empty() ? "Runner bridge could not write its response." : error)
				          << '\n';
				return 2;
			}
		}
	}
}
