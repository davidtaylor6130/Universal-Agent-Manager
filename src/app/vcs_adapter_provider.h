#pragma once

#include "app/vcs_adapter_registry.h"
#include "app/vcs_commit_service.h"
#include "common/platform/adapter_process_platform.h"
#include "common/vcs/vcs_provider_declaration.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// The read-only side of an external VCS adapter (#522, protocol v1 in docs/reference/vcs-adapter-protocol.md): one
/// adapter process per local workspace, started on first use in an empty folder UAM owns, spoken to over JSON-RPC lines
/// with the protocol's limits. A stopped adapter starts again only on the next request; after three stops within ten
/// minutes it stays off for that workspace until turned back on. Actions only open an http(s) URL or reveal a workspace
/// item, after UAM checks the target.
class IPlatformFileDialogService;

namespace uam::vcs_adapter
{
	inline constexpr std::size_t kMaxMessageBytes = 4U * 1024U * 1024U;
	inline constexpr std::size_t kMaxStatusFiles = 10000;
	inline constexpr std::size_t kMaxStderrBytes = 64U * 1024U;
	inline constexpr std::size_t kMaxActions = 8;
	inline constexpr std::size_t kMaxErrorMessageChars = 200;
	inline constexpr int kInitializeTimeoutMs = 5000;
	inline constexpr int kRequestTimeoutMs = 10000;
	inline constexpr int kStopsBeforeTurnedOff = 3;
	inline constexpr std::chrono::minutes kStopWindow{10};
	/// Deeper JSON in a reply is a protocol violation: copying or comparing very deep values recurses in UAM.
	inline constexpr int kMaxJsonDepth = 64;

	struct AdapterAction
	{
		std::string id;
		std::string label;
		/// `openUrl` or `openFile`.
		std::string kind;
		/// A fixed action's URL or file; empty for one resolved from `context`.
		std::string target;
		/// `path` and/or `revision` for an action resolved when pressed.
		std::vector<std::string> context;
	};

	struct AdapterHandshake
	{
		std::string id;
		std::string name;
		std::string version;
		std::vector<vcs::VcsCapability> capabilities;
		std::vector<AdapterAction> actions;
	};

	/// <summary>What pressing an action does once UAM has checked it: open `url`, or reveal `file` in the file manager.</summary>
	struct ResolvedAction
	{
		std::string kind;
		std::string url;
		std::filesystem::path file;
	};

	/// <summary>Validates an `initialize` result. Returns one plain line naming the problem, or empty.</summary>
	std::string ParseHandshake(const nlohmann::json& result, AdapterHandshake& out);
	/// <summary>Empty when `url` is an absolute http or https URL with a host and no user name or password.</summary>
	std::string CheckUrlTarget(std::string_view url);
	/// <summary>Empty when `target` (`.`, a normalized workspace-relative path or an absolute path inside the workspace)
	/// names an existing item inside `workspace`, by text and again after resolving links; `resolved` is that item.</summary>
	std::string CheckFileTarget(const std::filesystem::path& workspace, std::string_view target, std::filesystem::path& resolved);
	/// <summary>Shows a resolved file action's item in the file manager, selected in its parent folder, whether it is a
	/// file or a folder, with the select-only reveal. It is never opened: opening a folder such as `Tool.app` or a Windows
	/// shell folder would run it, so an item that has gone is refused rather than answered by opening its parent.
	/// Empty on success, otherwise one plain line.</summary>
	std::string RevealResolvedFile(const ResolvedAction& action, const IPlatformFileDialogService& files);
	using uam::platform::EscapedDescendants;
	using uam::platform::KillUnchangedProcesses;
	using uam::platform::MinimalEnvironment;
	using uam::platform::ProcessIdentity;
	using uam::platform::ReadProcessIdentity;
	/// <summary>One plain line of at most 200 characters.</summary>
	std::string OneLine(std::string_view text);

	/// <summary>How to start an adapter; the session replaces `start_folder` contents never, and removes it when it stops.</summary>
	struct AdapterLaunch
	{
		std::vector<std::string> argv;
		std::filesystem::path start_folder;
		std::vector<std::pair<std::string, std::string>> environment;
	};

	/// <summary>One adapter for one local workspace. Every call is serialised; each may start the adapter, and each
	/// failure that stops it counts toward turning it off. Thread-safe.</summary>
	class AdapterVcsProvider
	{
	  public:
		/// <summary>`notice` receives the one plain line shown through the notification system when the adapter stops or is
		/// turned off. `remote` marks an SSH workspace, which version 1 refuses.</summary>
		AdapterVcsProvider(AdapterRegistration adapter, std::filesystem::path workspace, std::filesystem::path sessions_root, bool remote,
		    std::function<void(const std::string&)> notice = {});
		~AdapterVcsProvider();
		AdapterVcsProvider(const AdapterVcsProvider&) = delete;
		AdapterVcsProvider& operator=(const AdapterVcsProvider&) = delete;

		/// <summary>The handshake once the adapter has started; empty before.</summary>
		AdapterHandshake Declaration() const;
		bool Declares(vcs::VcsCapability capability) const;

		/// <summary>Every registered workspace folder. An adapter inside one is not started, as Settings already says.</summary>
		void SetWorkspaces(std::vector<std::filesystem::path> workspaces);
		/// <summary>Starts the adapter when it is not running; empty on success.</summary>
		std::string Start();

		/// <summary>Fills the status for the workspace; on failure `status.error` holds one plain line.</summary>
		void Status(bool include_line_stats, VcsCommitStatus& status);
		std::string Diff(const std::string& path, std::string* error_out);
		VcsHistoryPage History(const VcsHistoryRequest& request);
		std::string RevisionDiff(const std::string& revision, const std::string& path, std::string* error_out);
		/// <summary>Branch names, at most one current; empty with `error` on failure.</summary>
		std::vector<std::string> Branches(std::string& current, std::string& error);
		/// <summary>Resolves and checks the action; empty on success with `out` ready to use.</summary>
		std::string ResolveAction(const std::string& action_id, const std::string& path, const std::string& revision, ResolvedAction& out);

		/// <summary>Never waits for a request in flight.</summary>
		bool TurnedOff() const;
		/// <summary>Settings turns the adapter back on for this workspace; the stop history is forgotten at its next
		/// request. Never waits for a request in flight.</summary>
		void TurnOn();
		/// <summary>Sends `shutdown` and stops the process tree. Not counted as a stop. `retire` (registration changed or
		/// removed) also ends a request in flight, uncounted, and keeps this object from ever starting the adapter
		/// again.</summary>
		void Shutdown(bool retire = false);
		/// <summary>UAM is quitting: a request in flight returns at once, and nothing starts again. Never waits.</summary>
		void Abort();
		/// <summary>At exit: stops the process at once unless a request holds it (that request returns on Abort).</summary>
		void StopNowIfIdle();
		/// <summary>The last standard-error text kept for the diagnostic log.</summary>
		std::string StderrTail() const;
		/// <summary>The plain lines to show through the notification system since the last call, oldest first.</summary>
		std::vector<std::string> TakeNotices();
		const AdapterRegistration& Registration() const { return m_adapter; }

#if defined(UAM_VCS_ADAPTER_TEST_HOOKS)
		// Defined here and compiled only into test sources (CMake defines the macro for them alone), so no application
		// build, whatever it is configured with, contains a way to skip the approval check.
		/// <summary>Test hook: replaces the launch UAM builds from the registration and skips its approval check.</summary>
		void SetLaunchForTests(AdapterLaunch launch)
		{
			const std::lock_guard lock(m_mutex);
			m_launch_override = std::move(launch);
			m_launch_overridden = true;
		}
		/// <summary>Test hook: a shorter per-request limit, so a hang test need not wait the full 10 s.</summary>
		void SetRequestTimeoutForTests(int milliseconds)
		{
			const std::lock_guard lock(m_mutex);
			m_request_timeout_ms = milliseconds;
		}
#endif

	  private:
		struct Process;
		struct Reply
		{
			bool ok = false;
			nlohmann::json result;
			int code = 0;
			std::string error;
		};

		/// One plain line once UAM is closing or the adapter was changed or removed; empty while it may be used.
		std::string EndedReason() const;
		std::string EnsureStartedLocked();
		Reply CallLocked(std::string_view method, nlohmann::json params, int timeout_ms);
		void RecordStopLocked(std::string_view reason);
		void StopProcessLocked(bool graceful, std::string_view reason = {});

		mutable std::mutex m_mutex;
		AdapterRegistration m_adapter;
		std::filesystem::path m_workspace;
		std::vector<std::filesystem::path> m_workspaces;
		std::filesystem::path m_sessions_root;
		bool m_remote = false;
		std::function<void(const std::string&)> m_notice;
		std::vector<std::string> m_notices;
		std::unique_ptr<Process> m_process;
		AdapterHandshake m_handshake;
		std::deque<std::chrono::steady_clock::time_point> m_stops;
		std::atomic<bool> m_turned_off{false};
		std::atomic<bool> m_turn_on_requested{false};
		std::atomic<bool> m_retired{false};
		std::atomic<bool> m_aborted{false};
		/// A handshake refusal, kept until the registration changes (which replaces this object), so a refresh does
		/// not hash and start a refused adapter again.
		std::string m_refusal;
		std::string m_stderr_tail;
		bool m_launch_overridden = false;
		AdapterLaunch m_launch_override;
		int m_request_timeout_ms = kRequestTimeoutMs;
		long long m_next_id = 1;
	};
	/// <summary>An adapter the commit panel may offer: registered with an approval on record. The approval is checked
	/// in full (every covered file hashed) only when the adapter starts.</summary>
	struct AdapterChoice
	{
		std::string id;
		std::string name;
	};
	std::vector<AdapterChoice> AdapterChoices(const std::filesystem::path& data_root);

	/// <summary>The one adapter process for this adapter and workspace, kept for the app's lifetime and started on first
	/// use. A registration changed or removed in Settings replaces or refuses it. `workspaces` are the registered workspace
	/// folders the launch check covers beside `workspace`. Empty with `error` when not registered.</summary>
	std::shared_ptr<AdapterVcsProvider> AdapterFor(const std::filesystem::path& data_root, std::string_view adapter_id, const std::filesystem::path& workspace,
	    bool remote, std::string& error, std::vector<std::filesystem::path> workspaces = {});
	/// <summary>How many workspaces have this adapter turned off after repeated stops.</summary>
	std::size_t TurnedOffWorkspaceCount(std::string_view adapter_id);
	/// <summary>The key of one adapter process: the adapter and its workspace, normalised.</summary>
	std::string AdapterKey(std::string_view adapter_id, const std::filesystem::path& workspace);
	/// <summary>UAM is quitting: every request in flight returns at once and nothing starts again. Never waits; call it
	/// before CEF shuts down.</summary>
	void AbortAll();
	/// <summary>Settings removed the adapter: every process for it stops, and nothing starts it again. Waits up to a few
	/// seconds per workspace for an adapter that ignores `shutdown`, or until AbortAll.</summary>
	void ForgetAdapter(std::string_view adapter_id);
	/// <summary>Settings turns the adapter back on in every workspace where it was turned off.</summary>
	void TurnOnAdapter(std::string_view adapter_id);
} // namespace uam::vcs_adapter
