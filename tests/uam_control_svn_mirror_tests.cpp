// SVN through Git agent requests (#521) through the UAM tool server: svn_publish_preview, svn_pull and svn_publish,
// their card below YOLO and what Allow may publish. Real svn and git against a disposable file:// repository; POSIX only
// like the other real-svn snapshot cases.
#include "test_harness.h"
#include "app/svn_git_mirror_service.h"
#include "app/uam_control_service.h"
#include "common/config/execution_host_config.h"
#include "common/utils/io_utils.h"
#include "common/utils/time_utils.h"

#include <chrono>
#include <thread>

using namespace uam_test;

namespace
{
	std::string CommandOutput(const std::string& command)
	{
		return uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand(command, 120000).output);
	}

	/// A local chat working through the SVN mirror, with one UAM capability on a live session.
	struct SvnMirrorToolFixture
	{
		TempDir temp{"uam-control-svn-mirror"};
		uam::AppState app;
		fs::path repository, checkout, chat_repository, worktree;
		std::string url;

		SvnMirrorToolFixture()
		{
			repository = temp.root / "repository";
			checkout = temp.root / "checkout";
			chat_repository = temp.root / "chat-repository";
			worktree = temp.root / "chat-worktree";
			app.data_root = temp.root / "data";
			fs::create_directories(app.data_root);
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			app.settings.git_enabled = true;
			app.settings.svn_enabled = true;
			UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
			url = SvnFileUrlForTest(repository);
			UAM_ASSERT(RunTestCommand("svn mkdir --non-interactive -m layout " + ShellQuoteForTest(url + "/trunk")));
			UAM_ASSERT(RunTestCommand("svn checkout --non-interactive " + ShellQuoteForTest(url + "/trunk") + " " + ShellQuoteForTest(checkout.string())));
			UAM_ASSERT(uam::io::WriteTextFile(checkout / "README.txt", "hello\n"));
			UAM_ASSERT(RunTestCommand("svn add --non-interactive -- " + ShellQuoteForTest((checkout / "README.txt").string() + "@")));
			UAM_ASSERT(RunTestCommand("svn commit --non-interactive -m initial -- " + ShellQuoteForTest(checkout.string() + "@")));
			UAM_ASSERT(RunTestCommand("svn update --non-interactive -- " + ShellQuoteForTest(checkout.string() + "@")));
			const auto created = uam::CreateSvnGitMirrorChatRepository({app.data_root, checkout}, chat_repository, uam::CreateSvnGitMirrorRunner());
			UAM_ASSERT(created.ok);
			UAM_ASSERT(RunGitForTest(chat_repository, "worktree add -q -b uam/agent " + ShellQuoteForTest(worktree.string()) + " " + created.start_commit));
			ChatSession chat;
			chat.id = "svn-chat";
			chat.title = "SVN work";
			chat.provider_id = "codex-cli";
			chat.approval_mode = "acceptEdits";
			chat.command_safety_tier = "off";
			chat.execution_host_id = "local";
			chat.workspace_directory = checkout.string();
			chat.workspace_source_directory = checkout.string();
			chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
			chat.workspace_worktree_directory = worktree.string();
			chat.workspace_branch_name = "uam/agent";
			chat.uam_control_enabled = true;
			chat.uam_agent_id = "build";
			app.chats.push_back(chat);
			uam::UamControlCapability capability;
			capability.id = "svn-capability";
			capability.directory = temp.root / capability.id;
			fs::create_directories(capability.directory / "responses");
			fs::create_directories(capability.directory / "requests");
			capability.chat_id = chat.id;
			capability.session_chat_id = chat.id;
			capability.provider_id = "codex-cli";
			capability.agent_id = "build";
			capability.expires_at_epoch_ms = uam::time::SystemEpochMillisecondsNow() + 3600000;
			app.uam_control_capabilities.push_back(capability);
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = chat.id;
			session->provider_id = "codex-cli";
			session->running = true;
			session->active_uam_agent_workspace_access = "write";
			session->uam_control_capability_id = capability.id;
			app.acp_sessions.push_back(std::move(session));
		}

		ChatSession& Chat() { return app.chats.front(); }
		uam::UamControlCapability& Capability() { return app.uam_control_capabilities.front(); }
		long long Youngest() { return std::stoll(CommandOutput("svnlook youngest " + ShellQuoteForTest(repository.string()))); }

		void Commit(const std::string& file, const std::string& subject)
		{
			UAM_ASSERT(uam::io::WriteTextFile(worktree / file, subject + "\n"));
			UAM_ASSERT(RunGitForTest(worktree, "add -- " + ShellQuoteForTest(file)));
			UAM_ASSERT(RunGitForTest(worktree, "commit -q -m " + ShellQuoteForTest(subject)));
		}

		nlohmann::json Call(const std::string& request_id, const std::string& method, nlohmann::json arguments = nlohmann::json::object())
		{
			return uam::UamControlService::HandleRequestForTests(app, Capability().id,
			    {{"requestId", request_id}, {"method", method}, {"arguments", std::move(arguments)}}, uam::time::SystemEpochMillisecondsNow());
		}

		/// Runs the ordinary poll until the worker's reply file is written, then reads and removes it.
		nlohmann::json AwaitReply(const std::string& request_id)
		{
			const fs::path reply = Capability().directory / "responses" / (request_id + ".json");
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
			while (!fs::exists(reply) && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::UamControlService::ProcessPendingRequests(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			std::string text;
			UAM_ASSERT(uam::io::TryReadTextFile(reply, text));
			fs::remove(reply);
			return nlohmann::json::parse(text);
		}

		nlohmann::json Preview(const std::string& request_id)
		{
			UAM_ASSERT(Call(request_id, "svn_publish_preview").value("pendingBackgroundRead", false));
			const nlohmann::json reply = AwaitReply(request_id);
			UAM_ASSERT(reply.value("ok", false));
			return reply["result"];
		}

		static nlohmann::json Ids(const nlohmann::json& preview)
		{
			nlohmann::json ids = nlohmann::json::array();
			for (const auto& commit : preview["commits"]) ids.push_back(commit["commit"]);
			return ids;
		}

		/// Makes the next `svn commit` wait inside SVN until ReleaseCommit, so a case can act while it runs.
		void HoldCommits()
		{
			const fs::path hook = repository / "hooks" / "pre-commit";
			UAM_ASSERT(uam::io::WriteTextFile(hook, "#!/bin/sh\ntouch \"$1/held\"\nwhile [ ! -e \"$1/released\" ]; do sleep 0.05; done\nexit 0\n"));
			fs::permissions(hook, fs::perms::owner_all, fs::perm_options::add);
		}
		void AwaitHeldCommit()
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			while (!fs::exists(repository / "held") && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
			UAM_ASSERT(fs::exists(repository / "held"));
		}
		void ReleaseCommit() { UAM_ASSERT(uam::io::WriteTextFile(repository / "released", "")); }

		/// Allows a publish of every commit and returns once its first `svn commit` is running.
		void StartHeldPublish(const std::string& request_id)
		{
			const nlohmann::json preview = Preview(request_id + "-preview");
			HoldCommits();
			UAM_ASSERT(Call(request_id, "svn_publish", {{"commits", Ids(preview)}}).value("pendingApproval", false));
			Answer("Allow");
			AwaitHeldCommit();
		}

		void DrainBackgroundWork()
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
			while (!app.uam_control_background_reads.empty() && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::UamControlService::ProcessPendingRequests(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			UAM_ASSERT(app.uam_control_background_reads.empty());
		}

		/// The first commit is in SVN, the second is not, and the audit and the user's notice both say so.
		void RequireStoppedAfterTheFirst(const std::string& request_id)
		{
			UAM_ASSERT_EQ(Youngest(), 3LL);
			const auto records = std::ranges::count_if(Chat().uam_control_audit, [&](const auto& record) { return record.request_id == request_id; });
			UAM_ASSERT_EQ(records, std::ptrdiff_t{1});
			const auto record = std::ranges::find(Chat().uam_control_audit, request_id, &UamControlAuditRecord::request_id);
			UAM_ASSERT_EQ(record->method, std::string("svn_publish"));
			UAM_ASSERT_EQ(record->result, std::string("rejected"));
			UAM_ASSERT_EQ(record->provider_id, std::string("codex-cli"));
			UAM_ASSERT_EQ(record->reason, std::string("Publishing to SVN was stopped. Already in SVN: 1 of 2 commits (r3)."));
			UAM_ASSERT_EQ(app.status_line, "SVN publish in \"SVN work\": " + record->reason);
			const auto saved = ChatRepository::LoadLocalChats(app.data_root);
			const auto chat = std::ranges::find(saved, Chat().id, &ChatSession::id);
			UAM_ASSERT(chat != saved.end() && std::ranges::any_of(chat->uam_control_audit, [&](const auto& entry) { return entry.request_id == request_id; }));
		}

		void Answer(const std::string& answer)
		{
			const auto card = uam::UamControlService::PendingApprovalForChat(app, Chat().id);
			UAM_ASSERT(card.has_value());
			std::string error;
			UAM_ASSERT(uam::UamControlService::ResolveApproval(app, Chat().id, card->request_id_json, {{"uamTool", {answer}}}, &error));
		}
	};

	bool SvnMirrorToolsCanRun()
	{
#ifdef _WIN32
		std::fprintf(stderr, "SKIP real-svn case: SVN through Git is POSIX only for now\n");
		return false;
#else
		return RealSvnAvailable() && GitAvailableForTests();
#endif
	}
}

UAM_TEST(BranchingAnSvnMirrorChatKeepsPullPublishAndIgnoreRules)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	UAM_ASSERT(RunTestCommand("svn propset --non-interactive -q svn:ignore build -- " + ShellQuoteForTest(f.checkout.string() + "@")));
	UAM_ASSERT(RunTestCommand("svn commit --non-interactive -q -m ignore -- " + ShellQuoteForTest(f.checkout.string() + "@")));
	UAM_ASSERT(RunTestCommand("svn update --non-interactive -q -- " + ShellQuoteForTest(f.checkout.string() + "@")));
	// The fixture's own mirror is older than the ignore rule.
	f.app.data_root = f.temp.root / "new-data";
	f.app.settings.svn_git_mirror_workspaces = {f.checkout.string()};
	ChatSession parent = ChatDomainService().CreateNewChat("", "codex-cli");
	parent.id = "svn-mirror-parent";
	parent.title = "Parent";
	parent.workspace_directory = f.checkout.string();
	uam::GitWorktreeService service;
	const uam::GitWorktreeOperationResult created = service.CreateForChat(f.app, parent);
	if (!created.ok) uam_test::Fail(created.message.c_str(), __FILE__, __LINE__);
	const fs::path parent_worktree = uam::paths::PathFromUtf8(parent.workspace_worktree_directory);
	UAM_ASSERT(uam::io::WriteTextFile(parent_worktree / "work.txt", "work\n"));
	UAM_ASSERT(RunGitForTest(parent_worktree, "add work.txt"));
	UAM_ASSERT(RunGitForTest(parent_worktree, "commit -q -m Work"));
	const std::string checkpoint = CommandOutput("git -C " + ShellQuoteForTest(parent_worktree.string()) + " rev-parse HEAD");

	ChatSession branch = ChatDomainService().CreateNewChat("", "codex-cli", false);
	branch.id = "svn-mirror-branch";
	branch.title = "Branch";
	branch.workspace_directory = f.checkout.string();
	const uam::GitWorktreeOperationResult branched = service.CreateBranchForChat(f.app, parent, branch, checkpoint);
	if (!branched.ok) uam_test::Fail(branched.message.c_str(), __FILE__, __LINE__);
	const fs::path worktree = uam::paths::PathFromUtf8(branch.workspace_worktree_directory);
	UAM_ASSERT_EQ(ReadFile(worktree / "work.txt"), std::string("work\n"));
	const uam::SvnGitMirrorRunner run = uam::CreateSvnGitMirrorRunner();
	const fs::path repository = uam::SvnGitMirrorChatRepositoryOf(worktree, run);
	UAM_ASSERT(repository != uam::SvnGitMirrorChatRepositoryOf(parent_worktree, run));
	UAM_ASSERT(!uam::SvnGitMirrorOfChatRepository({f.app.data_root}, repository, run).empty());
	UAM_ASSERT_EQ(CommandOutput("git -C " + ShellQuoteForTest(worktree.string()) + " rev-parse --abbrev-ref @{upstream}"), std::string("svn/trunk"));
	UAM_ASSERT(RunGitForTest(worktree, "check-ignore -q build"));
	const uam::SvnGitMirrorScope scope{f.app.data_root, f.checkout};
	const uam::SvnGitMirrorChatState state = uam::ReadSvnGitMirrorChatState(scope, repository, branch.workspace_branch_name, run);
	UAM_ASSERT(state.ok && state.mirror);
	UAM_ASSERT_EQ(state.svn_path, std::string("trunk"));
	UAM_ASSERT_EQ(state.commits.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(state.commits.front().commit, checkpoint);
	uam::SvnGitPublishRequest request;
	request.approval = {uam::SvnGitMirrorRequester::Person};
	const uam::SvnGitPublishResult published = uam::PublishSvnGitMirrorChat(scope, repository, branch.id, branch.workspace_branch_name, {checkpoint}, "trunk", request, run);
	if (!published.ok) uam_test::Fail(published.error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(CommandOutput("svn cat --non-interactive " + ShellQuoteForTest(f.url + "/trunk/work.txt")), std::string("work"));
}

UAM_TEST(UamSvnPublishAsksOnceForTheWholeListAndPublishesExactlyIt)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.Commit("two.txt", "Add two");
	// Nothing to approve without a preview.
	nlohmann::json refused = f.Call("publish-unpreviewed", "svn_publish", {{"commits", {std::string(40, 'a')}}});
	UAM_ASSERT(!refused.value("ok", true) && refused.value("error", "").find("svn_publish_preview first") != std::string::npos);
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(f.app, f.Chat().id).has_value());
	const nlohmann::json preview = f.Preview("preview-1");
	UAM_ASSERT_EQ(preview.value("svnPath", ""), std::string("trunk"));
	UAM_ASSERT_EQ(preview["commits"].size(), std::size_t{2});
	const nlohmann::json ids = SvnMirrorToolFixture::Ids(preview);
	// Below YOLO: one card that lists every commit and its files with the SVN path.
	UAM_ASSERT(f.Call("publish-1", "svn_publish", {{"commits", ids}}).value("pendingApproval", false));
	auto card = uam::UamControlService::PendingApprovalForChat(f.app, f.Chat().id);
	UAM_ASSERT(card.has_value());
	UAM_ASSERT_EQ(card->questions.front().header, std::string("Publish to SVN"));
	const std::string question = card->questions.front().question;
	UAM_ASSERT(question.find("Publish 2 commits to SVN path trunk") != std::string::npos);
	UAM_ASSERT(question.find("1. Add one\n    one.txt") != std::string::npos && question.find("2. Add two\n    two.txt") != std::string::npos);
	// The same list as data for the composer's card: the path and exactly the commits Allow approves, with every file.
	const nlohmann::json& data = card->svn_publish;
	UAM_ASSERT_EQ(data.value("svnPath", ""), std::string("trunk"));
	UAM_ASSERT_EQ(data["commits"].size(), std::size_t{2});
	UAM_ASSERT(data["commits"][0]["commit"] == ids[0] && data["commits"][1]["commit"] == ids[1]);
	UAM_ASSERT_EQ(data["commits"][0].value("subject", ""), std::string("Add one"));
	UAM_ASSERT(data["commits"][1]["files"] == nlohmann::json::array({"two.txt"}));
	// Deny writes nothing.
	f.Answer("Deny");
	nlohmann::json reply = f.AwaitReply("publish-1");
	UAM_ASSERT(!reply.value("ok", true) && reply.value("error", "").find("denied") != std::string::npos);
	UAM_ASSERT_EQ(f.Youngest(), 2LL);
	// Allow runs exactly once and publishes exactly the listed commits.
	UAM_ASSERT(f.Call("publish-2", "svn_publish", {{"commits", ids}}).value("pendingApproval", false));
	f.Answer("Allow");
	reply = f.AwaitReply("publish-2");
	UAM_ASSERT(reply.value("ok", false));
	UAM_ASSERT_EQ(reply["result"]["published"].size(), std::size_t{2});
	UAM_ASSERT_EQ(f.Youngest(), 4LL);
	// The preview is used up: the same call needs a new preview.
	refused = f.Call("publish-3", "svn_publish", {{"commits", ids}});
	UAM_ASSERT(!refused.value("ok", true) && refused.value("error", "").find("svn_publish_preview first") != std::string::npos);
	UAM_ASSERT_EQ(f.Youngest(), 4LL);
}

UAM_TEST(UamSvnPublishAsksAgainWhenTheListOrPathChanges)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	nlohmann::json preview = f.Preview("preview-1");
	// A commit made after the card was shown: Allow publishes nothing and asks for a new preview.
	UAM_ASSERT(f.Call("publish-1", "svn_publish", {{"commits", SvnMirrorToolFixture::Ids(preview)}}).value("pendingApproval", false));
	f.Commit("two.txt", "Add two");
	f.Answer("Allow");
	nlohmann::json reply = f.AwaitReply("publish-1");
	UAM_ASSERT(!reply.value("ok", true) && reply.value("error", "").find("changed since the preview") != std::string::npos);
	UAM_ASSERT_EQ(f.Youngest(), 2LL);
	// The SVN path is part of what the card approved: a different path publishes nothing.
	preview = f.Preview("preview-2");
	f.Capability().svn_publish_preview["svnPath"] = "branches/elsewhere";
	UAM_ASSERT(f.Call("publish-2", "svn_publish", {{"commits", SvnMirrorToolFixture::Ids(preview)}}).value("pendingApproval", false));
	auto card = uam::UamControlService::PendingApprovalForChat(f.app, f.Chat().id);
	UAM_ASSERT(card.has_value() && card->questions.front().question.find("SVN path branches/elsewhere") != std::string::npos);
	f.Answer("Allow");
	reply = f.AwaitReply("publish-2");
	UAM_ASSERT(!reply.value("ok", true) && reply.value("error", "").find("changed since the preview") != std::string::npos);
	UAM_ASSERT_EQ(f.Youngest(), 2LL);
	// A selection that is not the preview's first few is refused before any card.
	preview = f.Preview("preview-3");
	const nlohmann::json ids = SvnMirrorToolFixture::Ids(preview);
	const nlohmann::json refused = f.Call("publish-3", "svn_publish", {{"commits", {ids[1]}}});
	UAM_ASSERT(!refused.value("ok", true) && !uam::UamControlService::PendingApprovalForChat(f.app, f.Chat().id).has_value());
}

UAM_TEST(UamSvnToolsSkipTheCardOnlyInYoloOrWithTheHiddenSettingAndNeverInPlan)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	// YOLO has no checks: the publish runs at once.
	f.Chat().command_safety_tier = "yolo";
	nlohmann::json preview = f.Preview("preview-1");
	UAM_ASSERT(f.Call("publish-1", "svn_publish", {{"commits", SvnMirrorToolFixture::Ids(preview)}}).value("pendingBackgroundRead", false));
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(f.app, f.Chat().id).has_value());
	UAM_ASSERT(f.AwaitReply("publish-1").value("ok", false));
	UAM_ASSERT_EQ(f.Youngest(), 3LL);
	// The hidden setting turns the card off below YOLO too.
	f.Chat().command_safety_tier = "off";
	f.app.settings.permission_remote_commits_without_approval = true;
	f.Commit("two.txt", "Add two");
	preview = f.Preview("preview-2");
	UAM_ASSERT(f.Call("publish-2", "svn_publish", {{"commits", SvnMirrorToolFixture::Ids(preview)}}).value("pendingBackgroundRead", false));
	UAM_ASSERT(f.AwaitReply("publish-2").value("ok", false));
	UAM_ASSERT_EQ(f.Youngest(), 4LL);
	f.app.settings.permission_remote_commits_without_approval = false;
	// An agent's pull asks below YOLO, then runs once.
	UAM_ASSERT(f.Call("pull-1", "svn_pull").value("pendingApproval", false));
	auto card = uam::UamControlService::PendingApprovalForChat(f.app, f.Chat().id);
	UAM_ASSERT(card.has_value() && card->questions.front().header == "Pull from SVN");
	// The pull card stays a plain question.
	UAM_ASSERT(card->svn_publish.is_null());
	f.Answer("Allow");
	UAM_ASSERT(f.AwaitReply("pull-1").value("ok", false));
	// Plan mode and a read-only agent cannot ask at all.
	f.Chat().approval_mode = "plan";
	nlohmann::json refused = f.Call("pull-plan", "svn_pull");
	UAM_ASSERT(!refused.value("ok", true) && refused.value("error", "").find("Plan mode") != std::string::npos);
	f.Chat().approval_mode = "acceptEdits";
	f.app.acp_sessions.front()->active_uam_agent_workspace_access = "read";
	refused = f.Call("pull-read-only", "svn_pull");
	UAM_ASSERT(!refused.value("ok", true) && refused.value("error", "").find("read-only") != std::string::npos);
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(f.app, f.Chat().id).has_value());
}

UAM_TEST(UamSvnPublishStopsWithItsTurnAndRepliesWithWhatWasPublished)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.Commit("two.txt", "Add two");
	f.StartHeldPublish("publish-1");
	// The person's Stop: the provider is still connected and waits for the call, so it gets the real outcome.
	(void)uam::UamControlService::DeclinePendingApprovalForSession(f.app, *f.app.acp_sessions.front(), "The turn was stopped.");
	f.ReleaseCommit();
	const nlohmann::json reply = f.AwaitReply("publish-1");
	UAM_ASSERT(!reply.value("ok", true));
	UAM_ASSERT_EQ(reply.value("error", ""), std::string("Publishing to SVN was stopped. Already in SVN: 1 of 2 commits (r3)."));
	f.RequireStoppedAfterTheFirst("publish-1");
	// Nothing is left in doubt: the same chat previews and publishes only the other commit.
	const nlohmann::json rest = f.Preview("preview-rest");
	UAM_ASSERT_EQ(rest["commits"].size(), std::size_t{1});
	UAM_ASSERT(f.Call("publish-rest", "svn_publish", {{"commits", SvnMirrorToolFixture::Ids(rest)}}).value("pendingApproval", false));
	f.Answer("Allow");
	UAM_ASSERT(f.AwaitReply("publish-rest").value("ok", false));
	UAM_ASSERT_EQ(f.Youngest(), 4LL);
}

UAM_TEST(UamSvnPublishStopsAndIsRecordedWhenItsSessionEnds)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.Commit("two.txt", "Add two");
	f.StartHeldPublish("publish-1");
	uam::UamControlService::RevokeForSession(f.app, *f.app.acp_sessions.front());
	UAM_ASSERT(f.app.uam_control_capabilities.empty());
	f.ReleaseCommit();
	f.DrainBackgroundWork();
	f.RequireStoppedAfterTheFirst("publish-1");
}

UAM_TEST(UamSvnPublishStopsAndIsRecordedWhenItsCapabilityExpires)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.Commit("two.txt", "Add two");
	f.StartHeldPublish("publish-1");
	f.Capability().expires_at_epoch_ms = uam::time::SystemEpochMillisecondsNow() - 1;
	(void)uam::UamControlService::ProcessPendingRequests(f.app);
	UAM_ASSERT_EQ(f.app.uam_control_capabilities.size(), std::size_t{1}); // Its session is still running, so the agent still gets the outcome.
	f.ReleaseCommit();
	UAM_ASSERT_EQ(f.AwaitReply("publish-1").value("error", ""), std::string("Publishing to SVN was stopped. Already in SVN: 1 of 2 commits (r3)."));
	f.RequireStoppedAfterTheFirst("publish-1");
}

UAM_TEST(UamSvnPublishCancelledByItsProviderIsRecordedWithoutAReply)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.Commit("two.txt", "Add two");
	UAM_ASSERT(f.Call("connect", "_mcp_initialized", {{"connectionId", "connection-a"}}).value("ok", false));
	f.StartHeldPublish("publish-1");
	UAM_ASSERT(f.Call("cancel", "_mcp_cancel_request", {{"connectionId", "connection-a"}, {"requestId", "publish-1"}}).value("ok", false));
	f.ReleaseCommit();
	f.DrainBackgroundWork();
	f.RequireStoppedAfterTheFirst("publish-1");
	UAM_ASSERT(!fs::exists(f.Capability().directory / "responses" / "publish-1.json"));
	// The connection's list is used up like after any publish.
	UAM_ASSERT(f.Capability().svn_publish_preview.is_null());
}

UAM_TEST(UamSvnPublishStopsWhenItsToolConnectionIsReplaced)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.Commit("two.txt", "Add two");
	UAM_ASSERT(f.Call("connect", "_mcp_initialized", {{"connectionId", "connection-a"}}).value("ok", false));
	f.StartHeldPublish("publish-1");
	UAM_ASSERT(f.Call("reconnect", "_mcp_initialized", {{"connectionId", "connection-b"}}).value("ok", false));
	f.ReleaseCommit();
	f.DrainBackgroundWork();
	f.RequireStoppedAfterTheFirst("publish-1");
}

UAM_TEST(UamSvnPublishStopsWhenItsTurnEnds)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.Commit("two.txt", "Add two");
	auto& session = *f.app.acp_sessions.front();
	session.processing = true;
	session.turn_serial = 1;
	f.StartHeldPublish("publish-1");
	// The provider gave up on the call without cancelling it and finished its turn.
	session.processing = false;
	(void)uam::UamControlService::ProcessPendingRequests(f.app);
	f.ReleaseCommit();
	UAM_ASSERT(!f.AwaitReply("publish-1").value("ok", true));
	f.RequireStoppedAfterTheFirst("publish-1");
}

UAM_TEST(UamSvnPublishStoppedDuringItsLastCommitReportsSuccess)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.StartHeldPublish("publish-1");
	uam::UamControlService::RevokeForSession(f.app, *f.app.acp_sessions.front());
	f.ReleaseCommit();
	f.DrainBackgroundWork();
	UAM_ASSERT_EQ(f.Youngest(), 3LL);
	UAM_ASSERT_EQ(f.Chat().uam_control_audit.back().result, std::string("ok"));
	UAM_ASSERT_EQ(f.Chat().uam_control_audit.back().reason, std::string("Published 1 of 1 commit (r3) to SVN."));
	UAM_ASSERT_EQ(f.app.status_line, std::string("SVN publish in \"SVN work\": Published 1 of 1 commit (r3) to SVN."));
}

UAM_TEST(UamSvnPublishStillRunningAtShutdownIsRecordedAsUnfinished)
{
	if (!SvnMirrorToolsCanRun()) return;
	SvnMirrorToolFixture f;
	f.Commit("one.txt", "Add one");
	f.StartHeldPublish("publish-1");
	const std::shared_ptr<uam::UamControlBackgroundRead> running = f.app.uam_control_background_reads.front();
	uam::UamControlService::Shutdown(f.app);
	UAM_ASSERT(f.app.uam_control_background_reads.empty());
	UAM_ASSERT_EQ(f.Chat().uam_control_audit.back().request_id, std::string("publish-1"));
	UAM_ASSERT(f.Chat().uam_control_audit.back().reason.find("UAM closed while this was running") != std::string::npos);
	// The worker keeps its own state: let it end before the fixture's folders go.
	f.ReleaseCommit();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (running.use_count() > 1 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
	UAM_ASSERT_EQ(running.use_count(), 1L);
	UAM_ASSERT_EQ(f.Youngest(), 3LL);
}
