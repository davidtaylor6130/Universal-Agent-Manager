#include "test_harness.h"
#include "common/memory/memory_policy.h"
#include "common/paths/workspace_root.h"

using namespace uam_test;

namespace
{
	struct AgentProviderFixture
	{
		TempDir temp{"uam-agent-provider-inheritance"};
		uam::AppState app;

		AgentProviderFixture()
		{
			const fs::path workspace = temp.root / "workspace";
			const fs::path agents = workspace / ".uam" / "agents";
			fs::create_directories(agents);
			UAM_ASSERT(uam::io::WriteTextFile(agents / "worker.md",
			    "---\nversion: 1\nname: worker\ndescription: Worker\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nDo work.\n"));
			app.data_root = temp.root / "data";
			app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile(), ProviderProfileStore::DefaultClaudeProfile()};
			ChatSession root;
			root.id = "root";
			root.provider_id = "codex-cli";
			root.workspace_directory = workspace.string();
			root.model_id = "parent-codex-model";
			root.reasoning_effort = "high";
			root.service_tier = "fast";
			root.service_tier_explicit = true;
			root.command_safety_tier = "off";
			root.approval_mode = "default";
			app.chats.push_back(root);
		}

		const ChatSession& Enqueue(const std::string& provider, const std::string& model = {})
		{
			std::string run_id;
			std::string error;
			UAM_ASSERT(uam::AgentRunScheduler::Enqueue(app, "root", {}, "worker", "Bounded task.", &run_id, &error, provider, model));
			UAM_ASSERT_EQ(app.agent_runs.back().id, run_id);
			UAM_ASSERT_EQ(app.agent_runs.back().model_id, app.chats.back().model_id);
			return app.chats.back();
		}
	};
}

UAM_TEST(AgentChildSameProviderAliasesInheritModelOptionsAndExplicitOverride)
{
	for (const std::string& provider : {"", "codex", "codex-cli"})
	{
		AgentProviderFixture fixture;
		fixture.app.chats.front().provider_id = "codex";
		const ChatSession& child = fixture.Enqueue(provider);
		UAM_ASSERT_EQ(child.provider_id, std::string("codex-cli"));
		UAM_ASSERT_EQ(child.model_id, std::string("parent-codex-model"));
		UAM_ASSERT_EQ(child.reasoning_effort, std::string("high"));
		UAM_ASSERT_EQ(child.service_tier, std::string("fast"));
		UAM_ASSERT(child.service_tier_explicit);
	}
	AgentProviderFixture fixture;
	UAM_ASSERT_EQ(fixture.Enqueue("codex", "explicit-child-model").model_id, std::string("explicit-child-model"));
}

UAM_TEST(PersistentIsNeverCopiedToSubagentsOrSideChats)
{
	AgentProviderFixture fixture;
	fixture.app.chats.front().reasoning_effort = "persistent";
	const ChatSession& child = fixture.Enqueue("");
	UAM_ASSERT_EQ(child.model_id, std::string("parent-codex-model"));
	UAM_ASSERT(child.reasoning_effort.empty());
	for (const std::string effort : {"persistent", "ultra"})
	{
		fixture.app.chats.front().reasoning_effort = effort;
		std::string side_id;
		UAM_ASSERT(uam::CreateTemporarySideChat(fixture.app, "root", &side_id));
		const auto side = std::ranges::find(fixture.app.chats, side_id, &ChatSession::id);
		UAM_ASSERT(side != fixture.app.chats.end());
		UAM_ASSERT_EQ(side->reasoning_effort, effort == "ultra" ? effort : std::string());
	}
}

UAM_TEST(UltracodeIsNeverCopiedToSubagentsOrSideChats)
{
	AgentProviderFixture fixture;
	fixture.app.chats.front().provider_option_choices = ProviderOptionChoices(std::map<std::string, std::string>{{"thinking", "high"}, {"ultracode", "on"}});
	const ProviderOptionChoices copied(std::map<std::string, std::string>{{"thinking", "high"}});
	const ChatSession& child = fixture.Enqueue("");
	UAM_ASSERT_EQ(child.model_id, std::string("parent-codex-model"));
	UAM_ASSERT(child.provider_option_choices == copied);
	std::string side_id;
	UAM_ASSERT(uam::CreateTemporarySideChat(fixture.app, "root", &side_id));
	UAM_ASSERT(std::ranges::find(fixture.app.chats, side_id, &ChatSession::id)->provider_option_choices == copied);
}

UAM_TEST(AgentChildStartsWithTheMemoryLevelOfItsRootChat)
{
	for (const std::string& provider : {"codex-cli", "claude-cli"})
		for (const std::string& level : {"off", "readOnly", "balanced", "default"})
		{
			AgentProviderFixture fixture;
			fixture.app.settings.memory_level_default = "strict";
			fixture.app.chats.front().memory_level = level;
			fixture.app.chats.front().memory_enabled = level != "off";
			const ChatSession& child = fixture.Enqueue(provider);
			UAM_ASSERT_EQ(child.memory_level, level);
			UAM_ASSERT_EQ(child.memory_enabled, level != "off");
			UAM_ASSERT_EQ(uam::memory_policy::Resolve(fixture.app, child), level == "default" ? std::string("strict") : level);
			const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, child.id);
			UAM_ASSERT(saved.has_value());
			UAM_ASSERT_EQ(saved->memory_level, level);
		}
}

#if UAM_ENABLE_RUNTIME_CUSTOM_ACP
UAM_TEST(AgentChildOfACustomAcpChatKeepsItsAgentUnlessItUsesAnotherProvider)
{
	for (const std::string& provider : {"", "codex-cli"})
	{
		AgentProviderFixture fixture;
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		fixture.app.chats.front().provider_id = "custom-acp";
		fixture.app.chats.front().custom_acp_agent_id = "agent-2";
		std::string run_id;
		std::string error;
		// Custom ACP takes only built-in agents.
		UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "build", "Bounded task.", &run_id, &error, provider));
		UAM_ASSERT_EQ(fixture.app.chats.back().custom_acp_agent_id, std::string(provider.empty() ? "agent-2" : ""));
	}
}
#endif

UAM_TEST(AgentCrossProviderDefaultsDoNotInheritParentModelOptionsOrWeakenSafety)
{
	for (const std::string& model : {"", "explicit-claude-model"})
	{
		AgentProviderFixture fixture;
		fixture.app.chats.front().command_safety_tier = "yolo";
		fixture.app.chats.front().approval_mode = "acceptEdits";
		const ChatSession& child = fixture.Enqueue("claude-cli", model);
		UAM_ASSERT_EQ(child.provider_id, std::string("claude-cli"));
		UAM_ASSERT_EQ(child.model_id, model);
		UAM_ASSERT(child.reasoning_effort.empty());
		UAM_ASSERT(child.service_tier.empty());
		UAM_ASSERT(!child.service_tier_explicit);
		UAM_ASSERT_EQ(child.command_safety_tier, std::string("yolo"));
		UAM_ASSERT_EQ(child.approval_mode, std::string("acceptEdits"));
		UAM_ASSERT_EQ(fixture.app.agent_runs.back().effective_workspace_access, std::string("write"));
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, child.id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT_EQ(saved->model_id, model);
		UAM_ASSERT(saved->reasoning_effort.empty() && saved->service_tier.empty() && !saved->service_tier_explicit);
	}
	// A Plan parent keeps its own provider's enforcement: another provider is refused without a run or transcript.
	AgentProviderFixture fixture;
	fixture.app.chats.front().approval_mode = "plan";
	std::string run_id, error;
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "worker", "Bounded task.", &run_id, &error, "claude-cli"));
	UAM_ASSERT(error.find("own provider") != std::string::npos);
	UAM_ASSERT(fixture.app.agent_runs.empty() && fixture.app.chats.size() == 1);
}

UAM_TEST(AgentUnavailableProviderRejectsWithoutCreatingRunOrTranscript)
{
	AgentProviderFixture fixture;
	std::string run_id;
	std::string error;
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "worker", "Task.", &run_id, &error, "missing-provider"));
	UAM_ASSERT_EQ(error, std::string("Requested provider is unavailable."));
	UAM_ASSERT(fixture.app.agent_runs.empty() && fixture.app.queued_agent_run_ids.empty());
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{1});
	UAM_ASSERT(run_id.empty());
}

UAM_TEST(AgentChildKeepsResolvedParentWorktreeAndWorkspaceAgentSource)
{
	AgentProviderFixture fixture;
	const fs::path source = fixture.temp.root / "workspace";
	const fs::path worktree = fixture.temp.root / "worktree";
	fs::create_directories(worktree);
	ChatSession& root = fixture.app.chats.front();
	root.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
	root.workspace_source_directory = source.string();
	root.workspace_worktree_directory = worktree.string();
	root.workspace_directory = source.string();
	root.approval_mode = "plan";
	std::string run_id;
	std::string error;
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "worker", "Task.", &run_id, &error));
	const ChatSession& child = fixture.app.chats.back();
	UAM_ASSERT_EQ(child.workspace_directory, uam::paths::Utf8PathString(worktree));
	UAM_ASSERT_EQ(child.workspace_source_directory, source.string());
	UAM_ASSERT_EQ(child.workspace_isolation_kind, std::string(uam::paths::kPendingGitWorktreeIsolationKind));
	UAM_ASSERT(child.workspace_worktree_directory.empty());
	UAM_ASSERT(fixture.app.agent_runs.back().definition_snapshot.find("name: worker") != std::string::npos);
	UAM_ASSERT_EQ(fixture.app.agent_runs.back().effective_workspace_access, std::string("read"));
	UAM_ASSERT_EQ(child.approval_mode, std::string("plan"));
}

UAM_TEST(AgentDelegationCannotRaceParentWorktreeMutation)
{
	AgentProviderFixture fixture;
	fixture.app.worktree_operation_chat_ids.insert("root");
	std::string id, error;
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "worker", "Bounded task.", &id, &error));
	UAM_ASSERT(error.find("workspace operation") != std::string::npos);
	UAM_ASSERT(id.empty());
	UAM_ASSERT(fixture.app.agent_runs.empty() && fixture.app.queued_agent_run_ids.empty());
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{1});
	UAM_ASSERT(!fs::exists(fixture.app.data_root / "agent-runs"));
	fixture.app.worktree_operation_chat_ids.erase("root");
	UAM_ASSERT(uam::AgentRunScheduler::Enqueue(fixture.app, "root", {}, "worker", "Bounded task.", &id, &error));
	UAM_ASSERT(!id.empty());
}
