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
	// Depth 2: a running lead delegated a Build grandchild that is still queued when the root moves to Plan.
	ChildModeFixture fixture;
	const std::string lead_id = fixture.Enqueue("lead");
	auto lead = std::ranges::find(fixture.app.agent_runs, lead_id, &AgentRun::id);
	lead->status = "running";
	UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, *lead));
	const std::string worker_id = fixture.Enqueue("worker", lead_id);
	UAM_ASSERT_EQ(fixture.Run(worker_id).depth, 2);
	fixture.AssertChild(worker_id, "default", "write");
	fixture.Root().approval_mode = "plan";
	fixture.PollWithoutLaunch();
	fixture.AssertChild(worker_id, "plan", "read");
	// The lead's current turn is not interrupted or rewritten; only the grandchild's next turn tightens.
	UAM_ASSERT_EQ(fixture.Run(lead_id).status, std::string("running"));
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

namespace
{
	// A finished native Claude child started in Build, saved as the ledger and transcript a completed turn leaves.
	std::string AddFinishedClaudeChild(ChildModeFixture& fixture)
	{
		ChatSession& root = fixture.Root();
		root.provider_id = "claude-cli";
		root.metadata_incarnation = std::make_shared<const std::uint8_t>(1);
		root.managed_followup_incarnation = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root));
		AgentRun run;
		run.id = uam::AgentRunLedger::NewRunId();
		run.root_chat_id = root.id;
		run.transcript_chat_id = "child-" + run.id;
		run.depth = 1;
		run.agent_id = "worker";
		run.definition_snapshot = "Do work.";
		run.task = "Bounded task.";
		run.provider_id = "claude-cli";
		run.model_id = "claude-fixture-model";
		run.execution_capability = "uam-prompt-injected";
		run.effective_workspace_access = "write";
		run.status = "completed";
		run.created_at = run.updated_at = run.finished_at = uam::time::TimestampNow();
		run.result_delivery_id = run.id;
		uam::ManagedRunContinuation continuation;
		continuation.owner.root_birth_id = root.managed_followup_incarnation;
		continuation.owner.transcript_birth_id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		continuation.current_turn_id = run.id;
		continuation.current_turn_number = 1;
		continuation.state_revision = 1;
		uam::ManagedRunTurnReceipt turn;
		turn.turn_id = turn.delivery_id = run.id;
		turn.turn_number = 1;
		turn.status = uam::ManagedRunTurnStatus::Completed;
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
		binding.command_safety_tier = "off";
		binding.native_session_id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		continuation.execution = binding;
		run.managed_continuation = continuation;
		std::string error;
		if (!uam::AgentRunLedger::Save(fixture.app.data_root, run, &error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		ChatSession child = ChatDomainService().CreateNewChat("", run.provider_id);
		child.id = run.transcript_chat_id;
		child.agent_run_id = run.id;
		child.model_id = run.model_id;
		child.approval_mode = "default";
		child.command_safety_tier = "off";
		child.managed_followup_incarnation = continuation.owner.transcript_birth_id;
		child.execution_host_id = "local";
		child.native_session_id = binding.native_session_id;
		ChatDomainService().AddMessage(child, MessageRole::User, run.task);
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, child));
		const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, child.id, true);
		UAM_ASSERT(saved.has_value());
		fixture.app.hidden_agent_chat_ownership.data_root = fixture.app.data_root;
		fixture.app.hidden_agent_chat_ownership.chats.push_back(*saved);
		fixture.app.agent_runs.push_back(run);
		return run.id;
	}

	void AssertManagedChild(ChildModeFixture& fixture, const std::string& run_id, const std::string& mode, const std::string& access)
	{
		const AgentRun& live = fixture.Run(run_id);
		UAM_ASSERT_EQ(live.effective_workspace_access, access);
		UAM_ASSERT_EQ(live.managed_continuation->execution->approval_mode, mode);
		const auto ledger = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
		const auto saved = std::ranges::find(ledger.runs, run_id, &AgentRun::id);
		UAM_ASSERT(saved != ledger.runs.end() && saved->managed_continuation && saved->managed_continuation->execution);
		UAM_ASSERT_EQ(saved->effective_workspace_access, access);
		UAM_ASSERT_EQ(saved->managed_continuation->execution->approval_mode, mode);
		const auto transcript = ChatRepository::LoadLocalChat(fixture.app.data_root, live.transcript_chat_id, true);
		UAM_ASSERT(transcript.has_value());
		UAM_ASSERT_EQ(transcript->approval_mode, mode);
		UAM_ASSERT_EQ(transcript->messages.size(), std::size_t{1}); // Narrowing keeps the conversation.
		UAM_ASSERT_EQ(fixture.app.hidden_agent_chat_ownership.chats.back().approval_mode, mode);
	}
}

UAM_TEST(ManagedChildTightenPersistsAfterRootLeavesPlan)
{
	// The root is in Plan while a Build child is finished; returning the root to Build must not let Follow up resume wide.
	ChildModeFixture fixture;
	const std::string run_id = AddFinishedClaudeChild(fixture);
	fixture.Root().approval_mode = "plan";
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000);
	AssertManagedChild(fixture, run_id, "plan", "read");
	fixture.Root().approval_mode = "default";
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1001);
	AssertManagedChild(fixture, run_id, "plan", "read");
	// Back in Build the narrowed child is not refused for permission; only this fixture's missing native witness remains.
	UAM_ASSERT(uam::AgentRunScheduler::GetFollowupState(fixture.app, fixture.Root().id, run_id).code == uam::ManagedFollowupCode::NativeResumeUnavailable);
}

UAM_TEST(ManagedFollowupAdmissionNarrowsWriteChildToPlan)
{
	// Follow up while the root is in Plan narrows the child before admission rather than resuming in Build.
	ChildModeFixture fixture;
	const std::string run_id = AddFinishedClaudeChild(fixture);
	fixture.Root().approval_mode = "plan";
	uam::ManagedFollowupCode code = uam::ManagedFollowupCode::None;
	const auto admission = uam::AgentRunScheduler::TryBeginFollowup(fixture.app, fixture.Root().id, run_id, uam::ManagedFollowupRequest{}, {}, &code);
	UAM_ASSERT(admission == uam::ManagedFollowupAdmission::Rejected && code == uam::ManagedFollowupCode::InvalidRequest);
	AssertManagedChild(fixture, run_id, "plan", "read");
	UAM_ASSERT(uam::AgentRunScheduler::GetFollowupState(fixture.app, fixture.Root().id, run_id).code == uam::ManagedFollowupCode::NativeResumeUnavailable);
}

UAM_TEST(ManagedFollowupOfWriteChildRefusedWhileRootInPlan)
{
	// Safety net: a write child that has not been narrowed yet is never admitted while its root is in Plan.
	ChildModeFixture fixture;
	const std::string run_id = AddFinishedClaudeChild(fixture);
	UAM_ASSERT(uam::AgentRunScheduler::GetFollowupState(fixture.app, fixture.Root().id, run_id).code == uam::ManagedFollowupCode::NativeResumeUnavailable);
	fixture.Root().approval_mode = "plan";
	const auto state = uam::AgentRunScheduler::GetFollowupState(fixture.app, fixture.Root().id, run_id);
	UAM_ASSERT(!state.can_send && state.code == uam::ManagedFollowupCode::PermissionDenied);
}

UAM_TEST(AgentRunLedgerNarrowsManagedRunToPlanButNeverWidens)
{
	ChildModeFixture fixture;
	const std::string run_id = AddFinishedClaudeChild(fixture);
	const AgentRun build = fixture.Run(run_id);
	AgentRun committed;
	const auto narrowed = uam::AgentRunLedger::NarrowManagedRunToPlan(fixture.app.data_root, run_id, [](const AgentRun&) { return true; }, &committed);
	UAM_ASSERT(narrowed.state == uam::AgentRunPublishState::Committed);
	UAM_ASSERT_EQ(committed.effective_workspace_access, std::string("read"));
	UAM_ASSERT_EQ(committed.managed_continuation->execution->approval_mode, std::string("plan"));
	UAM_ASSERT_EQ(committed.managed_continuation->state_revision, build.managed_continuation->state_revision + 1);
	// Narrowing again is a no-op; widening back, alone or with another change, is not a valid transition.
	AgentRun again;
	UAM_ASSERT(uam::AgentRunLedger::NarrowManagedRunToPlan(fixture.app.data_root, run_id, [](const AgentRun&) { return true; }, &again).state == uam::AgentRunPublishState::Committed);
	UAM_ASSERT_EQ(again.managed_continuation->state_revision, committed.managed_continuation->state_revision);
	AgentRun widened = committed;
	widened.effective_workspace_access = "write";
	widened.managed_continuation->execution->approval_mode = "default";
	++widened.managed_continuation->state_revision;
	std::string error;
	UAM_ASSERT(!uam::AgentRunLedger::PrepareSave(fixture.app.data_root, committed, widened, &error));
	AgentRun model_change = build;
	model_change.effective_workspace_access = "read";
	model_change.managed_continuation->execution->approval_mode = "plan";
	model_change.managed_continuation->execution->effective_model_id = "other-model";
	++model_change.managed_continuation->state_revision;
	UAM_ASSERT(!uam::AgentRunLedger::PrepareSave(fixture.app.data_root, build, model_change, &error));
}

UAM_TEST(ManagedChildNarrowingFailureWithdrawsFollowupWithoutFailingTheRun)
{
	// The conversation cannot be rewritten: the saved run stays narrowed, the run is not marked failed, Follow up stays
	// refused once the root leaves Plan, and the failure is not retried on every poll.
	ChildModeFixture fixture;
	const std::string run_id = AddFinishedClaudeChild(fixture);
	const std::string transcript_id = fixture.Run(run_id).transcript_chat_id;
	std::error_code error;
	fs::remove(AppPaths::UamChatFilePath(fixture.app.data_root, transcript_id), error);
	fs::remove(uam::io::MakeBackupPath(AppPaths::UamChatFilePath(fixture.app.data_root, transcript_id)), error);
	fixture.Root().approval_mode = "plan";
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1000);
	const AgentRun& run = fixture.Run(run_id);
	UAM_ASSERT_EQ(run.status, std::string("completed"));
	UAM_ASSERT(run.diagnostic_code.empty());
	UAM_ASSERT_EQ(run.effective_workspace_access, std::string("read"));
	UAM_ASSERT_EQ(run.managed_continuation->execution->approval_mode, std::string("plan"));
	UAM_ASSERT(fixture.app.managed_plan_tightening_failed_run_ids.contains(run_id));
	UAM_ASSERT(!fixture.app.managed_followup_completed_owners.contains(run_id));
	fixture.Root().approval_mode = "default";
	(void)uam::AgentRunScheduler::PollAtForTests(fixture.app, 1001);
	UAM_ASSERT(uam::AgentRunScheduler::GetFollowupState(fixture.app, fixture.Root().id, run_id).code == uam::ManagedFollowupCode::NativeResumeUnavailable);
}
