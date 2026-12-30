#include "test_harness.h"
#include "app/worktree_launch_preparation_service.h"
#include "app/svn_git_mirror_service.h"
#include "app/svn_history.h"
#include "app/uam_control_service.h"
#include "app/vcs_commit_service.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/platform/background_thread_priority.h"

using namespace uam_test;

namespace
{
	// Holds each finished worker's captures alive past result publication, so a lease released only at thread exit fails deterministically (#647).
	struct DelayedWorkerThreadExit
	{
		DelayedWorkerThreadExit() { uam::platform::g_background_thread_exit_delay_ms_for_tests.store(1000); }
		~DelayedWorkerThreadExit() { uam::platform::g_background_thread_exit_delay_ms_for_tests.store(0); }
		DelayedWorkerThreadExit(const DelayedWorkerThreadExit&) = delete;
		DelayedWorkerThreadExit& operator=(const DelayedWorkerThreadExit&) = delete;
	};

	struct LaunchFixture
	{
		TempDir temporary{"uam-async-worktree-launch"};
		uam::AppState app;
		fs::path repository = temporary.root / "repo";
		fs::path foreign = temporary.root / "foreign";

		LaunchFixture()
		{
			fs::create_directories(repository);
			UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repository.string())));
			UAM_ASSERT(RunGitForTest(repository, "config user.email uam@example.test"));
			UAM_ASSERT(RunGitForTest(repository, "config user.name UAM"));
			UAM_ASSERT(uam::io::WriteTextFile(repository / "source.txt", "source survivor\n"));
			UAM_ASSERT(RunGitForTest(repository, "add source.txt"));
			UAM_ASSERT(RunGitForTest(repository, "commit -m base"));
			UAM_ASSERT(RunGitForTest(repository, "worktree add -b foreign-branch " + ShellQuoteForTest(foreign.string())));
			UAM_ASSERT(uam::io::WriteTextFile(foreign / "private.txt", "foreign survivor\n"));
			app.data_root = temporary.root / "data";
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
			chat.workspace_directory = repository.string();
			chat.messages.push_back({MessageRole::User, "saved before preparation"});
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
			app.chats.push_back(std::move(chat));
		}

		void WaitForWorker(const std::shared_ptr<uam::WorktreeLaunchPreparationTask>& task)
		{
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (task->worker.wait_for(std::chrono::milliseconds(2)) != std::future_status::ready)
				UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
		}

		void WaitForSave(const std::shared_ptr<uam::WorktreeLaunchPreparationTask>& task)
		{
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (!task->saved.has_value() && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::FlushPendingChatSaves(app);
				(void)uam::PollWorktreeLaunchPreparations(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			UAM_ASSERT(task->saved.has_value());
		}

		void AssertForeignSurvivors()
		{
			UAM_ASSERT_EQ(uam::io::ReadTextFile(foreign / "private.txt"), "foreign survivor\n");
			UAM_ASSERT_EQ(uam::io::ReadTextFile(repository / "source.txt"), "source survivor\n");
			UAM_ASSERT(RunGitForTest(repository, "show-ref --verify refs/heads/foreign-branch"));
		}
	};
}

UAM_TEST(WorktreeLaunchPreparationAsyncOrderingPreservesLiveMetadata)
{
	if (!GitAvailableForTests()) return;
	const DelayedWorkerThreadExit delayed_exit;
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	const uam::WorktreeLaunchPreparationResult initial = uam::PrepareWorktreeForLaunch(fixture.app, chat);
	UAM_ASSERT_EQ(initial.state, uam::WorktreeLaunchPreparationState::Pending);
	UAM_ASSERT(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100));
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
	uam::CancelWorktreeLaunchPreparation(fixture.app, chat.id, std::make_shared<std::stop_source>());
	UAM_ASSERT(!initial.cancellation->stop_requested());
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).cancellation, initial.cancellation);
	fixture.WaitForWorker(task);
	chat.messages.push_back({MessageRole::User, "added during preparation"});
	chat.title = "Current title";
	chat.memory_level = "off";
	chat.goal_command_revision = "current-goal-revision";
	uam::AcpQueuedUserPromptState queued;
	queued.id = "retained-outbox";
	queued.text = "Retained next prompt";
	chat.acp_queued_prompts.push_back(queued);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(task->merged);
	UAM_ASSERT(fs::exists(task->receipt_file));
	UAM_ASSERT(!task->saved.has_value());
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::optional<ChatSession> before = ChatRepository::LoadLocalChatSummaryReadOnly(fixture.app.data_root, chat.id);
	UAM_ASSERT(before && before->workspace_worktree_directory.empty());
	UAM_ASSERT(!fixture.app.worktree_retention_gate.TryAcquireCleanup());
	fixture.WaitForSave(task);
	UAM_ASSERT(*task->saved);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id);
	UAM_ASSERT(saved);
	UAM_ASSERT_EQ(saved->workspace_worktree_directory, chat.workspace_worktree_directory);
	UAM_ASSERT_EQ(saved->messages.back().content, "added during preparation");
	UAM_ASSERT_EQ(saved->title, "Current title");
	UAM_ASSERT_EQ(saved->memory_level, "off");
	UAM_ASSERT_EQ(saved->goal_command_revision, "current-goal-revision");
	UAM_ASSERT_EQ(saved->acp_queued_prompts.front().id, "retained-outbox");
	UAM_ASSERT(fixture.app.worktree_retention_gate.TryAcquireCleanup());
	fixture.AssertForeignSurvivors();
}

UAM_TEST(WorktreeLaunchPreparationSaveFailureKeepsArtifactsForRetry)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	const fs::path primary = AppPaths::UamChatFilePath(fixture.app.data_root, chat.id);
	const fs::path preserved = fixture.temporary.root / "preserved-chat.json";
	fs::copy_file(primary, preserved);
	fs::remove(primary);
	fs::create_directory(primary);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(task->merged);
	const std::string receipt = uam::io::ReadTextFile(task->receipt_file);
	fixture.WaitForSave(task);
	UAM_ASSERT(!*task->saved);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT(fs::exists(uam::paths::PathFromUtf8(chat.workspace_worktree_directory)));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(task->receipt_file), receipt);
	UAM_ASSERT_EQ(chat.messages.back().content, "saved before preparation");
	fs::remove(primary);
	fs::copy_file(preserved, primary);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	fixture.WaitForSave(task);
	UAM_ASSERT(*task->saved);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	fixture.AssertForeignSurvivors();
}

UAM_TEST(WorktreeLaunchPreparationStaleAndCanceledOwnersCannotPublish)
{
	if (!GitAvailableForTests()) return;
	const DelayedWorkerThreadExit delayed_exit;
	for (const std::string_view change : {"stop", "delete", "recreate", "same-stamp", "root", "provider", "workspace", "base", "native"})
	{
		LaunchFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		const uam::WorktreeLaunchPreparationResult initial = uam::PrepareWorktreeForLaunch(fixture.app, chat);
		UAM_ASSERT_EQ(initial.state, uam::WorktreeLaunchPreparationState::Pending);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
		if (change == "stop") initial.cancellation->request_stop();
		else if (change == "delete")
		{
			uam::WorkspaceDeletionTask deletion;
			UAM_ASSERT(!uam::PrepareChatDeletion(fixture.app, {chat.id}, deletion));
			UAM_ASSERT(initial.cancellation->stop_requested());
		}
		else if (change == "recreate") chat.created_at += "-replacement";
		else if (change == "same-stamp") chat.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		else if (change == "root") fixture.app.data_root /= "replacement-root";
		else if (change == "provider") chat.provider_id = "gemini-cli";
		else if (change == "workspace") chat.workspace_directory = (fixture.temporary.root / "replacement-workspace").string();
		else if (change == "base") fixture.app.settings.git_default_base_branch = "replacement-base";
		else chat.native_session_id = "replacement-native";
		UAM_ASSERT(!fixture.app.worktree_retention_gate.TryAcquireCleanup());
		fixture.WaitForWorker(task);
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		UAM_ASSERT(fixture.app.worktree_launch_preparations.empty() || change == "stop" || change == "delete");
		UAM_ASSERT(chat.workspace_worktree_directory.empty());
		UAM_ASSERT(!task->merged);
		UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
		if (task->prepared && task->prepared->operation.ok)
		{
			UAM_ASSERT(fs::exists(task->receipt_file));
			UAM_ASSERT(fs::exists(uam::paths::PathFromUtf8(task->prepared->metadata.workspace_worktree_directory)));
		}
		UAM_ASSERT(fixture.app.worktree_retention_gate.TryAcquireCleanup());
		fixture.AssertForeignSurvivors();
	}
}

UAM_TEST(WorktreeLaunchPreparationBlockedOwnershipStorageIsSafe)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	const fs::path blocked = fixture.app.data_root / ".worktree-launch";
	UAM_ASSERT(uam::io::WriteTextFile(blocked, "existing file must survive\n"));
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT(chat.workspace_worktree_directory.empty());
	UAM_ASSERT(!fs::exists(fixture.app.data_root / "worktrees"));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(blocked), "existing file must survive\n");
	fixture.AssertForeignSurvivors();
}

UAM_TEST(WorktreeLaunchPreparationCanceledManagedRetryValidatesOwnership)
{
	if (!GitAvailableForTests()) return;
	const DelayedWorkerThreadExit delayed_exit;
	for (bool tamper : {false, true})
	{
		LaunchFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		const fs::path source = fixture.temporary.root / "managed-source";
		UAM_ASSERT(uam::io::WriteTextFile(source / "baseline.txt", "managed baseline"));
		chat.workspace_directory = source.string();
		const uam::WorktreeLaunchPreparationResult initial = uam::PrepareWorktreeForLaunch(fixture.app, chat);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(task);
		initial.cancellation->request_stop();
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		UAM_ASSERT(task->prepared && task->prepared->operation.ok && !task->merged);
		const std::string artifact = task->prepared->metadata.workspace_worktree_directory;
		if (tamper) UAM_ASSERT(uam::io::WriteTextFile(task->receipt_file, "{}"));
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		fixture.WaitForWorker(task);
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		if (tamper)
		{
			UAM_ASSERT(!task->merged);
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
		}
		else
		{
			UAM_ASSERT(task->merged);
			fixture.WaitForSave(task);
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
			UAM_ASSERT_EQ(chat.workspace_worktree_directory, artifact);
		}
		UAM_ASSERT(fs::exists(uam::paths::PathFromUtf8(artifact)));
		UAM_ASSERT(fixture.app.worktree_retention_gate.TryAcquireCleanup());
		fixture.AssertForeignSurvivors();
	}
}

UAM_TEST(WorktreeLaunchPreparationAcpAdmissionWaitsForOwnedSave)
{
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = std::make_shared<uam::WorktreeLaunchPreparationTask>();
	fixture.app.worktree_launch_preparations.emplace(chat.id, task);
	const std::size_t messages = chat.messages.size();
	std::string error;
	UAM_ASSERT(!uam::SendAcpPrompt(fixture.app, chat.id, "must wait", &error));
	UAM_ASSERT(error.find("Workspace preparation") != std::string::npos);
	UAM_ASSERT_EQ(chat.messages.size(), messages);
	UAM_ASSERT(chat.acp_queued_prompts.empty());
	task->saved = true;
	fixture.app.worktree_operation_chat_ids.insert(chat.id);
	error.clear();
	UAM_ASSERT(!uam::SendAcpPrompt(fixture.app, chat.id, "must still wait", &error));
	UAM_ASSERT(error.find("Workspace preparation") != std::string::npos);
	UAM_ASSERT_EQ(chat.messages.size(), messages);
	UAM_ASSERT(chat.acp_queued_prompts.empty());
}

UAM_TEST(WorktreeLaunchPreparationFailedSaveRetryRevalidatesArtifacts)
{
	if (!GitAvailableForTests()) return;
	for (bool remove_binding : {false, true})
	{
		LaunchFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(task);
		const fs::path primary = AppPaths::UamChatFilePath(fixture.app.data_root, chat.id);
		const fs::path saved = fixture.temporary.root / "preserved.json";
		fs::copy_file(primary, saved);
		fs::remove(primary);
		fs::create_directory(primary);
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		fixture.WaitForSave(task);
		UAM_ASSERT(!*task->saved);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
		const fs::path artifact = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
		if (remove_binding)
		{
			fs::remove(artifact / ".git");
			UAM_ASSERT(uam::io::WriteTextFile(artifact / "foreign.txt", "foreign survivor"));
		}
		else UAM_ASSERT(RunGitForTest(artifact, "-c user.name=Fixture -c user.email=fixture@example.test commit --allow-empty -m foreign"));
		fs::remove(primary);
		fs::copy_file(saved, primary);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		fixture.WaitForWorker(task);
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
		UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
		// A ready packaged-task future exposes its result before the detached
		// callable has necessarily destroyed its captured mutation lease. Observe
		// the actual cleanup resource; never treat result readiness as retirement.
		std::shared_ptr<uam::WorkspaceLeaseGate::Lease> cleanup;
		const auto cleanup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (!cleanup && std::chrono::steady_clock::now() < cleanup_deadline)
		{
			cleanup = fixture.app.worktree_retention_gate.TryAcquireCleanup();
			if (!cleanup) std::this_thread::yield();
		}
		UAM_ASSERT(cleanup); // Retain the genuinely acquired exclusive guard through the original survivor checks.
		if (remove_binding) UAM_ASSERT_EQ(uam::io::ReadTextFile(artifact / "foreign.txt"), "foreign survivor");
		fixture.AssertForeignSurvivors();
	}
}

UAM_TEST(WorktreeLaunchPreparationMergedPolicyChangeRevokesAndRecovers)
{
	if (!GitAvailableForTests()) return;
	for (const std::string_view policy : {"git", "auto", "base"})
	{
		LaunchFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		const uam::WorktreeLaunchPreparationResult initial = uam::PrepareWorktreeForLaunch(fixture.app, chat);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(task);
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		UAM_ASSERT(task->merged);
		if (policy == "git") fixture.app.settings.git_enabled = false;
		if (policy == "auto") fixture.app.settings.git_auto_worktree = false;
		if (policy == "base") fixture.app.settings.git_default_base_branch = "different";
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		UAM_ASSERT(initial.cancellation->stop_requested());
		fixture.WaitForSave(task);
		UAM_ASSERT(*task->saved);
		UAM_ASSERT(fixture.app.worktree_launch_preparations.empty());
		UAM_ASSERT(fixture.app.worktree_retention_gate.TryAcquireCleanup());
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
		fixture.AssertForeignSurvivors();
	}
}

UAM_TEST(WorktreeLaunchPreparationRetrySupportsLinkedSourceCheckout)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	chat.workspace_directory = fixture.foreign.string();
	const uam::WorktreeLaunchPreparationResult initial = uam::PrepareWorktreeForLaunch(fixture.app, chat);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	initial.cancellation->request_stop();
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(task->prepared && task->prepared->operation.ok && !task->merged);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	fixture.WaitForWorker(task);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(task->merged);
	fixture.WaitForSave(task);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	fixture.AssertForeignSurvivors();
}

UAM_TEST(WorktreeLaunchPreparationFailedSavePreservesNewerEdits)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	const fs::path primary = AppPaths::UamChatFilePath(fixture.app.data_root, chat.id);
	const fs::path preserved = fixture.temporary.root / "preserved.json";
	fs::copy_file(primary, preserved);
	fs::remove(primary);
	fs::create_directory(primary);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	fixture.WaitForSave(task);
	UAM_ASSERT(!*task->saved);
	UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
	const fs::path artifact = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
	fs::remove(artifact / ".git");
	UAM_ASSERT(uam::io::WriteTextFile(artifact / "foreign.txt", "foreign survivor"));
	chat.title = "newer title";
	chat.memory_level = "off";
	chat.goal_command_revision = "newer goal";
	chat.messages.push_back({MessageRole::User, "newer body"});
	uam::acp_detail::ScheduleChatSave(fixture.app, chat, 0.0);
	const std::shared_ptr<std::optional<bool>> foreign_saved = std::make_shared<std::optional<bool>>();
	UAM_ASSERT(uam::DeferChatSaveResult(fixture.app, chat.id, [foreign_saved](bool saved) { *foreign_saved = saved; }));
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	fixture.WaitForWorker(task);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT(chat.workspace_worktree_directory.empty());
	UAM_ASSERT(!fixture.app.pending_chat_save_at_by_chat_id.empty());
	UAM_ASSERT_EQ(chat.title, "newer title");
	UAM_ASSERT_EQ(chat.memory_level, "off");
	UAM_ASSERT_EQ(chat.goal_command_revision, "newer goal");
	UAM_ASSERT_EQ(chat.messages.back().content, "newer body");
	fs::remove(primary);
	fs::copy_file(preserved, primary);
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!foreign_saved->has_value() && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::FlushPendingChatSaves(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(foreign_saved->has_value() && **foreign_saved);
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id);
	UAM_ASSERT(saved && saved->workspace_worktree_directory.empty());
	UAM_ASSERT_EQ(saved->title, "newer title");
	UAM_ASSERT_EQ(saved->messages.back().content, "newer body");
	UAM_ASSERT_EQ(uam::io::ReadTextFile(artifact / "foreign.txt"), "foreign survivor");
	fixture.AssertForeignSurvivors();
}

UAM_TEST(WorktreeLaunchPreparationExistingIsolationWaitsForPortOperation)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	UAM_ASSERT(uam::GitWorktreeService().CreateForChat(fixture.app, chat).ok);
	const std::string workspace = chat.workspace_worktree_directory;
	fixture.app.worktree_operation_chat_ids.insert(chat.id);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	UAM_ASSERT(fixture.app.worktree_launch_preparations.empty());
	UAM_ASSERT_EQ(chat.workspace_worktree_directory, workspace);
	fixture.app.worktree_operation_chat_ids.erase(chat.id);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	fixture.AssertForeignSurvivors();
}

UAM_TEST(WorktreeLaunchPreparationRestartRecoversOwnedReceipts)
{
	if (!GitAvailableForTests()) return;
	for (const std::string_view source_kind : {"git", "managed", "subdirectory"})
	{
		LaunchFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		if (source_kind == "managed")
		{
			const fs::path source = fixture.temporary.root / "managed-source";
			UAM_ASSERT(uam::io::WriteTextFile(source / "baseline.txt", "managed baseline"));
			chat.workspace_directory = source.string();
			UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
		}
		if (source_kind == "subdirectory")
		{
			fs::create_directories(fixture.repository / "nested-source");
			chat.workspace_directory = (fixture.repository / "nested-source").string();
			UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
		}
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> interrupted = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(interrupted);
		const uam::PreparedLaunchWorktree prepared = interrupted->worker.get();
		UAM_ASSERT(prepared.operation.ok);
		fixture.app.worktree_launch_preparations.clear();
		fixture.app.worktree_operation_chat_ids.clear();
		interrupted->lease.reset();
		chat = *ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id);
		UAM_ASSERT(chat.workspace_worktree_directory.empty());
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> recovered = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(recovered);
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		UAM_ASSERT(recovered->merged);
		UAM_ASSERT_EQ(recovered->receipt_file, interrupted->receipt_file);
		UAM_ASSERT_EQ(chat.workspace_worktree_directory, prepared.metadata.workspace_worktree_directory);
		UAM_ASSERT_EQ(chat.workspace_branch_name, prepared.metadata.workspace_branch_name);
		fixture.WaitForSave(recovered);
		UAM_ASSERT(*recovered->saved);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
		fixture.AssertForeignSurvivors();
	}
}

UAM_TEST(WorktreeLaunchPreparationRestartRejectsChangedOwnership)
{
	if (!GitAvailableForTests()) return;
	for (const std::string_view change : {"malformed", "oversized", "created", "source", "repository", "head", "shared", "policy", "legacy", "symlink", "ambiguous"})
	{
		LaunchFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> interrupted = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(interrupted);
		const uam::PreparedLaunchWorktree prepared = interrupted->worker.get();
		UAM_ASSERT(prepared.operation.ok);
		fixture.app.worktree_launch_preparations.clear();
		fixture.app.worktree_operation_chat_ids.clear();
		interrupted->lease.reset();
		const fs::path artifact = uam::paths::PathFromUtf8(prepared.metadata.workspace_worktree_directory);
		nlohmann::json receipt = nlohmann::json::parse(uam::io::ReadTextFile(interrupted->receipt_file));
		if (change == "malformed") UAM_ASSERT(uam::io::WriteTextFile(interrupted->receipt_file, "{}"));
		if (change == "oversized")
		{
			UAM_ASSERT(uam::io::WriteTextFile(interrupted->receipt_file, receipt.dump() + std::string(64 * 1024, ' ')));
			std::string validation_error;
			UAM_ASSERT(!uam::GitWorktreeService().ValidatePreparedWorkspace(fixture.app.data_root, interrupted->receipt_file, prepared.metadata, validation_error));
			UAM_ASSERT(validation_error.find("Could not read the prepared workspace record") != std::string::npos);
		}
		if (change == "created") chat.created_at += "-replacement";
		if (change == "source") chat.workspace_directory = fixture.foreign.string();
		if (change == "repository")
		{
			receipt["repository"] = fixture.foreign.string();
			UAM_ASSERT(uam::io::WriteTextFile(interrupted->receipt_file, receipt.dump()));
		}
		if (change == "legacy")
		{
			receipt.erase("launchPolicy");
			UAM_ASSERT(uam::io::WriteTextFile(interrupted->receipt_file, receipt.dump()));
		}
		if (change == "policy") fixture.app.settings.git_default_base_branch = "changed-base";
		if (change == "head") UAM_ASSERT(RunGitForTest(artifact, "-c user.name=Fixture -c user.email=fixture@example.test commit --allow-empty -m foreign"));
		if (change == "shared")
		{
			ChatSession other = ChatDomainService().CreateNewChat("", "codex-cli");
			other.workspace_directory = artifact.string();
			UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, other));
		}
		if (change == "symlink")
		{
			const fs::path target = fixture.temporary.root / "receipt.json";
			fs::rename(interrupted->receipt_file, target);
			fs::create_symlink(target, interrupted->receipt_file);
		}
		if (change == "ambiguous") fs::copy_file(interrupted->receipt_file, interrupted->receipt_file.parent_path() / (interrupted->receipt_file.stem().string() + "-duplicate.json"));
		const std::string preserved_receipt = uam::io::ReadTextFile(interrupted->receipt_file);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> rejected = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(rejected);
		const uam::WorktreeLaunchPreparationResult refusal = uam::PrepareWorktreeForLaunch(fixture.app, chat);
		UAM_ASSERT_EQ(refusal.state, uam::WorktreeLaunchPreparationState::Failed);
		if (change == "oversized") UAM_ASSERT(refusal.error.find("workspace record, so the workspace was kept") != std::string::npos);
		if (change == "policy")
		{
			// The refusal names the setting that changed and the way out.
			UAM_ASSERT(refusal.error.find("default base branch (was not set)") != std::string::npos);
			UAM_ASSERT(refusal.error.find("turn off automatic worktrees") != std::string::npos);
		}
		UAM_ASSERT(chat.workspace_worktree_directory.empty());
		UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
		UAM_ASSERT(fs::exists(artifact));
		UAM_ASSERT_EQ(uam::io::ReadTextFile(interrupted->receipt_file), preserved_receipt);
		UAM_ASSERT(RunGitForTest(fixture.repository, "show-ref --verify refs/heads/" + prepared.metadata.workspace_branch_name));
		fixture.AssertForeignSurvivors();
	}
}

#if !defined(_WIN32)
namespace
{
	struct FakeSvnLaunchFixture
	{
		TempDir temporary{"uam-fake-svn-launch"};
		uam::AppState app;
		fs::path source = temporary.root / "source";
		fs::path log = source / "updates.log";
		std::unique_ptr<ScopedEnvVar> path;
		std::unique_ptr<ScopedEnvVar> root;
		std::unique_ptr<ScopedEnvVar> mode;

		FakeSvnLaunchFixture(const std::string& behavior = "success")
		{
			fs::create_directories(source / ".svn");
			UAM_ASSERT(uam::io::WriteTextFile(source / "source.txt", "baseline"));
			const fs::path binary = temporary.root / "bin" / "svn";
			UAM_ASSERT(uam::io::WriteTextFile(binary, R"SH(#!/bin/sh
case "$1" in
info)
    case "$3" in
    wc-root) printf '%s\n' "$UAM_TEST_SVN_ROOT" ;;
    url) printf '%s\n' "${UAM_TEST_SVN_URL:-file:///private-fixture/trunk}" ;;
    repos-uuid) printf '%s\n' "${UAM_TEST_SVN_UUID:-private-fixture-uuid}" ;;
    kind)
        if [ "$UAM_TEST_SVN_MODE" = unversioned ]; then
            printf '%s\n' "svn: warning: W155010: The node '$PWD' was not found." "svn: E200009: Could not display info for all targets because some targets don't exist" >&2
            exit 1
        fi
        printf '%s\n' dir ;;
    *) exit 2 ;;
    esac ;;
propget) printf '%s\n' '<properties/>' ;;
status)
    if [ "$UAM_TEST_SVN_MODE" = status-failure ]; then printf '%s\n' "svn: E155037: Previous operation has not finished" >&2; exit 1; fi
    if [ -f "$UAM_TEST_SVN_ROOT/locked" ]; then printf '%s\n' '  L     .'; fi
    if [ "$UAM_TEST_SVN_MODE" = unfinished-switch ]; then printf '%s\n' '!       .' '    S   docs'; fi
    if [ "$UAM_TEST_SVN_MODE" = conflict ] && [ -f "$UAM_TEST_SVN_ROOT/updates.log" ]; then
        printf '%s\n' 'C       source.txt'
    fi ;;
update)
    printf '%s\n' update >> "$UAM_TEST_SVN_ROOT/updates.log"
    if [ "$UAM_TEST_SVN_MODE" = failure ]; then printf '%s\n' "svn: E155004: Run 'svn cleanup' to remove locks" >&2; exit 1; fi
    if [ "$UAM_TEST_SVN_MODE" = externals ]; then
        printf '%s' updated > "$UAM_TEST_SVN_ROOT/source.txt"
        printf '%s\n' "svn: warning: W205011: Error handling externals definition for 'ext':" "svn: E205011: Failure occurred processing one or more externals definitions" >&2
        exit 1
    fi
    if [ "$UAM_TEST_SVN_MODE" = truncated ]; then /usr/bin/head -c 5000000 /dev/zero; exit 0; fi
    if [ "$UAM_TEST_SVN_MODE" = blocked ]; then
        while [ ! -f "$UAM_TEST_SVN_ROOT/release" ]; do /bin/sleep 0.02; done
    fi
    printf '%s' updated > "$UAM_TEST_SVN_ROOT/source.txt" ;;
*) exit 2 ;;
esac
)SH"));
			fs::permissions(binary, fs::perms::owner_all);
			const char* existing = std::getenv("PATH");
			path = std::make_unique<ScopedEnvVar>("PATH", binary.parent_path().string() + ":" + (existing ? existing : ""));
			root = std::make_unique<ScopedEnvVar>("UAM_TEST_SVN_ROOT", source.string());
			mode = std::make_unique<ScopedEnvVar>("UAM_TEST_SVN_MODE", behavior);
			app.data_root = temporary.root / "data";
			app.settings.git_enabled = false;
			app.settings.svn_update_before_chat = true;
			ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli", false);
			chat.workspace_directory = source.string();
			chat.svn_update_pending = true;
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
			app.chats.push_back(std::move(chat));
		}

		std::shared_ptr<uam::WorktreeLaunchPreparationTask> Start()
		{
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(app, app.chats.front()).state, uam::WorktreeLaunchPreparationState::Pending);
			return app.worktree_launch_preparations.at(app.chats.front().id);
		}

		void Wait(const std::shared_ptr<uam::WorktreeLaunchPreparationTask>& task)
		{
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (task->worker.wait_for(std::chrono::milliseconds(2)) != std::future_status::ready)
				UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
			(void)uam::PollWorktreeLaunchPreparations(app);
		}

		void Save(const std::shared_ptr<uam::WorktreeLaunchPreparationTask>& task)
		{
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (!task->saved && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::FlushPendingChatSaves(app);
				(void)uam::PollWorktreeLaunchPreparations(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			UAM_ASSERT(task->saved && *task->saved);
			UAM_ASSERT(!app.chats.front().svn_update_pending);
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(app, app.chats.front()).state, uam::WorktreeLaunchPreparationState::Ready);
		}
	};
}
#endif

UAM_TEST(SvnUpdateBeforeChatRunsOnceBeforeManagedIsolation)
{
#if !defined(_WIN32)
	if (!GitAvailableForTests()) return;
	FakeSvnLaunchFixture fixture;
	fixture.app.settings.git_enabled = true;
	fixture.app.chats.front().workspace_isolation_kind = uam::paths::kPendingGitWorktreeIsolationKind;
	const auto task = fixture.Start();
	fixture.Wait(task);
	UAM_ASSERT(task->merged);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::paths::PathFromUtf8(fixture.app.chats.front().workspace_worktree_directory) / "source.txt"), "updated");
	fixture.Save(task);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\n");
	UAM_ASSERT(!ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.app.chats.front().id)->svn_update_pending);
#endif
}

UAM_TEST(SvnUpdateBeforeChatOffResumeAndNonSvnSkipMutation)
{
#if !defined(_WIN32)
	for (const std::string& control : {"off", "disabled", "resume", "non-svn"})
	{
		FakeSvnLaunchFixture fixture;
		if (control == "off") fixture.app.settings.svn_update_before_chat = false;
		if (control == "disabled") fixture.app.settings.svn_enabled = false;
		if (control == "resume") fixture.app.chats.front().svn_update_pending = false;
		if (control == "non-svn")
		{
			const fs::path plain = fixture.temporary.root / "plain";
			fs::create_directories(plain);
			fixture.app.chats.front().workspace_directory = plain.string();
		}
		if (control == "resume") UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front()).state, uam::WorktreeLaunchPreparationState::Ready);
		else
		{
			const auto task = fixture.Start();
			fixture.Wait(task);
			UAM_ASSERT(task->merged);
			fixture.Save(task);
		}
		UAM_ASSERT(!fs::exists(fixture.log));
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "source.txt"), "baseline");
	}
#endif
}

UAM_TEST(SvnUpdateBeforeChatFailureAndConflictBlockLaunch)
{
#if !defined(_WIN32)
	for (const std::string& behavior : {"failure", "conflict"})
	{
		FakeSvnLaunchFixture fixture(behavior);
		const auto task = fixture.Start();
		fixture.Wait(task);
		UAM_ASSERT(!task->merged);
		UAM_ASSERT(fixture.app.chats.front().svn_update_pending);
		UAM_ASSERT(fixture.app.chats.front().workspace_worktree_directory.empty());
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front()).state, uam::WorktreeLaunchPreparationState::Failed);
		UAM_ASSERT(!task->error.empty());
		// svn's own E-code reaches the existing launch error instead of a generic failure.
		if (behavior == "failure") UAM_ASSERT(task->error.find("E155004: Run 'svn cleanup' to remove locks") != std::string::npos);
		UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
	}
#endif
}

UAM_TEST(SvnUpdateBeforeChatLeavesAnUnfinishedSwitchForTheBranchPicker)
{
#if !defined(_WIN32)
	// An update would drop svn's mark and settle the mix of two branches.
	FakeSvnLaunchFixture fixture("unfinished-switch");
	const auto task = fixture.Start();
	fixture.Wait(task);
	UAM_ASSERT(!task->merged);
	UAM_ASSERT(task->error.find("A branch switch did not finish") != std::string::npos);
	UAM_ASSERT(!fs::exists(fixture.log));
#endif
}

UAM_TEST(SvnUpdateBeforeChatPassesABrokenExternalAndNamesTheStepThatFailed)
{
#if !defined(_WIN32)
	{
		// svn exits 1 with E205011 after updating the working copy; with no conflicts the chat starts.
		FakeSvnLaunchFixture fixture("externals");
		const auto task = fixture.Start();
		fixture.Wait(task);
		if (!task->merged) throw TestFailure(task->error);
		fixture.Save(task);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.source / "source.txt"), "updated");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\n");
	}
	{
		// A failed status is reported as status, not as an update, and nothing is updated.
		FakeSvnLaunchFixture fixture("status-failure");
		const auto task = fixture.Start();
		fixture.Wait(task);
		UAM_ASSERT(!task->merged);
		UAM_ASSERT(task->error.starts_with("SVN status failed (E155037: Previous operation has not finished)"));
		UAM_ASSERT(!fs::exists(fixture.log));
	}
	{
		// A folder SVN does not track would report "At revision N." and change nothing; the chat is told instead.
		FakeSvnLaunchFixture fixture("unversioned");
		const auto task = fixture.Start();
		fixture.Wait(task);
		UAM_ASSERT(!task->merged);
		UAM_ASSERT(task->error.find("not under version control") != std::string::npos);
		UAM_ASSERT(!fs::exists(fixture.log));
	}
#endif
}

UAM_TEST(SvnUpdateBeforeChatUpdatesOnlyTheChatsFolderPastABrokenExternal)
{
#if !defined(_WIN32)
	if (!RunTestCommand("svn --version --quiet") || !RunTestCommand("svnadmin --version --quiet"))
	{
		std::fprintf(stderr, "SKIP real-svn launch case: svn or svnadmin is not installed\n");
		return;
	}
	FakeSvnLaunchFixture fixture;
	fixture.path.reset();
	const fs::path repository = fixture.temporary.root / "repository";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const std::string url = "file://" + repository.generic_string();
	const fs::path checkout = fixture.temporary.root / "checkout";
	const fs::path other = fixture.temporary.root / "other";
	const auto svn = [](const fs::path& cwd, const std::vector<std::string>& args)
	{
		const ProcessExecutionResult result = uam::RunSvn(cwd, args);
		if (!result.ok) throw TestFailure("svn " + args.front() + " failed: " + result.output + result.error);
	};
	svn(fixture.temporary.root, {"checkout", "--non-interactive", url, checkout.string()});
	fs::create_directories(checkout / "sub");
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "top.txt", "top\n"));
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "sub" / "f.txt", "one\n"));
	svn(checkout, {"add", "--non-interactive", "--", "top.txt", "sub"});
	svn(checkout, {"commit", "--non-interactive", "-m", "start"});
	// A commit leaves the checkout root at its checkout revision 0; updating puts the whole checkout at revision 1.
	svn(checkout, {"update", "--non-interactive"});
	// Revision 2 changes both folders and adds an external on the chat's folder that cannot be reached.
	svn(fixture.temporary.root, {"checkout", "--non-interactive", url, other.string()});
	UAM_ASSERT(uam::io::WriteTextFile(other / "top.txt", "top 2\n"));
	UAM_ASSERT(uam::io::WriteTextFile(other / "sub" / "f.txt", "two\n"));
	svn(other, {"propset", "--non-interactive", "svn:externals", "ext " + url + "-missing", "sub"});
	svn(other, {"commit", "--non-interactive", "-m", "second"});

	fixture.app.chats.front().workspace_directory = (checkout / "sub").string();
	const auto task = fixture.Start();
	fixture.Wait(task);
	if (!task->merged) throw TestFailure(task->error);
	fixture.Save(task);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(checkout / "sub" / "f.txt"), "two\n");
	// The rest of the checkout is left where it was, as the commit panel's Update leaves it.
	UAM_ASSERT_EQ(uam::io::ReadTextFile(checkout / "top.txt"), "top\n");
	const ProcessExecutionResult version = uam::RunSvnVersion(checkout, {"-n", "."});
	UAM_ASSERT_EQ(uam::svn_history::ParseSvnVersion(version.output), std::string("1:2"));

	// A folder inside the checkout that SVN does not track is refused rather than reported updated.
	fs::create_directories(checkout / "scratch");
	fixture.app.chats.front().workspace_directory = (checkout / "scratch").string();
	fixture.app.chats.front().svn_update_pending = true;
	const auto untracked = fixture.Start();
	fixture.Wait(untracked);
	UAM_ASSERT(!untracked->merged);
	UAM_ASSERT(untracked->error.find("not under version control") != std::string::npos);
#endif
}

UAM_TEST(SvnUpdateBeforeChatCancellationAndStaleSourceCannotPublish)
{
#if !defined(_WIN32)
	for (const std::string& behavior : {"canceled", "stale", "truncated"})
	{
		FakeSvnLaunchFixture fixture(behavior == "truncated" ? "truncated" : "blocked");
		const auto task = fixture.Start();
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!fs::exists(fixture.log))
		{
			UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		ChatSession competing = fixture.app.chats.front();
		competing.id = "same-checkout-chat";
		fixture.app.chats.push_back(competing);
		if (behavior != "truncated")
		{
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.back()).state, uam::WorktreeLaunchPreparationState::Pending);
			UAM_ASSERT(!fixture.app.worktree_launch_preparations.contains(competing.id));
		}
		if (behavior == "canceled") task->cancellation->request_stop();
		else if (behavior == "stale")
		{
			fixture.app.chats.front().workspace_directory = (fixture.temporary.root / "changed-source").string();
			UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "release", "release"));
		}
		fixture.Wait(task);
		UAM_ASSERT(!task->merged);
		UAM_ASSERT(fixture.app.chats.front().svn_update_pending);
		UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
		UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\n");
		if (behavior != "stale")
		{
			if (behavior == "truncated")
				UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front()).state, uam::WorktreeLaunchPreparationState::Failed);
			// The interrupted receipt is verified first: a locked working copy still blocks another update.
			UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "locked", "locked"));
			const auto locked = fixture.Start();
			fixture.Wait(locked);
			UAM_ASSERT(!locked->merged);
			UAM_ASSERT(locked->error.find("run svn cleanup") != std::string::npos);
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front()).state, uam::WorktreeLaunchPreparationState::Failed);
			UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\n");
			// A consistent working copy recovers the interrupted receipt by retrying the update once.
			fs::remove(fixture.source / "locked");
			UAM_ASSERT(uam::io::WriteTextFile(fixture.source / "release", "release"));
			const auto retry = fixture.Start();
			fixture.Wait(retry);
			UAM_ASSERT_EQ(retry->merged, behavior == "canceled");
			UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\nupdate\n");
		}
	}
#endif
}

UAM_TEST(SvnUpdateBeforeChatRetriesAfterTheWorkingCopyWasSwitchedOrRelocated)
{
#if !defined(_WIN32)
	for (const std::string& state : {"failed", "started", "complete", "other repository"})
	{
		FakeSvnLaunchFixture fixture("failure");
		const auto first = fixture.Start();
		fixture.Wait(first);
		UAM_ASSERT(!first->merged);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front()).state, uam::WorktreeLaunchPreparationState::Failed);
		if (state != "failed" && state != "other repository")
		{
			const fs::path receipt = fs::directory_iterator(fixture.app.data_root / ".svn-launch")->path();
			nlohmann::json saved = nlohmann::json::parse(uam::io::ReadTextFile(receipt));
			UAM_ASSERT_EQ(saved.at("state").get<std::string>(), std::string("failed"));
			saved["state"] = state;
			UAM_ASSERT(uam::io::WriteTextFile(receipt, saved.dump()));
		}
		ScopedEnvVar mode("UAM_TEST_SVN_MODE", "success");
		ScopedEnvVar url("UAM_TEST_SVN_URL", "https://moved.example.test/branches/next");
		ScopedEnvVar uuid("UAM_TEST_SVN_UUID", state == "other repository" ? "another-uuid" : "private-fixture-uuid");
		const auto retry = fixture.Start();
		fixture.Wait(retry);
		if (state == "failed" || state == "started")
		{
			if (!retry->merged) throw TestFailure(retry->error);
			UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\nupdate\n");
			fixture.Save(retry);
		}
		else
		{
			// A finished update keeps its address, and another repository is never taken for the recorded one.
			UAM_ASSERT(!retry->merged);
			UAM_ASSERT(retry->error.find("belongs to a different workspace") != std::string::npos);
			UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\n");
		}
	}
#endif
}

UAM_TEST(SvnUpdateBeforeChatReceiptRecoveryNeverRepeatsCompletedUpdate)
{
#if !defined(_WIN32)
	FakeSvnLaunchFixture fixture;
	const auto task = fixture.Start();
	fixture.Wait(task);
	UAM_ASSERT(task->merged);
	fixture.Save(task);
	fixture.app.chats.front().svn_update_pending = true;
	const auto recovered = fixture.Start();
	fixture.Wait(recovered);
	UAM_ASSERT(recovered->merged);
	fixture.Save(recovered);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\n");
	{
		ScopedEnvVar conflict("UAM_TEST_SVN_MODE", "conflict");
		fixture.app.chats.front().svn_update_pending = true;
		const auto conflicted = fixture.Start();
		fixture.Wait(conflicted);
		UAM_ASSERT(!conflicted->merged);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front()).state, uam::WorktreeLaunchPreparationState::Failed);
	}
	const fs::path changed = fixture.temporary.root / "changed-source";
	fs::create_directories(changed);
	fixture.app.chats.front().workspace_directory = changed.string();
	const auto wrong_source = fixture.Start();
	fixture.Wait(wrong_source);
	UAM_ASSERT(!wrong_source->merged);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front()).state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.log), "update\n");
#endif
}

namespace
{
	/// A real SVN working copy in a folder of a Git repository, so both systems claim its files.
	struct BothSystemsFixture
	{
		TempDir temp{"uam-both-systems-launch"};
		fs::path root = fs::canonical(temp.root);
		fs::path outer = root / "outer";
		fs::path checkout = outer / "game client";
		uam::AppState app;

		BothSystemsFixture()
		{
			const fs::path repository = root / "repository";
			UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
			fs::create_directories(outer);
			UAM_ASSERT(RunTestCommand("svn mkdir --non-interactive -q -m layout " + ShellQuoteForTest(SvnFileUrlForTest(repository) + "/trunk")));
			UAM_ASSERT(RunTestCommand("svn checkout --non-interactive -q " + ShellQuoteForTest(SvnFileUrlForTest(repository) + "/trunk") + " " + ShellQuoteForTest(checkout.string())));
			UAM_ASSERT(uam::io::WriteTextFile(checkout / "source.txt", "from svn\n"));
			UAM_ASSERT(RunTestCommand("svn add --non-interactive -q -- " + ShellQuoteForTest((checkout / "source.txt").string())));
			UAM_ASSERT(RunTestCommand("svn commit --non-interactive -q -m source -- " + ShellQuoteForTest(checkout.string())));
			UAM_ASSERT(RunTestCommand("svn update --non-interactive -q -- " + ShellQuoteForTest(checkout.string())));
			app.data_root = root / "data";
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		}

		void AddGit()
		{
			UAM_ASSERT(RunTestCommand("git init -q " + ShellQuoteForTest(outer.string())));
			UAM_ASSERT(RunGitForTest(outer, "config user.email uam@example.test"));
			UAM_ASSERT(RunGitForTest(outer, "config user.name UAM"));
			UAM_ASSERT(uam::io::WriteTextFile(outer / "outer.txt", "from git\n"));
			UAM_ASSERT(RunGitForTest(outer, "add outer.txt"));
			UAM_ASSERT(RunGitForTest(outer, "commit -q -m base"));
		}

		ChatSession& AddChat()
		{
			ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
			chat.id = "both-systems-" + std::to_string(app.chats.size());
			chat.workspace_directory = checkout.string();
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
			app.chats.push_back(std::move(chat));
			return app.chats.back();
		}

		uam::WorktreeLaunchPreparationResult Launch(ChatSession& chat)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			for (;;)
			{
				const uam::WorktreeLaunchPreparationResult result = uam::PrepareWorktreeForLaunch(app, chat);
				if (result.state != uam::WorktreeLaunchPreparationState::Pending) return result;
				UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
				(void)uam::FlushPendingChatSaves(app);
				(void)uam::PollWorktreeLaunchPreparations(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		}

		void LaunchReady(ChatSession& chat)
		{
			const uam::WorktreeLaunchPreparationResult result = Launch(chat);
			if (result.state != uam::WorktreeLaunchPreparationState::Ready) uam_test::Fail(result.error.c_str(), __FILE__, __LINE__);
			UAM_ASSERT(uam::paths::IsGitWorktreeIsolated(chat));
		}
	};
}

UAM_TEST(WorktreeLaunchAsksBeforeFollowingGitOrSvn)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	BothSystemsFixture fixture;
	fixture.AddGit();
	fixture.app.settings.svn_update_before_chat = true;
	ChatSession& chat = fixture.AddChat();
	const uam::WorktreeLaunchPreparationResult asked = fixture.Launch(chat);
	UAM_ASSERT_EQ(asked.state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT(asked.error.find(uam::paths::Utf8PathString(fixture.outer / ".git")) != std::string::npos);
	UAM_ASSERT(asked.error.find(uam::paths::Utf8PathString(fixture.checkout / ".svn")) != std::string::npos);
	UAM_ASSERT(asked.error.find("Choose Git, SVN or SVN through Git") != std::string::npos);
	UAM_ASSERT_EQ(chat.workspace_isolation_kind, std::string(uam::paths::kPendingGitWorktreeIsolationKind));
	const uam::GitWorktreeOperationResult direct = uam::GitWorktreeService().CreateForChat(fixture.app, chat);
	UAM_ASSERT(!direct.ok && direct.message == asked.error);
	const uam::GitWorktreeStatus undecided = uam::GitWorktreeService().Status(fixture.app, chat);
	UAM_ASSERT(!undecided.is_git_repository && !undecided.is_svn_workspace && !undecided.warning.empty());
	UAM_ASSERT(!fs::exists(fixture.app.data_root / "worktrees") && !fs::exists(fixture.app.data_root / ".worktree-launch"));

	// The same chat starts once Git is chosen, from the repository around the working copy.
	fixture.app.settings.vcs_workspace_choices = {{"local", fixture.checkout.string(), "git"}};
	fixture.LaunchReady(chat);
	UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "outer.txt"), std::string("from git\n"));
	UAM_ASSERT(!fs::exists(fixture.app.data_root / ".svn-launch"));
	const uam::GitWorktreeStatus git = uam::GitWorktreeService().Status(fixture.app, chat);
	UAM_ASSERT(git.is_git_repository && !git.is_svn_workspace && !git.managed_repository);

	// A later choice is for new chats; this one keeps its Git worktree.
	fixture.app.settings.vcs_workspace_choices.front().vcs_type = "svn";
	const uam::GitWorktreeStatus kept = uam::GitWorktreeService().Status(fixture.app, chat);
	UAM_ASSERT(kept.is_git_repository && !kept.is_svn_workspace && kept.error.empty());
}

UAM_TEST(SvnFollowedInsideAGitRepositoryCopiesAndPortsTheWorkingCopy)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	BothSystemsFixture fixture;
	fixture.AddGit();
	fixture.app.settings.vcs_workspace_choices = {{"local", fixture.checkout.string(), "svn"}};
	ChatSession& chat = fixture.AddChat();
	fixture.LaunchReady(chat);
	const fs::path worktree = chat.workspace_worktree_directory;
	UAM_ASSERT_EQ(ReadFile(worktree / "source.txt"), std::string("from svn\n"));
	UAM_ASSERT(!fs::exists(worktree / "outer.txt"));
	UAM_ASSERT(uam::DescribeLocalSnapshotSource(fixture.app, chat) == uam::LocalSnapshotSourceKind::Svn);
	// The copy came from SVN, whatever is chosen for new chats afterwards.
	fixture.app.settings.vcs_workspace_choices.front().vcs_type = "git";
	UAM_ASSERT(uam::DescribeLocalSnapshotSource(fixture.app, chat) == uam::LocalSnapshotSourceKind::Svn);
	const uam::GitWorktreeStatus status = uam::GitWorktreeService().Status(fixture.app, chat);
	UAM_ASSERT(status.managed_repository && status.is_svn_workspace && !status.is_git_repository);

	// Git would skip a patch meant for a folder below its own and report success, losing the work.
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "source.txt", "changed by the chat\n"));
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "added.txt", "added by the chat\n"));
	const uam::GitWorktreeOperationResult ported = uam::GitWorktreeService().PortChatChanges(fixture.app, chat);
	if (!ported.ok) uam_test::Fail(ported.message.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(ReadFile(fixture.checkout / "source.txt"), std::string("changed by the chat\n"));
	UAM_ASSERT_EQ(ReadFile(fixture.checkout / "added.txt"), std::string("added by the chat\n"));
	UAM_ASSERT(!fs::exists(fixture.outer / "added.txt"));
}

UAM_TEST(SvnThroughGitStartsWithTheChatWithOrWithoutGitFilesBeside)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	BothSystemsFixture fixture;
	fixture.app.settings.svn_git_mirror_workspaces = {fixture.checkout.string()};
	for (const bool beside_git : {false, true})
	{
		if (beside_git) fixture.AddGit();
		ChatSession& chat = fixture.AddChat();
		fixture.LaunchReady(chat);
		const fs::path worktree = chat.workspace_worktree_directory;
		UAM_ASSERT_EQ(ReadFile(worktree / "source.txt"), std::string("from svn\n"));
		// Only a chat on the mirror can pull from and publish to SVN.
		const uam::SvnGitMirrorRunner run = uam::CreateSvnGitMirrorRunner();
		UAM_ASSERT(!uam::SvnGitMirrorOfChatRepository({fixture.app.data_root}, uam::SvnGitMirrorChatRepositoryOf(worktree, run), run).empty());
		UAM_ASSERT(uam::DescribeLocalSnapshotSource(fixture.app, chat) == uam::LocalSnapshotSourceKind::Svn);
	}
}

UAM_TEST(StoppedFirstSvnThroughGitImportLeavesNothingBehindAndCanBeRetried)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	BothSystemsFixture fixture;
	fixture.app.settings.svn_git_mirror_workspaces = {fixture.checkout.string()};
	fixture.AddChat();
	ChatSession metadata = fixture.app.chats.front();
	std::stop_source stopping;
	fs::path repository;
	// The person stops the launch right after UAM records what it is about to create.
	const uam::GitWorktreeOperationResult stopped = uam::GitWorktreeService().PrepareForChat(fixture.app, metadata,
	    [&](const uam::GitWorktreeCreationIntent& intent, std::string&) { repository = intent.repository; stopping.request_stop(); return true; }, stopping.get_token());
	UAM_ASSERT(!stopped.ok);
	UAM_ASSERT(!repository.empty() && !fs::exists(repository));
	UAM_ASSERT(metadata.workspace_worktree_directory.empty());
	fixture.LaunchReady(fixture.app.chats.front());
	UAM_ASSERT_EQ(ReadFile(fs::path(fixture.app.chats.front().workspace_worktree_directory) / "source.txt"), std::string("from svn\n"));
}

UAM_TEST(AutomaticLaunchInAFolderOfRepositoriesUsesTheOriginalFolder)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	// The fixture's root holds a repository beside ordinary folders and is not one itself.
	const fs::path sites = fixture.temporary.root / "sites";
	fs::create_directories(sites / "notes");
	fs::rename(fixture.repository, sites / "site");
	ChatSession& chat = fixture.app.chats.front();
	chat.workspace_directory = sites.string();
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	fixture.WaitForSave(task);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	UAM_ASSERT(chat.workspace_isolation_kind.empty() && chat.workspace_worktree_directory.empty());
	UAM_ASSERT_EQ(chat.workspace_directory, sites.string());
	UAM_ASSERT(fixture.app.status_line.find("contains Git repositories") != std::string::npos);
	UAM_ASSERT(!fs::exists(fixture.app.data_root / "worktrees") && !fs::exists(fixture.app.data_root / ".worktree-launch"));

	// An agent starting another chat here would share these files, so that is refused; an ordinary folder still gets a copy.
	ChatSession other = ChatDomainService().CreateNewChat("", "codex-cli");
	other.workspace_directory = sites.string();
	UAM_ASSERT(uam::PlainFolderHoldsGitRepositories(fixture.app, other));
	UAM_ASSERT(!uam::UamControlService::ChatWorktreeIsolationRefusal(fixture.app, other).empty());
	other.workspace_directory = (sites / "notes").string();
	UAM_ASSERT(!uam::PlainFolderHoldsGitRepositories(fixture.app, other));
	UAM_ASSERT(uam::UamControlService::ChatWorktreeIsolationRefusal(fixture.app, other).empty());
}

namespace
{
	// Runs one launch in a folder of ordinary files up to a saved intent, then drops UAM's memory of it as a restart does.
	std::shared_ptr<uam::WorktreeLaunchPreparationTask> InterruptPlainFolderLaunch(LaunchFixture& fixture, const fs::path& folder)
	{
		fs::create_directories(folder);
		UAM_ASSERT(uam::io::WriteTextFile(folder / "notes.txt", "original"));
		ChatSession& chat = fixture.app.chats.front();
		chat.workspace_directory = folder.string();
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(task);
		task->prepared = task->worker.get();
		UAM_ASSERT(task->prepared->operation.ok);
		fixture.app.worktree_launch_preparations.clear();
		fixture.app.worktree_operation_chat_ids.clear();
		task->lease.reset();
		return task;
	}

	void LaunchPlainFolder(LaunchFixture& fixture)
	{
		ChatSession& chat = fixture.app.chats.front();
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(task);
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		UAM_ASSERT_EQ(task->error, std::string());
		fixture.WaitForSave(task);
		UAM_ASSERT(*task->saved);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	}
}

UAM_TEST(UnfinishedCopyOfAFolderOfRepositoriesDoesNotCopyAgainOrBlockTheChat)
{
	if (!GitAvailableForTests()) return;
	// A stopped copy leaves only its record; a closed app also leaves part of the copy, or of its final checkout.
	for (const std::string_view left : {"record", "files", "checkout"})
	{
		const bool files_left = left != "record", in_checkout = left == "checkout";
		LaunchFixture fixture;
		const fs::path sites = fixture.temporary.root / "sites";
		const auto interrupted = InterruptPlainFolderLaunch(fixture, sites);
		nlohmann::json receipt = nlohmann::json::parse(ReadFile(interrupted->receipt_file));
		if (!in_checkout) receipt["branch"] = receipt["baseSha"] = "";
		UAM_ASSERT(uam::io::WriteTextFile(interrupted->receipt_file, receipt.dump()));
		const fs::path copy = uam::paths::PathFromUtf8(receipt.at("repository").get<std::string>());
		const fs::path worktree = uam::paths::PathFromUtf8(receipt.at("worktree").get<std::string>());
		// Git holds this lock until a new worktree's checkout completes.
		if (in_checkout) UAM_ASSERT(uam::io::WriteTextFile(copy / ".git" / "worktrees" / worktree.filename() / "locked", "initializing"));
		else fs::remove_all(worktree);
		if (!files_left) fs::remove_all(copy);
		fs::rename(fixture.repository, sites / "site");

		LaunchPlainFolder(fixture);
		ChatSession& chat = fixture.app.chats.front();
		UAM_ASSERT(chat.workspace_isolation_kind.empty() && chat.workspace_worktree_directory.empty());
		UAM_ASSERT(!fs::exists(copy) && !fs::exists(worktree));
		int kept = 0;
		for (const fs::directory_entry& entry : fs::recursive_directory_iterator(fixture.app.data_root / "worktrees"))
			if (entry.path().filename().string().find(".interrupted-") != std::string::npos) ++kept;
		UAM_ASSERT_EQ(kept, in_checkout ? 2 : files_left ? 1 : 0);
		UAM_ASSERT(fixture.app.status_line.find("contains Git repositories") != std::string::npos);
		UAM_ASSERT_EQ(fixture.app.status_line.find(uam::paths::Utf8PathString(copy) + ".interrupted-") != std::string::npos, files_left);
		// The choice is saved, so a restart and later sends prepare nothing.
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id);
		UAM_ASSERT(saved && saved->workspace_isolation_kind.empty() && saved->workspace_worktree_directory.empty());
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
		UAM_ASSERT(fixture.app.worktree_launch_preparations.empty());
		// What was set aside does not block a copy asked for explicitly.
		UAM_ASSERT(uam::GitWorktreeService().CreateForChat(fixture.app, chat).ok);
	}
}

UAM_TEST(FinishedAndExplicitCopiesOfAFolderOfRepositoriesAreKept)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	const fs::path sites = fixture.temporary.root / "sites";
	const auto interrupted = InterruptPlainFolderLaunch(fixture, sites);
	fs::rename(fixture.repository, sites / "site");
	// A restart adopts the copy that was finished before it.
	LaunchPlainFolder(fixture);
	ChatSession& chat = fixture.app.chats.front();
	UAM_ASSERT_EQ(chat.workspace_isolation_kind, std::string(uam::paths::kGitWorktreeIsolationKind));
	UAM_ASSERT_EQ(chat.workspace_worktree_directory, interrupted->prepared->metadata.workspace_worktree_directory);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "notes.txt"), std::string("original"));
	// The workspace panel's own request still copies such a folder.
	ChatSession explicit_chat = ChatDomainService().CreateNewChat("", "codex-cli");
	explicit_chat.workspace_directory = sites.string();
	UAM_ASSERT(uam::PlainFolderHoldsGitRepositories(fixture.app, explicit_chat));
	const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(fixture.app, explicit_chat);
	UAM_ASSERT(created.ok);
	UAM_ASSERT_EQ(ReadFile(fs::path(explicit_chat.workspace_worktree_directory) / "site" / "source.txt"), std::string("source survivor\n"));
}

UAM_TEST(AutomaticLaunchCopiesAFolderWithoutDirectRepositories)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	const fs::path folder = fixture.temporary.root / "projects";
	fs::create_directories(folder / "group");
	UAM_ASSERT(uam::io::WriteTextFile(folder / "notes.txt", "original"));
	// Only direct child folders count, so a repository one level deeper changes nothing.
	fs::rename(fixture.repository, folder / "group" / "site");
	ChatSession& chat = fixture.app.chats.front();
	chat.workspace_directory = folder.string();
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	LaunchPlainFolder(fixture);
	UAM_ASSERT_EQ(chat.workspace_isolation_kind, std::string(uam::paths::kGitWorktreeIsolationKind));
	UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "notes.txt"), std::string("original"));
	UAM_ASSERT(fixture.app.status_line.find("contains Git repositories") == std::string::npos);
}

UAM_TEST(StoppedPlainFolderCopyLeavesNothingBehindAndCanBeRetried)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-stopped-folder-copy");
	uam::AppState app;
	app.data_root = temp.root / "data";
	const fs::path source = temp.root / "source";
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = source.string();
	std::stop_source stopping;
	fs::path repository;
	const uam::GitWorktreeOperationResult stopped = uam::GitWorktreeService().PrepareForChat(app, chat,
	    [&](const uam::GitWorktreeCreationIntent& intent, std::string&) { repository = intent.repository; stopping.request_stop(); return true; }, stopping.get_token());
	UAM_ASSERT(!stopped.ok);
	UAM_ASSERT(!repository.empty() && !fs::exists(repository));
	UAM_ASSERT(chat.workspace_worktree_directory.empty());
	// The final checkout, recorded with its branch, writes every file again and stops the same way.
	std::stop_source stopping_checkout;
	fs::path worktree;
	const uam::GitWorktreeOperationResult stopped_checkout = uam::GitWorktreeService().PrepareForChat(app, chat,
	    [&](const uam::GitWorktreeCreationIntent& intent, std::string&) { worktree = intent.worktree; if (!intent.branch.empty()) stopping_checkout.request_stop(); return true; }, stopping_checkout.get_token());
	UAM_ASSERT(!stopped_checkout.ok && stopping_checkout.stop_requested());
	UAM_ASSERT(!fs::exists(repository) && !fs::exists(worktree));
	const uam::GitWorktreeOperationResult retried = uam::GitWorktreeService().PrepareForChat(app, chat,
	    [](const uam::GitWorktreeCreationIntent&, std::string&) { return true; }, {});
	UAM_ASSERT(retried.ok);
	UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "keep.txt"), std::string("original"));
}

UAM_TEST(ManagedSnapshotDisabledAutomaticLaunchUsesOriginalFolder)
{
	TempDir temp("uam-snapshot-async-disabled");
	uam::AppState app;
	app.data_root = temp.root / "data";
	const fs::path source = temp.root / "source";
	fs::create_directories(source);
	const fs::path settings = temp.root / "settings.txt";
	UAM_ASSERT(uam::io::WriteTextFile(settings, "git_snapshot_plain_folders=false\n"));
	UAM_ASSERT(SettingsStore::Load(settings, app.settings).loaded);
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = source.string();
	app.chats.push_back(chat);
	const uam::WorktreeLaunchPreparationResult result = uam::PrepareWorktreeForLaunch(app, app.chats.front());
	UAM_ASSERT_EQ(result.state, uam::WorktreeLaunchPreparationState::Ready);
	UAM_ASSERT(app.chats.front().workspace_isolation_kind.empty());
	UAM_ASSERT_EQ(app.chats.front().workspace_directory, source.string());
	UAM_ASSERT(app.worktree_launch_preparations.empty());
	UAM_ASSERT(!fs::exists(app.data_root / "worktrees"));
}

UAM_TEST(ManagedSnapshotPolicyChangeRevokesPreparedPublication)
{
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	const fs::path source = fixture.temporary.root / "plain";
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
	chat.workspace_directory = source.string();
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	const fs::path settings = fixture.temporary.root / "settings.txt";
	UAM_ASSERT(uam::io::WriteTextFile(settings, "git_snapshot_plain_folders=false\n"));
	UAM_ASSERT(SettingsStore::Load(settings, fixture.app.settings).loaded);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(!task->merged);
	UAM_ASSERT(task->cancellation->stop_requested());
	UAM_ASSERT(chat.workspace_worktree_directory.empty());
	UAM_ASSERT_EQ(ReadFile(source / "keep.txt"), std::string("original"));
	fixture.AssertForeignSurvivors();
}

UAM_TEST(ManagedSnapshotLegacyReceiptUsesEnabledPolicyDefaults)
{
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	const fs::path source = fixture.temporary.root / "legacy-plain";
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
	chat.workspace_directory = source.string();
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> interrupted = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(interrupted);
	const uam::PreparedLaunchWorktree prepared = interrupted->worker.get();
	UAM_ASSERT(prepared.operation.ok);
	nlohmann::json receipt = nlohmann::json::parse(ReadFile(interrupted->receipt_file));
	UAM_ASSERT(receipt["launchPolicy"].value("snapshotSvn", false));
	UAM_ASSERT(receipt["launchPolicy"].value("snapshotPlainFolders", false));
	receipt["launchPolicy"].erase("snapshotSvn");
	receipt["launchPolicy"].erase("snapshotPlainFolders");
	UAM_ASSERT(uam::io::WriteTextFile(interrupted->receipt_file, receipt.dump()));
	fixture.app.worktree_launch_preparations.clear();
	fixture.app.worktree_operation_chat_ids.clear();
	interrupted->lease.reset();
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> recovered = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(recovered);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(recovered->merged);
	UAM_ASSERT_EQ(chat.workspace_worktree_directory, prepared.metadata.workspace_worktree_directory);
	fixture.WaitForSave(recovered);
	UAM_ASSERT(*recovered->saved);
	fixture.AssertForeignSurvivors();
}

UAM_TEST(ManagedSnapshotOptOutPreservesInterruptedCreationReceipt)
{
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	const fs::path source = fixture.temporary.root / "interrupted-plain";
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
	chat.workspace_directory = source.string();
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const std::shared_ptr<uam::WorktreeLaunchPreparationTask> interrupted = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(interrupted);
	const uam::PreparedLaunchWorktree prepared = interrupted->worker.get();
	UAM_ASSERT(prepared.operation.ok);
	const std::string receipt = ReadFile(interrupted->receipt_file);
	UAM_ASSERT(uam::io::WriteTextFile(fs::path(prepared.metadata.workspace_worktree_directory) / "owned-change.txt", "preserve me"));
	fixture.app.worktree_launch_preparations.clear();
	fixture.app.worktree_operation_chat_ids.clear();
	interrupted->lease.reset();
	fixture.app.settings.git_snapshot_plain_folders = false;
	std::string error;
	UAM_ASSERT(!uam::GitWorktreeService().PrepareForFirstLaunch(fixture.app, chat, &error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT_EQ(chat.workspace_isolation_kind, uam::paths::kPendingGitWorktreeIsolationKind);
	int intents = 0;
	UAM_ASSERT(!uam::GitWorktreeService().PrepareForChat(fixture.app, chat,
	    [&intents](const uam::GitWorktreeCreationIntent&, std::string&) { ++intents; return true; }, {}, false).ok);
	UAM_ASSERT_EQ(intents, 0);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT_EQ(ReadFile(interrupted->receipt_file), receipt);
	UAM_ASSERT_EQ(ReadFile(fs::path(prepared.metadata.workspace_worktree_directory) / "owned-change.txt"), std::string("preserve me"));
	UAM_ASSERT_EQ(ReadFile(source / "keep.txt"), std::string("original"));
	fixture.AssertForeignSurvivors();
}

UAM_TEST(ManagedSnapshotOptOutRejectsPartialOwnershipMetadata)
{
	TempDir temp("uam-snapshot-partial-ownership");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.git_snapshot_plain_folders = false;
	const fs::path source = temp.root / "plain";
	fs::create_directories(source);
	for (std::string ChatSession::* field : {&ChatSession::workspace_source_directory, &ChatSession::workspace_worktree_directory, &ChatSession::workspace_branch_name, &ChatSession::workspace_base_ref})
	{
		ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
		chat.workspace_directory = source.string();
		chat.*field = "retained-owned-metadata";
		std::string error;
		UAM_ASSERT(!uam::GitWorktreeService().PrepareForFirstLaunch(app, chat, &error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT_EQ(chat.workspace_isolation_kind, uam::paths::kPendingGitWorktreeIsolationKind);
		UAM_ASSERT_EQ(chat.*field, std::string("retained-owned-metadata"));
		app.chats = {chat};
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(app, app.chats.front()).state, uam::WorktreeLaunchPreparationState::Failed);
		UAM_ASSERT(!fs::exists(app.data_root / "worktrees"));
	}
}


namespace
{
	std::string FirstSendGitOutput(const fs::path& source, const std::string& arguments)
	{
		const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand(
		    "git -C " + ShellQuoteForTest(source.string()) + " " + arguments, 10000);
		UAM_ASSERT(result.ok && result.exit_code == 0);
		return result.output;
	}

	fs::path SetFirstSendUnbornSource(LaunchFixture& fixture)
	{
		const fs::path source = fixture.temporary.root / "unborn-source";
		fs::create_directories(source);
		UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(source.string())));
		UAM_ASSERT(uam::io::WriteTextFile(source / "unborn.txt", "uncommitted first-send survivor\n"));
		ChatSession& chat = fixture.app.chats.front();
		chat.workspace_directory = fs::canonical(source).string();
		fixture.app.settings.git_enabled = true;
		fixture.app.settings.git_auto_worktree = true;
		fixture.app.settings.git_pull_before_chat = false;
		fixture.app.settings.git_default_base_branch.clear();
		fixture.app.settings.git_snapshot_plain_folders = true;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
		UAM_ASSERT(FirstSendGitOutput(source, "for-each-ref").empty());
		return fs::canonical(source);
	}

	void AssertFirstSendUnbornSourcePreserved(LaunchFixture& fixture, const fs::path& source,
	    const std::string& original_head)
	{
		UAM_ASSERT_EQ(ReadFile(source / ".git/HEAD"), original_head);
		UAM_ASSERT(FirstSendGitOutput(source, "for-each-ref").empty());
		const ProcessExecutionResult head = PlatformServicesFactory::Instance().process_service.ExecuteCommand(
		    "git -C " + ShellQuoteForTest(source.string()) + " rev-parse --verify HEAD", 10000);
		UAM_ASSERT(!head.timed_out && !head.canceled && head.exit_code > 0);
		UAM_ASSERT_EQ(ReadFile(source / "unborn.txt"), std::string("uncommitted first-send survivor\n"));
		fixture.AssertForeignSurvivors();
	}

	uam::GitWorktreeCreationIntent CaptureFirstSendRejectedIntent(LaunchFixture& fixture)
	{
		ChatSession snapshot = fixture.app.chats.front();
		uam::GitWorktreeCreationIntent captured;
		int intents = 0;
		const auto result = uam::GitWorktreeService().PrepareForChat(fixture.app, snapshot,
		    [&captured, &intents](const uam::GitWorktreeCreationIntent& intent, std::string& error)
		    {
			    ++intents;
			    captured = intent;
			    error = "fixture rejects the pre-mutation creation intent";
			    return false;
		    }, {});
		UAM_ASSERT(!result.ok);
		UAM_ASSERT_EQ(intents, 1);
		UAM_ASSERT(result.message.find("fixture rejects") != std::string::npos);
		UAM_ASSERT(!captured.worktree.empty());
		UAM_ASSERT(!fs::exists(captured.worktree));
		UAM_ASSERT(!fs::is_symlink(captured.worktree));
		UAM_ASSERT(uam::paths::IsSameOrInsideRoot(fixture.app.data_root, captured.worktree));
		return captured;
	}

	fs::path SeedFirstSendLegacyEarlyReceipt(LaunchFixture& fixture,
	    const uam::GitWorktreeCreationIntent& captured)
	{
		const ChatSession& chat = fixture.app.chats.front();
		const AppSettings& settings = fixture.app.settings;
		// Historical on-disk early intent, not fabricated completed creation authority.
		// The owned target itself came from a rejecting public recorder above.
		const nlohmann::json policy = {{"version", 1}, {"requestedSource", chat.workspace_directory},
		    {"baseBranch", settings.git_default_base_branch}, {"pullBeforeChat", settings.git_pull_before_chat},
		    {"gitEnabled", settings.git_enabled}, {"automaticWorktree", settings.git_auto_worktree},
		    {"snapshotSvn", settings.git_snapshot_svn}, {"snapshotPlainFolders", settings.git_snapshot_plain_folders},
		    {"baseOverride", chat.git_base_branch_override ? nlohmann::json(*chat.git_base_branch_override) : nlohmann::json(nullptr)}};
		const nlohmann::json receipt = {{"chatId", chat.id}, {"createdAt", chat.created_at},
		    {"source", chat.workspace_directory}, {"repository", chat.workspace_directory},
		    {"worktree", uam::paths::Utf8PathString(captured.worktree)}, {"branch", ""}, {"baseSha", ""},
		    {"managedRepository", false}, {"launchPolicy", policy}};
		const fs::path path = fixture.app.data_root / ".worktree-launch" /
		    (uam::hashing::Hex64(uam::hashing::Fnv1a64(chat.id)) + "-legacy-first-send.json");
		UAM_ASSERT(uam::io::WriteTextFile(path, receipt.dump()));
		return path;
	}

	void AssertFirstSendOwnedBaseline(LaunchFixture& fixture, const fs::path& source)
	{
		const ChatSession& chat = fixture.app.chats.front();
		const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
		UAM_ASSERT(!worktree.empty() && worktree != source);
		UAM_ASSERT(uam::paths::IsSameOrInsideRoot(fixture.app.data_root / "worktrees", worktree));
		UAM_ASSERT(!chat.workspace_branch_name.empty() && !chat.workspace_base_ref.empty());
		UAM_ASSERT_EQ(ReadFile(worktree / "unborn.txt"), std::string("uncommitted first-send survivor\n"));
		UAM_ASSERT(uam::GitWorktreeService().Status(fixture.app, chat).managed_repository);
		const fs::path common = uam::paths::PathFromUtf8(uam::strings::Trim(
		    FirstSendGitOutput(worktree, "rev-parse --path-format=absolute --git-common-dir")));
		UAM_ASSERT(uam::paths::IsSameOrInsideRoot(fixture.app.data_root / "worktrees", common));
		UAM_ASSERT(common != source / ".git");
	}
}

UAM_TEST(WorktreeLaunchEarlyMissingBaseReceiptRetriesAfterLocalRefRepair)
{
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	fixture.app.settings.git_default_base_branch = "first-send-missing-base";
	fixture.app.settings.git_pull_before_chat = false;
	uam::AcpQueuedUserPromptState queued;
	queued.id = "first-send-authored-queue";
	queued.text = "Preserve my unsent authored request.";
	chat.acp_queued_prompts.push_back(queued);
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto failed = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(failed);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	const auto refusal = uam::PrepareWorktreeForLaunch(fixture.app, chat);
	UAM_ASSERT_EQ(refusal.state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT(!refusal.error.empty());
	const fs::path original_receipt = failed->receipt_file;
	const std::string receipt = ReadFile(original_receipt);
	const auto early = nlohmann::json::parse(receipt);
	UAM_ASSERT(early.at("branch").get<std::string>().empty() && early.at("baseSha").get<std::string>().empty());
	const fs::path absent_target = uam::paths::PathFromUtf8(early.at("worktree").get<std::string>());
	UAM_ASSERT(!fs::exists(absent_target) && !fs::is_symlink(absent_target));
	UAM_ASSERT(chat.workspace_worktree_directory.empty());
	UAM_ASSERT(RunGitForTest(fixture.repository, "branch first-send-missing-base"));
	UAM_ASSERT_EQ(ReadFile(original_receipt), receipt);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto retry = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(retry);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(retry->merged);
	UAM_ASSERT_EQ(retry->receipt_file, original_receipt);
	const auto advanced = nlohmann::json::parse(ReadFile(original_receipt));
	UAM_ASSERT_EQ(advanced.at("branch").get<std::string>(), chat.workspace_branch_name);
	UAM_ASSERT_EQ(advanced.at("baseSha").get<std::string>(), chat.workspace_base_ref);
	UAM_ASSERT(!chat.workspace_branch_name.empty() && !chat.workspace_base_ref.empty());
	UAM_ASSERT(!advanced.at("managedRepository").get<bool>());
	std::string validation_error;
	UAM_ASSERT(uam::GitWorktreeService().ValidatePreparedWorkspace(
	    fixture.app.data_root, original_receipt, chat, validation_error));
	UAM_ASSERT(validation_error.empty());
	fixture.WaitForSave(retry);
	UAM_ASSERT(*retry->saved);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	UAM_ASSERT_EQ(chat.messages.front().content, std::string("saved before preparation"));
	UAM_ASSERT_EQ(chat.acp_queued_prompts.size(), std::size_t{1});
	UAM_ASSERT_EQ(chat.acp_queued_prompts.front().id, queued.id);
	UAM_ASSERT_EQ(chat.acp_queued_prompts.front().text, queued.text);
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id);
	UAM_ASSERT(saved && saved->workspace_worktree_directory == chat.workspace_worktree_directory);
	UAM_ASSERT_EQ(saved->messages.front().content, std::string("saved before preparation"));
	UAM_ASSERT_EQ(saved->acp_queued_prompts.size(), std::size_t{1});
	UAM_ASSERT_EQ(saved->acp_queued_prompts.front().text, queued.text);
	fixture.AssertForeignSurvivors();
}

UAM_TEST(WorktreeLaunchFailedBaseReceiptRetriesAfterSettingChange)
{
	if (!GitAvailableForTests()) return;
	LaunchFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	fixture.app.settings.git_default_base_branch = "first-send-missing-base";
	fixture.app.settings.git_pull_before_chat = false;
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto failed = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(failed);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	const auto refusal = uam::PrepareWorktreeForLaunch(fixture.app, chat);
	UAM_ASSERT_EQ(refusal.state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT(refusal.error.find("first-send-missing-base") != std::string::npos);
	const fs::path failed_receipt = failed->receipt_file;
	UAM_ASSERT(fs::exists(failed_receipt));
	// The user fixes the cause by changing the setting instead of creating the branch.
	fixture.app.settings.git_default_base_branch.clear();
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto retry = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(retry);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(retry->error.empty());
	UAM_ASSERT(retry->merged);
	UAM_ASSERT(retry->receipt_file != failed_receipt);
	UAM_ASSERT(!fs::exists(failed_receipt));
	UAM_ASSERT(fs::exists(fs::path(failed_receipt.string() + ".failed")));
	fixture.WaitForSave(retry);
	UAM_ASSERT(*retry->saved);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	UAM_ASSERT_EQ(chat.workspace_isolation_kind, uam::paths::kGitWorktreeIsolationKind);
	UAM_ASSERT(fs::is_directory(uam::paths::PathFromUtf8(chat.workspace_worktree_directory)));
	fixture.AssertForeignSurvivors();
}

UAM_TEST(WorktreeLaunchRecordedIntentWithoutWorktreeRetriesFresh)
{
	if (!GitAvailableForTests()) return;
	for (const std::string_view variant : {"branch-at-base", "branch-removed", "branch-has-work"})
	{
		LaunchFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const auto interrupted = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(interrupted);
		const uam::PreparedLaunchWorktree prepared = interrupted->worker.get();
		UAM_ASSERT(prepared.operation.ok);
		fixture.app.worktree_launch_preparations.clear();
		fixture.app.worktree_operation_chat_ids.clear();
		interrupted->lease.reset();
		// Same on-disk state as a recorded intent whose `git worktree add` failed or never ran.
		const fs::path artifact = uam::paths::PathFromUtf8(prepared.metadata.workspace_worktree_directory);
		const std::string branch = prepared.metadata.workspace_branch_name;
		if (variant == "branch-has-work") UAM_ASSERT(RunGitForTest(artifact, "-c user.name=Fixture -c user.email=fixture@example.test commit --allow-empty -m work"));
		UAM_ASSERT(RunGitForTest(fixture.repository, "worktree remove --force " + ShellQuoteForTest(artifact.string())));
		if (variant == "branch-removed") UAM_ASSERT(RunGitForTest(fixture.repository, "branch -D " + ShellQuoteForTest(branch)));
		UAM_ASSERT(!fs::exists(artifact));
		const std::string receipt = ReadFile(interrupted->receipt_file);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
		const auto retry = fixture.app.worktree_launch_preparations.at(chat.id);
		fixture.WaitForWorker(retry);
		if (variant == "branch-has-work")
		{
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Failed);
			UAM_ASSERT(chat.workspace_worktree_directory.empty());
			UAM_ASSERT_EQ(ReadFile(interrupted->receipt_file), receipt);
			UAM_ASSERT(RunGitForTest(fixture.repository, "show-ref --verify " + ShellQuoteForTest("refs/heads/" + branch)));
			fixture.AssertForeignSurvivors();
			continue;
		}
		(void)uam::PollWorktreeLaunchPreparations(fixture.app);
		UAM_ASSERT(retry->error.empty());
		UAM_ASSERT(retry->merged);
		UAM_ASSERT(retry->receipt_file != interrupted->receipt_file);
		UAM_ASSERT(!fs::exists(interrupted->receipt_file));
		UAM_ASSERT_EQ(ReadFile(fs::path(interrupted->receipt_file.string() + ".failed")), receipt);
		UAM_ASSERT(fs::is_directory(uam::paths::PathFromUtf8(chat.workspace_worktree_directory)));
		std::string validation_error;
		UAM_ASSERT(uam::GitWorktreeService().ValidatePreparedWorkspace(fixture.app.data_root, retry->receipt_file, chat, validation_error));
		fixture.WaitForSave(retry);
		UAM_ASSERT(*retry->saved);
		UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
		fixture.AssertForeignSurvivors();
	}
}

UAM_TEST(WorktreeLaunchOlderSshHelperRefusesWithUpdateActionAndNeverDropsIsolation)
{
	TempDir temp("uam-old-helper-launch");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ExecutionHost host;
	host.id = "old-helper";
	host.label = "Build box";
	host.transport = "ssh";
	host.ssh_alias = "old-helper";
	host.runner_status = "ready";
	host.runner_version = "4.0.0";
	host.runner_protocol_version = 2;
	app.settings.execution_hosts.push_back(host);
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.execution_host_id = host.id;
	chat.workspace_directory = "/srv/project";
	app.chats = {chat};
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		const uam::WorktreeLaunchPreparationResult refused = uam::PrepareWorktreeForLaunch(app, app.chats.front());
		UAM_ASSERT_EQ(refused.state, uam::WorktreeLaunchPreparationState::Failed);
		UAM_ASSERT(refused.error.find("The SSH helper on Build box is too old for isolated worktrees; update it, then retry") != std::string::npos);
		// The chat keeps its isolation request and nothing about the refusal is stored on it.
		UAM_ASSERT_EQ(app.chats.front().workspace_isolation_kind, uam::paths::kPendingGitWorktreeIsolationKind);
		UAM_ASSERT(app.worktree_launch_preparations.empty() && app.worktree_operation_chat_ids.empty());
	}
	// The refusal is read from the host record on every attempt, so it stops as soon as the record names a current helper.
	app.settings.execution_hosts.back().runner_protocol_version = 3;
	app.settings.execution_hosts.back().runner_install_unresolved = true;
	const uam::WorktreeLaunchPreparationResult updated = uam::PrepareWorktreeForLaunch(app, app.chats.front());
	UAM_ASSERT(updated.error.find("too old") == std::string::npos);
	UAM_ASSERT_EQ(app.chats.front().workspace_isolation_kind, uam::paths::kPendingGitWorktreeIsolationKind);
}

namespace
{
	/// A finished, unpublished preparation: the on-disk state after the app stops between `git worktree add` and the chat save.
	struct InterruptedLaunch
	{
		LaunchFixture fixture;
		std::shared_ptr<uam::WorktreeLaunchPreparationTask> task;
		fs::path worktree, receipt;
		std::string branch, base;

		InterruptedLaunch()
		{
			ChatSession& chat = fixture.app.chats.front();
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
			task = fixture.app.worktree_launch_preparations.at(chat.id);
			fixture.WaitForWorker(task);
			const uam::PreparedLaunchWorktree prepared = task->worker.get();
			UAM_ASSERT(prepared.operation.ok);
			fixture.app.worktree_launch_preparations.clear();
			fixture.app.worktree_operation_chat_ids.clear();
			task->lease.reset();
			worktree = uam::paths::PathFromUtf8(prepared.metadata.workspace_worktree_directory);
			branch = prepared.metadata.workspace_branch_name;
			base = prepared.metadata.workspace_base_ref;
			receipt = task->receipt_file;
		}

		/// What a `git worktree add` killed during checkout leaves: Git's creation lock, no index and only some files.
		void KillMidCheckout()
		{
			const fs::path admin = uam::paths::PathFromUtf8(uam::strings::Trim(FirstSendGitOutput(worktree, "rev-parse --path-format=absolute --git-dir")));
			UAM_ASSERT(uam::io::WriteTextFile(admin / "locked", "initializing"));
			fs::remove(admin / "index");
			fs::remove(worktree / "source.txt");
		}

		std::shared_ptr<uam::WorktreeLaunchPreparationTask> Retry()
		{
			ChatSession& chat = fixture.app.chats.front();
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
			const auto retry = fixture.app.worktree_launch_preparations.at(chat.id);
			fixture.WaitForWorker(retry);
			return retry;
		}

		void AssertFreshWorktree(const std::shared_ptr<uam::WorktreeLaunchPreparationTask>& retry)
		{
			ChatSession& chat = fixture.app.chats.front();
			(void)uam::PollWorktreeLaunchPreparations(fixture.app);
			UAM_ASSERT(retry->error.empty());
			UAM_ASSERT(retry->merged);
			UAM_ASSERT(retry->receipt_file != receipt);
			UAM_ASSERT(!fs::exists(receipt) && fs::exists(fs::path(receipt.string() + ".failed")));
			const fs::path fresh = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
			UAM_ASSERT_EQ(ReadFile(fresh / "source.txt"), std::string("source survivor\n"));
			std::string validation_error;
			UAM_ASSERT(uam::GitWorktreeService().ValidatePreparedWorkspace(fixture.app.data_root, retry->receipt_file, chat, validation_error));
			UAM_ASSERT(!uam::GitWorktreeService().WorkspaceCreationUnfinished(fresh));
			fixture.WaitForSave(retry);
			UAM_ASSERT(*retry->saved);
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
			fixture.AssertForeignSurvivors();
		}

		std::size_t BranchCount() { return static_cast<std::size_t>(std::ranges::count(FirstSendGitOutput(fixture.repository, "for-each-ref refs/heads"), '\n')); }
	};

	struct EarlierProcessJournals
	{
		std::filesystem::file_time_type previous = uam::SetWorkspaceIntentProcessEpochForTests(std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));
		~EarlierProcessJournals() { (void)uam::SetWorkspaceIntentProcessEpochForTests(previous); }
		EarlierProcessJournals() = default;
		EarlierProcessJournals(const EarlierProcessJournals&) = delete;
		EarlierProcessJournals& operator=(const EarlierProcessJournals&) = delete;
	};
}

UAM_TEST(WorktreeLaunchKilledMidCheckoutIsClearedAndRetried)
{
	if (!GitAvailableForTests()) return;
	for (const std::string_view leftover : {"partial", "unregistered", "user-file", "modified"})
	{
		InterruptedLaunch launch;
		if (leftover == "unregistered")
		{
			// Git never registered the directory: only files matching the base remain in it.
			UAM_ASSERT(RunGitForTest(launch.fixture.repository, "worktree remove --force " + ShellQuoteForTest(launch.worktree.string())));
			UAM_ASSERT(uam::io::WriteTextFile(launch.worktree / "source.txt", "source survivor\n"));
		}
		else
		{
			launch.KillMidCheckout();
			// Unchanged settings used to validate this half-checked-out directory and publish it as the chat's workspace.
			UAM_ASSERT(uam::GitWorktreeService().WorkspaceCreationUnfinished(launch.worktree));
		}
		if (leftover == "user-file") UAM_ASSERT(uam::io::WriteTextFile(launch.worktree / "mine.txt", "work to keep\n"));
		if (leftover == "modified")
		{
			UAM_ASSERT(uam::io::WriteTextFile(launch.worktree / "source.txt", "edited by hand\n"));
		}
		const bool kept = leftover == "user-file" || leftover == "modified";
		const auto retry = launch.Retry();
		launch.AssertFreshWorktree(retry);
		// The interrupted worktree is never adopted, and its branch at the base does not pile up.
		if (!kept) UAM_ASSERT_EQ(launch.BranchCount(), std::size_t{3});
		fs::path aside;
		for (const fs::directory_entry& entry : fs::directory_iterator(launch.worktree.parent_path()))
			if (entry.path().filename().string().find(".interrupted-") != std::string::npos) aside = entry.path();
		UAM_ASSERT_EQ(!aside.empty(), kept);
		if (leftover == "user-file") UAM_ASSERT_EQ(ReadFile(aside / "mine.txt"), std::string("work to keep\n"));
		if (leftover == "modified") UAM_ASSERT_EQ(ReadFile(aside / "source.txt"), std::string("edited by hand\n"));
		// The user is told where a kept leftover went.
		if (kept) UAM_ASSERT(launch.fixture.app.status_line.find(uam::paths::Utf8PathString(aside.filename())) != std::string::npos);
	}
}

UAM_TEST(WorktreeLaunchEarlierSessionCreationStillRunningIsNotDuplicated)
{
	if (!GitAvailableForTests()) return;
	InterruptedLaunch launch;
	// Git creates the branch before the directory: an earlier session's `git worktree add` may be at exactly this point.
	UAM_ASSERT(RunGitForTest(launch.fixture.repository, "worktree remove --force " + ShellQuoteForTest(launch.worktree.string())));
	const std::string receipt = ReadFile(launch.receipt);
	const std::size_t branches = launch.BranchCount();
	ChatSession& chat = launch.fixture.app.chats.front();
	{
		const EarlierProcessJournals earlier;
		const auto waiting = launch.Retry();
		const uam::WorktreeLaunchPreparationResult refusal = uam::PrepareWorktreeForLaunch(launch.fixture.app, chat);
		UAM_ASSERT_EQ(refusal.state, uam::WorktreeLaunchPreparationState::Failed);
		UAM_ASSERT(refusal.error.find("wait a minute and retry") != std::string::npos);
		// No second worktree or branch, and the journal still owns whatever the earlier session finishes.
		UAM_ASSERT_EQ(ReadFile(launch.receipt), receipt);
		UAM_ASSERT_EQ(launch.BranchCount(), branches);
		UAM_ASSERT(!fs::exists(launch.worktree) && chat.workspace_worktree_directory.empty());
		// Once the journal has been quiet for the bounded period, the earlier creation is known dead and the retry proceeds.
		fs::last_write_time(launch.receipt, fs::last_write_time(launch.receipt) - std::chrono::minutes(10));
		const auto retry = launch.Retry();
		launch.AssertFreshWorktree(retry);
	}
}

UAM_TEST(WorktreeLaunchEarlierSessionCreationFinishingIsAdopted)
{
	if (!GitAvailableForTests()) return;
	InterruptedLaunch launch;
	// The earlier session's checkout is complete except for releasing Git's creation lock.
	const fs::path lock = uam::paths::PathFromUtf8(uam::strings::Trim(FirstSendGitOutput(launch.worktree, "rev-parse --path-format=absolute --git-path locked")));
	UAM_ASSERT(uam::io::WriteTextFile(lock, "initializing"));
	const EarlierProcessJournals earlier;
	std::jthread finishing([lock] { std::this_thread::sleep_for(std::chrono::milliseconds(1500)); std::error_code ignored; fs::remove(lock, ignored); });
	const auto retry = launch.Retry();
	(void)uam::PollWorktreeLaunchPreparations(launch.fixture.app);
	ChatSession& chat = launch.fixture.app.chats.front();
	UAM_ASSERT(retry->error.empty() && retry->merged);
	UAM_ASSERT_EQ(retry->receipt_file, launch.receipt);
	UAM_ASSERT_EQ(uam::paths::PathFromUtf8(chat.workspace_worktree_directory), launch.worktree);
	UAM_ASSERT_EQ(chat.workspace_branch_name, launch.branch);
	launch.fixture.WaitForSave(retry);
	UAM_ASSERT(*retry->saved);
}

UAM_TEST(WorktreeLaunchLegacyEarlyUnbornReceiptRecoversPrivateBaseline)
{
	LaunchFixture fixture;
	const fs::path source = SetFirstSendUnbornSource(fixture);
	const std::string original_head = ReadFile(source / ".git/HEAD");
	const auto intent = CaptureFirstSendRejectedIntent(fixture);
	const fs::path path = SeedFirstSendLegacyEarlyReceipt(fixture, intent);
	UAM_ASSERT(nlohmann::json::parse(ReadFile(path)).at("branch").get<std::string>().empty());
	ChatSession& chat = fixture.app.chats.front();
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(task->merged);
	UAM_ASSERT_EQ(task->receipt_file, path);
	const auto advanced = nlohmann::json::parse(ReadFile(path));
	UAM_ASSERT(advanced.at("managedRepository").get<bool>());
	UAM_ASSERT_EQ(advanced.at("branch").get<std::string>(), chat.workspace_branch_name);
	UAM_ASSERT_EQ(advanced.at("baseSha").get<std::string>(), chat.workspace_base_ref);
	UAM_ASSERT(!chat.workspace_branch_name.empty() && !chat.workspace_base_ref.empty());
	std::string validation_error;
	UAM_ASSERT(uam::GitWorktreeService().ValidatePreparedWorkspace(
	    fixture.app.data_root, path, chat, validation_error));
	UAM_ASSERT(validation_error.empty());
	fixture.WaitForSave(task);
	UAM_ASSERT(*task->saved);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	AssertFirstSendOwnedBaseline(fixture, source);
	AssertFirstSendUnbornSourcePreserved(fixture, source, original_head);
}

UAM_TEST(WorktreeLaunchLegacyEarlyUnbornReceiptPreservesOccupiedTarget)
{
	LaunchFixture fixture;
	const fs::path source = SetFirstSendUnbornSource(fixture);
	const std::string original_head = ReadFile(source / ".git/HEAD");
	const auto intent = CaptureFirstSendRejectedIntent(fixture);
	const fs::path path = SeedFirstSendLegacyEarlyReceipt(fixture, intent);
	const std::string receipt = ReadFile(path);
	UAM_ASSERT(uam::io::WriteTextFile(intent.worktree / "foreign.txt", "foreign target survivor\n"));
	ChatSession& chat = fixture.app.chats.front();
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	const auto refusal = uam::PrepareWorktreeForLaunch(fixture.app, chat);
	UAM_ASSERT_EQ(refusal.state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT(!refusal.error.empty() && !task->merged);
	UAM_ASSERT(chat.workspace_worktree_directory.empty());
	UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
	UAM_ASSERT_EQ(ReadFile(path), receipt);
	UAM_ASSERT_EQ(ReadFile(intent.worktree / "foreign.txt"), std::string("foreign target survivor\n"));
	AssertFirstSendUnbornSourcePreserved(fixture, source, original_head);
}

UAM_TEST(WorktreeLaunchFreshUnbornAutoIsolationPreservesExplicitPolicyBoundaries)
{
	for (const std::string_view control : {"automatic", "explicit-base", "snapshot-opt-out"})
	{
		LaunchFixture fixture;
		const fs::path source = SetFirstSendUnbornSource(fixture);
		const std::string original_head = ReadFile(source / ".git/HEAD");
		ChatSession& chat = fixture.app.chats.front();
		if (control == "explicit-base") chat.git_base_branch_override = "missing-explicit-base";
		if (control == "snapshot-opt-out") fixture.app.settings.git_snapshot_plain_folders = false;
		const auto initial = uam::PrepareWorktreeForLaunch(fixture.app, chat);
		if (control == "automatic")
		{
			UAM_ASSERT_EQ(initial.state, uam::WorktreeLaunchPreparationState::Pending);
			const auto task = fixture.app.worktree_launch_preparations.at(chat.id);
			fixture.WaitForWorker(task);
			(void)uam::PollWorktreeLaunchPreparations(fixture.app);
			UAM_ASSERT(task->merged);
			fixture.WaitForSave(task);
			UAM_ASSERT(*task->saved);
			UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
			AssertFirstSendOwnedBaseline(fixture, source);
		}
		else
		{
			if (initial.state == uam::WorktreeLaunchPreparationState::Pending)
			{
				const auto task = fixture.app.worktree_launch_preparations.at(chat.id);
				fixture.WaitForWorker(task);
				(void)uam::PollWorktreeLaunchPreparations(fixture.app);
				UAM_ASSERT(!task->merged);
			}
			const auto refusal = uam::PrepareWorktreeForLaunch(fixture.app, chat);
			UAM_ASSERT_EQ(refusal.state, uam::WorktreeLaunchPreparationState::Failed);
			UAM_ASSERT(!refusal.error.empty());
			UAM_ASSERT(chat.workspace_worktree_directory.empty());
			UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
		}
		AssertFirstSendUnbornSourcePreserved(fixture, source, original_head);
	}
}


namespace
{
	struct UnbornGlobalBaseSourceWitness
	{
		struct File { fs::path path; bool existed; std::string bytes; };
		std::vector<File> files;
		std::string original_refs;
		explicit UnbornGlobalBaseSourceWitness(const fs::path& source)
		{
			original_refs = FirstSendGitOutput(source, "for-each-ref " + ShellQuoteForTest("--format=%(refname) %(objectname)"));
			for (const std::string_view relative : {".git/HEAD", ".git/index", ".git/config", ".git/FETCH_HEAD", "unborn.txt"})
			{
				const fs::path path = source / relative;
				const bool exists = fs::exists(path);
				files.push_back({path, exists, exists ? ReadFile(path) : std::string{}});
			}
		}
		void AssertPreserved(const fs::path& source) const
		{
			for (const File& file : files)
			{
				UAM_ASSERT_EQ(fs::exists(file.path), file.existed);
				if (file.existed) UAM_ASSERT_EQ(ReadFile(file.path), file.bytes);
			}
			const auto head = PlatformServicesFactory::Instance().process_service.ExecuteCommand(
			    "git -C " + ShellQuoteForTest(source.string()) + " rev-parse --verify HEAD", 10000);
			UAM_ASSERT(!head.timed_out && !head.canceled && !head.output_truncated && head.exit_code > 0);
		}
	};

	uam::AcpQueuedUserPromptState SeedUnbornGlobalBaseAuthoredQueue(LaunchFixture& fixture)
	{
		uam::AcpQueuedUserPromptState queued;
		queued.id = "unborn-global-base-authored-queue";
		queued.text = "Keep this authored request through global base selection.";
		fixture.app.chats.front().acp_queued_prompts.push_back(queued);
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.app.chats.front()));
		return queued;
	}

	void AssertUnbornGlobalBaseAuthoredQueue(const ChatSession& chat, const uam::AcpQueuedUserPromptState& queued)
	{
		UAM_ASSERT_EQ(chat.messages.size(), std::size_t{1});
		UAM_ASSERT_EQ(chat.messages.front().content, std::string("saved before preparation"));
		UAM_ASSERT_EQ(chat.acp_queued_prompts.size(), std::size_t{1});
		UAM_ASSERT_EQ(chat.acp_queued_prompts.front().id, queued.id);
		UAM_ASSERT_EQ(chat.acp_queued_prompts.front().text, queued.text);
	}
}

UAM_TEST(WorktreeLaunchUnbornHeadHonorsExistingGlobalCommittedBase)
{
	LaunchFixture fixture;
	const fs::path source = SetFirstSendUnbornSource(fixture);
	// Import only a committed ref from another fixture-owned local repository. HEAD stays unborn.
	UAM_ASSERT(RunGitForTest(source, "fetch " + ShellQuoteForTest(fixture.repository.string()) + " HEAD:refs/heads/chosen-global-base"));
	UAM_ASSERT(RunGitForTest(source, "add unborn.txt"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "unborn.txt", "unrelated staged plus dirty unborn source bytes\n"));
	fixture.app.settings.git_default_base_branch = "chosen-global-base";
	const std::string selected = uam::strings::Trim(FirstSendGitOutput(source, "rev-parse --verify refs/heads/chosen-global-base"));
	const auto queued = SeedUnbornGlobalBaseAuthoredQueue(fixture);
	const UnbornGlobalBaseSourceWitness witness(source);
	ChatSession& chat = fixture.app.chats.front();
	UAM_ASSERT(!chat.git_base_branch_override.has_value());
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(task->prepared && task->prepared->operation.ok && task->merged);
	// A snapshot of current unborn files is a wrong base even if it creates a valid owned worktree.
	UAM_ASSERT_EQ(chat.workspace_base_ref, selected);
	UAM_ASSERT(!task->prepared->operation.status.managed_repository);
	const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
	UAM_ASSERT(uam::paths::IsGitWorktreeIsolated(chat) && fs::is_directory(worktree) && worktree != source);
	UAM_ASSERT_EQ(ReadFile(worktree / "source.txt"), std::string("source survivor\n"));
	UAM_ASSERT(!fs::exists(worktree / "unborn.txt"));
	std::string error;
	UAM_ASSERT(uam::GitWorktreeService().ValidatePreparedWorkspace(fixture.app.data_root, task->receipt_file, chat, error));
	UAM_ASSERT(error.empty());
	fixture.WaitForSave(task);
	UAM_ASSERT(*task->saved);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	witness.AssertPreserved(source);
	// Normal Git worktree creation adds only its own branch; pre-existing refs remain byte-identical values.
	const std::string own_ref = "refs/heads/" + chat.workspace_branch_name;
	UAM_ASSERT_EQ(uam::strings::Trim(FirstSendGitOutput(source, "rev-parse --verify " + ShellQuoteForTest(own_ref))), selected);
	std::string remaining_refs;
	const std::string all_refs = FirstSendGitOutput(source, "for-each-ref " + ShellQuoteForTest("--format=%(refname) %(objectname)"));
	const std::string own_line = own_ref + " " + selected + "\n";
	const std::size_t own_position = all_refs.find(own_line);
	UAM_ASSERT(own_position != std::string::npos && (own_position == 0 || all_refs[own_position - 1] == '\n'));
	remaining_refs = all_refs;
	remaining_refs.erase(own_position, own_line.size());
	UAM_ASSERT_EQ(remaining_refs, witness.original_refs);
	AssertUnbornGlobalBaseAuthoredQueue(chat, queued);
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id);
	UAM_ASSERT(saved && saved->workspace_base_ref == selected);
	AssertUnbornGlobalBaseAuthoredQueue(*saved, queued);
	fixture.AssertForeignSurvivors();
	UAM_ASSERT(fixture.app.acp_sessions.empty() && fixture.app.cli_terminals.empty());
}

UAM_TEST(WorktreeLaunchUnbornHeadRefusesMissingGlobalBaseWithoutSnapshot)
{
	LaunchFixture fixture;
	const fs::path source = SetFirstSendUnbornSource(fixture);
	UAM_ASSERT(RunGitForTest(source, "add unborn.txt"));
	fixture.app.settings.git_default_base_branch = "missing-global-base";
	const auto queued = SeedUnbornGlobalBaseAuthoredQueue(fixture);
	const UnbornGlobalBaseSourceWitness witness(source);
	ChatSession& chat = fixture.app.chats.front();
	UAM_ASSERT(!chat.git_base_branch_override.has_value());
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task);
	(void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(task->prepared && !task->prepared->operation.ok && !task->merged);
	const auto refused = uam::PrepareWorktreeForLaunch(fixture.app, chat);
	UAM_ASSERT_EQ(refused.state, uam::WorktreeLaunchPreparationState::Failed);
	UAM_ASSERT(refused.error.find("missing-global-base") != std::string::npos);
	UAM_ASSERT(chat.workspace_worktree_directory.empty() && chat.workspace_branch_name.empty() && chat.workspace_base_ref.empty());
	UAM_ASSERT_EQ(chat.workspace_isolation_kind, std::string(uam::paths::kPendingGitWorktreeIsolationKind));
	UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.empty());
	UAM_ASSERT(!task->saved.has_value());
	const fs::path artifact_root = fixture.app.data_root / "worktrees";
	if (fs::exists(artifact_root))
	{
		for (const auto& entry : fs::recursive_directory_iterator(artifact_root))
		{
			UAM_ASSERT(entry.path().filename().string().find("managed-repository-") != 0);
			UAM_ASSERT(entry.is_directory() && !entry.is_symlink());
		}
	}
	witness.AssertPreserved(source);
	UAM_ASSERT_EQ(FirstSendGitOutput(source, "for-each-ref " + ShellQuoteForTest("--format=%(refname) %(objectname)")), witness.original_refs);
	AssertUnbornGlobalBaseAuthoredQueue(chat, queued);
	const auto saved = ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id);
	UAM_ASSERT(saved && saved->workspace_worktree_directory.empty());
	AssertUnbornGlobalBaseAuthoredQueue(*saved, queued);
	fixture.AssertForeignSurvivors();
	UAM_ASSERT(fixture.app.acp_sessions.empty() && fixture.app.cli_terminals.empty());
}


UAM_TEST(WorktreeLaunchUnbornIgnoredDependenciesPreserveQueuedInput)
{
	LaunchFixture fixture;
	const fs::path source = SetFirstSendUnbornSource(fixture);
	const fs::path plugin = source / ".build/checkouts/swift-argument-parser/Plugins";
	fs::create_directories(plugin);
	UAM_ASSERT(uam::io::WriteTextFile(source / ".gitignore", ".build/\n"));
	fs::create_directory_symlink(fixture.foreign, plugin / "GenerateCommon");
	const std::string original_head = ReadFile(source / ".git/HEAD");
	ChatSession& chat = fixture.app.chats.front();
	uam::AcpQueuedUserPromptState queued; queued.id = "one-authored-workspace-input";
	queued.text = "Prepare this workspace once; do not send from this fixture.";
	chat.acp_queued_prompts = {queued}; chat.acp_queue_held = true;
	const auto messages = chat.messages;
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Pending);
	const auto task = fixture.app.worktree_launch_preparations.at(chat.id);
	fixture.WaitForWorker(task); (void)uam::PollWorktreeLaunchPreparations(fixture.app);
	UAM_ASSERT(task->merged);
	fixture.WaitForSave(task); UAM_ASSERT(*task->saved);
	UAM_ASSERT_EQ(uam::PrepareWorktreeForLaunch(fixture.app, chat).state, uam::WorktreeLaunchPreparationState::Ready);
	UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "unborn.txt"), std::string("uncommitted first-send survivor\n"));
	UAM_ASSERT(!fs::exists(fs::path(chat.workspace_worktree_directory) / ".build"));
	UAM_ASSERT_EQ(chat.messages, messages);
	UAM_ASSERT_EQ(chat.acp_queued_prompts, (std::vector<uam::AcpQueuedUserPromptState>{queued}));
	UAM_ASSERT(chat.acp_queue_held && chat.acp_dispatched_queued_prompt_count == 0);
	UAM_ASSERT(fixture.app.acp_sessions.empty());
	AssertFirstSendUnbornSourcePreserved(fixture, source, original_head);
}
