#include "test_harness.h"
#include "app/managed_subagent_control_service.h"
#include "app/managed_subagent_followup_service.h"

#if !defined(_WIN32)
#include <csignal>
#include <sys/resource.h>
#endif

using namespace uam_test;

namespace
{
	std::string PortGitOutput(const fs::path& repository, const std::string& arguments)
	{
		const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand(
		    "git -C " + ShellQuoteForTest(repository.string()) + " " + arguments, 120000);
		UAM_ASSERT(result.ok && result.exit_code == 0);
		return uam::strings::Trim(result.output);
	}

	struct PortFixture
	{
		TempDir temporary{"uam-staged-port"};
		uam::AppState app;
		fs::path source = temporary.root / "source";
		fs::path worktree;
		std::string source_head;
		std::string chat_head;
		std::string chat_branch;

		explicit PortFixture(const std::string& method)
		{
			fs::create_directories(source);
			UAM_ASSERT(RunGitForTest(source, "init"));
			UAM_ASSERT(RunGitForTest(source, "config user.email fixture@example.test"));
			UAM_ASSERT(RunGitForTest(source, "config user.name Fixture"));
			UAM_ASSERT(uam::io::WriteTextFile(source / ".gitignore", "private.txt\n"));
			UAM_ASSERT(uam::io::WriteTextFile(source / "survivor.txt", "source survivor\n"));
			UAM_ASSERT(RunGitForTest(source, "add ."));
			UAM_ASSERT(RunGitForTest(source, "commit -m baseline"));
			UAM_ASSERT(RunGitForTest(source, "branch survivor"));
			app.data_root = temporary.root / "data";
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
			chat.workspace_directory = source.string();
			app.chats.push_back(std::move(chat));
			UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, app.chats.front()).ok);
			worktree = uam::paths::PathFromUtf8(app.chats.front().workspace_worktree_directory);
			chat_branch = app.chats.front().workspace_branch_name;
			UAM_ASSERT(uam::io::WriteTextFile(worktree / "chat.txt", "committed chat change\n"));
			UAM_ASSERT(RunGitForTest(worktree, "-c user.email=fixture@example.test -c user.name=Fixture add chat.txt"));
			UAM_ASSERT(RunGitForTest(worktree, "-c user.email=fixture@example.test -c user.name=Fixture commit -m chat"));
			UAM_ASSERT(uam::io::WriteTextFile(worktree / "private.txt", "worktree survivor\n"));
			UAM_ASSERT(uam::io::WriteTextFile(source / "private.txt", "source private survivor\n"));
			source_head = PortGitOutput(source, "rev-parse HEAD");
			chat_head = PortGitOutput(worktree, "rev-parse HEAD");
			const fs::path settings = temporary.root / "settings.txt";
			UAM_ASSERT(uam::io::WriteTextFile(settings, "git_enabled=true\ngit_port_method=" + method + "\n"));
			UAM_ASSERT(SettingsStore::Load(settings, app.settings).loaded);
		}

		void AssertRetained()
		{
			UAM_ASSERT_EQ(PortGitOutput(source, "rev-parse HEAD"), source_head);
			UAM_ASSERT_EQ(PortGitOutput(worktree, "rev-parse HEAD"), chat_head);
			UAM_ASSERT_EQ(PortGitOutput(source, "rev-parse refs/heads/" + chat_branch), chat_head);
			UAM_ASSERT_EQ(app.chats.front().workspace_worktree_directory, worktree.string());
			UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "survivor.txt"), "source survivor\n");
			UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "private.txt"), "source private survivor\n");
			UAM_ASSERT_EQ(uam::io::ReadTextFile(worktree / "private.txt"), "worktree survivor\n");
			UAM_ASSERT(RunGitForTest(source, "show-ref --verify refs/heads/survivor"));
		}
	};
}

UAM_TEST(GitWorktreePortMergeStagesOwnedCommitWithoutCommitting)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("merge");
	UAM_ASSERT(uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front()).ok);
	UAM_ASSERT_EQ(PortGitOutput(fixture.source, "rev-parse MERGE_HEAD"), fixture.chat_head);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "chat.txt"), "committed chat change\n");
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreePortSquashStagesOwnedCommitWithoutCommitting)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("squash");
	UAM_ASSERT(uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front()).ok);
	const fs::path squash_message = uam::paths::PathFromUtf8(PortGitOutput(fixture.source, "rev-parse --path-format=absolute --git-path SQUASH_MSG"));
	UAM_ASSERT(fs::exists(squash_message));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "chat.txt"), "committed chat change\n");
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreePortCancellationBeforeMutationPreservesSource)
{
	PortFixture fixture("merge");
	std::stop_source cancel;
	cancel.request_stop();
	const uam::GitWorktreeOperationResult result = uam::GitWorktreeService().PortCommittedChanges(fixture.app, fixture.app.chats.front(), cancel.get_token());
	UAM_ASSERT(!result.ok);
	UAM_ASSERT(result.operation_receipt.empty());
	UAM_ASSERT(!fs::exists(fixture.source / "chat.txt"));
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreePortRecreatedChatCancelsOwnedRequest)
{
	PortFixture fixture("squash");
	ChatSession& chat = fixture.app.chats.front();
	const std::shared_ptr<uam::AppState::GitPortRequest> request = std::make_shared<uam::AppState::GitPortRequest>();
	request->root = fixture.app.data_root;
	request->incarnation = chat.metadata_incarnation;
	request->workspace = chat.workspace_directory;
	request->source = chat.workspace_source_directory;
	request->worktree = chat.workspace_worktree_directory;
	request->branch = chat.workspace_branch_name;
	request->base = chat.workspace_base_ref;
	fixture.app.git_port_requests[chat.id] = request;
	chat.metadata_incarnation = std::make_shared<const uint8_t>(0);
	uam::PollGitPortRequests(fixture.app);
	UAM_ASSERT(request->cancellation->stop_requested());
	UAM_ASSERT(fixture.app.git_port_requests.empty());
	UAM_ASSERT(!fs::exists(fixture.source / "chat.txt"));
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreePortMergeRefusesDirtySourceBeforeReceipt)
{
	PortFixture fixture("merge");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "survivor.txt", "new unrelated change\n"));
	const uam::GitWorktreeOperationResult result = uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front());
	UAM_ASSERT(!result.ok && result.operation_receipt.empty());
	UAM_ASSERT(uam::io::ReadTextFile(fixture.source / "survivor.txt") == "new unrelated change\n");
	UAM_ASSERT(PortGitOutput(fixture.source, "rev-parse HEAD") == fixture.source_head);
}

UAM_TEST(GitWorktreePortMergeRetainsOwnedConflictRecovery)
{
	PortFixture fixture("merge");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "chat.txt", "source conflict\n"));
	UAM_ASSERT(RunGitForTest(fixture.source, "add chat.txt"));
	UAM_ASSERT(RunGitForTest(fixture.source, "commit -m source-conflict"));
	fixture.source_head = PortGitOutput(fixture.source, "rev-parse HEAD");
	const uam::GitWorktreeOperationResult result = uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front());
	UAM_ASSERT(!result.ok && result.port_state == "conflicts");
	UAM_ASSERT(fs::exists(result.operation_receipt));
	UAM_ASSERT(PortGitOutput(fixture.source, "rev-parse MERGE_HEAD") == fixture.chat_head);
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreePortSkippedWorkerSettlesExpiredHandler)
{
	PortFixture fixture("merge");
	const std::shared_ptr<uam::AppState::GitPortRequest> request = std::make_shared<uam::AppState::GitPortRequest>();
	request->lifetime_bound = true;
	request->lease = fixture.app.worktree_retention_gate.TryAcquireMutation();
	UAM_ASSERT(request->lease);
	fixture.app.git_port_requests[fixture.app.chats.front().id] = request;
	fixture.app.worktree_operation_chat_ids.insert(fixture.app.chats.front().id);
	uam::PollGitPortRequests(fixture.app);
	UAM_ASSERT(request->cancellation->stop_requested());
	UAM_ASSERT(request->worker_state.load() == uam::AppState::GitPortRequest::WorkerState::Finished);
	UAM_ASSERT(fixture.app.git_port_requests.empty());
	UAM_ASSERT(fixture.app.worktree_operation_chat_ids.empty());
	UAM_ASSERT(fixture.app.worktree_retention_gate.TryAcquireCleanup());
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreePortDestroyedHandlerWaitsForRunningWorker)
{
	PortFixture fixture("squash");
	const std::shared_ptr<uam::AppState::GitPortRequest> request = std::make_shared<uam::AppState::GitPortRequest>();
	request->lifetime_bound = true;
	request->lease = fixture.app.worktree_retention_gate.TryAcquireMutation();
	UAM_ASSERT(request->lease);
	request->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Running);
	fixture.app.git_port_requests[fixture.app.chats.front().id] = request;
	fixture.app.worktree_operation_chat_ids.insert(fixture.app.chats.front().id);
	uam::PollGitPortRequests(fixture.app);
	UAM_ASSERT(request->cancellation->stop_requested());
	UAM_ASSERT(fixture.app.git_port_requests.at(fixture.app.chats.front().id) == request);
	UAM_ASSERT(fixture.app.worktree_operation_chat_ids.contains(fixture.app.chats.front().id));
	UAM_ASSERT(!fixture.app.worktree_retention_gate.TryAcquireCleanup());
	request->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Finished);
	uam::PollGitPortRequests(fixture.app);
	UAM_ASSERT(fixture.app.git_port_requests.empty() && fixture.app.worktree_operation_chat_ids.empty());
	UAM_ASSERT(fixture.app.worktree_retention_gate.TryAcquireCleanup());
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreePortSettlementPreservesReplacementRequest)
{
	PortFixture fixture("merge");
	const ChatSession& chat = fixture.app.chats.front();
	const std::shared_ptr<uam::AppState::GitPortRequest> old = std::make_shared<uam::AppState::GitPortRequest>();
	old->cancellation->request_stop();
	old->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Finished);
	const std::shared_ptr<uam::AppState::GitPortRequest> replacement = std::make_shared<uam::AppState::GitPortRequest>();
	replacement->root = fixture.app.data_root;
	replacement->incarnation = chat.metadata_incarnation;
	replacement->workspace = chat.workspace_directory;
	replacement->source = chat.workspace_source_directory;
	replacement->worktree = chat.workspace_worktree_directory;
	replacement->branch = chat.workspace_branch_name;
	replacement->base = chat.workspace_base_ref;
	replacement->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Running);
	fixture.app.git_port_requests[chat.id] = replacement;
	fixture.app.worktree_operation_chat_ids.insert(chat.id);
	uam::PollGitPortRequests(fixture.app);
	UAM_ASSERT(fixture.app.git_port_requests.at(chat.id) == replacement);
	UAM_ASSERT(!replacement->cancellation->stop_requested());
	UAM_ASSERT(fixture.app.worktree_operation_chat_ids.contains(chat.id));
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreeSharedChatRefusesDestructiveOperations)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	ChatSession alias = fixture.app.chats.front();
	alias.id += "-alias";
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, alias));
	// Deliberately omit the persisted alias from the target-only async snapshot.
	UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "chat.txt", "unsaved shared edits\n"));
	const uam::GitWorktreeOperationResult discard = uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front());
	UAM_ASSERT(!discard.ok);
	UAM_ASSERT(discard.message.find("Another chat") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.worktree / "chat.txt"), "unsaved shared edits\n");
	const uam::GitWorktreeOperationResult port = uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front());
	UAM_ASSERT(!port.ok);
	UAM_ASSERT(!fs::exists(fixture.source / "chat.txt"));
	std::string removal_error;
	UAM_ASSERT(!uam::GitWorktreeService().RemoveUnusedBranchWorktree(fixture.app, fixture.app.chats.front(), &removal_error));
	UAM_ASSERT(removal_error.find("Another chat") != std::string::npos);
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreeUnsavedSharedChatRefusesDiscard)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	ChatSession alias = fixture.app.chats.front();
	alias.id += "-unsaved-alias";
	fixture.app.chats.push_back(alias);
	UAM_ASSERT(!uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()).ok);
	fixture.AssertRetained();
}

namespace
{
	std::string AddFinishedWorktreeChild(PortFixture& fixture, const std::string& parent = {})
	{
		AgentRun run;
		run.id = uam::AgentRunLedger::NewRunId();
		run.root_chat_id = fixture.app.chats.front().id;
		run.parent_run_id = parent;
		run.depth = parent.empty() ? 1 : 2;
		run.transcript_chat_id = "child-" + run.id;
		run.agent_id = "worker";
		run.definition_snapshot = "PRIVATE-DEFINITION";
		run.task = "Bounded worktree fixture task.";
		run.provider_id = fixture.app.chats.front().provider_id;
		run.model_id = fixture.app.chats.front().model_id;
		run.execution_capability = "uam-prompt-injected";
		run.effective_workspace_access = "write";
		run.status = "completed";
		run.created_at = fixture.app.chats.front().created_at;
		run.updated_at = run.created_at;
		run.finished_at = run.created_at;
		ChatSession child = ChatDomainService().CreateNewChat("", run.provider_id);
		child.id = run.transcript_chat_id;
		child.agent_run_id = run.id;
		child.model_id = run.model_id;
		child.execution_host_id = fixture.app.chats.front().execution_host_id;
		child.workspace_directory = fixture.worktree.string();
		child.workspace_source_directory = fixture.app.chats.front().workspace_source_directory;
		child.native_session_id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, child));
		fixture.app.hidden_agent_chat_ownership.data_root = fixture.app.data_root;
		fixture.app.hidden_agent_chat_ownership.chats.push_back(child);
		fixture.app.agent_runs.push_back(run);
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run));
		return run.id;
	}

	void AdmitWorktreeFamily(PortFixture& fixture)
	{
		std::string error;
		fixture.app.worktree_cleanup_family = uam::ManagedSubagentControlService::CaptureWorktreeFamily(fixture.app, fixture.app.chats.front().id, &error);
		UAM_ASSERT(fixture.app.worktree_cleanup_family);
		const auto revision = ChatRepository::ChatStorageRevision(fixture.app.data_root, fixture.app.chats.front().id);
		UAM_ASSERT(revision);
		UAM_ASSERT(uam::ManagedSubagentControlService::BindWorktreeFamilyParentRevision(*fixture.app.worktree_cleanup_family, *revision, *ChatRepository::ChatSummaryStorageRevision(fixture.app.data_root, fixture.app.chats.front().id), &error));
		for (const auto& id : fixture.app.worktree_cleanup_family->ChatIds()) fixture.app.worktree_operation_chat_ids.insert(id);
	}
}

UAM_TEST(GitWorktreeFinishedManagedFamilyPermitsPortAndDiscardPreservingHistory)
{
	if (!GitAvailableForTests()) return;
	for (const bool discard : {false, true})
	{
		PortFixture fixture("patch");
		if (!discard) fs::remove(fixture.worktree / "private.txt"); // A port keeps a worktree with ignored files.
		const auto parent = AddFinishedWorktreeChild(fixture);
		AddFinishedWorktreeChild(fixture, parent);
		const auto child_id = fixture.app.hidden_agent_chat_ownership.chats.front().id;
		const auto native_session_id = fixture.app.hidden_agent_chat_ownership.chats.front().native_session_id;
		UAM_ASSERT(!native_session_id.empty());
		const auto before = ChatRepository::ChatStorageRevision(fixture.app.data_root, child_id);
		AdmitWorktreeFamily(fixture);
		const auto result = discard ? uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()) : uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front());
		UAM_ASSERT(result.ok);
		UAM_ASSERT(!fs::exists(fixture.worktree));
		UAM_ASSERT(!RunGitForTest(fixture.source, "show-ref --verify refs/heads/" + fixture.chat_branch));
		UAM_ASSERT(before == ChatRepository::ChatStorageRevision(fixture.app.data_root, child_id));
		const auto history = ChatRepository::LoadLocalChat(fixture.app.data_root, child_id, true);
		UAM_ASSERT(history && history->native_session_id == native_session_id);
		UAM_ASSERT_EQ(history->workspace_directory, fixture.worktree.string());
	}
}

namespace
{
	/// A finished child whose run record has expired: only its saved chat remains, optionally with the birth root link.
	std::string AddExpiredRunWorktreeChild(PortFixture& fixture, bool linked, bool v2 = false)
	{
		const ChatSession& root = fixture.app.chats.front();
		ChatSession child = ChatDomainService().CreateNewChat("", root.provider_id);
		child.id = "child-expired-" + uam::AgentRunLedger::NewRunId();
		child.agent_run_id = uam::AgentRunLedger::NewRunId();
		child.model_id = root.model_id;
		child.execution_host_id = root.execution_host_id;
		child.workspace_directory = fixture.worktree.string();
		child.workspace_source_directory = root.workspace_source_directory;
		child.native_session_id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		if (v2) child.managed_followup_incarnation = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		if (linked)
		{
			child.managed_root_chat_id = root.id;
			child.managed_root_created_at = root.created_at;
		}
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, child));
		fixture.app.hidden_agent_chat_ownership.data_root = fixture.app.data_root;
		fixture.app.hidden_agent_chat_ownership.chats.push_back(child);
		return child.id;
	}

	/// Production loads the restart catalogue (the startup ledger observation) with the sidebar; mirror that after setup.
	void LoadRestartCatalogue(PortFixture& fixture)
	{
		fixture.app.managed_initial_history.reset();
		uam::ManagedSubagentControlService::LoadRestartInspection(fixture.app);
		UAM_ASSERT(fixture.app.managed_initial_history);
	}

	/// A finished v2 record outside the initial-history shape (it carries a delegation grant), so neither the live ledger
	/// nor the restart catalogue's entries hold it, though it still names the child.
	void SaveRetainedDelegatedRecord(PortFixture& fixture, const ChatSession& child)
	{
		const ChatSession& root = fixture.app.chats.front();
		const std::string root_birth = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		AgentRun run;
		run.id = child.agent_run_id;
		run.root_chat_id = root.id;
		run.transcript_chat_id = child.id;
		run.depth = 1;
		run.agent_id = "worker";
		run.definition_snapshot = "PRIVATE-DEFINITION";
		run.task = "Bounded worktree fixture task.";
		run.provider_id = root.provider_id;
		run.model_id = root.model_id;
		run.execution_capability = "uam-prompt-injected";
		run.effective_workspace_access = "write";
		run.status = "completed";
		run.created_at = root.created_at;
		run.updated_at = run.created_at;
		run.finished_at = run.created_at;
		run.result_delivery_id = run.id;
		uam::ManagedRunContinuation continuation;
		continuation.owner.root_birth_id = root_birth;
		continuation.owner.transcript_birth_id = child.managed_followup_incarnation;
		continuation.owner.delegation_grant = uam::ManagedRunPrincipal{uam::ManagedRunPrincipalKind::AgentRoot, root.id, root_birth, {}, {}};
		continuation.current_turn_id = run.id;
		continuation.current_turn_number = 1;
		continuation.state_revision = 1;
		uam::ManagedRunTurnReceipt turn;
		turn.turn_id = turn.delivery_id = run.id;
		turn.turn_number = 1;
		turn.principal = {uam::ManagedRunPrincipalKind::UserRoot, root.id, root_birth, {}, {}};
		turn.status = uam::ManagedRunTurnStatus::Completed;
		continuation.turns.push_back(turn);
		run.managed_continuation = std::move(continuation);
		std::string error;
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run, &error));
	}
}

UAM_TEST(GitWorktreeExpiredRunChildWithSavedRootLinkPermitsPortAndDiscard)
{
	// Issue #998: once its run record expires, a finished child is recognised by the root link saved at its birth.
	if (!GitAvailableForTests()) return;
	for (const bool discard : {false, true})
		for (const bool v2 : {false, true})
		{
			PortFixture fixture("patch");
			if (!discard) fs::remove(fixture.worktree / "private.txt"); // A port keeps a worktree with ignored files.
			AddFinishedWorktreeChild(fixture);
			const auto child_id = AddExpiredRunWorktreeChild(fixture, true, v2);
			const auto before = ChatRepository::ChatStorageRevision(fixture.app.data_root, child_id);
			LoadRestartCatalogue(fixture);
			AdmitWorktreeFamily(fixture);
			const auto ids = fixture.app.worktree_cleanup_family->ChatIds();
			UAM_ASSERT(std::ranges::find(ids, child_id) != ids.end());
			const auto result = discard ? uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()) : uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front());
			UAM_ASSERT(result.ok);
			UAM_ASSERT(!fs::exists(fixture.worktree));
			UAM_ASSERT(before == ChatRepository::ChatStorageRevision(fixture.app.data_root, child_id));
			const auto history = ChatRepository::LoadLocalChat(fixture.app.data_root, child_id, true);
			UAM_ASSERT(history && history->managed_root_chat_id == fixture.app.chats.front().id);
			UAM_ASSERT_EQ(history->workspace_directory, fixture.worktree.string());
		}
}

UAM_TEST(GitWorktreeExpiredRunChildWithoutMatchingRootLinkStillBlocksCleanup)
{
	if (!GitAvailableForTests()) return;
	for (int kind = 0; kind < 4; ++kind)
	{
		PortFixture fixture("patch");
		AddExpiredRunWorktreeChild(fixture, kind != 0);
		auto& child = fixture.app.hidden_agent_chat_ownership.chats.front();
		if (kind == 1) child.managed_root_created_at = "1999-01-01 00:00:00"; // A reused root ID with another birth.
		if (kind == 2) child.acp_queue_held = true; // Held input still protects the worktree.
		if (kind == 3) fixture.app.managed_followups.emplace(child.agent_run_id, nullptr); // Follow-up owner remains.
		LoadRestartCatalogue(fixture);
		std::string error;
		const auto family = uam::ManagedSubagentControlService::CaptureWorktreeFamily(fixture.app, fixture.app.chats.front().id, &error);
		UAM_ASSERT(static_cast<bool>(family) == (kind != 2));
		if (family)
		{
			// Admitted without the child, it stays an unrelated reference and cleanup is refused.
			const auto ids = family->ChatIds();
			UAM_ASSERT(std::ranges::find(ids, child.id) == ids.end());
			if (kind == 3) continue; // The fixture's placeholder follow-up owner is not a runnable owner.
			AdmitWorktreeFamily(fixture);
		}
		UAM_ASSERT(!uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()).ok);
		fixture.AssertRetained();
	}
}

UAM_TEST(GitWorktreeExpiredRunChildLinkRequiresCompleteLedgerObservation)
{
	// Review R2: absence from the live index is not expiry. A retained record of any shape, an unreadable record or a
	// missing startup observation keeps a linked child out of the family, so it still blocks cleanup.
	if (!GitAvailableForTests()) return;
	for (int kind = 0; kind < 3; ++kind)
	{
		PortFixture fixture("patch");
		const auto child_id = AddExpiredRunWorktreeChild(fixture, true, true);
		const ChatSession child = fixture.app.hidden_agent_chat_ownership.chats.front();
		if (kind == 0)
		{
			SaveRetainedDelegatedRecord(fixture, child);
			const auto ledger = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
			UAM_ASSERT(ledger.errors.empty());
			UAM_ASSERT(std::ranges::any_of(ledger.runs, [&](const AgentRun& run) { return run.id == child.agent_run_id && run.managed_continuation; }));
		}
		if (kind == 1)
		{
			fs::create_directories(fixture.app.data_root / "agent-runs");
			UAM_ASSERT(uam::io::WriteTextFile(fixture.app.data_root / "agent-runs" / (uam::AgentRunLedger::NewRunId() + ".json"), "{ unreadable"));
			UAM_ASSERT(!uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root).errors.empty());
		}
		if (kind != 2) LoadRestartCatalogue(fixture);
		else UAM_ASSERT(!fixture.app.managed_initial_history);
		std::string error;
		const auto family = uam::ManagedSubagentControlService::CaptureWorktreeFamily(fixture.app, fixture.app.chats.front().id, &error);
		if (kind == 1)
		{
			// An unreadable ledger already makes the restart catalogue unavailable, so the whole capture is refused.
			UAM_ASSERT(!family && !error.empty());
		}
		else
		{
			UAM_ASSERT(family);
			const auto ids = family->ChatIds();
			UAM_ASSERT(std::ranges::find(ids, child_id) == ids.end());
			AdmitWorktreeFamily(fixture);
		}
		UAM_ASSERT(!uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()).ok);
		fixture.AssertRetained();
		UAM_ASSERT(ChatRepository::LoadLocalChat(fixture.app.data_root, child_id, true));
	}
}

UAM_TEST(GitWorktreeManagedFamilyRefusesActiveQueuedStoppingAndHeldClaims)
{
	if (!GitAvailableForTests()) return;
	for (int claim = 0; claim < 12; ++claim)
	{
		PortFixture fixture("patch");
		const auto run_id = AddFinishedWorktreeChild(fixture);
		auto& child = fixture.app.hidden_agent_chat_ownership.chats.front();
		if (claim == 0) fixture.app.agent_runs.front().status = "running";
		if (claim == 1) fixture.app.queued_agent_run_ids.push_back(run_id);
		if (claim == 2) fixture.app.pending_agent_run_cancellation_ids.insert(run_id);
		if (claim == 3) child.acp_queue_held = true;
		if (claim == 4) child.remote_stop_cleanup_pending = true;
		if (claim == 5) fixture.app.pending_chat_save_at_by_chat_id[child.id] = 1;
		if (claim == 6) fixture.app.execution_routing_restored_unresolved_chat_ids.insert(child.id);
		if (claim >= 7)
		{
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = child.id;
			if (claim == 7) // Even idle live runtimes must complete ordinary Stop.
			{
				session->running = session->session_ready = true;
				session->lifecycle_state = "ready";
			}
			if (claim == 8) session->local_stop_pending = true;
			if (claim == 9) session->reconnect_pending = true;
			if (claim == 10) session->queued_user_prompts.emplace_back().id = "private-queued";
			if (claim == 11) session->claude_live_background_task_ids.insert("private-task");
			fixture.app.acp_sessions.push_back(std::move(session));
		}
		std::string error;
		UAM_ASSERT(!uam::ManagedSubagentControlService::CaptureWorktreeFamily(fixture.app, fixture.app.chats.front().id, &error));
		UAM_ASSERT(!error.empty());
		fixture.AssertRetained();
	}
}

UAM_TEST(GitWorktreeCleanupAcceptsFinishedChildWithStoppedSession)
{
	// A finished child's stopped session stays in memory; it is not work, so Port back and Discard go ahead.
	if (!GitAvailableForTests()) return;
	for (const bool discard : {false, true})
	{
		PortFixture fixture("patch");
		fs::remove(fixture.worktree / "private.txt"); // Port back keeps a worktree that holds ignored files.
		const auto run_id = AddFinishedWorktreeChild(fixture);
		const auto child_id = fixture.app.hidden_agent_chat_ownership.chats.front().id;
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = child_id;
		session->managed_agent_run_id = run_id;
		session->lifecycle_state = "stopped";
		fixture.app.acp_sessions.push_back(std::move(session));
		AdmitWorktreeFamily(fixture);
		const auto result = discard ? uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()) : uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front());
		if (!result.ok) uam_test::Fail(result.message.c_str(), __FILE__, __LINE__);
		UAM_ASSERT(!fs::exists(fixture.worktree));
		UAM_ASSERT(ChatRepository::LoadLocalChat(fixture.app.data_root, child_id, true));
	}
}

UAM_TEST(GitWorktreeManagedFamilyRefusesReboundAndForgedLineage)
{
	if (!GitAvailableForTests()) return;
	for (int kind = 0; kind < 3; ++kind)
	{
		PortFixture fixture("patch");
		AddFinishedWorktreeChild(fixture);
		if (kind == 0) fixture.app.hidden_agent_chat_ownership.chats.front().agent_run_id = "forged";
		if (kind == 1) fixture.app.agent_runs.front().parent_run_id = uam::AgentRunLedger::NewRunId();
		if (kind == 2) fixture.app.hidden_agent_chat_ownership.chats.front().workspace_directory = fixture.source.string();
		std::string error;
		UAM_ASSERT(!uam::ManagedSubagentControlService::CaptureWorktreeFamily(fixture.app, fixture.app.chats.front().id, &error));
		fixture.AssertRetained();
	}
}

UAM_TEST(GitWorktreeManagedFamilyChangedSavedRevisionRetainsFilesAndBranch)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	AddFinishedWorktreeChild(fixture);
	AdmitWorktreeFamily(fixture);
	std::string error;
	UAM_ASSERT(uam::ManagedSubagentControlService::ValidateWorktreeFamily(*fixture.app.worktree_cleanup_family, &error));
	auto child = fixture.app.hidden_agent_chat_ownership.chats.front();
	child.title = "Changed after worker admission";
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, child));
	UAM_ASSERT(!uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()).ok);
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreeCleanupIsRefusedOnlyForTheChatThatOwnsARunRecordWithoutItsParent)
{
	if (!GitAvailableForTests()) return;
	for (const bool same_chat : {false, true})
	{
		PortFixture fixture("patch");
		AddFinishedWorktreeChild(fixture);
		AdmitWorktreeFamily(fixture);
		AgentRun orphan = fixture.app.agent_runs.front();
		orphan.id = uam::AgentRunLedger::NewRunId();
		orphan.parent_run_id = uam::AgentRunLedger::NewRunId();
		orphan.depth = 2;
		orphan.transcript_chat_id = "orphan-transcript";
		orphan.result_delivery_id.clear();
		if (!same_chat) orphan.root_chat_id = "another-chat";
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, orphan));
		std::string error;
		UAM_ASSERT_EQ(uam::ManagedSubagentControlService::ValidateWorktreeFamily(*fixture.app.worktree_cleanup_family, &error), !same_chat);
	}
}

UAM_TEST(GitWorktreeManagedFamilyDoesNotExemptUnrelatedLiveReferencesOrBranchRemoval)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	AddFinishedWorktreeChild(fixture);
	ChatSession alias = fixture.app.chats.front();
	alias.id += "-unsaved-independent";
	fixture.app.chats.push_back(alias);
	AdmitWorktreeFamily(fixture);
	// Match the bridge worker: the unrelated reference exists only in the immutable captured admission.
	fixture.app.chats.pop_back();
	UAM_ASSERT(!uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()).ok);
	std::string error;
	UAM_ASSERT(!uam::GitWorktreeService().RemoveUnusedBranchWorktree(fixture.app, fixture.app.chats.front(), &error));
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreeManagedFamilyFencesRetireAfterExpiredWorkerSettles)
{
	PortFixture fixture("patch");
	AddFinishedWorktreeChild(fixture);
	AdmitWorktreeFamily(fixture);
	const auto ids = fixture.app.worktree_cleanup_family->ChatIds();
	auto request = std::make_shared<uam::AppState::GitPortRequest>();
	request->family_fenced_ids = ids;
	request->lifetime_bound = true;
	request->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Running);
	request->lease = fixture.app.worktree_retention_gate.TryAcquireMutation();
	fixture.app.git_port_requests[fixture.app.chats.front().id] = request;
	uam::PollGitPortRequests(fixture.app);
	for (const auto& id : ids) UAM_ASSERT(fixture.app.worktree_operation_chat_ids.contains(id));
	request->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Finished);
	uam::PollGitPortRequests(fixture.app);
	for (const auto& id : ids) UAM_ASSERT(!fixture.app.worktree_operation_chat_ids.contains(id));
	UAM_ASSERT(fixture.app.git_port_requests.empty());
	UAM_ASSERT(fixture.app.worktree_retention_gate.TryAcquireCleanup());
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreeCleanupRefusesReplacedParentContentBeforeFirstValidation)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	AddFinishedWorktreeChild(fixture);
	auto& parent = fixture.app.chats.front();
	parent.messages.push_back({MessageRole::User, "original parent input", "now"});
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, parent));
	AdmitWorktreeFamily(fixture); // Captures the physical revision before the worker candidate can be used.
	auto replacement = parent;
	replacement.messages.front().content = "newer parent input";
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, replacement));
	const auto replacement_revision = ChatRepository::ChatStorageRevision(fixture.app.data_root, parent.id);
	UAM_ASSERT(!uam::GitWorktreeService().DiscardChatChanges(fixture.app, parent).ok);
	UAM_ASSERT_EQ(ChatRepository::ChatStorageRevision(fixture.app.data_root, parent.id), replacement_revision);
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChatPrimaryReadOnly(fixture.app.data_root, parent.id, true)->messages.front().content, std::string("newer parent input"));
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreeOrdinaryLargeParentCleanupPreservesHistory)
{
	if (!GitAvailableForTests()) return;
	for (const bool discard : {false, true})
	{
		PortFixture fixture("patch");
		auto& parent = fixture.app.chats.front();
		parent.messages.push_back({MessageRole::User, std::string(5U * 1024U * 1024U, 'x'), "now"});
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, parent));
		AdmitWorktreeFamily(fixture);
		const auto result = discard ? uam::GitWorktreeService().DiscardChatChanges(fixture.app, parent) : uam::GitWorktreeService().PortChatChanges(fixture.app, parent);
		UAM_ASSERT(result.ok);
		const auto saved = ChatRepository::LoadLocalChatPrimaryReadOnly(fixture.app.data_root, parent.id, true);
		UAM_ASSERT(saved && saved->messages.size() == 1);
		UAM_ASSERT_EQ(saved->messages.front().content, std::string(5U * 1024U * 1024U, 'x'));
	}
}

UAM_TEST(GitWorktreeCleanupScopesOutstandingClaimsToItsFamily)
{
	if (!GitAvailableForTests()) return;
	for (const bool related : {false, true})
	{
		PortFixture fixture("patch");
		AddFinishedWorktreeChild(fixture);
		auto stop = std::make_unique<uam::PendingAcpRemoteStop>();
		stop->chat_id = related ? fixture.app.hidden_agent_chat_ownership.chats.front().id : "unrelated-root";
		fixture.app.pending_acp_remote_stops.push_back(std::move(stop));
		fixture.app.managed_initial_mentions.emplace("unrelated-root", nullptr);
		fixture.app.managed_followups.emplace("unrelated-run", nullptr);
		fixture.app.managed_initial_runtime_owners.emplace("unrelated-run", nullptr);
		std::string error;
		const auto family = uam::ManagedSubagentControlService::CaptureWorktreeFamily(fixture.app, fixture.app.chats.front().id, &error);
		UAM_ASSERT(static_cast<bool>(family) == !related);
		fixture.AssertRetained();
	}
}

UAM_TEST(GitWorktreeCleanupPreservesBoundSummaryOverlays)
{
	if (!GitAvailableForTests()) return;
	for (const bool discard : {false, true})
	{
		PortFixture fixture("patch");
		auto& parent = fixture.app.chats.front();
		// Keep the primary older than the overlay regardless of the wall clock.
		parent.last_opened_at = "2026-11-16T10:00:00.000Z";
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, parent));
		auto overlay = parent;
		overlay.last_opened_at = "2026-11-16T12:00:00.000Z";
		overlay.interaction_at = "2026-11-16T11:59:59.000Z";
		overlay.attention_revision = "newer-summary-attention";
		overlay.attention_source = "completion";
		overlay.settled_at = "2026-11-16T11:00:00.000Z";
		overlay.snoozed_until_ms = 1800000000123;
		UAM_ASSERT(ChatRepository::SaveLastOpenedAt(fixture.app.data_root, overlay, false));
		AdmitWorktreeFamily(fixture);
		const auto candidate = ChatRepository::LoadLocalChatPrimaryReadOnly(fixture.app.data_root, parent.id, true);
		UAM_ASSERT(candidate);
		UAM_ASSERT_EQ(candidate->last_opened_at, overlay.last_opened_at);
		parent = *candidate; // Production worker load keeps primary transcript and validated summary overlays.
		const auto result = discard ? uam::GitWorktreeService().DiscardChatChanges(fixture.app, parent) : uam::GitWorktreeService().PortChatChanges(fixture.app, parent);
		UAM_ASSERT(result.ok);
		const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, parent.id, true);
		UAM_ASSERT(saved);
		UAM_ASSERT_EQ(saved->last_opened_at, overlay.last_opened_at);
		UAM_ASSERT_EQ(saved->interaction_at, overlay.interaction_at);
		UAM_ASSERT_EQ(saved->attention_revision, overlay.attention_revision);
		UAM_ASSERT_EQ(saved->settled_at, overlay.settled_at);
		UAM_ASSERT_EQ(saved->snoozed_until_ms, overlay.snoozed_until_ms);
	}
}

UAM_TEST(GitWorktreeCleanupRefusesWithdrawnOperationAndChangedSummary)
{
	if (!GitAvailableForTests()) return;
	for (int withdrawal = 0; withdrawal != 3; ++withdrawal)
	{
		PortFixture fixture("patch");
		AdmitWorktreeFamily(fixture);
		auto request = std::make_shared<uam::AppState::GitPortRequest>();
		auto lifetime = std::make_shared<int>(1);
		request->handler_lifetime = lifetime;
		request->lifetime_bound = true;
		uam::ManagedSubagentControlService::BindWorktreeFamilyOperation(*fixture.app.worktree_cleanup_family, request);
		std::string error;
		UAM_ASSERT(uam::ManagedSubagentControlService::ValidateWorktreeFamily(*fixture.app.worktree_cleanup_family, &error));
		if (withdrawal == 0) request->cancellation->request_stop();
		if (withdrawal == 1) lifetime.reset();
		if (withdrawal == 2)
		{
			auto overlay = fixture.app.chats.front(); overlay.attention_revision = "later summary";
			UAM_ASSERT(ChatRepository::SaveLastOpenedAt(fixture.app.data_root, overlay));
		}
		const auto original = ChatRepository::ChatStorageRevision(fixture.app.data_root, fixture.app.chats.front().id);
		UAM_ASSERT(!uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()).ok);
		UAM_ASSERT_EQ(ChatRepository::ChatStorageRevision(fixture.app.data_root, fixture.app.chats.front().id), original);
		fixture.AssertRetained();
	}
}

UAM_TEST(GitWorktreeCleanupRefusesSameSizeSameMtimeStorageReplacement)
{
	if (!GitAvailableForTests()) return;
	for (const bool summary : {false, true})
	{
		PortFixture fixture("patch");
		auto& parent = fixture.app.chats.front();
		parent.messages.push_back({MessageRole::User, "UNIQUE_CLEANUP_AAAA", "now"});
		parent.attention_revision = "UNIQUE_OVERLAY_AAAA";
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, parent));
		AdmitWorktreeFamily(fixture);
		const auto path = summary ? AppPaths::UamChatSummaryFilePath(fixture.app.data_root, parent.id) : AppPaths::UamChatFilePath(fixture.app.data_root, parent.id);
		const auto modified = fs::last_write_time(path);
		const auto before = summary ? ChatRepository::ChatSummaryStorageRevision(fixture.app.data_root, parent.id) : ChatRepository::ChatStorageRevision(fixture.app.data_root, parent.id);
		auto replacement = uam::io::ReadTextFile(path);
		const std::string needle = summary ? "UNIQUE_OVERLAY_AAAA" : "UNIQUE_CLEANUP_AAAA";
		const auto position = replacement.find(needle);
		UAM_ASSERT(position != std::string::npos);
		replacement.replace(position + needle.size() - 4, 4, "BBBB");
		UAM_ASSERT(uam::io::WriteTextFile(path, replacement));
		fs::last_write_time(path, modified);
		UAM_ASSERT_EQ(summary ? ChatRepository::ChatSummaryStorageRevision(fixture.app.data_root, parent.id) : ChatRepository::ChatStorageRevision(fixture.app.data_root, parent.id), before);
		UAM_ASSERT(!uam::GitWorktreeService().DiscardChatChanges(fixture.app, parent).ok);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(path), replacement);
		fixture.AssertRetained();
	}
}

UAM_TEST(GitWorktreeCleanupInterruptedGitStagesRetainRetryAuthority)
{
	if (!GitAvailableForTests()) return;
	for (const auto stage : {uam::GitWorktreeCleanupStage::AfterWorktreeRemoval, uam::GitWorktreeCleanupStage::AfterBranchRemoval})
	{
		PortFixture fixture("patch");
		AddFinishedWorktreeChild(fixture);
		AdmitWorktreeFamily(fixture);
		auto request = std::make_shared<uam::AppState::GitPortRequest>();
		uam::ManagedSubagentControlService::BindWorktreeFamilyOperation(*fixture.app.worktree_cleanup_family, request);
		auto& parent = fixture.app.chats.front();
		const auto revision = ChatRepository::ChatStorageRevision(fixture.app.data_root, parent.id);
		const uam::GitWorktreeService service([&](auto observed) { if (observed == stage) request->cancellation->request_stop(); });
		UAM_ASSERT(!service.DiscardChatChanges(fixture.app, parent).ok);
		UAM_ASSERT(!fs::exists(fixture.worktree));
		UAM_ASSERT_EQ(ChatRepository::ChatStorageRevision(fixture.app.data_root, parent.id), revision);
		UAM_ASSERT_EQ(ChatRepository::LoadLocalChatPrimaryReadOnly(fixture.app.data_root, parent.id, true)->workspace_worktree_directory, fixture.worktree.string());
		UAM_ASSERT_EQ(parent.workspace_worktree_directory, fixture.worktree.string());
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "survivor.txt"), "source survivor\n");
		// A fresh, explicitly admitted Discard finishes cleanup even after Git removal already succeeded.
		fixture.app.worktree_operation_chat_ids.clear();
		fixture.app.worktree_cleanup_family.reset();
		AdmitWorktreeFamily(fixture);
		UAM_ASSERT(uam::GitWorktreeService().DiscardChatChanges(fixture.app, parent).ok);
		UAM_ASSERT(parent.workspace_worktree_directory.empty());
		UAM_ASSERT(!RunGitForTest(fixture.source, "show-ref --verify refs/heads/" + fixture.chat_branch));
	}
}

UAM_TEST(GitWorktreeCleanupRemovalFailureCannotSaveOlderMetadata)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	AdmitWorktreeFamily(fixture);
	auto& parent = fixture.app.chats.front();
	auto replacement = parent;
	replacement.messages.push_back({MessageRole::User, "newer saved input survives failed Git", "now"});
	std::optional<std::string> replacement_revision;
	const uam::GitWorktreeService service([&](auto stage)
	{
		if (stage != uam::GitWorktreeCleanupStage::BeforeWorktreeRemoval) return;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, replacement));
		replacement_revision = ChatRepository::ChatStorageRevision(fixture.app.data_root, parent.id);
		UAM_ASSERT(RunGitForTest(fixture.source, "worktree lock " + ShellQuoteForTest(fixture.worktree.string())));
	});
	UAM_ASSERT(!service.DiscardChatChanges(fixture.app, parent).ok);
	UAM_ASSERT(replacement_revision);
	UAM_ASSERT_EQ(ChatRepository::ChatStorageRevision(fixture.app.data_root, parent.id), replacement_revision);
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChatPrimaryReadOnly(fixture.app.data_root, parent.id, true)->messages.back().content, replacement.messages.back().content);
	fixture.AssertRetained();
}

UAM_TEST(GitWorktreeCleanupAcknowledgedCommitReconcilesAfterQueryWithdrawal)
{
	if (!GitAvailableForTests()) return;
	for (const int withdrawal : {0, 1, 2})
	{
		PortFixture fixture("patch");
		AddFinishedWorktreeChild(fixture);
		AdmitWorktreeFamily(fixture);
		auto& parent = fixture.app.chats.front();
		const auto id = parent.id;
		auto request = std::make_shared<uam::AppState::GitPortRequest>();
		auto lifetime = std::make_shared<int>(1);
		request->family_fenced_ids = fixture.app.worktree_cleanup_family->ChatIds();
		request->handler_lifetime = lifetime; request->lifetime_bound = true;
		request->root = fixture.app.data_root; request->incarnation = parent.metadata_incarnation;
		request->workspace = parent.workspace_directory; request->source = parent.workspace_source_directory;
		request->worktree = parent.workspace_worktree_directory; request->branch = parent.workspace_branch_name; request->base = parent.workspace_base_ref;
		request->lease = fixture.app.worktree_retention_gate.TryAcquireMutation();
		request->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Running);
		fixture.app.git_port_requests[id] = request;
		uam::ManagedSubagentControlService::BindWorktreeFamilyOperation(*fixture.app.worktree_cleanup_family, request);
		uam::AppState worker;
		worker.data_root = fixture.app.data_root;
		worker.settings = fixture.app.settings;
		worker.provider_profiles = fixture.app.provider_profiles;
		worker.chats.push_back(parent);
		worker.worktree_cleanup_family = fixture.app.worktree_cleanup_family;
		const uam::GitWorktreeService service([&](auto stage)
		{
			if (stage != uam::GitWorktreeCleanupStage::AfterMetadataPublication) return;
			if (withdrawal == 0) request->cancellation->request_stop();
			if (withdrawal == 1) lifetime.reset();
			if (withdrawal == 2) parent.metadata_incarnation = std::make_shared<const uint8_t>(0);
		});
		UAM_ASSERT(service.DiscardChatChanges(worker, worker.chats.front()).ok);
		UAM_ASSERT(request->cleanup_commit);
		UAM_ASSERT_EQ(parent.workspace_worktree_directory, fixture.worktree.string());
		request->worker_state.store(uam::AppState::GitPortRequest::WorkerState::Finished);
		uam::PollGitPortRequests(fixture.app);
		UAM_ASSERT_EQ(parent.workspace_worktree_directory.empty(), withdrawal != 2);
		UAM_ASSERT_EQ(request->cleanup_completion_owned, withdrawal != 2);
		UAM_ASSERT(fixture.app.git_port_requests.empty());
		UAM_ASSERT(fixture.app.worktree_operation_chat_ids.empty());
		UAM_ASSERT(fixture.app.worktree_retention_gate.TryAcquireCleanup());
		// A late callback cannot apply the receipt to a subsequently replaced conversation.
		parent.metadata_incarnation = std::make_shared<const uint8_t>(0);
		parent.workspace_branch_name = "replacement branch";
		(void)uam::SettleGitWorktreeCleanupRequest(fixture.app, id, request);
		UAM_ASSERT_EQ(parent.workspace_branch_name, "replacement branch");
	}
}

UAM_TEST(GitWorktreeManagedSnapshotInterruptedCleanupRetainsRepositoryForRetry)
{
	if (!GitAvailableForTests()) return;
	for (const bool unborn : {false, true})
	{
		TempDir temporary("uam-snapshot-cleanup-retry");
		const auto source = temporary.root / "source";
		fs::create_directories(source);
		UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "source stays intact\n"));
		if (unborn) UAM_ASSERT(RunGitForTest(source, "init --template="));
		uam::AppState app;
		app.data_root = temporary.root / "data";
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		app.settings.git_snapshot_plain_folders = true;
		app.chats.push_back(ChatDomainService().CreateNewChat("", "codex-cli"));
		auto& chat = app.chats.front(); chat.workspace_directory = source.string();
		// Unborn repositories use automatic snapshot preparation, then publish the fixture association.
		const auto created = uam::GitWorktreeService().PrepareForChat(app, chat,
		    [](const uam::GitWorktreeCreationIntent&, std::string&) { return true; }, {});
		if (!created.ok) uam_test::Fail(created.message.c_str(), __FILE__, __LINE__);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		const auto worktree = fs::path(chat.workspace_worktree_directory);
		const auto repository = fs::path(PortGitOutput(worktree, "rev-parse --path-format=absolute --git-common-dir")).parent_path();
		const auto admit = [&]
		{
			app.worktree_operation_chat_ids.clear();
			app.worktree_cleanup_family.reset();
			std::string error;
			app.worktree_cleanup_family = uam::ManagedSubagentControlService::CaptureWorktreeFamily(app, chat.id, &error);
			UAM_ASSERT(app.worktree_cleanup_family);
			UAM_ASSERT(uam::ManagedSubagentControlService::BindWorktreeFamilyParentRevision(*app.worktree_cleanup_family,
			    *ChatRepository::ChatStorageRevision(app.data_root, chat.id), *ChatRepository::ChatSummaryStorageRevision(app.data_root, chat.id), &error));
		};
		admit();
		auto request = std::make_shared<uam::AppState::GitPortRequest>();
		uam::ManagedSubagentControlService::BindWorktreeFamilyOperation(*app.worktree_cleanup_family, request);
		const uam::GitWorktreeService interrupted([&](auto stage)
		{
			if (stage == uam::GitWorktreeCleanupStage::AfterBranchRemoval) request->cancellation->request_stop();
		});
		UAM_ASSERT(!interrupted.DiscardChatChanges(app, chat).ok);
		UAM_ASSERT(!fs::exists(worktree) && fs::exists(repository));
		UAM_ASSERT(!chat.workspace_worktree_directory.empty());
		admit();
		UAM_ASSERT(uam::GitWorktreeService().Status(app, chat).managed_repository);
		UAM_ASSERT(uam::GitWorktreeService().DiscardChatChanges(app, chat).ok);
		UAM_ASSERT(chat.workspace_worktree_directory.empty());
		UAM_ASSERT(!fs::exists(repository));
		UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "keep.txt"), "source stays intact\n");
		UAM_ASSERT_EQ(fs::exists(source / ".git"), unborn);
	}
}

UAM_TEST(GitWorktreePortSnapshotFallsBackToPatchForMergeAndSquash)
{
	if (!GitAvailableForTests()) return;
	// The snapshot reads SVN ignore rules through this clean stand-in for the marked folder below.
	const ScopedCleanSvnStatus clean_svn;
	// A plain folder under Merge, a folder marked as an SVN working copy under Squash, and a plain folder below an empty
	// .git folder (which snapshots ignore, as Git does): none shares history with its snapshot, so each ports back through
	// the patch path with the one-line notice instead of being refused.
	for (const int variant : {0, 1, 2})
	{
		const bool svn = variant == 1;
		TempDir temporary{variant == 0 ? "uam-snapshot-port-plain" : svn ? "uam-snapshot-port-svn" : "uam-snapshot-port-empty-git"};
		const fs::path source = variant == 2 ? temporary.root / "home" / "source" : temporary.root / "source";
		fs::create_directories(source);
		if (variant == 2) fs::create_directories(temporary.root / "home" / ".git");
		if (svn) UAM_ASSERT(uam::io::WriteTextFile(source / ".svn" / "entries", "svn metadata\n"));
		UAM_ASSERT(uam::io::WriteTextFile(source / "app.txt", "baseline\n"));
		uam::AppState app;
		app.data_root = temporary.root / "data";
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		app.settings.git_enabled = true;
		app.settings.svn_enabled = true;
		app.settings.git_snapshot_plain_folders = true;
		app.settings.git_port_method = svn ? GitPortMethod::Squash : GitPortMethod::Merge;
		app.chats.push_back(ChatDomainService().CreateNewChat("", "codex-cli"));
		ChatSession& chat = app.chats.front();
		chat.workspace_directory = source.string();
		const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chat);
		if (!created.ok) uam_test::Fail(created.message.c_str(), __FILE__, __LINE__);
		UAM_ASSERT(created.status.managed_repository && created.status.is_svn_workspace == svn);
		const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);

		// The commit panel labels the hidden copy and offers SVN reads only for an SVN source.
		const uam::VcsCommitStatus panel = uam::VcsCommitService().Status(app, chat, uam::VcsType::Git, false);
		UAM_ASSERT_EQ(panel.snapshot_source_kind, std::string(svn ? "svn" : "folder"));
		UAM_ASSERT_EQ(uam::paths::NormalizeExistingOrAbsolutePath(uam::paths::PathFromUtf8(panel.snapshot_source_directory)), uam::paths::NormalizeExistingOrAbsolutePath(source));
		UAM_ASSERT_EQ(panel.snapshot_source_capabilities, (svn ? std::vector<std::string>{"history", "update", "originComparison", "openIn"} : std::vector<std::string>{}));

		UAM_ASSERT(uam::io::WriteTextFile(worktree / "app.txt", "committed chat change\n"));
		UAM_ASSERT(RunGitForTest(worktree, "-c user.email=fixture@example.test -c user.name=Fixture commit -am chat"));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "new.txt", "uncommitted chat file\n"));

		// The staged route refuses nothing and changes nothing: it only asks for the patch path.
		std::stop_source never;
		const uam::GitWorktreeOperationResult staged = uam::GitWorktreeService().PortCommittedChanges(app, chat, never.get_token());
		UAM_ASSERT(!staged.ok && staged.requires_patch_port);
		UAM_ASSERT(staged.message.find("Merge and squash require") == std::string::npos);
		UAM_ASSERT(staged.operation_receipt.empty() && !fs::exists(app.data_root / ".worktree-ports"));
		UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "app.txt"), "baseline\n");
		UAM_ASSERT_EQ(chat.workspace_worktree_directory, worktree.string());

		const uam::GitWorktreeOperationResult ported = uam::GitWorktreeService().PortChatChanges(app, chat);
		if (!ported.ok) uam_test::Fail(ported.message.c_str(), __FILE__, __LINE__);
		UAM_ASSERT(ported.message.find(uam::kSnapshotPatchPortNotice) != std::string::npos);
		UAM_ASSERT(ported.port_state.empty() && ported.operation_receipt.empty());
		UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "app.txt"), "committed chat change\n");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "new.txt"), "uncommitted chat file\n");
		UAM_ASSERT(!fs::exists(source / ".git"));
		if (svn) UAM_ASSERT_EQ(uam::io::ReadTextFile(source / ".svn" / "entries"), "svn metadata\n");
		UAM_ASSERT(chat.workspace_worktree_directory.empty() && !fs::exists(worktree));
	}
}

UAM_TEST(GitWorktreeSvnUpdateDeclinesIsolatedChatThatIsNotSvnSnapshot)
{
	if (!GitAvailableForTests()) return;
	// An ordinary Git worktree has no SVN working copy behind it, so an SVN update is declined before any svn runs.
	PortFixture fixture("merge");
	fixture.app.settings.svn_enabled = true;
	const uam::VcsUpdateResult update = uam::VcsCommitService().Update(fixture.app, fixture.app.chats.front(), uam::VcsType::Svn, {});
	UAM_ASSERT(!update.ok);
	UAM_ASSERT_EQ(update.error, std::string("This chat's isolated workspace is not a copy of an SVN working copy."));
	fixture.AssertRetained();
}

namespace
{
	/// A finished v2 child that still holds its run record (issue #1222). `live` keeps the record in this app lifetime's
	/// ledger, with a placeholder live follow-up permission; otherwise it is only in the restart history, as after a restart.
	std::string AddFinishedV2WorktreeChild(PortFixture& fixture, bool live)
	{
		ChatSession& root = fixture.app.chats.front();
		if (root.managed_followup_incarnation.empty())
		{
			root.managed_followup_incarnation = PlatformServicesFactory::Instance().process_service.GenerateUuid();
			UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, root));
		}
		AgentRun run;
		run.id = uam::AgentRunLedger::NewRunId();
		run.root_chat_id = root.id;
		run.transcript_chat_id = "child-v2-" + run.id;
		run.depth = 1;
		run.agent_id = "worker";
		run.definition_snapshot = "PRIVATE-DEFINITION";
		run.task = "Bounded worktree fixture task.";
		run.provider_id = root.provider_id;
		run.model_id = root.model_id;
		run.execution_capability = "uam-prompt-injected";
		run.effective_workspace_access = "write";
		run.status = "completed";
		run.created_at = root.created_at;
		run.updated_at = run.created_at;
		run.finished_at = run.created_at;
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
		turn.principal = {uam::ManagedRunPrincipalKind::UserRoot, root.id, root.managed_followup_incarnation, {}, {}};
		turn.status = uam::ManagedRunTurnStatus::Completed;
		continuation.turns.push_back(turn);
		run.managed_continuation = continuation;
		ChatSession child = ChatDomainService().CreateNewChat("", run.provider_id);
		child.id = run.transcript_chat_id;
		child.agent_run_id = run.id;
		child.model_id = run.model_id;
		child.managed_followup_incarnation = continuation.owner.transcript_birth_id;
		child.execution_host_id = root.execution_host_id;
		child.workspace_directory = fixture.worktree.string();
		child.workspace_source_directory = root.workspace_source_directory;
		child.native_session_id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, child));
		const auto saved_child = ChatRepository::LoadLocalChat(fixture.app.data_root, child.id, true);
		UAM_ASSERT(saved_child);
		fixture.app.hidden_agent_chat_ownership.data_root = fixture.app.data_root;
		fixture.app.hidden_agent_chat_ownership.chats.push_back(*saved_child);
		std::string error;
		UAM_ASSERT(uam::AgentRunLedger::Save(fixture.app.data_root, run, &error));
		if (live)
		{
			fixture.app.agent_runs.push_back(run);
			fixture.app.managed_followup_completed_owners.emplace(run.id, nullptr);
		}
		return run.id;
	}

	bool SavedFollowupRetired(const PortFixture& fixture, const std::string& run_id)
	{
		const auto ledger = uam::AgentRunLedger::LoadAllReadOnly(fixture.app.data_root);
		UAM_ASSERT(ledger.errors.empty());
		const auto run = std::ranges::find(ledger.runs, run_id, &AgentRun::id);
		UAM_ASSERT(run != ledger.runs.end() && run->managed_continuation);
		return run->managed_continuation->followup_retired;
	}
}

UAM_TEST(GitWorktreeRetiresFinishedV2FollowupsThenPortsAndDiscardsPreservingHistory)
{
	// Issue #1222: a finished family whose v2 children still hold run records is cleaned up after one guarded step ends
	// their follow-up; their history stays readable.
	if (!GitAvailableForTests()) return;
	for (const bool discard : {false, true})
		for (const bool live : {true, false})
		{
			PortFixture fixture("patch");
			const bool kept = !discard && live; // A port keeps a worktree with ignored files, whose family is settled all the same.
			if (!discard && !kept) fs::remove(fixture.worktree / "private.txt");
			const auto run_id = AddFinishedV2WorktreeChild(fixture, live);
			const auto child_id = fixture.app.hidden_agent_chat_ownership.chats.front().id;
			if (!live) LoadRestartCatalogue(fixture); // After a restart the record is held only by the restart history.
			std::string error;
			UAM_ASSERT(!uam::ManagedSubagentControlService::CaptureWorktreeFamily(fixture.app, fixture.app.chats.front().id, &error));
			if (!uam::ManagedSubagentControlService::RetireWorktreeFamilyFollowups(fixture.app, fixture.app.chats.front().id, &error))
				uam_test::Fail(error.c_str(), __FILE__, __LINE__);
			UAM_ASSERT(SavedFollowupRetired(fixture, run_id));
			UAM_ASSERT(!fixture.app.managed_followup_completed_owners.contains(run_id));
			if (live) UAM_ASSERT(fixture.app.agent_runs.front().managed_continuation->followup_retired);
			// Retiring again is a no-op that still admits the family.
			UAM_ASSERT(uam::ManagedSubagentControlService::RetireWorktreeFamilyFollowups(fixture.app, fixture.app.chats.front().id, &error));
			AdmitWorktreeFamily(fixture);
			const auto ids = fixture.app.worktree_cleanup_family->ChatIds();
			UAM_ASSERT(std::ranges::find(ids, child_id) != ids.end());
			const auto before = ChatRepository::ChatStorageRevision(fixture.app.data_root, child_id);
			const auto result = discard ? uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()) : uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front());
			if (!result.ok) uam_test::Fail(result.message.c_str(), __FILE__, __LINE__);
			UAM_ASSERT_EQ(fs::exists(fixture.worktree), kept);
			UAM_ASSERT(fixture.app.chats.front().workspace_worktree_directory.empty());
			UAM_ASSERT(before == ChatRepository::ChatStorageRevision(fixture.app.data_root, child_id));
			const auto history = ChatRepository::LoadLocalChat(fixture.app.data_root, child_id, true);
			UAM_ASSERT(history && history->agent_run_id == run_id);
			UAM_ASSERT(SavedFollowupRetired(fixture, run_id));
		}
}

UAM_TEST(GitWorktreeFollowupRetirementRefusesUnsettledFamilyWithoutWriting)
{
	// Active input, runtime, save or recovery state refuses cleanup before any child loses follow-up.
	if (!GitAvailableForTests()) return;
	for (int claim = 0; claim < 5; ++claim)
	{
		PortFixture fixture("patch");
		const auto run_id = AddFinishedV2WorktreeChild(fixture, true);
		auto& child = fixture.app.hidden_agent_chat_ownership.chats.front();
		if (claim == 0) child.acp_queue_held = true;
		if (claim == 1) fixture.app.pending_chat_save_at_by_chat_id[child.id] = 1;
		if (claim == 2) fixture.app.managed_followups.emplace(run_id, nullptr);
		if (claim == 3) fixture.app.agent_runs.front().status = "running";
		if (claim == 4)
		{
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = child.id;
			session->running = true;
			fixture.app.acp_sessions.push_back(std::move(session));
		}
		std::string error;
		UAM_ASSERT(!uam::ManagedSubagentControlService::RetireWorktreeFamilyFollowups(fixture.app, fixture.app.chats.front().id, &error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT(!SavedFollowupRetired(fixture, run_id));
		UAM_ASSERT(fixture.app.managed_followup_completed_owners.contains(run_id));
		UAM_ASSERT(!fixture.app.agent_runs.front().managed_continuation->followup_retired);
		fixture.AssertRetained();
	}
}

UAM_TEST(ManagedFollowupRetiredChildRefusesWithReasonAndStaysRetired)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	const auto run_id = AddFinishedV2WorktreeChild(fixture, true);
	const auto& root_id = fixture.app.chats.front().id;
	UAM_ASSERT(uam::AgentRunScheduler::GetFollowupState(fixture.app, root_id, run_id).code != uam::ManagedFollowupCode::WorkspaceRetired);
	std::string error;
	UAM_ASSERT(uam::ManagedSubagentControlService::RetireWorktreeFamilyFollowups(fixture.app, root_id, &error));
	const auto state = uam::AgentRunScheduler::GetFollowupState(fixture.app, root_id, run_id);
	UAM_ASSERT(!state.can_send && state.code == uam::ManagedFollowupCode::WorkspaceRetired);
	// The ledger never takes the retirement back or appends a turn after it.
	const AgentRun retired = fixture.app.agent_runs.front();
	AgentRun restored = retired;
	restored.managed_continuation->followup_retired = false;
	++restored.managed_continuation->state_revision;
	UAM_ASSERT(!uam::AgentRunLedger::PrepareSave(fixture.app.data_root, retired, restored, &error));
	UAM_ASSERT(SavedFollowupRetired(fixture, run_id));
}

namespace
{
	/// Runs Git in the worktree under a fixture identity.
	void WorktreeGit(const PortFixture& fixture, const std::string& arguments)
	{
		if (!RunGitForTest(fixture.worktree, "-c user.email=fixture@example.test -c user.name=Fixture -c protocol.file.allow=always " + arguments)) throw TestFailure("git " + arguments);
	}

	void SourceCommit(PortFixture& fixture, const std::string& message)
	{
		UAM_ASSERT(RunGitForTest(fixture.source, "add -A"));
		UAM_ASSERT(RunGitForTest(fixture.source, "commit -m " + message));
		fixture.source_head = PortGitOutput(fixture.source, "rev-parse HEAD");
	}

	uam::GitWorktreeOperationResult Port(PortFixture& fixture)
	{
		return uam::GitWorktreeService().PortChatChanges(fixture.app, fixture.app.chats.front());
	}
}

UAM_TEST(GitWorktreePortMergeAndSquashRefuseToReplaceIgnoredSourceFiles)
{
	if (!GitAvailableForTests()) return;
	for (const std::string method : {"merge", "squash"})
	{
		PortFixture fixture(method);
		WorktreeGit(fixture, "add -f private.txt");
		WorktreeGit(fixture, "commit -m private");
		fixture.chat_head = PortGitOutput(fixture.worktree, "rev-parse HEAD");
		const uam::GitWorktreeOperationResult refused = Port(fixture);
		UAM_ASSERT(!refused.ok && refused.operation_receipt.empty() && refused.port_state.empty());
		UAM_ASSERT(refused.message.find("private.txt") != std::string::npos);
		UAM_ASSERT(!fs::exists(fixture.source / "chat.txt"));
		fixture.AssertRetained();
	}
}

UAM_TEST(GitWorktreePortComparesWithTheCommitSharedWithTheSource)
{
	if (!GitAvailableForTests()) return;
	for (const std::string method : {"patch", "merge", "squash"})
	{
		// The chat's branch was moved to a commit older than the one the chat started from.
		PortFixture older(method);
		UAM_ASSERT(uam::io::WriteTextFile(older.source / "later.txt", "newer source work\n"));
		SourceCommit(older, "later");
		older.app.chats.front().workspace_base_ref = older.source_head;
		const uam::GitWorktreeOperationResult ported = Port(older);
		if (!ported.ok) throw TestFailure(method + ": " + ported.message);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(older.source / "later.txt"), "newer source work\n");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(older.source / "chat.txt"), "committed chat change\n");

		// The chat merged a source branch that had renamed and deleted files since the chat started.
		PortFixture merged(method);
		UAM_ASSERT(RunGitForTest(merged.source, "mv survivor.txt moved.txt"));
		UAM_ASSERT(uam::io::WriteTextFile(merged.source / ".gitignore", "private.txt\n# newer\n"));
		SourceCommit(merged, "renamed");
		WorktreeGit(merged, "merge -m catch-up " + merged.source_head);
		UAM_ASSERT(uam::io::WriteTextFile(merged.worktree / "moved.txt", "source survivor\nchat line\n"));
		WorktreeGit(merged, "commit -am edited");
		const uam::GitWorktreeOperationResult caught_up = Port(merged);
		if (!caught_up.ok) throw TestFailure(method + ": " + caught_up.message);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(merged.source / "moved.txt"), "source survivor\nchat line\n");
		UAM_ASSERT(!fs::exists(merged.source / "survivor.txt"));
		UAM_ASSERT_EQ(PortGitOutput(merged.source, "diff --name-only HEAD"), "chat.txt\nmoved.txt");
	}
}

UAM_TEST(GitWorktreePatchPortRefusesNestedRepositoriesAndSubmoduleWork)
{
	if (!GitAvailableForTests()) return;
	enum class Work { NestedRepository, NestedRepositoryOnly, NestedRepositoryInTrackedFolder, Edit, Commit, FileWithoutCheckout, None };
	for (const Work work : {Work::NestedRepository, Work::NestedRepositoryOnly, Work::NestedRepositoryInTrackedFolder, Work::Edit, Work::Commit, Work::FileWithoutCheckout, Work::None})
	{
		PortFixture fixture("patch");
		const fs::path module = fixture.temporary.root / "module";
		const auto repository = [](const fs::path& path)
		{
			UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(path.string())));
			UAM_ASSERT(uam::io::WriteTextFile(path / "lib.txt", "v1\n"));
			UAM_ASSERT(RunGitForTest(path, "add lib.txt"));
			UAM_ASSERT(RunGitForTest(path, "-c user.email=fixture@example.test -c user.name=Fixture commit -m lib"));
		};
		repository(module);
		UAM_ASSERT(RunGitForTest(fixture.source, "-c protocol.file.allow=always submodule add " + ShellQuoteForTest(module.string()) + " module"));
		// A person can hide submodule changes from Git's own status and diff.
		UAM_ASSERT(RunGitForTest(fixture.source, "config diff.ignoreSubmodules all"));
		UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "tools" / "lib.txt", "v1\n"));
		SourceCommit(fixture, "submodule");
		if (work == Work::NestedRepositoryOnly) WorktreeGit(fixture, "reset --hard " + fixture.source_head);
		else WorktreeGit(fixture, "merge -m catch-up " + fixture.source_head);
		if (work != Work::FileWithoutCheckout) WorktreeGit(fixture, "submodule update --init");
		fixture.chat_head = PortGitOutput(fixture.worktree, "rev-parse HEAD");
		fs::remove(fixture.worktree / "private.txt");

		std::string named = "module";
		if (work == Work::NestedRepository || work == Work::NestedRepositoryOnly) { repository(fixture.worktree / "experiment"); named = "experiment"; }
		if (work == Work::NestedRepositoryInTrackedFolder) { repository(fixture.worktree / "tools"); named = "tools"; }
		if (work == Work::FileWithoutCheckout) UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "module" / "lib.txt", "chat file\n"));
		if (work == Work::Edit || work == Work::Commit) UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "module" / "lib.txt", "chat edit\n"));
		if (work == Work::Commit) UAM_ASSERT(RunGitForTest(fixture.worktree / "module", "-c user.email=fixture@example.test -c user.name=Fixture commit -am edit"));

		const uam::GitWorktreeOperationResult result = Port(fixture);
		if (work == Work::None || work == Work::FileWithoutCheckout)
		{
			// Git reports no change in the submodule, so the port works; its folder can still hold files or branches of its own.
			if (!result.ok) throw TestFailure(result.message);
			UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "chat.txt"), "committed chat change\n");
			UAM_ASSERT(result.message.find("module") != std::string::npos);
			UAM_ASSERT(fs::exists(fixture.worktree / "module" / "lib.txt"));
			continue;
		}
		if (result.ok) throw TestFailure("ported without " + named);
		UAM_ASSERT(result.message.find(named) != std::string::npos);
		UAM_ASSERT_EQ(PortGitOutput(fixture.worktree, "rev-parse HEAD"), fixture.chat_head);
		UAM_ASSERT_EQ(fixture.app.chats.front().workspace_worktree_directory, fixture.worktree.string());
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.worktree / named / "lib.txt"), named == "module" ? "chat edit\n" : "v1\n");
		UAM_ASSERT(PortGitOutput(fixture.worktree, "diff --cached --name-only --ignore-submodules=none").empty());
		UAM_ASSERT(PortGitOutput(fixture.source, "status --porcelain").empty());
	}
}

UAM_TEST(GitWorktreePatchPortKeepsCommitsOnlyTheChatBranchHolds)
{
	if (!GitAvailableForTests()) return;
	for (const bool own_branch : {true, false})
	{
		PortFixture fixture("patch");
		fs::remove(fixture.worktree / "private.txt");
		WorktreeGit(fixture, "switch -c other " + fixture.source_head);
		// A branch the chat was switched to in UAM is not removed with the worktree, so it keeps nothing on disk.
		if (!own_branch)
		{
			UAM_ASSERT(RunGitForTest(fixture.source, "branch -f survivor " + fixture.chat_head));
			fixture.app.chats.front().workspace_branch_name = "survivor";
		}
		const std::string branch = fixture.app.chats.front().workspace_branch_name;
		UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "other.txt", "other work\n"));
		const uam::GitWorktreeOperationResult ported = Port(fixture);
		if (!ported.ok) throw TestFailure(ported.message);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "other.txt"), "other work\n");
		UAM_ASSERT_EQ(ported.message.find("branch " + branch) != std::string::npos, own_branch);
		UAM_ASSERT_EQ(fs::exists(fixture.worktree), own_branch);
		UAM_ASSERT_EQ(PortGitOutput(fixture.source, "rev-parse refs/heads/" + branch), fixture.chat_head);
	}
}

UAM_TEST(GitWorktreePatchPortIgnoresPersonalDiffSettings)
{
	if (!GitAvailableForTests()) return;
	for (const std::string setting : {"diff.noprefix true", "diff.mnemonicPrefix true", "color.ui always"})
	{
		PortFixture fixture("patch");
		UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "index.txt", "same\n"));
		UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "src" / "index.txt", "same\n"));
		SourceCommit(fixture, "same-name");
		WorktreeGit(fixture, "merge -m catch-up " + fixture.source_head);
		UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "src" / "index.txt", "changed\n"));
		UAM_ASSERT(RunGitForTest(fixture.source, "config " + setting));
		const uam::GitWorktreeOperationResult ported = Port(fixture);
		if (!ported.ok) throw TestFailure(setting + ": " + ported.message);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "src" / "index.txt"), "changed\n");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "index.txt"), "same\n");
	}
}

UAM_TEST(GitWorktreePatchPortRefusesIgnoredFilesInItsWay)
{
	if (!GitAvailableForTests()) return;
	for (const std::string blocked : {"private.txt", "folder/private.txt"})
	{
		PortFixture fixture("patch");
		UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "folder" / "a.txt", "tracked\n"));
		SourceCommit(fixture, "folder");
		WorktreeGit(fixture, "merge -m catch-up " + fixture.source_head);
		fs::remove(fixture.worktree / "private.txt");
		if (blocked == "private.txt") UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "private.txt" / "a.txt", "chat\n"));
		else
		{
			fs::remove_all(fixture.worktree / "folder");
			UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "folder", "chat\n"));
		}
		WorktreeGit(fixture, "add -A -f");
		WorktreeGit(fixture, "commit -m swapped");
		UAM_ASSERT(uam::io::WriteTextFile(fixture.source / blocked, "my only copy\n"));
		const uam::GitWorktreeOperationResult refused = Port(fixture);
		if (refused.ok || refused.message.find(blocked) == std::string::npos) throw TestFailure(blocked + ": " + refused.message);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / blocked), "my only copy\n");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "folder" / "a.txt"), "tracked\n");
		UAM_ASSERT(PortGitOutput(fixture.source, "status --porcelain").empty());
		UAM_ASSERT(fs::exists(fixture.worktree));
	}
}

UAM_TEST(GitWorktreePatchPortKeepsAWorktreeWithIgnoredFiles)
{
	if (!GitAvailableForTests()) return;
	enum class Case { Changed, Unchanged, SameAsSource };
	for (const Case kind : {Case::Changed, Case::Unchanged, Case::SameAsSource})
	{
		PortFixture fixture("patch");
		ChatSession& chat = fixture.app.chats.front();
		if (kind == Case::Unchanged) WorktreeGit(fixture, "reset --hard " + fixture.source_head);
		if (kind == Case::SameAsSource) fs::copy_file(fixture.source / "private.txt", fixture.worktree / "private.txt", fs::copy_options::overwrite_existing);
		const uam::GitWorktreeOperationResult ported = Port(fixture);
		if (!ported.ok) throw TestFailure(ported.message);
		UAM_ASSERT_EQ(fs::exists(fixture.source / "chat.txt"), kind != Case::Unchanged);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "private.txt"), "source private survivor\n");
		UAM_ASSERT(chat.workspace_worktree_directory.empty());
		UAM_ASSERT_EQ(fs::exists(fixture.worktree), kind != Case::SameAsSource);
		if (kind == Case::SameAsSource) continue;
		UAM_ASSERT(ported.message.find("private.txt") != std::string::npos && ported.message.find(uam::paths::PortablePathString(fixture.worktree)) != std::string::npos);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.worktree / "private.txt"), "worktree survivor\n");
		UAM_ASSERT(RunGitForTest(fixture.worktree, "status"));
		// The chat can be isolated again beside the kept worktree.
		const uam::GitWorktreeOperationResult again = uam::GitWorktreeService().CreateForChat(fixture.app, chat);
		if (!again.ok) throw TestFailure(again.message);
		UAM_ASSERT(chat.workspace_worktree_directory != fixture.worktree.string());
	}
}

UAM_TEST(GitWorktreePortRefusesAnUnfinishedGitOperation)
{
	if (!GitAvailableForTests()) return;
	// The merges that keep the chat's own files leave no change behind, only the open merge itself.
	for (const auto& [method, operation] : std::initializer_list<std::pair<std::string, std::string>>{{"patch", "merge side"}, {"patch", "rebase side"}, {"patch", "cherry-pick side"},
	         {"patch", "stash pop"}, {"patch", "merge -s ours --no-commit side"}, {"squash", "merge -s ours --no-commit side"}})
	{
		PortFixture fixture(method);
		const bool stash = operation == "stash pop", conflicts = operation.find("ours") == std::string::npos;
		fs::remove(fixture.worktree / "private.txt");
		WorktreeGit(fixture, "switch -c side " + fixture.source_head);
		UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "chat.txt", "the other side\n"));
		WorktreeGit(fixture, "add chat.txt");
		WorktreeGit(fixture, stash ? "stash" : "commit -m side");
		WorktreeGit(fixture, "switch " + fixture.chat_branch);
		UAM_ASSERT_EQ(RunGitForTest(fixture.worktree, "-c user.email=fixture@example.test -c user.name=Fixture " + operation), !conflicts);
		const std::string unmerged = PortGitOutput(fixture.worktree, "ls-files --unmerged"), status = PortGitOutput(fixture.worktree, "status");
		UAM_ASSERT_EQ(unmerged.empty(), !conflicts);

		const uam::GitWorktreeOperationResult refused = Port(fixture);
		if (refused.ok || refused.message.find(uam::paths::PortablePathString(fixture.worktree)) == std::string::npos) throw TestFailure(method + ", " + operation + ": " + refused.message);
		UAM_ASSERT(!fs::exists(fixture.source / "chat.txt") && PortGitOutput(fixture.source, "status --porcelain").empty());
		UAM_ASSERT_EQ(fixture.app.chats.front().workspace_worktree_directory, fixture.worktree.string());
		UAM_ASSERT_EQ(PortGitOutput(fixture.worktree, "ls-files --unmerged"), unmerged);
		UAM_ASSERT_EQ(PortGitOutput(fixture.worktree, "status"), status);

		WorktreeGit(fixture, stash ? "reset --hard" : operation.substr(0, operation.find(' ')) + " --abort");
		const uam::GitWorktreeOperationResult ported = Port(fixture);
		if (!ported.ok) throw TestFailure(method + ", " + operation + ": " + ported.message);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "chat.txt"), "committed chat change\n");
	}
}

UAM_TEST(GitWorktreePatchPortNamesEditsGitWasToldToOverlook)
{
	if (!GitAvailableForTests()) return;
	for (const bool changed : {true, false})
	{
		PortFixture fixture("patch");
		for (const char* name : {"assumed.txt", "gone.txt", "skipped caf\xC3\xA9.txt", "same.txt", "untouched.txt"})
			UAM_ASSERT(uam::io::WriteTextFile(fixture.source / uam::paths::PathFromUtf8(name), "tracked\n"));
		SourceCommit(fixture, "files");
		WorktreeGit(fixture, "merge -m catch-up " + fixture.source_head);
		fs::remove(fixture.worktree / "private.txt");
		const fs::path skipped = fixture.worktree / uam::paths::PathFromUtf8("skipped caf\xC3\xA9.txt");
		WorktreeGit(fixture, "update-index --assume-unchanged assumed.txt gone.txt same.txt untouched.txt");
		// The user's folder already has this edit, so nothing is lost with the worktree.
		for (const fs::path& folder : {fixture.source, fixture.worktree}) UAM_ASSERT(uam::io::WriteTextFile(folder / "same.txt", "the same edit\n"));
		SourceCommit(fixture, "same");
		WorktreeGit(fixture, "update-index --skip-worktree " + ShellQuoteForTest(uam::paths::Utf8PathString(skipped.filename())));
		if (changed)
		{
			UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "assumed.txt", "only here\n"));
			UAM_ASSERT(uam::io::WriteTextFile(skipped, "only here too\n"));
			fs::remove(fixture.worktree / "gone.txt");
		}
		const uam::GitWorktreeOperationResult ported = Port(fixture);
		if (!ported.ok) throw TestFailure(ported.message);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "chat.txt"), "committed chat change\n");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "assumed.txt"), "tracked\n");
		if (fs::exists(fixture.worktree) != changed) throw TestFailure(ported.message);
		if (!changed) continue;
		for (const char* name : {"assumed.txt", "gone.txt", "skipped caf\xC3\xA9.txt"}) UAM_ASSERT(ported.message.find(name) != std::string::npos);
		UAM_ASSERT(ported.message.find("same.txt") == std::string::npos && ported.message.find("untouched.txt") == std::string::npos);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.worktree / "assumed.txt"), "only here\n");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(skipped), "only here too\n");
		// The files keep their marks.
		UAM_ASSERT(PortGitOutput(fixture.worktree, "status --porcelain").empty());
	}
}

UAM_TEST(GitWorktreeSnapshotPortKeepsAWorktreeWithIgnoredFiles)
{
	if (!GitAvailableForTests()) return;
	TempDir temporary("uam-snapshot-port-ignored");
	const fs::path source = temporary.root / "source";
	UAM_ASSERT(uam::io::WriteTextFile(source / ".gitignore", "*.env\n"));
	const std::string accented = "caf\xC3\xA9.txt";
	UAM_ASSERT(uam::io::WriteTextFile(source / uam::paths::PathFromUtf8(accented), "baseline\n"));
	uam::AppState app;
	app.data_root = temporary.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.settings.git_enabled = true;
	app.settings.git_snapshot_plain_folders = true;
	app.chats.push_back(ChatDomainService().CreateNewChat("", "codex-cli"));
	ChatSession& chat = app.chats.front();
	chat.workspace_directory = source.string();
	const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chat);
	if (!created.ok) throw TestFailure(created.message);
	const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / uam::paths::PathFromUtf8(accented), "chat change\n"));
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "local.env", "only here\n"));

	// A changed source file is refused whatever its name, before anything is written.
	UAM_ASSERT(uam::io::WriteTextFile(source / uam::paths::PathFromUtf8(accented), "source change\n"));
	const uam::GitWorktreeOperationResult conflicted = uam::GitWorktreeService().PortChatChanges(app, chat);
	UAM_ASSERT(!conflicted.ok && conflicted.message.find("Source changed after the isolation baseline at " + accented) != std::string::npos);
	UAM_ASSERT(uam::io::WriteTextFile(source / uam::paths::PathFromUtf8(accented), "baseline\n"));

	// So is a file made in the source where the chat has a folder.
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "logs" / "a.txt", "chat log\n"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "logs", "my log\n"));
	const uam::GitWorktreeOperationResult blocked = uam::GitWorktreeService().PortChatChanges(app, chat);
	UAM_ASSERT(!blocked.ok && blocked.message.find("in the way of the chat's changes: logs.") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(source / uam::paths::PathFromUtf8(accented)), "baseline\n");
	fs::remove(source / "logs");

	// The snapshot's repository holds every branch of the chat, so commits outside the ported one keep it too.
	const std::string identity = "-c user.email=fixture@example.test -c user.name=Fixture ";
	// The one that only holds the snapshot itself does not count, even once the chat has rewritten that commit.
	UAM_ASSERT(RunGitForTest(worktree, identity + "commit --amend --allow-empty -m amended"));
	UAM_ASSERT(RunGitForTest(worktree, "branch aside"));
	UAM_ASSERT(RunGitForTest(worktree, "switch aside"));
	UAM_ASSERT(RunGitForTest(worktree, identity + "commit --allow-empty -m aside"));
	UAM_ASSERT(RunGitForTest(worktree, "switch " + chat.workspace_branch_name));

	const uam::GitWorktreeOperationResult ported = uam::GitWorktreeService().PortChatChanges(app, chat);
	if (!ported.ok) throw TestFailure(ported.message);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(source / uam::paths::PathFromUtf8(accented)), "chat change\n");
	UAM_ASSERT(ported.message.find("local.env") != std::string::npos && ported.message.find("branch aside") != std::string::npos && ported.message.find("branch ma") == std::string::npos);
	UAM_ASSERT(RunGitForTest(worktree, "rev-parse --verify refs/heads/aside"));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(worktree / "local.env"), "only here\n");
	// The kept worktree still works in Git, and the chat can take a new snapshot.
	UAM_ASSERT(RunGitForTest(worktree, "log -1"));
	const uam::GitWorktreeOperationResult again = uam::GitWorktreeService().CreateForChat(app, chat);
	if (!again.ok) throw TestFailure(again.message);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(worktree / "local.env"), "only here\n");
}

UAM_TEST(GitWorktreePatchPortIgnoresTheUsersOwnGitSettings)
{
	if (!GitAvailableForTests()) return;
	for (const std::string setting : {"diff.noprefix=true", "diff.mnemonicPrefix=true", "diff.srcPrefix=old/", "color.ui=always", "color.diff=always", "diff.submodule=log", "diff.context=0",
	         "diff.interHunkContext=9", "apply.whitespace=fix", "apply.whitespace=error", "apply.ignoreWhitespace=change", "status.showUntrackedFiles=no"})
		for (const bool snapshot : {false, true})
		{
			TempDir temporary("uam-port-settings");
			const fs::path source = temporary.root / "source";
			UAM_ASSERT(uam::io::WriteTextFile(source / "lines.txt", "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\nnine\nten\n"));
			if (!snapshot)
			{
				UAM_ASSERT(RunGitForTest(source, "init"));
				UAM_ASSERT(RunGitForTest(source, "config core.autocrlf false"));
				UAM_ASSERT(RunGitForTest(source, "add ."));
				UAM_ASSERT(RunGitForTest(source, "-c user.email=fixture@example.test -c user.name=Fixture commit -m baseline"));
			}
			uam::AppState app;
			app.data_root = temporary.root / "data";
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			app.settings.git_snapshot_plain_folders = true;
			app.chats.push_back(ChatDomainService().CreateNewChat("", "codex-cli"));
			ChatSession& chat = app.chats.front();
			chat.workspace_directory = source.string();
			const ScopedEnvVar user_setting("GIT_CONFIG_PARAMETERS", "'" + setting + "'");
			const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chat);
			if (!created.ok) throw TestFailure(setting + ": " + created.message);
			const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
			const std::string edited = "one\nchanged \ttwo  \nthree\nfour\nfive\nsix\nseven\neight\nadded  \nnine\nten\n";
			UAM_ASSERT(uam::io::WriteTextFile(worktree / "lines.txt", edited));
			UAM_ASSERT(uam::io::WriteTextFile(worktree / "new.txt", "untracked  \n"));
			const uam::GitWorktreeOperationResult ported = uam::GitWorktreeService().PortChatChanges(app, chat);
			if (!ported.ok) throw TestFailure(setting + (snapshot ? " (snapshot): " : ": ") + ported.message);
			UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "lines.txt"), edited);
			UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "new.txt"), "untracked  \n");
			UAM_ASSERT(!fs::exists(worktree));
		}
}

UAM_TEST(GitWorktreePatchPortCarriesMoreThanUamCanCapture)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	fs::remove(fixture.worktree / "private.txt");
	std::string large;
	while (large.size() < 6U * 1024U * 1024U) large += "line " + std::to_string(large.size()) + " of a generated file\n";
	UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "large.txt", large));
	const uam::GitWorktreeOperationResult ported = Port(fixture);
	if (!ported.ok) throw TestFailure(ported.message.substr(0, 400));
	UAM_ASSERT(uam::io::ReadTextFile(fixture.source / "large.txt") == large);
	UAM_ASSERT(fs::exists(ported.patch_path));
}

UAM_TEST(GitWorktreePatchPortFailureLeavesTheWorktreeUnstaged)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "new.txt", "new\n"));
	UAM_ASSERT(uam::io::WriteTextFile(fixture.app.data_root / "worktrees" / "patches", "in the way of the patch folder"));
	const uam::GitWorktreeOperationResult failed = Port(fixture);
	UAM_ASSERT(!failed.ok && failed.message == "Failed to write patch file.");
	UAM_ASSERT_EQ(PortGitOutput(fixture.worktree, "status --porcelain"), "?? new.txt");
	fixture.AssertRetained();
}

#if !defined(_WIN32)
UAM_TEST(GitWorktreePatchPortKeepsTheWorktreeWhenThePatchIsCutOff)
{
	if (!GitAvailableForTests()) return;
	PortFixture fixture("patch");
	fs::remove(fixture.worktree / "private.txt"); // Nothing else may be the reason the worktree stays.
	std::string large;
	while (large.size() < 256U * 1024U) large += "a line that packs well, so only the patch is large\n";
	UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "large.txt", large));
	// A patch cut off where the last file starts is still a valid patch, so only the failed write can refuse the port.
	UAM_ASSERT(RunGitForTest(fixture.worktree, "add large.txt"));
	const std::size_t cut = PortGitOutput(fixture.worktree, "diff --binary --no-color --cached " + fixture.source_head).size() + 1;
	UAM_ASSERT(RunGitForTest(fixture.worktree, "reset"));
	UAM_ASSERT(cut > large.size());
	UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "last.txt", "only here\n"));
	uam::GitWorktreeOperationResult refused;
	{
		const ScopedEnvVar untranslated("LC_ALL", "C");
		// The size limit stops a write the way a full disk does: the first part is kept and the rest fails.
		struct FileSizeLimit
		{
			rlimit previous{};
			void (*previous_handler)(int) = SIG_DFL;
			explicit FileSizeLimit(std::size_t bytes)
			{
				UAM_ASSERT(getrlimit(RLIMIT_FSIZE, &previous) == 0);
				previous_handler = std::signal(SIGXFSZ, SIG_IGN);
				rlimit small = previous;
				small.rlim_cur = static_cast<rlim_t>(bytes);
				UAM_ASSERT(setrlimit(RLIMIT_FSIZE, &small) == 0);
			}
			~FileSizeLimit() { (void)setrlimit(RLIMIT_FSIZE, &previous); std::signal(SIGXFSZ, previous_handler); }
		} limit(cut);
		refused = Port(fixture);
	}
	if (refused.ok) throw TestFailure("ported an incomplete patch: " + refused.message);
	UAM_ASSERT(refused.message.find("standard output") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.worktree / "last.txt"), "only here\n");
	UAM_ASSERT_EQ(PortGitOutput(fixture.worktree, "status --porcelain"), "?? large.txt\n?? last.txt");
	UAM_ASSERT_EQ(PortGitOutput(fixture.source, "rev-parse refs/heads/" + fixture.chat_branch), fixture.chat_head);
	UAM_ASSERT(!fs::exists(fixture.source / "chat.txt") && !fs::exists(fixture.source / "large.txt"));
	UAM_ASSERT(fs::is_empty(fixture.app.data_root / "worktrees" / "patches"));

	// With room again, the same port finishes.
	const uam::GitWorktreeOperationResult ported = Port(fixture);
	if (!ported.ok) throw TestFailure(ported.message);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "last.txt"), "only here\n");
	UAM_ASSERT(uam::io::ReadTextFile(fixture.source / "large.txt") == large);
}
#endif

UAM_TEST(GitWorktreePatchPortWritesToADataFolderWithShellCharacters)
{
	if (!GitAvailableForTests()) return;
	TempDir temporary("uam-port-shell");
	const fs::path source = temporary.root / "source";
	UAM_ASSERT(uam::io::WriteTextFile(source / "file.txt", "baseline\n"));
	UAM_ASSERT(RunGitForTest(source, "init"));
	UAM_ASSERT(RunGitForTest(source, "add ."));
	UAM_ASSERT(RunGitForTest(source, "-c user.email=fixture@example.test -c user.name=Fixture commit -m baseline"));
	uam::AppState app;
	// The patch path is a shell redirect target: spaces, quotes, `&`, `$`, a cmd.exe variable and non-ASCII text stay literal.
	app.data_root = temporary.root / uam::paths::PathFromUtf8("d\xC3\xA4ta & $HOME %OS% 100% user's");
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.chats.push_back(ChatDomainService().CreateNewChat("", "codex-cli"));
	ChatSession& chat = app.chats.front();
	chat.workspace_directory = source.string();
	const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chat);
	if (!created.ok) throw TestFailure(created.message);
	const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "new.txt", "chat change\n"));
	const uam::GitWorktreeOperationResult ported = uam::GitWorktreeService().PortChatChanges(app, chat);
	if (!ported.ok) throw TestFailure(ported.message);
	UAM_ASSERT(ported.patch_path.parent_path() == uam::paths::AbsolutePathNoThrow(app.data_root / "worktrees" / "patches") && fs::file_size(ported.patch_path) > 0);
	UAM_ASSERT(uam::io::ReadTextFile(ported.patch_path).starts_with("diff --git a/new.txt b/new.txt"));
	UAM_ASSERT_EQ(uam::strings::Trim(uam::io::ReadTextFile(source / "new.txt")), "chat change");
	UAM_ASSERT(!fs::exists(worktree));
}

UAM_TEST(GitWorktreeStagedPortNamesFilesThatWereNeverCommitted)
{
	if (!GitAvailableForTests()) return;
	for (const std::string method : {"merge", "squash"})
	{
		PortFixture fixture(method);
		// Attachment copies are chat input and ignored files are never ported, so neither refuses the port.
		UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / ".UAM" / "attachments" / "chat" / "notes.txt", "input\n"));
		UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "folder" / "new file.txt", "only here\n"));
		const ScopedEnvVar hidden("GIT_CONFIG_PARAMETERS", "'status.showUntrackedFiles=no' 'merge.ff=false' 'merge.verifySignatures=true'");
		const uam::GitWorktreeOperationResult refused = Port(fixture);
		if (refused.ok || refused.message.find("folder/new file.txt.") == std::string::npos || refused.message.find("notes.txt") != std::string::npos) throw TestFailure(method + ": " + refused.message);
		UAM_ASSERT(refused.port_state.empty() && refused.operation_receipt.empty());
		UAM_ASSERT(!fs::exists(fixture.source / "chat.txt"));
		fixture.AssertRetained();

		fs::remove_all(fixture.worktree / "folder");
		const uam::GitWorktreeOperationResult staged = Port(fixture);
		if (!staged.ok || staged.port_state != "staged") throw TestFailure(method + ": " + staged.message);
	}
}

UAM_TEST(GitWorktreeStagedPortSaysWhenNothingWasCommitted)
{
	if (!GitAvailableForTests()) return;
	for (const std::string method : {"merge", "squash"})
		for (const bool copied : {false, true})
		{
			PortFixture fixture(method);
			if (!copied) WorktreeGit(fixture, "reset --hard " + fixture.source_head);
			else
			{
				// The source already has the same content under a commit of its own, so only a merge has history left to record.
				UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "chat.txt", "committed chat change\n"));
				SourceCommit(fixture, "copied");
			}
			const uam::GitWorktreeOperationResult ported = Port(fixture);
			const bool merging = method == "merge" && copied;
			UAM_ASSERT(ported.ok);
			if ((ported.message.find("no committed changes to port") == std::string::npos) != merging) throw TestFailure(method + ": " + ported.message);
			UAM_ASSERT_EQ(RunGitForTest(fixture.source, "rev-parse --verify --quiet MERGE_HEAD"), merging);
			UAM_ASSERT(PortGitOutput(fixture.source, "status --porcelain").empty());
			UAM_ASSERT(fs::exists(fixture.worktree));
		}
}

UAM_TEST(GitWorktreeDiscardFinishesAfterGitForgotTheWorktree)
{
	if (!GitAvailableForTests()) return;
	enum class Left { RecordGone, MarkerGone, OtherRepository, NewRepository };
	for (const Left left : {Left::RecordGone, Left::MarkerGone, Left::OtherRepository, Left::NewRepository})
	{
		PortFixture fixture("patch");
		const fs::path admin = uam::paths::PathFromUtf8(PortGitOutput(fixture.worktree, "rev-parse --absolute-git-dir"));
		// Git leaves this behind when one file could not be deleted: a folder with some files and no record of it.
		if (left == Left::RecordGone) fs::remove_all(admin);
		// And this when it is stopped part way.
		if (left == Left::MarkerGone) fs::remove(fixture.worktree / ".git");
		if (left == Left::OtherRepository)
		{
			UAM_ASSERT(RunGitForTest(fixture.temporary.root, "clone source other"));
			fs::remove_all(admin);
			fs::remove_all(fixture.worktree);
			UAM_ASSERT(RunGitForTest(fixture.temporary.root / "other", "worktree add " + ShellQuoteForTest(fixture.worktree.string())));
			UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "private.txt", "worktree survivor\n"));
		}
		if (left == Left::NewRepository)
		{
			fs::remove_all(admin);
			fs::remove(fixture.worktree / ".git");
			UAM_ASSERT(RunGitForTest(fixture.worktree, "init"));
		}
		// The user's own worktree on a disk that is not connected must keep its record.
		UAM_ASSERT(RunGitForTest(fixture.source, "worktree add " + ShellQuoteForTest((fixture.temporary.root / "mine").string()) + " survivor"));
		fs::rename(fixture.temporary.root / "mine", fixture.temporary.root / "unplugged");
		const uam::GitWorktreeOperationResult discarded = uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front());
		UAM_ASSERT(PortGitOutput(fixture.source, "worktree list --porcelain").find("refs/heads/survivor") != std::string::npos);
		if (left == Left::OtherRepository || left == Left::NewRepository)
		{
			UAM_ASSERT(!discarded.ok);
			UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.worktree / "private.txt"), "worktree survivor\n");
			UAM_ASSERT(!fixture.app.chats.front().workspace_worktree_directory.empty());
			continue;
		}
		if (!discarded.ok) throw TestFailure(discarded.message);
		UAM_ASSERT(!fs::exists(fixture.worktree));
		UAM_ASSERT(fixture.app.chats.front().workspace_worktree_directory.empty());
		UAM_ASSERT(!RunGitForTest(fixture.source, "show-ref --verify refs/heads/" + fixture.chat_branch));
		UAM_ASSERT(PortGitOutput(fixture.source, "worktree list --porcelain").find(fixture.chat_branch) == std::string::npos);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "private.txt"), "source private survivor\n");
	}
}

#if !defined(_WIN32)
UAM_TEST(GitWorktreeDiscardRetryFinishesOnceAFileCanBeDeleted)
{
	if (!GitAvailableForTests() || geteuid() == 0) return; // Root deletes from any folder.
	PortFixture fixture("patch");
	const fs::path locked = fixture.worktree / "zz-locked";
	UAM_ASSERT(uam::io::WriteTextFile(locked / "file.txt", "open elsewhere\n"));
	fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_exec);
	const uam::GitWorktreeOperationResult failed = uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front());
	UAM_ASSERT(!failed.ok && fs::exists(locked / "file.txt"));
	UAM_ASSERT(failed.message.find("retry Discard") != std::string::npos);
	UAM_ASSERT(!fixture.app.chats.front().workspace_worktree_directory.empty());
	fs::permissions(locked, fs::perms::owner_all);
	const uam::GitWorktreeOperationResult finished = uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front());
	if (!finished.ok) throw TestFailure(finished.message);
	UAM_ASSERT(!fs::exists(fixture.worktree) && fixture.app.chats.front().workspace_worktree_directory.empty());
}
#endif
