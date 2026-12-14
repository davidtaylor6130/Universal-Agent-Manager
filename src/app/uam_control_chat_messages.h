#pragma once

#include "common/state/app_state.h"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>

namespace uam::uam_control_chat_messages
{
	/// <summary>The cross-chat UAM tools: each shows an Allow or Deny card every time, YOLO included.</summary>
	bool IsCrossChatMethod(std::string_view method);
	/// <summary>Argument shape for chat_message {chatId, text} and handoff {summary, providerId?, modelId?}.</summary>
	bool ValidArguments(std::string_view method, const nlohmann::json& arguments);
	/// <summary>Why this chat may not send or hand off across chats at all; empty when it may.</summary>
	std::string CallerRefusal(const ChatSession& caller);
	/// <summary>Why chat_message may not reach this target from this caller; empty when it may.</summary>
	std::string TargetRefusal(const AppState& app, const ChatSession& caller, std::string_view target_chat_id);
	/// <summary>The note queued in the target: provenance plus the caller's text, and nothing else (no modes or grants).</summary>
	std::string NoteText(const ChatSession& caller, std::string_view text);
	/// <summary>handoff's arguments as chat_create's: the summary is the new chat's first prompt.</summary>
	nlohmann::json HandoffChatCreateArguments(const nlohmann::json& arguments);
	/// <summary>The approval card's header and question for a cross-chat request.</summary>
	std::string CardHeader(std::string_view method);
	std::string CardQuestion(const AppState& app, const ChatSession& caller, std::string_view method, const nlohmann::json& arguments);
} // namespace uam::uam_control_chat_messages
