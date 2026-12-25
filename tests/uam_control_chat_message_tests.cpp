#include "test_harness.h"
#include "app/uam_control_service.h"
#include "common/config/execution_host_config.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/utils/io_utils.h"
#include "common/utils/time_utils.h"

#include <functional>

using namespace uam_test;

namespace
{
	/// A YOLO caller with a live structured session and one UAM capability, plus an existing receiving chat.
	struct CrossChatFixture
	{
		TempDir temp{"uam-control-chat-message"};
		uam::AppState app;
		fs::path workspace;
		CrossChatFixture()
		{
			workspace = temp.root / "workspace";
			fs::create_directories(workspace);
			app.data_root = temp.root / "data";
			fs::create_directories(app.data_root);
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			// handoff uses chat_create, which needs an isolated worktree for the new chat.
			app.settings.git_enabled = true;
			app.settings.git_auto_worktree = true;
			app.settings.git_snapshot_plain_folders = true;
			app.settings.git_snapshot_svn = true;
			app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile(), ProviderProfileStore::DefaultClaudeProfile()};
			ChatSession caller;
			caller.id = "caller";
			caller.title = "Orchestrator";
			caller.created_at = "2026-12-01 10:00:00";
			caller.provider_id = "codex-cli";
			caller.model_id = "parent-model";
			caller.approval_mode = "acceptEdits";
			caller.command_safety_tier = "yolo";
			caller.execution_host_id = "local";
			caller.workspace_directory = workspace.string();
			caller.uam_control_enabled = true;
			caller.uam_agent_id = "build";
			app.chats.push_back(caller);
			ChatSession receiver;
			receiver.id = "receiver";
			receiver.title = "Worker";
			receiver.provider_id = "claude-cli";
			receiver.approval_mode = "default";
			receiver.command_safety_tier = "off";
			receiver.uam_agent_id = "plan";
			receiver.workspace_directory = workspace.string();
			app.chats.push_back(receiver);
			uam::UamControlCapability capability;
			capability.id = "caller-capability";
			capability.directory = temp.root / capability.id;
			fs::create_directories(capability.directory / "responses");
			fs::create_directories(capability.directory / "requests");
			capability.chat_id = "caller";
			capability.session_chat_id = "caller";
			capability.provider_id = "codex-cli";
			capability.agent_id = "build";
			capability.expires_at_epoch_ms = uam::time::SystemEpochMillisecondsNow() + 3600000;
			app.uam_control_capabilities.push_back(capability);
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = "caller";
			session->provider_id = "codex-cli";
			session->running = true;
			session->active_uam_agent_workspace_access = "write";
			session->uam_control_capability_id = capability.id;
			app.acp_sessions.push_back(std::move(session));
			for (const char* provider : {"codex-cli", "claude-cli"})
			{
				uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider, "local")];
				version.checked = true;
				version.supported = true;
				version.installed_version = "1.2.3";
				version.execution_host = app.settings.execution_hosts.front();
			}
		}
		ChatSession& Chat(const std::string& id) { return app.chats.Edit(*std::ranges::find(app.chats, id, &ChatSession::id)); }
		/// Prompts accepted by the fake send, as (chat, text).
		std::vector<std::pair<std::string, std::string>> sent;
		nlohmann::json Call(const std::string& request_id, const std::string& method, nlohmann::json arguments)
		{
			return uam::UamControlService::HandleRequestForTests(app, "caller-capability",
			    {{"requestId", request_id}, {"method", method}, {"arguments", std::move(arguments)}}, uam::time::SystemEpochMillisecondsNow());
		}
		void Flush()
		{
			uam::UamControlService::FlushChatCreateLaunchesForTests(app, [&](uam::AppState&, const std::string& chat_id, const std::string& text, std::string*)
			{
				sent.emplace_back(chat_id, text);
				return true;
			});
		}
		std::optional<nlohmann::json> Response(const std::string& request_id)
		{
			std::string text;
			if (!uam::io::TryReadTextFile(temp.root / "caller-capability" / "responses" / (request_id + ".json"), text)) return std::nullopt;
			return nlohmann::json::parse(text);
		}
		/// Answers the caller chat's card, then sends whatever the answer queued.
		void Answer(const std::string& answer)
		{
			const auto card = uam::UamControlService::PendingApprovalForChat(app, "caller");
			UAM_ASSERT(card.has_value());
			std::string error;
			UAM_ASSERT(uam::UamControlService::ResolveApproval(app, "caller", card->request_id_json, {{"uamTool", {answer}}}, &error));
			Flush();
		}
		/// A call refused outright: an error, no card and nothing sent.
		void AssertRefused(const std::string& request_id, const std::string& method, nlohmann::json arguments, const std::string& fragment)
		{
			const nlohmann::json refused = Call(request_id, method, std::move(arguments));
			UAM_ASSERT(!refused.value("ok", true));
			UAM_ASSERT(refused.value("error", "").find(fragment) != std::string::npos);
			UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, "caller").has_value());
			Flush();
			UAM_ASSERT(sent.empty());
		}
	};
}

UAM_TEST(ChatMessageAlwaysAsksEvenInYolo)
{
	CrossChatFixture fixture;
	UAM_ASSERT_EQ(fixture.Chat("caller").command_safety_tier, std::string("yolo"));
	const nlohmann::json pending = fixture.Call("message-1", "chat_message", {{"chatId", "receiver"}, {"text", "Please rebase on main."}});
	// YOLO skips rules and reviews for other tools, but a cross-chat note always waits for the user.
	UAM_ASSERT(pending.value("pendingApproval", false));
	fixture.Flush();
	UAM_ASSERT(fixture.sent.empty());
	const auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value());
	UAM_ASSERT_EQ(card->questions.front().header, std::string("Message another chat"));
	UAM_ASSERT(card->questions.front().question.find("Worker") != std::string::npos);
	fixture.Answer("Allow");
	UAM_ASSERT_EQ(fixture.sent.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.sent.front().first, std::string("receiver"));
	UAM_ASSERT(fixture.sent.front().second.find("Please rebase on main.") != std::string::npos);
	UAM_ASSERT(fixture.sent.front().second.find("(caller)") != std::string::npos);
	const auto reply = fixture.Response("message-1");
	UAM_ASSERT(reply.has_value() && reply->value("ok", false));
	UAM_ASSERT_EQ((*reply)["result"].value("status", ""), std::string("queued"));
	UAM_ASSERT_EQ(fixture.Chat("caller").uam_control_audit.back().method, std::string("chat_message"));
	// The next note asks again: an Allow is for one call only.
	UAM_ASSERT(fixture.Call("message-2", "chat_message", {{"chatId", "receiver"}, {"text", "And run the tests."}}).value("pendingApproval", false));
	UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(fixture.app, "caller").has_value());
}

UAM_TEST(ChatMessageDeniedQueuesNothing)
{
	CrossChatFixture fixture;
	UAM_ASSERT(fixture.Call("message-denied", "chat_message", {{"chatId", "receiver"}, {"text", "Delete the branch."}}).value("pendingApproval", false));
	fixture.Answer("Deny");
	UAM_ASSERT(fixture.sent.empty());
	UAM_ASSERT(fixture.app.uam_chat_create_launches.empty());
	UAM_ASSERT(fixture.Chat("receiver").messages.empty());
	const auto reply = fixture.Response("message-denied");
	UAM_ASSERT(reply.has_value() && !reply->value("ok", true));
	UAM_ASSERT(reply->value("error", "").find("denied") != std::string::npos);
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(fixture.app, "caller").has_value());
}

UAM_TEST(ChatMessageReceiverKeepsOwnCeiling)
{
	CrossChatFixture fixture;
	// No argument can carry a mode, permission or agent to the receiver.
	for (const char* key : {"approvalMode", "commandSafetyTier", "agentId", "tools"})
		fixture.AssertRefused(std::string("escalate-") + key, "chat_message", {{"chatId", "receiver"}, {"text", "Work."}, {key, "yolo"}},
		                      "unknown method or invalid arguments");
	UAM_ASSERT(fixture.Call("message-ceiling", "chat_message", {{"chatId", "receiver"}, {"text", "Ship it."}}).value("pendingApproval", false));
	fixture.Answer("Allow");
	UAM_ASSERT_EQ(fixture.sent.size(), std::size_t{1});
	// Only text travels; the YOLO caller's settings never reach the receiver.
	const ChatSession& receiver = fixture.Chat("receiver");
	UAM_ASSERT_EQ(receiver.approval_mode, std::string("default"));
	UAM_ASSERT_EQ(receiver.command_safety_tier, std::string("off"));
	UAM_ASSERT_EQ(receiver.uam_agent_id, std::string("plan"));
	UAM_ASSERT_EQ(receiver.provider_id, std::string("claude-cli"));
	UAM_ASSERT(fixture.sent.front().second.find("yolo") == std::string::npos);
}

UAM_TEST(ChatMessageRefusedForReaderOrSideChat)
{
	{
		CrossChatFixture fixture;
		fixture.AssertRefused("unknown", "chat_message", {{"chatId", "missing"}, {"text", "Hi."}}, "No chat");
		fixture.AssertRefused("self", "chat_message", {{"chatId", "caller"}, {"text", "Hi."}}, "itself");
		fixture.Chat("receiver").imported_read_only = true;
		fixture.AssertRefused("import", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "read-only import");
		fixture.Chat("receiver").imported_read_only = false;
		fixture.Chat("receiver").temporary_parent_chat_id = "receiver-parent";
		fixture.AssertRefused("side-target", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "side chat");
		fixture.Chat("receiver").temporary_parent_chat_id.clear();
		fixture.Chat("receiver").agent_run_id = "run-1";
		fixture.AssertRefused("subagent-target", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "subagent");
		fixture.Chat("receiver").agent_run_id.clear();
		fixture.Chat("receiver").goal_owner_chat_id = "goal-owner";
		fixture.AssertRefused("goal-target", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "That chat is a goal iteration");
		// A chat still waiting to create the branch the user chose would start on the wrong one.
		fixture.Chat("receiver").goal_owner_chat_id.clear();
		fixture.Chat("receiver").pending_git_branch_name = "feature/x";
		fixture.AssertRefused("pending-branch-target", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "feature/x");
		UAM_ASSERT_EQ(fixture.Chat("receiver").pending_git_branch_name, std::string("feature/x"));
	}
	{
		// A goal iteration cannot send.
		CrossChatFixture fixture;
		fixture.Chat("caller").goal_owner_chat_id = "goal-owner";
		fixture.AssertRefused("goal-caller", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "A goal iteration cannot");
	}
	{
		// A side chat cannot send.
		CrossChatFixture fixture;
		fixture.Chat("caller").temporary_parent_chat_id = "caller-parent";
		fixture.AssertRefused("side-caller", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "side chat");
	}
	{
		// A read-only agent and a goal reviewer cannot send.
		CrossChatFixture fixture;
		fixture.app.acp_sessions.front()->active_uam_agent_workspace_access = "read";
		fixture.AssertRefused("reader", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "read-only");
	}
	{
		// A reviewer capability captured at launch.
		CrossChatFixture fixture;
		fixture.app.uam_control_capabilities.front().read_only_at_launch = true;
		fixture.AssertRefused("reviewer-launch", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "read-only access");
	}
	{
		// A live goal review turn on the caller's session is refused before the card ...
		CrossChatFixture fixture;
		fixture.app.acp_sessions.front()->goal_review_turn = true;
		fixture.AssertRefused("reviewer-turn", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "read-only access");
		// ... and a review turn that starts while the card waits cannot use the Allow (GoalReviewer's own refusal).
		fixture.app.acp_sessions.front()->goal_review_turn = false;
		UAM_ASSERT(fixture.Call("reviewer-late", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}).value("pendingApproval", false));
		fixture.app.acp_sessions.front()->goal_review_turn = true;
		fixture.Answer("Allow");
		UAM_ASSERT(fixture.sent.empty());
		const auto reply = fixture.Response("reviewer-late");
		UAM_ASSERT(reply.has_value() && reply->value("error", "").find("A goal reviewer cannot message other chats.") != std::string::npos);
	}
	{
		CrossChatFixture fixture;
		fixture.Chat("caller").approval_mode = "plan";
		fixture.AssertRefused("plan", "chat_message", {{"chatId", "receiver"}, {"text", "Hi."}}, "Plan");
	}
	// Both tools are listed as mutations, never as read-only hints.
	for (const nlohmann::json& tool : uam::UamControlService::ToolDefinitionsForTests())
		if (tool.value("name", "") == "chat_message" || tool.value("name", "") == "handoff") UAM_ASSERT(!tool.contains("annotations"));
	UAM_ASSERT(uam::UamControlService::ToolDefinitionsForTests("chat_message,handoff").dump().find("\"chat_message\"") == std::string::npos);
}

UAM_TEST(HandoffCreatesNewChatAndKeepsOriginal)
{
	CrossChatFixture fixture;
	fixture.Chat("caller").provider_option_choices = {{"effort", "high"}};
	const ChatSession original = fixture.Chat("caller");
	const std::size_t chats_before = fixture.app.chats.size();
	// chat_create in YOLO starts at once; a handoff still asks.
	UAM_ASSERT(fixture.Call("handoff-1", "handoff", {{"summary", "Finish the parser; tests in tests/parser."}}).value("pendingApproval", false));
	UAM_ASSERT_EQ(fixture.app.chats.size(), chats_before);
	const auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value());
	UAM_ASSERT_EQ(card->questions.front().header, std::string("Hand off to a new chat"));
	fixture.Answer("Allow");
	UAM_ASSERT_EQ(fixture.app.chats.size(), chats_before + 1);
	const ChatSession& created = fixture.app.chats.back();
	UAM_ASSERT_EQ(created.created_by_chat_id, std::string("caller"));
	UAM_ASSERT(created.provider_option_choices == original.provider_option_choices);
	UAM_ASSERT_EQ(fixture.sent.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.sent.front().first, created.id);
	UAM_ASSERT_EQ(fixture.sent.front().second, std::string("Finish the parser; tests in tests/parser."));
	const auto reply = fixture.Response("handoff-1");
	UAM_ASSERT(reply.has_value() && reply->value("ok", false));
	UAM_ASSERT_EQ((*reply)["result"].value("chatId", ""), created.id);
	// The original chat is kept as it was, apart from its audit record.
	const ChatSession& caller = fixture.Chat("caller");
	UAM_ASSERT_EQ(caller.messages.size(), original.messages.size());
	UAM_ASSERT_EQ(caller.approval_mode, original.approval_mode);
	UAM_ASSERT_EQ(caller.provider_id, original.provider_id);
	UAM_ASSERT_EQ(caller.model_id, original.model_id);
	UAM_ASSERT_EQ(caller.uam_control_audit.back().method, std::string("handoff"));
	// Denied: nothing is created.
	UAM_ASSERT(fixture.Call("handoff-2", "handoff", {{"summary", "Another task."}}).value("pendingApproval", false));
	fixture.Answer("Deny");
	UAM_ASSERT_EQ(fixture.app.chats.size(), chats_before + 1);
}

UAM_TEST(HandoffInheritsCallerCeiling)
{
	CrossChatFixture fixture;
	fixture.Chat("caller").approval_mode = "default";
	fixture.Chat("caller").command_safety_tier = "off";
	fixture.AssertRefused("escalate", "handoff", {{"summary", "Work."}, {"approvalMode", "yolo"}}, "unknown method or invalid arguments");
	UAM_ASSERT(fixture.Call("handoff-claude", "handoff", {{"summary", "Review the parser."}, {"providerId", "claude-cli"}}).value("pendingApproval", false));
	fixture.Answer("Allow");
	const ChatSession& created = fixture.app.chats.back();
	UAM_ASSERT_EQ(created.created_by_chat_id, std::string("caller"));
	UAM_ASSERT_EQ(created.provider_id, std::string("claude-cli"));
	UAM_ASSERT_EQ(created.approval_mode, std::string("default"));
	UAM_ASSERT_EQ(created.command_safety_tier, std::string("off"));
	// chat_create's own refusals hold: Plan mode never hands off.
	CrossChatFixture plan;
	plan.Chat("caller").approval_mode = "plan";
	plan.AssertRefused("handoff-plan", "handoff", {{"summary", "Work."}}, "Plan");
}

UAM_TEST(ChatMessageRechecksRefusalsAfterAllow)
{
	// Each change lands between the card and the user's Allow; the Allow then refuses and queues nothing.
	const auto refused_after_allow = [](const std::function<void(CrossChatFixture&)>& change, const std::string& fragment)
	{
		CrossChatFixture fixture;
		UAM_ASSERT(fixture.Call("recheck", "chat_message", {{"chatId", "receiver"}, {"text", "Merge it."}}).value("pendingApproval", false));
		change(fixture);
		fixture.Answer("Allow");
		UAM_ASSERT(fixture.sent.empty());
		UAM_ASSERT(fixture.app.uam_chat_create_launches.empty());
		const auto reply = fixture.Response("recheck");
		UAM_ASSERT(reply.has_value() && !reply->value("ok", true));
		UAM_ASSERT(reply->value("error", "").find(fragment) != std::string::npos);
	};
	refused_after_allow([](CrossChatFixture& fixture) { fixture.Chat("caller").approval_mode = "plan"; }, "Chats cannot message other chats in Plan mode.");
	refused_after_allow([](CrossChatFixture& fixture) { fixture.Chat("receiver").imported_read_only = true; }, "That chat is a read-only import");
	refused_after_allow([](CrossChatFixture& fixture) { fixture.app.chats.erase_if([](const ChatSession& chat) { return chat.id == "receiver"; }); },
	                    "No chat with that id exists");
}

UAM_TEST(CrossChatCardsShowTheFullTextAndAWiderReceiver)
{
	CrossChatFixture fixture;
	// The receiver runs in YOLO while the caller does not: the card says so.
	fixture.Chat("caller").command_safety_tier = "off";
	fixture.Chat("caller").approval_mode = "default";
	fixture.Chat("receiver").command_safety_tier = "yolo";
	const std::string long_note = std::string(1500, 'a') + " middle " + std::string(400, 'b') + " end-of-note";
	UAM_ASSERT(fixture.Call("long-note", "chat_message", {{"chatId", "receiver"}, {"text", long_note}}).value("pendingApproval", false));
	auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value());
	const std::string question = card->questions.front().question;
	UAM_ASSERT(question.find("Receiver runs in YOLO") != std::string::npos);
	// Up to 2048 bytes are shown in full, so the user sees the whole note.
	UAM_ASSERT(question.find(" end-of-note") != std::string::npos);
	UAM_ASSERT(question.find("truncated") == std::string::npos);
	fixture.Answer("Deny");
	// Beyond the card limit the text is cut with a visible marker.
	const std::string huge = std::string(3000, 'c');
	UAM_ASSERT(fixture.Call("huge-summary", "handoff", {{"summary", huge}, {"providerId", "  claude-cli  "}}).value("pendingApproval", false));
	card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value());
	const std::string summary_question = card->questions.front().question;
	UAM_ASSERT(summary_question.find(std::string(2048, 'c')) != std::string::npos);
	UAM_ASSERT(summary_question.find(std::string(2049, 'c')) == std::string::npos);
	UAM_ASSERT(summary_question.find("[truncated: 952 more bytes not shown]") != std::string::npos);
	// The provider is trimmed as chat_create trims it.
	UAM_ASSERT(summary_question.find("a new claude-cli chat") != std::string::npos);
	fixture.Answer("Deny");
}
