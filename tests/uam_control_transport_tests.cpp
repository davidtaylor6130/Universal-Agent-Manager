#include "app/managed_parent_continuation_service.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "test_harness.h"
#include "app/uam_control_service.h"
#include "common/config/central_provider_configuration.h"
#include "common/chat/chat_repository.h"
#include "cef/cef_push.h"
#include "common/runtime/acp/compute_pool_gate.h"
#include "injected_acp_input.h"

#ifdef _WIN32
#include <share.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
	/// A published reply exists only after its atomic rename, but on Windows another handle (a scanner)
	/// can briefly refuse the open; read again instead of parsing an empty string.
	nlohmann::json ReadPublishedReply(const fs::path& path)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		std::string text;
		while (!uam::io::TryReadTextFile(path, text) || text.empty())
		{
			if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("Published control reply could not be read: " + path.string());
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return nlohmann::json::parse(text);
	}

	/// A read-only tool replies once a background save has made its audit record durable, so keep polling for it.
	nlohmann::json AwaitPublishedReply(uam::AppState& app, const fs::path& path)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!fs::exists(path) && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::UamControlService::ProcessPendingRequests(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return ReadPublishedReply(path);
	}

	nlohmann::json InspectCurrentGoal(uam::AppState& app)
	{
		UAM_ASSERT(uam::UamControlService::Initialize(app));
		struct Shutdown
		{
			uam::AppState& app;
			~Shutdown() { uam::UamControlService::Shutdown(app); }
		} shutdown{app};
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = app.chats.front().id;
		session->provider_id = app.chats.front().provider_id;
		session->running = true; // In-memory capability liveness only; no provider process.
		app.acp_sessions.push_back(std::move(session));
		nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
		UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, *app.acp_sessions.back(), app.chats.front(), "session/new", setup));
		const auto response = uam::UamControlService::HandleRequestForTests(app, app.acp_sessions.back()->uam_control_capability_id,
		    {{"requestId", "inspect-goal"}, {"method", "goal_get"}, {"arguments", nlohmann::json::object()}}, uam::time::SystemEpochMillisecondsNow());
		UAM_ASSERT(response.value("ok", false));
		return response.at("result");
	}
}

UAM_TEST(UamControlGoalInspectionPreservesSavedExecutionOwnership)
{
	for (const std::string owner : {"provider", "uam"})
	{
		for (const GoalStatus status : {GoalStatus::Active, GoalStatus::Blocked, GoalStatus::Complete})
		{
			uam_test::TempDir temp("control-goal-inspection-owner");
			uam::AppState app;
			app.data_root = temp.root;
			app.settings.goal_max_loop_iterations = 9;
			ChatSession chat;
			chat.id = "inspection-chat";
			chat.provider_id = "codex-cli";
			chat.uam_control_enabled = true;
			app.chats.push_back(chat);
			std::string goal_id;
			UAM_ASSERT(uam::GoalService::CreateGoal(app, chat.id, "Keep saved goal ownership", 1234, &goal_id,
			    owner, "/goal", "model", "claude-cli", "saved-agent", "saved-run", "saved-request-hash"));
			app.chats.front().goals.front().status = status;
			app.chats.front().goals.front().tokens_used = 77;
			app.chats.front().goals.front().loop_count = 3;
			if (status == GoalStatus::Active) app.chats.front().active_goal_id = goal_id;
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
			const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
			UAM_ASSERT(saved && saved->goals.size() == std::size_t{1});
			app.chats.front() = *saved;
			const auto path = app.data_root / "chats" / (chat.id + ".json");
			const auto before_goals = nlohmann::json::parse(uam::io::ReadTextFile(path)).at("goals");

			const auto result = InspectCurrentGoal(app);
			const auto& inspected = result.at("goal");
			UAM_ASSERT_EQ(inspected.at("id"), nlohmann::json(goal_id));
			UAM_ASSERT_EQ(inspected.at("status"), nlohmann::json(status == GoalStatus::Active ? "active" : status == GoalStatus::Blocked ? "blocked" : "complete"));
			UAM_ASSERT_EQ(inspected.at("executionOwner"), nlohmann::json(owner));
			UAM_ASSERT_EQ(inspected.at("tokenBudget"), nlohmann::json(1234));
			UAM_ASSERT_EQ(inspected.at("tokensUsed"), nlohmann::json(77));
			UAM_ASSERT_EQ(inspected.at("maxLoopIterations"), nlohmann::json(9));
			UAM_ASSERT_EQ(inspected.at("creator"), nlohmann::json("model"));
			UAM_ASSERT_EQ(inspected.at("creatorProviderId"), nlohmann::json("claude-cli"));
			UAM_ASSERT_EQ(inspected.at("creatorAgentId"), nlohmann::json("saved-agent"));
			UAM_ASSERT_EQ(inspected.at("creatorRunId"), nlohmann::json("saved-run"));
			UAM_ASSERT_EQ(result.at("lifecycleOwner"), nlohmann::json("uam"));
			UAM_ASSERT_EQ(app.settings.goal_max_loop_iterations, 9);
			// Inspection records its existing audit entry without changing goal data or native intent.
			UAM_ASSERT_EQ(nlohmann::json::parse(uam::io::ReadTextFile(path)).at("goals"), before_goals);
			const auto after = ChatRepository::LoadLocalChat(app.data_root, chat.id);
			UAM_ASSERT(after && after->goals.size() == std::size_t{1});
			UAM_ASSERT_EQ(after->goals.front().execution_owner, owner);
			UAM_ASSERT_EQ(after->goals.front().provider_command, std::string(owner == "provider" ? "/goal" : ""));
		}
	}
}

UAM_TEST(UamControlGoalInspectionKeepsLegacyDefaultsAndEmptyState)
{
	for (const std::string owner : {"missing", "unknown", "empty-chat"})
	{
		uam_test::TempDir temp("control-goal-inspection-legacy");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "legacy-inspection-chat";
		chat.provider_id = "codex-cli";
		chat.uam_control_enabled = true;
		if (owner != "empty-chat")
		{
			Goal goal;
			goal.id = "legacy-goal";
			goal.objective = "Keep the legacy default";
			chat.goals.push_back(goal);
			chat.active_goal_id = goal.id;
		}
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		const auto path = app.data_root / "chats" / (chat.id + ".json");
		auto document = nlohmann::json::parse(uam::io::ReadTextFile(path));
		if (owner != "empty-chat")
		{
			document["goals"][0].erase("executionOwner");
			if (owner == "unknown") document["goals"][0]["executionOwner"] = "future-owner";
			document["goals"][0]["providerCommand"] = "/stale-command";
			UAM_ASSERT(uam::io::WriteTextFile(path, document.dump()));
		}
		const auto loaded = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(loaded.has_value());
		app.chats.push_back(*loaded);
		const auto result = InspectCurrentGoal(app);
		if (owner == "empty-chat")
		{
			UAM_ASSERT(result.at("goal").is_null());
			continue;
		}
		UAM_ASSERT_EQ(result.at("goal").at("executionOwner"), nlohmann::json("uam"));
		UAM_ASSERT_EQ(result.at("goal").at("creator"), nlohmann::json("user"));
		UAM_ASSERT(app.chats.front().goals.front().provider_command.empty());
	}
}

UAM_TEST(UamControlProviderOverrideAuthorizesLaunchWithoutChangingChatPermissions)
{
	uam_test::TempDir temp("control-provider-override");
	uam::AppState app; app.data_root = temp.root;
	ChatSession chat; chat.id = "override-chat"; chat.provider_id = "opencode-cli"; chat.execution_host_id = "local"; chat.uam_control_enabled = false;
	app.chats.push_back(chat);
	app.settings.central_provider_configuration.mcp_overrides.push_back({chat.provider_id, "local", "uam-mcp", true});
	UAM_ASSERT(uam::UamControlService::Initialize(app));
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back(); session.chat_id = chat.id; session.provider_id = chat.provider_id; session.running = true;
	nlohmann::json setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, app.chats.front(), "session/new", setup));
	UAM_ASSERT(!app.chats.front().uam_control_enabled);
	const std::string capability_id = session.uam_control_capability_id;
	const auto call = [&](const std::string& id) {
		return uam::UamControlService::HandleRequestForTests(app, capability_id, {{"requestId", id}, {"method", "goal_get"}, {"arguments", nlohmann::json::object()}}, uam::time::SystemEpochMillisecondsNow());
	};
	UAM_ASSERT(call("granted").value("ok", false));
	app.settings.central_provider_configuration.mcp_overrides.front().enabled = false;
	UAM_ASSERT(call("next-launch-only").value("ok", false));
	uam::UamControlService::RevokeForChat(app, chat.id);
	UAM_ASSERT(!call("revoked").value("ok", true));
	UAM_ASSERT(session.uam_control_capability_id.empty());
	app.settings.central_provider_configuration.mcp_overrides.front().enabled = true;
	app.chats.front().uam_control_explicitly_disabled = true;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	const std::optional<ChatSession> restored = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(restored.has_value() && restored->uam_control_explicitly_disabled);
	app.chats.front() = *restored;
	setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, app.chats.front(), "session/new", setup));
	UAM_ASSERT(setup["params"]["mcpServers"].empty());
	UAM_ASSERT(session.uam_control_capability_id.empty());
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlHeartbeatsPreserveToolQuotaAndRootRevocationRemovesDescendants)
{
	uam_test::TempDir temp("control-heartbeat-quota");
	uam::AppState app; app.data_root = temp.root;
	ChatSession chat; chat.id = "root-chat"; chat.provider_id = "opencode-cli"; chat.execution_host_id = "local"; chat.uam_control_enabled = true;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::UamControlService::Initialize(app));
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back(); session.chat_id = chat.id; session.provider_id = chat.provider_id; session.running = true;
	nlohmann::json setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, app.chats.front(), "session/new", setup));
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	const auto call = [&](const std::string& id, const std::string& method, const nlohmann::json& arguments) {
		return uam::UamControlService::HandleRequestForTests(app, session.uam_control_capability_id, {{"requestId", id}, {"method", method}, {"arguments", arguments}}, now);
	};
	UAM_ASSERT(call("initialize", "_mcp_initialized", {{"connectionId", "connection"}}).value("ok", false));
	for (int index = 0; index < 60; ++index)
		UAM_ASSERT(call("heartbeat-" + std::to_string(index), "_mcp_heartbeat", {{"connectionId", "connection"}}).value("ok", false));
	for (int index = 0; index < 30; ++index)
		UAM_ASSERT(call("tool-" + std::to_string(index), "goal_get", nlohmann::json::object()).value("ok", false));
	UAM_ASSERT(!call("tool-over-limit", "goal_get", nlohmann::json::object()).value("ok", true));
	UAM_ASSERT(call("heartbeat-after-limit", "_mcp_heartbeat", {{"connectionId", "connection"}}).value("ok", false));
	const std::string old_capability = session.uam_control_capability_id;
	const std::filesystem::path directory = app.uam_control_capabilities.front().directory;
	ChatSession child = chat; child.id = "child-chat"; child.agent_run_id = "child-run";
	app.chats.push_back(child);
	AgentRun child_run; child_run.id = child.agent_run_id; child_run.root_chat_id = chat.id; child_run.transcript_chat_id = child.id; child_run.status = "running";
	app.agent_runs.push_back(child_run);
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& child_session = *app.acp_sessions.back(); child_session.chat_id = child.id; child_session.provider_id = child.provider_id; child_session.running = true;
	setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, child_session, app.chats.back(), "session/new", setup));
	UAM_ASSERT_EQ(app.uam_control_capabilities.size(), std::size_t{2});
	const std::filesystem::path child_directory = app.uam_control_capabilities.back().directory;
	uam::UamControlService::RevokeForChat(app, chat.id);
	UAM_ASSERT(app.uam_control_capabilities.empty());
	UAM_ASSERT(session.uam_control_capability_id.empty());
	UAM_ASSERT(child_session.uam_control_capability_id.empty());
	UAM_ASSERT(!uam::paths::IsDirectoryNoThrow(directory));
	UAM_ASSERT(!uam::paths::IsDirectoryNoThrow(child_directory));
	UAM_ASSERT(!uam::UamControlService::HandleRequestForTests(app, old_capability, {{"requestId", "stale"}, {"method", "_mcp_heartbeat"}, {"arguments", {{"connectionId", "connection"}}}}, now).value("ok", true));
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlReplayWindowEvictsOnlyTheOldestRequestId)
{
	uam_test::TempDir temp("control-replay-window");
	uam::AppState app; app.data_root = temp.root;
	ChatSession chat; chat.id = "replay-chat"; chat.provider_id = "opencode-cli"; chat.execution_host_id = "local"; chat.uam_control_enabled = true;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::UamControlService::Initialize(app));
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back(); session.chat_id = chat.id; session.provider_id = chat.provider_id; session.running = true;
	nlohmann::json setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, app.chats.front(), "session/new", setup));
	const int64_t now = uam::time::SystemEpochMillisecondsNow();
	const auto call = [&](const std::string& id, const std::string& method) {
		return uam::UamControlService::HandleRequestForTests(app, session.uam_control_capability_id, {{"requestId", id}, {"method", method}, {"arguments", {{"connectionId", "connection"}}}}, now);
	};
	const nlohmann::json replay{{"ok", false}, {"error", "Control request replay was rejected."}};
	UAM_ASSERT(call("oldest", "_mcp_initialized").value("ok", false));
	constexpr int kWindow = 256; // kMaxSeenRequests: one more than the window evicts exactly one ID.
	for (int index = 0; index < kWindow; ++index)
		UAM_ASSERT(call("heartbeat-" + std::to_string(index), "_mcp_heartbeat").value("ok", false));
	UAM_ASSERT_EQ(app.uam_control_capabilities.front().seen_request_ids.size(), std::size_t{kWindow});
	UAM_ASSERT_EQ(app.uam_control_capabilities.front().seen_request_order.size(), std::size_t{kWindow});
	for (int index = kWindow - 1; index >= 0; --index)
		UAM_ASSERT_EQ(call("heartbeat-" + std::to_string(index), "_mcp_heartbeat"), replay);
	UAM_ASSERT(call("oldest", "_mcp_initialized").value("ok", false));
	UAM_ASSERT_EQ(call("heartbeat-1", "_mcp_heartbeat"), replay);
	UAM_ASSERT(call("heartbeat-0", "_mcp_heartbeat").value("ok", false));
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(FullFrontendStatePushDoesNotReloadAnEntireLongTranscript)
{
	uam::AppState app;
	ChatSession chat; chat.id = "long-history"; chat.provider_id = "codex-cli";
	for (int index = 0; index < 1000; ++index) chat.messages.push_back(Message{MessageRole::User, "historical sentinel " + std::string(1024, 'x')});
	app.chats.push_back(chat); app.selected_chat_index = 0;
	const nlohmann::json push = nlohmann::json::parse(uam::StateUpdateForTests(app));
	UAM_ASSERT_EQ(push["type"], nlohmann::json("stateUpdate"));
	UAM_ASSERT(!push["data"]["chats"][0].contains("messages"));
	UAM_ASSERT_EQ(push["data"]["chats"][0]["messageCount"], nlohmann::json(1000));
	UAM_ASSERT(push.dump().find("historical sentinel") == std::string::npos);
	UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{1000});
}

UAM_TEST(UamControlLaunchIntentHonorsProviderHostOverridesAndChatOptOut)
{
	AppSettings settings;
	for (const std::string provider : {"codex-cli", "claude-cli", "antigravity-cli", "opencode-cli", "gemini-cli", "copilot-cli"})
	{
		ChatSession chat; chat.provider_id = provider; chat.execution_host_id = "local";
		settings.central_provider_configuration.mcp_overrides = {{provider, "local", "uam-mcp", true}};
		UAM_ASSERT(uam::UamControlService::EnabledForChat(settings, chat));
		chat.execution_host_id = "lab";
		UAM_ASSERT(!uam::UamControlService::EnabledForChat(settings, chat));
		chat.execution_host_id = "local"; chat.uam_control_explicitly_disabled = true;
		UAM_ASSERT(!uam::UamControlService::EnabledForChat(settings, chat));
		chat.uam_control_explicitly_disabled = false; chat.uam_control_enabled = true;
		settings.central_provider_configuration.mcp_overrides.front().enabled = false;
		UAM_ASSERT(!uam::UamControlService::EnabledForChat(settings, chat));
		settings.central_provider_configuration.mcp_overrides.clear();
		UAM_ASSERT(uam::UamControlService::EnabledForChat(settings, chat));
	}
}

namespace
{
	struct ControlAgentWaitFixture
	{
		uam_test::TempDir temp{"uam-control-manager-wait"};
		uam_test::ScopedEnvVar codex{"CODEX_HOME", (temp.root / "codex").string()};
		uam_test::ScopedEnvVar claude{"CLAUDE_CONFIG_DIR", (temp.root / "claude").string()};
		uam_test::ScopedEnvVar config{"XDG_CONFIG_HOME", (temp.root / "config").string()};
		uam::AppState app;
		std::string root_id, capability_id;
		fs::path capability_directory;
		ControlAgentWaitFixture()
		{
			app.data_root = temp.root / "data";
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
			fs::create_directories(temp.root / "workspace");
			fs::create_directories(app.data_root / "agents");
			UAM_ASSERT(uam::io::WriteTextFile(app.data_root / "agents" / "wait-worker.md",
			    "---\nversion: 1\nname: wait-worker\ndescription: Wait graph fixture\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: [plan]\n---\nInspect the fixture.\n"));
			ChatSession root = ChatDomainService().CreateNewChat("", "codex-cli");
			root_id = root.id;
			root.workspace_directory = (temp.root / "workspace").string();
			root.execution_host_id = "local";
			root.uam_control_enabled = true;
			root.command_safety_tier = "yolo";
			root.approval_mode = "default";
			root.native_session_id = "fixture-native-parent";
			app.chats.push_back(root);
			UAM_ASSERT(uam::UamControlService::Initialize(app));
			app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
			auto& session = *app.acp_sessions.front();
			session.chat_id = root.id;
			session.provider_id = root.provider_id;
			session.process_execution_host_id = root.execution_host_id;
			session.session_id = root.native_session_id;
			session.codex_thread_id = session.session_id;
			session.codex_turn_id = "fixture-native-turn";
			session.last_process_id = "fixture-native-process";
			session.running = session.processing = session.initialized = session.session_ready = true;
			session.turn_serial = 1;
			nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
			UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, app.chats.front(), "session/new", setup));
			capability_id = session.uam_control_capability_id;
			capability_directory = app.uam_control_capabilities.front().directory;
			UAM_ASSERT(Call("connection", "_mcp_initialized", {{"connectionId", "manager-test-connection"}}).value("ok", false));
		}
		~ControlAgentWaitFixture() { uam::UamControlService::Shutdown(app); }
		nlohmann::json Call(const std::string& id, const std::string& method, const nlohmann::json& arguments)
		{
			return uam::UamControlService::HandleRequestForTests(app, capability_id,
			    {{"requestId", id}, {"method", method}, {"arguments", arguments}}, uam::time::SystemEpochMillisecondsNow());
		}
		std::string Delegate(const std::string& agent)
		{
			const auto response = Call("delegate-" + agent, "agent_delegate", {{"agentId", agent}, {"task", "Inspect the private fixture."}});
			UAM_ASSERT(response.value("ok", false));
			const std::string id = response.at("result").at("runId");
			UAM_ASSERT(app.uam_control_capabilities.front().owned_agent_run_ids.contains(id));
			return id;
		}
		AgentRun& Run(const std::string& id)
		{
			const auto run = std::ranges::find(app.agent_runs, id, &AgentRun::id);
			UAM_ASSERT(run != app.agent_runs.end());
			return *run;
		}
	};
}

UAM_TEST(UamControlAgentWaitCyclicAncestryRetiresWithoutOwnerHang)
{
	// Contain the pre-fix infinite owner loop using the existing exact-test subprocess entry point.
	// This adds no native fixture mode, provider process, detached thread, or production timeout.
	if (uam::env::GetNonEmptyString("UAM_TEST_WAIT_CYCLE_CHILD") != std::optional<std::string>{"1"})
	{
		uam_test::TempDir temp("uam-control-wait-cycle-watchdog");
		auto& service = PlatformServicesFactory::Instance().process_service;
		uam::platform::StdioProcessPlatformFields process;
		std::string error;
		UAM_ASSERT(service.StartStdioProcess(process, temp.root,
		    {service.ResolveCurrentExecutablePath().string(), "UamControlAgentWaitCyclicAncestryRetiresWithoutOwnerHang"},
		    &error, {{"UAM_TEST_WAIT_CYCLE_CHILD", "1"}}));
		struct Stop
		{
			uam::platform::StdioProcessPlatformFields& process;
			~Stop()
			{
				auto& service = PlatformServicesFactory::Instance().process_service;
				service.StopStdioProcess(process, true);
				service.CloseStdioProcessHandles(process);
			}
		} stop{process};
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		std::string diagnostics;
		std::array<char, 4096> buffer{};
		int exit_code = -1;
		while (std::chrono::steady_clock::now() < deadline)
		{
			for (const bool stderr_stream : {false, true})
			{
				const auto size = stderr_stream ? service.ReadStdioProcessStderr(process, buffer.data(), buffer.size(), &error)
				                                : service.ReadStdioProcessStdout(process, buffer.data(), buffer.size(), &error);
				if (size > 0 && diagnostics.size() < 8192) diagnostics.append(buffer.data(), std::min<std::size_t>(size, 8192 - diagnostics.size()));
			}
			if (service.PollStdioProcessExited(process, &exit_code))
			{
				if (exit_code != 0) throw std::runtime_error("Cycle fixture failed: " + diagnostics);
				return;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		throw std::runtime_error("Cyclic wait ancestry hung the owner test subprocess past its 15-second containment deadline.");
	}

	ControlAgentWaitFixture fixture;
	const std::string ancestor_id = fixture.Delegate("wait-worker");
	fixture.Run(ancestor_id).status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.Run(ancestor_id)));
	std::string child_id, error;
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, fixture.root_id, ancestor_id,
	    "plan", "Inspect one descendant.", &child_id, &error));
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().owned_agent_run_ids.contains(child_id));
	UAM_ASSERT(fixture.Call("pending-cycle-wait", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
	const auto audit_count = fixture.app.chats.front().uam_control_audit.size();
	// Corrupt only this test graph: a two-node cycle excludes the genuinely granted ancestor.
	AgentRun other = fixture.Run(child_id);
	other.id = "cycle-other";
	other.parent_run_id = child_id;
	fixture.app.agent_runs.push_back(other);
	fixture.Run(child_id).parent_run_id = other.id;
	const auto started = std::chrono::steady_clock::now();
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(500));
	// The broken graph is answered once with an explicit error and no child data; it is never walked or left to time out.
	const auto response_path = fixture.capability_directory / "responses" / "pending-cycle-wait.json";
	const auto reply_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while ((!fs::exists(response_path) || fixture.app.uam_control_capabilities.front().pending_agent_wait) && std::chrono::steady_clock::now() < reply_deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(fs::exists(response_path));
	const auto refused = nlohmann::json::parse(uam::io::ReadTextFile(response_path));
	UAM_ASSERT(!refused.value("ok", true) && !refused.contains("result"));
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_agent_wait);
	UAM_ASSERT_EQ(fixture.app.chats.front().uam_control_audit.size(), audit_count + 1);
	UAM_ASSERT_EQ(fixture.Run(child_id).status, std::string("queued"));
	UAM_ASSERT_EQ(fixture.Run(ancestor_id).status, std::string("running"));
	const auto retry_started = std::chrono::steady_clock::now();
	const auto rejected = fixture.Call("cyclic-admission", "agent_wait", {{"runId", child_id}});
	UAM_ASSERT(std::chrono::steady_clock::now() - retry_started < std::chrono::milliseconds(500));
	UAM_ASSERT(!rejected.value("ok", true));
	UAM_ASSERT(!rejected.contains("result"));
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_agent_wait);
	UAM_ASSERT_EQ(fixture.Run(child_id).parent_run_id, other.id);
	UAM_ASSERT_EQ(fixture.Run(other.id).parent_run_id, child_id);
}

UAM_TEST(UamControlAgentWaitOnAChildThatWaitsForAPersonHoldsTheCallersDeadlineToo)
{
	ControlAgentWaitFixture fixture;
	auto& app = fixture.app;
	const std::string caller_id = fixture.Delegate("wait-worker");
	fixture.Run(caller_id).status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, fixture.Run(caller_id)));
	std::string child_id, error;
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(app, fixture.root_id, caller_id, "plan", "Inspect one descendant.", &child_id, &error));
	fixture.Run(child_id).status = "running"; // Already started, so no poll here launches a provider.
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, fixture.Run(child_id)));
	UAM_ASSERT(fixture.Call("wait-for-child", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	UAM_ASSERT(uam::UamControlService::AwaitedRunId(app, fixture.root_id) == child_id);
	UAM_ASSERT(uam::UamControlService::AwaitedRunId(app, fixture.Run(child_id).transcript_chat_id).empty());
	// The waiting turn is the calling run's own.
	app.uam_control_capabilities.front().session_chat_id = fixture.Run(caller_id).transcript_chat_id;
	auto& child = *app.acp_sessions.emplace_back(std::make_unique<uam::AcpSessionState>());
	child.chat_id = fixture.Run(child_id).transcript_chat_id;
	child.running = true;
	const auto limit_after = [&](const std::string& run_id, int64_t from, int64_t to)
	{
		app.agent_run_last_poll_steady_ms = from;
		app.agent_run_deadline_steady_ms = {{run_id, 100000}};
		(void)uam::AgentRunScheduler::PollAtForTests(app, to);
		return app.agent_run_deadline_steady_ms.at(run_id);
	};
	UAM_ASSERT_EQ(limit_after(caller_id, 1000, 2000), std::int64_t{100000});
	child.pending_permission.request_id_json = "1";
	UAM_ASSERT_EQ(limit_after(caller_id, 2000, 9000), std::int64_t{107000});
	UAM_ASSERT_EQ(limit_after(child_id, 9000, 10000), std::int64_t{101000});
}

UAM_TEST(UamControlAgentWaitPostReplaceFailureNeverRepublishesConsumedReply)
{
	ControlAgentWaitFixture fixture;
	const std::string child_id = fixture.Delegate("plan");
	fixture.Run(child_id).status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.Run(child_id)));
	UAM_ASSERT(fixture.Call("post-replace-wait", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	fixture.Run(child_id).status = "completed";
	fixture.Run(child_id).result_excerpt = "Exact terminal result before response directory sync.";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.Run(child_id)));
	struct Gate
	{
		std::atomic<int> replacements{0};
		std::atomic<bool> release{false};
	};
	const auto gate = std::make_shared<Gate>();
	struct Release
	{
		std::shared_ptr<Gate> gate;
		~Release() { gate->release.store(true, std::memory_order_release); }
	} release{gate};
	const std::function<bool(uam::io::AtomicWriteStage)> hook = [gate](uam::io::AtomicWriteStage stage)
	{
		if (stage != uam::io::AtomicWriteStage::AfterReplaceBeforeDirectorySync) return true;
		gate->replacements.fetch_add(1, std::memory_order_release);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!gate->release.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		return false; // Actual rename already happened; reject its directory-sync completion.
	};
	const fs::path response_path = fixture.capability_directory / "responses" / "post-replace-wait.json";
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (gate->replacements.load(std::memory_order_acquire) == 0 && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app, hook);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT_EQ(gate->replacements.load(std::memory_order_acquire), 1);
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
	UAM_ASSERT(fs::exists(response_path));
	const auto first = ReadPublishedReply(response_path);
	UAM_ASSERT(first.value("ok", false));
	UAM_ASSERT_EQ(first["result"]["runId"], nlohmann::json(child_id));
	UAM_ASSERT_EQ(first["result"]["status"], nlohmann::json("completed"));
	UAM_ASSERT_EQ(first["result"]["result"], nlohmann::json(fixture.Run(child_id).result_excerpt));
	// Consume the real first response BEFORE publisher harvest, exactly the hazardous ordering.
	UAM_ASSERT(fs::remove(response_path));
	gate->release.store(true, std::memory_order_release);
	const auto retirement_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (fixture.app.uam_control_capabilities.front().pending_agent_wait && std::chrono::steady_clock::now() < retirement_deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app, hook);
		UAM_ASSERT_EQ(gate->replacements.load(std::memory_order_acquire), 1);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_agent_wait);
	UAM_ASSERT_EQ(fixture.app.uam_wait_retirements.size(), std::size_t{1});
	// Longer than the unchanged one-second retry interval, with owner/lease epoch still current.
	const auto observe_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
	while (std::chrono::steady_clock::now() < observe_until)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app, hook);
		UAM_ASSERT(!fs::exists(response_path));
		UAM_ASSERT_EQ(gate->replacements.load(std::memory_order_acquire), 1);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(fixture.app.acp_sessions.front()->running && fixture.app.acp_sessions.front()->processing);
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().mcp_initialized);
	UAM_ASSERT_EQ(fixture.app.uam_control_capabilities.front().mcp_connection_id, std::string("manager-test-connection"));
	UAM_ASSERT_EQ(fixture.Run(child_id).status, std::string("completed"));
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(std::ranges::count_if(saved->uam_control_audit, [](const auto& record)
	    { return record.method == "agent_wait" && record.request_id == "post-replace-wait"; }), 1);
}


UAM_TEST(UamControlAgentWaitReturnsResultAfterRealSchedulerRetiresChildRuntime)
{
	ControlAgentWaitFixture fixture;
	const std::string child_id = fixture.Delegate("plan");
	auto& child = fixture.Run(child_id);
	const std::string transcript_id = child.transcript_chat_id;
	const std::string result_text = "Original owned child result survives normal scheduler retirement.";
	child.status = "running";
	child.expected_turn_serial = 1;
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, child));
	ChatSession* transcript = ChatDomainService().FindChatById(fixture.app, transcript_id);
	UAM_ASSERT(transcript);
	const auto transcript_birth = transcript->metadata_incarnation;
	transcript->messages.push_back(Message{MessageRole::Assistant, result_text});
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, *transcript));
	// Public delegation and real admission establish the original read's authority.
	const std::string request_id = "wait-through-scheduler-retirement";
	UAM_ASSERT(fixture.Call(request_id, "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
	// Settle one provider turn through the existing native-session seam. The scheduler,
	// not this test, must publish terminal status/result and retire the runtime transcript.
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = transcript_id;
	session->managed_agent_run_id = child_id;
	session->provider_id = child.provider_id;
	session->last_settled_turn_serial = 1;
	session->last_turn_outcome = "completed";
	fixture.app.acp_sessions.push_back(std::move(session));
	UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, uam::time::SystemEpochMillisecondsNow()));
	UAM_ASSERT_EQ(fixture.Run(child_id).status, std::string("completed"));
	UAM_ASSERT_EQ(fixture.Run(child_id).result_excerpt, result_text);
	UAM_ASSERT(!ChatDomainService().FindChatById(fixture.app, transcript_id));
	UAM_ASSERT(!uam::FindAcpSessionForChat(fixture.app, transcript_id));
	UAM_ASSERT(fixture.app.acp_sessions.front()->running && fixture.app.acp_sessions.front()->processing);
	const auto ledger = uam::AgentRunLedger::LoadAll(fixture.app.data_root);
	UAM_ASSERT(ledger.errors.empty());
	UAM_ASSERT_EQ(ledger.runs.size(), std::size_t{1});
	UAM_ASSERT_EQ(ledger.runs.front().status, std::string("completed"));
	UAM_ASSERT_EQ(ledger.runs.front().result_excerpt, result_text);
	UAM_ASSERT(transcript_birth); // Original birth existed; no replacement transcript is fabricated.
	const fs::path response_path = fixture.capability_directory / "responses" / (request_id + ".json");
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	// Normal terminal cleanup must not silently abandon the original admitted read.
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait || fs::exists(response_path));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!fs::exists(response_path) && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(fs::exists(response_path));
	const auto response = ReadPublishedReply(response_path);
	UAM_ASSERT(response.value("ok", false));
	UAM_ASSERT_EQ(response["result"]["runId"], nlohmann::json(child_id));
	UAM_ASSERT_EQ(response["result"]["status"], nlohmann::json("completed"));
	UAM_ASSERT_EQ(response["result"]["result"], nlohmann::json(result_text));
	UAM_ASSERT_EQ(response["result"]["timedOut"], nlohmann::json(false));
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(std::ranges::count_if(saved->uam_control_audit, [&](const auto& record)
	    { return record.method == "agent_wait" && record.request_id == request_id; }), 1);
}


namespace
{
	void RetireWaitFixtureChildThroughScheduler(ControlAgentWaitFixture& fixture, const std::string& child_id)
	{
		auto& run = fixture.Run(child_id);
		run.status = "running";
		run.expected_turn_serial = 1;
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
		const std::string transcript_id = run.transcript_chat_id;
		ChatSession* transcript = ChatDomainService().FindChatById(fixture.app, transcript_id);
		UAM_ASSERT(transcript);
		const auto original_birth = transcript->metadata_incarnation;
		transcript->messages.push_back(Message{MessageRole::Assistant, "Exact already-retired owned result."});
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, *transcript));
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = transcript_id;
		session->managed_agent_run_id = child_id;
		session->provider_id = run.provider_id;
		session->last_settled_turn_serial = 1;
		session->last_turn_outcome = "completed";
		fixture.app.acp_sessions.push_back(std::move(session));
		UAM_ASSERT(uam::AgentRunScheduler::PollAtForTests(fixture.app, uam::time::SystemEpochMillisecondsNow()));
		UAM_ASSERT_EQ(fixture.Run(child_id).status, std::string("completed"));
		UAM_ASSERT(!ChatDomainService().FindChatById(fixture.app, transcript_id));
		UAM_ASSERT_EQ(fixture.app.hidden_agent_chat_ownership.chats.size(), std::size_t{1});
		UAM_ASSERT(fixture.app.hidden_agent_chat_ownership.chats.front().managed_terminal_retirement_witness);
		UAM_ASSERT_EQ(fixture.app.hidden_agent_chat_ownership.chats.front().managed_terminal_retirement_witness->original_birth, original_birth);
		UAM_ASSERT(fixture.app.acp_sessions.front()->running && fixture.app.acp_sessions.front()->processing);
	}
}

UAM_TEST(UamControlAgentWaitReadsAlreadyCompletedOwnedRetirement)
{
	ControlAgentWaitFixture fixture;
	const std::string child_id = fixture.Delegate("plan");
	RetireWaitFixtureChildThroughScheduler(fixture, child_id);
	UAM_ASSERT(fixture.Call("late-terminal-wait", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	const auto response_path = fixture.capability_directory / "responses" / "late-terminal-wait.json";
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!fs::exists(response_path) && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(fs::exists(response_path));
	const auto response = ReadPublishedReply(response_path);
	UAM_ASSERT(response.value("ok", false));
	UAM_ASSERT_EQ(response["result"]["runId"], nlohmann::json(child_id));
	UAM_ASSERT_EQ(response["result"]["status"], nlohmann::json("completed"));
	UAM_ASSERT_EQ(response["result"]["result"], nlohmann::json("Exact already-retired owned result."));
	UAM_ASSERT_EQ(response["result"]["timedOut"], nlohmann::json(false));
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(std::ranges::count_if(saved->uam_control_audit, [](const auto& record)
	    { return record.method == "agent_wait" && record.request_id == "late-terminal-wait"; }), 1);
}

namespace
{
	nlohmann::json AwaitWaitResponse(ControlAgentWaitFixture& fixture, const std::string& request_id)
	{
		const auto path = fixture.capability_directory / "responses" / (request_id + ".json");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!fs::exists(path) && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		UAM_ASSERT(fs::exists(path));
		// The owner observes its finished publication on a later tick.
		while (fixture.app.uam_control_capabilities.front().pending_agent_wait && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return nlohmann::json::parse(uam::io::ReadTextFile(path));
	}
	ChatSession& WaitChildTranscript(ControlAgentWaitFixture& fixture, const std::string& child_id)
	{
		ChatSession* transcript = ChatDomainService().FindChatById(fixture.app, fixture.Run(child_id).transcript_chat_id);
		UAM_ASSERT(transcript);
		return *transcript;
	}
	void AddRoutedHost(ControlAgentWaitFixture& fixture)
	{
		auto routed = uam::execution_hosts::LocalHost();
		routed.id = "routed-host";
		fixture.app.settings.execution_hosts.push_back(std::move(routed));
	}
}

UAM_TEST(UamControlAgentWaitReadsChildOnAnotherExecutionHost)
{
	ControlAgentWaitFixture fixture;
	AddRoutedHost(fixture);
	const std::string child_id = fixture.Delegate("plan");
	// Automatic routing starts a child on its source folder's host, which need not be the parent's.
	ChatSession& transcript = WaitChildTranscript(fixture, child_id);
	transcript.execution_host_id = "routed-host";
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, transcript));
	const auto admitted = fixture.Call("wait-other-host", "agent_wait", {{"runId", child_id}});
	UAM_ASSERT(admitted.value("pendingAgentWait", false));
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
	RetireWaitFixtureChildThroughScheduler(fixture, child_id);
	const auto response = AwaitWaitResponse(fixture, "wait-other-host");
	UAM_ASSERT(response.value("ok", false));
	UAM_ASSERT_EQ(response["result"]["runId"], nlohmann::json(child_id));
	UAM_ASSERT_EQ(response["result"]["status"], nlohmann::json("completed"));
	UAM_ASSERT_EQ(response["result"]["timedOut"], nlohmann::json(false));
}

UAM_TEST(UamControlAgentWaitFollowsQueuedChildToItsRoutedHost)
{
	ControlAgentWaitFixture fixture;
	AddRoutedHost(fixture);
	const std::string child_id = fixture.Delegate("plan");
	// Queued and not yet assigned: automatic routing still decides where this child runs.
	WaitChildTranscript(fixture, child_id).routing_mode = "automatic";
	UAM_ASSERT(fixture.Call("wait-routed-later", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
	ChatSession& transcript = WaitChildTranscript(fixture, child_id);
	transcript.execution_host_id = "routed-host";
	transcript.routing_assigned_connection_identity = "fixture-routed-connection";
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, transcript));
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	// The read follows the child; it is not dropped so that the parent delegates the work again.
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
	RetireWaitFixtureChildThroughScheduler(fixture, child_id);
	const auto response = AwaitWaitResponse(fixture, "wait-routed-later");
	UAM_ASSERT(response.value("ok", false));
	UAM_ASSERT_EQ(response["result"]["status"], nlohmann::json("completed"));
}

UAM_TEST(UamControlAgentWaitAnswersLostChildScopeWithExplicitError)
{
	ControlAgentWaitFixture fixture;
	const std::string child_id = fixture.Delegate("plan");
	UAM_ASSERT(fixture.Call("wait-lost-scope", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
	// The child's transcript is replaced under the pending read; the caller's own turn is unchanged.
	WaitChildTranscript(fixture, child_id).metadata_incarnation = std::make_shared<const std::uint8_t>(0);
	const auto response = AwaitWaitResponse(fixture, "wait-lost-scope");
	UAM_ASSERT(!response.value("ok", true));
	UAM_ASSERT(response.value("error", "").find("agent_status") != std::string::npos);
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_agent_wait);
	UAM_ASSERT_EQ(fixture.Run(child_id).status, std::string("queued")); // The child itself is untouched.
	UAM_ASSERT(fixture.app.acp_sessions.front()->running && fixture.app.acp_sessions.front()->processing);
}

UAM_TEST(UamControlAgentWaitRejectsUnprovenOrReplacedTerminalRetirement)
{
	for (int mode = 0; mode < 13; ++mode)
	{
		ControlAgentWaitFixture fixture;
		const std::string child_id = fixture.Delegate("plan");
		const std::string transcript_id = fixture.Run(child_id).transcript_chat_id;
		UAM_ASSERT(fixture.Call("guarded-terminal-wait", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
		const auto audits_before = fixture.app.chats.front().uam_control_audit.size();
		RetireWaitFixtureChildThroughScheduler(fixture, child_id);
		auto& hidden = fixture.app.hidden_agent_chat_ownership.chats;
		if (mode == 0)
		{
			ChatSession replacement;
			replacement.id = transcript_id;
			replacement.agent_run_id = child_id;
			replacement.provider_id = fixture.Run(child_id).provider_id;
			replacement.execution_host_id = "local";
			UAM_ASSERT(replacement.metadata_incarnation != hidden.front().metadata_incarnation);
			fixture.app.chats.push_back(std::move(replacement)); // Old matching hidden birth remains.
		}
		if (mode == 1) hidden.front().managed_terminal_retirement_witness.reset();
		if (mode == 2) hidden.clear();
		if (mode == 3) fixture.Run(child_id).status = "running";
		if (mode == 4) hidden.front().agent_run_id = "foreign-run";
		if (mode == 5) hidden.front().execution_host_id = "foreign-host";
		if (mode == 6) hidden.front().provider_id = "opencode-cli";
		if (mode == 7) hidden.front().created_at += "-foreign";
		if (mode == 8) fixture.app.hidden_agent_chat_ownership.data_root = fixture.temp.root / "foreign-data";
		if (mode == 9) { const auto duplicate = hidden.front(); hidden.push_back(duplicate); }
		if (mode == 10)
		{
			AgentRun duplicate = fixture.Run(child_id);
			duplicate.id = "different-run-same-transcript";
			fixture.app.agent_runs.push_back(std::move(duplicate));
		}
		if (mode == 11)
		{
			const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, transcript_id);
			UAM_ASSERT(saved.has_value());
			hidden.clear();
			ChatHistorySyncService().RetainHiddenAgentChatOwnership(fixture.app, *saved);
			UAM_ASSERT(!hidden.front().managed_terminal_retirement_witness); // Catalogue cannot mint retirement.
		}
		if (mode == 12) fixture.Run(child_id).root_chat_id = "foreign-root";
		// The original read is answered once with an explicit error and no child data, never left to time out.
		const auto refused = AwaitWaitResponse(fixture, "guarded-terminal-wait");
		UAM_ASSERT(!refused.value("ok", true) && !refused.contains("result"));
		UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_agent_wait);
		UAM_ASSERT_EQ(fixture.app.chats.front().uam_control_audit.size(), audits_before + 1);
		UAM_ASSERT_EQ(fixture.app.chats.front().uam_control_audit.back().result, std::string("rejected"));
		UAM_ASSERT(fixture.app.acp_sessions.front()->running && fixture.app.acp_sessions.front()->processing);
		// A fresh wait cannot adopt unproven hidden metadata either. A genuinely replaced
		// live row is governed by a new capture, so mode0 tests only the original read.
		if (mode != 0)
			UAM_ASSERT(!fixture.Call("reject-late-lookalike", "agent_wait", {{"runId", child_id}}).value("ok", true));
	}
}


UAM_TEST(UamControlAgentWaitRetirementSurvivesUnrelatedSidebarMerge)
{
	for (int audit_pending = 0; audit_pending < 2; ++audit_pending)
	{
		ControlAgentWaitFixture fixture;
		const std::string child_id = fixture.Delegate("plan");
		UAM_ASSERT(fixture.Call("wait-through-sidebar-refresh", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
		RetireWaitFixtureChildThroughScheduler(fixture, child_id);
		const auto proof = fixture.app.hidden_agent_chat_ownership.chats.front().managed_terminal_retirement_witness;
		const auto inspection_birth = fixture.app.hidden_agent_chat_ownership.chats.front().metadata_incarnation;
		if (audit_pending)
		{
			// One real manager pass seals the result and schedules its owned audit save;
			// the next pass has not yet advanced the asynchronous publication pipeline.
			(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
			UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
			UAM_ASSERT_EQ(std::ranges::count_if(fixture.app.chats.front().uam_control_audit, [](const auto& record)
			    { return record.method == "agent_wait" && record.request_id == "wait-through-sidebar-refresh"; }), 1);
		}
		ChatSession unrelated = ChatDomainService().CreateNewChat("Unrelated native import", "codex-cli");
		unrelated.workspace_directory = (fixture.temp.root / "workspace").string();
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, unrelated));
		ChatHistorySyncService().MergeSidebarChatsPreservingCurrent(fixture.app, {unrelated.id});
		UAM_ASSERT(ChatDomainService().FindChatById(fixture.app, unrelated.id));
		UAM_ASSERT_EQ(fixture.app.hidden_agent_chat_ownership.chats.size(), std::size_t{1});
		const auto& refreshed = fixture.app.hidden_agent_chat_ownership.chats.front();
		UAM_ASSERT(refreshed.metadata_incarnation != inspection_birth); // Fresh inspection metadata stays fresh.
		UAM_ASSERT_EQ(refreshed.managed_terminal_retirement_witness, proof); // Never minted from the new summary.
		const auto response_path = fixture.capability_directory / "responses" / "wait-through-sidebar-refresh.json";
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!fs::exists(response_path) && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		UAM_ASSERT(fs::exists(response_path));
		const auto response = ReadPublishedReply(response_path);
		UAM_ASSERT(response.value("ok", false));
		UAM_ASSERT_EQ(response["result"]["runId"], nlohmann::json(child_id));
		UAM_ASSERT_EQ(response["result"]["status"], nlohmann::json("completed"));
		UAM_ASSERT_EQ(response["result"]["result"], nlohmann::json("Exact already-retired owned result."));
		UAM_ASSERT_EQ(response["result"]["timedOut"], nlohmann::json(false));
		const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT_EQ(std::ranges::count_if(saved->uam_control_audit, [](const auto& record)
		    { return record.method == "agent_wait" && record.request_id == "wait-through-sidebar-refresh"; }), 1);
	}
}

UAM_TEST(UamControlAgentWaitSidebarMergeRejectsChangedOrUnprovenRetirement)
{
	for (int mode = 0; mode < 11; ++mode)
	{
		ControlAgentWaitFixture fixture;
		const std::string child_id = fixture.Delegate("plan");
		const std::string transcript_id = fixture.Run(child_id).transcript_chat_id;
		UAM_ASSERT(fixture.Call("reject-changed-sidebar-binding", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
		RetireWaitFixtureChildThroughScheduler(fixture, child_id);
		const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, transcript_id);
		UAM_ASSERT(saved.has_value());
		ChatSession summary_source = *saved;
		if (mode == 0) summary_source.provider_id = "opencode-cli";
		if (mode == 1) summary_source.execution_host_id = "foreign-host";
		if (mode == 2) summary_source.workspace_directory += "-different";
		if (mode == 3) summary_source.workspace_worktree_directory += "-different";
		if (mode == 4) summary_source.native_session_id = "11111111-2222-4333-8444-555555555555";
		if (mode == 5) summary_source.created_at += "-different";
		if (mode == 6) summary_source.agent_run_id = "foreign-run";
		if (mode == 7) fixture.Run(child_id).definition_snapshot += "-different";
		if (mode == 8) fixture.app.hidden_agent_chat_ownership.chats.front().managed_terminal_retirement_witness.reset();
		if (mode == 9)
		{
			const auto duplicate = fixture.app.hidden_agent_chat_ownership.chats.front();
			fixture.app.hidden_agent_chat_ownership.chats.push_back(duplicate);
		}
		if (mode == 10)
		{
			ChatSession replacement = summary_source;
			replacement.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
			fixture.app.chats.push_back(std::move(replacement));
		}
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, summary_source));
		if (mode == 4)
		{
			const auto readback = ChatRepository::LoadLocalChat(fixture.app.data_root, transcript_id);
			UAM_ASSERT(readback.has_value());
			UAM_ASSERT_EQ(readback->native_session_id, summary_source.native_session_id);
			UAM_ASSERT(readback->native_session_id != saved->native_session_id);
		}
		ChatHistorySyncService().MergeSidebarChatsPreservingCurrent(fixture.app);
		std::cerr << "terminal-retirement sidebar mode=" << mode << '\n';
		UAM_ASSERT(std::ranges::none_of(fixture.app.hidden_agent_chat_ownership.chats, [](const auto& chat)
		    { return bool(chat.managed_terminal_retirement_witness); }));
		const auto audit_count = ChatDomainService().FindChatById(fixture.app, fixture.root_id)->uam_control_audit.size();
		const auto refused = AwaitWaitResponse(fixture, "reject-changed-sidebar-binding");
		UAM_ASSERT(!refused.value("ok", true) && !refused.contains("result"));
		UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_agent_wait);
		UAM_ASSERT_EQ(ChatDomainService().FindChatById(fixture.app, fixture.root_id)->uam_control_audit.size(), audit_count + 1);
	}
}

#if UAM_ENABLE_RUNTIME_CODEX_CLI
namespace
{
	/// A live Codex origin turn whose next delegation stages the same-live-parent continuation on the root.
	void BeginOrdinaryOrigin(ControlAgentWaitFixture& fixture)
	{
		auto& root = fixture.app.chats.front();
		auto& session = *fixture.app.acp_sessions.front();
		root.native_session_id = "caac7903-01e1-48e9-bf3f-e75ae01d6cc1";
		session.session_id = session.codex_thread_id = root.native_session_id;
		session.protocol_kind = "codex-app-server";
		Message input{MessageRole::User, "Delegate a bounded child and continue my original task."};
		input.created_at = uam::time::TimestampNow(); root.messages.push_back(std::move(input));
		session.turn_first_user_message_index = session.turn_user_message_index = 0;
		// Drive the real common response dispatcher, not a manufactured continuation proof.
		session.prompt_request_id = 91; session.pending_request_methods[91] = "turn/start";
		uam::acp_detail::HandleAcpResponse(fixture.app, session, root,
		    {{"jsonrpc", "2.0"}, {"id", 91}, {"result", {{"turn", {{"id", session.codex_turn_id}, {"status", "inProgress"}}}}}});
		UAM_ASSERT_EQ(session.codex_origin_rpc_turn_id, session.codex_turn_id);
		UAM_ASSERT_EQ(session.codex_origin_rpc_turn_serial, session.turn_serial);
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root));
	}
	/// Public accepted delegation, actual repository publication and real scheduler retirement.
	std::string OrdinaryContinuationChild(ControlAgentWaitFixture& fixture)
	{
		BeginOrdinaryOrigin(fixture);
		const auto delegated = fixture.Call("ordinary-continuation-child", "agent_delegate",
		    {{"agentId", "plan"}, {"task", "Return the exact fixture result without tools."}});
		UAM_ASSERT(delegated.value("ok", false));
		UAM_ASSERT_EQ(delegated["result"]["resultDelivery"], nlohmann::json("automatic-pending"));
		const std::string child_id = delegated["result"]["runId"];
		RetireWaitFixtureChildThroughScheduler(fixture, child_id);
		return child_id;
	}
	void EndOrdinaryOrigin(ControlAgentWaitFixture& fixture, const std::string& status = "completed")
	{
		auto& session = *fixture.app.acp_sessions.front();
		auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id);
		UAM_ASSERT(root);
		ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpHandleMessage(fixture.app, session, *root,
		    {{"method", "turn/completed"}, {"params", {{"threadId", session.codex_thread_id},
		    {"turn", {{"id", session.codex_turn_id}, {"status", status}, {"error", nullptr}}}}}}, nullptr);
	}
	void AssertNoContinuationPacket(ControlAgentWaitFixture& fixture)
	{
		for (unsigned index = 0; index < 8; ++index) (void)uam::ManagedParentContinuationService::Poll(fixture.app);
		UAM_ASSERT(!fixture.app.acp_sessions.front()->pending_prompt_delivery);
		const auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id);
		UAM_ASSERT(root && root->managed_parent_result);
		UAM_ASSERT(root->managed_parent_result->stage != "admitted" && root->managed_parent_result->stage != "write-unconfirmed");
	}
}

UAM_TEST(ManagedParentContinuationRequiresExactNormalOriginCompletion)
{
	for (int mode = 0; mode < 4; ++mode)
	{
		ControlAgentWaitFixture fixture; (void)OrdinaryContinuationChild(fixture);
		auto& session = *fixture.app.acp_sessions.front();
		if (mode == 0) EndOrdinaryOrigin(fixture, "failed");
		if (mode == 1) { session.cancel_requested = true; EndOrdinaryOrigin(fixture); }
		if (mode == 2) { session.manual_compaction_pending = true; EndOrdinaryOrigin(fixture); }
		if (mode == 3) uam::acp_detail::CompletePromptTurn(session, uam::acp_detail::kAcpLifecycleReady);
		AssertNoContinuationPacket(fixture); // Ready/failed/maintenance/cancel never mints normal completion.
	}
}

UAM_TEST(ManagedParentContinuationNewHumanAndHeldInputsTakePrecedence)
{
	for (int mode = 0; mode < 7; ++mode)
	{
		ControlAgentWaitFixture fixture; (void)OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
		auto& session = *fixture.app.acp_sessions.front();
		auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
		if (mode == 0)
		{
			// Actual public new input revokes FIRST; an existing transport guard then refuses its wire attempt.
			session.transport_ownership_error = "fixture existing transport guard";
			std::string error; UAM_ASSERT(!uam::SendAcpPrompt(fixture.app, fixture.root_id, "New human work wins.", &error));
			UAM_ASSERT(!error.empty());
		}
		if (mode == 1) root->acp_queue_held = true;
		if (mode == 2) session.queue_held = true;
		if (mode == 3) session.pending_permission.request_id_json = "17";
		if (mode == 4) fixture.app.worktree_operation_chat_ids.insert(fixture.root_id);
		if (mode == 5) root->acp_queue_storage_error = true;
		if (mode == 6) session.pending_user_input.request_id_json = "18";
		const auto messages = root->messages;
		AssertNoContinuationPacket(fixture);
		UAM_ASSERT_EQ(root->messages, messages);
	}
}

UAM_TEST(ManagedParentContinuationRejectsRecreatedOrReboundAuthority)
{
	for (int mode = 0; mode < 10; ++mode)
	{
		ControlAgentWaitFixture fixture; (void)OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
		auto& session = *fixture.app.acp_sessions.front();
		auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
		if (mode == 0) root->metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mode == 1) session.permission_review_incarnation = std::make_shared<const char>(0);
		if (mode == 2) session.last_process_id += "-replacement";
		if (mode == 3) session.codex_thread_id = "7857bcef-e364-46b4-8812-48fbc99f2bf1";
		if (mode == 4) root->workspace_directory += "/different";
		if (mode == 5) root->model_id = "different-model";
		if (mode == 6) root->uam_control_explicitly_disabled = true;
		if (mode == 7) fixture.app.managed_subagent_control_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mode == 8) root->managed_parent_result->payload = "Reloaded DATA cannot change the current delivery state.";
		if (mode == 9) fixture.app.settings.provider_availability.push_back({"codex-cli", "local", false});
		AssertNoContinuationPacket(fixture);
		UAM_ASSERT(session.managed_parent_continuation->revoked);
	}
}

UAM_TEST(ManagedParentContinuationPublicationRefusalCreatesNoHumanInput)
{
	ControlAgentWaitFixture fixture; (void)OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
	auto& session = *fixture.app.acp_sessions.front();
	auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
	const auto original = root->messages;
	const auto primary = fixture.app.data_root / "chats" / (fixture.root_id + ".json");
	const auto retained = primary.string() + ".owned-test-retained";
	fs::rename(primary, retained); fs::create_directory(primary);
	const int before = session.next_request_id;
	(void)uam::ManagedParentContinuationService::Poll(fixture.app);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (session.managed_parent_continuation->admission_pending && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	UAM_ASSERT(!session.pending_prompt_delivery && session.next_request_id == before);
	UAM_ASSERT_EQ(root->managed_parent_result->stage, std::string("held"));
	UAM_ASSERT_EQ(root->messages, original);
	fs::remove(primary); fs::rename(retained, primary); // Restore only our exact generated obstruction.
}

UAM_TEST(ManagedParentContinuationUnknownWriteNeverReplaysOrCreatesUnsent)
{
	ControlAgentWaitFixture fixture; (void)OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
	auto& session = *fixture.app.acp_sessions.front();
	auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
	const auto original = root->messages;
#if defined(__APPLE__) || defined(__linux__)
	UAM_ASSERT(session.stdin_write_fd < 0); // Real platform write fails: no fabricated transport result.
#endif
	UAM_ASSERT(uam::ManagedParentContinuationService::Poll(fixture.app));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while ((session.pending_prompt_delivery || session.managed_parent_continuation->admission_pending) && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	UAM_ASSERT(!session.pending_prompt_delivery);
	UAM_ASSERT_EQ(root->managed_parent_result->stage, std::string("held"));
	UAM_ASSERT(session.managed_parent_continuation->revoked);
	const int allocated = session.next_request_id;
	for (unsigned index = 0; index < 20; ++index) (void)uam::ManagedParentContinuationService::Poll(fixture.app);
	UAM_ASSERT_EQ(session.next_request_id, allocated);
	UAM_ASSERT_EQ(root->messages, original);
	UAM_ASSERT(root->acp_queued_prompts.empty() && root->acp_unsent_prompt_recoveries.empty());
}

UAM_TEST(ManagedParentContinuationSavedDataNeverReconstructsRestartAuthority)
{
	ControlAgentWaitFixture fixture; (void)OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
	auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
	for (const std::string stage : {"collecting", "admitted", "write-unconfirmed", "native-accepted", "settled", "held"})
	{
		root->managed_parent_result->stage = stage;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, *root));
		const auto loaded = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
		UAM_ASSERT(loaded && loaded->managed_parent_result && loaded->managed_parent_result->version == 1);
		UAM_ASSERT_EQ(loaded->managed_parent_result->stage, stage);
		uam::AppState restart; restart.data_root = fixture.app.data_root; restart.chats.push_back(*loaded);
		restart.provider_profiles = fixture.app.provider_profiles; restart.settings = fixture.app.settings;
		restart.agent_runs = fixture.app.agent_runs;
		auto runtime = std::make_unique<uam::AcpSessionState>();
		runtime->chat_id = root->id; runtime->provider_id = root->provider_id; runtime->process_execution_host_id = "local";
		runtime->session_id = runtime->codex_thread_id = root->native_session_id;
		runtime->last_process_id = fixture.app.acp_sessions.front()->last_process_id;
		runtime->running = runtime->initialized = runtime->session_ready = true; runtime->lifecycle_state = "ready";
		restart.acp_sessions.push_back(std::move(runtime));
		UAM_ASSERT(!uam::ManagedParentContinuationService::Poll(restart));
		UAM_ASSERT(!restart.acp_sessions.front()->managed_parent_continuation && !restart.acp_sessions.front()->pending_prompt_delivery);
		UAM_ASSERT_EQ(restart.chats.front().messages, loaded->messages);
	}
}
UAM_TEST(ManagedParentContinuationCoalescesReadyChildrenAndDoesNotReplayBatch)
{
	ControlAgentWaitFixture fixture;
	const std::string first = OrdinaryContinuationChild(fixture);
	const std::string second = fixture.Delegate("plan");
	// Same real scheduler FinishRun/EraseRuntimeChat path, now with a second retirement.
	auto& run = fixture.Run(second); run.status = "running"; run.expected_turn_serial = 1;
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
	const std::string child_chat_id = run.transcript_chat_id;
	auto* child = ChatDomainService().FindChatById(fixture.app, child_chat_id); UAM_ASSERT(child);
	child->messages.push_back(Message{MessageRole::Assistant, "Second exact child result."});
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, *child));
	auto child_session = std::make_unique<uam::AcpSessionState>();
	child_session->chat_id = child_chat_id; child_session->managed_agent_run_id = second; child_session->provider_id = run.provider_id;
	child_session->last_settled_turn_serial = 1; child_session->last_turn_outcome = "completed";
	fixture.app.acp_sessions.push_back(std::move(child_session));
	(void)uam::AgentRunScheduler::Poll(fixture.app);
	UAM_ASSERT_EQ(fixture.Run(second).status, std::string("completed"));
	UAM_ASSERT(!ChatDomainService().FindChatById(fixture.app, child_chat_id));
	EndOrdinaryOrigin(fixture);
	auto& parent = *fixture.app.acp_sessions.front();
	for (unsigned index = 0; index < 4 && !parent.managed_parent_continuation->admission_pending; ++index)
		(void)uam::ManagedParentContinuationService::Poll(fixture.app);
	UAM_ASSERT(parent.managed_parent_continuation->admission_pending);
	const auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
	UAM_ASSERT_EQ(root->managed_parent_result->batch_ids, (std::vector<std::string>{first, second}));
	UAM_ASSERT(root->managed_parent_result->payload.find(first) != std::string::npos);
	UAM_ASSERT(root->managed_parent_result->payload.find(second) != std::string::npos);
	const int allocated = parent.next_request_id;
	for (unsigned index = 0; index < 20; ++index) (void)uam::ManagedParentContinuationService::Poll(fixture.app);
	UAM_ASSERT_EQ(parent.next_request_id, allocated); // One pending input, not one new turn per terminal poll/child.
}

namespace
{
	/// A later human turn on the same live Codex thread, accepted through the real response dispatcher.
	void BeginNextHumanOrigin(ControlAgentWaitFixture& fixture, int request, const std::string& turn)
	{
		auto& session = *fixture.app.acp_sessions.front();
		auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
		session.processing = true; ++session.turn_serial; session.codex_turn_id = turn;
		session.lifecycle_state = uam::acp_detail::kAcpLifecycleProcessing;
		session.prompt_request_id = request; session.pending_request_methods[request] = "turn/start";
		uam::acp_detail::HandleAcpResponse(fixture.app, session, *root,
		    {{"jsonrpc", "2.0"}, {"id", request}, {"result", {{"turn", {{"id", turn}, {"status", "inProgress"}}}}}});
		UAM_ASSERT_EQ(session.codex_origin_rpc_turn_id, turn);
		UAM_ASSERT_EQ(session.codex_origin_rpc_turn_serial, session.turn_serial);
	}
	nlohmann::json DelegateAgain(ControlAgentWaitFixture& fixture, const std::string& request)
	{
		const auto delegated = fixture.Call(request, "agent_delegate",
		    {{"agentId", "plan"}, {"task", "Inspect the fixture again for request " + request + "."}});
		UAM_ASSERT(delegated.value("ok", false));
		return delegated["result"];
	}
}

UAM_TEST(ManagedParentContinuationRetainedRecordYieldsToNewOriginAfterRestart)
{
	for (const std::string stage : {"collecting", "admitted", "write-unconfirmed", "native-accepted", "settled", "held"})
	{
		ControlAgentWaitFixture fixture; const std::string first = OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
		auto& session = *fixture.app.acp_sessions.front();
		auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root && root->managed_parent_result);
		// A restart reloads the saved record and its receipts, never the runtime lease.
		root->managed_parent_result->stage = stage;
		const std::string old_origin = root->managed_parent_result->id;
		const auto receipts = root->managed_parent_input_receipts;
		session.managed_parent_continuation.reset();
		BeginNextHumanOrigin(fixture, 92, "fixture-native-turn-after-restart");
		const auto result = DelegateAgain(fixture, "after-restart-" + stage);
		UAM_ASSERT_EQ(result["resultDelivery"], nlohmann::json("automatic-pending"));
		const std::string second = result["runId"];
		root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root && root->managed_parent_result);
		// The new origin owns a fresh record for its own child only; the earlier result is never sent again.
		UAM_ASSERT(root->managed_parent_result->id != old_origin);
		UAM_ASSERT_EQ(root->managed_parent_result->stage, std::string("collecting"));
		UAM_ASSERT_EQ(root->managed_parent_result->run_ids, std::vector<std::string>{second});
		UAM_ASSERT(root->managed_parent_result->delivered_ids.empty() && root->managed_parent_result->batch_ids.empty());
		UAM_ASSERT(root->managed_parent_result->payload.empty() && root->managed_parent_result->native_request_id.empty());
		UAM_ASSERT_EQ(root->managed_parent_input_receipts, receipts); // Earlier proof is retained, not rewritten.
		UAM_ASSERT(session.managed_parent_continuation && !session.managed_parent_continuation->revoked);
		UAM_ASSERT_EQ(session.managed_parent_continuation->runs.size(), std::size_t{1});
		UAM_ASSERT_EQ(session.managed_parent_continuation->runs.front().first, second);
		UAM_ASSERT(first != second && !session.pending_prompt_delivery);
	}
}

UAM_TEST(ManagedParentContinuationUnwrittenHeldSlotYieldsToNextHumanOrigin)
{
	ControlAgentWaitFixture fixture; const std::string first = OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
	auto& session = *fixture.app.acp_sessions.front();
	const auto first_lease = session.managed_parent_continuation;
	UAM_ASSERT(first_lease);
	// New human work starts before the automatic result was admitted or written.
	BeginNextHumanOrigin(fixture, 92, "fixture-native-turn-2");
	const auto result = DelegateAgain(fixture, "next-origin");
	UAM_ASSERT_EQ(result["resultDelivery"], nlohmann::json("automatic-pending"));
	const std::string second = result["runId"];
	const auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root && root->managed_parent_result);
	UAM_ASSERT(first_lease->revoked && session.managed_parent_continuation != first_lease);
	UAM_ASSERT_EQ(root->managed_parent_result->run_ids, std::vector<std::string>{second});
	UAM_ASSERT(root->managed_parent_input_receipts.empty() && !session.pending_prompt_delivery);
	UAM_ASSERT(first != second);
}

UAM_TEST(ManagedParentContinuationUnacknowledgedWriteStaysQuarantinedUntilItsProcessIsGone)
{
	ControlAgentWaitFixture fixture; (void)OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
	auto& session = *fixture.app.acp_sessions.front();
	UAM_ASSERT(uam::ManagedParentContinuationService::Poll(fixture.app));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while ((session.pending_prompt_delivery || session.managed_parent_continuation->admission_pending) && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root && root->managed_parent_result);
	UAM_ASSERT(session.managed_parent_continuation->revoked);
	UAM_ASSERT_EQ(root->managed_parent_result->stage, std::string("held"));
	// Model the one case that must not be re-sent: the request reached the wire and was never acknowledged.
	auto slot = std::ranges::find(root->managed_parent_input_receipts, root->managed_parent_result->id, &ManagedParentInputReceipt::origin_id);
	UAM_ASSERT(slot != root->managed_parent_input_receipts.end() && slot->accepted_turn_id.empty());
	if (slot->native_request_id.empty()) slot->native_request_id = "7";
	const auto receipts = root->managed_parent_input_receipts;
	const std::string old_origin = root->managed_parent_result->id;
	BeginNextHumanOrigin(fixture, 92, "fixture-native-turn-2");
	UAM_ASSERT_EQ(DelegateAgain(fixture, "same-process")["resultDelivery"], nlohmann::json("held"));
	root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root && root->managed_parent_result);
	UAM_ASSERT_EQ(root->managed_parent_result->id, old_origin);
	const int allocated = session.next_request_id;
	// After a restart that process is gone. The slot is usable again and the old request is still never repeated.
	session.managed_parent_continuation.reset();
	BeginNextHumanOrigin(fixture, 93, "fixture-native-turn-3");
	const auto result = DelegateAgain(fixture, "after-restart");
	UAM_ASSERT_EQ(result["resultDelivery"], nlohmann::json("automatic-pending"));
	root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root && root->managed_parent_result);
	UAM_ASSERT(root->managed_parent_result->id != old_origin);
	UAM_ASSERT_EQ(root->managed_parent_result->run_ids, std::vector<std::string>{result["runId"].get<std::string>()});
	UAM_ASSERT_EQ(root->managed_parent_input_receipts, receipts);
	UAM_ASSERT_EQ(session.next_request_id, allocated);
	UAM_ASSERT(!session.pending_prompt_delivery);
}

// #986: a delegation that staged the same-live-parent continuation changed the root, so it keeps the synchronous save
// and its rollback. The rollback copy no longer holds the transcript: a refused save must still restore every saved
// field, revoke the continuation, and leave the transcript exactly as it was and unwritten.
UAM_TEST(UamControlRootMutationRollbackRestoresSavedFieldsAndKeepsTranscript)
{
	ControlAgentWaitFixture fixture;
	BeginOrdinaryOrigin(fixture);
	ChatSession* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id);
	UAM_ASSERT(root != nullptr && !root->managed_parent_result);
	for (int index = 0; index < 40; ++index)
		root->messages.push_back({.role = MessageRole::Assistant, .content = "Earlier answer " + std::to_string(index)});
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, *root));
	// Another birth on disk refuses every save of this root, while the ledger and the child transcript still save.
	ChatSession foreign = *root;
	foreign.managed_followup_incarnation = "8f1c2b9e-4d3a-4c55-9b0e-000000000986";
	UAM_ASSERT(foreign.managed_followup_incarnation != root->managed_followup_incarnation);
	UAM_ASSERT(fs::remove(AppPaths::UamChatFilePath(fixture.app.data_root, root->id)));
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, foreign));
	UAM_ASSERT(!ChatRepository::SaveChat(fixture.app.data_root, *root));
	const std::string saved_fields = ChatRepository::ChatMetadataFingerprint(fixture.app.data_root, *root);
	const auto transcript = root->messages;
	const std::uint64_t stamp = root->messages.revision();
	const std::size_t audit = root->uam_control_audit.size();
	UAM_ASSERT(!fixture.app.acp_sessions.front()->managed_parent_continuation);

	const nlohmann::json refused = fixture.Call("rollback-delegation", "agent_delegate",
	    {{"agentId", "plan"}, {"task", "Return the exact fixture result without tools."}});
	UAM_ASSERT(!refused.value("ok", true));
	UAM_ASSERT_EQ(refused.value("error", std::string()), std::string("Control result could not be durably recorded."));
	root = ChatDomainService().FindChatById(fixture.app, fixture.root_id);
	UAM_ASSERT(root != nullptr);
	UAM_ASSERT(!root->managed_parent_result);
	UAM_ASSERT_EQ(root->uam_control_audit.size(), audit);
	UAM_ASSERT_EQ(ChatRepository::ChatMetadataFingerprint(fixture.app.data_root, *root), saved_fields);
	UAM_ASSERT(root->messages == transcript);
	UAM_ASSERT_EQ(root->messages.revision(), stamp);
	// The delegation did stage a continuation on the root before the save failed; the failure revoked it.
	const auto& lease = fixture.app.acp_sessions.front()->managed_parent_continuation;
	UAM_ASSERT(lease && lease->revoked && !lease->id.empty());
}

UAM_TEST(ManagedParentContinuationResultStartsOnAFullComputePoolAndCountsTowardUse)
{
	ControlAgentWaitFixture fixture; (void)OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
	auto& parent = *fixture.app.acp_sessions.front();
	// One Codex slot, already taken by another chat's running turn.
	fixture.app.settings.compute_pools = {{"pool", "InferDeck", 1, {{"codex-cli", ""}}}};
	ChatSession other; other.id = "pool-busy-chat"; other.provider_id = "codex-cli";
	fixture.app.chats.push_back(other);
	auto busy = std::make_unique<uam::AcpSessionState>();
	busy->chat_id = other.id; busy->provider_id = other.provider_id;
	busy->running = busy->processing = true; busy->turn_serial = 1; busy->prompt_request_id = 1; busy->compute_pool_admitted_turn_serial = 1;
	fixture.app.acp_sessions.push_back(std::move(busy));
	const auto in_use = [&fixture] { return uam::compute_pools::UsageForFrontend(fixture.app).at("pool").at("inUse").get<int>(); };
	UAM_ASSERT_EQ(in_use(), 1);
	uam_test::InjectedAcpInput input; input.Attach(parent);
	// The delivered child result continues the parent's own work: it is written without waiting for the full pool.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!(parent.managed_parent_continuation && parent.managed_parent_continuation->internal_turn) && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::ManagedParentContinuationService::Poll(fixture.app);
		(void)uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	UAM_ASSERT(parent.managed_parent_continuation && parent.managed_parent_continuation->internal_turn);
	UAM_ASSERT(parent.processing && parent.prompt_request_id == parent.managed_parent_continuation->request_id);
	UAM_ASSERT(parent.stdin_writer->Flush(std::chrono::seconds(1)));
	UAM_ASSERT(input.Bytes().find("UAM managed-child result data") != std::string::npos);
	UAM_ASSERT(parent.compute_pool_ticket == 0 && parent.compute_pool_wait_name.empty());
	UAM_ASSERT(!uam::compute_pools::IsWaiting(parent, uam::GetAppTimeSeconds()));
	UAM_ASSERT_EQ(in_use(), 2); // Over the limit of 1: the result turn counts, it does not wait.
}

#endif

#if UAM_ENABLE_RUNTIME_CODEX_CLI
UAM_TEST(ManagedParentContinuationCapacityRefusalPreservesEveryEarlierReceipt)
{
	ControlAgentWaitFixture fixture;
	auto* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
	ManagedParentInputReceipt prior;
	prior.id = "prior-input"; prior.origin_id = "prior-origin"; prior.root_id = root->id;
	prior.provider_id = "codex-cli"; prior.host_id = "local"; prior.workspace = fixture.temp.root.string();
	prior.native_thread = "11111111-2222-4333-8444-555555555555";
	prior.origin_turn = "prior-origin-turn"; prior.payload = "PRIVATE-RETAINED-INPUT-DATA";
	prior.native_request_id = "1"; prior.accepted_turn_id = "prior-accepted-turn"; prior.run_ids = {"prior-child"};
	root->managed_parent_input_receipts = {prior}; root->managed_parent_input_receipts_present = true;
	(void)OrdinaryContinuationChild(fixture); EndOrdinaryOrigin(fixture);
	root = ChatDomainService().FindChatById(fixture.app, fixture.root_id); UAM_ASSERT(root);
	auto& session = *fixture.app.acp_sessions.front();
	const auto primary = fixture.app.data_root / "chats" / (fixture.root_id + ".json");
	const auto before_bytes = fs::file_size(primary);
	constexpr std::uintmax_t limit = 256ULL * 1024ULL * 1024ULL; // Actual canonical serializer agreement.
	UAM_ASSERT(before_bytes + 1024 < limit);
	Message retained{MessageRole::Assistant, std::string(static_cast<std::size_t>(limit - before_bytes - 1024), 'x')};
	root->messages.push_back(std::move(retained));
	UAM_ASSERT(uam::acp_detail::SaveChatQuietly(fixture.app, *root)); // Genuine successful near-capacity full primary.
	const auto retained_size = fs::file_size(primary);
	UAM_ASSERT(retained_size < limit);
	const auto before_receipts = root->managed_parent_input_receipts;
	const auto before_payload = root->managed_parent_result->payload;
	const auto before_batch = root->managed_parent_result->batch_ids;
	const int next_request = session.next_request_id;
	(void)uam::ManagedParentContinuationService::Poll(fixture.app);
	// Bounds a background save of a ~256 MiB primary, not UI work; slow or loaded hosted runners need headroom.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
	while (session.managed_parent_continuation->admission_pending && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	UAM_ASSERT(!session.managed_parent_continuation->admission_pending);
	UAM_ASSERT(session.managed_parent_continuation->revoked && !session.pending_prompt_delivery);
	UAM_ASSERT_EQ(session.next_request_id, next_request); // First full-save capacity refusal occurs before request allocation/wire.
	UAM_ASSERT_EQ(root->managed_parent_result->stage, std::string("held"));
	UAM_ASSERT_EQ(root->managed_parent_input_receipts, before_receipts);
	UAM_ASSERT_EQ(root->managed_parent_result->payload, before_payload);
	UAM_ASSERT_EQ(root->managed_parent_result->batch_ids, before_batch);
	UAM_ASSERT_EQ(fs::file_size(primary), retained_size); // Existing primary/proofs remain; no eviction to fit.
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id, false);
	UAM_ASSERT(saved && saved->managed_parent_input_receipts == std::vector<ManagedParentInputReceipt>{prior});
	UAM_ASSERT(root->acp_queued_prompts.empty() && root->acp_unsent_prompt_recoveries.empty());
	Message tiny{MessageRole::User, "tiny-human-after-capacity-refusal"}; tiny.created_at = "2026-01-01T00:10:00Z";
	root->messages.push_back(tiny);
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, *root)); // Never-published RAM DATA must not poison ordinary saves.
	const auto resaved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
	UAM_ASSERT(resaved && resaved->managed_parent_input_receipts == before_receipts);
	UAM_ASSERT_EQ(resaved->messages.back(), tiny);
	UAM_ASSERT_EQ(session.next_request_id, next_request);
}
#endif


namespace
{
	// Public control boundary only: no Poll, ACP pump, native identity, processing
	// flag, process handle, provider command, subprocess fixture or background work.
	struct ControlDelegationPermissionFixture
	{
		uam_test::TempDir temp{"uam-control-delegation-permission"};
		uam::AppState app;
		std::string root_id, capability_id;
		ControlDelegationPermissionFixture(const std::string& approval, const std::string& tier, bool captured_read = false)
		{
			app.data_root = temp.root / "data";
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
			fs::create_directories(temp.root / "workspace");
			fs::create_directories(app.data_root / "agents");
			for (const std::string agent : {"policy-worker", "policy-leaf", "policy-other"})
				UAM_ASSERT(uam::io::WriteTextFile(app.data_root / "agents" / (agent + ".md"),
				    "---\nversion: 1\nname: " + agent + "\ndescription: Private permission boundary\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: " + (agent == "policy-worker" ? "[policy-leaf]" : "[]") + "\n---\nInspect the private fixture.\n"));
			ChatSession root = ChatDomainService().CreateNewChat("", "codex-cli", false);
			root_id = root.id;
			root.workspace_directory = (temp.root / "workspace").string();
			root.execution_host_id = "local";
			root.uam_control_enabled = true;
			root.approval_mode = approval;
			root.command_safety_tier = tier;
			root.uam_agent_id = captured_read ? "plan" : "build";
			app.chats.push_back(root);
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
			UAM_ASSERT(uam::UamControlService::Initialize(app));
			capability_id = Attach(root_id, captured_read ? "read" : "write", root.uam_agent_id, {});
		}
		~ControlDelegationPermissionFixture() { uam::UamControlService::Shutdown(app); }
		std::string Attach(const std::string& chat_id, const std::string& access, const std::string& agent, const std::vector<std::string>& delegates)
		{
			const auto* chat = ChatDomainService().FindChatById(app, chat_id);
			UAM_ASSERT(chat != nullptr);
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = chat_id;
			session->provider_id = chat->provider_id;
			session->running = true; // HasAuthority's in-memory liveness prerequisite; no OS process exists.
			session->active_uam_agent_id = agent;
			session->active_uam_agent_workspace_access = access;
			session->active_uam_agent_delegates = delegates;
			app.acp_sessions.push_back(std::move(session));
			nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
			UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, *app.acp_sessions.back(), *chat, "session/new", setup));
			UAM_ASSERT(!app.acp_sessions.back()->uam_control_capability_id.empty());
			return app.acp_sessions.back()->uam_control_capability_id;
		}
		nlohmann::json Call(const std::string& cap, const std::string& id, const std::string& method, const nlohmann::json& args)
		{
			return uam::UamControlService::HandleRequestForTests(app, cap,
			    {{"requestId", id}, {"method", method}, {"arguments", args}}, uam::time::SystemEpochMillisecondsNow());
		}
		std::string Delegate(const std::string& cap, const std::string& request, const std::string& agent)
		{
			const auto response = Call(cap, request, "agent_delegate", {{"agentId", agent}, {"task", "Inspect the private workspace."}});
			UAM_ASSERT(response.value("ok", false));
			UAM_ASSERT(!response.contains("pendingApproval"));
			return response.at("result").at("runId").get<std::string>();
		}
		AgentRun& Run(const std::string& id)
		{
			const auto found = std::ranges::find(app.agent_runs, id, &AgentRun::id);
			UAM_ASSERT(found != app.agent_runs.end());
			return *found;
		}
	};
}

UAM_TEST(UamControlPublicDelegationInheritsPermissionWithoutCommandApproval)
{
	struct Policy { const char* approval; const char* tier; bool captured_read; };
	for (const auto policy : {Policy{"default", "off", false}, Policy{"default", "acceptEdits", false},
	                         Policy{"default", "aiReview", false}, Policy{"default", "yolo", false},
	                         Policy{"plan", "yolo", false}, Policy{"default", "yolo", true}})
	{
		ControlDelegationPermissionFixture fixture(policy.approval, policy.tier, policy.captured_read);
		const auto id = fixture.Delegate(fixture.capability_id, "public-delegate", "policy-worker");
		const AgentRun run = fixture.Run(id);
		const bool read = policy.captured_read || std::string(policy.approval) == "plan";
		UAM_ASSERT_EQ(run.status, std::string("queued"));
		UAM_ASSERT_EQ(run.depth, 1);
		UAM_ASSERT_EQ(run.effective_workspace_access, std::string(read ? "read" : "write"));
		const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, run.transcript_chat_id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT_EQ(saved->approval_mode, std::string(read ? "plan" : policy.approval));
		UAM_ASSERT_EQ(saved->command_safety_tier, std::string(policy.tier));
		UAM_ASSERT_EQ(saved->workspace_directory, (fixture.temp.root / "workspace").string());
		UAM_ASSERT(saved->native_session_id.empty());
		const auto ledger = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
		UAM_ASSERT(ledger.errors.empty() && ledger.runs.size() == 1);
		UAM_ASSERT_EQ(ledger.runs.front().id, id);
		UAM_ASSERT_EQ(ledger.runs.front().effective_workspace_access, run.effective_workspace_access);
		const auto root = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id);
		UAM_ASSERT(root && !root->uam_control_audit.empty());
		UAM_ASSERT_EQ(root->approval_mode, std::string(policy.approval));
		UAM_ASSERT_EQ(root->command_safety_tier, std::string(policy.tier));
		UAM_ASSERT_EQ(root->uam_control_audit.back().method, std::string("agent_delegate"));
		UAM_ASSERT_EQ(root->uam_control_audit.back().result, std::string("ok"));
		UAM_ASSERT_EQ(fixture.app.queued_agent_run_ids.size(), std::size_t{1});
		UAM_ASSERT_EQ(fixture.app.queued_agent_run_ids.front(), id);
		UAM_ASSERT_EQ(fixture.app.acp_sessions.size(), std::size_t{1}); // No child launch or session.
		UAM_ASSERT(!fixture.app.acp_sessions.front()->processing);
		UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval);
		UAM_ASSERT(fixture.app.uam_control_capabilities.front().owned_agent_run_ids.contains(id));
		UAM_ASSERT(!fixture.Call(fixture.capability_id, "public-delegate", "agent_delegate", {{"agentId", "policy-worker"}, {"task", "Replay."}}).value("ok", true));
		UAM_ASSERT_EQ(fixture.app.agent_runs.size(), std::size_t{1});
		uam::UamControlService::RevokeForChat(fixture.app, fixture.root_id);
		UAM_ASSERT(!fixture.Call(fixture.capability_id, "revoked-delegate", "agent_delegate", {{"agentId", "policy-worker"}, {"task", "Stale."}}).value("ok", true));
		UAM_ASSERT_EQ(fixture.app.agent_runs.size(), std::size_t{1});
	}
}

UAM_TEST(UamControlRetriedDelegationWithAnUncollectedReplyStartsNoSecondChild)
{
	ControlDelegationPermissionFixture fixture("default", "yolo", false);
	const nlohmann::json arguments{{"agentId", "policy-worker"}, {"task", "Inspect the private workspace."}};
	const auto& capability = fixture.app.uam_control_capabilities.front();
	const auto first = fixture.Call(fixture.capability_id, "delegate-first", "agent_delegate", arguments);
	UAM_ASSERT(first.value("ok", false));
	// The caller gave up before reading its reply, so the reply is still in the mailbox when it retries.
	UAM_ASSERT(uam::io::WriteTextFile(capability.directory / "responses" / "delegate-first.json", first.dump()));
	const auto retried = fixture.Call(fixture.capability_id, "delegate-retry", "agent_delegate", arguments);
	UAM_ASSERT(retried.value("ok", false));
	UAM_ASSERT_EQ(retried.at("result").at("runId"), first.at("result").at("runId"));
	UAM_ASSERT_EQ(fixture.app.agent_runs.size(), std::size_t{1});
	UAM_ASSERT(!fs::exists(capability.directory / "responses" / "delegate-first.json"));
	// A reply that was collected proves the caller saw it: the same arguments again are a new delegation.
	const auto second = fixture.Call(fixture.capability_id, "delegate-second", "agent_delegate", arguments);
	UAM_ASSERT(second.value("ok", false));
	UAM_ASSERT(second.at("result").at("runId") != first.at("result").at("runId"));
	UAM_ASSERT_EQ(fixture.app.agent_runs.size(), std::size_t{2});
}

UAM_TEST(UamControlReattachLaunchMarksItsToolServerAsResumed)
{
	uam_test::TempDir temp("control-resumed-launch");
	uam::AppState app; app.data_root = temp.root;
	ChatSession chat; chat.id = "resumed-chat"; chat.provider_id = "opencode-cli"; chat.execution_host_id = "local"; chat.uam_control_enabled = true;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::UamControlService::Initialize(app));
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back(); session.chat_id = chat.id; session.provider_id = chat.provider_id; session.running = true;
	const auto resumed = [&]
	{
		nlohmann::json setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
		UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, app.chats.front(), "session/new", setup));
		return setup["params"]["mcpServers"][0]["env"].dump().find("UAM_CONTROL_RESUMED") != std::string::npos;
	};
	UAM_ASSERT(!resumed());
	session.recovering_remote_process = true;
	UAM_ASSERT(resumed());
	session.recovering_remote_process = false;
	session.recovering_remote_turn = true;
	UAM_ASSERT(resumed());
	// The resumed server's own receipt is what agent_wait and the connection status read.
	const std::string capability_id = session.uam_control_capability_id;
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(app, capability_id,
	    {{"requestId", "resumed-receipt"}, {"method", "_mcp_initialized"}, {"arguments", {{"connectionId", "resumed-connection"}}}}, uam::time::SystemEpochMillisecondsNow()).value("ok", false));
	UAM_ASSERT(app.uam_control_capabilities.front().mcp_initialized);
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlReattachedRootWithoutCapturedAgentRefusesSkillsAndDelegation)
{
	uam_test::TempDir temp("control-reattached-unknown-agent");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "reattached-chat";
	chat.provider_id = "claude-cli";
	chat.execution_host_id = "private-ssh";
	chat.command_safety_tier = "yolo";
	chat.uam_control_enabled = true;
	app.chats.push_back(chat);
	UAM_ASSERT(uam::UamControlService::Initialize(app));
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.running = true;
	session.recovering_remote_turn = true;
	nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, app.chats.front(), "session/resume", setup));
	UAM_ASSERT(session.remote_control_agent_policy_unknown);
	const auto& hidden = app.uam_control_capabilities.front().hidden_tools;
	UAM_ASSERT(!std::ranges::binary_search(hidden, std::string("agent_wait")));
	UAM_ASSERT(!std::ranges::binary_search(hidden, std::string("user_question")));
	for (const char* method : {"agent_list", "skill_list"})
	{
		const auto result = uam::UamControlService::HandleRequestForTests(app, session.uam_control_capability_id,
		    {{"requestId", method}, {"method", method}, {"arguments", nlohmann::json::object()}}, uam::time::SystemEpochMillisecondsNow());
		UAM_ASSERT(!result.value("ok", true));
		UAM_ASSERT_EQ(result.value("error", ""), std::string("This UAM tool is not available in this session."));
	}
	UAM_ASSERT(app.agent_runs.empty());
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(UamControlPublicDelegationKeepsGoalCancelAndComputerUseGates)
{
	for (const bool captured_read : {false, true})
	{
		ControlDelegationPermissionFixture fixture("default", "off", captured_read);
		const auto id = fixture.Delegate(fixture.capability_id, "delegate-before-other-gates", "policy-worker");
		const auto cancel = fixture.Call(fixture.capability_id, "cancel", "agent_cancel", {{"runId", id}});
		if (captured_read)
		{
			UAM_ASSERT(!cancel.value("ok", true));
			UAM_ASSERT(!cancel.contains("pendingApproval"));
		}
		else
		{
			UAM_ASSERT(cancel.value("pendingApproval", false));
			const auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, fixture.root_id);
			UAM_ASSERT(card.has_value());
			UAM_ASSERT_EQ(card->questions.front().header, std::string("Cancel agent run"));
			UAM_ASSERT(card->questions.front().question.find("policy-worker") != std::string::npos);
			UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, fixture.root_id, card->request_id_json, {{"uamTool", {"Deny"}}}, nullptr));
		}
		UAM_ASSERT_EQ(fixture.Run(id).status, std::string("queued"));
		const auto computer = fixture.Call(fixture.capability_id, "computer", "computer_use_request", {{"reason", "Private fixture request"}});
		UAM_ASSERT(!computer.value("ok", true));
		// A read-only session is never offered Computer Use, so the manager refuses it as unavailable.
		if (captured_read)
			UAM_ASSERT_EQ(computer.value("error", ""), std::string("This UAM tool is not available in this session."));
		UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval);
		const auto goal = fixture.Call(fixture.capability_id, "goal", "goal_create", {{"objective", "Inspect the fixture."}, {"idempotencyKey", "private-policy-goal"}});
		UAM_ASSERT(fixture.app.chats.front().goals.empty());
		if (captured_read)
		{
			UAM_ASSERT(!goal.value("ok", true));
			UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval);
		}
		else
		{
			UAM_ASSERT(goal.value("pendingApproval", false));
			UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_approval);
			UAM_ASSERT_EQ(fixture.app.uam_control_capabilities.front().pending_approval->method, std::string("goal_create"));
		}
	}
}

UAM_TEST(UamControlPublicReadParentDelegationKeepsSavedListAndDepthCeilings)
{
	ControlDelegationPermissionFixture fixture("default", "off", true);
	const auto parent_id = fixture.Delegate(fixture.capability_id, "parent", "policy-worker");
	// Phase setup only: persist the real public acceptance as running, without
	// claiming provider dispatch or using a synthetic processing/native session.
	fixture.Run(parent_id).status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.Run(parent_id)));
	const AgentRun parent = fixture.Run(parent_id);
	const auto parent_cap = fixture.Attach(parent.transcript_chat_id, parent.effective_workspace_access, parent.agent_id, parent.delegates_snapshot);
	const auto unsaved = fixture.Call(parent_cap, "not-in-saved-list", "agent_delegate", {{"agentId", "policy-other"}, {"task", "Refuse unsaved delegate."}});
	UAM_ASSERT(!unsaved.value("ok", true));
	UAM_ASSERT(unsaved.value("error", "").find("saved definition") != std::string::npos);
	UAM_ASSERT_EQ(fixture.app.agent_runs.size(), std::size_t{1});
	const auto child_id = fixture.Delegate(parent_cap, "leaf", "policy-leaf");
	const AgentRun child = fixture.Run(child_id);
	UAM_ASSERT_EQ(child.parent_run_id, parent_id);
	UAM_ASSERT_EQ(child.depth, 2);
	UAM_ASSERT_EQ(child.effective_workspace_access, std::string("read"));
	const auto transcript = ChatRepository::LoadLocalChat(fixture.app.data_root, child.transcript_chat_id);
	UAM_ASSERT(transcript && transcript->approval_mode == "plan" && transcript->command_safety_tier == "off");
	fixture.Run(child_id).status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.Run(child_id)));
	// The leaf's saved definition lists no delegates, so its session is not offered the agent tools and the manager refuses them.
	const auto leaf_cap = fixture.Attach(child.transcript_chat_id, "read", child.agent_id, child.delegates_snapshot);
	const auto leaf = fixture.Call(leaf_cap, "leaf-delegate", "agent_delegate", {{"agentId", "policy-worker"}, {"task", "Refuse an unlisted tool."}});
	UAM_ASSERT_EQ(leaf.value("error", ""), std::string("This UAM tool is not available in this session."));
	UAM_ASSERT_EQ(fixture.app.agent_runs.size(), std::size_t{2});
	// A session that does list a delegate still cannot delegate below two levels.
	const auto child_cap = fixture.Attach(child.transcript_chat_id, "read", child.agent_id, {"policy-worker"});
	const auto too_deep = fixture.Call(child_cap, "depth-three", "agent_delegate", {{"agentId", "policy-worker"}, {"task", "Refuse depth three."}});
	UAM_ASSERT(!too_deep.value("ok", true));
	UAM_ASSERT(too_deep.value("error", "").find("two levels") != std::string::npos);
	UAM_ASSERT_EQ(fixture.app.agent_runs.size(), std::size_t{2});
}

UAM_TEST(UamControlPublicDelegationSelectsPlanOrBuildWithinParentCeiling)
{
	for (const std::string tier : {"off", "acceptEdits", "aiReview", "yolo"})
		for (const bool captured_read : {false, true})
			for (const std::string role : {"plan", "build"})
			{
				ControlDelegationPermissionFixture fixture("default", tier, captured_read);
				const auto id = fixture.Delegate(fixture.capability_id, "explicit-role", role);
				const AgentRun run = fixture.Run(id);
				const bool read = captured_read || role == "plan";
				UAM_ASSERT_EQ(run.agent_id, role);
				UAM_ASSERT_EQ(run.definition_hash, "builtin-" + role + "-v2");
				UAM_ASSERT_EQ(run.effective_workspace_access, std::string(read ? "read" : "write"));
				const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, run.transcript_chat_id);
				UAM_ASSERT(saved);
				UAM_ASSERT_EQ(saved->uam_agent_id, role);
				UAM_ASSERT_EQ(saved->approval_mode, std::string(read ? "plan" : "default"));
				UAM_ASSERT_EQ(saved->command_safety_tier, tier);
				UAM_ASSERT(saved->native_session_id.empty());
				UAM_ASSERT_EQ(run.status, std::string("queued"));
				UAM_ASSERT_EQ(fixture.app.queued_agent_run_ids.size(), std::size_t{1});
				UAM_ASSERT_EQ(fixture.app.acp_sessions.size(), std::size_t{1});
				UAM_ASSERT(!fixture.app.acp_sessions.front()->processing);
				UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval);
			}
}

UAM_TEST(UamControlPublicTerminalDelegationRetainsCapturedReadOnlyCeiling)
{
	struct Policy { const char* launched_agent; const char* saved_agent; bool read; };
	for (const auto policy : {Policy{"plan", "build", true}, Policy{"policy-reader", "build", true},
	                         Policy{"plan", "plan", true}, Policy{"build", "build", false}})
	{
		ControlDelegationPermissionFixture fixture("default", "off");
		UAM_ASSERT(uam::io::WriteTextFile(fixture.app.data_root / "agents" / "policy-reader.md",
		    "---\nversion: 1\nname: policy-reader\ndescription: Private captured read role\nmode: both\nworkspaceAccess: read\nskills: []\ndelegates: [policy-worker]\n---\nRead the private fixture.\n"));
		uam::UamControlService::RevokeForChat(fixture.app, fixture.root_id);
		fixture.app.acp_sessions.clear(); // Inert context only; no native process was created.
		auto& root = fixture.app.chats.front();
		root.uam_agent_id = policy.launched_agent;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root));
		auto terminal = std::make_unique<uam::CliTerminalState>();
		nlohmann::json setup;
		std::string error;
		UAM_ASSERT(uam::UamControlService::PrepareTerminalMcpServer(fixture.app, *terminal, root, setup, error));
		UAM_ASSERT(terminal->uam_control_session != nullptr);
		UAM_ASSERT_EQ(terminal->uam_control_session->active_uam_agent_id, std::string(policy.launched_agent));
		UAM_ASSERT_EQ(terminal->uam_control_session->active_uam_agent_workspace_access, std::string(policy.read ? "read" : "write"));
		terminal->running = true; // Public ownership predicate only; platform handles remain absent.
		const auto capability = terminal->uam_control_session->uam_control_capability_id;
		fixture.app.cli_terminals.push_back(std::move(terminal));
		root.uam_agent_id = policy.saved_agent; // Same saved-agent transition as HandleSetChatUamAgent.
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root));
		const auto id = fixture.Delegate(capability, "terminal-delegate", "policy-worker");
		const AgentRun run = fixture.Run(id);
		UAM_ASSERT_EQ(run.effective_workspace_access, std::string(policy.read ? "read" : "write"));
		UAM_ASSERT_EQ(run.status, std::string("queued"));
		const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, run.transcript_chat_id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT_EQ(saved->approval_mode, std::string(policy.read ? "plan" : "default"));
		UAM_ASSERT_EQ(saved->command_safety_tier, std::string("off"));
		UAM_ASSERT(saved->native_session_id.empty());
		UAM_ASSERT(fixture.app.acp_sessions.empty());
		UAM_ASSERT_EQ(fixture.app.cli_terminals.size(), std::size_t{1});
		UAM_ASSERT_EQ(fixture.app.queued_agent_run_ids.size(), std::size_t{1});
	}
}

UAM_TEST(UamControlAgentCancellationHonoursPlanBeforeAndAfterApproval)
{
	for (const std::string tier : {"off", "yolo"})
	{
		ControlDelegationPermissionFixture fixture("plan", tier);
		const auto id = fixture.Delegate(fixture.capability_id, "delegate-in-plan", "policy-worker");
		const auto refused = fixture.Call(fixture.capability_id, "cancel-in-plan", "agent_cancel", {{"runId", id}});
		UAM_ASSERT(!refused.value("ok", true));
		UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval);
		UAM_ASSERT_EQ(fixture.Run(id).status, std::string("queued"));
	}

	ControlDelegationPermissionFixture fixture("default", "off");
	const auto id = fixture.Delegate(fixture.capability_id, "delegate-before-plan", "policy-worker");
	UAM_ASSERT(fixture.Call(fixture.capability_id, "cancel-before-plan", "agent_cancel", {{"runId", id}}).value("pendingApproval", false));
	const auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, fixture.root_id);
	UAM_ASSERT(card.has_value());
	fixture.app.chats.front().approval_mode = "plan";
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, fixture.root_id, card->request_id_json, {{"uamTool", {"Allow"}}}, nullptr));
	UAM_ASSERT_EQ(fixture.Run(id).status, std::string("queued"));
}

UAM_TEST(UamControlYoloCancelsAnOwnedChildWithoutAnApproval)
{
	ControlDelegationPermissionFixture fixture("default", "yolo");
	const auto id = fixture.Delegate(fixture.capability_id, "delegate-owned", "policy-worker");
	const auto reply = fixture.Call(fixture.capability_id, "cancel-owned", "agent_cancel", {{"runId", id}});
	UAM_ASSERT(reply.value("ok", false));
	UAM_ASSERT(!reply.contains("pendingApproval"));
	UAM_ASSERT_EQ(fixture.Run(id).status, std::string("cancelled"));
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(fixture.app, fixture.root_id));
}

UAM_TEST(UamControlCannotCancelASiblingRunInDefaultOrYolo)
{
	for (const std::string tier : {"off", "yolo"})
	{
		ControlDelegationPermissionFixture fixture("default", tier);
		const auto caller_id = fixture.Delegate(fixture.capability_id, "delegate-caller", "policy-worker");
		const auto sibling_id = fixture.Delegate(fixture.capability_id, "delegate-sibling", "policy-other");
		fixture.Run(caller_id).status = "running";
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, fixture.Run(caller_id)));
		const AgentRun caller = fixture.Run(caller_id);
		const auto capability = fixture.Attach(caller.transcript_chat_id, caller.effective_workspace_access, caller.agent_id, caller.delegates_snapshot);
		const auto reply = fixture.Call(capability, "cancel-sibling", "agent_cancel", {{"runId", sibling_id}});
		UAM_ASSERT(!reply.value("ok", true));
		UAM_ASSERT_EQ(reply.value("error", ""), std::string("Agent run is outside this capability's descendant scope."));
		UAM_ASSERT(!reply.contains("pendingApproval"));
		UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(fixture.app, fixture.root_id));
		UAM_ASSERT_EQ(fixture.Run(sibling_id).status, std::string("queued"));
	}
}

UAM_TEST(UamControlPublicGoalDiscoverySeparatesDelegationFromMutationApproval)
{
	for (const bool read : {false, true})
	{
		ControlDelegationPermissionFixture fixture("default", "off", read);
		const auto response = fixture.Call(fixture.capability_id, "policy-discovery", "goal_get", nlohmann::json::object());
		UAM_ASSERT(response.value("ok", false));
		const auto& policy = response.at("result");
		UAM_ASSERT(!policy.value("mutationToolsEnabled", true));
		UAM_ASSERT_EQ(policy.value("mutationPolicy", ""), std::string("readOnly"));
		UAM_ASSERT_EQ(policy.value("delegationPolicy", ""), std::string("inheritParentPermissions"));
		const auto id = fixture.Delegate(fixture.capability_id, "discovered-delegate", "policy-worker");
		UAM_ASSERT_EQ(fixture.Run(id).effective_workspace_access, std::string(read ? "read" : "write"));
		const auto cancel = fixture.Call(fixture.capability_id, "cancel-after-discovery", "agent_cancel", {{"runId", id}});
		UAM_ASSERT_EQ(cancel.value("pendingApproval", false), !read);
		UAM_ASSERT_EQ(fixture.Run(id).status, std::string("queued"));
	}
}

namespace
{
	/// Holds a request file unreadable the way a handled request Windows still lists while deleting it,
	/// or a file another process briefly locks, looks to the manager.
	struct UnreadableFile
	{
		fs::path path;
#ifdef _WIN32
		std::optional<std::ifstream> lock;
		explicit UnreadableFile(fs::path file) : path(std::move(file)) { lock.emplace(path.c_str(), std::ios::in, _SH_DENYRW); UAM_ASSERT(lock->is_open()); }
		void Release() { lock.reset(); }
#else
		explicit UnreadableFile(fs::path file) : path(std::move(file)) { fs::permissions(path, fs::perms::none, fs::perm_options::replace); }
		void Release() { std::error_code removed; fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, removed); }
#endif
		~UnreadableFile() { Release(); }
	};

	bool ReadsThroughPermissions()
	{
#ifdef _WIN32
		return false;
#else
		return ::geteuid() == 0; // Root reads through mode 000.
#endif
	}

	/// The signing key the capability's MCP server received at launch.
	std::string RequestKey(const uam::AppState& app, const fs::path& capability)
	{
		const auto found = std::ranges::find(app.uam_control_capabilities, capability, &uam::UamControlCapability::directory);
		UAM_ASSERT(found != app.uam_control_capabilities.end());
		return found->request_key;
	}

	fs::path PublishRequest(const uam::AppState& app, const fs::path& capability, const std::string& id, const std::string& method = "goal_get",
	    const nlohmann::json& arguments = nlohmann::json::object())
	{
		const fs::path path = capability / "requests" / (id + ".json");
		UAM_ASSERT(uam::io::WriteTextFile(path, uam::UamControlService::SignRequestForTests(
		    {{"requestId", id}, {"method", method}, {"arguments", arguments}}, RequestKey(app, capability)).dump()));
		return path;
	}

	fs::path CapabilityDirectory(const uam::AppState& app, const std::string& capability_id)
	{
		const auto found = std::ranges::find(app.uam_control_capabilities, capability_id, &uam::UamControlCapability::id);
		UAM_ASSERT(found != app.uam_control_capabilities.end());
		return found->directory;
	}
}

UAM_TEST(UamControlRequestsMustProveTheirSession)
{
	ControlAgentWaitFixture fixture;
	const uam::UamControlCapability& capability = fixture.app.uam_control_capabilities.front();
	const std::string key = capability.request_key;
	UAM_ASSERT_EQ(key.size(), std::size_t{64});
	// The key reaches only the launched MCP server's environment, never the capability directory.
	nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
	for (const auto& entry : fs::recursive_directory_iterator(fixture.capability_directory))
	{
		std::string text;
		if (entry.is_regular_file() && uam::io::TryReadTextFile(entry.path(), text)) UAM_ASSERT(text.find(key) == std::string::npos);
	}
	const fs::path responses = fixture.capability_directory / "responses";
	const auto write = [&](const std::string& id, const nlohmann::json& request)
	{
		UAM_ASSERT(uam::io::WriteTextFile(fixture.capability_directory / "requests" / (id + ".json"), request.dump()));
		return AwaitPublishedReply(fixture.app, responses / (id + ".json"));
	};
	const auto body = [](const std::string& id) { return nlohmann::json{{"requestId", id}, {"method", "goal_get"}, {"arguments", nlohmann::json::object()}}; };
	const nlohmann::json refusal{{"ok", false}, {"error", "Control request is not signed by this chat session's tool connection."}};
	// Another same-user process that knows only the directory: no signature, a guessed key, a tampered body.
	UAM_ASSERT_EQ(write("unsigned", body("unsigned")), refusal);
	UAM_ASSERT_EQ(write("foreign", uam::UamControlService::SignRequestForTests(body("foreign"), std::string(64, 'a'))), refusal);
	nlohmann::json tampered = uam::UamControlService::SignRequestForTests(body("tampered"), key);
	tampered["method"] = "agent_list";
	UAM_ASSERT_EQ(write("tampered", tampered), refusal);
	nlohmann::json malformed = body("malformed");
	malformed["mac"] = 7;
	UAM_ASSERT_EQ(write("malformed", malformed), refusal);
	// Standard HMAC-SHA256 over the compact body, so external tooling can sign the same way.
	UAM_ASSERT_EQ(uam::UamControlService::SignRequestForTests({{"requestId", "x"}, {"method", "goal_get"}, {"arguments", nlohmann::json::object()}}, std::string(64, 'k')).value("mac", ""),
	    std::string("6d3f37b33755a3c20aada11237146eb0e15b22c3f95600a06a372c907d35d970"));
	// The session's own server signs with its launch key.
	UAM_ASSERT(write("signed", uam::UamControlService::SignRequestForTests(body("signed"), key)).value("ok", false));
	// A second session's key does not authorise the first session's capability.
	ChatSession other = ChatDomainService().CreateNewChat("", "codex-cli");
	other.uam_control_enabled = true;
	fixture.app.chats.push_back(other);
	fixture.app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	auto& second = *fixture.app.acp_sessions.back();
	second.chat_id = other.id;
	second.provider_id = other.provider_id;
	second.running = true;
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(fixture.app, second, fixture.app.chats.back(), "session/new", setup));
	const nlohmann::json& server = setup["params"]["mcpServers"].back();
	const auto second_key = std::ranges::find_if(server["env"], [](const nlohmann::json& entry) { return entry.value("name", "") == "UAM_CONTROL_REQUEST_KEY"; });
	UAM_ASSERT(second_key != server["env"].end());
	UAM_ASSERT_EQ(second_key->value("value", ""), fixture.app.uam_control_capabilities.back().request_key);
	UAM_ASSERT(second_key->value("value", "") != key);
	UAM_ASSERT_EQ(write("cross-session", uam::UamControlService::SignRequestForTests(body("cross-session"), second_key->value("value", ""))), refusal);
}

UAM_TEST(UamControlListedButUnreadableRequestRetriesInsteadOfAnsweringMalformed)
{
	if (ReadsThroughPermissions()) return;
	ControlAgentWaitFixture fixture;
	const fs::path responses = fixture.capability_directory / "responses";
	const fs::path ready_reply = responses / "unreadable-then-ready.json";
	{
		UnreadableFile held(PublishRequest(fixture.app, fixture.capability_directory, "unreadable-then-ready"));
		for (int poll = 0; poll < 5; ++poll)
		{
			(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
			UAM_ASSERT(!fs::exists(ready_reply)); // No error reply that could replace a delivered one.
			UAM_ASSERT(fs::exists(held.path));
		}
		held.Release();
	}
	UAM_ASSERT(AwaitPublishedReply(fixture.app, ready_reply).value("ok", false));
	// A file that never becomes readable is rejected after the wall-clock grace, whatever the poll rate.
	UnreadableFile stuck(PublishRequest(fixture.app, fixture.capability_directory, "never-readable"));
	const fs::path stuck_reply = responses / "never-readable.json";
	const auto started = std::chrono::steady_clock::now();
	while (!fs::exists(stuck_reply) && std::chrono::steady_clock::now() - started < std::chrono::seconds(6))
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	const auto elapsed = std::chrono::steady_clock::now() - started;
	UAM_ASSERT(elapsed >= std::chrono::seconds(2));
	UAM_ASSERT(elapsed < std::chrono::seconds(6));
	UAM_ASSERT_EQ(ReadPublishedReply(stuck_reply), (nlohmann::json{{"ok", false}, {"error", "Malformed or oversized control request."}}));
}

UAM_TEST(UamControlLeftoverRequestNeverOverwritesAnsweredOrWaitingReply)
{
	if (ReadsThroughPermissions()) return;
	ControlAgentWaitFixture fixture;
	const fs::path capability = fixture.capability_directory;
	const fs::path reply = capability / "responses" / "answered.json";
	PublishRequest(fixture.app, capability, "answered");
	const nlohmann::json delivered = AwaitPublishedReply(fixture.app, reply);
	UAM_ASSERT(delivered.value("ok", false));
	const auto settle = [&] { for (int poll = 0; poll < 5; ++poll) (void)uam::UamControlService::ProcessPendingRequests(fixture.app); };
	// (a) Removal failed but the file stays readable: a replay must not answer over the delivered reply.
	const fs::path replay = PublishRequest(fixture.app, capability, "answered");
	settle();
	UAM_ASSERT_EQ(ReadPublishedReply(reply), delivered);
	UAM_ASSERT(!fs::exists(replay));
	// (b) The same leftover is unreadable (Windows delete-pending): still never answered, even past the grace.
	{
		UnreadableFile held(PublishRequest(fixture.app, capability, "answered"));
		const auto started = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2500))
		{
			(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		held.Release();
	}
	settle();
	UAM_ASSERT_EQ(ReadPublishedReply(reply), delivered);
	// (c) The leftover is empty.
	const fs::path empty = capability / "requests" / "answered.json";
	UAM_ASSERT(uam::io::WriteTextFile(empty, ""));
	settle();
	UAM_ASSERT_EQ(ReadPublishedReply(reply), delivered);
	UAM_ASSERT(!fs::exists(empty));
	// A pending agent_wait ID gets no error published under it while the wait is live.
	const std::string child_id = fixture.Delegate("plan");
	auto& child = fixture.Run(child_id);
	child.status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, child));
	UAM_ASSERT(fixture.Call("live-wait", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	const fs::path wait_replay = PublishRequest(fixture.app, capability, "live-wait", "agent_wait", {{"runId", child_id}});
	settle();
	UAM_ASSERT(!fs::exists(wait_replay));
	UAM_ASSERT(!fs::exists(capability / "responses" / "live-wait.json"));
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
}

UAM_TEST(UamControlBadRequestFilesNeverDelayAnotherCapability)
{
	if (ReadsThroughPermissions()) return;
	ControlDelegationPermissionFixture fixture("default", "yolo");
	ChatSession other = ChatDomainService().CreateNewChat("", "codex-cli", false);
	other.workspace_directory = (fixture.temp.root / "workspace").string();
	other.execution_host_id = "local";
	other.uam_control_enabled = true;
	other.approval_mode = "default";
	other.command_safety_tier = "yolo";
	other.uam_agent_id = "build";
	fixture.app.chats.push_back(other);
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.app.chats.back()));
	const std::string second = fixture.Attach(other.id, "write", "build", {});
	UAM_ASSERT_EQ(fixture.app.uam_control_capabilities.front().id, fixture.capability_id); // Processed first.
	const fs::path noisy = CapabilityDirectory(fixture.app, fixture.capability_id);
	const fs::path quiet = CapabilityDirectory(fixture.app, second);
	// Sixteen early-sorting dangling links and ten locked files, under the 32-file queue limit.
	std::vector<fs::path> links;
	for (int index = 0; index < 16; ++index)
	{
		const fs::path link = noisy / "requests" / ("0-link-" + std::to_string(index) + ".json");
		std::error_code link_error;
		fs::create_symlink(noisy / "missing-target.json", link, link_error);
		if (!link_error) links.push_back(link); // Windows without symlink privilege tests the locked files only.
	}
	std::vector<std::unique_ptr<UnreadableFile>> locked;
	for (int index = 0; index < 10; ++index)
		locked.push_back(std::make_unique<UnreadableFile>(PublishRequest(fixture.app, noisy, "1-locked-" + std::to_string(index))));
	PublishRequest(fixture.app, noisy, "9-noisy-valid");
	PublishRequest(fixture.app, quiet, "9-quiet-valid");
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	// The other capability's request runs on the first tick (its reply follows its durable audit); links are rejected and removed at once.
	UAM_ASSERT(!fs::exists(quiet / "requests" / "9-quiet-valid.json"));
	// Rejections spend only the noisy capability's own budget, and locked files spend none of it.
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(!fs::exists(noisy / "requests" / "9-noisy-valid.json"));
	UAM_ASSERT(AwaitPublishedReply(fixture.app, quiet / "responses" / "9-quiet-valid.json").value("ok", false));
	UAM_ASSERT(AwaitPublishedReply(fixture.app, noisy / "responses" / "9-noisy-valid.json").value("ok", false));
	for (const auto& link : links)
	{
		UAM_ASSERT(!fs::exists(fs::symlink_status(link)));
		UAM_ASSERT_EQ(ReadPublishedReply(noisy / "responses" / link.filename()).at("ok"), nlohmann::json(false));
	}
	for (const auto& file : locked)
	{
		UAM_ASSERT(fs::exists(file->path));
		UAM_ASSERT(!fs::exists(noisy / "responses" / file->path.filename()));
	}
}

UAM_TEST(UamControlOutstandingWaitIdStaysProtectedAfterSeenCacheEviction)
{
	ControlAgentWaitFixture fixture;
	const std::string child_id = fixture.Delegate("plan");
	auto& child = fixture.Run(child_id);
	child.status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, child));
	UAM_ASSERT(fixture.Call("long-wait", "agent_wait", {{"runId", child_id}}).value("pendingAgentWait", false));
	// 256 newer accepted IDs evict the wait's ID from the bounded seen cache; heartbeats skip the rate limit.
	for (int index = 0; index < 300; ++index)
		UAM_ASSERT(fixture.Call("newer-" + std::to_string(index), "_mcp_heartbeat", {{"connectionId", "manager-test-connection"}}).value("ok", false));
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().seen_request_ids.contains("long-wait"));
	const fs::path leftover = fixture.capability_directory / "requests" / "long-wait.json";
	UAM_ASSERT(uam::io::WriteTextFile(leftover, ""));
	for (int poll = 0; poll < 5; ++poll) (void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(!fs::exists(leftover));
	UAM_ASSERT(!fs::exists(fixture.capability_directory / "responses" / "long-wait.json"));
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_agent_wait);
}

UAM_TEST(UamControlRequestSwappedForFifoNeverBlocksThePoll)
{
#ifdef _WIN32
	return; // No FIFOs on Windows; the reader there opens without following reparse points and checks the handle.
#else
	ControlAgentWaitFixture fixture;
	const fs::path requests = fixture.capability_directory / "requests";
	const fs::path target = requests / "swapped.json";
	const fs::path regular = fixture.temp.root / "regular-stage";
	const fs::path fifo = fixture.temp.root / "fifo-stage";
	const std::string body = uam::UamControlService::SignRequestForTests({{"requestId", "swapped"}, {"method", "goal_get"}, {"arguments", nlohmann::json::object()}},
	    fixture.app.uam_control_capabilities.front().request_key).dump();
	std::atomic<bool> stop{false};
	// Swap a regular request and a FIFO under the same name as fast as possible, so the size and link checks
	// see a regular file and the open meets the FIFO. A blocking open would hang the poll until a writer appears.
	std::jthread swapper([&]
	{
		while (!stop)
		{
			std::error_code ignored;
			{ std::ofstream(regular) << body; }
			fs::rename(regular, target, ignored);
			if (::mkfifo(fifo.c_str(), 0600) == 0) fs::rename(fifo, target, ignored);
			fs::remove(fifo, ignored);
		}
	});
	std::atomic<bool> polling_done{false};
	std::atomic<bool> unblocked_by_watchdog{false};
	std::jthread watchdog([&]
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while (!polling_done && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		while (!polling_done)
		{
			stop = true;
			const int writer = ::open(target.c_str(), O_WRONLY | O_NONBLOCK); // Releases a reader blocked on the FIFO.
			if (writer >= 0) { unblocked_by_watchdog = true; ::close(writer); }
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	});
	const auto started = std::chrono::steady_clock::now();
	while (std::chrono::steady_clock::now() - started < std::chrono::seconds(3))
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	polling_done = true;
	stop = true;
	swapper.join();
	watchdog.join();
	UAM_ASSERT(!unblocked_by_watchdog);
#endif
}

namespace
{
	// The parent of a delegation: a 2,000-message root chat whose agent polls one child's status.
	struct StatusPollingFixture : ControlAgentWaitFixture
	{
		std::string child_id;
		StatusPollingFixture(int messages = 2000, std::size_t bytes_each = 6 * 1024)
		{
			child_id = Delegate("plan");
			ChatSession& root = *ChatDomainService().FindChatById(app, root_id);
			for (int index = 0; index < messages; ++index)
				root.messages.push_back({.role = index % 2 == 0 ? MessageRole::User : MessageRole::Assistant,
				    .content = std::string(bytes_each, static_cast<char>('a' + index % 26))});
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, root));
		}
		ChatSession& Root() { return *ChatDomainService().FindChatById(app, root_id); }
		fs::path Reply(const std::string& id) const { return capability_directory / "responses" / (id + ".json"); }
		// Runs the poll-loop work (control requests, then the save flush) until the reply is published.
		double PollUntilReply(const std::string& id, double& waited_ms)
		{
			double longest = 0.0;
			const auto start = std::chrono::steady_clock::now();
			const auto ms = [](std::chrono::steady_clock::time_point from) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(); };
			while (!fs::exists(Reply(id)) && std::chrono::steady_clock::now() - start < std::chrono::seconds(120))
			{
				const auto poll = std::chrono::steady_clock::now();
				(void)uam::UamControlService::ProcessPendingRequests(app);
				(void)uam::FlushPendingChatSaves(app);
				longest = std::max(longest, ms(poll));
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			UAM_ASSERT(fs::exists(Reply(id)));
			waited_ms = ms(start);
			return longest;
		}
	};
}

// An agent polling agent_status on a 2,000-message root chat, measured through the production request path.
UAM_TEST(UamControlStatusPollingMeasurements)
{
	StatusPollingFixture fixture;
	double longest = 0.0, waited = 0.0, waited_total = 0.0;
	for (int call = 0; call < 10; ++call)
	{
		const std::string id = "status-poll-" + std::to_string(call);
		(void)PublishRequest(fixture.app, fixture.capability_directory, id, "agent_status", {{"runId", fixture.child_id}});
		longest = std::max(longest, fixture.PollUntilReply(id, waited));
		waited_total += waited;
		UAM_ASSERT(ReadPublishedReply(fixture.Reply(id)).value("ok", false));
	}
	std::fprintf(stderr, "[measure] agent_status polling on a 2000-message (12 MB) root chat: longest single poll %.1f ms; mean request-to-reply %.1f ms\n", longest, waited_total / 10.0);
}

// The reply to a read-only tool is evidence its audit record is on disk: a crash before the background save leaves
// no reply, and the poll that ran the tool never wrote the transcript itself.
UAM_TEST(UamControlReadOnlyReplyFollowsDurableAuditOffPoll)
{
	StatusPollingFixture fixture;
	// Calibration: the blocking work this guards against, a synchronous save of the fixture root chat (median of three).
	std::vector<double> saves;
	for (int run = 0; run < 3; ++run)
	{
		const auto start = std::chrono::steady_clock::now();
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Root()));
		saves.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	}
	std::ranges::sort(saves);
	const auto on_disk = [&](const std::string& id)
	{
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id, true, nullptr, false);
		UAM_ASSERT(saved.has_value());
		return std::ranges::any_of(saved->uam_control_audit, [&](const UamControlAuditRecord& record) { return record.request_id == id; });
	};
	for (const std::string id : {"durable-status-1", "durable-status-2"})
	{
		(void)PublishRequest(fixture.app, fixture.capability_directory, id, "agent_status", {{"runId", fixture.child_id}});
		const auto start = std::chrono::steady_clock::now();
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		const double poll = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		std::fprintf(stderr, "[measure] agent_status request poll %.2f ms; synchronous root save median %.1f ms\n", poll, saves[1]);
		// Per-poll budget below one unit of the guarded work (half the cheapest calibration save), so a synchronous save fails it.
		UAM_ASSERT(poll < saves.front() / 2.0);
		// Simulated crash point: the tool ran and its record is in memory, but nothing durable yet and no reply.
		UAM_ASSERT(std::ranges::any_of(fixture.Root().uam_control_audit, [&](const UamControlAuditRecord& record) { return record.request_id == id; }));
		UAM_ASSERT(!on_disk(id));
		UAM_ASSERT(!fs::exists(fixture.Reply(id)));
		const nlohmann::json reply = AwaitPublishedReply(fixture.app, fixture.Reply(id));
		UAM_ASSERT(reply.value("ok", false));
		UAM_ASSERT_EQ(reply["result"]["runId"], nlohmann::json(fixture.child_id));
		UAM_ASSERT(on_disk(id));
	}
	// A leftover copy of an answered request is never run or answered again.
	const fs::path replay = PublishRequest(fixture.app, fixture.capability_directory, "durable-status-1", "agent_status", {{"runId", fixture.child_id}});
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(!fs::exists(replay));
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_audited_replies.empty());
}

// While the audit cannot be written, no reply is given; once the folder is writable again the save is retried and the reply follows.
UAM_TEST(UamControlReadOnlySaveFailurePreservesFullAuditWindow)
{
	ControlAgentWaitFixture fixture;
	ChatSession& root = *ChatDomainService().FindChatById(fixture.app, fixture.root_id);
	root.uam_control_audit.clear();
	for (int index = 0; index < 64; ++index)
		root.uam_control_audit.push_back({.request_id = "retained-" + std::to_string(index), .method = "agent_list", .result = "ok"});
	const fs::path data_root = fixture.app.data_root;
	UAM_ASSERT(ChatRepository::SaveChat(data_root, root));
	const fs::path blocked = fixture.temp.root / "blocked-audit-root";
	UAM_ASSERT(uam::io::WriteTextFile(blocked, "not a directory"));
	fixture.app.data_root = blocked;
	const nlohmann::json refused = fixture.Call("failed-audit", "agent_list", nlohmann::json::object());
	UAM_ASSERT(!refused.value("ok", true));
	UAM_ASSERT_EQ(refused.value("error", std::string()), std::string("Control result could not be durably recorded."));
	UAM_ASSERT_EQ(root.uam_control_audit.size(), std::size_t{64});
	for (int index = 0; index < 64; ++index)
		UAM_ASSERT_EQ(root.uam_control_audit[index].request_id, "retained-" + std::to_string(index));
	fixture.app.data_root = data_root;
	// A later successful save must retain the complete old window too, including the oldest record.
	UAM_ASSERT(ChatRepository::SaveChat(data_root, root));
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(data_root, fixture.root_id, true, nullptr, false);
	UAM_ASSERT(saved && saved->uam_control_audit.size() == 64);
	UAM_ASSERT_EQ(saved->uam_control_audit.front().request_id, std::string("retained-0"));
	UAM_ASSERT_EQ(saved->uam_control_audit.back().request_id, std::string("retained-63"));
}

UAM_TEST(UamControlReadOnlyEvictedAuditRetiresItsPendingReply)
{
	StatusPollingFixture fixture(20, 256);
	const fs::path data_root = fixture.app.data_root;
	const fs::path blocked = fixture.temp.root / "blocked-evicted-audit-root";
	UAM_ASSERT(uam::io::WriteTextFile(blocked, "not a directory"));
	fixture.app.data_root = blocked;
	(void)PublishRequest(fixture.app, fixture.capability_directory, "evicted-status", "agent_status", {{"runId", fixture.child_id}});
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(!fs::exists(fixture.Reply("evicted-status")));
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_audited_replies.empty());
	// Reach an actual preparation failure: no successful publisher can harvest this receipt.
	const auto failed_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!fixture.app.chat_save_failures_by_chat_id.contains(fixture.root_id) && std::chrono::steady_clock::now() < failed_deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	UAM_ASSERT(fixture.app.chat_save_failures_by_chat_id.contains(fixture.root_id));
	UAM_ASSERT(!fs::exists(fixture.Reply("evicted-status")));
	// Model the last-64 audit window advancing while storage remains unwritable.
	fixture.Root().uam_control_audit.clear();
	for (int index = 0; index < 64; ++index)
		fixture.Root().uam_control_audit.push_back({.request_id = "newer-" + std::to_string(index), .method = "agent_list", .result = "ok"});
	const nlohmann::json reply = AwaitPublishedReply(fixture.app, fixture.Reply("evicted-status"));
	UAM_ASSERT(!reply.value("ok", true));
	UAM_ASSERT_EQ(reply.value("error", std::string()), std::string("Control result could not be durably recorded."));
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_audited_replies.empty());
	UAM_ASSERT_EQ(fixture.app.data_root, blocked);
	// Only after refusal may unrelated owed transcript saves recover and drain.
	fixture.app.data_root = data_root;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!fixture.app.pending_chat_save_at_by_chat_id.empty() && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
}

UAM_TEST(UamControlReadOnlyReplyWaitsWhileAuditCannotBeSaved)
{
	StatusPollingFixture fixture(20, 256);
	const fs::path data_root = fixture.app.data_root;
	const fs::path blocked = fixture.temp.root / "blocked-data-root";
	UAM_ASSERT(uam::io::WriteTextFile(blocked, "not a directory"));
	(void)PublishRequest(fixture.app, fixture.capability_directory, "blocked-status", "agent_status", {{"runId", fixture.child_id}});
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	fixture.app.data_root = blocked;
	const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
	while (std::chrono::steady_clock::now() < until)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		UAM_ASSERT(!fs::exists(fixture.Reply("blocked-status")));
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	fixture.app.data_root = data_root;
	UAM_ASSERT(AwaitPublishedReply(fixture.app, fixture.Reply("blocked-status")).value("ok", false));
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(data_root, fixture.root_id, true, nullptr, false);
	UAM_ASSERT(saved && std::ranges::any_of(saved->uam_control_audit, [](const UamControlAuditRecord& record) { return record.request_id == "blocked-status"; }));
}

namespace
{
	bool AuditOnDisk(const uam::AppState& app, const std::string& root_id, const std::string& request_id)
	{
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, root_id, true, nullptr, false);
		UAM_ASSERT(saved.has_value());
		return std::ranges::any_of(saved->uam_control_audit, [&](const UamControlAuditRecord& record) { return record.request_id == request_id; });
	}

	std::size_t ResultCards(const ChatSession& chat, const std::string& run_id)
	{
		std::size_t count = 0;
		for (const Message& message : chat.messages)
			count += static_cast<std::size_t>(std::ranges::count(message.tool_calls, "uam-agent-result-" + run_id, &ToolCall::id));
		return count;
	}
}

// #986: a mutating call that changed nothing on the root but its audit record (a rejected agent_cancel and an
// accepted one) replies like a read-only tool: the poll does not save the root, the reply exists only once the record
// is durable, and a crash before then leaves no reply. Listed in tests/ci_serial.txt for the rejected call's budget.
UAM_TEST(UamControlAuditOnlyMutationReplyFollowsDurableAuditOffPoll)
{
	StatusPollingFixture fixture;
	// Calibration: the blocking work this guards against, a synchronous save of the fixture root chat (median of three).
	std::vector<double> saves;
	for (int run = 0; run < 3; ++run)
	{
		const auto start = std::chrono::steady_clock::now();
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Root()));
		saves.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	}
	std::ranges::sort(saves);
	const auto transcript = fixture.Root().messages;
	const struct { const char* id; nlohmann::json arguments; bool ok; } calls[] = {
	    {"rejected-cancel", {{"runId", "not-a-descendant"}}, false},
	    {"accepted-cancel", {{"runId", fixture.child_id}}, true}};
	for (const auto& call : calls)
	{
		(void)PublishRequest(fixture.app, fixture.capability_directory, call.id, "agent_cancel", call.arguments);
		const std::optional<std::string> root_revision = ChatRepository::ChatStorageRevision(fixture.app.data_root, fixture.root_id);
		const auto start = std::chrono::steady_clock::now();
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		const double poll = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		std::fprintf(stderr, "[measure] %s request poll %.2f ms; synchronous root save median %.1f ms\n", call.id, poll, saves[1]);
		// The poll that ran the call did not write the root chat file.
		UAM_ASSERT(ChatRepository::ChatStorageRevision(fixture.app.data_root, fixture.root_id) == root_revision);
		// Per-poll budget below one unit of the guarded work (half the cheapest calibration save), so a synchronous save
		// fails it. Only for the refused call: an accepted cancel also writes its run ledger durably on this poll.
		if (!call.ok) UAM_ASSERT(poll < saves.front() / 2.0);
		const auto in_memory = std::ranges::find(fixture.Root().uam_control_audit, std::string(call.id), &UamControlAuditRecord::request_id);
		UAM_ASSERT(in_memory != fixture.Root().uam_control_audit.end());
		UAM_ASSERT_EQ(in_memory->result, std::string(call.ok ? "ok" : "rejected"));
		// Simulated crash point: the call ran and its record is in memory, but nothing durable yet and no reply.
		UAM_ASSERT(!AuditOnDisk(fixture.app, fixture.root_id, call.id));
		UAM_ASSERT(!fs::exists(fixture.Reply(call.id)));
		const nlohmann::json reply = AwaitPublishedReply(fixture.app, fixture.Reply(call.id));
		UAM_ASSERT_EQ(reply.value("ok", !call.ok), call.ok);
		if (!call.ok) UAM_ASSERT_EQ(reply.value("error", std::string()), std::string("Agent run is outside this capability's descendant scope."));
		else UAM_ASSERT_EQ(reply["result"]["status"], nlohmann::json("cancelled"));
		UAM_ASSERT(AuditOnDisk(fixture.app, fixture.root_id, call.id));
	}
	UAM_ASSERT(fixture.Root().messages == transcript);
	UAM_ASSERT(fixture.app.uam_control_capabilities.front().pending_audited_replies.empty());
	// A leftover copy of an answered mutating request is never run or answered again.
	const fs::path replay = PublishRequest(fixture.app, fixture.capability_directory, "accepted-cancel", "agent_cancel", {{"runId", fixture.child_id}});
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(!fs::exists(replay));
	UAM_ASSERT_EQ(std::ranges::count(fixture.Root().uam_control_audit, std::string("accepted-cancel"), &UamControlAuditRecord::request_id), std::ptrdiff_t{1});
}

// #986: while a deferred audit save of the root is pending, a finished child's result waits for it and is then
// delivered exactly once: no second card on later polls, and none after a restart from the saved files.
UAM_TEST(UamControlDeferredAuditSaveKeepsRootResultDeliveryExactlyOnce)
{
	StatusPollingFixture fixture(200, 256);
	// Delivery waits until the saved parent equals memory. A Codex chat keeps only a valid thread id on load, so the
	// fixture's placeholder id would never read back; give the root and its session a real one, saved.
	const std::string thread_id = "019a2f6e-0986-7c3a-9b1e-4f2d8c6a0986";
	fixture.Root().native_session_id = thread_id;
	fixture.app.acp_sessions.front()->session_id = fixture.app.acp_sessions.front()->codex_thread_id = thread_id;
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Root()));
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id, false, nullptr, false)->native_session_id, thread_id);
	AgentRun& child = fixture.Run(fixture.child_id);
	child.status = "completed";
	child.result_excerpt = "Exact child result bytes.";
	child.deliver_result_to_root_chat = true;
	child.result_delivery_id = child.id;
	child.finished_at = uam::time::TimestampNow();
	child.finished_at_epoch_ms = uam::time::SystemEpochMillisecondsNow();
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, child));
	const std::size_t saved_rows = fixture.Root().messages.size();

	(void)PublishRequest(fixture.app, fixture.capability_directory, "pending-audit", "agent_cancel", {{"runId", "not-a-descendant"}});
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	UAM_ASSERT(!fs::exists(fixture.Reply("pending-audit")));
	UAM_ASSERT(!AuditOnDisk(fixture.app, fixture.root_id, "pending-audit"));
	// The scheduler sees memory ahead of the saved parent and does not deliver over it.
	std::int64_t clock = 100000;
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, clock);
	UAM_ASSERT(!fixture.Run(fixture.child_id).root_result_delivered);
	UAM_ASSERT_EQ(ResultCards(fixture.Root(), fixture.child_id), std::size_t{0});

	// The poll loop runs on: control requests, the scheduler and the save flush.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while ((!fs::exists(fixture.Reply("pending-audit")) || !fixture.Run(fixture.child_id).root_result_delivered) && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, clock += 50);
		(void)uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(fs::exists(fixture.Reply("pending-audit")));
	UAM_ASSERT(fixture.Run(fixture.child_id).root_result_delivered);
	UAM_ASSERT(AuditOnDisk(fixture.app, fixture.root_id, "pending-audit"));
	for (int poll = 0; poll < 3; ++poll)
	{
		(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
		(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, clock += 3000);
		(void)uam::FlushPendingChatSaves(fixture.app);
	}
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.root_id, true, nullptr, false);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(ResultCards(*saved, fixture.child_id), std::size_t{1});
	UAM_ASSERT_EQ(ResultCards(fixture.Root(), fixture.child_id), std::size_t{1});
	UAM_ASSERT_EQ(saved->messages.size(), saved_rows + 1);

	// A restart from the saved files finds the delivered card and its receipt, and writes nothing twice.
	uam::AppState restarted;
	restarted.data_root = fixture.app.data_root;
	restarted.chats.push_back(*saved);
	auto ledger = uam::AgentRunLedger::LoadAllReadOnly(restarted.data_root);
	UAM_ASSERT(ledger.errors.empty());
	restarted.agent_runs = std::move(ledger.runs);
	for (int poll = 0; poll < 3; ++poll)
		(void)uam::AgentRunScheduler::PollAtForTests(restarted, clock += 3000);
	const std::optional<ChatSession> after_restart = ChatRepository::LoadLocalChat(restarted.data_root, fixture.root_id, true, nullptr, false);
	UAM_ASSERT(after_restart.has_value());
	UAM_ASSERT_EQ(ResultCards(*after_restart, fixture.child_id), std::size_t{1});
	UAM_ASSERT_EQ(after_restart->messages.size(), saved_rows + 1);
}

// #986: the calls whose rollback copy leaves the transcript out never write the root's messages when they answer at
// once (a pending approval or chat creation answers later and never reaches that rollback). The stamp changes on any
// write access, so an unchanged stamp is the proof the transcript-free copy restores everything the call changed.
UAM_TEST(UamControlTranscriptFreeRollbackCallsLeaveTheTranscriptUnwritten)
{
	ControlAgentWaitFixture fixture;
	for (int index = 0; index < 20; ++index)
		ChatDomainService().FindChatById(fixture.app, fixture.root_id)->messages.push_back(
		    {.role = index % 2 == 0 ? MessageRole::User : MessageRole::Assistant, .content = "Row " + std::to_string(index), .created_at = "2026-11-23 10:00:00"});
	const struct { const char* method; nlohmann::json arguments; } calls[] = {
	    {"pr_watch", {{"url", "https://github.com/owner/repo/pull/1"}}},
	    {"pr_unwatch", {{"url", "https://github.com/owner/repo/pull/1"}}},
	    {"agent_cancel", {{"runId", "not-a-descendant"}}},
	    {"goal_create", {{"objective", "Finish the fixture."}, {"idempotencyKey", "transcript-free-goal"}}},
	    {"agent_delegate", {{"agentId", "plan"}, {"task", "Inspect the private fixture."}}},
	    {"chat_create", {{"task", "Start a separate fixture chat."}}},
	    {"html_view_preview", {{"title", "Fixture"}, {"html", "<p>Fixture</p>"}}},
	    {"user_question", {{"question", "Continue?"}}},
	    {"computer_use_request", {{"reason", "Inspect the fixture window."}}},
	    {"secret_request", {{"label", "Fixture token"}, {"reason", "The fixture needs a token."}}}};
	int index = 0;
	for (const auto& call : calls)
	{
		const std::uint64_t stamp = ChatDomainService().FindChatById(fixture.app, fixture.root_id)->messages.revision();
		const nlohmann::json reply = fixture.Call("transcript-free-" + std::to_string(index++), call.method, call.arguments);
		const bool answers_later = reply.value("pendingApproval", false) || reply.value("pendingChatCreate", false) || reply.value("pendingRenderCheck", false);
		if (!answers_later)
			UAM_ASSERT_EQ(ChatDomainService().FindChatById(fixture.app, fixture.root_id)->messages.revision(), stamp);
	}
}

// #986: goal_create changes the root's goal fields, so it keeps the synchronous save and its rollback. With the root's
// saves refused, the goal, the audit record and every other saved field are rolled back and the transcript is untouched.
UAM_TEST(UamControlGoalCreateRollbackRestoresGoalAndKeepsTranscript)
{
	ControlAgentWaitFixture fixture;
	ChatSession* root = ChatDomainService().FindChatById(fixture.app, fixture.root_id);
	for (int index = 0; index < 40; ++index)
		root->messages.push_back({.role = MessageRole::Assistant, .content = "Earlier answer " + std::to_string(index)});
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, *root));
	ChatSession foreign = *root;
	foreign.managed_followup_incarnation = "8f1c2b9e-4d3a-4c55-9b0e-000000000987";
	UAM_ASSERT(fs::remove(AppPaths::UamChatFilePath(fixture.app.data_root, root->id)));
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, foreign));
	UAM_ASSERT(!ChatRepository::SaveChat(fixture.app.data_root, *root));
	const std::string saved_fields = ChatRepository::ChatMetadataFingerprint(fixture.app.data_root, *root);
	const auto goals = root->goals.size();
	const std::string active_goal = root->active_goal_id;
	const auto transcript = root->messages;
	const std::uint64_t stamp = root->messages.revision();
	const std::size_t audit = root->uam_control_audit.size();

	const nlohmann::json refused = fixture.Call("rollback-goal", "goal_create", {{"objective", "Finish the fixture."}, {"idempotencyKey", "rollback-goal-key"}});
	UAM_ASSERT(!refused.value("ok", true));
	UAM_ASSERT_EQ(refused.value("error", std::string()), std::string("Control result could not be durably recorded."));
	root = ChatDomainService().FindChatById(fixture.app, fixture.root_id);
	UAM_ASSERT(root != nullptr);
	UAM_ASSERT_EQ(root->goals.size(), goals);
	UAM_ASSERT_EQ(root->active_goal_id, active_goal);
	UAM_ASSERT_EQ(root->uam_control_audit.size(), audit);
	UAM_ASSERT_EQ(ChatRepository::ChatMetadataFingerprint(fixture.app.data_root, *root), saved_fields);
	UAM_ASSERT(root->messages == transcript);
	UAM_ASSERT_EQ(root->messages.revision(), stamp);
}
