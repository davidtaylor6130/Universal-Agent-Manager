#include "cef/uam_query_handler.h"
#include "cef/uam_query_handler_internal.h"
#include "cef/uam_query_handler_async.h"

#include "app/chat_domain_service.h"
#include "app/chat_reference_context.h"
#include "app/git_worktree_service.h"
#include "app/managed_subagent_control_service.h"
#include "app/svn_git_mirror_service.h"
#include "app/runtime_orchestration_services.h"
#include "app/vcs_commit_service.h"
#include "app/vcs_provider.h"
#include "app/workspace_vcs_context_service.h"
#include "app/worktree_launch_preparation_service.h"
#include "app/worktree_retention_service.h"
#include "cef/cef_push.h"
#include "common/chat/chat_repository.h"
#include "common/config/execution_host_config.h"
#include "common/utils/string_utils.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/paths/workspace_file_reader.h"
#include "remote/runner_client.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/runtime/terminal/terminal_identity.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/time_utils.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// VCS and worktree handlers
// ---------------------------------------------------------------------------

using namespace uam::query_handler_internal;
using namespace uam::query_handler_async;

namespace
{
	// Read-only status spawns Git/SVN subprocesses. CEF runs both foreground file lanes on one shared thread, so this lower-priority
	// sequence lets queued chat history pages (user-blocking) run first; it cannot preempt a status read that has already started.
	constexpr CefThreadId kVcsStatusThread = TID_FILE_USER_VISIBLE;

	class PendingWorktreeCreationTask final : public CefTask
	{
	  public:
		PendingWorktreeCreationTask(std::weak_ptr<void> lifetime, std::function<bool(bool)> resume)
		    : m_lifetime(std::move(lifetime)), m_resume(std::move(resume)), m_deadline(std::chrono::steady_clock::now() + std::chrono::minutes(3)) {}
		void Execute() override
		{
			if (m_lifetime.expired() || !m_resume) return;
			CEF_REQUIRE_UI_THREAD();
			try
			{
				if (m_resume(std::chrono::steady_clock::now() >= m_deadline)) m_resume = {};
				else if (!CefPostDelayedTask(TID_UI, this, 50)) { (void)m_resume(true); m_resume = {}; }
			}
			catch (...)
			{
				(void)m_resume(true);
				m_resume = {};
			}
		}
	  private:
		std::weak_ptr<void> m_lifetime;
		std::function<bool(bool)> m_resume;
		std::chrono::steady_clock::time_point m_deadline;
		IMPLEMENT_REFCOUNTING(PendingWorktreeCreationTask);
	};

	uam::AppState BuildReadOnlyAppSnapshot(std::filesystem::path data_root, AppSettings settings, std::vector<ChatFolder> folders, std::vector<ProviderProfile> provider_profiles, std::unordered_map<std::string, uam::CliProviderVersionState> provider_versions)
	{
		uam::AppState snapshot;
		snapshot.data_root = std::move(data_root);
		snapshot.settings = std::move(settings);
		snapshot.folders = std::move(folders);
		snapshot.provider_profiles = std::move(provider_profiles);
		snapshot.runtime_cli_versions_by_provider_id = std::move(provider_versions);
		return snapshot;
	}

	struct ReadOnlyAppSnapshotInputs
	{
		std::filesystem::path data_root;
		AppSettings settings;
		std::vector<ChatFolder> folders;
		std::vector<ProviderProfile> provider_profiles;
		std::unordered_map<std::string, uam::CliProviderVersionState> provider_versions;
	};

	ReadOnlyAppSnapshotInputs CaptureReadOnlyAppSnapshotInputs(const uam::AppState& app)
	{
		return {app.data_root, app.settings, app.folders, app.provider_profiles, app.runtime_cli_versions_by_provider_id};
	}

	uam::AppState BuildReadOnlyAppSnapshot(ReadOnlyAppSnapshotInputs inputs)
	{
		return BuildReadOnlyAppSnapshot(std::move(inputs.data_root), std::move(inputs.settings), std::move(inputs.folders), std::move(inputs.provider_profiles), std::move(inputs.provider_versions));
	}

	nlohmann::json SerializeGitWorktreeStatus(const uam::GitWorktreeStatus& status)
	{
		nlohmann::json json;
		json["isGitRepository"] = status.is_git_repository;
		json["isSvnWorkspace"] = status.is_svn_workspace;
		json["managedRepository"] = status.managed_repository;
		json["isolated"] = status.isolated;
		json["sourceDirty"] = status.source_dirty;
		json["worktreeDirty"] = status.worktree_dirty;
		json["worktreeMissing"] = status.worktree_missing;
		json["sourceDirectory"] = status.source_directory;
		json["worktreeDirectory"] = status.worktree_directory;
		json["branchName"] = status.branch_name;
		json["baseRef"] = status.base_ref;
		json["warning"] = status.warning;
		json["error"] = status.error;
		return json;
	}

	nlohmann::json SerializeGitWorktreeResult(const uam::GitWorktreeOperationResult& result)
	{
		nlohmann::json json;
		json["status"] = SerializeGitWorktreeStatus(result.status);
		json["message"] = result.message;
		json["patchPath"] = result.patch_path.empty() ? "" : uam::paths::Utf8PathString(result.patch_path);
		if (!result.port_state.empty())
		{
			json["portState"] = result.port_state;
			json["operationReceipt"] = uam::paths::Utf8PathString(result.operation_receipt);
		}
		return json;
	}

	nlohmann::json SerializeTurnCheckpointResult(const uam::GitTurnCheckpointResult& result)
	{
		return {{"message", result.message}, {"diff", result.diff}, {"checkpointSha", result.checkpoint_sha}, {"parentSha", result.parent_sha},
		    {"commits", result.commits}, {"commitCount", result.commit_count}, {"undoCommitsBlocked", result.undo_commits_blocked}, {"diffKeepingCommits", result.diff_keeping_commits},
		    {"reachesTurnStart", result.reaches_turn_start}};
	}

	std::string FilePreviewWorkspace(const uam::AppState& app, const ChatSession& chat)
	{
		if (chat.imported_read_only) return {};
		if (!uam::paths::IsControllerLocalWorkspace(chat) && uam::paths::HasGitWorktreeDirectory(chat))
			return chat.workspace_worktree_directory;
		return uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, chat));
	}

	using WorktreeOperation = uam::GitWorktreeOperationResult (uam::VcsProvider::*)(uam::AppState&, ChatSession&) const;

	struct WorktreeAsyncState
	{
		uam::GitWorktreeOperationResult result;
		std::string isolation_kind;
		std::string source_directory;
		std::string base_ref;
		std::string branch_name;
		std::string worktree_directory;
		std::string updated_at;
	};

	void CaptureWorktreeFields(WorktreeAsyncState& target, const ChatSession& source)
	{
		target.isolation_kind = source.workspace_isolation_kind;
		target.source_directory = source.workspace_source_directory;
		target.base_ref = source.workspace_base_ref;
		target.branch_name = source.workspace_branch_name;
		target.worktree_directory = source.workspace_worktree_directory;
		target.updated_at = source.updated_at;
	}

	void ApplyWorktreeFields(ChatSession& target, const WorktreeAsyncState& source)
	{
		target.workspace_isolation_kind = source.isolation_kind;
		target.workspace_source_directory = source.source_directory;
		target.workspace_base_ref = source.base_ref;
		target.workspace_branch_name = source.branch_name;
		target.workspace_worktree_directory = source.worktree_directory;
		target.updated_at = source.updated_at;
	}

	/// `carry_out` replaces what `operation` does with the same admission, fences and publication; `finished` runs last on the app thread.
	void RunWorktreeOperationAsync(std::weak_ptr<void> lifetime, uam::AppState& app,
	                               CefRefPtr<CefBrowser> browser,
	                               CefRefPtr<CefMessageRouterBrowserSide::Callback> callback,
	                               const std::string& chat_id,
	                               WorktreeOperation operation,
	                               std::string failure_fallback,
	                               std::function<uam::GitWorktreeOperationResult(uam::AppState&, ChatSession&)> carry_out = {},
	                               std::function<void(bool)> finished_operation = {})
	{
		std::shared_ptr<const uam::ManagedWorktreeFamily> family;
		std::vector<std::string> fenced_ids{chat_id};
		if (operation == &uam::VcsProvider::DiscardIsolatedChanges || operation == &uam::VcsProvider::PortIsolatedChanges)
		{
			std::string error;
			// Finished v2 children lose follow-up durably before capture; nothing is removed until the worker runs.
			const bool retired = uam::ManagedSubagentControlService::RetireWorktreeFamilyFollowups(app, chat_id, &error);
			uam::PushStateUpdateIfChanged(browser, app);
			if (!retired) { callback->Failure(409, error); return; }
			family = uam::ManagedSubagentControlService::CaptureWorktreeFamily(app, chat_id, &error);
			if (!family) { callback->Failure(409, error); return; }
			fenced_ids = family->ChatIds();
		}
		std::shared_ptr<uam::AppState::GitPortRequest> family_request;
		if (family)
		{
			const ChatSession* chat = ChatDomainService().FindChatById(app, chat_id);
			family_request = std::make_shared<uam::AppState::GitPortRequest>();
			family_request->lease = app.worktree_retention_gate.TryAcquireMutation();
			if (!family_request->lease) { callback->Failure(409, "Workspace cleanup is finishing; try again shortly."); return; }
			family_request->family_fenced_ids = fenced_ids;
			family_request->handler_lifetime = lifetime; family_request->lifetime_bound = true;
			family_request->root = app.data_root; family_request->incarnation = chat->metadata_incarnation;
			family_request->workspace = chat->workspace_directory; family_request->source = chat->workspace_source_directory;
			family_request->worktree = chat->workspace_worktree_directory; family_request->branch = chat->workspace_branch_name;
			family_request->base = chat->workspace_base_ref;
			app.git_port_requests[chat_id] = family_request;
			uam::ManagedSubagentControlService::BindWorktreeFamilyOperation(*family, family_request);
		}
		auto state = std::make_shared<WorktreeAsyncState>();
		ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(app);
		uam::AppState* live_app = &app;
		app.worktree_operation_chat_ids.insert(fenced_ids.begin(), fenced_ids.end());

		// A query that could not be queued never runs its completion, so its gate entry is released here.
		const bool queued = RunAsyncCefQuery(std::move(lifetime),
		    callback,
		    [snapshot_inputs = std::move(snapshot_inputs), state, family, family_request, chat_id, operation, failure_fallback = std::move(failure_fallback), carry_out = std::move(carry_out)]() mutable
		    {
			    struct FinishFamilyWorker
			    {
				    std::shared_ptr<uam::AppState::GitPortRequest> request;
				    ~FinishFamilyWorker() { if (request) request->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Finished); }
			    } finished{family_request};
			    if (family_request)
			    {
				    auto queued = uam::AppState::GitPortRequest::WorkerState::Queued;
				    if (!family_request->worker_state.compare_exchange_strong(queued, uam::AppState::GitPortRequest::WorkerState::Running) || family_request->cancellation->stop_requested())
				        return AsyncFailure(409, "Workspace cleanup was cancelled before admission.");
			    }
			    uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
			    const auto candidate_revision = ChatRepository::ChatStorageRevision(snapshot.data_root, chat_id);
			    const auto summary_revision = ChatRepository::ChatSummaryStorageRevision(snapshot.data_root, chat_id);
			    std::string revision_error;
			    if (family && (!candidate_revision || !summary_revision || !uam::ManagedSubagentControlService::BindWorktreeFamilyParentRevision(*family, *candidate_revision, *summary_revision, &revision_error)))
				    return AsyncFailure(409, revision_error.empty() ? "Parent storage could not be witnessed before cleanup." : revision_error);
			    std::string load_warning;
			    std::optional<ChatSession> chat = family
			        ? ChatRepository::LoadLocalChatPrimaryReadOnly(snapshot.data_root, chat_id, true)
			        : ChatRepository::LoadLocalChat(snapshot.data_root, chat_id, true, &load_warning);
			    if (!chat)
			    {
				    return AsyncFailure(
				        500,
				        FailureDetailOrFallback(
				            load_warning, "Failed to load chat before its worktree operation."));
			    }
			    if (family && (candidate_revision != ChatRepository::ChatStorageRevision(snapshot.data_root, chat_id) || summary_revision != ChatRepository::ChatSummaryStorageRevision(snapshot.data_root, chat_id)))
				    return AsyncFailure(409, "The parent chat changed during cleanup, so its worktree was kept.");
			    snapshot.chats.push_back(std::move(*chat));
			    snapshot.worktree_cleanup_family = family;
			    const uam::VcsProvider& provider = uam::IsolationProviderFor(snapshot, snapshot.chats.front());
			    state->result = carry_out ? carry_out(snapshot, snapshot.chats.front()) : (provider.*operation)(snapshot, snapshot.chats.front());
			    CaptureWorktreeFields(*state, snapshot.chats.front());
			    if (!state->result.ok)
			    {
				    std::string message = FailureDetailOrFallback(state->result.message, failure_fallback);
				    if (!state->result.patch_path.empty())
				    {
					    message += "\nPatch saved at: " + uam::paths::Utf8PathString(state->result.patch_path);
				    }
				    return AsyncFailure(400, std::move(message));
			    }
			    return AsyncDisplaySuccess(SerializeGitWorktreeResult(state->result));
		    },
		    [live_app, browser, state, chat_id, fenced_ids, family_request, finished_operation = std::move(finished_operation)](AsyncCefResult& result)
		    {
			    struct Finished
			    {
				    const std::function<void(bool)>& run;
				    const AsyncCefResult& result;
				    ~Finished() { if (run) run(result.ok); }
			    } finished{finished_operation, result};
			    bool owns_completion = true;
			    if (family_request)
			    {
				    owns_completion = uam::SettleGitWorktreeCleanupRequest(*live_app, chat_id, family_request);
				    // A committed publication is reconciled independently of whether its query
				    // can still receive success. Never apply the worker snapshot a second time.
				    if (owns_completion && family_request->cleanup_commit) uam::PushStateUpdateIfChanged(browser, *live_app);
				    if (!owns_completion || family_request->cancellation->stop_requested() || (family_request->lifetime_bound && family_request->handler_lifetime.expired()))
				        result = AsyncFailure(409, "Workspace cleanup was interrupted; check the workspace before trying again.");
				    return;
			    }
			    if (owns_completion) for (const auto& id : fenced_ids) live_app->worktree_operation_chat_ids.erase(id);
			    if (!result.ok)
			    {
				    return;
			    }

			    ChatSession* live_chat = ChatDomainService().FindChatById(*live_app, chat_id);
			    if (live_chat == nullptr)
			    {
				    result = AsyncFailure(404, "Chat was removed while its worktree operation was running.");
				    return;
			    }

			    ApplyWorktreeFields(*live_chat, *state);
			    uam::PushStateUpdateIfChanged(browser, *live_app);
		    });
		if (!queued)
		{
			if (family_request) app.git_port_requests.erase(chat_id);
			for (const auto& id : fenced_ids) app.worktree_operation_chat_ids.erase(id);
		}
	}

	nlohmann::json SerializeVcsConflict(const uam::VcsConflictStatus& conflict)
	{
		return {{"directory", conflict.directory}, {"gitPath", conflict.git_path}, {"svnPath", conflict.svn_path}, {"follow", conflict.follow}};
	}

	nlohmann::json SerializeVcsCommitStatus(const uam::VcsCommitStatus& status)
	{
		nlohmann::json types = nlohmann::json::array();
		for (const uam::VcsType type : status.vcs_types)
		{
			types.push_back(uam::VcsTypeToString(type));
		}

		nlohmann::json files = nlohmann::json::array();
		for (const uam::VcsChangedFile& file : status.changed_files)
		{
			files.push_back({
			    {"path", file.path},
			    {"status", file.status},
			    {"staged", file.staged},
			    {"additions", file.additions},
			    {"deletions", file.deletions},
			    {"binary", file.binary},
			    {"contentFingerprint", file.content_fingerprint},
			    {"external", file.external},
			    {"blocksIncoming", file.blocks_incoming},
			});
			if (!file.commit_with.empty()) files.back()["commitWith"] = file.commit_with;
			if (!file.commit_blocked.empty()) files.back()["commitBlocked"] = file.commit_blocked;
			if (file.folder) files.back()["folder"] = true;
			if (file.whole_folder) files.back()["wholeFolder"] = true;
		}

		nlohmann::json json;
		json["available"] = status.available;
		json["vcsTypes"] = std::move(types);
		json["activeVcsType"] = uam::VcsTypeToString(status.active_vcs_type);
		json["workspaceDirectory"] = status.workspace_directory;
		json["branchOrRevision"] = status.branch_or_revision;
		if (!status.svn_location.empty()) json["svnLocation"] = status.svn_location;
		json["changedFiles"] = std::move(files);
		json["lineStatsReady"] = status.line_stats_ready;
		json["warning"] = status.warning;
		json["error"] = status.error;
		json["baselineUnavailable"] = status.baseline_unavailable;
		json["mergeInProgress"] = status.merge_in_progress;
		json["detachedHead"] = status.detached_head;
		// What the active system offers beyond status, diff and commit, so the panel shows only actions that can run.
		nlohmann::json capabilities = nlohmann::json::array();
		if (status.available)
			for (const uam::vcs::VcsCapability capability : uam::VcsProviderFor(status.active_vcs_type).Declaration().capabilities)
				capabilities.push_back(uam::vcs::VcsCapabilityId(capability));
		json["capabilities"] = std::move(capabilities);
		if (!status.snapshot_source_kind.empty())
			json["localSnapshot"] = {{"sourceKind", status.snapshot_source_kind}, {"sourceDirectory", status.snapshot_source_directory}, {"sourceCapabilities", status.snapshot_source_capabilities}};
		if (status.conflict) json["conflict"] = SerializeVcsConflict(*status.conflict);
		return json;
	}

	nlohmann::json SerializeVcsHistoryPage(const uam::VcsHistoryPage& page)
	{
		nlohmann::json entries = nlohmann::json::array();
		for (const uam::VcsHistoryEntry& entry : page.entries)
		{
			nlohmann::json paths = nlohmann::json::array();
			for (const uam::VcsHistoryPath& path : entry.paths)
				paths.push_back({{"action", path.action}, {"path", path.path}, {"kind", path.kind}, {"copyFromPath", path.copy_from_path}, {"copyFromRevision", path.copy_from_revision}});
			entries.push_back({{"revision", entry.revision}, {"author", entry.author}, {"date", entry.date}, {"message", entry.message}, {"paths", std::move(paths)}, {"pathsOmitted", entry.paths_omitted}});
		}
		return {{"entries", std::move(entries)}, {"next", page.next}, {"workingRevision", page.working_revision}, {"location", page.location},
		        {"repositoryRoot", page.repository_root}, {"repositoryUuid", page.repository_uuid}};
	}

	nlohmann::json SerializeVcsOriginReply(const uam::VcsOriginReply& reply)
	{
		return {{"branchPath", reply.branch_path}, {"originPath", reply.origin_path}, {"copyRevision", reply.copy_revision}, {"originRevision", reply.origin_revision},
		        {"behindRevisions", reply.behind_revisions}, {"mergesRecorded", reply.merges_recorded}, {"behindFromLog", reply.behind_from_log},
		        {"page", SerializeVcsHistoryPage(reply.page)}};
	}

	constexpr std::size_t kMaxVcsRequestsInFlight = 16;
	constexpr std::size_t kMaxVcsRequestIdBytes = 160;

	/// Runs `settled` just before the one answer, which every bridge path gives on the UI thread.
	class SettledCallback final : public CefMessageRouterBrowserSide::Callback
	{
	  public:
		SettledCallback(CefRefPtr<Callback> callback, std::function<void()> settled) : m_callback(std::move(callback)), m_settled(std::move(settled)) {}
		void Success(const CefString& response) override { Settle(); m_callback->Success(response); }
		void Success(const void* data, size_t size) override { Settle(); m_callback->Success(data, size); }
		void Failure(int code, const CefString& message) override { Settle(); m_callback->Failure(code, message); }

	  private:
		void Settle() { if (const std::function<void()> settled = std::exchange(m_settled, nullptr)) settled(); }
		CefRefPtr<Callback> m_callback;
		std::function<void()> m_settled;
		IMPLEMENT_REFCOUNTING(SettledCallback);
	};

	/// Local paths compare the way the controller's file system does; a remote host's paths are compared ignoring case only
	/// on Windows hosts, whose separators also differ from a POSIX controller's.
	bool WorkspacesOverlap(const uam::AppState& app, const ChatSession& chat, const std::filesystem::path& left, const std::filesystem::path& right)
	{
		return uam::VcsWorkspacesOverlap(app, chat, left, right);
	}

	nlohmann::json SerializeVcsCommitResult(const uam::VcsCommitResult& result)
	{
		return {
		    {"ok", result.ok},
		    {"status", SerializeVcsCommitStatus(result.status)},
		    {"message", result.message},
		    {"error", result.error},
		};
	}

	bool ChatRuntimeBusy(const uam::AppState& app, const std::string& chat_id)
	{
		return uam::VcsChatRuntimeBusy(app, chat_id);
	}
	/// The working copy an SVN update or conflict resolve rewrites: for a local snapshot chat, the SVN working copy it was
	/// copied from rather than its hidden Git copy; otherwise the chat's workspace.
	std::filesystem::path VcsWriteTarget(const uam::AppState& app, const ChatSession& chat, const uam::VcsType type)
	{
		const std::filesystem::path snapshot_source = type == uam::VcsType::Svn ? uam::paths::LocalIsolationSourcePath(chat) : std::filesystem::path{};
		return snapshot_source.empty() ? uam::paths::ResolveWorkspaceRootPath(app, chat) : snapshot_source;
	}

	/// The chat and every other chat whose workspace is or overlaps `workspace`, the working copy an operation rewrites
	/// files in; a refusal when one of them is working or already inside another operation. A chat isolated in a snapshot
	/// of it keeps working in its own copy; it may not port changes back mid-update (SnapshotSourceUpdateRefusal), and
	/// the operation is refused while one of them is porting or discarding.
	std::string FenceWorkingCopySharers(const uam::AppState& app, const ChatSession& chat, const std::filesystem::path& workspace, std::string_view action, std::vector<std::string>& fenced)
	{
		return uam::VcsFenceWorkingCopySharers(app, chat, workspace, action, fenced);
	}
} // namespace

#if UAM_ENABLE_VCS_ADAPTERS
namespace
{
	/// A request naming an adapter is answered by the adapter's read-only handlers. Writing requests never reach an
	/// adapter in version 1, so one that names an adapter is refused rather than run against Git or SVN.
	bool IsAdapterRequest(const nlohmann::json& payload)
	{
		return payload.is_object() && payload.contains("adapterId");
	}

	bool RefuseAdapterWrite(const nlohmann::json& payload, CefRefPtr<CefMessageRouterBrowserSide::Callback> cb)
	{
		if (!IsAdapterRequest(payload)) return false;
		cb->Failure(400, "This version-control system is read-only in UAM.");
		return true;
	}
} // namespace
#endif

void UamQueryHandler::HandleGetChatWorktreeStatus(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr)
	{
		return;
	}

	const std::string chat_id = chat->id;
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime,
	    cb,
	    [snapshot_inputs = std::move(snapshot_inputs), chat_id]() mutable
	    {
		    uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		    std::string load_warning;
		    std::optional<ChatSession> chat = ChatRepository::LoadLocalChat(
		        snapshot.data_root, chat_id, false, &load_warning);
		    if (!chat)
		    {
			    return AsyncFailure(
			        500,
			        FailureDetailOrFallback(
			            load_warning, "Failed to load chat worktree status."));
		    }
		    return AsyncDisplaySuccess(SerializeGitWorktreeStatus(
		        uam::IsolationProviderFor(snapshot, *chat).IsolationStatus(snapshot, *chat)));
	    }, std::function<void(AsyncCefResult&)>{}, kVcsStatusThread);
}

void UamQueryHandler::HandleCreateChatWorktree(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr)
	{
		return;
	}
	if (chat->imported_read_only || !chat->agent_run_id.empty() || !chat->goal_owner_chat_id.empty() || !chat->temporary_parent_chat_id.empty())
	{
		cb->Failure(409, "Workspace isolation can only be changed on an editable primary chat.");
		return;
	}
	if (m_app.pending_chat_save_at_by_chat_id.contains(chat->id))
	{
		cb->Failure(409, "Wait for chat history to finish saving before changing workspace isolation.");
		return;
	}
	if (ChatRuntimeBusy(m_app, chat->id))
	{
		cb->Failure(409, "Stop the chat runtime before changing workspace isolation.");
		return;
	}


	if (!uam::paths::IsControllerLocalWorkspace(*chat))
	{
		uam::AppState* app = &m_app;
		const std::filesystem::path root = m_app.data_root;
		const std::string id = chat->id, created = chat->created_at, provider = chat->provider_id,
		    native = chat->native_session_id, host = chat->execution_host_id;
		const auto incarnation = chat->metadata_incarnation;
		auto resume = [app, browser, cb, root, id, created, provider, native, host, incarnation,
		               expected = std::shared_ptr<uam::WorktreeLaunchPreparationTask>{}](bool expired) mutable
		{
			ChatSession* current = ChatDomainService().FindChatById(*app, id);
			const auto pending = app->worktree_launch_preparations.find(id);
			if (expired || app->data_root != root || !current || current->created_at != created ||
			    current->metadata_incarnation != incarnation || current->provider_id != provider ||
			    current->native_session_id != native || current->execution_host_id != host ||
			    (expected && (pending == app->worktree_launch_preparations.end() || pending->second != expected)))
			{
				if (expected) uam::CancelWorktreeLaunchPreparation(*app, id, expected->cancellation);
				cb->Failure(409, expired ? "Workspace preparation did not finish, but its files were kept; try again to check them."
				    : "The chat changed while preparing its workspace; try again.");
				return true;
			}
			const uam::WorktreeLaunchPreparationResult result = uam::PrepareWorktreeForLaunch(*app, *current, true);
			if (result.state == uam::WorktreeLaunchPreparationState::Pending)
			{
				if (!expected)
					if (const auto found = app->worktree_launch_preparations.find(id); found != app->worktree_launch_preparations.end()) expected = found->second;
				return false;
			}
			if (result.state == uam::WorktreeLaunchPreparationState::Failed)
			{
				cb->Failure(409, FailureDetailOrFallback(result.error, "Failed to prepare the remote worktree."));
				return true;
			}
			uam::GitWorktreeOperationResult operation;
			if (expected && expected->prepared) operation = expected->prepared->operation;
			operation.ok = true;
			operation.status.is_git_repository = true;
			operation.status.isolated = uam::paths::HasGitWorktreeDirectory(*current);
			operation.status.source_directory = current->workspace_source_directory;
			operation.status.worktree_directory = current->workspace_worktree_directory;
			operation.status.branch_name = current->workspace_branch_name;
			operation.status.base_ref = current->workspace_base_ref;
			uam::PushStateUpdateIfChanged(browser, *app);
			cb->Success(AsyncDisplaySuccess(SerializeGitWorktreeResult(operation)).body);
			return true;
		};
		if (!resume(false))
		{
			CefRefPtr<PendingWorktreeCreationTask> task = new PendingWorktreeCreationTask(m_asyncLifetime, std::move(resume));
			if (!CefPostDelayedTask(TID_UI, task, 50))
			{
				uam::CancelWorktreeLaunchPreparation(m_app, id);
				cb->Failure(503, "The workspace task queue is unavailable; try again.");
			}
		}
		return;
	}

	RunWorktreeOperationAsync(m_asyncLifetime, m_app,
	                          browser,
	                          cb,
	                          chat->id,
	                          &uam::VcsProvider::CreateIsolation,
	                          "Failed to create isolated Git worktree.");
}

void UamQueryHandler::HandleDiscardChatWorktreeChanges(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr)
	{
		return;
	}
	if (m_app.pending_chat_save_at_by_chat_id.contains(chat->id))
	{
		cb->Failure(409, "Wait for chat history to finish saving before changing workspace isolation.");
		return;
	}
	if (ChatRuntimeBusy(m_app, chat->id))
	{
		cb->Failure(409, "Stop the chat runtime before discarding worktree changes.");
		return;
	}

	RunWorktreeOperationAsync(m_asyncLifetime, m_app,
	                          browser,
	                          cb,
	                          chat->id,
	                          &uam::VcsProvider::DiscardIsolatedChanges,
	                          "Failed to discard worktree changes.");
}

namespace
{
	/// Runs one answer about an unused worktree, or a restore, with every chat of that folder fenced until it is done.
	void RunWorktreeCleanupTask(std::weak_ptr<void> lifetime, uam::AppState& app, CefRefPtr<CefTaskRunner> runner, CefRefPtr<CefBrowser> browser,
	    CefRefPtr<CefMessageRouterBrowserSide::Callback> cb, std::shared_ptr<uam::WorktreeRetentionService::AnswerTask> task)
	{
		app.worktree_operation_chat_ids.insert(task->chat_ids.begin(), task->chat_ids.end());
		uam::AppState* live_app = &app;
		const bool queued = RunAsyncCefQuery(runner, std::move(lifetime), cb,
		    [task]
		    {
			    std::string error;
			    if (!uam::WorktreeRetentionService::Run(*task, error)) return AsyncFailure(409, error);
			    if (!task->tombstone.empty()) (void)uam::FinishWorktreeTombstone(task->tombstone);
			    return AsyncSuccess(nlohmann::json::object());
		    },
		    [live_app, browser, task](AsyncCefResult& result)
		    {
			    for (const std::string& id : task->chat_ids) live_app->worktree_operation_chat_ids.erase(id);
			    uam::WorktreeRetentionService::Finish(*live_app, *task, result.ok);
			    uam::PushStateUpdateIfChanged(browser, *live_app);
		    });
		if (!queued) for (const std::string& id : task->chat_ids) app.worktree_operation_chat_ids.erase(id);
	}
}

void UamQueryHandler::HandleAnswerWorktreeCleanup(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const std::string answer = payload.value("answer", "");
	const std::string id = payload.value("id", "");
	const std::optional<uam::WorktreeCleanupAnswer> choice = answer == "told" ? std::optional(uam::WorktreeCleanupAnswer::Told) : answer == "keep" ? std::optional(uam::WorktreeCleanupAnswer::Keep)
	    : answer == "remove" ? std::optional(uam::WorktreeCleanupAnswer::Remove) : answer == "saveChanges" ? std::optional(uam::WorktreeCleanupAnswer::SaveChanges) : std::nullopt;
	if (!choice || (id.empty() && *choice != uam::WorktreeCleanupAnswer::Told)) { cb->Failure(400, "An answer about a worktree needs its id and told, keep, remove or saveChanges."); return; }
	std::string error;
	const std::shared_ptr<uam::WorktreeRetentionService::AnswerTask> task = uam::WorktreeRetentionService::Begin(m_app, *choice, id, payload.value("state", ""), error);
	if (!task) { cb->Failure(409, error); return; }
	if (task->discard_chat_id.empty())
	{
		RunWorktreeCleanupTask(m_asyncLifetime, m_app, SlowQueryRunner("worktree-cleanup"), browser, cb, task);
		return;
	}
	uam::AppState* live_app = &m_app;
	RunWorktreeOperationAsync(m_asyncLifetime, m_app, browser, cb, task->discard_chat_id, &uam::VcsProvider::DiscardIsolatedChanges, "Failed to remove the worktree.",
	    [task](uam::AppState& snapshot, ChatSession& chat)
	    {
		    uam::GitWorktreeOperationResult result;
		    result.message = "This worktree changed since you were asked, or could not be checked. It was kept.";
		    // Its commits stay on the branch, as with every other worktree cleanup removes.
		    return uam::WorktreeRetentionService::StillAsShown(*task) ? uam::GitWorktreeService().DiscardChatChanges(snapshot, chat, task->questions.front().state) : result;
	    },
	    [live_app, browser, task](const bool done)
	    {
		    uam::WorktreeRetentionService::Finish(*live_app, *task, done);
		    uam::PushStateUpdateIfChanged(browser, *live_app);
	    });
}

void UamQueryHandler::HandleRestoreChatWorktree(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	std::string error;
	const std::shared_ptr<uam::WorktreeRetentionService::AnswerTask> task = uam::WorktreeRetentionService::BeginRestore(m_app, *chat, error);
	if (!task) { cb->Failure(409, error); return; }
	RunWorktreeCleanupTask(m_asyncLifetime, m_app, SlowQueryRunner("worktree-cleanup"), browser, cb, task);
}

void UamQueryHandler::HandlePortChatWorktreeChanges(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr)
	{
		return;
	}
	if (m_app.pending_chat_save_at_by_chat_id.contains(chat->id))
	{
		cb->Failure(409, "Wait for chat history to finish saving before changing workspace isolation.");
		return;
	}
	if (ChatRuntimeBusy(m_app, chat->id))
	{
		cb->Failure(409, "Stop the chat runtime before porting worktree changes.");
		return;
	}
	if (const std::string refusal = SnapshotSourceUpdateRefusal(*chat); !refusal.empty()) { cb->Failure(409, refusal); return; }

	if (m_app.settings.git_port_method != GitPortMethod::Patch)
	{
		if (m_app.worktree_operation_chat_ids.contains(chat->id) || m_app.git_port_requests.contains(chat->id))
		{ cb->Failure(409, "Wait for the current workspace operation to finish."); return; }
		const std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease = m_app.worktree_retention_gate.TryAcquireMutation();
		if (!lease) { cb->Failure(409, "Workspace cleanup is still finishing; try porting again shortly."); return; }
		ChatSession captured = uam::CaptureVcsChatContext(*chat);
		captured.created_at = chat->created_at;
		captured.metadata_incarnation = chat->metadata_incarnation;
		captured.workspace_base_ref = chat->workspace_base_ref;
		const std::string chat_id = chat->id;
		const std::filesystem::path root = m_app.data_root;
		const AppSettings settings = m_app.settings;
		const std::shared_ptr<const ChatSession> expected = std::make_shared<const ChatSession>(std::move(captured));
		const std::shared_ptr<uam::AppState::GitPortRequest> request = std::make_shared<uam::AppState::GitPortRequest>();
		// Set by the worker when the chat is a local snapshot, which ports back only through the patch path below.
		const std::shared_ptr<std::atomic<bool>> patch_fallback = std::make_shared<std::atomic<bool>>(false);
		request->lease = lease;
		request->handler_lifetime = m_asyncLifetime; request->lifetime_bound = true;
		request->root = root; request->incarnation = expected->metadata_incarnation;
		request->workspace = expected->workspace_directory; request->source = expected->workspace_source_directory;
		request->worktree = expected->workspace_worktree_directory; request->branch = expected->workspace_branch_name; request->base = expected->workspace_base_ref;
		m_app.git_port_requests[chat_id] = request;
		m_app.worktree_operation_chat_ids.insert(chat_id);
		if (!RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
		    [expected, root, settings, request, patch_fallback]() mutable
		    {
			    if (request->handler_lifetime.expired()) request->cancellation->request_stop();
			    uam::AppState::GitPortRequest::WorkerState queued = uam::AppState::GitPortRequest::WorkerState::Queued;
			    if (!request->worker_state.compare_exchange_strong(queued, uam::AppState::GitPortRequest::WorkerState::Running))
			        return AsyncFailure(409, "Port request was canceled before staging.");
			    struct FinishPortWorker
			    {
				    std::shared_ptr<uam::AppState::GitPortRequest> request;
				    ~FinishPortWorker() { request->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Finished); }
			    } finished{request};
			    if (request->cancellation->stop_requested()) return AsyncFailure(409, "Port request was canceled before staging.");
			    uam::AppState snapshot;
			    snapshot.data_root = root;
			    snapshot.settings = settings;
			    ChatSession context = *expected;
			    const uam::GitWorktreeOperationResult port = uam::IsolationProviderFor(snapshot, context).PortCommittedChanges(snapshot, context, request->cancellation->get_token());
			    if (port.requires_patch_port)
			    {
				    patch_fallback->store(true);
				    return AsyncDisplaySuccess(nlohmann::json::object());
			    }
			    // Conflicts are a durable Git result and must retain their recovery receipt in the response.
			    if (!port.ok && port.port_state.empty()) return AsyncFailure(400, port.message);
			    return AsyncDisplaySuccess(SerializeGitWorktreeResult(port));
		    },
		    [this, browser, cb, expected, root, chat_id, request, patch_fallback](AsyncCefResult& result)
		    {
			    const std::unordered_map<std::string, std::shared_ptr<uam::AppState::GitPortRequest>>::iterator owner = m_app.git_port_requests.find(chat_id);
			    if ((owner == m_app.git_port_requests.end() && !request->gui_settled) || (owner != m_app.git_port_requests.end() && owner->second != request))
			    { result = AsyncFailure(409, "The port request changed; check the result before trying again."); return; }
			    if (owner != m_app.git_port_requests.end())
			    {
				    request->gui_settled = true;
				    request->lease.reset();
				    m_app.git_port_requests.erase(owner);
				    m_app.worktree_operation_chat_ids.erase(chat_id);
			    }
			    const ChatSession* current = ChatDomainService().FindChatById(m_app, chat_id);
			    if (request->cancellation->stop_requested() || !current || m_app.data_root != root || current->metadata_incarnation != expected->metadata_incarnation ||
			        current->workspace_directory != expected->workspace_directory || current->workspace_source_directory != expected->workspace_source_directory ||
			        current->workspace_worktree_directory != expected->workspace_worktree_directory || current->workspace_branch_name != expected->workspace_branch_name ||
			        current->workspace_base_ref != expected->workspace_base_ref || current->execution_host_id != expected->execution_host_id)
			    {
				    result = AsyncFailure(409, "The chat workspace changed during porting; check the source workspace before trying again.");
				    return;
			    }
			    if (!result.ok || !patch_fallback->load()) return;
			    // A local snapshot shares no history with its source, so it ports back through the patch path, whose
			    // success message names the fallback. The same query receives that result; nothing was staged above.
			    if (m_app.pending_chat_save_at_by_chat_id.contains(chat_id)) { result = AsyncFailure(409, "Wait for chat history to finish saving before changing workspace isolation."); return; }
			    if (ChatRuntimeBusy(m_app, chat_id)) { result = AsyncFailure(409, "Stop the chat runtime before porting worktree changes."); return; }
			    if (std::string refusal = SnapshotSourceUpdateRefusal(*current); !refusal.empty()) { result = AsyncFailure(409, std::move(refusal)); return; }
			    if (m_app.worktree_operation_chat_ids.contains(chat_id) || m_app.git_port_requests.contains(chat_id)) { result = AsyncFailure(409, "Wait for the current workspace operation to finish."); return; }
			    result.callback_deferred = true;
			    RunWorktreeOperationAsync(m_asyncLifetime, m_app, browser, cb, chat_id, &uam::VcsProvider::PortIsolatedChanges, "Failed to port worktree changes.");
			    // Keep the query's cancellation bound to the patch operation that now answers it.
			    if (const auto patch = m_app.git_port_requests.find(chat_id); patch != m_app.git_port_requests.end())
			    {
				    patch->second->query_id = request->query_id;
				    patch->second->browser_id = request->browser_id;
				    patch->second->frame_id = request->frame_id;
			    }
		    }))
		{
			m_app.git_port_requests.erase(chat_id);
			m_app.worktree_operation_chat_ids.erase(chat_id);
		}
		return;
	}

	RunWorktreeOperationAsync(m_asyncLifetime, m_app,
	                          browser,
	                          cb,
	                          chat->id,
	                          &uam::VcsProvider::PortIsolatedChanges,
	                          "Failed to port worktree changes.");
}

void UamQueryHandler::HandlePreviewChatTurnRollback(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	const std::optional<int> message_index = uam::nlohmann_json::IntFieldStrict(payload, "messageIndex");
	if (chat == nullptr) return;
	if (!message_index || *message_index < 0)
	{
		cb->Failure(400, "messageIndex must be a non-negative integer.");
		return;
	}
	const std::string chat_id = chat->id;
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb, [snapshot_inputs = std::move(snapshot_inputs), chat_id, message_index = *message_index]() mutable {
		uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		std::string warning;
		std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(snapshot.data_root, chat_id, true, &warning);
		if (!loaded) return AsyncFailure(500, FailureDetailOrFallback(warning, "Failed to load the checkpointed turn."));
		const uam::GitTurnCheckpointResult result = uam::GitWorktreeService().PreviewTurnRollback(snapshot, *loaded, message_index);
		return result.ok ? AsyncDisplaySuccess(SerializeTurnCheckpointResult(result)) : AsyncFailure(409, result.message);
	});
}

void UamQueryHandler::HandleRollbackChatTurn(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	const std::optional<int> message_index = uam::nlohmann_json::IntFieldStrict(payload, "messageIndex");
	if (chat == nullptr) return;
	if (!message_index || *message_index < 0)
	{
		cb->Failure(400, "messageIndex must be a non-negative integer.");
		return;
	}
	const std::optional<bool> undo_commits = uam::nlohmann_json::BoolFieldStrict(payload, "undoCommits");
	if (payload.contains("undoCommits") && !undo_commits)
	{
		cb->Failure(400, "undoCommits must be a boolean.");
		return;
	}
	if (ChatRuntimeBusy(m_app, chat->id) || m_app.worktree_operation_chat_ids.contains(chat->id))
	{
		cb->Failure(409, "Stop the chat runtime and wait for the current worktree operation before rollback.");
		return;
	}
	if (m_app.pending_chat_save_at_by_chat_id.contains(chat->id))
	{
		cb->Failure(409, "Wait for chat history to finish saving before rollback.");
		return;
	}
	const std::string chat_id = chat->id;
	const int index = *message_index;
	const uam::GitTurnRollbackSnapshot rollback_snapshot =
	    uam::CaptureGitTurnRollbackSnapshot(*chat, index);
	if (chat->messages_loaded && rollback_snapshot.checkpoint_sha.empty())
	{
		cb->Failure(409, "This turn has no rollback checkpoint.");
		return;
	}
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const std::shared_ptr<uam::GitTurnCheckpointResult> result_state = std::make_shared<uam::GitTurnCheckpointResult>();
	const std::shared_ptr<uam::GitTurnRollbackSnapshot> loaded_checkpoint_snapshot =
	    std::make_shared<uam::GitTurnRollbackSnapshot>(rollback_snapshot);
	const std::shared_ptr<std::optional<ChatSession>> persisted_after = std::make_shared<std::optional<ChatSession>>();
	m_app.worktree_operation_chat_ids.insert(chat_id);
	uam::AppState* live_app = &m_app;
	// A query that could not be queued never runs its completion, so its gate entry is released below.
	const bool queued = RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
		[snapshot_inputs = std::move(snapshot_inputs), chat_id, index, undo_commits = undo_commits.value_or(false), rollback_snapshot, loaded_checkpoint_snapshot, result_state, persisted_after]() mutable {
			uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
			std::string warning;
			std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(snapshot.data_root, chat_id, true, &warning);
			if (!loaded) return AsyncFailure(500, FailureDetailOrFallback(warning, "Failed to load the checkpointed turn."));
			if (!uam::MatchesGitTurnRollbackSnapshot(*loaded, rollback_snapshot))
				return AsyncFailure(409, "Chat history or workspace changed before rollback; refresh and try again.");
			*loaded_checkpoint_snapshot = uam::CaptureGitTurnRollbackSnapshot(*loaded, index);
			*result_state = uam::GitWorktreeService().RollbackTurn(snapshot, *loaded, index, undo_commits);
			if (!result_state->ok) return AsyncFailure(409, result_state->message);
			*persisted_after = ChatRepository::LoadLocalChat(snapshot.data_root, chat_id, false, &warning);
			if (!persisted_after->has_value())
				return AsyncFailure(500, FailureDetailOrFallback(warning, "Rollback completed, but saved chat metadata could not be reloaded."));
			return AsyncDisplaySuccess(SerializeTurnCheckpointResult(*result_state));
		},
		[live_app, browser, chat_id, loaded_checkpoint_snapshot, result_state, persisted_after](AsyncCefResult& result) {
			live_app->worktree_operation_chat_ids.erase(chat_id);
			if (!result.ok) return;
			ChatSession* live_chat = ChatDomainService().FindChatById(*live_app, chat_id);
			if (live_chat == nullptr || !persisted_after->has_value() ||
			    !uam::ApplyGitTurnRollbackSnapshot(*live_chat, *loaded_checkpoint_snapshot,
			                                      **persisted_after, result_state->checkpoint_sha, result_state->head_sha))
			{
				result = AsyncFailure(409, "The chat changed while its rollback was running; refresh its history.");
				return;
			}
			uam::PushStateUpdateIfChanged(browser, *live_app);
		});
	if (!queued) m_app.worktree_operation_chat_ids.erase(chat_id);
}

void UamQueryHandler::HandleCaptureChatRepositoryBaseline(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	if (ChatRuntimeBusy(m_app, chat->id) || m_app.worktree_operation_chat_ids.contains(chat->id))
	{
		cb->Failure(409, "Stop the chat runtime before saving its repository baseline.");
		return;
	}
	const ChatSession chat_snapshot = *chat;
	ReadOnlyAppSnapshotInputs inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const std::string chat_id = chat->id;
	const std::filesystem::path workspace = uam::paths::ResolveWorkspaceRootPath(m_app, *chat);
	m_app.worktree_operation_chat_ids.insert(chat_id);
	uam::AppState* live_app = &m_app;
	if (!RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	    [inputs = std::move(inputs), chat = chat_snapshot]() mutable
	    {
		    uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(inputs));
		    std::string error;
		    if (!uam::VcsCommitService().CaptureChatBaseline(snapshot, chat, &error)) return AsyncFailure(409, FailureDetailOrFallback(error, "Failed to save the chat repository baseline."));
		    return AsyncDisplaySuccess({{"saved", true}});
	    },
	    [live_app, chat_id, workspace](AsyncCefResult& result)
	    {
		    live_app->worktree_operation_chat_ids.erase(chat_id);
		    const ChatSession* current = ChatDomainService().FindChatById(*live_app, chat_id);
		    if (current == nullptr || uam::paths::ResolveWorkspaceRootPath(*live_app, *current) != workspace) result = AsyncFailure(409, "The chat workspace changed while its repository baseline was being saved.");
	    }))
	{
		live_app->worktree_operation_chat_ids.erase(chat_id);
	}
}

#if UAM_ENABLE_VCS_ADAPTERS
// Registered adapters the commit panel may offer for a local chat (vcs_adapter_handlers.cpp).
nlohmann::json VcsAdapterChoicesForStatus(const std::filesystem::path& data_root, bool remote);
#endif


void UamQueryHandler::HandleGetVcsCommitStatus(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (IsAdapterRequest(payload)) { HandleAdapterVcsStatus(payload, cb); return; }
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr)
	{
		return;
	}

	const uam::VcsType requested_type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	const bool context_only = payload.value("contextOnly", false);
	const bool include_line_stats = payload.value("includeLineStats", true);
	const std::string request_id = payload.value("requestId", "");
	const std::string comparison_ref(uam::nlohmann_json::TrimmedStringViewOrEmpty(payload, "comparisonRef"));
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	const std::filesystem::path expected_workspace = uam::paths::ResolveWorkspaceRootPath(m_app, *chat);
	const ExecutionHost* host = uam::execution_hosts::Find(m_app.settings.execution_hosts, chat->execution_host_id);
	const std::optional<ExecutionHost> expected_host = host == nullptr ? std::nullopt : std::optional<ExecutionHost>(*host);
	uam::AppState* live_app = &m_app;
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);

#if UAM_ENABLE_VCS_ADAPTERS
	// A phone may not use an adapter (companion/protocol.h), so it is offered none.
	const std::filesystem::path adapter_data_root = context_only || m_dispatchingCompanion ? std::filesystem::path{} : m_app.data_root;
	const bool adapter_remote = !uam::paths::IsControllerLocalWorkspace(*chat);
#endif
	RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), requested_type, include_line_stats, request_id, comparison_ref, context_only, remote_vcs
#if UAM_ENABLE_VCS_ADAPTERS
	                     , adapter_data_root, adapter_remote
#endif
	                 ]() mutable
	                 {
		                 std::shared_ptr<void> remote_vcs_lease;
		                 if (!remote_vcs.Hold(remote_vcs_lease)) return AsyncFailure(409, kRemoteHelperSetupRunning);
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 const uam::VcsCommitStatus status = uam::VcsCommitService().Status(snapshot, chat, requested_type, include_line_stats, comparison_ref, context_only);
		                 nlohmann::json body = SerializeVcsCommitStatus(status);
#if UAM_ENABLE_VCS_ADAPTERS
		                 // Listing reads only the saved registry; no adapter starts until the person chooses one.
		                 if (!adapter_data_root.empty()) body["adapters"] = VcsAdapterChoicesForStatus(adapter_data_root, adapter_remote);
#endif
		                 return AsyncDisplaySuccess(WithOptionalRequestId(std::move(body), request_id));
	                 },
	                 [live_app, chat_id = chat->id, expected_workspace, expected_host](AsyncCefResult& result)
	                 {
		                 const ChatSession* current = ChatDomainService().FindChatById(*live_app, chat_id);
		                 const ExecutionHost* current_host = current == nullptr ? nullptr
		                     : uam::execution_hosts::Find(live_app->settings.execution_hosts, current->execution_host_id);
		                 // A host that was already missing when the read started is not a race: the worker's own status
		                 // reports it, so only a host that appeared, vanished or changed connection refuses the result.
		                 const bool host_changed = expected_host.has_value() != (current_host != nullptr) ||
		                     (expected_host && current_host != nullptr && !uam::execution_hosts::SameConnection(*current_host, *expected_host));
		                 if (current == nullptr || host_changed ||
		                     uam::paths::ResolveWorkspaceRootPath(*live_app, *current) != expected_workspace)
		                     result = AsyncFailure(409, "The chat workspace changed while its repository context was loading.");
	                 }, kVcsStatusThread);
}

void UamQueryHandler::HandleCaptureChatReferenceContext(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	const std::string kind = payload.value("kind", "");
	if ((kind != "branch" && kind != "worktree") || chat->imported_read_only || chat->created_at.empty())
	{ cb->Failure(400, "Choose an editable chat and a branch or worktree reference."); return; }
	if (m_app.worktree_operation_chat_ids.contains(chat->id))
	{ cb->Failure(409, "The workspace is changing; try again shortly."); return; }
	if (kind == "worktree" && !uam::paths::HasGitWorktreeDirectory(*chat))
	{ cb->Failure(400, "This chat has no configured Git worktree to reference."); return; }
	if (!uam::BoundedChatReferenceValue(chat->id, 128) || !uam::BoundedChatReferenceValue(chat->created_at, 64) ||
	    !uam::BoundedChatReferenceValue(chat->execution_host_id, 256) ||
	    !uam::BoundedChatReferenceValue(chat->workspace_source_directory, 4096) ||
	    !uam::BoundedChatReferenceValue(chat->workspace_base_ref, 1024))
	{ cb->Failure(400, "This chat context exceeds the reference limits."); return; }
	std::shared_ptr<void> slot = uam::AcquireWorkspaceVcsContextSlot(m_pendingWorkspaceVcsContexts);
	if (!slot) { cb->Failure(429, "Repository context is busy; try again shortly."); return; }
	ChatSession captured = uam::CaptureVcsChatContext(*chat);
	captured.metadata_incarnation = chat->metadata_incarnation;
	captured.created_at = chat->created_at;
	captured.workspace_base_ref = chat->workspace_base_ref;
	const std::filesystem::path workspace = uam::paths::ResolveWorkspaceRootPath(m_app, *chat);
	const ExecutionHost* host = uam::execution_hosts::Find(m_app.settings.execution_hosts, chat->execution_host_id);
	if (workspace.empty() || host == nullptr)
	{ cb->Failure(409, "The chat workspace or execution host is unavailable."); return; }
	const ExecutionHost expected_host = *host;
	const std::filesystem::path data_root = m_app.data_root;
	ReadOnlyAppSnapshotInputs inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	    [inputs = std::move(inputs), captured, kind, slot = std::move(slot), remote_vcs]() mutable
	    {
		    std::shared_ptr<void> remote_vcs_lease;
		    if (!remote_vcs.Hold(remote_vcs_lease)) return AsyncFailure(409, kRemoteHelperSetupRunning);
		    const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		    const std::shared_ptr<void> active_slot = std::move(slot);
		    uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(inputs));
		    const uam::VcsChatReference reference = uam::CaptureVcsChatReference(snapshot, captured, kind);
		    if (!reference.ok) return AsyncFailure(reference.conflict ? 409 : 400, reference.error);
		    // This is a historical observation of the configured association, never a checkout/control token.
		    return AsyncDisplaySuccess({{"kind", kind}, {"vcsType", uam::VcsTypeToString(reference.type)}, {"chatId", captured.id}, {"chatCreatedAt", captured.created_at},
		        {"executionHostId", uam::strings::NonEmptyOrFallback(captured.execution_host_id, "local")},
		        {"workspaceDirectory", reference.workspace_directory}, {"branchName", reference.branch_name},
		        {"worktreeDirectory", reference.worktree_directory},
		        {"sourceDirectory", captured.workspace_source_directory}, {"baseRef", captured.workspace_base_ref},
		        {"capturedAt", uam::time::IsoUtcTimestampNow()}});
	    },
	    [this, captured, workspace, expected_host, data_root](AsyncCefResult& result)
	    {
		    if (!result.ok) return;
		    const ChatSession* current = ChatDomainService().FindChatById(m_app, captured.id);
		    const ExecutionHost* current_host = current == nullptr ? nullptr : uam::execution_hosts::Find(m_app.settings.execution_hosts, current->execution_host_id);
		    if (current == nullptr || current_host == nullptr || m_app.data_root != data_root ||
		        m_app.worktree_operation_chat_ids.contains(captured.id) ||
		        !uam::SameChatReferenceContext(*current, captured) ||
		        !uam::execution_hosts::SameConnection(*current_host, expected_host) ||
		        uam::paths::ResolveWorkspaceRootPath(m_app, *current) != workspace)
		        result = AsyncFailure(409, "The chat, workspace or host changed while reading context; try again.");
	    }, kVcsStatusThread);
}

void UamQueryHandler::HandleGetWorkspaceFilePreview(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	if (!payload.contains("chatId") || !payload["chatId"].is_string() || !payload.contains("path") || !payload["path"].is_string())
	{ cb->Failure(400, "Choose a chat and file path."); return; }
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	if (m_pendingFilePreviews >= 8)
	{ cb->Failure(429, "File previews are busy; try again shortly."); return; }
	if (m_app.worktree_operation_chat_ids.contains(chat->id))
	{ cb->Failure(409, "The workspace is changing; try again shortly."); return; }
	const std::string path = payload["path"].get<std::string>();
	const std::string workspace = FilePreviewWorkspace(m_app, *chat);
	if (workspace.empty() || path.empty() || path.size() > 16384 || path.find('\0') != std::string::npos)
	{ cb->Failure(400, "Choose a file in this chat's workspace."); return; }
	const std::string host_id = uam::strings::NonEmptyOrFallback(chat->execution_host_id, "local");
	const std::string chat_created_at = chat->created_at;
	const auto chat_incarnation = chat->metadata_incarnation;
	const ExecutionHost* host = uam::execution_hosts::Find(m_app.settings.execution_hosts, host_id);
	const std::optional<ExecutionHost> expected_host = host == nullptr ? std::nullopt : std::optional<ExecutionHost>(*host);
	if (host_id != "local" && (!expected_host || !uam::remote::CanAttemptRunnerConnection(*expected_host)))
	{ cb->Failure(503, "The chat's remote runner is unavailable; recheck it in Settings."); return; }
	const std::filesystem::path data_root = m_app.data_root;
	++m_pendingFilePreviews;
	if (!RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	    [workspace, path, host_id, expected_host, chat_id = chat->id, chat_created_at]()
	    {
		    nlohmann::json preview;
		    if (host_id == "local")
		    {
			    const uam::workspace_files::TextFile file = uam::workspace_files::Read(uam::paths::PathFromUtf8(workspace), path);
			    if (!file.ok) return AsyncFailure(400, file.error);
			    preview = {{"text", file.text}, {"path", file.path}};
		    }
		    else
		    {
			    uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
			        *expected_host);
			    std::string error;
			    if (!client.ReadWorkspaceFile(workspace, path, preview, &error)) return AsyncFailure(503, error);
		    }
		    preview["workspace"] = workspace;
		    preview["executionHostId"] = host_id;
		    preview["chatId"] = chat_id;
		    preview["chatCreatedAt"] = chat_created_at;
		    return AsyncDisplaySuccess(std::move(preview));
	    },
	    [this, chat_id = chat->id, chat_created_at, chat_incarnation, workspace, host_id, expected_host, data_root](AsyncCefResult& result)
	    {
		    --m_pendingFilePreviews;
		    if (!result.ok) return;
		    const ChatSession* current = ChatDomainService().FindChatById(m_app, chat_id);
		    const ExecutionHost* current_host = uam::execution_hosts::Find(m_app.settings.execution_hosts, host_id);
		    if (current == nullptr || current->created_at != chat_created_at || current->metadata_incarnation != chat_incarnation ||
		        m_app.data_root != data_root ||
		        m_app.worktree_operation_chat_ids.contains(chat_id) ||
		        uam::strings::NonEmptyOrFallback(current->execution_host_id, "local") != host_id || FilePreviewWorkspace(m_app, *current) != workspace ||
		        (host_id != "local" && (!current_host || !expected_host || !uam::execution_hosts::SameConnection(*current_host, *expected_host))))
		        result = AsyncFailure(409, "The chat workspace or host changed while loading; try again.");
	    }, TID_FILE_USER_BLOCKING)) --m_pendingFilePreviews;
}

void UamQueryHandler::HandleGetVcsFileDiff(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (IsAdapterRequest(payload)) { HandleAdapterVcsDiff(payload, cb); return; }
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr)
	{
		return;
	}

	const std::string path = payload.value("path", "");
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	const std::string request_id = payload.value("requestId", "");
	const std::string comparison_ref(uam::nlohmann_json::TrimmedStringViewOrEmpty(payload, "comparisonRef"));
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);

	RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), path, type, request_id, comparison_ref, remote_vcs]() mutable
	                 {
		                 std::shared_ptr<void> remote_vcs_lease;
		                 if (!remote_vcs.Hold(remote_vcs_lease)) return AsyncFailure(409, kRemoteHelperSetupRunning);
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 std::string error;
		                 const std::string diff = uam::VcsCommitService().Diff(snapshot, chat, path, type, &error, comparison_ref);
		                 if (!error.empty())
		                 {
			                 return AsyncFailure(400, error);
		                 }
		                 return AsyncDisplaySuccess(WithOptionalRequestId(nlohmann::json{{"diff", diff}}, request_id));
	                 });
}

void UamQueryHandler::HandleGetVcsHistory(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (IsAdapterRequest(payload)) { HandleAdapterVcsHistory(payload, cb); return; }
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	const std::string request_id = payload.value("requestId", "");
	if (request_id.size() > kMaxVcsRequestIdBytes || m_vcsRequestStops.contains(request_id)) { cb->Failure(400, "The repository request id is not usable."); return; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { cb->Failure(429, "Wait for another repository request to finish."); return; }
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	uam::VcsHistoryRequest request;
	request.before = std::string(uam::nlohmann_json::TrimmedStringViewOrEmpty(payload, "before"));
	request.search = std::string(uam::nlohmann_json::TrimmedStringViewOrEmpty(payload, "search"));
	if (payload.contains("limit") && payload["limit"].is_number_integer()) request.limit = payload["limit"].get<int>();
	if (request.search.size() > 256) { cb->Failure(400, "The history search is too long."); return; }
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	const std::shared_ptr<std::stop_source> stop = std::make_shared<std::stop_source>();
	if (!request_id.empty()) m_vcsRequestStops[request_id] = stop;

	if (!RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, request = std::move(request), request_id, remote_vcs, stop]() mutable
	                 {
		                 if (stop->stop_requested()) return AsyncFailure(499, "Canceled.");
		                 std::shared_ptr<void> remote_vcs_lease;
		                 if (!remote_vcs.Hold(remote_vcs_lease)) return AsyncFailure(409, kRemoteHelperSetupRunning);
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 const uam::VcsHistoryPage page = uam::VcsCommitService().History(snapshot, chat, type, request, stop->get_token());
		                 if (stop->stop_requested()) return AsyncFailure(499, "Canceled.");
		                 if (!page.error.empty()) return AsyncFailure(400, page.error);
		                 return AsyncDisplaySuccess(WithOptionalRequestId(SerializeVcsHistoryPage(page), request_id));
	                 },
	                 [this, request_id, stop](AsyncCefResult&)
	                 {
		                 const auto found = m_vcsRequestStops.find(request_id);
		                 if (found != m_vcsRequestStops.end() && found->second == stop) m_vcsRequestStops.erase(found);
	                 }))
		m_vcsRequestStops.erase(request_id);
}

void UamQueryHandler::HandleGetVcsRevisionDiff(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (IsAdapterRequest(payload)) { HandleAdapterVcsRevisionDiff(payload, cb); return; }
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	const std::string request_id = payload.value("requestId", "");
	if (request_id.size() > kMaxVcsRequestIdBytes || m_vcsRequestStops.contains(request_id)) { cb->Failure(400, "The repository request id is not usable."); return; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { cb->Failure(429, "Wait for another repository request to finish."); return; }
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	const std::string revision(uam::nlohmann_json::TrimmedStringViewOrEmpty(payload, "revision"));
	// Not trimmed: a repository path may end in a space.
	const std::string path = payload.value("path", "");
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	const std::shared_ptr<std::stop_source> stop = std::make_shared<std::stop_source>();
	if (!request_id.empty()) m_vcsRequestStops[request_id] = stop;

	if (!RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, revision, path, request_id, remote_vcs, stop]() mutable
	                 {
		                 if (stop->stop_requested()) return AsyncFailure(499, "Canceled.");
		                 std::shared_ptr<void> remote_vcs_lease;
		                 if (!remote_vcs.Hold(remote_vcs_lease)) return AsyncFailure(409, kRemoteHelperSetupRunning);
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 std::string error;
		                 const std::string diff = uam::VcsCommitService().RevisionDiff(snapshot, chat, type, revision, path, &error, stop->get_token());
		                 if (stop->stop_requested()) return AsyncFailure(499, "Canceled.");
		                 if (!error.empty()) return AsyncFailure(400, error);
		                 return AsyncDisplaySuccess(WithOptionalRequestId(nlohmann::json{{"diff", diff}}, request_id));
	                 },
	                 [this, request_id, stop](AsyncCefResult&)
	                 {
		                 const auto found = m_vcsRequestStops.find(request_id);
		                 if (found != m_vcsRequestStops.end() && found->second == stop) m_vcsRequestStops.erase(found);
	                 }))
		m_vcsRequestStops.erase(request_id);
}

void UamQueryHandler::HandleGetVcsOrigin(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	const std::string request_id = payload.value("requestId", "");
	if (request_id.size() > kMaxVcsRequestIdBytes || m_vcsRequestStops.contains(request_id)) { cb->Failure(400, "The repository request id is not usable."); return; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { cb->Failure(429, "Wait for another repository request to finish."); return; }
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	uam::VcsOriginRequest request;
	request.view = std::string(uam::nlohmann_json::TrimmedStringViewOrEmpty(payload, "view"));
	request.before = std::string(uam::nlohmann_json::TrimmedStringViewOrEmpty(payload, "before"));
	if (payload.contains("limit") && payload["limit"].is_number_integer()) request.limit = payload["limit"].get<int>();
	if (payload.contains("revisions"))
	{
		if (!payload["revisions"].is_array() || payload["revisions"].size() > 200) { cb->Failure(400, "Too many revisions were requested at once."); return; }
		request.revisions = uam::nlohmann_json::TrimmedStringArrayField(payload, "revisions");
	}
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	const std::shared_ptr<std::stop_source> stop = std::make_shared<std::stop_source>();
	if (!request_id.empty()) m_vcsRequestStops[request_id] = stop;

	if (!RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, request = std::move(request), request_id, remote_vcs, stop]() mutable
	                 {
		                 if (stop->stop_requested()) return AsyncFailure(499, "Canceled.");
		                 std::shared_ptr<void> remote_vcs_lease;
		                 if (!remote_vcs.Hold(remote_vcs_lease)) return AsyncFailure(409, kRemoteHelperSetupRunning);
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 const uam::VcsOriginReply reply = uam::VcsCommitService().Origin(snapshot, chat, type, request, stop->get_token());
		                 if (stop->stop_requested()) return AsyncFailure(499, "Canceled.");
		                 if (!reply.error.empty()) return AsyncFailure(400, reply.error);
		                 return AsyncDisplaySuccess(WithOptionalRequestId(SerializeVcsOriginReply(reply), request_id));
	                 },
	                 [this, request_id, stop](AsyncCefResult&)
	                 {
		                 const auto found = m_vcsRequestStops.find(request_id);
		                 if (found != m_vcsRequestStops.end() && found->second == stop) m_vcsRequestStops.erase(found);
	                 }))
		m_vcsRequestStops.erase(request_id);
}

/// The commit panel's "open in" actions. Opening them reuses the existing routes: the page's external-link handling for the
/// web address and openWorkspaceDirectory for the folder, so this only reads what to offer.
void UamQueryHandler::HandleGetVcsOpenIn(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (IsAdapterRequest(payload)) { HandleAdapterVcsOpenIn(payload, cb); return; }
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	    [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, remote_vcs]() mutable
	    {
		    std::shared_ptr<void> remote_vcs_lease;
		    if (!remote_vcs.Hold(remote_vcs_lease)) return AsyncFailure(409, kRemoteHelperSetupRunning);
		    const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		    uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		    const uam::VcsOpenInReply reply = uam::VcsCommitService().OpenIn(snapshot, chat, type);
		    if (!reply.error.empty()) return AsyncFailure(400, reply.error);
		    nlohmann::json actions = nlohmann::json::array();
		    for (const uam::VcsOpenInAction& action : reply.actions)
			    actions.push_back({{"id", action.id}, {"label", action.label}, {"url", action.url}, {"disabledReason", action.disabled_reason}});
		    return AsyncDisplaySuccess({{"actions", std::move(actions)}});
	    });
}

void UamQueryHandler::HandleUpdateVcsWorkspace(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	if (chat->imported_read_only) { cb->Failure(409, "This chat's workspace is read-only."); return; }
	if (ChatRuntimeBusy(m_app, chat->id)) { cb->Failure(409, "Stop the active chat runtime before updating the working copy."); return; }
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	// An update rewrites files under every chat that shares this working copy, so none of them may be working in it,
	// and every one is fenced for the whole update so none can start working in it meanwhile.
	// A local snapshot chat's SVN update targets the working copy it was copied from, not its hidden Git copy.
	const std::filesystem::path workspace = VcsWriteTarget(m_app, *chat, type);
	const bool local = uam::paths::IsControllerLocalWorkspace(*chat);
	std::vector<std::string> fenced;
	if (const std::string refusal = FenceWorkingCopySharers(m_app, *chat, workspace, "updating", fenced); !refusal.empty()) { cb->Failure(409, refusal); return; }
	// The stop is always registered so quitting ends the client; an update without a request id gets its own key.
	std::string request_id = payload.value("requestId", "");
	if (request_id.empty()) request_id = "update:" + chat->id;
	if (request_id.size() > kMaxVcsRequestIdBytes || m_vcsRequestStops.contains(request_id)) { cb->Failure(409, "This working copy is already being updated."); return; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { cb->Failure(429, "Wait for another repository request to finish."); return; }

	// An update rewrites working-copy files: hold workspace retention and the per-chat operation guard until it settles,
	// exactly as a commit does. DispatchAction already refuses chats that are inside another worktree operation.
	std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease = m_app.worktree_retention_gate.TryAcquireMutation();
	if (!lease) { cb->Failure(409, "Workspace cleanup is finishing; try again shortly."); return; }
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	std::shared_ptr<void> remote_vcs_lease;
	if (!remote_vcs.Hold(remote_vcs_lease)) { cb->Failure(409, kRemoteHelperSetupRunning); return; }
	const std::shared_ptr<std::stop_source> stop = std::make_shared<std::stop_source>();
	m_vcsRequestStops[request_id] = stop;
	if (local) m_vcsUpdateTargets[request_id] = workspace;
	for (const std::string& id : fenced) m_app.worktree_operation_chat_ids.insert(id);
	// An update can take minutes, so it gets its own thread rather than holding a shared slow-query lane that status,
	// diff and history reads of other chats (or of every chat on an SSH host) wait behind.
	if (!m_vcsUpdates) m_vcsUpdates = CefThread::CreateThread("uam-vcs-updates");
	if (!RunAsyncCefQuery(m_vcsUpdates ? m_vcsUpdates->GetTaskRunner() : nullptr, m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, request_id, remote_vcs, stop, lease, remote_vcs_lease]() mutable
	                 {
		                 if (stop->stop_requested()) return AsyncFailure(499, "Canceled.");
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 const uam::VcsUpdateResult update = uam::VcsCommitService().Update(snapshot, chat, type, stop->get_token());
		                 if (!update.ok) return AsyncFailure(400, FailureDetailOrFallback(update.error, "Failed to update the working copy."));
		                 return AsyncDisplaySuccess(WithOptionalRequestId(nlohmann::json{{"ok", true}, {"conflicts", update.conflicts}, {"revision", update.revision}, {"output", update.output}, {"warnings", update.warnings}}, request_id));
	                 },
	                 [this, browser, fenced, request_id, stop](AsyncCefResult& result)
	                 {
		                 for (const std::string& id : fenced) m_app.worktree_operation_chat_ids.erase(id);
		                 const auto found = m_vcsRequestStops.find(request_id);
		                 if (found != m_vcsRequestStops.end() && found->second == stop)
		                 {
			                 m_vcsRequestStops.erase(found);
			                 m_vcsUpdateTargets.erase(request_id);
		                 }
		                 if (result.ok) uam::PushStateUpdateIfChanged(browser, m_app);
	                 }))
	{
		for (const std::string& id : fenced) m_app.worktree_operation_chat_ids.erase(id);
		m_vcsRequestStops.erase(request_id);
		m_vcsUpdateTargets.erase(request_id);
	}
}

namespace
{
	/// A chat on the SVN mirror: its own repository (a shared clone of the mirror), its branch and the person's checkout.
	struct SvnMirrorChat
	{
		std::filesystem::path repository, checkout;
		std::string branch;
	};

	/// Runs on the worker. Empty `repository` when the chat does not work through the mirror.
	SvnMirrorChat FindSvnMirrorChat(const std::filesystem::path& data_root, const ChatSession& chat, const uam::SvnGitMirrorRunner& run)
	{
		SvnMirrorChat found;
		if (!uam::paths::IsControllerLocalWorkspace(chat) || !uam::paths::IsGitWorktreeIsolated(chat) || chat.workspace_branch_name.empty()) return found;
		const std::filesystem::path repository = uam::SvnGitMirrorChatRepositoryOf(uam::paths::PathFromUtf8(chat.workspace_worktree_directory), run);
		if (repository.empty() || uam::SvnGitMirrorOfChatRepository({data_root}, repository, run).empty()) return found;
		found.repository = repository;
		found.checkout = uam::paths::PathFromUtf8(chat.workspace_source_directory);
		found.branch = chat.workspace_branch_name;
		return found;
	}

	nlohmann::json SvnMirrorFailure(const uam::SvnGitMirrorResult& result, std::string_view fallback)
	{
		// The person sees the mirror's one line; the step and the tool's own line go only to the diagnostic log.
		if (!result.diagnostic.empty()) uam::diagnostics::Write("SVN mirror: " + result.diagnostic);
		return nlohmann::json{{"ok", false}, {"error", result.error.empty() ? std::string(fallback) : result.error}};
	}

	bool ValidSvnMirrorCommitList(const nlohmann::json& value, std::vector<std::string>& commits)
	{
		if (!value.is_array() || value.size() > 1000) return false;
		for (const auto& item : value)
		{
			if (!item.is_string()) return false;
			const std::string commit = item.get<std::string>();
			if ((commit.size() != 40 && commit.size() != 64) || !std::ranges::all_of(commit, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); })) return false;
			commits.push_back(commit);
		}
		return true;
	}
}

void UamQueryHandler::HandleGetSvnMirrorState(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	if (!uam::paths::IsControllerLocalWorkspace(*chat) || !uam::paths::IsGitWorktreeIsolated(*chat))
	{
		cb->Success(nlohmann::json{{"ok", true}, {"mirror", false}}.dump());
		return;
	}
	// One read per chat at a time; cancellable through cancelVcsRequest. It is read-only and takes no mirror lock, and it
	// runs on its own thread so a Pull, Publish or update never waits behind panel refreshes.
	const std::string request_id = "svn-mirror-state:" + chat->id;
	if (m_vcsRequestStops.contains(request_id)) { cb->Failure(409, "The SVN mirror state is already being read."); return; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { cb->Failure(429, "Wait for another repository request to finish."); return; }
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	const std::shared_ptr<std::stop_source> stop = std::make_shared<std::stop_source>();
	m_vcsRequestStops[request_id] = stop;
	if (!m_svnMirrorStateReads) m_svnMirrorStateReads = CefThread::CreateThread("uam-svn-mirror-state");
	if (!RunAsyncCefQuery(m_svnMirrorStateReads ? m_svnMirrorStateReads->GetTaskRunner() : nullptr, m_asyncLifetime, cb,
	        [data_root = m_app.data_root, chat = std::move(chat_snapshot), stop]()
	        {
		        const uam::SvnGitMirrorRunner run = uam::CreateSvnGitMirrorRunner();
		        const SvnMirrorChat target = FindSvnMirrorChat(data_root, chat, run);
		        if (target.repository.empty()) return AsyncDisplaySuccess(nlohmann::json{{"ok", true}, {"mirror", false}});
		        const uam::SvnGitMirrorChatState state = uam::ReadSvnGitMirrorChatState({data_root, target.checkout, {}, stop->get_token()}, target.repository, target.branch, run);
		        if (!state.ok)
		        {
			        nlohmann::json failed = SvnMirrorFailure(state, "Could not read the SVN mirror.");
			        failed["mirror"] = true;
			        return AsyncDisplaySuccess(std::move(failed));
		        }
		        nlohmann::json commits = nlohmann::json::array();
		        for (const auto& commit : state.commits) commits.push_back({{"commit", commit.commit}, {"subject", commit.subject}, {"files", commit.files}});
		        nlohmann::json left_out = nlohmann::json::array();
		        for (const auto& item : state.left_out) left_out.push_back({{"path", item.path}, {"revision", item.revision}});
		        return AsyncDisplaySuccess(nlohmann::json{{"ok", true}, {"mirror", state.mirror}, {"svnPath", state.svn_path}, {"upstream", uam::SvnGitMirrorUpstreamName(state.upstream_ref)}, {"branch", state.branch}, {"revision", state.revision},
		            {"rebaseRequired", state.rebase_required}, {"rebaseCommand", state.rebase_command}, {"commits", std::move(commits)}, {"leftOut", std::move(left_out)}});
	        },
	        [this, request_id, stop](AsyncCefResult&)
	        {
		        const auto found = m_vcsRequestStops.find(request_id);
		        if (found != m_vcsRequestStops.end() && found->second == stop) m_vcsRequestStops.erase(found);
	        }))
		m_vcsRequestStops.erase(request_id);
}

void UamQueryHandler::HandlePullSvnMirror(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	if (!uam::paths::IsControllerLocalWorkspace(*chat) || !uam::paths::IsGitWorktreeIsolated(*chat)) { cb->Failure(409, "This chat does not work through the SVN mirror."); return; }
	std::string request_id = payload.value("requestId", "");
	if (request_id.empty()) request_id = "svn-mirror-pull:" + chat->id;
	if (request_id.size() > kMaxVcsRequestIdBytes || m_vcsRequestStops.contains(request_id)) { cb->Failure(409, "A pull from SVN is already running for this chat."); return; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { cb->Failure(429, "Wait for another repository request to finish."); return; }
	// Pull never writes to SVN and never touches a chat's branch, worktree or files, so no chat is fenced or stopped.
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	const std::shared_ptr<std::stop_source> stop = std::make_shared<std::stop_source>();
	m_vcsRequestStops[request_id] = stop;
	if (!m_vcsUpdates) m_vcsUpdates = CefThread::CreateThread("uam-vcs-updates");
	if (!RunAsyncCefQuery(m_vcsUpdates ? m_vcsUpdates->GetTaskRunner() : nullptr, m_asyncLifetime, cb,
	        [data_root = m_app.data_root, chat = std::move(chat_snapshot), request_id, stop]()
	        {
		        const uam::SvnGitMirrorRunner run = uam::CreateSvnGitMirrorRunner();
		        const SvnMirrorChat target = FindSvnMirrorChat(data_root, chat, run);
		        if (target.repository.empty()) return AsyncDisplaySuccess(nlohmann::json{{"ok", false}, {"error", "This chat does not work through the SVN mirror."}});
		        const uam::SvnGitMirrorResult pulled = uam::PullSvnGitMirrorChat({data_root, target.checkout, {}, stop->get_token()}, target.repository, target.branch, run);
		        if (!pulled.ok) return AsyncDisplaySuccess(WithOptionalRequestId(SvnMirrorFailure(pulled, "Pulling from SVN failed; the diagnostic log has the reason."), request_id));
		        return AsyncDisplaySuccess(WithOptionalRequestId(nlohmann::json{{"ok", true}, {"imported", pulled.imported}, {"revision", pulled.revision}, {"warning", pulled.warning}}, request_id));
	        },
	        [this, browser, request_id, stop](AsyncCefResult& result)
	        {
		        const auto found = m_vcsRequestStops.find(request_id);
		        if (found != m_vcsRequestStops.end() && found->second == stop) m_vcsRequestStops.erase(found);
		        if (result.ok) uam::PushStateUpdateIfChanged(browser, m_app);
	        }))
		m_vcsRequestStops.erase(request_id);
}

void UamQueryHandler::HandlePublishSvnMirror(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	if (chat->imported_read_only) { cb->Failure(409, "This chat's workspace is read-only."); return; }
	if (!uam::paths::IsControllerLocalWorkspace(*chat) || !uam::paths::IsGitWorktreeIsolated(*chat)) { cb->Failure(409, "This chat does not work through the SVN mirror."); return; }
	std::vector<std::string> commits;
	if (!payload.contains("commits") || !ValidSvnMirrorCommitList(payload["commits"], commits) || commits.empty()) { cb->Failure(400, "Publishing needs the list of commits that was shown."); return; }
	// The approved identity is the list and the SVN path the dialog showed; the mirror checks both before writing.
	const nlohmann::json* svn_path_value = uam::nlohmann_json::FindStringField(payload, "svnPath");
	if (svn_path_value == nullptr || svn_path_value->get_ref<const std::string&>().size() > 4096) { cb->Failure(400, "Publishing needs the SVN path that was shown."); return; }
	const std::string svn_path = svn_path_value->get<std::string>();
	const std::string request_id = "svn-mirror-publish:" + chat->id;
	if (m_vcsRequestStops.contains(request_id)) { cb->Failure(409, "This chat is already publishing to SVN."); return; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { cb->Failure(429, "Wait for another repository request to finish."); return; }
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	// The stop only cancels reads before the first commit; a commit to SVN always runs to its end.
	const std::shared_ptr<std::stop_source> stop = std::make_shared<std::stop_source>();
	m_vcsRequestStops[request_id] = stop;
	if (!m_vcsUpdates) m_vcsUpdates = CefThread::CreateThread("uam-vcs-updates");
	if (!RunAsyncCefQuery(m_vcsUpdates ? m_vcsUpdates->GetTaskRunner() : nullptr, m_asyncLifetime, cb,
	        [data_root = m_app.data_root, chat = std::move(chat_snapshot), commits = std::move(commits), svn_path, stop]()
	        {
		        const uam::SvnGitMirrorRunner run = uam::CreateSvnGitMirrorRunner();
		        const SvnMirrorChat target = FindSvnMirrorChat(data_root, chat, run);
		        if (target.repository.empty()) return AsyncDisplaySuccess(nlohmann::json{{"ok", false}, {"error", "This chat does not work through the SVN mirror."}});
		        // The person's own Publish, from the dialog that listed these commits and the SVN path, is the approval
		        // (David, 2026-12-15).
		        uam::SvnGitPublishRequest request;
		        request.approval = {uam::SvnGitMirrorRequester::Person};
		        const uam::SvnGitPublishResult published = uam::PublishSvnGitMirrorChat({data_root, target.checkout, {}, stop->get_token()}, target.repository, chat.id, target.branch,
		            commits, svn_path, request, run);
		        nlohmann::json revisions = nlohmann::json::array();
		        for (const auto& [commit, revision] : published.published) revisions.push_back({{"commit", commit}, {"revision", revision}});
		        nlohmann::json reply = published.ok ? nlohmann::json{{"ok", true}} : SvnMirrorFailure(published, "Publishing to SVN failed; the diagnostic log has the reason.");
		        reply["published"] = std::move(revisions);
		        reply["changed"] = published.changed;
		        return AsyncDisplaySuccess(std::move(reply));
	        },
	        [this, browser, request_id, stop](AsyncCefResult& result)
	        {
		        const auto found = m_vcsRequestStops.find(request_id);
		        if (found != m_vcsRequestStops.end() && found->second == stop) m_vcsRequestStops.erase(found);
		        if (result.ok) uam::PushStateUpdateIfChanged(browser, m_app);
	        }))
		m_vcsRequestStops.erase(request_id);
}

std::string UamQueryHandler::SnapshotSourceUpdateRefusal(const ChatSession& chat) const
{
	const std::filesystem::path source = uam::paths::LocalIsolationSourcePath(chat);
	if (source.empty()) return {};
	for (const auto& [request_id, target] : m_vcsUpdateTargets)
		if (WorkspacesOverlap(m_app, chat, source, target)) return "The working copy this chat was copied from is being updated. Port changes back after the update finishes.";
	return {};
}

CefRefPtr<UamQueryHandler::Callback> UamQueryHandler::TrackVcsRequest(const std::string& request_id, std::shared_ptr<std::stop_source> stop, CefRefPtr<Callback> callback, const std::string_view busy)
{
	if (request_id.size() > kMaxVcsRequestIdBytes || m_vcsRequestStops.contains(request_id)) { callback->Failure(409, std::string(busy)); return nullptr; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { callback->Failure(429, "Wait for another repository request to finish."); return nullptr; }
	m_vcsRequestStops[request_id] = std::move(stop);
	return new SettledCallback(std::move(callback), [this, request_id]() { m_vcsRequestStops.erase(request_id); });
}

void UamQueryHandler::HandleCancelVcsRequest(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const auto request = m_vcsRequestStops.find(payload.value("requestId", ""));
	if (request != m_vcsRequestStops.end()) request->second->request_stop();
	cb->Success("{}");
}

void UamQueryHandler::HandleCommitVcsChanges(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr)
	{
		return;
	}
	if (ChatRuntimeBusy(m_app, chat->id))
	{
		cb->Failure(409, "Stop the active chat runtime before committing workspace changes.");
		return;
	}

	// A commit mutates the working copy: hold workspace retention and the per-chat operation guard until it settles.
	// DispatchAction already refuses chats that are inside another worktree operation.
	std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease = m_app.worktree_retention_gate.TryAcquireMutation();
	if (!lease) { cb->Failure(409, "Workspace cleanup is finishing; try again shortly."); return; }

	const std::vector<std::string> files = uam::nlohmann_json::StringArrayField(payload, "files");
	const std::string message = payload.value("message", "");
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	std::shared_ptr<void> remote_vcs_lease;
	if (!remote_vcs.Hold(remote_vcs_lease)) { cb->Failure(409, kRemoteHelperSetupRunning); return; }
	uam::AppState* live_app = &m_app;
	const std::string chat_id = chat->id;
	m_app.worktree_operation_chat_ids.insert(chat_id);
	if (!RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, message, remote_vcs, files, lease, remote_vcs_lease]() mutable
	                 {
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 const uam::VcsCommitResult result = uam::VcsCommitService().Commit(snapshot, chat, type, message, files);
		                 if (!result.ok) return AsyncFailure(400, FailureDetailOrFallback(result.error, "Failed to commit changes."));
		                 return AsyncDisplaySuccess(SerializeVcsCommitResult(result));
	                 },
	                 [live_app, browser, chat_id](AsyncCefResult& result)
	                 {
		                 live_app->worktree_operation_chat_ids.erase(chat_id);
		                 if (result.ok) uam::PushStateUpdateIfChanged(browser, *live_app);
	                 }))
		m_app.worktree_operation_chat_ids.erase(chat_id);
}

void UamQueryHandler::HandleResolveVcsConflict(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	if (chat->imported_read_only) { cb->Failure(409, "This chat's workspace is read-only."); return; }
	if (ChatRuntimeBusy(m_app, chat->id)) { cb->Failure(409, "Stop the active chat runtime before resolving a conflict."); return; }
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	// Keeping one side rewrites the file, so chats sharing the working copy are refused or fenced as for an update.
	std::vector<std::string> fenced;
	if (const std::string refusal = FenceWorkingCopySharers(m_app, *chat, VcsWriteTarget(m_app, *chat, type), "resolving a conflict", fenced); !refusal.empty()) { cb->Failure(409, refusal); return; }
	// It holds the same retention lease as a commit.
	std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease = m_app.worktree_retention_gate.TryAcquireMutation();
	if (!lease) { cb->Failure(409, "Workspace cleanup is finishing. Try again shortly."); return; }
	const std::string path = payload.value("path", "");
	const std::string accept = payload.value("accept", "");
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	std::shared_ptr<void> remote_vcs_lease;
	if (!remote_vcs.Hold(remote_vcs_lease)) { cb->Failure(409, kRemoteHelperSetupRunning); return; }
	uam::AppState* live_app = &m_app;
	for (const std::string& id : fenced) m_app.worktree_operation_chat_ids.insert(id);
	if (!RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, path, accept, remote_vcs, lease, remote_vcs_lease]() mutable
	                 {
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 const uam::VcsResolveResult result = uam::VcsCommitService().Resolve(snapshot, chat, type, path, accept);
		                 if (!result.ok) return AsyncFailure(400, FailureDetailOrFallback(result.error, "Failed to resolve the conflict."));
		                 return AsyncDisplaySuccess(nlohmann::json{{"ok", true}, {"output", result.output}});
	                 },
	                 [live_app, browser, fenced](AsyncCefResult& result)
	                 {
		                 for (const std::string& id : fenced) live_app->worktree_operation_chat_ids.erase(id);
		                 if (result.ok) uam::PushStateUpdateIfChanged(browser, *live_app);
	                 }))
		for (const std::string& id : fenced) m_app.worktree_operation_chat_ids.erase(id);
}

void UamQueryHandler::HandleMergeVcsBranch(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr) return;
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	if (const std::string refusal = uam::VcsMergeRefusal(m_app, *chat, type); !refusal.empty()) { cb->Failure(409, refusal); return; }
	uam::VcsMergeRequest request;
	using Kind = uam::VcsMergeRequest::Kind;
	request.kind = payload.value("abort", false) ? Kind::Abort : payload.value("commit", false) ? Kind::Commit : payload.value("sources", false) ? Kind::Sources : payload.value("preview", false) ? Kind::Preview : Kind::Merge;
	request.branch = payload.value("branch", "");
	request.message = payload.value("message", "");
	request.revision = payload.value("revision", "");
	const std::string_view step = request.kind == Kind::Abort ? "aborting a merge" : request.kind == Kind::Commit ? "committing a merge" : request.kind == Kind::Merge ? "merging" : "previewing a merge";
	// The stop is always registered so quitting ends git; a merge without a request id gets its own key.
	std::string request_id = payload.value("requestId", "");
	if (request_id.empty()) request_id = "merge:" + chat->id;
	if (request_id.size() > kMaxVcsRequestIdBytes || m_vcsRequestStops.contains(request_id)) { cb->Failure(409, "A merge step is already running for this chat."); return; }
	if (m_vcsRequestStops.size() >= kMaxVcsRequestsInFlight) { cb->Failure(429, "Wait for another repository request to finish."); return; }
	// A merge, its abort or its commit rewrites the working copy's files, so chats sharing it are refused or fenced as for an update.
	std::vector<std::string> fenced;
	if (const std::string refusal = FenceWorkingCopySharers(m_app, *chat, uam::paths::ResolveWorkspaceRootPath(m_app, *chat), step, fenced); !refusal.empty()) { cb->Failure(409, refusal); return; }
	std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease = m_app.worktree_retention_gate.TryAcquireMutation();
	if (!lease) { cb->Failure(409, "Workspace cleanup is finishing. Try again shortly."); return; }
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);
	std::shared_ptr<void> remote_vcs_lease;
	if (!remote_vcs.Hold(remote_vcs_lease)) { cb->Failure(409, kRemoteHelperSetupRunning); return; }
	const std::shared_ptr<std::stop_source> stop = std::make_shared<std::stop_source>();
	m_vcsRequestStops[request_id] = stop;
	for (const std::string& id : fenced) m_app.worktree_operation_chat_ids.insert(id);
	// A merge can take minutes on a large repository, so like an update it gets its own thread rather than a shared slow-query lane.
	if (!m_vcsMerges) m_vcsMerges = CefThread::CreateThread("uam-vcs-merges");
	if (!RunAsyncCefQuery(m_vcsMerges ? m_vcsMerges->GetTaskRunner() : nullptr, m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, request, request_id, stop, remote_vcs, lease, remote_vcs_lease]() mutable
	                 {
		                 if (stop->stop_requested()) return AsyncFailure(499, "Canceled.");
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 const uam::VcsMergeResult result = uam::VcsCommitService().RunMerge(snapshot, chat, type, request, stop->get_token());
		                 // Outcome only: branch names, messages and conflicted paths stay out of the log.
		                 using Kind = uam::VcsMergeRequest::Kind;
		                 const char* name = request.kind == Kind::Abort ? "Merge abort" : request.kind == Kind::Commit ? "Merge commit" : request.kind == Kind::Preview ? "Merge preview" : request.kind == Kind::Sources ? "Merge sources" : "Merge";
		                 // Listing sources is a read the dialog repeats; only the steps that change or preview the working copy are logged.
		                 if (request.kind != Kind::Sources)
			                 uam::diagnostics::Write(std::string("[vcs] ") + name + (!result.ok ? " failed." : result.conflicts ? " found conflicts in " + std::to_string(result.conflicted_files.size()) + " file(s)."
			                     : request.kind == Kind::Preview ? " finished (" + std::to_string(result.previewed.size()) + " paths)." : " finished."));
		                 // Refused for want of an update: the panel offers that update, which is otherwise off while a merge waits.
		                 if (result.update_needed) return AsyncDisplaySuccess(WithOptionalRequestId(nlohmann::json{{"ok", false}, {"error", result.error}, {"updateNeeded", true}}, request_id));
		                 if (!result.ok) return AsyncFailure(400, FailureDetailOrFallback(result.error, "The merge step failed."));
		                 nlohmann::json sources = nlohmann::json::array();
		                 for (const uam::VcsMergeSource& source : result.sources)
			                 sources.push_back({{"path", source.path}, {"reintegrate", source.reintegrate}, {"eligible", source.eligible}, {"blocked", source.blocked}});
		                 nlohmann::json previewed = nlohmann::json::array();
		                 for (const uam::VcsHistoryPath& row : result.previewed) previewed.push_back({{"action", row.action}, {"path", row.path}});
		                 return AsyncDisplaySuccess(WithOptionalRequestId(nlohmann::json{{"ok", true}, {"conflicts", result.conflicts}, {"upToDate", result.up_to_date}, {"conflictedFiles", result.conflicted_files}, {"remainingFiles", result.remaining_files}, {"revision", result.revision}, {"output", result.output},
		                     {"target", result.target}, {"sources", std::move(sources)}, {"previewed", std::move(previewed)}, {"skipped", result.skipped}, {"revisionsLeft", result.revisions_left}}, request_id));
	                 },
	                 [this, browser, fenced, request_id, stop](AsyncCefResult& result)
	                 {
		                 for (const std::string& id : fenced) m_app.worktree_operation_chat_ids.erase(id);
		                 const auto found = m_vcsRequestStops.find(request_id);
		                 if (found != m_vcsRequestStops.end() && found->second == stop) m_vcsRequestStops.erase(found);
		                 if (result.ok) uam::PushStateUpdateIfChanged(browser, m_app);
	                 }))
	{
		for (const std::string& id : fenced) m_app.worktree_operation_chat_ids.erase(id);
		m_vcsRequestStops.erase(request_id);
	}
}

void UamQueryHandler::HandleGenerateVcsCommitMessage(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
#if UAM_ENABLE_VCS_ADAPTERS
	if (RefuseAdapterWrite(payload, cb)) return;
#endif
	const ChatSession* chat = FindPayloadChatOrFail(m_app, payload, cb);
	if (chat == nullptr)
	{
		return;
	}

	std::vector<std::string> files = uam::nlohmann_json::StringArrayField(payload, "files");
	const uam::VcsType type = uam::VcsTypeFromString(payload.value("vcsType", "git"));
	const std::string request_id = payload.value("requestId", "");
	ChatSession chat_snapshot = uam::CaptureVcsChatContext(*chat);
	ReadOnlyAppSnapshotInputs snapshot_inputs = CaptureReadOnlyAppSnapshotInputs(m_app);
	const RemoteVcsQueuedWork remote_vcs = QueueRemoteVcsWork(m_app, chat->execution_host_id);

	RunAsyncCefQuery(SlowQueryRunner(*chat), m_asyncLifetime, cb,
	                 [snapshot_inputs = std::move(snapshot_inputs), chat = std::move(chat_snapshot), type, files = std::move(files), request_id, remote_vcs]() mutable
	                 {
		                 std::shared_ptr<void> remote_vcs_lease;
		                 if (!remote_vcs.Hold(remote_vcs_lease)) return AsyncFailure(409, kRemoteHelperSetupRunning);
		                 const uam::remote::ScopedRunnerQueuedWork queued(remote_vcs.queued_at);
		                 uam::AppState snapshot = BuildReadOnlyAppSnapshot(std::move(snapshot_inputs));
		                 const uam::VcsCommitMessageSuggestion suggestion = uam::VcsCommitService().GenerateMessage(snapshot, chat, type, files);
		                 if (!suggestion.ok)
		                 {
			                 return AsyncFailure(400, FailureDetailOrFallback(suggestion.error, "Failed to generate commit message."));
		                 }

		                 return AsyncDisplaySuccess(WithOptionalRequestId(
		                     nlohmann::json{
		                         {"title", suggestion.title},
		                         {"description", suggestion.description},
		                     },
		                     request_id));
	                 });
}

void UamQueryHandler::HandleGetWorkspaceVcsContext(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string folder_id(uam::nlohmann_json::TrimmedStringViewOrEmpty(payload, "folderId"));
	const ChatFolder* folder = ChatDomainService().FindFolderById(m_app, folder_id);
	if (!folder || folder->directory.empty())
	{ cb->Failure(400, "Choose an existing workspace folder."); return; }
	if (!folder->execution_host_id.empty() && folder->execution_host_id != "local")
	{ cb->Failure(400, "Local repository context requires a local workspace."); return; }
	std::shared_ptr<void> slot = uam::AcquireWorkspaceVcsContextSlot(m_pendingWorkspaceVcsContexts);
	if (!slot) { cb->Failure(429, "Repository context is busy; try again shortly."); return; }
	const std::string directory = folder->directory;
	const std::string host = folder->execution_host_id;
	const std::filesystem::path root = m_app.data_root;
	// Only what decides which system is read, not the whole settings.
	AppSettings settings;
	settings.git_enabled = m_app.settings.git_enabled;
	settings.svn_enabled = m_app.settings.svn_enabled;
	settings.vcs_workspace_choices = m_app.settings.vcs_workspace_choices;
	settings.svn_git_mirror_workspaces = m_app.settings.svn_git_mirror_workspaces;
	RunAsyncCefQuery(SlowQueryRunner(directory), m_asyncLifetime, cb,
	    [directory, settings, slot = std::move(slot)]() mutable
	    {
		    const std::shared_ptr<void> active_slot = std::move(slot);
		    const uam::WorkspaceVcsContext context = uam::ReadWorkspaceVcsContext(uam::paths::PathFromUtf8(directory), settings);
		    if (!context.error.empty()) return AsyncFailure(409, context.error);
		    nlohmann::json branches = nlohmann::json::array();
		    for (const uam::WorkspaceGitBranch& branch : context.local_branches)
			    branches.push_back({{"name", branch.name}, {"commit", branch.commit}});
		    nlohmann::json reply = {{"vcs", context.vcs}, {"currentBranch", context.current_branch},
		        {"currentCommit", context.current_commit}, {"detached", context.detached},
		        {"localBranches", std::move(branches)}, {"checkoutUrl", context.checkout_url}, {"revision", context.revision}};
		    if (context.conflict) reply["conflict"] = SerializeVcsConflict(*context.conflict);
		    return AsyncDisplaySuccess(std::move(reply));
	    },
	    [this, folder_id, directory, host, root, settings](AsyncCefResult& result)
	    {
		    const ChatFolder* current = ChatDomainService().FindFolderById(m_app, folder_id);
		    if (!current || m_app.data_root != root ||
		        current->directory != directory || current->execution_host_id != host ||
		        m_app.settings.git_enabled != settings.git_enabled || m_app.settings.svn_enabled != settings.svn_enabled ||
		        m_app.settings.vcs_workspace_choices != settings.vcs_workspace_choices || m_app.settings.svn_git_mirror_workspaces != settings.svn_git_mirror_workspaces)
			    result = AsyncFailure(409, "The workspace changed while its repository context was loading.");
	    });
}
