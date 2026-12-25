#include "common/platform/platform_services.h"
#include "common/platform/child_process_priority.h"
#include "common/platform/platform_state_fields.h"
#include "common/utils/uuid.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace uam::platform_linux_impl
{
	namespace
	{
		void CloseFd(int& descriptor)
		{
			if (descriptor >= 0) (void)close(descriptor);
			descriptor = -1;
		}

		int ExitCode(int status)
		{
			if (WIFEXITED(status)) return WEXITSTATUS(status);
			if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
			return -1;
		}

		/// A started process keeps only its three standard streams. Anything else it inherited outlives the helper inside it:
		/// a service socket then still accepts connections nobody answers, and another session's input pipe never reports its end.
		/// Runs between fork and exec, so only async-signal-safe calls.
		void CloseInheritedDescriptors()
		{
#if defined(SYS_close_range)
			if (syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
#endif
			// ponytail: kernels before 5.9 close up to the descriptor limit one by one; the cap bounds a host with a huge limit.
			rlimit limit{};
			const rlim_t end = getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < 65536 ? limit.rlim_cur : 65536;
			for (rlim_t descriptor = 3; descriptor < end; ++descriptor) (void)close(static_cast<int>(descriptor));
		}

		std::ptrdiff_t ReadNonBlocking(int descriptor, char* buffer,
		                              std::size_t size, std::string* error_out)
		{
			if (descriptor < 0) return 0;
			for (;;)
			{
				const ssize_t count = read(descriptor, buffer, size);
				if (count >= 0) return static_cast<std::ptrdiff_t>(count);
				if (errno == EINTR) continue;
				if (errno == EAGAIN || errno == EWOULDBLOCK) return -2;
				if (error_out != nullptr) *error_out = std::strerror(errno);
				return -1;
			}
		}

		std::shared_ptr<uam::platform::AsyncByteWriter> CreateWriter(
		    int descriptor, std::string* error_out)
		{
			const int writer = fcntl(descriptor, F_DUPFD_CLOEXEC, 0); // dup() would hand this session's input pipe to every process started later.
			if (writer < 0)
			{
				if (error_out != nullptr) *error_out = std::strerror(errno);
				return {};
			}
			const int flags = fcntl(writer, F_GETFL, 0);
			if (flags < 0 || fcntl(writer, F_SETFL, flags | O_NONBLOCK) != 0)
			{
				if (error_out != nullptr) *error_out = std::strerror(errno);
				(void)close(writer);
				return {};
			}
			return std::make_shared<uam::platform::AsyncByteWriter>(
			    [writer](const char* bytes, std::size_t size,
			             std::string& error) -> std::ptrdiff_t
			    {
				    const ssize_t written = write(writer, bytes, size);
				    if (written >= 0) return written;
				    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 0;
				    error = std::strerror(errno);
				    return -1;
			    },
			    [writer] { (void)close(writer); });
		}

		class LinuxProcessService final : public IPlatformProcessService
		{
		  public:
			uam::platform::StandardInputReadResult ReadStandardInput(char* buffer, std::size_t capacity) const override
			{
				using uam::platform::StandardInputReadStatus;
				if (buffer == nullptr || capacity == 0) return {};
				pollfd input{STDIN_FILENO, POLLIN, 0};
				const int ready = poll(&input, 1, 0);
				if (ready == 0 || (ready < 0 && errno == EINTR))
					return {StandardInputReadStatus::Pending, 0};
				if (ready < 0 || (input.revents & (POLLERR | POLLNVAL)) != 0) return {};
				if ((input.revents & (POLLIN | POLLHUP)) == 0)
					return {StandardInputReadStatus::Pending, 0};
				// Sole consumer: a ready redirected pipe cannot be drained by a competing reader.
				const ssize_t count = read(STDIN_FILENO, buffer, capacity);
				if (count > 0) return {StandardInputReadStatus::Data, static_cast<std::size_t>(count)};
				if (count == 0) return {StandardInputReadStatus::EndOfStream, 0};
				if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
					return {StandardInputReadStatus::Pending, 0};
				return {};
			}

			bool SupportsDetachedProcesses() const override { return true; }
			bool PopulateLocalTime(std::time_t value, std::tm* output) const override
			{
				return output != nullptr && localtime_r(&value, output) != nullptr;
			}
			std::string BuildShellCommandWithWorkingDirectory(
			    const std::filesystem::path&, const std::string&) const override { return {}; }
			bool CaptureCommandOutput(const std::string&, std::string*, int*,
			                          std::string* error_out) const override
			{
				if (error_out != nullptr) *error_out = "Captured shell commands are unavailable in the runner.";
				return false;
			}
			int NormalizeCapturedCommandExitCode(int status) const override { return status; }
			ProcessExecutionResult ExecuteCommand(const std::string&, int,
			                                      std::stop_token) const override
			{
				ProcessExecutionResult result;
				result.error = "Shell commands are unavailable in the runner.";
				return result;
			}

			bool StartStdioProcess(
			    uam::platform::StdioProcessPlatformFields& process,
			    const std::filesystem::path& working_directory,
			    const std::vector<std::string>& argv, std::string* error_out,
			    const std::vector<std::pair<std::string, std::string>>& environment) const override
			{
				std::error_code directory_error; // A folder this user cannot search is a failed start, not an exception.
				// An empty working directory inherits the current one, matching macOS and Windows.
				if (argv.empty() || argv.front().empty() || (!working_directory.empty() &&
				    (!working_directory.is_absolute() || !std::filesystem::is_directory(working_directory, directory_error))))
				{
					if (error_out != nullptr) *error_out = "A valid command and an empty or absolute working directory are required.";
					return false;
				}
				for (const auto& [name, value] : environment)
				{
					if (name.empty() || name.find('=') != std::string::npos ||
					    name.find('\0') != std::string::npos || value.find('\0') != std::string::npos)
					{
						if (error_out != nullptr) *error_out = "Invalid process environment override.";
						return false;
					}
				}
				if (process.deferred_reap_complete && !process.deferred_reap_complete->load(std::memory_order_acquire))
				{
					if (error_out != nullptr) *error_out = "The previous process exit has not been observed.";
					return false;
				}
				int input[2] = {-1, -1};
				int output[2] = {-1, -1};
				int diagnostic[2] = {-1, -1};
				if (pipe2(input, O_CLOEXEC) != 0 || pipe2(output, O_CLOEXEC) != 0 ||
				    pipe2(diagnostic, O_CLOEXEC) != 0)
				{
					if (error_out != nullptr) *error_out = std::strerror(errno);
					for (int* pair : {input, output, diagnostic})
					{
						CloseFd(pair[0]);
						CloseFd(pair[1]);
					}
					return false;
				}
				// Built before fork: the child of this multithreaded process may only make async-signal-safe calls, and a
				// setenv or allocation there can wait forever on a lock another thread held at fork (#871).
				std::map<std::string, std::string> environment_values;
				for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry)
				{
					const std::string value(*entry);
					const std::size_t separator = value.find('=');
					if (separator != 0 && separator != std::string::npos) environment_values[value.substr(0, separator)] = value.substr(separator + 1);
				}
				for (const auto& [name, value] : environment) environment_values[name] = value; // A later override wins, as setenv did.
				std::vector<std::string> environment_entries;
				environment_entries.reserve(environment_values.size());
				for (const auto& [name, value] : environment_values) environment_entries.push_back(name + "=" + value);
				std::vector<char*> child_environment;
				child_environment.reserve(environment_entries.size() + 1);
				for (std::string& entry : environment_entries) child_environment.push_back(entry.data());
				child_environment.push_back(nullptr);
				std::vector<char*> arguments;
				arguments.reserve(argv.size() + 1);
				for (const std::string& argument : argv) arguments.push_back(const_cast<char*>(argument.c_str()));
				arguments.push_back(nullptr);
				// Read before fork: the child may only make async-signal-safe calls.
				// Never raise: a helper already running at or below this niceness passes its own on unchanged.
				int child_nice = uam::platform::SpawnPriorityFor(uam::platform::CurrentChildProcessClass()).unix_nice;
				errno = 0;
				const int current_nice = getpriority(PRIO_PROCESS, 0);
				if (child_nice != 0 && errno == 0 && current_nice >= child_nice) child_nice = 0;
				const pid_t child = fork();
				if (child < 0)
				{
					if (error_out != nullptr) *error_out = std::strerror(errno);
					for (int* pair : {input, output, diagnostic})
					{
						CloseFd(pair[0]);
						CloseFd(pair[1]);
					}
					return false;
				}
				if (child == 0)
				{
					(void)setpgid(0, 0);
					// Agent and background work runs niced; the provider's own children inherit it. Best effort.
					if (child_nice != 0) (void)setpriority(PRIO_PROCESS, 0, child_nice);
					(void)std::signal(SIGPIPE, SIG_DFL); // The runner service ignores SIGPIPE; an ignored signal would survive exec.
					if ((!working_directory.empty() && chdir(working_directory.c_str()) != 0) ||
					    dup2(input[0], STDIN_FILENO) < 0 ||
					    dup2(output[1], STDOUT_FILENO) < 0 ||
					    dup2(diagnostic[1], STDERR_FILENO) < 0)
						_exit(126);
					CloseInheritedDescriptors();
					// execvp searches the PATH of `environ`, so an overridden PATH still finds the program.
					environ = child_environment.data();
					execvp(arguments.front(), arguments.data());
					_exit(127);
				}
				CloseFd(input[0]);
				CloseFd(output[1]);
				CloseFd(diagnostic[1]);
				process.stdin_write_fd = input[1];
				process.stdout_read_fd = output[0];
				process.stderr_read_fd = diagnostic[0];
				process.child_pid = child;
				process.deferred_reap_complete.reset();
				for (const int descriptor : {process.stdout_read_fd, process.stderr_read_fd})
				{
					const int flags = fcntl(descriptor, F_GETFL, 0);
					if (flags >= 0) (void)fcntl(descriptor, F_SETFL, flags | O_NONBLOCK);
				}
				return true;
			}

			bool StartStdioProcessWithInput(
			    uam::platform::StdioProcessPlatformFields& process,
			    const std::filesystem::path& working_directory,
			    const std::vector<std::string>& argv, std::string_view input,
			    std::string* error_out,
			    const std::vector<std::pair<std::string, std::string>>& environment) const override
			{
				if (!StartStdioProcess(process, working_directory, argv, error_out, environment)) return false;
				if (!WriteToStdioProcess(process, input.data(), input.size(), error_out))
				{
					StopStdioProcess(process, true);
					return false;
				}
				CloseStdioProcessInput(process);
				return true;
			}

			void CloseStdioProcessHandles(uam::platform::StdioProcessPlatformFields& process) const override
			{
				process.stdin_writer.reset();
				CloseFd(process.stdin_write_fd);
				CloseFd(process.stdout_read_fd);
				CloseFd(process.stderr_read_fd);
				process.child_pid = -1;
			}
			bool WriteToStdioProcess(uam::platform::StdioProcessPlatformFields& process,
			                         const char* bytes, std::size_t size,
			                         std::string* error_out) const override
			{
				if (bytes == nullptr || size == 0) return true;
				if (process.stdin_write_fd < 0)
				{
					if (error_out != nullptr) *error_out = "stdin pipe is closed.";
					return false;
				}
				if (process.stdin_writer == nullptr)
					process.stdin_writer = CreateWriter(process.stdin_write_fd, error_out);
				return process.stdin_writer != nullptr &&
				       process.stdin_writer->Enqueue(bytes, size, error_out);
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
				if (process.stdin_write_fd < 0)
				{
					if (error_out) *error_out = "stdin pipe handle is closed.";
					return false;
				}
				if (process.stdin_writer == nullptr)
					process.stdin_writer = CreateWriter(process.stdin_write_fd, error_out);
				const std::shared_ptr<uam::platform::AsyncByteWriter> writer = process.stdin_writer;
				return writer != nullptr && writer->EnqueueObserved(bytes, len, receipt_out, error_out);
			}

			void CloseStdioProcessInput(uam::platform::StdioProcessPlatformFields& process) const override
			{
				if (process.stdin_writer != nullptr)
					(void)process.stdin_writer->Flush(uam::platform::kAsyncInputCloseDrainTimeout);
				process.stdin_writer.reset();
				CloseFd(process.stdin_write_fd);
			}
			void TerminateStdioProcess(uam::platform::StdioProcessPlatformFields& process,
			                           bool fast_exit) const override
			{
				if (process.child_pid <= 0) return;
				const pid_t child = process.child_pid;
				const auto signal_process = [child](int signal)
				{
					(void)kill(-child, signal);
					(void)kill(child, signal);
				};
				signal_process(fast_exit ? SIGKILL : SIGTERM);
				int status = 0;
				const auto wait_bounded = [&]
				{
					for (int attempt = 0; attempt < 100; ++attempt)
					{
						const pid_t result = waitpid(child, &status, WNOHANG);
						if (result == child || (result < 0 && errno == ECHILD)) return true;
						std::this_thread::sleep_for(std::chrono::milliseconds(10));
					}
					return false;
				};
				if (!wait_bounded() && !fast_exit)
				{
					signal_process(SIGKILL);
					(void)wait_bounded();
				}
				const pid_t final_result = waitpid(child, &status, WNOHANG);
				if (final_result == 0 || (final_result < 0 && errno != ECHILD))
				{
					process.deferred_reap_complete = std::make_shared<std::atomic<bool>>(false);
					const std::shared_ptr<std::atomic<bool>> completion = process.deferred_reap_complete;
					std::thread([child, completion]
					{
						int child_status = 0;
						pid_t result;
						do { result = waitpid(child, &child_status, 0); } while (result < 0 && errno == EINTR);
						if (result == child || (result < 0 && errno == ECHILD))
							completion->store(true, std::memory_order_release);
					}).detach();
				}

				process.child_pid = -1;
			}
			void StopStdioProcess(uam::platform::StdioProcessPlatformFields& process,
			                      bool fast_exit) const override
			{
				TerminateStdioProcess(process, fast_exit);
				CloseStdioProcessHandles(process);
			}
			std::ptrdiff_t ReadStdioProcessStdout(
			    uam::platform::StdioProcessPlatformFields& process, char* buffer,
			    std::size_t size, std::string* error_out) const override
			{
				return ReadNonBlocking(process.stdout_read_fd, buffer, size, error_out);
			}
			std::ptrdiff_t ReadStdioProcessStderr(
			    uam::platform::StdioProcessPlatformFields& process, char* buffer,
			    std::size_t size, std::string* error_out) const override
			{
				return ReadNonBlocking(process.stderr_read_fd, buffer, size, error_out);
			}
			bool PollStdioProcessExited(uam::platform::StdioProcessPlatformFields& process,
			                            int* exit_code_out) const override
			{
				if (process.child_pid <= 0)
					return !process.deferred_reap_complete || process.deferred_reap_complete->load(std::memory_order_acquire);
				int status = 0;
				const pid_t result = waitpid(process.child_pid, &status, WNOHANG);
				if (result == 0) return false;
				if (result == process.child_pid || (result < 0 && errno == ECHILD))
				{
					if (exit_code_out != nullptr)
						*exit_code_out = result == process.child_pid ? ExitCode(status) : -1;
					process.child_pid = -1;
					return true;
				}
				return false;
			}
			std::filesystem::path ResolveCurrentExecutablePath() const override
			{
				std::array<char, 4096> path{};
				const ssize_t size = readlink("/proc/self/exe", path.data(), path.size() - 1);
				return size > 0 ? std::filesystem::path(std::string(path.data(), static_cast<std::size_t>(size))) : std::filesystem::path{};
			}
			std::unique_ptr<uam::platform::DataRootLock> TryAcquireDataRootLock(
			    const std::filesystem::path&, std::string*) const override { return {}; }
			uintmax_t NativeGeminiSessionMaxFileBytes() const override { return 0; }
			std::size_t NativeGeminiSessionMaxMessages() const override { return 0; }
			std::string GenerateUuid() const override
			{
				// Raw syscall: the runner must still load on remote hosts whose glibc predates getrandom().
				std::array<std::uint8_t, 16> bytes{};
				std::size_t filled = 0;
				while (filled < bytes.size())
				{
					const long read = syscall(SYS_getrandom, bytes.data() + filled, bytes.size() - filled, 0);
					if (read > 0) filled += static_cast<std::size_t>(read);
					else if (read < 0 && errno == EINTR) continue;
					else break;
				}
				if (filled < bytes.size())
				{
					// Kernels before 3.17 lack getrandom; /dev/urandom is the equivalent source there.
					const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
					filled = 0;
					while (fd >= 0 && filled < bytes.size())
					{
						const ssize_t read = ::read(fd, bytes.data() + filled, bytes.size() - filled);
						if (read > 0) filled += static_cast<std::size_t>(read);
						else if (read < 0 && errno == EINTR) continue;
						else break;
					}
					if (fd >= 0) close(fd);
					// Same failure contract as macOS and Windows: no identifier rather than a weak one.
					if (filled < bytes.size()) return {};
				}
				return uam::uuid::FormatUuidV4(bytes);
			}
			bool LaunchShellAt(const std::filesystem::path&, std::string* error_out) const override
			{
				if (error_out != nullptr) *error_out = "Shell launch is unavailable in the runner.";
				return false;
			}
			void SetKeepSystemAwake(bool) const override {}
			bool EmbeddedBrowserUsesMockKeychain() const override { return false; }
		};
	}

	IPlatformProcessService& GetLinuxProcessService()
	{
		static LinuxProcessService service;
		return service;
	}
}
