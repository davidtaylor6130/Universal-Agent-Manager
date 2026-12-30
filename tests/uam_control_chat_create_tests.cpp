#include "test_harness.h"
#include "app/uam_control_service.h"
#include "app/automation_api_service.h"
#include "app/goal_service.h"
#include "app/secret_request_service.h"
#include "cef/state_serializer.h"
#include "common/chat/chat_repository.h"
#include "common/paths/workspace_root.h"
#include "common/config/execution_host_config.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/security/command_rules.h"
#include "common/utils/time_utils.h"
#include "common/utils/io_utils.h"
#include "app/chat_domain_service.h"

using namespace uam_test;

namespace
{
	/// Caller chat with a live structured session and one issued UAM control capability.
	struct ChatCreateFixture
	{
		TempDir temp{"uam-control-chat-create"};
		uam::AppState app;
		fs::path workspace;
		ChatCreateFixture()
		{
			workspace = temp.root / "workspace";
			fs::create_directories(workspace);
			app.data_root = temp.root / "data";
			fs::create_directories(app.data_root);
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			// A plain-folder workspace can be isolated only through a managed Git snapshot.
			app.settings.git_enabled = true;
			app.settings.git_auto_worktree = true;
			app.settings.git_snapshot_plain_folders = true;
			app.settings.git_snapshot_svn = true;
			app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile(), ProviderProfileStore::DefaultClaudeProfile()};
			ChatSession chat;
			chat.id = "caller";
			chat.title = "Planning chat";
			chat.created_at = "2026-11-01 10:00:00";
			chat.provider_id = "codex-cli";
			chat.model_id = "parent-model";
			chat.approval_mode = "acceptEdits";
			chat.command_safety_tier = "yolo";
			chat.execution_host_id = "local";
			chat.workspace_directory = workspace.string();
			chat.uam_control_enabled = true;
			chat.uam_agent_id = "build";
			app.chats.push_back(chat);
			Issue("caller-capability", chat.id);
			Ready("codex-cli");
		}
		void Issue(const std::string& id, const std::string& chat_id, const std::string& run_id = {})
		{
			uam::UamControlCapability capability;
			capability.id = id;
			capability.directory = temp.root / id;
			fs::create_directories(capability.directory / "responses");
			fs::create_directories(capability.directory / "requests");
			capability.chat_id = chat_id;
			capability.session_chat_id = chat_id;
			capability.provider_id = "codex-cli";
			capability.agent_id = "build";
			capability.agent_run_id = run_id;
			capability.expires_at_epoch_ms = uam::time::SystemEpochMillisecondsNow() + 3600000;
			app.uam_control_capabilities.push_back(capability);
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = chat_id;
			session->provider_id = "codex-cli";
			session->running = true;
			session->uam_control_capability_id = id;
			app.acp_sessions.push_back(std::move(session));
		}
		void Ready(const std::string& provider)
		{
			uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider, "local")];
			version.checked = true;
			version.supported = true;
			version.installed_version = "1.2.3";
			version.execution_host = app.settings.execution_hosts.front();
		}
		/// First prompts accepted by the fake send; a false send_ok refuses them.
		std::vector<std::pair<std::string, std::string>> sent;
		bool send_ok = true;
		nlohmann::json Flush(const std::string& request_id, const std::string& capability = "caller-capability")
		{
			uam::UamControlService::FlushChatCreateLaunchesForTests(app, [&](uam::AppState&, const std::string& chat_id, const std::string& task, std::string* error)
			{
				if (!send_ok) { *error = "Provider refused the prompt."; return false; }
				sent.emplace_back(chat_id, task);
				return true;
			});
			std::string text;
			UAM_ASSERT(uam::io::TryReadTextFile(temp.root / capability / "responses" / (request_id + ".json"), text));
			return nlohmann::json::parse(text);
		}
		nlohmann::json Call(const std::string& request_id, nlohmann::json arguments, const std::string& capability = "caller-capability")
		{
			const nlohmann::json response = uam::UamControlService::HandleRequestForTests(app, capability,
			    {{"requestId", request_id}, {"method", "chat_create"}, {"arguments", std::move(arguments)}}, uam::time::SystemEpochMillisecondsNow());
			// Successful creations reply only after the first prompt was sent.
			return response.value("pendingChatCreate", false) ? Flush(request_id, capability) : response;
		}
		const ChatSession* Find(const std::string& id) const
		{
			const auto found = std::ranges::find(app.chats, id, &ChatSession::id);
			return found == app.chats.end() ? nullptr : &*found;
		}
		std::size_t CreatedCount() const
		{
			return static_cast<std::size_t>(std::ranges::count(app.chats, std::string("caller"), &ChatSession::created_by_chat_id));
		}
		/// Turns the caller into a started automation-API chat under a fresh token; returns the token's secret.
		std::string MakeAutomationCaller(int max_iterations = 4, const std::string& git_permission = "pr")
		{
			ChatFolder folder;
			folder.id = "folder-a";
			folder.title = "Workspace";
			folder.directory = workspace.string();
			app.folders.push_back(folder);
			std::string error;
			const auto token = uam::AutomationApiService::CreateToken(app, {{"name", "n8n"}, {"trusted", true}, {"workspaces", {"folder-a"}}, {"maxGitPermission", "pr"}}, &error);
			UAM_ASSERT(token.has_value());
			token_id = token->at("token").at("id").get<std::string>();
			ChatSession& caller = app.chats.front();
			caller.automation_token_id = token_id;
			caller.automation_token_name = "n8n";
			caller.automation_max_iterations = max_iterations;
			caller.automation_git_permission = git_permission;
			return token->at("secret").get<std::string>();
		}
		std::string token_id;
		uam::AutomationApiResponse Status(const std::string& secret, const std::string& chat_id)
		{
			const auto hash = uam::AutomationApiService::TokenHashFromAuthorization("Bearer " + secret);
			return uam::AutomationApiService::Handle(app, {.method = "GET", .path = "/automation/chats/" + chat_id, .token_hash = hash.value_or("")});
		}
		/// A chat waiting for approval under the caller's token, which counts as open.
		void AddWaitingTokenChat(const std::string& id)
		{
			ChatSession waiting;
			waiting.id = id;
			waiting.automation_token_id = token_id;
			waiting.automation_pending_prompt = "Queued work.";
			app.chats.push_back(waiting);
		}
	};
}

UAM_TEST(UamControlChatCreateNeverCopiesPersistentOrUltracode)
{
	for (const std::string effort : {"persistent", "ultra"})
	{
		ChatCreateFixture fixture;
		fixture.app.chats.front().provider_option_choices["ultracode"] = "on";
		fixture.app.chats.front().reasoning_effort = effort;
		const nlohmann::json created = fixture.Call("create-1", {{"task", "Implement the parser."}});
		const ChatSession* chat = fixture.Find(created["result"].value("chatId", ""));
		UAM_ASSERT(chat != nullptr);
		UAM_ASSERT_EQ(chat->reasoning_effort, effort == "ultra" ? effort : std::string());
		UAM_ASSERT(chat->provider_option_choices.empty());
	}
	// Nor does it take Persistent from Settings, which counts when the new chat uses another model or provider.
	ChatCreateFixture fixture;
	fixture.app.settings.provider_chat_defaults["codex-cli"].reasoning_effort = "persistent";
	const nlohmann::json created = fixture.Call("create-1", {{"task", "Implement the parser."}, {"modelId", "other-model"}});
	const ChatSession* chat = fixture.Find(created["result"].value("chatId", ""));
	UAM_ASSERT(chat != nullptr && chat->model_id == "other-model");
	UAM_ASSERT_EQ(chat->reasoning_effort, std::string());
}

UAM_TEST(UamControlChatCreateInheritsCallerDefaultsAndRecordsProvenance)
{
	ChatCreateFixture fixture;
	const nlohmann::json created = fixture.Call("create-1", {{"task", "Implement the parser."}, {"title", "Parser work"}});
	UAM_ASSERT(created.value("ok", false));
	const std::string chat_id = created["result"].value("chatId", "");
	const ChatSession* chat = fixture.Find(chat_id);
	UAM_ASSERT(chat != nullptr);
	UAM_ASSERT_EQ(chat->title, std::string("Parser work"));
	UAM_ASSERT_EQ(chat->provider_id, std::string("codex-cli"));
	UAM_ASSERT_EQ(chat->model_id, std::string("parent-model"));
	UAM_ASSERT_EQ(chat->approval_mode, std::string("acceptEdits"));
	UAM_ASSERT_EQ(chat->command_safety_tier, std::string("yolo"));
	UAM_ASSERT_EQ(chat->execution_host_id, std::string("local"));
	UAM_ASSERT_EQ(chat->workspace_directory, fixture.workspace.string());
	UAM_ASSERT_EQ(chat->workspace_isolation_kind, std::string(uam::paths::kPendingGitWorktreeIsolationKind));
	// An ordinary top-level chat: no subagent, branch or side-chat lineage.
	UAM_ASSERT(chat->agent_run_id.empty());
	UAM_ASSERT(chat->subagent_parent_chat_id.empty());
	UAM_ASSERT(chat->parent_chat_id.empty());
	UAM_ASSERT(chat->temporary_parent_chat_id.empty());
	UAM_ASSERT_EQ(chat->created_by_chat_id, std::string("caller"));
	// The reply follows the first prompt's send.
	UAM_ASSERT_EQ(fixture.sent.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.sent.front().first, chat_id);
	UAM_ASSERT_EQ(fixture.sent.front().second, std::string("Implement the parser."));
	UAM_ASSERT_EQ(created["result"].value("status", ""), std::string("started"));
	// Durable provenance and the React projection.
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, chat_id, false);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->created_by_chat_id, std::string("caller"));
	const nlohmann::json state = uam::StateSerializer::Serialize(fixture.app, true);
	const auto projected = std::ranges::find_if(state["chats"], [&](const nlohmann::json& value) { return value.value("id", "") == chat_id; });
	UAM_ASSERT(projected != state["chats"].end());
	UAM_ASSERT_EQ(projected->value("createdByChatId", ""), std::string("caller"));
	// Audited on the caller without the prompt body.
	const ChatSession* caller = fixture.Find("caller");
	UAM_ASSERT_EQ(caller->uam_control_audit.back().method, std::string("chat_create"));
	UAM_ASSERT(caller->uam_control_audit.back().reason.find("parser") == std::string::npos);
	// A cross-provider choice without a model uses that provider's default.
	fixture.Ready("claude-cli");
	const nlohmann::json other = fixture.Call("create-2", {{"task", "Review it."}, {"providerId", "claude-cli"}});
	UAM_ASSERT(other.value("ok", false));
	const ChatSession* claude = fixture.Find(other["result"].value("chatId", ""));
	UAM_ASSERT(claude != nullptr);
	UAM_ASSERT_EQ(claude->provider_id, std::string("claude-cli"));
	UAM_ASSERT(claude->model_id.empty());
	UAM_ASSERT_EQ(claude->approval_mode, std::string("acceptEdits"));
}

UAM_TEST(UamControlChatCreateKeepsTheProviderOptionsOfTheSameModel)
{
	// OpenCode's effort is saved as a provider option, not in the chat's own effort field.
	ChatCreateFixture fixture;
	fixture.app.chats.front().provider_option_choices["effort"] = "high";
	const auto created = [&](const char* request_id, const nlohmann::json& arguments)
	{
		const nlohmann::json reply = fixture.Call(request_id, arguments);
		UAM_ASSERT(reply.value("ok", false));
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, reply["result"].value("chatId", ""), false);
		UAM_ASSERT(saved.has_value());
		return saved->provider_option_choices;
	};
	UAM_ASSERT_EQ(created("same", {{"task", "Implement the parser."}}).at("effort"), std::string("high"));
	// Another model or provider starts at its own default.
	fixture.app.uam_control_capabilities.front().chat_create_turn_count = 0;
	UAM_ASSERT(created("model", {{"task", "Implement the parser."}, {"modelId", "other-model"}}).empty());
	fixture.app.uam_control_capabilities.front().chat_create_turn_count = 0;
	fixture.Ready("claude-cli");
	UAM_ASSERT(created("provider", {{"task", "Review it."}, {"providerId", "claude-cli"}}).empty());
}

UAM_TEST(UamControlChatCreateKeepsTheMemoryLevelOfTheCallingChat)
{
	for (const std::string& level : {"off", "readOnly", "default"})
	{
		ChatCreateFixture fixture;
		fixture.app.settings.memory_level_default = "strict";
		fixture.app.chats.front().memory_level = level;
		fixture.app.chats.front().memory_enabled = level != "off";
		const nlohmann::json created = fixture.Call("create", {{"task", "Implement the parser."}});
		UAM_ASSERT(created.value("ok", false));
		const ChatSession* chat = fixture.Find(created["result"].value("chatId", ""));
		UAM_ASSERT(chat != nullptr);
		UAM_ASSERT_EQ(chat->memory_level, level);
		UAM_ASSERT_EQ(chat->memory_enabled, level != "off");
	}
}

UAM_TEST(UamControlChatCreateOnAnotherProviderKeepsTheLevelThatAppliedToTheCaller)
{
	ChatCreateFixture fixture;
	fixture.Ready("claude-cli");
	fixture.app.settings.memory_level_default = "strict";
	fixture.app.settings.provider_chat_defaults["codex-cli"].memory_level = "off";
	fixture.app.chats.front().memory_level = "default";
	const nlohmann::json created = fixture.Call("create", {{"task", "Review it."}, {"providerId", "claude-cli"}});
	UAM_ASSERT(created.value("ok", false));
	const ChatSession* chat = fixture.Find(created["result"].value("chatId", ""));
	UAM_ASSERT(chat != nullptr);
	UAM_ASSERT_EQ(chat->memory_level, std::string("off"));
	UAM_ASSERT(!chat->memory_enabled);
}

UAM_TEST(UamControlChatCreateRefusesPlanReadOnlyAndEscalation)
{
	{
		ChatCreateFixture fixture;
		fixture.app.chats.front().approval_mode = "plan";
		const nlohmann::json refused = fixture.Call("plan", {{"task", "Do work."}});
		UAM_ASSERT(!refused.value("ok", true));
		UAM_ASSERT(refused.value("error", "").find("Plan") != std::string::npos);
		UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(fixture.app, "caller").has_value());
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	}
	{
		ChatCreateFixture fixture;
		fixture.app.acp_sessions.front()->active_uam_agent_workspace_access = "read";
		const nlohmann::json refused = fixture.Call("read-only", {{"task", "Do work."}});
		UAM_ASSERT(!refused.value("ok", true));
		UAM_ASSERT(refused.value("error", "").find("read-only") != std::string::npos);
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	}
	{
		ChatCreateFixture fixture;
		fixture.app.uam_control_capabilities.front().agent_id = "plan";
		UAM_ASSERT(!fixture.Call("plan-agent", {{"task", "Do work."}}).value("ok", true));
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	}
	{
		// No argument can request a broader approval mode, host or workspace.
		ChatCreateFixture fixture;
		for (const char* key : {"approvalMode", "commandSafetyTier", "executionHostId", "workspaceDirectory"})
		{
			const nlohmann::json refused = fixture.Call(std::string("escalate-") + key, {{"task", "Do work."}, {key, "yolo"}});
			UAM_ASSERT(!refused.value("ok", true));
		}
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	}
	{
		// A non-YOLO caller waits for the user's explicit approval and inherits its own restricted modes.
		ChatCreateFixture fixture;
		fixture.app.chats.front().command_safety_tier = "off";
		fixture.app.chats.front().approval_mode = "default";
		const nlohmann::json pending = fixture.Call("approval", {{"task", "Do work."}, {"title", "Approved work"}});
		UAM_ASSERT(pending.value("pendingApproval", false));
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
		const auto question = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
		UAM_ASSERT(question.has_value());
		UAM_ASSERT_EQ(question->questions.front().id, std::string("chatCreate"));
		std::string error;
		UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", question->request_id_json, {{"chatCreate", {"Allow"}}}, &error));
		UAM_ASSERT(fixture.Flush("approval").value("ok", false));
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
		const ChatSession& created = fixture.app.chats.back();
		UAM_ASSERT_EQ(created.title, std::string("Approved work"));
		UAM_ASSERT_EQ(created.approval_mode, std::string("default"));
		UAM_ASSERT_EQ(created.command_safety_tier, std::string("off"));
		const nlohmann::json denied = fixture.Call("approval-denied", {{"task", "Other work."}});
		UAM_ASSERT(denied.value("pendingApproval", false));
		const auto second = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
		UAM_ASSERT(second.has_value());
		UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", second->request_id_json, {{"chatCreate", {"Deny"}}}, &error));
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
	}
}

UAM_TEST(UamControlChatCreateBoundsPerTurnTotalAndDepth)
{
	ChatCreateFixture fixture;
	UAM_ASSERT(fixture.Call("turn-1-a", {{"task", "Task A"}}).value("ok", false));
	UAM_ASSERT(fixture.Call("turn-1-b", {{"task", "Task B"}}).value("ok", false));
	const nlohmann::json per_turn = fixture.Call("turn-1-c", {{"task", "Task C"}});
	UAM_ASSERT(!per_turn.value("ok", true));
	UAM_ASSERT(per_turn.value("error", "").find("turn") != std::string::npos);
	int turn = 1;
	int request = 0;
	while (fixture.CreatedCount() < 8)
	{
		fixture.app.acp_sessions.front()->turn_serial = ++turn;
		UAM_ASSERT(fixture.Call("next-" + std::to_string(++request), {{"task", "Task " + std::to_string(request)}}).value("ok", false));
	}
	fixture.app.acp_sessions.front()->turn_serial = ++turn;
	const nlohmann::json total = fixture.Call("over-total", {{"task", "One too many"}});
	UAM_ASSERT(!total.value("ok", true));
	UAM_ASSERT(total.value("error", "").find("at most 8") != std::string::npos);
	// A branch of the caller shares its allowance.
	ChatSession branch_of_caller = fixture.app.chats.front();
	branch_of_caller.id = "caller-branch";
	branch_of_caller.parent_chat_id = branch_of_caller.branch_root_chat_id = "caller";
	fixture.app.chats.push_back(branch_of_caller);
	fixture.Issue("branch-capability", "caller-branch");
	const nlohmann::json branch_total = fixture.Call("branch-over-total", {{"task", "From the branch"}}, "branch-capability");
	UAM_ASSERT(!branch_total.value("ok", true));
	UAM_ASSERT(branch_total.value("error", "").find("at most 8") != std::string::npos);
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{8});

	// A chat created by the tool cannot itself create chats.
	const std::string created_id = std::ranges::find(fixture.app.chats, std::string("caller"), &ChatSession::created_by_chat_id)->id;
	fixture.Issue("created-capability", created_id);
	const nlohmann::json chained = fixture.Call("chain", {{"task", "Grandchild"}}, "created-capability");
	UAM_ASSERT(!chained.value("ok", true));
	UAM_ASSERT(chained.value("error", "").find("started by another chat") != std::string::npos);

	// Managed subagents cannot create top-level chats either.
	fixture.Issue("child-capability", "caller", "child-run");
	const nlohmann::json child = fixture.Call("child", {{"task", "From a child"}}, "child-capability");
	UAM_ASSERT(!child.value("ok", true));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{8});
}

UAM_TEST(UamControlChatCreateRetryIsIdempotent)
{
	ChatCreateFixture fixture;
	const nlohmann::json first = fixture.Call("first", {{"task", "Same task"}, {"title", "Same"}});
	UAM_ASSERT(first.value("ok", false));
	const nlohmann::json retry = fixture.Call("retry", {{"task", "Same task"}, {"title", "Same"}});
	UAM_ASSERT(retry.value("ok", false));
	UAM_ASSERT_EQ(retry["result"].value("chatId", ""), first["result"].value("chatId", ""));
	UAM_ASSERT(retry["result"].value("reused", false));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.sent.size(), std::size_t{1});
	// A retry does not consume the per-turn allowance.
	UAM_ASSERT(fixture.Call("second", {{"task", "Different task"}}).value("ok", false));
	// Replaying the same transport request ID is still rejected.
	UAM_ASSERT(!fixture.Call("second", {{"task", "Different task"}}).value("ok", true));
}

UAM_TEST(UamControlChatCreateSeparatesFailedVersionCheckFromMissingCli)
{
	ChatCreateFixture fixture;
	auto& version = fixture.app.runtime_cli_versions_by_provider_id["claude-cli"];
	version.checked = true; version.execution_host = uam::execution_hosts::LocalHost();
	const nlohmann::json missing = fixture.Call("confirmed-missing", {{"task", "Do work."}, {"providerId", "claude-cli"}});
	UAM_ASSERT(!missing.value("ok", true));
	UAM_ASSERT(missing.value("error", "").find("unavailable") != std::string::npos);
	version.check_error = "Could not check Claude CLI version.";
	UAM_ASSERT(fixture.Call("failed-check", {{"task", "Do work."}, {"providerId", "claude-cli"}}).value("ok", false));
}

UAM_TEST(UamControlChatCreateRefusesUnavailableProviders)
{
	ChatCreateFixture fixture;
	// Claude is configured but its CLI has not been checked on this host.
	const nlohmann::json unchecked = fixture.Call("unchecked", {{"task", "Do work."}, {"providerId", "claude-cli"}});
	UAM_ASSERT(!unchecked.value("ok", true));
	UAM_ASSERT(unchecked.value("error", "").find("unavailable") != std::string::npos);
	UAM_ASSERT(!fixture.Call("unknown", {{"task", "Do work."}, {"providerId", "not-a-provider"}}).value("ok", true));
	fixture.app.runtime_cli_versions_by_provider_id.clear();
	UAM_ASSERT(!fixture.Call("caller-provider", {{"task", "Do work."}}).value("ok", true));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	UAM_ASSERT(fixture.sent.empty());
}

UAM_TEST(UamControlChatCreateRequiresAnIsolatedWorktree)
{
	ChatCreateFixture fixture;
	fixture.app.settings.git_auto_worktree = false;
	const nlohmann::json no_auto = fixture.Call("no-auto", {{"task", "Do work."}});
	UAM_ASSERT(!no_auto.value("ok", true));
	UAM_ASSERT(no_auto.value("error", "").find("worktree") != std::string::npos);
	fixture.app.settings.git_auto_worktree = true;
	fixture.app.settings.git_enabled = false;
	UAM_ASSERT(!fixture.Call("no-git", {{"task", "Do work."}}).value("ok", true));
	fixture.app.settings.git_enabled = true;
	// A plain folder that may not be snapshotted would make the chat share the caller's files.
	fixture.app.settings.git_snapshot_plain_folders = false;
	const nlohmann::json plain = fixture.Call("plain", {{"task", "Do work."}});
	UAM_ASSERT(!plain.value("ok", true));
	UAM_ASSERT(plain.value("error", "").find("share") != std::string::npos);
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	fixture.app.settings.git_snapshot_plain_folders = true;
	// A folder of repositories gets no copy, so a chat started there would share the caller's files (#1438).
	fs::create_directories(fixture.workspace / "site" / ".git" / "objects");
	const nlohmann::json repositories = fixture.Call("repositories", {{"task", "Do work."}});
	UAM_ASSERT(!repositories.value("ok", true));
	UAM_ASSERT(repositories.value("error", "").find("contains Git repositories") != std::string::npos);
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	UAM_ASSERT(fixture.sent.empty());
	fs::remove_all(fixture.workspace / "site");
	UAM_ASSERT(fixture.Call("allowed", {{"task", "Do work."}}).value("ok", false));
}

UAM_TEST(UamControlChatCreateFailedFirstSendRemovesTheChat)
{
	ChatCreateFixture fixture;
	fixture.send_ok = false;
	const nlohmann::json failed = fixture.Call("fails", {{"task", "Do work."}});
	UAM_ASSERT(!failed.value("ok", true));
	UAM_ASSERT(failed.value("error", "").find("could not be sent") != std::string::npos);
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	UAM_ASSERT_EQ(fixture.app.uam_control_capabilities.front().chat_create_turn_count, std::size_t{0});
	UAM_ASSERT_EQ(fixture.Find("caller")->uam_control_audit.back().result, std::string("rejected"));
	// A retry with identical arguments starts a fresh chat rather than reusing the failed one.
	fixture.send_ok = true;
	const nlohmann::json retry = fixture.Call("retry", {{"task", "Do work."}});
	UAM_ASSERT(retry.value("ok", false));
	UAM_ASSERT(!retry["result"].value("reused", true));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
}

UAM_TEST(UamControlChatCreateBranchKeepsProvenanceAndDepth)
{
	ChatCreateFixture fixture;
	const nlohmann::json created = fixture.Call("create", {{"task", "Do work."}});
	const std::string chat_id = created["result"].value("chatId", "");
	ChatSession* chat = &fixture.app.chats.Edit(*std::ranges::find(fixture.app.chats, chat_id, &ChatSession::id));
	chat->messages.push_back(Message{MessageRole::User, "Do work."});
	chat->messages.back().created_at = "2026-11-01 10:01:00";
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, *chat));
	std::string branch_id;
	UAM_ASSERT(ChatDomainService().CreateBranchFromMessage(fixture.app, chat_id, 0, std::optional<std::string>("Do other work."), std::nullopt, nullptr,
	    std::nullopt, nullptr, nullptr, false, &branch_id));
	const ChatSession* branch = fixture.Find(branch_id);
	UAM_ASSERT(branch != nullptr);
	UAM_ASSERT_EQ(branch->created_by_chat_id, std::string("caller"));
	UAM_ASSERT(branch->created_by_request_key.empty());
	// Enable control on the branch so the refusal comes from the depth rule, not disabled control.
	fixture.app.chats.Edit(*std::ranges::find(fixture.app.chats, branch_id, &ChatSession::id)).uam_control_enabled = true;
	fixture.Issue("branch-capability", branch_id);
	const nlohmann::json chained = fixture.Call("chain", {{"task", "Grandchild"}}, "branch-capability");
	UAM_ASSERT(!chained.value("ok", true));
	UAM_ASSERT(chained.value("error", "").find("started by another chat") != std::string::npos);
}

UAM_TEST(UamControlChatCreateApprovalWaitsUntilAnsweredAndCreatesNothingMeanwhile)
{
	ChatCreateFixture fixture;
	fixture.app.chats.front().command_safety_tier = "off";
	UAM_ASSERT(fixture.Call("waits", {{"task", "Do work."}}).value("pendingApproval", false));
	(void)uam::UamControlService::ProcessPendingRequests(fixture.app);
	const auto pending = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(pending.has_value());
	UAM_ASSERT(!fs::exists(fixture.temp.root / "caller-capability" / "responses" / "waits.json"));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	std::string error;
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", pending->request_id_json, {{"chatCreate", {"Deny"}}}, &error));
	std::string text;
	UAM_ASSERT(uam::io::TryReadTextFile(fixture.temp.root / "caller-capability" / "responses" / "waits.json", text));
	UAM_ASSERT(nlohmann::json::parse(text).value("error", "").find("denied") != std::string::npos);
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
}

UAM_TEST(UamControlChatCreateProvenanceSurvivesDeletedCreatorReload)
{
	ChatCreateFixture fixture;
	const std::string chat_id = fixture.Call("create", {{"task", "Do work."}})["result"].value("chatId", "");
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.app.chats.front()));
	(void)ChatRepository::DeleteChatStorageFiles(fixture.app.data_root, "caller", "test");
	fixture.app.chats.erase_if([](const ChatSession& chat) { return chat.id == "caller"; });
	std::optional<ChatSession> reloaded = ChatRepository::LoadLocalChat(fixture.app.data_root, chat_id, false);
	UAM_ASSERT(reloaded.has_value());
	UAM_ASSERT_EQ(reloaded->created_by_chat_id, std::string("caller"));
	UAM_ASSERT(!ChatRepository::LoadLocalChat(fixture.app.data_root, "caller", false).has_value());
	fixture.app.chats = {*reloaded};
	const nlohmann::json state = uam::StateSerializer::Serialize(fixture.app, true);
	UAM_ASSERT_EQ(state["chats"][0].value("createdByChatId", ""), std::string("caller"));
}

UAM_TEST(UamControlChatCreateFromAutomationChatInheritsTokenCapAndGitPolicy)
{
	ChatCreateFixture fixture;
	const std::string secret = fixture.MakeAutomationCaller(4, "commit");
	// Automation chats run in Default mode, so the start waits for the user.
	fixture.app.chats.front().approval_mode = "default";
	fixture.app.chats.front().command_safety_tier = "off";
	UAM_ASSERT(fixture.Call("automation-start", {{"task", "Fix the lexer."}}).value("pendingApproval", false));
	const auto question = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(question.has_value());
	std::string error;
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", question->request_id_json, {{"chatCreate", {"Allow"}}}, &error));
	const nlohmann::json created = fixture.Flush("automation-start");
	UAM_ASSERT(created.value("ok", false));
	const std::string chat_id = created["result"].value("chatId", "");
	const ChatSession* chat = fixture.Find(chat_id);
	UAM_ASSERT(chat != nullptr);
	UAM_ASSERT_EQ(chat->automation_token_id, fixture.token_id);
	UAM_ASSERT_EQ(chat->automation_token_name, std::string("n8n"));
	UAM_ASSERT_EQ(chat->automation_max_iterations, 4);
	UAM_ASSERT_EQ(chat->automation_git_permission, std::string("commit"));
	UAM_ASSERT_EQ(chat->approval_mode, std::string("default"));
	UAM_ASSERT_EQ(chat->command_safety_tier, std::string("off"));
	// The approval hold is not copied: the first prompt was sent, with the Git policy the token allows.
	UAM_ASSERT(!chat->AwaitsAutomationApproval());
	UAM_ASSERT(chat->AutomationLaunchRefusal() == nullptr);
	UAM_ASSERT_EQ(fixture.sent.size(), std::size_t{1});
	UAM_ASSERT(fixture.sent.front().second.starts_with("Fix the lexer."));
	UAM_ASSERT(fixture.sent.front().second.find(uam::GoalService::AutomationGitPolicy("commit")) != std::string::npos);
	// The link survives a reload, so it cannot be shed by restarting UAM.
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, chat_id, false);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->automation_token_id, fixture.token_id);
	UAM_ASSERT_EQ(saved->automation_max_iterations, 4);
	UAM_ASSERT_EQ(saved->automation_git_permission, std::string("commit"));
	// Like its creator, the new chat cannot ask for secrets and its goals carry the cap and policy.
	uam::UamControlCapability capability;
	capability.id = "inherited-probe";
	capability.chat_id = capability.session_chat_id = chat_id;
	UAM_ASSERT(uam::SecretRequestService::Refusal(fixture.app, capability).find("Automation chats") != std::string::npos);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(fixture.app, chat_id, "Finish the lexer.", 0, &goal_id, "uam", "", "model"));
	const Goal* goal = uam::GoalService::FindGoalById(fixture.app, chat_id, goal_id);
	UAM_ASSERT(goal != nullptr);
	UAM_ASSERT_EQ(goal->max_iterations, 4);
	UAM_ASSERT(goal->objective.find(uam::GoalService::AutomationGitPolicy("commit")) != std::string::npos);
	// The token's status scope stays the chats it created itself.
	UAM_ASSERT_EQ(fixture.Status(secret, chat_id).status, 404);
}

UAM_TEST(UamControlChatCreateFromAutomationChatCountsAgainstTheTokenLimit)
{
	ChatCreateFixture fixture;
	(void)fixture.MakeAutomationCaller();
	for (int index = 0; index < 16; ++index) fixture.AddWaitingTokenChat("waiting-" + std::to_string(index));
	const nlohmann::json full = fixture.Call("full", {{"task", "Do work."}});
	UAM_ASSERT(!full.value("ok", true));
	UAM_ASSERT(full.value("error", "").find("16 open chats") != std::string::npos);
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	UAM_ASSERT(fixture.sent.empty());

	fixture.app.chats.erase_if([](const ChatSession& chat) { return chat.id == "waiting-0"; });
	const nlohmann::json started = fixture.Call("room", {{"task", "Do work."}});
	UAM_ASSERT(started.value("ok", false));
	const std::string started_id = started["result"].value("chatId", "");
	// A started chat holds its place while it exists, even idle, because later wakes do not check the token.
	const nlohmann::json again = fixture.Call("again", {{"task", "More work."}});
	UAM_ASSERT(!again.value("ok", true));
	UAM_ASSERT(again.value("error", "").find("16 open chats") != std::string::npos);
	// A retry of the call that succeeded still returns its chat rather than a refusal.
	const nlohmann::json retry = fixture.Call("room-retry", {{"task", "Do work."}});
	UAM_ASSERT(retry.value("ok", false));
	UAM_ASSERT(retry["result"].value("reused", false));
	UAM_ASSERT_EQ(retry["result"].value("chatId", ""), started_id);
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
	// Deleting it frees the place.
	fixture.app.chats.erase_if([&](const ChatSession& chat) { return chat.id == started_id; });
	UAM_ASSERT(fixture.Call("after-delete", {{"task", "More work."}}).value("ok", false));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
}

UAM_TEST(UamControlChatCreateApprovalFromAutomationChatChecksTheTokenFirst)
{
	ChatCreateFixture fixture;
	(void)fixture.MakeAutomationCaller();
	// Automation chats run in Default mode, so every start goes through the approval request.
	fixture.app.chats.front().approval_mode = "default";
	fixture.app.chats.front().command_safety_tier = "off";
	for (int index = 0; index < 15; ++index) fixture.AddWaitingTokenChat("waiting-" + std::to_string(index));
	const auto allow = [&](const std::string& request_id)
	{
		const auto question = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
		UAM_ASSERT(question.has_value());
		std::string error;
		UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", question->request_id_json, {{"chatCreate", {"Allow"}}}, &error));
		return fixture.Flush(request_id);
	};
	UAM_ASSERT(fixture.Call("first", {{"task", "Do work."}}).value("pendingApproval", false));
	const nlohmann::json first = allow("first");
	UAM_ASSERT(first.value("ok", false));
	// The token is now full: a new start is refused without asking the user.
	const nlohmann::json full = fixture.Call("second", {{"task", "Other work."}});
	UAM_ASSERT(!full.value("pendingApproval", false));
	UAM_ASSERT(full.value("error", "").find("16 open chats") != std::string::npos);
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(fixture.app, "caller").has_value());
	// A retry of the start that succeeded still reaches the chat already started.
	UAM_ASSERT(fixture.Call("first-retry", {{"task", "Do work."}}).value("pendingApproval", false));
	const nlohmann::json retry = allow("first-retry");
	UAM_ASSERT(retry.value("ok", false));
	UAM_ASSERT(retry["result"].value("reused", false));
	UAM_ASSERT_EQ(retry["result"].value("chatId", ""), first["result"].value("chatId", ""));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
}

UAM_TEST(AutomationTokenOpenChatsCountRunningTurnsButNotFailedLaunches)
{
	ChatCreateFixture fixture;
	(void)fixture.MakeAutomationCaller();
	for (int index = 0; index < 15; ++index) fixture.AddWaitingTokenChat("waiting-" + std::to_string(index));
	// A chat under the token with no goal (such as a branch) counts while a turn is waiting to be sent or running.
	ChatSession branch;
	branch.id = "token-branch";
	branch.parent_chat_id = "caller";
	branch.automation_token_id = fixture.token_id;
	fixture.app.chats.push_back(branch);
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "token-branch";
	session->provider_id = "codex-cli";
	session->queued_user_prompts.emplace_back();
	fixture.app.acp_sessions.push_back(std::move(session));
	const nlohmann::json busy = fixture.Call("busy", {{"task", "Do work."}});
	UAM_ASSERT(!busy.value("ok", true));
	UAM_ASSERT(busy.value("error", "").find("16 open chats") != std::string::npos);
	// A launch that failed after acceptance keeps its queued prompt but waits for the user, not the token.
	fixture.app.chats.Edit(*std::ranges::find(fixture.app.chats, std::string("token-branch"), &ChatSession::id)).acp_queue_held = true;
	UAM_ASSERT(fixture.Call("held", {{"task", "Do work."}}).value("ok", false));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
}

UAM_TEST(UamControlChatCreateFromAutomationChatRefusesARevokedTokenAndSelfApprovingProvider)
{
	{
		ChatCreateFixture fixture;
		(void)fixture.MakeAutomationCaller();
		fixture.app.provider_profiles.push_back(ProviderProfileStore::DefaultAntigravityProfile());
		fixture.Ready("antigravity-cli");
		const nlohmann::json refused = fixture.Call("antigravity", {{"task", "Do work."}, {"providerId", "antigravity-cli"}});
		UAM_ASSERT(!refused.value("ok", true));
		UAM_ASSERT(refused.value("error", "").find("answers its own permission prompts") != std::string::npos);
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	}
	{
		ChatCreateFixture fixture;
		(void)fixture.MakeAutomationCaller();
		std::string error;
		UAM_ASSERT(uam::AutomationApiService::RevokeToken(fixture.app, fixture.token_id, &error));
		const nlohmann::json refused = fixture.Call("revoked", {{"task", "Do work."}});
		UAM_ASSERT(!refused.value("ok", true));
		UAM_ASSERT(refused.value("error", "").find("revoked") != std::string::npos);
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	}
	{
		ChatCreateFixture fixture;
		(void)fixture.MakeAutomationCaller();
		const fs::path store = fixture.app.data_root / "automation_tokens.json";
		std::string text;
		UAM_ASSERT(uam::io::TryReadTextFile(store, text));
		nlohmann::json tokens = nlohmann::json::parse(text);
		tokens["tokens"][0]["expiresAt"] = 1;
		UAM_ASSERT(uam::io::WriteTextFile(store, tokens.dump()));
		const nlohmann::json refused = fixture.Call("expired", {{"task", "Do work."}});
		UAM_ASSERT(!refused.value("ok", true));
		UAM_ASSERT(refused.value("error", "").find("expired") != std::string::npos);
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	}
	{
		// An unreadable token store refuses rather than skipping the limit.
		ChatCreateFixture fixture;
		(void)fixture.MakeAutomationCaller();
		UAM_ASSERT(uam::io::WriteTextFile(fixture.app.data_root / "automation_tokens.json", "not json"));
		UAM_ASSERT(!fixture.Call("unreadable", {{"task", "Do work."}}).value("ok", true));
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
	}
}

UAM_TEST(UamControlGoalCreateInAutomationChatCarriesTheCapAndGitPolicy)
{
	ChatCreateFixture fixture;
	(void)fixture.MakeAutomationCaller(3, "pr");
	fixture.app.settings.goal_max_loop_iterations = 50;
	const nlohmann::json created = uam::UamControlService::HandleRequestForTests(fixture.app, "caller-capability",
	    {{"requestId", "goal-1"}, {"method", "goal_create"}, {"arguments", {{"objective", "Ship the parser."}, {"idempotencyKey", "goal-key-1"}}}},
	    uam::time::SystemEpochMillisecondsNow());
	UAM_ASSERT(created.value("ok", false));
	const Goal* goal = uam::GoalService::FindActiveGoal(fixture.app, "caller");
	UAM_ASSERT(goal != nullptr);
	UAM_ASSERT_EQ(goal->creator, std::string("model"));
	UAM_ASSERT_EQ(goal->max_iterations, 3);
	UAM_ASSERT_EQ(uam::GoalService::IterationLimit(*goal, fixture.app.settings), 3);
	UAM_ASSERT(goal->objective.starts_with("Ship the parser."));
	UAM_ASSERT(goal->objective.find(uam::GoalService::AutomationGitPolicy("pr")) != std::string::npos);
	UAM_ASSERT(uam::GoalService::BuildContinuationPrompt(*goal, 0, 0, false, "", true).find("open a pull request") != std::string::npos);
	// Automation chats run in Default mode, where goal_create waits for the user; the approved goal is capped too.
	ChatCreateFixture approved;
	(void)approved.MakeAutomationCaller(2, "commit");
	approved.app.settings.goal_max_loop_iterations = 50;
	approved.app.chats.front().approval_mode = "default";
	approved.app.chats.front().command_safety_tier = "off";
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(approved.app, "caller-capability",
	    {{"requestId", "goal-approval"}, {"method", "goal_create"}, {"arguments", {{"objective", "Ship it."}, {"idempotencyKey", "goal-key-2"}}}},
	    uam::time::SystemEpochMillisecondsNow()).value("pendingApproval", false));
	const auto question = uam::UamControlService::PendingApprovalForChat(approved.app, "caller");
	UAM_ASSERT(question.has_value());
	std::string error;
	UAM_ASSERT(uam::UamControlService::ResolveApproval(approved.app, "caller", question->request_id_json, {{"goalCreate", {"Allow"}}}, &error));
	const Goal* approved_goal = uam::GoalService::FindActiveGoal(approved.app, "caller");
	UAM_ASSERT(approved_goal != nullptr);
	UAM_ASSERT_EQ(approved_goal->max_iterations, 2);
	UAM_ASSERT(approved_goal->objective.find(uam::GoalService::AutomationGitPolicy("commit")) != std::string::npos);
	// An ordinary chat's goal is unchanged.
	ChatCreateFixture plain;
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(plain.app, "caller", "Plain goal.", 0, &goal_id, "uam", "", "model"));
	const Goal* ordinary = uam::GoalService::FindGoalById(plain.app, "caller", goal_id);
	UAM_ASSERT_EQ(ordinary->objective, std::string("Plain goal."));
	UAM_ASSERT_EQ(ordinary->max_iterations, 0);
}

UAM_TEST(AutomationChatGoalsWithoutTheirOwnCeilingStillStopAtTheChatCap)
{
	ChatCreateFixture fixture;
	(void)fixture.MakeAutomationCaller(3, "commit");
	fixture.app.settings.goal_max_loop_iterations = 50;
	// A goal saved before goals carried the chat's cap.
	Goal legacy;
	UAM_ASSERT_EQ(uam::GoalService::IterationLimit(&fixture.app.chats.front(), legacy, fixture.app.settings), 3);
	legacy.max_iterations = 2;
	UAM_ASSERT_EQ(uam::GoalService::IterationLimit(&fixture.app.chats.front(), legacy, fixture.app.settings), 2);
	// An ordinary chat keeps the Settings cap.
	ChatSession ordinary;
	Goal unbounded;
	UAM_ASSERT_EQ(uam::GoalService::IterationLimit(&ordinary, unbounded, fixture.app.settings), 50);
	UAM_ASSERT_EQ(uam::GoalService::IterationLimit(nullptr, unbounded, fixture.app.settings), 50);
	// A side chat of an automation chat gives its goals the parent's cap and policy.
	ChatSession side;
	side.id = "side";
	side.provider_id = "codex-cli";
	side.temporary_parent_chat_id = "caller";
	fixture.app.chats.push_back(side);
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(fixture.app, "side", "Look into it.", 0, &goal_id, "uam", "", "model"));
	const Goal* goal = uam::GoalService::FindGoalById(fixture.app, "side", goal_id);
	UAM_ASSERT_EQ(goal->max_iterations, 3);
	UAM_ASSERT(goal->objective.find(uam::GoalService::AutomationGitPolicy("commit")) != std::string::npos);
}

UAM_TEST(UamControlBranchOfAutomationChatKeepsTheTokenLimits)
{
	ChatCreateFixture fixture;
	const std::string secret = fixture.MakeAutomationCaller(5, "pr");
	ChatSession& caller = fixture.app.chats.front();
	caller.messages.push_back(Message{MessageRole::User, "Fix the lexer."});
	caller.messages.back().created_at = "2026-11-01 10:01:00";
	caller.messages_loaded = true;
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, caller));
	fixture.app.acp_sessions.clear(); // Branching waits for an idle source.
	std::string branch_id;
	UAM_ASSERT(ChatDomainService().CreateBranchFromMessage(fixture.app, "caller", 0, std::optional<std::string>("Fix it differently."), std::nullopt, nullptr,
	    std::nullopt, nullptr, nullptr, false, &branch_id));
	const ChatSession* branch = fixture.Find(branch_id);
	UAM_ASSERT(branch != nullptr);
	UAM_ASSERT_EQ(branch->automation_token_id, fixture.token_id);
	UAM_ASSERT_EQ(branch->automation_max_iterations, 5);
	UAM_ASSERT_EQ(branch->automation_git_permission, std::string("pr"));
	UAM_ASSERT(!branch->AwaitsAutomationApproval());
	std::string goal_id;
	UAM_ASSERT(uam::GoalService::CreateGoal(fixture.app, branch_id, "Branch goal.", 0, &goal_id, "uam", "", "model"));
	UAM_ASSERT_EQ(uam::GoalService::FindGoalById(fixture.app, branch_id, goal_id)->max_iterations, 5);
	UAM_ASSERT_EQ(fixture.Status(secret, branch_id).status, 404);
	UAM_ASSERT_EQ(fixture.Status(secret, "caller").status, 200);
}

namespace
{
	uam::command_rules::Rule OtherToolsRule(std::string id, uam::command_rules::Action action)
	{
		uam::command_rules::Rule rule;
		rule.id = std::move(id);
		rule.action = action;
		rule.tool = uam::command_rules::Tool::Other;
		return rule;
	}

	/// Starts no provider: each review stays running until the test completes it with a verdict.
	struct FakeToolReviewer
	{
		int started = 0;
		std::string last_input;
		std::string chat_provider;
		bool available = true;
		FakeToolReviewer()
		{
			uam::UamControlService::SetToolReviewStarterForTests([this](uam::AppState&, std::string_view chat_provider_id, const uam::AcpPendingPermissionState& request,
			    std::shared_ptr<AsyncProcessTaskState>& state, std::unique_ptr<std::jthread>&, std::string* reason)
			{
				if (!available) { *reason = "No reviewer."; return false; }
				++started;
				last_input = request.provider_input_json;
				chat_provider = chat_provider_id;
				state = std::make_shared<AsyncProcessTaskState>();
				return true;
			});
		}
		~FakeToolReviewer() { uam::UamControlService::SetToolReviewStarterForTests({}); }
		static void Finish(uam::AppState& app, const std::string& output)
		{
			auto& review = app.uam_control_capabilities.front().pending_approval->review;
			UAM_ASSERT(review != nullptr);
			review->state->result.ok = true;
			review->state->result.output = output;
			review->state->completed = true;
			UAM_ASSERT(uam::UamControlService::FinishToolReviews(app));
		}
	};

	nlohmann::json Response(const ChatCreateFixture& fixture, const std::string& request_id)
	{
		std::string text;
		UAM_ASSERT(uam::io::TryReadTextFile(fixture.temp.root / "caller-capability" / "responses" / (request_id + ".json"), text));
		return nlohmann::json::parse(text);
	}

	nlohmann::json Tool(ChatCreateFixture& fixture, const std::string& request_id, const std::string& method, nlohmann::json arguments)
	{
		return uam::UamControlService::HandleRequestForTests(fixture.app, "caller-capability",
		    {{"requestId", request_id}, {"method", method}, {"arguments", std::move(arguments)}}, uam::time::SystemEpochMillisecondsNow());
	}
}

UAM_TEST(UamControlChatCreateUnderAiReviewRunsRulesThenTheReviewer)
{
	FakeToolReviewer reviewer;
	ChatCreateFixture fixture;
	fixture.app.chats.front().command_safety_tier = "aiReview";
	fixture.app.chats.front().approval_mode = "default";

	// No rule decides: the reviewer runs while the card stays hidden, and its approval starts the chat.
	UAM_ASSERT(fixture.Call("reviewed", {{"task", "Do reviewed work."}}).value("pendingApproval", false));
	UAM_ASSERT_EQ(reviewer.started, 1);
	UAM_ASSERT(reviewer.last_input.find("Do reviewed work.") != std::string::npos);
	UAM_ASSERT_EQ(reviewer.chat_provider, std::string("codex-cli"));
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(fixture.app, "caller").has_value());
	std::string error;
	UAM_ASSERT(!uam::UamControlService::ResolveApproval(fixture.app, "caller", "uam-control:caller-capability:reviewed", {{"chatCreate", {"Allow"}}}, &error));
	FakeToolReviewer::Finish(fixture.app, R"({"decision":"approve","reason":"Routine follow-up work."})");
	UAM_ASSERT(fixture.Flush("reviewed").value("ok", false));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});

	// A deny verdict refuses the request without a card.
	UAM_ASSERT(fixture.Call("review-denied", {{"task", "Delete everything."}}).value("pendingApproval", false));
	FakeToolReviewer::Finish(fixture.app, R"({"decision":"deny","reason":"Destructive task."})");
	const nlohmann::json denied = Response(fixture, "review-denied");
	UAM_ASSERT(!denied.value("ok", true));
	UAM_ASSERT(denied.value("error", "").find("AI reviewer denied") != std::string::npos);
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval.has_value());

	// Uncertain leaves the card for the user.
	UAM_ASSERT(fixture.Call("review-uncertain", {{"task", "Other work."}}).value("pendingApproval", false));
	FakeToolReviewer::Finish(fixture.app, R"({"decision":"uncertain","reason":"Needs context."})");
	const auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value());
	UAM_ASSERT_EQ(card->questions.front().id, std::string("chatCreate"));
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", card->request_id_json, {{"chatCreate", {"Deny"}}}, &error));

	// An ask rule shows the card at once, with no review; a deny rule refuses before anything is queued.
	fixture.app.settings.permission_command_rules = {OtherToolsRule("ask-other", uam::command_rules::Action::Ask)};
	UAM_ASSERT(fixture.Call("rule-ask", {{"task", "Asked work."}}).value("pendingApproval", false));
	UAM_ASSERT_EQ(reviewer.started, 3);
	const auto asked = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(asked.has_value());
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", asked->request_id_json, {{"chatCreate", {"Deny"}}}, &error));
	fixture.app.settings.permission_command_rules = {OtherToolsRule("deny-other", uam::command_rules::Action::Deny)};
	const nlohmann::json ruled = fixture.Call("rule-deny", {{"task", "Denied work."}});
	UAM_ASSERT(!ruled.value("ok", true));
	UAM_ASSERT(ruled.value("error", "").find("permission rule") != std::string::npos);
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval.has_value());
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});

	// A deny rule added while the reviewer ran wins over its approval.
	fixture.app.settings.permission_command_rules.clear();
	UAM_ASSERT(fixture.Call("late-rule", {{"task", "Late work."}}).value("pendingApproval", false));
	fixture.app.settings.permission_command_rules = {OtherToolsRule("deny-other", uam::command_rules::Action::Deny)};
	FakeToolReviewer::Finish(fixture.app, R"({"decision":"approve","reason":"Fine."})");
	UAM_ASSERT(!Response(fixture, "late-rule").value("ok", true));
	UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{1});
}

UAM_TEST(UamControlPendingReviewerRequiresCurrentAiReviewPolicy)
{
	for (const bool disable_reviewer : {false, true})
	{
		FakeToolReviewer reviewer;
		ChatCreateFixture fixture;
		fixture.app.chats.front().command_safety_tier = "aiReview";
		fixture.app.chats.front().approval_mode = "default";
		UAM_ASSERT(fixture.Call("review-before-change", {{"task", "Review this request."}}).value("pendingApproval", false));
		UAM_ASSERT_EQ(reviewer.started, 1);
		if (disable_reviewer) fixture.app.settings.permission_ai_review_enabled = false;
		else fixture.app.chats.front().command_safety_tier = "off";
		FakeToolReviewer::Finish(fixture.app, R"({"decision":"approve","reason":"Routine request."})");
		UAM_ASSERT_EQ(fixture.CreatedCount(), std::size_t{0});
		UAM_ASSERT(uam::UamControlService::PendingApprovalForChat(fixture.app, "caller").has_value());
	}
}

UAM_TEST(UamControlGoalCreateFollowsThePermissionLadder)
{
	FakeToolReviewer reviewer;
	ChatCreateFixture fixture;
	ChatSession& caller = fixture.app.chats.front();
	const auto goal = [&](const std::string& id) { return Tool(fixture, id, "goal_create", {{"objective", "Finish " + id + "."}, {"idempotencyKey", id}}); };

	// Default: rules first (none here), then the user's card; no reviewer runs.
	caller.command_safety_tier = "off";
	caller.approval_mode = "default";
	UAM_ASSERT(goal("default-goal").value("pendingApproval", false));
	UAM_ASSERT_EQ(reviewer.started, 0);
	auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value());
	std::string error;
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", card->request_id_json, {{"goalCreate", {"Deny"}}}, &error));

	// AI Review: the reviewer's approval creates the goal without a card.
	caller.command_safety_tier = "aiReview";
	UAM_ASSERT(goal("reviewed-goal").value("pendingApproval", false));
	UAM_ASSERT_EQ(reviewer.started, 1);
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(fixture.app, "caller").has_value());
	FakeToolReviewer::Finish(fixture.app, R"({"decision":"approve","reason":"A bounded goal."})");
	UAM_ASSERT(Response(fixture, "reviewed-goal").value("ok", false));
	UAM_ASSERT(uam::GoalService::FindActiveGoal(fixture.app, "caller") != nullptr);

	// A reviewer that ran without a verdict, or was unsure, leaves the card with the reason.
	UAM_ASSERT(uam::GoalService::ClearActiveGoal(fixture.app, "caller", true));
	UAM_ASSERT(goal("failed-review").value("pendingApproval", false));
	auto& failed = *fixture.app.uam_control_capabilities.front().pending_approval->review->state;
	failed.result.error = "Sign in first.";
	failed.completed = true;
	UAM_ASSERT(uam::UamControlService::FinishToolReviews(fixture.app));
	card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value() && card->questions.front().question.find("Sign in first.") != std::string::npos);
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", card->request_id_json, {{"goalCreate", {"Deny"}}}, &error));
	UAM_ASSERT(goal("unsure-review").value("pendingApproval", false));
	FakeToolReviewer::Finish(fixture.app, R"({"decision":"uncertain","reason":"The scope is unclear."})");
	card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value() && card->questions.front().question.find("The scope is unclear.") != std::string::npos);
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", card->request_id_json, {{"goalCreate", {"Deny"}}}, &error));

	// AI Review with no reviewer available falls back to the card.
	reviewer.available = false;
	UAM_ASSERT(goal("unreviewed-goal").value("pendingApproval", false));
	card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value());
	UAM_ASSERT(card->questions.front().question.find("No reviewer.") != std::string::npos);
	UAM_ASSERT_EQ(card->questions.front().id, std::string("goalCreate"));
}

UAM_TEST(UamControlRulesHoldOrDenyToolsWithoutTheirOwnCard)
{
	ChatCreateFixture fixture;
	ChatSession& caller = fixture.app.chats.front();
	caller.command_safety_tier = "off";
	caller.approval_mode = "default";
	std::string error;

	const auto missing = Tool(fixture, "cancel-missing", "agent_cancel", {{"runId", "missing"}});
	UAM_ASSERT_EQ(missing.value("error", ""), std::string("Agent run is outside this capability's descendant scope."));
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval);

	fixture.app.settings.permission_command_rules = {OtherToolsRule("ask-other", uam::command_rules::Action::Ask)};
	UAM_ASSERT(Tool(fixture, "schedule-held", "schedule", {{"minutes", 5}, {"note", "Check the build."}}).value("pendingApproval", false));
	UAM_ASSERT(fs::exists(fixture.temp.root / "caller-capability" / "responses" / "schedule-held.held"));
	const auto card = uam::UamControlService::PendingApprovalForChat(fixture.app, "caller");
	UAM_ASSERT(card.has_value());
	UAM_ASSERT_EQ(card->questions.front().id, std::string("uamTool"));
	UAM_ASSERT(card->questions.front().question.find("schedule") != std::string::npos);
	UAM_ASSERT(uam::UamControlService::ResolveApproval(fixture.app, "caller", card->request_id_json, {{"uamTool", {"Deny"}}}, &error));
	UAM_ASSERT(Response(fixture, "schedule-held").value("error", "").find("user denied") != std::string::npos);
	// Read-only tools change nothing and are not held.
	UAM_ASSERT(Tool(fixture, "goal-read", "goal_get", nlohmann::json::object()).value("ok", false));

	// A deny rule refuses the call before it runs.
	fixture.app.settings.permission_command_rules = {OtherToolsRule("deny-other", uam::command_rules::Action::Deny)};
	nlohmann::json cancel = Tool(fixture, "cancel-denied", "agent_cancel", {{"runId", "missing"}});
	UAM_ASSERT(cancel.value("error", "").find("permission rule") != std::string::npos);

	// YOLO has no checks: the same rule does nothing there.
	caller.command_safety_tier = "yolo";
	cancel = Tool(fixture, "cancel-yolo", "agent_cancel", {{"runId", "missing"}});
	UAM_ASSERT_EQ(cancel.value("error", ""), std::string("Agent run is outside this capability's descendant scope."));
}
