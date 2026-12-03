#pragma once

#include "common/provider/provider_runtime.h"

namespace uam::copilot::managed_read
{
/// Stable Copilot CLI floor for managed continuation and for saved-image input on an SSH host. It must stay at or below
/// the install fallback in CopilotCliProviderRuntime's CLI policy, or a fallback install would fail its own gate.
inline constexpr char kStableCliMinimumVersion[] = "1.0.98";

/// True only for the native identity whose injected command policy was confirmed.
bool CommandPolicyReady(const AcpSessionState&);

bool HandleResult(AppState&, AcpSessionState&, ChatSession&, const std::string& method,
	const std::string& request_id, const nlohmann::json& result);
bool HandleError(AppState&, AcpSessionState&, ChatSession&, const acp_detail::AcpResponseFailureDetails&);
bool Poll(AppState&, AcpSessionState&, ChatSession&);
bool ObserveCommandPolicyEvent(AppState&, AcpSessionState&, ChatSession&, const nlohmann::json& event);
void ObserveEvent(AppState&, AcpSessionState&, ChatSession&, const nlohmann::json& event);
void ObserveModel(AppState&, AcpSessionState&, const ChatSession&, std::string_view model);
}
