#include "test_harness.h"
#include "app/managed_subagent_followup_service.h"

#include <limits>

using namespace uam_test;

// D19 (#757): a child keeps the approval mode it started with, tightens to Plan when its root or parent is in Plan,
// and never widens. Providers are fakes: an open crash circuit ends each polled child before any process starts.
namespace
{
	struct ChildModeFixture
	{
		TempDir temp{"uam-agent-child-approval-mode"};
		uam::AppState app;

		ChildModeFixture()
		{
			const fs::path workspace = temp.root / "workspace";
			const fs::path agents = workspace / ".uam" / "agents";
			fs::create_directories(agents);
			UAM_ASSERT(uam::io::WriteTextFile(agents / "worker.md",
			    "---\nversion: 1\nname: worker\ndescription: Worker\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nDo work.\n"));
			UAM_ASSERT(uam::io::WriteTextFile(agents / "lead.md",
			    "---\nversion: 1\nname: lead\ndescription: Lead\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: [worker]\n---\nLead work.\n"));
			app.data_root = temp.root / "data";
			app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile(), ProviderProfileStore::DefaultClaudeProfile()};
			ChatSession root;
			root.id = "root";
			root.provider_id = "codex-cli";
			root.workspace_directory = workspace.string();
			root.model_id = "parent-codex-model";
			root.command_safety_tier = "off";
			root.approval_mode = "default";
			app.chats.push_back(root);
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, root));
		}

		ChatSession& Root() { return app.chats.front(); }

		std::string Enqueue(const std::string& agent, const std::string& parent_run_id = {})
		{
			std::string run_id, error;
			if (!uam::AgentRunScheduler::Enqueue(app, "root", parent_run_id, agent, "Bounded task.", &run_id, &error))
				uam_test::Fail(error.c_str(), __FILE__, __LINE__);
			return run_id;
		}

		const AgentRun& Run(const std::string& id)
		{
			const auto found = std::ranges::find(app.agent_runs, id, &AgentRun::id);
			UAM_ASSERT(found != app.agent_runs.end());
			return *found;
		}

		// The next turn of a queued child is prepared by Poll; the open circuit stops it before a provider launch.
		void PollWithoutLaunch()
		{
			app.agent_provider_circuit_open_until_epoch_ms["codex-cli"] = std::numeric_limits<int64_t>::max();
			(void)uam::AgentRunScheduler::PollAtForTests(app, 1000);
		}

		// Saved state, which is what the child's launch and any restart read.
		void AssertChild(const std::string& run_id, const std::string& mode, const std::string& access, const std::string& tier = "off")
		{
			const AgentRun& run = Run(run_id);
			UAM_ASSERT_EQ(run.effective_workspace_access, access);
			const auto ledger = uam::AgentRunLedger::LoadAllReadOnly(app.data_root);
			const auto saved_run = std::ranges::find(ledger.runs, run_id, &AgentRun::id);
			UAM_ASSERT(saved_run != ledger.runs.end());
			UAM_ASSERT_EQ(saved_run->effective_workspace_access, access);
			const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, run.transcript_chat_id);
			UAM_ASSERT(saved.has_value());
			UAM_ASSERT_EQ(saved->approval_mode, mode);
			UAM_ASSERT_EQ(saved->command_safety_tier, tier);
		}
	};
}

UAM_TEST(ChildTightensWhenRootSwitchesToPlan)
{
	ChildModeFixture fixture;
	const std::string run_id = fixture.Enqueue("worker");
	fixture.AssertChild(run_id, "default", "write");
	fixture.Root().approval_mode = "plan";
	fixture.PollWithoutLaunch();
	fixture.AssertChild(run_id, "plan", "read");
}

UAM_TEST(ChildNeverWidensWhenRootLeavesPlan)
{
	ChildModeFixture fixture;
	fixture.Root().approval_mode = "plan";
	const std::string run_id = fixture.Enqueue("worker");
	fixture.AssertChild(run_id, "plan", "read");
	fixture.Root().approval_mode = "acceptEdits";
	fixture.PollWithoutLaunch();
	fixture.AssertChild(run_id, "plan", "read");
}

UAM_TEST(ChildTightensWhenParentSwitchesToPlan)
{
	ChildModeFixture fixture;
	const std::string lead_id = fixture.Enqueue("lead");
	// The lead is mid-turn: its own current turn is not interrupted, only its queued child's next turn tightens.
	auto lead = std::ranges::find(fixture.app.agent_runs, lead_id, &AgentRun::id);
	lead->status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, *lead));
	const std::string lead_chat_id = lead->transcript_chat_id;
	const std::string worker_id = fixture.Enqueue("worker", lead_id);
	UAM_ASSERT_EQ(fixture.Run(worker_id).depth, 2);
	fixture.AssertChild(worker_id, "default", "write");
	ChatSession* lead_chat = ChatDomainService().FindChatById(fixture.app, lead_chat_id);
	UAM_ASSERT(lead_chat != nullptr);
	lead_chat->approval_mode = "plan";
	fixture.PollWithoutLaunch();
	fixture.AssertChild(worker_id, "plan", "read");
	UAM_ASSERT_EQ(fixture.Root().approval_mode, std::string("default"));
	UAM_ASSERT_EQ(fixture.Run(lead_id).effective_workspace_access, std::string("write"));
}

UAM_TEST(RootYoloDoesNotLoosenChild)
{
	{
		ChildModeFixture fixture;
		const std::string run_id = fixture.Enqueue("worker");
		fixture.Root().approval_mode = "acceptEdits";
		fixture.Root().command_safety_tier = "yolo";
		fixture.PollWithoutLaunch();
		fixture.AssertChild(run_id, "default", "write");
	}
	ChildModeFixture fixture;
	fixture.Root().approval_mode = "plan";
	const std::string run_id = fixture.Enqueue("worker");
	fixture.Root().approval_mode = "default";
	fixture.Root().command_safety_tier = "yolo";
	fixture.PollWithoutLaunch();
	fixture.AssertChild(run_id, "plan", "read");
}

UAM_TEST(ManagedFollowupOfWriteChildRefusedWhileRootInPlan)
{
	// A finished native Claude child bound to Build: its resume cannot be narrowed in place, so it is not resumed wide.
	ChildModeFixture fixture;
	ChatSession& root = fixture.Root();
	root.provider_id = "claude-cli";
	root.metadata_incarnation = std::make_shared<const std::uint8_t>(1);
	root.managed_followup_incarnation = PlatformServicesFactory::Instance().process_service.GenerateUuid();
	AgentRun run;
	run.id = uam::AgentRunLedger::NewRunId();
	run.root_chat_id = root.id;
	run.transcript_chat_id = "child-" + run.id;
	run.depth = 1;
	run.agent_id = "worker";
	run.provider_id = "claude-cli";
	run.model_id = "claude-fixture-model";
	run.effective_workspace_access = "write";
	run.status = "completed";
	uam::ManagedRunContinuation continuation;
	continuation.owner.root_birth_id = root.managed_followup_incarnation;
	continuation.owner.transcript_birth_id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
	continuation.current_turn_id = run.id;
	continuation.current_turn_number = 1;
	uam::ManagedRunTurnReceipt turn;
	turn.turn_id = turn.delivery_id = run.id;
	turn.turn_number = 1;
	turn.principal = {uam::ManagedRunPrincipalKind::UserRoot, root.id, root.managed_followup_incarnation, {}, {}};
	continuation.turns.push_back(turn);
	uam::ManagedRunExecutionBinding binding;
	binding.connection_configuration_json = "{}";
	binding.provider_configuration_json = "{}";
	binding.execution_host_id = "local";
	binding.routing_mode = "explicit";
	binding.effective_model_id = run.model_id;
	binding.model_identity_source = "exact-requested";
	binding.approval_mode = "default";
	binding.native_session_id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
	continuation.execution = binding;
	run.managed_continuation = continuation;
	fixture.app.agent_runs.push_back(run);

	// Without a completed-turn witness a Build root reports the ordinary resume gap, not a permission refusal.
	UAM_ASSERT(uam::AgentRunScheduler::GetFollowupState(fixture.app, root.id, run.id).code == uam::ManagedFollowupCode::NativeResumeUnavailable);
	root.approval_mode = "plan";
	const auto state = uam::AgentRunScheduler::GetFollowupState(fixture.app, root.id, run.id);
	UAM_ASSERT(!state.can_send && state.code == uam::ManagedFollowupCode::PermissionDenied);
	// A child already bound to Plan and read access stays eligible for the next admission checks.
	fixture.app.agent_runs.back().effective_workspace_access = "read";
	fixture.app.agent_runs.back().managed_continuation->execution->approval_mode = "plan";
	UAM_ASSERT(uam::AgentRunScheduler::GetFollowupState(fixture.app, root.id, run.id).code == uam::ManagedFollowupCode::NativeResumeUnavailable);
}
