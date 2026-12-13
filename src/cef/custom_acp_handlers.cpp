#include "cef/uam_query_handler.h"

#include "app/runtime_orchestration_services.h"
#include "cef/cef_push.h"
#include "cef/uam_query_handler_internal.h"
#include "common/provider/custom_acp_config.h"
#include "common/provider/custom_acp/custom_acp_provider_runtime.h"
#include "common/provider/provider_ids.h"
#include "common/paths/path_utils.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"

#include <nlohmann/json.hpp>

#include <string>

// Settings form for the opt-in Custom ACP agents (#523). These desktop bridge actions are the only writers of their
// configuration; nothing a repository, chat or phone sends reaches them.
namespace
{
	nlohmann::json CustomAcpAgentView(const uam::custom_acp::AgentConfig& config)
	{
		nlohmann::json view = uam::custom_acp::AgentToJson(config);
		view.erase("approvedFingerprint");
		view.erase("approvedExecutable");
		view["configured"] = uam::custom_acp::IsConfigured(config);
		view["name"] = uam::custom_acp::DisplayName(config);
		view["displayCommand"] = uam::custom_acp::DisplayCommand(config);
		view["fingerprint"] = uam::custom_acp::LaunchFingerprint(config);
		// The program that would start now, so what the user allows is the file that runs.
		std::string resolve_error;
		const std::filesystem::path program = uam::custom_acp::IsConfigured(config)
		    ? uam::custom_acp::ResolveExecutable(config.command, CustomAcpExecutableSearch(), resolve_error) : std::filesystem::path{};
		view["program"] = uam::paths::Utf8PathString(program);
		view["programError"] = resolve_error;
		view["allowed"] = uam::custom_acp::IsApproved(config) && !program.empty() && uam::paths::Utf8PathString(program) == config.approved_executable;
		return view;
	}

	nlohmann::json CustomAcpAgentsView(const std::vector<uam::custom_acp::AgentConfig>& agents)
	{
		nlohmann::json list = nlohmann::json::array();
		for (const uam::custom_acp::AgentConfig& agent : agents) list.push_back(CustomAcpAgentView(agent));
		nlohmann::json icons = nlohmann::json::array();
		for (const std::string_view icon : uam::custom_acp::kBuiltInIcons) icons.push_back(std::string(icon));
		return {{"agents", std::move(list)}, {"icons", std::move(icons)}, {"loadError", uam::custom_acp::ActiveLoadError()}};
	}

	/// Saves the whole list and makes it the one launches use. Returns one plain line on failure.
	std::string SaveAgents(uam::AppState& app, const std::vector<uam::custom_acp::AgentConfig>& agents)
	{
		std::string error;
		if (!uam::custom_acp::Save(app.data_root, agents, &error)) return error;
		ApplyCustomAcpConfiguration(app.provider_profiles, agents);
		uam::custom_acp::SetActiveLoadError({});
		return "";
	}
} // namespace

void UamQueryHandler::HandleGetCustomAcpAgents(CefRefPtr<CefBrowser>, const nlohmann::json&, CefRefPtr<Callback> cb)
{
	cb->Success(CustomAcpAgentsView(uam::custom_acp::ActiveAgents()).dump());
}

void UamQueryHandler::HandleSetCustomAcpAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	if (!payload.is_object())
	{
		cb->Failure(400, "The custom ACP agent settings are not valid.");
		return;
	}
	const std::vector<uam::custom_acp::AgentConfig> previous = uam::custom_acp::ActiveAgents();
	// An empty id adds an agent; any other id must name one that still exists.
	std::string id = payload.contains("id") && payload["id"].is_string() ? uam::strings::Trim(payload["id"].get<std::string>()) : std::string{};
	if (!id.empty() && uam::custom_acp::FindAgent(previous, id) == nullptr)
	{
		cb->Failure(404, "That custom ACP agent was removed. Reopen Settings to see the current agents.");
		return;
	}
	if (id.empty()) id = uam::custom_acp::NewAgentId(previous);
	nlohmann::json entry = nlohmann::json::object();
	entry["id"] = id;
	for (const char* field : {"displayName", "icon", "command", "arguments", "environment"})
		if (payload.contains(field)) entry[field] = payload[field];
	std::vector<uam::custom_acp::AgentConfig> next = previous;
	nlohmann::json saved = uam::custom_acp::ToJson(next);
	bool replaced = false;
	for (nlohmann::json& existing : saved["agents"])
		if (existing["id"] == id)
		{
			existing = entry;
			replaced = true;
		}
	if (!replaced) saved["agents"].push_back(entry);
	std::string error;
	if (!uam::custom_acp::FromJson(saved, next, &error))
	{
		cb->Failure(400, error);
		return;
	}
	// Any change to what would be launched needs the user to see and allow that agent's exact command again; the
	// other agents keep their approvals.
	next = uam::custom_acp::WithApprovalsCarriedOver(std::move(next), previous);
	if (error = SaveAgents(m_app, next); !error.empty())
	{
		cb->Failure(500, error);
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	nlohmann::json view = CustomAcpAgentsView(next);
	view["savedId"] = id;
	cb->Success(view.dump());
}

void UamQueryHandler::HandleRemoveCustomAcpAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string id = payload.is_object() && payload.contains("id") && payload["id"].is_string() ? payload["id"].get<std::string>() : std::string{};
	std::vector<uam::custom_acp::AgentConfig> agents = uam::custom_acp::ActiveAgents();
	// Chats that named this agent keep its id and fail with a plain error at their next launch.
	if (std::erase_if(agents, [&id](const uam::custom_acp::AgentConfig& agent) { return agent.id == id; }) == 0)
	{
		cb->Success(CustomAcpAgentsView(agents).dump());
		return;
	}
	if (const std::string error = SaveAgents(m_app, agents); !error.empty())
	{
		cb->Failure(500, error);
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success(CustomAcpAgentsView(agents).dump());
}

void UamQueryHandler::HandleAllowCustomAcpAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const auto text = [&payload](const char* field)
	{
		return payload.is_object() && payload.contains(field) && payload[field].is_string() ? payload[field].get<std::string>() : std::string{};
	};
	std::vector<uam::custom_acp::AgentConfig> agents = uam::custom_acp::ActiveAgents();
	const uam::custom_acp::AgentConfig* agent = uam::custom_acp::FindAgent(agents, text("id"));
	if (agent == nullptr)
	{
		cb->Failure(404, "That custom ACP agent was removed. Reopen Settings to see the current agents.");
		return;
	}
	std::string error;
	const std::filesystem::path program = uam::custom_acp::IsConfigured(*agent)
	    ? uam::custom_acp::ResolveExecutable(agent->command, CustomAcpExecutableSearch(), error) : std::filesystem::path{};
	if (uam::custom_acp::IsConfigured(*agent) && program.empty())
	{
		cb->Failure(400, error);
		return;
	}
	if (!program.empty() && text("program") != uam::paths::Utf8PathString(program))
	{
		cb->Failure(409, "The command for " + uam::custom_acp::DisplayName(*agent) + " now finds a different program. Review it again before allowing it.");
		return;
	}
	if (error = uam::custom_acp::Allow(agents, text("id"), text("fingerprint"), uam::paths::Utf8PathString(program)); !error.empty())
	{
		cb->Failure(409, error);
		return;
	}
	if (error = SaveAgents(m_app, agents); !error.empty())
	{
		cb->Failure(500, error);
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success(CustomAcpAgentsView(agents).dump());
}

void UamQueryHandler::HandleSetChatCustomAcpAgent(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string chat_id = payload.is_object() ? payload.value("chatId", "") : std::string{};
	const std::string agent_id = payload.is_object() ? uam::strings::Trim(payload.value("agentId", "")) : std::string{};
	ChatSession* chat = uam::query_handler_internal::FindChatOrFail(m_app, chat_id, cb, "Chat not found.");
	if (chat == nullptr) return;
	if (chat->provider_id != uam::provider_ids::kCustomAcp)
	{
		cb->Failure(400, "Only custom ACP agent chats choose a custom ACP agent.");
		return;
	}
	if (uam::custom_acp::FindAgent(uam::custom_acp::ActiveAgents(), agent_id) == nullptr)
	{
		cb->Failure(404, "That custom ACP agent was removed. Reopen Settings to see the current agents.");
		return;
	}
	if (chat->custom_acp_agent_id == agent_id)
	{
		cb->Success(nlohmann::json{{"customAcpAgentId", agent_id}}.dump());
		return;
	}
	// The agent is chosen before the chat starts: another agent cannot continue this one's session.
	if (!chat->native_session_id.empty() || !chat->messages.empty() || uam::FindAcpSessionForChat(m_app, chat_id) != nullptr)
	{
		cb->Failure(409, "This chat has already started with its agent. Start a new chat to use another custom ACP agent.");
		return;
	}
	const std::string previous_agent_id = chat->custom_acp_agent_id;
	const std::string previous_updated_at = chat->updated_at;
	chat->custom_acp_agent_id = agent_id;
	chat->updated_at = uam::time::TimestampNow();
	std::string save_refusal;
	if (!ChatHistorySyncService().SaveChatWithStatus(m_app, *chat, "Custom ACP agent chosen.", "The custom ACP agent was chosen but could not be saved.", &save_refusal))
	{
		chat->custom_acp_agent_id = previous_agent_id;
		chat->updated_at = previous_updated_at;
		cb->Failure(500, save_refusal);
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success(nlohmann::json{{"customAcpAgentId", chat->custom_acp_agent_id}}.dump());
}
