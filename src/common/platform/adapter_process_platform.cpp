#include "common/platform/adapter_process_platform.h"

#include "common/platform/platform_state_fields.h"
#include "common/utils/env_utils.h"

#include <string_view>

#if !defined(_WIN32)
#include <signal.h>
#include <sys/types.h>

#include <algorithm>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#else
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#endif
#endif

namespace uam::platform
{
#if defined(_WIN32)
	std::optional<ProcessIdentity> ReadProcessIdentity(int)
	{
		return std::nullopt;
	}

	std::vector<ProcessIdentity> EscapedDescendants(int)
	{
		return {};
	}

	std::vector<ProcessIdentity> EscapedDescendants(const StdioProcessPlatformFields&)
	{
		return {};
	}

	std::size_t KillUnchangedProcesses(const std::vector<ProcessIdentity>&)
	{
		return 0;
	}
#else
	namespace
	{
		struct ProcessRow
		{
			ProcessIdentity identity;
			pid_t parent = 0;
			pid_t group = 0;
		};

#if defined(__APPLE__)
		ProcessRow RowFrom(const kinfo_proc& process)
		{
			const timeval& start = process.kp_proc.p_starttime;
			return {{process.kp_proc.p_pid, static_cast<std::uint64_t>(start.tv_sec) * 1000000ULL + static_cast<std::uint64_t>(start.tv_usec)},
			    process.kp_eproc.e_ppid, process.kp_eproc.e_pgid};
		}
#else
		/// Fields of /proc/<pid>/stat after the command name, which may itself hold spaces or brackets.
		std::optional<ProcessRow> ReadProcStat(pid_t pid)
		{
			std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
			std::string text;
			if (!std::getline(stat, text)) return std::nullopt;
			const std::size_t close = text.rfind(')');
			if (close == std::string::npos || close + 2 > text.size()) return std::nullopt;
			std::istringstream rest(text.substr(close + 2));
			std::vector<std::string> fields;
			for (std::string field; rest >> field;) fields.push_back(field);
			// From field 3 (state): parent is field 4, group field 5, start time field 22.
			if (fields.size() < 20) return std::nullopt;
			ProcessRow row;
			row.identity.pid = pid;
			row.parent = static_cast<pid_t>(std::stol(fields[1]));
			row.group = static_cast<pid_t>(std::stol(fields[2]));
			row.identity.start = std::stoull(fields[19]);
			return row;
		}
#endif

		std::vector<ProcessRow> ProcessTable()
		{
			std::vector<ProcessRow> rows;
#if defined(__APPLE__)
			int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
			std::size_t size = 0;
			if (sysctl(mib, 3, nullptr, &size, nullptr, 0) != 0) return rows;
			std::vector<kinfo_proc> processes(size / sizeof(kinfo_proc) + 32);
			size = processes.size() * sizeof(kinfo_proc);
			if (sysctl(mib, 3, processes.data(), &size, nullptr, 0) != 0) return rows;
			processes.resize(size / sizeof(kinfo_proc));
			for (const kinfo_proc& process : processes) rows.push_back(RowFrom(process));
#else
			std::error_code error;
			for (std::filesystem::directory_iterator it("/proc", error), end; !error && it != end; it.increment(error))
			{
				const std::string name = it->path().filename().string();
				if (name.empty() || !std::ranges::all_of(name, [](unsigned char c) { return std::isdigit(c) != 0; })) continue;
				if (const std::optional<ProcessRow> row = ReadProcStat(static_cast<pid_t>(std::stol(name)))) rows.push_back(*row);
			}
#endif
			return rows;
		}
	} // namespace

	std::optional<ProcessIdentity> ReadProcessIdentity(int pid)
	{
#if defined(__APPLE__)
		int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
		kinfo_proc process{};
		std::size_t size = sizeof(process);
		if (sysctl(mib, 4, &process, &size, nullptr, 0) != 0 || size == 0) return std::nullopt;
		return RowFrom(process).identity;
#else
		const std::optional<ProcessRow> row = ReadProcStat(static_cast<pid_t>(pid));
		return row ? std::optional<ProcessIdentity>(row->identity) : std::nullopt;
#endif
	}

	std::vector<ProcessIdentity> EscapedDescendants(int root)
	{
		const std::vector<ProcessRow> rows = ProcessTable();
		std::vector<pid_t> tree{static_cast<pid_t>(root)};
		std::vector<ProcessIdentity> escaped;
		for (std::size_t index = 0; index < tree.size(); ++index)
			for (const ProcessRow& row : rows)
				if (row.parent == tree[index] && row.identity.pid > 1 && std::ranges::find(tree, row.identity.pid) == tree.end())
				{
					tree.push_back(row.identity.pid);
					// The group stop already reaches every member of the adapter's group (its id is the adapter's pid).
					if (row.group != static_cast<pid_t>(root)) escaped.push_back(row.identity);
				}
		return escaped;
	}

	std::vector<ProcessIdentity> EscapedDescendants(const StdioProcessPlatformFields& process)
	{
		return process.child_pid > 0 ? EscapedDescendants(static_cast<int>(process.child_pid)) : std::vector<ProcessIdentity>{};
	}

	std::size_t KillUnchangedProcesses(const std::vector<ProcessIdentity>& processes)
	{
		std::size_t killed = 0;
		for (const ProcessIdentity& process : processes)
		{
			// A number the system has given to a new process since it was read is not the descendant any more.
			const std::optional<ProcessIdentity> now = ReadProcessIdentity(process.pid);
			if (!now || now->start != process.start) continue;
			if (::kill(static_cast<pid_t>(process.pid), SIGKILL) == 0) ++killed;
		}
		return killed;
	}
#endif

	std::vector<std::pair<std::string, std::string>> MinimalEnvironment(const std::vector<std::string>& search_directories)
	{
#if defined(_WIN32)
		constexpr char kPathSeparator = ';';
#else
		constexpr char kPathSeparator = ':';
#endif
		std::string search_path;
		for (const std::string& directory : search_directories) search_path += (search_path.empty() ? std::string{} : std::string(1, kPathSeparator)) + directory;
		std::vector<std::pair<std::string, std::string>> environment{{"PYTHONDONTWRITEBYTECODE", "1"}};
		if (!search_path.empty()) environment.emplace_back("PATH", search_path);
#if defined(_WIN32)
		for (const char* name : {"PATH", "USERPROFILE", "LANG", "LC_ALL", "LC_CTYPE", "TEMP", "TMP", "SYSTEMROOT", "WINDIR", "COMSPEC", "PATHEXT"})
#else
		for (const char* name : {"PATH", "HOME", "LANG", "LC_ALL", "LC_CTYPE", "TMPDIR", "TMP", "TEMP"})
#endif
		{
			if (!search_path.empty() && std::string_view(name) == "PATH") continue;
			if (const std::optional<std::string> value = uam::env::GetNonEmptyString(name)) environment.emplace_back(name, *value);
		}
#if defined(_WIN32)
		environment.emplace_back("NoDefaultCurrentDirectoryInExePath", "1");
#endif
		return environment;
	}
} // namespace uam::platform
