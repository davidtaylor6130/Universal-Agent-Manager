#pragma once

#include "common/config/build_features.h"
#include "common/state/app_state.h"

namespace uam::acp_detail
{
	/// <summary>Shown when a held continuation has no more specific reason, for example after a restart.</summary>
	inline constexpr const char* kClaudeQuotaHeldReason = "UAM will not continue this chat by itself after Claude's five-hour limit. Send a message to continue.";

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	inline constexpr const char* kClaudeQuotaContinuationPrompt = "Continue the interrupted turn from this native conversation. Preserve completed work. Do not repeat accepted prompts or completed tool calls. Check the outcome of any incomplete tool before deciding whether more work is needed.";

	std::string ClaudeQuotaContext(const AppState& app, const ChatSession& chat);
	/// <summary>Recognizes the current invocation's control; a saved claimed record alone grants no input authority.</summary>
	bool IsCurrentClaudeQuotaContinuationInput(const AppState& app, const AcpSessionState& session, const ChatSession& chat, const AcpQueuedUserPromptState& input);
	void ObserveClaudeQuota(AcpSessionState& session, const ChatSession& chat, const nlohmann::json& message, int64_t now_epoch_s);
	bool OwnClaudeQuotaWait(AppState& app, AcpSessionState& session, ChatSession& chat, const nlohmann::json& result, int64_t now_epoch_s);
	bool StartClaudeQuotaContinuation(AppState& app, ChatSession& chat, std::string* error_out);
	/// <summary>When UAM continues after the limit this chat waits for: the chat's own wait, or its active goal's. 0 when neither waits.</summary>
	int64_t ClaudeLimitResetsAt(const AppState& app, const ChatSession& chat, const AcpSessionState* session);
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
	inline int64_t ClaudeLimitResetsAt(const AppState&, const ChatSession&, const AcpSessionState*) { return 0; }
	inline bool ValidateClaudeQuotaDelivery(const AppState&, const AcpSessionState&, const ChatSession&) { return true; }
	inline bool CancelClaudeQuotaWait(AppState&, ChatSession&) { return true; }
	inline bool PrepareClaudeQuotaCancellationForManualAdmission(AppState&, ChatSession&) { return true; }
	inline bool PollClaudeQuotaContinuations(AppState&, int64_t) { return false; }
#endif
}
