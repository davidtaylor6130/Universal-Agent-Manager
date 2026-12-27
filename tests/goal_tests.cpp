#include "test_harness.h"
#include "cef/state_serializer.h"
#include "app/agent_run_ledger.h"
#include "app/uam_control_service.h"
#include "common/runtime/acp/acp_goal_loop.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/provider/claude_named_session.h"
#include "common/provider/provider_runtime.h"
#include "common/security/read_only_command.h"
#include <functional>
#include <limits>
#include <source_location>

using namespace uam_test;

UAM_TEST(CodexNativeGoalReceiptsRejectChangedIntentAndForeignThreads)
{
	uam::AcpSessionState session;
	session.provider_id = "codex-cli";
	session.running = true;
	session.session_ready = true;
	session.chat_id = "owner";
	session.session_id = "thread-1";
	ChatSession chat;
	chat.id = session.chat_id;
	chat.provider_id = session.provider_id;
	chat.active_goal_id = "goal-1";
	chat.goal_command_revision = "revision-1";
	Goal goal;
	goal.id = chat.active_goal_id;
	goal.objective = "Preserve history";
	goal.execution_owner = "provider";
	goal.provider_command = "/goal";
	goal.token_budget = 8192;
	chat.goals.push_back(goal);
	const uam::AcpSessionState::CodexGoalOwner owner = uam::acp_detail::CaptureCodexNativeGoalOwner(session, chat, goal);
	UAM_ASSERT(uam::acp_detail::CodexGoalReceiptMatchesOwner(session, chat, owner, "thread-1"));
	UAM_ASSERT(!uam::acp_detail::CodexGoalReceiptMatchesOwner(session, chat, owner, "child-thread"));
	chat.goal_command_revision = "revision-2";
	UAM_ASSERT(!uam::acp_detail::CodexGoalReceiptMatchesOwner(session, chat, owner, "thread-1"));
	chat.goal_command_revision = owner.revision;
	chat.goals.front().token_budget = 4096;
	UAM_ASSERT(!uam::acp_detail::CodexGoalReceiptMatchesOwner(session, chat, owner, "thread-1"));
	chat.goals.front().token_budget = owner.token_budget;
	chat.imported_read_only = true;
	UAM_ASSERT(!uam::acp_detail::CodexGoalReceiptMatchesOwner(session, chat, owner, "thread-1"));
}

UAM_TEST(CodexNativeGoalRequestsPreserveObjectiveBudgetAndProvenance)
{
	const nlohmann::json request = uam::acp_detail::BuildCodexGoalSetRequest(17, "thread-1", "Keep all history", "active", 8192, true);
	UAM_ASSERT(request["method"] == "thread/goal/set");
	UAM_ASSERT(request["params"]["threadId"] == "thread-1");
	UAM_ASSERT(request["params"]["objective"] == "Keep all history");
	UAM_ASSERT(request["params"]["tokenBudget"] == 8192);
	UAM_ASSERT(request["params"]["origin"] == "user");
	const nlohmann::json automatic = uam::acp_detail::BuildCodexGoalSetRequest(18, "thread-1", "Keep all history", "paused", 0, false);
	UAM_ASSERT(automatic["params"]["origin"] == "automatic");
	UAM_ASSERT(automatic["params"]["tokenBudget"].is_null());
}

UAM_TEST(CodexNativeGoalQueriesDoNotStartTurns)
{
	const nlohmann::json query = uam::acp_detail::BuildCodexGoalGetRequest(19, "thread-1");
	UAM_ASSERT(query["method"] == "thread/goal/get");
	UAM_ASSERT(query["params"].size() == 1);
	const nlohmann::json clear = uam::acp_detail::BuildCodexGoalClearRequest(20, "thread-1", true);
	UAM_ASSERT(clear["method"] == "thread/goal/clear");
	UAM_ASSERT(clear["params"]["origin"] == "user");
	UAM_ASSERT(!clear["params"].contains("input"));
}

namespace
{
	void ConfigureCodexNativeGoalFixture(uam::AcpSessionState& session, ChatSession& chat, std::int64_t budget = 100)
	{
		session.provider_id = "codex-cli";
		session.chat_id = "native-goal-owner";
		session.session_id = "thread-1";
		session.running = true;
		session.session_ready = true;
		chat.id = session.chat_id;
		chat.provider_id = session.provider_id;
		chat.active_goal_id = "goal-1";
		chat.goal_command_revision = "revision-1";
		Goal goal;
		goal.id = chat.active_goal_id;
		goal.objective = "Preserve history";
		goal.execution_owner = "provider";
		goal.provider_command = "/goal";
		goal.token_budget = budget;
		goal.tokens_used = 20;
		chat.goals.push_back(goal);
		session.codex_goal_owner = uam::acp_detail::CaptureCodexNativeGoalOwner(session, chat, goal);
	}

	nlohmann::json NativeGoalFixtureSnapshot(const ChatSession& chat, const std::string& status = "active", std::int64_t used = 10)
	{
		return {{"threadId", "thread-1"}, {"objective", chat.goals.front().objective}, {"status", status},
			{"createdAt", 100}, {"updatedAt", 101}, {"tokensUsed", used}, {"timeUsedSeconds", 3},
			{"tokenBudget", chat.goals.front().token_budget > 0 ? nlohmann::json(chat.goals.front().token_budget - 20) : nlohmann::json(nullptr)}};
	}

	// Background saves and provider processes have no fixed duration, especially on hosted CI runners.
	constexpr std::chrono::seconds kGoalWaitLimit{30};

	void WaitUntilGoalReady(const std::function<bool()>& ready)
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + kGoalWaitLimit;
		while (!ready() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}

	void WaitForGoalSaves(uam::AppState& app, const std::function<bool()>& ready)
	{
		WaitUntilGoalReady([&]()
		{
			uam::FlushPendingChatSaves(app);
			return ready();
		});
	}

	void FailGoalWait(std::string_view waiting_for, const uam::AppState& app, const uam::AcpSessionState& session, const std::source_location& where)
	{
		const std::string message = std::string(waiting_for) + " (limit " + std::to_string(kGoalWaitLimit.count()) + "s, initial turn pending: " +
			(session.codex_goal_initial_turn_pending.has_value() ? "yes" : "no") + ", resume suppressed: " + (session.goal_resume_suppressed ? "yes" : "no") +
			", goal diagnostic: '" + app.chats.front().goals.front().last_diagnostic + "')";
		uam_test::Fail(message.c_str(), where.file_name(), static_cast<int>(where.line()));
	}

	// A failed or disowned save clears the pending turn without sending it, so that ends the wait at once.
	int WaitForGoalInitialTurn(uam::AppState& app, uam::AcpSessionState& session, const std::source_location where = std::source_location::current())
	{
		WaitForGoalSaves(app, [&]() { return session.codex_goal_initial_turn_request_id != 0 || !session.codex_goal_initial_turn_pending.has_value(); });
		if (session.codex_goal_initial_turn_request_id == 0) FailGoalWait("initial goal turn/start was not sent", app, session, where);
		return session.codex_goal_initial_turn_request_id;
	}

	int WaitForGoalTimingActivation(uam::AppState& app, uam::AcpSessionState& session, const std::source_location where = std::source_location::current())
	{
		const auto activation = [&]()
		{
			const auto found = std::ranges::find_if(session.codex_goal_pending_requests, [](const std::pair<const std::string, uam::AcpSessionState::CodexGoalOwner>& pending)
			{
				return pending.second.action == uam::AcpSessionState::CodexGoalOwner::Action::Activate;
			});
			return found == session.codex_goal_pending_requests.end() ? 0 : std::stoi(found->first);
		};
		WaitForGoalSaves(app, [&]() { return activation() != 0 || !session.codex_goal_initial_turn_pending.has_value(); });
		if (activation() == 0) FailGoalWait("goal activation request was not sent", app, session, where);
		return activation();
	}


	std::string InstallSilentGoalProviderShims(const TempDir& temp)
	{
#if defined(_WIN32)
		for (const std::string name : {"gemini.cmd", "opencode.cmd", "codex.cmd"})
		{
			UAM_ASSERT(uam::io::WriteTextFile(temp.root / name, "@echo off\r\nmore > NUL\r\n"));
		}
		constexpr char separator = ';';
#else
		for (const std::string name : {"gemini", "opencode", "codex"})
		{
			const fs::path shim = temp.root / name;
			UAM_ASSERT(uam::io::WriteTextFile(shim, "#!/bin/sh\ncat >/dev/null\n"));
			std::error_code error;
			fs::permissions(shim, fs::perms::owner_all, fs::perm_options::replace, error);
			UAM_ASSERT(!error);
		}
		constexpr char separator = ':';
#endif
		const char* existing = std::getenv("PATH");
		return temp.root.string() + (existing == nullptr ? "" : std::string(1, separator) + existing);
	}

	uam::AcpSessionState* FindTestAcpSession(uam::AppState& app, std::string_view chat_id)
	{
		const auto found = std::ranges::find_if(app.acp_sessions, [&](const auto& session)
		{
			return session != nullptr && session->chat_id == chat_id;
		});
		return found == app.acp_sessions.end() ? nullptr : found->get();
	}
}

namespace
{
	struct CodexGoalIncarnationFixtureTransport
	{
		IPlatformProcessService& process = PlatformServicesFactory::Instance().process_service;
		uam::AcpSessionState& session;
		CodexGoalIncarnationFixtureTransport(uam::AcpSessionState& owned_session, const TempDir& temp) : session(owned_session)
		{
			std::string error;
#if defined(_WIN32)
			const std::vector<std::string> sink = {"cmd.exe", "/d", "/s", "/c", "more > wire.jsonl"};
#else
			const std::vector<std::string> sink = {"/bin/sh", "-c", "cat > wire.jsonl"};
#endif
			UAM_ASSERT(process.StartStdioProcess(session, temp.root, sink, &error));
		}
		~CodexGoalIncarnationFixtureTransport()
		{
			StopStdioProcessAndWait(session);
		}
	};
}

UAM_TEST(CodexNativeGoalReceiptsRejectRecreatedChatIncarnation)
{
	TempDir temp("native-goal-chat-incarnation");
	uam::AppState app;
	app.data_root = temp.root;
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_owner = {};
	chat.created_at = "2026-10-13T00:00:00.000Z";
	chat.updated_at = chat.created_at;
	app.chats.push_back(chat);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	std::string error;
	const int request_id = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error, true));
	const uam::AcpSessionState::CodexGoalOwner owner = session.codex_goal_pending_requests.at(std::to_string(request_id));
	UAM_ASSERT(uam::acp_detail::CodexGoalReceiptMatchesOwner(session, app.chats.front(), owner, session.session_id));
	ChatSession recreated = app.chats.front();
	recreated.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
	UAM_ASSERT(recreated.id == app.chats.front().id);
	UAM_ASSERT(recreated.created_at == app.chats.front().created_at);
	UAM_ASSERT(recreated.goal_command_revision == app.chats.front().goal_command_revision);
	UAM_ASSERT(!uam::acp_detail::CodexGoalReceiptMatchesOwner(session, recreated, owner, session.session_id));
}

UAM_TEST(CodexNativeGoalLateClearReceiptPreservesCurrentOwner)
{
	TempDir temp("native-goal-late-clear-incarnation");
	uam::AppState app;
	app.data_root = temp.root;
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_owner = {};
	app.chats.push_back(chat);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	std::string error;
	const int probe_id = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error, true));
	session.codex_goal_owner = session.codex_goal_pending_requests.at(std::to_string(probe_id));
	session.codex_goal_pending_requests.clear();
	session.pending_request_methods.clear();
	session.codex_goal_created_at = 100;
	session.codex_goal_owner.binding_created_at = 100;
	session.codex_goal_native_active = true;
	const int clear_id = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::StopCodexNativeGoal(session, app.chats.front(), true, chat.goals.front().id, true));
	UAM_ASSERT(session.codex_goal_pending_requests.at(std::to_string(clear_id)).action == uam::AcpSessionState::CodexGoalOwner::Action::StopClear);
	ChatSession recreated = app.chats.front();
	recreated.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
	recreated.goals.front().native_binding = NativeGoalBinding{1, "codex-cli", "local", session.session_id, recreated.id,
		recreated.goals.front().id, recreated.goals.front().objective, 200, 201, 20, 100, 80, 0};
	app.chats.front() = recreated;
	UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error, true));
	UAM_ASSERT(session.codex_goal_queued_user_action.has_value());
	// A current owner captured by the real entry point must survive the older receipt.
	session.codex_goal_owner = *session.codex_goal_queued_user_action;
	session.codex_goal_native_active = true;
	session.processing = true;
	const uam::AcpSessionState::CodexGoalOwner current = session.codex_goal_owner;
	const int next_request_id = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::HandleCodexGoalResult(app, session, app.chats.front(), "thread/goal/clear", std::to_string(clear_id), {{"cleared", true}}));
	UAM_ASSERT(session.codex_goal_owner.goal_id == current.goal_id);
	UAM_ASSERT(session.codex_goal_native_active);
	UAM_ASSERT(session.processing);
	UAM_ASSERT(session.codex_goal_queued_user_action.has_value());
	UAM_ASSERT(app.chats.front().goals.front().native_binding.has_value());
	UAM_ASSERT(app.chats.front().goals.front().native_binding->created_at == 200);
	UAM_ASSERT(session.next_request_id == next_request_id);
}

UAM_TEST(CodexNativeReplacementNotificationRetiresOwnershipWithoutControls)
{
	TempDir temp("native-goal-replacement");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	uam::AcpSessionState session;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_created_at = 100;
	session.codex_goal_updated_at = 101;
	session.codex_goal_native_active = true;
	app.chats.push_back(chat);
	nlohmann::json replacement = NativeGoalFixtureSnapshot(chat);
	replacement["createdAt"] = 102;
	replacement["updatedAt"] = 103;
	replacement["objective"] = "Other native intent";
	ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHandleMessage(app, session, app.chats.front(),
		{{"method", "thread/goal/updated"}, {"params", {{"threadId", session.session_id}, {"goal", replacement}}}}, nullptr);
	UAM_ASSERT(session.codex_goal_owner.goal_id.empty());
	UAM_ASSERT(!session.codex_goal_native_active);
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, "native_goal_binding_replaced");
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_decision_source, std::string("fallback"));
}

UAM_TEST(CodexNativeStartAtBudgetReportsTheBudgetRule)
{
	TempDir temp("native-goal-start-budget");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	uam::AcpSessionState session;
	ConfigureCodexNativeGoalFixture(session, chat);
	chat.goals.front().tokens_used = chat.goals.front().token_budget;
	chat.goals.front().last_decision_source = "fallback";
	app.chats.push_back(chat);
	std::string error;
	UAM_ASSERT(!uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error, false));
	UAM_ASSERT_EQ(error, std::string("The goal token budget is exhausted."));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, std::string("native_goal_budget_exhausted"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_decision_source, std::string("filter"));
}

UAM_TEST(CodexNativeClearedNotificationIsNotAttributedToAnEarlierDecision)
{
	TempDir temp("native-goal-cleared");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	uam::AcpSessionState session;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_created_at = 100;
	session.codex_goal_updated_at = 101;
	session.codex_goal_native_active = true;
	chat.goals.front().last_decision_source = "model:earlier-reviewer";
	app.chats.push_back(chat);
	ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHandleMessage(app, session, app.chats.front(),
		{{"method", "thread/goal/cleared"}, {"params", {{"threadId", session.session_id}}}}, nullptr);
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, std::string("native_goal_cleared"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_decision_source, std::string("fallback"));
}

UAM_TEST(CodexNativeBindingRoundTripsAndCorruptVersionsHold)
{
	TempDir temp("native-binding-roundtrip");
	ChatSession chat;
	uam::AcpSessionState session;
	ConfigureCodexNativeGoalFixture(session, chat);
	chat.goals.front().native_binding = NativeGoalBinding{1, "codex-cli", "local", "thread-1", chat.id, chat.goals.front().id, "Preserve history", 100, 101, 20, 100, 80, 0};
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
	const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(loaded.has_value());
	UAM_ASSERT(loaded->goals.front().native_binding == chat.goals.front().native_binding);
	std::string json;
	const fs::path file = temp.root / "chats" / (chat.id + ".json");
	UAM_ASSERT(uam::io::TryReadTextFile(file, json));
	nlohmann::json corrupt = nlohmann::json::parse(json);
	corrupt["goals"][0]["nativeBinding"]["version"] = 2;
	UAM_ASSERT(uam::io::WriteTextFile(file, corrupt.dump()));
	const std::optional<ChatSession> invalid = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(invalid.has_value());
	UAM_ASSERT(invalid->goals.front().native_binding.has_value());
	UAM_ASSERT_EQ(invalid->goals.front().native_binding->version, 0);
}

UAM_TEST(CodexNativeDurableBindingMismatchCannotAuthorizeResume)
{
	TempDir temp("native-binding-mismatch");
	for (int mismatch = 0; mismatch < 11; ++mismatch)
	{
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
		uam::AcpSessionState& session = *app.acp_sessions.back();
		ConfigureCodexNativeGoalFixture(session, chat);
		const uam::AcpSessionState::CodexGoalOwner previous_owner = session.codex_goal_owner;
		session.codex_goal_owner = {};
		chat.goals.front().native_binding = NativeGoalBinding{1, "codex-cli", "local", "thread-1", chat.id, chat.goals.front().id, "Preserve history", 100, 101, 20, 100, 80, 0};
		NativeGoalBinding& binding = *chat.goals.front().native_binding;
		if (mismatch == 0) binding.version = 0;
		if (mismatch == 1) binding.thread_id = "foreign-thread";
		if (mismatch == 2) binding.execution_host_id = "foreign-host";
		if (mismatch == 3) binding.objective = "Other intent";
		if (mismatch == 4) binding.uam_budget_at_creation = 200;
		if (mismatch == 5) binding.last_native_tokens_used = 50;
		if (mismatch == 6) binding.native_token_budget = 81;
		if (mismatch == 7) binding.uam_chat_id = "copied-chat";
		if (mismatch == 8) binding.uam_goal_id = "copied-goal";
		if (mismatch >= 9)
		{
			binding.version = 0;
			session.codex_goal_owner = previous_owner;
			if (mismatch == 9) session.codex_goal_owner.objective = "Prior native intent";
			session.codex_goal_created_at = 100;
			session.codex_goal_native_active = true;
		}
		const int next_request_id = session.next_request_id;
		app.chats.push_back(chat);
		std::string error;
		UAM_ASSERT(!uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error));
		UAM_ASSERT_EQ(session.next_request_id, next_request_id);
		UAM_ASSERT(session.codex_goal_owner.goal_id.empty());
		UAM_ASSERT(!session.codex_goal_native_active);
		UAM_ASSERT(session.pending_request_methods.empty());
		UAM_ASSERT(session.codex_goal_pending_requests.empty());
		UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	}
}

UAM_TEST(CodexNativeDurableReceiptRejectsExpandedUnlimitedCeiling)
{
	ChatSession chat;
	uam::AcpSessionState session;
	ConfigureCodexNativeGoalFixture(session, chat, 0);
	chat.goals.front().native_binding = NativeGoalBinding{1, "codex-cli", "local", "thread-1", chat.id, chat.goals.front().id, "Preserve history", 100, 101, 20, 0, 500, 0};
	nlohmann::json receipt = NativeGoalFixtureSnapshot(chat, "active", 10);
	receipt["tokenBudget"] = 501;
	UAM_ASSERT(!uam::acp_detail::ApplyCodexNativeGoalReceipt(session, chat, receipt));
	UAM_ASSERT_EQ(chat.goals.front().tokens_used, static_cast<std::int64_t>(20));
	receipt["tokenBudget"] = 500;
	UAM_ASSERT(uam::acp_detail::ApplyCodexNativeGoalReceipt(session, chat, receipt));
	UAM_ASSERT_EQ(chat.goals.front().native_binding->last_native_tokens_used, static_cast<std::int64_t>(10));
}

UAM_TEST(CodexNativeRestartProbeMismatchPreservesNativeState)
{
	TempDir temp("native-binding-probe");
	for (int mismatch = 0; mismatch < 4; ++mismatch)
	{
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		uam::AcpSessionState session;
		ConfigureCodexNativeGoalFixture(session, chat);
		chat.goals.front().native_binding = NativeGoalBinding{1, "codex-cli", "local", "thread-1", chat.id, chat.goals.front().id, "Preserve history", 100, 101, 20, 100, 80, 0};
		uam::AcpSessionState::CodexGoalOwner owner = session.codex_goal_owner;
		owner.action = uam::AcpSessionState::CodexGoalOwner::Action::Probe;
		owner.resume_existing = true;
		owner.binding_created_at = 100;
		session.codex_goal_owner = {};
		session.codex_goal_created_at = 100;
		session.codex_goal_updated_at = 101;
		session.codex_goal_pending_requests["42"] = owner;
		app.chats.push_back(chat);
		nlohmann::json receipt = NativeGoalFixtureSnapshot(chat, "paused", 0);
		if (mismatch == 0) receipt["createdAt"] = 99;
		if (mismatch == 1) receipt["objective"] = "Other intent";
		if (mismatch == 2) receipt["tokenBudget"] = 81;
		if (mismatch == 3) receipt["updatedAt"] = 100;
		UAM_ASSERT(uam::acp_detail::HandleCodexGoalResult(app, session, app.chats.front(), "thread/goal/get", "42", {{"goal", receipt}}));
		UAM_ASSERT(session.codex_goal_pending_requests.empty());
		UAM_ASSERT(session.pending_request_methods.empty());
		UAM_ASSERT(session.codex_goal_owner.goal_id.empty());
		UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	}
}

UAM_TEST(CodexNativeAutomaticRestartCannotUseDurableBindingAsAuthorization)
{
	TempDir temp("native-binding-automatic");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	uam::AcpSessionState session;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_owner = {};
	chat.goals.front().native_binding = NativeGoalBinding{1, "codex-cli", "local", "thread-1", chat.id, chat.goals.front().id, "Preserve history", 100, 101, 20, 100, 80, 0};
	app.chats.push_back(chat);
	std::string error;
	UAM_ASSERT(!uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), false, &error));
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	UAM_ASSERT(app.chats.front().goals.front().native_binding.has_value());
}

UAM_TEST(CodexNativeBindingSaveFailurePreventsInitialWork)
{
	TempDir temp("native-binding-save-failure");
	uam::AppState app;
	app.data_root = temp.root / "blocked";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "private fixture"));
	ChatSession chat;
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	ConfigureCodexNativeGoalFixture(session, chat);
	uam::AcpSessionState::CodexGoalOwner owner = uam::acp_detail::CaptureCodexNativeGoalOwner(app, session, chat, chat.goals.front());
	owner.action = uam::AcpSessionState::CodexGoalOwner::Action::PreparePaused;
	session.codex_goal_owner = {};
	session.codex_goal_pending_requests["42"] = owner;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::acp_detail::HandleCodexGoalResult(app, session, app.chats.front(), "thread/goal/set", "42", {{"goal", NativeGoalFixtureSnapshot(chat, "paused", 0)}}));
	WaitForGoalSaves(app, [&]() { return !session.codex_goal_initial_turn_pending.has_value(); });
	UAM_ASSERT(!session.codex_goal_initial_turn_pending.has_value());
	UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().messages.front().role, MessageRole::User);
	UAM_ASSERT_EQ(app.chats.front().messages.front().content, app.chats.front().goals.front().objective);
	UAM_ASSERT(app.chats.front().messages.front().acp_prompt_not_sent);
	UAM_ASSERT(app.chats.front().goals.front().native_binding.has_value());
	UAM_ASSERT_EQ(app.chats.front().goals.front().native_binding->created_at, static_cast<std::int64_t>(100));
	UAM_ASSERT(session.goal_resume_suppressed);
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, std::string("native_goal_initial_history_save_failed"));
	std::string blocked_bytes;
	UAM_ASSERT(uam::io::TryReadTextFile(app.data_root, blocked_bytes));
	UAM_ASSERT_EQ(blocked_bytes, std::string("private fixture"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
}

UAM_TEST(CodexNativeLegacyResumeCannotRecreateMissingNativeGoal)
{
	TempDir temp("native-binding-legacy");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	uam::AcpSessionState session;
	ConfigureCodexNativeGoalFixture(session, chat);
	uam::AcpSessionState::CodexGoalOwner owner = session.codex_goal_owner;
	owner.action = uam::AcpSessionState::CodexGoalOwner::Action::Probe;
	session.codex_goal_owner = {};
	session.codex_goal_pending_requests["42"] = owner;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::acp_detail::HandleCodexGoalResult(app, session, app.chats.front(), "thread/goal/get", "42", {{"goal", nullptr}}));
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
}

UAM_TEST(CodexNativeCompletionRemainsUnverifiedAndRetainsActualUsage)
{
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	chat.goals.front().last_verification = "Previous verified evidence";
	UAM_ASSERT(uam::acp_detail::ApplyCodexNativeGoalReceipt(session, chat, NativeGoalFixtureSnapshot(chat, "complete", 30)));
	UAM_ASSERT_EQ(chat.goals.front().status, GoalStatus::Paused);
	UAM_ASSERT_EQ(chat.goals.front().tokens_used, static_cast<std::int64_t>(50));
	UAM_ASSERT_EQ(chat.goals.front().last_diagnostic, std::string("native_goal_complete_unverified"));
	UAM_ASSERT_EQ(chat.goals.front().last_decision_source, std::string("fallback"));
	UAM_ASSERT_EQ(chat.goals.front().last_verification, std::string("Previous verified evidence"));
	UAM_ASSERT(chat.active_goal_id.empty());
	UAM_ASSERT(session.goal_resume_suppressed);
}

UAM_TEST(CodexNativeReceiptsRejectStaleCountersIncarnationsAndExpandedBudgets)
{
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	const nlohmann::json receipt = NativeGoalFixtureSnapshot(chat);
	UAM_ASSERT(uam::acp_detail::ApplyCodexNativeGoalReceipt(session, chat, receipt));
	for (const std::pair<std::string, nlohmann::json>& mutation : std::vector<std::pair<std::string, nlohmann::json>>{
		{"threadId", "foreign-thread"}, {"objective", "Foreign objective"}, {"createdAt", 99},
		{"updatedAt", 100}, {"tokensUsed", 9}, {"tokensUsed", -1}, {"tokenBudget", 81}, {"status", "invented"}})
	{
		nlohmann::json stale = receipt;
		stale[mutation.first] = mutation.second;
		UAM_ASSERT(!uam::acp_detail::ApplyCodexNativeGoalReceipt(session, chat, stale));
		UAM_ASSERT_EQ(chat.goals.front().tokens_used, static_cast<std::int64_t>(30));
		UAM_ASSERT_EQ(chat.goals.front().status, GoalStatus::Active);
	}
}

UAM_TEST(CodexNativeBudgetExhaustionHoldsButZeroRemainsUnlimited)
{
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	UAM_ASSERT(uam::acp_detail::ApplyCodexNativeGoalReceipt(session, chat, NativeGoalFixtureSnapshot(chat, "active", 80)));
	UAM_ASSERT_EQ(chat.goals.front().status, GoalStatus::Paused);
	UAM_ASSERT_EQ(chat.goals.front().tokens_used, static_cast<std::int64_t>(100));
	UAM_ASSERT_EQ(chat.goals.front().last_decision_source, std::string("filter"));
	uam::AcpSessionState unlimited_session;
	ChatSession unlimited;
	ConfigureCodexNativeGoalFixture(unlimited_session, unlimited, 0);
	UAM_ASSERT(uam::acp_detail::ApplyCodexNativeGoalReceipt(unlimited_session, unlimited, NativeGoalFixtureSnapshot(unlimited, "active", 500)));
	UAM_ASSERT_EQ(unlimited.goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(unlimited.goals.front().tokens_used, static_cast<std::int64_t>(520));
}

UAM_TEST(CodexNativeProbePreservesUnboundGoalEvenWithMatchingText)
{
	TempDir temp("uam-native-goal-foreign-probe");
	uam::AppState app;
	app.data_root = temp.root;
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_pending_requests["42"] = session.codex_goal_owner;
	session.pending_request_methods[42] = "thread/goal/get";
	session.codex_goal_owner = {};
	app.chats.push_back(chat);
	UAM_ASSERT(uam::acp_detail::HandleCodexGoalResult(app, session, app.chats.front(), "thread/goal/get", "42", {{"goal", NativeGoalFixtureSnapshot(chat)}}));
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, std::string("native_goal_binding_unavailable_requires_explicit_replace"));
	UAM_ASSERT(session.queued_prompt.empty());
	UAM_ASSERT_EQ(session.pending_request_methods.size(), static_cast<std::size_t>(1));
}

UAM_TEST(CodexNativeClearReceiptCannotStartChangedGoalRevision)
{
	TempDir temp("uam-native-goal-stale-clear");
	uam::AppState app;
	app.data_root = temp.root;
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_pending_requests["42"] = session.codex_goal_owner;
	session.codex_goal_pending_requests["42"].action = uam::AcpSessionState::CodexGoalOwner::Action::ReplaceClear;
	session.codex_goal_owner = {};
	chat.goal_command_revision = "replacement-revision";
	app.chats.push_back(chat);
	UAM_ASSERT(uam::acp_detail::HandleCodexGoalResult(app, session, app.chats.front(), "thread/goal/clear", "42", {{"cleared", true}}));
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT(session.codex_goal_owner.goal_id.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(20));
}

UAM_TEST(CodexNativeProtocolControlsUseRemainingBudgetWithoutDuplicateLoops)
{
	TempDir temp("uam-native-goal-protocol-controls");
	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_owner = {};
	chat.model_id = "goal-fixture-model";
	chat.workspace_directory = temp.root.string();
	app.chats.push_back(chat);
	IPlatformProcessService& process = PlatformServicesFactory::Instance().process_service;
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> sink = {"cmd.exe", "/d", "/s", "/c", "more > wire.jsonl"};
#else
	const std::vector<std::string> sink = {"/bin/sh", "-c", "cat > wire.jsonl"};
#endif
	UAM_ASSERT(process.StartStdioProcess(session, temp.root, sink, &error));
	struct ProcessGuard
	{
		IPlatformProcessService& process;
		uam::AcpSessionState& session;
		~ProcessGuard() { process.StopStdioProcess(session, true); process.CloseStdioProcessHandles(session); }
	} guard{process, session};
	const int query_id = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error, true));
	UAM_ASSERT_EQ(session.pending_request_methods.at(query_id), std::string("thread/goal/get"));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", query_id}, {"result", {{"goal", nullptr}}}});
	UAM_ASSERT_EQ(session.pending_request_methods.at(query_id + 1), std::string("thread/goal/clear"));
	// A repeated get reply must not produce a second clear or set.
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", query_id}, {"result", {{"goal", nullptr}}}});
	UAM_ASSERT_EQ(session.codex_goal_pending_requests.size(), static_cast<std::size_t>(1));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", query_id + 1}, {"result", {{"cleared", false}}}});
	UAM_ASSERT_EQ(session.pending_request_methods.at(query_id + 2), std::string("thread/goal/set"));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", query_id + 2}, {"result", {{"goal", NativeGoalFixtureSnapshot(chat, "paused", 0)}}}});
	const int first_turn_request = WaitForGoalInitialTurn(app, session);
	UAM_ASSERT_EQ(session.pending_request_methods.at(first_turn_request), std::string("turn/start"));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", first_turn_request}, {"result", {{"turn", {{"id", "native-turn-1"}}}}}});
	const int activate_request = WaitForGoalTimingActivation(app, session);
	UAM_ASSERT_EQ(session.pending_request_methods.at(activate_request), std::string("thread/goal/set"));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", activate_request}, {"result", {{"goal", NativeGoalFixtureSnapshot(chat, "active", 0)}}}});
	UAM_ASSERT_EQ(session.codex_goal_capability, uam::AcpSessionState::CodexGoalCapability::StateApi);
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(20));
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	UAM_ASSERT(session.processing);
	ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHandleMessage(app, session, app.chats.front(), {{"method", "turn/started"}, {"params", {{"threadId", session.session_id}, {"turn", {{"id", "native-turn-1"}}}}}}, nullptr);
	ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHandleMessage(app, session, app.chats.front(), {{"method", "turn/completed"}, {"params", {{"threadId", session.session_id}, {"turn", {{"id", "native-turn-1"}, {"status", "completed"}}}}}}, nullptr);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT(session.processing);
	UAM_ASSERT(session.queued_prompt.empty());
	UAM_ASSERT(!session.goal_review_scheduled);
	const int next_request = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), false, &error));
	UAM_ASSERT_EQ(session.next_request_id, next_request);
	// Pausing and resuming the same bound native goal preserves its original accounting.
	UAM_ASSERT(uam::acp_detail::ApplyCodexNativeGoalReceipt(session, app.chats.front(), NativeGoalFixtureSnapshot(chat, "active", 10)));
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, chat.active_goal_id, GoalStatus::Paused, true));
	int pause_id = -1;
	for (const std::pair<const std::string, uam::AcpSessionState::CodexGoalOwner>& pending : session.codex_goal_pending_requests)
	{
		if (pending.second.action != uam::AcpSessionState::CodexGoalOwner::Action::StopPause) continue;
		UAM_ASSERT(pause_id < 0);
		pause_id = std::stoi(pending.first);
	}
	UAM_ASSERT(pause_id >= 0);
	UAM_ASSERT_EQ(session.pending_request_methods.at(pause_id), std::string("thread/goal/set"));
	const int requests_after_pause = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::StopCodexNativeGoal(session, app.chats.front(), true, chat.active_goal_id, false));
	UAM_ASSERT_EQ(session.next_request_id, requests_after_pause);
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", pause_id}, {"result", {{"goal", NativeGoalFixtureSnapshot(chat, "paused", 30)}}}});
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(50));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, chat.active_goal_id));
	// Simulate a new provider process losing volatile receipt ownership after durable pause.
	const std::optional<ChatSession> paused_saved = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(paused_saved.has_value() && paused_saved->goals.front().native_binding.has_value());
	session.codex_goal_owner = {};
	session.codex_goal_created_at = 0;
	session.codex_goal_updated_at = 0;
	const int resume_id = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", resume_id}, {"result", {{"goal", NativeGoalFixtureSnapshot(chat, "paused", 30)}}}});
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", resume_id + 1}, {"result", {{"goal", NativeGoalFixtureSnapshot(chat, "paused", 30)}}}});
	const int resume_turn_request = WaitForGoalInitialTurn(app, session);
	UAM_ASSERT_EQ(session.pending_request_methods.at(resume_turn_request), std::string("turn/start"));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", resume_turn_request}, {"result", {{"turn", {{"id", "native-resume-2"}}}}}});
	const int resume_activation = WaitForGoalTimingActivation(app, session);
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", resume_activation}, {"result", {{"goal", NativeGoalFixtureSnapshot(chat, "active", 30)}}}});
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(50));
	UAM_ASSERT_EQ(session.codex_goal_created_at, static_cast<std::int64_t>(100));
	std::string wire;
	WaitUntilGoalReady([&]() { return uam::io::TryReadTextFile(temp.root / "wire.jsonl", wire) && std::count(wire.begin(), wire.end(), '\n') >= 10; });
	std::istringstream lines(wire);
	std::vector<nlohmann::json> requests;
	for (std::string line; std::getline(lines, line);) requests.push_back(nlohmann::json::parse(line));
	UAM_ASSERT_EQ(requests.size(), static_cast<std::size_t>(10));
	UAM_ASSERT_EQ(requests[2]["params"]["tokenBudget"].get<std::int64_t>(), static_cast<std::int64_t>(80));
	UAM_ASSERT(requests[2]["params"]["origin"] == "user");
	UAM_ASSERT(requests[2]["params"]["status"] == "paused");
	UAM_ASSERT(requests[3]["method"] == "turn/start");
	UAM_ASSERT(requests[3]["params"]["input"][0]["text"] == chat.goals.front().objective);
	UAM_ASSERT(requests[3]["params"]["approvalPolicy"] == "on-request");
	UAM_ASSERT(requests[3]["params"]["sandboxPolicy"]["networkAccess"] == false);
	UAM_ASSERT(requests[3]["params"]["model"] == "goal-fixture-model");
	UAM_ASSERT(requests[4]["params"]["status"] == "active");
	UAM_ASSERT(!requests[4]["params"].contains("objective"));
	UAM_ASSERT(!requests[4]["params"].contains("tokenBudget"));
	UAM_ASSERT(requests[5]["params"]["status"] == "paused");
	UAM_ASSERT(!requests[5]["params"].contains("tokenBudget"));
	UAM_ASSERT(requests[6]["method"] == "thread/goal/get");
	UAM_ASSERT(!requests[7]["params"].contains("objective"));
	UAM_ASSERT(requests[8]["params"]["input"].empty());
	UAM_ASSERT(!requests[9]["params"].contains("tokenBudget"));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
	for (const nlohmann::json& request : requests)
	{
		if (request["method"] != "turn/start") continue;
		for (const nlohmann::json& input : request["params"]["input"])
		{
			if (!input.contains("text") || !input["text"].is_string()) continue;
			const std::string text = input["text"].get<std::string>();
			UAM_ASSERT(text != "/goal" && !text.starts_with("/goal ") && !text.starts_with("/goal\n"));
		}
	}
}

UAM_TEST(CodexNativeMalformedClearNeverSetsOrExpandsBudget)
{
	TempDir temp("uam-native-goal-bad-clear");
	uam::AppState app;
	app.data_root = temp.root;
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_pending_requests["42"] = session.codex_goal_owner;
	session.codex_goal_pending_requests["42"].action = uam::AcpSessionState::CodexGoalOwner::Action::ReplaceClear;
	session.codex_goal_owner = {};
	app.chats.push_back(chat);
	UAM_ASSERT(uam::acp_detail::HandleCodexGoalResult(app, session, app.chats.front(), "thread/goal/clear", "42", {{"cleared", "yes"}}));
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	UAM_ASSERT(session.pending_request_methods.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(20));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, std::string("native_goal_clear_unconfirmed"));
}

UAM_TEST(CodexNativeUnsupportedProbeUsesDurableUamOwnership)
{
	TempDir temp("uam-native-goal-unsupported");
	uam::AppState app;
	app.data_root = temp.root;
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.processing = true;
	session.codex_goal_pending_requests["42"] = session.codex_goal_owner;
	session.codex_goal_owner = {};
	app.chats.push_back(chat);
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	app.acp_sessions.front()->chat_id = chat.id;
	app.acp_sessions.front()->processing = true;
	uam::acp_detail::AcpFailureDetails failure;
	failure.method = "thread/goal/get";
	failure.request_id = "42";
	failure.has_code = true;
	failure.code = -32601;
	UAM_ASSERT(uam::acp_detail::HandleCodexGoalError(app, session, app.chats.front(), failure));
	UAM_ASSERT_EQ(session.codex_goal_capability, uam::AcpSessionState::CodexGoalCapability::Unsupported);
	UAM_ASSERT_EQ(app.chats.front().goals.front().execution_owner, std::string("uam"));
	UAM_ASSERT(app.chats.front().goals.front().provider_command.empty());
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->goals.front().execution_owner, std::string("uam"));
}

UAM_TEST(CodexNativeQueuedUserControlRejectsChangedRevision)
{
	TempDir temp("uam-native-goal-queued-revision");
	uam::AppState app;
	app.data_root = temp.root;
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	session.codex_goal_queued_user_action = session.codex_goal_owner;
	session.codex_goal_owner = {};
	chat.goal_command_revision = "new-user-intent";
	app.chats.push_back(chat);
	uam::acp_detail::DrainQueuedCodexNativeGoal(app, session, app.chats.front());
	UAM_ASSERT(!session.codex_goal_queued_user_action.has_value());
	UAM_ASSERT(session.codex_goal_pending_requests.empty());
	UAM_ASSERT(session.pending_request_methods.empty());
}

UAM_TEST(GoalServiceBuildContinuationPromptIncludesObjectiveAndBudget)
{
	Goal goal;
	goal.id = "goal_test_1";
	goal.objective = "Refactor the caching layer to reduce cold-start latency by 50%.";
	goal.status = GoalStatus::Active;
	goal.token_budget = 8000;
	goal.tokens_used = 1500;

	const std::string prompt = uam::GoalService::BuildContinuationPrompt(goal, goal.tokens_used, goal.token_budget);

	UAM_ASSERT(!prompt.empty());
	UAM_ASSERT(prompt.find(goal.objective) != std::string::npos);
	UAM_ASSERT(prompt.find("Continue working toward the active thread goal.") != std::string::npos);
	UAM_ASSERT(prompt.find("used=1500") != std::string::npos);
	UAM_ASSERT(prompt.find("budget=8000") != std::string::npos);
	UAM_ASSERT(prompt.find("remaining=6500") != std::string::npos);
}

UAM_TEST(GoalServiceBuildContinuationPromptReturnsEmptyForBlankObjective)
{
	Goal goal;
	goal.id = "goal_test_2";
	goal.objective = " \t ";
	goal.status = GoalStatus::Active;

	const std::string prompt = uam::GoalService::BuildContinuationPrompt(goal, 0, 0);
	UAM_ASSERT(prompt.empty());
}

UAM_TEST(GoalServiceRejectsBlankObjectivesAndUpdatesOnlyEditableUamGoals)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-edit-goal";
	app.chats.push_back(chat);

	std::string goal_id;
	UAM_ASSERT(!uam::GoalService::CreateGoal(app, chat.id, " \t ", 0, &goal_id));
	UAM_ASSERT(app.chats.front().goals.empty());
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Original objective", 100, &goal_id));
	Goal& goal = app.chats.front().goals.front();
	goal.completed_items = {"kept"};
	goal.remaining_items = {"next"};
	goal.current_step = "next";
	goal.loop_count = 3;
	const std::string created_at = goal.created_at;

	std::string error;
	UAM_ASSERT(uam::GoalService::UpdateGoalObjective(app, chat.id, goal_id, "  Revised objective  ", &error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT_EQ(goal.objective, std::string("Revised objective"));
	UAM_ASSERT_EQ(goal.completed_items, (std::vector<std::string>{"kept"}));
	UAM_ASSERT_EQ(goal.remaining_items, (std::vector<std::string>{"next"}));
	UAM_ASSERT_EQ(goal.current_step, std::string("next"));
	UAM_ASSERT_EQ(goal.loop_count, 3);
	UAM_ASSERT_EQ(goal.created_at, created_at);
	UAM_ASSERT(uam::GoalService::BuildContinuationPrompt(goal, 0, 100).find("Revised objective") != std::string::npos);

	UAM_ASSERT(!uam::GoalService::UpdateGoalObjective(app, chat.id, goal_id, "   ", &error));
	UAM_ASSERT_EQ(error, std::string("Goal objective is required."));
	goal.execution_owner = "provider";
	goal.provider_command = "/goal";
	UAM_ASSERT(!uam::GoalService::UpdateGoalObjective(app, chat.id, goal_id, "Provider edit", &error));
	UAM_ASSERT_EQ(error, std::string("Only non-complete UAM-managed goals can be edited."));
	goal.execution_owner = "uam";
	goal.status = GoalStatus::Complete;
	UAM_ASSERT(!uam::GoalService::UpdateGoalObjective(app, chat.id, goal_id, "Completed edit", &error));
	UAM_ASSERT_EQ(error, std::string("Only non-complete UAM-managed goals can be edited."));
}

UAM_TEST(GoalServiceReviewsWithTheGoalReviewerModelInEveryMode)
{
	ChatSession chat;
	chat.model_id = "normal-model";
	Goal goal;
	goal.worker_model_id = "fast-worker";
	goal.reviewer_model_id = "smart-reviewer";

	// The worker uses the chat model unless Architect + worker is on; the reviewer model always applies.
	UAM_ASSERT_EQ(uam::GoalService::WorkerModelId(chat, goal), std::string("normal-model"));
	UAM_ASSERT_EQ(uam::GoalService::ReviewerModelId(chat, goal), std::string("smart-reviewer"));
	chat.small_model_mode = true;
	UAM_ASSERT_EQ(uam::GoalService::WorkerModelId(chat, goal), std::string("fast-worker"));
	UAM_ASSERT_EQ(uam::GoalService::ReviewerModelId(chat, goal), std::string("smart-reviewer"));
	chat.small_model_mode = false;
	goal.reviewer_model_id.clear();
	UAM_ASSERT_EQ(uam::GoalService::ReviewerModelId(chat, goal), std::string("normal-model"));
}

UAM_TEST(GoalReviewerModelFallsBackToTheChatModelWhenTheSessionDoesNotOfferIt)
{
	ChatSession chat;
	chat.model_id = "opus";
	Goal goal;
	goal.reviewer_model_id = "haiku";
	uam::AcpSessionState session;
	// No advertised model list: the configured reviewer is used as-is.
	UAM_ASSERT_EQ(uam::GoalService::ReviewerModelId(chat, goal, &session), std::string("haiku"));
	uam::AcpConfigOptionState option;
	option.id = "model";
	option.category = "model";
	uam::AcpConfigOptionChoiceState choice;
	choice.value = "opus";
	option.choices.push_back(choice);
	session.available_config_options.push_back(option);
	UAM_ASSERT_EQ(uam::GoalService::ReviewerModelId(chat, goal, &session), std::string("opus"));
	choice.value = "haiku";
	session.available_config_options.front().choices.push_back(choice);
	UAM_ASSERT_EQ(uam::GoalService::ReviewerModelId(chat, goal, &session), std::string("haiku"));
}

UAM_TEST(GoalReviewPromptCarriesCappedWorkspaceChangesAndAcceptedGitReads)
{
	std::vector<std::tuple<std::string, std::string, int, int>> files;
	for (int index = 0; index < 200; ++index) files.emplace_back("src/file_" + std::to_string(index) + ".cpp", "M", index, 1);
	const std::string summary = uam::GoalService::SummarizeWorkspaceChanges(files);
	UAM_ASSERT(summary.size() <= 2048 + 64);
	UAM_ASSERT(summary.find("M src/file_0.cpp +0 -1\n") != std::string::npos);
	UAM_ASSERT(uam::GoalService::SummarizeWorkspaceChanges({{"a.txt", "A", 0, 0}}) == "A a.txt\n"); // no counts without line stats
	UAM_ASSERT(summary.find("more changed files") != std::string::npos);
	UAM_ASSERT(uam::GoalService::SummarizeWorkspaceChanges({}).empty());
	Goal goal;
	goal.objective = "Add the parser.";
	const std::string review = uam::GoalService::BuildReviewPrompt(goal, goal.objective, "Done.", 0, false, summary, uam::VcsType::Git);
	UAM_ASSERT(review.find("<workspaceChanges>\nM src/file_0.cpp") != std::string::npos);
	UAM_ASSERT(uam::GoalService::BuildReviewPrompt(goal, goal.objective, "Done.", 0, false, {}, uam::VcsType::Git).find("<workspaceChanges>") == std::string::npos);
	// The commands the prompt names pass the reviewer's read-only ceiling; compound forms do not.
	// Every command the prompt names passes the reviewer's read-only ceiling exactly as written; compound or
	// unsafe forms do not.
	const uam::command_safety::ReadScope scope{.workspace = fs::temp_directory_path() / "uam-goal-review-scope", .resolve_executables = false};
	const auto read = [&](std::string_view command) { return uam::command_safety::IsReadOnlyCommand(command, scope); };
	for (const std::string command : {"git status --short --ignore-submodules", "git diff --no-ext-diff --no-textconv"})
	{
		UAM_ASSERT(review.find("`" + command + "`") != std::string::npos);
		UAM_ASSERT(read(command));
	}
	UAM_ASSERT(read("git diff --no-ext-diff --no-textconv --stat"));
	UAM_ASSERT(read("git diff --no-ext-diff --no-textconv -- src/parser.cpp"));
	for (const std::string_view refused : {"git status --short", "git diff", "git status --short --ignore-submodules; git diff --no-ext-diff --no-textconv",
	         "git status --short --ignore-submodules && git diff --no-ext-diff --no-textconv", "git diff --no-ext-diff --no-textconv | head"})
		UAM_ASSERT(!read(refused));
}

UAM_TEST(GoalReviewPromptNamesReadsForTheWorkspaceVcs)
{
	Goal goal;
	goal.objective = "Add the parser.";
	const uam::command_safety::ReadScope scope{.workspace = fs::temp_directory_path() / "uam-goal-review-scope", .resolve_executables = false};
	const auto read = [&](std::string_view command) { return uam::command_safety::IsReadOnlyCommand(command, scope); };
	const std::vector<std::string> git = {"git status --short --ignore-submodules", "git diff --no-ext-diff --no-textconv"};
	const std::vector<std::string> svn = {"svn status", "svn diff --internal-diff"};
	const auto names = [](const std::string& prompt, const std::vector<std::string>& commands)
	{
		return std::ranges::all_of(commands, [&](const std::string& command) { return prompt.find("`" + command + "`") != std::string::npos; });
	};

	// An SVN working copy is told to use SVN's reads, which pass the reviewer's ceiling exactly as written.
	const std::string svn_review = uam::GoalService::BuildReviewPrompt(goal, goal.objective, "Done.", 0, false, "M src/parser.cpp\n", uam::VcsType::Svn);
	UAM_ASSERT(svn_review.find("Accepted SVN reads: ") != std::string::npos);
	UAM_ASSERT(names(svn_review, svn) && svn_review.find("`git ") == std::string::npos);
	UAM_ASSERT(svn_review.find("<workspaceChanges>\nM src/parser.cpp") != std::string::npos);
	for (const std::string& command : svn) UAM_ASSERT(read(command));
	UAM_ASSERT(read("svn diff --internal-diff --summarize"));
	UAM_ASSERT(read("svn diff --internal-diff -- src/parser.cpp"));
	for (const std::string_view refused : {"svn diff", "svn status; svn diff --internal-diff", "svn diff --internal-diff | head"})
		UAM_ASSERT(!read(refused));

	// Git keeps its reads; an undetected system (an SSH workspace) is given both.
	const std::string git_review = uam::GoalService::BuildReviewPrompt(goal, goal.objective, "Done.", 0, false, {}, uam::VcsType::Git);
	UAM_ASSERT(names(git_review, git) && git_review.find("`svn ") == std::string::npos);
	const std::string unknown_review = uam::GoalService::BuildReviewPrompt(goal, goal.objective, "Done.", 0, false, {}, std::nullopt);
	UAM_ASSERT(names(unknown_review, git) && names(unknown_review, svn));
	UAM_ASSERT(unknown_review.find("in an SVN working copy") != std::string::npos);
}

UAM_TEST(GoalServiceMaintainsOnlyOneActiveGoalPerChat)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-single-active-goal";
	chat.model_id = "worker-v1";
	chat.reviewer_model_id = "reviewer-chat";
	app.settings.provider_chat_defaults[uam::provider_ids::kCodexCli].reviewer_model_id = "reviewer-v1";
	app.chats.push_back(chat);

	std::string first_goal_id;
	std::string second_goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "First goal.", 0, &first_goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, first_goal_id));
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Second goal.", 0, &second_goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, second_goal_id));

	UAM_ASSERT(first_goal_id.starts_with("goal-"));
	UAM_ASSERT(second_goal_id.starts_with("goal-"));
	UAM_ASSERT(first_goal_id != second_goal_id);
	UAM_ASSERT_EQ(std::ranges::count(app.chats.front().goals, GoalStatus::Active, &Goal::status), static_cast<std::ptrdiff_t>(1));
	UAM_ASSERT_EQ(app.chats.front().goals.front().worker_model_id, std::string("worker-v1"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().reviewer_model_id, std::string("reviewer-chat"));
}

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && UAM_ENABLE_RUNTIME_OPENCODE_CLI
UAM_TEST(GoalReviewerDefaultsToTheProviderCheapModelUnlessTheUserChoseOne)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kClaudeCli);
	chat.id = "chat-cheap-reviewer";
	chat.model_id = "opus";
	app.chats.push_back(chat);
	std::string goal_id;

	// No chat or provider reviewer choice: reviews run on the provider's cheap model, not the worker model (#1235).
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Cheap review.", 0, &goal_id));
	UAM_ASSERT_EQ(app.chats.front().goals.back().reviewer_model_id, std::string("haiku"));
	// An explicit provider default and an explicit chat choice still win, in that order.
	app.settings.provider_chat_defaults[uam::provider_ids::kClaudeCli].reviewer_model_id = "sonnet";
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Default review.", 0, &goal_id));
	UAM_ASSERT_EQ(app.chats.front().goals.back().reviewer_model_id, std::string("sonnet"));
	app.chats.front().reviewer_model_id = "opus";
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Chosen review.", 0, &goal_id));
	UAM_ASSERT_EQ(app.chats.front().goals.back().reviewer_model_id, std::string("opus"));
	// Architect + worker chats (often local models) keep their worker model; a provider with no cheap model does too.
	UAM_ASSERT_EQ(uam::GoalService::DefaultReviewerModelId(app.chats.front(), "opus"), std::string("haiku"));
	app.chats.front().small_model_mode = true;
	UAM_ASSERT_EQ(uam::GoalService::DefaultReviewerModelId(app.chats.front(), "opus"), std::string("opus"));
	app.chats.front().small_model_mode = false;
	app.chats.front().provider_id = uam::provider_ids::kOpenCodeCli;
	UAM_ASSERT_EQ(uam::GoalService::DefaultReviewerModelId(app.chats.front(), "big-model"), std::string("big-model"));
}
#endif

UAM_TEST(GoalMutationsRequireTheOwningChatEvenForDuplicateLegacyIds)
{
	uam::AppState app;
	ChatSession first;
	first.id = "chat-first";
	first.goals.push_back(Goal{.id = "legacy-duplicate", .objective = "First"});
	ChatSession second;
	second.id = "chat-second";
	second.goals.push_back(Goal{.id = "legacy-duplicate", .objective = "Second"});
	app.chats = {first, second};

	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(
	    app, second.id, "legacy-duplicate", GoalStatus::Paused));
	UAM_ASSERT_EQ(app.chats[0].goals[0].status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats[1].goals[0].status, GoalStatus::Paused);
	UAM_ASSERT(!uam::GoalService::UpdateGoalStatus(
	    app, "chat-missing", "legacy-duplicate", GoalStatus::Complete));
	UAM_ASSERT(!uam::GoalService::RemoveGoal(app, first.id, "goal-from-another-chat"));
}

UAM_TEST(GoalServiceSmallModelPromptPlansThenExecutesOneDurableStep)
{
	Goal goal;
	goal.objective = "Implement and verify the parser fix.";

	const std::string planning_prompt = uam::GoalService::BuildContinuationPrompt(goal, 0, 0, true);
	UAM_ASSERT(planning_prompt.find("This is the planning turn") != std::string::npos);
	UAM_ASSERT(planning_prompt.find("do not edit files") != std::string::npos);
	UAM_ASSERT(planning_prompt.find("one ordered atomic, verifiable step for every independently verifiable requirement") != std::string::npos);
	UAM_ASSERT(planning_prompt.find("Do not merge or omit requirements to hit an arbitrary step count") != std::string::npos);

	goal.loop_count = 1;
	goal.completed_items = {"Located the shared parser"};
	goal.remaining_items = {"Add the parser guard", "Run the parser test"};
	goal.current_step = "Add the parser guard";
	goal.last_verification = "Parser test reproduces the failure";
	const std::string worker_prompt = uam::GoalService::BuildContinuationPrompt(
	    goal, 120, 1000, true, "Add one guard in parser.cpp and run the focused parser test.");
	UAM_ASSERT(worker_prompt.find("Execute exactly one atomic step") != std::string::npos);
	UAM_ASSERT(worker_prompt.find("Add one guard in parser.cpp") != std::string::npos);
	UAM_ASSERT(worker_prompt.find("Located the shared parser") != std::string::npos);
	UAM_ASSERT(worker_prompt.find("Parser test reproduces the failure") != std::string::npos);

	goal.loop_count = 0;
	const std::string review_prompt = uam::GoalService::BuildReviewPrompt(goal, goal.objective, "1. Inspect parser\n2. Add guard", 0, true, {}, uam::VcsType::Git);
	UAM_ASSERT(review_prompt.find("mandatory planning turn") != std::string::npos);
	UAM_ASSERT(review_prompt.find("ONLY output must be a single JSON object") != std::string::npos);
	UAM_ASSERT(review_prompt.find("never add, remove, rename, split, merge, duplicate, or reorder steps") != std::string::npos);
}

UAM_TEST(GoalProgressUsesOneStablePlanAndAcceptsExplicitEmptyRemainingWork)
{
	Goal goal;
	goal.completed_items = {"Step 1"};
	goal.remaining_items = {"Step 2", "Step 3"};
	goal.current_step = "Step 2";

	const auto rewritten = uam::GoalService::ParseReviewDecision(R"({
		"decision":"continue",
		"reason":"Rewrote the plan.",
		"nextPrompt":"Continue.",
		"progressUpdate":{
			"completed":["Renamed step"],
			"remaining":["Different total"],
			"currentStep":"Different total",
			"lastVerification":"Checked the diff"
		}
	})");
	UAM_ASSERT(rewritten.has_value());
	uam::acp_detail::ApplyGoalProgressUpdate(goal, *rewritten);
	UAM_ASSERT_EQ(goal.completed_items, (std::vector<std::string>{"Step 1"}));
	UAM_ASSERT_EQ(goal.remaining_items, (std::vector<std::string>{"Step 2", "Step 3"}));
	uam::GoalService::ReviewDecision reordered = *rewritten;
	reordered.completed_items = {"Step 1"};
	reordered.remaining_items = {"Step 3", "Step 2"};
	uam::acp_detail::ApplyGoalProgressUpdate(goal, reordered);
	UAM_ASSERT_EQ(goal.remaining_items, (std::vector<std::string>{"Step 2", "Step 3"}));

	const auto finished = uam::GoalService::ParseReviewDecision(R"({
		"decision":"continue",
		"reason":"All planned work is verified.",
		"nextPrompt":"Report the result.",
		"progressUpdate":{
			"completed":["Step 1","Step 2","Step 3"],
			"remaining":[],
			"currentStep":"",
			"lastVerification":"All focused tests pass"
		}
	})");
	UAM_ASSERT(finished.has_value());
	uam::acp_detail::ApplyGoalProgressUpdate(goal, *finished);
	UAM_ASSERT_EQ(goal.completed_items, (std::vector<std::string>{"Step 1", "Step 2", "Step 3"}));
	UAM_ASSERT(goal.remaining_items.empty());
	UAM_ASSERT(goal.current_step.empty());
}

UAM_TEST(GoalProgressKeepsAStepVerifiedAheadOfAnEarlierOne)
{
	using Steps = std::vector<std::string>;
	Goal goal;
	goal.remaining_items = {"Step 1", "Step 2", "Step 3", "Step 4"};
	goal.current_step = "Step 1";
	uam::GoalService::ReviewDecision review;
	review.decision = "continue";
	review.has_progress_update = true;
	const auto apply = [&](Steps completed, Steps remaining, const std::string& current)
	{
		review.completed_items = std::move(completed);
		review.remaining_items = std::move(remaining);
		review.current_step = current;
		uam::acp_detail::ApplyGoalProgressUpdate(goal, review);
	};
	apply({"Step 1", "Step 3"}, {"Step 2", "Step 4"}, "Step 2");
	UAM_ASSERT_EQ(goal.completed_items, (Steps{"Step 1", "Step 3"}));
	UAM_ASSERT_EQ(goal.remaining_items, (Steps{"Step 2", "Step 4"}));
	UAM_ASSERT_EQ(goal.current_step, std::string("Step 2"));
	// The earlier step may then join in plan order or at the end; either way it is recorded.
	apply({"Step 1", "Step 2", "Step 3"}, {"Step 4"}, "Step 4");
	UAM_ASSERT_EQ(goal.completed_items, (Steps{"Step 1", "Step 2", "Step 3"}));
	UAM_ASSERT_EQ(goal.remaining_items, (Steps{"Step 4"}));
	// A finished step cannot return to the work left, and no step may be dropped, renamed or repeated.
	for (const auto& [completed, remaining] : std::vector<std::pair<Steps, Steps>>{
	         {{"Step 1", "Step 2"}, {"Step 3", "Step 4"}}, {{"Step 1", "Step 2", "Step 3"}, {}},
	         {{"Step 1", "Step 2", "Step 3"}, {"Step four"}}, {{"Step 1", "Step 2", "Step 3", "Step 3"}, {"Step 4"}}})
	{
		apply(completed, remaining, "Step 4");
		UAM_ASSERT_EQ(goal.completed_items, (Steps{"Step 1", "Step 2", "Step 3"}));
		UAM_ASSERT_EQ(goal.remaining_items, (Steps{"Step 4"}));
	}
}

UAM_TEST(GoalServiceStatusBlockerAndTokenUpdatesMarkParentAndClearActive)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-goal-service";
	app.chats.push_back(chat);

	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Finish the durable goal mode work.", 10, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	app.chats_with_unseen_updates.clear();

	uam::GoalService::RecordTurnCompletion(app, chat.id, goal_id, 4);
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<int64_t>(4));
	UAM_ASSERT(app.chats_with_unseen_updates.contains(chat.id));
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal_id);

	uam::GoalService::RecordBlocker(app, chat.id, goal_id, "Need user credentials.", kDecisionSourceFallback);
	uam::GoalService::RecordBlocker(app, chat.id, goal_id, "Need user credentials.", kDecisionSourceFallback);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal_id);
	uam::GoalService::RecordTurnCompletion(app, chat.id, goal_id, 1);
	uam::GoalService::RecordBlocker(app, chat.id, goal_id, "Need user credentials.", kDecisionSourceFallback);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT(app.chats.front().active_goal_id.empty());

	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	uam::GoalService::RecordTurnCompletion(app, chat.id, goal_id, 10);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_blocker, std::string("Token budget exceeded."));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
}

UAM_TEST(GoalServicePersistsBlockerKind)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-goal-blocker-kind";
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Reconnect safely.", 0, &goal_id));

	uam::GoalService::RecordBlocker(app, chat.id, goal_id,
	                                "The remote turn no longer exists.",
	                                kDecisionSourceFallback, "remote_connection");
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_blocker_kind,
	              std::string("remote_connection"));
}

UAM_TEST(GoalServiceUpdateStatusAndClearActiveGoalWork)
{
	TempDir temp("uam-clear-active-goal");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-clear-active";
	app.chats.push_back(chat);

	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Clear active goal correctly.", 0, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	UAM_ASSERT(uam::GoalService::ClearActiveGoal(app, chat.id));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	UAM_ASSERT(app.chats_with_unseen_updates.contains(chat.id));
	UAM_ASSERT(!uam::GoalService::UpdateGoalStatus(
	    app, chat.id, goal_id, GoalStatus::Active));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	const std::optional<ChatSession> reloaded =
	    ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(reloaded.has_value());
	UAM_ASSERT(reloaded->active_goal_id.empty());
	UAM_ASSERT_EQ(reloaded->goals.front().status, GoalStatus::Paused);

	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	Goal& goal = app.chats.front().goals.front();
	goal.completed_items = {"Verified work"};
	goal.remaining_items = {"Stale work"};
	goal.current_step = "Stale work";
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Complete));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(goal.status, GoalStatus::Complete);
	UAM_ASSERT_EQ(goal.completed_items, (std::vector<std::string>{"Verified work"}));
	UAM_ASSERT(goal.remaining_items.empty());
	UAM_ASSERT(goal.current_step.empty());
}

UAM_TEST(GoalServiceAllowsCompletedGoalRemoval)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-completed-goal-history";
	app.chats.push_back(chat);

	std::string completed_goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Keep the completed goal.", 0, &completed_goal_id));
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, completed_goal_id, GoalStatus::Complete));
	UAM_ASSERT(uam::GoalService::RemoveGoal(app, chat.id, completed_goal_id));
	UAM_ASSERT(uam::GoalService::FindGoalById(app, chat.id, completed_goal_id) == nullptr);
}

UAM_TEST(GoalServiceSetActiveGoalReactivatesBlockedGoal)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kOpenCodeCli);
	chat.id = "chat-resume-goal";
	app.chats.push_back(chat);

	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Resume a blocked OpenCode goal.", 0, &goal_id));
	uam::GoalService::RecordBlocker(app, chat.id, goal_id, "Same blocker.", kDecisionSourceFallback);
	uam::GoalService::RecordBlocker(app, chat.id, goal_id, "Same blocker.", kDecisionSourceFallback);
	uam::GoalService::RecordBlocker(app, chat.id, goal_id, "Same blocker.", kDecisionSourceFallback);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT(app.chats.front().active_goal_id.empty());

	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal_id);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats.front().goals.front().blocked_turn_count, 0);
	UAM_ASSERT(app.chats.front().goals.front().last_blocker.empty());
}

UAM_TEST(GoalServiceSetActiveGoalNeverReactivatesCompletedGoal)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-complete-goal";
	app.chats.push_back(chat);

	std::string completed_goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Completed work.", 0, &completed_goal_id));
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, completed_goal_id, GoalStatus::Complete));
	app.chats.front().goals.front().last_verification = "Focused tests passed.";

	std::string active_goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Current work.", 0, &active_goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, active_goal_id));
	std::string error;
	UAM_ASSERT(!uam::GoalService::SetActiveGoal(app, chat.id, completed_goal_id, &error));
	UAM_ASSERT(error.find("cannot be reactivated") != std::string::npos);
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, active_goal_id);
	const Goal* completed_goal = uam::GoalService::FindGoalById(app, chat.id, completed_goal_id);
	UAM_ASSERT(completed_goal != nullptr);
	UAM_ASSERT_EQ(completed_goal->status, GoalStatus::Complete);
	UAM_ASSERT_EQ(completed_goal->last_verification, std::string("Focused tests passed."));
}

UAM_TEST(GoalServiceFindsLatestTerminalGoalAndBuildsReadOnlyState)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "chat-terminal-goal";
	Goal complete;
	complete.id = "goal-complete";
	complete.status = GoalStatus::Complete;
	chat.goals.push_back(complete);
	Goal blocked;
	blocked.id = "goal-blocked";
	blocked.objective = "Wait for approval.";
	blocked.status = GoalStatus::Blocked;
	blocked.last_blocker = "User approval required.";
	blocked.last_diagnostic = "goal_blocked_permission";
	blocked.last_verification = "Remote process is still running.";
	blocked.current_step = "Approve access.";
	blocked.completed_items = {"Connected over SSH"};
	blocked.remaining_items = {"Approve access"};
	chat.goals.push_back(blocked);
	app.chats.push_back(std::move(chat));

	const Goal* latest = uam::GoalService::FindActiveOrLatestTerminalGoal(app, "chat-terminal-goal");
	UAM_ASSERT(latest != nullptr);
	UAM_ASSERT_EQ(latest->id, std::string("goal-blocked"));
	const std::string prompt = uam::GoalService::BuildReadOnlyTerminalPrompt(*latest);
	UAM_ASSERT(prompt.find("read-only") != std::string::npos);
	UAM_ASSERT(prompt.find("Do not reactivate") != std::string::npos);
	UAM_ASSERT(prompt.find("goal_blocked_permission") != std::string::npos);
	UAM_ASSERT(prompt.find("Remote process is still running.") != std::string::npos);
}

UAM_TEST(GoalServicePauseClearsActiveGoalAndResumeReactivates)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-pause-goal";
	app.chats.push_back(chat);

	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Pause and resume goal mode.", 0, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Paused));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	UAM_ASSERT(uam::GoalService::FindActiveGoal(app, chat.id) == nullptr);

	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal_id);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
}

UAM_TEST(GoalServiceRestartPausesActiveGoalsWithoutDiscardingProgress)
{
	TempDir temp("uam-restart-pauses-goals");
	ChatSession chat;
	chat.id = "chat-restarted-goal";
	chat.active_goal_id = "goal-restarted";
	Goal goal;
	goal.id = chat.active_goal_id;
	goal.status = GoalStatus::Active;
	goal.objective = "Preserve this work.";
	goal.completed_items = {"kept"};
	goal.last_next_prompt = "Continue safely.";
	chat.goals.push_back(goal);
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
	uam::AppState app;
	app.data_root = temp.root;
	app.chats = ChatRepository::LoadLocalChatSummaries(temp.root);

	UAM_ASSERT_EQ(uam::GoalService::PauseActiveGoalsAfterRestart(app), static_cast<std::size_t>(1));
	UAM_ASSERT(ChatRepository::HydrateChatMessages(temp.root, app.chats.front()));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	UAM_ASSERT_EQ(app.chats.front().goals.front().completed_items.front(), std::string("kept"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_next_prompt, std::string("Continue safely."));
	const std::vector<ChatSession> reloaded = ChatRepository::LoadLocalChatSummaries(temp.root);
	UAM_ASSERT_EQ(reloaded.front().active_goal_id, std::string{});
	UAM_ASSERT_EQ(reloaded.front().goals.front().status, GoalStatus::Paused);
}

UAM_TEST(GoalServiceRestartDoesNotPublishAnUnpersistedPause)
{
	TempDir temp("uam-restart-pause-save-failure");
	const fs::path blocked_root = temp.root / "not-a-directory";
	UAM_ASSERT(uam::io::WriteTextFile(blocked_root, "blocked"));
	uam::AppState app;
	app.data_root = blocked_root;
	ChatSession chat;
	chat.id = "chat-unpersisted-pause";
	chat.active_goal_id = "goal-unpersisted-pause";
	Goal goal;
	goal.id = chat.active_goal_id;
	goal.status = GoalStatus::Active;
	chat.goals.push_back(goal);
	app.chats.push_back(chat);

	std::size_t failed = 0;
	UAM_ASSERT_EQ(uam::GoalService::PauseActiveGoalsAfterRestart(app, &failed), static_cast<std::size_t>(0));
	UAM_ASSERT_EQ(failed, static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal.id);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.status_line, std::string("Failed to persist paused goal after restart."));
}

UAM_TEST(GoalServiceRestartClearsStaleActiveGoalIds)
{
	TempDir temp("uam-restart-clears-stale-active-goal");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "chat-stale-active-goal";
	chat.active_goal_id = "goal-complete";
	Goal goal;
	goal.id = chat.active_goal_id;
	goal.status = GoalStatus::Complete;
	chat.goals.push_back(goal);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	app.chats.push_back(chat);

	UAM_ASSERT_EQ(uam::GoalService::PauseActiveGoalsAfterRestart(app), static_cast<std::size_t>(0));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT(saved->active_goal_id.empty());
}

UAM_TEST(GoalServiceRestartKeepsOwnerActiveWhileRemoteIterationReconnects)
{
	uam::AppState app;
	ChatSession owner;
	owner.id = "remote-goal-owner";
	owner.active_goal_id = "goal-remote";
	Goal goal;
	goal.id = owner.active_goal_id;
	goal.status = GoalStatus::Active;
	owner.goals.push_back(goal);
	ChatSession iteration;
	iteration.id = "remote-goal-iteration";
	iteration.execution_host_id = "ssh-test";
	iteration.remote_turn_reconnect_pending = true;
	iteration.goal_owner_chat_id = " " + owner.id + " ";
	iteration.goal_iteration_goal_id = " " + goal.id + " ";
	app.chats = {owner, iteration};

	UAM_ASSERT_EQ(uam::GoalService::PauseActiveGoalsAfterRestart(app), static_cast<std::size_t>(0));
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal.id);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
}

UAM_TEST(AcpGoalPromptWaitsForConfirmedRemoteFreshSessionStop)
{
	TempDir temp("uam-remote-goal-fresh-session-stop");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "remote-goal-fresh-session";
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.execution_host_id = "ssh-test";
	app.chats.push_back(chat);

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->running = true;
	session->session_ready = true;
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {
	    "cmd.exe", "/d", "/s", "/c", "set /p line= & exit /b 0"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; exit 0"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(
	    *session, temp.root, argv, &error));
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::acp_detail::QueueGoalInternalPrompt(
	    app, *raw_session, app.chats.front(), "Review the completed work.", true,
	    "reviewer-model", true));
	UAM_ASSERT(raw_session->remote_stop_pending);
	UAM_ASSERT_EQ(raw_session->queued_prompt, std::string("Review the completed work."));
	WaitUntilGoalReady([&]()
	{
		(void)uam::PollAllAcpSessions(app);
		return app.pending_acp_remote_stops.empty();
	});
	UAM_ASSERT(app.pending_acp_remote_stops.empty());
	UAM_ASSERT(raw_session->reconnect_pending);
	UAM_ASSERT_EQ(raw_session->queued_prompt, std::string("Review the completed work."));
}

UAM_TEST(AcpGoalPromptRecoversAnUnconfirmedRemoteFreshSessionStop)
{
	TempDir temp("uam-remote-goal-unconfirmed-fresh-session-stop");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "remote-goal-unconfirmed-fresh-session";
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.execution_host_id = "ssh-test";
	app.chats.push_back(chat);
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->running = true;
	session->session_ready = true;
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {
	    "cmd.exe", "/d", "/s", "/c", "set /p line= & exit /b 70"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; exit 70"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(
	    *session, temp.root, argv, &error));
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));
	UAM_ASSERT(uam::acp_detail::QueueGoalInternalPrompt(
	    app, *raw_session, app.chats.front(), "Review after cleanup.", true,
	    "reviewer-model", true));
	WaitUntilGoalReady([&]()
	{
		(void)uam::PollAllAcpSessions(app);
		return app.pending_acp_remote_stops.empty();
	});
	UAM_ASSERT(raw_session->remote_stop_unconfirmed);
	UAM_ASSERT(raw_session->recovering_remote_turn);
	UAM_ASSERT(raw_session->reconnect_pending);
	UAM_ASSERT_EQ(raw_session->queued_prompt, std::string("Review after cleanup."));
}

UAM_TEST(ClearingGoalReviewStateClearsItsRepairAttempt)
{
	uam::AcpSessionState session;
	session.goal_review_turn = true;
	session.goal_review_scheduled = true;
	session.goal_review_repair_attempts = 1;
	uam::acp_detail::ClearGoalReviewState(session);
	UAM_ASSERT_EQ(session.goal_review_repair_attempts, 0);
}

UAM_TEST(GoalRemovalPreservesCurrentRemoteTurn)
{
	TempDir temp("uam-remote-goal-removal-stop");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "remote-goal-removal";
	chat.provider_id = uam::provider_ids::kClaudeCli;
	chat.execution_host_id = "ssh-test";
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Delete safely.", 0, &goal_id,
	                                        "provider", "/goal"));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->provider_id = uam::provider_ids::kClaudeCli;
	// Before session initialization, cancellation must stop and confirm the remote process.
	session->session_id.clear();
	session->running = true;
	session->processing = true;
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {
	    "cmd.exe", "/d", "/s", "/c", "set /p line= & exit /b 0"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; exit 0"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(
	    *session, temp.root, argv, &error));
	app.acp_sessions.push_back(std::move(session));

	bool work_changed = false;
	UAM_ASSERT(uam::GoalService::RemoveGoal(app, chat.id, goal_id, &error, &work_changed));
	UAM_ASSERT(!work_changed);
	UAM_ASSERT(app.acp_sessions.front()->processing);
	UAM_ASSERT(!app.acp_sessions.front()->cancel_requested);
	UAM_ASSERT(app.pending_acp_remote_stops.empty());
	UAM_ASSERT(uam::GoalService::FindGoalById(app, chat.id, goal_id) == nullptr);
	(void)uam::StopAcpSession(app, chat.id);
	WaitUntilGoalReady([&]()
	{
		(void)uam::PollAllAcpSessions(app);
		return app.pending_acp_remote_stops.empty();
	});
	UAM_ASSERT(app.pending_acp_remote_stops.empty());
}

UAM_TEST(GoalRemovalPreservesPendingLegacyRemoteChildStops)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "remote-goal-pending-removal";
	chat.execution_host_id = "ssh-test";
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Delete safely.", 0, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	ChatSession child;
	child.id = "legacy-remote-goal-child";
	child.execution_host_id = "ssh-test";
	child.goal_owner_chat_id = chat.id;
	app.chats.push_back(child);
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = child.id;
	session->remote_stop_pending = true;
	app.acp_sessions.push_back(std::move(session));
	std::string error;
	UAM_ASSERT(uam::GoalService::RemoveGoal(app, chat.id, goal_id, &error));
	UAM_ASSERT(app.acp_sessions.front()->remote_stop_pending);
	UAM_ASSERT(uam::GoalService::FindGoalById(app, chat.id, goal_id) == nullptr);
	app.acp_sessions.front()->remote_stop_pending = false;
	app.acp_sessions.front()->remote_stop_unconfirmed = true;
	UAM_ASSERT(uam::AcpStopInProgress(app, child.id));
	UAM_ASSERT(uam::GoalService::FindGoalById(app, chat.id, goal_id) == nullptr);
}

UAM_TEST(RemoteAttachDoesNotReactivateAnUnrelatedHistoricalGoal)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "remote-normal-turn";
	Goal old_goal;
	old_goal.id = "old-goal";
	old_goal.status = GoalStatus::Blocked;
	old_goal.last_blocker = "Codex process exited during an active turn.";
	chat.goals.push_back(old_goal);
	app.chats.push_back(chat);
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->recovering_remote_turn = true;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(
	    app, *raw_session, app.chats.front(),
	    R"({"jsonrpc":"2.0","method":"uam/remoteAttached"})"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
}

UAM_TEST(RemoteRestartRestoresRootGoalReviewIdentity)
{
	TempDir temp("uam-remote-root-goal-review-restore");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "remote-root-review";
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.execution_host_id = "missing-remote-host";
	chat.remote_turn_reconnect_pending = true;
	chat.goal_iteration_goal_id = "goal-review";
	chat.goal_iteration_turn_kind = "review";
	chat.goal_iteration_repair_attempts = 1;
	chat.messages_loaded = true;
	chat.messages.push_back(Message{MessageRole::User, "Review privately."});
	chat.messages.push_back(Message{MessageRole::Assistant, "{\"decision\":\"complete\"}"});
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	app.chats.push_back(chat);

	(void)uam::RestoreRemoteAcpSessionsAfterRestart(app);
	uam::AcpSessionState* session = FindTestAcpSession(app, chat.id);
	UAM_ASSERT(session != nullptr);
	UAM_ASSERT_EQ(session->goal_turn_kind, std::string("review"));
	UAM_ASSERT(session->goal_review_turn);
	UAM_ASSERT(session->goal_internal_session);
	UAM_ASSERT(session->goal_review_scheduled);
	UAM_ASSERT_EQ(session->goal_review_goal_id, std::string("goal-review"));
	UAM_ASSERT_EQ(session->goal_review_repair_attempts, 1);
	// The recovered repair lost its first turn's start and cost, so the decision's latency and usage are unknown.
	UAM_ASSERT(session->goal_review_decision.repaired);
	UAM_ASSERT(!session->goal_review_decision.earlier_tokens.has_value());
	UAM_ASSERT_EQ(session->goal_review_decision.started_ms, static_cast<std::int64_t>(0));
}

UAM_TEST(GoalServiceCancellationMatchesPaddedLegacyIterationIds)
{
	uam::AppState app;
	ChatSession owner;
	owner.id = "padded-goal-owner";
	Goal goal;
	goal.id = "padded-goal";
	goal.status = GoalStatus::Paused;
	owner.goals.push_back(goal);
	ChatSession iteration;
	iteration.id = "padded-goal-iteration";
	iteration.goal_owner_chat_id = " " + owner.id + " ";
	iteration.goal_iteration_goal_id = " " + goal.id + " ";
	app.chats = {owner, iteration};
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = iteration.id;
	session->processing = true;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	std::string error;
	UAM_ASSERT(uam::GoalService::RemoveGoal(app, owner.id, goal.id, &error));
	UAM_ASSERT(raw_session->processing);
	UAM_ASSERT(!raw_session->cancel_requested);
	UAM_ASSERT(uam::GoalService::FindGoalById(app, owner.id, goal.id) == nullptr);
}

UAM_TEST(GoalServiceUserCancellationStopsAttributedAgentRunsOnly)
{
	TempDir temp("goal-cancels-agent-runs");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	root.id = "goal-run-root";
	app.chats.push_back(root);
	std::string goal_id;
	std::string other_goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, root.id, "Stop all attributed work.", 0, &goal_id));
	UAM_ASSERT(uam::GoalService::CreateGoal(app, root.id, "Leave unrelated work alone.", 0, &other_goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, root.id, goal_id));

	const auto run = [&](std::string transcript_id, std::string run_goal_id,
	                     std::string status, int depth, std::string parent_id = {})
	{
		AgentRun value;
		value.id = uam::AgentRunLedger::NewRunId();
		value.root_chat_id = root.id;
		value.parent_run_id = std::move(parent_id);
		value.transcript_chat_id = std::move(transcript_id);
		value.goal_id = std::move(run_goal_id);
		value.agent_id = "build";
		value.provider_id = uam::provider_ids::kCodexCli;
		value.definition_snapshot = "builtin:build";
		value.task = "Bounded test task.";
		value.effective_workspace_access = "write";
		value.status = std::move(status);
		value.depth = depth;
		value.created_at = uam::time::TimestampNow();
		value.updated_at = value.created_at;
		return value;
	};
	AgentRun parent = run("goal-parent-chat", goal_id, "running", 1);
	AgentRun child = run("goal-child-chat", goal_id, "queued", 2, parent.id);
	AgentRun unrelated = run("other-run-chat", other_goal_id, "queued", 1);
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, parent));
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, child));
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, unrelated));
	app.agent_runs = {parent, child, unrelated};
	app.queued_agent_run_ids = {child.id, unrelated.id};
	for (const std::string& transcript_id : {parent.transcript_chat_id, child.transcript_chat_id})
	{
		ChatSession transcript;
		transcript.id = transcript_id;
		app.chats.push_back(transcript);
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = transcript_id;
		app.acp_sessions.push_back(std::move(session));
	}
	auto root_session = std::make_unique<uam::AcpSessionState>();
	root_session->chat_id = root.id;
	root_session->processing = true;
	root_session->queued_user_prompts.push_back({.text = "Must be discarded."});
	uam::AcpSessionState* root_session_ptr = root_session.get();
	app.acp_sessions.push_back(std::move(root_session));
	app.pending_goal_iterations.push_back({root.id, goal_id, "Must not start.",
	                                        "worker_continuation", 0});

	std::string error;
	UAM_ASSERT(uam::GoalService::CancelGoalWork(app, root.id, goal_id, &error));
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, root.id, goal_id, GoalStatus::Paused));
	UAM_ASSERT_EQ(app.agent_runs[0].status, std::string("cancelled"));
	UAM_ASSERT_EQ(app.agent_runs[1].status, std::string("cancelled"));
	UAM_ASSERT_EQ(app.agent_runs[2].status, std::string("queued"));
	UAM_ASSERT(std::ranges::find(app.queued_agent_run_ids, child.id) == app.queued_agent_run_ids.end());
	UAM_ASSERT(std::ranges::find(app.queued_agent_run_ids, unrelated.id) != app.queued_agent_run_ids.end());
	UAM_ASSERT(!root_session_ptr->processing);
	UAM_ASSERT(root_session_ptr->queued_user_prompts.empty());
	UAM_ASSERT(root_session_ptr->goal_resume_suppressed);
	UAM_ASSERT(app.pending_goal_iterations.empty());
	UAM_ASSERT(std::ranges::none_of(app.chats, [&](const ChatSession& chat)
	{
		return chat.id == parent.transcript_chat_id || chat.id == child.transcript_chat_id;
	}));
	UAM_ASSERT(std::ranges::none_of(app.acp_sessions, [&](const auto& session)
	{
		return session != nullptr &&
		       (session->chat_id == parent.transcript_chat_id || session->chat_id == child.transcript_chat_id);
	}));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());

	root_session_ptr->running = true;
	root_session_ptr->session_ready = true;
	root_session_ptr->goal_resume_suppressed = false;
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, root.id, goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, root.id, other_goal_id, &error));
	UAM_ASSERT(root_session_ptr->running);
	UAM_ASSERT(!root_session_ptr->cancel_requested);
	UAM_ASSERT(!root_session_ptr->goal_resume_suppressed);
}

UAM_TEST(GoalRemovalWaitsForManagedCancellationPersistence)
{
	TempDir temp("goal-removal-waits-for-managed-cancel");
	uam::AppState app;
	const fs::path data_root = temp.root;
	app.data_root = data_root;
	ChatSession root;
	root.id = "goal-root";
	ChatSession transcript;
	transcript.id = "goal-managed-transcript";
	app.chats = {root, transcript};
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, root.id, "Cancel safely.", 0, &goal_id));

	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root.id;
	run.transcript_chat_id = transcript.id;
	run.goal_id = goal_id;
	run.agent_id = "build";
	run.provider_id = uam::provider_ids::kCodexCli;
	run.definition_snapshot = "Cancel safely.";
	run.task = "Cancel the managed goal run.";
	run.effective_workspace_access = "write";
	run.status = "running";
	run.depth = 1;
	run.created_at = uam::time::TimestampNow();
	run.updated_at = run.created_at;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
	app.agent_runs.push_back(run);
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = transcript.id;
	session->managed_agent_run_id = run.id;
	app.acp_sessions.push_back(std::move(session));

	const fs::path blocked_root = temp.root / "not-a-directory";
	UAM_ASSERT(uam::io::WriteTextFile(blocked_root, "blocked"));
	app.data_root = blocked_root;
	std::string error;
	UAM_ASSERT(!uam::GoalService::RemoveGoal(app, root.id, goal_id, &error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(uam::GoalService::FindGoalById(app, root.id, goal_id) != nullptr);
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("running"));

	app.data_root = data_root;
	uam::FlushPendingChatSaves(app, true);
	UAM_ASSERT(!app.pending_chat_save_at_by_chat_id.contains(transcript.id));
	UAM_ASSERT(uam::GoalService::RemoveGoal(app, root.id, goal_id, &error));
	UAM_ASSERT(uam::GoalService::FindGoalById(app, root.id, goal_id) == nullptr);
	UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("cancelled"));
}

UAM_TEST(AcpResumeGoalPersistsActiveStateBeforeQueueingWork)
{
	TempDir temp("uam-resume-goal-fresh-chat");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli, false);
	chat.workspace_directory = temp.root.string();
	chat.id = "chat-resume-work";
	chat.small_model_mode = true;
	std::string goal_id;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Finish the paused work.", 0, &goal_id));
	Goal& goal = app.chats.front().goals.front();
	goal.status = GoalStatus::Paused;
	goal.last_next_prompt = "Run the focused regression tests.";
	goal.unreviewed_resume_count = 3;
	goal.worker_model_id.clear();
	goal.reviewer_model_id.clear();
	app.settings.provider_chat_defaults[chat.provider_id].model_id = "fast-worker";
	app.settings.provider_chat_defaults[chat.provider_id].reviewer_model_id = "smart-reviewer";

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->session_ready = true;
	session->goal_resume_suppressed = true;
	session->turn_serial = 4;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	std::string error;
	UAM_ASSERT(uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal_id);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(raw_session->queued_prompt, std::string("Run the focused regression tests."));
	UAM_ASSERT_EQ(raw_session->turn_serial, 5);
	UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("worker_continuation"));
	UAM_ASSERT_EQ(raw_session->goal_turn_model_id, std::string("fast-worker"));
	UAM_ASSERT(!raw_session->goal_internal_session);
	UAM_ASSERT_EQ(app.chats.front().goals.front().worker_model_id, std::string("fast-worker"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().reviewer_model_id, std::string("smart-reviewer"));
	UAM_ASSERT(!raw_session->goal_resume_suppressed);
	// Only an applied review or Restart clears the unreviewed-resume count; an ordinary Resume keeps it.
	UAM_ASSERT_EQ(app.chats.front().goals.front().unreviewed_resume_count, 3);
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(app.chats.front().messages.empty());
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(persisted.has_value());
	UAM_ASSERT_EQ(persisted->active_goal_id, goal_id);
	(void)uam::StopAcpSession(app, chat.id);
}

UAM_TEST(AcpResumeGoalDoesNotQueueWorkWhenActivationCannotBePersisted)
{
	TempDir temp("uam-resume-goal-save-failure");
	uam::AppState app;
	app.data_root = temp.root / "not-a-directory";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked"));
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli, false);
	chat.workspace_directory = temp.root.string();
	chat.id = "chat-resume-save-failure";
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Remain paused.", 0, &goal_id));
	app.chats.front().goals.front().status = GoalStatus::Paused;
	app.chats.front().goals.front().last_next_prompt = "Do not queue this.";
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->session_ready = true;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	std::string error;
	UAM_ASSERT(!uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error));
	UAM_ASSERT(error.find("persist") != std::string::npos);
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	UAM_ASSERT(raw_session->queued_prompt.empty());
	UAM_ASSERT(!raw_session->processing);
}

UAM_TEST(AcpResumeGoalRestoresBlockedEvidenceWhenQueueingFails)
{
	TempDir temp("uam-resume-blocked-goal-queue-failure");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-resume-blocked-queue-failure";
	chat.workspace_directory = (temp.root / "not-a-directory").string();
	UAM_ASSERT(uam::io::WriteTextFile(chat.workspace_directory, "blocked"));
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Keep blocker evidence.", 0, &goal_id));
	Goal& goal = app.chats.front().goals.front();
	goal.status = GoalStatus::Blocked;
	goal.blocked_turn_count = 2;
	goal.last_blocker = "Waiting for user approval.";
	goal.last_blocker_kind = "user_permission_approval";
	goal.last_next_prompt = "Continue after approval.";
	Goal stale_sibling;
	stale_sibling.id = "stale-active-sibling";
	stale_sibling.objective = "Preserve stale sibling state.";
	stale_sibling.status = GoalStatus::Active;
	app.chats.front().goals.push_back(stale_sibling);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));

	std::string error;
	UAM_ASSERT(!uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(app.chats.front().goals.front().blocked_turn_count, 2);
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_blocker,
	              std::string("Waiting for user approval."));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_blocker_kind,
	              std::string("user_permission_approval"));
	UAM_ASSERT_EQ(app.chats.front().goals.back().status, GoalStatus::Active);
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(persisted.has_value());
	UAM_ASSERT_EQ(persisted->goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(persisted->goals.front().last_blocker,
	              std::string("Waiting for user approval."));
	UAM_ASSERT_EQ(persisted->goals.back().status, GoalStatus::Active);
}

UAM_TEST(AcpResumeGoalDoesNotCancelAnotherActiveGoal)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-stale-resume";
	app.chats.push_back(chat);
	std::string paused_goal_id;
	std::string active_goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Paused goal.", 0, &paused_goal_id));
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, paused_goal_id, GoalStatus::Paused));
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Current goal.", 0, &active_goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, active_goal_id));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->processing = true;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	std::string error;
	UAM_ASSERT(!uam::acp_detail::ResumeGoal(app, chat.id, paused_goal_id, &error));
	UAM_ASSERT_EQ(error, std::string("Another goal is already active in this chat."));
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, active_goal_id);
	UAM_ASSERT(raw_session->processing);
	UAM_ASSERT(!raw_session->cancel_requested);
}

UAM_TEST(AcpResumeGoalAdoptsTheCurrentlySelectedWorkerAndReviewerModels)
{
	TempDir temp("uam-resume-goal-selected-models");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli, false);
	chat.workspace_directory = temp.root.string();
	chat.id = "chat-resume-selected-models";
	chat.small_model_mode = true;
	chat.model_id = "qwen3.6-35b-a3b";
	chat.reviewer_model_id = "qwen3.8-27b";
	std::string goal_id;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Resume with current selectors.", 0, &goal_id));
	Goal& goal = app.chats.front().goals.front();
	goal.status = GoalStatus::Paused;
	goal.worker_model_id = "ornith-1.5-35b-a3b";
	goal.reviewer_model_id = "old-reviewer";

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->session_ready = true;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	std::string error;
	UAM_ASSERT(uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error));
	UAM_ASSERT_EQ(goal.worker_model_id, std::string("qwen3.6-35b-a3b"));
	UAM_ASSERT_EQ(goal.reviewer_model_id, std::string("qwen3.8-27b"));
	UAM_ASSERT_EQ(raw_session->goal_turn_model_id, std::string("qwen3.6-35b-a3b"));
	(void)uam::StopAcpSession(app, chat.id);
}

UAM_TEST(AcpAutomaticResumeDoesNotInventNativeGoalAuthorization)
{
	TempDir temp("uam-provider-goal-busy");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-resume-provider";
	std::string goal_id;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Ship the provider task.", 0, &goal_id, "provider", "/goal"));
	Goal& goal = app.chats.front().goals.front();
	goal.status = GoalStatus::Paused;

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->session_ready = true;
	session->running = true;
	session->provider_id = "codex-cli";
	session->session_id = "thread-1";
	session->processing = true;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	std::string error;
	UAM_ASSERT(!uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error));
	UAM_ASSERT_EQ(error, std::string("Resume this native goal explicitly to authorize provider execution."));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(goal.status, GoalStatus::Paused);
	UAM_ASSERT(app.chats.front().goal_pending_continuation_id.empty());
	UAM_ASSERT(raw_session->queued_prompt.empty());
	UAM_ASSERT(raw_session->codex_goal_pending_requests.empty());
	UAM_ASSERT(raw_session->pending_request_methods.empty());
	UAM_ASSERT(raw_session->processing);
}

UAM_TEST(AcpGoalWorkersResumeOwnerConversationWhileReviewsStayPrivate)
{
	TempDir temp("uam-goal-private-contexts");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession root = ChatDomainService().CreateNewChat("", "gemini-cli", false);
	root.workspace_directory = temp.root.string();
	root.id = "goal-root";
	root.native_session_id = "root-native-session";
	app.chats.push_back(root);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, root.id, "Finish the bounded work.", 0, &goal_id));
	app.chats.front().goals.front().status = GoalStatus::Paused;
	app.chats.front().goals.front().last_next_prompt = "Implement one bounded step.";

	std::string error;
	const bool resumed = uam::acp_detail::ResumeGoal(app, root.id, goal_id, &error);
	UAM_ASSERT_EQ(error, std::string{});
	UAM_ASSERT(resumed);
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().native_session_id, std::string("root-native-session"));
	uam::AcpSessionState* session = FindTestAcpSession(app, root.id);
	UAM_ASSERT(session != nullptr);
	UAM_ASSERT(!session->goal_internal_session);
	UAM_ASSERT_EQ(session->session_id, std::string("root-native-session"));
	UAM_ASSERT_EQ(session->goal_turn_kind, std::string("worker_continuation"));
	session->session_ready = true;
	session->processing = true;
	session->queued_prompt.clear();
	session->prompt_request_id = 10;
	session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
	session->turn_user_message_index = -1;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, app.chats.front(),
	                                     R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Implemented the bounded step."}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, app.chats.front(),
	                                     R"({"jsonrpc":"2.0","id":10,"result":{}})"));
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().messages.front().role, MessageRole::Assistant);
	UAM_ASSERT(session->goal_review_turn);
	UAM_ASSERT(session->goal_internal_session);
	UAM_ASSERT(session->queued_prompt.find("Read-only goal review:") != std::string::npos);

	session->session_ready = true;
	session->processing = true;
	session->queued_prompt.clear();
	session->prompt_request_id = 11;
	session->pending_request_methods[11] = uam::acp_methods::kSessionPrompt;
	session->turn_user_message_index = -1;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, app.chats.front(),
	                                     R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"{\"decision\":\"continue\",\"reason\":\"One step remains.\",\"nextPrompt\":\"Implement the final bounded step.\",\"progressUpdate\":{\"remaining\":[\"Implement the final bounded step.\"],\"currentStep\":\"Implement the final bounded step.\"}}"}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, app.chats.front(),
	                                     R"({"jsonrpc":"2.0","id":11,"result":{}})"));

	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().native_session_id, std::string("root-native-session"));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(app.chats.front().messages.back().role, MessageRole::Assistant);
	UAM_ASSERT_EQ(app.chats.front().goals.front().loop_count, 1);
	UAM_ASSERT(!session->goal_internal_session);
	// The worker resumes the chat's own conversation instead of starting cold (#1235).
	UAM_ASSERT_EQ(session->session_id, std::string("root-native-session"));
	UAM_ASSERT_EQ(session->goal_turn_kind, std::string("worker_continuation"));
	UAM_ASSERT_EQ(session->queued_prompt, std::string("Implement the final bounded step."));
	(void)uam::StopAcpSession(app, root.id);
}

// A message sent after a stopped review, or queued while one runs, belongs to the chat's own conversation (#1334).
UAM_TEST(AcpMessageAfterAGoalReviewReturnsToTheChatsOwnConversation)
{
	for (const std::string provider : {"gemini-cli", "opencode-cli", "codex-cli", "copilot-cli", "claude-cli"})
	for (const bool stopped : {true, false})
	{
		if (!ProviderRuntimeRegistry::IsEnabledRuntimeId(provider)) continue;
		TempDir temp("uam-goal-review-message");
		ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
		for (const std::string name : {"copilot", "claude"})
		{
#if defined(_WIN32)
			fs::copy_file(temp.root / "gemini.cmd", temp.root / (name + ".cmd"));
#else
			fs::copy_file(temp.root / "gemini", temp.root / name);
#endif
		}
		uam::AppState app;
		app.data_root = temp.root;
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		const bool codex = provider == "codex-cli";
		const bool acp = provider == "gemini-cli" || provider == "opencode-cli";
		const std::string own = acp ? "ses_own-conversation" : "11111111-1111-4111-8111-111111111111";
		const std::string reviewer = acp ? "ses_private-review" : "22222222-2222-4222-8222-222222222222";
		ChatSession root = ChatDomainService().CreateNewChat("", provider, false);
		root.workspace_directory = temp.root.string();
		root.id = "goal-root";
		root.native_session_id = own;
		app.chats.push_back(root);
		std::string goal_id;
		UAM_ASSERT(uam::GoalService::CreateGoal(app, root.id, "Finish the bounded work.", 0, &goal_id));
		app.chats.front().goals.front().status = GoalStatus::Paused;
		app.chats.front().goals.front().last_next_prompt = "Implement one bounded step.";
		std::string error;
		UAM_ASSERT(uam::acp_detail::ResumeGoal(app, root.id, goal_id, &error));
		uam::AcpSessionState* session = FindTestAcpSession(app, root.id);
		UAM_ASSERT(session != nullptr);
		const auto wait_until_running = [&]
		{
			// A real review outlasts the exit of the worker process it replaced; Codex waits for that exit before it reopens the thread.
			const auto settled = [&]
			{
				return session->running && std::ranges::all_of(app.acp_process_stop_tasks, [](const auto& task) { return task.finished == nullptr || task.finished->load(); });
			};
			for (int i = 0; i < 1000 && !settled(); ++i)
			{
				(void)uam::FlushPendingChatSaves(app);
				(void)uam::PollAllAcpSessions(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			UAM_ASSERT(settled());
		};
		const auto begin_turn = [&](int request_id)
		{
			wait_until_running();
			session->pending_request_methods.clear(); // The silent provider never answers its startup requests.
			session->initialize_request_id = session->session_setup_request_id = 0;
			session->initialized = true;
			session->session_ready = true;
			session->processing = true;
			session->queued_prompt.clear();
			session->prompt_request_id = request_id;
			session->pending_request_methods[request_id] = acp ? uam::acp_methods::kSessionPrompt : uam::acp_methods::kTurnStart;
			session->codex_turn_id = codex ? "turn-" + std::to_string(request_id) : "";
		};
		const auto receive = [&](const nlohmann::json& line)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, app.chats.front(), line.dump()));
		};
		const auto complete_turn = [&]
		{
			uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(app, *session, app.chats.front(), uam::acp_detail::kAcpLifecycleReady, nullptr);
		};
		const auto answer = [&](const std::string& text)
		{
			app.chats.front().messages.push_back({MessageRole::Assistant, text});
			session->turn_assistant_message_index = static_cast<int>(app.chats.front().messages.size()) - 1;
		};

		begin_turn(100);
		answer("Implemented the bounded step.");
		complete_turn();
		UAM_ASSERT(session->goal_review_turn && session->goal_internal_session);
		begin_turn(101);
		session->session_id = session->codex_thread_id = reviewer;

		if (stopped)
		{
			UAM_ASSERT(uam::CancelAcpTurn(app, root.id, &error));
			// The provider confirms the stop and its process stays open.
			if (codex) receive({{"jsonrpc", "2.0"}, {"method", "turn/completed"}, {"params", {{"threadId", reviewer}, {"turn", {{"id", "turn-101"}, {"status", "interrupted"}}}}}});
			else if (provider == "claude-cli") receive({{"type", "result"}, {"subtype", "error_during_execution"}, {"is_error", true}, {"session_id", reviewer}});
			else receive({{"jsonrpc", "2.0"}, {"id", acp ? 101 : session->cancel_request_id}, {"result", nlohmann::json::object()}});
			UAM_ASSERT(session->running && !session->processing && !uam::AcpSessionHasPendingCancel(*session));
		}
		const bool sent = uam::SendAcpPrompt(app, root.id, "What did we agree on earlier?", &error);
		UAM_ASSERT_EQ(error, std::string{});
		UAM_ASSERT(sent);
		if (!stopped)
		{
			UAM_ASSERT_EQ(session->queued_user_prompts.size(), std::size_t{1});
			answer(R"({"decision":"continue","reason":"One step remains.","nextPrompt":"Implement the final step.","progressUpdate":{"remaining":["Implement the final step."]}})");
			complete_turn();
			UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
		}

		UAM_ASSERT_EQ(app.chats.front().native_session_id, own);
		UAM_ASSERT(!session->goal_internal_session);
		UAM_ASSERT(session->queued_user_prompts.empty());
		UAM_ASSERT(session->queued_prompt.find("What did we agree on earlier?") != std::string::npos);
		wait_until_running();
		UAM_ASSERT_EQ(session->session_id, own);
		(void)uam::StopAcpSession(app, root.id);
	}
}

UAM_TEST(AcpGoalWorkerTurnChargesProviderReportedUsageAndLabelsTheEstimateFallback)
{
	// Worker turns were charged only as visible text / 4 while reviews used provider usage, so budgets stopped ~3x late.
	for (const bool reported : {true, false})
	{
		TempDir temp("uam-goal-worker-usage");
		ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession owner;
		owner.id = "goal-owner";
		owner.provider_id = "gemini-cli";
		Goal goal;
		goal.id = "goal-worker-usage";
		goal.objective = "Count the worker's real usage.";
		goal.status = GoalStatus::Active;
		owner.active_goal_id = goal.id;
		owner.goals.push_back(goal);
		app.chats.push_back(std::move(owner));
		ChatSession iteration;
		iteration.id = "worker-iteration";
		iteration.provider_id = "gemini-cli";
		iteration.goal_owner_chat_id = "goal-owner";
		iteration.goal_iteration_goal_id = goal.id;
		iteration.goal_iteration_turn_kind = "worker_continuation";
		iteration.messages.push_back({MessageRole::User, "Implement one step."});
		iteration.messages.push_back({MessageRole::Assistant, "Implemented one step."});
		app.chats.push_back(std::move(iteration));
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = "worker-iteration";
		session->provider_id = "gemini-cli";
		session->session_id = "native-worker";
		session->turn_serial = 3;
		session->turn_user_message_index = 0;
		session->turn_assistant_message_index = 1;
		uam::AcpSessionState* raw_session = session.get();
		app.acp_sessions.push_back(std::move(session));
		raw_session->processing = true;
		uam::acp_detail::BeginGoalReviewUsage(*raw_session, false);
		if (reported) uam::acp_detail::RecordGoalReviewTurnUsage(*raw_session, 46000);
		raw_session->processing = false;
		uam::acp_detail::ScheduleGoalReviewAfterSuccessfulTurn(app, *raw_session, app.chats.back(), nullptr);
		const std::int64_t estimate = std::string("Implement one step.").size() / 4 + std::string("Implemented one step.").size() / 4;
		UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, reported ? std::int64_t{46000} : estimate);
		UAM_ASSERT_EQ(std::ranges::any_of(raw_session->diagnostics, [](const auto& diagnostic) { return diagnostic.reason == "goal_worker_usage_estimated"; }), !reported);
		// The next worker turn, queued by the review, opens its own receipt so its provider usage is charged too.
		raw_session->processing = false;
		raw_session->queued_prompt.clear();
		app.chats.back().messages.push_back({MessageRole::Assistant,
		    R"({"decision":"continue","reason":"One step remains.","nextPrompt":"Implement the final step.","progressUpdate":{"remaining":["Implement the final step."],"currentStep":"Implement the final step."}})"});
		raw_session->turn_assistant_message_index = 2;
		UAM_ASSERT(uam::acp_detail::HandleGoalReviewCompletion(app, *raw_session, app.chats.back(), nullptr));
		UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("worker_continuation"));
		UAM_ASSERT_EQ(raw_session->goal_review_usage.turn_serial, raw_session->turn_serial);
		UAM_ASSERT(!raw_session->goal_review_usage.consumed);
		(void)uam::StopAcpSession(app, "worker-iteration");
	}
}

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && !defined(_WIN32)
namespace
{
	/// A UAM-managed goal whose worker turn is about to finish in a live local Claude process.
	struct GoalBackgroundWorkFixture
	{
		TempDir temp{"uam-goal-background-work"};
		ScopedEnvVar path;
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;

		static std::string InstallClaudeShim(const TempDir& temp)
		{
			const fs::path shim = temp.root / "claude";
			UAM_ASSERT(uam::io::WriteTextFile(shim, "#!/bin/sh\ncat >/dev/null\n"));
			fs::permissions(shim, fs::perms::owner_all);
			return InstallSilentGoalProviderShims(temp);
		}

		explicit GoalBackgroundWorkFixture(bool continuation = false) : path("PATH", InstallClaudeShim(temp))
		{
			app.data_root = temp.root;
			app.provider_profiles = {ProviderProfileStore::DefaultClaudeProfile()};
			ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kClaudeCli, false);
			chat.id = "chat-goal-background";
			chat.workspace_directory = temp.root.string();
			app.settings.git_auto_worktree = false;
			Goal goal;
			goal.id = "goal-background";
			goal.objective = "Build and test the parser.";
			goal.status = GoalStatus::Active;
			chat.active_goal_id = goal.id;
			chat.goals.push_back(goal);
			chat.messages.push_back({MessageRole::User, "Build the parser."});
			chat.messages.push_back({MessageRole::Assistant, "The build runs in the background."});
			app.chats.push_back(std::move(chat));
			auto owned = std::make_unique<uam::AcpSessionState>();
			owned->chat_id = "chat-goal-background";
			owned->provider_id = uam::provider_ids::kClaudeCli;
			owned->session_id = "native-worker";
			std::string error;
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(*owned, temp.root, {"/bin/sh", "-c", "cat >/dev/null"}, &error));
			owned->running = owned->initialized = owned->session_ready = owned->processing = true;
			owned->turn_serial = 1;
			owned->turn_user_message_index = continuation ? -1 : 0;
			owned->turn_assistant_message_index = 1;
			if (continuation)
			{
				owned->goal_turn_kind = "worker_continuation";
				owned->goal_review_user_prompt = "Build the parser.";
			}
			session = owned.get();
			app.acp_sessions.push_back(std::move(owned));
		}

		~GoalBackgroundWorkFixture() { uam::FastStopAcpSessionsForExit(app); }

		ChatSession& Chat() { return app.chats.front(); }
		Goal& ActiveGoal() { return Chat().goals.front(); }
		void CompleteTurn() { uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(app, *session, Chat(), "ready", nullptr); }
		bool RunWaiting(double now) { return uam::acp_detail::RunWaitingGoalReviewIfReady(app, *session, Chat(), nullptr, now); }
		bool ProviderUntouched() const { return session->running && !session->local_stop_pending && app.acp_process_stop_tasks.empty() && !session->goal_review_turn; }
	};
}

UAM_TEST(GoalReviewWaitsForTheBackgroundWorkOfItsTurn)
{
	for (const bool continuation : {false, true})
	{
		GoalBackgroundWorkFixture fixture(continuation);
		uam::acp_detail::BeginGoalReviewUsage(*fixture.session, false);
		fixture.session->goal_review_usage.cumulative_baseline = 0;
		uam::acp_detail::RecordGoalReviewCumulativeUsage(*fixture.session, 100);
		fixture.session->claude_live_background_task_ids.insert("task-1");
		fixture.CompleteTurn();
		// The provider and its task keep running and the goal stays active; nothing resumes or reviews it meanwhile.
		UAM_ASSERT(fixture.ProviderUntouched());
		UAM_ASSERT_EQ(fixture.ActiveGoal().status, GoalStatus::Active);
		UAM_ASSERT(!fixture.RunWaiting(1000.0));
		// The finished turn is already counted, in case something else replaces its review.
		UAM_ASSERT_EQ(fixture.ActiveGoal().tokens_used, std::int64_t{100});
		UAM_ASSERT(!uam::ResumeStalledGoalLoopForTests(fixture.app, *fixture.session, fixture.Chat(), 1000.0));
		UAM_ASSERT(fixture.ProviderUntouched());

		// The task ends and Claude starts a turn of its own about it: still not the moment to stop the provider.
		fixture.session->claude_live_background_task_ids.clear();
		fixture.session->claude_self_started_turn = true;
		UAM_ASSERT(!fixture.RunWaiting(1000.0));
		uam::acp_detail::RecordGoalReviewCumulativeUsage(*fixture.session, 140);
		fixture.Chat().messages.push_back({MessageRole::Assistant, "The background build passed."});
		fixture.session->turn_assistant_message_index = 2;
		fixture.session->claude_self_started_turn = false;
		fixture.CompleteTurn();
		// Another task may have ended meanwhile, with a reply of its own still to come.
		UAM_ASSERT(fixture.ProviderUntouched() && !fixture.RunWaiting(uam::GetAppTimeSeconds()));
		UAM_ASSERT(fixture.RunWaiting(uam::GetAppTimeSeconds() + 10.0));
		UAM_ASSERT(fixture.session->goal_review_turn && !fixture.session->goal_review_wait);
		UAM_ASSERT_EQ(fixture.session->goal_review_user_prompt, std::string("Build the parser."));
		UAM_ASSERT_EQ(fixture.session->goal_review_assistant_text, std::string("The background build passed."));
		UAM_ASSERT_EQ(fixture.ActiveGoal().status, GoalStatus::Active);
		UAM_ASSERT_EQ(fixture.ActiveGoal().tokens_used, std::int64_t{140}); // Both parts of the turn, once.
	}
}

UAM_TEST(GoalReviewStartsAfterBackgroundWorkEndsWithoutAnotherReply)
{
	for (const bool provider_exits : {false, true})
	{
		GoalBackgroundWorkFixture fixture;
		fixture.session->claude_live_background_task_ids.insert("task-1");
		fixture.CompleteTurn();
		UAM_ASSERT(fixture.ProviderUntouched());
		if (provider_exits)
		{
			PlatformServicesFactory::Instance().process_service.StopStdioProcess(*fixture.session, true);
			PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(*fixture.session);
			fixture.session->running = false;
			uam::acp_detail::ResetAcpRuntimeState(fixture.app, *fixture.session, fixture.Chat());
			fixture.session->claude_live_background_task_ids.clear();
			UAM_ASSERT(fixture.RunWaiting(100.0));
		}
		else
		{
			UAM_ASSERT(!fixture.RunWaiting(99.0));
			fixture.session->claude_live_background_task_ids.clear();
			UAM_ASSERT(!fixture.RunWaiting(100.0)); // Claude gets a moment to start its own reply about the finished task.
			fixture.session->goal_resume_suppressed = true;
			UAM_ASSERT(!fixture.RunWaiting(102.0)); // Not after the user stopped the chat.
			fixture.session->goal_resume_suppressed = false;
			UAM_ASSERT(fixture.RunWaiting(102.0));
		}
		UAM_ASSERT(fixture.session->goal_review_turn);
		UAM_ASSERT_EQ(fixture.session->goal_review_assistant_text, std::string("The build runs in the background."));
		UAM_ASSERT_EQ(fixture.ActiveGoal().status, GoalStatus::Active);
		UAM_ASSERT(!fixture.RunWaiting(200.0));
	}
}

UAM_TEST(ResumingAGoalWaitsForLiveBackgroundWork)
{
	GoalBackgroundWorkFixture fixture;
	fixture.session->processing = false;
	fixture.session->claude_live_background_task_ids.insert("task-1");
	fixture.ActiveGoal().status = GoalStatus::Paused;
	fixture.Chat().active_goal_id.clear();
	std::string error;
	UAM_ASSERT(uam::acp_detail::ResumeGoal(fixture.app, fixture.Chat().id, "goal-background", &error, false, true));
	UAM_ASSERT(fixture.ProviderUntouched());
	UAM_ASSERT_EQ(fixture.Chat().goal_pending_continuation_id, std::string("goal-background"));
	(void)uam::acp_detail::PollPendingGoalIterations(fixture.app);
	UAM_ASSERT(fixture.ProviderUntouched() && !fixture.session->processing);
	UAM_ASSERT(!fixture.RunWaiting(uam::GetAppTimeSeconds()));
	fixture.session->claude_live_background_task_ids.clear();
	(void)uam::acp_detail::PollPendingGoalIterations(fixture.app);
	UAM_ASSERT(fixture.ProviderUntouched() && !fixture.session->processing); // Claude may still answer about the finished task.
	fixture.session->goal_background_work_seen_at = uam::GetAppTimeSeconds() - 10.0;
	(void)uam::acp_detail::PollPendingGoalIterations(fixture.app);
	UAM_ASSERT_EQ(fixture.session->goal_turn_kind, std::string("worker_continuation"));
	UAM_ASSERT_EQ(fixture.ActiveGoal().status, GoalStatus::Active);
	UAM_ASSERT(fixture.Chat().goal_pending_continuation_id.empty());
}

UAM_TEST(GoalContinuesAfterAReviewerLeavesBackgroundWorkRunning)
{
	for (const std::string reply : {
	    R"({"decision":"continue","reason":"One step remains.","nextPrompt":"Run the parser tests.","progressUpdate":{"completed":[],"remaining":["Run the parser tests."],"currentStep":"Run the parser tests."}})",
	    R"({"decision":"blocked","blockerKind":"transient","reason":"The network was down.","nextPrompt":"","progressUpdate":{"completed":[],"remaining":["Run the parser tests."],"currentStep":"Run the parser tests."}})"})
	{
		GoalBackgroundWorkFixture fixture;
		fixture.Chat().messages.push_back({MessageRole::Assistant, reply});
		fixture.session->turn_user_message_index = -1;
		fixture.session->turn_assistant_message_index = 2;
		fixture.session->goal_turn_kind = "review";
		fixture.session->goal_review_turn = fixture.session->goal_review_scheduled = fixture.session->goal_internal_session = true;
		fixture.session->goal_review_goal_id = "goal-background";
		fixture.session->claude_live_background_task_ids.insert("reviewer-task");
		fixture.CompleteTurn();
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (fixture.session->goal_turn_kind != "worker_continuation" && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::PollAllAcpSessions(fixture.app);
			(void)uam::acp_detail::PollPendingGoalIterations(fixture.app);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		UAM_ASSERT_EQ(fixture.session->goal_turn_kind, std::string("worker_continuation"));
		UAM_ASSERT(fixture.session->queued_prompt.find(reply.find("blocked") == std::string::npos ? "Run the parser tests." : "Build and test the parser.") != std::string::npos);
		UAM_ASSERT_EQ(fixture.ActiveGoal().status, GoalStatus::Active);
	}
}

UAM_TEST(CopilotAgentsOfAnEndedProcessDoNotHoldAGoal)
{
	for (const bool stopped : {false, true})
	{
		GoalBackgroundWorkFixture fixture;
		fixture.session->provider_id = fixture.Chat().provider_id = uam::provider_ids::kCopilotCli;
		fixture.session->copilot_native_state = {{"liveAgents", {{"agent-1", true}}}};
		UAM_ASSERT(uam::acp_detail::GoalBackgroundWorkIsLive(*fixture.session));
		if (stopped)
		{
			(void)uam::StopAcpSession(fixture.app, fixture.Chat().id);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while ((fixture.session->running || fixture.session->local_stop_pending) && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::PollAllAcpSessions(fixture.app);
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			UAM_ASSERT(!fixture.session->running);
		}
		else uam::acp_detail::MarkAcpProcessExited(*fixture.session, &fixture.Chat(), true, 1, false);
		UAM_ASSERT(!uam::acp_detail::GoalBackgroundWorkIsLive(*fixture.session));
	}
}
#endif

UAM_TEST(AcpLegacyGoalIterationSwapsReviewerAndWorkerModelsFromOwner)
{
	TempDir temp("uam-legacy-goal-model-swap");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession owner;
	owner.id = "goal-owner";
	owner.provider_id = "gemini-cli";
	owner.model_id = "ornith-worker";
	owner.small_model_mode = true;
	Goal goal;
	goal.id = "goal-model-swap";
	goal.objective = "Use separate worker and reviewer models.";
	goal.status = GoalStatus::Active;
	goal.worker_model_id = "ornith-worker";
	goal.reviewer_model_id = "qwen-reviewer";
	owner.active_goal_id = goal.id;
	owner.goals.push_back(goal);
	app.chats.push_back(std::move(owner));

	ChatSession iteration;
	iteration.id = "legacy-iteration";
	iteration.provider_id = "gemini-cli";
	iteration.model_id = "qwen-reviewer";
	iteration.goal_owner_chat_id = "goal-owner";
	iteration.goal_iteration_goal_id = goal.id;
	iteration.goal_iteration_turn_kind = "worker_continuation";
	iteration.messages.push_back({MessageRole::User, "Implement one step."});
	iteration.messages.push_back({MessageRole::Assistant, "Implemented one step."});
	app.chats.push_back(std::move(iteration));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "legacy-iteration";
	session->provider_id = "gemini-cli";
	session->turn_user_message_index = 0;
	session->turn_assistant_message_index = 1;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));
	ChatSession& stored_iteration = app.chats.back();

	uam::acp_detail::ScheduleGoalReviewAfterSuccessfulTurn(app, *raw_session, stored_iteration, nullptr);
	UAM_ASSERT_EQ(raw_session->goal_turn_model_id, std::string("qwen-reviewer"));
	UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("review"));
	UAM_ASSERT(stored_iteration.goal_iteration_turn_kind == "review");
	UAM_ASSERT(std::ranges::any_of(raw_session->diagnostics, [](const auto& diagnostic) {
		return diagnostic.event == "process_launch" &&
		       diagnostic.reason == "starting" &&
		       diagnostic.detail.find("--model qwen-reviewer") != std::string::npos;
	}));

	raw_session->processing = false;
	raw_session->queued_prompt.clear();
	stored_iteration.messages.push_back({MessageRole::Assistant,
	                                    R"({"decision":"continue","reason":"One step remains.","nextPrompt":"Implement the final step.","progressUpdate":{"remaining":["Implement the final step."],"currentStep":"Implement the final step."}})"});
	raw_session->turn_assistant_message_index = 2;
	UAM_ASSERT(uam::acp_detail::HandleGoalReviewCompletion(
	    app, *raw_session, stored_iteration, nullptr));
	UAM_ASSERT_EQ(raw_session->goal_turn_model_id, std::string("ornith-worker"));
	UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("worker_continuation"));
	UAM_ASSERT(raw_session->queued_prompt.find("Implement the final step.") != std::string::npos);
	UAM_ASSERT(std::ranges::any_of(raw_session->diagnostics, [](const auto& diagnostic) {
		return diagnostic.event == "process_launch" &&
		       diagnostic.reason == "starting" &&
		       diagnostic.detail.find("--model ornith-worker") != std::string::npos;
	}));
	(void)uam::StopAcpSession(app, stored_iteration.id);
}

UAM_TEST(GoalReviewPromptUsesSvnReadsInSvnWorkspace)
{
	// The reviewer of a goal in an SVN working copy is given SVN's reads, detected from the workspace rather than assumed.
	TempDir temp("uam-goal-review-svn");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	const ScopedCleanSvnStatus clean_svn;
	const fs::path working_copy = temp.root / "working-copy";
	fs::create_directories(working_copy / ".svn");
	uam::AppState app;
	app.data_root = temp.root;
	// Launching the reviewer must not isolate the working copy first; only the review prompt is under test.
	app.settings.git_auto_worktree = false;
	app.settings.git_snapshot_svn = false;

	ChatSession owner;
	owner.id = "goal-owner";
	owner.provider_id = "gemini-cli";
	owner.workspace_directory = working_copy.string();
	Goal goal;
	goal.id = "goal-svn-review";
	goal.objective = "Fix the SVN parser.";
	goal.status = GoalStatus::Active;
	owner.active_goal_id = goal.id;
	owner.goals.push_back(goal);
	app.chats.push_back(std::move(owner));

	ChatSession iteration;
	iteration.id = "svn-iteration";
	iteration.provider_id = "gemini-cli";
	iteration.workspace_directory = working_copy.string();
	iteration.goal_owner_chat_id = "goal-owner";
	iteration.goal_iteration_goal_id = goal.id;
	iteration.goal_iteration_turn_kind = "worker_continuation";
	iteration.messages.push_back({MessageRole::User, "Fix the parser."});
	iteration.messages.push_back({MessageRole::Assistant, "Fixed the parser."});
	app.chats.push_back(std::move(iteration));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "svn-iteration";
	session->provider_id = "gemini-cli";
	session->turn_user_message_index = 0;
	session->turn_assistant_message_index = 1;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	uam::acp_detail::ScheduleGoalReviewAfterSuccessfulTurn(app, *raw_session, app.chats.back(), nullptr);
	UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("review"));
	UAM_ASSERT(raw_session->queued_prompt.find("Accepted SVN reads: `svn status`") != std::string::npos);
	UAM_ASSERT(raw_session->queued_prompt.find("`git ") == std::string::npos);
	(void)uam::StopAcpSession(app, "svn-iteration");
}

UAM_TEST(ChatRepositoryPersistsPausedGoalProgressState)
{
	TempDir temp("uam-goal-progress-state");
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-goal-progress";
	chat.small_model_mode = true;
	chat.goal_owner_chat_id = " chat-goal-owner ";
	chat.goal_iteration_goal_id = " goal-progress ";
	chat.goal_iteration_turn_kind = "review";
	chat.goal_iteration_repair_attempts = 1;
	Goal goal;
	goal.id = "goal-progress";
	goal.objective = "Track durable progress.";
	goal.status = GoalStatus::Paused;
	goal.token_budget = 100;
	goal.tokens_used = 20;
	goal.completed_items = {"first"};
	goal.remaining_items = {"second"};
	goal.current_step = "second";
	goal.last_verification = "npm test passed";
	goal.last_blocker = "User approval required.";
	goal.last_blocker_kind = "user_permission_approval";
	goal.last_next_prompt = "Do second";
	goal.same_next_prompt_count = 2;
	goal.loop_count = 3;
	goal.created_at = "2026-01-01T00:00:00.000Z";
	goal.updated_at = "2026-01-01T00:00:01.000Z";
	chat.goals.push_back(goal);

	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
	std::vector<ChatSession> loaded = ChatRepository::LoadLocalChats(temp.root);
	UAM_ASSERT_EQ(loaded.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(loaded.front().goals.size(), static_cast<std::size_t>(1));
	const Goal& loaded_goal = loaded.front().goals.front();
	UAM_ASSERT_EQ(loaded_goal.status, GoalStatus::Paused);
	UAM_ASSERT_EQ(loaded_goal.completed_items.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(loaded_goal.completed_items.front(), std::string("first"));
	UAM_ASSERT_EQ(loaded_goal.remaining_items.front(), std::string("second"));
	UAM_ASSERT_EQ(loaded_goal.current_step, std::string("second"));
	UAM_ASSERT_EQ(loaded_goal.last_verification, std::string("npm test passed"));
	UAM_ASSERT_EQ(loaded_goal.last_blocker, std::string("User approval required."));
	UAM_ASSERT_EQ(loaded_goal.last_blocker_kind, std::string("user_permission_approval"));
	UAM_ASSERT_EQ(loaded_goal.last_next_prompt, std::string("Do second"));
	UAM_ASSERT_EQ(loaded_goal.same_next_prompt_count, 2);
	UAM_ASSERT_EQ(loaded_goal.loop_count, 3);
	UAM_ASSERT(loaded.front().small_model_mode);
	UAM_ASSERT_EQ(loaded.front().goal_owner_chat_id, std::string("chat-goal-owner"));
	UAM_ASSERT_EQ(loaded.front().goal_iteration_goal_id, std::string("goal-progress"));
	UAM_ASSERT_EQ(loaded.front().goal_iteration_turn_kind, std::string("review"));
	UAM_ASSERT_EQ(loaded.front().goal_iteration_repair_attempts, 1);
}

UAM_TEST(ChatRepositoryNormalizesLegacyCompletedGoalProgress)
{
	TempDir temp("uam-completed-goal-progress");
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "chat-completed-progress";
	Goal goal;
	goal.id = "goal-completed-progress";
	goal.objective = "Already complete.";
	goal.status = GoalStatus::Complete;
	goal.completed_items = {"Verified work"};
	goal.remaining_items = {"Stale remaining work"};
	goal.current_step = "Stale remaining work";
	chat.goals.push_back(goal);

	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
	const std::vector<ChatSession> loaded = ChatRepository::LoadLocalChats(temp.root);
	UAM_ASSERT_EQ(loaded.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(loaded.front().goals.front().completed_items,
	              (std::vector<std::string>{"Verified work"}));
	UAM_ASSERT(loaded.front().goals.front().remaining_items.empty());
	UAM_ASSERT(loaded.front().goals.front().current_step.empty());
}

UAM_TEST(AcpUamReviewedCompletionPersistsVerifiedProgress)
{
	TempDir temp("uam-reviewed-goal-complete");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "reviewed-goal-owner";
	chat.provider_id = "codex-cli";
	chat.active_goal_id = "reviewed-goal";
	Goal goal;
	goal.id = chat.active_goal_id;
	goal.objective = "Finish the verified bounded change.";
	goal.execution_owner = "uam";
	goal.remaining_items = {"Run focused verification"};
	chat.goals.push_back(goal);
	chat.messages.push_back({MessageRole::Assistant,
		R"({"decision":"complete","reason":"The bounded change is verified.","evidence":["Focused verification passed"],"progressUpdate":{"completed":["Bounded change"],"lastVerification":"Focused verification passed"}})"});
	app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.goal_review_turn = true;
	session.goal_review_goal_id = goal.id;
	session.turn_assistant_message_index = 0;
	UAM_ASSERT(uam::acp_detail::HandleGoalReviewCompletion(app, session, app.chats.front(), nullptr));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Complete);
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT(app.chats.front().goals.front().remaining_items.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_verification, std::string("Focused verification passed"));
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->goals.front().status, GoalStatus::Complete);
	UAM_ASSERT_EQ(saved->goals.front().execution_owner, std::string("uam"));
}

UAM_TEST(GoalServiceParseReviewDecisionAllowsWrappedStrictJson)
{
	const auto parsed = uam::GoalService::ParseReviewDecision("review:\n{\"decision\":\"continue\",\"reason\":\"more work remains\",\"nextPrompt\":\"Run tests\",\"progressUpdate\":{\"remaining\":[\"Run tests\"],\"currentStep\":\"Run tests\"}}\nthanks");
	UAM_ASSERT(parsed.has_value());
	UAM_ASSERT_EQ(parsed->decision, std::string("continue"));
	UAM_ASSERT_EQ(parsed->reason, std::string("more work remains"));
	UAM_ASSERT_EQ(parsed->next_prompt, std::string("Run tests"));
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision("{\"decision\":\"maybe\",\"reason\":\"x\",\"nextPrompt\":\"y\"}").has_value());
}

UAM_TEST(GoalServiceParseReviewDecisionRejectsContinueWithoutNextPrompt)
{
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(R"({"decision":"continue","reason":"more work remains","nextPrompt":"","progressUpdate":{"remaining":["Run tests"]}})").has_value());
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(R"({"decision":"continue","reason":"more work remains","nextPrompt":"   ","progressUpdate":{"remaining":["Run tests"]}})").has_value());

	const auto blocked = uam::GoalService::ParseReviewDecision(R"({"decision":"blocked","reason":"Need user input.","nextPrompt":""})");
	UAM_ASSERT(blocked.has_value());
	UAM_ASSERT_EQ(blocked->decision, std::string("blocked"));
	UAM_ASSERT_EQ(blocked->next_prompt, std::string(""));
}

UAM_TEST(GoalServiceParseReviewDecisionRejectsContinueWithoutNonEmptyProgress)
{
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(
	    R"({"decision":"continue","reason":"more work remains","nextPrompt":"Run tests"})").has_value());
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(
	    R"({"decision":"continue","reason":"more work remains","nextPrompt":"Run tests","progressUpdate":{}})").has_value());
}

UAM_TEST(GoalServiceParseReviewDecisionRequiresEvidenceForCompleteAndReadsProgress)
{
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(R"({"decision":"complete","reason":"done","nextPrompt":""})").has_value());

	const auto parsed = uam::GoalService::ParseReviewDecision(R"({
		"decision":"continue",
		"reason":"more work remains",
		"nextPrompt":"Run the focused tests",
		"evidence":["diff reviewed"],
		"blockerKind":"transient",
		"progressUpdate":{
			"completed":["parser guard"],
			"remaining":["runtime guard"],
			"currentStep":"runtime guard",
			"lastVerification":"npm test passed"
		}
	})");
	UAM_ASSERT(parsed.has_value());
	UAM_ASSERT_EQ(parsed->blocker_kind, std::string("transient"));
	UAM_ASSERT_EQ(parsed->evidence.front(), std::string("diff reviewed"));
	UAM_ASSERT_EQ(parsed->completed_items.front(), std::string("parser guard"));
	UAM_ASSERT_EQ(parsed->remaining_items.front(), std::string("runtime guard"));
	UAM_ASSERT_EQ(parsed->current_step, std::string("runtime guard"));
	UAM_ASSERT_EQ(parsed->last_verification, std::string("npm test passed"));
}

UAM_TEST(GoalBlockersStopUnlessExplicitlyTransient)
{
	UAM_ASSERT(uam::acp_detail::GoalBlockerStopsImmediately("user_permission_approval"));
	UAM_ASSERT(uam::acp_detail::GoalBlockerStopsImmediately("permission"));
	UAM_ASSERT(uam::acp_detail::GoalBlockerStopsImmediately(""));
	UAM_ASSERT(!uam::acp_detail::GoalBlockerStopsImmediately("transient"));
}

UAM_TEST(GoalServiceParseReviewDecisionRepairsMissingEvidenceArrayBracket)
{
	const auto parsed = uam::GoalService::ParseReviewDecision(
	    R"({"decision":"continue","reason":"More work remains.","nextPrompt":"Continue.","evidence":"first check","second check"],"blockerKind":"","progressUpdate":{"remaining":["Continue"],"currentStep":"Continue"}})");
	UAM_ASSERT(parsed.has_value());
	UAM_ASSERT_EQ(parsed->evidence, (std::vector<std::string>{"first check", "second check"}));
}

UAM_TEST(GoalServiceParseReviewDecisionRejectsCompleteWithRemainingWork)
{
	Goal goal;
	goal.remaining_items = {"Fix flaky PlayMode suite"};
	// The reviewer's own ledger still lists work.
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(
	    R"({"decision":"complete","reason":"Mostly done","evidence":["Edit tests pass"],"progressUpdate":{"completed":["Edit tests"],"remaining":["PlayMode full suite has test isolation flakiness"]}})").has_value());
	// No ledger at all while the goal still has remaining steps.
	const std::string no_progress = R"({"decision":"complete","reason":"Done","evidence":["Tests passed"]})";
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(no_progress, &goal).has_value());
	UAM_ASSERT(uam::GoalService::ParseReviewDecision(no_progress).has_value());
	goal.remaining_items.clear();
	UAM_ASSERT(uam::GoalService::ParseReviewDecision(no_progress, &goal).has_value());
	// An emptied ledger accepts completion even when the goal had remaining steps before this review.
	goal.remaining_items = {"Fix flaky PlayMode suite"};
	const auto finished = uam::GoalService::ParseReviewDecision(
	    R"({"decision":"complete","reason":"Done","evidence":["Suite passed 3 times"],"progressUpdate":{"completed":["Fix flaky PlayMode suite"],"remaining":[]}})", &goal);
	UAM_ASSERT(finished.has_value());
	UAM_ASSERT_EQ(finished->decision, std::string("complete"));
	// Blocker kinds compare case-insensitively.
	const auto blocked = uam::GoalService::ParseReviewDecision(R"({"decision":"blocked","reason":"Read refused","blockerKind":" Transient "})");
	UAM_ASSERT(blocked.has_value());
	UAM_ASSERT(!uam::acp_detail::GoalBlockerStopsImmediately(blocked->blocker_kind));
}

UAM_TEST(GoalServiceReviewPromptKeepsTextTailsAndListsBlockerKinds)
{
	Goal goal;
	goal.objective = "Ship the fix.";
	const std::string assistant = std::string(20000, 'a') + "WORKER-END";
	const std::string user = std::string(10000, 'u') + "USER-END";
	const std::string prompt = uam::GoalService::BuildReviewPrompt(goal, user, assistant, 0, false, {}, uam::VcsType::Git);
	UAM_ASSERT(prompt.find("WORKER-END") != std::string::npos);
	UAM_ASSERT(prompt.find("USER-END") != std::string::npos);
	UAM_ASSERT(prompt.find("[... 12010 earlier characters omitted ...]") != std::string::npos);
	UAM_ASSERT(prompt.find("[... 6008 earlier characters omitted ...]") != std::string::npos);
	UAM_ASSERT(prompt.size() < uam::GoalService::kMaxReviewAssistantChars + uam::GoalService::kMaxReviewUserChars + 6000);
	UAM_ASSERT(prompt.find("transient (tool or command refusals, network failures") != std::string::npos);
	UAM_ASSERT(prompt.find("\"complete\" requires progressUpdate.remaining to be empty") != std::string::npos);
	// A cut never starts inside a UTF-8 character.
	std::string wide;
	for (int i = 0; i < 5000; ++i) wide += "\xC3\xA9"; // e-acute, two bytes
	const std::string wide_prompt = uam::GoalService::BuildReviewPrompt(goal, goal.objective, wide, 0, false, {}, uam::VcsType::Git);
	const std::size_t marker = wide_prompt.find("omitted ...]\n");
	UAM_ASSERT(marker != std::string::npos);
	UAM_ASSERT_EQ(static_cast<unsigned char>(wide_prompt[marker + 13]), 0xC3u);
	// Short text is unchanged.
	UAM_ASSERT(uam::GoalService::BuildReviewPrompt(goal, goal.objective, "Done.", 0, false, {}, uam::VcsType::Git).find("omitted") == std::string::npos);
}

namespace
{
	struct GoalReviewBudgetFixture
	{
		uam::AppState app;
		std::size_t review_chat_index = 0;

		explicit GoalReviewBudgetFixture(const fs::path& root, bool legacy_iteration = false)
		{
			app.data_root = root;
			ChatSession owner;
			owner.id = "budget-owner";
			owner.provider_id = "gemini-cli";
			owner.workspace_directory = root.string();
			Goal goal;
			goal.id = "budget-goal";
			goal.objective = "Account every completed review before more work.";
			goal.status = GoalStatus::Active;
			goal.token_budget = 100;
			goal.tokens_used = 70;
			owner.active_goal_id = goal.id;
			owner.goals.push_back(goal);
			Goal other = goal;
			other.id = "unrelated-goal";
			other.tokens_used = 17;
			owner.goals.push_back(other);
			app.chats.push_back(std::move(owner));
			if (legacy_iteration)
			{
				ChatSession iteration;
				iteration.id = "budget-iteration";
				iteration.provider_id = "gemini-cli";
				iteration.goal_owner_chat_id = "budget-owner";
				iteration.goal_iteration_goal_id = "budget-goal";
				iteration.goal_iteration_turn_kind = "review";
				app.chats.push_back(std::move(iteration));
				review_chat_index = 1;
			}
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = ReviewChat().id;
			session->provider_id = "gemini-cli";
			session->session_id = "budget-native";
			session->session_ready = true;
			session->processing = true;
			session->turn_serial = 1;
			session->prompt_request_id = 10;
			session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
			session->goal_turn_kind = "review";
			session->goal_review_turn = true;
			session->goal_review_scheduled = true;
			session->goal_review_goal_id = "budget-goal";
			uam::acp_detail::BeginGoalReviewUsage(*session, true);
			app.acp_sessions.push_back(std::move(session));
		}

		ChatSession& ReviewChat() { return app.chats[review_chat_index]; }
		uam::AcpSessionState& Session() { return *app.acp_sessions.front(); }
		Goal& ReviewedGoal() { return app.chats.front().goals.front(); }
		void Output(const std::string& text)
		{
			const nlohmann::json message = {{"jsonrpc", "2.0"}, {"method", "session/update"},
			    {"params", {{"update", {{"sessionUpdate", "agent_message_chunk"}, {"content", {{"type", "text"}, {"text", text}}}}}}}};
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, Session(), ReviewChat(), message.dump()));
		}
		void Reply(int id, const nlohmann::json& result)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, Session(), ReviewChat(),
			    nlohmann::json({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}).dump()));
		}
	};

	nlohmann::json GoalReviewUsageResult(std::int64_t input, std::int64_t output)
	{
		return {{"usage", {{"inputTokens", input}, {"outputTokens", output}, {"totalTokens", input + output}}}};
	}

#if UAM_ENABLE_RUNTIME_CODEX_CLI
	struct CodexGoalReviewBudgetFixture : GoalReviewBudgetFixture
	{
		explicit CodexGoalReviewBudgetFixture(const fs::path& root, bool legacy_iteration = false)
		    : GoalReviewBudgetFixture(root, legacy_iteration)
		{
			app.chats.front().provider_id = "codex-cli";
			ReviewChat().provider_id = "codex-cli";
			ReviewChat().native_session_id = Session().session_id;
			Session().provider_id = "codex-cli";
			Session().protocol_kind = "codex-app-server";
			Session().codex_thread_id = Session().session_id;
			Session().codex_turn_id = "budget-review-turn";
		}
		~CodexGoalReviewBudgetFixture()
		{
			std::vector<std::string> chat_ids;
			for (const auto& chat : app.chats) chat_ids.push_back(chat.id);
			for (const auto& id : chat_ids) (void)uam::StopAcpSession(app, id);
		}

		void Emit(const std::string& method, const nlohmann::json& params)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, Session(), ReviewChat(),
			    nlohmann::json({{"jsonrpc", "2.0"}, {"method", method}, {"params", params}}).dump()));
		}
		nlohmann::json UsageParams(std::int64_t total)
		{
			return {{"threadId", Session().session_id}, {"turnId", Session().codex_turn_id},
			    {"tokenUsage", {{"total", {{"totalTokens", total}}}, {"last", {{"totalTokens", total}}}}}};
		}
		void Usage(std::int64_t total) { Emit("thread/tokenUsage/updated", UsageParams(total)); }
		void Output(const std::string& text)
		{
			Emit("item/agentMessage/delta", {{"threadId", Session().session_id}, {"turnId", Session().codex_turn_id},
			    {"itemId", "budget-review-message-" + std::to_string(Session().turn_serial)}, {"delta", text}});
		}
		void Complete()
		{
			Emit("turn/completed", {{"threadId", Session().session_id},
			    {"turn", {{"id", Session().codex_turn_id}, {"status", "completed"}}}});
		}
		void StartRepair()
		{
			Session().queued_prompt.clear();
			Session().prompt_request_id = 11;
			Session().pending_request_methods[11] = uam::acp_methods::kTurnStart;
			Emit("turn/started", {{"threadId", Session().session_id}, {"turn", {{"id", "budget-repair-turn"}}}});
		}
	};
#endif
}

UAM_TEST(AcpGoalReviewBudgetStopsEveryDecisionAndRepairBeforeAdmission)
{
	const std::vector<std::string> reviews = {
	    R"({"decision":"continue","reason":"More work","nextPrompt":"Implement next step","progressUpdate":{"remaining":["Implement next step"]}})",
	    R"({"decision":"blocked","reason":"Temporary outage","blockerKind":"transient"})",
	    R"({"decision":"complete","reason":"Verified","evidence":["Tests passed"]})",
	    "Invalid review requiring repair"};
	for (const bool legacy : {false, true})
	for (const std::string& review : reviews)
	{
		TempDir temp("uam-review-budget-admission");
		GoalReviewBudgetFixture fixture(temp.root, legacy);
		fixture.Output(review);
		fixture.Reply(10, GoalReviewUsageResult(20, 10));
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{100});
		UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Blocked);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().last_blocker_kind, std::string("token_budget"));
		UAM_ASSERT_EQ(fixture.ReviewedGoal().last_decision_source, std::string("filter"));
		UAM_ASSERT_EQ(fixture.ReviewedGoal().loop_count, 0);
		UAM_ASSERT(fixture.app.chats.front().active_goal_id.empty());
		UAM_ASSERT_EQ(fixture.app.chats.front().goals[1].tokens_used, std::int64_t{17});
		UAM_ASSERT(!fixture.Session().processing);
		UAM_ASSERT(fixture.Session().queued_prompt.empty());
		fixture.Reply(10, GoalReviewUsageResult(20, 10));
		if (legacy) (void)uam::acp_detail::HandleGoalReviewCompletion(fixture.app, fixture.Session(), fixture.ReviewChat(), nullptr);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{100});
		const auto saved = ChatRepository::LoadLocalChats(temp.root);
		const auto owner = std::ranges::find_if(saved, [](const ChatSession& chat) { return chat.id == "budget-owner"; });
		UAM_ASSERT(owner != saved.end());
		UAM_ASSERT_EQ(owner->goals.front().tokens_used, std::int64_t{100});
		UAM_ASSERT_EQ(owner->goals.front().last_blocker_kind, std::string("token_budget"));
	}
}

UAM_TEST(AcpGoalReviewRepairUsageAddsOnceBeforeBudgetAdmission)
{
	TempDir temp("uam-review-repair-budget");
	GoalReviewBudgetFixture fixture(temp.root);
	fixture.ReviewedGoal().tokens_used = 10;
	fixture.ReviewedGoal().token_budget = 75;
	fixture.Output("Invalid first review");
	fixture.Reply(10, GoalReviewUsageResult(12, 8));
	UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{30});
	UAM_ASSERT_EQ(fixture.Session().goal_review_repair_attempts, 1);
	UAM_ASSERT(fixture.Session().queued_prompt.find("only repair attempt") != std::string::npos);
	fixture.Reply(10, GoalReviewUsageResult(12, 8));
	UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{30});
	fixture.Session().queued_prompt.clear();
	fixture.Session().prompt_request_id = 11;
	fixture.Session().pending_request_methods[11] = uam::acp_methods::kSessionPrompt;
	fixture.Output("Still invalid after repair");
	fixture.Reply(11, GoalReviewUsageResult(30, 15));
	UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{75});
	UAM_ASSERT_EQ(fixture.ReviewedGoal().last_blocker_kind, std::string("token_budget"));
	UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Blocked);
	UAM_ASSERT(fixture.Session().queued_prompt.empty());
}

UAM_TEST(AcpGoalReviewCompleteWithRemainingWorkGetsRepairTurn)
{
	TempDir temp("uam-review-complete-remaining");
	GoalReviewBudgetFixture fixture(temp.root);
	fixture.ReviewedGoal().token_budget = 0;
	fixture.ReviewedGoal().remaining_items = {"Fix flaky suite"};
	fixture.Output(R"({"decision":"complete","reason":"Done","evidence":["Edit tests pass"]})");
	fixture.Reply(10, GoalReviewUsageResult(12, 8));
	UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Active);
	UAM_ASSERT_EQ(fixture.Session().goal_review_repair_attempts, 1);
	const std::string& repair = fixture.Session().queued_prompt;
	UAM_ASSERT(repair.find("only repair attempt") != std::string::npos);
	UAM_ASSERT(repair.find(R"("remaining":[])") != std::string::npos);
	UAM_ASSERT(repair.find("transient (tool or command refusals") != std::string::npos);
}

UAM_TEST(AcpGoalReviewRepairKeepsOneDecisionTimeAndCost)
{
	TempDir temp("uam-review-repair-decision");
	GoalReviewBudgetFixture fixture(temp.root);
	fixture.ReviewedGoal().token_budget = 0;
	const std::int64_t started = uam::DecisionService::NowMs() - 2000;
	fixture.Session().goal_review_decision.started_ms = started;
	fixture.Output("Invalid first review");
	fixture.Reply(10, GoalReviewUsageResult(12, 8));
	// The repair is queued as part of the same decision: first request time and first-turn cost carried over.
	UAM_ASSERT_EQ(fixture.Session().goal_review_repair_attempts, 1);
	UAM_ASSERT(fixture.Session().queued_prompt.find("only repair attempt") != std::string::npos);
	UAM_ASSERT_EQ(fixture.Session().goal_review_decision.started_ms, started);
	UAM_ASSERT(fixture.Session().goal_review_decision.repaired);
	UAM_ASSERT(fixture.Session().goal_review_decision.earlier_tokens.has_value() && *fixture.Session().goal_review_decision.earlier_tokens == 20);
	for (const uam::AcpDiagnosticEntryState& entry : fixture.Session().diagnostics)
	{
		UAM_ASSERT(entry.reason != "goal_review_decision");
		UAM_ASSERT(entry.detail.find("Invalid first review") == std::string::npos);
	}

	fixture.Session().queued_prompt.clear();
	fixture.Session().prompt_request_id = 11;
	fixture.Session().pending_request_methods[11] = uam::acp_methods::kSessionPrompt;
	fixture.Output(R"({"decision":"complete","reason":"Verified.","evidence":["Tests passed"]})");
	fixture.Reply(11, GoalReviewUsageResult(30, 15));
	UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Complete);
	UAM_ASSERT_EQ(fixture.ReviewedGoal().last_decision_backend, std::string("chat_provider"));
	std::string detail;
	for (const uam::AcpDiagnosticEntryState& entry : fixture.Session().diagnostics)
		if (entry.reason == "goal_review_decision") detail = entry.detail;
	UAM_ASSERT(detail.find("decisionChoice=complete") != std::string::npos);
	UAM_ASSERT(detail.find("decisionUsageTokens=65") != std::string::npos);
	const std::size_t latency_at = detail.find("decisionLatencyMs=");
	UAM_ASSERT(latency_at != std::string::npos);
	UAM_ASSERT(detail.find("decisionLatencyMs=unknown") == std::string::npos);
	UAM_ASSERT(std::stoll(detail.substr(latency_at + std::string_view("decisionLatencyMs=").size())) >= 2000);
	UAM_ASSERT_EQ(fixture.Session().goal_review_decision.started_ms, static_cast<std::int64_t>(0));
}

UAM_TEST(AcpGoalReviewRepairsStopAndYesThatTheSharedDecisionStepStillAccepts)
{
	for (const char* spelling : {"stop", "yes"})
	{
		const std::string reply = std::string(R"({"decision":")") + spelling + R"(","reason":"Verified.","evidence":["Tests passed"]})";
		// Another user of the shared review decision step still reads both spellings as complete.
		const auto shared = uam::DecisionService::FromReply(uam::DecisionService::ChatProviderBackend(), uam::GoalService::ReviewDecisionRequest(), reply,
		    uam::DecisionRun{"reviewer-model", 1000, 1250, 42});
		UAM_ASSERT(shared.has_value());
		UAM_ASSERT_EQ(shared->choice, std::string("complete"));

		// The goal review sends the same reply to its repair turn and leaves the goal active.
		TempDir temp(std::string("uam-review-repair-") + spelling);
		GoalReviewBudgetFixture fixture(temp.root);
		fixture.ReviewedGoal().token_budget = 0;
		fixture.Output(reply);
		fixture.Reply(10, GoalReviewUsageResult(12, 8));
		UAM_ASSERT_EQ(fixture.Session().goal_review_repair_attempts, 1);
		UAM_ASSERT(fixture.Session().queued_prompt.find("only repair attempt") != std::string::npos);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Active);
	}
}

UAM_TEST(AcpGoalReviewSecondRepairKeepsEveryEarlierTurnCost)
{
	// After a restart reset the repair count, a decision already repaired once can be repaired again; its cost must
	// still include every earlier turn.
	TempDir temp("uam-review-second-repair");
	GoalReviewBudgetFixture fixture(temp.root);
	fixture.ReviewedGoal().token_budget = 0;
	fixture.Session().goal_review_decision.repaired = true;
	fixture.Session().goal_review_decision.earlier_tokens = 20;
	UAM_ASSERT_EQ(fixture.Session().goal_review_repair_attempts, 0);
	fixture.Output("Invalid again after restart");
	fixture.Reply(10, GoalReviewUsageResult(12, 8));
	UAM_ASSERT(fixture.Session().queued_prompt.find("only repair attempt") != std::string::npos);
	UAM_ASSERT(fixture.Session().goal_review_decision.repaired);
	UAM_ASSERT(fixture.Session().goal_review_decision.earlier_tokens.has_value() && *fixture.Session().goal_review_decision.earlier_tokens == 40);
}

UAM_TEST(GoalLoopDiagnosticKeepsFailureCauseButNotConversationText)
{
	uam::AcpSessionState session;
	session.chat_id = "diagnostic-cause";
	const std::string cause = "Provider exited: " + std::string(400, 'x');
	uam::acp_detail::AppendGoalLoopDiagnosticCause(session, "goal_blocked_process_exit", "goal-1", cause);
	UAM_ASSERT(!session.diagnostics.empty());
	const uam::AcpDiagnosticEntryState& failure = session.diagnostics.back();
	UAM_ASSERT_EQ(failure.reason, std::string("goal_blocked_process_exit"));
	UAM_ASSERT(failure.message.starts_with("Provider exited: "));
	// Capped at 160 bytes of the cause plus the truncation marker.
	UAM_ASSERT(failure.message.find("[truncated") != std::string::npos);
	UAM_ASSERT(failure.message.size() < 200);
	UAM_ASSERT(failure.detail.find("textBytes") == std::string::npos);

	uam::acp_detail::AppendGoalLoopDiagnostic(session, "complete_review_turn", "goal-1", "Private model reply text");
	const uam::AcpDiagnosticEntryState& reply = session.diagnostics.back();
	UAM_ASSERT(reply.detail.find("Private model reply text") == std::string::npos);
	UAM_ASSERT(reply.detail.find("textBytes=24") != std::string::npos);
	UAM_ASSERT(reply.message.empty());
}

UAM_TEST(AcpGoalReviewUsagePreservesUnknownAndObservedZero)
{
	for (const nlohmann::json& result : std::vector<nlohmann::json>{nlohmann::json::object(),
	    GoalReviewUsageResult(0, 0), {{"usage", {{"inputTokens", -1}, {"outputTokens", 3}, {"totalTokens", 2}}}}})
	{
		TempDir temp("uam-review-unknown-usage");
		GoalReviewBudgetFixture fixture(temp.root);
		auto& usage = fixture.Session().provider_usage.token_usage;
		usage.available = true;
		usage.session_id = fixture.Session().session_id;
		usage.last.total_tokens = 999;
		usage.total.total_tokens = 999;
		uam::acp_detail::BeginGoalReviewUsage(fixture.Session(), false);
		fixture.Output(R"({"decision":"blocked","reason":"User approval required","blockerKind":"user_permission_approval"})");
		fixture.Reply(10, result);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{70});
		const bool observed_zero = result.contains("usage") && result["usage"]["inputTokens"] == 0;
		UAM_ASSERT_EQ(fixture.Session().goal_review_usage.tokens.has_value(), observed_zero);
		UAM_ASSERT_EQ(usage.last_available, observed_zero);
		UAM_ASSERT_EQ(usage.total.total_tokens, std::int64_t{999});
	}
}

UAM_TEST(AcpGoalReviewProviderReceiptsNormalizeBeforeBudgetAccounting)
{
	const std::string review = R"({"decision":"blocked","reason":"User approval required","blockerKind":"user_permission_approval"})";
	std::vector<std::string> providers{"gemini-cli", "opencode-cli"};
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	providers.push_back("codex-cli");
#endif
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	providers.push_back("claude-cli");
#endif
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
	providers.push_back("copilot-cli");
#endif
#if UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI
	providers.push_back("antigravity-cli");
#endif
	for (const std::string& provider : providers)
	{
		TempDir temp("uam-review-provider-receipts");
		GoalReviewBudgetFixture fixture(temp.root);
		fixture.Output(review);
		auto& session = fixture.Session();
		session.provider_id = provider;
		fixture.ReviewChat().provider_id = provider;
		const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById(provider);
		const auto emit = [&](const nlohmann::json& event)
		{
			UAM_ASSERT(runtime.OnAcpHandleMessage(fixture.app, session, fixture.ReviewChat(), event, nullptr));
		};
		if (provider == "gemini-cli" || provider == "opencode-cli")
		{
			fixture.Reply(10, GoalReviewUsageResult(6, 4));
		}
		else if (provider == "codex-cli")
		{
			session.codex_thread_id = session.session_id;
			session.codex_turn_id = "review-turn";
			nlohmann::json event = {{"jsonrpc", "2.0"}, {"method", "thread/tokenUsage/updated"}, {"params", {
			    {"threadId", session.session_id}, {"turnId", "old-turn"},
			    {"tokenUsage", {{"total", {{"totalTokens", 10}}}, {"last", {{"totalTokens", 4}}}}}}}};
			emit(event);
			UAM_ASSERT(!session.goal_review_usage.tokens.has_value());
			event["params"]["turnId"] = session.codex_turn_id;
			emit(event);
			emit(event);
			uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(fixture.app, session, fixture.ReviewChat(), "ready", nullptr);
		}
		else if (provider == "claude-cli")
		{
			emit({{"type", "result"}, {"session_id", session.session_id}, {"subtype", "success"},
			    {"modelUsage", {{"reviewer", {{"inputTokens", 5}, {"cacheReadInputTokens", 2}, {"cacheCreationInputTokens", 1}, {"outputTokens", 2}}}}}});
			UAM_ASSERT(!session.provider_usage.token_usage.last_available);
		}
		else if (provider == "copilot-cli")
		{
			const auto event = [&](const std::string& id, const std::string& api_call)
			{
				return nlohmann::json{{"jsonrpc", "2.0"}, {"method", "session.event"}, {"params", {
				    {"sessionId", session.session_id}, {"event", {{"type", "assistant.usage"}, {"id", id},
				    {"data", {{"apiCallId", api_call}, {"inputTokens", 3}, {"outputTokens", 2}}}}}}}};
			};
			emit(event("event-1", "call-1"));
			emit(event("event-2", "call-2"));
			emit(event("event-3", "call-1"));
			uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(fixture.app, session, fixture.ReviewChat(), "ready", nullptr);
		}
		else if (provider == "antigravity-cli")
		{
			session.session_id = "11111111-2222-4333-8444-555555555555";
			fixture.ReviewChat().native_session_id = session.session_id;
			const nlohmann::json step{{"event", "step_update"}, {"step_update", {
			    {"conversation_id", session.session_id}, {"step_index", 0}, {"step_type", "agent_response"},
			    {"state", "DONE"}, {"usage", {{"input_tokens", 6}, {"output_tokens", 4}}}}}};
			emit(step);
			emit(step);
			emit({{"event", "result"}, {"result", {{"conversation_id", session.session_id}, {"status", "SUCCESS"},
			    {"response", review}, {"num_turns", 1}, {"usage", {{"input_tokens", 99999}, {"output_tokens", 99999}}}}}});
		}
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{80});
		UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Blocked);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().last_blocker_kind, std::string("user_permission_approval"));
		UAM_ASSERT(fixture.Session().queued_prompt.empty());
	}
}

UAM_TEST(AcpGoalReviewCancelledAndSupersededTurnsKeepAccountingGate)
{
	for (const bool superseded : {false, true})
	{
		TempDir temp("uam-review-cancelled-usage");
		GoalReviewBudgetFixture fixture(temp.root);
		const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("gemini-cli");
		(void)runtime.OnAcpHandleResult(fixture.app, fixture.Session(), fixture.ReviewChat(),
		    uam::acp_methods::kSessionPrompt, "10", GoalReviewUsageResult(20, 10));
		UAM_ASSERT(fixture.Session().goal_review_usage.tokens.has_value());
		if (superseded) fixture.app.chats.front().goal_command_revision = "new-user-command";
		uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(fixture.app, fixture.Session(), fixture.ReviewChat(),
		    uam::acp_detail::kAcpLifecycleReady, nullptr, superseded);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{70});
		UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Active);
		UAM_ASSERT(fixture.Session().queued_prompt.empty());
	}
}

#if UAM_ENABLE_RUNTIME_CODEX_CLI
UAM_TEST(AcpCodexGoalReviewUnscopedUsageCannotPoisonRepairBaseline)
{
	for (const bool legacy : {false, true})
	for (int missing_identity = 0; missing_identity < 4; ++missing_identity)
	{
		TempDir temp("uam-codex-review-repair-baseline");
		ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
		CodexGoalReviewBudgetFixture fixture(temp.root, legacy);
		fixture.Output("Invalid first review");
		fixture.Usage(10);
		nlohmann::json unscoped = fixture.UsageParams(1000);
		if (missing_identity == 0 || missing_identity == 2) unscoped.erase("threadId");
		if (missing_identity == 1 || missing_identity == 2) unscoped.erase("turnId");
		if (missing_identity == 3) unscoped["turnId"] = "old-review-turn";
		fixture.Emit("thread/tokenUsage/updated", unscoped);
		// A stale turn is rejected by native dispatch before display usage is updated.
		// Missing identity can update display usage, but cannot become a goal baseline.
		UAM_ASSERT_EQ(fixture.Session().provider_usage.token_usage.total.total_tokens,
		    missing_identity == 3 ? std::int64_t{10} : std::int64_t{1000});
		UAM_ASSERT_EQ(fixture.Session().provider_usage.token_usage.goal_cumulative_total.value_or(-1), std::int64_t{10});
		fixture.Complete();
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{80});
		UAM_ASSERT_EQ(legacy ? fixture.ReviewChat().goal_iteration_repair_attempts : fixture.Session().goal_review_repair_attempts, 1);
		UAM_ASSERT(fixture.Session().queued_prompt.find("only repair attempt") != std::string::npos);
		fixture.StartRepair();
		fixture.Output(R"({"decision":"continue","reason":"More work","nextPrompt":"Continue","progressUpdate":{"remaining":["Continue"]}})");
		fixture.Usage(30);
		fixture.Complete();
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{100});
		UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Blocked);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().last_blocker_kind, std::string("token_budget"));
		UAM_ASSERT_EQ(fixture.ReviewedGoal().loop_count, 0);
		UAM_ASSERT(fixture.app.chats.front().active_goal_id.empty());
		UAM_ASSERT(!fixture.Session().processing);
		UAM_ASSERT(fixture.Session().queued_prompt.empty());
	}
}

UAM_TEST(AcpCodexGoalReviewReplayedCumulativeUsageCannotReduceBudgetCharge)
{
	for (const bool legacy : {false, true})
	{
		TempDir temp("uam-codex-review-cumulative-replay");
		ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
		CodexGoalReviewBudgetFixture fixture(temp.root, legacy);
		fixture.Output(R"({"decision":"continue","reason":"More work","nextPrompt":"Continue","progressUpdate":{"remaining":["Continue"]}})");
		fixture.Usage(20);
		fixture.Usage(30);
		fixture.Usage(20);
		fixture.Complete();
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{100});
		UAM_ASSERT_EQ(fixture.ReviewedGoal().status, GoalStatus::Blocked);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().last_blocker_kind, std::string("token_budget"));
		UAM_ASSERT_EQ(fixture.ReviewedGoal().loop_count, 0);
		UAM_ASSERT(fixture.app.chats.front().active_goal_id.empty());
		UAM_ASSERT(!fixture.Session().processing);
		UAM_ASSERT(fixture.Session().queued_prompt.empty());
	}
}
#endif

UAM_TEST(AcpGoalReviewCumulativeUsageBindsBaselineAndDoesNotAddSnapshots)
{
	uam::AcpSessionState session;
	session.processing = true;
	session.goal_review_turn = true;
	session.session_id = "native-review";
	session.turn_serial = 1;
	auto& usage = session.provider_usage.token_usage;
	usage.available = true;
	usage.session_id = session.session_id;
	usage.total.total_tokens = 200;
	usage.goal_cumulative_session_id = session.session_id;
	usage.goal_cumulative_total = 200;
	uam::acp_detail::BeginGoalReviewUsage(session, false);
	uam::acp_detail::RecordGoalReviewCumulativeUsage(session, 230);
	uam::acp_detail::RecordGoalReviewCumulativeUsage(session, 230);
	uam::acp_detail::RecordGoalReviewCumulativeUsage(session, 245);
	UAM_ASSERT_EQ(*session.goal_review_usage.tokens, std::int64_t{45});
	uam::acp_detail::RecordGoalReviewCumulativeUsage(session, 230);
	UAM_ASSERT_EQ(*session.goal_review_usage.tokens, std::int64_t{45});
	session.session_id = "replacement-session";
	uam::acp_detail::RecordGoalReviewCumulativeUsage(session, 500);
	UAM_ASSERT(!session.goal_review_usage.tokens.has_value());
	usage.available = false;
	usage.goal_cumulative_total.reset();
	usage.goal_cumulative_session_id.clear();
	uam::acp_detail::BeginGoalReviewUsage(session, false);
	uam::acp_detail::RecordGoalReviewCumulativeUsage(session, 500);
	UAM_ASSERT(!session.goal_review_usage.tokens.has_value());
	uam::acp_detail::BeginGoalReviewUsage(session, true);
	uam::acp_detail::RecordGoalReviewCumulativeUsage(session, 0);
	UAM_ASSERT(session.goal_review_usage.tokens.has_value());
	UAM_ASSERT_EQ(*session.goal_review_usage.tokens, std::int64_t{0});
	uam::acp_detail::RecordGoalReviewCumulativeUsage(session, 35);
	UAM_ASSERT_EQ(*session.goal_review_usage.tokens, std::int64_t{35});
	++session.turn_serial;
	uam::acp_detail::RecordGoalReviewTurnUsage(session, 100);
	UAM_ASSERT_EQ(*session.goal_review_usage.tokens, std::int64_t{35});
}

UAM_TEST(AcpGoalReviewSessionReplacementCannotChargeAnEarlierReceipt)
{
	for (const bool replacement_before_usage : {false, true})
	{
		TempDir temp("uam-review-replaced-session-usage");
		GoalReviewBudgetFixture fixture(temp.root);
		uam::acp_detail::BeginGoalReviewUsage(fixture.Session(), false);
		fixture.Output(R"({"decision":"blocked","reason":"User approval required","blockerKind":"user_permission_approval"})");
		if (replacement_before_usage) fixture.Session().session_id = "replacement-native";
		const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("gemini-cli");
		(void)runtime.OnAcpHandleResult(fixture.app, fixture.Session(), fixture.ReviewChat(),
		    uam::acp_methods::kSessionPrompt, "10", GoalReviewUsageResult(12, 8));
		if (!replacement_before_usage) fixture.Session().session_id = "replacement-native";
		uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(fixture.app, fixture.Session(), fixture.ReviewChat(), "ready", nullptr);
		UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{70});
		UAM_ASSERT_EQ(fixture.ReviewedGoal().loop_count, 1);
	}
}

namespace
{
	/// <summary>The "host=..., argv=..., nativeSessionId=..." detail of the newest provider launch.</summary>
	std::string LastGoalProviderLaunch(const uam::AcpSessionState& session)
	{
		std::string detail;
		for (const auto& entry : session.diagnostics)
			if (entry.event == "process_launch" && entry.reason == "starting") detail = entry.detail;
		return detail;
	}
}

UAM_TEST(AcpGoalReviewWithoutAConversationBlocksInsteadOfWaitingForARepair)
{
	TempDir temp("uam-review-no-conversation-repair");
	GoalReviewBudgetFixture fixture(temp.root);
	auto& session = fixture.Session();
	session.running = true;
	session.processing = false;
	session.prompt_request_id = 0;
	session.pending_request_methods.clear();
	session.session_id.clear();
	session.goal_internal_session = true;
	fixture.ReviewChat().messages.push_back(Message{MessageRole::Assistant, "Not a decision."});
	session.turn_assistant_message_index = static_cast<int>(fixture.ReviewChat().messages.size()) - 1;
	UAM_ASSERT(uam::acp_detail::HandleGoalReviewCompletion(fixture.app, session, fixture.ReviewChat(), nullptr));
	UAM_ASSERT(session.queued_prompt.empty());
	UAM_ASSERT(!session.goal_review_scheduled);
	UAM_ASSERT(fixture.ReviewedGoal().status == GoalStatus::Blocked);
}

UAM_TEST(AcpGoalReviewUndeliveredStartupRetryStartsANewUsageReceipt)
{
	TempDir temp("uam-review-startup-retry-usage");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	GoalReviewBudgetFixture fixture(temp.root);
	auto& session = fixture.Session();
	struct StopReviewProcess
	{
		GoalReviewBudgetFixture& fixture;
		~StopReviewProcess() { (void)uam::StopAcpSession(fixture.app, fixture.ReviewChat().id); }
	} stop{fixture};
	session.running = true;
	session.session_ready = false;
	session.prompt_request_id = 0;
	session.pending_request_methods.clear();
	session.queued_prompt = "Read-only review of the completed work.";
	session.goal_internal_session = true;
	fixture.ReviewChat().native_session_id = "budget-conversation";
	session.turn_started_time_s = session.last_runtime_activity_time_s = uam::GetAppTimeSeconds();
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> argv{"cmd.exe", "/d", "/s", "/c", "exit /b 1"};
#else
	const std::vector<std::string> argv{"/bin/sh", "-c", "exit 1"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(session, temp.root, argv, &error));
	WaitUntilGoalReady([&]()
	{
		(void)uam::PollAllAcpSessions(fixture.app);
		return session.crash_restart_attempts != 0;
	});
	UAM_ASSERT_EQ(session.crash_restart_attempts, 1);
	UAM_ASSERT_EQ(session.turn_serial, 2);
	UAM_ASSERT(session.goal_review_turn);
	UAM_ASSERT(session.goal_internal_session);
	UAM_ASSERT(session.session_id.empty());
	UAM_ASSERT_EQ(fixture.ReviewChat().native_session_id, std::string("budget-conversation"));
	const std::string relaunch = LastGoalProviderLaunch(session);
	UAM_ASSERT(relaunch.find("--approval-mode plan") != std::string::npos);
	session.session_id = "restarted-review-native";
	session.session_ready = true;
	session.queued_prompt.clear();
	session.prompt_request_id = 20;
	session.pending_request_methods[20] = uam::acp_methods::kSessionPrompt;
	fixture.Output(R"({"decision":"blocked","reason":"User approval required","blockerKind":"user_permission_approval"})");
	fixture.Reply(20, GoalReviewUsageResult(12, 8));
	UAM_ASSERT_EQ(fixture.ReviewedGoal().tokens_used, std::int64_t{90});
	UAM_ASSERT_EQ(fixture.ReviewedGoal().loop_count, 1);
}

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
namespace
{
	/// <summary>A running Claude chat with a saved conversation and one prompt its fresh process has not received.</summary>
	struct UndeliveredClaudeTurnFixture : GoalReviewBudgetFixture
	{
		static constexpr const char* kConversation = "6a6f0f3b-1a0b-4a9c-8a01-444444444444";
		ScopedEnvVar home;
		ScopedEnvVar user_profile;
		ScopedEnvVar path;

		UndeliveredClaudeTurnFixture(const TempDir& temp, bool review)
		    : GoalReviewBudgetFixture(temp.root), home("HOME", temp.root.string()), user_profile("USERPROFILE", temp.root.string()),
		      path("PATH", InstallClaudeShim(temp))
		{
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			ReviewChat().provider_id = "claude-cli";
			ReviewChat().native_session_id = kConversation;
			ReviewChat().approval_mode = "acceptEdits";
			app.uam_control_manager_id = "goal-review-control";
			ReviewChat().uam_control_enabled = true;
			app.settings.acp_setup_inactivity_timeout_seconds = 60;
			ReviewChat().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
			auto& session = Session();
			session.provider_id = "claude-cli";
			session.protocol_kind = "claude-code-stream-json";
			session.session_id.clear();
			session.session_ready = false;
			session.prompt_request_id = 0;
			session.pending_request_methods.clear();
			session.queued_prompt = "Undelivered prompt.";
			session.goal_internal_session = true;
			session.turn_started_time_s = session.last_runtime_activity_time_s = uam::GetAppTimeSeconds();
			if (!review)
			{
				uam::acp_detail::ClearGoalReviewState(session);
				session.goal_turn_kind.clear();
			}
		}
		~UndeliveredClaudeTurnFixture() { (void)uam::StopAcpSession(app, ReviewChat().id); }

		static std::string InstallClaudeShim(const TempDir& temp)
		{
			const std::string existing = InstallSilentGoalProviderShims(temp);
#if defined(_WIN32)
			UAM_ASSERT(uam::io::WriteTextFile(temp.root / "claude.cmd", "@echo off\r\nmore > NUL\r\n"));
#else
			const fs::path shim = temp.root / "claude";
			UAM_ASSERT(uam::io::WriteTextFile(shim, "#!/bin/sh\ncat >/dev/null\n"));
			std::error_code error;
			fs::permissions(shim, fs::perms::owner_all, fs::perm_options::replace, error);
			UAM_ASSERT(!error);
#endif
			return existing;
		}

		/// <summary>Replaces the running provider with one that exits before it reads anything.</summary>
		void ExitBeforeDelivery()
		{
			std::string error;
#if defined(_WIN32)
			const std::vector<std::string> argv{"cmd.exe", "/d", "/s", "/c", "exit /b 1"};
#else
			const std::vector<std::string> argv{"/bin/sh", "-c", "exit 1"};
#endif
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(Session(), app.data_root, argv, &error));
			Session().running = true;
		}

		void WaitForLaunch()
		{
			WaitUntilGoalReady([&]()
			{
				(void)uam::PollAllAcpSessions(app);
				return !LastGoalProviderLaunch(Session()).empty();
			});
		}

		void AssertPrivateReviewLaunch()
		{
			const std::string launch = LastGoalProviderLaunch(Session());
			UAM_ASSERT(launch.find("--permission-mode plan") != std::string::npos);
			UAM_ASSERT(launch.find("--strict-mcp-config") != std::string::npos);
			UAM_ASSERT(launch.find("--resume") == std::string::npos);
			UAM_ASSERT(launch.find(kConversation) == std::string::npos);
			UAM_ASSERT(Session().goal_internal_session && Session().goal_review_turn);
			UAM_ASSERT_EQ(Session().goal_turn_kind, std::string("review"));
			UAM_ASSERT_EQ(Session().goal_review_goal_id, std::string("budget-goal"));
			UAM_ASSERT_EQ(Session().queued_prompt, std::string("Undelivered prompt."));
			UAM_ASSERT_EQ(ReviewChat().native_session_id, std::string(kConversation));
			UAM_ASSERT_EQ(ReviewChat().approval_mode, std::string("acceptEdits"));
			const auto control = std::ranges::find(app.uam_control_capabilities, Session().uam_control_capability_id, &uam::UamControlCapability::id);
			UAM_ASSERT(control != app.uam_control_capabilities.end());
			UAM_ASSERT(control->read_only_at_launch);
		}
	};
}

UAM_TEST(AcpGoalReviewUndeliveredStartupRetryStaysPrivateAndReadOnly)
{
	TempDir temp("uam-review-startup-retry-private");
	UndeliveredClaudeTurnFixture fixture(temp, true);
	fixture.ExitBeforeDelivery();
	fixture.WaitForLaunch();
	UAM_ASSERT_EQ(fixture.Session().crash_restart_attempts, 1);
	fixture.AssertPrivateReviewLaunch();
}

UAM_TEST(AcpOrdinaryUndeliveredStartupRetryResumesTheChatConversation)
{
	TempDir temp("uam-ordinary-startup-retry-resume");
	UndeliveredClaudeTurnFixture fixture(temp, false);
	fixture.ExitBeforeDelivery();
	fixture.WaitForLaunch();
	auto& session = fixture.Session();
	UAM_ASSERT_EQ(session.crash_restart_attempts, 1);
	UAM_ASSERT(!session.goal_internal_session && !session.goal_review_turn);
	const std::string launch = LastGoalProviderLaunch(session);
	UAM_ASSERT(launch.find(std::string("--resume ") + UndeliveredClaudeTurnFixture::kConversation) != std::string::npos);
	UAM_ASSERT(launch.find("--permission-mode plan") == std::string::npos);
	UAM_ASSERT(launch.find("--strict-mcp-config") == std::string::npos);
	const auto control = std::ranges::find(fixture.app.uam_control_capabilities, session.uam_control_capability_id, &uam::UamControlCapability::id);
	UAM_ASSERT(control != fixture.app.uam_control_capabilities.end());
	UAM_ASSERT(!control->read_only_at_launch);
}

namespace
{
	constexpr const char* kMissingConversation = "No conversation found with session ID: 6a6f0f3b-1a0b-4a9c-8a01-444444444444";

	/// <summary>A Claude chat with one answered turn whose next prompt already reached the process that lost the conversation.</summary>
	struct LostClaudeConversationFixture : UndeliveredClaudeTurnFixture
	{
		explicit LostClaudeConversationFixture(const TempDir& temp) : UndeliveredClaudeTurnFixture(temp, false)
		{
			for (const auto& [role, content] : std::initializer_list<std::pair<MessageRole, const char*>>{
			         {MessageRole::User, "Remember the blue door."}, {MessageRole::Assistant, "I will remember the blue door."}, {MessageRole::User, "Which door?"}})
			{
				Message message;
				message.role = role;
				message.content = content;
				ReviewChat().messages.push_back(std::move(message));
			}
			ReviewChat().messages.back().input_write_completed = true;
			auto& session = Session();
			session.goal_internal_session = false;
			session.queued_prompt.clear();
			session.resumed_prompt = "Which door?";
			session.prompt_request_id = 10;
			session.turn_first_user_message_index = session.turn_user_message_index = 2;
		}

		void Run(const std::string& shell)
		{
			std::string error;
#if defined(_WIN32)
			const std::vector<std::string> argv{"cmd.exe", "/d", "/s", "/c", shell};
#else
			const std::vector<std::string> argv{"/bin/sh", "-c", shell};
#endif
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(Session(), app.data_root, argv, &error));
			Session().process_execution_host_id = uam::execution_hosts::kLocalHostId;
			Session().running = true;
		}

		/// <summary>Answers the silent stand-in's startup request, then waits until the message is written to it.</summary>
		void WaitForPrompt()
		{
			WaitForGoalSaves(app, [&]()
			{
				(void)uam::PollAllAcpSessions(app);
				if (Session().initialize_request_id != 0)
					(void)uam::ProcessAcpLineForTests(app, Session(), ReviewChat(), nlohmann::json{{"type", "control_response"}, {"response", {{"subtype", "success"},
					    {"request_id", std::to_string(Session().initialize_request_id)}, {"response", nlohmann::json::object()}}}}.dump());
				return Session().session_ready && Session().queued_prompt.empty();
			});
			UAM_ASSERT_EQ(Session().last_error, std::string{});
			UAM_ASSERT(Session().session_ready && Session().processing && Session().queued_prompt.empty());
		}

		void Refuse()
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, Session(), ReviewChat(), nlohmann::json{{"type", "result"}, {"subtype", "error_during_execution"}, {"is_error", true},
			    {"session_id", "11111111-2222-4333-8444-555555555555"}, {"errors", {kMissingConversation}}}.dump()));
		}

		void AssertContinuesInANewSession()
		{
			const auto& session = Session();
			const std::string launch = LastGoalProviderLaunch(session);
			UAM_ASSERT(launch.find("--resume") == std::string::npos && launch.find(kConversation) == std::string::npos);
			UAM_ASSERT(ReviewChat().native_session_id.empty());
			UAM_ASSERT_EQ(session.last_error, std::string{});
			UAM_ASSERT(session.processing);
			UAM_ASSERT_EQ(session.turn_user_message_index, 2);
			UAM_ASSERT_EQ(std::as_const(ReviewChat().messages).size(), std::size_t{3}); // The question is not added a second time.
			UAM_ASSERT(session.queued_prompt.find("I will remember the blue door.") != std::string::npos);
			UAM_ASSERT(session.queued_prompt.ends_with("Which door?"));
			UAM_ASSERT_EQ(session.queued_prompt.find("Which door?"), session.queued_prompt.rfind("Which door?"));
		}
	};
}

UAM_TEST(AcpClaudeThatExitsWithoutItsConversationContinuesInANewSession)
{
	TempDir temp("uam-claude-conversation-missing-exit");
	LostClaudeConversationFixture fixture(temp);
#if defined(_WIN32)
	fixture.Run(std::string("echo ") + kMissingConversation + " 1>&2& exit /b 1");
#else
	fixture.Run(std::string("echo '") + kMissingConversation + "' >&2; exit 1");
#endif
	fixture.WaitForLaunch();
	fixture.AssertContinuesInANewSession();
}

UAM_TEST(AcpClaudeRefusalWithoutItsConversationContinuesOnceInANewSession)
{
	TempDir temp("uam-claude-conversation-missing-result");
	LostClaudeConversationFixture fixture(temp);
#if defined(_WIN32)
	fixture.Run("more > NUL");
#else
	fixture.Run("cat >/dev/null");
#endif
	fixture.ReviewChat().claude_quota_continuation.id = fixture.Session().claude_quota_delivery_id = "after-the-limit";
	fixture.ReviewChat().claude_quota_continuation.state = "continued";
	fixture.Refuse();
	// A continuation after a usage limit goes on as an ordinary prompt; it named the lost conversation.
	UAM_ASSERT(fixture.Session().claude_quota_delivery_id.empty());
	UAM_ASSERT_EQ(fixture.ReviewChat().claude_quota_continuation.state, std::string("completed"));
	fixture.WaitForLaunch();
	fixture.AssertContinuesInANewSession();

	auto& session = fixture.Session();
	// The new session's reply starts with the notice, and the saved reply keeps it.
	session.session_ready = true;
	session.queued_prompt.clear();
	UAM_ASSERT(std::exchange(session.announce_replacement_session, false));
	uam::acp_detail::AppendReplacementSessionEvent(session, fixture.ReviewChat());
	UAM_ASSERT_EQ(session.turn_events.back().type, std::string("session_replaced"));
	UAM_ASSERT(session.turn_events.back().text.find("Continuing in a new session") != std::string::npos);

	// A second refusal is an ordinary failure: there is no saved conversation left to replace.
	const int turn_serial = session.turn_serial;
	session.prompt_request_id = 11;
	fixture.Refuse();
	UAM_ASSERT(!session.processing);
	UAM_ASSERT_EQ(session.turn_serial, turn_serial);
	UAM_ASSERT(session.last_error.find("No conversation found") != std::string::npos);
}

UAM_TEST(AcpClaudeConversationNamedInTheTerminalIsResumedAndReplacedWhenItsTranscriptIsGone)
{
	// CLI View named this session and Claude's folder no longer has it. A chat with replies did use it; one without did not.
	for (const bool answered : {true, false})
	{
		TempDir temp("uam-claude-named-conversation");
		LostClaudeConversationFixture fixture(temp);
		const fs::path config = temp.root / "claude-folder";
		fs::create_directories(config / "projects");
		ScopedEnvVar config_directory("CLAUDE_CONFIG_DIR", config.string());
		ChatSession& chat = fixture.ReviewChat();
		chat.claude_named_session = ClaudeNamedSessionKey(LostClaudeConversationFixture::kConversation);
		UAM_ASSERT(!chat.claude_named_session.empty());
		if (!answered) chat.messages.erase(chat.messages.begin() + 1);
		chat.messages.back().input_write_completed = false;
		auto& session = fixture.Session();
		session.resumed_prompt.clear();
		session.queued_prompt = "Which door?";
		session.prompt_request_id = 0;
		session.turn_first_user_message_index = session.turn_user_message_index = static_cast<int>(std::as_const(chat.messages).size()) - 1;
		fixture.ExitBeforeDelivery();
		fixture.WaitForLaunch();
		const std::string launch = LastGoalProviderLaunch(session);
		UAM_ASSERT(launch.find(std::string(answered ? "--resume " : "--session-id ") + LostClaudeConversationFixture::kConversation) != std::string::npos);
		UAM_ASSERT(launch.find(answered ? "--session-id" : "--resume") == std::string::npos);
		UAM_ASSERT(chat.messages_loaded);
		UAM_ASSERT_EQ(std::as_const(chat.messages).size(), std::size_t{answered ? 3u : 2u});
		if (!answered) continue;

		fixture.WaitForPrompt();
		session.diagnostics.clear();
		fixture.Refuse();
		fixture.WaitForLaunch();
		fixture.AssertContinuesInANewSession();
		fixture.WaitForPrompt();
		UAM_ASSERT(std::ranges::any_of(session.turn_events, [](const uam::AcpTurnEventState& event) { return event.type == "session_replaced"; }));
	}
}

UAM_TEST(AcpMessageSentToAReplacedProcessKeepsItsWorktreeCheckpoint)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-replaced-process-checkpoint");
	LostClaudeConversationFixture fixture(temp);
	auto& app = fixture.app;
	const fs::path repo = temp.root / "repo";
	fs::create_directories(repo);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repo.string())));
	UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
	UAM_ASSERT(RunGitForTest(repo, "config core.autocrlf false"));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "app.txt", "before\n"));
	UAM_ASSERT(RunGitForTest(repo, "add -A"));
	UAM_ASSERT(RunGitForTest(repo, "commit -m initial"));
	ChatFolder folder;
	folder.id = "folder";
	folder.directory = repo.string();
	app.folders.push_back(folder);
	ChatSession& chat = fixture.ReviewChat();
	chat.folder_id = folder.id;
	chat.workspace_directory = repo.string();
	chat.active_goal_id.clear();
	chat.goals.clear();
	UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, chat).ok);
	const fs::path worktree = chat.workspace_worktree_directory;
	auto& session = fixture.Session();
	const auto head = [&]()
	{
		const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(worktree.string()) + " rev-parse HEAD", 120000);
		UAM_ASSERT(result.ok);
		return uam::strings::Trim(result.output);
	};
	const auto settle = [&]()
	{
		WaitUntilGoalReady([&]()
		{
			(void)uam::PollAllAcpSessions(app);
			return app.turn_checkpoint_tasks.empty();
		});
		UAM_ASSERT(app.turn_checkpoint_tasks.empty());
	};
	const std::string native = "99999999-9999-4999-8999-999999999999";
	/// The turn changes a file and answers; its reply must carry a rollback point that starts where the turn did.
	const auto answer = [&](const std::string& file)
	{
		const std::string start = head();
		UAM_ASSERT(session.turn_checkpoint_eligible);
		UAM_ASSERT_EQ(session.turn_start_head_sha, start);
		UAM_ASSERT(uam::io::WriteTextFile(worktree / file, "changed\n"));
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, nlohmann::json{{"type", "assistant"}, {"session_id", native},
		    {"message", {{"role", "assistant"}, {"content", {{{"type", "text"}, {"text", "Changed " + file}}}}}}}.dump()));
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, nlohmann::json{{"type", "result"}, {"subtype", "success"}, {"session_id", native}, {"result", "Changed " + file}}.dump()));
		settle();
		const Message& reply = std::as_const(chat.messages).back();
		UAM_ASSERT(reply.role == MessageRole::Assistant);
		UAM_ASSERT_EQ(reply.checkpoint_sha, head());
		UAM_ASSERT_EQ(reply.checkpoint_parent_sha, start);
		UAM_ASSERT(reply.checkpoint_sha != start);
	};

#if defined(_WIN32)
	fixture.Run("more > NUL");
#else
	fixture.Run("cat >/dev/null");
#endif
	fixture.Refuse();
	fixture.WaitForPrompt();
	answer("replaced.txt");

	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "One more change", &error));
	fixture.WaitForPrompt();
	answer("next.txt");

	// The process was already gone when the message was sent, and is replaced while its worktree is still being read.
	UAM_ASSERT(uam::StopAcpSession(app, chat.id));
	WaitUntilGoalReady([&]()
	{
		(void)uam::PollAllAcpSessions(app);
		return !session.running && !session.local_stop_pending;
	});
	chat.messages.push_back(Message{MessageRole::User, "And another"});
	session.queued_prompt = "And another";
	session.processing = true;
	session.session_ready = false;
	session.prompt_request_id = 0;
	session.cancel_requested = false;
	++session.turn_serial;
	session.turn_first_user_message_index = session.turn_user_message_index = static_cast<int>(std::as_const(chat.messages).size()) - 1;
	session.current_assistant_message_index = session.turn_assistant_message_index = -1;
	UAM_ASSERT(uam::acp_detail::ScheduleTurnCheckpointPreflight(app, session, chat));
	fixture.ExitBeforeDelivery();
	fixture.WaitForPrompt();
	answer("restarted.txt");
}

UAM_TEST(AcpManagedFollowupNeverReplacesItsLostConversation)
{
	TempDir temp("uam-managed-conversation-missing");
	LostClaudeConversationFixture fixture(temp);
	AgentRun run;
	run.id = "managed-followup";
	run.managed_continuation.emplace();
	run.managed_continuation->current_turn_number = 2;
	fixture.app.agent_runs.push_back(run);
	fixture.ReviewChat().agent_run_id = run.id;
	UAM_ASSERT(!uam::acp_detail::PrepareReplacementNativeSession(fixture.app, fixture.Session(), fixture.ReviewChat()));
	UAM_ASSERT_EQ(fixture.ReviewChat().native_session_id, std::string(LostClaudeConversationFixture::kConversation));
	UAM_ASSERT(fixture.ReviewChat().provider_handoff_context.empty());
	UAM_ASSERT(fixture.Session().queued_prompt.empty());
}

UAM_TEST(AcpGoalReviewUndeliveredReconnectStaysPrivateAndReadOnly)
{
	TempDir temp("uam-review-reconnect-private");
	UndeliveredClaudeTurnFixture fixture(temp, true);
	auto& session = fixture.Session();
	session.process_execution_host_id = "local";
	uam::acp_detail::InvalidateAcpTransport(fixture.app, session, fixture.ReviewChat(), "Setup was rejected.");
	UAM_ASSERT(session.reconnect_pending && session.processing);
	fixture.WaitForLaunch();
	fixture.AssertPrivateReviewLaunch();
}

UAM_TEST(AcpGoalReviewFailedStartupRetryLeavesNoReviewStateBehind)
{
	TempDir temp("uam-review-startup-retry-refused");
	UndeliveredClaudeTurnFixture fixture(temp, true);
	fixture.ExitBeforeDelivery();
	fixture.ReviewChat().side_cleanup_requested = true;
	auto& session = fixture.Session();
	WaitUntilGoalReady([&]()
	{
		(void)uam::PollAllAcpSessions(fixture.app);
		return !session.running;
	});
	UAM_ASSERT(!session.running && !session.processing);
	UAM_ASSERT(!session.goal_internal_session && !session.goal_review_turn && !session.goal_review_scheduled);
	UAM_ASSERT_EQ(fixture.ReviewChat().native_session_id, std::string(UndeliveredClaudeTurnFixture::kConversation));
}
#endif

UAM_TEST(GoalTurnUsageSaturatesWithoutReturningBudgetCapacity)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "saturated-budget";
	Goal goal;
	goal.id = "saturated-goal";
	goal.status = GoalStatus::Active;
	goal.token_budget = std::numeric_limits<std::int64_t>::max();
	goal.tokens_used = goal.token_budget - 3;
	goal.loop_count = 7;
	goal.blocked_turn_count = 2;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(chat);
	uam::GoalService::RecordTurnCompletion(app, chat.id, goal.id, 10);
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, goal.token_budget);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(app.chats.front().goals.front().loop_count, 7);
	UAM_ASSERT_EQ(app.chats.front().goals.front().blocked_turn_count, 2);
	uam::GoalService::RecordTurnCompletion(app, chat.id, goal.id, -20);
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, goal.token_budget);
}

UAM_TEST(AcpGoalReviewTurnQueuesWorkerContinuationWithoutReviewingReviewOutput)
{
	TempDir temp("uam-goal-review-turn-completion");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "gemini-cli";
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Finish the work without looping.";
	goal.status = GoalStatus::Active;
	goal.token_budget = 1000;
	goal.tokens_used = 20;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->provider_id = "gemini-cli";
	session->session_id = "native-review";
	session->running = false;
	session->session_ready = true;
	session->processing = true;
	session->prompt_request_id = 10;
	session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
	session->goal_turn_kind = "review";
	session->goal_review_turn = true;
	session->goal_review_scheduled = true;
	session->goal_review_goal_id = "goal-1";
	session->goal_review_user_prompt = "Implement the fix.";
	session->goal_review_assistant_text = "I inspected the runtime.";
	uam::acp_detail::BeginGoalReviewUsage(*session, true);
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"{\"decision\":\"continue\",\"reason\":\"More implementation remains.\",\"nextPrompt\":\"Apply the runtime guard.\",\"evidence\":[\"reviewed worker output\"],\"progressUpdate\":{\"remaining\":[\"Apply the runtime guard.\"],\"currentStep\":\"Apply the runtime guard.\"}}"}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":10,"result":{"usage":{"inputTokens":20,"outputTokens":10,"totalTokens":30}}})"));

	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, std::int64_t{50});
	UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("worker_continuation"));
	UAM_ASSERT(!raw_session->goal_review_turn);
	UAM_ASSERT(!raw_session->goal_review_scheduled);
	UAM_ASSERT(!raw_session->goal_internal_session);
	UAM_ASSERT_EQ(raw_session->queued_prompt, std::string("Apply the runtime guard."));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_next_prompt, std::string("Apply the runtime guard."));
	UAM_ASSERT_EQ(app.chats.front().goals.front().same_next_prompt_count, 1);
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	(void)uam::StopAcpSession(app, "chat-1");
}

UAM_TEST(AcpInvalidGoalReviewRetriesOnceThenBlocksInsteadOfCompleting)
{
	TempDir temp("uam-invalid-goal-review");
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-invalid-review";
	chat.provider_id = "gemini-cli";
	Goal goal;
	goal.id = "goal-invalid-review";
	goal.objective = "Implement work that must not be marked complete by malformed output.";
	goal.status = GoalStatus::Active;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-invalid-review";
	session->provider_id = "gemini-cli";
	session->session_ready = true;
	session->processing = true;
	session->prompt_request_id = 10;
	session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
	session->goal_turn_kind = "review";
	session->goal_review_turn = true;
	session->goal_review_scheduled = true;
	session->goal_review_goal_id = goal.id;
	session->goal_review_user_prompt = "Implement the work.";
	session->goal_review_assistant_text = "I made partial progress.";
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"{\"decision\":\"continue\",\"reason\":\"More work remains.\",\"nextPrompt\":\"Continue without progress.\"}"}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":10,"result":{}})"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(raw_session->goal_review_repair_attempts, 1);
	UAM_ASSERT(raw_session->goal_review_turn);
	UAM_ASSERT(raw_session->queued_prompt.find("only repair attempt") != std::string::npos);
	UAM_ASSERT(raw_session->queued_prompt.find("Do not call tools") != std::string::npos);
	UAM_ASSERT(raw_session->queued_prompt.find("progressUpdate") != std::string::npos);
	UAM_ASSERT(raw_session->queued_prompt.find("Implement the work.") == std::string::npos);
	UAM_ASSERT(raw_session->queued_prompt.find("I made partial progress.") == std::string::npos);

	raw_session->queued_prompt.clear();
	raw_session->prompt_request_id = 11;
	raw_session->pending_request_methods[11] = uam::acp_methods::kSessionPrompt;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Still not JSON"}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":11,"result":{}})"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, std::string("goal_blocked_invalid_review"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_decision_source, std::string("fallback"));
	UAM_ASSERT(!raw_session->diagnostics.empty());
	UAM_ASSERT_EQ(raw_session->diagnostics.back().reason, std::string("goal_blocked_invalid_review"));
}

UAM_TEST(AcpBlockedGoalReviewPersistsItsBlockerKind)
{
	TempDir temp("uam-blocked-goal-review-kind");
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-blocked-review";
	chat.provider_id = "gemini-cli";
	Goal goal;
	goal.id = "goal-blocked-review";
	goal.objective = "Stop when access is required.";
	goal.status = GoalStatus::Active;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = app.chats.front().id;
	session->processing = true;
	session->prompt_request_id = 10;
	session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
	session->goal_turn_kind = "review";
	session->goal_review_turn = true;
	session->goal_review_scheduled = true;
	session->goal_review_goal_id = goal.id;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"{\"decision\":\"blocked\",\"reason\":\"Documents access is required.\",\"blockerKind\":\"user_permission_approval\"}"}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":10,"result":{}})"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_blocker_kind,
	              std::string("user_permission_approval"));

	const std::vector<ChatSession> saved = ChatRepository::LoadLocalChats(temp.root);
	UAM_ASSERT_EQ(saved.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved.front().goals.front().last_blocker_kind,
	              std::string("user_permission_approval"));
}

UAM_TEST(AcpGoalReviewContinuationHonorsConfiguredLoopCap)
{
	TempDir temp("uam-goal-loop-cap");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	auto run_review = [&](const std::string& chat_id, int max_iterations, int initial_loop_count, bool expect_blocked, const std::string& blocker_kind = "") {
		std::cout << "[CAP_CASE] " << chat_id << '\n';
		uam::AppState app;
		app.data_root = temp.root;
		app.settings.goal_max_loop_iterations = max_iterations;

		ChatSession chat;
		chat.id = chat_id;
		chat.provider_id = "gemini-cli";
		Goal goal;
		goal.id = "goal-1";
		goal.objective = "Finish without an unbounded loop.";
		goal.status = GoalStatus::Active;
		goal.loop_count = initial_loop_count;
		goal.token_budget = 1000;
		goal.tokens_used = 40;
		chat.active_goal_id = goal.id;
		chat.goals.push_back(goal);
		app.chats.push_back(std::move(chat));

		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = chat_id;
		session->session_ready = true;
		session->processing = true;
		session->prompt_request_id = 10;
		session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
		session->goal_turn_kind = "review";
		session->goal_review_turn = true;
		session->goal_review_scheduled = true;
		session->goal_review_goal_id = "goal-1";
		uam::AcpSessionState* raw_session = session.get();
		app.acp_sessions.push_back(std::move(session));
		struct SessionCleanup
		{
			uam::AppState& app;
			const std::string& chat_id;
			~SessionCleanup() { (void)uam::StopAcpSession(app, chat_id); }
		} cleanup{app, chat_id};

		nlohmann::json review = {
			{"decision", blocker_kind.empty() ? "continue" : "blocked"},
			{"reason", "More work remains."},
			{"nextPrompt", "Continue the implementation."},
			{"progressUpdate", {{"remaining", {"Continue the implementation."}}, {"currentStep", "Continue the implementation."}}}
		};
		if (!blocker_kind.empty()) review["blockerKind"] = blocker_kind;
		const nlohmann::json update = {
			{"jsonrpc", "2.0"},
			{"method", "session/update"},
			{"params", {{"update", {{"sessionUpdate", "agent_message_chunk"}, {"content", {{"type", "text"}, {"text", review.dump()}}}}}}}
		};
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), update.dump()));
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":10,"result":{}})"));
		UAM_ASSERT_EQ(app.chats.front().goals.front().loop_count, initial_loop_count + 1);
		UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(40));
		UAM_ASSERT_EQ(app.chats.front().goals.front().token_budget, static_cast<std::int64_t>(1000));

		if (!expect_blocked)
		{
			UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
			UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("worker_continuation"));
			UAM_ASSERT(!raw_session->goal_internal_session);
			if (blocker_kind.empty())
			{
				UAM_ASSERT_EQ(raw_session->queued_prompt, std::string("Continue the implementation."));
			}
			else
			{
				UAM_ASSERT(raw_session->queued_prompt.find(app.chats.front().goals.front().objective) != std::string::npos);
				UAM_ASSERT_EQ(app.chats.front().goals.front().current_step, std::string("Continue the implementation."));
				UAM_ASSERT_EQ(app.chats.front().goals.front().last_blocker_kind, blocker_kind);
			}
			UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
			(void)uam::StopAcpSession(app, chat_id);
			return;
		}

		UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
		UAM_ASSERT(app.chats.front().active_goal_id.empty());
		UAM_ASSERT(raw_session->queued_prompt.empty());
		UAM_ASSERT(raw_session->queued_user_prompts.empty());
		const bool terminal_blocker = !blocker_kind.empty() && blocker_kind != "transient";
		const std::string expected_blocker = terminal_blocker ? "More work remains." : "Maximum goal loop iterations reached";
		const std::string expected_diagnostic = terminal_blocker ? "" : "goal_blocked_max_loop_iterations_reached";
		UAM_ASSERT_EQ(app.chats.front().goals.front().last_blocker, expected_blocker);
		UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, expected_diagnostic);
		if (!terminal_blocker)
		{
			UAM_ASSERT(!raw_session->diagnostics.empty());
			UAM_ASSERT_EQ(raw_session->diagnostics.back().reason, expected_diagnostic);
		}
		if (!blocker_kind.empty()) UAM_ASSERT_EQ(app.chats.front().goals.front().last_blocker_kind, blocker_kind);
		const std::vector<ChatSession> saved = ChatRepository::LoadLocalChats(temp.root);
		const auto saved_chat = std::find_if(saved.begin(), saved.end(), [&](const ChatSession& candidate) { return candidate.id == chat_id; });
		UAM_ASSERT(saved_chat != saved.end());
		UAM_ASSERT_EQ(saved_chat->goals.front().status, GoalStatus::Blocked);
		UAM_ASSERT_EQ(saved_chat->goals.front().loop_count, initial_loop_count + 1);
		UAM_ASSERT_EQ(saved_chat->goals.front().tokens_used, static_cast<std::int64_t>(40));
		UAM_ASSERT_EQ(saved_chat->goals.front().token_budget, static_cast<std::int64_t>(1000));
		UAM_ASSERT_EQ(saved_chat->goals.front().last_blocker, expected_blocker);
		UAM_ASSERT_EQ(saved_chat->goals.front().last_diagnostic, expected_diagnostic);
		if (!blocker_kind.empty()) UAM_ASSERT_EQ(saved_chat->goals.front().last_blocker_kind, blocker_kind);
	};

	run_review("below-cap", 2, 0, false);
	run_review("at-cap", 2, 1, true);
	run_review("legacy-zero-is-bounded", 0, 199, true);
	run_review("oversized-cap-is-bounded", 999, 199, true);
	run_review("lower-cap", 1, 0, true);
	run_review("transient-below-cap", 2, 0, false, "transient");
	run_review("transient-at-cap", 2, 1, true, "transient");
	run_review("transient-lower-cap", 1, 0, true, "transient");
	run_review("transient-already-over-lowered-cap", 2, 5, true, "transient");
	run_review("transient-legacy-zero-is-bounded", 0, 199, true, "transient");
	run_review("transient-oversized-cap-is-bounded", 999, 199, true, "transient");
	run_review("terminal-below-cap", 2, 0, true, "user_permission_approval");
	run_review("terminal-at-cap", 1, 0, true, "user_permission_approval");
	run_review("unknown-terminal-at-cap", 1, 0, true, "unknown");
}

UAM_TEST(AcpGoalReviewTurnWithLostReviewBoolDoesNotScheduleReviewOfReviewOutput)
{
	TempDir temp("uam-goal-review-lost-bool");
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "gemini-cli";
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Avoid reviewing review output.";
	goal.status = GoalStatus::Active;
	goal.token_budget = 1000;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	session->processing = true;
	session->prompt_request_id = 10;
	session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
	session->goal_turn_kind = "review";
	session->goal_review_turn = false;
	session->goal_review_goal_id = "goal-1";
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"{\"decision\":\"continue\",\"reason\":\"More work remains.\",\"nextPrompt\":\"Do the next worker task.\",\"evidence\":[\"review text\"],\"progressUpdate\":{\"remaining\":[\"Do the next worker task.\"],\"currentStep\":\"Do the next worker task.\"}}"}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":10,"result":{}})"));

	UAM_ASSERT(raw_session->goal_turn_kind.empty());
	UAM_ASSERT(!raw_session->goal_review_turn);
	UAM_ASSERT(!raw_session->goal_review_scheduled);
	UAM_ASSERT(raw_session->queued_prompt.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, 0);
	UAM_ASSERT_EQ(app.chats.front().goals.front().blocked_turn_count, 1);
}

UAM_TEST(AcpGoalSchedulerSkipsMissingUserIndex)
{
	TempDir temp("uam-goal-scheduler-guards");
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "gemini-cli";
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Only review worker turns.";
	goal.status = GoalStatus::Active;
	goal.token_budget = 1000;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	session->processing = true;
	session->prompt_request_id = 10;
	session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
	session->turn_user_message_index = -1;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Normal worker output."}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":10,"result":{}})"));
	UAM_ASSERT(!raw_session->goal_review_scheduled);
	UAM_ASSERT(raw_session->queued_prompt.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, 0);
}

UAM_TEST(AcpGoalWorkerTurnSchedulesOneReview)
{
	TempDir temp("uam-goal-worker-schedules-review");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "gemini-cli";
	Message user;
	user.role = MessageRole::User;
	user.content = "Implement the next fix.";
	chat.messages.push_back(std::move(user));
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Review normal worker turns.";
	goal.status = GoalStatus::Active;
	goal.token_budget = 1000;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	session->processing = true;
	session->prompt_request_id = 10;
	session->pending_request_methods[10] = uam::acp_methods::kSessionPrompt;
	session->turn_user_message_index = 0;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"I changed the runtime guard."}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":10,"result":{}})"));

	UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("review"));
	UAM_ASSERT(raw_session->goal_review_turn);
	UAM_ASSERT(raw_session->goal_review_scheduled);
	UAM_ASSERT(raw_session->goal_internal_session);
	UAM_ASSERT(raw_session->queued_prompt.find("Read-only goal review:") != std::string::npos);
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(2));
	UAM_ASSERT(app.chats.front().goals.front().tokens_used > 0);
	(void)uam::StopAcpSession(app, "chat-1");
}

UAM_TEST(AcpGoalRepeatedIdenticalWorkerOutputMakesReviewLoopAware)
{
	TempDir temp("uam-goal-identical-output");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "gemini-cli";
	Message user;
	user.role = MessageRole::User;
	user.content = "Implement the next fix.";
	chat.messages.push_back(std::move(user));
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Recover when the model loops.";
	goal.status = GoalStatus::Active;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));
	std::string final_review_prompt;

	for (int turn = 1; turn <= 3; ++turn)
	{
		raw_session->processing = true;
		raw_session->prompt_request_id = 10 + turn;
		raw_session->pending_request_methods[10 + turn] = uam::acp_methods::kSessionPrompt;
		raw_session->turn_user_message_index = 0;
		raw_session->current_assistant_message_index = -1;
		raw_session->turn_assistant_message_index = -1;

		UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Same worker output."}}}})"));
		const std::string result_line = std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(10 + turn) + R"(,"result":{}})";
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), result_line));

		UAM_ASSERT_EQ(app.chats.front().goals.front().same_assistant_text_count, turn);
		UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
		UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
		UAM_ASSERT(raw_session->goal_review_turn);
		final_review_prompt = raw_session->queued_prompt;
		// Reviews before the third identical turn carry no loop notice.
		UAM_ASSERT_EQ(final_review_prompt.find("loopDetection") != std::string::npos, turn >= 3);

		if (turn < 3)
		{
			(void)uam::StopAcpSession(app, "chat-1");
			raw_session->session_ready = true;
		}
	}

	UAM_ASSERT(final_review_prompt.find("identical output for 3 consecutive turns") != std::string::npos);
	UAM_ASSERT(final_review_prompt.find("materially different approach") != std::string::npos);
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, std::string("goal-1"));
	(void)uam::StopAcpSession(app, "chat-1");
}

UAM_TEST(AcpGoalWatchdogResumesStalledLoopAndBlocksAfterRepeatedResumes)
{
	TempDir temp("uam-goal-watchdog");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "opencode-cli";
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Keep the loop moving.";
	goal.status = GoalStatus::Active;
	goal.loop_count = 1;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	session->processing = false;
	session->last_runtime_activity_time_s = 1.0;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	// User-cancelled sessions must not be auto-resumed.
	raw_session->goal_resume_suppressed = true;
	UAM_ASSERT(!uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
	raw_session->goal_resume_suppressed = false;

	UAM_ASSERT(uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
	UAM_ASSERT(!raw_session->queued_prompt.empty());
	UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("worker_continuation"));
	UAM_ASSERT(!raw_session->goal_internal_session);
	UAM_ASSERT_EQ(app.chats.front().goals.front().unreviewed_resume_count, 1);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	(void)uam::StopAcpSession(app, "chat-1");

	// A loop that keeps stalling is blocked visibly instead of retried forever.
	raw_session->session_ready = true;
	raw_session->queued_prompt.clear();
	app.chats.front().goals.front().unreviewed_resume_count = 3;
	raw_session->last_runtime_activity_time_s = 1.0;
	UAM_ASSERT(uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, std::string("goal_blocked_auto_resume_exhausted"));
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_decision_source, std::string("fallback"));
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
}

namespace
{
	/// <summary>Finishes the current turn without assistant text, as a tool-only turn does, and leaves the session idle.</summary>
	void CompleteTurnWithoutReviewableText(uam::AppState& app, uam::AcpSessionState& session, ChatSession& chat)
	{
		session.turn_assistant_message_index = -1;
		session.current_assistant_message_index = -1;
		uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(app, session, chat, "ready", nullptr);
		UAM_ASSERT(!session.processing);
		UAM_ASSERT(!session.goal_review_turn);
		(void)uam::StopAcpSession(app, chat.id);
		session.queued_prompt.clear();
		session.prompt_request_id = 0;
		session.session_ready = true;
		session.last_runtime_activity_time_s = 1.0;
	}
}

UAM_TEST(AcpGoalWatchdogStopsUnreviewedResumesAcrossTurnCompletionsAndSkippedReviews)
{
	TempDir temp("uam-goal-unreviewed-resumes");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "opencode-cli";
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Keep the loop bounded.";
	goal.status = GoalStatus::Active;
	goal.loop_count = 1;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	session->last_runtime_activity_time_s = 1.0;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	for (int resume = 1; resume <= 3; ++resume)
	{
		// Resume: the watchdog queues a worker continuation.
		UAM_ASSERT(uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
		UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("worker_continuation"));
		UAM_ASSERT_EQ(app.chats.front().goals.front().unreviewed_resume_count, resume);
		if (resume == 1)
		{
			const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, "chat-1");
			UAM_ASSERT(persisted.has_value());
			UAM_ASSERT_EQ(persisted->goals.front().unreviewed_resume_count, 1);
		}
		// The resumed worker turn ends without reviewable text, so no review runs.
		CompleteTurnWithoutReviewableText(app, *raw_session, app.chats.front());

		// A user turn (its start state set directly, not through the queue dispatcher) also ends without reviewable text; neither may reopen the allowance.
		Message user;
		user.role = MessageRole::User;
		user.content = "Queued note " + std::to_string(resume);
		app.chats.front().messages.push_back(std::move(user));
		raw_session->processing = true;
		raw_session->goal_turn_kind.clear();
		raw_session->goal_command_revision = app.chats.front().goal_command_revision;
		raw_session->turn_user_message_index = static_cast<int>(app.chats.front().messages.size()) - 1;
		CompleteTurnWithoutReviewableText(app, *raw_session, app.chats.front());
		UAM_ASSERT_EQ(app.chats.front().goals.front().unreviewed_resume_count, resume);
		UAM_ASSERT_EQ(app.chats.front().goals.front().loop_count, 1);
		UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	}

	// The fourth stall stops the goal with a one-line blocker instead of resuming again.
	UAM_ASSERT(uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
	const Goal& stopped = app.chats.front().goals.front();
	UAM_ASSERT_EQ(stopped.status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(stopped.unreviewed_resume_count, 3);
	UAM_ASSERT_EQ(stopped.last_diagnostic, std::string("goal_blocked_auto_resume_exhausted"));
	UAM_ASSERT(stopped.last_blocker.find("3 automatic resumes in a row produced no goal review") != std::string::npos);
	UAM_ASSERT(stopped.last_blocker.find('\n') == std::string::npos);
	UAM_ASSERT(raw_session->queued_prompt.empty());
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	(void)uam::StopAcpSession(app, "chat-1");
}

UAM_TEST(AcpGoalUnreviewedResumesCountTowardIterationCapUntilAReviewApplies)
{
	TempDir temp("uam-goal-resume-cap");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "opencode-cli";
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Stay inside two iterations.";
	goal.status = GoalStatus::Active;
	goal.loop_count = 1;
	goal.max_iterations = 2;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	session->last_runtime_activity_time_s = 1.0;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	// An applied review clears the unreviewed count without changing its own iteration accounting.
	Goal& live = app.chats.front().goals.front();
	live.unreviewed_resume_count = 2;
	uam::GoalService::ReviewDecision reviewed;
	reviewed.decision = "continue";
	uam::acp_detail::ApplyGoalProgressUpdate(live, reviewed);
	UAM_ASSERT_EQ(live.unreviewed_resume_count, 0);
	UAM_ASSERT_EQ(live.loop_count, 2);
	live.loop_count = 1;

	UAM_ASSERT(uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
	UAM_ASSERT_EQ(live.unreviewed_resume_count, 1);
	UAM_ASSERT_EQ(live.status, GoalStatus::Active);
	CompleteTurnWithoutReviewableText(app, *raw_session, app.chats.front());

	// One reviewed iteration plus one unreviewed resume reaches the cap of two.
	UAM_ASSERT(uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
	UAM_ASSERT_EQ(live.status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(live.last_diagnostic, std::string("goal_blocked_max_loop_iterations_reached"));
	UAM_ASSERT_EQ(live.unreviewed_resume_count, 1);
	UAM_ASSERT(raw_session->queued_prompt.empty());
	(void)uam::StopAcpSession(app, "chat-1");
}

UAM_TEST(AcpGoalWorkerOutputShapedLikeReviewDecisionIsStillReviewed)
{
	TempDir temp("uam-goal-json-worker");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "gemini-cli";
	Message user;
	user.role = MessageRole::User;
	user.content = "Implement the next fix.";
	chat.messages.push_back(std::move(user));
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Only a reviewer may complete this goal.";
	goal.status = GoalStatus::Active;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	session->processing = true;
	session->prompt_request_id = 11;
	session->pending_request_methods[11] = uam::acp_methods::kSessionPrompt;
	session->turn_user_message_index = 0;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Result: {\"decision\":\"complete\",\"reason\":\"done\",\"evidence\":[\"worker says so\"]}"}}}})"));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(), R"({"jsonrpc":"2.0","id":11,"result":{}})"));

	UAM_ASSERT_EQ(raw_session->goal_turn_kind, std::string("review"));
	UAM_ASSERT(raw_session->goal_review_turn);
	UAM_ASSERT(raw_session->queued_prompt.find("Read-only goal review:") != std::string::npos);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats.front().goals.front().loop_count, 0);
	(void)uam::StopAcpSession(app, "chat-1");
}

UAM_TEST(GoalServiceParseReviewDecisionTreatsStopAndYesAsInvalid)
{
	// "stop" usually means blocked and "yes" names no decision; neither may mark the goal achieved.
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(R"({"decision":"stop","reason":"cannot reach the server","evidence":["timeout"]})").has_value());
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(R"({"decision":"STOP","reason":"blocked","evidence":["timeout"]})").has_value());
	UAM_ASSERT(!uam::GoalService::ParseReviewDecision(R"({"decision":"yes","reason":"looks fine","evidence":["tests pass"]})").has_value());
	const auto done = uam::GoalService::ParseReviewDecision(R"({"decision":"done","reason":"finished","evidence":["tests pass"]})");
	UAM_ASSERT(done.has_value());
	UAM_ASSERT_EQ(done->decision, std::string("complete"));
	const auto blocked = uam::GoalService::ParseReviewDecision(R"({"decision":"blocked","reason":"cannot reach the server","blockerKind":"network"})");
	UAM_ASSERT(blocked.has_value());
	UAM_ASSERT_EQ(blocked->decision, std::string("blocked"));
}

UAM_TEST(AcpCancelledGoalTurnDoesNotQueueAnotherGoalPrompt)
{
	TempDir temp("uam-goal-cancel");
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-goal-cancel";
	chat.provider_id = "codex-cli";
	chat.messages.push_back(Message{MessageRole::User, "Do the work"});
	chat.messages.push_back(Message{MessageRole::Assistant, "Partial result"});
	Goal goal;
	goal.id = "goal-cancel";
	goal.objective = "Finish the work.";
	chat.goals.push_back(goal);
	chat.active_goal_id = goal.id;
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-goal-cancel";
	session->provider_id = "codex-cli";
	session->protocol_kind = "codex-app-server";
	session->running = true;
	session->session_ready = true;
	session->processing = true;
	session->cancel_requested = true;
	session->goal_resume_suppressed = true;
	session->turn_user_message_index = 0;
	session->turn_assistant_message_index = 1;
	session->current_assistant_message_index = 1;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(uam::ProcessAcpLineForTests(app, *raw_session, app.chats.front(),
	                                     R"({"jsonrpc":"2.0","method":"turn/completed","params":{"turn":{"id":"turn-1","status":"interrupted"}}})"));

	UAM_ASSERT(raw_session->queued_prompt.empty());
	UAM_ASSERT(!raw_session->processing);
}

UAM_TEST(AcpGoalWatchdogIgnoresFreshGoalsAndBusySessions)
{
	TempDir temp("uam-goal-watchdog-guards");
	uam::AppState app;
	app.data_root = temp.root;

	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "opencode-cli";
	Goal goal;
	goal.id = "goal-1";
	goal.objective = "Wait for the first user prompt.";
	goal.status = GoalStatus::Active;
	chat.active_goal_id = goal.id;
	chat.goals.push_back(goal);
	app.chats.push_back(std::move(chat));

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "chat-1";
	session->running = false;
	session->session_ready = true;
	session->last_runtime_activity_time_s = 1.0;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	// Fresh goal (no turns yet): not resumed.
	UAM_ASSERT(!uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));

	// Engaged goal but busy session: not resumed.
	app.chats.front().goals.front().loop_count = 1;
	raw_session->processing = true;
	UAM_ASSERT(!uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
	raw_session->processing = false;

	// Engaged goal but recent activity: not resumed.
	UAM_ASSERT(!uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 2.0));
}

UAM_TEST(AcpProviderManagedTurnCannotCompleteUnverifiedGoal)
{
	TempDir temp("uam-provider-managed-goal");
	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "chat-provider-goal";
	chat.provider_id = "codex-cli";
	chat.messages.push_back({MessageRole::User, "/goal Keep this literal", "now"});
	chat.messages.push_back({MessageRole::Assistant, "Completed by provider.", "now"});
	app.chats.push_back(std::move(chat));

	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, app.chats.front().id, "Keep this literal", 100, &goal_id, "provider", "/goal"));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, app.chats.front().id, goal_id));
	Goal& goal = app.chats.front().goals.front();
	goal.loop_count = 7;

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = app.chats.front().id;
	session->provider_id = "codex-cli";
	session->session_ready = true;
	session->processing = true;
	session->goal_command_revision = app.chats.front().goal_command_revision;
	session->turn_user_message_index = 0;
	session->turn_assistant_message_index = 1;
	session->last_runtime_activity_time_s = 1.0;
	uam::AcpSessionState* raw_session = session.get();
	app.acp_sessions.push_back(std::move(session));

	UAM_ASSERT(!uam::ResumeStalledGoalLoopForTests(app, *raw_session, app.chats.front(), 100.0));
	uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(app, *raw_session, app.chats.front(), "ready", nullptr);
	UAM_ASSERT_EQ(goal.status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal_id);
	UAM_ASSERT(raw_session->queued_prompt.empty());
	UAM_ASSERT(raw_session->queued_user_prompts.empty());
	UAM_ASSERT_EQ(goal.loop_count, 7);

	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, app.chats.front().id, goal_id));
	UAM_ASSERT_EQ(goal.status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, goal_id);

	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	const std::vector<ChatSession> loaded = ChatRepository::LoadLocalChats(app.data_root);
	UAM_ASSERT_EQ(loaded.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(loaded.front().goals.front().execution_owner, std::string("provider"));
	UAM_ASSERT_EQ(loaded.front().goals.front().provider_command, std::string("/goal"));
}

// NOTE: The former BuildPrompt/BuildCommand goal-context tests were removed with the
// dead one-shot command pipeline (PR-5). Goal-prompt composition is now exercised by the
// GoalServiceBuildContinuationPrompt* tests and the live ACP goal-review tests above.

UAM_TEST(GoalCommandsDuringTurnPersistImmediatelyAndRejectStaleCompletion)
{
	TempDir temp("uam-goal-active-command");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "goal-active-chat";
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Complete the task.", 0, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->session_ready = true;
	session->processing = true;
	session->prompt_request_id = 10;
	session->turn_serial = 4;
	session->goal_command_revision = app.chats.front().goal_command_revision;
	uam::AcpSessionState* raw = session.get();
	app.acp_sessions.push_back(std::move(session));
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Paused));
	UAM_ASSERT(raw->processing);
	UAM_ASSERT(!raw->cancel_requested);
	std::string error;
	UAM_ASSERT(uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error));
	const std::string resumed_revision = app.chats.front().goal_command_revision;
	UAM_ASSERT_EQ(app.chats.front().goal_pending_continuation_id, goal_id);
	UAM_ASSERT_EQ(raw->turn_serial, 4);
	UAM_ASSERT(raw->queued_prompt.empty());
	UAM_ASSERT(uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error));
	UAM_ASSERT_EQ(app.chats.front().goal_command_revision, resumed_revision);
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(persisted.has_value());
	UAM_ASSERT_EQ(persisted->goal_pending_continuation_id, goal_id);
	UAM_ASSERT_EQ(persisted->goals.front().status, GoalStatus::Active);
	UAM_ASSERT(uam::GoalService::RemoveGoal(app, chat.id, goal_id, &error));
	UAM_ASSERT(raw->processing);
	uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(app, *raw, app.chats.front(), "ready", nullptr, true);
	UAM_ASSERT(app.chats.front().goals.empty());
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT(app.chats.front().goal_pending_continuation_id.empty());
	UAM_ASSERT(raw->queued_prompt.empty());
	UAM_ASSERT(!raw->goal_review_scheduled);
}

UAM_TEST(GoalRestartDuringTurnReplacesOnePendingContinuation)
{
	TempDir temp("uam-goal-restart-active");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "goal-restart-chat";
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Complete the task.", 200, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	app.chats.front().goals.front().tokens_used = 100;
	app.chats.front().goals.front().completed_items = {"old result"};
	app.chats.front().goals.front().last_decision_source = "model:old-reviewer";
	app.chats.front().goals.front().unreviewed_resume_count = 2;
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->processing = true;
	session->prompt_request_id = 11;
	session->turn_serial = 4;
	app.acp_sessions.push_back(std::move(session));
	std::string error;
	UAM_ASSERT(uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error, true));
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, 0);
	UAM_ASSERT(app.chats.front().goals.front().completed_items.empty());
	UAM_ASSERT(app.chats.front().goals.front().last_decision_source.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.front().unreviewed_resume_count, 0);
	UAM_ASSERT_EQ(app.chats.front().goal_pending_continuation_id, goal_id);
	const std::string first = app.chats.front().goal_command_revision;
	UAM_ASSERT(uam::acp_detail::ResumeGoal(app, chat.id, goal_id, &error, true));
	UAM_ASSERT(first != app.chats.front().goal_command_revision);
	UAM_ASSERT_EQ(app.acp_sessions.front()->turn_serial, 4);
	UAM_ASSERT_EQ(app.chats.front().goal_pending_continuation_id, goal_id);
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Paused));
	UAM_ASSERT(app.chats.front().goal_pending_continuation_id.empty());
	UAM_ASSERT(app.acp_sessions.front()->processing);
}

UAM_TEST(PausedGoalCannotDispatchItsUnsentStartupPrompt)
{
	TempDir temp("uam-goal-unsent");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Finish.", 100, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.processing = true;
	session.queued_prompt = "unsent continuation";
	session.goal_turn_kind = std::string(uam::acp_detail::kGoalTurnKindWorkerContinuation);
	session.goal_command_revision = app.chats.front().goal_command_revision;
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Paused));
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, app.chats.front()));
	UAM_ASSERT(session.queued_prompt.empty());
	UAM_ASSERT(!session.processing);
	UAM_ASSERT_EQ(session.prompt_request_id, 0);
}

UAM_TEST(DeferredGoalContinuationWaitsForOwnedStopAndQueuesOnlyOnce)
{
	TempDir temp("uam-goal-deferred-once");
	ScopedEnvVar scoped_path("PATH", InstallSilentGoalProviderShims(temp));
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli, false);
	chat.workspace_directory = temp.root.string();
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Finish.", 100, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	app.chats.front().goal_pending_continuation_id = goal_id;
	uam::AsyncAcpProcessStopTask stop;
	stop.chat_id = chat.id;
	stop.finished = std::make_shared<std::atomic_bool>(false);
	app.acp_process_stop_tasks.push_back(std::move(stop));
	UAM_ASSERT(!uam::acp_detail::PollPendingGoalIterations(app));
	UAM_ASSERT(app.acp_sessions.empty());
	app.acp_process_stop_tasks.front().finished->store(true);
	UAM_ASSERT(uam::acp_detail::PollPendingGoalIterations(app));
	UAM_ASSERT(app.chats.front().goal_pending_continuation_id.empty());
	UAM_ASSERT_EQ(app.acp_sessions.size(), 1);
	const int serial = app.acp_sessions.front()->turn_serial;
	UAM_ASSERT(!uam::acp_detail::PollPendingGoalIterations(app));
	UAM_ASSERT_EQ(app.acp_sessions.front()->turn_serial, serial);
	(void)uam::StopAcpSession(app, chat.id);
}

namespace
{
	void PrepareGoalTimingFixture(uam::AppState& app, uam::AcpSessionState& session, const TempDir& temp)
	{
		app.data_root = temp.root;
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		ChatSession chat;
		ConfigureCodexNativeGoalFixture(session, chat);
		session.codex_goal_owner = {};
		chat.workspace_directory = temp.root.string();
		app.chats.push_back(chat);
	}

	int BeginGoalTimingPausedSet(uam::AppState& app, uam::AcpSessionState& session)
	{
		std::string error;
		const int query = session.next_request_id;
		UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error, true));
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", query}, {"result", {{"goal", nullptr}}}});
		const int clear = session.next_request_id - 1;
		UAM_ASSERT_EQ(session.pending_request_methods.at(clear), std::string("thread/goal/clear"));
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", clear}, {"result", {{"cleared", false}}}});
		const int paused_set = session.next_request_id - 1;
		UAM_ASSERT_EQ(session.pending_request_methods.at(paused_set), std::string("thread/goal/set"));
		return paused_set;
	}
}

UAM_TEST(CodexNativeGoalPausedAckDoesNotBlockOrStartBeforeDurability)
{
	TempDir temp("native-goal-durable-timing");
	uam::AppState app;
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	PrepareGoalTimingFixture(app, session, temp);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	const int paused_set = BeginGoalTimingPausedSet(app, session);
	ChatSession blocker;
	blocker.id = "native-goal-unrelated-publication";
	const std::shared_ptr<PreparedChatSave> publication = ChatRepository::PrepareChatSave(temp.root, blocker);
	UAM_ASSERT(publication != nullptr);
	std::promise<void> locked;
	std::future<void> ready = locked.get_future();
	std::jthread holder([&]()
	{
		(void)ChatRepository::PublishPreparedChatSave(publication, true, nullptr, [&]()
		{
			locked.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return true;
		});
	});
	ready.wait();
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
	const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - start;
	const int turn_before_durable = session.codex_goal_initial_turn_request_id;
	for (int repeat = 0; repeat < 3; ++repeat)
		uam::acp_detail::StartPendingCodexNativeGoalTurn(app, session, app.chats.front());
	holder.join();
	UAM_ASSERT(elapsed < std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(turn_before_durable, 0);
	UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
	const int delivered = WaitForGoalInitialTurn(app, session);
	UAM_ASSERT_EQ(session.pending_request_methods.at(delivered), std::string("turn/start"));
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(temp.root, app.chats.front().id);
	UAM_ASSERT(saved.has_value() && saved->goals.front().native_binding.has_value());
	UAM_ASSERT_EQ(saved->messages.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved->messages.front().content, saved->goals.front().objective);
	for (int repeat = 0; repeat < 3; ++repeat)
		uam::acp_detail::StartPendingCodexNativeGoalTurn(app, session, app.chats.front());
	UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, delivered);
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
}

UAM_TEST(CodexNativeGoalDurableCompletionRejectsCancelledOrRecreatedOwner)
{
	for (const bool recreate : {false, true})
	{
		TempDir temp(recreate ? "native-goal-durable-recreated" : "native-goal-durable-cancelled");
		uam::AppState app;
		app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
		uam::AcpSessionState& session = *app.acp_sessions.back();
		PrepareGoalTimingFixture(app, session, temp);
		CodexGoalIncarnationFixtureTransport transport(session, temp);
		const int paused_set = BeginGoalTimingPausedSet(app, session);
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
		UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
		if (recreate)
		{
			ChatSession replacement;
			replacement.id = app.chats.front().id;
			replacement.provider_id = app.chats.front().provider_id;
			replacement.created_at = app.chats.front().created_at;
			replacement.active_goal_id = app.chats.front().active_goal_id;
			replacement.goal_command_revision = app.chats.front().goal_command_revision;
			replacement.goals = app.chats.front().goals;
			app.chats.front() = replacement;
		}
		else
		{
			session.cancel_requested = true;
			app.chats.front().goal_command_revision = "cancelled-new-revision";
		}
		const std::shared_ptr<const std::uint8_t> current_incarnation = app.chats.front().metadata_incarnation;
		const std::string current_revision = app.chats.front().goal_command_revision;
		for (int attempt = 0; attempt < 100; ++attempt)
		{
			uam::FlushPendingChatSaves(app);
			uam::acp_detail::StartPendingCodexNativeGoalTurn(app, session, app.chats.front());
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
		UAM_ASSERT_EQ(app.chats.front().metadata_incarnation, current_incarnation);
		UAM_ASSERT_EQ(app.chats.front().goal_command_revision, current_revision);
		UAM_ASSERT(std::ranges::none_of(session.pending_request_methods, [](const std::pair<const int, std::string>& request) { return request.second == "turn/start"; }));
	}
}

namespace
{
	int PrepareGoalTimingActivation(uam::AppState& app, uam::AcpSessionState& session)
	{
		const int paused_set = BeginGoalTimingPausedSet(app, session);
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
		const int initial_turn = WaitForGoalInitialTurn(app, session);
		UAM_ASSERT_EQ(session.pending_request_methods.at(initial_turn), std::string("turn/start"));
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", initial_turn}, {"result", {{"turn", {{"id", "timing-native-turn"}}}}}});
		const int activation = WaitForGoalTimingActivation(app, session);
		UAM_ASSERT_EQ(session.pending_request_methods.at(activation), std::string("thread/goal/set"));
		return activation;
	}

	std::chrono::steady_clock::duration GoalReceiptUnderHeldPublication(const TempDir& temp, const std::function<void()>& receipt, const std::chrono::milliseconds hold = std::chrono::milliseconds(350))
	{
		ChatSession blocker;
		blocker.id = "goal-postinitial-unrelated-publication";
		const std::shared_ptr<PreparedChatSave> publication = ChatRepository::PrepareChatSave(temp.root, blocker);
		UAM_ASSERT(publication != nullptr);
		std::promise<void> locked;
		std::future<void> ready = locked.get_future();
		std::jthread holder([&]()
		{
			(void)ChatRepository::PublishPreparedChatSave(publication, true, nullptr, [&]()
			{
				locked.set_value();
				std::this_thread::sleep_for(hold);
				return true;
			});
		});
		ready.wait();
		const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		receipt();
		const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - start;
		holder.join();
		return elapsed;
	}
}

UAM_TEST(CodexNativeGoalInitialTurnIsSentOnceAfterSlowDurableSave)
{
	TempDir temp("native-goal-slow-save");
	uam::AppState app;
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	PrepareGoalTimingFixture(app, session, temp);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	const int paused_set = BeginGoalTimingPausedSet(app, session);
	int delivered = 0;
	(void)GoalReceiptUnderHeldPublication(temp, [&]()
	{
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
		delivered = WaitForGoalInitialTurn(app, session);
	}, std::chrono::milliseconds(800));
	UAM_ASSERT_EQ(session.pending_request_methods.at(delivered), std::string("turn/start"));
	UAM_ASSERT_EQ(std::ranges::count_if(session.pending_request_methods, [](const std::pair<const int, std::string>& request) { return request.second == "turn/start"; }), 1);
	const int requests = session.next_request_id;
	for (int repeat = 0; repeat < 3; ++repeat)
		uam::acp_detail::StartPendingCodexNativeGoalTurn(app, session, app.chats.front());
	UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, delivered);
	UAM_ASSERT_EQ(session.next_request_id, requests);
}

UAM_TEST(CodexNativeGoalActivationAckKeepsAccountingWithoutBlocking)
{
	TempDir temp("native-goal-activation-timing");
	uam::AppState app;
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	PrepareGoalTimingFixture(app, session, temp);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	const int activation = PrepareGoalTimingActivation(app, session);
	const std::chrono::steady_clock::duration elapsed = GoalReceiptUnderHeldPublication(temp, [&]()
	{
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", activation}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "active", 10)}}}});
	});
	UAM_ASSERT(elapsed < std::chrono::milliseconds(100));
	UAM_ASSERT(session.codex_goal_native_active);
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(30));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	const int request_count = session.next_request_id;
	WaitForGoalSaves(app, [&]()
	{
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(temp.root, app.chats.front().id);
		return saved.has_value() && saved->goals.front().tokens_used == 30;
	});
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(temp.root, app.chats.front().id);
	UAM_ASSERT(saved.has_value() && saved->goals.front().native_binding.has_value());
	UAM_ASSERT_EQ(saved->goals.front().native_binding->last_native_tokens_used, static_cast<std::int64_t>(10));
	UAM_ASSERT_EQ(saved->goals.front().tokens_used, static_cast<std::int64_t>(30));
	UAM_ASSERT_EQ(session.next_request_id, request_count);
	// A duplicate old ACK must not revert current accounting or recreate a transport command.
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", activation}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "active", 0)}}}});
	UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(30));
	UAM_ASSERT_EQ(session.next_request_id, request_count);
}

UAM_TEST(CodexNativeGoalStopAcksKeepOwnershipWithoutBlocking)
{
	for (const bool clear : {false, true})
	{
		TempDir temp(clear ? "native-goal-stop-clear-timing" : "native-goal-stop-pause-timing");
		uam::AppState app;
		app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
		uam::AcpSessionState& session = *app.acp_sessions.back();
		PrepareGoalTimingFixture(app, session, temp);
		CodexGoalIncarnationFixtureTransport transport(session, temp);
		const int activation = PrepareGoalTimingActivation(app, session);
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", activation}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "active", 10)}}}});
		const int stop = session.next_request_id;
		UAM_ASSERT(uam::acp_detail::StopCodexNativeGoal(session, app.chats.front(), true, app.chats.front().active_goal_id, clear));
		UAM_ASSERT_EQ(session.pending_request_methods.at(stop), std::string(clear ? "thread/goal/clear" : "thread/goal/set"));
		const nlohmann::json result = clear ? nlohmann::json{{"cleared", true}} : nlohmann::json{{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 30)}};
		const std::chrono::steady_clock::duration elapsed = GoalReceiptUnderHeldPublication(temp, [&]()
		{
			uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", stop}, {"result", result}});
		});
		UAM_ASSERT(elapsed < std::chrono::milliseconds(100));
		UAM_ASSERT(!session.codex_goal_native_active);
		UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
		UAM_ASSERT_EQ(app.chats.front().goals.front().tokens_used, static_cast<std::int64_t>(clear ? 30 : 50));
		UAM_ASSERT_EQ(app.chats.front().goals.front().native_binding.has_value(), !clear);
		WaitForGoalSaves(app, [&]()
		{
			const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(temp.root, app.chats.front().id);
			return saved.has_value() && saved->goals.front().native_binding.has_value() == !clear && saved->goals.front().tokens_used == (clear ? 30 : 50);
		});
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(temp.root, app.chats.front().id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT_EQ(saved->goals.front().native_binding.has_value(), !clear);
		UAM_ASSERT_EQ(saved->goals.front().tokens_used, static_cast<std::int64_t>(clear ? 30 : 50));
		// An old stop acknowledgement cannot retire a newly authorized owner.
		app.chats.front().goal_command_revision = "new-post-stop-owner";
		session.codex_goal_owner = uam::acp_detail::CaptureCodexNativeGoalOwner(session, app.chats.front(), app.chats.front().goals.front());
		const uam::AcpSessionState::CodexGoalOwner current = session.codex_goal_owner;
		const int request_count = session.next_request_id;
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", stop}, {"result", result}});
		UAM_ASSERT_EQ(session.codex_goal_owner.revision, current.revision);
		UAM_ASSERT_EQ(session.codex_goal_owner.parent_incarnation, current.parent_incarnation);
		UAM_ASSERT_EQ(session.next_request_id, request_count);
	}
}

namespace
{
	void FailGoalInitialHistorySave(uam::AppState& app, uam::AcpSessionState& session, const TempDir& temp)
	{
		app.data_root = temp.root / "blocked-goal-data-root";
		UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "Private fixture blocks full native goal save"));
		const int paused_set = BeginGoalTimingPausedSet(app, session);
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
		WaitForGoalSaves(app, [&]() { return !session.codex_goal_initial_turn_pending.has_value(); });
		UAM_ASSERT(!session.codex_goal_initial_turn_pending.has_value());
		UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
		UAM_ASSERT(session.goal_resume_suppressed);
		UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, std::string("native_goal_initial_history_save_failed"));
		UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
		UAM_ASSERT_EQ(app.chats.front().messages.front().content, app.chats.front().goals.front().objective);
		UAM_ASSERT(app.chats.front().messages.front().acp_prompt_not_sent);
		UAM_ASSERT(app.chats.front().goals.front().native_binding.has_value());
		UAM_ASSERT(std::ranges::none_of(session.pending_request_methods, [](const std::pair<const int, std::string>& request) { return request.second == "turn/start"; }));
	}
}

UAM_TEST(CodexNativeGoalFullSaveFailureRetainsUnsentIntent)
{
	TempDir temp("native-goal-full-save-failure");
	uam::AppState app;
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	PrepareGoalTimingFixture(app, session, temp);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	FailGoalInitialHistorySave(app, session, temp);
	const int requests = session.next_request_id;
	for (int repeat = 0; repeat < 3; ++repeat)
		uam::acp_detail::StartPendingCodexNativeGoalTurn(app, session, app.chats.front());
	UAM_ASSERT_EQ(session.next_request_id, requests);
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
}

UAM_TEST(CodexNativeGoalExplicitRetryDeliversFailedObjectiveExactlyOnce)
{
	for (const bool restart : {false, true})
	{
		TempDir temp(restart ? "native-goal-restart-unsent" : "native-goal-retry-unsent");
		uam::AppState app;
		app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
		uam::AcpSessionState& session = *app.acp_sessions.back();
		PrepareGoalTimingFixture(app, session, temp);
		CodexGoalIncarnationFixtureTransport transport(session, temp);
		FailGoalInitialHistorySave(app, session, temp);
		const std::string original_time = app.chats.front().messages.front().created_at;
		std::error_code error;
		UAM_ASSERT(fs::remove(app.data_root, error));
		UAM_ASSERT(!error);
		if (restart)
		{
			// Recovery persists retained intent, then reloads it without volatile native ownership.
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
			const std::optional<ChatSession> reloaded = ChatRepository::LoadLocalChat(app.data_root, app.chats.front().id);
			UAM_ASSERT(reloaded.has_value());
			app.chats.front() = *reloaded;
			session.codex_goal_owner = {};
			session.codex_goal_created_at = 0;
			session.codex_goal_updated_at = 0;
		}
		UAM_ASSERT(uam::GoalService::SetActiveGoal(app, app.chats.front().id, app.chats.front().goals.front().id));
		std::string start_error;
		const int query = session.next_request_id;
		UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &start_error));
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", query}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
		const int paused_set = session.next_request_id - 1;
		UAM_ASSERT_EQ(session.pending_request_methods.at(paused_set), std::string("thread/goal/set"));
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
		const int delivered = WaitForGoalInitialTurn(app, session);
		std::string wire;
		nlohmann::json delivered_frame;
		WaitUntilGoalReady([&]()
		{
			(void)uam::io::TryReadTextFile(temp.root / "wire.jsonl", wire);
			std::istringstream lines(wire);
			for (std::string line; std::getline(lines, line);)
			{
				const nlohmann::json frame = nlohmann::json::parse(line, nullptr, false);
				if (frame.is_object() && frame.value("id", -1) == delivered) delivered_frame = frame;
			}
			return !delivered_frame.is_null();
		});
		UAM_ASSERT(delivered_frame.is_object());
		UAM_ASSERT_EQ(delivered_frame["method"], nlohmann::json("turn/start"));
		UAM_ASSERT_EQ(delivered_frame["params"]["input"].size(), static_cast<std::size_t>(1));
		UAM_ASSERT_EQ(delivered_frame["params"]["input"][0]["text"], nlohmann::json(app.chats.front().goals.front().objective));
		UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
		UAM_ASSERT_EQ(app.chats.front().messages.front().created_at, original_time);
		UAM_ASSERT(!app.chats.front().messages.front().acp_prompt_not_sent);
		const int requests = session.next_request_id;
		for (int repeat = 0; repeat < 3; ++repeat)
			uam::acp_detail::StartPendingCodexNativeGoalTurn(app, session, app.chats.front());
		UAM_ASSERT_EQ(session.next_request_id, requests);
	}
}

UAM_TEST(CodexNativeGoalInitialDeliveryWitnessRoundTripsStrictly)
{
	TempDir temp("native-goal-delivery-witness");
	uam::AcpSessionState session;
	ChatSession chat;
	ConfigureCodexNativeGoalFixture(session, chat);
	chat.messages.push_back({MessageRole::User, chat.goals.front().objective, "2026-10-13T12:00:00.001Z"});
	Goal& goal = chat.goals.front();
	goal.native_binding = NativeGoalBinding{1, "codex-cli", "local", "thread-1", chat.id, goal.id, goal.objective, 100, 101, 20, 100, 80, 0};
	for (const NativeGoalInitialDelivery::State state : {NativeGoalInitialDelivery::State::Pending, NativeGoalInitialDelivery::State::Attempted, NativeGoalInitialDelivery::State::Accepted})
	{
		chat.messages.front().acp_prompt_not_sent = state != NativeGoalInitialDelivery::State::Accepted;
		goal.native_binding->initial_delivery = NativeGoalInitialDelivery{0, chat.messages.front().created_at, state,
			state == NativeGoalInitialDelivery::State::Accepted ? "owned-initial-turn" : ""};
		UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, chat.id);
		UAM_ASSERT(loaded.has_value());
		UAM_ASSERT_EQ(loaded->goals.front().native_binding, goal.native_binding);
	}
	std::string original;
	const fs::path primary = temp.root / "chats" / (chat.id + ".json");
	UAM_ASSERT(uam::io::TryReadTextFile(primary, original));
	const nlohmann::json valid = nlohmann::json::parse(original);
	for (int malformed = 0; malformed < 5; ++malformed)
	{
		nlohmann::json changed = valid;
		nlohmann::json& witness = changed["goals"][0]["nativeBinding"]["initialDelivery"];
		if (malformed == 0) witness["userMessageIndex"] = -1;
		if (malformed == 1) witness.erase("userMessageCreatedAt");
		if (malformed == 2) witness["state"] = "future-unknown-state";
		if (malformed == 3) witness["turnId"] = "";
		if (malformed == 4) { witness["state"] = "pending"; witness["turnId"] = "unexpected-turn"; }
		UAM_ASSERT(uam::io::WriteTextFile(primary, changed.dump()));
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, chat.id);
		UAM_ASSERT(loaded.has_value() && loaded->goals.front().native_binding.has_value());
		UAM_ASSERT_EQ(loaded->goals.front().native_binding->version, 0);
	}
	goal.native_binding->initial_delivery.reset();
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
	const std::optional<ChatSession> legacy = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(legacy.has_value() && legacy->goals.front().native_binding.has_value());
	UAM_ASSERT_EQ(legacy->goals.front().native_binding->version, 1);
	UAM_ASSERT(!legacy->goals.front().native_binding->initial_delivery.has_value());
}

UAM_TEST(CodexNativeGoalAmbiguousOrUnownedInitialDeliveryCannotResume)
{
	for (int invalid = 0; invalid < 3; ++invalid)
	{
		TempDir temp("native-goal-delivery-hold");
		uam::AppState app;
		app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
		uam::AcpSessionState& session = *app.acp_sessions.back();
		PrepareGoalTimingFixture(app, session, temp);
		CodexGoalIncarnationFixtureTransport transport(session, temp);
		ChatSession& chat = app.chats.front();
		Goal& goal = chat.goals.front();
		chat.messages.push_back({MessageRole::User, goal.objective, "2026-10-13T12:00:00.001Z"});
		chat.messages.front().acp_prompt_not_sent = true;
		goal.native_binding = NativeGoalBinding{1, "codex-cli", "local", "thread-1", chat.id, goal.id, goal.objective, 100, 101, 20, 100, 80, 0};
		if (invalid != 2)
			goal.native_binding->initial_delivery = NativeGoalInitialDelivery{0,
				invalid == 1 ? "different-row-time" : chat.messages.front().created_at,
				invalid == 0 ? NativeGoalInitialDelivery::State::Attempted : NativeGoalInitialDelivery::State::Pending, ""};
		const int requests = session.next_request_id;
		std::string error;
		UAM_ASSERT(!uam::acp_detail::StartCodexNativeGoal(app, session, chat, goal, true, &error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT_EQ(session.next_request_id, requests);
		UAM_ASSERT(session.codex_goal_pending_requests.empty());
		UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
		UAM_ASSERT_EQ(chat.messages.size(), static_cast<std::size_t>(1));
		UAM_ASSERT(chat.messages.front().acp_prompt_not_sent);
		UAM_ASSERT_EQ(goal.status, GoalStatus::Active);
		UAM_ASSERT(session.goal_resume_suppressed);
	}
}

UAM_TEST(CodexNativeGoalPausedNotificationPreservesAcceptedDelivery)
{
	TempDir temp("native-goal-accepted-notification");
	uam::AppState app;
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	PrepareGoalTimingFixture(app, session, temp);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	const int paused_set = BeginGoalTimingPausedSet(app, session);
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
	const int initial = WaitForGoalInitialTurn(app, session);
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", initial}, {"result", {{"turn", {{"id", "accepted-before-notification"}}}}}});
	UAM_ASSERT(session.codex_goal_initial_turn_pending.has_value());
	UAM_ASSERT_EQ(session.codex_goal_initial_turn_pending->action, uam::AcpSessionState::CodexGoalOwner::Action::Activate);
	nlohmann::json updated = NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0);
	updated["updatedAt"] = 102;
	ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHandleMessage(app, session, app.chats.front(),
		{{"method", "thread/goal/updated"}, {"params", {{"threadId", session.session_id}, {"goal", updated}}}}, nullptr);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Active);
	UAM_ASSERT_EQ(app.chats.front().active_goal_id, app.chats.front().goals.front().id);
	WaitForGoalSaves(app, [&]() { return !session.codex_goal_initial_turn_pending.has_value(); });
	const Goal& goal = app.chats.front().goals.front();
	UAM_ASSERT(goal.native_binding.has_value() && goal.native_binding->initial_delivery.has_value());
	UAM_ASSERT_EQ(goal.native_binding->initial_delivery->state, NativeGoalInitialDelivery::State::Accepted);
	UAM_ASSERT_EQ(goal.native_binding->initial_delivery->turn_id, std::string("accepted-before-notification"));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(!app.chats.front().messages.front().acp_prompt_not_sent);
	UAM_ASSERT(!session.codex_goal_initial_turn_pending.has_value());
	// A changed accounting snapshot may hold activation; it cannot turn accepted work back into unsent intent.
	UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
	const int requests = session.next_request_id;
	for (int repeat = 0; repeat < 3; ++repeat)
		uam::acp_detail::StartPendingCodexNativeGoalTurn(app, session, app.chats.front());
	UAM_ASSERT_EQ(session.next_request_id, requests);
}

UAM_TEST(CodexNativeGoalResumeSaveFailurePreservesAcceptedWitness)
{
	TempDir temp("native-goal-resume-accepted-save-failure");
	uam::AppState app;
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	PrepareGoalTimingFixture(app, session, temp);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	const int activation = PrepareGoalTimingActivation(app, session);
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", activation}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "active", 0)}}}});
	ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHandleMessage(app, session, app.chats.front(),
		{{"method", "turn/completed"}, {"params", {{"threadId", session.session_id}, {"turn", {{"id", "timing-native-turn"}, {"status", "completed"}}}}}}, nullptr);
	UAM_ASSERT(session.codex_turn_id.empty());
	UAM_ASSERT(app.chats.front().goals.front().native_binding->initial_delivery.has_value());
	const NativeGoalInitialDelivery accepted = *app.chats.front().goals.front().native_binding->initial_delivery;
	UAM_ASSERT_EQ(accepted.state, NativeGoalInitialDelivery::State::Accepted);
	UAM_ASSERT(!app.chats.front().messages.front().acp_prompt_not_sent);
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, app.chats.front().id, app.chats.front().goals.front().id, GoalStatus::Paused, true));
	int pause = -1;
	for (const std::pair<const std::string, uam::AcpSessionState::CodexGoalOwner>& pending : session.codex_goal_pending_requests)
		if (pending.second.action == uam::AcpSessionState::CodexGoalOwner::Action::StopPause) pause = std::stoi(pending.first);
	UAM_ASSERT(pause >= 0);
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", pause}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, app.chats.front().id, app.chats.front().goals.front().id));
	Goal other;
	other.id = "unrelated-goal-preserved";
	other.status = GoalStatus::Blocked;
	other.last_diagnostic = "unrelated-diagnostic";
	app.chats.front().goals.push_back(other);
	app.data_root = temp.root / "blocked-accepted-resume";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "Private accepted-resume failure fixture"));
	std::string error;
	const int query = session.next_request_id;
	UAM_ASSERT(uam::acp_detail::StartCodexNativeGoal(app, session, app.chats.front(), app.chats.front().goals.front(), true, &error));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", query}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
	const int paused_set = session.next_request_id - 1;
	UAM_ASSERT_EQ(session.pending_request_methods.at(paused_set), std::string("thread/goal/set"));
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
	WaitForGoalSaves(app, [&]() { return !session.codex_goal_initial_turn_pending.has_value(); });
	UAM_ASSERT(!session.codex_goal_initial_turn_pending.has_value());
	UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
	UAM_ASSERT_EQ(app.chats.front().goals.front().native_binding->initial_delivery, std::optional<NativeGoalInitialDelivery>(accepted));
	UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(!app.chats.front().messages.front().acp_prompt_not_sent);
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Paused);
	UAM_ASSERT(app.chats.front().active_goal_id.empty());
	UAM_ASSERT_EQ(app.chats.front().goals.back().status, other.status);
	UAM_ASSERT_EQ(app.chats.front().goals.back().last_diagnostic, other.last_diagnostic);
	UAM_ASSERT(session.goal_resume_suppressed);
	UAM_ASSERT(std::ranges::none_of(session.pending_request_methods, [](const std::pair<const int, std::string>& request) { return request.second == "turn/start"; }));
}

namespace
{
	int PrepareGoalTimingFirstTurn(uam::AppState& app, uam::AcpSessionState& session)
	{
		const int paused_set = BeginGoalTimingPausedSet(app, session);
		uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
		return WaitForGoalInitialTurn(app, session);
	}
}

UAM_TEST(CodexNativeGoalOldAcceptedReceiptCannotRetireSameCommandNewPhase)
{
	TempDir temp("native-goal-new-phase-cookie");
	uam::AppState app;
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	PrepareGoalTimingFixture(app, session, temp);
	CodexGoalIncarnationFixtureTransport transport(session, temp);
	const int initial = PrepareGoalTimingFirstTurn(app, session);
	uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", initial}, {"result", {{"turn", {{"id", "old-accepted-phase"}}}}}});
	UAM_ASSERT(session.codex_goal_initial_turn_pending.has_value());
	const uam::AcpSessionState::CodexGoalOwner old = *session.codex_goal_initial_turn_pending;
	uam::AcpSessionState::CodexGoalOwner replacement = uam::acp_detail::CaptureCodexNativeGoalOwner(app, session, app.chats.front(), app.chats.front().goals.front());
	UAM_ASSERT(replacement.initial_history_incarnation != old.initial_history_incarnation);
	const std::shared_ptr<const std::uint8_t> new_cookie = replacement.initial_history_incarnation;
	const std::string new_configuration = replacement.delivery_configuration;
	// Preserve every old scalar field while installing the fresh actual factory's attempt identity.
	replacement = old;
	replacement.initial_history_incarnation = new_cookie;
	replacement.delivery_configuration = new_configuration;
	session.codex_goal_initial_turn_pending = replacement;
	session.codex_goal_owner.initial_history_incarnation = new_cookie;
	session.goal_resume_suppressed = false;
	const std::string diagnostic = app.chats.front().goals.front().last_diagnostic;
	const int requests = session.next_request_id;
	for (int attempt = 0; attempt < 100; ++attempt)
	{
		uam::FlushPendingChatSaves(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(session.codex_goal_initial_turn_pending.has_value());
	UAM_ASSERT_EQ(session.codex_goal_initial_turn_pending->initial_history_incarnation, new_cookie);
	UAM_ASSERT_EQ(session.codex_goal_owner.initial_history_incarnation, new_cookie);
	UAM_ASSERT(!session.goal_resume_suppressed);
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_diagnostic, diagnostic);
	UAM_ASSERT_EQ(session.next_request_id, requests);
	UAM_ASSERT_EQ(app.chats.front().goals.front().native_binding->initial_delivery->state, NativeGoalInitialDelivery::State::Accepted);
}

UAM_TEST(CodexNativeGoalPendingReceiptsRejectChangedDeliveryConfiguration)
{
	for (const bool accepted : {false, true})
		for (int changed = 0; changed < 3; ++changed)
		{
			TempDir temp("native-goal-delivery-configuration");
			uam::AppState app;
			app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
			uam::AcpSessionState& session = *app.acp_sessions.back();
			PrepareGoalTimingFixture(app, session, temp);
			CodexGoalIncarnationFixtureTransport transport(session, temp);
			if (accepted)
			{
				const int initial = PrepareGoalTimingFirstTurn(app, session);
				uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", initial}, {"result", {{"turn", {{"id", "configured-accepted-phase"}}}}}});
			}
			else
			{
				const int paused_set = BeginGoalTimingPausedSet(app, session);
				uam::acp_detail::HandleAcpResponse(app, session, app.chats.front(), {{"id", paused_set}, {"result", {{"goal", NativeGoalFixtureSnapshot(app.chats.front(), "paused", 0)}}}});
			}
			UAM_ASSERT(session.codex_goal_initial_turn_pending.has_value());
			const int requests = session.next_request_id;
			if (changed == 0) app.chats.front().workspace_directory = (temp.root / "different-workspace").string();
			if (changed == 1) app.chats.front().model_id = "different-goal-model";
			if (changed == 2) app.chats.front().uam_agent_id = "different-desired-agent";
			WaitForGoalSaves(app, [&]() { return !session.codex_goal_initial_turn_pending.has_value(); });
			UAM_ASSERT(!session.codex_goal_initial_turn_pending.has_value());
			UAM_ASSERT_EQ(session.next_request_id, requests);
			UAM_ASSERT_EQ(session.codex_goal_initial_turn_request_id, 0);
			UAM_ASSERT(std::ranges::none_of(session.codex_goal_pending_requests, [](const std::pair<const std::string, uam::AcpSessionState::CodexGoalOwner>& pending)
			{
				return pending.second.action == uam::AcpSessionState::CodexGoalOwner::Action::Activate ||
					pending.second.action == uam::AcpSessionState::CodexGoalOwner::Action::InitialTurn;
			}));
			UAM_ASSERT_EQ(app.chats.front().messages.size(), static_cast<std::size_t>(1));
			UAM_ASSERT_EQ(app.chats.front().messages.front().acp_prompt_not_sent, !accepted);
			UAM_ASSERT_EQ(app.chats.front().goals.front().native_binding->initial_delivery->state,
				accepted ? NativeGoalInitialDelivery::State::Accepted : NativeGoalInitialDelivery::State::Pending);
		}
}


UAM_TEST(GoalPromptCompactionPreservesDistinctTasksAndVerificationRules)
{
	Goal goal;
	goal.objective = "Verify the database migration.";
	const std::string continuation = uam::GoalService::BuildContinuationPrompt(goal, 12, 100);
	UAM_ASSERT(continuation.size() < 400);
	const std::string no_duplicate = uam::GoalService::BuildContinuationPrompt(goal, 12, 100, false, "", false);
	UAM_ASSERT(no_duplicate.find(goal.objective) == std::string::npos);
	UAM_ASSERT(no_duplicate.find("verifying every requirement against current state") != std::string::npos);
	UAM_ASSERT(continuation.find("verifying every requirement against current state") != std::string::npos);
	UAM_ASSERT(continuation.find("used=12 budget=100 remaining=88") != std::string::npos);
	const std::string review = uam::GoalService::BuildReviewPrompt(goal, "  " + goal.objective + "\n", "Tests passed.", 0, false, {}, uam::VcsType::Git);
	UAM_ASSERT(review.find("recentUserPrompt") == std::string::npos);
	UAM_ASSERT(review.find(goal.objective) != std::string::npos);
	UAM_ASSERT(review.find("Tests passed.") != std::string::npos);
	UAM_ASSERT(review.find("Do not output") == std::string::npos);
	UAM_ASSERT(review.find("do not edit files or run mutating commands") != std::string::npos);
	const std::string distinct = uam::GoalService::BuildReviewPrompt(goal, "Check rollback safety too.", "Tests passed.", 3, false, {}, uam::VcsType::Git);
	UAM_ASSERT(distinct.find("<recentUserPrompt>\nCheck rollback safety too.") != std::string::npos);
	UAM_ASSERT(distinct.find("<loopDetection>") != std::string::npos);
	for (int index = 0; index < 15; ++index)
	{
		goal.completed_items.push_back("Verified step " + std::to_string(index));
		goal.remaining_items.push_back("Pending step " + std::to_string(index));
	}
	const std::string full_ledger = uam::GoalService::BuildReviewPrompt(goal, goal.objective, "Checked one step.", 0, true, {}, uam::VcsType::Git);
	UAM_ASSERT(full_ledger.find("Verified step 0\n") != std::string::npos);
	UAM_ASSERT(full_ledger.find("Pending step 14\n") != std::string::npos);
	goal.completed_items.clear();
	goal.remaining_items.clear();
	goal.status = GoalStatus::Complete;
	const std::string terminal = uam::GoalService::BuildReadOnlyTerminalPrompt(goal);
	UAM_ASSERT(terminal.find("lastBlocker") == std::string::npos);
	UAM_ASSERT(terminal.find("remainingItems") == std::string::npos);
	UAM_ASSERT(terminal.find("Do not reactivate") != std::string::npos);
}

namespace
{
	/// Runs one completed review turn and returns the goal it left behind.
	Goal RunReviewForDecisionSource(const TempDir& temp, const std::string& review, const std::function<void(uam::AppState&, ChatSession&, Goal&)>& prepare = {}, const std::string& turn_model = {},
	                                std::int64_t review_started_ms = 0, std::vector<uam::AcpDiagnosticEntryState>* diagnostics_out = nullptr)
	{
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "decision-source-chat";
		chat.provider_id = "codex-cli";
		chat.model_id = "worker-model";
		chat.active_goal_id = "decision-source-goal";
		Goal goal;
		goal.id = chat.active_goal_id;
		goal.objective = "Report who decided.";
		goal.execution_owner = "uam";
		if (prepare) prepare(app, chat, goal);
		chat.goals.push_back(goal);
		chat.messages.push_back({MessageRole::Assistant, review});
		app.chats.push_back(chat);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.goal_review_turn = true;
		session.goal_review_goal_id = goal.id;
		session.goal_turn_model_id = turn_model;
		session.goal_review_repair_attempts = 1; // No further repair: an invalid reply must stop here.
		session.turn_assistant_message_index = 0;
		session.goal_review_decision.started_ms = review_started_ms;
		UAM_ASSERT(uam::acp_detail::HandleGoalReviewCompletion(app, session, app.chats.front(), nullptr));
		UAM_ASSERT_EQ(session.goal_review_decision.started_ms, static_cast<std::int64_t>(0));
		if (diagnostics_out != nullptr) *diagnostics_out = session.diagnostics;
		return app.chats.front().goals.front();
	}

	const std::string kContinueReview = R"({"decision":"continue","reason":"More work.","nextPrompt":"Do the next step.","progressUpdate":{"remaining":["Do the next step."],"currentStep":"Do the next step."}})";
}

UAM_TEST(GoalDecisionSourceNamesAModelOnlyForAParsedReview)
{
	TempDir temp("uam-decision-source-paths");
	const Goal complete = RunReviewForDecisionSource(temp, R"({"decision":"complete","reason":"Verified.","evidence":["Tests passed"]})");
	UAM_ASSERT_EQ(complete.status, GoalStatus::Complete);
	UAM_ASSERT_EQ(complete.last_decision_source, std::string("model:worker-model"));
	UAM_ASSERT_EQ(complete.last_decision_backend, std::string("chat_provider"));

	const Goal blocked = RunReviewForDecisionSource(temp, R"({"decision":"blocked","reason":"Needs access.","blockerKind":"user_permission_approval"})");
	UAM_ASSERT_EQ(blocked.last_decision_source, std::string("model:worker-model"));
	UAM_ASSERT_EQ(blocked.last_decision_backend, std::string("chat_provider"));

	const Goal small_model = RunReviewForDecisionSource(temp, R"({"decision":"complete","reason":"Verified.","evidence":["Tests passed"]})", [](uam::AppState&, ChatSession& chat, Goal& goal) {
		chat.small_model_mode = true;
		goal.reviewer_model_id = "reviewer-model";
	});
	UAM_ASSERT_EQ(small_model.last_decision_source, std::string("model:reviewer-model"));

	// The chat's model selection can change during the turn; the turn's own model reviewed it.
	const Goal turn_model = RunReviewForDecisionSource(temp, R"({"decision":"complete","reason":"Verified.","evidence":["Tests passed"]})", {}, "turn-model");
	UAM_ASSERT_EQ(turn_model.last_decision_source, std::string("model:turn-model"));

	// A model said continue, but UAM's own rules stopped the goal: the verdict is the rule's.
	const Goal capped = RunReviewForDecisionSource(temp, kContinueReview, [](uam::AppState& app, ChatSession&, Goal& goal) {
		app.settings.goal_max_loop_iterations = 5;
		goal.loop_count = 5;
	});
	UAM_ASSERT_EQ(capped.last_diagnostic, std::string("goal_blocked_max_loop_iterations_reached"));
	UAM_ASSERT_EQ(capped.last_decision_source, std::string("filter"));
	UAM_ASSERT(capped.last_decision_backend.empty());

	const Goal repeated = RunReviewForDecisionSource(temp, kContinueReview, [](uam::AppState&, ChatSession&, Goal& goal) {
		goal.last_next_prompt = "Do the next step.";
		goal.same_next_prompt_count = 2;
	});
	UAM_ASSERT_EQ(repeated.status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(repeated.last_decision_source, std::string("filter"));
	UAM_ASSERT(repeated.last_decision_backend.empty());

	const Goal invalid = RunReviewForDecisionSource(temp, "Not a review at all.");
	UAM_ASSERT_EQ(invalid.status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(invalid.last_decision_source, std::string("fallback"));
	UAM_ASSERT(invalid.last_decision_backend.empty());

	// The review parser accepts a blocked verdict with no reason, but the decision interface needs a reason or
	// evidence, so the reply is not a model decision and the goal falls back.
	const Goal no_reason = RunReviewForDecisionSource(temp, R"({"decision":"blocked","reason":"","blockerKind":"transient"})");
	UAM_ASSERT_EQ(no_reason.status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(no_reason.last_decision_source, std::string("fallback"));
	UAM_ASSERT(no_reason.last_decision_backend.empty());
}

UAM_TEST(GoalReviewDecisionDiagnosticReportsBackendLatencyAndUsage)
{
	TempDir temp("uam-decision-latency");
	const auto decision_detail = [](const std::vector<uam::AcpDiagnosticEntryState>& diagnostics) {
		for (const uam::AcpDiagnosticEntryState& entry : diagnostics)
			if (entry.event == "goal_loop" && entry.reason == "goal_review_decision") return entry.detail;
		return std::string{};
	};

	std::vector<uam::AcpDiagnosticEntryState> diagnostics;
	const std::int64_t started = uam::DecisionService::NowMs() - 1500;
	const Goal complete = RunReviewForDecisionSource(temp, R"({"decision":"complete","reason":"Private verdict text.","evidence":["Tests passed"]})", {}, {}, started, &diagnostics);
	UAM_ASSERT_EQ(complete.status, GoalStatus::Complete);
	const std::string detail = decision_detail(diagnostics);
	UAM_ASSERT(detail.find("decisionChoice=complete") != std::string::npos);
	UAM_ASSERT(detail.find("decisionSource=model:worker-model") != std::string::npos);
	UAM_ASSERT(detail.find("decisionBackend=chat_provider") != std::string::npos);
	UAM_ASSERT(detail.find("decisionLatencyMs=unknown") == std::string::npos);
	const std::size_t latency_at = detail.find("decisionLatencyMs=");
	UAM_ASSERT(latency_at != std::string::npos);
	UAM_ASSERT(std::stoll(detail.substr(latency_at + std::string_view("decisionLatencyMs=").size())) >= 1500);
	// No validated usage receipt in this fixture, so usage stays unknown instead of being estimated.
	UAM_ASSERT(detail.find("decisionUsageTokens=unknown") != std::string::npos);
	UAM_ASSERT(detail.find("Private verdict text.") == std::string::npos);

	// A review with no recorded start reports unknown latency; an invalid one reports a fallback with no backend.
	diagnostics.clear();
	(void)RunReviewForDecisionSource(temp, "Not a review at all.", {}, {}, 0, &diagnostics);
	const std::string fallback = decision_detail(diagnostics);
	UAM_ASSERT(fallback.find("decisionSource=fallback") != std::string::npos);
	UAM_ASSERT(fallback.find("decisionBackend=none") != std::string::npos);
	UAM_ASSERT(fallback.find("decisionLatencyMs=unknown") != std::string::npos);
}

UAM_TEST(GoalDecisionSourceLeavesManualVerdictsUnattributed)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "decision-source-user";
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Stay honest.", 0, &goal_id));
	Goal& goal = app.chats.front().goals.front();
	goal.last_decision_source = "model:reviewer";

	// A pause does not replace the automatic verdict.
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Paused, true));
	UAM_ASSERT_EQ(goal.last_decision_source, std::string("model:reviewer"));
	// UAM's own status change keeps the source its path recorded.
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Blocked));
	UAM_ASSERT_EQ(goal.last_decision_source, std::string("model:reviewer"));
	UAM_ASSERT(uam::GoalService::UpdateGoalStatus(app, chat.id, goal_id, GoalStatus::Complete, true));
	UAM_ASSERT(goal.last_decision_source.empty());
}

UAM_TEST(GoalDecisionSourcePersistsAndOlderSavesClaimNoSource)
{
	TempDir temp("uam-decision-source-persist");
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "decision-source-saved";
	Goal goal;
	goal.id = "saved-goal";
	goal.objective = "Survive a reload.";
	goal.status = GoalStatus::Blocked;
	goal.last_blocker = "Stopped.";
	goal.last_decision_source = "model:reviewer";
	goal.last_decision_backend = "chat_provider";
	chat.goals.push_back(goal);
	chat.attention_revision = "attention-1";
	chat.attention_source = "filter";
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->goals.front().last_decision_source, std::string("model:reviewer"));
	UAM_ASSERT_EQ(saved->goals.front().last_decision_backend, std::string("chat_provider"));
	UAM_ASSERT_EQ(saved->attention_source, std::string("filter"));

	// A turn-end flag normally reaches disk through the summary overlay alone.
	ChatSession overlaid = chat;
	overlaid.attention_revision = "attention-2";
	overlaid.attention_source = "fallback";
	UAM_ASSERT(ChatRepository::SaveLastOpenedAt(temp.root, overlaid));
	const std::optional<ChatSession> restored = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(restored.has_value());
	UAM_ASSERT_EQ(restored->attention_revision, std::string("attention-2"));
	UAM_ASSERT_EQ(restored->attention_source, std::string("fallback"));

	const fs::path file = temp.root / "chats" / (chat.id + ".json");
	std::error_code ignored;
	fs::remove(temp.root / "chat-summaries" / (chat.id + ".json"), ignored);
	std::string text;
	UAM_ASSERT(uam::io::TryReadTextFile(file, text));
	const nlohmann::json current = nlohmann::json::parse(text);
	const auto load_edited = [&](const std::function<void(nlohmann::json&)>& edit) {
		nlohmann::json document = current;
		edit(document);
		UAM_ASSERT(uam::io::WriteTextFile(file, document.dump()));
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, chat.id);
		UAM_ASSERT(loaded.has_value());
		return *loaded;
	};

	const ChatSession legacy = load_edited([](nlohmann::json& document) {
		document["goals"][0].erase("lastDecisionSource");
		document.erase("attention_source");
	});
	UAM_ASSERT_EQ(legacy.goals.front().last_decision_source, std::string("unknown"));
	UAM_ASSERT_EQ(legacy.attention_source, std::string("unknown"));

	const ChatSession legacy_undecided = load_edited([](nlohmann::json& document) {
		nlohmann::json& saved_goal = document["goals"][0];
		saved_goal.erase("lastDecisionSource");
		saved_goal["status"] = "paused";
		saved_goal["lastBlocker"] = "";
		document.erase("attention_source");
		document["attention_revision"] = "";
	});
	UAM_ASSERT(legacy_undecided.goals.front().last_decision_source.empty());

	// A paused native stop holds only a diagnostic, and still claims no source.
	const ChatSession legacy_diagnostic = load_edited([](nlohmann::json& document) {
		nlohmann::json& saved_goal = document["goals"][0];
		saved_goal.erase("lastDecisionSource");
		saved_goal["status"] = "paused";
		saved_goal["lastBlocker"] = "";
		saved_goal["lastDiagnostic"] = "native_goal_complete_unverified";
	});
	UAM_ASSERT_EQ(legacy_diagnostic.goals.front().last_decision_source, std::string("unknown"));
	UAM_ASSERT(legacy_undecided.attention_source.empty());

	const ChatSession tampered = load_edited([](nlohmann::json& document) {
		document["goals"][0]["lastDecisionSource"] = "reviewer";
		document["attention_source"] = "ai";
	});
	UAM_ASSERT_EQ(tampered.goals.front().last_decision_source, std::string("unknown"));
	UAM_ASSERT(tampered.goals.front().last_decision_backend.empty());
	UAM_ASSERT_EQ(tampered.attention_source, std::string("unknown"));

	// A saved backend beside a rule or fallback source, or an unknown backend id, is dropped on load.
	const ChatSession filter_with_backend = load_edited([](nlohmann::json& document) { document["goals"][0]["lastDecisionSource"] = "filter"; });
	UAM_ASSERT_EQ(filter_with_backend.goals.front().last_decision_source, std::string("filter"));
	UAM_ASSERT(filter_with_backend.goals.front().last_decision_backend.empty());
	const ChatSession unknown_backend = load_edited([](nlohmann::json& document) { document["goals"][0]["lastDecisionBackend"] = "hosted"; });
	UAM_ASSERT_EQ(unknown_backend.goals.front().last_decision_source, std::string("model:reviewer"));
	UAM_ASSERT(unknown_backend.goals.front().last_decision_backend.empty());
	const ChatSession no_backend_key = load_edited([](nlohmann::json& document) { document["goals"][0].erase("lastDecisionBackend"); });
	UAM_ASSERT_EQ(no_backend_key.goals.front().last_decision_source, std::string("model:reviewer"));
	UAM_ASSERT(no_backend_key.goals.front().last_decision_backend.empty());

	const ChatSession user_cleared = load_edited([](nlohmann::json& document) { document["goals"][0]["lastDecisionSource"] = ""; });
	UAM_ASSERT(user_cleared.goals.front().last_decision_source.empty());
}

UAM_TEST(ChatAttentionReportsItsRuleSourceThroughAcknowledgementAndState)
{
	uam::AppState app;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.id = "attention-source";
	Goal goal;
	goal.id = "attention-goal";
	goal.objective = "Report sources.";
	goal.last_decision_source = "fallback";
	chat.goals.push_back(goal);
	app.chats.push_back(chat);

	ChatDomainService().MarkChatNeedsAttention(app, chat.id);
	UAM_ASSERT_EQ(app.chats.front().attention_source, std::string("filter"));

	const nlohmann::json state = uam::StateSerializer::Serialize(app);
	UAM_ASSERT_EQ(state.at("chats").at(0).value("attentionSource", ""), std::string("filter"));
	UAM_ASSERT_EQ(state.at("chats").at(0).at("goals").at(0).value("lastDecisionSource", ""), std::string("fallback"));

	const std::string revision = app.chats.front().attention_revision;
	UAM_ASSERT(ChatDomainService().AcknowledgeChatAttention(app, chat.id, revision));
	UAM_ASSERT(app.chats.front().attention_revision.empty());
	UAM_ASSERT_EQ(app.chats.front().attention_source, std::string("filter"));
}

UAM_TEST(GoalDecisionSourceReportsAFailedResumeAsFallback)
{
	TempDir temp("uam-decision-source-resume");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli, false);
	chat.workspace_directory = temp.root.string();
	app.chats.push_back(chat);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Finish.", 100, &goal_id));
	UAM_ASSERT(uam::GoalService::SetActiveGoal(app, chat.id, goal_id));
	app.chats.front().goals.front().last_decision_source = "model:earlier-reviewer";
	app.chats.front().goal_pending_continuation_id = goal_id;
	app.chats.front().imported_read_only = true;
	UAM_ASSERT(uam::acp_detail::PollPendingGoalIterations(app));
	UAM_ASSERT_EQ(app.chats.front().goals.front().status, GoalStatus::Blocked);
	UAM_ASSERT_EQ(app.chats.front().goals.front().last_decision_source, std::string("fallback"));
}
