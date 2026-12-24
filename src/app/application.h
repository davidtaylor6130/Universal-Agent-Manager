#include "common/discovery/management_discovery.h"
#pragma once

#include "cef/cef_includes.h"
#include "include/cef_thread.h"
#include "common/platform/platform_services.h"
#include "common/state/app_state.h"
#include "app/runtime_orchestration_services.h"
#include "app/startup_native_import_service.h"
#include "app/model_discovery_service.h"
#include "app/opencode_compaction_sync_service.h"
#include "app/opencode_native_activity_service.h"
#include "app/computer_use_service.h"
#include "app/worktree_retention_service.h"
#include "app/runtime_activity.h"

#include <future>
#include <stop_token>
#include <thread>
#include <chrono>
#include <cstdint>

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

class UamQueryHandler;

/// <summary>
/// Top-level application lifetime manager for the CEF build.
/// Owns AppState and all service orchestration for React/CEF and xterm.js.
/// </summary>
class Application
{
  public:
	Application();
	~Application();
	Application(const Application&) = delete;
	Application& operator=(const Application&) = delete;
	Application(Application&&) = delete;
	Application& operator=(Application&&) = delete;

	/// <summary>
	/// Called from main() once CEF has been initialized.
	/// Runs CefRunMessageLoop() until the window closes or management mode receives a stop signal.
	/// </summary>
	/// windows_sandbox_info is the sandbox information that CEF's bootstrap.exe passes to RunWinMain on Windows.
	int Run(CefMainArgs main_args, std::vector<std::string> launch_arguments = {}, void* windows_sandbox_info = nullptr);

	/// <summary>
	/// Called periodically from a CefTask on the UI thread.
	/// Polls runtime state and pushes updates to the React frontend.
	/// </summary>
	void PollTick();
	/// Runs the posted poll only when no later reschedule replaced it, so one poll chain runs at a time.
	void RunScheduledPoll(std::uint64_t generation);
	void ApplyBundledMarkdownStoreSeed(bool seeded, std::string error, std::vector<ShellAction> shell_actions, bool shell_actions_unreadable, const std::string& destination_directory);

  private:
	/// Runs every runtime stage of one poll; PollTick contains its failures so the next poll still runs.
	/// stages_started ends the work PollTick did before the stages (the startup chat-list apply and held requests,
	/// and management checks), which the slow-poll line reports as `startup`.
	void PollTickStages(std::chrono::steady_clock::time_point poll_started, std::chrono::steady_clock::time_point stages_started);
	void ReportPollTickFailure(const std::string& reason);
	std::unique_ptr<UamQueryHandler> m_managementHandler;
	std::unique_ptr<uam::discovery::ManagementAnnouncement> m_managementAnnouncement;
	bool m_managementNode = false;
	uam::AppState m_app;
	uam::StartupModelDiscoveryService m_startupModelDiscovery;
	std::shared_ptr<uam::OpenCodeCompactionSyncService> m_openCodeCompactionSync;
	uam::ComputerUseService m_computerUseService;
	uam::WorktreeRetentionService m_worktreeRetention;
	PlatformServices* m_platformServices = nullptr;
	std::shared_ptr<uam::platform::DataRootLock> m_dataRootLock;
	std::shared_ptr<std::atomic_bool> m_lifetimeToken = std::make_shared<std::atomic_bool>(true);
	CefRefPtr<CefBrowser> m_browser;
	CefRefPtr<CefThread> m_markdownSeedWorker;
	bool m_done = false;
	bool m_settingsLoaded = false;
	bool m_cefInitialized = false;
	bool m_shutdownComplete = false;
	bool m_shellActionInvocation = false;
	std::future<std::vector<ChatFolder>> m_workspaceAvailabilityScan;
	double m_nextWorkspaceAvailabilityScan = 0.0;
	bool PollWorkspaceAvailability();
	std::filesystem::path m_pendingBundledMarkdownRoot;
	std::string m_pendingMarkdownStoreDirectory;
	std::vector<std::string> m_launchArguments;
	// Desktop startup: the saved chat list loading off the app thread, and the runs it must stop once loaded.
	std::future<std::pair<std::vector<ChatSession>, std::string>> m_startupChats;
	std::thread m_startupChatLoader;
	/// Fetches saved files missing from chats copied by an earlier release; stops between chats on quit.
	std::thread m_copiedChatFiles;
	std::stop_source m_copiedChatFilesStop;
	std::vector<std::string> m_startupInterruptedRunIds;
	/// Status text the settings load produced, restored after later startup messages replace the status line.
	std::string m_settingsLoadNotice;
	void RestoreSettingsLoadNotice();
	void FinishStartupState(std::vector<ChatSession> chats, std::string warning);
	int m_exitCode = 0;
	bool PollHistoryDiscovery();

	// ---- startup / teardown -----------------------------------------------
	bool InitializeState();
	bool InitializeCef(CefMainArgs main_args, void* windows_sandbox_info);
	void Shutdown();

	// ---- periodic work (posted to CEF UI thread) --------------------------
	void Update();
	void ScheduleNextUpdate(int delay_ms = 1000);
	int NextPollDelay();
	/// A bridge action (a send, steer or permission reply) can start work while the next poll is up to 1 s away.
	void PollSoonerIfWorkPending();
	std::uint64_t m_pollGeneration = 0;
	std::chrono::steady_clock::time_point m_nextPollAt{};
	uam::MemoryPushThrottle m_memoryPush;
	std::chrono::steady_clock::time_point m_nextIdleMemorySweep{};

	// ---- CEF ready callback -----------------------------------------------
	void OnRuntimeReady(CefRefPtr<CefBrowser> browser);
	void OnManagementReady();
};
