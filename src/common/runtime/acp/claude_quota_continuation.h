#pragma once

#include "common/config/build_features.h"
#include "common/state/app_state.h"

namespace uam::acp_detail
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	inline constexpr const char* kClaudeQuotaContinuationPrompt = "Continue the interrupted turn from this native conversation. Preserve completed work. Do not repeat accepted prompts or completed tool calls. Check the outcome of any incomplete tool before deciding whether more work is needed.";

	std::string ClaudeQuotaContext(const AppState& app, const ChatSession& chat);
	/// <summary>Recognizes the current invocation's control; a saved claimed record alone grants no input authority.</summary>
	bool IsCurrentClaudeQuotaContinuationInput(const AppState& app, const AcpSessionState& session, const ChatSession& chat, const AcpQueuedUserPromptState& input);
	void ObserveClaudeQuota(AcpSessionState& session, const ChatSession& chat, const nlohmann::json& message, int64_t now_epoch_s);
	bool OwnClaudeQuotaWait(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& result, int64_t now_epoch_s);
	bool StartClaudeQuotaContinuation(AppState& app, ChatSession& chat, std::string* error_out);
	/// <summary>What UAM does about the limit this turn met: the chat's own wait, or the active goal's. Empty when neither waits.</summary>
	std::string ClaudeLimitNotice(const AppState& app, const ChatSession& chat, bool waiting);
	bool ValidateClaudeQuotaDelivery(const AppState& app, const AcpSessionState& session, const ChatSession& chat);
	bool CancelClaudeQuotaWait(AppState& app, ChatSession& chat);
	/// <summary>Eligible manual input persists its cancellation with the full unsent admission.</summary>
	bool PrepareClaudeQuotaCancellationForManualAdmission(AppState& app, ChatSession& chat);
	bool PollClaudeQuotaContinuations(AppState& app, int64_t now_epoch_s);
#else
	// Builds without Claude have no quota waits: delivery is never quota-owned and there is nothing to cancel or poll.
	inline std::string ClaudeQuotaContext(const AppState&, const ChatSession&) { return {}; }
	inline void ObserveClaudeQuota(AcpSessionState&, const ChatSession&, const nlohmann::json&, int64_t) {}
	inline bool OwnClaudeQuotaWait(AppState&, AcpSessionState&, ChatSession&, const nlohmann::json&, int64_t) { return false; }
	inline bool IsCurrentClaudeQuotaContinuationInput(const AppState&, const AcpSessionState&, const ChatSession&, const AcpQueuedUserPromptState&) { return false; }
	inline std::string ClaudeLimitNotice(const AppState&, const ChatSession&, bool) { return {}; }
	inline bool ValidateClaudeQuotaDelivery(const AppState&, const AcpSessionState&, const ChatSession&) { return true; }
	inline bool CancelClaudeQuotaWait(AppState&, ChatSession&) { return true; }
	inline bool PrepareClaudeQuotaCancellationForManualAdmission(AppState&, ChatSession&) { return true; }
	inline bool PollClaudeQuotaContinuations(AppState&, int64_t) { return false; }
#endif
}
