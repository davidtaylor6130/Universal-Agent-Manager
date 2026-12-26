#include "cef/uam_query_handler.h"

#include "app/vcs_adapter_provider.h"
#include "app/vcs_adapter_registry.h"
#include "app/chat_domain_service.h"
#include "common/paths/workspace_root.h"
#include "common/platform/platform_services.h"
#include "cef/uam_query_handler_async.h"
#include "cef/uam_query_handler_internal.h"
#include "common/paths/path_utils.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <thread>
#include <utility>
#include <mutex>
#include <string>
#include <vector>

// Settings for external VCS adapters (#522). These desktop bridge actions are the only writers of the registry;
// nothing a repository, chat, agent or phone sends reaches them. None of them launches an adapter.
// Hashing reads every covered file, so each action runs on a worker with a copy of the data folder and workspace list.
namespace
{
	std::vector<std::filesystem::path> WorkspaceFolders(const uam::AppState& app)
	{
		std::vector<std::filesystem::path> workspaces;
		for (const ChatFolder& folder : app.folders)
			if (!folder.directory.empty()) workspaces.push_back(uam::paths::PathFromUtf8(folder.directory));
		return workspaces;
	}

	nlohmann::json RegistryView(const uam::vcs_adapter::Registry& registry, const std::vector<std::filesystem::path>& workspaces)
	{
		nlohmann::json adapters = nlohmann::json::array();
		for (const uam::vcs_adapter::AdapterRegistration& adapter : registry.adapters)
		{
			std::string problem = uam::vcs_adapter::ValidationError(adapter, workspaces);
			std::string fingerprint;
			if (problem.empty()) fingerprint = uam::vcs_adapter::DisplayFingerprint(adapter, problem);
			const bool allowed = problem.empty() && !adapter.approved_fingerprint.empty() && fingerprint == adapter.approved_fingerprint;
			if (problem.empty() && !allowed && !adapter.approved_fingerprint.empty()) problem = "The adapter's files changed since you allowed it. Review it again.";
			adapters.push_back({{"id", adapter.id}, {"name", adapter.name}, {"executable", adapter.executable}, {"arguments", adapter.arguments},
			    {"displayCommand", uam::vcs_adapter::DisplayCommand(adapter)},
			    {"folders", [&adapter]
			        {
				        nlohmann::json folders = nlohmann::json::array();
				        for (const std::filesystem::path& folder : uam::vcs_adapter::AdapterFolders(adapter)) folders.push_back(uam::paths::Utf8PathString(folder));
				        return folders;
			        }()},
			    {"fingerprint", fingerprint}, {"allowed", allowed}, {"problem", problem},
			    {"turnedOffWorkspaces", uam::vcs_adapter::TurnedOffWorkspaceCount(adapter.id)}});
		}
		return {{"adapters", std::move(adapters)}};
	}

	/// One load-change-save at a time, so two quick changes never overwrite each other.
	std::mutex& RegistryMutex()
	{
		static std::mutex mutex;
		return mutex;
	}

	using uam::query_handler_async::AsyncCefResult;
	using uam::query_handler_async::AsyncFailure;
	using uam::query_handler_async::AsyncSuccess;
	using uam::query_handler_async::RunAsyncCefQuery;
	using uam::query_handler_internal::FindPayloadChatOrFail;

	/// Loads the registry, applies `change` (which returns an HTTP status and error, or 0 to skip saving) and answers
	/// with the list.
	template <typename Change>
	AsyncCefResult UpdateRegistry(const std::filesystem::path& data_root, const std::vector<std::filesystem::path>& workspaces, Change change)
	{
		const std::lock_guard lock(RegistryMutex());
		uam::vcs_adapter::Registry registry;
		std::string error;
		if (!uam::vcs_adapter::Load(data_root, registry, &error)) return AsyncFailure(500, error);
		const auto [status, change_error] = change(registry);
		if (status >= 400) return AsyncFailure(status, change_error);
		if (status > 0 && !uam::vcs_adapter::Save(data_root, registry, &error)) return AsyncFailure(500, error);
		return AsyncSuccess(RegistryView(registry, workspaces));
	}

	std::string StringField(const nlohmann::json& payload, const char* name)
	{
		return payload.is_object() && payload.contains(name) && payload[name].is_string() ? payload[name].get<std::string>() : std::string{};
	}
} // namespace

void UamQueryHandler::HandleGetVcsAdapters(CefRefPtr<CefBrowser>, const nlohmann::json&, CefRefPtr<Callback> cb)
{
	uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb, [data_root = m_app.data_root, workspaces = WorkspaceFolders(m_app)]()
	{
		return UpdateRegistry(data_root, workspaces, [](uam::vcs_adapter::Registry&) { return std::pair<int, std::string>{0, {}}; });
	});
}

void UamQueryHandler::HandleAddVcsAdapter(CefRefPtr<CefBrowser>, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	uam::vcs_adapter::AdapterRegistration adapter;
	adapter.name = StringField(payload, "name");
	adapter.executable = StringField(payload, "executable");
	if (payload.is_object() && payload.contains("arguments"))
	{
		if (!payload["arguments"].is_array())
		{
			cb->Failure(400, "The adapter arguments are not valid.");
			return;
		}
		for (const nlohmann::json& argument : payload["arguments"])
		{
			if (!argument.is_string())
			{
				cb->Failure(400, "The adapter arguments are not valid.");
				return;
			}
			adapter.arguments.push_back(argument.get<std::string>());
		}
	}
	uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb, [data_root = m_app.data_root, workspaces = WorkspaceFolders(m_app), adapter = std::move(adapter)]()
	{
		return UpdateRegistry(data_root, workspaces, [&](uam::vcs_adapter::Registry& registry)
		{
			std::string error = uam::vcs_adapter::Add(registry, adapter, workspaces);
			return std::pair<int, std::string>{error.empty() ? 200 : 400, std::move(error)};
		});
	});
}

void UamQueryHandler::HandleApproveVcsAdapter(CefRefPtr<CefBrowser>, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	// The fingerprint names what the person was shown, so a change made elsewhere is never allowed unseen.
	uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb,
	    [data_root = m_app.data_root, workspaces = WorkspaceFolders(m_app), id = StringField(payload, "id"), shown = StringField(payload, "fingerprint")]()
	{
		return UpdateRegistry(data_root, workspaces, [&](uam::vcs_adapter::Registry& registry)
		{
			if (uam::vcs_adapter::Find(registry, id) == nullptr) return std::pair<int, std::string>{404, "This adapter is no longer registered."};
			std::string error = uam::vcs_adapter::Approve(registry, id, shown, workspaces);
			return std::pair<int, std::string>{error.empty() ? 200 : 409, std::move(error)};
		});
	});
}

void UamQueryHandler::HandleRemoveVcsAdapter(CefRefPtr<CefBrowser>, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb, [data_root = m_app.data_root, workspaces = WorkspaceFolders(m_app), id = StringField(payload, "id")]()
	{
		AsyncCefResult result = UpdateRegistry(data_root, workspaces, [&](uam::vcs_adapter::Registry& registry)
		{
			return uam::vcs_adapter::Remove(registry, id) ? std::pair<int, std::string>{200, {}} : std::pair<int, std::string>{404, "This adapter is no longer registered."};
		});
		// A removed adapter stops everywhere it runs. An adapter that ignores `shutdown` takes a few seconds per workspace,
		// so it stops on its own thread, never on this worker, which other file work shares; quitting still reaches it.
		if (result.ok) std::thread([id] { uam::vcs_adapter::ForgetAdapter(id); }).detach();
		return result;
	});
}

void UamQueryHandler::HandleTurnOnVcsAdapter(CefRefPtr<CefBrowser>, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb, [data_root = m_app.data_root, workspaces = WorkspaceFolders(m_app), id = StringField(payload, "id")]()
	{
		uam::vcs_adapter::TurnOnAdapter(id);
		return UpdateRegistry(data_root, workspaces, [](uam::vcs_adapter::Registry&) { return std::pair<int, std::string>{0, {}}; });
	});
}

// The commit panel's reads for an adapter. vcs_handlers.cpp hands a request here when it names `adapterId`; every
// writing request with one is refused there. Each read runs on the chat's slow-query runner, because a stuck adapter
// may hold its request for the protocol's 10 s limit.
namespace
{
	struct AdapterRequest
	{
		std::filesystem::path data_root;
		std::string adapter_id;
		std::filesystem::path workspace;
		/// Every registered workspace folder, for the launch check.
		std::vector<std::filesystem::path> workspaces;
		bool remote = false;
	};

	/// Fails the callback and returns false when the chat, its local workspace or the adapter id is missing. A remote
	/// chat is refused here, before any adapter is looked up, so it can never share a local workspace's adapter.
	bool CaptureAdapterRequest(uam::AppState& app, const nlohmann::json& payload, CefRefPtr<CefMessageRouterBrowserSide::Callback> cb, AdapterRequest& out)
	{
		const ChatSession* chat = FindPayloadChatOrFail(app, payload, cb);
		if (chat == nullptr) return false;
		out.adapter_id = StringField(payload, "adapterId");
		if (out.adapter_id.empty())
		{
			cb->Failure(400, "Choose a version-control system first.");
			return false;
		}
		if (!uam::paths::IsControllerLocalWorkspace(*chat))
		{
			cb->Failure(400, "VCS adapters run only on this computer for now.");
			return false;
		}
		out.data_root = app.data_root;
		out.workspaces = WorkspaceFolders(app);
		out.workspace = uam::paths::ResolveWorkspaceRootPath(app, *chat);
		if (out.workspace.empty())
		{
			cb->Failure(400, "This chat has no workspace folder.");
			return false;
		}
		out.remote = false;
		return true;
	}

	/// The status of a request during which the adapter stopped. The panel then shows its changes as unknown and the
	/// message as a notification; every other failure keeps its own status.
	constexpr int kAdapterStoppedStatus = 502;

	/// Runs `read` with the adapter for this request, attaching any notice lines it raised and the request id.
	template <typename Read>
	AsyncCefResult WithAdapter(const AdapterRequest& request, const std::string& request_id, Read read)
	{
		std::string error;
		const std::shared_ptr<uam::vcs_adapter::AdapterVcsProvider> provider =
		    uam::vcs_adapter::AdapterFor(request.data_root, request.adapter_id, request.workspace, request.remote, error, request.workspaces);
		if (!provider) return AsyncFailure(404, error);
		AsyncCefResult result = read(*provider);
		const std::vector<std::string> notices = provider->TakeNotices();
		if (result.ok)
		{
			nlohmann::json body = nlohmann::json::parse(result.body);
			if (!notices.empty()) body["notices"] = notices;
			if (!request_id.empty()) body["requestId"] = request_id;
			result.body = body.dump();
		}
		else if (!notices.empty())
		{
			result.error = notices.back();
			result.status = kAdapterStoppedStatus;
		}
		return result;
	}

	/// One lane per adapter and workspace, on its own thread rather than the slow-query runners Git and SVN reads use,
	/// so a hung adapter delays only its own requests, and nothing waits for it when UAM quits (each request returns
	/// at once once the provider is aborted at exit). One request runs at a time; a newer request of the same kind
	/// replaces one still waiting, which is answered as replaced.
	/// One request on a lane: run on the lane's thread, answered on the UI thread only while the handler still lives.
	struct LaneJob
	{
		std::weak_ptr<void> lifetime;
		CefRefPtr<CefMessageRouterBrowserSide::Callback> callback;
		std::function<AsyncCefResult()> run;
	};

	struct Lane
	{
		bool running = false;
		std::map<std::string, LaneJob> waiting;
	};

	/// Both never destroyed: a lane thread may still be finishing its adapter's request while the process exits.
	std::mutex& LanesMutex()
	{
		static auto* mutex = new std::mutex();
		return *mutex;
	}

	std::map<std::string, Lane>& Lanes()
	{
		static auto* lanes = new std::map<std::string, Lane>();
		return *lanes;
	}

	/// Answers on the UI thread, unless the handler has gone (UAM is quitting and CEF may already be shut down).
	void Answer(const LaneJob& job, AsyncCefResult result)
	{
		if (job.lifetime.expired()) return;
		(void)CefPostTask(TID_UI, new uam::query_handler_async::CefQueryCallbackTask(job.lifetime, job.callback, std::move(result)));
	}

	void RunJob(const LaneJob& job)
	{
		if (job.lifetime.expired()) return;
		AsyncCefResult result;
		try
		{
			result = job.run();
		}
		catch (const std::exception& ex)
		{
			result = AsyncFailure(500, ex.what());
		}
		catch (...)
		{
			result = AsyncFailure(500, "The request failed.");
		}
		Answer(job, std::move(result));
	}

	template <typename Worker>
	void RunOnAdapterLane(std::weak_ptr<void> lifetime, CefRefPtr<CefMessageRouterBrowserSide::Callback> cb, const AdapterRequest& request, std::string kind, Worker worker)
	{
		LaneJob job{lifetime, cb, std::move(worker)};
		const std::string key = uam::vcs_adapter::AdapterKey(request.adapter_id, request.workspace);
		std::optional<LaneJob> replaced;
		bool start = false;
		{
			const std::lock_guard lock(LanesMutex());
			Lane& lane = Lanes()[key];
			if (const auto found = lane.waiting.find(kind); found != lane.waiting.end()) replaced = found->second;
			lane.waiting[kind] = std::move(job);
			start = !std::exchange(lane.running, true);
		}
		if (replaced) Answer(*replaced, AsyncFailure(409, "A newer request replaced this one."));
		if (!start) return;
		std::thread([key]
		{
			for (;;)
			{
				LaneJob next;
				{
					const std::lock_guard lock(LanesMutex());
					Lane& lane = Lanes()[key];
					if (lane.waiting.empty())
					{
						lane.running = false;
						return;
					}
					next = std::move(lane.waiting.begin()->second);
					lane.waiting.erase(lane.waiting.begin());
				}
				RunJob(next);
			}
		}).detach();
	}

	nlohmann::json ChoicesJson(const std::filesystem::path& data_root, bool remote)
	{
		nlohmann::json choices = nlohmann::json::array();
		if (!remote)
			for (const uam::vcs_adapter::AdapterChoice& choice : uam::vcs_adapter::AdapterChoices(data_root)) choices.push_back({{"id", choice.id}, {"name", choice.name}});
		return choices;
	}
} // namespace

nlohmann::json VcsAdapterChoicesForStatus(const std::filesystem::path& data_root, bool remote)
{
	return ChoicesJson(data_root, remote);
}

void UamQueryHandler::HandleAdapterVcsStatus(const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	AdapterRequest request;
	if (!CaptureAdapterRequest(m_app, payload, cb, request)) return;
	const bool include_line_stats = payload.value("includeLineStats", false) == true;
	RunOnAdapterLane(m_asyncLifetime, cb, request, "status",
	    [request, include_line_stats, request_id = StringField(payload, "requestId")]()
	    {
		    return WithAdapter(request, request_id, [&](uam::vcs_adapter::AdapterVcsProvider& provider)
		    {
			    uam::VcsCommitStatus status;
			    provider.Status(include_line_stats, status);
			    const uam::vcs_adapter::AdapterHandshake declared = provider.Declaration();
			    nlohmann::json capabilities = nlohmann::json::array();
			    for (const uam::vcs::VcsCapability capability : declared.capabilities) capabilities.push_back(uam::vcs::VcsCapabilityId(capability));
			    // The adapter's buttons appear in the Open in menu, so they are offered like the built-in open-in actions.
			    if (status.available && !declared.actions.empty()) capabilities.push_back(uam::vcs::VcsCapabilityId(uam::vcs::VcsCapability::OpenIn));
			    nlohmann::json files = nlohmann::json::array();
			    for (const uam::VcsChangedFile& file : status.changed_files)
				    files.push_back({{"path", file.path}, {"status", file.status}, {"staged", false}, {"additions", file.additions}, {"deletions", file.deletions}, {"binary", file.binary}});
			    return AsyncSuccess({{"available", status.available}, {"vcsTypes", nlohmann::json::array()}, {"activeVcsType", "git"},
			        {"adapter", {{"id", request.adapter_id}, {"name", provider.Registration().name}}}, {"adapters", ChoicesJson(request.data_root, request.remote)},
			        {"workspaceDirectory", uam::paths::Utf8PathString(request.workspace)}, {"branchOrRevision", status.branch_or_revision},
			        {"changedFiles", std::move(files)}, {"lineStatsReady", status.line_stats_ready || !status.available}, {"warning", status.warning}, {"error", status.error},
			        {"capabilities", status.available ? capabilities : nlohmann::json::array()}});
		    });
	    });
}

void UamQueryHandler::HandleAdapterVcsDiff(const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	AdapterRequest request;
	if (!CaptureAdapterRequest(m_app, payload, cb, request)) return;
	RunOnAdapterLane(m_asyncLifetime, cb, request, "diff",
	    [request, path = StringField(payload, "path"), request_id = StringField(payload, "requestId")]()
	    {
		    return WithAdapter(request, request_id, [&](uam::vcs_adapter::AdapterVcsProvider& provider)
		    {
			    std::string error;
			    const std::string diff = provider.Diff(path, &error);
			    return error.empty() ? AsyncSuccess({{"diff", diff}}) : AsyncFailure(400, error);
		    });
	    });
}

void UamQueryHandler::HandleAdapterVcsHistory(const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	AdapterRequest request;
	if (!CaptureAdapterRequest(m_app, payload, cb, request)) return;
	uam::VcsHistoryRequest history;
	history.before = StringField(payload, "before");
	history.search = StringField(payload, "search");
	if (payload.contains("limit") && payload["limit"].is_number_integer()) history.limit = payload["limit"].get<int>();
	RunOnAdapterLane(m_asyncLifetime, cb, request, "history",
	    [request, history, request_id = StringField(payload, "requestId")]()
	    {
		    return WithAdapter(request, request_id, [&](uam::vcs_adapter::AdapterVcsProvider& provider)
		    {
			    const uam::VcsHistoryPage page = provider.History(history);
			    if (!page.error.empty()) return AsyncFailure(400, page.error);
			    nlohmann::json entries = nlohmann::json::array();
			    for (const uam::VcsHistoryEntry& entry : page.entries)
			    {
				    nlohmann::json paths = nlohmann::json::array();
				    for (const uam::VcsHistoryPath& changed : entry.paths) paths.push_back({{"action", changed.action}, {"path", changed.path}, {"kind", ""}, {"copyFromPath", ""}, {"copyFromRevision", ""}});
				    entries.push_back({{"revision", entry.revision}, {"author", entry.author}, {"date", entry.date}, {"message", entry.message}, {"paths", std::move(paths)}, {"pathsOmitted", 0}});
			    }
			    return AsyncSuccess({{"entries", std::move(entries)}, {"next", page.next}});
		    });
	    });
}

void UamQueryHandler::HandleAdapterVcsRevisionDiff(const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	AdapterRequest request;
	if (!CaptureAdapterRequest(m_app, payload, cb, request)) return;
	RunOnAdapterLane(m_asyncLifetime, cb, request, "revisionDiff",
	    [request, revision = StringField(payload, "revision"), path = StringField(payload, "path"), request_id = StringField(payload, "requestId")]()
	    {
		    return WithAdapter(request, request_id, [&](uam::vcs_adapter::AdapterVcsProvider& provider)
		    {
			    std::string error;
			    const std::string diff = provider.RevisionDiff(revision, path, &error);
			    return error.empty() ? AsyncSuccess({{"diff", diff}}) : AsyncFailure(400, error);
		    });
	    });
}

void UamQueryHandler::HandleAdapterVcsOpenIn(const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	AdapterRequest request;
	if (!CaptureAdapterRequest(m_app, payload, cb, request)) return;
	RunOnAdapterLane(m_asyncLifetime, cb, request, "openIn", [request]()
	{
		return WithAdapter(request, {}, [&](uam::vcs_adapter::AdapterVcsProvider& provider)
		{
			// Fixed actions only: one that depends on a selected file or revision has nothing to act on from this menu.
			nlohmann::json actions = nlohmann::json::array();
			if (const std::string problem = provider.Start(); !problem.empty()) return AsyncFailure(400, problem);
			for (const uam::vcs_adapter::AdapterAction& action : provider.Declaration().actions)
			{
				if (!action.context.empty()) continue;
				uam::vcs_adapter::ResolvedAction resolved;
				const std::string problem = provider.ResolveAction(action.id, {}, {}, resolved);
				actions.push_back({{"id", action.kind == "openUrl" ? "browser" : "reveal"}, {"adapterActionId", action.id}, {"label", action.label},
				    {"url", resolved.url}, {"disabledReason", problem}});
			}
			return AsyncSuccess({{"actions", std::move(actions)}});
		});
	});
}

void UamQueryHandler::HandleRunVcsAdapterAction(CefRefPtr<CefBrowser>, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	AdapterRequest request;
	if (!CaptureAdapterRequest(m_app, payload, cb, request)) return;
	RunOnAdapterLane(m_asyncLifetime, cb, request, "action", [request, action_id = StringField(payload, "actionId")]()
	{
		return WithAdapter(request, {}, [&](uam::vcs_adapter::AdapterVcsProvider& provider)
		{
			uam::vcs_adapter::ResolvedAction resolved;
			if (std::string problem = provider.ResolveAction(action_id, {}, {}, resolved); !problem.empty()) return AsyncFailure(400, problem);
			// A web address is opened by the page's own external-link route; a workspace item, file or folder, is only
			// ever selected in the file manager, never opened.
			if (resolved.kind != "openFile") return AsyncSuccess({{"url", resolved.url}});
			const std::string error = uam::vcs_adapter::RevealResolvedFile(resolved, PlatformServicesFactory::Instance().file_dialog_service);
			return error.empty() ? AsyncSuccess(nlohmann::json::object()) : AsyncFailure(500, error);
		});
	});
}
