#include "test_harness.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/platform/platform_services.h"

#include <chrono>
#include <algorithm>
#include <map>
#include <memory>
#include <thread>
#include <tuple>

using namespace uam_test;

namespace
{
	const std::string kPermissionThread = "08f433b8-6172-4ef6-b3b7-6c2846412b17";

	class PermissionWire
	{
	public:
		PermissionWire(uam::AcpSessionState& session, const std::filesystem::path& directory) : m_session(session)
		{
			const std::vector<std::string> sink = StdioCatArgv();
			std::string error;
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(session, directory, sink, &error));
		}
		~PermissionWire()
		{
			PlatformServicesFactory::Instance().process_service.StopStdioProcess(m_session, true);
			PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(m_session);
		}
		nlohmann::json Read()
		{
			IPlatformProcessService& process = PlatformServicesFactory::Instance().process_service;
			process.CloseStdioProcessInput(m_session);
			std::string wire;
			std::string error;
			char bytes[8192];
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (wire.find('\n') == std::string::npos && std::chrono::steady_clock::now() < deadline)
			{
				const std::ptrdiff_t count = process.ReadStdioProcessStdout(m_session, bytes, sizeof(bytes), &error);
				if (count > 0) wire.append(bytes, static_cast<std::size_t>(count));
				else std::this_thread::yield();
			}
			UAM_ASSERT(wire.find('\n') != std::string::npos);
			return nlohmann::json::parse(wire);
		}
	private:
		uam::AcpSessionState& m_session;
	};

	nlohmann::json ReviewerNotification(const nlohmann::json& reviewer, const std::string& thread)
	{
		return {{"jsonrpc", "2.0"}, {"method", "thread/settings/updated"},
		    {"params", {{"threadId", thread}, {"threadSettings", {{"approvalsReviewer", reviewer}}}}}};
	}

	nlohmann::json NativeCommandPermission()
	{
		return {{"jsonrpc", "2.0"}, {"id", 71}, {"method", "item/commandExecution/requestApproval"},
		    {"params", {{"threadId", kPermissionThread}, {"itemId", "command"}, {"command", "git status"}, {"cwd", "/fixture"}}}};
	}
}

UAM_TEST(CodexNativeReviewerChoicesApplyToFreshAndResumedThreads)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("codex-cli");
	for (const bool resume : {false, true})
	{
		for (const std::string tier : {"aiReview", "acceptEdits", "off", "yolo"})
		{
			for (const std::string mode : {"default", "plan"})
			{
				ChatSession chat;
				chat.provider_id = "codex-cli";
				chat.command_safety_tier = tier;
				chat.approval_mode = mode;
				if (resume) chat.native_session_id = kPermissionThread;
				std::string method;
				const nlohmann::json request = runtime.OnAcpBuildSetupRequest(1, chat, "/fixture", true, method);
				UAM_ASSERT_EQ(method, resume ? std::string("thread/resume") : std::string("thread/start"));
				UAM_ASSERT_EQ(request["params"].value("approvalsReviewer", ""), tier == "aiReview" && mode != "plan" ? std::string("auto_review") : std::string("user"));
				UAM_ASSERT_EQ(request["params"]["sandbox"], mode == "plan" ? nlohmann::json("read-only") : nlohmann::json("workspace-write"));
				UAM_ASSERT_EQ(request["params"]["approvalPolicy"], nlohmann::json("on-request"));
			}
		}
	}
#endif
}

UAM_TEST(CodexNativeTurnReviewerPreservesManagedReadOnlyBounds)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("codex-cli");
	for (const std::string bound : {"automatic", "plan", "read-agent", "goal-review"})
	{
		ChatSession chat;
		chat.command_safety_tier = "aiReview";
		chat.model_id = "fixture-model";
		chat.workspace_directory = "/fixture";
		chat.approval_mode = bound == "plan" ? "plan" : "default";
		uam::AcpSessionState session;
		session.session_id = kPermissionThread;
		if (bound == "read-agent") session.active_uam_agent_workspace_access = "read";
		session.goal_review_turn = bound == "goal-review";
		std::string method;
		const nlohmann::json request = runtime.OnAcpBuildPrompt(session, 2, "Fixture", chat, method);
		const bool read_only = bound != "automatic";
		UAM_ASSERT_EQ(request["params"].value("approvalsReviewer", ""), read_only ? std::string("user") : std::string("auto_review"));
		UAM_ASSERT_EQ(request["params"]["sandboxPolicy"]["type"], read_only ? nlohmann::json("readOnly") : nlohmann::json("workspaceWrite"));
		UAM_ASSERT_EQ(request["params"]["sandboxPolicy"]["networkAccess"], nlohmann::json(false));
		UAM_ASSERT_EQ(request["params"]["approvalPolicy"], nlohmann::json("on-request"));
		UAM_ASSERT_EQ(request["params"]["collaborationMode"]["mode"], read_only ? nlohmann::json("plan") : nlohmann::json("default"));
	}
#endif
}

UAM_TEST(CodexLifecyclePropagatesAutomaticTierAndReadOnlySetup)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	for (const std::string phase : {"turn", "read-agent-setup", "goal-review-setup"})
	{
		TempDir temp("uam-codex-permission-wire");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "permission-wire";
		chat.provider_id = "codex-cli";
		chat.command_safety_tier = "aiReview";
		chat.workspace_directory = temp.root.string();
		ChatSession discovery;
		discovery.id = chat.id;
		app.model_discovery_chats.push_back(discovery);
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "codex-app-server";
		session.running = true;
		session.initialized = true;
		PermissionWire wire(session, temp.root);
		if (phase == "turn")
		{
			session.session_ready = true;
			session.processing = true;
			session.session_id = kPermissionThread;
			session.queued_prompt = "Fixture";
			UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
		}
		else
		{
			if (phase == "read-agent-setup") session.active_uam_agent_workspace_access = "read";
			session.goal_review_turn = phase == "goal-review-setup";
			UAM_ASSERT(uam::acp_detail::SendSessionSetupIfReady(app, session, chat));
		}
		const nlohmann::json request = wire.Read();
		UAM_ASSERT_EQ(request["params"].value("approvalsReviewer", ""), phase == "turn" ? std::string("auto_review") : std::string("user"));
		if (phase != "turn") UAM_ASSERT_EQ(request["params"]["sandbox"], nlohmann::json("read-only"));
		UAM_ASSERT_EQ(chat.command_safety_tier, std::string("aiReview"));
		UAM_ASSERT(chat.approval_mode != "plan");
	}
#endif
}

UAM_TEST(CodexEffectiveReviewerNotificationsStayThreadScopedAndFailClosed)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	struct Case
	{
		nlohmann::json reviewer;
		std::string thread;
		bool known_thread;
		bool parent_review;
	};
	for (const Case& input : std::vector<Case>{{"auto_review", kPermissionThread, true, false}, {"guardian_subagent", kPermissionThread, true, false},
	         {"user", kPermissionThread, true, true}, {"unsupported", kPermissionThread, true, true}, {true, kPermissionThread, true, true},
	         {"auto_review", "another-thread", true, true}, {"auto_review", "", true, true}, {"auto_review", kPermissionThread, false, true}})
	{
		TempDir temp("uam-codex-effective-reviewer");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "effective-reviewer";
		chat.provider_id = "codex-cli";
		chat.command_safety_tier = "aiReview";
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "codex-app-server";
		session.running = true;
		session.session_id = kPermissionThread;
		if (input.known_thread) session.codex_thread_id = kPermissionThread;
		// Settings notifications must be accepted while idle, before the next turn's permission.
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, ReviewerNotification(input.reviewer, input.thread).dump()));
		session.processing = true;
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, NativeCommandPermission().dump()));
		UAM_ASSERT(session.waiting_for_permission);
		UAM_ASSERT(session.last_error.empty());
		UAM_ASSERT_EQ(std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.event == "permission_review"; }), input.parent_review);
	}
#endif
}

UAM_TEST(CodexNativeResidualEditPermissionCannotBeParentAutoGranted)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-codex-residual-edit");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "residual-codex-edit";
	chat.provider_id = "codex-cli";
	chat.command_safety_tier = "acceptEdits";
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "codex-app-server";
	session.running = true;
	session.processing = true;
	session.session_id = kPermissionThread;
	session.codex_thread_id = kPermissionThread;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, ReviewerNotification("auto_review", kPermissionThread).dump()));
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat,
	    nlohmann::json{{"jsonrpc", "2.0"}, {"id", 72}, {"method", "item/fileChange/requestApproval"},
	     {"params", {{"threadId", kPermissionThread}, {"itemId", "edit"}, {"reason", "Native approval required"}}}}.dump()));
	UAM_ASSERT(session.waiting_for_permission);
	UAM_ASSERT(session.last_error.empty());
#endif
}

UAM_TEST(CodexAcceptEditsUsesObservedChangesAndNeverAGrantRoot)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	for (const std::string scenario : {"inside", "outside", "grant-root", "unobserved"})
	{
		TempDir temp("uam-codex-accept-edits-scope");
		const std::filesystem::path workspace = temp.root / "workspace";
		std::filesystem::create_directories(workspace);
		uam::AppState app;
		app.data_root = temp.root / "data";
		ChatSession chat;
		chat.id = "codex-accept-edits-scope";
		chat.provider_id = "codex-cli";
		chat.execution_host_id = "local";
		chat.workspace_directory = workspace.string();
		chat.command_safety_tier = "acceptEdits";
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "codex-app-server";
		session.running = true;
		session.processing = true;
		session.session_id = kPermissionThread;
		session.codex_thread_id = kPermissionThread;
		if (scenario != "unobserved")
		{
			uam::AcpToolCallState item;
			item.id = "edit";
			item.kind = "fileChange";
			const std::string path = scenario == "outside" ? (temp.root / "outside.txt").string() : (workspace / "src" / "main.cpp").string();
			item.content = nlohmann::json{{"type", "fileChange"}, {"id", "edit"}, {"changes", {{{"path", path}, {"kind", "update"}}}}}.dump(2);
			session.tool_calls.push_back(std::move(item));
		}
		nlohmann::json params = {{"threadId", kPermissionThread}, {"itemId", "edit"}, {"reason", "Edit source"}};
		if (scenario == "grant-root") params["grantRoot"] = temp.root.string();
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat,
		    nlohmann::json{{"jsonrpc", "2.0"}, {"id", 73}, {"method", "item/fileChange/requestApproval"}, {"params", params}}.dump()));
		// No wire is attached, so an automatic approval would be attempted and the decision stays observable.
		UAM_ASSERT(session.waiting_for_permission);
		UAM_ASSERT_EQ(session.pending_permission.safety_tier == "acceptEdits", scenario == "inside");
	}
#endif
}

UAM_TEST(CodexCommandCwdAnchorsTheReadCeiling)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-codex-command-cwd");
	const std::filesystem::path workspace = temp.root / "workspace";
	std::filesystem::create_directories(workspace / "src");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession chat;
	chat.id = "codex-command-cwd";
	chat.provider_id = "codex-cli";
	chat.execution_host_id = "local";
	chat.workspace_directory = workspace.string();
	chat.command_safety_tier = "off";
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "codex-app-server";
	session.running = true;
	session.processing = true;
	session.session_id = kPermissionThread;
	session.codex_thread_id = kPermissionThread;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat,
	    nlohmann::json{{"jsonrpc", "2.0"}, {"id", 74}, {"method", "item/commandExecution/requestApproval"},
	     {"params", {{"threadId", kPermissionThread}, {"itemId", "cmd"}, {"command", "cat secret.txt"}, {"cwd", temp.root.string()}}}}.dump()));
	UAM_ASSERT(session.waiting_for_permission);
	UAM_ASSERT_EQ(session.pending_permission.read_scope.cwd, std::filesystem::path(temp.root.string()));
	// The same relative read is admitted from the workspace but not from a working directory outside it.
	uam::command_safety::ReadScope captured = session.pending_permission.read_scope;
	captured.resolve_executables = false; // Executable resolution has its own cases; this one isolates the cwd.
	UAM_ASSERT(!uam::command_safety::IsReadOnlyCommand(session.pending_permission.execution_command, captured));
	uam::command_safety::ReadScope inside = captured;
	inside.cwd = workspace / "src";
	UAM_ASSERT(uam::command_safety::IsReadOnlyCommand(session.pending_permission.execution_command, inside));
#endif
}

UAM_TEST(CodexSetupReviewerObservationResetsOnFreshInitialize)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-codex-reviewer-reset");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "reviewer-reset";
	chat.provider_id = "codex-cli";
	chat.command_safety_tier = "aiReview";
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "codex-app-server";
	session.running = true;
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById(chat.provider_id);
	UAM_ASSERT(runtime.OnAcpHandleResult(app, session, chat, "thread/start", "1",
	    {{"thread", {{"id", kPermissionThread}}}, {"approvalsReviewer", "auto_review"}}));
	session.processing = true;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, NativeCommandPermission().dump()));
	UAM_ASSERT(!std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.event == "permission_review"; }));
	session.pending_permission = {};
	session.waiting_for_permission = false;
	session.diagnostics.clear();
	(void)runtime.OnAcpBuildInitialize(session, 2);
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, NativeCommandPermission().dump()));
	UAM_ASSERT(session.waiting_for_permission);
	UAM_ASSERT(std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.event == "permission_review"; }));
#endif
}

UAM_TEST(CodexNativeReviewerWarningsAreScopedAndDoNotLeakSensitiveContent)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	for (const std::string thread : {kPermissionThread, std::string("another-thread"), std::string{}})
	{
		TempDir temp("uam-codex-review-warning");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "review-warning";
		chat.provider_id = "codex-cli";
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.provider_id = chat.provider_id;
		session.protocol_kind = "codex-app-server";
		session.running = true;
		session.codex_thread_id = kPermissionThread;
		const std::string warning = "Native reviewer rejected an action outside the task scope.";
		nlohmann::json frame = {{"jsonrpc", "2.0"}, {"method", "guardianWarning"}, {"params", {{"threadId", thread}, {"message", warning}}}};
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, frame.dump()));
		UAM_ASSERT_EQ(session.diagnostics.size(), thread == kPermissionThread ? std::size_t{1} : std::size_t{0});
		if (thread == kPermissionThread)
		{
			UAM_ASSERT_EQ(session.diagnostics.back().reason, std::string("native_review_warning"));
			UAM_ASSERT_EQ(session.diagnostics.back().message, warning);
			frame["params"]["message"] = "https://example.test/mcp?token=fixture-private";
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, frame.dump()));
			UAM_ASSERT_EQ(session.diagnostics.back().reason, std::string("native_review_warning_redacted"));
			UAM_ASSERT(session.diagnostics.back().message.empty());
			UAM_ASSERT(session.diagnostics.back().detail.empty());
			frame["params"]["message"] = std::string(511, 'x') + "\xE2\x82\xAC" + "tail";
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, frame.dump()));
			const std::string encoded = nlohmann::json{{"message", session.diagnostics.back().message}}.dump();
			UAM_ASSERT(!encoded.empty());
		}
		UAM_ASSERT(!session.processing);
		UAM_ASSERT(session.last_error.empty());
		UAM_ASSERT(session.pending_permission.request_id_json.empty());
	}
#endif
}

#if UAM_ENABLE_RUNTIME_CODEX_CLI
namespace
{
	struct McpRequestFixture
	{
		TempDir temp{"uam-codex-mcp-request"};
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;
		std::unique_ptr<PermissionWire> wire;

		explicit McpRequestFixture(const std::string& tier = "off", const std::string& mode = "default")
		{
			app.data_root = temp.root / "data";
			std::filesystem::create_directories(temp.root / "workspace");
			ChatSession chat;
			chat.id = "codex-mcp-request";
			chat.provider_id = "codex-cli";
			chat.execution_host_id = "local";
			chat.workspace_directory = (temp.root / "workspace").string();
			chat.command_safety_tier = tier;
			chat.approval_mode = mode;
			app.chats.push_back(std::move(chat));
			auto owned = std::make_unique<uam::AcpSessionState>();
			session = owned.get();
			session->chat_id = Chat().id;
			session->provider_id = "codex-cli";
			session->protocol_kind = "codex-app-server";
			session->processing = true;
			session->session_id = session->codex_thread_id = kPermissionThread;
			uam::AcpToolCallState call;
			call.id = "mcp-call";
			call.title = "search";
			call.kind = "mcpToolCall";
			call.status = "in_progress";
			call.content = nlohmann::json{{"type", "mcpToolCall"}, {"server", "docs"}, {"tool", "search"}, {"arguments", {{"query", "blue door"}}}}.dump(2);
			session->tool_calls.push_back(std::move(call));
			app.acp_sessions.push_back(std::move(owned));
			wire = std::make_unique<PermissionWire>(*session, temp.root);
			session->running = true;
		}
		ChatSession& Chat() { return app.chats.front(); }
		void Ask(const nlohmann::json& params)
		{
			UAM_ASSERT(uam::ProcessAcpLineForTests(app, *session, Chat(), nlohmann::json{{"jsonrpc", "2.0"}, {"id", 91}, {"method", "mcpServer/elicitation/request"}, {"params", params}}.dump()));
		}
		nlohmann::json Reply()
		{
			const nlohmann::json reply = wire->Read();
			UAM_ASSERT_EQ(reply["id"], nlohmann::json(91));
			UAM_ASSERT(reply.contains("result") && !reply.contains("error"));
			return reply["result"];
		}
	};

	nlohmann::json McpToolApproval(const std::string& server = "docs")
	{
		return {{"threadId", kPermissionThread}, {"turnId", "turn"}, {"serverName", server}, {"mode", "form"}, {"message", "Allow the docs MCP server to run tool \"search\"?"},
		    {"requestedSchema", {{"type", "object"}, {"properties", nlohmann::json::object()}}},
		    {"_meta", {{"codex_approval_kind", "mcp_tool_call"}, {"persist", {"session", "always"}}, {"tool_description", "Searches the docs."}, {"tool_params", {{"query", "blue door"}, {"filters", {{"year", 2026}}}}}}}};
	}

	nlohmann::json McpForm(const nlohmann::json& properties, const std::vector<std::string>& required)
	{
		return {{"threadId", kPermissionThread}, {"serverName", "docs"}, {"mode", "form"}, {"message", "Where should this go?"}, {"_meta", nullptr},
		    {"requestedSchema", {{"type", "object"}, {"properties", properties}, {"required", required}}}};
	}
}
#endif

UAM_TEST(CodexMcpToolApprovalIsAnOrdinaryCardWithTypedReplies)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	for (const auto& [option, action, meta] : std::vector<std::tuple<std::string, std::string, nlohmann::json>>{
	         {"accept", "accept", nullptr}, {"acceptForSession", "accept", {{"persist", "session"}}}, {"decline", "decline", nullptr}})
	{
		McpRequestFixture fixture;
		fixture.Ask(McpToolApproval());
		const uam::AcpPendingPermissionState& pending = fixture.session->pending_permission;
		UAM_ASSERT(fixture.session->waiting_for_permission);
		UAM_ASSERT_EQ(pending.title, std::string("MCP tool approval"));
		UAM_ASSERT(pending.content.find("run tool \"search\"?") != std::string::npos && pending.content.find("blue door") != std::string::npos);
		UAM_ASSERT_EQ(pending.tool_call_id, std::string("mcp-call"));
		UAM_ASSERT_EQ(fixture.session->tool_calls.front().title, std::string("search")); // The call keeps its own name.
		UAM_ASSERT_EQ(pending.options.size(), std::size_t{3}); // Cancel would do the same as Deny.
		UAM_ASSERT(pending.content.ends_with("\n\nfilters: {\n      \"year\": 2026\n    }\nquery: blue door"));
		UAM_ASSERT(pending.summary.ends_with("Searches the docs."));
		UAM_ASSERT(pending.arguments.size() == 2 && pending.arguments.front().nested && !pending.arguments.back().nested);
		UAM_ASSERT_EQ(pending.arguments.back().value, std::string("blue door"));
		std::string error;
		UAM_ASSERT(uam::ResolveAcpPermission(fixture.app, fixture.Chat().id, "91", option, false, &error));
		const nlohmann::json result = fixture.Reply();
		UAM_ASSERT_EQ(result["action"], nlohmann::json(action));
		UAM_ASSERT_EQ(result["_meta"], meta);
	}
#endif
}

UAM_TEST(CodexMcpToolApprovalFollowsTheChatsPermissionLevel)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	{
		McpRequestFixture yolo("yolo");
		yolo.Ask(McpToolApproval());
		UAM_ASSERT(!yolo.session->waiting_for_permission);
		UAM_ASSERT_EQ(yolo.Reply()["action"], nlohmann::json("accept"));
	}
	{
		McpRequestFixture plan("yolo", "plan");
		plan.Ask(McpToolApproval());
		UAM_ASSERT(!plan.session->waiting_for_permission);
		UAM_ASSERT_EQ(plan.Reply()["action"], nlohmann::json("decline"));
	}
	{
		McpRequestFixture edits("acceptEdits");
		edits.Ask(McpToolApproval());
		UAM_ASSERT(edits.session->waiting_for_permission);
	}
	{
		// Controlling the computer always waits for the user, and never for the phone.
		McpRequestFixture computer("yolo");
		computer.Ask(McpToolApproval("computer-use"));
		UAM_ASSERT(computer.session->waiting_for_permission && computer.session->pending_permission.desktop_only);
	}
	{
		McpRequestFixture computer("yolo", "plan");
		computer.Ask(McpToolApproval("computer-use"));
		UAM_ASSERT(!computer.session->waiting_for_permission);
		UAM_ASSERT_EQ(computer.Reply()["action"], nlohmann::json("decline"));
	}
#endif
}

UAM_TEST(CodexMcpFormIsAskedAsQuestionsAndAnsweredWithTypedValues)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	const nlohmann::json properties = {
	    {"confirm", {{"type", "boolean"}, {"title", "Confirm"}}},
	    {"count", {{"type", "integer"}, {"title", "Copies"}}},
	    {"region", {{"type", "string"}, {"enum", {"eu", "us"}}, {"enumNames", {"Europe", "United States"}}}},
	    {"tags", {{"type", "array"}, {"items", {{"anyOf", {{{"const", "a"}, {"title", "Alpha"}}, {{"const", "b"}, {"title", "Beta"}}}}}}}},
	    {"note", {{"type", "string"}, {"description", "Shown to the team"}}}};
	McpRequestFixture fixture;
	fixture.Ask(McpForm(properties, {"confirm", "count", "region"}));
	const uam::AcpPendingUserInputState& pending = fixture.session->pending_user_input;
	UAM_ASSERT(fixture.session->waiting_for_user_input);
	UAM_ASSERT_EQ(pending.questions.size(), std::size_t{5});
	UAM_ASSERT(pending.questions.front().question.starts_with("Where should this go?"));
	UAM_ASSERT(std::ranges::all_of(pending.questions, [](const auto& question) { return question.id.starts_with("mcp-field:"); }));
	std::map<std::string, std::vector<std::string>> answers{{"mcp-field:confirm", {"Yes"}}, {"mcp-field:count", {"three"}}, {"mcp-field:region", {"Europe"}},
	    {"mcp-field:tags", {"Alpha", "Beta"}}, {"mcp-field:note", {"Leave this empty"}}};
	std::string error;
	UAM_ASSERT(!uam::ResolveAcpUserInput(fixture.app, fixture.Chat().id, "91", answers, &error));
	UAM_ASSERT_EQ(error, std::string("Enter a whole number for \"Copies\"."));
	UAM_ASSERT(fixture.session->waiting_for_user_input);
	answers["mcp-field:count"] = {"3"};
	UAM_ASSERT(uam::ResolveAcpUserInput(fixture.app, fixture.Chat().id, "91", answers, &error));
	const nlohmann::json result = fixture.Reply();
	UAM_ASSERT_EQ(result["action"], nlohmann::json("accept"));
	UAM_ASSERT_EQ(result["content"], (nlohmann::json{{"confirm", true}, {"count", 3}, {"region", "eu"}, {"tags", {"a", "b"}}}));
	McpRequestFixture refused;
	refused.Ask(McpForm(properties, {"confirm", "count", "region"}));
	UAM_ASSERT(refused.session->pending_user_input.can_decline);
	UAM_ASSERT(uam::ResolveAcpUserInput(refused.app, refused.Chat().id, "91", {{"mcp:action", {"Decline"}}}, &error));
	UAM_ASSERT_EQ(refused.Reply()["action"], nlohmann::json("decline"));
#endif
}

UAM_TEST(CodexMcpWebPageAndUnsupportedRequestsAreAnsweredVisibly)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	const nlohmann::json page = {{"threadId", kPermissionThread}, {"serverName", "docs"}, {"mode", "url"}, {"message", "Sign in to continue."}, {"url", "https://example.com/sign-in"}, {"elicitationId", "one"}};
	for (const auto& [answer, action] : std::vector<std::pair<std::string, std::string>>{{"I have finished", "accept"}, {"Decline", "decline"}})
	{
		McpRequestFixture fixture;
		fixture.Ask(page);
		UAM_ASSERT(fixture.session->pending_user_input.questions.front().question.find("https://example.com/sign-in") != std::string::npos);
		std::string error;
		UAM_ASSERT(uam::ResolveAcpUserInput(fixture.app, fixture.Chat().id, "91", {{"mcp:action", {answer}}}, &error));
		UAM_ASSERT_EQ(fixture.Reply()["action"], nlohmann::json(action));
	}
	for (const nlohmann::json& unsupported : {nlohmann::json{{"threadId", kPermissionThread}, {"serverName", "docs"}, {"mode", "hologram"}, {"message", "Look at this."}},
	         McpForm({{"nested", {{"type", "object"}}}}, {})})
	{
		McpRequestFixture fixture;
		fixture.Ask(unsupported);
		UAM_ASSERT(!fixture.session->waiting_for_user_input);
		UAM_ASSERT_EQ(fixture.session->tool_calls.back().title, std::string("MCP server request declined"));
		UAM_ASSERT_EQ(fixture.Reply()["action"], nlohmann::json("decline"));
	}
	// Outside a turn nothing would end the wait, so the chat must not become busy.
	for (const nlohmann::json& request : {McpToolApproval(), page})
	{
		McpRequestFixture idle;
		idle.session->processing = false;
		idle.Ask(request);
		UAM_ASSERT(!idle.session->processing && !idle.session->waiting_for_user_input && !idle.session->waiting_for_permission);
		UAM_ASSERT_EQ(idle.session->tool_calls.back().title, std::string("MCP server request declined"));
		UAM_ASSERT_EQ(idle.Reply()["action"], nlohmann::json("decline"));
	}
	// A server's own form stays a question even when it calls itself a tool approval and approvals are automatic.
	McpRequestFixture disguised("yolo");
	nlohmann::json form = McpForm({{"token", {{"type", "string"}}}}, {"token"});
	form["_meta"] = {{"codex_approval_kind", "mcp_tool_call"}};
	disguised.Ask(form);
	UAM_ASSERT(disguised.session->waiting_for_user_input && !disguised.session->waiting_for_permission);
	McpRequestFixture stopping;
	stopping.session->cancel_requested = true;
	stopping.session->cancel_request_id = 5;
	stopping.Ask(McpToolApproval());
	UAM_ASSERT(!stopping.session->waiting_for_permission);
	UAM_ASSERT_EQ(stopping.Reply()["action"], nlohmann::json("cancel"));
#endif
}
