#include "cef/uam_query_handler.h"

#include "app/vcs_adapter_registry.h"
#include "cef/uam_query_handler_internal.h"
#include "common/paths/path_utils.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

// Settings for external VCS adapters (#522). These desktop bridge actions are the only writers of the registry;
// nothing a repository, chat, agent or phone sends reaches them. Version 1 registers and approves only; it never launches.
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
			if (problem.empty()) fingerprint = uam::vcs_adapter::ComputeFingerprint(adapter, problem);
			const bool allowed = problem.empty() && !adapter.approved_fingerprint.empty() && fingerprint == adapter.approved_fingerprint;
			if (problem.empty() && !allowed && !adapter.approved_fingerprint.empty()) problem = "The adapter's files changed since you allowed it. Review it again.";
			adapters.push_back({{"id", adapter.id}, {"name", adapter.name}, {"executable", adapter.executable}, {"arguments", adapter.arguments},
			    {"displayCommand", uam::vcs_adapter::DisplayCommand(adapter)},
			    {"folder", uam::paths::Utf8PathString(uam::vcs_adapter::AdapterFolder(adapter))},
			    {"fingerprint", fingerprint}, {"allowed", allowed}, {"problem", problem}});
		}
		return {{"adapters", std::move(adapters)}};
	}

	std::string StringField(const nlohmann::json& payload, const char* name)
	{
		return payload.is_object() && payload.contains(name) && payload[name].is_string() ? payload[name].get<std::string>() : std::string{};
	}
} // namespace

void UamQueryHandler::HandleGetVcsAdapters(CefRefPtr<CefBrowser>, const nlohmann::json&, CefRefPtr<Callback> cb)
{
	uam::vcs_adapter::Registry registry;
	std::string error;
	if (!uam::vcs_adapter::Load(m_app.data_root, registry, &error))
	{
		cb->Failure(500, error);
		return;
	}
	cb->Success(RegistryView(registry, WorkspaceFolders(m_app)).dump());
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
	uam::vcs_adapter::Registry registry;
	std::string error;
	if (!uam::vcs_adapter::Load(m_app.data_root, registry, &error))
	{
		cb->Failure(500, error);
		return;
	}
	const std::vector<std::filesystem::path> workspaces = WorkspaceFolders(m_app);
	if (error = uam::vcs_adapter::Add(registry, std::move(adapter), workspaces); !error.empty())
	{
		cb->Failure(400, error);
		return;
	}
	if (!uam::vcs_adapter::Save(m_app.data_root, registry, &error))
	{
		cb->Failure(500, error);
		return;
	}
	cb->Success(RegistryView(registry, workspaces).dump());
}

void UamQueryHandler::HandleApproveVcsAdapter(CefRefPtr<CefBrowser>, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	uam::vcs_adapter::Registry registry;
	std::string error;
	if (!uam::vcs_adapter::Load(m_app.data_root, registry, &error))
	{
		cb->Failure(500, error);
		return;
	}
	const std::vector<std::filesystem::path> workspaces = WorkspaceFolders(m_app);
	// The fingerprint names what the person was shown, so a change made elsewhere is never allowed unseen.
	if (error = uam::vcs_adapter::Approve(registry, StringField(payload, "id"), StringField(payload, "fingerprint"), workspaces); !error.empty())
	{
		cb->Failure(409, error);
		return;
	}
	if (!uam::vcs_adapter::Save(m_app.data_root, registry, &error))
	{
		cb->Failure(500, error);
		return;
	}
	cb->Success(RegistryView(registry, workspaces).dump());
}

void UamQueryHandler::HandleRemoveVcsAdapter(CefRefPtr<CefBrowser>, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	uam::vcs_adapter::Registry registry;
	std::string error;
	if (!uam::vcs_adapter::Load(m_app.data_root, registry, &error))
	{
		cb->Failure(500, error);
		return;
	}
	if (uam::vcs_adapter::Remove(registry, StringField(payload, "id")) && !uam::vcs_adapter::Save(m_app.data_root, registry, &error))
	{
		cb->Failure(500, error);
		return;
	}
	cb->Success(RegistryView(registry, WorkspaceFolders(m_app)).dump());
}
