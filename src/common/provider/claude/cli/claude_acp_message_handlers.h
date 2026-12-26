#pragma once

#include "cef/cef_includes.h"
#include "common/state/app_state.h"

namespace uam::acp_detail
{

/// <summary>What Claude reported for a model choice; empty is its "default" entry. Null when it did not list that model.</summary>
const AcpModelState* ClaudeModelState(const AcpSessionState& session, const std::string& model_id);
/// <summary>Sends a settings request whose answer nothing waits for; a newer one replaces it.</summary>
void SendClaudeSettingsRequest(AcpSessionState& session, ClaudeSettingsStep step, nlohmann::json request);
/// <summary>Saves what Claude reported after a typed /effort, unless a message is just being prepared; the poll then tries again.
/// Returns whether the chat changed.</summary>
bool SaveTypedClaudeEffort(AppState& app, AcpSessionState& session, ChatSession& chat);
void HandleClaudeAssistantMessage(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message, CefRefPtr<CefBrowser> browser);
void HandleClaudeUserMessage(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message);
void HandleClaudeResult(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message, CefRefPtr<CefBrowser> browser);
void HandleClaudeMessage(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& message, CefRefPtr<CefBrowser> browser);

} // namespace uam::acp_detail
