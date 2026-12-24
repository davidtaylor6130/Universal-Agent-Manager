#include "test_harness.h"
#include "common/runtime/acp/acp_goal_loop.h"
#include "common/runtime/acp/acp_session_internal.h"

using namespace uam_test;

UAM_TEST(TurnCheckpointPreservesUserStagingIntroducedAfterCleanPreflight)
{
	TempDir temp("uam-checkpoint-midturn-staging");
	const fs::path repo = temp.root / "repo";
	fs::create_directories(repo);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repo.string())));
	UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
	UAM_ASSERT(RunGitForTest(repo, "config core.autocrlf false"));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "user.txt", "before\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "agent.txt", "before\n"));
	UAM_ASSERT(RunGitForTest(repo, "add -A"));
	UAM_ASSERT(RunGitForTest(repo, "commit -m initial"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatFolder folder;
	folder.id = "folder";
	folder.directory = repo.string();
	app.folders.push_back(folder);
	ChatSession chat = ChatDomainService().CreateNewChat(folder.id, "codex-cli");
	chat.id = "midturn-staging";
	chat.workspace_directory = repo.string();
	chat.messages.push_back(Message{MessageRole::User, "Change agent.txt"});
	chat.messages.push_back(Message{MessageRole::Assistant, "Done"});
	app.chats.push_back(std::move(chat));
	uam::GitWorktreeService service;
	UAM_ASSERT(service.CreateForChat(app, app.chats.front()).ok);
	ChatSession& isolated = app.chats.front();
	const fs::path worktree = isolated.workspace_worktree_directory;
	UAM_ASSERT(service.CanCheckpointTurn(app, isolated));
	const auto git_output = [&worktree](const std::string& args)
	{
		const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(worktree.string()) + " " + args, 120000);
		UAM_ASSERT(result.ok);
		return result.output;
	};
	const std::string original_head = git_output("rev-parse HEAD");
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "user.txt", "User staging during provider turn\n"));
	UAM_ASSERT(RunGitForTest(worktree, "add user.txt"));
	const std::string original_staging = git_output("diff --cached --binary");
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "agent.txt", "Assistant edit\n"));
	const uam::GitTurnCheckpointResult checkpoint = service.CreateTurnCheckpoint(app, isolated, 1);
	UAM_ASSERT(!checkpoint.changed);
	UAM_ASSERT(checkpoint.message.find("staged") != std::string::npos);
	UAM_ASSERT_EQ(git_output("rev-parse HEAD"), original_head);
	UAM_ASSERT_EQ(git_output("diff --cached --binary"), original_staging);
	UAM_ASSERT_EQ(ReadFile(worktree / "user.txt"), std::string("User staging during provider turn\n"));
	UAM_ASSERT_EQ(ReadFile(worktree / "agent.txt"), std::string("Assistant edit\n"));
	UAM_ASSERT(isolated.messages[1].checkpoint_sha.empty());
	UAM_ASSERT_EQ(ReadFile(repo / "user.txt"), std::string("before\n"));
}

UAM_TEST(TurnCheckpointLeavesAttachmentCopiesOutOfItsCommit)
{
	for (const bool uam_folder_ignored : {false, true})
	{
		TempDir temp("uam-checkpoint-attachment-copy");
		const fs::path repo = temp.root / "repo";
		fs::create_directories(repo);
		UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repo.string())));
		UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
		UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
		UAM_ASSERT(RunGitForTest(repo, "config core.autocrlf false"));
		UAM_ASSERT(uam::io::WriteTextFile(repo / "agent.txt", "before\n"));
		if (uam_folder_ignored) UAM_ASSERT(uam::io::WriteTextFile(repo / ".gitignore", "/.UAM\n"));
		UAM_ASSERT(RunGitForTest(repo, "add -A"));
		UAM_ASSERT(RunGitForTest(repo, "commit -m initial"));
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		ChatFolder folder;
		folder.id = "folder";
		folder.directory = repo.string();
		app.folders.push_back(folder);
		ChatSession chat = ChatDomainService().CreateNewChat(folder.id, "codex-cli");
		chat.id = "attachment-copy";
		chat.workspace_directory = repo.string();
		chat.messages.push_back(Message{MessageRole::User, "Change agent.txt"});
		chat.messages.push_back(Message{MessageRole::Assistant, "Done"});
		app.chats.push_back(std::move(chat));
		uam::GitWorktreeService service;
		UAM_ASSERT(service.CreateForChat(app, app.chats.front()).ok);
		ChatSession& isolated = app.chats.front();
		const fs::path worktree = isolated.workspace_worktree_directory;
		const std::string relative = ".UAM/attachments/attachment-copy/1-0-notes.txt";
		fs::create_directories((worktree / relative).parent_path());
		UAM_ASSERT(uam::io::WriteTextFile(worktree / relative, "private notes\n"));
		const auto git_output = [&worktree](const std::string& args)
		{
			const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(worktree.string()) + " " + args, 120000);
			UAM_ASSERT(result.ok);
			return result.output;
		};
		const std::string original_head = git_output("rev-parse HEAD");

		UAM_ASSERT(service.CanCheckpointTurn(app, isolated));
		const uam::GitTurnCheckpointResult only_copy = service.CreateTurnCheckpoint(app, isolated, 1);
		UAM_ASSERT(only_copy.ok);
		UAM_ASSERT(!only_copy.changed);
		UAM_ASSERT_EQ(git_output("rev-parse HEAD"), original_head);

		UAM_ASSERT(uam::io::WriteTextFile(worktree / "agent.txt", "Assistant edit\n"));
		const uam::GitTurnCheckpointResult with_edit = service.CreateTurnCheckpoint(app, isolated, 1);
		UAM_ASSERT(with_edit.ok);
		UAM_ASSERT(with_edit.changed);
		const std::string committed = git_output("show --name-only --format= HEAD");
		UAM_ASSERT(committed.find("agent.txt") != std::string::npos);
		UAM_ASSERT(committed.find(".UAM") == std::string::npos);
		UAM_ASSERT_EQ(ReadFile(worktree / relative), std::string("private notes\n"));
		UAM_ASSERT(service.PreviewTurnRollback(app, isolated, 1).ok);
	}
}

UAM_TEST(InternalCommitsAreNotSignedWhenTheUserSignsTheirOwn)
{
	TempDir temp("uam-checkpoint-signing");
	const fs::path source = temp.root / "source";
	UAM_ASSERT(uam::io::WriteTextFile(source / "agent.txt", "before\n"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.settings.git_snapshot_plain_folders = true;
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = source.string();
	chat.messages.push_back(Message{MessageRole::User, "Change agent.txt"});
	chat.messages.push_back(Message{MessageRole::Assistant, "Done"});
	app.chats.push_back(std::move(chat));
	// Signing that always fails stands in for a key that asks for a passphrase no one can type.
	const ScopedEnvVar signing("GIT_CONFIG_PARAMETERS", "'commit.gpgsign=true' 'gpg.program=uam-no-such-signer'");
	uam::GitWorktreeService service;
	ChatSession& isolated = app.chats.front();
	const uam::GitWorktreeOperationResult created = service.CreateForChat(app, isolated);
	if (!created.ok) throw TestFailure(created.message);
	const fs::path worktree = isolated.workspace_worktree_directory;
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "agent.txt", "Assistant edit\n"));
	const uam::GitTurnCheckpointResult checkpoint = service.CreateTurnCheckpoint(app, isolated, 1);
	if (!checkpoint.changed) throw TestFailure(checkpoint.message);
	// A commit made by the user or their agent still follows their settings.
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "agent.txt", "User edit\n"));
	UAM_ASSERT(!RunGitForTest(worktree, "commit -am mine"));
	UAM_ASSERT(!RunGitForTest(worktree, "config --local --get commit.gpgsign"));
}

namespace
{
	/// A chat in its own worktree whose turns run through the same preflight and completion steps as a real one.
	struct TurnFixture
	{
		TempDir temp{"uam-turn-commits"};
		fs::path repo = temp.root / "repo";
		uam::AppState app;
		uam::GitWorktreeService service;
		fs::path worktree;

		TurnFixture()
		{
			fs::create_directories(repo);
			UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repo.string())));
			UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
			UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
			UAM_ASSERT(RunGitForTest(repo, "config core.autocrlf false"));
			UAM_ASSERT(uam::io::WriteTextFile(repo / "app.txt", "before\n"));
			UAM_ASSERT(RunGitForTest(repo, "add -A"));
			UAM_ASSERT(RunGitForTest(repo, "commit -m initial"));
			app.data_root = temp.root / "data";
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			ChatFolder folder;
			folder.id = "folder";
			folder.directory = repo.string();
			app.folders.push_back(folder);
			ChatSession chat = ChatDomainService().CreateNewChat(folder.id, "codex-cli");
			chat.id = "turn-commits";
			chat.workspace_directory = repo.string();
			app.chats.push_back(std::move(chat));
			UAM_ASSERT(service.CreateForChat(app, app.chats.front()).ok);
			worktree = app.chats.front().workspace_worktree_directory;
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = app.chats.front().id;
			session->provider_id = "codex-cli";
			session->running = true;
			app.acp_sessions.push_back(std::move(session));
		}

		ChatSession& Chat() { return *ChatDomainService().FindChatById(app, "turn-commits"); }

		std::string Git(const std::string& args) const
		{
			const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(worktree.string()) + " " + args, 120000);
			UAM_ASSERT(result.ok);
			return uam::strings::Trim(result.output);
		}

		void Commit(const std::string& file, const std::string& subject) const
		{
			UAM_ASSERT(uam::io::WriteTextFile(worktree / file, subject + "\n"));
			UAM_ASSERT(RunGitForTest(worktree, "add " + file));
			UAM_ASSERT(RunGitForTest(worktree, "commit -m " + ShellQuoteForTest(subject)));
		}

		void Settle()
		{
			for (int attempt = 0; attempt < 2000 && !app.turn_checkpoint_tasks.empty(); ++attempt)
			{
				(void)uam::acp_detail::PollTurnCheckpointTasks(app, nullptr);
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			UAM_ASSERT(app.turn_checkpoint_tasks.empty());
		}

		/// Returns the index of the turn's reply.
		int Turn(const std::function<void()>& work, const bool finishes = true)
		{
			uam::AcpSessionState& session = *app.acp_sessions.front();
			Chat().messages.push_back(Message{MessageRole::User, "Question " + std::to_string(Chat().messages.size())});
			session.turn_user_message_index = session.turn_first_user_message_index = static_cast<int>(Chat().messages.size()) - 1;
			session.processing = true;
			session.queued_prompt = "Held until the worktree was read.";
			++session.turn_serial;
			UAM_ASSERT(uam::acp_detail::ScheduleTurnCheckpointPreflight(app, session, Chat()));
			Settle();
			session.queued_prompt.clear();
			work();
			Chat().messages.push_back(Message{MessageRole::Assistant, "Reply " + std::to_string(Chat().messages.size())});
			const int reply = static_cast<int>(Chat().messages.size()) - 1;
			session.current_assistant_message_index = session.turn_assistant_message_index = reply;
			uam::acp_detail::CompletePromptTurnAndHandleGoalLoop(app, session, Chat(), "ready", nullptr, finishes);
			Settle();
			return reply;
		}
	};
}

UAM_TEST(TurnRollbackNamesTheAgentsCommitsAndUndoesThemOnlyWhenAsked)
{
	if (!GitAvailableForTests()) return;
	TurnFixture fixture;
	const std::string start = fixture.Git("rev-parse HEAD");
	std::string committed;
	const auto commit_and_leave_more = [&](const std::string& file)
	{
		fixture.Commit(file + ".txt", "Add " + file);
		committed = fixture.Git("rev-parse HEAD");
		UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "left.txt", "left\n"));
	};
	int reply = fixture.Turn([&] { commit_and_leave_more("made"); });
	uam::GitTurnCheckpointResult preview = fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), reply);
	UAM_ASSERT(preview.ok && preview.reaches_turn_start);
	UAM_ASSERT_EQ(preview.parent_sha, start);
	UAM_ASSERT_EQ(preview.commits.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(preview.commits[0].ends_with(" Add made"));
	UAM_ASSERT(preview.undo_commits_blocked.empty());
	UAM_ASSERT(preview.diff.find("1\t0\tleft.txt\n") != std::string::npos && preview.diff.find("\tmade.txt\n") != std::string::npos);
	UAM_ASSERT(preview.diff_keeping_commits.find("made.txt") == std::string::npos && preview.diff_keeping_commits.find("left.txt") != std::string::npos);

	const uam::GitTurnCheckpointResult kept = fixture.service.RollbackTurn(fixture.app, fixture.Chat(), reply);
	UAM_ASSERT(kept.ok);
	UAM_ASSERT_EQ(kept.message, std::string("Rolled back this turn's uncommitted changes. 1 commit made during it was kept."));
	UAM_ASSERT_EQ(fixture.Git("rev-parse HEAD"), committed);
	UAM_ASSERT(fs::exists(fixture.worktree / "made.txt") && !fs::exists(fixture.worktree / "left.txt"));
	UAM_ASSERT_EQ(fixture.Chat().messages[reply].workspace_head_sha, committed);

	// A turn that only committed can be rolled back too, but not while its commit is kept.
	reply = fixture.Turn([&] { fixture.Commit("second.txt", "Add second"); });
	preview = fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), reply);
	UAM_ASSERT(preview.ok && preview.diff_keeping_commits.empty());
	UAM_ASSERT_EQ(preview.commits.size(), static_cast<std::size_t>(1));
	UAM_ASSERT(!fixture.service.RollbackTurn(fixture.app, fixture.Chat(), reply).ok);
	UAM_ASSERT(fs::exists(fixture.worktree / "second.txt"));
	const uam::GitTurnCheckpointResult undone = fixture.service.RollbackTurn(fixture.app, fixture.Chat(), reply, true);
	UAM_ASSERT(undone.ok);
	UAM_ASSERT_EQ(undone.message, std::string("Rolled the isolated worktree back to before this turn and undid 1 commit made during it."));
	UAM_ASSERT_EQ(fixture.Git("rev-parse HEAD"), committed);
	UAM_ASSERT(!fs::exists(fixture.worktree / "second.txt"));

	// Once others can have the commit it stays, whatever was asked.
	const fs::path remote = fixture.temp.root / "remote.git";
	UAM_ASSERT(RunTestCommand("git init --bare " + ShellQuoteForTest(remote.string())));
	UAM_ASSERT(RunGitForTest(fixture.worktree, "remote add origin " + ShellQuoteForTest(remote.string())));
	reply = fixture.Turn([&]
	{
		commit_and_leave_more("shared");
		UAM_ASSERT(RunGitForTest(fixture.worktree, "push origin HEAD:refs/heads/shared"));
		UAM_ASSERT(RunGitForTest(fixture.worktree, "fetch origin"));
	});
	UAM_ASSERT_EQ(fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), reply).undo_commits_blocked, std::string("Already pushed."));
	UAM_ASSERT(RunGitForTest(fixture.worktree, "update-ref -d refs/remotes/origin/shared"));
	UAM_ASSERT(RunGitForTest(fixture.worktree, "update-ref refs/remotes/svn/trunk HEAD~1"));
	UAM_ASSERT_EQ(fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), reply).undo_commits_blocked, std::string("Already published to SVN."));
	UAM_ASSERT(!fixture.service.RollbackTurn(fixture.app, fixture.Chat(), reply, true).ok);
	UAM_ASSERT(fs::exists(fixture.worktree / "left.txt"));
	UAM_ASSERT(fixture.service.RollbackTurn(fixture.app, fixture.Chat(), reply).ok);
	UAM_ASSERT_EQ(fixture.Git("rev-parse HEAD"), committed);
	UAM_ASSERT(RunGitForTest(fixture.worktree, "update-ref -d refs/remotes/svn/trunk"));

	// UAM's own checkpoint stays as well once it was pushed with the branch.
	reply = fixture.Turn([&] { UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "edited.txt", "edited\n")); });
	UAM_ASSERT(fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), reply).ok);
	UAM_ASSERT(RunGitForTest(fixture.worktree, "push origin HEAD:refs/heads/edited"));
	UAM_ASSERT_EQ(fixture.service.RollbackTurn(fixture.app, fixture.Chat(), reply).message, std::string("Already pushed. This turn can no longer be rolled back."));
	UAM_ASSERT(fs::exists(fixture.worktree / "edited.txt"));

	// A clone of one branch keeps no reference for a push to another, and a server that cannot be asked is no permission.
	UAM_ASSERT(RunGitForTest(fixture.worktree, "config --replace-all remote.origin.fetch +refs/heads/main:refs/remotes/origin/main"));
	reply = fixture.Turn([&] { fixture.Commit("narrow.txt", "Add narrow"); });
	UAM_ASSERT(fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), reply).undo_commits_blocked.empty());
	UAM_ASSERT(RunGitForTest(fixture.worktree, "push origin HEAD:refs/heads/narrow"));
	UAM_ASSERT_EQ(fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), reply).undo_commits_blocked, std::string("Already pushed."));
	UAM_ASSERT(RunGitForTest(fixture.worktree, "remote set-url origin " + ShellQuoteForTest((fixture.temp.root / "gone.git").string())));
	UAM_ASSERT_EQ(fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), reply).undo_commits_blocked, std::string("UAM could not check whether the commits were pushed."));
	// Only the commits are in doubt: a turn without any still rolls back.
	reply = fixture.Turn([&] { UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "offline.txt", "offline\n")); });
	UAM_ASSERT(fixture.service.RollbackTurn(fixture.app, fixture.Chat(), reply).ok);
	UAM_ASSERT(!fs::exists(fixture.worktree / "offline.txt"));
}

UAM_TEST(TurnRollbackInABranchedChatTreatsInheritedCheckpointsAsUamsOwn)
{
	if (!GitAvailableForTests()) return;
	TurnFixture fixture;
	const std::string start = fixture.Git("rev-parse HEAD");
	const auto branch_from = [&](const int message_index) -> ChatSession&
	{
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
		UAM_ASSERT(ChatDomainService().CreateBranchFromMessage(fixture.app, "turn-commits", message_index));
		return *ChatDomainService().FindChatById(fixture.app, ChatDomainService().SelectedChat(fixture.app)->id);
	};
	const int edited = fixture.Turn([&] { UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "edited.txt", "edited\n")); });
	const uam::GitTurnCheckpointResult original = fixture.service.PreviewTurnRollback(fixture.app, fixture.Chat(), edited);
	UAM_ASSERT(original.ok && original.commits.empty() && original.reaches_turn_start);
	fixture.Turn([] {});
	{
		ChatSession& branch = branch_from(edited + 1);
		UAM_ASSERT(branch.id != "turn-commits");
		const fs::path worktree = uam::paths::PathFromUtf8(branch.workspace_worktree_directory);
		UAM_ASSERT(worktree != fixture.worktree && fs::exists(worktree / "edited.txt"));
		const uam::GitTurnCheckpointResult inherited = fixture.service.PreviewTurnRollback(fixture.app, branch, edited);
		UAM_ASSERT(inherited.ok && inherited.commits.empty() && inherited.reaches_turn_start);
		UAM_ASSERT_EQ(inherited.diff, original.diff);
		const uam::GitTurnCheckpointResult rolled = fixture.service.RollbackTurn(fixture.app, branch, edited);
		if (!rolled.ok) uam_test::Fail(rolled.message.c_str(), __FILE__, __LINE__);
		UAM_ASSERT_EQ(rolled.head_sha, start);
		UAM_ASSERT(!fs::exists(worktree / "edited.txt") && fs::exists(fixture.worktree / "edited.txt"));
	}

	// The agent's own commits are still named, also one whose message copies the wording of a checkpoint.
	const int mixed = fixture.Turn([&]
	{
		fixture.Commit("made.txt", "Add made");
		UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "left.txt", "left\n"));
	});
	const int copied = fixture.Turn([&] { fixture.Commit("copied.txt", "UAM checkpoint: other-chat turn 1"); });
	fixture.Turn([] {});
	{
		ChatSession& branch = branch_from(mixed + 1);
		const uam::GitTurnCheckpointResult preview = fixture.service.PreviewTurnRollback(fixture.app, branch, mixed);
		UAM_ASSERT(preview.ok);
		UAM_ASSERT_EQ(preview.commits.size(), std::size_t{1});
		UAM_ASSERT(preview.commits.front().ends_with(" Add made"));
		UAM_ASSERT(preview.diff_keeping_commits.find("left.txt") != std::string::npos && preview.diff_keeping_commits.find("made.txt") == std::string::npos);
	}
	ChatSession& branch = branch_from(copied + 1);
	UAM_ASSERT_EQ(fixture.service.PreviewTurnRollback(fixture.app, branch, copied).commits.size(), std::size_t{1});
}

UAM_TEST(TurnRollbackKeepsAFileTheTurnStoppedTracking)
{
	if (!GitAvailableForTests()) return;
	TurnFixture fixture;
	fixture.Turn([&] { fixture.Commit("local.env", "Add settings"); });
	const int reply = fixture.Turn([&]
	{
		UAM_ASSERT(RunGitForTest(fixture.worktree, "rm --cached local.env"));
		fixture.Commit(".gitignore", "local.env");
	});
	UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "local.env", "private value\n"));
	const uam::GitTurnCheckpointResult refused = fixture.service.RollbackTurn(fixture.app, fixture.Chat(), reply, true);
	UAM_ASSERT(!refused.ok && refused.message.find("local.env") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.worktree / "local.env"), std::string("private value\n"));
}

UAM_TEST(BranchFromAStoppedOrInterruptedMessageKeepsTheCommitsBeforeIt)
{
	if (!GitAvailableForTests()) return;
	enum class Ending { Stopped, Interrupted, StoppedBeforeTheCheck };
	for (const Ending ending : {Ending::Stopped, Ending::Interrupted, Ending::StoppedBeforeTheCheck})
	{
		TurnFixture fixture;
		fixture.Turn([&] { fixture.Commit("first.txt", "Add first"); });
		fixture.Commit("between.txt", "Add between");
		uam::AcpSessionState& session = *fixture.app.acp_sessions.front();
		fixture.Chat().messages.push_back(Message{MessageRole::User, "Never finished"});
		const int message = static_cast<int>(fixture.Chat().messages.size()) - 1;
		session.turn_user_message_index = session.turn_first_user_message_index = message;
		session.processing = true;
		session.queued_prompt = "Never finished";
		++session.turn_serial;
		UAM_ASSERT(uam::acp_detail::ScheduleTurnCheckpointPreflight(fixture.app, session, fixture.Chat()));
		// What Stop leaves behind while the provider still has to confirm it.
		const auto stop = [&]
		{
			uam::acp_detail::CancelTurnCheckpointTasksForChat(fixture.app, "turn-commits");
			session.queued_prompt.clear();
			session.processing = false;
			session.cancel_requested = true;
		};
		if (ending == Ending::StoppedBeforeTheCheck) stop();
		fixture.Settle();
		if (ending == Ending::Stopped)
		{
			fixture.Chat().provider_id = session.provider_id = "gemini-cli";
			session.protocol_kind = "gemini-acp";
			session.session_ready = true;
			session.session_id = "stopped-turn";
			session.prompt_request_id = 7;
			session.pending_request_methods[7] = "session/prompt";
			stop();
			UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, session, fixture.Chat(), R"({"jsonrpc":"2.0","id":7,"result":{"stopReason":"cancelled"}})"));
			UAM_ASSERT(!session.cancel_requested);
		}
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
		if (ending == Ending::Interrupted)
		{
			const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, "turn-commits", true);
			UAM_ASSERT(saved.has_value());
			fixture.app.acp_sessions.clear();
			fixture.Chat() = *saved;
		}

		UAM_ASSERT(ChatDomainService().CreateBranchFromMessage(fixture.app, "turn-commits", message));
		const fs::path folder = ChatDomainService().SelectedChat(fixture.app)->workspace_worktree_directory;
		UAM_ASSERT(folder != fixture.worktree && fs::exists(folder / "first.txt"));
		// Stopped before UAM could read the commit, the branch says that some may be missing.
		const bool recorded = ending != Ending::StoppedBeforeTheCheck;
		UAM_ASSERT_EQ(fs::exists(folder / "between.txt"), recorded);
		UAM_ASSERT_EQ(fixture.app.status_line.find("UAM has no record of the exact commit") == std::string::npos, recorded);
	}
}

UAM_TEST(BranchFromAMessageKeepsTheAgentsOwnCommits)
{
	if (!GitAvailableForTests()) return;
	TurnFixture fixture;
	// The second turn starts with a file already uncommitted and the third is cancelled, so neither gets a checkpoint.
	const int first = fixture.Turn([&] { fixture.Commit("first.txt", "Add first"); });
	UAM_ASSERT(uam::io::WriteTextFile(fixture.worktree / "loose.txt", "loose\n"));
	const int second = fixture.Turn([&] { fixture.Commit("second.txt", "Add second"); });
	UAM_ASSERT(fixture.Chat().messages[second].checkpoint_sha.empty());
	const int third = fixture.Turn([&] { fixture.Commit("third.txt", "Add third"); }, false);
	fixture.Turn([] {});
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(fixture.app.data_root, "turn-commits", true);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->messages[second].workspace_head_sha, fixture.Chat().messages[second].workspace_head_sha);
	UAM_ASSERT_EQ(saved->messages[second - 1].workspace_head_sha, fixture.Chat().messages[first].workspace_head_sha);

	const auto branch_files = [&](const int message_index)
	{
		UAM_ASSERT(ChatDomainService().CreateBranchFromMessage(fixture.app, "turn-commits", message_index));
		const fs::path folder = ChatDomainService().SelectedChat(fixture.app)->workspace_worktree_directory;
		std::string files;
		for (const char* name : {"first", "second", "third"}) files += fs::exists(folder / (std::string(name) + ".txt")) ? '1' : '0';
		return files;
	};
	const std::string unrecorded = "UAM has no record of the exact commit";
	UAM_ASSERT_EQ(branch_files(0), std::string("000"));
	UAM_ASSERT_EQ(branch_files(first + 1), std::string("100"));
	UAM_ASSERT_EQ(branch_files(second + 1), std::string("110"));
	UAM_ASSERT_EQ(branch_files(third + 1), std::string("111"));
	UAM_ASSERT(fixture.app.status_line.find(unrecorded) == std::string::npos);

	// Without a record the branch starts from the last one before it, and says so.
	for (const int index : {second, second + 1, third + 1}) fixture.Chat().messages[index].workspace_head_sha.clear();
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
	UAM_ASSERT_EQ(branch_files(second + 1), std::string("100"));
	UAM_ASSERT(fixture.app.status_line.find(unrecorded) != std::string::npos);

	// A recorded commit that Git has since removed does not stop the branch.
	fixture.Chat().messages[second].workspace_head_sha = std::string(40, 'd');
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.Chat()));
	UAM_ASSERT_EQ(branch_files(second + 1), std::string("100"));
	UAM_ASSERT(fixture.app.status_line.find(unrecorded) != std::string::npos);
}
