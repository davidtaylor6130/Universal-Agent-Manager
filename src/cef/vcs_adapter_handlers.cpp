#include "cef/uam_query_handler.h"

#include "app/vcs_adapter_registry.h"
#include "cef/uam_query_handler_async.h"
#include "cef/uam_query_handler_internal.h"
#include "common/paths/path_utils.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

// Settings for external VCS adapters (#522). These desktop bridge actions are the only writers of the registry;
// nothing a repository, chat, agent or phone sends reaches them. Version 1 registers and approves only; it never launches.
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
			    {"fingerprint", fingerprint}, {"allowed", allowed}, {"problem", problem}});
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
		return UpdateRegistry(data_root, workspaces, [&](uam::vcs_adapter::Registry& registry)
		{
			return uam::vcs_adapter::Remove(registry, id) ? std::pair<int, std::string>{200, {}} : std::pair<int, std::string>{404, "This adapter is no longer registered."};
		});
	});
}
