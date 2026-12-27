#include "cef/uam_query_handler.h"
#include "cef/uam_query_handler_async.h"
#include "cef/uam_query_handler_internal.h"

#include "app/chat_domain_service.h"
#include "app/chat_lifecycle_service.h"
#include "app/persistence_coordinator.h"
#include "app/runtime_orchestration_services.h"
#include "cef/cef_push.h"
#include "cef/state_serializer.h"
#include "common/chat/chat_folder_store.h"
#include "common/config/execution_host_config.h"
#include "common/paths/workspace_root.h"
#include "common/provider/provider_runtime.h"
#include "common/provider/provider_ids.h"
#include "common/platform/platform_services.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/time_utils.h"
#include "remote/runner_client.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------
// Folder handlers (create, rename, delete, toggle, browse)
// ---------------------------------------------------------------------------

using namespace uam::query_handler_internal;

namespace
{
	int FolderFailureCode(const std::string& status_line)
	{
		if (uam::strings::ContainsAny(status_line, {"no longer exists", "not found"}))
		{
			return 404;
		}

		return 400;
	}

	nlohmann::json RecoveryChatJson(const uam::WorkspaceFolderRecoveryChat& chat)
	{
		return {
		    {"id", chat.id},
		    {"title", chat.title},
		    {"directory", chat.directory},
		    {"executionHostId", chat.execution_host_id},
		    {"reason", chat.reason},
		};
	}

	nlohmann::json RecoveryPreviewJson(const uam::WorkspaceFolderRecoveryPreview& preview)
	{
		nlohmann::json groups = nlohmann::json::array();
		for (const uam::WorkspaceFolderRecoveryGroup& group : preview.groups)
		{
			groups.push_back({
			    {"title", group.title},
			    {"directory", group.directory},
			    {"executionHostId", group.execution_host_id},
			    {"existingFolderId", group.existing_folder_id},
			    {"chatIds", group.chat_ids},
			});
		}
		const auto chats_json = [](const std::vector<uam::WorkspaceFolderRecoveryChat>& chats)
		{
			nlohmann::json result = nlohmann::json::array();
			for (const uam::WorkspaceFolderRecoveryChat& chat : chats) result.push_back(RecoveryChatJson(chat));
			return result;
		};
		return {
		    {"groups", std::move(groups)},
		    {"missing", chats_json(preview.missing)},
		    {"unavailable", chats_json(preview.unavailable)},
		    {"noLocation", chats_json(preview.no_location)},
		};
	}
} // namespace

void UamQueryHandler::HandleCreateFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string title = payload.value("title", "New Folder");
	const std::string directory = payload.value("directory", "");
	const std::string execution_host_id = payload.value("executionHostId", "local");
	std::string created_folder_id;

	if (!CreateFolder(m_app, title, directory, &created_folder_id, execution_host_id))
	{
		cb->Failure(400, m_app.status_line);
		return;
	}

	uam::PushStateUpdateIfChanged(browser, m_app);
	ChatFolder* folder = ChatDomainService().FindFolderById(m_app, created_folder_id);
	if (folder == nullptr)
	{
		cb->Success("{}");
		return;
	}

	cb->Success(uam::StateSerializer::SerializeFolder(*folder).dump());
}

void UamQueryHandler::HandleRenameFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string folder_id = payload.value("folderId", "");
	const std::string title = payload.value("title", "");
	const std::string directory = payload.value("directory", "");

	const ChatFolder* existing = ChatDomainService().FindFolderById(m_app, folder_id);
	if (existing != nullptr && !uam::paths::IsControllerLocalWorkspace(*existing) && directory != existing->directory)
	{
		const ExecutionHost* host = uam::execution_hosts::Find(m_app.settings.execution_hosts, existing->execution_host_id);
		if (host == nullptr) { cb->Failure(404, "The workspace's SSH host no longer exists."); return; }
		if (!uam::execution_hosts::IsAbsoluteRemotePath(host->platform, directory) || directory.size() > 4096)
		{ cb->Failure(400, "Choose an absolute directory on this SSH host."); return; }
		const ExecutionHost observed_host = *host;
		const ChatFolder observed_folder = *existing;
		(void)uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb,
		    [observed_host, directory]()
		    {
			    std::string error;
			    return uam::remote::ValidateRemoteWorkspaceDirectory(PlatformServicesFactory::Instance().process_service,
			        observed_host, uam::paths::PathFromUtf8(directory), &error)
			        ? uam::query_handler_async::AsyncSuccess({}) : uam::query_handler_async::AsyncFailure(502, error);
		    },
		    [this, browser, observed_host, observed_folder, title, directory](uam::query_handler_async::AsyncCefResult& response)
		    {
			    if (!response.ok) return;
			    const ChatFolder* folder = ChatDomainService().FindFolderById(m_app, observed_folder.id);
			    const ExecutionHost* host = uam::execution_hosts::Find(m_app.settings.execution_hosts, observed_host.id);
			    if (folder == nullptr || host == nullptr || !uam::execution_hosts::SameConnection(*host, observed_host) || folder->execution_host_id != observed_folder.execution_host_id || folder->directory != observed_folder.directory || folder->title != observed_folder.title)
			    { response = uam::query_handler_async::AsyncFailure(409, "The SSH workspace changed while its destination was being checked."); return; }
			    if (!RenameFolderById(m_app, observed_folder.id, title, directory))
			    { response = uam::query_handler_async::AsyncFailure(FolderFailureCode(m_app.status_line), m_app.status_line); return; }
			    uam::PushStateUpdateIfChanged(browser, m_app);
		    });
		return;
	}

	if (!RenameFolderById(m_app, folder_id, title, directory))
	{
		cb->Failure(FolderFailureCode(m_app.status_line), m_app.status_line);
		return;
	}

	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success("{}");
}

void UamQueryHandler::HandleDeleteFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	StartWorkspaceDeletion(browser, {payload.value("folderId", "")}, cb);
}

void UamQueryHandler::HandleDeleteFolders(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const auto ids = payload.find("folderIds");
	if (ids == payload.end() || !ids->is_array() || ids->empty() ||
	    !std::ranges::all_of(*ids, [](const nlohmann::json& id) { return id.is_string(); }))
	{
		cb->Failure(400, "Workspace ids are required.");
		return;
	}
	StartWorkspaceDeletion(browser, ids->get<std::vector<std::string>>(), cb);
}

void UamQueryHandler::HandleRetryPendingDeletion(CefRefPtr<CefBrowser> browser, const nlohmann::json&, CefRefPtr<Callback> cb)
{
	if (HasActiveDeletionHistoryLoad())
	{
		cb->Failure(409, "Wait for native history loading to finish.");
		return;
	}
	const std::shared_ptr<uam::WorkspaceDeletionTask> task = std::make_shared<uam::WorkspaceDeletionTask>();
	if (!uam::PreparePendingDeletionRetry(m_app, *task))
	{
		if (m_app.pending_deletion)
		{
			cb->Failure(409, m_app.status_line);
			return;
		}
		uam::PushStateUpdateIfChanged(browser, m_app);
		cb->Success("{}");
		return;
	}
	StartPreparedDeletion(browser, task, true, cb);
}

bool UamQueryHandler::HasActiveDeletionHistoryLoad() const
{
	return m_app.native_chat_load_task.running ||
	       std::ranges::any_of(m_app.native_chat_load_tasks, [](const auto& entry) { return entry.second.running; });
}

bool UamQueryHandler::CreatesChatInKeptWorkspace(const nlohmann::json& payload) const
{
	const std::shared_ptr<uam::WorkspaceDeletionTask> task = m_workspaceDeletionTask.lock();
	const std::string folder_id = uam::strings::Trim(payload.value("folderId", ""));
	return task && !folder_id.empty() && payload.value("routingMode", "explicit") == "explicit" &&
	       std::ranges::find(task->folder_ids, folder_id) == task->folder_ids.end();
}

void UamQueryHandler::StartWorkspaceDeletion(CefRefPtr<CefBrowser> browser, const std::vector<std::string>& folder_ids, CefRefPtr<Callback> cb)
{
	if (HasActiveDeletionHistoryLoad())
	{
		cb->Failure(409, "Wait for native history loading to finish.");
		return;
	}
	const std::shared_ptr<uam::WorkspaceDeletionTask> task = std::make_shared<uam::WorkspaceDeletionTask>();
	if (!uam::PrepareWorkspaceDeletionBatch(m_app, folder_ids, *task))
	{
		cb->Failure(FolderFailureCode(m_app.status_line), m_app.status_line);
		return;
	}
	StartPreparedDeletion(browser, task, false, cb);
}

void UamQueryHandler::StartChatDeletion(CefRefPtr<CefBrowser> browser, const std::vector<std::string>& chat_ids, bool single_chat, CefRefPtr<Callback> cb)
{
	if (HasActiveDeletionHistoryLoad())
	{
		cb->Failure(409, "Wait for native history loading to finish.");
		return;
	}
	const std::shared_ptr<uam::WorkspaceDeletionTask> task = std::make_shared<uam::WorkspaceDeletionTask>();
	if (!uam::PrepareChatDeletionBatch(m_app, chat_ids, *task))
	{
		cb->Failure(409, m_app.status_line);
		return;
	}
	StartPreparedDeletion(browser, task, single_chat, cb);
}

/// <summary>One running deletion, shared by its steps on the deletion thread and on the UI thread.</summary>
struct UamQueryHandler::DeletionRun
{
	CefRefPtr<CefBrowser> browser;
	std::shared_ptr<uam::WorkspaceDeletionTask> task;
	bool single_chat = false;
	/// <summary>Answered once, at the commit or when the deletion stops before it.</summary>
	CefRefPtr<Callback> reply;
	/// <summary>Worktree cleanup waits until the deletion is over, also after its request was answered.</summary>
	std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease;

	void Succeed(const std::string& body)
	{
		if (const CefRefPtr<Callback> callback = std::exchange(reply, nullptr)) callback->Success(body);
	}
	void Fail(int status, const std::string& error)
	{
		if (const CefRefPtr<Callback> callback = std::exchange(reply, nullptr)) callback->Failure(status, error);
	}
};

bool UamQueryHandler::StartPreparedDeletion(CefRefPtr<CefBrowser> browser,
                                             std::shared_ptr<uam::WorkspaceDeletionTask> task,
                                             bool single_chat,
                                             CefRefPtr<Callback> cb)
{
	const std::shared_ptr<DeletionRun> run = std::make_shared<DeletionRun>(DeletionRun{browser, task, single_chat, cb, m_app.worktree_retention_gate.TryAcquireMutation()});
	std::string refusal;
	if (m_workspaceDeletionPending) refusal = "Wait for workspace deletion to finish.";
	else if (HasActiveDeletionHistoryLoad()) refusal = "Wait for native history loading to finish.";
	else if (!run->lease) refusal = "Workspace cleanup is finishing; try again shortly.";
	else if (std::ranges::any_of(task->deleted_ids, [this](const std::string& id) { return m_nativeHistoryRequests.contains(id); }))
		refusal = task->deleting_chats ? "Wait for chat history to finish loading." : "Wait for workspace history to finish loading.";
	if (!refusal.empty())
	{
		uam::RestoreDeletionTranscripts(m_app, *task);
		run->Fail(409, refusal);
		return false;
	}
	m_workspaceDeletionPending = true;
	m_workspaceDeletionTask = task;
	m_app.worktree_operation_chat_ids.insert(task->deleted_ids.begin(), task->deleted_ids.end());
	// Side-chat cleanup nobody is waiting for shows no progress.
	if (cb) m_app.deletion_progress = uam::DeletionProgress{0, task->deleted_ids.size() + task->folder_ids.size(), {}};
	if (m_app.pending_deletion) m_app.pending_deletion->retrying = true;
	uam::PushStateUpdateIfChanged(browser, m_app);
	const std::weak_ptr<void> lifetime = m_asyncLifetime;
	const std::weak_ptr<uam::WorkspaceDeletionTask> weak_task = task;
	if (cb) task->progress = [this, browser, lifetime, weak_task, last_push = std::chrono::steady_clock::time_point{}](std::size_t completed, std::size_t total, const std::string& label) mutable
	{
		const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
		if (completed != total && now - last_push < std::chrono::milliseconds(250)) return;
		last_push = now;
		(void)CefPostTask(TID_UI, new uam::query_handler_async::CefQueryCallbackTask(lifetime, nullptr,
		    uam::query_handler_async::AsyncSuccess({}),
		    [this, browser, weak_task, completed, total, label](uam::query_handler_async::AsyncCefResult&)
		    {
			    const std::shared_ptr<uam::WorkspaceDeletionTask> current = weak_task.lock();
			    if (!current || m_workspaceDeletionTask.lock() != current || m_app.data_root != current->snapshot.data_root) return;
			    m_app.deletion_progress = uam::DeletionProgress{completed, total, label};
			    uam::PushStateUpdateIfChanged(browser, m_app);
		    }));
	};
	RunDeletionStep(run, [task]()
	{
		if (!uam::StageWorkspaceDeletion(*task)) return uam::query_handler_async::AsyncFailure(500, task->snapshot.status_line);
		(void)uam::RecordDeletionOwnership(*task);
		return uam::query_handler_async::AsyncSuccess({});
	});
	return true;
}

void UamQueryHandler::RunDeletionStep(const std::shared_ptr<DeletionRun>& run, std::function<uam::query_handler_async::AsyncCefResult()> work)
{
	// Its own thread: deleting a large workspace must not hold up history reads or other requests.
	if (!m_deletionWork) m_deletionWork = CefThread::CreateThread("uam-deletion");
	// Committed cleanup owns its lifetime even if the bridge closes.
	const std::weak_ptr<void> lifetime = m_asyncLifetime;
	const std::weak_ptr<void> work_lifetime = run->task->committed ? std::weak_ptr<void>(run->task) : lifetime;
	const bool queued = uam::query_handler_async::RunAsyncCefQuery(m_deletionWork ? m_deletionWork->GetTaskRunner() : nullptr, work_lifetime, nullptr, std::move(work),
	    [this, run, lifetime](uam::query_handler_async::AsyncCefResult& result)
	    {
		    if (lifetime.expired()) return;
		    // Every exit, including an exception, releases the deletion lock unless another step was started.
		    try { AdvanceDeletion(run, result); }
		    catch (const std::exception& error) { EndDeletion(run, 500, error.what()); }
		    catch (...) { EndDeletion(run, 500, "Async bridge completion failed."); }
	    }, TID_FILE_BACKGROUND);
	if (!queued) EndDeletion(run, 503, "The background task queue is unavailable.");
}

void UamQueryHandler::AdvanceDeletion(const std::shared_ptr<DeletionRun>& run, const uam::query_handler_async::AsyncCefResult& worked)
{
	const std::shared_ptr<uam::WorkspaceDeletionTask> task = run->task;
	if (m_workspaceDeletionTask.lock() != task || m_app.data_root != task->snapshot.data_root)
	{
		EndDeletion(run, 409, "The deletion changed before it finished, so its recovery data was kept.");
		return;
	}
	const auto clean_up = [this, &run, &task]()
	{
		RunDeletionStep(run, [task]()
		{
			const bool completed = uam::CleanupWorkspaceDeletion(*task);
			if (!uam::NeedsRelinkedTranscripts(*task))
			{
				task->snapshot.chats = {};
				task->ownership = {};
			}
			return completed ? uam::query_handler_async::AsyncSuccess({}) : uam::query_handler_async::AsyncFailure(500, task->snapshot.status_line);
		});
	};
	if (uam::NeedsRelinkedTranscripts(*task))
	{
		uam::SupplyRelinkedTranscripts(m_app, *task);
		clean_up();
		return;
	}
	if (task->committed)
	{
		// The items are deleted for the user either way; files that stayed behind become a notice with another try.
		m_app.status_line = task->snapshot.status_line;
		uam::PublishDeletionOutcome(m_app, *task, worked.ok);
		EndDeletion(run);
		return;
	}
	if (!worked.ok)
	{
		EndDeletion(run, worked.status, worked.error);
		return;
	}
	const std::string open_chat_id = ChatDomainService().SelectedChatId(m_app);
	const uam::DeletionCommitStep step = uam::AdvanceDeletionCommit(m_app, *task);
	if (step == uam::DeletionCommitStep::RecordOwnership)
	{
		RunDeletionStep(run, [task]()
		{
			(void)uam::RecordDeletionOwnership(*task);
			return uam::query_handler_async::AsyncSuccess({});
		});
		return;
	}
	if (step == uam::DeletionCommitStep::Rejected)
	{
		EndDeletion(run, 500, m_app.status_line);
		return;
	}
	uam::PushStateUpdateIfChanged(run->browser, m_app);
	if (run->single_chat) run->Succeed("{}");
	else
	{
		const std::string selected_id = ChatDomainService().SelectedChatId(m_app);
		nlohmann::json rejected = nlohmann::json::array();
		for (const uam::DeletionRejection& item : task->rejected) rejected.push_back({{"id", item.id}, {"error", item.error}});
		run->Succeed(nlohmann::json{
		    {"deletedChatIds", task->deleted_ids},
		    {"deletedFolderIds", task->folder_ids},
		    {"rejected", rejected},
		    {"selectedChatId", selected_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(selected_id)}}.dump());
	}
	// The next start reopens the chat named on disk, which must not be a deleted one.
	if (task->deleted_ids.contains(open_chat_id)) (void)PersistenceCoordinator().SaveSettings(m_app);
	clean_up();
}

void UamQueryHandler::EndDeletion(const std::shared_ptr<DeletionRun>& run, int status, const std::string& error)
{
	const std::shared_ptr<uam::WorkspaceDeletionTask>& task = run->task;
	if (m_workspaceDeletionTask.lock() == task)
	{
		// A rejected commit keeps its record for another try: its chats stay fenced until then, also when that try fails
		// before it reaches them. The app-wide lock itself is released on every path.
		if (m_app.data_root == task->snapshot.data_root)
		{
			if (!task->committed) uam::RestoreDeletionTranscripts(m_app, *task);
			uam::SettleStoppedDeletion(m_app, *task);
			for (const std::string& id : task->deleted_ids)
				if (!m_app.pending_deletion || !m_app.pending_deletion->open_chat_ids.contains(id)) m_app.worktree_operation_chat_ids.erase(id);
		}
		if (m_app.pending_deletion) m_app.pending_deletion->retrying = false;
		m_workspaceDeletionTask.reset();
		m_workspaceDeletionPending = false;
		m_app.deletion_progress.reset();
		uam::PushStateUpdateIfChanged(run->browser, m_app);
	}
	run->lease.reset();
	if (!error.empty() && !run->reply) uam::diagnostics::Write("[deletion] A deletion in the background stopped: " + error);
	run->Fail(status, error);
	// The first of these starts now and takes the lock; the others wait behind it again.
	for (QueuedDeletion& queued : std::exchange(m_queuedDeletions, {}))
		(void)DispatchAction(queued.action, queued.browser, queued.payload, queued.reply);
}

void UamQueryHandler::HandleToggleFolder(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	(void)browser;
	const std::string folder_id = payload.value("folderId", "");
	ChatFolder* folder = ChatDomainService().FindFolderById(m_app, folder_id);
	if (!folder)
	{
		cb->Failure(404, "Folder not found.");
		return;
	}

	folder->collapsed = !folder->collapsed;

	if (!ChatFolderStore::Save(m_app.data_root, m_app.folders))
	{
		folder->collapsed = !folder->collapsed;
		cb->Failure(500, "Failed to persist folder state.");
		return;
	}

	cb->Success("{}");
}

void UamQueryHandler::HandleBrowseFolderDirectory(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string current_value = payload.value("currentValue", "");
	const std::filesystem::path initial_path = PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(current_value);

	std::string selected_path;
	std::string error;
	if (!PlatformServicesFactory::Instance().file_dialog_service.BrowsePath(
	    payload.value("application", false) ? PlatformPathBrowseTarget::File : PlatformPathBrowseTarget::Directory,
	    initial_path, &selected_path, &error))
	{
		if (!error.empty())
		{
			cb->Failure(500, error);
		}
		else
		{
			nlohmann::json result;
			result["selectedPath"] = "";
			cb->Success(result.dump());
		}
		return;
	}

	nlohmann::json result;
	result["selectedPath"] = selected_path;
	cb->Success(result.dump());
}

void UamQueryHandler::HandleReorderFolders(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const nlohmann::json* ordered_ids = uam::nlohmann_json::FindArrayField(payload, "folderIds");
	if (ordered_ids == nullptr)
	{
		cb->Failure(400, "folderIds must be an array.");
		return;
	}

	std::unordered_map<std::string, ChatFolder> folders_by_id;
	for (const ChatFolder& folder : m_app.folders)
	{
		folders_by_id.emplace(folder.id, folder);
	}
	std::unordered_set<std::string> added;
	std::vector<ChatFolder> reordered;
	reordered.reserve(m_app.folders.size());
	for (const nlohmann::json& value : *ordered_ids)
	{
		if (!value.is_string())
		{
			continue;
		}
		const std::string id = uam::strings::Trim(value.get<std::string>());
		const auto folder = folders_by_id.find(id);
		if (folder != folders_by_id.end() && added.insert(id).second)
		{
			reordered.push_back(folder->second);
		}
	}
	for (const ChatFolder& folder : m_app.folders)
	{
		if (added.insert(folder.id).second)
		{
			reordered.push_back(folder);
		}
	}

	if (!ChatFolderStore::Save(m_app.data_root, reordered))
	{
		cb->Failure(500, "Failed to persist folder order.");
		return;
	}
	m_app.folders = std::move(reordered);
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success("{}");
}

void UamQueryHandler::HandleRescanFolderChats(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string folder_id = uam::strings::Trim(payload.value("folderId", ""));
	if (ChatDomainService().FindFolderById(m_app, folder_id) == nullptr)
	{
		cb->Failure(404, "Folder not found.");
		return;
	}
	// Review the startup snapshot. This action never scans a provider or imports a chat.
	cb->Success(nlohmann::json{{"success", true}, {"reviewStartupImports", true}, {"folderId", folder_id}}.dump());
}

void UamQueryHandler::HandlePreviewUnsortedWorkspaceFolders(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& /*payload*/, CefRefPtr<Callback> cb)
{
	cb->Success(RecoveryPreviewJson(uam::PreviewUnsortedWorkspaceFolders(m_app)).dump());
}

void UamQueryHandler::HandleRebuildUnsortedWorkspaceFolders(CefRefPtr<CefBrowser> browser, const nlohmann::json& /*payload*/, CefRefPtr<Callback> cb)
{
	uam::WorkspaceFolderRecoveryResult result;
	if (!uam::RebuildUnsortedWorkspaceFolders(m_app, &result))
	{
		cb->Failure(409, m_app.status_line);
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success(nlohmann::json{
	                {"organizedChatCount", result.organized_chat_count},
	                {"createdFolderCount", result.created_folder_count},
	                {"reusedFolderCount", result.reused_folder_count},
	            }
	                .dump());
}
