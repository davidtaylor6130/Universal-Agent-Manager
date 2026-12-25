#pragma once

#include "common/state/app_state.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace uam::io { enum class AtomicWriteStage; }
namespace uam::secrets { struct DropResult; }

namespace uam
{
	struct SecretDeliveryTarget;

	class UamControlService
	{
	  public:
		static bool IsStdioServerInvocation(const std::vector<std::string>& arguments);
		static bool SupportsStructuredProtocol(std::string_view protocol);
		/// Resolve launch intent consistently with provider/host settings and explicit chat opt-out.
		static bool EnabledForChat(const AppSettings& settings, const ChatSession& chat);
		/// Enabling for the next launch changes saved intent without attaching to an active process.
		static bool RequiresSessionStopForEnable(const AcpSessionState* session, bool apply_on_next_launch);
		static int RunStdioServerFromEnvironment();
		static bool Initialize(AppState& app, std::string* error_out = nullptr);
		static void Shutdown(AppState& app);
		static bool AppendSessionMcpServer(AppState& app, AcpSessionState& session,
		                                   const ChatSession& chat, std::string_view setup_method,
		                                   nlohmann::json& request, std::string* error_out = nullptr);
		static bool PrepareTerminalMcpServer(AppState& app, CliTerminalState& terminal, const ChatSession& chat, nlohmann::json& server, std::string& error);
		static void RevokeForChat(AppState& app, std::string_view chat_id);
		static void RevokeForSession(AppState& app, AcpSessionState& session);
		/// Gives the running tool connections of a chat, and of the subagents it started, a fresh lifetime. Call it only for
		/// something the user did in that chat: agent calls, wake-ups and automations must let an unattended session expire.
		static void RenewForUserActivity(AppState& app, std::string_view chat_id);
		/// A cancelled turn abandons its in-flight UAM tool call: decline that session's pending request with the caller's reason
		/// and ask a running svn_pull or svn_publish to stop at its next safe point.
		static bool DeclinePendingApprovalForSession(AppState& app, const AcpSessionState& session, std::string_view reason);
		static bool ProcessPendingRequests(AppState& app);
		/// Per-call actual response-writer stage seam for deterministic focused IO failures; no global hooks.
		static bool ProcessPendingRequests(AppState& app,
		    const std::function<bool(io::AtomicWriteStage)>& response_write_hook);
		static std::optional<AcpPendingUserInputState> PendingApprovalForChat(const AppState& app,
		                                                                 std::string_view chat_id);
		/// The run whose end this chat's turn is blocked on in agent_wait, or nothing.
		static std::string_view AwaitedRunId(const AppState& app, std::string_view chat_id);
		static bool ResolveApproval(AppState& app, std::string_view chat_id,
		                            std::string_view request_id,
		                            const std::map<std::string, std::vector<std::string>>& answers,
		                            std::string* error_out = nullptr);

		/// secret_request: claims the pending card for one delivery and says where the read-once drop goes.
		static bool BeginSecretDelivery(AppState& app, std::string_view chat_id, std::string_view request_id,
		                                SecretDeliveryTarget& target, std::string* error_out = nullptr);
		/// The saved-secret account name for a pending secret card (no value); legacy names the earlier unscoped entry.
		static std::optional<std::string> SecretKeychainAccount(const AppState& app, std::string_view chat_id, std::string_view request_id, bool legacy = false);
		/// Replies to the agent with the drop's path only; a failed drop keeps the card open for Retry.
		static bool FinishSecretDelivery(AppState& app, std::string_view chat_id, std::string_view request_id,
		                                 const secrets::DropResult& drop, std::string* error_out = nullptr);

		// Pure entry point retained for focused authority and restart tests.
		static nlohmann::json HandleRequestForTests(AppState& app, const std::string& capability_id,
		                                            const nlohmann::json& request,
		                                            int64_t now_epoch_ms);
		/// <summary>Adds the session signature a capability's MCP server attaches to each filed request.</summary>
		static nlohmann::json SignRequestForTests(const nlohmann::json& request, std::string_view key);
		static bool ValidStdioToolCallForTests(const nlohmann::json& request);
		static nlohmann::json ToolDefinitionsForTests(std::string_view hidden = {});
		/// <summary>The comma-separated hidden-tool list a prepared uam-control server entry carries.</summary>
		static std::string HiddenToolsForTests(const nlohmann::json& server);
		/// <summary>Sends a chat_create first prompt; production uses the ordinary structured send.</summary>
		using ChatCreateSender = std::function<bool(AppState&, const std::string&, const std::string&, std::string*)>;
		static void FlushChatCreateLaunchesForTests(AppState& app, const ChatCreateSender& send);
		/// <summary>Starts UAM's AI reviewer for a goal_create or chat_create request under AI Review; production uses
		/// the isolated provider reviewer. The calling chat's provider reviews when Settings choose none.
		/// False, with the reason, when no review can run.</summary>
		using ToolReviewStarter = std::function<bool(AppState&, std::string_view, const AcpPendingPermissionState&, std::shared_ptr<AsyncProcessTaskState>&,
		                                             std::unique_ptr<std::jthread>&, std::string*)>;
		static void SetToolReviewStarterForTests(ToolReviewStarter starter);
		/// <summary>Applies finished AI reviews of UAM tool requests (also run by ProcessPendingRequests).</summary>
		static bool FinishToolReviews(AppState& app);
		/// <summary>Why a new chat could not get its own worktree; empty when it can.</summary>
		static std::string ChatWorktreeIsolationRefusal(const AppState& app, const ChatSession& chat);
	};
} // namespace uam
