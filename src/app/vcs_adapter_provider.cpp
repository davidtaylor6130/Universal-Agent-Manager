#include "app/vcs_adapter_provider.h"

#include "common/constants/app_constants.h"
#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"
#include "common/platform/platform_state_fields.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/env_utils.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <array>
#include <map>
#include <optional>
#include <cctype>
#include <random>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <signal.h>
#include <sys/types.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#endif

namespace uam::vcs_adapter
{
	namespace
	{
		namespace fs = std::filesystem;

		constexpr std::string_view kStoppedMessage = "stopped";

		/// True only for a JSON `true`; any other value, or a missing key, is false and never throws.
		bool IsTrue(const nlohmann::json& object, const char* key)
		{
			return object.is_object() && object.contains(key) && object[key].is_boolean() && object[key].get<bool>();
		}

		bool ValidId(std::string_view id)
		{
			return id.size() >= 2 && id.size() <= 32 && id.front() >= 'a' && id.front() <= 'z' &&
			    std::ranges::all_of(id, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
		}

		bool OneLineOfAtMost(const nlohmann::json& value, std::size_t max_chars)
		{
			if (!value.is_string()) return false;
			const std::string& text = value.get_ref<const std::string&>();
			const std::size_t chars = static_cast<std::size_t>(std::ranges::count_if(text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
			return chars >= 1 && chars <= max_chars && std::ranges::none_of(text, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
		}

		/// Repository-relative, `/`-separated, with no `.`, `..` or empty parts.
		bool ValidRelativePath(const nlohmann::json& value)
		{
			if (!value.is_string()) return false;
			const std::string& path = value.get_ref<const std::string&>();
			if (path.empty() || path.front() == '/' || path.find('\\') != std::string::npos || path.find('\0') != std::string::npos ||
			    (path.size() > 1 && path[1] == ':'))
				return false;
			for (std::size_t start = 0;;)
			{
				const std::size_t end = path.find('/', start);
				const std::string_view part = std::string_view(path).substr(start, end == std::string::npos ? std::string::npos : end - start);
				if (part.empty() || part == "." || part == "..") return false;
				if (end == std::string::npos) return true;
				start = end + 1;
			}
		}

		std::optional<vcs::VcsCapability> CapabilityFromId(std::string_view id)
		{
			// Every capability UAM knows, so a name of one version 1 does not allow is named as such rather than as unknown.
			for (int index = 0; index <= static_cast<int>(vcs::VcsCapability::Merge); ++index)
				if (const auto capability = static_cast<vcs::VcsCapability>(index); vcs::VcsCapabilityId(capability) == id) return capability;
			return std::nullopt;
		}

		/// Version 1 is read-only: only these may be declared.
		bool AllowedInVersion1(vcs::VcsCapability capability)
		{
			return capability == vcs::VcsCapability::Status || capability == vcs::VcsCapability::Diff || capability == vcs::VcsCapability::History ||
			    capability == vcs::VcsCapability::BranchList;
		}

		/// UAM's own status spelling, as Git's porcelain gives it, so the commit panel reads adapter rows like Git's.
		std::string UamStatusCode(std::string_view status)
		{
			if (status == "added") return " A";
			if (status == "modified") return " M";
			if (status == "deleted") return " D";
			if (status == "renamed") return " R";
			if (status == "untracked") return "??";
			if (status == "conflicted") return "UU";
			return {};
		}

		bool IsNetworkPath(std::string_view target)
		{
			return target.starts_with("//") || target.starts_with("\\\\") || target.starts_with("/\\") || target.starts_with("\\/");
		}

		/// The last line or so of an adapter's standard error for the diagnostic log, never shown to the person.
		std::string StderrSummary(const std::string& tail)
		{
			std::string text = tail.size() > 1024 ? tail.substr(tail.size() - 1024) : tail;
			while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
			std::ranges::replace_if(text, [](char c) { return static_cast<unsigned char>(c) < 0x20; }, ' ');
			return text;
		}

		std::string NewSessionName(std::string_view adapter_id)
		{
			std::random_device device;
			std::mt19937_64 generator(device());
			constexpr char kDigits[] = "0123456789abcdef";
			std::string name = std::string(adapter_id) + "-";
			for (int index = 0; index < 12; ++index) name.push_back(kDigits[generator() & 15]);
			return name;
		}
	} // namespace

	std::string OneLine(std::string_view text)
	{
		std::string line;
		std::size_t chars = 0;
		for (const char c : text)
		{
			const unsigned char byte = static_cast<unsigned char>(c);
			const bool continuation = (byte & 0xC0) == 0x80;
			if (!continuation && chars == kMaxErrorMessageChars) break;
			if (!continuation) ++chars;
			line.push_back(byte < 0x20 || byte == 0x7f ? ' ' : c);
		}
		return line;
	}

	std::string ParseHandshake(const nlohmann::json& result, AdapterHandshake& out)
	{
		if (!result.is_object() || !result.contains("protocolVersion") || !result["protocolVersion"].is_number_integer() || result["protocolVersion"].get<long long>() != 1)
			return "speaks a protocol version UAM does not support.";
		const auto adapter = result.find("adapter");
		if (adapter == result.end() || !adapter->is_object() || !adapter->contains("id") || !(*adapter)["id"].is_string() ||
		    !ValidId((*adapter)["id"].get_ref<const std::string&>()) || !adapter->contains("name") || !OneLineOfAtMost((*adapter)["name"], 40))
			return "gave an invalid id or name.";
		AdapterHandshake parsed;
		parsed.id = (*adapter)["id"].get<std::string>();
		if (parsed.id == "git" || parsed.id == "svn") return "uses a reserved id.";
		parsed.name = (*adapter)["name"].get<std::string>();
		if (adapter->contains("version") && (*adapter)["version"].is_string()) parsed.version = OneLine((*adapter)["version"].get<std::string>());
		const auto capabilities = result.find("capabilities");
		if (capabilities == result.end() || !capabilities->is_array()) return "did not list its capabilities.";
		for (const nlohmann::json& name : *capabilities)
		{
			const std::optional<vcs::VcsCapability> capability = name.is_string() ? CapabilityFromId(name.get_ref<const std::string&>()) : std::nullopt;
			if (!capability) return "declared a capability UAM does not know.";
			if (!AllowedInVersion1(*capability)) return "declared " + std::string(vcs::VcsCapabilityId(*capability)) + ", which version 1 does not allow.";
			if (std::ranges::find(parsed.capabilities, *capability) != parsed.capabilities.end()) return "declared a capability twice.";
			parsed.capabilities.push_back(*capability);
		}
		if (const auto actions = result.find("actions"); actions != result.end())
		{
			if (!actions->is_array()) return "listed its actions in a form UAM cannot read.";
			if (actions->size() > kMaxActions) return "declared more than 8 actions.";
			std::set<std::string> ids;
			for (const nlohmann::json& entry : *actions)
			{
				AdapterAction action;
				if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string() || !ValidId(entry["id"].get_ref<const std::string&>()) ||
				    !ids.insert(entry["id"].get<std::string>()).second || !entry.contains("label") || !OneLineOfAtMost(entry["label"], 32))
					return "declared an action with an invalid id or label.";
				action.id = entry["id"].get<std::string>();
				action.label = entry["label"].get<std::string>();
				if (!entry.contains("kind") || !entry["kind"].is_string() || (entry["kind"] != "openUrl" && entry["kind"] != "openFile"))
					return "declared an action that does not only open a URL or a file.";
				action.kind = entry["kind"].get<std::string>();
				const bool has_target = entry.contains("target");
				const bool has_context = entry.contains("context");
				if (has_target == has_context) return "declared an action with both or neither of a target and a context.";
				if (has_target)
				{
					if (!entry["target"].is_string()) return "declared an action with an invalid target.";
					action.target = entry["target"].get<std::string>();
				}
				else
				{
					if (!entry["context"].is_array() || entry["context"].empty()) return "declared an action with an invalid context.";
					for (const nlohmann::json& item : entry["context"])
					{
						if (!item.is_string() || (item != "path" && item != "revision") || std::ranges::find(action.context, item.get<std::string>()) != action.context.end())
							return "declared an action with an invalid context.";
						action.context.push_back(item.get<std::string>());
					}
				}
				parsed.actions.push_back(std::move(action));
			}
		}
		out = std::move(parsed);
		return "";
	}

	std::string CheckUrlTarget(std::string_view url)
	{
		const std::size_t scheme_end = url.find("://");
		if (scheme_end == std::string_view::npos) return "The action's address is not a web address.";
		std::string scheme(url.substr(0, scheme_end));
		std::ranges::transform(scheme, scheme.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (scheme != "http" && scheme != "https") return "The action's address is not an http or https address.";
		if (std::ranges::any_of(url, [](char c) { const unsigned char byte = static_cast<unsigned char>(c); return byte <= 0x20 || byte == 0x7f || c == '\\'; }))
			return "The action's address is not valid.";
		const std::string_view rest = url.substr(scheme_end + 3);
		const std::string_view authority = rest.substr(0, rest.find_first_of("/?#"));
		if (authority.find('@') != std::string_view::npos) return "The action's address contains a user name or password.";
		const std::string_view host = authority.substr(0, authority.starts_with('[') ? authority.find(']') + 1 : authority.find(':'));
		if (host.empty() || host == "[]") return "The action's address has no host.";
		return "";
	}

	std::string CheckFileTarget(const fs::path& workspace, std::string_view target, fs::path& resolved)
	{
		if (target.empty() || std::ranges::any_of(target, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }))
			return "The action's file is not valid.";
		if (IsNetworkPath(target)) return "The action's file is on a network path.";
		const fs::path given = uam::paths::PathFromUtf8(target);
		const fs::path root = uam::paths::LexicallyNormalPath(workspace);
		fs::path candidate;
		if (given.is_absolute()) candidate = uam::paths::LexicallyNormalPath(given);
		else if (given.has_root_name() || given.has_root_directory()) return "The action's file is outside the workspace.";
		else
		{
			const fs::path relative = given.lexically_normal();
			if (!relative.empty() && *relative.begin() == "..") return "The action's file is outside the workspace.";
			candidate = uam::paths::LexicallyNormalPath(root / relative);
		}
		if (!uam::paths::HasExactPathPrefix(candidate, root)) return "The action's file is outside the workspace.";
		std::error_code exists_error;
		if (!fs::exists(candidate, exists_error) || exists_error) return "The action's file does not exist.";
		// Checked again after resolving links, so a link inside the workspace cannot reveal something outside it.
		if (!uam::paths::IsSameOrInsideRoot(root, candidate)) return "The action's file is outside the workspace.";
		resolved = candidate;
		return "";
	}

#if !defined(_WIN32)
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
			for (fs::directory_iterator it("/proc", error), end; !error && it != end; it.increment(error))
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

	std::string RevealResolvedFile(const ResolvedAction& action, const IPlatformFileDialogService& files)
	{
		if (action.kind != "openFile" || action.file.empty()) return "This action does not show a file.";
		// Gone since it was checked: refused, because the platform's ordinary reveal would open the parent instead.
		std::error_code exists_error;
		if (!fs::exists(fs::symlink_status(action.file, exists_error)) || exists_error) return "The item is no longer there.";
		std::string error;
		if (files.SelectPathInFileManager(action.file, &error)) return "";
		return error.empty() ? "The item could not be shown in the file manager." : OneLine(error);
	}

	std::vector<std::pair<std::string, std::string>> MinimalEnvironment()
	{
		std::vector<std::pair<std::string, std::string>> environment;
#if defined(_WIN32)
		for (const char* name : {"PATH", "USERPROFILE", "LANG", "LC_ALL", "LC_CTYPE", "TEMP", "TMP", "SYSTEMROOT", "WINDIR", "COMSPEC", "PATHEXT"})
#else
		for (const char* name : {"PATH", "HOME", "LANG", "LC_ALL", "LC_CTYPE", "TMPDIR", "TMP", "TEMP"})
#endif
			if (const std::optional<std::string> value = uam::env::GetNonEmptyString(name)) environment.emplace_back(name, *value);
#if defined(_WIN32)
		environment.emplace_back("NoDefaultCurrentDirectoryInExePath", "1");
#endif
		return environment;
	}

	struct AdapterVcsProvider::Process
	{
		uam::platform::StdioProcessPlatformFields fields;
		fs::path start_folder;
		std::string stdout_buffer;
		bool running = false;
	};

	AdapterVcsProvider::AdapterVcsProvider(AdapterRegistration adapter, fs::path workspace, fs::path sessions_root, bool remote, std::function<void(const std::string&)> notice)
	    : m_adapter(std::move(adapter)), m_workspace(std::move(workspace)), m_sessions_root(std::move(sessions_root)), m_remote(remote), m_notice(std::move(notice))
	{
	}

	AdapterVcsProvider::~AdapterVcsProvider()
	{
		Shutdown();
	}

	AdapterHandshake AdapterVcsProvider::Declaration() const
	{
		const std::lock_guard lock(m_mutex);
		return m_handshake;
	}

	bool AdapterVcsProvider::Declares(vcs::VcsCapability capability) const
	{
		const std::lock_guard lock(m_mutex);
		return std::ranges::find(m_handshake.capabilities, capability) != m_handshake.capabilities.end();
	}

	bool AdapterVcsProvider::TurnedOff() const
	{
		return m_turned_off;
	}

	void AdapterVcsProvider::TurnOn()
	{
		// The stop history belongs to the request lock, so it is cleared by the next request rather than waited for here.
		m_turn_on_requested = true;
		m_turned_off = false;
	}

	std::vector<std::string> AdapterVcsProvider::TakeNotices()
	{
		const std::lock_guard lock(m_mutex);
		return std::exchange(m_notices, {});
	}

	std::string AdapterVcsProvider::StderrTail() const
	{
		const std::lock_guard lock(m_mutex);
		return m_stderr_tail;
	}


	void AdapterVcsProvider::Shutdown(bool retire)
	{
		if (retire) m_retired = true;
		const std::lock_guard lock(m_mutex);
		StopProcessLocked(true);
	}

	void AdapterVcsProvider::Abort()
	{
		m_aborted = true;
	}

	void AdapterVcsProvider::StopNowIfIdle()
	{
		const std::unique_lock lock(m_mutex, std::try_to_lock);
		if (lock.owns_lock()) StopProcessLocked(false);
	}

	void AdapterVcsProvider::StopProcessLocked(bool graceful, std::string_view reason)
	{
		if (!m_process) return;
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
#if !defined(_WIN32)
		// Read while the adapter still lives, before its children could be handed to another parent.
		const std::vector<ProcessIdentity> escaped = m_process->fields.child_pid > 0 ? EscapedDescendants(m_process->fields.child_pid) : std::vector<ProcessIdentity>{};
#endif
		if (graceful && m_process->running && !m_aborted)
		{
			// shutdown answers null; then closing input lets the adapter exit by itself within 2 s.
			const std::string line = nlohmann::json{{"jsonrpc", "2.0"}, {"id", m_next_id++}, {"method", "shutdown"}}.dump() + "\n";
			if (service.WriteToStdioProcess(m_process->fields, line.data(), line.size())) service.CloseStdioProcessInput(m_process->fields);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
			while (std::chrono::steady_clock::now() < deadline && !service.PollStdioProcessExited(m_process->fields))
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		// The platform stops the adapter's Job Object (Windows) or process group (macOS, Linux); a descendant that left
		// the group with setsid is stopped by the walk taken above.
		service.StopStdioProcessTree(m_process->fields, std::chrono::seconds(2));
#if !defined(_WIN32)
		(void)KillUnchangedProcesses(escaped);
#endif
		if (!reason.empty())
		{
			const std::string tail = StderrSummary(m_stderr_tail);
			uam::diagnostics::Write("[vcs-adapter] " + m_adapter.id + " stopped (" + std::string(reason) + ")" + (tail.empty() ? std::string{} : "; last standard error: " + tail));
		}
		std::error_code remove_error;
		fs::remove_all(m_process->start_folder, remove_error);
		m_process.reset();
	}

	void AdapterVcsProvider::RecordStopLocked(std::string_view reason)
	{
		StopProcessLocked(false, reason);
		const auto now = std::chrono::steady_clock::now();
		m_stops.push_back(now);
		while (!m_stops.empty() && now - m_stops.front() > kStopWindow) m_stops.pop_front();
		if (static_cast<int>(m_stops.size()) >= kStopsBeforeTurnedOff)
		{
			m_turned_off = true;
			m_notices.push_back("The " + m_adapter.name + " adapter stopped three times and is turned off for this workspace. Turn it back on in Settings.");
		}
		else m_notices.push_back("The " + m_adapter.name + " adapter stopped responding.");
		if (m_notice) m_notice(m_notices.back());
	}

	std::string AdapterVcsProvider::EnsureStartedLocked()
	{
		if (m_aborted) return "UAM is closing.";
		if (m_retired) return "This version-control adapter changed in Settings. Refresh to use it again.";
		if (m_remote) return "VCS adapters run only on this computer for now.";
		if (m_turn_on_requested.exchange(false)) m_stops.clear();
		if (m_turned_off) return "The " + m_adapter.name + " adapter is turned off for this workspace. Turn it back on in Settings.";
		if (m_process && m_process->running) return "";
		if (!m_refusal.empty()) return m_refusal;
		AdapterLaunch launch;
		if (m_launch_overridden) launch = m_launch_override;
		else
		{
			if (!IsApproved(m_adapter, {m_workspace})) return "Review and allow the " + m_adapter.name + " adapter in Settings first.";
#if defined(_WIN32)
			// ponytail: the platform launcher adds to UAM's own environment, so Windows adapters still inherit it; the
			// minimal environment there needs a launcher option.
			launch.environment = MinimalEnvironment();
#else
			// `env -i` starts the adapter with only the minimal environment, never UAM's provider keys or proxy settings.
			if (m_adapter.executable.find('=') != std::string::npos) return "The " + m_adapter.name + " adapter's program path cannot contain '='.";
			launch.argv = {"/usr/bin/env", "-i"};
			for (const auto& [name, value] : MinimalEnvironment()) launch.argv.push_back(name + "=" + value);
#endif
			launch.argv.push_back(m_adapter.executable);
			launch.argv.insert(launch.argv.end(), m_adapter.arguments.begin(), m_adapter.arguments.end());
		}
		// An empty folder UAM owns, so a program run by bare name is never found in the repository.
		launch.start_folder = m_sessions_root / NewSessionName(m_adapter.id.empty() ? "adapter" : m_adapter.id);
		std::error_code create_error;
		if (!fs::create_directories(launch.start_folder, create_error) || create_error) return "UAM could not prepare a folder for the " + m_adapter.name + " adapter.";
		auto process = std::make_unique<Process>();
		process->start_folder = launch.start_folder;
		std::string start_error;
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		if (!service.StartStdioProcess(process->fields, launch.start_folder, launch.argv, &start_error, launch.environment))
		{
			fs::remove_all(launch.start_folder, create_error);
			return "The " + m_adapter.name + " adapter could not start.";
		}
		process->running = true;
		m_process = std::move(process);
		m_handshake = {};
		const Reply reply = CallLocked("initialize", {{"protocolVersion", 1}, {"client", {{"name", "UAM"}, {"version", std::string(uam::constants::kAppVersion).substr(1)}}},
		    {"workspace", {{"path", uam::paths::Utf8PathString(m_workspace)}}},
		    {"limits", {{"maxMessageBytes", kMaxMessageBytes}, {"requestTimeoutMs", kRequestTimeoutMs}}}}, kInitializeTimeoutMs);
		if (!reply.ok) return reply.error;
		AdapterHandshake handshake;
		if (const std::string problem = ParseHandshake(reply.result, handshake); !problem.empty())
		{
			StopProcessLocked(false);
			// A refused adapter is not a stop: it would answer the same way again, so the refusal stands until the
			// registration changes.
			m_refusal = OneLine("UAM refused the " + m_adapter.name + " adapter: it " + problem);
			return m_refusal;
		}
		m_handshake = std::move(handshake);
		return "";
	}

	AdapterVcsProvider::Reply AdapterVcsProvider::CallLocked(std::string_view method, nlohmann::json params, int timeout_ms)
	{
		Reply reply;
		const auto stopped = [&](std::string_view reason)
		{
			RecordStopLocked(reason);
			reply.error = "The " + m_adapter.name + " adapter stopped responding.";
			return reply;
		};
		const auto closing = [&]
		{
			// Quitting is not a stop: nothing is counted or shown, and the process is left to the exit path.
			reply.error = "UAM is closing.";
			return reply;
		};
		if (m_aborted) return closing();
		if (!m_process || !m_process->running) return stopped(kStoppedMessage);
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		const long long id = m_next_id++;
		nlohmann::json request{{"jsonrpc", "2.0"}, {"id", id}, {"method", std::string(method)}};
		if (!params.is_null()) request["params"] = std::move(params);
		const std::string line = request.dump() + "\n";
		if (!service.WriteToStdioProcess(m_process->fields, line.data(), line.size())) return stopped("write failed");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
		std::array<char, 64 * 1024> buffer{};
		for (;;)
		{
			// Standard error is drained so a chatty adapter never blocks; only the last 64 KiB is kept.
			if (m_aborted) return closing();
			// Each pass drains a bounded amount, so an adapter that writes standard error without pause cannot keep UAM
			// from reading its answer or from the request limit; the limit is also checked between reads.
			std::size_t drained = 0;
			for (std::ptrdiff_t count; drained < 4 * kMaxStderrBytes && (count = service.ReadStdioProcessStderr(m_process->fields, buffer.data(), buffer.size())) > 0;)
			{
				drained += static_cast<std::size_t>(count);
				m_stderr_tail.append(buffer.data(), static_cast<std::size_t>(count));
				if (m_stderr_tail.size() > kMaxStderrBytes) m_stderr_tail.erase(0, m_stderr_tail.size() - kMaxStderrBytes);
				if (std::chrono::steady_clock::now() >= deadline) return stopped("timeout");
			}
			const std::size_t newline = m_process->stdout_buffer.find('\n');
			if (newline != std::string::npos)
			{
				const std::string message = m_process->stdout_buffer.substr(0, newline);
				m_process->stdout_buffer.erase(0, newline + 1);
				if (message.size() > kMaxMessageBytes) return stopped("oversize");
				// The parser itself does not recurse, but copying or comparing a deep value does, so anything nested
				// deeper than any reply needs is refused while it is read.
				bool too_deep = false;
				const nlohmann::json::parser_callback_t depth_limit = [&too_deep](int depth, nlohmann::json::parse_event_t, nlohmann::json&)
				{
					if (depth <= kMaxJsonDepth) return true;
					too_deep = true;
					return false;
				};
				const nlohmann::json parsed = nlohmann::json::parse(message, depth_limit, false);
				if (too_deep) return stopped("nesting");
				// Anything but the answer to this request on standard output breaks the protocol.
				if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("id") || parsed["id"] != id) return stopped("protocol");
				if (const auto error = parsed.find("error"); error != parsed.end())
				{
					reply.code = error->is_object() && error->contains("code") && (*error)["code"].is_number_integer() ? (*error)["code"].get<int>() : -32603;
					const std::string text = error->is_object() && error->contains("message") && (*error)["message"].is_string() ? (*error)["message"].get<std::string>() : "failed.";
					reply.error = OneLine(m_adapter.name + ": " + text);
					return reply;
				}
				if (!parsed.contains("result")) return stopped("protocol");
				reply.ok = true;
				reply.result = parsed["result"];
				return reply;
			}
			if (m_process->stdout_buffer.size() > kMaxMessageBytes) return stopped("oversize");
			const std::ptrdiff_t count = service.ReadStdioProcessStdout(m_process->fields, buffer.data(), buffer.size());
			if (count > 0)
			{
				m_process->stdout_buffer.append(buffer.data(), static_cast<std::size_t>(count));
				continue;
			}
			if (count == 0 || count != -2 || service.PollStdioProcessExited(m_process->fields)) return stopped("exited");
			if (std::chrono::steady_clock::now() >= deadline) return stopped("timeout");
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}

	void AdapterVcsProvider::Status(bool include_line_stats, VcsCommitStatus& status)
	{
		const std::lock_guard lock(m_mutex);
		status.workspace_directory = uam::paths::Utf8PathString(m_workspace);
		if (const std::string error = EnsureStartedLocked(); !error.empty())
		{
			status.available = false;
			status.error = error;
			return;
		}
		if (std::ranges::find(m_handshake.capabilities, vcs::VcsCapability::Status) == m_handshake.capabilities.end())
		{
			status.error = "The " + m_adapter.name + " adapter does not report status.";
			return;
		}
		const Reply reply = CallLocked("vcs/status", {{"includeLineStats", include_line_stats}}, m_request_timeout_ms);
		if (!reply.ok)
		{
			status.available = false;
			status.error = reply.error;
			return;
		}
		const nlohmann::json& result = reply.result;
		const auto unreadable = [&]
		{
			status.available = false;
			status.changed_files.clear();
			status.error = "The " + m_adapter.name + " adapter sent a status UAM cannot read.";
		};
		if (!result.is_object() || !result.contains("files") || !result["files"].is_array() || result["files"].size() > kMaxStatusFiles) return unreadable();
		if (result.contains("branchOrRevision") && result["branchOrRevision"].is_string()) status.branch_or_revision = OneLine(result["branchOrRevision"].get<std::string>());
		std::set<std::string> seen;
		for (const nlohmann::json& entry : result["files"])
		{
			if (!entry.is_object() || !ValidRelativePath(entry.value("path", nlohmann::json{})) || !entry.contains("status") || !entry["status"].is_string()) return unreadable();
			VcsChangedFile file;
			file.path = entry["path"].get<std::string>();
			file.status = UamStatusCode(entry["status"].get_ref<const std::string&>());
			if (file.status.empty() || !seen.insert(file.path).second) return unreadable();
			if (file.status == " R")
			{
				if (!ValidRelativePath(entry.value("previousPath", nlohmann::json{}))) return unreadable();
				file.previous_path = entry["previousPath"].get<std::string>();
			}
			if (entry.contains("additions") && entry["additions"].is_number_unsigned()) file.additions = static_cast<int>(std::min<std::uint64_t>(entry["additions"].get<std::uint64_t>(), 1u << 30));
			if (entry.contains("deletions") && entry["deletions"].is_number_unsigned()) file.deletions = static_cast<int>(std::min<std::uint64_t>(entry["deletions"].get<std::uint64_t>(), 1u << 30));
			file.binary = IsTrue(entry, "binary");
			status.changed_files.push_back(std::move(file));
		}
		status.available = true;
		status.line_stats_ready = include_line_stats;
		if (IsTrue(result, "truncated")) status.warning = "The " + m_adapter.name + " adapter listed only some of the changed files.";
	}

	std::string AdapterVcsProvider::Diff(const std::string& path, std::string* error_out)
	{
		const std::lock_guard lock(m_mutex);
		const auto fail = [error_out](std::string error) { if (error_out) *error_out = std::move(error); return std::string{}; };
		if (std::string error = EnsureStartedLocked(); !error.empty()) return fail(std::move(error));
		if (std::ranges::find(m_handshake.capabilities, vcs::VcsCapability::Diff) == m_handshake.capabilities.end()) return fail("The " + m_adapter.name + " adapter does not show diffs.");
		if (!ValidRelativePath(path)) return fail("The file path is not valid.");
		const Reply reply = CallLocked("vcs/diff", {{"path", path}}, m_request_timeout_ms);
		if (!reply.ok) return fail(reply.error);
		if (!reply.result.is_object() || !reply.result.contains("patch") || !reply.result["patch"].is_string()) return fail("The " + m_adapter.name + " adapter sent a diff UAM cannot read.");
		if (IsTrue(reply.result, "tooLarge")) return fail("This diff is too large to show.");
		if (IsTrue(reply.result, "binary")) return fail("This file is binary.");
		return reply.result["patch"].get<std::string>();
	}

	VcsHistoryPage AdapterVcsProvider::History(const VcsHistoryRequest& request)
	{
		const std::lock_guard lock(m_mutex);
		VcsHistoryPage page;
		if (std::string error = EnsureStartedLocked(); !error.empty())
		{
			page.error = std::move(error);
			return page;
		}
		if (std::ranges::find(m_handshake.capabilities, vcs::VcsCapability::History) == m_handshake.capabilities.end())
		{
			page.error = "The " + m_adapter.name + " adapter has no history.";
			return page;
		}
		nlohmann::json params{{"limit", std::clamp(request.limit, 1, 200)}};
		if (!request.before.empty()) params["before"] = request.before;
		if (!request.search.empty()) params["search"] = request.search;
		const Reply reply = CallLocked("vcs/history", std::move(params), m_request_timeout_ms);
		if (!reply.ok)
		{
			page.error = reply.error;
			return page;
		}
		const nlohmann::json& result = reply.result;
		if (!result.is_object() || !result.contains("entries") || !result["entries"].is_array() || result["entries"].size() > 200)
		{
			page.error = "The " + m_adapter.name + " adapter sent history UAM cannot read.";
			return page;
		}
		for (const nlohmann::json& item : result["entries"])
		{
			if (!item.is_object() || !item.contains("revision") || !item["revision"].is_string())
			{
				page = {};
				page.error = "The " + m_adapter.name + " adapter sent history UAM cannot read.";
				return page;
			}
			VcsHistoryEntry entry;
			entry.revision = OneLine(item["revision"].get<std::string>());
			for (const char* field : {"author", "date", "message"})
				if (item.contains(field) && item[field].is_string()) (field == std::string_view("author") ? entry.author : field == std::string_view("date") ? entry.date : entry.message) = item[field].get<std::string>();
			if (item.contains("paths") && item["paths"].is_array())
				for (const nlohmann::json& changed : item["paths"])
					if (changed.is_object() && ValidRelativePath(changed.value("path", nlohmann::json{})))
						entry.paths.push_back({changed.contains("action") && changed["action"].is_string() ? OneLine(changed["action"].get<std::string>()) : std::string{"M"}, changed["path"].get<std::string>(), {}, {}, {}});
			page.entries.push_back(std::move(entry));
		}
		if (result.contains("next") && result["next"].is_string()) page.next = result["next"].get<std::string>();
		return page;
	}

	std::string AdapterVcsProvider::RevisionDiff(const std::string& revision, const std::string& path, std::string* error_out)
	{
		const std::lock_guard lock(m_mutex);
		const auto fail = [error_out](std::string error) { if (error_out) *error_out = std::move(error); return std::string{}; };
		if (std::string error = EnsureStartedLocked(); !error.empty()) return fail(std::move(error));
		if (std::ranges::find(m_handshake.capabilities, vcs::VcsCapability::History) == m_handshake.capabilities.end()) return fail("The " + m_adapter.name + " adapter has no history.");
		if (!ValidRelativePath(path) || revision.empty()) return fail("The revision or path is not valid.");
		const Reply reply = CallLocked("vcs/revisionDiff", {{"revision", revision}, {"path", path}}, m_request_timeout_ms);
		if (!reply.ok) return fail(reply.error);
		if (!reply.result.is_object() || !reply.result.contains("patch") || !reply.result["patch"].is_string()) return fail("The " + m_adapter.name + " adapter sent a diff UAM cannot read.");
		if (IsTrue(reply.result, "tooLarge")) return fail("This diff is too large to show.");
		return reply.result["patch"].get<std::string>();
	}

	std::vector<std::string> AdapterVcsProvider::Branches(std::string& current, std::string& error)
	{
		const std::lock_guard lock(m_mutex);
		current.clear();
		if (error = EnsureStartedLocked(); !error.empty()) return {};
		if (std::ranges::find(m_handshake.capabilities, vcs::VcsCapability::BranchList) == m_handshake.capabilities.end())
		{
			error = "The " + m_adapter.name + " adapter does not list branches.";
			return {};
		}
		const Reply reply = CallLocked("vcs/branchList", nlohmann::json::object(), m_request_timeout_ms);
		if (!reply.ok)
		{
			error = reply.error;
			return {};
		}
		std::vector<std::string> names;
		if (!reply.result.is_object() || !reply.result.contains("branches") || !reply.result["branches"].is_array())
		{
			error = "The " + m_adapter.name + " adapter sent branches UAM cannot read.";
			return {};
		}
		for (const nlohmann::json& branch : reply.result["branches"])
		{
			if (!branch.is_object() || !OneLineOfAtMost(branch.value("name", nlohmann::json{}), 255) || std::ranges::find(names, branch["name"].get<std::string>()) != names.end() ||
			    (IsTrue(branch, "current") && !current.empty()))
			{
				error = "The " + m_adapter.name + " adapter sent branches UAM cannot read.";
				current.clear();
				return {};
			}
			names.push_back(branch["name"].get<std::string>());
			if (IsTrue(branch, "current")) current = names.back();
		}
		return names;
	}

	std::string AdapterVcsProvider::ResolveAction(const std::string& action_id, const std::string& path, const std::string& revision, ResolvedAction& out)
	{
		const std::lock_guard lock(m_mutex);
		if (std::string error = EnsureStartedLocked(); !error.empty()) return error;
		const auto action = std::ranges::find(m_handshake.actions, action_id, &AdapterAction::id);
		if (action == m_handshake.actions.end()) return "This action is not available.";
		std::string kind = action->kind;
		std::string target = action->target;
		if (target.empty())
		{
			nlohmann::json context = nlohmann::json::object();
			if (std::ranges::find(action->context, "path") != action->context.end())
			{
				if (!ValidRelativePath(path)) return "Select a changed file first.";
				context["path"] = path;
			}
			if (std::ranges::find(action->context, "revision") != action->context.end())
			{
				if (revision.empty()) return "Select a revision first.";
				context["revision"] = revision;
			}
			const Reply reply = CallLocked("actions/resolve", {{"actionId", action_id}, {"context", std::move(context)}}, m_request_timeout_ms);
			if (!reply.ok) return reply.error;
			if (!reply.result.is_object() || !reply.result.contains("kind") || !reply.result["kind"].is_string() || !reply.result.contains("target") || !reply.result["target"].is_string())
				return "The " + m_adapter.name + " adapter sent an action UAM cannot use.";
			// A resolved action keeps the kind it declared.
			if (reply.result["kind"] != kind) return "The " + m_adapter.name + " adapter changed what this action opens.";
			target = reply.result["target"].get<std::string>();
		}
		ResolvedAction resolved;
		resolved.kind = kind;
		if (kind == "openUrl")
		{
			if (std::string error = CheckUrlTarget(target); !error.empty()) return error;
			resolved.url = target;
		}
		else if (std::string error = CheckFileTarget(m_workspace, target, resolved.file); !error.empty()) return error;
		out = std::move(resolved);
		return "";
	}
	namespace
	{
		struct Host
		{
			std::mutex mutex;
			std::map<std::string, std::shared_ptr<AdapterVcsProvider>> providers;
			std::set<std::string> cleaned_session_roots;
			bool exiting = false;
		};

		Host& TheHost();

		/// At exit every request in flight returns, and each idle adapter is stopped with its tree and its session
		/// folder removed. One still holding a request is left to close by itself when UAM's end of its input closes;
		/// its folder is removed the next time UAM starts an adapter.
		void StopAllAtExit()
		{
			std::vector<std::shared_ptr<AdapterVcsProvider>> providers;
			{
				Host& host = TheHost();
				const std::unique_lock lock(host.mutex, std::try_to_lock);
				if (!lock.owns_lock()) return;
				host.exiting = true;
				for (const auto& entry : host.providers) providers.push_back(entry.second);
			}
			for (const auto& provider : providers) provider->Abort();
			for (const auto& provider : providers) provider->StopNowIfIdle();
		}

		/// Never destroyed, so no static destructor runs after the platform services are gone; StopAllAtExit is
		/// registered once it exists and so runs before them.
		Host& TheHost()
		{
			static Host* host = []
			{
				Host* created = new Host();
				std::atexit(&StopAllAtExit);
				return created;
			}();
			return *host;
		}


		/// The providers for one adapter, copied under the host lock so no caller waits on a provider while holding it.
		std::vector<std::shared_ptr<AdapterVcsProvider>> ProvidersFor(std::string_view adapter_id, bool remove)
		{
			Host& host = TheHost();
			const std::string prefix = std::string(adapter_id) + '\n';
			std::vector<std::shared_ptr<AdapterVcsProvider>> found;
			const std::lock_guard lock(host.mutex);
			for (auto it = host.providers.begin(); it != host.providers.end();)
			{
				if (!it->first.starts_with(prefix)) { ++it; continue; }
				found.push_back(it->second);
				it = remove ? host.providers.erase(it) : std::next(it);
			}
			return found;
		}
	} // namespace

	std::string AdapterKey(std::string_view adapter_id, const fs::path& workspace)
	{
		return std::string(adapter_id) + '\n' + uam::paths::Utf8PathString(uam::paths::LexicallyNormalPath(workspace));
	}

	void AbortAll()
	{
		std::vector<std::shared_ptr<AdapterVcsProvider>> providers;
		{
			Host& host = TheHost();
			const std::lock_guard lock(host.mutex);
			host.exiting = true;
			for (const auto& entry : host.providers) providers.push_back(entry.second);
		}
		for (const auto& provider : providers) provider->Abort();
	}

	std::vector<AdapterChoice> AdapterChoices(const fs::path& data_root)
	{
		Registry registry;
		std::string error;
		std::vector<AdapterChoice> choices;
		if (!Load(data_root, registry, &error)) return choices;
		for (const AdapterRegistration& adapter : registry.adapters)
			if (!adapter.approved_fingerprint.empty()) choices.push_back({adapter.id, adapter.name});
		return choices;
	}

	std::shared_ptr<AdapterVcsProvider> AdapterFor(const fs::path& data_root, std::string_view adapter_id, const fs::path& workspace, bool remote, std::string& error)
	{
		if (remote)
		{
			error = "VCS adapters run only on this computer for now.";
			return {};
		}
		if (workspace.empty())
		{
			error = "This chat has no workspace folder.";
			return {};
		}
		Registry registry;
		if (!Load(data_root, registry, &error)) return {};
		const AdapterRegistration* adapter = Find(registry, adapter_id);
		if (adapter == nullptr)
		{
			// Removed in Settings while a panel still named it: stop whatever still runs for it.
			ForgetAdapter(adapter_id);
			error = "This version-control adapter is no longer registered.";
			return {};
		}
		const fs::path sessions_root = data_root / "vcs-adapter-sessions";
		Host& host = TheHost();
		std::shared_ptr<AdapterVcsProvider> stale;
		std::shared_ptr<AdapterVcsProvider> provider;
		{
			const std::lock_guard lock(host.mutex);
			if (host.exiting)
			{
				error = "UAM is closing.";
				return {};
			}
			// Folders an earlier run left behind (an adapter still busy at exit, or a crash) belong to no process now.
			if (host.cleaned_session_roots.insert(uam::paths::Utf8PathString(sessions_root)).second)
			{
				// Under the lock, so no adapter starting at the same moment has its new folder removed.
				std::error_code clean_error;
				fs::remove_all(sessions_root, clean_error);
			}
			std::shared_ptr<AdapterVcsProvider>& slot = host.providers[AdapterKey(adapter_id, workspace)];
			// A registration changed in Settings (command or approval) starts a fresh process on its next use.
			if (slot && !(slot->Registration() == *adapter)) stale = std::exchange(slot, {});
			if (!slot) slot = std::make_shared<AdapterVcsProvider>(*adapter, workspace, sessions_root, false);
			provider = slot;
		}
		if (stale) stale->Shutdown(true);
		return provider;
	}

	std::size_t TurnedOffWorkspaceCount(std::string_view adapter_id)
	{
		const std::vector<std::shared_ptr<AdapterVcsProvider>> providers = ProvidersFor(adapter_id, false);
		return static_cast<std::size_t>(std::ranges::count_if(providers, [](const auto& provider) { return provider->TurnedOff(); }));
	}

	void TurnOnAdapter(std::string_view adapter_id)
	{
		for (const auto& provider : ProvidersFor(adapter_id, false)) provider->TurnOn();
	}

	void ForgetAdapter(std::string_view adapter_id)
	{
		for (const auto& provider : ProvidersFor(adapter_id, true)) provider->Shutdown(true);
	}
} // namespace uam::vcs_adapter
