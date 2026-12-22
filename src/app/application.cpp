#include "app/host_admission_integration.h"
#include <charconv>
#include "common/config/build_features.h"
#if UAM_ENABLE_RUNTIME_CUSTOM_ACP
#include "common/provider/custom_acp/custom_acp_provider_runtime.h"
#endif
#include "common/platform/background_thread_priority.h"
#include "include/cef_parser.h"
#include "common/discovery/management_discovery.h"
#include "common/platform/platform_speech_output.h"
#include "app/local_chat_bundle_service.h"
#include "app/storage_retention_service.h"
#include "app/pr_watch_service.h"
#include "app/timer_service.h"
#include "app/secret_request_service.h"
#include "app/data_folder_settings_service.h"
#include "app/data_folder_transition.h"
#include "include/cef_request_context.h"
#include "app/execution_routing_integration.h"
#include "app/host_load_integration.h"
#include "application.h"
#include "remote/runner_client.h"
#include <thread>
#include <system_error>
#include <cstdlib>
#include "common/utils/diagnostic_log.h"
#include "common/utils/stage_timing_summary.h"
#include "common/platform/app_crash_supervisor.h"
#include "cef/companion_server.h"

#include "agent_run_ledger.h"
#include "agent_run_scheduler.h"
#include "chat_domain_service.h"
#include "chat_lifecycle_service.h"
#include "computer_use_service.h"
#include "goal_service.h"
#include "markdown_store_service.h"
#include "persistence_coordinator.h"
#include "provider_model_catalog_service.h"
#include "provider_resolution_service.h"
#include "resource_collection_service.h"
#include "runtime_activity.h"
#include "runtime_orchestration_services.h"
#include "shell_action_service.h"
#include "theme_service.h"
#include "uam_control_service.h"
#include "cef/html_view_render_check.h"
#include "memory_service.h"

#include "common/constants/app_constants.h"
#include "common/models/app_models.h"
#include "common/paths/app_paths.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/platform/cef_sandbox_folder_access.h"
#include "common/config/custom_icon.h"
#include "common/chat/chat_branching.h"
#include "common/chat/chat_folder_store.h"
#include "common/chat/chat_repository.h"
#include "common/provider/excluded_provider_data.h"
#include "common/config/settings_normalization.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_profile.h"
#include "common/provider/provider_runtime.h"
#include "common/provider/runtime/provider_build_config.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/terminal_common.h"
#include "common/runtime/terminal/terminal_identity.h"
#include "common/runtime/terminal/terminal_lifecycle.h"
#include "common/runtime/terminal_polling.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/config/settings_store.h"
#include "common/platform/platform_services.h"
#include "common/utils/env_utils.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/string_utils.h"

#include "cef/cef_push.h"
#include "cef/cef_includes.h"
#include "cef/uam_cef_security.h"
#include "cef/state_serializer.h"
#include "cef/uam_cef_app.h"
#include "cef/uam_cef_client.h"
#include "cef/uam_query_handler.h"
#include "include/cef_path_util.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"

#include "include/cef_app.h"
#include "include/cef_task.h"
#include "include/wrapper/cef_helpers.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// uam_cef_globals — shared with uam_cef_app.cpp
// ---------------------------------------------------------------------------

namespace uam_cef_globals
{
	uam::AppState* g_app_state = nullptr;
	CefRefPtr<UamCefClient> g_client;
} // namespace uam_cef_globals

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

namespace
{
	// One p50/p95/max summary per minute that had a tick of 50 ms or more, plus single lines only from 250 ms;
	// a line per slow tick filled almost half of the retained log. UI-thread only, like the poll itself.
	uam::diagnostics::StageTimingSummary& PollTiming()
	{
		static uam::diagnostics::StageTimingSummary timing("PollTick", {"startup", "runtimes", "side_chats", "terminals", "memory", "controls", "computer_use", "shell_actions",
		    "workspace_availability", "providers", "history", "retention", "catalogs", "push", "awake"});
		return timing;
	}

	void FlushPollTiming()
	{
		if (std::optional<std::string> summary = PollTiming().Flush(std::chrono::steady_clock::now())) uam::diagnostics::Write(*summary);
	}

	volatile std::sig_atomic_t g_managementStopRequested = 0;
	void RequestManagementStop(int) { g_managementStopRequested = 1; }

	class HttpCacheClearCompletion : public CefCompletionCallback
	{
	  public:
		explicit HttpCacheClearCompletion(std::function<void()> completion) : m_completion(std::move(completion)) {}
		void OnComplete() override { m_completion(); }
	  private:
		std::function<void()> m_completion;
		IMPLEMENT_REFCOUNTING(HttpCacheClearCompletion);
	};


	void ResetRuntimeCliVersionState(uam::AppState& app)
	{
		// Ask every worker to stop before joining the first, so the joins overlap instead of queueing.
		if (app.runtime_cli_version_check_task.worker != nullptr) app.runtime_cli_version_check_task.worker->request_stop();
		for (auto& [key, task] : app.runtime_cli_install_tasks)
			if (task.worker != nullptr) task.worker->request_stop();
		uam::ResetAsyncCommandTask(app.runtime_cli_version_check_task);
		for (auto& [key, task] : app.runtime_cli_install_tasks) uam::ResetAsyncCommandTask(task);
		app.runtime_cli_install_tasks.clear();
		app.pending_cli_updates.clear();
		app.runtime_cli_version_check_task.execution_host = ExecutionHost{};
		app.runtime_cli_version_provider_id.clear();
		app.runtime_cli_version_check_queue.clear();
		app.runtime_cli_versions_by_provider_id.clear();
	}

	std::string CalculateCliVersionStateSignature(const std::unordered_map<std::string, uam::CliProviderVersionState>& states)
	{
		std::vector<const std::pair<const std::string, uam::CliProviderVersionState>*> ordered_states;
		ordered_states.reserve(states.size());

		for (const auto& entry : states)
		{
			ordered_states.push_back(&entry);
		}

		std::ranges::sort(ordered_states, [](const auto* lhs, const auto* rhs) {
			return lhs->first < rhs->first;
		});

		std::string signature;
		for (const auto* entry : ordered_states)
		{
			const std::string& provider_id = entry->first;
			const uam::CliProviderVersionState& state = entry->second;
			signature += provider_id;
			signature.push_back('\0');
			for (const std::string* field : {&state.provider_id, &state.execution_host.id, &state.execution_host.label,
			     &state.execution_host.transport, &state.execution_host.ssh_alias, &state.execution_host.platform,
			     &state.execution_host.architecture, &state.execution_host.runner_version, &state.execution_host.runner_directory,
			     &state.install_method, &state.install_command, &state.last_install_status})
			{
				signature += *field;
				signature.push_back('\0');
			}
			signature += std::to_string(state.execution_host.runner_protocol_version);
			signature.push_back('\0');
			signature += state.checked ? "1" : "0";
			signature.push_back('\0');
			signature += state.supported ? "1" : "0";
			signature.push_back('\0');
			signature += state.installed_version;
			signature.push_back('\0');
			signature += state.selected_version;
			signature.push_back('\0');
			signature += state.raw_output;
			signature.push_back('\0');
			signature += state.message;
			signature.push_back('\0');
			signature += state.install_output;
			signature.push_back('\0');
		}

		return signature;
	}

	struct RuntimeCliCompatibilitySnapshot
	{
		std::string runtime_cli_version_provider_id;
		std::string check_execution_host_id;
		bool check_running = false;
		std::string provider_state_signature;
		std::string status_line;
	};

	RuntimeCliCompatibilitySnapshot CreateCliCompatibilitySnapshot(const uam::AppState& app)
	{
		RuntimeCliCompatibilitySnapshot snapshot;
		snapshot.runtime_cli_version_provider_id = app.runtime_cli_version_provider_id;
		snapshot.check_execution_host_id = app.runtime_cli_version_check_task.execution_host.id;
		snapshot.check_running = app.runtime_cli_version_check_task.running;
		snapshot.provider_state_signature = CalculateCliVersionStateSignature(app.runtime_cli_versions_by_provider_id);
		snapshot.status_line = app.status_line;
		return snapshot;
	}

	bool IsCliCompatibilitySnapshotChanged(const RuntimeCliCompatibilitySnapshot& before, const RuntimeCliCompatibilitySnapshot& after)
	{
		if (before.runtime_cli_version_provider_id != after.runtime_cli_version_provider_id)
		{
			return true;
		}
		if (before.check_execution_host_id != after.check_execution_host_id ||
		    before.check_running != after.check_running)
		{
			return true;
		}
		if (before.provider_state_signature != after.provider_state_signature)
		{
			return true;
		}
		return before.status_line != after.status_line;
	}

	bool TerminalUiVisible(CefRefPtr<CefBrowser> browser)
	{
		if (browser == nullptr) return true;
		const CefRefPtr<CefBrowserView> view = CefBrowserView::GetForBrowser(browser);
		const CefRefPtr<CefWindow> window = view != nullptr ? view->GetWindow() : nullptr;
		return window == nullptr || (window->IsVisible() && !window->IsMinimized());
	}

	// ---- Periodic poll task ---------------------------------------------------

	/// CefTask that calls Application::PollTick() on the CEF UI thread.
	class AppPollTask : public CefTask
	{
	  public:
		AppPollTask(Application* app, std::uint64_t generation) : m_app(app), m_generation(generation)
		{
		}
		void Execute() override
		{
			if (m_app)
			{
				m_app->RunScheduledPoll(m_generation);
			}
		}

	  private:
		Application* m_app;
		std::uint64_t m_generation;
		IMPLEMENT_REFCOUNTING(AppPollTask);
	};

	class AppApplySeedMarkdownTask : public CefTask
	{
	  public:
		AppApplySeedMarkdownTask(Application* app, std::shared_ptr<std::atomic_bool> lifetime_token, bool seeded, std::string error, std::vector<ShellAction> shell_actions, bool shell_actions_unreadable, std::string destination_directory)
		    : m_app(app), m_lifetime_token(std::move(lifetime_token)), m_seeded(seeded), m_error(std::move(error)), m_shell_actions(std::move(shell_actions)), m_shell_actions_unreadable(shell_actions_unreadable), m_destination_directory(std::move(destination_directory))
		{
		}
		void Execute() override
		{
			if (m_app != nullptr && m_lifetime_token != nullptr && m_lifetime_token->load())
			{
				m_app->ApplyBundledMarkdownStoreSeed(m_seeded, std::move(m_error), std::move(m_shell_actions), m_shell_actions_unreadable, m_destination_directory);
			}
		}

	  private:
		Application* m_app;
		std::shared_ptr<std::atomic_bool> m_lifetime_token;
		bool m_seeded;
		std::string m_error;
		std::vector<ShellAction> m_shell_actions;
		bool m_shell_actions_unreadable;
		std::string m_destination_directory;
		IMPLEMENT_REFCOUNTING(AppApplySeedMarkdownTask);
	};

	class AppSeedMarkdownTask : public CefTask
	{
	  public:
		AppSeedMarkdownTask(Application* app, std::shared_ptr<std::atomic_bool> lifetime_token, std::filesystem::path data_root, std::filesystem::path bundled_root, std::string destination_directory)
		    : m_app(app), m_lifetime_token(std::move(lifetime_token)), m_data_root(std::move(data_root)), m_bundled_root(std::move(bundled_root)), m_destination_directory(std::move(destination_directory))
		{
		}
		void Execute() override
		{
			if (m_lifetime_token != nullptr && m_lifetime_token->load())
			{
				std::string error;
				const std::filesystem::path destination_root = MarkdownStoreService::NormalizeRoot(m_destination_directory);
				const bool seeded = MarkdownStoreService::SeedBundledEntries(m_bundled_root, destination_root, &error);
				if (!m_lifetime_token->load()) return;
				bool shell_actions_unreadable = false;
				std::vector<ShellAction> shell_actions = ShellActionService::Load(m_data_root, seeded ? destination_root : std::filesystem::path{}, nullptr, &shell_actions_unreadable);
				if (!m_lifetime_token->load()) return;
				CefPostTask(TID_UI, new AppApplySeedMarkdownTask(m_app, m_lifetime_token, seeded, std::move(error), std::move(shell_actions), shell_actions_unreadable, m_destination_directory));
			}
		}

	  private:
		Application* m_app;
		std::shared_ptr<std::atomic_bool> m_lifetime_token;
		std::filesystem::path m_data_root;
		std::filesystem::path m_bundled_root;
		std::string m_destination_directory;
		IMPLEMENT_REFCOUNTING(AppSeedMarkdownTask);
	};

} // anonymous namespace

// ---------------------------------------------------------------------------
// Application
// ---------------------------------------------------------------------------

Application::Application()
{
	// State initialization is deferred to Run() so that CEF is already up.
}

Application::~Application()
{
	m_lifetimeToken->store(false);
	Shutdown();

	m_platformServices = nullptr;
}

int Application::Run(CefMainArgs main_args, std::vector<std::string> launch_arguments, void* windows_sandbox_info)
{
	m_platformServices = &PlatformServicesFactory::Instance();
	m_launchArguments = std::move(launch_arguments);
	m_managementNode = std::ranges::find(m_launchArguments, "--management-node") != m_launchArguments.end();
	if (!m_managementNode && std::ranges::find(m_launchArguments, "--advertise-management-node") != m_launchArguments.end())
	{
		uam::diagnostics::Write("Management announcement requires --management-node.");
		return 1;
	}

	(void)uam::GetAppTimeSeconds(); // Starts the app clock, so startup lines below read as time since launch.
	if (!InitializeState())
	{
		if (m_shellActionInvocation && m_exitCode == 0)
		{
			return 0;
		}
		return m_exitCode != 0 ? m_exitCode : 1;
	}

	const std::chrono::steady_clock::time_point cef_started = std::chrono::steady_clock::now();
	if (!InitializeCef(main_args, windows_sandbox_info))
	{
		return m_exitCode != 0 ? m_exitCode : 1;
	}
	uam::diagnostics::Write("[performance] startup CefInitialize took " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - cef_started).count()) + " ms.");

	void (*const previous_interrupt)(int) = m_managementNode ? std::signal(SIGINT, RequestManagementStop) : SIG_ERR;
	void (*const previous_terminate)(int) = m_managementNode ? std::signal(SIGTERM, RequestManagementStop) : SIG_ERR;
	// Management mode owns the same event loop and exits on an observed stop signal.
	if (!m_done) CefRunMessageLoop();
	if (previous_interrupt != SIG_ERR) std::signal(SIGINT, previous_interrupt);
	if (previous_terminate != SIG_ERR) std::signal(SIGTERM, previous_terminate);
	if (uam::platform::ApplicationRestartRequested())
		Shutdown();
	return uam::platform::ApplicationRestartRequested() ? uam::platform::RequestedRestartExitCode() : m_exitCode;
}

// ---------------------------------------------------------------------------
// Periodic poll
// ---------------------------------------------------------------------------

bool Application::PollHistoryDiscovery()
{
	if (m_app.startup_native_import_service == nullptr) return false;
	// A startup scan held by host admission starts here once this computer admits background work.
	if (!m_app.startup_native_import_service->Initialized() && uam::AdmitBackgroundStart(m_app, "history-import:start", "local", false).admitted)
		m_app.startup_native_import_service->Initialize(m_app);
	return m_app.startup_native_import_service->Poll(m_app);
}

bool Application::PollWorkspaceAvailability()
{
	bool changed = false;
	if (m_workspaceAvailabilityScan.valid() && m_workspaceAvailabilityScan.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
	{
		try
		{
			for (ChatFolder& result : m_workspaceAvailabilityScan.get())
			{
				const std::vector<ChatFolder>::iterator current = std::ranges::find(m_app.folders, result.id, &ChatFolder::id);
				if (current == m_app.folders.end() || current->directory != result.directory || current->execution_host_id != result.execution_host_id) continue;
				changed = changed || current->directory_missing != result.directory_missing || current->project_icon != result.project_icon;
				current->directory_missing = result.directory_missing;
				current->project_icon = std::move(result.project_icon);
				current->availability_directory = result.directory;
				current->availability_host_id = result.execution_host_id;
			}
		}
		catch (const std::exception& error) { uam::diagnostics::Write(std::string("Workspace availability scan failed: ") + error.what()); m_nextWorkspaceAvailabilityScan = uam::GetAppTimeSeconds() + 2.0; }
	}
	if (!m_workspaceAvailabilityScan.valid() && uam::GetAppTimeSeconds() >= m_nextWorkspaceAvailabilityScan)
	{
		std::packaged_task<std::vector<ChatFolder>()> task([folders = m_app.folders]() mutable
		{
			for (ChatFolder& folder : folders)
			{
				folder.directory_missing = false;
				folder.project_icon.clear();
				if (!folder.directory.empty() && uam::paths::IsControllerLocalWorkspace(folder))
				{
					const fs::path directory = uam::paths::PathFromUtf8(folder.directory);
					folder.directory_missing = PlatformServicesFactory::Instance().path_service.CanProbeDirectoryWithoutPrompt(directory) && !uam::paths::IsDirectoryNoThrow(directory);
#if defined(_WIN32) || defined(__APPLE__)
					// Read even under Documents/Desktop/Downloads: agents already run in these user-chosen folders,
					// so macOS asks for that access once anyway. Kept off the UI thread because slow mounts can block.
					// Probed even with a custom icon, so removing it shows the project icon at once; the serializer hides it meanwhile.
					if (!folder.directory_missing)
						folder.project_icon = uam::icons::ProjectIconDataUrl(directory);
#endif
				}
			}
			return folders;
		});
		m_workspaceAvailabilityScan = task.get_future();
		uam::platform::StartBackgroundThread(std::move(task)).detach();
		m_nextWorkspaceAvailabilityScan = uam::GetAppTimeSeconds() + 2.0;
	}
	return changed;
}

void Application::PollTick()
{
	CEF_REQUIRE_UI_THREAD();
	const auto poll_started = std::chrono::steady_clock::now();

	if (m_done)
	{
		return;
	}
	if (m_startupChats.valid())
	{
		if (m_startupChats.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		{
			ScheduleNextUpdate(50);
			return;
		}
		m_startupChatLoader.join();
		auto [chats, warning] = m_startupChats.get();
		FinishStartupState(std::move(chats), std::move(warning));
		const std::chrono::steady_clock::time_point apply_finished = std::chrono::steady_clock::now();
		if (uam_cef_globals::g_client) uam_cef_globals::g_client->ResumeStartupQueries();
		// The held bridge requests (the UI's first full state among them) run here, outside the poll's stage timings.
		uam::diagnostics::Write("[performance] startup held bridge requests answered in " +
		    std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - apply_finished).count()) + " ms.");
	}
	if (m_managementNode && g_managementStopRequested)
	{
		m_done = true;
		CefQuitMessageLoop();
		return;
	}
	if (m_managementHandler && m_managementHandler->CompanionStartupFailed())
	{
		uam::diagnostics::Write("Management node failed to bind its authenticated endpoint.");
		m_exitCode = 1;
		m_done = true;
		CefQuitMessageLoop();
		return;
	}

	if (m_managementAnnouncement)
	{
		const std::string discovery_error = m_managementAnnouncement->Poll();
		if (!discovery_error.empty())
		{
			uam::diagnostics::Write(discovery_error);
			m_exitCode = 1;
			m_done = true;
			CefQuitMessageLoop();
			return;
		}
	}

	try
	{
		PollTickStages(poll_started, std::chrono::steady_clock::now());
	}
	catch (const std::exception& error)
	{
		ReportPollTickFailure(error.what());
	}
	catch (...)
	{
		ReportPollTickFailure("unknown exception");
	}
	ScheduleNextUpdate(NextPollDelay());
}

void Application::ReportPollTickFailure(const std::string& reason)
{
	// One bad saved value must not end the process; the next tick runs every stage again.
	static auto last_report = std::chrono::steady_clock::time_point::min(); // ponytail: UI-thread rate limit, like the slow-poll report.
	const auto now = std::chrono::steady_clock::now();
	if (last_report != std::chrono::steady_clock::time_point::min() && now - last_report < std::chrono::seconds(30)) return;
	last_report = now;
	uam::diagnostics::Write("[poll] PollTick stage failed and was skipped for this tick: " + reason);
}

void Application::PollTickStages(std::chrono::steady_clock::time_point poll_started, std::chrono::steady_clock::time_point stages_started)
{
	const RuntimeCliCompatibilitySnapshot provider_snapshot_before = CreateCliCompatibilitySnapshot(m_app);
	const bool side_chats_changed = uam::PollTemporarySideChatCleanup(m_app);
	const std::chrono::steady_clock::time_point side_chats_finished = std::chrono::steady_clock::now();
	const bool acp_sessions_changed = uam::PollAllAcpSessions(m_app, m_browser);
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	const bool compaction_sync_changed = m_openCodeCompactionSync && m_openCodeCompactionSync->Poll(m_app);
	const bool opencode_native_changed = m_app.opencode_native_activity && m_app.opencode_native_activity->Poll(m_app);
#else
	constexpr bool compaction_sync_changed = false;
	constexpr bool opencode_native_changed = false;
#endif
	const bool uam_control_changed = uam::UamControlService::ProcessPendingRequests(m_app);
	const bool agent_runs_changed = uam::AgentRunScheduler::Poll(m_app);
	const bool chat_saves_changed = uam::FlushPendingChatSaves(m_app);
	const std::chrono::steady_clock::time_point runtimes_finished = std::chrono::steady_clock::now();
	const bool cli_terminals_changed = uam::PollAllCliTerminals(m_browser, m_app, TerminalUiVisible(m_browser));
	const bool host_admission_changed = uam::PollHostAdmission(m_app);
	const bool routing_changed = uam::PollExecutionRouting(m_app);
	const std::chrono::steady_clock::time_point terminals_finished = std::chrono::steady_clock::now();
	const bool memory_changed = MemoryService::ProcessDueMemoryWork(m_app);
	const std::chrono::steady_clock::time_point memory_finished = std::chrono::steady_clock::now();
	const bool computer_use_changed = m_computerUseService.PollInBackground(m_app);
	const std::chrono::steady_clock::time_point computer_use_finished = std::chrono::steady_clock::now();
	const bool pr_watch_changed = m_app.pr_watch_service != nullptr && m_app.pr_watch_service->Poll(m_app);
	// Local timers: they run whether or not Phone access is on.
	const bool timers_changed = m_app.timer_service != nullptr && m_app.timer_service->Poll(m_app);
	const bool shell_actions_changed = ShellActionService::ProcessPendingRequests(m_app);
	const std::chrono::steady_clock::time_point shell_actions_finished = std::chrono::steady_clock::now();
	const bool folder_availability_changed = PollWorkspaceAvailability();
	const std::chrono::steady_clock::time_point controls_finished = std::chrono::steady_clock::now();
	if (shell_actions_changed && m_browser && m_browser->GetHost())
	{
		// Raise the top-level Views window; the browser's own HWND is a child that cannot be restored or activated.
		const CefRefPtr<CefBrowserView> view = CefBrowserView::GetForBrowser(m_browser);
		if (const CefRefPtr<CefWindow> window = view != nullptr ? view->GetWindow() : nullptr)
		{
			if (window->IsMinimized()) window->Restore();
			window->Activate();
		}
		m_browser->GetHost()->SetFocus(true);
	}
	ProviderCliCompatibilityService().Poll(m_app);
	const bool remote_recovery_changed = uam::PollRemoteHostRecovery(m_app);
	const bool host_load_changed = uam::PollHostLoad(m_app);
	const bool remote_host_health_changed = m_app.remote_host_health_changed;
	if (remote_host_health_changed && PersistenceCoordinator().SaveSettings(m_app))
		m_app.remote_host_health_changed = false;
	const bool model_discovery_retry_changed = uam::RetryCompatibilityBlockedAcpModelDiscoveries(m_app);
	const bool startup_model_discovery_changed = m_startupModelDiscovery.Poll(m_app);
	const std::chrono::steady_clock::time_point providers_finished = std::chrono::steady_clock::now();
	const bool history_discovery_changed = PollHistoryDiscovery();
	const std::chrono::steady_clock::time_point history_finished = std::chrono::steady_clock::now();
	m_worktreeRetention.Poll(m_app);
	if (m_app.storage_retention_service != nullptr)
		m_app.storage_retention_service->Poll(m_app, [this](std::function<void()> completion)
		{
			if (!m_cefInitialized) return false;
			const CefRefPtr<CefRequestContext> context = CefRequestContext::GetGlobalContext();
			if (!context) return false;
			context->ClearHttpCache(new HttpCacheClearCompletion(std::move(completion)));
			return true;
		});
	const std::chrono::steady_clock::time_point retention_finished = std::chrono::steady_clock::now();

	// Poll the provider model catalog service for async model refresh completion.
	bool model_catalog_changed = false;
	if (m_app.provider_model_catalog != nullptr)
	{
		model_catalog_changed = m_app.provider_model_catalog->Poll();
	}
	const std::chrono::steady_clock::time_point catalogs_finished = std::chrono::steady_clock::now();
	const bool provider_compatibility_changed = IsCliCompatibilitySnapshotChanged(provider_snapshot_before, CreateCliCompatibilitySnapshot(m_app));
	// A memory backlog finishes a chat on almost every poll; publishing each rebuilt the whole state four times a second.
	const bool memory_push_due = m_memoryPush.Due(memory_changed, catalogs_finished);
	const bool runtime_state_changed = routing_changed || remote_recovery_changed || host_load_changed || side_chats_changed || acp_sessions_changed || compaction_sync_changed || opencode_native_changed || uam_control_changed || pr_watch_changed || timers_changed || agent_runs_changed || cli_terminals_changed || memory_push_due || computer_use_changed || shell_actions_changed || folder_availability_changed || model_discovery_retry_changed || startup_model_discovery_changed || history_discovery_changed || remote_host_health_changed || host_admission_changed;
	const bool ui_relevant_state_changed = runtime_state_changed || chat_saves_changed || provider_compatibility_changed || model_catalog_changed || uam::DeferredStatePushDue() || uam::StateReconciliationDue();
	for (const DictationEvent& event : m_platformServices->dictation_service.PollEvents())
	{
		uam::PushDictationEvent(m_browser, event);
	}

	// Push only when the serialized app state actually changed.
	if (m_browser && ui_relevant_state_changed)
	{
		// Settings-level slices are rare and not throttled per chat, so they skip the rebuild window.
		const bool urgent = provider_compatibility_changed || model_catalog_changed || folder_availability_changed ||
		    remote_host_health_changed || model_discovery_retry_changed || startup_model_discovery_changed;
		uam::PushRuntimeStateUpdateIfChanged(m_browser, m_app, urgent);
		// The push (or the deferred one it schedules) serializes current memory state too.
		m_memoryPush.Pushed(catalogs_finished);
	}

	const std::chrono::steady_clock::time_point push_finished = std::chrono::steady_clock::now();
	// Keep the machine awake while an agent turn or goal loop is active so
	// display sleep / App Nap cannot pause this polling loop mid-goal.
	m_platformServices->process_service.SetKeepSystemAwake(uam::RuntimeShouldKeepSystemAwake(m_app));

	const auto poll_finished = std::chrono::steady_clock::now();
	const auto poll_duration = std::chrono::duration_cast<std::chrono::milliseconds>(poll_finished - poll_started);
	const auto milliseconds = [](std::chrono::steady_clock::time_point begin, std::chrono::steady_clock::time_point end)
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(end - begin);
	};
	for (const std::string& line : PollTiming().Record(poll_finished, poll_duration, {
	         milliseconds(poll_started, stages_started),
	         milliseconds(stages_started, runtimes_finished),
	         milliseconds(stages_started, side_chats_finished),
	         milliseconds(runtimes_finished, terminals_finished),
	         milliseconds(terminals_finished, memory_finished),
	         milliseconds(memory_finished, controls_finished),
	         milliseconds(memory_finished, computer_use_finished),
	         milliseconds(computer_use_finished, shell_actions_finished),
	         milliseconds(shell_actions_finished, controls_finished),
	         milliseconds(controls_finished, providers_finished),
	         milliseconds(providers_finished, history_finished),
	         milliseconds(history_finished, retention_finished),
	         milliseconds(retention_finished, catalogs_finished),
	         milliseconds(catalogs_finished, push_finished),
	         milliseconds(push_finished, poll_finished)}))
		uam::diagnostics::Write(line);
}

int Application::NextPollDelay()
{
	const int delay_ms = m_app.startup_native_import_service != nullptr && m_app.startup_native_import_service->ImportPending() ? 16 : uam::NextPollDelayMs(m_app, m_platformServices->dictation_service.IsRunning(), TerminalUiVisible(m_browser));
	// A throttled summary must flush when its 100 ms window ends, not on the next idle 250/1000 ms tick.
	return uam::CapPollDelayForDeferredStatePush(delay_ms);
}

void Application::RunScheduledPoll(std::uint64_t generation)
{
	if (generation == m_pollGeneration) PollTick();
}

void Application::PollSoonerIfWorkPending()
{
	// Nothing is scheduled before the browser is ready; the first poll starts the chain.
	if (m_done || m_pollGeneration == 0) return;
	const int delay_ms = NextPollDelay();
	if (std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms) < m_nextPollAt) ScheduleNextUpdate(delay_ms);
}

void Application::ScheduleNextUpdate(int delay_ms)
{
	if (!m_done)
	{
		// A newer schedule replaces the pending one: its task still runs, but finds its generation stale and returns.
		m_nextPollAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms);
		CefPostDelayedTask(TID_UI, new AppPollTask(this, ++m_pollGeneration), delay_ms);
	}
}

// ---------------------------------------------------------------------------
// Startup
// ---------------------------------------------------------------------------

void Application::OnRuntimeReady(CefRefPtr<CefBrowser> browser)
{
	m_browser = browser;
	static bool browser_logged = false;
	if (!std::exchange(browser_logged, true))
		uam::diagnostics::Write("[performance] startup browser created at " + std::to_string(static_cast<long long>(uam::GetAppTimeSeconds() * 1000.0)) + " ms since launch.");
	if (!m_pendingBundledMarkdownRoot.empty())
	{
		// A consent-blocked seed must not occupy the shared foreground file worker.
		m_markdownSeedWorker = CefThread::CreateThread("uam-markdown-seed");
		const std::string destination_directory = m_pendingMarkdownStoreDirectory;
		if (m_markdownSeedWorker == nullptr ||
		    !m_markdownSeedWorker->GetTaskRunner()->PostTask(
		        new AppSeedMarkdownTask(this, m_lifetimeToken, m_app.data_root, std::move(m_pendingBundledMarkdownRoot), std::move(m_pendingMarkdownStoreDirectory))))
		{
			ApplyBundledMarkdownStoreSeed(false, "Background worker is unavailable.", {}, true, destination_directory);
		}
	}
	// Both desktop and management mode share state polling and persistence.
	ScheduleNextUpdate(50);
}

void Application::OnManagementReady()
{
	CEF_REQUIRE_UI_THREAD();
	m_managementHandler = std::make_unique<UamQueryHandler>(m_app, std::string{});
	if (!m_managementHandler->StartCompanion(nullptr))
	{
		uam::diagnostics::Write("Management node requires a configured authenticated companion endpoint.");
		m_exitCode = 1;
		m_done = true;
		CefQuitMessageLoop();
		return;
	}
	const std::vector<std::string>::const_iterator advertise = std::find(m_launchArguments.cbegin(), m_launchArguments.cend(), "--advertise-management-node");
	if (advertise != m_launchArguments.cend())
	{
		const std::string origin = uam::env::GetNonEmptyString("UAM_COMPANION_ORIGIN").value_or("");
		CefURLParts parts;
		const bool parsed = CefParseURL(origin, parts);
		const std::string host = CefString(&parts.host).ToString();
		const std::string port_text = CefString(&parts.port).ToString();
		unsigned short port = 443;
		bool valid_port = true;
		if (!port_text.empty())
		{
			unsigned int value = 0;
			const std::from_chars_result result = std::from_chars(port_text.data(), port_text.data() + port_text.size(), value);
			valid_port = result.ec == std::errc{} && result.ptr == port_text.data() + port_text.size() && value > 0 && value <= 65535;
			port = static_cast<unsigned short>(value);
		}
		std::string error;
		if (std::next(advertise) == m_launchArguments.cend() || !parsed || CefString(&parts.scheme) != "https" ||
		    !CefString(&parts.username).empty() || !CefString(&parts.password).empty() || !CefString(&parts.query).empty() || !CefString(&parts.fragment).empty() ||
		    (CefString(&parts.path) != "/" && !CefString(&parts.path).empty()) || !valid_port)
			error = "Discovery requires a name and an explicit HTTPS UAM_COMPANION_ORIGIN without credentials or a path.";
		else
			m_managementAnnouncement = uam::discovery::ManagementAnnouncement::Start(*std::next(advertise), host, port,
				std::ranges::find(m_launchArguments, "--discovery-local-only") != m_launchArguments.end(), error);
		if (!m_managementAnnouncement)
		{
			uam::diagnostics::Write(error);
			m_exitCode = 1;
			m_done = true;
			CefQuitMessageLoop();
			return;
		}
	}
	OnRuntimeReady(nullptr);
}

void Application::ApplyBundledMarkdownStoreSeed(bool seeded, std::string error, std::vector<ShellAction> shell_actions, bool shell_actions_unreadable, const std::string& destination_directory)
{
	CEF_REQUIRE_UI_THREAD();
	if (m_done || m_app.settings.markdown_store_directory != destination_directory)
	{
		return;
	}

	if (!seeded && !error.empty())
	{
		uam::diagnostics::Write("[skills] Could not import bundled skills: " + error);
		m_app.status_line = "Could not import bundled skills.";
		RestoreSettingsLoadNotice();
	}
	else if (m_app.shell_actions.empty())
	{
		m_app.shell_actions = std::move(shell_actions);
		// A later read can succeed where the startup read did not; the list on screen then matches the file again.
		if (m_app.shell_actions_unreadable && !shell_actions_unreadable)
		{
			m_app.shell_actions_unreadable = false;
			if (m_app.shell_action_notification == ShellActionService::kUnreadableWarning) m_app.shell_action_notification.clear();
		}
	}
	// While the chat list loads, the waiting initial-state request carries this change instead.
	if (m_browser && !m_app.startup_state_loading)
	{
		uam::PushStateUpdateIfChanged(m_browser, m_app);
	}
}

bool Application::InitializeState()
{
	const std::chrono::steady_clock::time_point state_started = std::chrono::steady_clock::now();
	const fs::path executable_path = m_platformServices->process_service.ResolveCurrentExecutablePath();
	const std::optional<fs::path> data_root_env = uam::env::GetTrimmedPath("UAM_DATA_DIR");
	// Retain the original override: exporting the effective root below must not change its provenance.
	const fs::path default_root = m_platformServices->path_service.DefaultDataRootPath();
	m_app.data_root = data_root_env.value_or(default_root);
	std::string data_root_error;
	if (!uam::DataFolderTransition::ProbeStartupRoot(default_root, data_root_env, m_app.data_root, data_root_error))
	{
		std::fprintf(stderr, "Data-folder ownership is held: %s\n", data_root_error.c_str());
		m_exitCode = 1;
		return false;
	}
	(void)uam::env::SetString("UAM_DATA_DIR", uam::paths::Utf8PathString(m_app.data_root));

	std::string shell_action_error;
	if (!ShellActionService::QueueLaunchRequest(m_app.data_root, m_launchArguments, &m_shellActionInvocation, &shell_action_error))
	{
		std::fprintf(stderr, "%s\n", shell_action_error.c_str());
		m_exitCode = 1;
		return false;
	}

	std::string data_root_lock_error;
	m_dataRootLock = m_platformServices->process_service.TryAcquireDataRootLock(m_app.data_root, &data_root_lock_error);
	if (m_dataRootLock == nullptr)
	{
		if (m_shellActionInvocation)
		{
			m_exitCode = 0;
			return false;
		}
		if (data_root_lock_error.empty())
		{
			data_root_lock_error = "Another Universal Agent Manager instance is already using this data root.";
		}
		std::fprintf(stderr, "%s\n", data_root_lock_error.c_str());
		m_exitCode = 1;
		return false;
	}
	// Keep queued shell-action forwarding and the existing root-lock ordering above intact.
	// Activate only while stopped, before logs, settings, queues, memory or runtime services start.
	m_app.data_folder_settings = uam::DataFolderSettingsService::Open(default_root, data_root_env, m_platformServices->process_service, data_root_error);
	if (!m_app.data_folder_settings || m_app.data_folder_settings->StartupRoot() != m_app.data_root)
	{
		std::fprintf(stderr, "Failed to initialize data-folder preferences. UAM will not open a fallback database: %s\n", data_root_error.c_str());
		m_exitCode = 1;
		return false;
	}
	if (!m_app.data_folder_settings->AttachStartupOwner(m_dataRootLock, uam::DataFolderSettingsService::kTransfersValidated && uam::platform::ConfirmedDataFolderRestart(), data_root_error, uam::DataFolderSettingsService::kTransfersValidated && std::find(m_launchArguments.begin(), m_launchArguments.end(), "--uam-data-folder-rollback") != m_launchArguments.end()))
	{
		std::fprintf(stderr, "Data-folder startup handoff is held: %s\n", data_root_error.c_str());
		m_exitCode = 1;
		return false;
	}
	m_app.data_root = m_app.data_folder_settings->StartupRoot();
	m_dataRootLock = std::static_pointer_cast<uam::platform::DataRootLock>(m_app.data_folder_settings->StartupLease());
	if (m_app.data_root.empty() || !PersistenceCoordinator().EnsureDataRootLayout(m_app.data_root, &data_root_error))
	{
		std::fprintf(stderr, "Failed to initialize the requested application data root. UAM will not open a fallback database: %s\n", data_root_error.c_str());
		m_exitCode = 1;
		return false;
	}
	(void)uam::env::SetString("UAM_DATA_DIR", uam::paths::Utf8PathString(m_app.data_root));
	std::string log_error;
	if (!uam::diagnostics::StartFileLog(m_app.data_root / "uam.log", log_error, 0))
		uam::diagnostics::Write(log_error);
	// Deletion and storage audit lines get their own long-retention file; uam.log covers only days.
	else if (!uam::diagnostics::StartAuditLog(m_app.data_root / "uam-audit.log", log_error))
		uam::diagnostics::Write(log_error);
	uam::diagnostics::Write("[storage] data_root=" + uam::paths::Utf8PathString(m_app.data_root));
	std::string uam_control_error;
	if (!uam::UamControlService::Initialize(m_app, &uam_control_error))
	{
		uam::diagnostics::Write(uam_control_error);
		m_exitCode = 1;
		return false;
	}
	// Secret drops hold no data on disk, but a crash can leave their empty pipes or expired Windows files behind.
	(void)uam::secrets::SweepStale(uam::SecretRequestService::LocalDropDirectory(m_app.data_root));
	const std::chrono::steady_clock::time_point storage_finished = std::chrono::steady_clock::now();
	uam::AgentRunLoadResult agent_runs = uam::AgentRunLedger::LoadAll(m_app.data_root);
#if !UAM_ALL_PROVIDERS_INCLUDED
	{
		// Runs under an excluded provider's chats stay on disk unchanged, so set them aside before marking interrupted runs.
		std::vector<ChatSession> chats = ChatRepository::LoadLocalChatSummaries(m_app.data_root);
		const std::vector<ChatSession> hidden_chats = uam::excluded_provider_data::TakeChats(chats);
		uam::excluded_provider_data::RemoveRunsOfHiddenChats(agent_runs.runs, hidden_chats);
		uam::excluded_provider_data::RemoveRunsOfHiddenChats(agent_runs.inert_managed, hidden_chats);
	}
#endif
	(void)uam::AgentRunLedger::PruneExpired(m_app.data_root, agent_runs, &agent_runs.errors);
	std::vector<std::string> startup_interrupted_run_ids;
	for (const AgentRun& run : agent_runs.runs)
		if (run.status == "queued" || run.status == "running") startup_interrupted_run_ids.push_back(run.id);
	(void)uam::AgentRunLedger::MarkNonterminalInterrupted(
	    m_app.data_root, &agent_runs.runs, "manager_restarted", &agent_runs.errors);
	// Version-2 records stay out of runtime admission. What a previous process left unfinished is closed, and a recent
	// terminal run still owing its parent a result card is queued for one idempotent delivery by the scheduler.
	for (AgentRun& owed : uam::AgentRunLedger::InterruptManagedRecords(m_app.data_root, std::move(agent_runs.inert_managed), "manager_restarted", &agent_runs.errors))
		m_app.managed_result_recoveries.push_back(std::move(owed));
	m_app.agent_runs = std::move(agent_runs.runs);
	for (const std::string& error : agent_runs.errors)
	{
		uam::diagnostics::Write("[agent-runs] " + error);
	}
	const std::chrono::steady_clock::time_point agent_runs_finished = std::chrono::steady_clock::now();

	const std::string status_before_settings = m_app.status_line;
	if (!PersistenceCoordinator().LoadSettings(m_app))
	{
		uam::diagnostics::Write(m_app.status_line);
		m_exitCode = 1;
		return false;
	}
	if (m_app.status_line != status_before_settings) m_settingsLoadNotice = m_app.status_line;
	m_settingsLoaded = true;
	m_app.chat_selection_pending = true;
	m_app.storage_retention_service = std::make_shared<uam::StorageRetentionService>(m_dataRootLock);
	m_app.pr_watch_service = std::make_shared<uam::PrWatchService>(m_app.data_root);
	m_app.timer_service = std::make_shared<uam::TimerService>(m_app.data_root);
	bool settings_dirty = false;
	const fs::path bundled_skills_root = MarkdownStoreService::BundledRootForExecutable(executable_path);
	if (m_app.settings.markdown_store_directory.empty())
	{
		m_app.settings.markdown_store_directory = uam::paths::Utf8PathString(m_app.data_root / "markdown-store");
		settings_dirty = true;
	}
	if (!bundled_skills_root.empty())
	{
		m_pendingBundledMarkdownRoot = bundled_skills_root;
		m_pendingMarkdownStoreDirectory = m_app.settings.markdown_store_directory;
	}
	if (ThemeService::IsCustomThemeId(m_app.settings.ui_theme) && !ThemeService::Exists(m_app.data_root, m_app.settings.ui_theme))
	{
		m_app.settings.ui_theme = uam::settings::kFocusThemeId;
		settings_dirty = true;
	}
	// PR-7: provider profiles are build-defined, not user data. They are reset to the
	// built-in set on every startup and never persisted, so any per-profile "store" plumbing
	// (e.g. EnsureDefaultProfile) is belt-and-suspenders unless profiles later become editable.
	m_app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
#if UAM_ENABLE_RUNTIME_CUSTOM_ACP
	{
		// The custom agents' launches come only from the file their Settings form writes in this data folder.
		std::vector<uam::custom_acp::AgentConfig> custom_acp;
		std::string custom_acp_error;
		if (!uam::custom_acp::Load(m_app.data_root, custom_acp, &custom_acp_error))
		{
			custom_acp = {};
			m_app.status_line = custom_acp_error;
			uam::custom_acp::SetActiveLoadError(custom_acp_error + " Saving it in Settings replaces the file.");
		}
		ApplyCustomAcpConfiguration(m_app.provider_profiles, std::move(custom_acp));
	}
#endif
	// Anything that still cannot be removed stays recorded and hidden, and is shown as a notice; it never stops the start.
	(void)uam::RecoverPendingDeletionTransaction(m_app);
	const std::chrono::steady_clock::time_point settings_finished = std::chrono::steady_clock::now();
	ProviderCliCompatibilityService().StartVersionCheck(m_app, false);
	const std::chrono::steady_clock::time_point compatibility_finished = std::chrono::steady_clock::now();
	if (ProviderResolutionService().ActiveProvider(m_app) == nullptr && !m_app.provider_profiles.empty())
	{
		m_app.settings.active_provider_id = m_app.provider_profiles.front().id;
		settings_dirty = true;
	}

	if (ProviderProfile* active_profile = ProviderResolutionService().ActiveProvider(m_app); active_profile != nullptr)
	{

		if (!ProviderRuntime::IsRuntimeEnabled(*active_profile))
		{
			const std::string disabled_reason = ProviderRuntime::DisabledReason(*active_profile);
			m_app.status_line = uam::strings::NonEmptyOrFallback(disabled_reason, "Active provider runtime is disabled in this build.");
		}
	}

	// Earlier releases could keep data beside the executable or in the default root that
	// UAM_DATA_DIR now overrides. Nothing is copied until the user answers the startup prompt.
	m_app.pending_legacy_data_roots = uam::LocalChatBundleService::PendingLegacyDataRoots(
	    m_app.data_root, m_platformServices->path_service.DefaultDataRootPath(), executable_path);
	m_app.folders = ChatFolderStore::Load(m_app.data_root, &m_app.folders_load, uam::io::StoreFenceMode::Arm);
	uam::HidePendingDeletionFolders(m_app.data_root, m_app.folders);
	std::string shell_action_warning;
	m_app.shell_actions = ShellActionService::Load(m_app.data_root, {}, &shell_action_warning, &m_app.shell_actions_unreadable);
	if (!shell_action_warning.empty())
	{
		// The warning names no action, label or path.
		m_app.shell_action_notification = shell_action_warning;
		uam::diagnostics::Write("Shell actions: " + shell_action_warning);
	}

	const std::chrono::steady_clock::time_point folders_finished = std::chrono::steady_clock::now();
	// Initialize the provider model catalog service (async refresh for OpenCode Zen models).
	m_app.provider_model_catalog = std::make_unique<uam::ProviderModelCatalogService>();
	m_app.provider_model_catalog->Initialize(m_app.data_root, m_app.provider_profiles, m_app.settings.provider_extra_flags);
	m_app.provider_model_catalog->SetExecutionHostContext(m_app.settings.execution_hosts);
	m_app.provider_model_catalog->MaybeStartRefresh();
	const std::chrono::steady_clock::time_point model_catalogue_finished = std::chrono::steady_clock::now();
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	m_openCodeCompactionSync = std::make_shared<uam::OpenCodeCompactionSyncService>();
	m_app.opencode_native_activity = std::make_shared<uam::OpenCodeNativeActivityService>();
	const std::weak_ptr<uam::OpenCodeCompactionSyncService> compaction_sync = m_openCodeCompactionSync;
	m_app.opencode_compaction_before_turn_reset = [compaction_sync, app = &m_app](uam::AcpSessionState& session, const ChatSession& chat)
	{
		if (const std::shared_ptr<uam::OpenCodeCompactionSyncService> service = compaction_sync.lock())
			service->ObserveBeforeTurnReset(*app, session, chat);
	};
	m_app.opencode_compaction_before_dispatch = [compaction_sync, app = &m_app](uam::AcpSessionState& session, ChatSession& chat, std::string& error)
	{
		const std::shared_ptr<uam::OpenCodeCompactionSyncService> service = compaction_sync.lock();
		if (!service) { error = "Native compaction synchronization is stopping."; return uam::OpenCodeCompactionGateState::Failed; }
		return service->BeforeDispatch(*app, session, chat, error);
	};
#endif

	m_startupInterruptedRunIds = std::move(startup_interrupted_run_ids);
	if (m_managementNode)
	{
		// No window to show early: management mode answers its first request with the full state.
		std::string warning;
		std::vector<ChatSession> chats = ChatRepository::LoadLocalChatSummaries(m_app.data_root, &warning);
		FinishStartupState(std::move(chats), std::move(warning));
	}
	else
	{
		// The window opens while the saved chat list (thousands of files on a large install) loads off the app thread.
		// Bridge requests wait for it (UamQueryHandler parks them) and PollTick finishes startup once it arrives.
		std::packaged_task<std::pair<std::vector<ChatSession>, std::string>()> load([data_root = m_app.data_root]()
		{
			const std::chrono::steady_clock::time_point read_started = std::chrono::steady_clock::now();
			std::string warning;
			std::vector<ChatSession> chats = ChatRepository::LoadLocalChatSummaries(data_root, &warning);
			uam::diagnostics::Write("[performance] startup chat list read off the app thread in " +
			    std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - read_started).count()) +
			    " ms; chats=" + std::to_string(chats.size()) + ".");
			return std::pair{std::move(chats), std::move(warning)};
		});
		std::future<std::pair<std::vector<ChatSession>, std::string>> loaded = load.get_future();
		try
		{
			// Normal priority, unlike background workers: the user is waiting for this list. Shutdown waits for it.
			m_startupChatLoader = std::thread(std::move(load));
			m_startupChats = std::move(loaded);
			m_app.startup_state_loading = true;
		}
		catch (const std::system_error&)
		{
			std::string warning;
			std::vector<ChatSession> chats = ChatRepository::LoadLocalChatSummaries(m_app.data_root, &warning);
			FinishStartupState(std::move(chats), std::move(warning));
		}
	}

	if (settings_dirty)
		PersistenceCoordinator().SaveSettings(m_app);

	// Make AppState accessible to CEF app/client via global pointer.
	uam_cef_globals::g_app_state = &m_app;
	m_app.poll_after_action = [this] { PollSoonerIfWorkPending(); };

	const std::chrono::steady_clock::time_point state_finished = std::chrono::steady_clock::now();
	const auto milliseconds = [](std::chrono::steady_clock::time_point begin, std::chrono::steady_clock::time_point end)
	{
		return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(end - begin).count());
	};
	// Background work these stages start (native import, catalogue refresh, version checks) is not included. On the
	// desktop the chat list loads after this, off the app thread; FinishStartupState logs its stages.
	uam::diagnostics::Write("[performance] startup InitializeState took " + milliseconds(state_started, state_finished) + " ms; stages=" +
	    "storage:" + milliseconds(state_started, storage_finished) +
	    ",agent_runs:" + milliseconds(storage_finished, agent_runs_finished) +
	    ",settings:" + milliseconds(agent_runs_finished, settings_finished) +
	    ",compatibility:" + milliseconds(settings_finished, compatibility_finished) +
	    ",folders:" + milliseconds(compatibility_finished, folders_finished) +
	    ",model_catalogue:" + milliseconds(folders_finished, model_catalogue_finished) +
	    ",rest:" + milliseconds(model_catalogue_finished, state_finished) + ".");
	return true;
}

/// Startup messages replace the status line; keep the settings load notice (such as dropped MCP servers) beside them.
void Application::RestoreSettingsLoadNotice()
{
	if (!m_settingsLoadNotice.empty() && m_app.status_line.find(m_settingsLoadNotice) == std::string::npos)
		m_app.status_line = m_app.status_line.empty() ? m_settingsLoadNotice : m_app.status_line + " " + m_settingsLoadNotice;
}

void Application::FinishStartupState(std::vector<ChatSession> chats, std::string warning)
{
	const std::chrono::steady_clock::time_point finish_started = std::chrono::steady_clock::now();
	ChatHistorySyncService().LoadSidebarChats(m_app, std::move(chats), std::move(warning));
	const std::chrono::steady_clock::time_point sidebar_chats_finished = std::chrono::steady_clock::now();
	// Before the remote restore below: a child a previous process left running on a remote host is attached only to be stopped.
	(void)uam::AgentRunScheduler::RequestStartupStops(m_app, std::exchange(m_startupInterruptedRunIds, {}));
	for (const ChatSession& chat : std::vector<ChatSession>(m_app.chats))
		if (!chat.temporary_parent_chat_id.empty())
			(void)uam::RequestTemporarySideChatCleanup(m_app, chat.id);
	uam::MigrateWorkspaceFolderOwnership(m_app);
	// Once per start, after the split above has had its chance to add any destination it saved earlier.
	(void)uam::LogDanglingWorkspaceFolderReferences(m_app);

	if (uam::MigrateExecutionRoutingIdentities(m_app)) (void)PersistenceCoordinator().SaveSettings(m_app);
	(void)uam::RestoreExecutionRoutingReservations(m_app);
	if (const std::size_t reconnecting = uam::RestoreRemoteAcpSessionsAfterRestart(m_app);
	    reconnecting > 0)
	{
		m_app.status_line = "Reconnecting " + std::to_string(reconnecting) +
		                    " remote turn" + (reconnecting == 1 ? "" : "s") + ".";
	}
	std::size_t failed_goal_pauses = 0;
	const std::size_t paused_goals =
	    uam::GoalService::PauseActiveGoalsAfterRestart(m_app, &failed_goal_pauses);
	if (failed_goal_pauses > 0)
	{
		m_app.status_line = "Failed to persist " + std::to_string(failed_goal_pauses) +
		                    " active goal" + (failed_goal_pauses == 1 ? "" : "s") +
		                    " after the manager restarted.";
	}
	else if (paused_goals > 0)
	{
		m_app.status_line = "Paused " + std::to_string(paused_goals) +
		                    " active goal" + (paused_goals == 1 ? "" : "s") +
		                    " after the manager restarted.";
	}
	m_app.resource_collections = uam::ResourceCollectionService::Load(m_app.data_root, &m_app.resource_collections_load, uam::io::StoreFenceMode::Arm);
	const std::chrono::steady_clock::time_point restore_finished = std::chrono::steady_clock::now();
	m_app.startup_native_import_service = std::make_shared<uam::StartupNativeImportService>();
	// Every process start asks host admission first; the startup history scan is background work and starts once admitted.
	if (!m_app.host_admission) m_app.host_admission = std::make_shared<uam::host_admission::HostAdmission>();
	if (uam::AdmitBackgroundStart(m_app, "history-import:start", "local", false).admitted) m_app.startup_native_import_service->Initialize(m_app);
	const std::chrono::steady_clock::time_point native_import_finished = std::chrono::steady_clock::now();
	// Counting memory entries probes every chat's workspace; the poll applies the count when it is ready.
	MemoryService::RefreshMemoryActivityAsync(m_app);
	try
	{
		m_copiedChatFiles = uam::platform::StartBackgroundThread([data_root = m_app.data_root, stop = m_copiedChatFilesStop.get_token()]
		{
			uam::LocalChatBundleService::CopyMissingLegacyChatFiles(data_root, stop);
		});
	}
	catch (const std::system_error& error) { uam::diagnostics::Write(std::string("[legacy-import] Could not check copied chats for missing files: ") + error.what()); }

	if (!m_app.chats.empty())
	{
		ChatDomainService().SelectRememberedOrFirstChat(m_app);
	}
	m_startupModelDiscovery.Initialize(m_app);
	if (!uam::ComputerUseService::ResetControlsForStartup(m_app))
	{
		m_app.status_line =
		    "Computer use is blocked until a leftover provider process from a previous run is stopped.";
	}
	// Store load outcomes outrank earlier startup notices: an unrecovered store has refused its saves.
	// Both unrecovered warnings share one line; a recovery note only fills an empty status line.
	std::string unrecovered_notice;
	for (const uam::io::StoreLoadResult* load : {&m_app.folders_load, &m_app.resource_collections_load})
	{
		if (load->warning.empty()) continue;
		uam::diagnostics::Write("[storage] " + load->warning);
		if (load->Unrecovered()) unrecovered_notice += (unrecovered_notice.empty() ? "" : " ") + load->warning;
		else if (m_app.status_line.empty()) m_app.status_line = load->warning;
	}
	if (!unrecovered_notice.empty()) m_app.status_line = std::move(unrecovered_notice);
	RestoreSettingsLoadNotice();

	const std::chrono::steady_clock::time_point finish_finished = std::chrono::steady_clock::now();
	const auto milliseconds = [](std::chrono::steady_clock::time_point begin, std::chrono::steady_clock::time_point end)
	{
		return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(end - begin).count());
	};
	uam::diagnostics::Write("[performance] startup chat list applied in " + milliseconds(finish_started, finish_finished) + " ms; stages=" +
	    "sidebar_chats:" + milliseconds(finish_started, sidebar_chats_finished) +
	    ",restore:" + milliseconds(sidebar_chats_finished, restore_finished) +
	    ",native_import:" + milliseconds(restore_finished, native_import_finished) +
	    ",rest:" + milliseconds(native_import_finished, finish_finished) + "; chats=" + std::to_string(m_app.chats.size()) + ".");
	m_app.startup_state_loading = false;
}

bool Application::InitializeCef(CefMainArgs main_args, void* windows_sandbox_info)
{
	CefSettings settings;
#if defined(UAM_CEF_SANDBOX)
	// macOS helper bundles and Windows bootstrap.exe processes; see docs/reference/security-enterprise.md.
	settings.no_sandbox = false;
	// Without bootstrap.exe's sandbox information CEF would silently start unsandboxed on Windows; refuse instead.
	if (uam::platform::kCefSandboxInfoRequired && windows_sandbox_info == nullptr)
	{
		uam::diagnostics::Write("[CEF] The Windows sandbox information is missing; refusing to start CEF without the Chromium sandbox. Start universal_agent_manager.exe, not the DLL.");
		m_exitCode = 1;
		return false;
	}
#else
	// Known gap on Linux; see docs/reference/security-enterprise.md.
	settings.no_sandbox = true;
#endif
	const fs::path cef_cache_path = m_app.data_root / "cef";
	CefString(&settings.root_cache_path) = uam::paths::NormalizedNativePathString(cef_cache_path);
	CefString(&settings.cache_path) = uam::paths::NormalizedNativePathString(cef_cache_path);
	CefString(&settings.log_file) = uam::paths::NormalizedNativePathString(m_app.data_root / "cef.log");

	// Resolve CEF resource paths relative to the executable.
	CefString exe_dir_str;
	if (CefGetPath(PK_DIR_EXE, exe_dir_str))
	{
		const fs::path exe_dir = uam::paths::PathFromUtf8(exe_dir_str.ToString());

#if defined(__APPLE__)
		// On macOS, the helper app sits in Contents/Frameworks/ alongside the
		// CEF framework.  Tell CEF exactly where to find it so it does not have
		// to guess; this prevents the EXC_BREAKPOINT / SIGTRAP crash that occurs
		// when Chromium cannot locate its renderer / GPU subprocesses.
		const fs::path helper_path = exe_dir / ".." / "Frameworks" / "universal_agent_manager Helper.app" / "Contents" / "MacOS" / "universal_agent_manager Helper";
		if (uam::paths::PathExistsNoThrow(helper_path))
		{
			CefString(&settings.browser_subprocess_path) = uam::paths::NormalizedNativePathString(helper_path);
		}
		// On macOS the CEF framework is self-contained; resource paths are
		// resolved automatically from the framework bundle.  No need to set
		// resources_dir_path / locales_dir_path explicitly.
#else
		CefString(&settings.resources_dir_path) = uam::paths::NormalizedNativePathString(exe_dir);
		CefString(&settings.locales_dir_path) = uam::paths::NormalizedNativePathString(exe_dir / "locales");
		// Windows only: AppContainer and LPAC sandboxed processes must be able to read the app folder, which ZIP extraction loses.
		if (std::string access_error; !uam::platform::EnsureCefSandboxFolderAccess(exe_dir, access_error))
			uam::diagnostics::Write("[CEF] " + access_error);
#endif
	}

	auto cef_app = CefRefPtr<UamCefApp>(new UamCefApp([this](const std::string& error)
	{
		uam::diagnostics::Write("[CEF] " + error);
		m_exitCode = 1;
		CefQuitMessageLoop();
	}, m_managementNode ? std::function<void()>([this] { OnManagementReady(); }) : std::function<void()>{}));

	// OnRuntimeReady is called from UamCefClient::OnAfterCreated() via the
	// callback we pass here, giving us the browser reference for PushCliOutput etc.
	auto on_browser_ready = [this](CefRefPtr<CefBrowser> browser) { OnRuntimeReady(browser); };

	// Store the ready callback so uam_cef_app.cpp can forward it to UamCefClient.
	// We piggyback on the existing g_client mechanism — when UamCefApp creates the
	// client in OnContextInitialized() it uses a default callback; we need to
	// supply our own.  Override g_client's callback after creation by constructing
	// a new client here and passing it through the globals.
	//
	// Simplest approach: create UamCefClient now and stash it so OnContextInitialized
	// can skip creating a new one.
	if (!m_managementNode)
	{
		const fs::path exe_dir = m_platformServices->process_service.ResolveCurrentExecutablePath().parent_path();
		auto client = CefRefPtr<UamCefClient>(new UamCefClient(m_app, uam::cef::ResolveTrustedUiIndexUrl(exe_dir), on_browser_ready));
		uam_cef_globals::g_client = client;
	}

	if (!m_managementNode)
	{
		settings.windowless_rendering_enabled = true;
		// ponytail: the hidden HTML view runtime check stays off, so agent pages run only after the user chooses Run.
		// Turning it back on is m_app.html_view_render_checker = uam::cef::CreateHtmlViewRenderChecker().
	}

	// Only Windows passes sandbox information; macOS sandboxes its helper bundles instead.
	if (!CefInitialize(main_args, settings, cef_app.get(), windows_sandbox_info))
	{
		uam::diagnostics::Write("CefInitialize failed.");
		m_exitCode = 1;
		return false;
	}
	m_cefInitialized = true;

	return true;
}

// ---------------------------------------------------------------------------
// Shutdown
// ---------------------------------------------------------------------------

void Application::Shutdown()
{
	// Quit must not wait on a remote host: no remote connection starts from here, and the waits already under way end together
	uam::remote::BeginRunnerShutdown();
	// Load readers stop now, while their helper connections fail fast, rather than when the app state is destroyed.
	m_app.host_load_sampler.reset();
	m_copiedChatFilesStop.request_stop(); // Joined after the final saves: a slow old folder must not hold them up.
	if (m_startupChats.valid())
	{
		// Quit while the chat list loads: the loader writes summary caches under the data-folder lock released below,
		// and runs a previous process left behind still need their stop requests, which name chats. Remote ones fail fast
		// after BeginRunnerShutdown above, as any remote work does during quit.
		m_startupChatLoader.join();
		try
		{
			auto [chats, warning] = m_startupChats.get();
			ChatHistorySyncService().LoadSidebarChats(m_app, std::move(chats), std::move(warning));
			(void)uam::AgentRunScheduler::RequestStartupStops(m_app, std::exchange(m_startupInterruptedRunIds, {}));
		}
		catch (const std::exception& error) { uam::diagnostics::Write(std::string("Startup chat list failed to load: ") + error.what()); }
		m_app.startup_state_loading = false;
	}
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	if (m_app.opencode_native_activity)
		m_app.opencode_native_activity->Stop();
	m_app.opencode_native_activity.reset();
	m_app.opencode_compaction_before_turn_reset = {};
	m_app.opencode_compaction_before_dispatch = {};
	if (m_openCodeCompactionSync) m_openCodeCompactionSync->Stop();
	m_openCodeCompactionSync.reset();
#endif
	m_worktreeRetention.Stop();
	if (m_app.storage_retention_service != nullptr) m_app.storage_retention_service->Stop();
	if (m_app.pr_watch_service != nullptr) m_app.pr_watch_service->Stop();
	if (m_app.startup_native_import_service != nullptr) m_app.startup_native_import_service->Cancel();
	if (m_shutdownComplete)
	{
		return;
	}
	m_shutdownComplete = true;
	m_done = true;
	m_lifetimeToken->store(false);
	m_managementAnnouncement.reset();
	m_managementHandler.reset();
#if UAM_ENABLE_MOBILE_COMPANION
	UamCompanionService::BeginShutdownAll();
#endif
	if (m_platformServices != nullptr)
	{
		m_platformServices->dictation_service.Stop();
		(void)uam::StopSpeechOutput(uam::GetSpeechOutputState().speech_id);
	}
	// Revoke initial task authority and settle real cleanup before the FIRST force-save barrier.
	// An active provider has no generic confirmed-stop receipt. Until each adapter supplies one,
	// a data-folder restart requires a dormant runtime before teardown begins.
	bool folder_shutdown_confirmed = std::none_of(m_app.acp_sessions.begin(), m_app.acp_sessions.end(), [](const auto& session) { return session && session->running; }) && std::none_of(m_app.cli_terminals.begin(), m_app.cli_terminals.end(), [](const auto& terminal) { return terminal && terminal->running; });
	folder_shutdown_confirmed = uam::AgentRunScheduler::QuiesceInitialForShutdown(m_app) && folder_shutdown_confirmed;
	if (m_settingsLoaded && m_dataRootLock != nullptr)
	{
		folder_shutdown_confirmed = PersistenceCoordinator().SaveSettings(m_app) && folder_shutdown_confirmed;
		uam::FinalizePendingAcpRemoteStopsForExit(m_app);
		uam::FlushPendingChatSaves(m_app, true);
	}

	m_app.resolved_native_sessions_by_chat_id.clear();
	ResetRuntimeCliVersionState(m_app);
	MemoryService::StopMemoryTasks(m_app);
	for (uam::AsyncPermissionReviewTask& task : m_app.permission_review_tasks)
	{
		uam::StopAsyncPermissionReviewTask(task);
	}
	m_app.permission_review_tasks.clear();
	m_app.permission_review_cache.clear();
	m_app.permission_review_cache_order.clear();
	uam::platform::ResetAsyncNativeChatLoadTask(m_app.native_chat_load_task);
	uam::platform::ResetAsyncNativeChatLoadTasks(m_app.native_chat_load_tasks);
	folder_shutdown_confirmed = uam::AgentRunScheduler::InterruptForShutdown(m_app) && folder_shutdown_confirmed;
	uam::FastStopAcpSessionsForExit(m_app);
	if (m_settingsLoaded && m_dataRootLock != nullptr)
	{
		uam::FlushPendingChatSaves(m_app, true);
	}
	uam::UamControlService::Shutdown(m_app);
	uam::secrets::StopAllDrops();
	uam::FastStopCliTerminalsForExit(m_app);
	// PollTick has stopped; settle authenticated final history before app/CEF teardown.
	ChatHistorySyncService().SettleTerminalNativeMediaForExit(m_app);

	if (m_copiedChatFiles.joinable()) m_copiedChatFiles.join();
	// Created on the CEF UI/main thread; join here before CEF/data-root teardown.
	// Stop cannot interrupt filesystem I/O parked on OS consent and may wait for it.
	if (m_markdownSeedWorker != nullptr)
	{
		m_markdownSeedWorker->Stop();
		m_markdownSeedWorker = nullptr;
	}

	m_browser = nullptr;
	uam_cef_globals::g_client = nullptr;
	uam_cef_globals::g_app_state = nullptr;

	if (m_cefInitialized)
	{
		// UamControlService::Shutdown cancelled the checks; their hidden browsers must close before CefShutdown.
		const auto render_check_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while (m_app.html_view_render_checker && !m_app.html_view_render_checker->Idle() && std::chrono::steady_clock::now() < render_check_deadline)
		{
			CefDoMessageLoopWork();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		if (m_app.html_view_render_checker && !m_app.html_view_render_checker->Idle())
		{
			uam::diagnostics::Write("[HTML view check] A hidden browser did not close before shutdown.");
			FlushPollTiming();
			if (m_dataRootLock != nullptr) uam::diagnostics::StopFileLog(); // Writes are queued, and _Exit would drop this one.
			std::_Exit(uam::platform::ApplicationRestartRequested() ? uam::platform::RequestedRestartExitCode() : m_exitCode);
		}
#if UAM_ENABLE_MOBILE_COMPANION
		// Server destruction is asynchronous. Keep CEF alive until the owned worker
		// has released its runtime, callback and browser references.
		const auto companion_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while (!UamCompanionService::AllStopped() && std::chrono::steady_clock::now() < companion_deadline)
		{
			CefDoMessageLoopWork();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		if (!UamCompanionService::AllStopped())
		{
			// Saves and provider shutdown above are complete. Process exit releases
			// the data lock; do not tear CEF down underneath an unconfirmed worker.
			// Unconfirmed worker teardown must not mint a migration restart marker.
			FlushPollTiming();
			if (m_dataRootLock != nullptr) uam::diagnostics::StopFileLog(); // Writes are queued, and _Exit would drop them.
			std::_Exit(uam::platform::ApplicationRestartRequested() ? uam::platform::RequestedRestartExitCode() : m_exitCode);
		}
#endif
		CefShutdown();
		m_cefInitialized = false;
	}
	// Join the cache writer while this instance still owns the data-root lock.
	m_app.provider_model_catalog.reset();
	FlushPollTiming(); // The last partial window would otherwise be lost at every quit.
	if (m_dataRootLock != nullptr) uam::diagnostics::StopFileLog();
	for (const auto& session : m_app.acp_sessions)
		if (session && session->running)
			folder_shutdown_confirmed = false;
	for (const auto& terminal : m_app.cli_terminals)
		if (terminal && terminal->running)
			folder_shutdown_confirmed = false;
	for (const auto& chat : m_app.chats)
		if (chat.acp_queue_storage_error || chat.remote_process_exists || chat.remote_stop_cleanup_pending || chat.remote_restart_pending || chat.remote_source_exit_pending || chat.remote_turn_reconnect_pending)
			folder_shutdown_confirmed = false;
	for (const auto& run : m_app.agent_runs)
		if (run.status == "queued" || run.status == "running")
			folder_shutdown_confirmed = false;
	if (!m_app.pending_chat_save_tasks.empty() || !m_app.pending_chat_save_at_by_chat_id.empty() || !m_app.memory_extraction_tasks.empty() || !m_app.memory_extraction_queue.empty() || ChatHistorySyncService().TerminalNativeMediaPending(m_app))
		folder_shutdown_confirmed = false;
	if (m_app.memory_settings_uncertain || !m_app.pending_agent_run_cancellation_ids.empty())
		folder_shutdown_confirmed = false;
	uam::platform::ConfirmDataFolderShutdown(folder_shutdown_confirmed);
	m_dataRootLock.reset();
}
