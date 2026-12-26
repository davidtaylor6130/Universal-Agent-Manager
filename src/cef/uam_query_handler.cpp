#include "common/config/build_features.h"
#include "cef/uam_query_handler.h"
#if UAM_ENABLE_VCS_ADAPTERS
#include "app/vcs_adapter_provider.h"
#endif
#include "app/timer_service.h"
#include "cef/uam_bridge_request.h"
#include "cef/pending_operation_gate.h"
#include "app/uam_control_service.h"
#include "app/vcs_commit_service.h"
#include "cef/uam_cef_security.h"
#include "common/chat/attachment_payload.h"
#include "common/companion/protocol.h"
#include "app/chat_domain_service.h"
#include "app/chat_lifecycle_service.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "cef/cef_push.h"
#include "common/utils/nlohmann_json_utils.h"
#include "cef/uam_window_chrome.h"
#include "common/usage/multi_host_history.h"
#include "common/platform/app_crash_supervisor.h"
#include "app/data_folder_settings_service.h"
#include "cef/uam_query_handler_async.h"
#include "common/utils/diagnostic_log.h"

#include "include/cef_task.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_helpers.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>

namespace
{
	/// Retains the mutation lease until workers and their completion callbacks release this request.
	class WorkspaceMutationCallback final : public CefMessageRouterBrowserSide::Callback
	{
	  public:
		WorkspaceMutationCallback(CefRefPtr<Callback> callback, std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease)
		    : m_callback(std::move(callback)), m_lease(std::move(lease)) {}
		void Success(const CefString& response) override { m_callback->Success(response); }
		void Success(const void* data, size_t size) override { m_callback->Success(data, size); }
		void Failure(int code, const CefString& message) override { m_callback->Failure(code, message); }

	  private:
		CefRefPtr<Callback> m_callback;
		std::shared_ptr<uam::WorkspaceLeaseGate::Lease> m_lease;
		IMPLEMENT_REFCOUNTING(WorkspaceMutationCallback);
	};

	/// Closing runs after the bridge acknowledgement, through the window's normal CanClose path.
	class CloseWindowTask final : public CefTask
	{
	  public:
		explicit CloseWindowTask(CefRefPtr<CefWindow> window) : m_window(std::move(window)) {}
		void Execute() override { if (m_window->IsValid()) m_window->Close(); }

	  private:
		CefRefPtr<CefWindow> m_window;
		IMPLEMENT_REFCOUNTING(CloseWindowTask);
	};

	/// Privileged window chrome bridge. Deliberately outside DispatchAction so the companion cannot reach it.
	void HandleWindowChrome(CefRefPtr<CefBrowser> browser, const std::string& action, const nlohmann::json& payload, CefRefPtr<CefMessageRouterBrowserSide::Callback> callback)
	{
		const CefRefPtr<CefBrowserView> view = browser && !browser->IsPopup() ? CefBrowserView::GetForBrowser(browser) : nullptr;
		const CefRefPtr<CefWindow> window = view ? view->GetWindow() : nullptr;
		if (!window)
		{
			callback->Failure(503, "The native window is unavailable.");
			return;
		}
		if (action == "quitApplication")
		{
			callback->Success("{}");
			CefPostTask(TID_UI, new CloseWindowTask(window));
			return;
		}
		if (action == "restartApplication")
		{
			if (!uam::platform::RequestApplicationRestart())
			{
				callback->Failure(409, "Automatic restart is unavailable; close and reopen Universal Agent Manager.");
				return;
			}
			callback->Success("{}");
			CefPostTask(TID_UI, new CloseWindowTask(window));
			return;
		}
		std::string command;
		if (action == "windowCommand")
		{
			const nlohmann::json::const_iterator value = payload.find("command");
			if (!uam::cef::kCustomWindowChrome)
			{
				callback->Failure(400, "Window controls are native on this platform.");
				return;
			}
			if (value == payload.end() || !value->is_string() || ((command = value->get<std::string>()) != "minimize" && command != "toggleMaximize" && command != "close"))
			{
				callback->Failure(400, "Unknown window command.");
				return;
			}
			if (command == "minimize") window->Minimize();
			else if (command == "toggleMaximize") window->IsMaximized() ? window->Restore() : window->Maximize();
		}
		const nlohmann::json state = {
		    {"platform", uam::cef::kWindowChromePlatform},
		    {"maximized", window->IsMaximized()},
		    {"fullscreen", window->IsFullscreen()},
		};
		callback->Success(state.dump());
		if (command == "close") CefPostTask(TID_UI, new CloseWindowTask(window));
	}
}

void UamQueryHandler::HandleRestartToApplyDataFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	if (!uam::DataFolderSettingsService::kTransfersValidated)
	{
		cb->Failure(409, "Restart to apply a data folder remains disabled until native handoff validation is adequate.");
		return;
	}
	const auto view = browser && !browser->IsPopup() ? CefBrowserView::GetForBrowser(browser) : nullptr;
	const auto window = view ? view->GetWindow() : nullptr;
	const auto service = m_app.data_folder_settings;
	if (!window || !service || service->StartupRoot() != m_app.data_root || !payload.is_object() || payload.size() != 1 || !payload.contains("expectedRevision") || !payload["expectedRevision"].is_string() || payload["expectedRevision"].get_ref<const std::string&>().empty() || payload["expectedRevision"].get_ref<const std::string&>().size() > 300)
	{
		cb->Failure(400, "Restart requires the exact observed local folder revision and native window owner.");
		return;
	}
	const auto revision = payload["expectedRevision"].get<std::string>();
	if (std::any_of(m_app.acp_sessions.begin(), m_app.acp_sessions.end(), [](const auto& session) { return session && session->running; }) || std::any_of(m_app.cli_terminals.begin(), m_app.cli_terminals.end(), [](const auto& terminal) { return terminal && terminal->running; }))
	{
		cb->Failure(409, "Stop active provider sessions before transferring the data folder.");
		return;
	}
	(void)uam::query_handler_async::RunAsyncCefQuery(
	    m_asyncLifetime, cb,
	    [service, revision]()
	    {
		    const auto armed = service->ArmRestart(revision);
		    return armed.committed ? uam::query_handler_async::AsyncSuccess(nlohmann::json::object()) : uam::query_handler_async::AsyncFailure(409, armed.error);
	    },
	    [window](uam::query_handler_async::AsyncCefResult& result)
	    {
		    if (!result.ok)
			    return;
		    if (!uam::platform::RequestApplicationRestart(true))
		    {
			    result = uam::query_handler_async::AsyncFailure(409, "Restart is unavailable, so no transfer happened and the folder choice is still pending.");
			    return;
		    }
		    CefPostTask(TID_UI, new CloseWindowTask(window));
	    });
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

UamQueryHandler::UamQueryHandler(uam::AppState& app, std::string trusted_ui_index_url)
    : UamQueryHandler(app, std::move(trusted_ui_index_url), true)
{
}

UamQueryHandler::UamQueryHandler(uam::AppState& app, std::string trusted_ui_index_url, bool start_background_readers)
    : m_app(app), m_trustedUiIndexUrl(std::move(trusted_ui_index_url))
{
	uam::attachment_payload::ShuttingDown().store(false); // A handler exists again: copies may run (tests and reloads build more than one).
	if (start_background_readers)
	{
		m_usageHistory = std::make_shared<uam::usage::MultiHostHistory>(m_app.data_root, m_app.settings.execution_hosts);
		RefreshAllowanceTargets();
	}
}

CefRefPtr<CefTaskRunner> UamQueryHandler::SlowQueryRunner(const std::string& key)
{
	CefRefPtr<CefThread>& thread = m_slowQueries[std::hash<std::string>{}(key) % m_slowQueries.size()];
	if (!thread) thread = CefThread::CreateThread("uam-slow-query");
	return thread ? thread->GetTaskRunner() : nullptr;
}

CefRefPtr<CefTaskRunner> UamQueryHandler::SlowQueryRunner(const ChatSession& chat)
{
	const bool remote = !chat.execution_host_id.empty() && chat.execution_host_id != "local";
	return SlowQueryRunner(remote ? chat.execution_host_id : chat.id);
}

UamQueryHandler::~UamQueryHandler()
{
	m_asyncLifetime.reset();
	m_app.delete_side_chat_in_background = {};
#if UAM_ENABLE_VCS_ADAPTERS
	// Before CEF shuts down: every adapter request in flight returns at once, and its lane posts no answer.
	uam::vcs_adapter::AbortAll();
#endif
	// Before the slow-query threads are joined: a large attachment copy stops instead of holding up exit.
	uam::attachment_payload::ShuttingDown().store(true);
	for (const std::pair<const std::string, std::shared_ptr<std::stop_source>>& request : m_titleRequests) request.second->request_stop();
	for (const auto& request : m_vcsRequestStops) request.second->request_stop();
	m_svnBranchDiscoveryStop.request_stop();
	m_memoryListStop.request_stop();
	for (const auto& request : m_nativeHistoryRequests) request.second->request_stop();
	m_remoteRefreshReadThreads.clear(); // Joins the stopped reads; each read is also bounded by its own deadline.
	for (const auto& install : m_remoteInstallStops)
		if (const std::shared_ptr<std::stop_source> stop = install.second.lock()) stop->request_stop();
#if UAM_ENABLE_MOBILE_COMPANION
	if (m_companion) m_companion->Stop();
	if (m_app.timer_service != nullptr) m_app.timer_service->SetLauncher({});
#endif
}

bool UamQueryHandler::StartCompanion(CefRefPtr<CefBrowser> browser)
{
	m_app.delete_side_chat_in_background = [this, browser](const std::string& chat_id)
	{
		const std::shared_ptr<uam::WorkspaceDeletionTask> task = std::make_shared<uam::WorkspaceDeletionTask>();
		return !m_workspaceDeletionPending && uam::PrepareChatDeletion(m_app, {chat_id}, *task) && StartPreparedDeletion(browser, task, true, nullptr);
	};
#if UAM_ENABLE_MOBILE_COMPANION
	// Schedules are local timers: their launcher exists whether or not Phone access is on.
	RegisterAutomationScheduleLauncher(browser);
	const std::weak_ptr<void> lifetime = m_asyncLifetime;
	m_companion = UamCompanionService::Create(m_app.data_root, [this, lifetime, browser](const nlohmann::json& request, CefRefPtr<Callback> callback) {
		if (request.value("action", std::string{}) == "discoverSystemNativeImports" || request.value("action", std::string{}) == "assignSystemNativeImportWorkspace")
		{ callback->Failure(403, "Native history discovery and assignment require the desktop app."); return; }
		if (request.value("action", std::string{}) == "setVisibleChatIds" || request.value("action", std::string{}) == "releaseChatMessages")
		{ callback->Failure(403, "Desktop transcript ownership is required."); return; }
		if (request.value("action", std::string{}) == "getLegacyChatImports" || request.value("action", std::string{}) == "resolveLegacyChatImport")
		{ callback->Failure(403, "Previous-version chat history is decided on the desktop."); return; }
		if (request.value("action", std::string{}) == "getLeftoverShellActions" || request.value("action", std::string{}) == "resolveLeftoverShellAction")
		{ callback->Failure(403, "Unfinished shell actions are answered on the desktop."); return; }
		if (lifetime.expired()) { callback->Failure(503, "UAM is shutting down."); return; }
		if (m_app.startup_state_loading) { callback->Failure(503, "UAM is still loading its chats; try again in a moment."); return; }
		const std::string action = request.at("action").get<std::string>();
		nlohmann::json payload = request.value("payload", nlohmann::json::object());
		if (action == "getProviderAllowances") uam::companion::ApplyKeychainPromptPolicy(action, payload, CompanionAllowsKeychainPrompts());
		if (action == "resolveCompanionConfirmation") { callback->Failure(403, "Phone requests are confirmed on the desktop."); return; }
#if UAM_ENABLE_COMPUTER_USE
		if (uam::companion::AnswersComputerUse(action, payload)) { callback->Failure(403, "Computer Use is allowed or denied only on the computer."); return; }
#endif
		if (const std::string chat_id = payload.is_object() && payload.contains("chatId") && payload["chatId"].is_string() ? payload["chatId"].get<std::string>() : std::string{}; !chat_id.empty())
			if (const uam::AcpSessionState* session = uam::FindAcpSessionForChat(m_app, chat_id); session != nullptr && uam::companion::AnswersDesktopOnlyRequest(action, payload,
			        session->pending_permission.desktop_only ? std::string_view(session->pending_permission.request_id_json) : std::string_view{},
			        session->pending_user_input.desktop_only ? std::string_view(session->pending_user_input.request_id_json) : std::string_view{}))
			{ callback->Failure(403, "Computer Use is allowed or denied only on the computer."); return; }
		if (HoldCompanionLoosening(browser, action, payload, callback)) return;
		m_dispatchingCompanion = true;
		struct CompanionDispatchReset { bool& flag; ~CompanionDispatchReset() { flag = false; } } reset{m_dispatchingCompanion};
		if (!DispatchAction(action, browser, payload, callback))
			callback->Failure(404, "Unknown companion action.");
	});
	const nlohmann::json status = m_companion->Status();
	return status.value("configured", false) && status.value("enabled", false);
#else
	return false;
#endif
}

#if UAM_ENABLE_MOBILE_COMPANION
bool UamQueryHandler::HoldCompanionLoosening(CefRefPtr<CefBrowser> browser, std::string_view action, const nlohmann::json& payload, CefRefPtr<Callback> callback)
{
	const std::string chat_id = payload.is_object() && payload.contains("chatId") && payload["chatId"].is_string() ? payload["chatId"].get<std::string>() : std::string{};
	const ChatSession* chat = chat_id.empty() ? nullptr : ChatDomainService().FindChatById(m_app, chat_id);
	std::optional<uam::companion::ConfirmationChatState> state;
	if (chat != nullptr) state = uam::companion::ConfirmationChatState{chat->command_safety_tier, chat->approval_mode, chat->uam_agent_id, chat->uam_control_enabled};
	std::string description = uam::companion::LooseningRequest(action, payload, state ? &*state : nullptr);
	if (description.empty()) return false;
	const auto now = uam::companion::DesktopConfirmations::Clock::now();
	if (!m_companionConfirmations.Add({"", std::string(action), chat_id, chat == nullptr ? std::string{} : chat->title, std::move(description), payload, {}}, now))
	{
		callback->Failure(429, "Too many phone changes are waiting on the desktop; answer them there first.");
		return true;
	}
	uam::PushCompanionConfirmations(browser, m_companionConfirmations.ToJson());
	callback->Failure(428, "Confirm this change on the desktop within 5 minutes.");
	return true;
}

void UamQueryHandler::HandleResolveCompanionConfirmation(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::optional<bool> allow = uam::nlohmann_json::BoolFieldStrict(payload, "allow");
	if (!allow || !payload.contains("id") || !payload["id"].is_string()) { cb->Failure(400, "Confirmation requires an id and an allow boolean."); return; }
	std::optional<uam::companion::DesktopConfirmations::Pending> pending = m_companionConfirmations.Take(payload["id"].get<std::string>(), uam::companion::DesktopConfirmations::Clock::now());
	uam::PushCompanionConfirmations(browser, m_companionConfirmations.ToJson());
	if (!pending) { cb->Failure(410, "This phone request expired or was already answered."); return; }
	if (!*allow) { cb->Success(R"({"applied":false})"); return; }
	// Runs as the desktop user's own change, not as a companion request.
	if (!DispatchAction(pending->action, browser, pending->payload, cb)) cb->Failure(404, "Unknown action.");
}
#endif

bool UamQueryHandler::CompanionStartupFailed() const
{
#if UAM_ENABLE_MOBILE_COMPANION
	return m_companion && m_companion->Status().value("state", std::string{}) == "failed";
#else
	return false;
#endif
}

// ---------------------------------------------------------------------------
// CefMessageRouterBrowserSide::Handler
// ---------------------------------------------------------------------------

bool UamQueryHandler::DispatchAction(std::string_view action, CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string chat_id = payload.value("chatId", "");
	if (m_workspaceDeletionPending && uam::cef::IsDeletion(action))
	{
		m_queuedDeletions.push_back({std::string(action), payload, browser, cb});
		return true;
	}
	if (uam::RequiresWorkspaceMutationLease(action))
	{
		std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease = m_app.worktree_retention_gate.TryAcquireMutation();
		if (!lease)
		{
			cb->Failure(409, "Workspace cleanup is finishing; try again shortly.");
			return true;
		}
		cb = new WorkspaceMutationCallback(cb, std::move(lease));
	}
	if (const std::string_view refusal = uam::cef::UnfinishedDeletionRefusal(action, m_app.pending_deletion.has_value()); !refusal.empty())
	{
		// The refusal names the notice's button, so show the notice again in case it was dismissed.
		m_app.pending_deletion->attempt = ++m_app.pending_deletion_attempts;
		uam::PushStateUpdateIfChanged(browser, m_app);
		cb->Failure(409, std::string(refusal));
		return true;
	}
	const bool waits_for_deletion = m_workspaceDeletionPending && !(action == "createSession" && CreatesChatInKeptWorkspace(payload));
	const ChatSession* switching_chat = chat_id.empty() || m_app.branch_switch_folders.empty() ? nullptr : ChatDomainService().FindChatById(m_app, chat_id);
	const bool chat_has_operation = !chat_id.empty() && (m_app.worktree_operation_chat_ids.contains(chat_id) || (switching_chat && uam::VcsWorkingCopyBeingSwitched(m_app, *switching_chat)));
	// A branch switch closes only its own folder, which the deletion checks guard themselves.
	const bool any_operation = std::ranges::any_of(m_app.worktree_operation_chat_ids, [this](const std::string& id) { return !m_app.branch_switch_folders.contains(id); });
	if (const std::string_view refusal = uam::cef::PendingOperationRefusal(action, chat_has_operation,
	        any_operation, waits_for_deletion, !chat_id.empty() && m_app.pending_deletion && m_app.pending_deletion->open_chat_ids.contains(chat_id)); !refusal.empty())
	{
		cb->Failure(409, std::string(refusal));
		return true;
	}

	struct Route
	{
		std::string_view action;
		ActionHandler handler;
	};

	static constexpr Route kRoutes[] = {
		{"captureChatRepositoryBaseline", &UamQueryHandler::HandleCaptureChatRepositoryBaseline},
		{"listSpeechVoices", &UamQueryHandler::HandleListSpeechVoices},
		{"startSpeechOutput", &UamQueryHandler::HandleStartSpeechOutput},
		{"stopSpeechOutput", &UamQueryHandler::HandleStopSpeechOutput},
		{"getSpeechOutputState", &UamQueryHandler::HandleGetSpeechOutputState},
		{"getUsageHistory", &UamQueryHandler::HandleGetUsageHistory},
		{"getProviderAllowances", &UamQueryHandler::HandleGetProviderAllowances},
		{"getInitialState", &UamQueryHandler::HandleGetInitialState},
		{"getChatRuntimeMetrics", &UamQueryHandler::HandleGetChatRuntimeMetrics},
		{"getStartupNativeImports", &UamQueryHandler::HandleGetStartupNativeImports},
		{"discoverSystemNativeImports", &UamQueryHandler::HandleDiscoverSystemNativeImports},
		{"assignSystemNativeImportWorkspace", &UamQueryHandler::HandleAssignSystemNativeImportWorkspace},
		{"resolveStartupNativeImports", &UamQueryHandler::HandleResolveStartupNativeImports},
		{"getAppPermissions", &UamQueryHandler::HandleGetAppPermissions},
		{"requestAppPermission", &UamQueryHandler::HandleRequestAppPermission},
		{"openAppPermissionSettings", &UamQueryHandler::HandleOpenAppPermissionSettings},
#if UAM_ENABLE_MOBILE_COMPANION
		{"repairCompanionLanAddress", &UamQueryHandler::HandleRepairCompanionLanAddress},
#endif
		{"selectSession", &UamQueryHandler::HandleSelectSession},
		{"acknowledgeChatAttention", &UamQueryHandler::HandleAcknowledgeChatAttention},
		{"setChatSnoozedUntil", &UamQueryHandler::HandleSetChatSnoozedUntil},
		{"setChatSettled", &UamQueryHandler::HandleSetChatSettled},
		{"setVisibleChatIds", &UamQueryHandler::HandleSetVisibleChatIds},
		{"releaseChatMessages", &UamQueryHandler::HandleReleaseChatMessages},
		{"getChatMessages", &UamQueryHandler::HandleGetChatMessages},
		{"promoteChatHistoryRead", &UamQueryHandler::HandlePromoteChatHistoryRead},
		{"getChatFileChangeReceipts", &UamQueryHandler::HandleGetChatFileChangeReceipts},
		{"applyOrganizationAction", &UamQueryHandler::HandleOrganizationAction},
		{"getToolCallContent", &UamQueryHandler::HandleGetToolCallContent},
		{"getAttachmentImagePreview", &UamQueryHandler::HandleGetAttachmentImagePreview},
		{"createSideChat", &UamQueryHandler::HandleCreateSideChat},
		{"dismissSideChat", &UamQueryHandler::HandleDismissSideChat},
		{"createSession", &UamQueryHandler::HandleCreateSession},
		{"branchFromMessage", &UamQueryHandler::HandleBranchFromMessage},
		{"retryFailedMessage", &UamQueryHandler::HandleRetryFailedMessage},
		{"openNativeSessionChat", &UamQueryHandler::HandleOpenNativeSessionChat},
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		{"listGeminiChildConversations", &UamQueryHandler::HandleListGeminiChildConversations},
#endif
		{"renameSession", &UamQueryHandler::HandleRenameSession},
		{"regenerateChatTitle", &UamQueryHandler::HandleRegenerateChatTitle},
		{"cancelChatTitle", &UamQueryHandler::HandleCancelChatTitle},
		{"setChatPinned", &UamQueryHandler::HandleSetChatPinned},
		{"setChatProvider", &UamQueryHandler::HandleSetChatProvider},
		{"setChatModel", &UamQueryHandler::HandleSetChatModel},
		{"setChatCodexOptions", &UamQueryHandler::HandleSetChatCodexOptions},
		{"setChatApprovalMode", &UamQueryHandler::HandleSetChatApprovalMode},
		{"setChatUamAgent", &UamQueryHandler::HandleSetChatUamAgent},
		{"setChatUamControlEnabled", &UamQueryHandler::HandleSetChatUamControlEnabled},
		{"listUamAgents", &UamQueryHandler::HandleListUamAgents},
		{"browseProviderAgentImport", &UamQueryHandler::HandleBrowseProviderAgentImport},
		{"previewProviderAgentImport", &UamQueryHandler::HandlePreviewProviderAgentImport},
		{"discoverProviderAgents", &UamQueryHandler::HandleDiscoverProviderAgents},
		{"importProviderAgent", &UamQueryHandler::HandleImportProviderAgent},
		{"listAgentDefinitions", &UamQueryHandler::HandleListAgentDefinitions},
		{"saveAgentDefinition", &UamQueryHandler::HandleSaveAgentDefinition},
		{"deleteAgentDefinition", &UamQueryHandler::HandleDeleteAgentDefinition},
		{"getManagedAgentTranscript", &UamQueryHandler::HandleGetManagedAgentTranscript},
		{"listManagedSubagents", &UamQueryHandler::HandleListManagedSubagents},
		{"cancelManagedSubagent", &UamQueryHandler::HandleCancelManagedSubagent},
		{"submitManagedSubagentFollowup", &UamQueryHandler::HandleSubmitManagedSubagentFollowup},
		{"resumeAgentRun", &UamQueryHandler::HandleResumeAgentRun},
		{"setChatCommandSafetyTier", &UamQueryHandler::HandleSetChatCommandSafetyTier},
		// Feature routes exist only in builds that include the feature; excluded actions are unknown.
#if UAM_ENABLE_COMPUTER_USE
		{"setChatComputerUseEnabled", &UamQueryHandler::HandleSetChatComputerUseEnabled},
		{"setChatComputerUseBackend", &UamQueryHandler::HandleSetChatComputerUseBackend},
		{"setComputerUseControl", &UamQueryHandler::HandleSetComputerUseControl},
		{"getComputerUseSettings", &UamQueryHandler::HandleGetComputerUseSettings},
		{"setComputerUseSettings", &UamQueryHandler::HandleSetComputerUseSettings},
		{"listComputerUseApplications", &UamQueryHandler::HandleListComputerUseApplications},
		{"checkComputerUsePermissions", &UamQueryHandler::HandleCheckComputerUsePermissions},
		{"requestComputerUsePermission", &UamQueryHandler::HandleRequestComputerUsePermission},
		{"openComputerUseSystemSettings", &UamQueryHandler::HandleOpenComputerUseSystemSettings},
#endif
#if UAM_ENABLE_MOBILE_COMPANION
		{"getCompanionSettings", &UamQueryHandler::HandleGetCompanionSettings},
		{"restartCompanion", &UamQueryHandler::HandleRestartCompanion},
		{"setCompanionEnabled", &UamQueryHandler::HandleSetCompanionEnabled},
		{"setCompanionKeychainPrompts", &UamQueryHandler::HandleSetCompanionKeychainPrompts},
		{"getCompanionToken", &UamQueryHandler::HandleGetCompanionToken},
		{"regenerateCompanionToken", &UamQueryHandler::HandleRegenerateCompanionToken},
		{"resolveCompanionConfirmation", &UamQueryHandler::HandleResolveCompanionConfirmation},
		{"automationHttpRequest", &UamQueryHandler::HandleAutomationHttpRequest},
#if UAM_ENABLE_WEBHOOKS
		{"automationWebhookRequest", &UamQueryHandler::HandleAutomationWebhookRequest},
#endif
		{"approveAutomationChat", &UamQueryHandler::HandleApproveAutomationChat},
		{"getAutomationTokens", &UamQueryHandler::HandleGetAutomationTokens},
		{"createAutomationToken", &UamQueryHandler::HandleCreateAutomationToken},
		{"revokeAutomationToken", &UamQueryHandler::HandleRevokeAutomationToken},
		{"regenerateAutomationToken", &UamQueryHandler::HandleRegenerateAutomationToken},
		{"getAutomationSchedules", &UamQueryHandler::HandleGetAutomationSchedules},
		{"saveAutomationSchedule", &UamQueryHandler::HandleSaveAutomationSchedule},
		{"setAutomationSchedulePaused", &UamQueryHandler::HandleSetAutomationSchedulePaused},
		{"deleteAutomationSchedule", &UamQueryHandler::HandleDeleteAutomationSchedule},
#endif
		{"setChatMemoryEnabled", &UamQueryHandler::HandleSetChatMemoryEnabled},
		{"setChatSmallModelMode", &UamQueryHandler::HandleSetChatSmallModelMode},
#if UAM_ENABLE_SSH
		{"setChatRemoteRecovery", &UamQueryHandler::HandleSetChatRemoteRecovery},
#endif
		{"moveChatWorkspace", &UamQueryHandler::HandleMoveChatWorkspace},
		{"getMemorySettings", &UamQueryHandler::HandleGetMemorySettings},
		{"setMemorySettings", &UamQueryHandler::HandleSetMemorySettings},
		{"readCentralInstructionFile", &UamQueryHandler::HandleReadCentralInstructionFile},
		{"saveCentralInstructionFile", &UamQueryHandler::HandleSaveCentralInstructionFile},
		{"setCentralProviderConfiguration", &UamQueryHandler::HandleSetCentralProviderConfiguration},
		{"setMcpServers", &UamQueryHandler::HandleSetMcpServers},
		{"getProviderMcpStatus", &UamQueryHandler::HandleGetProviderMcpStatus},
		{"setProviderMcpConfiguration", &UamQueryHandler::HandleSetProviderMcpConfiguration},
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
		{"previewOpenCodeMcpImport", &UamQueryHandler::HandlePreviewOpenCodeMcpImport},
#endif
#if UAM_ENABLE_RUNTIME_CUSTOM_ACP
		{"getCustomAcpAgents", &UamQueryHandler::HandleGetCustomAcpAgents},
		{"setCustomAcpAgent", &UamQueryHandler::HandleSetCustomAcpAgent},
		{"removeCustomAcpAgent", &UamQueryHandler::HandleRemoveCustomAcpAgent},
		{"allowCustomAcpAgent", &UamQueryHandler::HandleAllowCustomAcpAgent},
		{"setChatCustomAcpAgent", &UamQueryHandler::HandleSetChatCustomAcpAgent},
#endif
#if UAM_ENABLE_VCS_ADAPTERS
		{"getVcsAdapters", &UamQueryHandler::HandleGetVcsAdapters},
		{"addVcsAdapter", &UamQueryHandler::HandleAddVcsAdapter},
		{"approveVcsAdapter", &UamQueryHandler::HandleApproveVcsAdapter},
		{"removeVcsAdapter", &UamQueryHandler::HandleRemoveVcsAdapter},
		{"turnOnVcsAdapter", &UamQueryHandler::HandleTurnOnVcsAdapter},
		{"runVcsAdapterAction", &UamQueryHandler::HandleRunVcsAdapterAction},
#endif
		{"setUamAgentPreferences", &UamQueryHandler::HandleSetUamAgentPreferences},
		{"setSidebarSettings", &UamQueryHandler::HandleSetSidebarSettings},
		{"setSidebarChatOrder", &UamQueryHandler::HandleSetSidebarChatOrder},
		{"setComposerSettings", &UamQueryHandler::HandleSetComposerSettings},
		{"setPermissionCommandRules", &UamQueryHandler::HandleSetPermissionCommandRules},
		{"testPermissionCommandRules", &UamQueryHandler::HandleTestPermissionCommandRules},
		{"setNativeImportFilters", &UamQueryHandler::HandleSetNativeImportFilters},
		{"setVcsSettings", &UamQueryHandler::HandleSetVcsSettings},
		{"setStorageSettings", &UamQueryHandler::HandleSetStorageSettings},
		{"setProviderAvailability", &UamQueryHandler::HandleSetProviderAvailability},
		{"dismissGettingStarted", &UamQueryHandler::HandleDismissGettingStarted},
		{"setUpdateSettings", &UamQueryHandler::HandleSetUpdateSettings},
		{"setProviderChatDefaults", &UamQueryHandler::HandleSetProviderChatDefaults},
		{"setEditorSettings", &UamQueryHandler::HandleSetEditorSettings},
#if UAM_ENABLE_SSH
		{"setExecutionRoutingSettings", &UamQueryHandler::HandleSetExecutionRoutingSettings},
		{"listRepositoryMatches", &UamQueryHandler::HandleListRepositoryMatches},
		{"requestHostLoad", &UamQueryHandler::HandleRequestHostLoad},
		{"releaseExecutionRoutingReservation", &UamQueryHandler::HandleReleaseExecutionRoutingReservation},
#endif
		{"exportLocalChats", &UamQueryHandler::HandleExportLocalChats},
		{"importLocalChats", &UamQueryHandler::HandleImportLocalChats},
		{"getLegacyChatImports", &UamQueryHandler::HandleGetLegacyChatImports},
		{"resolveLegacyChatImport", &UamQueryHandler::HandleResolveLegacyChatImport},
		{"setShellActions", &UamQueryHandler::HandleSetShellActions},
		{"setComputePools", &UamQueryHandler::HandleSetComputePools},
		{"setHostAdmission", &UamQueryHandler::HandleSetHostAdmission},
		{"runHeldWorkAnyway", &UamQueryHandler::HandleRunHeldWorkAnyway},
		{"applyShellActions", &UamQueryHandler::HandleApplyShellActions},
		{"getLeftoverShellActions", &UamQueryHandler::HandleGetLeftoverShellActions},
		{"resolveLeftoverShellAction", &UamQueryHandler::HandleResolveLeftoverShellAction},
		{"dismissShellActionNotification", &UamQueryHandler::HandleDismissShellActionNotification},
		{"managePullRequestWatch", &UamQueryHandler::HandleManagePullRequestWatch},
		{"refreshCliProviderVersion", &UamQueryHandler::HandleRefreshCliProviderVersion},
		{"refreshAllCliProviderVersions", &UamQueryHandler::HandleRefreshAllCliProviderVersions},
		{"applyCliProviderVersions", &UamQueryHandler::HandleApplyCliProviderVersions},
		{"applyCliProviderVersion", &UamQueryHandler::HandleApplyCliProviderVersion},
#if UAM_ENABLE_SSH
		{"previewRemoteHost", &UamQueryHandler::HandlePreviewRemoteHost},
		{"installRemoteHost", &UamQueryHandler::HandleInstallRemoteHost},
		{"saveRemoteHostOptions", &UamQueryHandler::HandleSaveRemoteHostOptions},
		{"checkRemoteHostInstruction", &UamQueryHandler::HandleCheckRemoteHostInstruction},
		{"removeRemoteHost", &UamQueryHandler::HandleRemoveRemoteHost},
		{"listRemoteDirectories", &UamQueryHandler::HandleListRemoteDirectories},
#endif
		{"browseMarkdownStoreDirectory", &UamQueryHandler::HandleBrowseMarkdownStoreDirectory},
		{"setMarkdownStoreDirectory", &UamQueryHandler::HandleSetMarkdownStoreDirectory},
		{"listMarkdownStoreEntries", &UamQueryHandler::HandleListMarkdownStoreEntries},
		{"createMarkdownStoreEntry", &UamQueryHandler::HandleCreateMarkdownStoreEntry},
		{"updateMarkdownStoreEntry", &UamQueryHandler::HandleUpdateMarkdownStoreEntry},
		{"setMarkdownStoreFavorite", &UamQueryHandler::HandleSetMarkdownStoreFavorite},
		{"browseMarkdownStoreImport", &UamQueryHandler::HandleBrowseMarkdownStoreImport},
		{"previewMarkdownStoreImports", &UamQueryHandler::HandlePreviewMarkdownStoreImports},
		{"importMarkdownStoreEntries", &UamQueryHandler::HandleImportMarkdownStoreEntries},
		{"revealMarkdownStoreEntry", &UamQueryHandler::HandleRevealMarkdownStoreEntry},
		{"editMarkdownStoreEntry", &UamQueryHandler::HandleEditMarkdownStoreEntry},
		{"deleteSession", &UamQueryHandler::HandleDeleteSession},
		{"deleteSessions", &UamQueryHandler::HandleDeleteSessions},
		{"createFolder", &UamQueryHandler::HandleCreateFolder},
		{"renameFolder", &UamQueryHandler::HandleRenameFolder},
		{"deleteFolder", &UamQueryHandler::HandleDeleteFolder},
		{"deleteFolders", &UamQueryHandler::HandleDeleteFolders},
		{"retryPendingDeletion", &UamQueryHandler::HandleRetryPendingDeletion},
		{"toggleFolder", &UamQueryHandler::HandleToggleFolder},
		{"reorderFolders", &UamQueryHandler::HandleReorderFolders},
		{"rescanFolderChats", &UamQueryHandler::HandleRescanFolderChats},
		{"previewUnsortedWorkspaceFolders", &UamQueryHandler::HandlePreviewUnsortedWorkspaceFolders},
		{"rebuildUnsortedWorkspaceFolders", &UamQueryHandler::HandleRebuildUnsortedWorkspaceFolders},
		{"setCustomIcon", &UamQueryHandler::HandleSetCustomIcon},
		{"createResourceCollection", &UamQueryHandler::HandleCreateResourceCollection},
		{"renameResourceCollection", &UamQueryHandler::HandleRenameResourceCollection},
		{"deleteResourceCollection", &UamQueryHandler::HandleDeleteResourceCollection},
		{"moveResourceCollection", &UamQueryHandler::HandleMoveResourceCollection},
		{"toggleResourceCollection", &UamQueryHandler::HandleToggleResourceCollection},
		{"reorderResourceCollections", &UamQueryHandler::HandleReorderResourceCollections},
		{"addResourceReference", &UamQueryHandler::HandleAddResourceReference},
		{"removeResourceReference", &UamQueryHandler::HandleRemoveResourceReference},
		{"reorderResourceReferences", &UamQueryHandler::HandleReorderResourceReferences},
		{"browseFolderDirectory", &UamQueryHandler::HandleBrowseFolderDirectory},
		{"searchChatMessages", &UamQueryHandler::HandleSearchChatMessages},
		{"listMemoryEntries", &UamQueryHandler::HandleListMemoryEntries},
		{"readMemoryEntry", &UamQueryHandler::HandleReadMemoryEntry},
		{"createMemoryEntry", &UamQueryHandler::HandleCreateMemoryEntry},
		{"deleteMemoryEntry", &UamQueryHandler::HandleDeleteMemoryEntry},
		{"openMemoryRoot", &UamQueryHandler::HandleOpenMemoryRoot},
		{"revealMemoryEntry", &UamQueryHandler::HandleRevealMemoryEntry},
		{"openWorkspaceDirectory", &UamQueryHandler::HandleOpenWorkspaceDirectory},
		{"openWorkspaceEditor", &UamQueryHandler::HandleOpenWorkspaceEditor},
		{"openWorkspaceTerminal", &UamQueryHandler::HandleOpenWorkspaceTerminal},
		{"getChatWorktreeStatus", &UamQueryHandler::HandleGetChatWorktreeStatus},
		{"listChatBranches", &UamQueryHandler::HandleListChatBranches},
		{"switchChatBranch", &UamQueryHandler::HandleSwitchChatBranch},
		{"createChatWorktree", &UamQueryHandler::HandleCreateChatWorktree},
		{"discardChatWorktreeChanges", &UamQueryHandler::HandleDiscardChatWorktreeChanges},
		{"answerWorktreeCleanup", &UamQueryHandler::HandleAnswerWorktreeCleanup},
		{"restoreChatWorktree", &UamQueryHandler::HandleRestoreChatWorktree},
		{"portChatWorktreeChanges", &UamQueryHandler::HandlePortChatWorktreeChanges},
		{"previewChatTurnRollback", &UamQueryHandler::HandlePreviewChatTurnRollback},
		{"rollbackChatTurn", &UamQueryHandler::HandleRollbackChatTurn},
		{"getWorkspaceVcsContext", &UamQueryHandler::HandleGetWorkspaceVcsContext},
		{"getVcsCommitStatus", &UamQueryHandler::HandleGetVcsCommitStatus},
		{"captureChatReferenceContext", &UamQueryHandler::HandleCaptureChatReferenceContext},
		{"getVcsFileDiff", &UamQueryHandler::HandleGetVcsFileDiff},
		{"getVcsHistory", &UamQueryHandler::HandleGetVcsHistory},
		{"getVcsRevisionDiff", &UamQueryHandler::HandleGetVcsRevisionDiff},
		{"updateVcsWorkspace", &UamQueryHandler::HandleUpdateVcsWorkspace},
		{"getSvnMirrorState", &UamQueryHandler::HandleGetSvnMirrorState},
		{"pullSvnMirror", &UamQueryHandler::HandlePullSvnMirror},
		{"publishSvnMirror", &UamQueryHandler::HandlePublishSvnMirror},
		{"getVcsOrigin", &UamQueryHandler::HandleGetVcsOrigin},
		{"getVcsOpenIn", &UamQueryHandler::HandleGetVcsOpenIn},
		{"cancelVcsRequest", &UamQueryHandler::HandleCancelVcsRequest},
		{"getWorkspaceFilePreview", &UamQueryHandler::HandleGetWorkspaceFilePreview},
		{"commitVcsChanges", &UamQueryHandler::HandleCommitVcsChanges},
		{"resolveVcsConflict", &UamQueryHandler::HandleResolveVcsConflict},
		{"mergeVcsBranch", &UamQueryHandler::HandleMergeVcsBranch},
		{"generateVcsCommitMessage", &UamQueryHandler::HandleGenerateVcsCommitMessage},
		{"listMemoryScanCandidates", &UamQueryHandler::HandleListMemoryScanCandidates},
		{"scanCurrentChats", &UamQueryHandler::HandleScanCurrentChats},
		{"recordRuntimeActivity", &UamQueryHandler::HandleRuntimeActivity},
#if UAM_ENABLE_MOBILE_COMPANION
		{"companionCliTerminal", &UamQueryHandler::HandleCompanionCli},
#endif
		{"startCliTerminal", &UamQueryHandler::HandleStartCli},
		{"stopCliTerminal", &UamQueryHandler::HandleStopCli},
		{"steerCliTerminal", &UamQueryHandler::HandleSteerCliTerminal},
		{"resizeCliTerminal", &UamQueryHandler::HandleResizeCli},
		{"writeCliInput", &UamQueryHandler::HandleWriteCliInput},
		{"setVoiceInputSettings", &UamQueryHandler::HandleSetVoiceInputSettings},
		{"startDictation", &UamQueryHandler::HandleStartDictation},
		{"stopDictation", &UamQueryHandler::HandleStopDictation},
		{"stageChatAttachments", &UamQueryHandler::HandleStageChatAttachments},
		{"pickChatAttachmentFiles", &UamQueryHandler::HandlePickChatAttachmentFiles},
		{"takeDroppedAttachmentPaths", &UamQueryHandler::HandleTakeDroppedAttachmentPaths},
		{"cancelChatAttachmentStaging", &UamQueryHandler::HandleCancelChatAttachmentStaging},
		{"discardStagedChatAttachment", &UamQueryHandler::HandleDiscardStagedChatAttachment},
		{"sendAcpPrompt", &UamQueryHandler::HandleSendAcpPrompt},
		{"compactAcpSession", &UamQueryHandler::HandleCompactAcpSession},
		{"resumeQueuedAcpPrompts", &UamQueryHandler::HandleResumeQueuedAcpPrompts},
		{"manageQueuedAcpPrompt", &UamQueryHandler::HandleManageQueuedAcpPrompt},
		{"discoverProviderModels", &UamQueryHandler::HandleDiscoverProviderModels},
		{"setAcpConfigOption", &UamQueryHandler::HandleSetAcpConfigOption},
		{"setNativeModelOption", &UamQueryHandler::HandleSetNativeModelOption},
		{"refreshNativeModelOptions", &UamQueryHandler::HandleRefreshNativeModelOptions},
		{"cancelAcpTurn", &UamQueryHandler::HandleCancelAcpTurn},
		{"resolveAcpPermission", &UamQueryHandler::HandleResolveAcpPermission},
		{"resolveAcpUserInput", &UamQueryHandler::HandleResolveAcpUserInput},
		{"submitSecretRequest", &UamQueryHandler::HandleSubmitSecretRequest},
		{"forgetSavedSecret", &UamQueryHandler::HandleForgetSavedSecret},
		{"stopAcpSession", &UamQueryHandler::HandleStopAcpSession},
		{"treatRemoteStopAsStopped", &UamQueryHandler::HandleTreatRemoteStopAsStopped},
		{"writeClipboardText", &UamQueryHandler::HandleWriteClipboardText},
		{"openHtmlView", &UamQueryHandler::HandleOpenHtmlView},
		{"saveHtmlView", &UamQueryHandler::HandleSaveHtmlView},
		{"setTheme", &UamQueryHandler::HandleSetTheme},
		{"listThemes", &UamQueryHandler::HandleListThemes},
		{"saveTheme", &UamQueryHandler::HandleSaveTheme},
		{"deleteTheme", &UamQueryHandler::HandleDeleteTheme},
		{"setGoal", &UamQueryHandler::HandleSetGoal},
		{"updateGoalStatus", &UamQueryHandler::HandleUpdateGoalStatus},
		{"updateGoalObjective", &UamQueryHandler::HandleUpdateGoalObjective},
		{"setActiveGoal", &UamQueryHandler::HandleSetActiveGoal},
		{"resumeGoal", &UamQueryHandler::HandleResumeGoal},
		{"removeGoal", &UamQueryHandler::HandleRemoveGoal},
	};

	for (const Route& route : kRoutes)
	{
		if (route.action == action)
		{
			// First, so an answer to a waiting UAM card is accepted even after the tools paused.
			if (uam::cef::IsUserChatActivity(action)) uam::UamControlService::RenewForUserActivity(m_app, chat_id);
			(this->*route.handler)(browser, payload, cb);
			if (m_app.poll_after_action) m_app.poll_after_action();
			return true;
		}
	}

	return false;
}

bool UamQueryHandler::OnQuery(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int64_t query_id, const CefString& request, bool /*persistent*/, CefRefPtr<Callback> callback)
{
	CEF_REQUIRE_UI_THREAD();

	if (!uam::cef::IsTrustedMainFrame(frame, m_trustedUiIndexUrl))
	{
		callback->Failure(403, "Privileged bridge is restricted to the bundled UI.");
		return true;
	}

	const uam::cef::BridgeRequestParseResult parsed = uam::cef::ParseBridgeRequest(request.ToString());
	if (!parsed.ok)
	{
		callback->Failure(parsed.status, parsed.error);
		return true;
	}

	const std::string& action = parsed.request.action;
	const nlohmann::json& payload = parsed.request.payload;

	if (action == "getWindowChrome" || action == "windowCommand" || action == "restartApplication" || action == "quitApplication")
	{
		HandleWindowChrome(browser, action, payload, callback);
		return true;
	}
	// Local profile selection is desktop-only, outside the companion DispatchAction path.
	if (action == "restartToApplyDataFolder")
	{
		HandleRestartToApplyDataFolder(browser, payload, callback);
		return true;
	}
	if (action == "getDataFolderSettings" || action == "chooseDataFolder" || action == "cancelDataFolderChoice" || action == "rollbackDataFolderTransfer")
	{
		HandleDataFolderSettings(action, payload, callback);
		return true;
	}

	if (ParkDuringStartup(browser, frame, query_id, request, callback)) return true;

	const std::string port_chat_id = (action == "portChatWorktreeChanges" || action == "discardChatWorktreeChanges") && payload.contains("chatId") && payload["chatId"].is_string() ? payload["chatId"].get<std::string>() : std::string();
	const std::unordered_map<std::string, std::shared_ptr<uam::AppState::GitPortRequest>>::const_iterator previous_port = m_app.git_port_requests.find(port_chat_id);
	const std::shared_ptr<uam::AppState::GitPortRequest> prior_port = previous_port == m_app.git_port_requests.end() ? nullptr : previous_port->second;
	try
	{
		if (action == "submitManagedSubagentFollowup")
			m_managedFollowupQueryIdentities[callback.get()] = ChatIconQueryIdentity{browser ? browser->GetIdentifier() : -1, frame ? frame->GetIdentifier().ToString() : "", query_id};
		if (action == "searchChatMessages") m_searchQueryId = query_id;
		m_dispatchingQuery = ChatIconQueryIdentity{browser ? browser->GetIdentifier() : -1, frame ? frame->GetIdentifier().ToString() : "", query_id};
		if (action == "setGoal" || action == "updateGoalStatus" || action == "resumeGoal" ||
		    action == "updateGoalObjective" || action == "setActiveGoal" || action == "removeGoal")
			m_goalQueryIdentities[callback.get()] = ChatIconQueryIdentity{browser ? browser->GetIdentifier() : -1, frame ? frame->GetIdentifier().ToString() : "", query_id};
		if (action == "installRemoteHost")
			m_remoteInstallQueryIdentities[callback.get()] = ChatIconQueryIdentity{browser ? browser->GetIdentifier() : -1, frame ? frame->GetIdentifier().ToString() : "", query_id};
		if (action == "setCustomIcon") BeginChatIconQuery(callback.get(),
		    browser ? browser->GetIdentifier() : -1, frame ? frame->GetIdentifier().ToString() : "", query_id);
		if (!DispatchAction(action, browser, payload, callback))
		{
			uam::diagnostics::Write("[bridge] Unknown action: " + action);
			callback->Failure(404, "This action is not supported.");
		}
		if (!port_chat_id.empty())
		{
			const std::unordered_map<std::string, std::shared_ptr<uam::AppState::GitPortRequest>>::const_iterator current = m_app.git_port_requests.find(port_chat_id);
			const std::weak_ptr<void> lifetime = m_asyncLifetime;
			if (current != m_app.git_port_requests.end() && current->second != prior_port &&
			    !current->second->handler_lifetime.owner_before(lifetime) && !lifetime.owner_before(current->second->handler_lifetime))
			{
				current->second->query_id = query_id;
				current->second->browser_id = browser ? browser->GetIdentifier() : -1;
				current->second->frame_id = frame ? frame->GetIdentifier().ToString() : "";
			}
		}
	}
	catch (const nlohmann::json::exception& ex)
	{
		callback->Failure(400, std::string("Invalid bridge payload: ") + ex.what());
	}
	catch (const std::exception& ex)
	{
		callback->Failure(500, std::string("Bridge request failed: ") + ex.what());
	}

	m_managedFollowupQueryIdentities.erase(callback.get());
	m_chatIconQueryIdentities.erase(callback.get());
	m_remoteInstallQueryIdentities.erase(callback.get());
	m_goalQueryIdentities.erase(callback.get());
	m_dispatchingQuery = ChatIconQueryIdentity{-1, "", -1};
	return true;
}

namespace
{
	// A cancelled native history query keeps its read and save but receives no history.
	class NativeHistoryDeliveryCallback final : public CefMessageRouterBrowserSide::Callback
	{
	  public:
		NativeHistoryDeliveryCallback(CefRefPtr<CefMessageRouterBrowserSide::Callback> inner, std::function<bool()> withdrawn)
		    : m_inner(std::move(inner)), m_withdrawn(std::move(withdrawn)) {}
		void Success(const CefString& response) override
		{
			if (m_withdrawn()) Withdraw(); else m_inner->Success(response);
		}
		void Success(const void* data, size_t size) override
		{
			if (m_withdrawn()) Withdraw(); else m_inner->Success(data, size);
		}
		void Failure(int code, const CefString& message) override
		{
			if (m_withdrawn()) Withdraw(); else m_inner->Failure(code, message);
		}

	  private:
		void Withdraw() { m_inner->Failure(409, "A newer history request replaced this one."); }
		CefRefPtr<CefMessageRouterBrowserSide::Callback> m_inner;
		std::function<bool()> m_withdrawn;
		IMPLEMENT_REFCOUNTING(NativeHistoryDeliveryCallback);
	};
}

std::shared_ptr<UamQueryHandler::NativeHistoryRequest> UamQueryHandler::BeginNativeHistoryRead(const std::string& key,
    CefRefPtr<Callback>& cb, std::shared_ptr<NativeHistoryRequest> request)
{
	request->query = m_dispatchingQuery;
	m_nativeHistoryRequests[key] = request;
	cb = new NativeHistoryDeliveryCallback(cb, [weak = std::weak_ptr<NativeHistoryRequest>(request)]()
	{
		const auto current = weak.lock();
		return current && current->delivery_cancelled;
	});
	return request;
}

bool UamQueryHandler::AwaitNativeHistoryRead(const std::string& key, CefRefPtr<Callback> cb, std::function<void()> retry, bool replace_older)
{
	const auto pending = m_nativeHistoryRequests.find(key);
	if (pending == m_nativeHistoryRequests.end()) return false;
	// The newer request replaces delivery, not the read: it retries once the read has saved its result.
	if (replace_older)
		pending->second->delivery_cancelled = true;
	pending->second->waiters.push_back({m_dispatchingQuery, std::move(cb), std::move(retry)});
	return true;
}

void UamQueryHandler::FinishNativeHistoryRead(const std::string& key, const std::shared_ptr<NativeHistoryRequest>& request)
{
	const auto found = m_nativeHistoryRequests.find(key);
	if (found == m_nativeHistoryRequests.end() || found->second != request) return;
	m_nativeHistoryRequests.erase(found);
	const auto waiters = std::move(request->waiters);
	request->waiters.clear();
	// Waiters reuse the saved result directly; otherwise the next request for this chat does.
	if (waiters.empty() && request->delivery_cancelled && request->cache_filled) m_reusableNativeHistory.insert(key);
	const ChatIconQueryIdentity outer = m_dispatchingQuery;
	for (const auto& waiter : waiters)
	{
		m_dispatchingQuery = waiter.query;
		m_retryReusesSavedRead = request->cache_filled;
		try { waiter.retry(); }
		catch (const std::exception& ex) { waiter.callback->Failure(500, std::string("Bridge request failed: ") + ex.what()); }
		catch (...) { waiter.callback->Failure(500, "Bridge request failed."); }
		m_retryReusesSavedRead = false;
	}
	m_dispatchingQuery = outer;
}

void UamQueryHandler::StopNativeHistoryReadsOnHost(const std::string& host_id)
{
	for (const auto& [key, request] : m_nativeHistoryRequests)
		if (!host_id.empty() && request->execution_host_id == host_id) request->request_stop();
}

void UamQueryHandler::BeginChatIconQuery(Callback* callback, int browser_id, const std::string& frame_id, int64_t query_id)
{
	m_chatIconQueryIdentities[callback] = ChatIconQueryIdentity{browser_id, frame_id, query_id};
}

void UamQueryHandler::CancelChatIconQuery(int browser_id, const std::string& frame_id, int64_t query_id)
{
	const ChatIconQueryIdentity identity{browser_id, frame_id, query_id};
	const std::map<ChatIconQueryIdentity, std::function<void()>>::iterator icon = m_chatIconCancellations.find(identity);
	if (icon != m_chatIconCancellations.end())
	{
		std::function<void()> cancel = std::move(icon->second);
		m_chatIconCancellations.erase(icon);
		cancel();
	}
}

bool UamQueryHandler::ParkDuringStartup(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int64_t query_id, const CefString& request, CefRefPtr<Callback> callback)
{
	if (!m_app.startup_state_loading) return false;
	// ponytail: one gate for every action instead of per-handler checks; the wait is the chat-list load, seconds at most.
	m_parkedQueries.push_back({browser, frame, query_id, request, callback});
	return true;
}

void UamQueryHandler::ResumeParkedQueries()
{
	CEF_REQUIRE_UI_THREAD();
	std::vector<ParkedQuery> parked = std::exchange(m_parkedQueries, {});
	for (ParkedQuery& query : parked)
		(void)OnQuery(query.browser, query.frame, query.query_id, query.request, false, query.callback);
}

void UamQueryHandler::OnQueryCanceled(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int64_t query_id)
{
	std::erase_if(m_parkedQueries, [&](const ParkedQuery& parked)
	{
		return parked.query_id == query_id && (!browser || !parked.browser || parked.browser->GetIdentifier() == browser->GetIdentifier()) &&
		    (!frame || !parked.frame || parked.frame->GetIdentifier() == frame->GetIdentifier());
	});
	const ChatIconQueryIdentity goal_identity{browser ? browser->GetIdentifier() : -1, frame ? frame->GetIdentifier().ToString() : "", query_id};
	const auto followup = m_managedFollowupQueryOperations.find(goal_identity);
	if (followup != m_managedFollowupQueryOperations.end())
	{
		if (const auto operation = followup->second.lock()) operation->cancelled = true;
		m_managedFollowupQueryOperations.erase(followup);
	}
	const std::map<ChatIconQueryIdentity, std::weak_ptr<GoalMutationOperation>>::iterator goal_operation = m_goalQueryOperations.find(goal_identity);
	if (goal_operation != m_goalQueryOperations.end())
	{
		if (const std::shared_ptr<GoalMutationOperation> operation = goal_operation->second.lock()) operation->cancelled = true;
		m_goalQueryOperations.erase(goal_operation);
	}
	for (const auto& install : m_remoteInstallStops)
		if (install.first == goal_identity)
			if (const std::shared_ptr<std::stop_source> stop = install.second.lock()) stop->request_stop();
	CancelChatIconQuery(browser ? browser->GetIdentifier() : -1, frame ? frame->GetIdentifier().ToString() : "", query_id);
	for (const auto& [key, request] : m_nativeHistoryRequests)
	{
		if (request->query == goal_identity) request->delivery_cancelled = true;
		std::erase_if(request->waiters, [&](const NativeHistoryRequest::Waiter& waiter) { return waiter.query == goal_identity; });
	}
	if (query_id == m_searchQueryId)
	{
		++*m_searchGeneration;
		m_searchQueryId = -1;
	}
	const std::weak_ptr<void> lifetime = m_asyncLifetime;
	for (const std::pair<const std::string, std::shared_ptr<uam::AppState::GitPortRequest>>& entry : m_app.git_port_requests)
	{
		const uam::AppState::GitPortRequest& request = *entry.second;
		if (browser && frame && request.query_id == query_id && request.browser_id == browser->GetIdentifier() && request.frame_id == frame->GetIdentifier().ToString() &&
		    !request.handler_lifetime.owner_before(lifetime) && !lifetime.owner_before(request.handler_lifetime)) request.cancellation->request_stop();
	}
}
