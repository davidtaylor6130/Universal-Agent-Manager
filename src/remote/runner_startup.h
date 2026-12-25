#pragma once

#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"
#include "common/platform/platform_state_fields.h"
#include "common/utils/hash_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/string_utils.h"
#include "remote/runner_protocol.h"

#include <array>
#include <chrono>
#include <filesystem>
#if defined(_WIN32)
#include <windows.h>
#endif
#include <string>
#include <thread>
#include <vector>

namespace uam::remote
{
	inline std::string RunnerStartupIdentity(const std::filesystem::path& executable)
	{
		return "uam-runner-" + hashing::Hex64Padded(hashing::Fnv1a64(paths::Utf8PathString(executable.parent_path().parent_path())));
	}

	/// <summary>Quotes one systemd argument without shell or environment expansion.</summary>
	inline std::string SystemdArgument(std::string_view argument)
	{
		std::string result = "\"";
		for (const char ch : argument)
		{
			if (ch == '\0' || ch == '\n' || ch == '\r') return {};
			if (ch == '\\' || ch == '"') result += '\\';
			if (ch == '%' || ch == '$') result += ch;
			result += ch;
		}
		return result + "\"";
	}

	inline std::string LinuxRunnerStartupUnit(const std::filesystem::path& executable,
	    const std::filesystem::path& socket)
	{
		const std::string exe = SystemdArgument(paths::Utf8PathString(executable));
		const std::string endpoint = SystemdArgument(paths::Utf8PathString(socket));
		if (!executable.is_absolute() || !socket.is_absolute() || exe.empty() || endpoint.empty()) return {};
		return "# UAM managed runner startup\n[Unit]\nDescription=Universal Agent Manager runner\n"
		    "[Service]\nType=oneshot\nRemainAfterExit=yes\nExecStart=" + exe + " start --socket " + endpoint +
		    "\n[Install]\nWantedBy=default.target\n";
	}

	/// <summary>
	/// Runs one bounded `systemctl --user` command without a shell, which the helper's process service does not offer. The output is its
	/// stdout, or its stderr when it failed and printed nothing else, so a refusal keeps its reason.
	/// </summary>
	inline ProcessExecutionResult RunUserSystemctl(IPlatformProcessService& service, const std::vector<std::string>& arguments)
	{
		constexpr std::size_t kMaximumOutputBytes = 64 * 1024;
		std::vector<std::string> argv{"systemctl", "--user"};
		argv.insert(argv.end(), arguments.begin(), arguments.end());
		ProcessExecutionResult result;
		platform::StdioProcessPlatformFields process;
		if (!service.StartStdioProcess(process, {}, argv, &result.error, {{"LC_ALL", "C"}}))
		{
			if (result.error.empty()) result.error = "systemctl could not be started.";
			return result;
		}
		service.CloseStdioProcessInput(process);
		std::string diagnostic;
		std::array<char, 4096> buffer{};
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		bool exited = false;
		for (;;)
		{
			const std::ptrdiff_t output = service.ReadStdioProcessStdout(process, buffer.data(), buffer.size());
			if (output > 0) result.output.append(buffer.data(), static_cast<std::size_t>(output));
			const std::ptrdiff_t errors = service.ReadStdioProcessStderr(process, buffer.data(), buffer.size());
			if (errors > 0) diagnostic.append(buffer.data(), static_cast<std::size_t>(errors));
			result.output_truncated = result.output.size() + diagnostic.size() > kMaximumOutputBytes;
			result.timed_out = !exited && std::chrono::steady_clock::now() >= deadline;
			if (result.output_truncated || result.timed_out) break;
			if (output > 0 || errors > 0) continue;
			if (exited) break; // One more read after the exit drained both pipes.
			exited = service.PollStdioProcessExited(process, &result.exit_code);
			if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		if (exited) service.CloseStdioProcessHandles(process);
		else
		{
			service.StopStdioProcess(process, true);
			result.exit_code = -1;
		}
		if (result.timed_out) result.error = "systemctl did not answer in time.";
		else if (result.output_truncated) result.error = "systemctl printed more than expected.";
		result.ok = result.error.empty() && result.exit_code == 0;
		if (result.exit_code != 0 && result.output.empty())
		{
			// Older systemd, 249 and 252 among them, reports a missing unit only as an error message; later versions print this state.
			const bool missing_unit = result.exit_code == 1 && diagnostic.starts_with("Failed to get unit file state for ") &&
			    diagnostic.find("No such file or directory") != std::string::npos;
			result.output = missing_unit ? "not-found\n" : std::move(diagnostic);
		}
		return result;
	}

	/// <summary>Ends a startup error with what systemctl said, when it said anything.</summary>
	inline std::string WithSystemctlReason(std::string message, const ProcessExecutionResult& result)
	{
		const std::string reason = strings::Trim(result.error.empty() ? result.output : result.error);
		return reason.empty() ? message : message + " " + reason;
	}

	inline bool ConfigureLinuxRunnerStartup(IPlatformProcessService& service,
	    const std::filesystem::path& home, const std::filesystem::path& executable,
	    const std::filesystem::path& socket, bool enabled, std::string& error)
	{
		const std::string unit = LinuxRunnerStartupUnit(executable, socket);
		if (!home.is_absolute() || unit.empty()) { error = "The runner startup paths are invalid."; return false; }
		const std::string name = RunnerStartupIdentity(executable) + ".service";
		const std::filesystem::path path = home / ".config/systemd/user" / name;
		std::error_code ec;
		if (std::filesystem::is_symlink(std::filesystem::symlink_status(path, ec)))
		{ error = "The runner startup entry cannot be a link."; return false; }
		std::string previous;
		if (std::filesystem::exists(path) && (!io::TryReadTextFile(path, previous) || !previous.starts_with("# UAM managed runner startup\n")))
		{ error = "Another application owns this startup entry."; return false; }
		const auto run = [&service](const std::vector<std::string>& args)
		{ return RunUserSystemctl(service, args); };
		if (!enabled && previous.empty()) return true;
		const ProcessExecutionResult registration = run({"is-enabled", name});
		const bool previously_enabled = registration.output == "enabled\n" || registration.output == "enabled-runtime\n";
		const bool runtime_enabled = registration.output.starts_with("enabled-runtime");
		if (registration.output != "enabled\n" && registration.output != "enabled-runtime\n" &&
		    registration.output != "disabled\n" && registration.output != "static\n" &&
		    registration.output != "indirect\n" && registration.output != "masked\n" &&
		    registration.output != "masked-runtime\n" && registration.output != "not-found\n")
		{ error = WithSystemctlReason("Runner startup requires a working systemd user session.", registration); return false; }
		const auto restore_registration = [&]()
		{
			return runtime_enabled ? run({"enable", "--runtime", name})
			    : run({previously_enabled ? "enable" : "disable", name});
		};
		if (enabled)
		{
			if (!io::WriteTextFile(path, unit)) { error = "The runner login entry could not be written."; return false; }
			const ProcessExecutionResult reload = run({"daemon-reload"});
			const ProcessExecutionResult activate = reload.exit_code == 0
			    ? (previously_enabled ? reload : run({"enable", name})) : reload;
			if (activate.exit_code == 0 && run({"is-enabled", "--quiet", name}).exit_code == 0) return true;
			const ProcessExecutionResult rollback = previously_enabled ? ProcessExecutionResult{} : restore_registration();
			const bool restored = previous.empty() ? (std::filesystem::remove(path, ec) && !ec) : io::WriteTextFile(path, previous);
			(void)run({"daemon-reload"});
			if ((!previously_enabled && rollback.exit_code != 0) || !restored)
			{ error = "Runner startup failed and its previous registration could not be fully restored."; return false; }
			error = WithSystemctlReason("Runner startup requires a working systemd user session.", activate);
			return false;
		}
		const ProcessExecutionResult deactivate = run({"disable", name});
		if (deactivate.exit_code != 0)
		{
			const ProcessExecutionResult rollback = restore_registration();
			error = WithSystemctlReason("Runner startup could not be disabled.", deactivate);
			if (rollback.exit_code != 0) error += " The previous registration could not be restored.";
			return false;
		}
		if (!std::filesystem::remove(path, ec) || ec)
		{
			const ProcessExecutionResult rollback = restore_registration();
			error = "The runner login entry could not be removed.";
			if (rollback.exit_code != 0) error += " The previous registration could not be restored.";
			return false;
		}
		(void)run({"daemon-reload"});
		return true;
	}
}

#if defined(_WIN32)
namespace uam::remote
{
	inline bool IsOwnedWindowsRunnerStartupValue(const std::wstring& value, const std::filesystem::path& executable)
	{
		if (!value.starts_with(L"\"") || !value.ends_with(L"\" start")) return false;
		const std::filesystem::path previous(value.substr(1, value.size() - 8));
		if (!previous.is_absolute() || previous.filename() != L"uam-runner.exe") return false;
		std::error_code error;
		return std::filesystem::equivalent(previous.parent_path().parent_path(), executable.parent_path().parent_path(), error) && !error;
	}

	/// <summary>Changes only this helper root's per-user Run value; existing jobs stay running.</summary>
	inline bool ConfigureWindowsRunnerStartup(const std::filesystem::path& executable, bool enabled, std::string& error)
	{
		if (!executable.is_absolute()) { error = "The runner startup path is invalid."; return false; }
		const std::wstring name = paths::PathFromUtf8(RunnerStartupIdentity(executable)).native();
		const std::wstring value = L"\"" + executable.native() + L"\" start";
		HKEY key = nullptr;
		if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
		    KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
		{ error = "The user's login registry could not be opened."; return false; }
		std::array<wchar_t, 8192> previous{};
		DWORD bytes = static_cast<DWORD>(previous.size() * sizeof(wchar_t));
		DWORD kind = 0;
		const LSTATUS queried = RegQueryValueExW(key, name.c_str(), nullptr, &kind, reinterpret_cast<BYTE*>(previous.data()), &bytes);
		if (queried != ERROR_FILE_NOT_FOUND && (queried != ERROR_SUCCESS || kind != REG_SZ || bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t) != 0 ||
		    previous[bytes / sizeof(wchar_t) - 1] != L'\0' || wcslen(previous.data()) != bytes / sizeof(wchar_t) - 1 ||
		    !IsOwnedWindowsRunnerStartupValue(std::wstring(previous.data()), executable)))
		{
			RegCloseKey(key);
			error = "Another entry owns this runner login registration."; return false;
		}
		const LSTATUS changed = enabled ? RegSetValueExW(key, name.c_str(), 0, REG_SZ,
		    reinterpret_cast<const BYTE*>(value.c_str()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)))
		    : RegDeleteValueW(key, name.c_str());
		RegCloseKey(key);
		if (changed != ERROR_SUCCESS && !(!enabled && changed == ERROR_FILE_NOT_FOUND))
		{ error = "The runner login registration could not be changed."; return false; }
		return true;
	}
}
#endif
