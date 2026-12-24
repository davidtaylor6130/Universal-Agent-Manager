#include "common/runtime/acp/acp_session_internal.h"

#include "common/config/approval_modes.h"
#include "common/provider/provider_ids.h"
#include "computer_use/computer_use_mcp_config.h"
#include "common/runtime/acp/acp_content.h"
#include "common/runtime/acp/acp_json_rpc.h"
#include "common/runtime/acp/acp_protocol_methods.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace uam::acp_detail
{

nlohmann::json BuildCodexGoalGetRequest(int request_id, const std::string& thread_id)
{
	return uam::acp_json_rpc::Request(request_id, "thread/goal/get", {{"threadId", thread_id}});
}

nlohmann::json BuildCodexGoalSetRequest(int request_id, const std::string& thread_id, const std::string& objective,
	const std::string& status, std::int64_t token_budget, bool user_origin)
{
	return uam::acp_json_rpc::Request(request_id, "thread/goal/set",
		{{"threadId", thread_id}, {"objective", objective}, {"status", status},
		 {"tokenBudget", token_budget > 0 ? nlohmann::json(token_budget) : nlohmann::json(nullptr)},
		 {"origin", user_origin ? "user" : "automatic"}});
}

nlohmann::json BuildCodexGoalClearRequest(int request_id, const std::string& thread_id, bool user_origin)
{
	return uam::acp_json_rpc::Request(request_id, "thread/goal/clear",
		{{"threadId", thread_id}, {"origin", user_origin ? "user" : "automatic"}});
}

nlohmann::json BuildCodexGoalStatusRequest(int request_id, const std::string& thread_id, const std::string& status, bool user_origin)
{
	return uam::acp_json_rpc::Request(request_id, "thread/goal/set",
		{{"threadId", thread_id}, {"status", status}, {"origin", user_origin ? "user" : "automatic"}});
}

nlohmann::json BuildNewSessionRequest(int request_id, const std::string& cwd, const ChatSession* chat)
{
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kSessionNew,
	                                  {
	                                      {"cwd", cwd},
	                                      {"mcpServers", chat == nullptr ? nlohmann::json::array() : uam::computer_use::AcpMcpServers(*chat)},
	                                  });
}

nlohmann::json BuildLoadSessionRequest(int request_id, const std::string& session_id, const std::string& cwd, const ChatSession* chat)
{
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kSessionLoad,
	                                  {
	                                      {"sessionId", session_id},
	                                      {"cwd", cwd},
	                                      {"mcpServers", chat == nullptr ? nlohmann::json::array() : uam::computer_use::AcpMcpServers(*chat)},
	                                  });
}

nlohmann::json BuildResumeSessionRequest(int request_id, const std::string& session_id,
	                                     const std::string& cwd, const ChatSession* chat)
{
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kSessionResume,
	                                  {
	                                      {"sessionId", session_id},
	                                      {"cwd", cwd},
	                                      {"mcpServers", chat == nullptr ? nlohmann::json::array() : uam::computer_use::AcpMcpServers(*chat)},
	                                  });
}

bool TextContainsAnyCaseInsensitive(std::string_view text, std::initializer_list<std::string_view> needles)
{
	return uam::strings::ContainsAnyCaseInsensitive(text, needles);
}

bool WordMatchesAnyCaseInsensitive(std::string_view text, std::initializer_list<std::string_view> words)
{
	if (text.empty())
		return false;

	std::string lower_text(text.size(), '\0');
	for (std::size_t i = 0; i < text.size(); ++i)
	{
		lower_text[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
	}

	for (const auto& needle : words)
	{
		if (needle.empty())
			continue;
		std::size_t pos = 0;
		while ((pos = lower_text.find(needle, pos)) != std::string_view::npos)
		{
			const bool before_ok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(text[pos - 1])) && text[pos - 1] != '_');
			const std::size_t end_pos = pos + needle.size();
			const bool after_ok = (end_pos >= text.size()) || (!std::isalnum(static_cast<unsigned char>(text[end_pos])) && text[end_pos] != '_');
			if (before_ok && after_ok)
				return true;
			pos += 1;
		}
	}
	return false;
}

bool AcpSessionCanSendQueuedPrompt(const AcpSessionState& session)
{
	if (!session.running ||
	    !session.session_ready ||
	    !session.processing ||
	    uam::AcpSessionIsWaitingForInput(session) ||
	    session.prompt_request_id != 0 ||
	    session.queued_prompt.empty())
	{
		return false;
	}

	return ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpCanSendPromptWithoutSessionId() || !session.session_id.empty();
}

nlohmann::json BuildPromptRequest(int request_id, const std::string& session_id, const std::string& text, const std::string& reasoning_effort)
{
	nlohmann::json params = {
	    {"sessionId", session_id},
	    {"prompt", nlohmann::json::array({uam::acp_content::TextPart(text)})},
	};
	if (!reasoning_effort.empty())
	{
		params["reasoningEffort"] = reasoning_effort;
	}
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kSessionPrompt, std::move(params));
}

nlohmann::json BuildCancelNotification(const std::string& session_id)
{
	return uam::acp_json_rpc::Notification(uam::acp_methods::kSessionCancel, {
	                                                                             {"sessionId", session_id},
	                                                                         });
}

nlohmann::json BuildSetConfigOptionRequest(int request_id, const std::string& session_id, const std::string& config_id, const std::string& value)
{
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kSessionSetConfigOption,
		                              {
		                                  {"sessionId", session_id},
		                                  {"configId", config_id},
		                                  {"value", value},
		                              });
}

nlohmann::json BuildSetModeRequest(int request_id, const std::string& session_id, const std::string& mode_id)
{
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kSessionSetMode,
	                                  {
	                                      {"sessionId", session_id},
	                                      {"modeId", mode_id},
	                                  });
}

nlohmann::json BuildSetModelRequest(int request_id, const std::string& session_id, const std::string& model_id)
{
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kSessionSetModel,
	                                  {
	                                      {"sessionId", session_id},
	                                      {"modelId", model_id},
	                                  });
}

std::string AppApprovalModeId(std::string_view mode_id)
{
	const std::string_view normalized = uam::strings::TrimAsciiView(mode_id);
	// Keep hidden Copilot autopilot state distinct so the prompt path forces it
	// back to the app's safe default agent mode before sending user input.
	if (normalized == uam::approval_modes::kAcpAutopilotMode)
	{
		return std::string(normalized);
	}
	return uam::approval_modes::AppApprovalModeFromProviderModeId(normalized);
}

std::string ProviderApprovalModeId(const AcpSessionState& session, const std::string& mode_id)
{
	if (session.provider_id == uam::provider_ids::kGeminiCli)
	{
		for (const AcpModeState& mode : session.available_modes)
		{
			if (mode.id == uam::strings::TrimAsciiView(mode_id) && !mode.provider_id.empty() &&
			    !uam::approval_modes::IsSuppressedProviderApprovalMode(mode.provider_id) &&
			    AppApprovalModeId(mode.provider_id) == mode.id) return mode.provider_id;
		}
	}
	return ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpMapApprovalModeId(mode_id);
}

void SetReportedAcpMode(AcpSessionState& session, const std::string& provider_mode_id)
{
	namespace modes = uam::approval_modes;
	session.current_mode_id = AppApprovalModeId(provider_mode_id);
	if (!ProviderRuntimeRegistry::ResolveById(session.provider_id).AcpUsesOnlyAdvertisedModes()) return;
	// Autopilot by its older name; it must not pass for the agent's normal mode.
	if (provider_mode_id == modes::kLegacyYoloApprovalMode) session.current_mode_id = modes::kAcpAutopilotMode;
	if (session.current_mode_id != modes::kPlanApprovalMode && session.current_mode_id != modes::kAcceptEditsApprovalMode && session.current_mode_id != modes::kAcpAutopilotMode)
		session.agent_own_mode_id = provider_mode_id;
}

AcpModeTarget ResolveAcpModeTarget(const AcpSessionState& session, const std::string& mode_id)
{
	namespace modes = uam::approval_modes;
	if (!ProviderRuntimeRegistry::ResolveById(session.provider_id).AcpUsesOnlyAdvertisedModes())
		return {ProviderApprovalModeId(session, mode_id), {}};
	if (session.current_mode_id == mode_id) return {};

	const auto advertised = [&session](std::string_view id) -> std::string
	{
		const auto mode = std::ranges::find(session.available_modes, id, &AcpModeState::id);
		return mode == session.available_modes.end() ? std::string{} : mode->provider_id;
	};
	if (std::string target = advertised(mode_id); !target.empty()) return {std::move(target), {}};
	if (mode_id == modes::kPlanApprovalMode) return {{}, std::string(kAgentHasNoPlanMode)};
	// Default and Accept Edits need no mode of their own: the agent works in its own mode and UAM answers its permission
	// requests. Only Plan, Accept Edits and autopilot are left, for a mode known to be the agent's own; another listed
	// mode might allow more than the chat does, so it is never guessed.
	const bool in_autopilot = session.current_mode_id == modes::kAcpAutopilotMode;
	const bool accepts_edits = session.current_mode_id == modes::kAcceptEditsApprovalMode;
	if (!in_autopilot && !accepts_edits && session.current_mode_id != modes::kPlanApprovalMode) return {};
	if (std::string target = advertised(modes::kDefaultApprovalMode); !target.empty()) return {std::move(target), {}};
	if (!session.agent_own_mode_id.empty()) return {session.agent_own_mode_id, {}};
	if (in_autopilot) return {{}, std::string(kAgentStaysInAutopilot)};
	if (accepts_edits) return {{}, std::string(kAgentStaysInAcceptEdits)};
	return {};
}

} // namespace uam::acp_detail
