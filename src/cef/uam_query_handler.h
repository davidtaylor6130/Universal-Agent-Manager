#pragma once

#include "include/cef_task.h"

#include <array>
#include <set>
#include <atomic>
#include <map>
#include <tuple>
#include <utility>
#include <functional>

#include "common/config/build_features.h"
#if UAM_ENABLE_MOBILE_COMPANION
#include "cef/companion_server.h"
#include "common/companion/desktop_confirmation.h"
#endif
#include "cef/send_idempotency_window.h"
#include "common/security/permission_change_log.h"
#include <memory>
#include <stop_token>

#include "cef/cef_includes.h"
#include "include/cef_thread.h"
#include "common/state/app_state.h"
#include "app/transcript_retention_service.h"
#include "app/managed_subagent_control_service.h"
#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <filesystem>
#include <unordered_map>
#include <thread>
#include <vector>

namespace uam::io { enum class AtomicWriteStage; }
namespace uam::query_handler_async { struct AsyncCefResult; }
namespace uam { struct WorkspaceDeletionTask; }
namespace uam::usage { class MultiHostHistory; class HistoryTransport; class AccountAllowanceService; }
struct ChatMessagePage;

/// <summary>
/// Handles all window.cefQuery() requests from the React frontend.
/// Registered with CefMessageRouterBrowserSide so that every call to
/// window.cefQuery({ request: JSON, onSuccess, onFailure }) arrives here.
///
/// Dispatches actions on the CEF UI thread and offloads blocking operations.
/// Async workers capture snapshots; completions stop when this handler is destroyed.
/// </summary>
class UamQueryHandler : public CefMessageRouterBrowserSide::Handler
{
  public:
	explicit UamQueryHandler(uam::AppState& app, std::string trusted_ui_index_url);
	~UamQueryHandler() override;
	bool StartCompanion(CefRefPtr<CefBrowser> browser);
	bool CompanionStartupFailed() const;

	bool OnQuery(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int64_t query_id, const CefString& request, bool persistent, CefRefPtr<Callback> callback) override;

	void OnQueryCanceled(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int64_t query_id) override;
	/// Dispatches, in arrival order, the requests that arrived while AppState::startup_state_loading was set.
	void ResumeParkedQueries();

  private:
	struct ParkedQuery
	{
		CefRefPtr<CefBrowser> browser;
		CefRefPtr<CefFrame> frame;
		int64_t query_id = 0;
		CefString request;
		CefRefPtr<Callback> callback;
	};
	std::vector<ParkedQuery> m_parkedQueries;
	bool ParkDuringStartup(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int64_t query_id, const CefString& request, CefRefPtr<Callback> callback);
	// Unrelated handler fixtures opt out before any usage/account worker can start.
	friend struct UamQueryHandlerTestAccess;
	UamQueryHandler(uam::AppState& app, std::string trusted_ui_index_url, bool start_background_readers);
	friend struct ChatIconHandlerTestAccess;
	friend struct CompanionConnectionHandlerTestAccess;
	friend struct GoalHandlerTestAccess;
	friend struct ManagedSubagentHandlerTestAccess;
	friend struct NativeMediaRefreshHandlerTestAccess;
	friend struct RemoteRefreshFeedbackTestAccess;
	friend struct NativeModelOptionsHandlerTestAccess;
	void BeginChatIconQuery(Callback* callback, int browser_id, const std::string& frame_id, int64_t query_id);
	void CancelChatIconQuery(int browser_id, const std::string& frame_id, int64_t query_id);
	uam::AppState& m_app;
	uam::TranscriptRetentionService m_transcriptRetention;
	std::shared_ptr<uam::usage::MultiHostHistory> m_usageHistory;
	std::shared_ptr<uam::usage::AccountAllowanceService> m_providerAllowances;
	CefRefPtr<CefThread> m_usageQueries;
	std::shared_ptr<uam::usage::HistoryTransport> m_usageTransport;
	CefRefPtr<CefThread> m_titleQueries;
	CefRefPtr<CefThread> m_vcsUpdates;
	/// SVN through Git state reads (#521), apart from updates, pulls and publishes so a panel refresh never queues behind them.
	CefRefPtr<CefThread> m_svnMirrorStateReads;
	CefRefPtr<CefThread> m_vcsMerges;
	/// One thread per running SVN branch switch, by chat, so a long one holds up neither an update, another switch nor a slow-query lane.
	std::map<std::string, CefRefPtr<CefThread>> m_branchSwitches;
	CefRefPtr<CefThread> m_snoozeQueries;
	CefRefPtr<CefThread> m_deletionWork;
	CefRefPtr<CefThread> m_instructionQueries;
	// Subprocess and network workers run here, off CEF's shared file lanes. One key always maps to one thread, so a chat's or host's work stays in order.
	std::array<CefRefPtr<CefThread>, 4> m_slowQueries;
	CefRefPtr<CefTaskRunner> SlowQueryRunner(const std::string& key);
	/// A remote chat is keyed by its host, so an unreachable host holds one thread however many of its chats ask.
	CefRefPtr<CefTaskRunner> SlowQueryRunner(const ChatSession& chat);
	std::set<std::string> m_snoozeRequests;
	std::size_t m_pendingFilePreviews = 0;
	std::size_t m_pendingCentralInstructionFiles = 0;
	std::shared_ptr<std::atomic<unsigned>> m_pendingWorkspaceVcsContexts = std::make_shared<std::atomic<unsigned>>(0);
	std::unordered_map<std::string, std::shared_ptr<std::stop_source>> m_titleRequests;
	// History, revision-diff and update requests in flight, by the caller's requestId, so cancelVcsRequest can stop their VCS client.
	std::unordered_map<std::string, std::shared_ptr<std::stop_source>> m_vcsRequestStops;
	/// Registers `stop` under `request_id` until the returned callback is answered, so cancelVcsRequest and quitting reach it.
	/// Null after answering `callback` itself, when the id is taken or too many requests run.
	CefRefPtr<Callback> TrackVcsRequest(const std::string& request_id, std::shared_ptr<std::stop_source> stop, CefRefPtr<Callback> callback, std::string_view busy);
	// Stops SVN folder discovery at shutdown; a switch has its own stop in m_vcsRequestStops.
	std::stop_source m_svnBranchDiscoveryStop;
	// Local working copies an update is rewriting, by request id, so no snapshot chat ports changes back into one meanwhile.
	std::unordered_map<std::string, std::filesystem::path> m_vcsUpdateTargets;
	/// <summary>The refusal for porting `chat` back while an update rewrites its snapshot's source working copy, or empty.</summary>
	std::string SnapshotSourceUpdateRefusal(const ChatSession& chat) const;
#if UAM_ENABLE_MOBILE_COMPANION
	std::shared_ptr<UamCompanionService> m_companion;
	// Phone requests that would loosen an agent's permissions, held until the user answers on the desktop.
	uam::companion::DesktopConfirmations m_companionConfirmations;
	/// True when the request was held for desktop confirmation; the companion reply has already failed.
	bool HoldCompanionLoosening(CefRefPtr<CefBrowser> browser, std::string_view action, const nlohmann::json& payload, CefRefPtr<Callback> callback);
#endif
	// Workers hold weak references so queued callbacks cannot outlive this handler.
	std::shared_ptr<void> m_asyncLifetime = std::make_shared<char>();
	uam::cef::SendIdempotencyWindow m_recentSendIds;
	struct ChatIconOperation
	{
		std::atomic<bool> cancelled{false};
		std::atomic<bool> finished{false};
	};
	using ChatIconQueryIdentity = std::tuple<int, std::string, int64_t>;
	std::unordered_map<std::string, std::shared_ptr<ChatIconOperation>> m_chatIconOperations;
	std::unordered_map<Callback*, ChatIconQueryIdentity> m_chatIconQueryIdentities;
	std::map<ChatIconQueryIdentity, std::function<void()>> m_chatIconCancellations;
	struct GoalMutationOperation
	{
		bool cancelled = false;
		bool finished = false;
	};
	std::unordered_map<std::string, std::shared_ptr<GoalMutationOperation>> m_goalMutations;
	std::unordered_map<Callback*, ChatIconQueryIdentity> m_goalQueryIdentities;
	// SSH helper setup runs for minutes on its own thread; query cancellation and shutdown stop it.
	CefRefPtr<CefThread> m_remoteInstallQueries;
	std::unordered_map<Callback*, ChatIconQueryIdentity> m_remoteInstallQueryIdentities;
	std::vector<std::pair<ChatIconQueryIdentity, std::weak_ptr<std::stop_source>>> m_remoteInstallStops;
	std::map<ChatIconQueryIdentity, std::weak_ptr<GoalMutationOperation>> m_goalQueryOperations;
	void PersistGoalMutation(CefRefPtr<CefBrowser> browser, const std::string& chat_id,
	    std::function<void()> rollback, std::function<bool(std::string*, std::function<bool()>, std::function<bool()>, std::function<void(bool, std::string)>)> execute,
	    CefRefPtr<Callback> callback, std::string success = "{}");
	// The combined Memory Store read of every SSH host; a newer request or shutdown stops it.
	std::stop_source m_memoryListStop;
	std::shared_ptr<std::atomic<std::uint64_t>> m_searchGeneration = std::make_shared<std::atomic<std::uint64_t>>(0);
	std::int64_t m_searchQueryId = -1;
	// Cancelling a native history query withdraws delivery only (David, 2026-10-25):
	// every history read finishes and is saved before anything is delivered. These
	// reads use local or SSH native files only, never a model call or provider cache.
	// The stop state is reserved for handler shutdown and ownership loss.
	struct NativeHistoryRequest : std::stop_source
	{
		NativeHistoryRequest() = default;
		explicit NativeHistoryRequest(const std::stop_source& shared) : std::stop_source(shared) {}
		ChatIconQueryIdentity query{-1, "", -1};
		bool delivery_cancelled = false;
		bool cache_filled = false; // The read finished and saved history now reflects it.
		std::string execution_host_id; // Set for remote refresh reads on this host; empty for local reads.
		struct Waiter { ChatIconQueryIdentity query; CefRefPtr<Callback> callback; std::function<void()> retry; };
		std::vector<Waiter> waiters;
	};
	std::unordered_map<std::string, std::shared_ptr<NativeHistoryRequest>> m_nativeHistoryRequests;
	// Saved results of delivery-cancelled reads, consumed by the next request for the same chat.
	// ponytail: no expiry; the next request of any kind for that chat consumes it.
	std::set<std::string> m_reusableNativeHistory;
	// References the browser listing attested in this run; the frontend cannot assert one.
	// ponytail: cleared at 4096 entries; a listing is re-read every time the browser opens.
	std::set<std::string> m_attestedGeminiChildren;
	// Hover warm-up reads an explicit open can still move ahead of queued status reads (#624).
	std::map<std::string, CefRefPtr<CefTask>> m_promotableHistoryReads;
	bool m_retryReusesSavedRead = false; // Set only while a waiter retries after a finished read.
	ChatIconQueryIdentity m_dispatchingQuery{-1, "", -1};
	// True while DispatchAction runs a phone companion request, so a permission change is logged with its source.
	bool m_dispatchingCompanion = false;
#if UAM_ENABLE_MOBILE_COMPANION
	std::string_view PermissionChangeSource() const { return m_dispatchingCompanion ? uam::permission_log::kSourceCompanion : uam::permission_log::kSourceUser; }
#else
	std::string_view PermissionChangeSource() const { return uam::permission_log::kSourceUser; }
#endif
	// Registers the read and wraps cb so a cancelled request receives no history.
	std::shared_ptr<NativeHistoryRequest> BeginNativeHistoryRead(const std::string& key, CefRefPtr<Callback>& cb,
	    std::shared_ptr<NativeHistoryRequest> request = std::make_shared<NativeHistoryRequest>());
	// replace_older=false keeps the pending request's delivery: for reads whose waiters re-read instead of reusing a saved result.
	bool AwaitNativeHistoryRead(const std::string& key, CefRefPtr<Callback> cb, std::function<void()> retry, bool replace_older = true);
	void FinishNativeHistoryRead(const std::string& key, const std::shared_ptr<NativeHistoryRequest>& request);
	// Stops remote refresh reads on a host whose helper connection is being replaced.
	void StopNativeHistoryReadsOnHost(const std::string& host_id);
	// Unacknowledged remote publication keeps ordinary reads detached from the old live graph.
	struct UnconfirmedNativeMediaHistory
	{
		std::filesystem::path data_root;
		std::shared_ptr<const std::uint8_t> incarnation;
		std::function<ChatSession*()> owner;
		std::shared_ptr<const std::uint8_t> observation = std::make_shared<const std::uint8_t>(0);
		std::string displayed_revision, displayed_digest;
	};
	std::unordered_map<std::string, UnconfirmedNativeMediaHistory> m_unconfirmedNativeMediaHistory;
	bool m_workspaceDeletionPending = false;
	/// Deletions confirmed while another one runs. Each starts when the one before it ends.
	struct QueuedDeletion
	{
		std::string action;
		nlohmann::json payload;
		CefRefPtr<CefBrowser> browser;
		CefRefPtr<Callback> reply;
	};
	std::vector<QueuedDeletion> m_queuedDeletions;
	// Chats whose last-opened value could not be written to a stale summary: an ordinary background save is queued
	// for each once the history read started by the same selection has finished with the file.
	std::unordered_set<std::string> m_recencySaveAfterRead;
	std::unordered_map<std::string, int> m_savedHistoryReadsInFlight;
	void DeferRecencySave(const std::string& chat_id);
	void ScheduleDeferredRecencySave(const std::string& chat_id, bool force = false);
	std::weak_ptr<uam::WorkspaceDeletionTask> m_workspaceDeletionTask;
	std::string m_trustedUiIndexUrl;
	using ActionHandler = void (UamQueryHandler::*)(CefRefPtr<CefBrowser>, const nlohmann::json&, CefRefPtr<Callback>);
	bool DispatchAction(std::string_view action, CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	bool HasActiveDeletionHistoryLoad() const;
	/// True when createSession names an existing workspace that the running deletion keeps, so it adds no workspace.
	bool CreatesChatInKeptWorkspace(const nlohmann::json& payload) const;

	// ---- action handlers -------------------------------------------------
	void RefreshUsageTargets();
	void HandleGetUsageHistory(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetProviderAllowances(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void RefreshAllowanceTargets();
	void HandleGetStartupNativeImports(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDiscoverSystemNativeImports(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAssignSystemNativeImportWorkspace(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResolveStartupNativeImports(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetInitialState(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetChatRuntimeMetrics(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAcknowledgeChatAttention(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatSnoozedUntil(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatSettled(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSelectSession(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetVisibleChatIds(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleReleaseChatMessages(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePromoteChatHistoryRead(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRefreshLocalNativeMedia(CefRefPtr<CefBrowser> browser, const ChatSession& chat,
	    const std::string& known_digest, const std::optional<std::pair<std::size_t, std::optional<std::size_t>>>& page,
	    bool defer_tool_call_content, CefRefPtr<Callback> cb);
	void HandleRefreshRemoteGeminiMedia(CefRefPtr<CefBrowser> browser, const ChatSession& chat,
	    const ExecutionHost& host, const std::string& known_digest,
	    const std::optional<std::pair<std::size_t, std::optional<std::size_t>>>& page,
	    bool defer_tool_call_content, CefRefPtr<Callback> cb);
	void HandleGetChatMessages(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	bool HandleReadUnconfirmedNativeMediaHistory(const std::string& chat_id, const std::string& known_digest,
	    const std::optional<std::pair<std::size_t, std::optional<std::size_t>>>& page,
	    bool defer_tool_call_content, const std::optional<std::pair<std::string, std::size_t>>& search_target, CefRefPtr<Callback> cb);
	std::function<ChatSession*()> CaptureUnconfirmedNativeMediaOwner(const std::string& chat_id);
	bool HandleReadUnconfirmedNativeMediaDetail(const std::string& chat_id, const nlohmann::json& payload,
	    std::optional<std::size_t> message_index, CefRefPtr<Callback> cb,
	    std::function<uam::query_handler_async::AsyncCefResult(const ChatMessagePage&)> resolve);
	void HandleGetChatFileChangeReceipts(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOrganizationAction(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetAttachmentImagePreview(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetToolCallContent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCreateSideChat(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDismissSideChat(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCreateSession(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRetryFailedMessage(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleBranchFromMessage(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOpenNativeSessionChat(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	void HandleListGeminiChildConversations(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
#endif
	uam::query_handler_async::AsyncCefResult FinishOpenNativeSessionChat(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, const ChatSession* native_snapshot = nullptr, bool native_snapshot_prepared = false, const std::string& expected_storage_revision = {}, bool publish = true);
	void HandleRegenerateChatTitle(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCancelChatTitle(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRenameSession(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatPinned(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	std::unordered_map<std::string, std::weak_ptr<const char>> m_passiveMetadataSaves;
	void SavePassiveChatMetadata(CefRefPtr<CefBrowser> browser, const ChatSession& chat,
	    std::optional<std::string> title, std::optional<bool> pinned, CefRefPtr<Callback> cb);
	void HandleSetChatProvider(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatModel(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatCodexOptions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatApprovalMode(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatUamAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatUamControlEnabled(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListUamAgents(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleBrowseProviderAgentImport(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePreviewProviderAgentImport(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDiscoverProviderAgents(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleImportProviderAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListAgentDefinitions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSaveAgentDefinition(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDeleteAgentDefinition(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	struct ManagedFollowupOperation
	{
		bool cancelled = false;
		bool settled = false;
		std::optional<ChatIconQueryIdentity> query_identity;
	};
	std::unordered_map<Callback*, ChatIconQueryIdentity> m_managedFollowupQueryIdentities;
	std::map<ChatIconQueryIdentity, std::weak_ptr<ManagedFollowupOperation>> m_managedFollowupQueryOperations;
	std::unordered_map<std::string, std::pair<std::string, uam::ManagedSubagentControlScope>> m_managedSubagentScopes;
	using ManagedSubagentWorker = std::function<uam::query_handler_async::AsyncCefResult()>;
	using ManagedSubagentCompletion = std::function<void(uam::query_handler_async::AsyncCefResult&)>;
	std::unordered_map<std::string, std::shared_ptr<const char>> m_managedSubagentQueries;
	std::function<bool(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion)> m_managedSubagentDispatcherForTests;
	std::function<bool(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion)> m_nativeMediaRefreshDispatcherForTests;
	std::function<void(CefThreadId)> m_nativeMediaDispatchThreadObserverForTests;
	std::function<std::optional<ChatSession>(const ExecutionHost&, const ChatSession&, std::string*, std::stop_token)> m_remoteNativeHistoryReaderForTests;
	std::function<bool(uam::io::AtomicWriteStage)> m_nativeMediaPublicationStageGateForTests;
	std::function<bool(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion)> m_queuedPromptHistoryDispatcherForTests;
	std::function<bool(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion)> m_savedHistoryDispatcherForTests;
	bool DispatchNativeMediaRefresh(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion, CefThreadId = TID_FILE_BACKGROUND);
	// A remote refresh read holds its thread through a slow SSH call, so each gets its own instead of the serial file lane.
	bool DispatchRemoteRefreshRead(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion);
	struct RemoteRefreshReadThread { std::shared_ptr<std::atomic<bool>> finished; std::jthread thread; };
	std::vector<RemoteRefreshReadThread> m_remoteRefreshReadThreads;
	bool DispatchRemoteInstallStage(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion);
	std::function<bool(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion)> m_attachmentPreviewDispatcherForTests;
	bool DispatchManagedSubagentQuery(CefRefPtr<Callback>, ManagedSubagentWorker, ManagedSubagentCompletion);
	void HandleListManagedSubagents(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSubmitManagedSubagentFollowup(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	std::optional<nlohmann::json> ManagedFollowupHint(const std::string& root_id, const std::string& run_id, const ChatSession* transcript = nullptr) const;
	void HandleCancelManagedSubagent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetManagedAgentTranscript(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResumeAgentRun(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatCommandSafetyTier(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatComputerUseEnabled(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatComputerUseBackend(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetComputerUseControl(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetComputerUseSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetComputerUseSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListComputerUseApplications(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCheckComputerUsePermissions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRequestComputerUsePermission(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOpenComputerUseSystemSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetCompanionSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetCompanionEnabled(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetCompanionKeychainPrompts(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRestartCompanion(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void ApplyCompanionConfiguration(CefRefPtr<CefBrowser> browser, const nlohmann::json& config);
	nlohmann::json CompanionConnectionStatus(const nlohmann::json& config) const;
	nlohmann::json CompanionTransportStatus(const nlohmann::json& config) const;
	bool CompanionAllowsKeychainPrompts() const;
	void HandleGetCompanionToken(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRegenerateCompanionToken(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResolveCompanionConfirmation(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	/// A scheduled launch, like a desktop one, reports only the reason; the HTTP caller is also told which chat waits.
	void LaunchAutomationChat(CefRefPtr<CefBrowser> browser, const std::string& chat_id, std::string response, CefRefPtr<Callback> cb, const std::string& origin_request_id = {}, bool scheduled = false);
	/// Lets the timer service start a trusted schedule run's chat; registered when the window opens, whatever Phone access is.
	void RegisterAutomationScheduleLauncher(CefRefPtr<CefBrowser> browser);
	void HandleAutomationHttpRequest(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
#if UAM_ENABLE_WEBHOOKS
	void HandleAutomationWebhookRequest(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
#endif
	void HandleApproveAutomationChat(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetAutomationTokens(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCreateAutomationToken(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRevokeAutomationToken(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRegenerateAutomationToken(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetAutomationSchedules(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSaveAutomationSchedule(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetAutomationSchedulePaused(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDeleteAutomationSchedule(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetAppPermissions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRequestAppPermission(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOpenAppPermissionSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRepairCompanionLanAddress(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatMemoryEnabled(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleMoveChatWorkspace(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatRemoteRecovery(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatSmallModelMode(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	std::function<bool(uam::io::AtomicWriteStage)> m_memorySettingsStageGateForTests;
	std::function<void()> m_memorySettingsAfterSaveForTests;
	void HandleGetMemorySettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetMemorySettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetProviderMcpConfiguration(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetProviderMcpStatus(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePreviewOpenCodeMcpImport(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetMcpServers(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
#if UAM_ENABLE_RUNTIME_CUSTOM_ACP
	void HandleGetCustomAcpAgents(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetCustomAcpAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRemoveCustomAcpAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAllowCustomAcpAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetChatCustomAcpAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
#endif
#if UAM_ENABLE_VCS_ADAPTERS
	void HandleGetVcsAdapters(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAddVcsAdapter(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleApproveVcsAdapter(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRemoveVcsAdapter(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleTurnOnVcsAdapter(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRunVcsAdapterAction(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	/// <summary>The commit panel's reads for a registered adapter, chosen by `adapterId` in a VCS request (see vcs_handlers.cpp).</summary>
	void HandleAdapterVcsStatus(const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAdapterVcsDiff(const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAdapterVcsHistory(const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAdapterVcsRevisionDiff(const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAdapterVcsOpenIn(const nlohmann::json& payload, CefRefPtr<Callback> cb);
#endif
	void HandleReadCentralInstructionFile(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSaveCentralInstructionFile(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetCentralProviderConfiguration(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetUamAgentPreferences(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetStorageSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDataFolderSettings(std::string_view action, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRestartToApplyDataFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetVcsSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetProviderAvailability(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetSidebarSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetSidebarChatOrder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetComposerSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetPermissionCommandRules(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleTestPermissionCommandRules(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetNativeImportFilters(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDismissGettingStarted(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetUpdateSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetProviderChatDefaults(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetEditorSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListRepositoryMatches(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRequestHostLoad(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetExecutionRoutingSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleReleaseExecutionRoutingReservation(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleExportLocalChats(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleImportLocalChats(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetLegacyChatImports(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResolveLegacyChatImport(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetShellActions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetComputePools(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetHostAdmission(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRunHeldWorkAnyway(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleApplyShellActions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetLeftoverShellActions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResolveLeftoverShellAction(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDismissShellActionNotification(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleManagePullRequestWatch(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRefreshCliProviderVersion(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRefreshAllCliProviderVersions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleApplyCliProviderVersions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleApplyCliProviderVersion(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePreviewRemoteHost(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleInstallRemoteHost(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCheckRemoteHostInstruction(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSaveRemoteHostOptions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRemoveRemoteHost(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListRemoteDirectories(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleBrowseMarkdownStoreDirectory(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetMarkdownStoreDirectory(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListMarkdownStoreEntries(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCreateMarkdownStoreEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleUpdateMarkdownStoreEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetMarkdownStoreFavorite(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleBrowseMarkdownStoreImport(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePreviewMarkdownStoreImports(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleImportMarkdownStoreEntries(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRevealMarkdownStoreEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleEditMarkdownStoreEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDeleteSession(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDeleteSessions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);

	void HandleCreateFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRenameFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDeleteFolders(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRetryPendingDeletion(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void StartWorkspaceDeletion(CefRefPtr<CefBrowser> browser, const std::vector<std::string>& folder_ids, CefRefPtr<Callback> cb);
	void StartChatDeletion(CefRefPtr<CefBrowser> browser, const std::vector<std::string>& chat_ids, bool single_chat, CefRefPtr<Callback> cb);
	/// False, with the reply already refused, when another deletion or an unfinished read is in the way. No callback means no visible progress.
	bool StartPreparedDeletion(CefRefPtr<CefBrowser> browser, std::shared_ptr<uam::WorkspaceDeletionTask> task, bool single_chat, CefRefPtr<Callback> cb);
	struct DeletionRun;
	void RunDeletionStep(const std::shared_ptr<DeletionRun>& run, std::function<uam::query_handler_async::AsyncCefResult()> work);
	void AdvanceDeletion(const std::shared_ptr<DeletionRun>& run, const uam::query_handler_async::AsyncCefResult& worked);
	void EndDeletion(const std::shared_ptr<DeletionRun>& run, int status = 500, const std::string& error = {});
	void HandleDeleteFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleToggleFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleReorderFolders(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRescanFolderChats(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePreviewUnsortedWorkspaceFolders(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRebuildUnsortedWorkspaceFolders(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetCustomIcon(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCreateResourceCollection(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRenameResourceCollection(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDeleteResourceCollection(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleMoveResourceCollection(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleToggleResourceCollection(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleReorderResourceCollections(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAddResourceReference(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRemoveResourceReference(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleReorderResourceReferences(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleBrowseFolderDirectory(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSearchChatMessages(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListMemoryEntries(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleReadMemoryEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCreateMemoryEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDeleteMemoryEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOpenMemoryRoot(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRevealMemoryEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOpenWorkspaceDirectory(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOpenWorkspaceEditor(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOpenWorkspaceTerminal(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetChatWorktreeStatus(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListChatBranches(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSwitchChatBranch(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void ContinueSwitchChatBranch(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb, std::shared_ptr<std::stop_source> stop = {});
	/// Ends the chat's operation, reopens its folder to other chats and joins the switch's own thread.
	void EndBranchSwitch(const std::string& chat_id);
	/// Creates a branch chosen before the first message, then runs resume; false when none is pending.
	bool ApplyPendingChatBranch(CefRefPtr<CefBrowser> browser, ChatSession& chat, CefRefPtr<Callback> cb, std::function<void()> resume);
	void HandleCreateChatWorktree(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDiscardChatWorktreeChanges(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleAnswerWorktreeCleanup(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRestoreChatWorktree(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePortChatWorktreeChanges(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePreviewChatTurnRollback(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRollbackChatTurn(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetWorkspaceVcsContext(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetVcsCommitStatus(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCaptureChatReferenceContext(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetWorkspaceFilePreview(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetVcsFileDiff(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetVcsHistory(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetVcsRevisionDiff(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleUpdateVcsWorkspace(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	/// SVN through Git (#521): the chat's mirror state, the person's Pull and the person's Publish of a shown list.
	void HandleGetSvnMirrorState(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePullSvnMirror(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePublishSvnMirror(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetVcsOrigin(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetVcsOpenIn(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCancelVcsRequest(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCommitVcsChanges(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResolveVcsConflict(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleMergeVcsBranch(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGenerateVcsCommitMessage(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListMemoryScanCandidates(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleScanCurrentChats(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRuntimeActivity(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCompanionCli(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleStartCli(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleStopCli(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSteerCliTerminal(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResizeCli(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleWriteCliInput(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetVoiceInputSettings(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCaptureChatRepositoryBaseline(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListSpeechVoices(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleStartSpeechOutput(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleStopSpeechOutput(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleGetSpeechOutputState(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleStartDictation(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleStopDictation(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleStageChatAttachments(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandlePickChatAttachmentFiles(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleTakeDroppedAttachmentPaths(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCancelChatAttachmentStaging(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDiscardStagedChatAttachment(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleCompactAcpSession(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSendAcpPrompt(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResumeQueuedAcpPrompts(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleManageQueuedAcpPrompt(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDiscoverProviderModels(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetAcpConfigOption(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetNativeModelOption(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRefreshNativeModelOptions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleNativeModelOptions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb, bool refresh);
	void HandleCancelAcpTurn(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResolveAcpPermission(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResolveAcpUserInput(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSubmitSecretRequest(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleForgetSavedSecret(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleStopAcpSession(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleTreatRemoteStopAsStopped(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleWriteClipboardText(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleOpenHtmlView(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSaveHtmlView(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetTheme(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleListThemes(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSaveTheme(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleDeleteTheme(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetGoal(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleUpdateGoalStatus(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleUpdateGoalObjective(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleSetActiveGoal(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleResumeGoal(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
	void HandleRemoveGoal(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb);
};
