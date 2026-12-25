#include "common/runtime/acp/claude_quota_continuation.h"
#include "test_harness.h"
#include "app/goal_service.h"
#include "app/uam_control_service.h"
#include "app/worktree_launch_preparation_service.h"
#include "common/provider/native_agent_history.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_goal_loop.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/runtime/acp/acp_polling.h"
#include "injected_acp_input.h"

#include <tuple>
#include <limits>
#include <cmath>

using namespace uam_test;

namespace
{
	struct ClaudeAllowanceFixture
	{
		uam::AppState app;
		ChatSession chat;
		uam::AcpSessionState session;
		ClaudeAllowanceFixture()
		{
			chat.id = "allowance-chat"; chat.provider_id = "claude-cli"; chat.native_session_id = "allowance-native";
			session.chat_id = chat.id; session.provider_id = chat.provider_id; session.session_id = chat.native_session_id;
			session.protocol_kind = "claude-code-stream-json";
		}
		void Send(const nlohmann::json& info, const nlohmann::json& identity = "allowance-native")
		{
			const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
			UAM_ASSERT(runtime.OnAcpHandleMessage(app, session, chat,
			    {{"type", "rate_limit_event"}, {"session_id", identity}, {"rate_limit_info", info}}, nullptr));
		}
	};
}

UAM_TEST(ClaudeAllowanceProjectsDeclaredFractionalWindowsWithoutMixingWeeklyModels)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeAllowanceFixture fixture;
	const int64_t reset = uam::time::TimestampNowSec() + 3600;
	fixture.Send({{"status", "allowed_warning"}, {"rateLimitType", "five_hour"}, {"utilization", 0.29}, {"resetsAt", reset}});
	const uam::AcpRateLimitsState& limits = fixture.session.provider_usage.rate_limits;
	UAM_ASSERT(limits.available); UAM_ASSERT(limits.primary.available); UAM_ASSERT(!limits.secondary.available);
	UAM_ASSERT_EQ(limits.primary.used_percent, 29); UAM_ASSERT_EQ(limits.primary.resets_at, reset);
	UAM_ASSERT_EQ(limits.primary.window_duration_minutes, int64_t{300}); UAM_ASSERT(limits.updated_at_ms > 0);
	fixture.Send({{"status", "allowed"}, {"rateLimitType", "seven_day"}, {"utilization", 0.57}, {"resetsAt", reset + 86400}});
	UAM_ASSERT(limits.secondary.available); UAM_ASSERT_EQ(limits.secondary.used_percent, 57);
	UAM_ASSERT_EQ(limits.secondary.window_duration_minutes, int64_t{10080}); UAM_ASSERT_EQ(limits.secondary.resets_at, reset + 86400);
	for (const char* type : {"seven_day_opus", "seven_day_sonnet", "seven_day_overage_included", "overage", "unknown"})
	{
		fixture.Send({{"status", "rejected"}, {"rateLimitType", type}, {"utilization", 1.0}, {"resetsAt", reset + 172800}});
		UAM_ASSERT_EQ(limits.primary.used_percent, 29); UAM_ASSERT_EQ(limits.secondary.used_percent, 57);
		UAM_ASSERT_EQ(limits.secondary.resets_at, reset + 86400);
	}
	fixture.Send({{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", 0.0}});
	UAM_ASSERT_EQ(limits.primary.used_percent, 0);
	fixture.Send({{"status", "rejected"}, {"rateLimitType", "five_hour"}, {"utilization", 1.0}});
	UAM_ASSERT_EQ(limits.primary.used_percent, 100);
#endif
}

UAM_TEST(ClaudeAllowanceDoesNotInventPercentagesFromStatusOrMalformedUtilization)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const char* status : {"allowed", "allowed_warning", "rejected"})
	{
		ClaudeAllowanceFixture fixture;
		fixture.Send({{"status", status}, {"rateLimitType", "five_hour"}, {"resetsAt", uam::time::TimestampNowSec() + 3600}});
		UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
	}
	for (const nlohmann::json& invalid : std::vector<nlohmann::json>{nullptr, "0.5", true, -0.01, 1.01, 50, 101,
	         std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()})
	{
		ClaudeAllowanceFixture fixture;
		fixture.Send({{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", invalid}});
		UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
		fixture.Send({{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", 0.42}});
		UAM_ASSERT_EQ(fixture.session.provider_usage.rate_limits.primary.used_percent, 42);
		fixture.session.provider_usage.rate_limits.updated_at_ms = 1;
		fixture.Send({{"status", "rejected"}, {"rateLimitType", "five_hour"}, {"utilization", invalid}});
		UAM_ASSERT_EQ(fixture.session.provider_usage.rate_limits.primary.used_percent, 42);
		UAM_ASSERT_EQ(fixture.session.provider_usage.rate_limits.updated_at_ms, int64_t{1});
	}
	ClaudeAllowanceFixture fixture;
	fixture.Send({{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", 0.42}});
	fixture.session.provider_usage.rate_limits.updated_at_ms = 1;
	fixture.Send({{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"resetsAt", uam::time::TimestampNowSec() + 3600}});
	UAM_ASSERT_EQ(fixture.session.provider_usage.rate_limits.primary.used_percent, 42);
	UAM_ASSERT_EQ(fixture.session.provider_usage.rate_limits.updated_at_ms, int64_t{1});
#endif
}

UAM_TEST(ClaudeAllowanceRejectsForeignAndMissingNativeSessionIdentity)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	const nlohmann::json info{{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", 0.5}};
	for (const nlohmann::json& identity : std::vector<nlohmann::json>{"foreign", "", nullptr, 17})
	{
		ClaudeAllowanceFixture fixture; fixture.Send(info, identity);
		UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
	}
	ClaudeAllowanceFixture fixture; fixture.chat.native_session_id = "other-chat"; fixture.Send(info);
	UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
	fixture.chat.native_session_id = fixture.session.session_id; fixture.session.provider_id = "codex-cli"; fixture.Send(info);
	UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
	fixture.session.provider_id = "claude-cli"; fixture.session.goal_internal_session = true; fixture.Send(info);
	UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
	fixture.session.goal_internal_session = false; fixture.session.model_discovery_only = true; fixture.Send(info);
	UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
	fixture.session.model_discovery_only = false; fixture.session.chat_id = "another-chat"; fixture.Send(info);
	UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
	fixture.session.chat_id = fixture.chat.id;
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
	UAM_ASSERT(runtime.OnAcpHandleMessage(fixture.app, fixture.session, fixture.chat,
	    {{"type", "rate_limit_event"}, {"rate_limit_info", info}}, nullptr));
	UAM_ASSERT(!fixture.session.provider_usage.rate_limits.primary.available);
#endif
}

UAM_TEST(ClaudeAllowanceProjectionPreservesRejectedQuotaContinuationEvidence)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeAllowanceFixture fixture; fixture.session.processing = true; fixture.session.turn_serial = 1;
	const int64_t reset = uam::time::TimestampNowSec() + 3600;
	fixture.Send({{"status", "rejected"}, {"rateLimitType", "five_hour"}, {"utilization", 1.0}, {"resetsAt", reset}});
	UAM_ASSERT_EQ(fixture.session.claude_quota_reset_epoch_s, reset);
	UAM_ASSERT_EQ(fixture.session.claude_quota_evidence_turn_serial, fixture.session.turn_serial);
	UAM_ASSERT_EQ(fixture.session.provider_usage.rate_limits.primary.used_percent, 100);
	fixture.Send({{"status", "allowed"}, {"rateLimitType", "five_hour"}});
	UAM_ASSERT_EQ(fixture.session.claude_quota_reset_epoch_s, int64_t{0});
	UAM_ASSERT_EQ(fixture.session.claude_quota_evidence_turn_serial, int64_t{0});
	UAM_ASSERT_EQ(fixture.session.provider_usage.rate_limits.primary.used_percent, 100);
#endif
}

UAM_TEST(ClaudeAllowanceClearsChangedNativeSessionAndPreservesSameSessionResume)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-allowance-reset");
	ClaudeAllowanceFixture fixture; fixture.app.data_root = temp.root;
	uam::AcpRateLimitsState& limits = fixture.session.provider_usage.rate_limits;
	limits.available = true; limits.updated_at_ms = 123;
	limits.primary.available = true; limits.primary.used_percent = 87; limits.primary.window_duration_minutes = 300;
	limits.primary.resets_at = uam::time::TimestampNowSec() + 3600;
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
	UAM_ASSERT(runtime.OnAcpHandleMessage(fixture.app, fixture.session, fixture.chat,
	    {{"type", "system"}, {"subtype", "init"}, {"session_id", fixture.session.session_id}}, nullptr));
	UAM_ASSERT(limits.available); UAM_ASSERT(limits.primary.available);
	UAM_ASSERT_EQ(limits.primary.used_percent, 87); UAM_ASSERT_EQ(limits.updated_at_ms, int64_t{123});
	UAM_ASSERT(runtime.OnAcpHandleMessage(fixture.app, fixture.session, fixture.chat,
	    {{"type", "system"}, {"subtype", "init"}, {"session_id", ""}}, nullptr));
	UAM_ASSERT(limits.available); UAM_ASSERT_EQ(limits.primary.used_percent, 87);
	UAM_ASSERT(runtime.OnAcpHandleMessage(fixture.app, fixture.session, fixture.chat,
	    {{"type", "system"}, {"subtype", "init"}, {"session_id", "new-allowance-native"}}, nullptr));
	UAM_ASSERT_EQ(fixture.session.session_id, std::string("new-allowance-native"));
	UAM_ASSERT(!limits.available); UAM_ASSERT(!limits.primary.available); UAM_ASSERT(!limits.secondary.available);
	UAM_ASSERT_EQ(limits.updated_at_ms, int64_t{0});
#endif
}

UAM_TEST(ClaudeAllowanceFloorsFractionalUsageWithoutBinaryWholePercentUndercounts)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeAllowanceFixture fixture;
	for (const std::pair<double, int>& sample : std::vector<std::pair<double, int>>{
	         {0.0, 0}, {0.29, 29}, {0.57, 57}, {0.58, 58}, {0.296, 29}, {0.996, 99},
	         {std::nextafter(1.0, 0.0), 99}, {1.0, 100}})
	{
		fixture.Send({{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", sample.first}});
		UAM_ASSERT(fixture.session.provider_usage.rate_limits.primary.available);
		UAM_ASSERT_EQ(fixture.session.provider_usage.rate_limits.primary.used_percent, sample.second);
	}
#endif
}

UAM_TEST(ClaudeAllowanceKeepsStaleWindowAgeUntilThatWindowRefreshes)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeAllowanceFixture fixture;
	uam::AcpRateLimitsState& limits = fixture.session.provider_usage.rate_limits;
	limits.available = true; limits.updated_at_ms = 1;
	limits.primary.available = true; limits.primary.used_percent = 87; limits.primary.window_duration_minutes = 300;
	const int64_t reset = uam::time::TimestampNowSec() + 3600;
	limits.primary.resets_at = reset;
	fixture.Send({{"status", "allowed"}, {"rateLimitType", "seven_day"}, {"utilization", 0.25}, {"resetsAt", reset + 86400}});
	UAM_ASSERT(limits.secondary.available); UAM_ASSERT_EQ(limits.secondary.used_percent, 25);
	UAM_ASSERT_EQ(limits.primary.used_percent, 87); UAM_ASSERT_EQ(limits.updated_at_ms, int64_t{1});
	fixture.Send({{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", 0.5}, {"resetsAt", reset}});
	UAM_ASSERT_EQ(limits.primary.used_percent, 50); UAM_ASSERT_EQ(limits.secondary.used_percent, 25);
	UAM_ASSERT(limits.updated_at_ms > 1);
#endif
}

UAM_TEST(ClaudeNativePermissionTranslationHonorsPlanCeiling)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ChatSession chat;
	chat.provider_id = "claude-cli";
	for (const std::pair<std::string, std::string>& choice : std::vector<std::pair<std::string, std::string>>{
	         {"aiReview", "auto"}, {"acceptEdits", "acceptEdits"}, {"off", "default"}, {"yolo", "default"}, {"medium", "auto"}})
	{
		chat.command_safety_tier = choice.first;
		for (const std::string mode : {"default", "plan"})
		{
			chat.approval_mode = mode;
			const std::vector<std::string> argv = uam::BuildAcpLaunchArgvForTests(chat);
			const std::vector<std::string>::const_iterator permission = std::ranges::find(argv, "--permission-mode");
			UAM_ASSERT(permission != argv.end() && permission + 1 != argv.end());
			UAM_ASSERT_EQ(*(permission + 1), mode == "plan" ? std::string("plan") : choice.second);
			UAM_ASSERT(!uam::ranges::Contains(argv, "--dangerously-skip-permissions"));
		}
	}
#endif
}

UAM_TEST(ClaudeConfirmedNativeAutomaticReviewKeepsResidualRequestsForUser)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string native_mode : {"auto", "default"})
	{
		TempDir temp("uam-claude-native-permission");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "native-permission";
		chat.provider_id = "claude-cli";
		chat.command_safety_tier = "aiReview";
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		session.running = true;
		session.processing = true;
		session.current_mode_id = native_mode;
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"type":"control_request","request_id":"native-review","request":{"subtype":"can_use_tool","tool_name":"Write","tool_use_id":"write","input":{"file_path":"example.txt","content":"Fixture"}}})"));
		UAM_ASSERT(session.waiting_for_permission);
		UAM_ASSERT_EQ(session.pending_permission.request_id_json, std::string("\"native-review\""));
		UAM_ASSERT(app.permission_review_tasks.empty());
		const bool attempted_review = std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& diagnostic)
		{
			return diagnostic.event == "permission_review";
		});
		UAM_ASSERT_EQ(attempted_review, native_mode != "auto");
	}
#endif
}

UAM_TEST(ClaudeNativeAutomaticModeMatchesWithoutWeakeningOtherModes)
{
	uam::AcpSessionState session;
	session.provider_id = "claude-cli";
	session.current_mode_id = "auto";
	UAM_ASSERT(uam::AcpSessionMatchesPermissionMode(session, "default", "aiReview"));
	UAM_ASSERT(uam::AcpSessionMatchesPermissionMode(session, "default", "medium"));
	UAM_ASSERT(!uam::AcpSessionMatchesPermissionMode(session, "plan", "aiReview"));
	UAM_ASSERT(!uam::AcpSessionMatchesPermissionMode(session, "default", "off"));
	UAM_ASSERT(!uam::AcpSessionMatchesPermissionMode(session, "acceptEdits", "acceptEdits"));
	session.current_mode_id = "default";
	UAM_ASSERT(uam::AcpSessionMatchesPermissionMode(session, "default", "aiReview"));
	session.current_mode_id = "plan";
	UAM_ASSERT(uam::AcpSessionMatchesPermissionMode(session, "plan", "aiReview"));
	UAM_ASSERT(!uam::AcpSessionMatchesPermissionMode(session, "default", "aiReview"));
	session.provider_id = "opencode-cli";
	session.current_mode_id = "auto";
	UAM_ASSERT(!uam::AcpSessionMatchesPermissionMode(session, "default", "aiReview"));
}

UAM_TEST(ClaudeNativeEditPromptsNeverGetParentAutoApproval)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string native_mode : {"auto", "acceptEdits"})
	{
		TempDir temp("uam-claude-residual-edit");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "residual-edit";
		chat.provider_id = "claude-cli";
		chat.command_safety_tier = "acceptEdits";
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		session.running = true;
		session.current_mode_id = native_mode;
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"type":"control_request","request_id":"protected-edit","request":{"subtype":"can_use_tool","tool_name":"Write","tool_use_id":"write","input":{"file_path":".claude/settings.json","content":"Fixture"}}})"));
		UAM_ASSERT(session.waiting_for_permission);
		UAM_ASSERT(session.last_error.empty());
		UAM_ASSERT(!std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& diagnostic)
		{
			return diagnostic.event == "write";
		}));
	}
#endif
}

UAM_TEST(ToolProjectionPreservesKindApprovalAndDetailsAcrossAllProviders)
{
	for (const std::string provider : {"claude-cli", "codex-cli", "opencode-cli", "gemini-cli", "copilot-cli"})
	{
		TempDir temp("uam-tool-projection");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "projection";
		chat.provider_id = provider;
		app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
		uam::AcpSessionState& session = *owned;
		session.chat_id = chat.id;
		session.provider_id = provider;
		session.tool_calls.push_back({.id = "read-1", .title = "README.md", .kind = "read", .status = "running", .content = "output", .args_json = "{}", .approval_status = "auto_approved", .task_id = "task-1", .child_activity = "Child output"});
		if (provider == "claude-cli") session.claude_live_background_task_ids.insert("task-1");
		app.acp_sessions.push_back(std::move(owned));
		uam::acp_detail::AppendToolTurnEventIfNeeded(session, "read-1");
		UAM_ASSERT(uam::acp_detail::SyncAcpToolCallsToAssistantMessage(app.chats.front(), session, true));
		const nlohmann::json acp_summary = uam::StateSerializer::Serialize(app)["chats"][0]["acpSession"];
		UAM_ASSERT_EQ(acp_summary["backgroundTaskCount"], provider == "claude-cli" ? nlohmann::json(1) : nlohmann::json(0));
		session.claude_live_background_task_ids.clear();
		UAM_ASSERT_EQ(uam::StateSerializer::Serialize(app)["chats"][0]["acpSession"]["backgroundTaskCount"], nlohmann::json(0));
		const nlohmann::json live = uam::StateSerializer::Serialize(app)["chats"][0]["acpSession"]["toolCalls"][0];
		const nlohmann::json saved = uam::StateSerializer::SerializeSession(app.chats.front())["messages"][0]["toolCalls"][0];
		for (const std::string field : {"title", "kind", "status", "approvalStatus", "content"}) UAM_ASSERT_EQ(live[field], saved[field]);
		UAM_ASSERT_EQ(saved["kind"], nlohmann::json("read"));
		session.tool_calls.front().status = "completed";
		UAM_ASSERT(uam::acp_detail::SyncAcpToolCallsToAssistantMessage(app.chats.front(), session, true));
		UAM_ASSERT(ChatRepository::SaveChat(temp.root, app.chats.front()));
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, chat.id);
		UAM_ASSERT(loaded.has_value());
		UAM_ASSERT(loaded->messages.front().tool_calls.front() == app.chats.front().messages.front().tool_calls.front());
		uam::AcpSessionState restored;
		uam::acp_detail::RestoreTurnEventsFromMessageBlocks(restored, loaded->messages.front());
		UAM_ASSERT_EQ(restored.tool_calls.front().kind, std::string("read"));
		UAM_ASSERT_EQ(restored.tool_calls.front().approval_status, std::string("auto_approved"));
		UAM_ASSERT_EQ(restored.tool_calls.front().child_activity, std::string("Child output"));
		const std::string digest = uam::StateSerializer::MessageDigest(*loaded);
		ChatSession changed = *loaded;
		changed.messages.front().tool_calls.front().kind = "execute";
		UAM_ASSERT(digest != uam::StateSerializer::MessageDigest(changed));
	}
}

UAM_TEST(AcpBackgroundTaskCountIncludesOnlyQueuedOrRunningRootChildren)
{
	TempDir temp("uam-background-task-count");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root;
	root.id = "root-chat";
	root.provider_id = "claude-cli";
	app.chats.push_back(root);
	ChatSession child;
	child.id = "child-transcript";
	child.provider_id = "claude-cli";
	app.chats.push_back(child);
	ChatSession codex_root;
	codex_root.id = "codex-root";
	codex_root.provider_id = "codex-cli";
	app.chats.push_back(codex_root);

	for (const auto& [id, root_id, transcript_id, status] : {
	         std::tuple{"queued-run", "root-chat", "child-transcript", "queued"},
	         std::tuple{"running-run", "root-chat", "child-transcript", "running"},
	         std::tuple{"codex-run", "codex-root", "", "queued"},
	         std::tuple{"unrelated-run", "other-root", "", "running"}})
	{
		AgentRun run;
		run.id = id;
		run.root_chat_id = root_id;
		run.transcript_chat_id = transcript_id;
		run.status = status;
		app.agent_runs.push_back(std::move(run));
	}

	auto owned = std::make_unique<uam::AcpSessionState>();
	owned->chat_id = root.id;
	owned->provider_id = root.provider_id;
	owned->claude_live_background_task_ids.insert("native-task");
	app.acp_sessions.push_back(std::move(owned));

	const auto summary_for = [&app](const std::string& chat_id)
	{
		const nlohmann::json state = uam::StateSerializer::Serialize(app);
		for (const nlohmann::json& chat_json : state["chats"])
			if (chat_json.value("id", std::string{}) == chat_id) return chat_json["acpSession"];
		return nlohmann::json{};
	};
	UAM_ASSERT_EQ(summary_for("root-chat")["backgroundTaskCount"], nlohmann::json(3));
	UAM_ASSERT_EQ(summary_for("child-transcript")["backgroundTaskCount"], nlohmann::json(0));
	UAM_ASSERT_EQ(summary_for("codex-root")["backgroundTaskCount"], nlohmann::json(1));

	for (AgentRun& run : app.agent_runs)
		if (run.status == "queued" || run.status == "running") run.status = "completed";
	UAM_ASSERT_EQ(summary_for("root-chat")["backgroundTaskCount"], nlohmann::json(1));
	app.acp_sessions.clear();
	UAM_ASSERT_EQ(summary_for("root-chat")["backgroundTaskCount"], nlohmann::json(0));
	for (AgentRun& run : app.agent_runs)
		if (run.root_chat_id == "root-chat") run.status = "running";
	UAM_ASSERT_EQ(summary_for("root-chat")["backgroundTaskCount"], nlohmann::json(2));
}

UAM_TEST(ClaudeToolTitlesUseArgumentsAndKeepUnknownToolsReadable)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-tool-titles");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "titles";
	chat.provider_id = "claude-cli";
	app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "claude-code-stream-json";
	session.processing = true;
	const auto check_title = [&](const std::string& name, const nlohmann::json& input, const std::string& expected)
	{
		const std::string id = "tool-" + std::to_string(session.tool_calls.size());
		const nlohmann::json frame = {{"type", "assistant"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", input}}})}}}};
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
		UAM_ASSERT_EQ(session.tool_calls.back().title, expected);
	};
	check_title("Bash", {{"command", "npm test"}}, "npm test");
	for (const std::string name : {"Read", "Write", "Edit", "MultiEdit"})
		check_title(name, {{"file_path", "C:\\work\\README.md"}}, "C:\\work\\README.md");
	check_title("Grep", {{"pattern", "failed"}}, "failed");
	check_title("Agent", {{"description", "Review tests"}}, "Review tests");
	check_title("CustomTool", {{"command", "private argument"}}, "CustomTool");
	check_title("Read", {{"file_path", 42}}, "Read");
#endif
}

UAM_TEST(ClaudeParentEnvelopeReplayDoesNotDuplicateNarration)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-parent-replay");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "claude-parent-replay";
	chat.provider_id = "claude-cli";
	app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "claude-code-stream-json";
	session.running = true;
	session.processing = true;
	nlohmann::json frame = {{"type", "assistant"}, {"uuid", "parent-frame"}, {"message", {{"content", nlohmann::json::array({{{"type", "text"}, {"text", "Parent answer"}}})}}}};
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, std::string("Parent answer"));
	// Identical text with a distinct native identity remains legitimate output.
	frame["uuid"] = "another-parent-frame";
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, std::string("Parent answerParent answer"));
	frame["uuid"] = "parent-frame";
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, std::string("Parent answerParent answer"));
	// Older envelopes without identity must not be deduplicated by their text.
	frame.erase("uuid");
	for (int index = 0; index < 2; ++index)
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, std::string("Parent answerParent answerParent answerParent answer"));
#endif
}

UAM_TEST(ClaudeSeenEnvelopeIdentitiesStayBoundedAndStillDropRecentRepeats)
{
	uam::AcpSessionState session;
	uam::RecentIdentitySet& seen = session.claude_seen_parent_messages;
	const std::size_t total = uam::RecentIdentitySet::kCapacity * 3;
	for (std::size_t index = 0; index < total; ++index)
	{
		UAM_ASSERT(seen.Insert("frame-" + std::to_string(index)));
		UAM_ASSERT(!seen.Insert("frame-" + std::to_string(index)));
	}
	UAM_ASSERT_EQ(seen.ids.size(), uam::RecentIdentitySet::kCapacity);
	UAM_ASSERT_EQ(seen.order.size(), uam::RecentIdentitySet::kCapacity);
	// Every identity inside the window is still a repeat; only the oldest beyond it is forgotten.
	UAM_ASSERT(!seen.Insert("frame-" + std::to_string(total - uam::RecentIdentitySet::kCapacity)));
	UAM_ASSERT(!seen.Insert("frame-" + std::to_string(total - 1)));
	UAM_ASSERT(seen.Insert("frame-0"));
	UAM_ASSERT_EQ(seen.ids.size(), uam::RecentIdentitySet::kCapacity);
}

UAM_TEST(ClaudeBackgroundAndChildEventsStayWithTheirOriginalTool)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-task-projection");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "claude-tasks";
	chat.provider_id = "claude-cli";
	app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "claude-code-stream-json";
	session.running = true;
	session.processing = true;
	const auto send = [&](const nlohmann::json& frame)
	{
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
	};
	send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "metadata-only"}, {"patch", {{"description", "Updated description"}}}});
	UAM_ASSERT(session.tool_calls.empty());
	send({{"type", "assistant"}, {"message", {{"content", nlohmann::json::array({{{"type", "text"}, {"text", "Parent narration"}}, {{"type", "tool_use"}, {"id", "agent-1"}, {"name", "Agent"}, {"input", {{"description", "Review tests"}}}}})}}}});
	// The launch receipt may arrive before the task lifecycle event.
	send({{"type", "user"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_result"}, {"tool_use_id", "agent-1"}, {"content", "Launched in background"}}})}}}});
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("completed"));
	send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "background-1"}, {"tool_use_id", "agent-1"}, {"task_type", "local_agent"}});
	send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "background-1"}, {"patch", {{"status", "paused"}}}});
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("paused"));
	send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "background-1"}, {"patch", {{"status", "running"}}}});
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("running"));
	send({{"type", "assistant"}, {"uuid", "child-frame"}, {"parent_tool_use_id", "agent-1"}, {"message", {{"content", nlohmann::json::array({{{"type", "text"}, {"text", "Child narration"}}, {{"type", "tool_use"}, {"id", "child-read"}, {"name", "Read"}, {"input", {{"file_path", "tests.cpp"}}}}})}}}});
	send({{"type", "assistant"}, {"uuid", "child-frame"}, {"parent_tool_use_id", "agent-1"}, {"message", {{"content", nlohmann::json::array({{{"type", "text"}, {"text", "Child narration"}}})}}}});
	send({{"type", "assistant"}, {"uuid", "child-string"}, {"parent_tool_use_id", "agent-1"}, {"message", {{"content", "Child string answer"}}}});
	send({{"type", "user"}, {"uuid", "child-image-result"}, {"parent_tool_use_id", "agent-1"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_result"}, {"tool_use_id", "child-read"}, {"content", nlohmann::json::array({{{"type", "image"}, {"source", {{"type", "base64"}, {"data", "PRIVATE_BINARY_PAYLOAD"}}}}})}}})}}}});
	send({{"type", "user"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_result"}, {"tool_use_id", "agent-1"}, {"content", "Launched in background"}}})}}}});
	UAM_ASSERT_EQ(session.tool_calls.size(), std::size_t{1});
	UAM_ASSERT(session.tool_calls.front().is_sub_agent);
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("running"));
	UAM_ASSERT_EQ(session.tool_calls.front().child_activity, std::string("Child narration\n\ntests.cpp\n\nChild string answer\n\n[Image]"));
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, std::string("Parent narration"));
	send({{"type", "system"}, {"subtype", "task_progress"}, {"task_id", "background-1"}, {"description", "Reading package.json"}, {"last_tool_name", "Read"}});
	send({{"type", "system"}, {"subtype", "task_progress"}, {"task_id", "background-1"}, {"description", "Reading package.json"}});
	UAM_ASSERT(session.tool_calls.front().child_activity.ends_with("Reading package.json"));
	UAM_ASSERT_EQ(session.tool_calls.front().child_activity.find("Reading package.json"), session.tool_calls.front().child_activity.rfind("Reading package.json"));
	send({{"type", "result"}, {"subtype", "success"}, {"result", "Done"}});
	// Model the next turn: a late notification must not move the earlier tool into it.
	session.tool_calls.clear();
	session.tool_call_message_indices.clear();
	session.turn_events.clear();
	session.current_assistant_message_index = -1;
	session.turn_assistant_message_index = -1;
	app.chats.front().messages.push_back({MessageRole::User, "Next question"});
	send({{"type", "system"}, {"subtype", "task_notification"}, {"task_id", "background-1"}, {"status", "completed"}, {"summary", "Tests passed"}});
	UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{2});
	UAM_ASSERT_EQ(app.chats.front().messages.front().tool_calls.front().status, std::string("completed"));
	UAM_ASSERT(app.chats.front().messages.back().tool_calls.empty());
	send({{"type", "system"}, {"subtype", "task_progress"}, {"task_id", "background-1"}});
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("completed"));
	UAM_ASSERT(session.turn_events.empty());
	// A delayed/replayed tool frame and result retain the earlier owner and terminal task summary.
	send({{"type", "assistant"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_use"}, {"id", "agent-1"}, {"name", "Agent"}, {"input", {{"description", "Review tests"}}}}})}}}});
	send({{"type", "user"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_result"}, {"tool_use_id", "agent-1"}, {"content", "Delayed launch receipt"}}})}}}});
	UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{2});
	UAM_ASSERT(app.chats.front().messages.back().tool_calls.empty());
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("completed"));
	UAM_ASSERT(session.tool_calls.front().content.find("Tests passed") != std::string::npos);
	send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "background-1"}, {"patch", {{"status", "killed"}}}});
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("cancelled"));
	const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(loaded.has_value());
	UAM_ASSERT_EQ(loaded->messages.front().tool_calls.front().child_activity, std::string("Child narration\n\ntests.cpp\n\nChild string answer\n\n[Image]\n\nReading package.json"));
#endif
}

UAM_TEST(ClaudeFirstTaskUpdateOwnsWorkAfterTheLaunchReceipt)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string status : {"pending", "running", "paused"})
	{
		TempDir temp("uam-claude-first-task-update");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "first-task-update";
		chat.provider_id = "claude-cli";
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		session.running = true;
		session.session_ready = true;
		session.processing = true;
		const auto send = [&](const nlohmann::json& frame)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
		};
		send({{"type", "assistant"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_use"}, {"id", "agent"}, {"name", "Agent"}, {"input", {{"description", "Review"}}}}})}}}});
		send({{"type", "user"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_result"}, {"tool_use_id", "agent"}, {"content", "Launched"}}})}}}});
		UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("completed"));
		send({{"type", "result"}, {"subtype", "success"}, {"result", "Parent finished"}});
		uam::acp_detail::ResetAcpTurnStreamState(session);
		send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "child"}, {"tool_use_id", "agent"}, {"patch", {{"status", status}}}});
		UAM_ASSERT_EQ(session.tool_calls.front().status, status);
		UAM_ASSERT(session.claude_live_background_task_ids.contains("child"));
		UAM_ASSERT(!uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{1});
		UAM_ASSERT_EQ(app.chats.front().messages.front().tool_calls.front().status, status);
		for (const std::string terminal : {"completed", "failed", "cancelled"})
		{
			send({{"type", "system"}, {"subtype", "task_notification"}, {"task_id", "child"}, {"status", terminal}});
			send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "child"}, {"tool_use_id", "agent"}, {"patch", {{"status", status}}}});
			send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "child"}, {"tool_use_id", "agent"}});
			UAM_ASSERT(session.claude_live_background_task_ids.empty());
			UAM_ASSERT_EQ(session.tool_calls.front().status, terminal);
		}
		// A first task update cannot undo an already-cancelled launch while Cancel is pending.
		session.tool_calls.push_back({.id = "cancelled-agent", .status = "cancelled"});
		session.cancel_requested = true;
		send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "cancelled-child"}, {"tool_use_id", "cancelled-agent"}, {"patch", {{"status", status}}}});
		UAM_ASSERT_EQ(session.tool_calls.back().status, std::string("cancelled"));
		UAM_ASSERT(session.claude_live_background_task_ids.empty());
	}
#endif
}

UAM_TEST(ClaudeParentFailureDoesNotSettleItsLiveNativeChildren)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-parent-failure");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "parent-failure";
	chat.provider_id = "claude-cli";
	app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "claude-code-stream-json";
	session.running = true;
	session.processing = true;
	const auto send = [&](const nlohmann::json& frame)
	{
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
	};
	send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "child"}, {"tool_use_id", "agent"}, {"task_type", "local_agent"}});
	send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "paused-child"}, {"tool_use_id", "paused-agent"}, {"patch", {{"status", "paused"}}}});
	send({{"type", "assistant"}, {"message", {{"content", nlohmann::json::array({{{"type", "tool_use"}, {"id", "read"}, {"name", "Read"}, {"input", {{"file_path", "parent.txt"}}}}})}}}});
	send({{"type", "result"}, {"subtype", "error_during_execution"}, {"is_error", true}, {"error", "Parent failed"}});
	UAM_ASSERT(!session.processing);
	UAM_ASSERT_EQ(session.lifecycle_state, std::string("error"));
	UAM_ASSERT_EQ(session.tool_calls[0].status, std::string("running"));
	UAM_ASSERT_EQ(session.tool_calls[1].status, std::string("paused"));
	UAM_ASSERT_EQ(session.tool_calls[2].status, std::string("failed"));
	UAM_ASSERT(session.claude_live_background_task_ids.contains("child"));
	UAM_ASSERT_EQ(app.chats.front().messages.front().tool_calls.front().status, std::string("running"));
	uam::acp_detail::ResetAcpTurnStreamState(session);
	send({{"type", "system"}, {"subtype", "task_progress"}, {"task_id", "child"}});
	UAM_ASSERT(session.claude_live_background_task_ids.contains("child"));
	send({{"type", "system"}, {"subtype", "task_notification"}, {"task_id", "child"}, {"status", "completed"}, {"summary", "Child finished"}});
	UAM_ASSERT(session.claude_live_background_task_ids.contains("paused-child"));
	send({{"type", "system"}, {"subtype", "task_notification"}, {"task_id", "paused-child"}, {"status", "cancelled"}});
	UAM_ASSERT(session.claude_live_background_task_ids.empty());
	UAM_ASSERT_EQ(app.chats.front().messages.front().tool_calls.front().status, std::string("completed"));
	UAM_ASSERT(ChatRepository::LoadLocalChat(temp.root, chat.id).has_value());
#endif
}

UAM_TEST(ClaudeImportPreservesBlockOrderAndNormalizesTaskNotifications)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-ordered-import");
	const fs::path workspace = temp.root / "workspace";
	std::string encoded = workspace.string();
	for (char& character : encoded) if (!std::isalnum(static_cast<unsigned char>(character))) character = '-';
	const fs::path project = temp.root / "claude" / "projects" / encoded;
	// Normalize the leaf before creating its parents; keep ordinary paths in Claude identity.
	fs::path native_history_file;
	std::string native_path_error;
	UAM_ASSERT(uam::io::NativeFilePath(project / "ordered.jsonl", native_history_file, native_path_error));
	struct NativeOwnedRootCleanup
	{
		fs::path root;
		~NativeOwnedRootCleanup()
		{
			std::error_code error;
			fs::remove_all(root, error);
		}
	} cleanup{native_history_file.parent_path().parent_path().parent_path().parent_path()};
	fs::path native_workspace;
	UAM_ASSERT(uam::io::NativeFilePath(workspace, native_workspace, native_path_error));
	fs::create_directories(native_workspace);
	fs::create_directories(native_history_file.parent_path());
	ScopedEnvVar claude_home("CLAUDE_CONFIG_DIR", (temp.root / "claude").string());
	ScopedEnvVar codex_home("CODEX_HOME", (temp.root / "codex").string());
	ScopedEnvVar copilot_home("COPILOT_HOME", (temp.root / "copilot").string());
	ScopedEnvVar gemini_home("GEMINI_CLI_HOME", (temp.root / "gemini").string());
	const auto record = [&](const std::string& id, const std::string& parent, const std::string& role, const nlohmann::json& content)
	{
		return nlohmann::json{{"uuid", id}, {"parentUuid", parent}, {"type", role}, {"cwd", workspace.string()}, {"message", {{"content", content}}}}.dump() + "\n";
	};
	const nlohmann::json content = nlohmann::json::array({{{"type", "text"}, {"text", "Before"}}, {{"type", "thinking"}, {"thinking", "Consider tests"}}, {{"type", "tool_use"}, {"id", "bash-1"}, {"name", "Bash"}, {"input", {{"command", "npm test"}}}}, {{"type", "text"}, {"text", "After"}}});
	const std::string notification = "<task-notification><task-id>task-1</task-id><tool-use-id>bash-1</tool-use-id><status>completed</status><summary>Tests passed</summary></task-notification>";
	UAM_ASSERT(uam::io::WriteTextFile(project / "ordered.jsonl", record("user", "", "user", "Run tests") + record("assistant", "user", "assistant", content) + record("notification", "assistant", "user", notification) + record("quoted", "notification", "user", "<task-notification>ordinary quoted text</task-notification>")));
	const ChatHistorySyncService::LocalHistoryDiscovery discovery = ChatHistorySyncService().DiscoverProviderChatsForFolder({"folder", "Workspace", workspace.string(), false});
	UAM_ASSERT(discovery.result.success);
	UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{1});
	const ChatSession& imported = discovery.chats.front();
	UAM_ASSERT_EQ(imported.messages.size(), std::size_t{3});
	UAM_ASSERT_EQ(imported.messages.back().content, std::string("<task-notification>ordinary quoted text</task-notification>"));
	const Message& assistant = imported.messages[1];
	UAM_ASSERT_EQ(assistant.blocks.size(), std::size_t{4});
	UAM_ASSERT_EQ(assistant.blocks[0].type, std::string("assistant_text"));
	UAM_ASSERT_EQ(assistant.blocks[1].type, std::string("thought"));
	UAM_ASSERT_EQ(assistant.blocks[2].type, std::string("tool_call"));
	UAM_ASSERT_EQ(assistant.blocks[3].text, std::string("After"));
	UAM_ASSERT_EQ(assistant.tool_calls.front().name, std::string("npm test"));
	UAM_ASSERT_EQ(assistant.tool_calls.front().kind, std::string("execute"));
	UAM_ASSERT_EQ(assistant.tool_calls.front().status, std::string("completed"));
	UAM_ASSERT_EQ(assistant.tool_calls.front().result_text, std::string("Tests passed"));
#endif
}

UAM_TEST(ClaudeAutoApprovalDoesNotReplaceExecutionStatus)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-approval-status");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "approval";
	chat.provider_id = "claude-cli";
	chat.command_safety_tier = "yolo";
	app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "claude-code-stream-json";
	session.processing = true;
	IPlatformProcessService& process = PlatformServicesFactory::Instance().process_service;
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd", "/C", "more > NUL"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "cat >/dev/null"};
#endif
	std::string error;
	UAM_ASSERT(process.StartStdioProcess(session, temp.root, argv, &error));
	session.running = true;
	struct Cleanup
	{
		IPlatformProcessService& process;
		uam::AcpSessionState& session;
		~Cleanup() { process.StopStdioProcess(session, true); process.CloseStdioProcessHandles(session); }
	} cleanup{process, session};
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"type":"control_request","request_id":"permission","request":{"subtype":"can_use_tool","tool_name":"Bash","tool_use_id":"bash-1","input":{"command":"npm test"}}})"));
	UAM_ASSERT(!session.waiting_for_permission);
	UAM_ASSERT_EQ(session.tool_calls.front().approval_status, std::string("auto_approved"));
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("pending"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"bash-1","name":"Bash","input":{"command":"npm test"}}]}})"));
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("running"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"bash-1","content":"Passed"}]}})"));
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("completed"));
	UAM_ASSERT_EQ(app.chats.front().messages.front().tool_calls.front().approval_status, std::string("auto_approved"));
#endif
}

UAM_TEST(ToolApprovalDecisionPreservesExecutionAndCancelsDeniedWork)
{
	uam::AcpSessionState session;
	session.tool_calls.push_back({.id = "tool", .title = "npm test", .kind = "execute", .status = "running"});
	session.pending_permission.tool_call_id = "tool";
	session.pending_permission.options = {{"allow", "Allow", "allow_once"}, {"deny", "Deny", "reject_once"}};
	uam::acp_detail::RecordAcpPermissionDecision(session, "allow", false);
	UAM_ASSERT_EQ(session.tool_calls.front().approval_status, std::string("approved"));
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("running"));
	uam::acp_detail::RecordAcpPermissionDecision(session, "deny", false);
	UAM_ASSERT_EQ(session.tool_calls.front().approval_status, std::string("denied"));
	UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("cancelled"));
}

UAM_TEST(LegacyToolApprovalDoesNotInventPendingExecution)
{
	TempDir temp("uam-legacy-tool-approval");
	ChatSession chat;
	chat.id = "legacy-approval";
	chat.messages.push_back({MessageRole::Assistant, "Finished"});
	chat.messages.front().tool_calls.push_back({.id = "tool", .name = "Bash", .status = "auto_approved"});
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
	const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(loaded.has_value());
	const ToolCall& tool = loaded->messages.front().tool_calls.front();
	UAM_ASSERT_EQ(tool.approval_status, std::string("auto_approved"));
	UAM_ASSERT_EQ(tool.status, std::string("unknown"));
	UAM_ASSERT(!uam::acp_statuses::IsActiveStatus(tool.status));
}


UAM_TEST(ClaudeNativeBackgroundTasksPreventIdleShutdownUntilTheirOwnTerminalEvent)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string terminal : {"completed", "failed", "cancelled", "killed"})
	{
		TempDir temp("uam-claude-background-idle");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "claude-background-idle";
		chat.provider_id = "claude-cli";
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		session.running = true;
		session.session_ready = true;
		session.processing = true;
		const auto send = [&](const nlohmann::json& frame)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
		};
		send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "background-owned"}, {"tool_use_id", "agent-owned"}, {"task_type", "local_agent"}});
		send({{"type", "result"}, {"subtype", "success"}, {"result", "Parent finished"}});
		UAM_ASSERT(!session.processing);
		UAM_ASSERT_EQ(session.lifecycle_state, std::string("ready"));
		UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("running"));
		UAM_ASSERT(!uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		// A new parent turn resets streamed tools, but does not end the existing native task.
		uam::acp_detail::ResetAcpTurnStreamState(session);
		UAM_ASSERT(session.tool_calls.empty());
		UAM_ASSERT(!uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		// Saved running tools do not establish ownership for a fresh or resumed process.
		uam::AcpSessionState fresh;
		fresh.provider_id = session.provider_id;
		fresh.running = true;
		fresh.session_ready = true;
		fresh.lifecycle_state = "ready";
		UAM_ASSERT(uam::AcpSessionCanIdleShutdown(fresh, app.chats.front()));
		// The idle parent is disconnected, but an unauthenticated proxy exit proves nothing about its tasks.
		session.process_execution_host_id = "ssh-fixture";
		uam::acp_detail::MarkAcpProcessExited(session, &app.chats.front(), true, 70, false);
		UAM_ASSERT(session.claude_live_background_task_ids.contains("background-owned"));
		session.running = true;
		session.session_ready = true;
		session.lifecycle_state = "ready";
		UAM_ASSERT(!uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "background-owned"}, {"patch", {{"status", "paused"}}}});
		UAM_ASSERT(!uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		send({{"type", "system"}, {"subtype", "task_notification"}, {"task_id", "unrelated-task"}, {"status", "completed"}});
		UAM_ASSERT(!uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		send({{"type", "system"}, {"subtype", "task_notification"}, {"task_id", "background-owned"}, {"status", terminal}});
		UAM_ASSERT(session.claude_live_background_task_ids.empty());
		UAM_ASSERT(uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		// A replayed progress frame cannot resurrect a settled task's idle ownership.
		send({{"type", "system"}, {"subtype", "task_progress"}, {"task_id", "background-owned"}});
		UAM_ASSERT(uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		// Fresh runtime reset and authenticated native exit both discard this process's task ownership.
		send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "reset-task"}});
		UAM_ASSERT(!session.claude_live_background_task_ids.empty());
		uam::acp_detail::ResetAcpRuntimeState(app, session, app.chats.front());
		UAM_ASSERT(session.claude_live_background_task_ids.empty());
		session.running = true;
		session.session_ready = true;
		session.lifecycle_state = "ready";
		UAM_ASSERT(uam::AcpSessionCanIdleShutdown(session, app.chats.front()));
		send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "native-exit-task"}});
		session.remote_source_exit_reported = true;
		uam::acp_detail::MarkAcpProcessExited(session, &app.chats.front(), true, 0, false);
		UAM_ASSERT(session.claude_live_background_task_ids.empty());
		session.remote_source_exit_reported = false;
		session.process_execution_host_id = "local";
		session.running = true;
		session.session_ready = true;
		session.lifecycle_state = "ready";
		send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "local-exit-task"}});
		uam::acp_detail::MarkAcpProcessExited(session, &app.chats.front(), true, 0, false);
		UAM_ASSERT(session.claude_live_background_task_ids.empty());
	}
	// Exercise the real idle-exit and startup reset paths, without launching SSH or a provider.
	for (const std::string exit_kind : {"proxy", "missing", "native"})
	{
		TempDir temp("uam-claude-background-reconnect");
		uam::AppState app;
		app.data_root = temp.root;
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		ExecutionHost host;
		host.id = "background-fixture-host";
		host.transport = "ssh";
		host.ssh_alias = "background-fixture-host";
		host.platform = "linux";
		host.runner_status = "ready";
		host.runner_protocol_version = -1; // Rejected before StartStdioProcess, even with a packaged runner.
		app.settings.execution_hosts = {host};
		ChatSession chat;
		chat.id = "background-reconnect";
		chat.provider_id = "claude-cli";
		chat.execution_host_id = host.id;
		chat.workspace_directory = "/fixture/background-workspace";
		chat.remote_process_exists = true;
		chat.remote_process_control_token = "fixture-authority";
		chat.uam_control_enabled = false;
		app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
		uam::AcpSessionState& session = *owned;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		session.process_execution_host_id = host.id;
		session.running = true;
		session.session_ready = true;
		session.lifecycle_state = "ready";
		app.acp_sessions.push_back(std::move(owned));
		IPlatformProcessService& process = PlatformServicesFactory::Instance().process_service;
		struct ProcessCleanup
		{
			IPlatformProcessService& process;
			uam::AcpSessionState& session;
			~ProcessCleanup()
			{
				process.StopStdioProcess(session, true);
				process.CloseStdioProcessHandles(session);
			}
		} cleanup{process, session};
#if defined(_WIN32)
		const std::vector<std::string> argv = {"cmd.exe", "/d", "/c", exit_kind == "native" ? "exit /b 0" : exit_kind == "missing" ? "echo The remote process does not exist. 1>&2 & exit /b 70" : "exit /b 70"};
#else
		const std::vector<std::string> argv = {"/bin/sh", "-c", exit_kind == "native" ? "exit 0" : exit_kind == "missing" ? "printf 'The remote process does not exist.\\n' >&2; exit 70" : "exit 70"};
#endif
		std::string launch_error;
		UAM_ASSERT(process.StartStdioProcess(session, temp.root, argv, &launch_error));
		session.process_execution_host_id = host.id;
		int exit_code = -1;
		bool exited = false;
		for (int attempt = 0; attempt < 200 && !exited; ++attempt)
		{
			exited = process.PollStdioProcessExited(session, &exit_code);
			if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(exited);
		UAM_ASSERT_EQ(exit_code, exit_kind == "native" ? 0 : 70);
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"type":"system","subtype":"task_started","task_id":"surviving-task"})"));
		session.process_exit_observed = true;
		session.observed_process_exit_code = exit_kind == "native" ? 0 : 70;
		session.remote_source_exit_reported = exit_kind == "native";
		for (int attempt = 0; attempt < 200 && session.running; ++attempt)
		{
			(void)uam::PollAllAcpSessions(app);
			if (session.running) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(!session.running);
		const bool surviving_process = exit_kind == "proxy";
		UAM_ASSERT_EQ(session.claude_live_background_task_ids.contains("surviving-task"), surviving_process);
		const std::optional<ChatSession> stopped_history = ChatRepository::LoadLocalChat(temp.root, chat.id);
		UAM_ASSERT(stopped_history.has_value());
		UAM_ASSERT_EQ(stopped_history->messages.front().tool_calls.front().status, std::string(surviving_process ? "running" : "failed"));
		UAM_ASSERT_EQ(session.recovering_remote_process, surviving_process);
		UAM_ASSERT(!session.recovering_remote_turn);
		UAM_ASSERT_EQ(app.chats.front().remote_process_exists, surviving_process);
		UAM_ASSERT(session.queued_prompt.empty());
		UAM_ASSERT(session.queued_user_prompts.empty());
		UAM_ASSERT(app.chats.front().remote_pending_requests.empty());
		UAM_ASSERT(app.chats.front().remote_interaction_responses.empty());
		UAM_ASSERT(app.chats.front().remote_prompt_delivery_id.empty());
		std::string error;
		UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, session, app.chats.front(), &error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT_EQ(session.claude_live_background_task_ids.contains("surviving-task"), surviving_process);
		UAM_ASSERT_EQ(app.chats.front().remote_process_exists, surviving_process);
		UAM_ASSERT(!session.running);
		UAM_ASSERT(session.queued_prompt.empty());
		UAM_ASSERT(app.chats.front().remote_pending_requests.empty());
		UAM_ASSERT(app.chats.front().remote_interaction_responses.empty());
	}
#endif
}

UAM_TEST(ClaudeConfirmedProcessExitSettlesChildrenAcrossParentTurns)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string exit_kind : {"proxy", "native", "local"})
	{
		TempDir temp("uam-claude-child-process-exit");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "child-exit";
		chat.provider_id = "claude-cli";
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		session.running = true;
		session.session_ready = true;
		session.processing = true;
		const auto send = [&](const nlohmann::json& frame)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
		};
		for (const std::string id : {"running", "paused", "completed"})
		{
			send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", id}, {"tool_use_id", "agent-" + id}});
			if (id != "running") send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", id}, {"patch", {{"status", id}}}});
		}
		send({{"type", "result"}, {"subtype", "success"}, {"result", "Parent finished"}});
		uam::acp_detail::ResetAcpTurnStreamState(session);
		// Restore one live child into the current projection, leaving the other only in history.
		send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "paused"}, {"patch", {{"status", "paused"}}}});
		const bool confirmed_exit = exit_kind != "proxy";
		session.process_execution_host_id = exit_kind == "local" ? "local" : "ssh-fixture";
		session.remote_source_exit_reported = exit_kind == "native";
		uam::acp_detail::MarkAcpProcessExited(session, &app.chats.front(), true, exit_kind == "local" ? 0 : 70, false);
		UAM_ASSERT_EQ(session.claude_live_background_task_ids.empty(), confirmed_exit);
		const Message& saved = app.chats.front().messages.front();
		UAM_ASSERT_EQ(saved.tool_calls[0].status, std::string(confirmed_exit ? "failed" : "running"));
		UAM_ASSERT_EQ(saved.tool_calls[1].status, std::string(confirmed_exit ? "failed" : "paused"));
		UAM_ASSERT_EQ(session.tool_calls.front().status, std::string(confirmed_exit ? "failed" : "paused"));
		UAM_ASSERT_EQ(saved.tool_calls[2].status, std::string("completed"));
		UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{1});
	}
#endif
}

UAM_TEST(ClaudeIdleLocalChildExitPersistsSettlementThroughProductionPolling)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const int code : {0, 70})
	{
		TempDir temp("uam-claude-idle-child-poll");
		uam::AppState app;
		app.data_root = temp.root;
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		ChatSession chat;
		chat.id = "idle-child-poll";
		chat.provider_id = "claude-cli";
		chat.workspace_directory = temp.root.string();
		chat.uam_control_enabled = false;
		app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
		uam::AcpSessionState& session = *owned;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		app.acp_sessions.push_back(std::move(owned));
		IPlatformProcessService& process = PlatformServicesFactory::Instance().process_service;
		struct Cleanup
		{
			IPlatformProcessService& process;
			uam::AcpSessionState& session;
			~Cleanup() { process.StopStdioProcess(session, true); process.CloseStdioProcessHandles(session); }
		} cleanup{process, session};
#if defined(_WIN32)
		const std::vector<std::string> argv = {"cmd.exe", "/d", "/c", "exit /b " + std::to_string(code)};
#else
		const std::vector<std::string> argv = {"/bin/sh", "-c", "exit " + std::to_string(code)};
#endif
		std::string error;
		UAM_ASSERT(process.StartStdioProcess(session, temp.root, argv, &error));
		session.process_execution_host_id = "local";
		session.running = true;
		session.session_ready = true;
		session.processing = true;
		const auto send = [&](const nlohmann::json& frame)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
		};
		for (const std::string id : {"running", "paused"})
		{
			send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", id}, {"tool_use_id", "agent-" + id}});
			if (id == "paused") send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", id}, {"patch", {{"status", id}}}});
		}
		send({{"type", "result"}, {"subtype", "success"}, {"result", "Parent finished"}});
		uam::acp_detail::ResetAcpTurnStreamState(session);
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
		const std::optional<ChatSession> before = ChatRepository::LoadLocalChat(temp.root, chat.id);
		UAM_ASSERT(before.has_value());
		UAM_ASSERT_EQ(before->messages.front().tool_calls.front().status, std::string("running"));
		for (int attempt = 0; attempt < 200 && session.running; ++attempt)
		{
			(void)uam::PollAllAcpSessions(app);
			if (session.running) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(!session.running);
		UAM_ASSERT(session.claude_live_background_task_ids.empty());
		UAM_ASSERT_EQ(session.last_exit_code, code);
		// The exit settlement is saved by the background chat save the poll queues, as in production.
		for (int attempt = 0; attempt < 500 && (!app.pending_chat_save_at_by_chat_id.empty() || !app.pending_chat_save_tasks.empty()); ++attempt)
		{
			(void)uam::FlushPendingChatSaves(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty() && app.pending_chat_save_tasks.empty());
		const std::optional<ChatSession> after = ChatRepository::LoadLocalChat(temp.root, chat.id);
		UAM_ASSERT(after.has_value());
		UAM_ASSERT_EQ(after->messages.front().tool_calls[0].status, std::string("failed"));
		UAM_ASSERT_EQ(after->messages.front().tool_calls[1].status, std::string("failed"));
		UAM_ASSERT_EQ(after->messages.size(), before->messages.size());
	}
#endif
}

namespace
{
	void CheckClaudeExplicitStop(const std::string& kind)
	{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		TempDir temp("uam-claude-child-explicit-stop");
		uam::AppState app;
		app.data_root = temp.root;
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		ChatSession chat;
		chat.id = "child-explicit-stop";
		chat.provider_id = "claude-cli";
		chat.execution_host_id = kind.starts_with("local") || kind == "shutdown-local" ? "local" : "ssh-fixture";
		chat.uam_control_enabled = false;
		app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
		uam::AcpSessionState& session = *owned;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		app.acp_sessions.push_back(std::move(owned));
		IPlatformProcessService& process = PlatformServicesFactory::Instance().process_service;
		struct Cleanup
		{
			IPlatformProcessService& process;
			uam::AppState& app;
			~Cleanup()
			{
				for (const auto& stop : app.pending_acp_remote_stops)
					if (stop != nullptr) { process.StopStdioProcess(*stop, true); process.CloseStdioProcessHandles(*stop); }
				for (const auto& current : app.acp_sessions)
					if (current != nullptr) { process.StopStdioProcess(*current, true); process.CloseStdioProcessHandles(*current); }
			}
		} cleanup{process, app};
		const int code = kind.ends_with("unconfirmed") ? 70 : 0;
	#if defined(_WIN32)
		const fs::path actor = temp.root / "stop-actor.ps1";
		const std::string body = kind == "local-delayed"
		    ? R"([void][Console]::ReadLine(); [Console]::WriteLine('{"type":"system","subtype":"task_updated","task_id":"running","patch":{"status":"completed"}}'); [Console]::Error.WriteLine('late stop stderr'); exit 0)"
		    : "[void][Console]::ReadLine(); exit " + std::to_string(code);
		UAM_ASSERT(uam::io::WriteTextFile(actor, body));
		const std::vector<std::string> argv = {"powershell.exe", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", actor.string()};
	#else
		const std::vector<std::string> argv = {"/bin/sh", "-c", kind == "local-delayed" ? "IFS= read -r line; printf '%s\\n' '{\"type\":\"system\",\"subtype\":\"task_updated\",\"task_id\":\"running\",\"patch\":{\"status\":\"completed\"}}'; printf 'late stop stderr\\n' >&2; exit 0" : "IFS= read -r line; exit " + std::to_string(code)};
	#endif
		std::string error;
		UAM_ASSERT(process.StartStdioProcess(session, temp.root, argv, &error));
		session.process_execution_host_id = chat.execution_host_id;
		session.running = true;
		session.session_ready = true;
		session.processing = true;
		const auto send = [&](const nlohmann::json& frame)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame.dump()));
		};
		for (const std::string id : {"running", "paused", "completed"})
		{
			if (kind == "local-current" && id == "paused") continue;
			send({{"type", "system"}, {"subtype", "task_started"}, {"task_id", id}, {"tool_use_id", "agent-" + id}});
			if (id != "running") send({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", id}, {"patch", {{"status", id}}}});
		}
		send({{"type", "result"}, {"subtype", "success"}, {"result", "Parent finished"}});
		if (kind != "local-current") uam::acp_detail::ResetAcpTurnStreamState(session);
		const bool shutdown = kind.starts_with("shutdown");
		if (kind == "shutdown-local")
		{
			session.queue_held = true;
			session.queued_user_prompts.push_back({.text = "Keep held intent", .id = "held"});
			app.chats.front().acp_queue_held = true;
			app.chats.front().acp_queued_prompts.assign(session.queued_user_prompts.begin(), session.queued_user_prompts.end());
		}
		if (shutdown) uam::FastStopAcpSessionsForExit(app);
		else
		{
			if (kind == "local-delayed")
			{
				// Reproduce an observer which returned before this owned process's final exit/output.
				UAM_ASSERT(process.WriteToStdioProcess(session, "finish\n", 7, &error));
				bool exited = false;
				for (int attempt = 0; attempt < 200 && !exited; ++attempt)
				{
					exited = process.PollStdioProcessExited(session);
					if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
				UAM_ASSERT(exited);
				uam::AsyncAcpProcessStopTask task;
				task.chat_id = chat.id;
				task.turn_serial = session.turn_serial;
				task.observe_exit = true;
				task.result = std::make_shared<uam::platform::ObservedProcessStopResult>();
				task.finished = std::make_shared<std::atomic<bool>>(true);
				task.owned_process = std::make_shared<uam::platform::StdioProcessPlatformFields>();
				uam::TransferStdioProcessFields(session, *task.owned_process);
				app.acp_process_stop_tasks.push_back(std::move(task));
				session.running = false;
				session.local_stop_pending = true;
			}
			else (void)uam::StopAcpSession(app, chat.id);
			UAM_ASSERT_EQ(session.claude_live_background_task_ids.size(), kind == "local-current" ? std::size_t{1} : std::size_t{2});
			if (kind == "local-relaunch")
			{
				// Fail before attempting a launch if Stop has not established its admission gate.
				UAM_ASSERT(session.local_stop_pending);
				UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, session, app.chats.front(), &error));
				UAM_ASSERT(error.find("stopping") != std::string::npos);
				UAM_ASSERT(!session.claude_live_background_task_ids.empty());
				session.stdout_buffer += nlohmann::json({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "late"}, {"tool_use_id", "agent-late"}}).dump() + "\n";
				session.stdout_buffer += nlohmann::json({{"type", "system"}, {"subtype", "task_updated"}, {"task_id", "late-paused"}, {"tool_use_id", "agent-late-paused"}, {"patch", {{"status", "paused"}}}}).dump() + "\n";
			}
		}
		bool stop_published = false;
		for (int attempt = 0; attempt < 300 && (!app.pending_acp_remote_stops.empty() || !app.acp_process_stop_tasks.empty()); ++attempt)
		{
			stop_published = uam::PollAllAcpSessions(app) || stop_published;
			if (!app.pending_acp_remote_stops.empty() || !app.acp_process_stop_tasks.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(app.pending_acp_remote_stops.empty());
		UAM_ASSERT(app.acp_process_stop_tasks.empty());
		const bool confirmed = !kind.ends_with("unconfirmed");
		if (shutdown) UAM_ASSERT(app.acp_sessions.empty());
		else
		{
			UAM_ASSERT_EQ(session.claude_live_background_task_ids.empty(), confirmed);
			if (confirmed) UAM_ASSERT(stop_published);
		}
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(temp.root, chat.id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT_EQ(saved->messages.front().tool_calls[0].status, std::string(kind == "local-delayed" ? "completed" : confirmed ? "cancelled" : "running"));
		if (kind == "local-delayed") UAM_ASSERT(session.recent_stderr.find("late stop stderr") != std::string::npos);
		if (kind != "local-current") UAM_ASSERT_EQ(saved->messages.front().tool_calls[1].status, std::string(confirmed ? "cancelled" : "paused"));
		const std::size_t completed_index = kind == "local-current" ? 1 : 2;
		UAM_ASSERT_EQ(saved->messages.front().tool_calls[completed_index].status, std::string("completed"));
		if (kind == "local-relaunch")
		{
			std::size_t late_tasks = 0;
			for (const Message& message : saved->messages)
				for (const ToolCall& tool : message.tool_calls)
					if (tool.task_id == "late" || tool.task_id == "late-paused")
					{
						++late_tasks;
						UAM_ASSERT_EQ(tool.status, std::string("cancelled"));
					}
			UAM_ASSERT_EQ(late_tasks, std::size_t{2});
		}
		if (kind == "shutdown-local")
		{
			UAM_ASSERT(saved->acp_queue_held);
			UAM_ASSERT_EQ(saved->acp_queued_prompts.size(), std::size_t{1});
			UAM_ASSERT_EQ(saved->acp_queued_prompts.front().id, std::string("held"));
		}
#else
		(void)kind;
#endif
	}
}

UAM_TEST(ClaudeExplicitStopsSettleChildrenOnlyAfterConfirmedTermination)
{
	for (const std::string kind : {"local", "local-current", "local-delayed", "remote-confirmed", "remote-unconfirmed", "shutdown-confirmed", "shutdown-unconfirmed"})
		CheckClaudeExplicitStop(kind);
}

UAM_TEST(ClaudeLocalChildStopBlocksImmediateReplacementLaunch)
{
	CheckClaudeExplicitStop("local-relaunch");
}

UAM_TEST(ClaudeLocalShutdownPersistsHistoricalChildSettlement)
{
	CheckClaudeExplicitStop("shutdown-local");
}

UAM_TEST(ClaudeFiveHourQuotaOwnsSettledTurnWithoutReplayingAcceptedWork)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-quota");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "quota-chat";
	chat.provider_id = "claude-cli";
	chat.native_session_id = "quota-native";
	Message user;
	user.role = MessageRole::User;
	user.content = "Already accepted prompt";
	chat.messages.push_back(user);
	app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "claude-code-stream-json";
	session.session_id = chat.native_session_id;
	session.processing = true;
	session.prompt_request_id = 0;
	session.turn_serial = 1;
	session.turn_user_message_index = 0;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), nlohmann::json({
	    {"type", "assistant"}, {"session_id", chat.native_session_id}, {"error", "rate_limit"},
	    {"message", {{"content", nlohmann::json::array()}}}}).dump()));
	const int64_t reset = uam::time::TimestampNowSec() + 3600;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), nlohmann::json({
	    {"type", "rate_limit_event"}, {"session_id", chat.native_session_id},
	    {"rate_limit_info", {{"status", "rejected"}, {"rateLimitType", "five_hour"}, {"resetsAt", reset}}}}).dump()));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), nlohmann::json({
	    {"type", "result"}, {"session_id", chat.native_session_id}, {"subtype", "success"},
	    {"is_error", true}, {"result", "You've hit your session limit"}}).dump()));
	UAM_ASSERT(session.last_error.find("You've hit your session limit") != std::string::npos);
	UAM_ASSERT_EQ(session.lifecycle_state, std::string("waiting_quota"));
	UAM_ASSERT_EQ(uam::acp_detail::ClaudeLimitResetsAt(app, app.chats.front(), &session), reset);
	UAM_ASSERT(session.queued_prompt.empty());
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, user.content);
#endif
}

namespace
{
	struct ClaudeQuotaFixture
	{
		TempDir temp{"uam-quota-boundary"};
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;
		int64_t now = uam::time::TimestampNowSec();
		std::unique_ptr<ScopedEnvVar> fixture_path;
		InjectedAcpInput injected_input;
		ClaudeQuotaFixture()
		{
#if !defined(_WIN32)
			const fs::path stub = temp.root / "claude";
			UAM_ASSERT(uam::io::WriteTextFile(stub, "#!/bin/sh\nexit 93\n"));
			fs::permissions(stub, fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
			fixture_path = std::make_unique<ScopedEnvVar>("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or(""));
#endif
			app.data_root = temp.root;
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			app.runtime_cli_versions_by_provider_id["claude-cli"].checked = true;
			app.runtime_cli_versions_by_provider_id["claude-cli"].supported = true;
			ChatSession chat;
			chat.id = "quota-boundary";
			chat.provider_id = "claude-cli";
			chat.native_session_id = "33333333-3333-4333-8333-333333333333";
			chat.workspace_directory = temp.root.string();
			chat.approval_mode = "default";
			chat.messages.push_back(Message{MessageRole::User, "ACCEPTED-PROMPT-MUST-NOT-REPLAY"});
			app.chats.push_back(chat);
			std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
			session = owned.get();
			session->chat_id = chat.id;
			session->provider_id = chat.provider_id;
			session->protocol_kind = "claude-code-stream-json";
			session->session_id = chat.native_session_id;
			session->process_execution_host_id = "local";
			session->processing = true;
			session->prompt_request_id = 0;
			session->turn_serial = 1;
			session->turn_user_message_index = 0;
			session->active_uam_agent_definition_hash = "builtin-build-v1";
			session->launch_model_options_captured = true; // An owned launch with known Default options, not an unknown reattachment.
			app.acp_sessions.push_back(std::move(owned));
		}
		~ClaudeQuotaFixture()
		{
			SettleAppBackgroundWork(app);
			uam::FastStopAcpSessionsForExit(app);
		}
		nlohmann::json Event() const
		{
			return {{"type", "rate_limit_event"}, {"session_id", app.chats.front().native_session_id},
			    {"rate_limit_info", {{"status", "rejected"}, {"rateLimitType", "five_hour"}, {"resetsAt", now + 60},
			        {"overageStatus", "rejected"}, {"overageDisabledReason", "org_level_disabled"}, {"isUsingOverage", false}}}};
		}
		nlohmann::json Result() const
		{
			return {{"type", "result"}, {"session_id", app.chats.front().native_session_id},
			    {"subtype", "success"}, {"is_error", true}, {"result", "You've hit your session limit"}};
		}
		void Send(const nlohmann::json& message)
		{
			if (message.value("type", "") == "rate_limit_event")
				UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, app.chats.front(), nlohmann::json({
				    {"type", "assistant"}, {"session_id", app.chats.front().native_session_id}, {"error", "rate_limit"},
				    {"message", {{"content", nlohmann::json::array()}}}}).dump()));
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, app.chats.front(), message.dump()));
		}
		void Wait()
		{
			Send(Event());
			Send(Result());
			UAM_ASSERT_EQ(app.chats.front().claude_quota_continuation.state, std::string("waiting"));
		}
	};
}

UAM_TEST(ClaudeQuotaRejectsUntrustworthyResetsAndNonFiveHourWindows)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string invalid : {"allowed", "weekly", "overage", "missing", "string", "fraction", "past", "far", "overflow", "wrong-session", "mixed-week", "bad-windows", "mismatched-reset", "using-overage"})
	{
		ClaudeQuotaFixture fixture;
		nlohmann::json event = fixture.Event();
		nlohmann::json& info = event["rate_limit_info"];
		if (invalid == "allowed") info["status"] = "allowed_warning";
		if (invalid == "weekly") info["rateLimitType"] = "seven_day_opus";
		if (invalid == "overage") info["rateLimitType"] = "overage";
		if (invalid == "missing") info.erase("resetsAt");
		if (invalid == "string") info["resetsAt"] = std::to_string(fixture.now + 60);
		if (invalid == "fraction") info["resetsAt"] = static_cast<double>(fixture.now) + 60.5;
		if (invalid == "past") info["resetsAt"] = fixture.now - 1;
		if (invalid == "far") info["resetsAt"] = fixture.now + 20000;
		if (invalid == "overflow") info["resetsAt"] = std::numeric_limits<uint64_t>::max();
		if (invalid == "wrong-session") event["session_id"] = "foreign";
		if (invalid == "mixed-week") info["unifiedWindows"] = {{"seven_day", {{"utilization", 1.0}, {"resetsAt", fixture.now + 86400}}}};
		if (invalid == "bad-windows") info["unifiedWindows"] = nlohmann::json::array();
		if (invalid == "mismatched-reset") info["unifiedWindows"] = {{"five_hour", {{"utilization", 1.0}, {"resetsAt", fixture.now + 120}}}};
		if (invalid == "using-overage") info["isUsingOverage"] = true;
		fixture.Send(event);
		fixture.Send(fixture.Result());
		UAM_ASSERT(fixture.app.chats.front().claude_quota_continuation.id.empty());
	}
#endif
}

UAM_TEST(ClaudeQuotaRequiresAcceptedTerminalFailureAndClearsStaleEvidence)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string boundary : {"undelivered", "cancelled", "new-turn", "allowed-later", "success", "other-failure", "foreign-result", "duplicate-result", "event-alone"})
	{
		ClaudeQuotaFixture fixture;
		fixture.Send(fixture.Event());
		if (boundary == "event-alone") { UAM_ASSERT(fixture.app.chats.front().claude_quota_continuation.id.empty()); continue; }
		if (boundary == "undelivered") fixture.app.chats.front().messages.front().acp_prompt_not_sent = true;
		if (boundary == "cancelled") fixture.session->cancel_requested = true;
		if (boundary == "new-turn") ++fixture.session->turn_serial;
		if (boundary == "allowed-later") { nlohmann::json event = fixture.Event(); event["rate_limit_info"]["status"] = "allowed"; fixture.Send(event); }
		nlohmann::json result = fixture.Result();
		if (boundary == "success") { result["subtype"] = "success"; result["is_error"] = false; }
		if (boundary == "other-failure") result["subtype"] = "error_max_turns";
		if (boundary == "foreign-result") result["session_id"] = "foreign";
		fixture.Send(result);
		if (boundary == "duplicate-result")
		{
			const ClaudeQuotaContinuation owner = fixture.app.chats.front().claude_quota_continuation;
			fixture.Send(result);
			UAM_ASSERT(fixture.app.chats.front().claude_quota_continuation == owner);
		}
		else UAM_ASSERT(fixture.app.chats.front().claude_quota_continuation.id.empty());
	}
#endif
}

UAM_TEST(ClaudeQuotaStillWaitsForAnOlderExecutionErrorResult)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Send(fixture.Event());
	nlohmann::json result = fixture.Result();
	result["subtype"] = "error_during_execution";
	fixture.Send(result);
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("waiting"));
#endif
}

UAM_TEST(ClaudeQuotaKeepsAGoalWaitingWhenItsOwnTurnMeetsTheLimit)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const bool review : {false, true})
	{
		ClaudeQuotaFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		uam::AcpSessionState& session = *fixture.session;
		Goal goal;
		goal.id = "limited-goal"; goal.objective = "Finish the work"; goal.loop_count = 1; goal.unreviewed_resume_count = 2;
		chat.goals.push_back(goal);
		chat.active_goal_id = goal.id;
		chat.goal_command_revision = session.goal_command_revision = "revision-1";
		session.turn_user_message_index = -1;
		session.goal_turn_kind = review ? "review" : "worker_continuation";
		session.session_ready = true;
		const std::string native = chat.native_session_id;
		const std::string turn_session = review ? "44444444-4444-4444-8444-444444444444" : native;
		session.goal_internal_session = session.goal_review_turn = review;
		session.session_id = turn_session;
		for (nlohmann::json message : {nlohmann::json{{"type", "assistant"}, {"error", "rate_limit"}, {"message", {{"content", nlohmann::json::array()}}}}, fixture.Event(), fixture.Result()})
		{
			message["session_id"] = turn_session;
			UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, session, chat, message.dump()));
		}
		UAM_ASSERT(chat.claude_quota_continuation.id.empty());
		UAM_ASSERT_EQ(chat.native_session_id, native);
		const Goal& limited = chat.goals.front();
		UAM_ASSERT_EQ(limited.limit_resets_at_epoch_s, fixture.now + 60);
		UAM_ASSERT_EQ(limited.unreviewed_resume_count, 1); // The refused resume does not count toward stopping the goal.
		UAM_ASSERT(limited.last_diagnostic.find("five-hour limit") != std::string::npos);
		session.running = true;
		const nlohmann::json waiting = uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"];
		UAM_ASSERT_EQ(waiting["lifecycleState"], nlohmann::json("waiting_quota"));
		UAM_ASSERT_EQ(waiting["limitResetsAt"], nlohmann::json(fixture.now + 60));
		chat.goals.front().status = GoalStatus::Paused; // A paused goal waits for the user, so its error is shown again.
		const nlohmann::json paused = uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"];
		UAM_ASSERT(paused["lifecycleState"] == "error" && !paused.contains("limitResetsAt"));
		chat.goals.front().status = GoalStatus::Active;
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.temp.root, chat.id);
		UAM_ASSERT(saved && saved->goals.front().limit_resets_at_epoch_s == limited.limit_resets_at_epoch_s);

		session.last_runtime_activity_time_s = 1.0;
		for (int attempt = 0; attempt < 5; ++attempt)
			UAM_ASSERT(!uam::ResumeStalledGoalLoopForTests(fixture.app, session, chat, 100000.0 + attempt));
		UAM_ASSERT_EQ(chat.goals.front().status, GoalStatus::Active);

		chat.goals.front().limit_resets_at_epoch_s = uam::time::TimestampNowSec() - 1;
		UAM_ASSERT(uam::ResumeStalledGoalLoopForTests(fixture.app, session, chat, 100000.0));
		UAM_ASSERT_EQ(chat.goals.front().limit_resets_at_epoch_s, int64_t{0});
		UAM_ASSERT(chat.goals.front().last_diagnostic.empty());
		UAM_ASSERT_EQ(chat.goals.front().unreviewed_resume_count, 2);
		UAM_ASSERT_EQ(chat.goals.front().status, GoalStatus::Active);
		UAM_ASSERT(!session.goal_internal_session);
	}
#endif
}

UAM_TEST(ClaudeQuotaPersistsResetOwnershipAndCrashClaimsWithoutTranscriptReplay)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.session->tool_calls.push_back({.id = "acknowledged-write", .title = "Completed write", .status = "completed", .content = "COMPLETED-TOOL-MUST-NOT-REPLAY"});
	fixture.Wait();
	const ClaudeQuotaContinuation original = fixture.app.chats.front().claude_quota_continuation;
	const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(fixture.temp.root, "quota-boundary");
	UAM_ASSERT(loaded.has_value());
	UAM_ASSERT(loaded->claude_quota_continuation == original);
	UAM_ASSERT_EQ(loaded->messages.front().content, std::string("ACCEPTED-PROMPT-MUST-NOT-REPLAY"));
	for (const std::string state : {"claimed", "continued", "cancelled", "held", "completed"})
	{
		fixture.app.chats.front().claude_quota_continuation.state = state;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.temp.root, fixture.app.chats.front()));
		const std::optional<ChatSession> reloaded = ChatRepository::LoadLocalChat(fixture.temp.root, "quota-boundary");
		UAM_ASSERT(reloaded.has_value());
		UAM_ASSERT_EQ(reloaded->claude_quota_continuation.state, state == "claimed" || state == "continued" ? std::string("held") : state);
		UAM_ASSERT_EQ(reloaded->claude_quota_continuation.resets_at_epoch_s, original.resets_at_epoch_s);
	}
#endif
}

UAM_TEST(ClaudeQuotaHoldsUnresolvedToolsBackgroundChildrenAndManagedDeadlines)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string kind : {"running", "paused", "failed", "background", "managed", "retry"})
	{
		ClaudeQuotaFixture fixture;
		if (kind == "background") fixture.session->claude_live_background_task_ids.insert("child");
		else if (kind == "managed") fixture.app.chats.front().agent_run_id = "bounded-run";
		else if (kind == "retry") fixture.session->claude_quota_delivery_id = "already-attempted";
		else fixture.session->tool_calls.push_back({.id = "unresolved-write", .status = kind});
		fixture.Send(fixture.Event());
		fixture.Send(fixture.Result());
		UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("held"));
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 61));
		UAM_ASSERT(fixture.session->queued_prompt.empty());
	}
#endif
}

UAM_TEST(ClaudeQuotaCancellationAndIdentityChangesPreventWakeAcrossRestart)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string boundary : {"cancel", "stop", "native", "provider", "workspace", "model", "approval", "host", "new-message", "edited-message", "branch"})
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 59));
		ChatSession& chat = fixture.app.chats.front();
		if (boundary == "cancel") UAM_ASSERT(uam::CancelAcpTurn(fixture.app, chat.id));
		if (boundary == "stop") UAM_ASSERT(uam::StopAcpSession(fixture.app, chat.id));
		if (boundary == "native") chat.native_session_id = "replacement";
		if (boundary == "provider") chat.provider_id = "codex-cli";
		if (boundary == "workspace") chat.workspace_directory += "/different";
		if (boundary == "model") chat.model_id = "different";
		if (boundary == "approval") chat.approval_mode = "plan";
		if (boundary == "host") fixture.app.settings.execution_hosts.front().instruction_file = "different";
		if (boundary == "new-message") chat.messages.push_back(Message{MessageRole::User, "new work"});
		if (boundary == "edited-message") chat.messages.front().content = "replacement";
		if (boundary == "branch") chat.claude_quota_continuation.chat_id = "parent";
		(void)uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 61);
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("cancelled"));
		UAM_ASSERT(fixture.session->queued_prompt.empty());
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(fixture.temp.root, chat.id);
		UAM_ASSERT(loaded.has_value());
		UAM_ASSERT(loaded->claude_quota_continuation.state != "waiting");
	}
#endif
}

UAM_TEST(ClaudeQuotaNativeContinuationWritesOnlyOneNewInstructionAfterWarmOrColdReset)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && !defined(_WIN32)
	for (const std::string kind : {"warm", "cold", "queued", "queued-settings", "goal"})
	{
		const bool cold = kind == "cold";
		ClaudeQuotaFixture fixture;
		// This positive owner represents a newly accepted turn under the current catalogue.
		uam::SelectedPrimaryAgentSnapshot selected;
		std::string capture_error;
		UAM_ASSERT(uam::AgentDefinitionService::CaptureSelectedPrimary(fixture.app.data_root,
		    uam::paths::ResolveControllerWorkspaceRootPath(fixture.app, fixture.app.chats.front()),
		    fixture.app.chats.front().uam_agent_id, selected, capture_error));
		UAM_ASSERT(selected.definition.built_in && selected.definition.id == "build");
		UAM_ASSERT(!selected.definition.definition_hash.empty() && selected.definition.workspace_access == "write");
		fixture.session->active_uam_agent_id = selected.definition.id;
		fixture.session->active_uam_agent_definition_hash = selected.definition.definition_hash;
		fixture.session->active_uam_agent_definition_snapshot = selected.definition.markdown_snapshot;
		fixture.session->active_uam_agent_instructions = selected.definition.instructions;
		fixture.session->active_uam_agent_skills = selected.definition.skills;
		fixture.session->active_uam_agent_delegates = selected.definition.delegates;
		fixture.session->active_uam_agent_workspace_access = selected.definition.workspace_access;
		fixture.session->active_uam_agent_execution_capability = uam::AgentDefinitionService::ExecutionCapabilityForProvider(fixture.app.chats.front().provider_id);
		const fs::path shim = fixture.temp.root / "claude";
		UAM_ASSERT(uam::io::WriteTextFile(shim, "#!/bin/sh\nprintf '%s\\n' \"$@\" > launch-args.txt\nexec /bin/cat >> received.jsonl\n"));
		fs::permissions(shim, fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
		const std::string inherited_path = uam::env::GetNonEmptyString("PATH").value_or("");
		ScopedEnvVar path_env("PATH", fixture.temp.root.string() + ":" + inherited_path);
		fixture.session->tool_calls.push_back({.id = "completed-write", .status = "completed", .content = "COMPLETED-TOOL-MUST-NOT-REPLAY"});
		if (kind.starts_with("queued"))
		{
			uam::AcpQueuedUserPromptState pending;
			pending.text = "FOLLOWUP-MUST-WAIT-FOR-CONTINUATION";
			pending.id = "future-prompt";
			fixture.session->queued_user_prompts.push_back(pending);
			fixture.app.chats.front().acp_queued_prompts.push_back(pending);
		}
		fixture.Wait();
		const std::string native_id = fixture.app.chats.front().native_session_id;
		const ClaudeQuotaContinuation owner = fixture.app.chats.front().claude_quota_continuation;
		UAM_ASSERT_EQ(owner.agent_id, selected.definition.id);
		UAM_ASSERT_EQ(owner.agent_definition_hash, selected.definition.definition_hash);
		UAM_ASSERT_EQ(owner.agent_workspace_access, selected.definition.workspace_access);
		if (cold)
		{
			fixture.app.acp_sessions.clear();
			fixture.session = nullptr;
			fixture.app.chats = ChatRepository::LoadLocalChatSummaries(fixture.temp.root);
			UAM_ASSERT(!fixture.app.chats.front().messages_loaded);
			UAM_ASSERT(fixture.app.chats.front().claude_quota_continuation == owner);
		}
		else
		{
			std::string error;
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(*fixture.session, fixture.temp.root, {shim.string(), "--resume", native_id}, &error));
			fixture.session->running = true;
			fixture.session->initialized = true;
			fixture.session->session_ready = true;
			fixture.session->current_mode_id = kind == "queued-settings" ? "plan" : "default";
		}
		struct Cleanup
		{
			uam::AppState& app;
			~Cleanup() { uam::FastStopAcpSessionsForExit(app); }
		} cleanup{fixture.app};
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 59));
		std::string received;
		bool answered_init = false;
		for (int attempt = 0; attempt < 300; ++attempt)
		{
			uam::FlushPendingChatSaves(fixture.app);
			(void)uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 60);
			fixture.session = uam::FindAcpSessionForChat(fixture.app, "quota-boundary");
			if (fixture.session != nullptr && fixture.session->initialize_request_id != 0 && !answered_init)
			{
				fixture.Send({{"type", "control_response"}, {"response", {{"subtype", "success"},
				    {"request_id", std::to_string(fixture.session->initialize_request_id)}, {"response", nlohmann::json::object()}}}});
				answered_init = true;
			}
			(void)uam::PollAllAcpSessions(fixture.app);
			(void)uam::io::TryReadTextFile(fixture.temp.root / "received.jsonl", received);
			if (received.find(uam::acp_detail::kClaudeQuotaContinuationPrompt) != std::string::npos) break;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(received.find(uam::acp_detail::kClaudeQuotaContinuationPrompt) != std::string::npos);
		UAM_ASSERT(received.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
		UAM_ASSERT(received.find("COMPLETED-TOOL-MUST-NOT-REPLAY") == std::string::npos);
		UAM_ASSERT_EQ(fixture.app.chats.front().native_session_id, native_id);
		UAM_ASSERT_EQ(fixture.app.chats.front().messages.front().content, std::string("ACCEPTED-PROMPT-MUST-NOT-REPLAY"));
		UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("continued"));
		std::string arguments;
		UAM_ASSERT(uam::io::TryReadTextFile(fixture.temp.root / "launch-args.txt", arguments));
		UAM_ASSERT(arguments.find("--resume\n" + native_id) != std::string::npos);
		const std::string before = received;
		for (int iteration = 0; iteration < 5; ++iteration)
			UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 120));
		UAM_ASSERT(uam::io::TryReadTextFile(fixture.temp.root / "received.jsonl", received));
		UAM_ASSERT_EQ(received, before);
		std::size_t users = 0;
		std::istringstream lines(received);
		for (std::string line; std::getline(lines, line);)
			if (nlohmann::json::parse(line).value("type", "") == "user") ++users;
		UAM_ASSERT_EQ(users, std::size_t{1});
		if (kind == "goal")
		{
			fixture.Send({{"type", "result"}, {"session_id", native_id}, {"subtype", "success"}, {"is_error", false}});
			UAM_ASSERT(uam::acp_detail::QueueGoalInternalPrompt(fixture.app, *fixture.session, fixture.app.chats.front(), "NEW-INTERNAL-GOAL-TURN", false, "", false));
			UAM_ASSERT(fixture.session->claude_quota_delivery_id.empty());
			UAM_ASSERT(fixture.session->last_error.empty());
		}
		if (kind.starts_with("queued"))
		{
			UAM_ASSERT_EQ(fixture.session->queued_user_prompts.size(), std::size_t{1});
			UAM_ASSERT_EQ(fixture.app.chats.front().acp_queued_prompts.size(), std::size_t{1});
			const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(fixture.temp.root, "quota-boundary");
			UAM_ASSERT(persisted.has_value());
			UAM_ASSERT_EQ(persisted->acp_queued_prompts.size(), std::size_t{1});
			UAM_ASSERT_EQ(persisted->acp_queued_prompts.front().id, std::string("future-prompt"));
			fixture.Send({{"type", "result"}, {"session_id", native_id}, {"subtype", "success"}, {"is_error", false}});
			for (int attempt = 0; attempt < 200; ++attempt)
			{
				uam::FlushPendingChatSaves(fixture.app);
				(void)uam::PollAllAcpSessions(fixture.app);
				(void)uam::io::TryReadTextFile(fixture.temp.root / "received.jsonl", received);
				if (received.find("FOLLOWUP-MUST-WAIT-FOR-CONTINUATION") != std::string::npos) break;
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			UAM_ASSERT(received.find("FOLLOWUP-MUST-WAIT-FOR-CONTINUATION") != std::string::npos);
			UAM_ASSERT(fixture.session->queued_user_prompts.empty());
		}
	}
#endif
}

namespace
{
	// A staged automatic claim dispatches only after its full-save receipt.
	void AwaitQuotaClaimSettled(uam::AppState& app)
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (app.chats.front().claude_quota_continuation.state == "claimed" && std::chrono::steady_clock::now() < deadline)
		{
			uam::FlushPendingChatSaves(app);
			std::this_thread::yield();
		}
	}
}

UAM_TEST(ClaudeQuotaLegacyBuiltinVersionRemainsHeldWithoutNativeLaunch)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && !defined(_WIN32)
	ClaudeQuotaFixture fixture; // Preserve the historical v1 constructor and accepted owner.
	uam::SelectedPrimaryAgentSnapshot current;
	std::string error;
	UAM_ASSERT(uam::AgentDefinitionService::CaptureSelectedPrimary(fixture.app.data_root,
	    uam::paths::ResolveControllerWorkspaceRootPath(fixture.app, fixture.app.chats.front()),
	    fixture.app.chats.front().uam_agent_id, current, error));
	UAM_ASSERT_EQ(fixture.session->active_uam_agent_definition_hash, std::string("builtin-build-v1"));
	UAM_ASSERT(current.definition.id == fixture.session->active_uam_agent_id);
	UAM_ASSERT(current.definition.definition_hash != fixture.session->active_uam_agent_definition_hash);
	UAM_ASSERT_EQ(current.definition.workspace_access, fixture.session->active_uam_agent_workspace_access);
	UAM_ASSERT_EQ(uam::AgentDefinitionService::ExecutionCapabilityForProvider(fixture.app.chats.front().provider_id), fixture.session->active_uam_agent_execution_capability);
	const fs::path launched = fixture.temp.root / "unexpected-native-launch";
	const fs::path shim = fixture.temp.root / "claude";
	UAM_ASSERT(uam::io::WriteTextFile(shim, "#!/bin/sh\nprintf 'started' > unexpected-native-launch\nexit 93\n"));
	fs::permissions(shim, fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
	fixture.Wait();
	const ClaudeQuotaContinuation accepted = fixture.app.chats.front().claude_quota_continuation;
	UAM_ASSERT_EQ(accepted.agent_definition_hash, std::string("builtin-build-v1"));
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, accepted.chat_id, true);
	UAM_ASSERT(saved && saved->claude_quota_continuation == accepted);
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 59));
	UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 60));
	AwaitQuotaClaimSettled(fixture.app);
	ClaudeQuotaContinuation held = accepted;
	held.state = "held";
	UAM_ASSERT(fixture.app.chats.front().claude_quota_continuation == held);
	UAM_ASSERT_EQ(fixture.app.chats.front().messages, saved->messages);
	UAM_ASSERT_EQ(fixture.app.chats.front().native_session_id, saved->native_session_id);
	UAM_ASSERT(!fixture.session->running && !fixture.session->processing);
	UAM_ASSERT(fixture.session->last_process_id.empty() && fixture.session->initialize_request_id == 0);
	UAM_ASSERT(fixture.session->queued_prompt.empty() && fixture.session->queued_user_prompts.empty());
	UAM_ASSERT_EQ(fixture.session->active_uam_agent_definition_hash, accepted.agent_definition_hash);
	for (int iteration = 0; iteration < 5; ++iteration)
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 120));
	const auto durable = ChatRepository::LoadLocalChat(fixture.app.data_root, accepted.chat_id, true);
	UAM_ASSERT(durable && durable->claude_quota_continuation == held);
	UAM_ASSERT_EQ(durable->messages, saved->messages);
	UAM_ASSERT_EQ(durable->native_session_id, saved->native_session_id);
	UAM_ASSERT(durable->acp_queued_prompts.empty() && !fs::exists(launched));
#endif
}

UAM_TEST(ClaudeQuotaPersistenceFailureNeverDispatchesOrDropsCancellation)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	const fs::path blocker = fixture.temp.root / "not-a-directory";
	UAM_ASSERT(uam::io::WriteTextFile(blocker, "block"));
	fixture.app.data_root = blocker;
	UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 60));
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("claimed"));
	const auto results = std::make_shared<std::vector<bool>>();
	UAM_ASSERT(uam::DeferChatSaveResult(fixture.app, fixture.app.chats.front().id, [results](bool saved) { results->push_back(saved); }));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (results->empty() && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::yield();
	}
	UAM_ASSERT_EQ(results->size(), std::size_t{1});
	UAM_ASSERT(!results->front());
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("held"));
	UAM_ASSERT(!uam::CancelAcpTurn(fixture.app, "quota-boundary"));
	UAM_ASSERT(!uam::CancelAcpTurn(fixture.app, "quota-boundary"));
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("cancelled"));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 120));
	UAM_ASSERT(fixture.session->queued_prompt.empty());
	fixture.app.data_root = fixture.temp.root;
	UAM_ASSERT(uam::CancelAcpTurn(fixture.app, "quota-boundary"));
	const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(fixture.temp.root, "quota-boundary");
	UAM_ASSERT(loaded.has_value());
	UAM_ASSERT_EQ(loaded->claude_quota_continuation.state, std::string("cancelled"));
#endif
}

UAM_TEST(ClaudeQuotaRevalidatesNativeOwnershipAtTheActualWriteBoundary)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string change : {"cancel", "host", "model", "native", "reset", "new-owner", "resolved", "edited-message", "new-message"})
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		ChatSession& chat = fixture.app.chats.front();
		chat.claude_quota_continuation.state = "claimed";
		fixture.session->claude_quota_delivery_id = chat.claude_quota_continuation.id;
		fixture.session->queued_prompt = uam::acp_detail::kClaudeQuotaContinuationPrompt;
		fixture.session->processing = true;
		fixture.session->running = true;
		fixture.session->initialized = true;
		fixture.session->session_ready = true;
		fixture.session->current_mode_id = "default";
		chat.messages.push_back(Message{MessageRole::User, uam::acp_detail::kClaudeQuotaContinuationPrompt});
		UAM_ASSERT(uam::acp_detail::ValidateClaudeQuotaDelivery(fixture.app, *fixture.session, chat));
		if (change == "cancel") UAM_ASSERT(uam::acp_detail::CancelClaudeQuotaWait(fixture.app, chat));
		if (change == "host") fixture.app.settings.execution_hosts.front().ssh_alias = "different";
		if (change == "model") chat.model_id = "different";
		if (change == "native") chat.native_session_id = "replacement";
		if (change == "reset") chat.native_session_reset_pending = true;
		if (change == "new-owner") chat.claude_quota_continuation.id = "replacement-owner";
		if (change == "resolved") fixture.app.resolved_native_sessions_by_chat_id[chat.id] = "replacement";
		if (change == "edited-message") chat.messages.front().content = "replacement";
		if (change == "new-message") chat.messages.push_back(Message{MessageRole::User, "other work"});
		UAM_ASSERT(!uam::acp_detail::ValidateClaudeQuotaDelivery(fixture.app, *fixture.session, chat));
		UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, chat));
		UAM_ASSERT(fixture.session->queued_prompt.empty());
		UAM_ASSERT_EQ(fixture.session->lifecycle_state, std::string("error"));
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("cancelled"));
		fixture.session->running = false;
	}
#endif
}

UAM_TEST(ClaudeQuotaSnapshotReportsWaitAsBusyWithoutChangingNativeTurnState)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	UAM_ASSERT(!fixture.session->processing);
	UAM_ASSERT(uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"]["processing"] == true);
	fixture.app.acp_sessions.clear();
	const nlohmann::json stopped = uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"];
	UAM_ASSERT(stopped["processing"] == true);
	UAM_ASSERT_EQ(stopped["lifecycleState"], nlohmann::json("waiting_quota"));
	UAM_ASSERT_EQ(stopped["limitResetsAt"], nlohmann::json(fixture.app.chats.front().claude_quota_continuation.resets_at_epoch_s));
	UAM_ASSERT(uam::CancelAcpTurn(fixture.app, "quota-boundary"));
	UAM_ASSERT(uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"]["processing"] == false);
#endif
}

UAM_TEST(ClaudeQuotaSnapshotShowsALiveRequestInAChatThatWasNotContinued)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	const auto summary = [&fixture] { return uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"]; };
	fixture.session->running = fixture.session->session_ready = true;
	fixture.session->claude_live_background_task_ids.insert("child"); // Its background task keeps UAM from continuing the chat.
	fixture.Send(fixture.Event());
	fixture.Send(fixture.Result());
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("held"));
	UAM_ASSERT(!fixture.session->processing);
	UAM_ASSERT_EQ(summary()["lifecycleState"], nlohmann::json("quota_held"));

	// The task reports back, Claude works on by itself and asks for permission: the chat needs an answer, or Stop.
	fixture.Send({{"type", "control_request"}, {"request_id", "late-write"},
	    {"request", {{"subtype", "can_use_tool"}, {"tool_name", "Write"}, {"tool_use_id", "write-1"},
	        {"input", {{"file_path", (fixture.temp.root / "result.txt").string()}, {"content", "done"}}}}}});
	UAM_ASSERT(fixture.session->processing);
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("held"));
	const nlohmann::json live = summary();
	UAM_ASSERT_EQ(live["lifecycleState"], nlohmann::json("waitingPermission"));
	UAM_ASSERT_EQ(live["processing"], nlohmann::json(true));
#endif
}

UAM_TEST(ClaudeQuotaWaitsForCompatibilityWithoutCreatingAnUnownedDeferredPrompt)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	fixture.app.runtime_cli_versions_by_provider_id["claude-cli"].checked = false;
	fixture.app.runtime_cli_versions_by_provider_id["claude-cli"].supported = false;
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 60));
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("waiting"));
	UAM_ASSERT(fixture.session->queued_user_prompts.empty());
	UAM_ASSERT(fixture.session->queued_prompt.empty());
	UAM_ASSERT(fixture.session->claude_quota_delivery_id.empty());
#endif
}

UAM_TEST(ClaudeQuotaRestartHoldsPreparedRemoteContinuationWithoutGenericRecovery)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		fixture.app.chats.front().claude_quota_continuation.state = "held";
		UAM_ASSERT(ChatRepository::SaveChat(fixture.temp.root, fixture.app.chats.front()));
		fixture.app.acp_sessions.clear();
		fixture.session = nullptr;
		fixture.app.chats = ChatRepository::LoadLocalChatSummaries(fixture.temp.root);
		UAM_ASSERT_EQ(uam::RestoreRemoteAcpSessionsAfterRestart(fixture.app), std::size_t{0});
		UAM_ASSERT(!fixture.app.chats.front().acp_queue_held);
		UAM_ASSERT(uam::CancelAcpTurn(fixture.app, "quota-boundary"));
		UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("cancelled"));
	}
	for (const std::string state : {"claimed", "continued", "cancelled"})
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		ChatSession& chat = fixture.app.chats.front();
		chat.execution_host_id = "missing-isolated-host";
		chat.claude_quota_continuation.state = state;
		uam::AcpQueuedUserPromptState pending;
		pending.text = uam::acp_detail::kClaudeQuotaContinuationPrompt;
		pending.prepared_for_delivery = true;
		pending.append_user_message = false;
		pending.claude_quota_continuation_id = chat.claude_quota_continuation.id;
		chat.acp_queued_prompts.push_back(pending);
		chat.acp_dispatched_queued_prompt_count = 1;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.temp.root, chat));
		fixture.app.acp_sessions.clear();
		fixture.session = nullptr;
		fixture.app.chats = ChatRepository::LoadLocalChatSummaries(fixture.temp.root);
		UAM_ASSERT_EQ(fixture.app.chats.front().acp_queued_prompts.front().claude_quota_continuation_id, pending.claude_quota_continuation_id);
		UAM_ASSERT_EQ(uam::RestoreRemoteAcpSessionsAfterRestart(fixture.app), std::size_t{0});
		UAM_ASSERT(fixture.app.acp_sessions.empty());
		UAM_ASSERT_EQ(uam::RestoreRemoteAcpSessionsAfterRestart(fixture.app, false), std::size_t{0});
		UAM_ASSERT(fixture.app.acp_sessions.empty());
		UAM_ASSERT(fixture.app.chats.front().acp_queue_held);
		UAM_ASSERT_EQ(fixture.app.chats.front().acp_queued_prompts.size(), std::size_t{1});
	}
#endif
}

UAM_TEST(ClaudeQuotaHoldsSameIdAgentDefinitionChangesBeforeNativeStartup)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string access : {"write", "read"})
	{
		ClaudeQuotaFixture fixture;
		fs::create_directories(fixture.temp.root / "agents");
		const fs::path definition = fixture.temp.root / "agents" / "quota-agent.md";
		UAM_ASSERT(uam::io::WriteTextFile(definition, "---\nversion: 1\nname: quota-agent\ndescription: fixture\nmode: primary\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nOriginal instructions.\n"));
		const uam::AgentDefinitionCatalog original = uam::AgentDefinitionService::Load(fixture.temp.root, fixture.temp.root);
		const std::vector<uam::AgentDefinition>::const_iterator accepted = std::ranges::find(original.definitions, std::string("quota-agent"), &uam::AgentDefinition::id);
		UAM_ASSERT(accepted != original.definitions.end());
		fixture.app.chats.front().uam_agent_id = "quota-agent";
		fixture.session->active_uam_agent_id = "quota-agent";
		fixture.session->active_uam_agent_definition_hash = accepted->definition_hash;
		fixture.Wait();
		UAM_ASSERT(uam::io::WriteTextFile(definition, "---\nversion: 1\nname: quota-agent\ndescription: fixture\nmode: primary\nworkspaceAccess: " + access + "\nskills: []\ndelegates: []\n---\nChanged same-ID instructions.\n"));
		const uam::AgentDefinitionCatalog catalog = uam::AgentDefinitionService::Load(fixture.temp.root, fixture.temp.root);
		const std::vector<uam::AgentDefinition>::const_iterator changed = std::ranges::find(catalog.definitions, std::string("quota-agent"), &uam::AgentDefinition::id);
		UAM_ASSERT(changed != catalog.definitions.end());
		UAM_ASSERT(changed->definition_hash != accepted->definition_hash);
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 60));
		AwaitQuotaClaimSettled(fixture.app);
		UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("held"));
		UAM_ASSERT(!fixture.session->running);
		UAM_ASSERT(fixture.session->queued_prompt.empty());
		UAM_ASSERT_EQ(fixture.app.chats.front().messages.size(), std::size_t{1});
	}
#endif
}

UAM_TEST(ClaudeQuotaHeldFutureQueueRemainsVisibleEditableAndCannotBeOverwrittenAfterRestart)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string boundary : std::vector<std::string>{"local-visible", "remote-visible", "local-send"})
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		ChatSession& chat = fixture.app.chats.front();
		if (boundary == "remote-visible") chat.execution_host_id = "missing-isolated-host";
		chat.claude_quota_continuation.state = "claimed";
		uam::AcpQueuedUserPromptState uncertain;
		uncertain.text = uam::acp_detail::kClaudeQuotaContinuationPrompt;
		uncertain.prepared_for_delivery = true;
		uncertain.claude_quota_continuation_id = chat.claude_quota_continuation.id;
		uam::AcpQueuedUserPromptState future;
		future.id = "future-visible";
		future.text = "Preserve future work";
		chat.acp_queued_prompts = {uncertain, future};
		chat.acp_dispatched_queued_prompt_count = 1;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.temp.root, chat));
		fixture.app.acp_sessions.clear();
		fixture.session = nullptr;
		fixture.app.chats = ChatRepository::LoadLocalChatSummaries(fixture.temp.root);
		UAM_ASSERT_EQ(uam::RestoreRemoteAcpSessionsAfterRestart(fixture.app), std::size_t{0});
		std::string error;
		if (boundary == "local-send")
		{
			UAM_ASSERT(!uam::SendAcpPrompt(fixture.app, "quota-boundary", "Replacement must not erase saved work", &error));
			const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.temp.root, "quota-boundary");
			UAM_ASSERT(saved.has_value());
			UAM_ASSERT_EQ(saved->acp_queued_prompts.size(), std::size_t{2});
			UAM_ASSERT_EQ(saved->acp_queued_prompts.back().id, future.id);
			UAM_ASSERT_EQ(saved->claude_quota_continuation.state, std::string("held"));
			continue;
		}
		fixture.session = uam::FindAcpSessionForChat(fixture.app, "quota-boundary");
		UAM_ASSERT(fixture.session != nullptr);
		UAM_ASSERT(!fixture.session->running && !fixture.session->reconnect_pending && fixture.session->queue_held);
		UAM_ASSERT_EQ(fixture.session->queued_user_prompts.size(), std::size_t{1});
		const nlohmann::json snapshot = uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"];
		UAM_ASSERT_EQ(snapshot["queuedPrompts"].size(), std::size_t{1});
		UAM_ASSERT(snapshot["queueHeld"] == true);
		UAM_ASSERT(uam::EditQueuedAcpPrompt(fixture.app, "quota-boundary", future.id, 1, "Edited future work", &error));
		const std::optional<ChatSession> edited = ChatRepository::LoadLocalChat(fixture.temp.root, "quota-boundary");
		UAM_ASSERT(edited.has_value());
		UAM_ASSERT_EQ(edited->acp_queued_prompts.size(), std::size_t{2});
		UAM_ASSERT_EQ(edited->acp_queued_prompts.front().claude_quota_continuation_id, uncertain.claude_quota_continuation_id);
		UAM_ASSERT_EQ(edited->acp_queued_prompts.back().text, std::string("Edited future work"));
		UAM_ASSERT(!uam::ResumeQueuedAcpPrompts(fixture.app, "quota-boundary", {{future.id, 2}}, &error));
		UAM_ASSERT(!fixture.session->running && !fixture.session->reconnect_pending && fixture.session->queue_held);
		UAM_ASSERT(uam::RemoveQueuedAcpPrompt(fixture.app, "quota-boundary", 0, &error));
		UAM_ASSERT(fixture.session->queued_user_prompts.empty());
		UAM_ASSERT_EQ(fixture.app.chats.front().acp_queued_prompts.size(), std::size_t{1});
	}
#endif
}

UAM_TEST(ClaudeChildStreamingDefersWritesButPersistsItsTerminalBarrier)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string frame : {
	    R"({"type":"system","subtype":"task_progress","task_id":"owned-task","description":"Read fixture file"})",
	    R"({"type":"system","subtype":"task_updated","task_id":"owned-task","patch":{"status":"running"}})",
	    R"({"type":"assistant","uuid":"owned-child-message","parent_tool_use_id":"owned-tool","message":{"content":[{"type":"text","text":"Read fixture file."}]}})",
	    R"({"type":"user","uuid":"owned-child-result","parent_tool_use_id":"owned-tool","message":{"content":[{"type":"tool_result","tool_use_id":"owned-read","content":"Fixture bytes."}]}})"})
	{
		TempDir temp("uam-claude-progress-save");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "owned-claude-progress";
		chat.provider_id = "claude-cli";
		chat.messages.push_back({MessageRole::User, "Inspect the fixture."});
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "claude-code-stream-json";
		session.running = true;
		session.processing = true;
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"type":"system","subtype":"task_started","task_id":"owned-task","tool_use_id":"owned-tool","task_type":"local_agent","description":"Inspect fixture"})"));
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
		const fs::path file = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const std::string before = ReadFile(file);
		const std::optional<std::string> revision = ChatRepository::ChatStorageRevision(app.data_root, chat.id);
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame));
		UAM_ASSERT_EQ(ReadFile(file), before);
		UAM_ASSERT_EQ(ChatRepository::ChatStorageRevision(app.data_root, chat.id), revision);
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.contains(chat.id));
		const std::vector<Message> expected = app.chats.front().messages;
		uam::FlushPendingChatSaves(app, true);
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
		const std::optional<ChatSession> restored = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(restored.has_value());
		UAM_ASSERT_EQ(restored->messages, expected);
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), frame));
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"type":"system","subtype":"task_notification","task_id":"owned-task","status":"completed","summary":"Fixture finished."})"));
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
		const std::optional<ChatSession> final = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(final.has_value());
		UAM_ASSERT_EQ(final->messages, app.chats.front().messages);
		UAM_ASSERT_EQ(session.tool_calls.front().status, std::string("completed"));
	}
#endif
}

UAM_TEST(ClaudeQuotaManualSendCancellationReturnsWithinInputBudget)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	app.chats.front().memory_enabled = false; app.chats.front().memory_level = "off";
	const std::size_t original_count = app.chats.front().messages.size();
	const std::string cancelled_owner = app.chats.front().claude_quota_continuation.id;
	UAM_ASSERT(!cancelled_owner.empty());
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	const fs::path primary = AppPaths::UamChatFilePath(app.data_root, app.chats.front().id);
	const std::string before = ReadFile(primary);
	const std::vector<std::string> sink = uam_test::StdioCatArgv();
	IPlatformProcessService& process = PlatformServicesFactory::Instance().process_service;
	std::string error;
	UAM_ASSERT(process.StartStdioProcess(session, fixture.temp.root, sink, &error));
	session.running = session.initialized = session.session_ready = true;
	session.current_mode_id = "default";
	const std::shared_ptr<PreparedChatSave> prepared = ChatRepository::PrepareChatSave(app.data_root, app.chats.front());
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const bool accepted = uam::SendAcpPrompt(app, app.chats.front().id, "New manual input after quota wait", &error);
	const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(accepted);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(app.chats.front().claude_quota_continuation.state, std::string("cancelled"));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	UAM_ASSERT_EQ(ReadFile(primary), before);
	std::array<char, 4096> buffer{};
	UAM_ASSERT(process.ReadStdioProcessStdout(session, buffer.data(), buffer.size(), &error) <= 0);
	std::optional<bool> receipt;
	UAM_ASSERT(uam::DeferChatSaveResult(app, app.chats.front().id, [&receipt](bool saved) { receipt = saved; }));
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!receipt.has_value() && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(app);
		std::this_thread::yield();
	}
	UAM_ASSERT(receipt.has_value() && *receipt);
	const std::optional<ChatSession> durable = ChatRepository::LoadLocalChat(app.data_root, app.chats.front().id);
	UAM_ASSERT(durable);
	UAM_ASSERT_EQ(durable->claude_quota_continuation.id, cancelled_owner);
	UAM_ASSERT_EQ(durable->claude_quota_continuation.state, std::string("cancelled"));
	UAM_ASSERT_EQ(durable->messages.size(), original_count + 1);
	UAM_ASSERT_EQ(durable->messages.front().content, std::string("ACCEPTED-PROMPT-MUST-NOT-REPLAY"));
	UAM_ASSERT_EQ(durable->messages.back().content, std::string("New manual input after quota wait"));
	uam::AppState restarted;
	restarted.data_root = app.data_root;
	restarted.settings = app.settings;
	restarted.provider_profiles = app.provider_profiles;
	restarted.chats.push_back(*durable);
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(restarted, fixture.now + 120));
	UAM_ASSERT(restarted.acp_sessions.empty());
	UAM_ASSERT_EQ(restarted.chats.front().claude_quota_continuation.state, std::string("cancelled"));
	std::string input;
	const std::chrono::steady_clock::time_point delivery_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (input.find("New manual input after quota wait") == std::string::npos && std::chrono::steady_clock::now() < delivery_deadline)
	{
		uam::FlushPendingChatSaves(app);
		(void)uam::acp_detail::SendQueuedPromptIfReady(app, session, app.chats.front());
		const std::ptrdiff_t count = process.ReadStdioProcessStdout(session, buffer.data(), buffer.size(), &error);
		if (count > 0) input.append(buffer.data(), static_cast<std::size_t>(count));
		std::this_thread::yield();
	}
	UAM_ASSERT(input.find("New manual input after quota wait") != std::string::npos);
	UAM_ASSERT(input.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
#endif
}

namespace
{
	void StartManualQuotaSink(ClaudeQuotaFixture& fixture, bool injected = false)
	{
		fixture.app.chats.front().memory_enabled = false; fixture.app.chats.front().memory_level = "off";
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.app.chats.front()));
		if (injected)
		{
			fixture.injected_input.Attach(*fixture.session);
			fixture.session->current_mode_id = "default";
			return;
		}
		const std::vector<std::string> sink = uam_test::StdioCatArgv();
		std::string error;
		UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(*fixture.session, fixture.temp.root, sink, &error));
		fixture.session->running = fixture.session->initialized = fixture.session->session_ready = true;
		fixture.session->current_mode_id = "default";
	}
	bool AwaitManualQuotaReceipt(uam::AppState& app, const std::string& id)
	{
		const std::shared_ptr<std::optional<bool>> receipt = std::make_shared<std::optional<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, id, [receipt](bool saved) { *receipt = saved; }));
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!receipt->has_value() && std::chrono::steady_clock::now() < deadline)
		{
			uam::FlushPendingChatSaves(app);
			std::this_thread::yield();
		}
		UAM_ASSERT(receipt->has_value());
		return **receipt;
	}
	std::string DeliverManualQuotaInput(ClaudeQuotaFixture& fixture, std::string_view expected)
	{
		std::string input, error;
		std::array<char, 4096> buffer{};
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (input.find(expected) == std::string::npos && std::chrono::steady_clock::now() < deadline)
		{
			uam::FlushPendingChatSaves(fixture.app);
			(void)uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front());
			const std::ptrdiff_t count = PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(*fixture.session, buffer.data(), buffer.size(), &error);
			if (count > 0) input.append(buffer.data(), static_cast<std::size_t>(count));
			if (fixture.injected_input.writer) input = fixture.injected_input.Bytes();
			std::this_thread::yield();
		}
		UAM_ASSERT(input.find(expected) != std::string::npos);
		return input;
	}
}

namespace
{
	void PrepareAutomaticQuotaSink(ClaudeQuotaFixture& fixture, bool remote_small_model = false)
	{
		fixture.app.data_root = fixture.temp.root / "automatic-data";
		if (remote_small_model)
		{
			auto& chat = fixture.app.chats.front();
			chat.execution_host_id = fixture.session->process_execution_host_id = "injected-quota-host";
			chat.small_model_mode = true;
			Goal goal;
			goal.id = chat.active_goal_id = "injected-quota-goal";
			goal.objective = "Retain the native quota continuation goal";
			chat.goals.push_back(goal);
			ExecutionHost host;
			host.id = chat.execution_host_id;
			host.transport = "ssh";
			host.ssh_alias = "never-connected.invalid";
			host.platform = "linux";
			host.runner_status = "ready";
			host.runner_version = std::string(uam::constants::kAppVersion).substr(1);
			host.runner_protocol_version = fixture.session->remote_runner_protocol_version = 3;
			fixture.app.settings.execution_hosts.push_back(host);
			chat.remote_process_control_token = fixture.session->remote_output_delivery_token = "injected-quota-token";
			chat.remote_process_exists = true;
			chat.remote_structured_protocol = fixture.session->protocol_kind;
		}
		uam::SelectedPrimaryAgentSnapshot selected;
		std::string error;
		UAM_ASSERT(uam::AgentDefinitionService::CaptureSelectedPrimary(fixture.app.data_root,
		    uam::paths::ResolveControllerWorkspaceRootPath(fixture.app, fixture.app.chats.front()),
		    fixture.app.chats.front().uam_agent_id, selected, error));
		fixture.session->active_uam_agent_id = selected.definition.id;
		fixture.session->active_uam_agent_definition_hash = selected.definition.definition_hash;
		fixture.session->active_uam_agent_definition_snapshot = selected.definition.markdown_snapshot;
		fixture.session->active_uam_agent_instructions = selected.definition.instructions;
		fixture.session->active_uam_agent_skills = selected.definition.skills;
		fixture.session->active_uam_agent_delegates = selected.definition.delegates;
		fixture.session->active_uam_agent_workspace_access = selected.definition.workspace_access;
		fixture.session->active_uam_agent_execution_capability = remote_small_model ? "uam-prompt-injected" : uam::AgentDefinitionService::ExecutionCapabilityForProvider("claude-cli");
		fixture.Wait();
		fixture.app.chats.front().memory_enabled = false; fixture.app.chats.front().memory_level = "off";
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.app.chats.front()));
		fixture.injected_input.Attach(*fixture.session);
		fixture.session->current_mode_id = "default";
	}

	void AwaitQuotaObserver(uam::AppState& app, const std::shared_ptr<std::vector<bool>>& results)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (results->empty() && std::chrono::steady_clock::now() < deadline)
		{
			uam::FlushPendingChatSaves(app);
			std::this_thread::yield();
		}
		UAM_ASSERT_EQ(results->size(), std::size_t{1});
	}
}

UAM_TEST(ClaudeQuotaColdClaimRemainsAsyncAndRechecksAuthorityBeforeDispatch)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string mutation : {"native", "agent", "cancel", "root"})
	{
		ClaudeQuotaFixture fixture;
		PrepareAutomaticQuotaSink(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		fixture.session->running = fixture.session->initialized = fixture.session->session_ready = false;
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto before = ReadFile(primary);
		const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
		UAM_ASSERT(prepared);
		std::promise<void> entered;
		auto locked = entered.get_future();
		std::jthread publication([&entered, prepared]()
		{
			(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
			{
				entered.set_value();
				std::this_thread::sleep_for(std::chrono::milliseconds(350));
				return false;
			});
		});
		UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
		const auto started = std::chrono::steady_clock::now();
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		UAM_ASSERT(std::chrono::steady_clock::now() - started <= std::chrono::milliseconds(100));
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("claimed"));
		if (mutation == "native") chat.native_session_id = "replacement-native";
		if (mutation == "agent") fixture.session->active_uam_agent_definition_hash = "replacement-agent";
		if (mutation == "cancel") fixture.session->cancel_requested = true;
		if (mutation == "root") app.data_root = fixture.temp.root / "replacement-cold-quota-root";
		publication.join();
		UAM_ASSERT_EQ(ReadFile(primary), before);
		const auto results = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
		AwaitQuotaObserver(app, results);
		// An ordinary held-state successor may save successfully; that is not the revoked claim's dispatch authority.
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string(mutation == "root" ? "claimed" : "held"));
		UAM_ASSERT(fixture.session->queued_prompt.empty());
		UAM_ASSERT_EQ(chat.messages.size(), std::size_t{1});
		UAM_ASSERT(fixture.injected_input.Bytes().empty());
	}
#endif
}

UAM_TEST(ClaudeQuotaColdWorkspaceRefusalNeverPromotesContinuationIntoRawQueue)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	PrepareAutomaticQuotaSink(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	fixture.session->running = fixture.session->initialized = fixture.session->session_ready = false;
	chat.svn_update_pending = true;
	UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
	const auto claim = std::make_shared<std::vector<bool>>();
	UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [claim](bool saved) { claim->push_back(saved); }));
	AwaitQuotaObserver(app, claim);
	UAM_ASSERT(claim->front());
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("held"));
	UAM_ASSERT_EQ(chat.messages.size(), std::size_t{1});
	UAM_ASSERT(chat.acp_queued_prompts.empty() && fixture.session->queued_user_prompts.empty());
	UAM_ASSERT(fixture.session->queued_prompt.empty() && fixture.injected_input.Bytes().empty());
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
#endif
}

UAM_TEST(ClaudeQuotaColdSettlementRetainsPreparedInputWithoutNativeReplay)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (bool cancel_settlement : {false, true})
	{
		ClaudeQuotaFixture fixture;
		fixture.app.settings.central_provider_configuration.enabled = true;
		PrepareAutomaticQuotaSink(fixture);
		fixture.session->active_uam_agent_execution_capability = "uam-central-native-setup";
		fixture.session->processing = true;
		fixture.Wait();
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		fixture.session->running = fixture.session->initialized = fixture.session->session_ready = false;

		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		const auto claim = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [claim](bool saved) { claim->push_back(saved); }));
		AwaitQuotaObserver(app, claim);
		UAM_ASSERT(claim->front());
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
		UAM_ASSERT(fixture.session->pending_local_launch && !fixture.session->running);
		const auto configuration = fixture.session->pending_local_launch;
		const auto preparation_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!uam::acp_detail::AcpLaunchConfigurationFinished(*fixture.session) && std::chrono::steady_clock::now() < preparation_deadline)
			std::this_thread::yield();
		UAM_ASSERT(uam::acp_detail::AcpLaunchConfigurationFinished(*fixture.session));
		UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT(fixture.session->pending_local_launch == configuration); // Finished config still waits for settlement.
		UAM_ASSERT_EQ(chat.messages.size(), std::size_t{2});
		UAM_ASSERT_EQ(chat.messages.back().content, std::string(uam::acp_detail::kClaudeQuotaContinuationPrompt));
		UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(AppPaths::UamChatFilePath(app.data_root, chat.id)))["claude_quota_continuation"]["state"].get<std::string>(), std::string("claimed"));
		const auto settlement = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [settlement](bool saved) { settlement->push_back(saved); }));
		if (cancel_settlement) fixture.session->cancel_requested = true;
		AwaitQuotaObserver(app, settlement);
		if (!cancel_settlement) UAM_ASSERT(settlement->front());
		// A canceled settlement may publish its held successor; generic saved=true never permits launch.
		if (cancel_settlement) UAM_ASSERT(!fixture.session->pending_local_launch && !fixture.session->processing);
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string(cancel_settlement ? "held" : "continued"));
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && !chat.messages.back().input_write_completed);
		UAM_ASSERT(fixture.injected_input.Bytes().empty());
		const auto loaded = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(loaded && loaded->claude_quota_continuation.state == "held");
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
		UAM_ASSERT_EQ(chat.messages.size(), std::size_t{2});
	}
#endif
}

namespace
{
	/// <summary>Moves the waiting chat into a real Git repository, with its baseline recorded as before its first message.</summary>
	fs::path PlaceQuotaChatInGit(ClaudeQuotaFixture& fixture, bool own_worktree)
	{
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const fs::path repo = fixture.temp.root / "repo";
		fs::create_directories(repo);
		UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(uam::paths::Utf8PathString(repo))));
		UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
		UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
		UAM_ASSERT(RunGitForTest(repo, "config core.autocrlf false"));
		UAM_ASSERT(uam::io::WriteTextFile(repo / "app.txt", "before\n"));
		UAM_ASSERT(RunGitForTest(repo, "add -A"));
		UAM_ASSERT(RunGitForTest(repo, "commit -m initial"));
		app.data_root = fixture.temp.root / "automatic-data";
		ChatFolder folder;
		folder.id = chat.folder_id = "quota-folder";
		folder.directory = chat.workspace_directory = uam::paths::Utf8PathString(repo);
		app.folders.push_back(folder);
		if (own_worktree) UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, chat).ok);
		auto sessions = std::exchange(app.acp_sessions, {});
		const auto messages = std::exchange(chat.messages, {});
		const std::string native = std::exchange(chat.native_session_id, {});
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (uam::PrepareChatRepositoryBaseline(app, chat) == uam::ChatBaselineReadiness::Pending && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		UAM_ASSERT(uam::PrepareChatRepositoryBaseline(app, chat) == uam::ChatBaselineReadiness::Ready);
		chat.messages = messages;
		chat.native_session_id = native;
		app.acp_sessions = std::move(sessions);
		return repo;
	}

	std::size_t QuotaUserLines(const std::string& input)
	{
		std::size_t users = 0;
		std::istringstream lines(input);
		for (std::string line; std::getline(lines, line);)
			if (nlohmann::json::parse(line).value("type", "") == "user") ++users;
		return users;
	}

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && !defined(_WIN32)
	/// <summary>Runs the app's own poll order after the reset, with a stand-in for the Claude CLI, until its input arrives.</summary>
	void ContinueStoppedQuotaChat(uam::AppState& app, const fs::path& root, int64_t after_reset, bool own_worktree)
	{
		const fs::path received_path = root / "received.jsonl";
		UAM_ASSERT(uam::io::WriteTextFile(root / "claude", "#!/bin/sh\nexec /bin/cat >> '" + received_path.string() + "'\n"));
		fs::permissions(root / "claude", fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
		std::string received;
		bool answered = false;
		const auto tick = [&]()
		{
			(void)uam::acp_detail::PollClaudeQuotaContinuations(app, after_reset);
			(void)uam::PollAllAcpSessions(app);
			(void)uam::UamControlService::ProcessPendingRequests(app);
			(void)uam::FlushPendingChatSaves(app);
			uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, "quota-boundary");
			if (session != nullptr && session->running && session->initialize_request_id != 0 && !answered)
			{
				answered = true;
				UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, app.chats.front(), nlohmann::json({{"type", "control_response"}, {"response", {{"subtype", "success"},
				    {"request_id", std::to_string(session->initialize_request_id)}, {"response", nlohmann::json::object()}}}}).dump()));
			}
			(void)uam::io::TryReadTextFile(received_path, received);
		};
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (received.find(uam::acp_detail::kClaudeQuotaContinuationPrompt) == std::string::npos && std::chrono::steady_clock::now() < deadline)
		{
			tick();
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		ChatSession& chat = app.chats.front();
		uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat.id);
		UAM_ASSERT(session != nullptr);
		UAM_ASSERT_EQ(session->last_error, std::string());
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
		UAM_ASSERT(received.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
		UAM_ASSERT_EQ(session->turn_checkpoint_eligible, own_worktree); // The continued turn keeps its undo checkpoint.
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, chat, nlohmann::json({{"type", "result"}, {"session_id", chat.native_session_id},
		    {"subtype", "success"}, {"is_error", false}, {"result", "Finished"}}).dump()));
		for (int attempt = 0; attempt < 20; ++attempt)
		{
			tick();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		UAM_ASSERT_EQ(QuotaUserLines(received), std::size_t{1});
		UAM_ASSERT_EQ(std::ranges::count(chat.messages, std::string(uam::acp_detail::kClaudeQuotaContinuationPrompt), &Message::content), std::ptrdiff_t{1});
	}
#endif
}

UAM_TEST(ClaudeQuotaContinuesOnceInAChatWithItsOwnWorktree)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	{
		ClaudeQuotaFixture fixture;
		(void)PlaceQuotaChatInGit(fixture, true);
		PrepareAutomaticQuotaSink(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (fixture.injected_input.Bytes().empty() && chat.claude_quota_continuation.state != "held" && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60);
			(void)uam::acp_detail::PollTurnCheckpointTasks(app, nullptr);
			(void)uam::FlushPendingChatSaves(app);
			(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		UAM_ASSERT_EQ(fixture.session->last_error, std::string());
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
		UAM_ASSERT(fixture.session->turn_checkpoint_eligible); // The continued turn keeps its undo checkpoint.
		for (int attempt = 0; attempt < 5; ++attempt)
			UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
		const std::string input = fixture.injected_input.Bytes();
		UAM_ASSERT(input.find(uam::acp_detail::kClaudeQuotaContinuationPrompt) != std::string::npos);
		UAM_ASSERT_EQ(QuotaUserLines(input), std::size_t{1});
		UAM_ASSERT_EQ(chat.messages.size(), std::size_t{2});
	}
	{
		// Over SSH the worktree is checked again before any turn, also while its provider is still running.
		ClaudeQuotaFixture fixture;
		auto& app = fixture.app;
		auto& chat = app.chats.front();
#if !defined(_WIN32)
		UAM_ASSERT(uam::io::WriteTextFile(fixture.temp.root / "ssh", "#!/bin/sh\nexit 255\n"));
		fs::permissions(fixture.temp.root / "ssh", fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
#endif
		chat.workspace_directory = chat.workspace_source_directory = "/srv/project";
		chat.workspace_isolation_kind = "gitWorktree";
		chat.workspace_worktree_directory = "/srv/project-worktree";
		PrepareAutomaticQuotaSink(fixture, true);
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("waiting"));
		const auto task = app.worktree_launch_preparations.at(chat.id);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!task->prepared && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::PollWorktreeLaunchPreparations(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		UAM_ASSERT(task->prepared && !task->error.empty());
		task->error.clear(); // No host answers here, so this stands in for its confirmation of the unchanged worktree.
		task->prepared->operation.ok = task->merged = true;
		task->saved = true;
		while (fixture.injected_input.Bytes().empty() && chat.claude_quota_continuation.state != "held" && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60);
			(void)uam::acp_detail::PollTurnCheckpointTasks(app, nullptr);
			(void)uam::FlushPendingChatSaves(app);
			(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		UAM_ASSERT_EQ(fixture.session->last_error, std::string());
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
		UAM_ASSERT(fixture.injected_input.writer->Flush(std::chrono::seconds(5)));
		const std::string wire = fixture.injected_input.Bytes();
		UAM_ASSERT_EQ(std::ranges::count(wire, '\n'), std::ptrdiff_t{1});
		std::string payload;
		UAM_ASSERT(uam::base64::Decode(wire.substr(wire.rfind(' ') + 1), payload));
		UAM_ASSERT(payload.find(uam::acp_detail::kClaudeQuotaContinuationPrompt) != std::string::npos);
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	}
#if !defined(_WIN32)
	// The provider had stopped during the wait, without and with the UAM tools that prepare its launch separately.
	for (const bool uam_tools : {false, true})
	{
		ClaudeQuotaFixture fixture;
		auto& app = fixture.app;
		app.chats.front().uam_control_enabled = uam_tools;
		(void)PlaceQuotaChatInGit(fixture, true);
		std::string error;
		if (uam_tools) UAM_ASSERT(uam::UamControlService::Initialize(app, &error) && error.empty());
		PrepareAutomaticQuotaSink(fixture);
		app.acp_sessions.clear();
		ContinueStoppedQuotaChat(app, fixture.temp.root, fixture.now + 60, true);
	}
#endif
#endif
}

UAM_TEST(ClaudeQuotaContinuesOnceAfterARestartInAGitRepository)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const bool own_worktree : {false, true})
	{
		ClaudeQuotaFixture fixture;
		(void)PlaceQuotaChatInGit(fixture, own_worktree);
		PrepareAutomaticQuotaSink(fixture);
		uam::AppState restarted;
		restarted.data_root = fixture.app.data_root;
		restarted.provider_profiles = fixture.app.provider_profiles;
		restarted.settings = fixture.app.settings;
		restarted.folders = fixture.app.folders;
		restarted.runtime_cli_versions_by_provider_id = fixture.app.runtime_cli_versions_by_provider_id;
		restarted.chats = ChatRepository::LoadLocalChatSummaries(restarted.data_root);
		fixture.app.acp_sessions.clear();
		struct Cleanup
		{
			uam::AppState& app;
			~Cleanup() { SettleAppBackgroundWork(app); uam::FastStopAcpSessionsForExit(app); }
		} cleanup{restarted};
		UAM_ASSERT_EQ(uam::RestoreRemoteAcpSessionsAfterRestart(restarted), std::size_t{0});
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (restarted.repository_baseline_preparations.empty() && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::acp_detail::PollClaudeQuotaContinuations(restarted, fixture.now + 60);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		// The baseline is being read again; the wait goes on until it is ready.
		UAM_ASSERT(!restarted.repository_baseline_preparations.empty());
		UAM_ASSERT_EQ(restarted.chats.front().claude_quota_continuation.state, std::string("waiting"));
#if !defined(_WIN32)
		ContinueStoppedQuotaChat(restarted, fixture.temp.root, fixture.now + 60, own_worktree);
#endif
	}
#endif
}

UAM_TEST(ClaudeQuotaContinuationThatCannotRunSaysWhy)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	chat.execution_host_id = fixture.session->process_execution_host_id = "removed-host";
	chat.workspace_isolation_kind = "gitWorktree";
	chat.workspace_source_directory = "/srv/project";
	chat.workspace_worktree_directory = "/srv/project-worktree";
	fixture.Wait();
	app.acp_sessions.clear();
	UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("held"));
	UAM_ASSERT_EQ(chat.messages.size(), std::size_t{1});
	const auto shown = [&app]() { return uam::StateSerializer::Serialize(app)["chats"][0]["acpSession"]["lastError"].get<std::string>(); };
	UAM_ASSERT_EQ(shown(), std::string("This chat's SSH host no longer exists, so its isolated worktree cannot be prepared."));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	app.acp_sessions.clear(); // After a restart no session holds the specific reason.
	UAM_ASSERT_EQ(shown(), std::string(uam::acp_detail::kClaudeQuotaHeldReason));
	UAM_ASSERT(uam::CancelAcpTurn(app, chat.id));
	UAM_ASSERT_EQ(shown(), std::string());

	// The CLI is gone when the limit resets. A check that is still running may find it again, so only its answer ends the wait.
	ClaudeQuotaFixture missing;
	missing.Wait();
	missing.app.acp_sessions.clear();
	uam::CliProviderVersionState& version = missing.app.runtime_cli_versions_by_provider_id["claude-cli"];
	version.supported = false;
	version.message = "Claude Code is not installed.";
	missing.app.runtime_cli_version_check_queue.push_back({"claude-cli", "local"});
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(missing.app, missing.now + 60));
	UAM_ASSERT_EQ(missing.app.chats.front().claude_quota_continuation.state, std::string("waiting"));
	missing.app.runtime_cli_version_check_queue.clear();
	UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(missing.app, missing.now + 60));
	UAM_ASSERT_EQ(missing.app.chats.front().claude_quota_continuation.state, std::string("held"));
	UAM_ASSERT_EQ(uam::StateSerializer::Serialize(missing.app)["chats"][0]["acpSession"]["lastError"].get<std::string>(), version.message);
#endif
}

UAM_TEST(ClaudeQuotaGivesNoHeldReasonWhileClaudeWorksOn)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	const auto reason = [&fixture] { return uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"]["lastError"].get<std::string>(); };
	fixture.session->running = fixture.session->session_ready = true;
	fixture.session->claude_live_background_task_ids.insert("child");
	fixture.Send(fixture.Event());
	fixture.Send(fixture.Result());
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("held"));
	fixture.session->last_error.clear(); // A session reconnected to its SSH host after a restart has no error text of its own.
	UAM_ASSERT_EQ(reason(), std::string(uam::acp_detail::kClaudeQuotaHeldReason));

	// The background task reports back and Claude asks for permission by itself.
	fixture.Send({{"type", "control_request"}, {"request_id", "late-write"},
	    {"request", {{"subtype", "can_use_tool"}, {"tool_name", "Write"}, {"tool_use_id", "write-1"},
	        {"input", {{"file_path", (fixture.temp.root / "result.txt").string()}, {"content", "done"}}}}}});
	UAM_ASSERT(fixture.session->processing);
	UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("held"));
	UAM_ASSERT_EQ(reason(), std::string());
#endif
}

UAM_TEST(ClaudeQuotaSaysWhyWhenClaudeCodeIsSwitchedOff)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string kind : {"stopped", "running", "ssh"})
	{
		ClaudeQuotaFixture fixture;
		PrepareAutomaticQuotaSink(fixture, kind == "ssh");
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const std::string host = chat.execution_host_id;
		if (kind == "stopped")
		{
			// After a restart the start-up version check skips a provider that is switched off, so it never answers.
			app.acp_sessions.clear();
			app.runtime_cli_versions_by_provider_id.clear();
			UAM_ASSERT(uam::provider_availability::Set(app.settings, "claude-cli", "another-host", false));
			UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
			UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("waiting")); // Only this chat's own host counts.
		}
		UAM_ASSERT(uam::provider_availability::Set(app.settings, "claude-cli", host, false));
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 59));
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("waiting")); // It may be switched on again before the reset.
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("held"));
		const nlohmann::json shown = uam::StateSerializer::Serialize(app)["chats"][0]["acpSession"];
		UAM_ASSERT_EQ(shown["lifecycleState"], nlohmann::json("quota_held"));
		UAM_ASSERT_EQ(shown["lastError"], nlohmann::json(uam::provider_availability::DisabledReason()));
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
		UAM_ASSERT_EQ(chat.messages.size(), std::size_t{1});
		UAM_ASSERT(fixture.injected_input.Bytes().empty());
	}
#endif
}

UAM_TEST(ClaudeQuotaContinuesAfterAVersionCheckThatFailed)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	const auto fail_version_check = [](uam::AppState& app)
	{
		uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id["claude-cli"];
		version.checked = true;
		version.supported = false;
		version.installed_version.clear();
		version.message = version.check_error = "Could not check Claude Code version.";
	};
	{
		ClaudeQuotaFixture fixture;
		PrepareAutomaticQuotaSink(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		fail_version_check(app);
		app.runtime_cli_version_check_queue.push_back({"claude-cli", "local"});
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60)); // A new check is still on its way.
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("waiting"));
		app.runtime_cli_version_check_queue.clear();
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (fixture.injected_input.Bytes().empty() && chat.claude_quota_continuation.state != "held" && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60);
			(void)uam::FlushPendingChatSaves(app);
			(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		UAM_ASSERT_EQ(fixture.session->last_error, std::string());
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
		UAM_ASSERT_EQ(QuotaUserLines(fixture.injected_input.Bytes()), std::size_t{1});
	}
#if !defined(_WIN32)
	// After a restart the provider is stopped, and its one start-up check may have timed out on a busy machine.
	ClaudeQuotaFixture stopped;
	(void)PlaceQuotaChatInGit(stopped, false);
	PrepareAutomaticQuotaSink(stopped);
	stopped.app.acp_sessions.clear();
	fail_version_check(stopped.app);
	ContinueStoppedQuotaChat(stopped.app, stopped.temp.root, stopped.now + 60, false);
#endif
#endif
}

UAM_TEST(ClaudeQuotaShowsTheWaitHasEndedWhenAnotherAgentIsChosen)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const bool running : {true, false})
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		fixture.session->running = fixture.session->session_ready = running;
		const auto shown = [&fixture]() { return uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"]; };
		UAM_ASSERT_EQ(shown()["lifecycleState"], nlohmann::json("waiting_quota"));
		fixture.app.chats.front().uam_agent_id = "plan";
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now));
		UAM_ASSERT_EQ(fixture.app.chats.front().claude_quota_continuation.state, std::string("cancelled"));
		const nlohmann::json ended = shown();
		UAM_ASSERT_EQ(ended["lifecycleState"], nlohmann::json(running ? "ready" : "stopped"));
		UAM_ASSERT(ended["processing"] == false && !ended.contains("limitResetsAt"));
		UAM_ASSERT(ended["lastError"].get<std::string>().find("You've hit your session limit") != std::string::npos);
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 60));
		UAM_ASSERT(fixture.session->queued_prompt.empty());
	}
#endif
}

UAM_TEST(ClaudeQuotaShowsALaterMessagesOwnErrorWhileAGoalWaits)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	Goal goal;
	goal.id = chat.active_goal_id = "limited-goal"; goal.objective = "Finish the work"; goal.loop_count = 1;
	chat.goals.push_back(goal);
	chat.goal_command_revision = fixture.session->goal_command_revision = "revision-1";
	fixture.session->turn_user_message_index = -1;
	fixture.session->goal_turn_kind = "worker_continuation";
	fixture.Send(fixture.Event());
	fixture.Send(fixture.Result());
	StartManualQuotaSink(fixture, true);
	const auto shown = [&fixture]() { return uam::StateSerializer::Serialize(fixture.app)["chats"][0]["acpSession"]; };
	UAM_ASSERT_EQ(shown()["lifecycleState"], nlohmann::json("waiting_quota"));

	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, chat.id, "An ordinary message during the wait", &error));
	(void)DeliverManualQuotaInput(fixture, "An ordinary message during the wait");
	UAM_ASSERT(fixture.session->processing);
	fixture.Send({{"type", "result"}, {"session_id", chat.native_session_id}, {"subtype", "success"}, {"is_error", true}, {"result", "The network connection was lost"}});
	const nlohmann::json failed = shown();
	UAM_ASSERT_EQ(failed["lifecycleState"], nlohmann::json("error"));
	UAM_ASSERT(!failed.contains("limitResetsAt"));
	UAM_ASSERT(failed["lastError"].get<std::string>().find("The network connection was lost") != std::string::npos);

	// The goal keeps its own wait and continues after the reset.
	fixture.session->last_runtime_activity_time_s = 1.0;
	UAM_ASSERT_EQ(chat.goals.front().limit_resets_at_epoch_s, fixture.now + 60);
	UAM_ASSERT(!uam::ResumeStalledGoalLoopForTests(fixture.app, *fixture.session, chat, 100000.0));
	chat.goals.front().limit_resets_at_epoch_s = uam::time::TimestampNowSec() - 1;
	UAM_ASSERT(uam::ResumeStalledGoalLoopForTests(fixture.app, *fixture.session, chat, 100000.0));
	UAM_ASSERT_EQ(chat.goals.front().status, GoalStatus::Active);
#endif
}

UAM_TEST(ClaudeQuotaAutomaticClaimAndSettlementRequireSeparateOwnedFullReceipts)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	PrepareAutomaticQuotaSink(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	uam::AcpQueuedUserPromptState future;
	future.id = "quota-followup";
	future.text = "Raw FIFO after native continuation";
	fixture.session->queued_user_prompts.push_back(future);
	chat.acp_queued_prompts.push_back(future);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const auto before = ReadFile(primary);
	const auto messages = chat.messages;
	const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	auto locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	const auto started = std::chrono::steady_clock::now();
	const bool staged = uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60);
	const auto elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(staged && elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(ReadFile(primary), before);
	UAM_ASSERT_EQ(chat.messages, messages);
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("claimed"));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	UAM_ASSERT(AwaitManualQuotaReceipt(app, chat.id)); // Claim, whose callback stages settlement.
	UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(primary))["claude_quota_continuation"]["state"], nlohmann::json("claimed"));
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.contains(chat.id));
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	std::array<char, 4096> bytes{};
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(*fixture.session, bytes.data(), bytes.size(), &error) <= 0);
	const auto crash_claim = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(crash_claim && crash_claim->claude_quota_continuation.state == "held");
	UAM_ASSERT_EQ(crash_claim->messages, messages);
	UAM_ASSERT(AwaitManualQuotaReceipt(app, chat.id)); // Settlement, still before provider input.
	const auto settled = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(settled && settled->claude_quota_continuation.state == "held"); // Restart normalization, never replay.
	UAM_ASSERT_EQ(settled->messages.size(), messages.size() + 1);
	UAM_ASSERT_EQ(settled->messages.back().content, std::string(uam::acp_detail::kClaudeQuotaContinuationPrompt));
	UAM_ASSERT(settled->messages.back().acp_prompt_not_sent);
	UAM_ASSERT_EQ(settled->acp_queued_prompts.size(), std::size_t{1});
	UAM_ASSERT(settled->acp_queued_prompts.front() == future);
	const auto input = DeliverManualQuotaInput(fixture, uam::acp_detail::kClaudeQuotaContinuationPrompt);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
	UAM_ASSERT(input.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
	UAM_ASSERT(input.find(future.text) == std::string::npos);
	for (int attempt = 0; attempt < 5; ++attempt)
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	UAM_ASSERT_EQ(fixture.session->queued_user_prompts.size(), std::size_t{1});
#endif
}

UAM_TEST(ClaudeQuotaAutomaticClaimSaveFailureHoldsWithoutNativeAttempt)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	PrepareAutomaticQuotaSink(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const auto before = ReadFile(primary);
	const auto messages = chat.messages;
	app.data_root = fixture.temp.root / "blocked-automatic-claim";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked"));
	UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
	UAM_ASSERT(!AwaitManualQuotaReceipt(app, chat.id));
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("held"));
	UAM_ASSERT_EQ(chat.messages, messages);
	UAM_ASSERT_EQ(ReadFile(primary), before);
	UAM_ASSERT(fixture.session->queued_prompt.empty() && fixture.session->prompt_request_id == 0);
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
#endif
}

UAM_TEST(ClaudeQuotaAutomaticClaimRejectsChangedCancelStopNativeAgentAndFifo)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string mutation : {"cancel", "stop", "native", "agent", "fifo", "runtime-fifo", "turn", "owner", "question", "runtime-native", "runtime-provider", "process-host", "transport", "cleanup"})
	{
		ClaudeQuotaFixture fixture;
		PrepareAutomaticQuotaSink(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto count = chat.messages.size();
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		const auto results = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
		if (mutation == "cancel") UAM_ASSERT(uam::CancelAcpTurn(app, chat.id));
		if (mutation == "stop") UAM_ASSERT(uam::StopAcpSession(app, chat.id));
		if (mutation == "native") chat.native_session_id = "44444444-4444-4444-8444-444444444444";
		if (mutation == "agent") fixture.session->active_uam_agent_definition_hash = "changed-agent";
		if (mutation == "question") fixture.session->waiting_for_user_input = true;
		if (mutation == "cleanup") chat.side_cleanup_requested = true;
		if (mutation == "runtime-native") fixture.session->session_id = "88888888-8888-4888-8888-888888888888";
		if (mutation == "runtime-provider") fixture.session->provider_id = "codex-cli";
		if (mutation == "process-host") fixture.session->process_execution_host_id = "replacement-process-host";
		if (mutation == "transport") fixture.session->transport_ownership_error = "Retained rejected transport";
		if (mutation == "turn") ++fixture.session->turn_serial;
		if (mutation == "owner") chat.claude_quota_continuation.id = "replacement-quota-owner";
		if (mutation == "fifo" || mutation == "runtime-fifo")
		{
			uam::AcpQueuedUserPromptState next;
			next.id = "new-fifo-intent";
			next.text = "New input invalidates the old claim";
			fixture.session->queued_user_prompts.push_back(next);
			if (mutation == "fifo") chat.acp_queued_prompts.push_back(next);
			uam::acp_detail::ScheduleChatSave(app, chat, 0.0);
		}
		AwaitQuotaObserver(app, results); // Storage may commit current state; it is not permission to dispatch.
		UAM_ASSERT_EQ(chat.messages.size(), count);
		UAM_ASSERT(fixture.session->queued_prompt.empty() && fixture.session->prompt_request_id == 0);
		if (mutation == "owner") UAM_ASSERT_EQ(chat.claude_quota_continuation.id, std::string("replacement-quota-owner"));
		if (mutation == "fifo") UAM_ASSERT_EQ(fixture.session->queued_user_prompts.front().id, std::string("new-fifo-intent"));
		std::array<char, 4096> bytes{};
		std::string error;
		if (fixture.session->running)
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(*fixture.session, bytes.data(), bytes.size(), &error) <= 0);
	}
#endif
}

UAM_TEST(ClaudeQuotaAutomaticSettlementFailureRetainsUnsentContinuationAndClaimPrimary)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	PrepareAutomaticQuotaSink(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
	UAM_ASSERT(AwaitManualQuotaReceipt(app, chat.id));
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
	const auto retained = fixture.temp.root / "retained-claim-primary";
	fs::rename(app.data_root, retained);
	const auto claimed_bytes = ReadFile(AppPaths::UamChatFilePath(retained, chat.id));
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked settlement"));
	UAM_ASSERT(!AwaitManualQuotaReceipt(app, chat.id));
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("held"));
	UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
	UAM_ASSERT(!fixture.session->processing && fixture.session->prompt_request_id == 0);
	UAM_ASSERT_EQ(ReadFile(AppPaths::UamChatFilePath(retained, chat.id)), claimed_bytes);
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	std::array<char, 4096> bytes{};
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(*fixture.session, bytes.data(), bytes.size(), &error) <= 0);
#endif
}

UAM_TEST(ClaudeQuotaAutomaticSettlementCancellationCannotReleaseOrReplayInput)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string mutation : {"cancel", "root", "agent", "native", "owner", "cleanup"})
	{
		ClaudeQuotaFixture fixture;
		PrepareAutomaticQuotaSink(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		UAM_ASSERT(AwaitManualQuotaReceipt(app, chat.id));
		const auto results = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
		if (mutation == "cancel") UAM_ASSERT(uam::CancelAcpTurn(app, chat.id));
		if (mutation == "root") app.data_root = fixture.temp.root / "replacement-root";
		if (mutation == "agent") fixture.session->active_uam_agent_definition_hash = "replacement-agent";
		if (mutation == "native") chat.native_session_id = "77777777-7777-4777-8777-777777777777";
		if (mutation == "cleanup") chat.side_cleanup_requested = true;
		if (mutation == "owner") chat.claude_quota_continuation.id = "replacement-settlement-owner";
		AwaitQuotaObserver(app, results);
		if (mutation == "cancel") UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("cancelled"));
		if (mutation == "owner") UAM_ASSERT_EQ(chat.claude_quota_continuation.id, std::string("replacement-settlement-owner"));
		UAM_ASSERT(fixture.session->queued_prompt.empty());
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
		(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
		std::array<char, 4096> bytes{};
		std::string error;
		UAM_ASSERT(PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(*fixture.session, bytes.data(), bytes.size(), &error) <= 0);
	}
#endif
}

UAM_TEST(ClaudeQuotaRemoteSmallModelClaimAndSettlementRetainExactGoalScope)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string mutation : {"none", "claim-goal", "settlement-goal", "claim-authority", "settlement-authority"})
	{
		ClaudeQuotaFixture fixture;
		PrepareAutomaticQuotaSink(fixture, true);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto original_count = chat.messages.size();
		UAM_ASSERT(!uam::acp_detail::CanDeferRemotePromptAdmission(app, *fixture.session, chat));
		UAM_ASSERT(uam::acp_detail::CanStageRemoteGoalPromptAdmission(app, *fixture.session, chat));
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		UAM_ASSERT(fixture.injected_input.Bytes().empty());
		if (mutation == "claim-goal") chat.goals.front().objective = "Changed before claim receipt";
		if (mutation == "claim-authority") chat.remote_process_control_token = "replacement-saved-token";
		const auto results = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
		AwaitQuotaObserver(app, results);
		if (mutation == "claim-goal" || mutation == "claim-authority")
		{
			UAM_ASSERT(chat.claude_quota_continuation.state == "held" && chat.messages.size() == original_count);
			UAM_ASSERT(fixture.injected_input.Bytes().empty());
			continue;
		}
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
		if (mutation == "settlement-goal") chat.goals.front().objective = "Changed before settlement receipt";
		if (mutation == "settlement-authority") chat.remote_process_exists = false;
		const auto settled = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [settled](bool saved) { settled->push_back(saved); }));
		AwaitQuotaObserver(app, settled);
		if (mutation == "settlement-goal" || mutation == "settlement-authority")
		{
			UAM_ASSERT(chat.claude_quota_continuation.state == "held" && chat.messages.back().acp_prompt_not_sent);
			UAM_ASSERT(!fixture.session->processing && fixture.injected_input.Bytes().empty());
			continue;
		}
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (fixture.injected_input.Bytes().empty() && std::chrono::steady_clock::now() < deadline)
		{
			uam::FlushPendingChatSaves(app);
			(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
			std::this_thread::yield();
		}
		UAM_ASSERT(fixture.injected_input.writer->Flush(std::chrono::seconds(5)));
		const auto wire = fixture.injected_input.Bytes();
		UAM_ASSERT(wire.starts_with(uam::remote::kRemoteInputDeliveryPrefix));
		UAM_ASSERT_EQ(std::count(wire.begin(), wire.end(), '\n'), 1);
		std::string payload;
		UAM_ASSERT(uam::base64::Decode(wire.substr(wire.rfind(' ') + 1), payload));
		UAM_ASSERT(payload.find(uam::acp_detail::kClaudeQuotaContinuationPrompt) != std::string::npos);
		UAM_ASSERT(payload.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
		UAM_ASSERT(!chat.remote_prompt_delivery_id.empty()); // No native ACK is supplied by the injected sink.
	}
#endif
}

UAM_TEST(ClaudeQuotaForceFlushAfterQuiescenceCannotReleaseClaimOrSettlement)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (bool settlement : {false, true})
	{
		ClaudeQuotaFixture fixture;
		PrepareAutomaticQuotaSink(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto accepted = chat.messages;
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		if (settlement) UAM_ASSERT(AwaitManualQuotaReceipt(app, chat.id));
		(void)uam::AgentRunScheduler::QuiesceInitialForShutdown(app);
		UAM_ASSERT(app.managed_initial_shutdown);
		(void)uam::FlushPendingChatSaves(app, true);
		(void)uam::FlushPendingChatSaves(app, true); // The application's two shutdown publication barriers.
		UAM_ASSERT(fixture.injected_input.Bytes().empty());
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("held"));
		const auto recovered = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(recovered && recovered->claude_quota_continuation.state == "held");
		if (settlement)
		{
			UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && fixture.session->queued_prompt.empty());
			UAM_ASSERT_EQ(recovered->messages.size(), accepted.size() + 1);
			UAM_ASSERT(recovered->messages.back().acp_prompt_not_sent);
		}
		else UAM_ASSERT_EQ(recovered->messages, accepted);
	}
#endif
}

UAM_TEST(ClaudeQuotaStartingManualCancellationWaitsForExactFullReceipt)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	StartManualQuotaSink(fixture, true);
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	session.session_ready = false;
	const std::size_t original_count = chat.messages.size();
	const ClaudeQuotaContinuation cancelled_owner = chat.claude_quota_continuation;
	const fs::path primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const std::string waiting_bytes = ReadFile(primary);
	const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
	UAM_ASSERT(prepared);
	chat.messages.push_back(Message{MessageRole::Assistant, "Unsaved history before manual quota input"});
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	std::string error;
	const auto started = std::chrono::steady_clock::now();
	const bool accepted = uam::SendAcpPrompt(app, chat.id, "Manual input while Claude starts", &error);
	const auto elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(accepted);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(ReadFile(primary), waiting_bytes);
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("cancelled"));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	const auto receipts = std::make_shared<std::vector<bool>>();
	UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [receipts](bool saved) { receipts->push_back(saved); }));
	UAM_ASSERT(receipts->empty());
	// Readiness does not release input while the full admission receipt is outstanding.
	session.session_ready = true;
	UAM_ASSERT(!uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
	UAM_ASSERT_EQ(session.prompt_request_id, 0);
	std::array<char, 4096> bytes{};
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(session, bytes.data(), bytes.size(), &error) <= 0);
	UAM_ASSERT(AwaitManualQuotaReceipt(app, chat.id));
	UAM_ASSERT_EQ(receipts->size(), std::size_t{1});
	UAM_ASSERT(receipts->front());
	const auto durable = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(durable);
	ClaudeQuotaContinuation expected_owner = cancelled_owner;
	expected_owner.state = "cancelled";
	UAM_ASSERT(durable->claude_quota_continuation == expected_owner);
	UAM_ASSERT_EQ(durable->messages.size(), original_count + 2);
	UAM_ASSERT_EQ(durable->messages[original_count].content, std::string("Unsaved history before manual quota input"));
	UAM_ASSERT_EQ(durable->messages.back().content, std::string("Manual input while Claude starts"));
	UAM_ASSERT(durable->messages.back().acp_prompt_not_sent);
	uam::AppState restarted;
	restarted.data_root = app.data_root;
	restarted.settings = app.settings;
	restarted.provider_profiles = app.provider_profiles;
	restarted.chats.push_back(*durable);
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(restarted, fixture.now + 120));
	UAM_ASSERT(restarted.acp_sessions.empty());
	const std::string input = DeliverManualQuotaInput(fixture, "Manual input while Claude starts");
	UAM_ASSERT(input.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
	UAM_ASSERT_EQ(receipts->size(), std::size_t{1});
#endif
}

UAM_TEST(ClaudeQuotaStoppedManualCancellationPreservesFullFifoReceipt)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	chat.memory_enabled = false; chat.memory_level = "off";
	chat.svn_update_pending = true; // Existing preparation gate retains raw input; no VCS/provider worker is polled.
	UAM_ASSERT(!session.running && !session.processing);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const fs::path primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const std::string waiting_bytes = ReadFile(primary);
	const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
	UAM_ASSERT(prepared);
	chat.messages.push_back(Message{MessageRole::Assistant, "Unsaved stopped-session history"});
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	std::string error;
	const auto started = std::chrono::steady_clock::now();
	const bool accepted = uam::SendAcpPrompt(app, chat.id, "First stopped-session manual input", &error);
	const auto elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(accepted);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Second stopped-session manual input", &error));
	UAM_ASSERT_EQ(ReadFile(primary), waiting_bytes);
	UAM_ASSERT(!uam::DrainNextQueuedAcpUserPrompt(app, session, chat));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	UAM_ASSERT(AwaitManualQuotaReceipt(app, chat.id));
	const auto durable = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(durable && durable->claude_quota_continuation.state == "cancelled");
	UAM_ASSERT_EQ(durable->messages, chat.messages);
	UAM_ASSERT_EQ(durable->messages.back().content, std::string("Unsaved stopped-session history"));
	UAM_ASSERT_EQ(durable->acp_queued_prompts, chat.acp_queued_prompts);
	UAM_ASSERT_EQ(durable->acp_queued_prompts.size(), std::size_t{2});
	UAM_ASSERT_EQ(durable->acp_queued_prompts[0].text, std::string("First stopped-session manual input"));
	UAM_ASSERT_EQ(durable->acp_queued_prompts[1].text, std::string("Second stopped-session manual input"));
	UAM_ASSERT_EQ(durable->acp_dispatched_queued_prompt_count, std::size_t{0});
	UAM_ASSERT(!session.running && !session.processing && session.prompt_request_id == 0);
#endif
}

UAM_TEST(ClaudeQuotaPendingTransportSaveFailureRetainsWaitingPrimary)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const bool starting : {false, true})
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		if (starting) StartManualQuotaSink(fixture, true);
		uam::AppState& app = fixture.app;
		uam::AcpSessionState& session = *fixture.session;
		ChatSession& chat = app.chats.front();
		session.session_ready = false;
		chat.memory_enabled = false; chat.memory_level = "off";
		if (!starting) chat.svn_update_pending = true; // Existing preparation gate retains raw input; no VCS/provider worker is polled.
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		const fs::path primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const std::string waiting_bytes = ReadFile(primary);
		const std::size_t original_count = chat.messages.size();
		app.data_root = fixture.temp.root / "blocked-pending-transport";
		UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "Not a directory"));
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Retain pending-transport manual input", &error));
		UAM_ASSERT(!AwaitManualQuotaReceipt(app, chat.id));
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("cancelled"));
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
		UAM_ASSERT_EQ(ReadFile(primary), waiting_bytes);
		UAM_ASSERT_EQ(session.prompt_request_id, 0);
		UAM_ASSERT(!session.processing);
		if (starting)
		{
			UAM_ASSERT_EQ(chat.messages.size(), original_count + 1);
			UAM_ASSERT_EQ(chat.messages.back().content, std::string("Retain pending-transport manual input"));
			UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
			std::array<char, 4096> bytes{};
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(session, bytes.data(), bytes.size(), &error) <= 0);
		}
		else
		{
			UAM_ASSERT_EQ(chat.messages.size(), original_count);
			UAM_ASSERT(session.queue_held && chat.acp_queue_held);
			UAM_ASSERT_EQ(session.queued_user_prompts.size(), std::size_t{1});
			UAM_ASSERT_EQ(session.queued_user_prompts.front().text, std::string("Retain pending-transport manual input"));
			UAM_ASSERT(!uam::DrainNextQueuedAcpUserPrompt(app, session, chat));
		}
	}
#endif
}

UAM_TEST(ClaudeQuotaNoSessionManualAdmissionRetainsFullFifoBeforeReceipt)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const bool already_cancelled : {false, true})
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		uam::AppState& app = fixture.app;
		ChatSession& chat = app.chats.front();
		app.acp_sessions.clear();
		fixture.session = nullptr;
		chat.memory_enabled = false; chat.memory_level = "off";
		if (already_cancelled) chat.claude_quota_continuation.state = "cancelled";
		chat.svn_update_pending = true; // Existing preparation gate retains raw input; no VCS/provider worker is polled.
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		const fs::path primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const std::string before = ReadFile(primary);
		ClaudeQuotaContinuation expected_owner = chat.claude_quota_continuation;
		expected_owner.state = "cancelled";
		const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
		UAM_ASSERT(prepared);
		chat.messages.push_back(Message{MessageRole::Assistant, "Unsaved reopened history"});
		const auto messages = chat.messages;
		std::promise<void> entered;
		std::future<void> locked = entered.get_future();
		std::jthread publication([&entered, prepared]()
		{
			(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
			{
				entered.set_value();
				std::this_thread::sleep_for(std::chrono::milliseconds(350));
				return false;
			});
		});
		UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
		std::string error;
		const auto started = std::chrono::steady_clock::now();
		const bool accepted = uam::SendAcpPrompt(app, chat.id, "First reopened manual input", &error);
		const auto elapsed = std::chrono::steady_clock::now() - started;
		publication.join();
		UAM_ASSERT(accepted);
		UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
		fixture.session = uam::FindAcpSessionForChat(app, chat.id);
		UAM_ASSERT(fixture.session != nullptr);
		UAM_ASSERT_EQ(fixture.session->queued_user_prompts.size(), std::size_t{1});
		const auto first = fixture.session->queued_user_prompts.front();
		UAM_ASSERT(first.direct_admission && !first.prepared_for_delivery);
		const auto receipts = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [receipts](bool saved) { receipts->push_back(saved); }));
		UAM_ASSERT(receipts->empty());
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Second reopened manual input", &error));
		UAM_ASSERT(fixture.session->queued_user_prompts.front() == first);
		UAM_ASSERT_EQ(ReadFile(primary), before);
		UAM_ASSERT(!uam::DrainNextQueuedAcpUserPrompt(app, *fixture.session, chat));
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
		UAM_ASSERT(AwaitManualQuotaReceipt(app, chat.id));
		UAM_ASSERT_EQ(receipts->size(), std::size_t{1});
		UAM_ASSERT(receipts->front());
		const auto durable = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(durable && durable->claude_quota_continuation == expected_owner);
		UAM_ASSERT_EQ(durable->messages, messages);
		UAM_ASSERT_EQ(durable->acp_queued_prompts, chat.acp_queued_prompts);
		UAM_ASSERT_EQ(durable->acp_queued_prompts.size(), std::size_t{2});
		UAM_ASSERT(durable->acp_queued_prompts.front() == first);
		UAM_ASSERT_EQ(durable->acp_queued_prompts[1].text, std::string("Second reopened manual input"));
		UAM_ASSERT_EQ(durable->acp_dispatched_queued_prompt_count, std::size_t{0});
		UAM_ASSERT(!fixture.session->running && !fixture.session->processing && fixture.session->prompt_request_id == 0);
		uam::AppState restarted;
		restarted.data_root = app.data_root;
		restarted.settings = app.settings;
		restarted.provider_profiles = app.provider_profiles;
		restarted.chats.push_back(*durable);
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(restarted, fixture.now + 120));
		UAM_ASSERT(restarted.acp_sessions.empty());
	}
#endif
}

UAM_TEST(ClaudeQuotaNoSessionFailedAdmissionRetainsRawInputAndPreviousPrimary)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	uam::AppState& app = fixture.app;
	ChatSession& chat = app.chats.front();
	app.acp_sessions.clear();
	fixture.session = nullptr;
	chat.memory_enabled = false; chat.memory_level = "off";
	chat.svn_update_pending = true; // Existing preparation gate retains raw input; no VCS/provider worker is polled.
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const fs::path primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const std::string waiting_bytes = ReadFile(primary);
	const auto messages = chat.messages;
	app.data_root = fixture.temp.root / "blocked-no-session-manual-admission";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "Not a directory"));
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Retain reopened manual input", &error));
	fixture.session = uam::FindAcpSessionForChat(app, chat.id);
	UAM_ASSERT(fixture.session != nullptr);
	UAM_ASSERT_EQ(fixture.session->queued_user_prompts.size(), std::size_t{1});
	const auto retained = fixture.session->queued_user_prompts.front();
	UAM_ASSERT(!AwaitManualQuotaReceipt(app, chat.id));
	UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("cancelled"));
	UAM_ASSERT_EQ(ReadFile(primary), waiting_bytes);
	UAM_ASSERT_EQ(chat.messages, messages);
	UAM_ASSERT_EQ(fixture.session->queued_user_prompts.size(), std::size_t{1});
	UAM_ASSERT(fixture.session->queued_user_prompts.front() == retained);
	UAM_ASSERT_EQ(chat.acp_queued_prompts.size(), std::size_t{1});
	UAM_ASSERT(chat.acp_queued_prompts.front() == retained);
	UAM_ASSERT_EQ(retained.text, std::string("Retain reopened manual input"));
	UAM_ASSERT(retained.direct_admission && !retained.prepared_for_delivery);
	UAM_ASSERT_EQ(chat.acp_dispatched_queued_prompt_count, std::size_t{0});
	UAM_ASSERT(fixture.session->queue_held && chat.acp_queue_held);
	UAM_ASSERT(!fixture.session->running && !fixture.session->processing && fixture.session->prompt_request_id == 0);
	UAM_ASSERT(!uam::DrainNextQueuedAcpUserPrompt(app, *fixture.session, chat));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
#endif
}

UAM_TEST(ClaudeQuotaReadyClosedInputPreservesSynchronousCancellationRefusal)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	uam::AppState& app = fixture.app;
	ChatSession& chat = app.chats.front();
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const fs::path primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const std::string waiting_bytes = ReadFile(primary);
	const auto messages = chat.messages;
	// The fixture has no open input handle, even though native readiness is recorded.
	fixture.session->running = fixture.session->session_ready = true;
	app.data_root = fixture.temp.root / "blocked-ready-closed-input";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "Not a directory"));
	std::string error;
	const bool accepted = uam::SendAcpPrompt(app, chat.id, "Refused closed-input manual request", &error);
	fixture.session->running = false;
	UAM_ASSERT(!accepted);
	UAM_ASSERT(error.find("quota continuation cancellation") != std::string::npos);
	UAM_ASSERT_EQ(chat.messages, messages);
	UAM_ASSERT(fixture.session->queued_user_prompts.empty());
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	UAM_ASSERT_EQ(ReadFile(primary), waiting_bytes);
	// Only cancellation storage is retried; the refused manual input was never admitted.
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.contains(chat.id));
#endif
}

UAM_TEST(ClaudeQuotaFailedManualCancellationRetainsWaitingDiskUntilRetry)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	StartManualQuotaSink(fixture);
	uam::AppState& app = fixture.app;
	const fs::path original_root = app.data_root;
	const fs::path primary = AppPaths::UamChatFilePath(original_root, app.chats.front().id);
	const std::string waiting_bytes = ReadFile(primary);
	const std::size_t original_count = app.chats.front().messages.size();
	app.data_root = fixture.temp.root / "manual-quota-blocked";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "Not a directory"));
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, app.chats.front().id, "Retry only this new manual input", &error));
	UAM_ASSERT(!AwaitManualQuotaReceipt(app, app.chats.front().id));
	UAM_ASSERT_EQ(app.chats.front().claude_quota_continuation.state, std::string("cancelled"));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	UAM_ASSERT(app.chats.front().messages.back().acp_prompt_not_sent);
	UAM_ASSERT(!fixture.session->processing);
	UAM_ASSERT_EQ(ReadFile(primary), waiting_bytes);
	const std::optional<ChatSession> uncommitted = ChatRepository::LoadLocalChat(original_root, app.chats.front().id);
	UAM_ASSERT(uncommitted && uncommitted->claude_quota_continuation.state == "waiting");
	// A failed write leaves the original waiting authority on disk; no crash-durable cancellation is claimed.
	std::array<char, 4096> bytes{};
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(*fixture.session, bytes.data(), bytes.size(), &error) <= 0);
	app.data_root = original_root;
	const int user_index = static_cast<int>(app.chats.front().messages.size()) - 1;
	UAM_ASSERT(uam::RetryFailedAcpMessage(app, app.chats.front().id, user_index, &error));
	UAM_ASSERT(AwaitManualQuotaReceipt(app, app.chats.front().id));
	const std::optional<ChatSession> durable = ChatRepository::LoadLocalChat(original_root, app.chats.front().id);
	UAM_ASSERT(durable && durable->claude_quota_continuation.state == "cancelled");
	UAM_ASSERT_EQ(durable->messages.size(), original_count + 1);
	UAM_ASSERT_EQ(durable->messages.back().content, std::string("Retry only this new manual input"));
	uam::AppState restarted;
	restarted.data_root = original_root;
	restarted.settings = app.settings;
	restarted.provider_profiles = app.provider_profiles;
	restarted.chats.push_back(*durable);
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(restarted, fixture.now + 120));
	UAM_ASSERT(restarted.acp_sessions.empty());
	const std::string input = DeliverManualQuotaInput(fixture, "Retry only this new manual input");
	UAM_ASSERT(input.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
#endif
}

UAM_TEST(ClaudeQuotaRepeatedCancelledManualSendKeepsInputBudget)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	StartManualQuotaSink(fixture);
	uam::AppState& app = fixture.app;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, app.chats.front().id, "First new manual input", &error));
	UAM_ASSERT(AwaitManualQuotaReceipt(app, app.chats.front().id));
	(void)DeliverManualQuotaInput(fixture, "First new manual input");
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *fixture.session, app.chats.front(),
	    nlohmann::json{{"type", "result"}, {"session_id", app.chats.front().native_session_id},
	        {"subtype", "success"}, {"is_error", false}}.dump()));
	UAM_ASSERT(!fixture.session->processing);
	UAM_ASSERT_EQ(app.chats.front().claude_quota_continuation.state, std::string("cancelled"));
	const std::shared_ptr<PreparedChatSave> prepared = ChatRepository::PrepareChatSave(app.data_root, app.chats.front());
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const bool accepted = uam::SendAcpPrompt(app, app.chats.front().id, "Second new manual input", &error);
	const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(accepted);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	UAM_ASSERT(AwaitManualQuotaReceipt(app, app.chats.front().id));
	const std::optional<ChatSession> durable = ChatRepository::LoadLocalChat(app.data_root, app.chats.front().id);
	UAM_ASSERT(durable && durable->claude_quota_continuation.state == "cancelled");
	UAM_ASSERT_EQ(durable->messages.back().content, std::string("Second new manual input"));
	const std::string input = DeliverManualQuotaInput(fixture, "Second new manual input");
	UAM_ASSERT(input.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
#endif
}

UAM_TEST(ClaudeQuotaManualAdmissionRejectsReplacedQuotaAuthority)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string mutation : {"id", "agent", "reset"})
	{
		ClaudeQuotaFixture fixture;
		fixture.Wait();
		StartManualQuotaSink(fixture);
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Owned manual quota cancellation", &error));
		UAM_ASSERT(AwaitManualQuotaReceipt(fixture.app, fixture.app.chats.front().id));
		(void)uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front());
		UAM_ASSERT(fixture.session->pending_prompt_delivery != nullptr);
		if (mutation == "id")
		{
			fixture.app.chats.front().claude_quota_continuation.id = "replacement-held-authority";
			fixture.app.chats.front().claude_quota_continuation.state = "held";
		}
		if (mutation == "agent") fixture.app.chats.front().claude_quota_continuation.agent_definition_hash = "replacement-agent";
		if (mutation == "reset") fixture.app.chats.front().claude_quota_continuation.resets_at_epoch_s += 600;
		(void)uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front());
		UAM_ASSERT(fixture.session->pending_prompt_delivery == nullptr);
		UAM_ASSERT(!fixture.session->processing);
		UAM_ASSERT(fixture.app.chats.front().messages.back().acp_prompt_not_sent);
		std::array<char, 4096> bytes{};
		UAM_ASSERT(PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(*fixture.session, bytes.data(), bytes.size(), &error) <= 0);
		UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(fixture.app, fixture.now + 120));
	}
#endif
}

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
namespace
{

constexpr const char* kClaudeDurationParent = "550e8400-e29b-41d4-a716-446655440000";

nlohmann::json ClaudeDurationTool(const nlohmann::json& serialized, const std::string& tool_id)
{
	for (const auto& message : serialized.at("messages"))
	{
		if (!message.contains("toolCalls")) continue;
		for (const auto& tool : message.at("toolCalls")) if (tool.value("id", "") == tool_id) return tool;
	}
	UAM_ASSERT(false);
	return nullptr;
}

nlohmann::json ClaudeDurationChild(const nlohmann::json& tool, const std::string& child_id)
{
	const auto children = tool.find("subAgentChildren");
	if (children != tool.end() && children->is_array())
		for (const auto& child : *children) if (child.value("id", "") == child_id) return child;
	return nullptr;
}

struct ClaudeDurationFixture
{
	TempDir root{"uam-claude-native-child-duration"};
	uam::AppState app;
	ClaudeDurationFixture()
	{
		app.data_root = root.root;
		app.provider_profiles = {ProviderProfileStore::DefaultClaudeProfile()};
		ChatSession chat;
		chat.id = "claude-native-duration-parent";
		chat.provider_id = "claude-cli";
		chat.native_session_id = kClaudeDurationParent;
		chat.execution_host_id = "local";
		chat.messages.push_back({MessageRole::User, "Inspect the private fixture"});
		app.chats.push_back(std::move(chat));
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = Chat().id;
		session->provider_id = "claude-cli";
		session->protocol_kind = "claude-code-stream-json";
		session->session_id = kClaudeDurationParent;
		session->running = session->processing = session->session_ready = true;
		app.acp_sessions.push_back(std::move(session));
	}
	ChatSession& Chat() { return app.chats.front(); }
	uam::AcpSessionState& Session() { return *app.acp_sessions.front(); }
	void Send(const nlohmann::json& frame) { UAM_ASSERT(uam::ProcessAcpLineForTests(app, Session(), Chat(), frame.dump())); }
	std::string ChildId(const std::string& task) { return uam::native_agents::BuildHistoryId("claude-cli", kClaudeDurationParent, task, "local"); }
	void Admit(const std::string& task, const std::string& tool, bool agent = true)
	{
		Send({{"type", "assistant"}, {"session_id", kClaudeDurationParent}, {"uuid", tool + "-assistant"},
		    {"message", {{"content", nlohmann::json::array({{{"type", "tool_use"}, {"id", tool}, {"name", agent ? "Agent" : "Bash"}, {"input", {{"description", "Inspect private fixture"}}}}})}}}});
		Send({{"type", "system"}, {"subtype", "task_started"}, {"session_id", kClaudeDurationParent}, {"task_id", task}, {"tool_use_id", tool}, {"task_type", agent ? "local_agent" : "local_bash"}, {"description", "Private native child"}});
		const auto saved = uam::StateSerializer::SerializeSession(Chat());
		if (agent) UAM_ASSERT_EQ(ClaudeDurationTool(saved, tool).at("subAgentId"), nlohmann::json(ChildId(task)));
	}
	nlohmann::json Terminal(const std::string& task, const std::string& tool, const nlohmann::json& duration = nullptr, const std::string& status = "completed")
	{
		nlohmann::json frame = {{"type", "system"}, {"subtype", "task_notification"}, {"session_id", kClaudeDurationParent}, {"task_id", task}, {"status", status}, {"summary", "Private child result"}};
		if (!tool.empty()) frame["tool_use_id"] = tool;
		if (!duration.is_null()) frame["usage"] = {{"total_tokens", 7}, {"tool_uses", 1}, {"duration_ms", duration}};
		return frame;
	}
	nlohmann::json ReloadedPage()
	{
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, Chat()));
		const auto loaded = ChatRepository::LoadLocalChat(app.data_root, Chat().id);
		UAM_ASSERT(loaded.has_value());
		return uam::StateSerializer::SerializeMessagePage(*loaded, 20, std::nullopt, true);
	}
};

}
#endif

UAM_TEST(ClaudeNativeChildTerminalDurationsSurviveSavedRestoreAndDeferredProjection)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeDurationFixture fixture;
	fixture.Admit("a0123456789abcde", "claude-duration-a");
	fixture.Admit("a1123456789abcde", "claude-duration-b");
	fixture.Send({{"type", "system"}, {"subtype", "task_progress"}, {"session_id", kClaudeDurationParent}, {"task_id", "a0123456789abcde"}, {"tool_use_id", "claude-duration-a"}, {"usage", {{"total_tokens", 3}, {"tool_uses", 1}, {"duration_ms", 1000}}}});
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
	const auto before = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.Chat().id);
	UAM_ASSERT(before.has_value());
	fixture.Chat() = *before;
	fixture.Session().tool_calls.clear();
	fixture.Session().tool_call_message_indices.clear();
	fixture.Session().turn_events.clear();
	fixture.Session().current_assistant_message_index = -1;
	fixture.Session().turn_assistant_message_index = -1;
	fixture.Chat().messages.push_back({MessageRole::User, "Next parent question must stay separate"});
	// Omitted tool_use_id exercises the existing exact saved task-to-tool lookup.
	fixture.Send(fixture.Terminal("a0123456789abcde", "", 9000));
	fixture.Send(fixture.Terminal("a1123456789abcde", "", 21000, "failed"));
	UAM_ASSERT(fixture.Chat().messages.back().role == MessageRole::User);
	UAM_ASSERT(fixture.Chat().messages.back().tool_calls.empty());
	// Restore a completed child from disk again before a contradictory late result.
	// Its original child disposition and duration remain the first recorded result.
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
	const auto completed = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.Chat().id);
	UAM_ASSERT(completed.has_value());
	fixture.Chat() = *completed;
	fixture.Session().tool_calls.clear();
	fixture.Session().tool_call_message_indices.clear();
	fixture.Session().turn_events.clear();
	fixture.Session().current_assistant_message_index = -1;
	fixture.Session().turn_assistant_message_index = -1;
	fixture.Send(fixture.Terminal("a0123456789abcde", "", 999000, "failed"));
	fixture.Send(fixture.Terminal("a1123456789abcde", "", 21000, "failed"));
	const auto page = fixture.ReloadedPage();
	const auto live = uam::StateSerializer::Serialize(fixture.app).at("chats").at(0).at("acpSession").at("toolCalls");
	for (const auto& [task, tool_id, status, duration] : {
	         std::tuple{std::string("a0123456789abcde"), std::string("claude-duration-a"), std::string("completed"), 9000},
	         std::tuple{std::string("a1123456789abcde"), std::string("claude-duration-b"), std::string("failed"), 21000}})
	{
		const auto child = ClaudeDurationChild(ClaudeDurationTool(page, tool_id), fixture.ChildId(task));
		UAM_ASSERT(child.is_object());
		UAM_ASSERT_EQ(child.at("status"), nlohmann::json(status));
		UAM_ASSERT_EQ(child.at("durationMs"), nlohmann::json(duration));
		UAM_ASSERT(!child.contains("startedAtEpochMs") && !child.contains("finishedAtEpochMs"));
		bool found_live = false;
		for (const auto& tool : live) if (tool.value("id", "") == tool_id)
		{
			UAM_ASSERT_EQ(ClaudeDurationChild(tool, fixture.ChildId(task)), child);
			found_live = true;
		}
		UAM_ASSERT(found_live);
	}
#endif
}

UAM_TEST(ClaudeNativeChildDurationRejectsUnownedMalformedAndNonAgentEvidence)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const auto& invalid : std::vector<nlohmann::json>{nullptr, -1, 0.5, 9007199254740992ULL, "9000", true, nlohmann::json::object()})
	{
		ClaudeDurationFixture fixture;
		const std::string task = "a2123456789abcde";
		fixture.Admit(task, "claude-invalid-duration");
		fixture.Send(fixture.Terminal(task, "claude-invalid-duration", invalid));
		const auto child = ClaudeDurationChild(ClaudeDurationTool(fixture.ReloadedPage(), "claude-invalid-duration"), fixture.ChildId(task));
		UAM_ASSERT(!child.contains("durationMs") && !child.contains("startedAtEpochMs") && !child.contains("finishedAtEpochMs"));
	}
	for (const std::string scope : {"foreign-session", "foreign-task", "non-agent"})
	{
		ClaudeDurationFixture fixture;
		const std::string task = "a3123456789abcde";
		fixture.Admit(task, "claude-scope-duration", scope != "non-agent");
		auto terminal = fixture.Terminal(task, "claude-scope-duration", 999000);
		if (scope == "foreign-session") terminal["session_id"] = "55555555-5555-4555-8555-555555555555";
		if (scope == "foreign-task") terminal["task_id"] = "a4123456789abcde";
		fixture.Send(terminal);
		const auto tool = ClaudeDurationTool(fixture.ReloadedPage(), "claude-scope-duration");
		const auto children = tool.find("subAgentChildren");
		if (children != tool.end()) for (const auto& child : *children) UAM_ASSERT(!child.contains("durationMs"));
	}
#endif
}

UAM_TEST(ClaudeNativeChildTerminalDurationPreservesGenuineZero)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeDurationFixture fixture;
	const std::string task = "a5123456789abcde";
	fixture.Admit(task, "claude-zero-duration");
	fixture.Send(fixture.Terminal(task, "claude-zero-duration", 0));
	const auto child = ClaudeDurationChild(ClaudeDurationTool(fixture.ReloadedPage(), "claude-zero-duration"), fixture.ChildId(task));
	UAM_ASSERT(child.is_object());
	UAM_ASSERT_EQ(child.at("durationMs"), nlohmann::json(0));
	UAM_ASSERT(!child.contains("startedAtEpochMs") && !child.contains("finishedAtEpochMs"));
#endif
}

UAM_TEST(ClaudeNativeChildForeignTaskCannotReplaceDurableAssociationBeforeOwnedCompletion)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const bool saved_fallback : {false, true})
	{
		ClaudeDurationFixture fixture;
		const std::string task = "a6123456789abcde";
		const std::string foreign_task = "a7123456789abcde";
		const std::string tool_id = "claude-original-task-tool";
		fixture.Admit(task, tool_id);
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
		if (saved_fallback)
		{
			const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.Chat().id);
			UAM_ASSERT(saved.has_value());
			fixture.Chat() = *saved;
			fixture.Session().tool_calls.clear();
			fixture.Session().tool_call_message_indices.clear();
			fixture.Session().turn_events.clear();
			fixture.Session().current_assistant_message_index = -1;
			fixture.Session().turn_assistant_message_index = -1;
			UAM_ASSERT(fixture.Session().tool_calls.empty());
		}
		else
		{
			UAM_ASSERT(!fixture.Session().tool_calls.empty());
			UAM_ASSERT_EQ(fixture.Session().tool_calls.front().task_id, task);
		}
		fixture.Send(fixture.Terminal(foreign_task, tool_id, 999000));
		if (saved_fallback) UAM_ASSERT(fixture.Session().tool_calls.empty());
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
		const auto after_foreign = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.Chat().id);
		UAM_ASSERT(after_foreign.has_value());
		bool retained_original = false;
		for (const Message& message : after_foreign->messages)
			for (const ToolCall& tool : message.tool_calls) if (tool.id == tool_id)
			{
				// This durable association assertion precedes timing: rejecting a clock
				// after corrupting the saved task link does not protect later delivery.
				UAM_ASSERT_EQ(tool.task_id, task);
				UAM_ASSERT_EQ(tool.sub_agent_id, fixture.ChildId(task));
				retained_original = true;
			}
		UAM_ASSERT(retained_original);
		fixture.Send(fixture.Terminal(task, "", 9000));
		const auto page = fixture.ReloadedPage();
		std::size_t tools = 0;
		for (const auto& message : page.at("messages"))
			if (message.contains("toolCalls")) for (const auto& tool : message.at("toolCalls"))
			{
				++tools;
				UAM_ASSERT_EQ(tool.at("id"), nlohmann::json(tool_id));
			}
		UAM_ASSERT_EQ(tools, std::size_t(1));
		const auto tool = ClaudeDurationTool(page, tool_id);
		UAM_ASSERT_EQ(tool.at("subAgentChildren").size(), std::size_t(1));
		const auto child = ClaudeDurationChild(tool, fixture.ChildId(task));
		UAM_ASSERT_EQ(child.at("status"), nlohmann::json("completed"));
		UAM_ASSERT_EQ(child.at("durationMs"), nlohmann::json(9000));
		UAM_ASSERT(ClaudeDurationChild(tool, fixture.ChildId(foreign_task)).is_null());
	}
#endif
}


namespace uam
{
	// Pure observation of the actual worker future; never harvests or fabricates a receipt.
	bool PendingChatSavePreparationForTests(const AppState& app, const std::string& chat_id, bool& ready);
}

UAM_TEST(ClaudeQuotaRevokedPreparationFailureCannotRejectLaterManualSend)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeQuotaFixture fixture;
	fixture.Wait();
	StartManualQuotaSink(fixture);
	uam::AppState& app = fixture.app;
	std::string error;
	const std::string first_prompt = "First manual input before revoked preparation";
	const std::string second_prompt = "Second manual input after revoked preparation";
	UAM_ASSERT(uam::SendAcpPrompt(app, app.chats.front().id, first_prompt, &error));
	UAM_ASSERT(AwaitManualQuotaReceipt(app, app.chats.front().id));
	const std::string first_input = DeliverManualQuotaInput(fixture, first_prompt);
	UAM_ASSERT_EQ(std::count(first_input.begin(), first_input.end(), '\n'), 1);
	UAM_ASSERT(fixture.session->processing);
	// Finish earlier saves through their real barrier, so the observed worker below
	// belongs only to the deliberately unpersistable captured message snapshot.
	(void)uam::FlushPendingChatSaves(app, true);
	UAM_ASSERT(!app.pending_chat_save_at_by_chat_id.contains(app.chats.front().id));
	UAM_ASSERT(!uam::acp_detail::HasActiveChatSaveWorker(app, app.chats.front().id));
	const fs::path primary = AppPaths::UamChatFilePath(app.data_root, app.chats.front().id);
	const std::string durable_before = ReadFile(primary);
	UAM_ASSERT(fixture.session->turn_user_message_index >= 0);
	const std::size_t first_row = static_cast<std::size_t>(fixture.session->turn_user_message_index);
	UAM_ASSERT_EQ(app.chats.front().messages.at(first_row).content, first_prompt);
	const std::vector<MessageAttachment> original_attachments = app.chats.front().messages.at(first_row).attachments;
	MessageAttachment pending_attachment;
	pending_attachment.id = "private-revoked-inline-original";
	pending_attachment.name = "private-original.txt";
	pending_attachment.kind = "file";
	pending_attachment.mime_type = "text/plain";
	pending_attachment.source = AttachmentSource::NativeInlinePending;
	pending_attachment.native_part_key = "private-revoked-inline-part";
	app.chats.front().messages.at(first_row).attachments.push_back(pending_attachment);
	// This is real message-attachment validation failure, not a fabricated future,
	// failed provider operation, invalid UTF-8 claim or reproduction of the earlier CAS schedule.
	UAM_ASSERT(!ChatRepository::PrepareChatSave(app.data_root, app.chats.front()));
	uam::acp_detail::ScheduleChatSave(app, app.chats.front(), 0.0);
	bool preparation_exists = false;
	bool preparation_ready = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline)
	{
		if (uam::PendingChatSavePreparationForTests(app, app.chats.front().id, preparation_ready))
		{
			preparation_exists = true;
			break;
		}
		(void)uam::FlushPendingChatSaves(app);
		std::this_thread::yield();
	}
	UAM_ASSERT(preparation_exists);
	// Stop flushing before the actual failure becomes ready: its receipt must
	// remain unharvested until after the terminal save and second real admission.
	while (!preparation_ready && std::chrono::steady_clock::now() < deadline)
	{
		UAM_ASSERT(uam::PendingChatSavePreparationForTests(app, app.chats.front().id, preparation_ready));
		std::this_thread::yield();
	}
	UAM_ASSERT(preparation_ready);
	UAM_ASSERT_EQ(ReadFile(primary), durable_before);
	app.chats.front().messages.at(first_row).attachments = original_attachments;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *fixture.session, app.chats.front(),
	    nlohmann::json{{"type", "result"}, {"session_id", app.chats.front().native_session_id},
	        {"subtype", "success"}, {"is_error", false}}.dump()));
	UAM_ASSERT(!fixture.session->processing);
	UAM_ASSERT_EQ(app.chats.front().claude_quota_continuation.state, std::string("cancelled"));
	const auto terminal = ChatRepository::LoadLocalChat(app.data_root, app.chats.front().id);
	UAM_ASSERT(terminal);
	UAM_ASSERT_EQ(terminal->messages.at(first_row).content, first_prompt);
	UAM_ASSERT_EQ(terminal->messages.at(first_row).attachments, original_attachments);
	// The real terminal handler saved valid current history and revoked the old
	// worker. Its earlier failed preparation must not fail this newer owned input.
	UAM_ASSERT(uam::SendAcpPrompt(app, app.chats.front().id, second_prompt, &error));
	UAM_ASSERT(AwaitManualQuotaReceipt(app, app.chats.front().id));
	const auto durable = ChatRepository::LoadLocalChat(app.data_root, app.chats.front().id);
	UAM_ASSERT(durable);
	UAM_ASSERT_EQ(durable->claude_quota_continuation.state, std::string("cancelled"));
	UAM_ASSERT_EQ(durable->messages.at(first_row).attachments, original_attachments);
	UAM_ASSERT_EQ(durable->messages.back().content, second_prompt);
	UAM_ASSERT(!uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 120));
	const std::string input = DeliverManualQuotaInput(fixture, second_prompt);
	UAM_ASSERT(input.find(first_prompt) == std::string::npos);
	UAM_ASSERT(input.find("ACCEPTED-PROMPT-MUST-NOT-REPLAY") == std::string::npos);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
#endif
}

UAM_TEST(ClaudeQuotaAbsentRuntimeClaimRetainsExactSmallModelGoal)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const std::string mutation : {"none", "objective", "missing"})
	{
		ClaudeQuotaFixture fixture;
		fixture.app.settings.central_provider_configuration.enabled = true;
		PrepareAutomaticQuotaSink(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		chat.small_model_mode = true;
		Goal goal;
		goal.id = chat.active_goal_id = "absent-quota-goal-owner";
		goal.objective = "Original exact quota goal";
		chat.goals.push_back(goal);
		fixture.session->active_uam_agent_execution_capability = "uam-central-native-setup";
		fixture.session->processing = true;
		fixture.Wait();
		fixture.session->running = fixture.session->initialized = fixture.session->session_ready = false;
		PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(*fixture.session);
		app.acp_sessions.clear();
		fixture.session = nullptr;
		if (mutation == "missing") chat.goals.clear();
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		const auto messages = chat.messages;
		const auto revision = chat.goal_command_revision;
		UAM_ASSERT(uam::acp_detail::PollClaudeQuotaContinuations(app, fixture.now + 60));
		if (mutation == "objective")
		{
			std::string error;
			UAM_ASSERT(uam::GoalService::UpdateGoalObjective(app, chat.id, goal.id,
			    "Changed objective while quota claim is pending", &error));
			UAM_ASSERT_EQ(chat.goal_command_revision, revision); // Real service contract, not a forged revision.
		}
		const auto claim = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [claim](bool saved) { claim->push_back(saved); }));
		AwaitQuotaObserver(app, claim);
		if (mutation == "none")
		{
			UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("continued"));
			UAM_ASSERT_EQ(chat.messages.size(), messages.size() + 1);
			const auto* native = uam::FindAcpSessionForChat(app, chat.id);
			UAM_ASSERT(native && native->pending_local_launch && !native->running);
		}
		else
		{
			UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("held"));
			UAM_ASSERT_EQ(chat.messages, messages);
			UAM_ASSERT(app.acp_sessions.empty());
		}
		UAM_ASSERT(fixture.injected_input.Bytes().empty());
	}
#endif
}

UAM_TEST(ClaudeStdoutLineArrivingInPiecesIsSearchedOnceAndReadOnce)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	ClaudeAllowanceFixture fixture;
	fixture.session.running = true;
	const auto event = [](double used)
	{
		return nlohmann::json{{"type", "rate_limit_event"}, {"session_id", "allowance-native"}, {"padding", std::string(64U * 1024U, 'x')},
		    {"rate_limit_info", {{"status", "allowed"}, {"rateLimitType", "five_hour"}, {"utilization", used}}}}.dump() + "\n";
	};
	const uam::AcpRateLimitsState& limits = fixture.session.provider_usage.rate_limits;
	const auto read = [&] { return uam::acp_detail::ProcessBufferedAcpStdoutForTests(fixture.app, fixture.session, fixture.chat, nullptr, 256); };
	const std::string first = event(0.29);
	for (std::size_t at = 0; at < first.size(); at += 8192)
	{
		uam::acp_detail::AppendAcpStdoutChunk(fixture.session, first.substr(at, 8192));
		(void)read();
		// Bytes without a newline are never searched again.
		if (at + 8192 < first.size()) UAM_ASSERT_EQ(fixture.session.stdout_searched_bytes, fixture.session.stdout_buffer.size());
	}
	UAM_ASSERT_EQ(limits.primary.used_percent, 29);
	UAM_ASSERT(fixture.session.stdout_buffer.empty() && fixture.session.stdout_searched_bytes == 0);
	// Two lines in one piece, the second unfinished: the search starts again at the front of what is left.
	const std::string second = event(0.42), third = event(0.57);
	uam::acp_detail::AppendAcpStdoutChunk(fixture.session, second + third.substr(0, 20));
	(void)read();
	UAM_ASSERT_EQ(limits.primary.used_percent, 42);
	uam::acp_detail::AppendAcpStdoutChunk(fixture.session, third.substr(20));
	(void)read();
	UAM_ASSERT_EQ(limits.primary.used_percent, 57);
	// A stop that discards the buffer also discards how far it was searched.
	uam::acp_detail::AppendAcpStdoutChunk(fixture.session, third.substr(0, 9000));
	(void)read();
	fixture.session.stdout_buffer.clear();
	uam::acp_detail::AppendAcpStdoutChunk(fixture.session, event(0.6));
	(void)read();
	UAM_ASSERT_EQ(limits.primary.used_percent, 60);
#endif
}
