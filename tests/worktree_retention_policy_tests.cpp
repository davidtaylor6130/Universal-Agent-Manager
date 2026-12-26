#include "test_harness.h"
#include "app/vcs_commit_service.h"
#include "app/worktree_retention_service.h"
#include "app/svn_git_mirror_service.h"
#include "app/worktree_launch_preparation_service.h"
#include "common/config/settings_frontend_json.h"
#include "common/utils/hash_utils.h"

#include <functional>
#include <fstream>
#include <map>
#include <memory>
#include <thread>

using namespace uam_test;

namespace
{
	void AgeWorktree(const fs::path& repo, const fs::path& worktree)
	{
		const fs::file_time_type old = fs::file_time_type::clock::now() - std::chrono::hours(24 * 15);
		for (const fs::directory_entry& entry : fs::recursive_directory_iterator(repo / ".git")) fs::last_write_time(entry.path(), old);
		for (const fs::directory_entry& entry : fs::recursive_directory_iterator(worktree)) fs::last_write_time(entry.path(), old);
		fs::last_write_time(worktree, old);
	}

	void WaitForRetention(uam::WorktreeRetentionService& service, uam::AppState& app, std::chrono::steady_clock::time_point now)
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120); // Aged files make Git read all of them again, which is slow on a Mac.
		while (service.WorkerPending() && std::chrono::steady_clock::now() < deadline)
		{
			service.Poll(app, now);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		UAM_ASSERT(!service.WorkerPending());
	}
}

UAM_TEST(WorktreeRetentionPolicySettingsRoundTripAndBounds)
{
	TempDir temp("uam-retention-settings");
	AppSettings settings;
	UAM_ASSERT(settings.worktree_cleanup_enabled);
	UAM_ASSERT_EQ(settings.worktree_retention_days, 14);
	settings.worktree_cleanup_enabled = false;
	settings.worktree_retention_days = 30;
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.ini", settings));
	AppSettings loaded;
	SettingsStore::Load(temp.root / "settings.ini", loaded);
	UAM_ASSERT(!loaded.worktree_cleanup_enabled);
	// Cleanup is set in whole weeks; other day counts keep things longer, never shorter.
	UAM_ASSERT_EQ(loaded.worktree_retention_days, 35);
	const nlohmann::json frontend = uam::settings_frontend_json::SerializeCommonSettingsFields(loaded);
	UAM_ASSERT_EQ(frontend.at("worktreeCleanupEnabled"), nlohmann::json(false));
	UAM_ASSERT_EQ(frontend.at("worktreeRetentionDays"), nlohmann::json(35));
	for (const std::pair<int, int>& days : {std::pair{1, 7}, std::pair{7, 7}, std::pair{8, 14}, std::pair{14, 14}, std::pair{3650, 3647}})
		UAM_ASSERT_EQ(uam::settings::CleanupRetentionDays(days.first), days.second);
	for (const int days : {-1, 0, 3651, 2147483647})
	{
		settings.worktree_retention_days = days;
		UAM_ASSERT(SettingsStore::Save(temp.root / "settings.ini", settings));
		SettingsStore::Load(temp.root / "settings.ini", loaded);
		UAM_ASSERT_EQ(loaded.worktree_retention_days, 14);
	}
}

UAM_TEST(WorktreeRetentionPolicyThresholdAndQueuedRevocation)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-retention-policy");
	const fs::path repo = temp.root / "repo";
	fs::create_directories(repo);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repo.string())));
	UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "app.txt", "keep baseline\n"));
	UAM_ASSERT(RunGitForTest(repo, "add app.txt"));
	UAM_ASSERT(RunGitForTest(repo, "commit -m initial"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "retention-policy-chat";
	chat.workspace_directory = repo.string();
	const uam::GitWorktreeService git;
	UAM_ASSERT(git.CreateForChat(app, chat).ok);
	UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, chat.id).Failed());
	const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
	AgeWorktree(repo, worktree);
	uam::GitWorktreeRetentionCandidate candidate;
	UAM_ASSERT(git.InspectRetentionCandidate(app.data_root, repo, worktree, {}, candidate, {}, 1));
	UAM_ASSERT(!git.InspectRetentionCandidate(app.data_root, repo, worktree, {}, candidate, {}, 30));
	UAM_ASSERT(!git.InspectRetentionCandidate(app.data_root, repo, worktree, {}, candidate, {}, 0));
	UAM_ASSERT(!git.InspectRetentionCandidate(app.data_root, repo, worktree, {}, candidate, {}, 2147483647));
	std::shared_ptr<uam::WorkspaceLeaseGate::Lease> mutation = app.worktree_retention_gate.TryAcquireMutation();
	UAM_ASSERT(mutation);
	uam::WorktreeRetentionService service;
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now() + std::chrono::seconds(40);
	service.Poll(app, now);
	WaitForRetention(service, app, now);
	UAM_ASSERT(service.Pending());
	app.settings.worktree_retention_days = 30;
	service.Poll(app, now);
	WaitForRetention(service, app, now);
	UAM_ASSERT(!service.Pending());
	UAM_ASSERT(fs::exists(worktree));
	app.settings.worktree_retention_days = 1;
	service.Poll(app, now);
	WaitForRetention(service, app, now);
	UAM_ASSERT(service.Pending());
	app.settings.worktree_cleanup_enabled = false;
	service.Poll(app, now);
	mutation.reset();
	service.Poll(app, now + std::chrono::hours(7));
	UAM_ASSERT(!service.Pending());
	UAM_ASSERT(fs::exists(worktree));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(worktree / "app.txt"), "keep baseline\n");
	UAM_ASSERT(RunGitForTest(repo, "show-ref --verify " + ShellQuoteForTest("refs/heads/" + chat.workspace_branch_name)));
	service.Stop();
}

namespace
{
	void AgeTree(const fs::path& root)
	{
		const fs::file_time_type old = fs::file_time_type::clock::now() - std::chrono::hours(24 * 15);
		for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root)) fs::last_write_time(entry.path(), old);
		fs::last_write_time(root, old);
	}

	/// Runs whole retention passes until nothing more is queued: discovery, then one removal per poll.
	void RunRetentionPasses(uam::WorktreeRetentionService& service, uam::AppState& app, std::chrono::steady_clock::time_point& now)
	{
		for (int pass = 0; pass < 8; ++pass)
		{
			now += std::chrono::hours(7);
			service.Poll(app, now);
			WaitForRetention(service, app, now);
			while (service.Pending())
			{
				service.Poll(app, now);
				WaitForRetention(service, app, now);
			}
		}
	}

	struct PlainFolderSnapshot
	{
		fs::path folder;
		fs::path repository;
		fs::path worktree;
		ChatSession chat;
	};

	PlainFolderSnapshot CreatePlainFolderSnapshot(uam::AppState& app, const fs::path& base, const std::string& id)
	{
		PlainFolderSnapshot snapshot;
		snapshot.folder = base / (id + "-folder");
		fs::create_directories(snapshot.folder);
		UAM_ASSERT(uam::io::WriteTextFile(snapshot.folder / "notes.txt", "plain folder\n"));
		// Ignored content (dependencies, build output) is copied into the snapshot but never committed.
		UAM_ASSERT(uam::io::WriteTextFile(snapshot.folder / ".gitignore", "build/\n"));
		UAM_ASSERT(uam::io::WriteTextFile(snapshot.folder / "build" / "output.bin", "built\n"));
		snapshot.chat.id = id;
		snapshot.chat.workspace_directory = snapshot.folder.string();
		const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, snapshot.chat);
		UAM_ASSERT(created.ok);
		UAM_ASSERT(created.status.managed_repository);
		snapshot.worktree = uam::paths::PathFromUtf8(snapshot.chat.workspace_worktree_directory);
		snapshot.repository = app.data_root / "worktrees" /
		    uam::hashing::Hex64(uam::hashing::Fnv1a64(uam::paths::NormalizedPortablePathString(snapshot.folder))) /
		    ("managed-repository-" + uam::hashing::Hex64(uam::hashing::Fnv1a64(id)));
		UAM_ASSERT(fs::is_directory(snapshot.repository / ".git"));
		UAM_ASSERT(fs::is_regular_file(snapshot.worktree / ".git"));
		return snapshot;
	}
}

UAM_TEST(WorktreeRetentionRemovesOrphanedPlainFolderSnapshotsOnlyWhenNothingIsLost)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-retention-snapshot");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	// About one storage key in sixteen is shorter than the rest; those snapshots are kept and cleaned up like any other.
	const auto short_key = [](const std::string& value) { return uam::hashing::Hex64(uam::hashing::Fnv1a64(value)).size() < 16; };
	const auto short_keyed_id = [&](const std::string& prefix)
	{
		std::string id = prefix;
		for (int attempt = 0; !short_key(id) || !short_key(uam::paths::NormalizedPortablePathString(temp.root / (id + "-folder"))); ++attempt)
			id = prefix + "-" + std::to_string(attempt);
		return id;
	};
	PlainFolderSnapshot live = CreatePlainFolderSnapshot(app, temp.root, short_keyed_id("snapshot-live"));
	PlainFolderSnapshot orphan = CreatePlainFolderSnapshot(app, temp.root, short_keyed_id("snapshot-orphan"));
	// Every chat's first launch records how it found its files, in the snapshot's own repository.
	std::string error;
	if (!uam::VcsCommitService().CaptureChatBaseline(app, orphan.chat, &error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	PlainFolderSnapshot committed = CreatePlainFolderSnapshot(app, temp.root, "snapshot-committed");
	PlainFolderSnapshot dirty = CreatePlainFolderSnapshot(app, temp.root, "snapshot-dirty");
	// Agent work committed on the snapshot branch is kept with its repository, like any branch.
	UAM_ASSERT(uam::io::WriteTextFile(committed.worktree / "agent.txt", "agent work\n"));
	UAM_ASSERT(RunGitForTest(committed.worktree, "add agent.txt"));
	UAM_ASSERT(RunGitForTest(committed.worktree, "-c user.name=UAM -c user.email=uam@example.test commit -m checkpoint"));
	app.chats.push_back(live.chat);
	for (const PlainFolderSnapshot* snapshot : {&orphan, &committed, &dirty})
		UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, snapshot->chat.id).Failed());
	for (const PlainFolderSnapshot* snapshot : {&live, &orphan, &committed, &dirty})
	{
		AgeTree(snapshot->repository);
		AgeTree(snapshot->worktree);
	}

	// Patches older than the retention period go; recent ones and anything that is not a plain patch file stay.
	const fs::path patches = app.data_root / "worktrees" / "patches";
	fs::create_directories(patches);
	UAM_ASSERT(uam::io::WriteTextFile(patches / "old-chat-1.patch", "old\n"));
	UAM_ASSERT(uam::io::WriteTextFile(patches / "new-chat-2.patch", "new\n"));
	UAM_ASSERT(uam::io::WriteTextFile(patches / "notes.txt", "keep\n"));
	fs::last_write_time(patches / "old-chat-1.patch", fs::file_time_type::clock::now() - std::chrono::hours(24 * 15));
	fs::last_write_time(patches / "notes.txt", fs::file_time_type::clock::now() - std::chrono::hours(24 * 15));

	uam::WorktreeRetentionService service;
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
	// The dirty snapshot gains an untracked file after aging, so its repository is never clean.
	UAM_ASSERT(uam::io::WriteTextFile(dirty.repository / "unsaved.txt", "unsaved\n"));
	AgeTree(dirty.repository);
	RunRetentionPasses(service, app, now);
	// Clean orphaned worktrees go first; removing one touches its repository, which then ages again before it can go.
	UAM_ASSERT(!fs::exists(orphan.worktree) && fs::exists(orphan.repository / ".git"));
	for (const PlainFolderSnapshot* snapshot : {&live, &orphan, &committed, &dirty}) AgeTree(snapshot->repository);
	RunRetentionPasses(service, app, now);
	service.Stop();

	// A live chat keeps its worktree and snapshot.
	UAM_ASSERT(fs::exists(live.worktree / ".git") && fs::exists(live.repository / ".git"));
	// An orphan with nothing beyond its snapshot loses its worktree, then its repository, even with ignored copies inside.
	UAM_ASSERT(!fs::exists(orphan.worktree));
	UAM_ASSERT(!fs::exists(orphan.repository));
	for (const fs::directory_entry& entry : fs::directory_iterator(orphan.repository.parent_path()))
		UAM_ASSERT(!uam::paths::Utf8PathString(entry.path().filename()).starts_with(uam::kManagedSnapshotTombstonePrefix));
	// Committed agent work that no other branch holds keeps its worktree until the person decides, and always its branch.
	UAM_ASSERT(fs::exists(committed.worktree / "agent.txt"));
	UAM_ASSERT_EQ(app.worktree_cleanup_questions.size(), std::size_t{1});
	UAM_ASSERT_EQ(app.worktree_cleanup_questions.front().commits, std::size_t{1});
	UAM_ASSERT(fs::exists(committed.repository / ".git"));
	UAM_ASSERT(RunGitForTest(committed.repository, "show-ref --verify " + ShellQuoteForTest("refs/heads/" + committed.chat.workspace_branch_name)));
	// Unsaved files keep the repository.
	UAM_ASSERT(fs::exists(dirty.repository / "unsaved.txt"));
	UAM_ASSERT(fs::exists(orphan.folder / "notes.txt") && fs::exists(dirty.folder / "notes.txt"));

	UAM_ASSERT(!fs::exists(patches / "old-chat-1.patch"));
	UAM_ASSERT(fs::exists(patches / "new-chat-2.patch"));
	UAM_ASSERT(fs::exists(patches / "notes.txt"));
}

UAM_TEST(WorktreeRetentionRemovesADeletedSvnChatsRepositoryOnceNothingIsLeftToPublish)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	TempDir temp("uam-retention-svn-through-git");
	const fs::path root = fs::canonical(temp.root), checkout = root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest((root / "repository").string())));
	UAM_ASSERT(RunTestCommand("svn checkout --non-interactive -q " + ShellQuoteForTest(SvnFileUrlForTest(root / "repository")) + " " + ShellQuoteForTest(checkout.string())));
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "source.txt", "from svn\n"));
	UAM_ASSERT(RunTestCommand("svn add --non-interactive -q -- " + ShellQuoteForTest((checkout / "source.txt").string())));
	UAM_ASSERT(RunTestCommand("svn commit --non-interactive -q -m source -- " + ShellQuoteForTest(checkout.string())));
	UAM_ASSERT(RunTestCommand("svn update --non-interactive -q -- " + ShellQuoteForTest(checkout.string())));
	uam::AppState app;
	app.data_root = root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.settings.svn_git_mirror_workspaces = {checkout.string()};
	const uam::SvnGitMirrorRunner run = uam::CreateSvnGitMirrorRunner();
	std::map<std::string, fs::path> worktrees, repositories;
	std::string error, branch;
	for (const std::string id : {"svn-published", "svn-unpublished"})
	{
		ChatSession chat;
		chat.id = id;
		chat.workspace_directory = checkout.string();
		const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chat);
		if (!created.ok) uam_test::Fail(created.message.c_str(), __FILE__, __LINE__);
		if (!uam::VcsCommitService().CaptureChatBaseline(app, chat, &error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		worktrees[id] = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
		repositories[id] = uam::SvnGitMirrorChatRepositoryOf(worktrees[id], run);
		UAM_ASSERT(!uam::SvnGitMirrorOfChatRepository({app.data_root}, repositories[id], run).empty());
		branch = chat.workspace_branch_name;
		UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, id).Failed());
	}
	const fs::path worktree = worktrees["svn-unpublished"], repository = repositories["svn-unpublished"];
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "agent.txt", "not in SVN yet\n"));
	UAM_ASSERT(RunGitForTest(worktree, "add agent.txt"));
	UAM_ASSERT(RunGitForTest(worktree, "-c user.name=UAM -c user.email=uam@example.test commit -q -m work"));
	const auto scan = [&]
	{
		AgeTree(app.data_root);
		uam::WorktreeRetentionService service;
		std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
		RunRetentionPasses(service, app, now);
		service.Stop();
	};
	// The worktree goes first; that touches its repository, which then ages again before it can go.
	scan();
	UAM_ASSERT(!fs::exists(worktrees["svn-published"]));
	scan();
	UAM_ASSERT(!fs::exists(repositories["svn-published"]));

	// A commit that is not in SVN is asked about, and outlives its folder.
	UAM_ASSERT(fs::exists(worktree / "agent.txt"));
	UAM_ASSERT_EQ(app.worktree_cleanup_questions.size(), std::size_t{1});
	const uam::WorktreeCleanupQuestion question = app.worktree_cleanup_questions.front();
	UAM_ASSERT_EQ(question.commits, std::size_t{1});
	const auto task = uam::WorktreeRetentionService::Begin(app, uam::WorktreeCleanupAnswer::Remove, question.id, question.state, error);
	if (!task || !uam::WorktreeRetentionService::Run(*task, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	if (!task->tombstone.empty()) UAM_ASSERT(uam::FinishWorktreeTombstone(task->tombstone));
	uam::WorktreeRetentionService::Finish(app, *task, true);
	scan();
	UAM_ASSERT(!fs::exists(worktree));
	UAM_ASSERT(RunGitForTest(repository, "cat-file -e " + ShellQuoteForTest(branch + ":agent.txt")));
}

UAM_TEST(WorktreeRetentionKeepsADeletedSvnChatsRepositoryThatStillHoldsSomethingOfItsOwn)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	TempDir temp("uam-retention-svn-own-files");
	const fs::path root = fs::canonical(temp.root), checkout = root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest((root / "repository").string())));
	UAM_ASSERT(RunTestCommand("svn checkout --non-interactive -q " + ShellQuoteForTest(SvnFileUrlForTest(root / "repository")) + " " + ShellQuoteForTest(checkout.string())));
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "source.txt", "from svn\n"));
	UAM_ASSERT(RunTestCommand("svn add --non-interactive -q -- " + ShellQuoteForTest((checkout / "source.txt").string())));
	UAM_ASSERT(RunTestCommand("svn commit --non-interactive -q -m source -- " + ShellQuoteForTest(checkout.string())));
	UAM_ASSERT(RunTestCommand("svn update --non-interactive -q -- " + ShellQuoteForTest(checkout.string())));
	uam::AppState app;
	app.data_root = root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.settings.svn_git_mirror_workspaces = {checkout.string()};
	const uam::SvnGitMirrorRunner run = uam::CreateSvnGitMirrorRunner();
	std::map<std::string, fs::path> worktrees, repositories;
	const auto commit_work = [&](const std::string& id)
	{
		UAM_ASSERT(uam::io::WriteTextFile(worktrees[id] / "agent.txt", id + "\n"));
		UAM_ASSERT(RunGitForTest(worktrees[id], "add agent.txt"));
		UAM_ASSERT(RunGitForTest(worktrees[id], "-c user.name=UAM -c user.email=uam@example.test commit -q -m work"));
	};
	std::string error;
	fs::path mirror;
	for (const std::string id : {"published", "reset", "ignored", "hook", "note", "rewritten"})
	{
		ChatSession chat;
		chat.id = id;
		chat.workspace_directory = checkout.string();
		const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chat);
		if (!created.ok) uam_test::Fail(created.message.c_str(), __FILE__, __LINE__);
		if (!uam::VcsCommitService().CaptureChatBaseline(app, chat, &error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		worktrees[id] = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
		repositories[id] = uam::SvnGitMirrorChatRepositoryOf(worktrees[id], run);
		mirror = uam::SvnGitMirrorOfChatRepository({app.data_root}, repositories[id], run);
		UAM_ASSERT(!mirror.empty());
		if (id == "published")
		{
			// The chats made after it know this revision from SVN.
			commit_work(id);
			const uam::SvnGitMirrorScope scope{app.data_root, checkout};
			const uam::SvnGitMirrorChatState state = uam::ReadSvnGitMirrorChatState(scope, repositories[id], chat.workspace_branch_name, run);
			UAM_ASSERT_EQ(state.commits.size(), std::size_t{1});
			uam::SvnGitPublishRequest request;
			request.approval = {uam::SvnGitMirrorRequester::Person};
			const uam::SvnGitPublishResult published = uam::PublishSvnGitMirrorChat(scope, repositories[id], id, chat.workspace_branch_name, {state.commits.front().commit}, state.svn_path, request, run);
			if (!published.ok) uam_test::Fail(published.error.c_str(), __FILE__, __LINE__);
		}
		UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, id).Failed());
	}
	commit_work("reset");
	UAM_ASSERT(RunGitForTest(worktrees["reset"], "reset -q --hard HEAD~1"));
	UAM_ASSERT(uam::io::WriteTextFile(repositories["ignored"] / ".git" / "info" / "exclude", "*.log\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repositories["ignored"] / "build.log", "beside .git\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repositories["hook"] / ".git" / "hooks" / "pre-commit", "mine\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repositories["note"] / ".git" / "note.txt", "mine\n"));
	const auto mirror_output = [&](const std::vector<std::string>& arguments)
	{
		std::string output;
		UAM_ASSERT(run(uam::SvnGitMirrorCommand{true, mirror, arguments}, output));
		return uam::strings::Trim(output);
	};
	const std::string upstream = mirror_output({"for-each-ref", "--format=%(refname)", "refs/uam-svn/upstream"}), tip = mirror_output({"rev-parse", "--verify", upstream});
	const auto scan = [&]
	{
		AgeTree(app.data_root);
		uam::WorktreeRetentionService service;
		std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
		RunRetentionPasses(service, app, now);
		service.Stop();
	};
	// Kept by this file until its upstream changed.
	const fs::path later = repositories["rewritten"] / "later.txt";
	UAM_ASSERT(uam::io::WriteTextFile(later, "later\n"));
	// The worktrees go first; that touches their repositories, which then age again before they can go.
	scan();
	for (const auto& [id, worktree] : worktrees) if (fs::exists(worktree)) uam_test::Fail(id.c_str(), __FILE__, __LINE__);
	scan();
	UAM_ASSERT(app.worktree_cleanup_questions.empty());
	for (const auto& [id, repository] : repositories) if (fs::exists(repository) != (id != "published")) uam_test::Fail(id.c_str(), __FILE__, __LINE__);

	// What this chat saw in SVN is no longer what the mirror has from there.
	UAM_ASSERT(fs::remove(later));
	mirror_output({"update-ref", upstream, tip + "~1"});
	scan();
	UAM_ASSERT(fs::exists(repositories["rewritten"]));
	// With SVN as the chat knew it, nothing in it is its own.
	mirror_output({"update-ref", upstream, tip});
	scan();
	UAM_ASSERT(!fs::exists(repositories["rewritten"]));
}

#if !defined(_WIN32)
UAM_TEST(WorktreeRetentionKeepsAWorktreeWithAFolderItCannotRead)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-retention-unreadable");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const PlainFolderSnapshot snapshot = CreatePlainFolderSnapshot(app, temp.root, "snapshot-unreadable");
	const fs::path closed = snapshot.worktree / "closed";
	fs::create_directories(closed);
	UAM_ASSERT(uam::io::WriteTextFile(closed / "work.txt", "unsaved\n"));
	AgeTree(snapshot.repository);
	AgeTree(snapshot.worktree);
	fs::permissions(closed, fs::perms::none);
	std::error_code readable;
	const bool ignores_permissions = fs::directory_iterator(closed, readable) != fs::directory_iterator(); // Root reads it anyway.
	uam::GitWorktreeRetentionCandidate candidate;
	const bool offered = uam::GitWorktreeService().InspectRetentionCandidate(app.data_root, snapshot.repository, snapshot.worktree, {}, candidate);
	fs::permissions(closed, fs::perms::owner_all);
	UAM_ASSERT(!offered);
	if (ignores_permissions) return;
	// Git lists nothing for that folder and only warns, so the same worktree without it is offered.
	fs::remove_all(closed);
	AgeTree(snapshot.worktree);
	UAM_ASSERT(uam::GitWorktreeService().InspectRetentionCandidate(app.data_root, snapshot.repository, snapshot.worktree, {}, candidate));
}
#endif

UAM_TEST(WorktreeRetentionRefusesSnapshotsOutsideTheirOwnedLayout)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-retention-snapshot-layout");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	PlainFolderSnapshot snapshot = CreatePlainFolderSnapshot(app, temp.root, "snapshot-layout");
	UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, snapshot.chat.id).Failed());
	const uam::GitWorktreeService git;
	uam::GitWorktreeRetentionCandidate candidate;
	AgeTree(snapshot.repository);
	AgeTree(snapshot.worktree);
	// Its linked worktree still exists, so the snapshot itself is not a candidate yet.
	UAM_ASSERT(!git.InspectManagedSnapshotRetentionCandidate(app.data_root, snapshot.repository, {}, candidate, {}, 1));
	UAM_ASSERT(git.InspectRetentionCandidate(app.data_root, snapshot.repository, snapshot.worktree, {}, candidate, {}, 1));
	// A protected path inside the worktree keeps it.
	UAM_ASSERT(!git.InspectRetentionCandidate(app.data_root, snapshot.repository, snapshot.worktree, {snapshot.worktree / "notes.txt"}, candidate, {}, 1));
	UAM_ASSERT(RunGitForTest(snapshot.repository, "worktree remove " + ShellQuoteForTest(snapshot.worktree.string())));
	AgeTree(snapshot.repository);
	UAM_ASSERT(git.InspectManagedSnapshotRetentionCandidate(app.data_root, snapshot.repository, {}, candidate, {}, 1));
	UAM_ASSERT(!git.InspectManagedSnapshotRetentionCandidate(app.data_root, snapshot.repository, {}, candidate, {}, 30));
	UAM_ASSERT(!git.InspectManagedSnapshotRetentionCandidate(app.data_root, snapshot.repository, {snapshot.repository}, candidate, {}, 1));
	// A copy with the same shape outside `worktrees/<key>/` is never treated as owned.
	const fs::path foreign = temp.root / "elsewhere" / snapshot.repository.parent_path().filename() / snapshot.repository.filename();
	fs::create_directories(foreign.parent_path());
	fs::copy(snapshot.repository, foreign, fs::copy_options::recursive);
	AgeTree(foreign);
	UAM_ASSERT(!git.InspectManagedSnapshotRetentionCandidate(app.data_root, foreign, {}, candidate, {}, 1));
	// Removal needs the exclusive lease.
	UAM_ASSERT(git.InspectManagedSnapshotRetentionCandidate(app.data_root, snapshot.repository, {}, candidate, {}, 1));
	std::shared_ptr<uam::WorkspaceLeaseGate::Lease> mutation = app.worktree_retention_gate.TryAcquireMutation();
	UAM_ASSERT(mutation);
	UAM_ASSERT(!git.RemoveManagedSnapshotRetentionCandidate(app.data_root, candidate, {}, *mutation, {}, 1));
	mutation.reset();
	std::shared_ptr<uam::WorkspaceLeaseGate::Lease> cleanup = app.worktree_retention_gate.TryAcquireCleanup();
	UAM_ASSERT(cleanup);
	UAM_ASSERT(git.RemoveManagedSnapshotRetentionCandidate(app.data_root, candidate, {}, *cleanup, {}, 1));
	UAM_ASSERT(!fs::exists(snapshot.repository));
	UAM_ASSERT(fs::exists(foreign / ".git"));
}

UAM_TEST(WorktreeRetentionFinishesAnInterruptedRemoval)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-retention-interrupted");
	const fs::path repo = temp.root / "repo";
	UAM_ASSERT(uam::io::WriteTextFile(repo / "folder" / "app.txt", "baseline\n"));
	UAM_ASSERT(RunGitForTest(repo, "init"));
	UAM_ASSERT(RunGitForTest(repo, "add ."));
	UAM_ASSERT(RunGitForTest(repo, "-c user.name=UAM -c user.email=uam@example.test commit -m initial"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "interrupted-removal";
	chat.workspace_directory = repo.string();
	const uam::GitWorktreeService git;
	UAM_ASSERT(git.CreateForChat(app, chat).ok);
	UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, chat.id).Failed());
	const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
	AgeWorktree(repo, worktree);
	uam::WorktreeRetentionService service;
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
	RunRetentionPasses(service, app, now);
	UAM_ASSERT(!fs::exists(worktree));
	const std::string branch = ShellQuoteForTest(chat.workspace_branch_name);
	UAM_ASSERT(RunGitForTest(repo, "rev-parse --verify " + branch));

	// The app quit right after the rename: Git still lists the folder and every file is there. Nothing has aged.
	const fs::path bucket = app.data_root / "worktrees" / uam::hashing::Hex64(uam::hashing::Fnv1a64(uam::paths::NormalizedPortablePathString(repo)));
	const fs::path tombstone = bucket / (std::string(uam::kWorktreeTombstonePrefix) + "1766400000000000");
	const fs::path named_alike = bucket / (std::string(uam::kWorktreeTombstonePrefix) + "ui") / "app.txt";
	UAM_ASSERT(RunGitForTest(repo, "worktree add " + ShellQuoteForTest(tombstone.string()) + " " + branch));
	UAM_ASSERT(uam::io::WriteTextFile(named_alike, "a real folder\n"));
	RunRetentionPasses(service, app, now);
	UAM_ASSERT(!fs::exists(tombstone));
	UAM_ASSERT(fs::exists(named_alike));

	// It quit half way through the files, so `.git` is gone too.
	UAM_ASSERT(uam::io::WriteTextFile(tombstone / "folder" / "app.txt", "left over\n"));
	RunRetentionPasses(service, app, now);
	UAM_ASSERT(!fs::exists(tombstone));
	service.Stop();
	// The branch is free again: Git kept no record of the deleted folder.
	UAM_ASSERT(RunGitForTest(repo, "switch " + branch));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(repo / "folder" / "app.txt"), "baseline\n");
}

namespace
{
	/// A repository with one commit, and chats that each work in their own worktree of it.
	struct CleanupFixture
	{
		explicit CleanupFixture(const std::string& name) : temp(name), repo(temp.root / "repo")
		{
			UAM_ASSERT(uam::io::WriteTextFile(repo / "folder" / "app.txt", "one\ntwo\nthree\n"));
			UAM_ASSERT(uam::io::WriteTextFile(repo / "old.txt", "old\n"));
			UAM_ASSERT(uam::io::WriteTextFile(repo / "gone.txt", "gone\n"));
			UAM_ASSERT(uam::io::WriteTextFile(repo / "run.sh", "echo\n"));
			UAM_ASSERT(uam::io::WriteTextFile(repo / ".gitignore", "*.secret\n"));
			UAM_ASSERT(uam::io::WriteBinaryFile(repo / "picture.bin", std::string("\0\1\2\xff", 4)));
			UAM_ASSERT(RunGitForTest(repo, "init"));
			UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
			UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
			UAM_ASSERT(RunGitForTest(repo, "add ."));
			UAM_ASSERT(RunGitForTest(repo, "commit -m initial"));
			app.data_root = temp.root / "data";
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		}

		/// `kept` leaves the chat in UAM; otherwise it is deleted and its worktree belongs to nobody.
		fs::path AddWorktree(const std::string& id, const bool kept)
		{
			ChatSession chat;
			chat.id = id;
			chat.workspace_directory = repo.string();
			UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, chat).ok);
			const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
			branches[id] = chat.workspace_branch_name;
			if (kept) app.chats.push_back(chat);
			else UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, id).Failed());
			return worktree;
		}

		void Age()
		{
			const fs::file_time_type old = fs::file_time_type::clock::now() - std::chrono::hours(24 * 15);
			for (const fs::path& root : {repo / ".git", app.data_root})
				for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root))
					if (!entry.is_symlink()) fs::last_write_time(entry.path(), old);
		}

		void Scan()
		{
			uam::WorktreeRetentionService service;
			std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
			RunRetentionPasses(service, app, now);
			service.Stop();
		}

		const uam::WorktreeCleanupQuestion* QuestionFor(const fs::path& worktree) const
		{
			for (const uam::WorktreeCleanupQuestion& question : app.worktree_cleanup_questions)
				if (question.id == uam::WorktreeFolderKey(worktree)) return &question;
			return nullptr;
		}

		bool Answer(const uam::WorktreeCleanupAnswer answer, const fs::path& worktree, std::string& error, const uam::GitWorktreeService& git = uam::GitWorktreeService())
		{
			const uam::WorktreeCleanupQuestion* question = QuestionFor(worktree);
			UAM_ASSERT(question != nullptr);
			const auto task = uam::WorktreeRetentionService::Begin(app, answer, question->id, question->state, error);
			if (!task) return false;
			UAM_ASSERT(task->discard_chat_id.empty());
			const bool done = uam::WorktreeRetentionService::Run(*task, error, git);
			if (!task->tombstone.empty()) UAM_ASSERT(uam::FinishWorktreeTombstone(task->tombstone));
			uam::WorktreeRetentionService::Finish(app, *task, done);
			return done;
		}

		bool Restore(std::string& error)
		{
			const auto task = uam::WorktreeRetentionService::BeginRestore(app, app.chats.front(), error);
			if (!task) return false;
			const bool done = uam::WorktreeRetentionService::Run(*task, error);
			uam::WorktreeRetentionService::Finish(app, *task, done);
			return done;
		}

		TempDir temp;
		fs::path repo;
		uam::AppState app;
		std::map<std::string, std::string> branches;
	};

	/// Everything a restore has to bring back: each file's bytes and mode, what Git reports, what is staged, and the commit.
	std::string DescribeWorktree(const fs::path& worktree)
	{
		std::map<std::string, std::string> files;
		for (const fs::directory_entry& entry : fs::recursive_directory_iterator(worktree))
		{
			if (entry.path() == worktree / ".git") continue;
			std::string bytes;
			if (entry.is_regular_file()) UAM_ASSERT(uam::io::TryReadBinaryFile(entry.path(), bytes));
			files[uam::paths::PortablePathString(entry.path().lexically_relative(worktree))] = std::to_string(static_cast<int>(entry.status().permissions())) + ":" + bytes;
		}
		std::string text;
		for (const auto& [name, value] : files) text += name + "=" + value + "\n";
		for (const char* command : {"status --porcelain=v1 --untracked-files=all", "ls-files -s", "rev-parse HEAD", "symbolic-ref HEAD"})
		{
			const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand("git --no-optional-locks -C " + ShellQuoteForTest(worktree.string()) + " " + command, 20000);
			UAM_ASSERT(result.ok && result.exit_code == 0);
			text += result.output + "\n";
		}
		return text;
	}

	/// UAM writes its own files owner-only; people's and agents' files have the permissions Git checks out.
	void UseOrdinaryPermissions(const fs::path& worktree)
	{
#if !defined(_WIN32)
		const fs::perms ordinary = fs::status(worktree / ".git").permissions();
		for (const fs::directory_entry& entry : fs::recursive_directory_iterator(worktree))
			if (entry.is_regular_file() && !entry.is_symlink()) fs::permissions(entry.path(), ordinary);
#else
		(void)worktree;
#endif
	}

	/// One of every kind of change a person or agent can leave behind.
	void MakeEveryKindOfChange(const fs::path& worktree)
	{
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "committed.txt", "only on this branch\n"));
		UAM_ASSERT(RunGitForTest(worktree, "add committed.txt"));
		UAM_ASSERT(RunGitForTest(worktree, "commit -m local-only"));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "folder" / "app.txt", "one\nstaged\nthree\n"));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "added staged.txt", "staged version\n"));
		UAM_ASSERT(RunGitForTest(worktree, "add folder/app.txt " + ShellQuoteForTest("added staged.txt")));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "folder" / "app.txt", "one\nstaged\nthree  \nthen edited"));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "added staged.txt", "edited again\r\n"));
		UAM_ASSERT(RunGitForTest(worktree, "rm --quiet gone.txt"));
		UAM_ASSERT(fs::remove(worktree / "old.txt"));
		UAM_ASSERT(uam::io::WriteBinaryFile(worktree / "picture.bin", std::string("\0new\0\xfe", 6)));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "new folder" / uam::paths::PathFromUtf8("sch\xc3\xb6n.txt"), "untracked\n"));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "empty.txt", ""));
		UseOrdinaryPermissions(worktree);
#if !defined(_WIN32)
		fs::permissions(worktree / "run.sh", fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add);
#endif
	}
}

UAM_TEST(WorktreeCleanupNeverRemovesWorkWithoutAnAnswer)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-ask");
	const fs::path clean = fixture.AddWorktree("clean", false), dirty = fixture.AddWorktree("dirty", false), committed = fixture.AddWorktree("committed", false),
	    ignored = fixture.AddWorktree("ignored", false), both = fixture.AddWorktree("both", false), chat = fixture.AddWorktree("chat", true), tidy_chat = fixture.AddWorktree("tidy-chat", true);
	UAM_ASSERT(uam::io::WriteTextFile(dirty / "notes.txt", "unsaved\n"));
	UAM_ASSERT(uam::io::WriteTextFile(committed / "agent.txt", "agent\n"));
	UAM_ASSERT(RunGitForTest(committed, "add agent.txt"));
	UAM_ASSERT(RunGitForTest(committed, "commit -m local-only"));
	UAM_ASSERT(uam::io::WriteTextFile(ignored / "key.secret", "k\n"));
	UAM_ASSERT(uam::io::WriteTextFile(both / "notes.txt", "unsaved\n"));
	UAM_ASSERT(uam::io::WriteTextFile(both / "key.secret", "k\n"));
	UAM_ASSERT(uam::io::WriteTextFile(chat / "folder" / "app.txt", "changed\n"));
	fixture.Age();
	fixture.Scan();
	// Only the worktree that holds nothing goes by itself.
	UAM_ASSERT(!fs::exists(clean));
	for (const fs::path& kept : {dirty / "notes.txt", committed / "agent.txt", ignored / "key.secret", both / "key.secret", chat / "folder" / "app.txt", tidy_chat / "old.txt"}) UAM_ASSERT(fs::exists(kept));
	UAM_ASSERT_EQ(fixture.app.worktree_cleanup_questions.size(), std::size_t{4});
	UAM_ASSERT(fixture.QuestionFor(ignored) == nullptr && fixture.QuestionFor(tidy_chat) == nullptr);
	UAM_ASSERT(fixture.QuestionFor(dirty)->changed == std::vector<std::string>{"notes.txt"});
	UAM_ASSERT_EQ(fixture.QuestionFor(committed)->commits, std::size_t{1});
	UAM_ASSERT_EQ(fixture.QuestionFor(committed)->changed_count, std::size_t{0});
	UAM_ASSERT(fixture.QuestionFor(both)->ignored == std::vector<std::string>{"key.secret"});
	UAM_ASSERT_EQ(fixture.QuestionFor(chat)->chat_id, std::string("chat"));

	// Told once, also after a restart; the question itself stays open and nothing is removed meanwhile.
	UAM_ASSERT(!fixture.QuestionFor(dirty)->told);
	std::string error;
	UAM_ASSERT(fixture.Answer(uam::WorktreeCleanupAnswer::Told, dirty, error));
	fixture.app.worktree_cleanup_questions.clear();
	fixture.Scan();
	UAM_ASSERT(fixture.QuestionFor(dirty)->told && !fixture.QuestionFor(committed)->told);
	UAM_ASSERT(fs::exists(dirty / "notes.txt"));

	// Keep: not asked again until it is used and goes idle once more.
	UAM_ASSERT(fixture.Answer(uam::WorktreeCleanupAnswer::Keep, dirty, error));
	UAM_ASSERT(fixture.QuestionFor(dirty) == nullptr);
	fixture.Scan();
	UAM_ASSERT(fixture.QuestionFor(dirty) == nullptr && fs::exists(dirty / "notes.txt"));
	UAM_ASSERT(uam::io::WriteTextFile(dirty / "notes.txt", "used again\n"));
	fixture.Scan();
	UAM_ASSERT(fixture.QuestionFor(dirty) == nullptr);
	for (const fs::path& used : {dirty / "notes.txt", dirty}) fs::last_write_time(used, fs::file_time_type::clock::now() - std::chrono::hours(24 * 14 + 1));
	fixture.Scan();
	UAM_ASSERT(fixture.QuestionFor(dirty) != nullptr && !fixture.QuestionFor(dirty)->told);

	// An answer counts only for what was shown.
	UAM_ASSERT(uam::io::WriteTextFile(committed / "late.txt", "written after the question\n"));
	UAM_ASSERT(!fixture.Answer(uam::WorktreeCleanupAnswer::Remove, committed, error));
	UAM_ASSERT(fs::exists(committed / "late.txt") && !error.empty());
	UAM_ASSERT(!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, dirty, error));
	UAM_ASSERT(fs::exists(dirty / "notes.txt"));
	UAM_ASSERT(fixture.Answer(uam::WorktreeCleanupAnswer::Remove, dirty, error));
	UAM_ASSERT(!fs::exists(dirty));
	UAM_ASSERT(RunGitForTest(fixture.repo, "rev-parse --verify " + ShellQuoteForTest(fixture.branches["dirty"])));

	// Switched off: the questions go and everything stays.
	uam::WorktreeRetentionService service;
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
	fixture.app.settings.worktree_cleanup_enabled = false;
	RunRetentionPasses(service, fixture.app, now);
	service.Stop();
	UAM_ASSERT(fixture.app.worktree_cleanup_questions.empty());
	for (const fs::path& kept : {committed / "late.txt", ignored / "key.secret", both / "key.secret", chat / "folder" / "app.txt", tidy_chat / "old.txt"}) UAM_ASSERT(fs::exists(kept));
}

UAM_TEST(WorktreeCleanupAnswerForAChatRemovesOnlyWhatWasShownAndKeepsTheBranch)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-chat");
	const fs::path worktree = fixture.AddWorktree("owner", true);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "agent.txt", "agent\n"));
	UAM_ASSERT(RunGitForTest(worktree, "add agent.txt"));
	UAM_ASSERT(RunGitForTest(worktree, "commit -m local-only"));
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "unsaved\n"));
	fixture.Age();
	fixture.Scan();
	const uam::WorktreeCleanupQuestion question = *fixture.QuestionFor(worktree);
	std::string error;
	const auto task = uam::WorktreeRetentionService::Begin(fixture.app, uam::WorktreeCleanupAnswer::Remove, question.id, question.state, error);
	UAM_ASSERT(task);
	UAM_ASSERT_EQ(task->discard_chat_id, std::string("owner"));
	UAM_ASSERT(uam::WorktreeRetentionService::StillAsShown(*task));

	// A provider that started in it since, or a file written since, keeps it.
	fixture.app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	fixture.app.acp_sessions.back()->chat_id = "owner";
	UAM_ASSERT(!uam::WorktreeRetentionService::Begin(fixture.app, uam::WorktreeCleanupAnswer::Remove, question.id, question.state, error));
	fixture.app.acp_sessions.clear();
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "written after the question\n"));
	UAM_ASSERT(!uam::WorktreeRetentionService::StillAsShown(*task));
	UAM_ASSERT(fs::exists(worktree / "notes.txt"));

	fixture.Age();
	fixture.Scan();
	const uam::WorktreeCleanupQuestion answered = *fixture.QuestionFor(worktree);
	ChatSession& chat = fixture.app.chats.front();
	// A file written after the last check but before the removal keeps the worktree too.
	const uam::GitWorktreeService late([&](const uam::GitWorktreeCleanupStage stage) { if (stage == uam::GitWorktreeCleanupStage::BeforeWorktreeRemoval) UAM_ASSERT(uam::io::WriteTextFile(worktree / "late.txt", "late\n")); });
	UAM_ASSERT(!late.DiscardChatChanges(fixture.app, chat, answered.state).ok);
	UAM_ASSERT(fs::exists(worktree / "late.txt") && !chat.workspace_worktree_directory.empty());
	UAM_ASSERT(fs::remove(worktree / "late.txt"));
	const uam::GitWorktreeOperationResult removed = uam::GitWorktreeService().DiscardChatChanges(fixture.app, chat, answered.state);
	if (!removed.ok) uam_test::Fail(removed.message.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(!fs::exists(worktree) && chat.workspace_worktree_directory.empty());
	UAM_ASSERT(RunGitForTest(fixture.repo, "cat-file -e " + ShellQuoteForTest(fixture.branches["owner"] + ":agent.txt")));
}

UAM_TEST(WorktreeCleanupKeepsOnlyChangedFilesAndRestoresEveryKindOfChange)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-save");
	const fs::path worktree = fixture.AddWorktree("saver", true);
	MakeEveryKindOfChange(worktree);
	const std::string before = DescribeWorktree(worktree);
	fixture.Age();
	fixture.Scan();
	std::string error;
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(!fs::exists(worktree));
	UAM_ASSERT_EQ(fixture.app.saved_worktrees.size(), std::size_t{1});
	UAM_ASSERT(fixture.app.saved_worktrees.front().chat_ids == std::vector<std::string>{"saver"});

	// The chat waits for its folder instead of starting in an empty one, and the saved copy outlives any age while the chat exists.
	const uam::WorktreeLaunchPreparationResult launch = uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front());
	UAM_ASSERT(launch.state == uam::WorktreeLaunchPreparationState::Failed && launch.error == uam::kWorktreeReducedMessage);
	fixture.Age();
	fixture.Scan();
	UAM_ASSERT(fixture.app.worktree_cleanup_questions.empty());
	UAM_ASSERT_EQ(fixture.app.saved_worktrees.size(), std::size_t{1});

	// Even a deleted branch does not take the commit with it.
	UAM_ASSERT(RunGitForTest(fixture.repo, "branch -D " + ShellQuoteForTest(fixture.branches["saver"])));
	UAM_ASSERT(RunGitForTest(fixture.repo, "reflog expire --expire=now --all"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "gc --prune=now --quiet"));
	if (!fixture.Restore(error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(DescribeWorktree(worktree), before);
	UAM_ASSERT(fixture.app.saved_worktrees.empty());
	UAM_ASSERT(uam::ListSavedWorktreeChanges(fixture.app.data_root).empty());
	UAM_ASSERT(uam::PrepareWorktreeForLaunch(fixture.app, fixture.app.chats.front()).state == uam::WorktreeLaunchPreparationState::Ready);
}

UAM_TEST(WorktreeCleanupLosesNothingWhenItStopsBetweenSavingAndRemoving)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-crash");
	const fs::path worktree = fixture.AddWorktree("crash", true);
	MakeEveryKindOfChange(worktree);
	const std::string before = DescribeWorktree(worktree);
	fixture.Age();
	fixture.Scan();
	const uam::GitWorktreeService stops([](const uam::GitWorktreeCleanupStage stage) { if (stage == uam::GitWorktreeCleanupStage::BeforeWorktreeRemoval) throw std::runtime_error("stopped"); });
	std::string error;
	bool stopped = false;
	try { (void)fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error, stops); }
	catch (const std::runtime_error&) { stopped = true; }
	UAM_ASSERT(stopped);
	// The worktree is whole, the finished copy is there too, and the chat simply goes on in its folder.
	UAM_ASSERT_EQ(DescribeWorktree(worktree), before);
	UAM_ASSERT_EQ(uam::ListSavedWorktreeChanges(fixture.app.data_root).size(), std::size_t{1});
	UAM_ASSERT(!uam::SavedChangesInPlaceOfWorktree(fixture.app.data_root, fixture.app.chats.front()));
	fixture.Scan();
	UAM_ASSERT(fixture.QuestionFor(worktree) != nullptr);
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);

	// It stopped right after the folder was moved aside: the next scan deletes that folder and the copy still restores everything.
	UAM_ASSERT(!fs::exists(worktree));
	if (!fixture.Restore(error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(DescribeWorktree(worktree), before);
	fixture.Age();
	fixture.Scan();
	const uam::WorktreeCleanupQuestion question = *fixture.QuestionFor(worktree);
	const auto task = uam::WorktreeRetentionService::Begin(fixture.app, uam::WorktreeCleanupAnswer::SaveChanges, question.id, question.state, error);
	UAM_ASSERT(task && uam::WorktreeRetentionService::Run(*task, error));
	UAM_ASSERT(fs::exists(task->tombstone));
	fixture.app.worktree_cleanup_questions.clear();
	fixture.Scan();
	UAM_ASSERT(!fs::exists(task->tombstone));
	if (!fixture.Restore(error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(DescribeWorktree(worktree), before);
}

UAM_TEST(WorktreeCleanupKeepsTheWholeWorktreeWhenAnyPartCannotBeSavedExactly)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-refuse");
	std::vector<std::pair<std::string, std::function<void(const fs::path&)>>> cases{
	    {"ignored", [](const fs::path& worktree) { UAM_ASSERT(uam::io::WriteTextFile(worktree / "key.secret", "k\n")); }},
	    {"empty-folder", [](const fs::path& worktree) { fs::create_directories(worktree / "nothing here"); }},
	    {"nested", [](const fs::path& worktree) { UAM_ASSERT(uam::io::WriteTextFile(worktree / "inner" / "a.txt", "a\n")); UAM_ASSERT(RunGitForTest(worktree / "inner", "init")); UAM_ASSERT(RunGitForTest(worktree / "inner", "add .")); UAM_ASSERT(RunGitForTest(worktree / "inner", "-c user.name=UAM -c user.email=uam@example.test commit -m inner")); }},
	    {"converted", [](const fs::path& worktree) { UAM_ASSERT(uam::io::WriteTextFile(worktree / ".gitattributes", "*.dat text\n")); UAM_ASSERT(uam::io::WriteBinaryFile(worktree / "lines.dat", "a\r\nb\r\n")); UseOrdinaryPermissions(worktree); }},
	    {"submodule", [&](const fs::path& worktree) { UAM_ASSERT(RunGitForTest(worktree, "-c protocol.file.allow=always submodule add " + ShellQuoteForTest(fixture.repo.string()) + " part")); }},
	    {"merge", [](const fs::path& worktree) {
		    UAM_ASSERT(RunGitForTest(worktree, "commit --allow-empty -m side"));
		    UAM_ASSERT(RunGitForTest(worktree, "branch side"));
		    UAM_ASSERT(RunGitForTest(worktree, "reset --quiet --hard HEAD~1"));
		    UAM_ASSERT(RunGitForTest(worktree, "commit --allow-empty -m own"));
		    UAM_ASSERT(RunGitForTest(worktree, "merge --no-commit --no-ff side"));
	    }}};
#if !defined(_WIN32)
	cases.push_back({"link", [](const fs::path& worktree) { fs::create_symlink("old.txt", worktree / "link.txt"); }});
	cases.push_back({"private", [](const fs::path& worktree) { UAM_ASSERT(uam::io::WriteTextFile(worktree / "private.txt", "p\n")); fs::permissions(worktree / "private.txt", fs::perms::owner_read | fs::perms::owner_write); }});
#endif
	const std::vector<std::string> reasons{"Ignored files", "nothing here", "inner", "lines.dat", "submodules", "unfinished", "link", "permissions of private.txt"};
	std::vector<fs::path> worktrees;
	for (const auto& [name, change] : cases)
	{
		worktrees.push_back(fixture.AddWorktree(name, true));
		UAM_ASSERT(uam::io::WriteTextFile(worktrees.back() / "notes.txt", "unsaved\n"));
		UseOrdinaryPermissions(worktrees.back());
		change(worktrees.back());
	}
	fixture.Age();
	fixture.Scan();
	for (std::size_t index = 0; index < cases.size(); ++index)
	{
		std::string error;
		if (fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktrees[index], error)) uam_test::Fail(("saved " + cases[index].first).c_str(), __FILE__, __LINE__);
		if (error.find("The whole worktree was kept.") == std::string::npos || error.find(reasons[index]) == std::string::npos) uam_test::Fail((cases[index].first + ": " + error).c_str(), __FILE__, __LINE__);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(worktrees[index] / "notes.txt"), "unsaved\n");
	}
	UAM_ASSERT(uam::ListSavedWorktreeChanges(fixture.app.data_root).empty());
	// The second checkouts made to try are gone, with their Git records.
	UAM_ASSERT(fs::is_empty(fixture.app.data_root / "worktrees" / "saved"));
}

UAM_TEST(WorktreeCleanupSavedFilesOfASnapshotOutliveTheirChatUntilAnswered)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-cleanup-snapshot");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const PlainFolderSnapshot snapshot = CreatePlainFolderSnapshot(app, temp.root, "saved-snapshot");
	app.chats.push_back(snapshot.chat);
	UAM_ASSERT(uam::io::WriteTextFile(snapshot.worktree / "notes.txt", "changed in the snapshot\n"));
	UseOrdinaryPermissions(snapshot.worktree);
	const std::string before = DescribeWorktree(snapshot.worktree);
	const auto scan = [&]
	{
		uam::WorktreeRetentionService service;
		std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
		RunRetentionPasses(service, app, now);
		service.Stop();
	};
	const auto answer = [&](const uam::WorktreeCleanupAnswer choice)
	{
		std::string error;
		UAM_ASSERT_EQ(app.worktree_cleanup_questions.size(), std::size_t{1});
		const uam::WorktreeCleanupQuestion question = app.worktree_cleanup_questions.front();
		const auto task = uam::WorktreeRetentionService::Begin(app, choice, question.id, question.state, error);
		if (!task || !uam::WorktreeRetentionService::Run(*task, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		if (!task->tombstone.empty()) UAM_ASSERT(uam::FinishWorktreeTombstone(task->tombstone));
		uam::WorktreeRetentionService::Finish(app, *task, true);
	};
	AgeTree(app.data_root);
	scan();
	answer(uam::WorktreeCleanupAnswer::SaveChanges);
	UAM_ASSERT(!fs::exists(snapshot.worktree) && fs::exists(snapshot.repository / ".git"));

	std::string error;
	const auto restore = uam::WorktreeRetentionService::BeginRestore(app, app.chats.front(), error);
	if (!restore || !uam::WorktreeRetentionService::Run(*restore, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(DescribeWorktree(snapshot.worktree), before);
	AgeTree(app.data_root);
	scan();
	answer(uam::WorktreeCleanupAnswer::SaveChanges);

	// With the chat gone, neither the saved files nor the repository they need go before the person says so.
	app.chats.clear();
	UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, snapshot.chat.id).Failed());
	AgeTree(app.data_root);
	scan();
	UAM_ASSERT(fs::exists(snapshot.repository / ".git"));
	UAM_ASSERT(app.worktree_cleanup_questions.front().saved_copy);
	answer(uam::WorktreeCleanupAnswer::Remove);
	UAM_ASSERT(uam::ListSavedWorktreeChanges(app.data_root).empty());
	AgeTree(app.data_root);
	scan();
	UAM_ASSERT(!fs::exists(snapshot.repository));
}

UAM_TEST(WorktreeCleanupRemovingASnapshotWorktreeKeepsItsCommits)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-cleanup-snapshot-commits");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const PlainFolderSnapshot snapshot = CreatePlainFolderSnapshot(app, temp.root, "snap");
	app.chats.push_back(snapshot.chat);
	UAM_ASSERT(uam::io::WriteTextFile(snapshot.worktree / "agent.txt", "agent\n"));
	UAM_ASSERT(RunGitForTest(snapshot.worktree, "add agent.txt"));
	UAM_ASSERT(RunGitForTest(snapshot.worktree, "-c user.name=UAM -c user.email=uam@example.test commit -m work"));
	AgeTree(app.data_root);
	uam::WorktreeRetentionService service;
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
	RunRetentionPasses(service, app, now);
	UAM_ASSERT_EQ(app.worktree_cleanup_questions.size(), std::size_t{1});
	const uam::WorktreeCleanupQuestion question = app.worktree_cleanup_questions.front();
	UAM_ASSERT(question.snapshot);
	const uam::GitWorktreeOperationResult removed = uam::GitWorktreeService().DiscardChatChanges(app, app.chats.front(), question.state);
	if (!removed.ok) uam_test::Fail(removed.message.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(!fs::exists(snapshot.worktree));
	// The chat can take a new snapshot; the old one is kept beside it, also by later scans.
	UAM_ASSERT(!fs::exists(snapshot.repository));
	AgeTree(app.data_root);
	app.chats.clear();
	RunRetentionPasses(service, app, now);
	service.Stop();
	std::size_t kept = 0;
	for (const fs::directory_entry& entry : fs::directory_iterator(snapshot.repository.parent_path()))
		if (RunGitForTest(entry.path(), "cat-file -e " + ShellQuoteForTest(question.branch_name + ":agent.txt"))) ++kept;
	UAM_ASSERT_EQ(kept, std::size_t{1});
}

UAM_TEST(WorktreeCleanupLooksInsideFoldersAndAtFilesGitWasToldToOverlook)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-hidden");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.repo / ".gitignore", "*.secret\nstore/\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -am ignore-store"));
	const fs::path used = fixture.AddWorktree("used", false), idle = fixture.AddWorktree("idle", false), nested = fixture.AddWorktree("nested", false),
	    skipped = fixture.AddWorktree("skipped", false), assumed = fixture.AddWorktree("assumed", false);
	const fs::path linked = fixture.AddWorktree("linked", false);
#if !defined(_WIN32)
	fs::create_directories(linked / "store" / "bin");
	fs::create_symlink("../notes.txt", linked / "store" / "bin" / "tool");
#endif
	for (const fs::path& worktree : {used, idle, linked})
	{
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "unsaved\n"));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "store" / "deep" / "db.txt", "old\n"));
	}
	UAM_ASSERT(uam::io::WriteTextFile(nested / "inner" / "a.txt", "a\n"));
	UAM_ASSERT(RunGitForTest(nested / "inner", "init"));
	UAM_ASSERT(RunGitForTest(nested / "inner", "add ."));
	UAM_ASSERT(RunGitForTest(nested / "inner", "-c user.name=UAM -c user.email=uam@example.test commit -m inner"));
	UAM_ASSERT(RunGitForTest(skipped, "update-index --skip-worktree old.txt"));
	UAM_ASSERT(RunGitForTest(assumed, "update-index --assume-unchanged old.txt"));
	for (const fs::path& worktree : {skipped, assumed}) UAM_ASSERT(uam::io::WriteTextFile(worktree / "old.txt", "my local settings\n"));
	fixture.Age();
	fs::last_write_time(used / "store" / "deep" / "db.txt", fs::file_time_type::clock::now());
	fixture.Scan();
	UAM_ASSERT(fixture.QuestionFor(used) == nullptr && fs::exists(used));
	UAM_ASSERT(fixture.QuestionFor(idle)->ignored == std::vector<std::string>{"store/ (1 file)"});
	for (const fs::path& worktree : {skipped, assumed}) UAM_ASSERT(fixture.QuestionFor(worktree)->changed == std::vector<std::string>{"old.txt"});
	std::string error;
	// What did not change is removed as answered, links included.
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::Remove, linked, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(!fs::exists(linked));
	for (const fs::path& written : {idle / "store" / "deep" / "db.txt", nested / "inner" / "a.txt", skipped / "old.txt"})
		UAM_ASSERT(uam::io::WriteTextFile(written, "written after the question\n"));
	for (const fs::path& worktree : {idle, nested, skipped}) UAM_ASSERT(!fixture.Answer(uam::WorktreeCleanupAnswer::Remove, worktree, error) && fs::exists(worktree));
}

UAM_TEST(WorktreeCleanupCountsEveryChatThatWorksInTheFolder)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-side");
	const fs::path worktree = fixture.AddWorktree("owner", true);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "unsaved\n"));
	UseOrdinaryPermissions(worktree);
	ChatSession side;
	side.id = "side";
	side.temporary_parent_chat_id = "owner";
	side.workspace_directory = worktree.string();
	fixture.app.chats.push_back(side);
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, side));
	const auto run_side_chat = [&]
	{
		fixture.app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
		fixture.app.acp_sessions.back()->chat_id = "side";
	};
	fixture.Age();
	run_side_chat();
	fixture.Scan();
	UAM_ASSERT(fixture.QuestionFor(worktree) == nullptr);
	fixture.app.acp_sessions.clear();
	fs::last_write_time(AppPaths::UamChatFilePath(fixture.app.data_root, "side"), fs::file_time_type::clock::now());
	fixture.Scan();
	UAM_ASSERT(fixture.QuestionFor(worktree) == nullptr);
	fixture.Age();
	fixture.Scan();
	const uam::WorktreeCleanupQuestion question = *fixture.QuestionFor(worktree);
	UAM_ASSERT(question.shared);
	std::string error;
	UAM_ASSERT(!uam::WorktreeRetentionService::Begin(fixture.app, uam::WorktreeCleanupAnswer::Remove, question.id, question.state, error));
	run_side_chat();
	UAM_ASSERT(!uam::WorktreeRetentionService::Begin(fixture.app, uam::WorktreeCleanupAnswer::SaveChanges, question.id, question.state, error));
	fixture.app.acp_sessions.clear();
	UAM_ASSERT(uam::WorktreeRetentionService::Begin(fixture.app, uam::WorktreeCleanupAnswer::SaveChanges, question.id, question.state, error)->chat_ids.size() == 2);
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);

	// No chat starts in the empty place, and a folder something made there meanwhile does not hide or block the saved copy.
	UAM_ASSERT(uam::io::WriteTextFile(worktree / ".UAM" / "note.md", "written meanwhile\n"));
	for (ChatSession& chat : fixture.app.chats.EditAll()) UAM_ASSERT(uam::PrepareWorktreeForLaunch(fixture.app, chat).error == uam::kWorktreeReducedMessage);
	(void)uam::WorktreeRetentionService::RefreshSavedWorktrees(fixture.app);
	UAM_ASSERT_EQ(fixture.app.saved_worktrees.front().chat_ids.size(), std::size_t{2});
	if (!fixture.Restore(error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(worktree / "notes.txt"), "unsaved\n");
	std::size_t found = 0;
	for (const fs::directory_entry& entry : fs::directory_iterator(worktree.parent_path()))
		if (entry.path() != worktree && fs::exists(entry.path() / ".UAM" / "note.md")) ++found;
	UAM_ASSERT_EQ(found, std::size_t{1});
}

UAM_TEST(WorktreeCleanupQuestionsFollowDeletedChatsWithoutWaitingForTheNextScan)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-deleted-chats");
	uam::AppState& app = fixture.app;
	const auto add_visitor = [&](const std::string& id, const fs::path& worktree)
	{
		ChatSession chat;
		chat.id = id;
		chat.workspace_directory = worktree.string();
		app.chats.push_back(chat);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	};
	const fs::path shared = fixture.AddWorktree("shared", true), own = fixture.AddWorktree("own", true), visited = fixture.AddWorktree("visited", true);
	for (const fs::path& worktree : {shared, own, visited}) UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "unsaved\n"));
	add_visitor("shared-other", shared);
	add_visitor("visited-other", visited);
	fixture.Age();
	uam::WorktreeRetentionService service;
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
	RunRetentionPasses(service, app, now);
	UAM_ASSERT_EQ(app.worktree_cleanup_questions.size(), std::size_t{3});
	UAM_ASSERT(fixture.QuestionFor(shared)->shared && fixture.QuestionFor(visited)->shared && !fixture.QuestionFor(own)->shared);
	UAM_ASSERT(!service.Poll(app, now));

	uam::WorkspaceDeletionTask deletion;
	UAM_ASSERT(uam::PrepareChatDeletion(app, {"shared-other", "own", "visited"}, deletion));
	UAM_ASSERT(uam::StageWorkspaceDeletion(deletion));
	uam::CommitWorkspaceDeletion(app, deletion);
	UAM_ASSERT(!deletion.commit_rejected);
	UAM_ASSERT(uam::CleanupWorkspaceDeletion(deletion));
	UAM_ASSERT(service.Poll(app, now));
	UAM_ASSERT(!service.Poll(app, now));
	UAM_ASSERT(!fixture.QuestionFor(shared)->shared);
	UAM_ASSERT_EQ(fixture.QuestionFor(shared)->chat_id, std::string("shared"));
	UAM_ASSERT(fixture.QuestionFor(own)->chat_id.empty());
	// Only a chat that does not own the worktree is left in it, so it is in use and nobody can be asked.
	UAM_ASSERT(fixture.QuestionFor(visited) == nullptr);

	std::string error;
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::Remove, own, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(!fs::exists(own) && fs::exists(shared) && fs::exists(visited));
	const uam::WorktreeCleanupQuestion question = *fixture.QuestionFor(shared);
	const auto task = uam::WorktreeRetentionService::Begin(app, uam::WorktreeCleanupAnswer::Remove, question.id, question.state, error);
	if (!task) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(task->discard_chat_id, std::string("shared"));
	UAM_ASSERT(uam::WorktreeRetentionService::StillAsShown(*task));
	const uam::GitWorktreeOperationResult removed = uam::GitWorktreeService().DiscardChatChanges(app, *ChatDomainService().FindChatById(app, "shared"), question.state);
	if (!removed.ok) uam_test::Fail(removed.message.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(!fs::exists(shared));
	uam::WorktreeRetentionService::Finish(app, *task, true);
	service.Stop();
}

UAM_TEST(WorktreeCleanupAnswerAfterAChatWasDeletedNeedsNoScanInBetween)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-deleted-now");
	const fs::path worktree = fixture.AddWorktree("own", true);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "unsaved\n"));
	fixture.Age();
	fixture.Scan();
	UAM_ASSERT_EQ(fixture.QuestionFor(worktree)->chat_id, std::string("own"));
	fixture.app.chats.clear();
	UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(fixture.app.data_root, "own").Failed());
	std::string error;
	UAM_ASSERT(!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error) && fs::exists(worktree / "notes.txt"));
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::Remove, worktree, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(!fs::exists(worktree));
	UAM_ASSERT(RunGitForTest(fixture.repo, "rev-parse --verify " + ShellQuoteForTest(fixture.branches["own"])));
}

UAM_TEST(WorktreeCleanupIsNotHeldUpByTheFinishedAgentsOfADeletedChat)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-finished-agents");
	uam::AppState& app = fixture.app;
	const fs::path clean = fixture.AddWorktree("clean", true), changed = fixture.AddWorktree("changed", true), orphan = fixture.AddWorktree("orphan", false);
	UAM_ASSERT(uam::io::WriteTextFile(changed / "notes.txt", "unsaved\n"));
	for (const auto& [root, worktree] : {std::pair<std::string, fs::path>("clean", clean), std::pair<std::string, fs::path>("changed", changed)})
	{
		ChatSession agent;
		agent.id = root + "-agent";
		agent.agent_run_id = agent.id + "-run";
		agent.workspace_directory = worktree.string();
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, agent));
		ChatHistorySyncService().RetainHiddenAgentChatOwnership(app, agent);
		AgentRun run;
		run.id = agent.agent_run_id;
		run.root_chat_id = root;
		run.transcript_chat_id = agent.id;
		run.status = "completed";
		app.agent_runs.push_back(run);
	}
	for (const char* root : {"clean", "changed"}) UAM_ASSERT(RemoveChatById(app, root));
	UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(app.data_root, "clean-agent")) && !fs::exists(AppPaths::UamChatFilePath(app.data_root, "changed-agent")));
	// The runs' own records outlive the chat and stop nothing.
	UAM_ASSERT_EQ(app.agent_runs.size(), std::size_t{2});
	fixture.Age();
	fixture.Scan();
	UAM_ASSERT(!fs::exists(clean) && !fs::exists(orphan) && fs::exists(changed / "notes.txt"));
	UAM_ASSERT_EQ(app.worktree_cleanup_questions.size(), std::size_t{1});
	UAM_ASSERT(fixture.QuestionFor(changed) != nullptr && fixture.QuestionFor(changed)->chat_id.empty());
}

UAM_TEST(WorktreeCleanupKeepsAWorktreeUsedWhileItIsSavedOrChecked)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-during");
	const fs::path worktree = fixture.AddWorktree("owner", true);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "unsaved\n"));
	UseOrdinaryPermissions(worktree);
	std::string error;
	for (const char* command : {"add notes.txt", "commit -m meanwhile"})
	{
		fixture.Age();
		fixture.Scan();
		const uam::GitWorktreeService during([&](const uam::GitWorktreeCleanupStage stage) { if (stage == uam::GitWorktreeCleanupStage::BeforeWorktreeRemoval) UAM_ASSERT(RunGitForTest(worktree, command)); });
		UAM_ASSERT(!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error, during));
		UAM_ASSERT(fs::exists(worktree / "notes.txt") && uam::ListSavedWorktreeChanges(fixture.app.data_root).empty());
	}

	// UAM stopped while the worktree was away from its place to be checked: the next scan puts it back.
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "late.txt", "late\n"));
	const fs::path checked = fixture.app.data_root / "worktrees" / *worktree.lexically_relative(fixture.app.data_root / "worktrees").begin() / "checking-worktree-1234567890123456";
	UAM_ASSERT(RunGitForTest(fixture.repo, "worktree move " + ShellQuoteForTest(worktree.string()) + " " + ShellQuoteForTest(checked.string())));
	UAM_ASSERT(!fs::exists(worktree));
	// Also with cleanup off, and with something created at its place meanwhile.
	fixture.app.settings.worktree_cleanup_enabled = false;
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "attached.txt", "meanwhile\n"));
	fixture.Scan();
	UAM_ASSERT(!fs::exists(checked) && fs::exists(worktree / "late.txt") && !fs::exists(worktree / "attached.txt"));
	std::size_t found = 0;
	for (const fs::directory_entry& entry : fs::directory_iterator(worktree.parent_path())) if (fs::exists(entry.path() / "attached.txt")) ++found;
	UAM_ASSERT_EQ(found, std::size_t{1});
}

#if !defined(_WIN32)
UAM_TEST(WorktreeCleanupReadsFileListsTooLongForOneAnswerAndLeavesSubmodulesToThePerson)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-large");
	const std::string name(230, 'n');
	for (int folder = 0; folder < 4; ++folder)
	{
		fs::create_directories(fixture.repo / std::to_string(folder));
		for (int file = 0; file < 4700; ++file) std::ofstream(fixture.repo / std::to_string(folder) / (name + std::to_string(file)));
	}
	UAM_ASSERT(RunGitForTest(fixture.repo, "add ."));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -q -m many"));
	const fs::path clean = fixture.AddWorktree("clean", false), hidden = fixture.AddWorktree("hidden", false), modules = fixture.AddWorktree("modules", false);
	const std::string marked = "2/" + name + "7";
	UAM_ASSERT(RunGitForTest(hidden, "update-index --skip-worktree " + marked));
	UAM_ASSERT(uam::io::WriteTextFile(hidden / marked, "my local settings\n"));
	UAM_ASSERT(RunGitForTest(modules, "-c protocol.file.allow=always submodule add --quiet " + ShellQuoteForTest(fixture.repo.string()) + " part"));
	fixture.Age();
	fixture.Scan();
	UAM_ASSERT(!fs::exists(clean));
	UAM_ASSERT(fixture.QuestionFor(hidden)->changed == std::vector<std::string>{marked});
	UAM_ASSERT(fixture.QuestionFor(modules)->submodules);
	std::string error;
	UAM_ASSERT(!fixture.Answer(uam::WorktreeCleanupAnswer::Remove, modules, error) && fs::exists(modules / "part" / "old.txt"));
	UAM_ASSERT(error.find("submodules") != std::string::npos);
}
#endif

UAM_TEST(WorktreeCleanupDiscardAlsoRemovesACopyAnInterruptedSaveLeft)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-stale");
	const fs::path worktree = fixture.AddWorktree("owner", true);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "unsaved\n"));
	UseOrdinaryPermissions(worktree);
	fixture.Age();
	fixture.Scan();
	const uam::GitWorktreeService stops([](const uam::GitWorktreeCleanupStage stage) { if (stage == uam::GitWorktreeCleanupStage::BeforeWorktreeRemoval) throw std::runtime_error("stopped"); });
	std::string error;
	try { (void)fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error, stops); }
	catch (const std::runtime_error&) {}
	const std::vector<uam::SavedWorktreeChanges> copies = uam::ListSavedWorktreeChanges(fixture.app.data_root);
	UAM_ASSERT_EQ(copies.size(), std::size_t{1});
	UAM_ASSERT(copies.front().files == std::vector<std::string>{"notes.txt"});
	UAM_ASSERT(uam::GitWorktreeService().DiscardChatChanges(fixture.app, fixture.app.chats.front()).ok);
	UAM_ASSERT(uam::ListSavedWorktreeChanges(fixture.app.data_root).empty());
}

UAM_TEST(WorktreeCleanupSavedFilesKeepTheirPlaceFromAChatWithTheSameName)
{
	if (!GitAvailableForTests()) return;
	for (const bool plain : {false, true})
	{
		CleanupFixture fixture(plain ? "uam-cleanup-name-plain" : "uam-cleanup-name-git");
		uam::AppState& app = fixture.app;
		fs::path source = fixture.repo;
		if (plain)
		{
			source = fixture.temp.root / "plain";
			UAM_ASSERT(uam::io::WriteTextFile(source / "app.txt", "one\n"));
		}
		const auto add_chat = [&](const std::string& id)
		{
			ChatSession chat;
			chat.id = id;
			chat.title = "Fix login";
			chat.workspace_directory = source.string();
			const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chat);
			if (!created.ok) uam_test::Fail(created.message.c_str(), __FILE__, __LINE__);
			UAM_ASSERT_EQ(created.status.managed_repository, plain);
			app.chats.push_back(chat);
			const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
			UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "written for " + id + "\n"));
			UseOrdinaryPermissions(worktree);
			return worktree;
		};
		const auto age = [&] { fixture.Age(); AgeTree(app.data_root); };
		const auto saved_files = [&] { return uam::ListSavedWorktreeChanges(app.data_root).size(); };
		std::string error;
		const fs::path first = add_chat("first");
		const std::string branch = std::as_const(app.chats).front().workspace_branch_name;
		age();
		fixture.Scan();
		if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, first, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		UAM_ASSERT(!fs::exists(first) && saved_files() == 1);
		// Without the branch, only the saved files and the first chat itself still say that the place is taken.
		if (!plain) UAM_ASSERT(RunGitForTest(source, "branch -D " + ShellQuoteForTest(branch)));

		const fs::path second = add_chat("second");
		UAM_ASSERT(uam::WorktreeFolderKey(second) != uam::WorktreeFolderKey(first));
		age();
		fixture.Scan();
		if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, second, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		UAM_ASSERT_EQ(saved_files(), std::size_t{2});
		if (!fixture.Restore(error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(first / "notes.txt"), std::string("written for first\n"));

		// The place stays taken when the chat is gone and only its saved files are left.
		age();
		fixture.Scan();
		if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, first, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		app.chats.clear();
		for (const char* id : {"first", "second"}) UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, id).Failed());
		if (!plain) (void)RunGitForTest(source, "branch -D " + ShellQuoteForTest(branch));
		const fs::path third = add_chat("third");
		UAM_ASSERT(uam::WorktreeFolderKey(third) != uam::WorktreeFolderKey(first) && uam::WorktreeFolderKey(third) != uam::WorktreeFolderKey(second));
		UAM_ASSERT(uam::GitWorktreeService().DiscardChatChanges(app, app.chats.front()).ok);
		UAM_ASSERT_EQ(saved_files(), std::size_t{2});
	}
}

UAM_TEST(WorktreeNamesAvoidAPlaceThatAStoredChatStillRecords)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-worktree-recorded-place");
	ChatSession first, second;
	first.id = "first";
	second.id = "second";
	first.title = second.title = "Fix login";
	first.workspace_directory = second.workspace_directory = fixture.repo.string();
	UAM_ASSERT(uam::GitWorktreeService().CreateForChat(fixture.app, first).ok);
	// The person removed the folder and the branch by hand; only the stored chat still names them.
	UAM_ASSERT(RunGitForTest(fixture.repo, "worktree remove --force " + ShellQuoteForTest(first.workspace_worktree_directory)));
	UAM_ASSERT(RunGitForTest(fixture.repo, "branch -D " + ShellQuoteForTest(first.workspace_branch_name)));
	UAM_ASSERT(uam::GitWorktreeService().CreateForChat(fixture.app, second).ok);
	UAM_ASSERT(second.workspace_worktree_directory != first.workspace_worktree_directory);
}

UAM_TEST(WorktreeNamesOfABranchedChatComeFromTheChatsInMemory)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-worktree-branched-names");
	uam::AppState& app = fixture.app;
	const auto place = [&](const std::string& id, const std::string& title)
	{
		ChatSession chat;
		chat.id = id;
		chat.title = title;
		chat.workspace_directory = fixture.repo.string();
		UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, chat).ok);
		// The person removed the folder and the branch by hand; only the chat still names them.
		UAM_ASSERT(RunGitForTest(fixture.repo, "worktree remove --force " + ShellQuoteForTest(chat.workspace_worktree_directory)));
		UAM_ASSERT(RunGitForTest(fixture.repo, "branch -D " + ShellQuoteForTest(chat.workspace_branch_name)));
		UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, id).Failed());
		return chat;
	};
	ChatSession source;
	source.id = "source";
	source.title = "Source";
	source.workspace_directory = fixture.repo.string();
	UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, source).ok);
	const ChatSession listed = place("listed", "Listed"), hidden = place("hidden", "Hidden"), excluded = place("excluded", "Excluded"), unknown = place("unknown", "Unknown");
	app.chats.push_back(listed);
	app.hidden_agent_chat_ownership.chats.push_back(hidden);
	app.excluded_provider_chats.push_back(excluded);
	const auto branched_place = [&](const std::string& title)
	{
		ChatSession branch;
		branch.id = "branch-" + title;
		branch.title = title;
		const uam::GitWorktreeOperationResult result = uam::GitWorktreeService().CreateBranchForChat(app, source, branch, source.workspace_base_ref);
		if (!result.ok) uam_test::Fail(result.message.c_str(), __FILE__, __LINE__);
		return branch.workspace_worktree_directory;
	};
	UAM_ASSERT(branched_place("Listed") != listed.workspace_worktree_directory);
	UAM_ASSERT(branched_place("Hidden") != hidden.workspace_worktree_directory);
	UAM_ASSERT(branched_place("Excluded") != excluded.workspace_worktree_directory);
	// Branching runs on the app's own thread, which knows every chat and must not read them all from disk again.
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, unknown));
	UAM_ASSERT_EQ(branched_place("Unknown"), unknown.workspace_worktree_directory);
}

UAM_TEST(WorktreeCleanupNeverReplacesACopySavedFromAnotherWorktree)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-foreign-copy");
	uam::AppState& app = fixture.app;
	const fs::path worktree = fixture.AddWorktree("owner", true);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "only in the copy\n"));
	UseOrdinaryPermissions(worktree);
	fixture.Age();
	fixture.Scan();
	std::string error;
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);

	// Another worktree with the same branch name stands in the same folder, as an earlier version could make.
	const std::string branch = ShellQuoteForTest(fixture.branches["owner"]);
	const auto stand_in = [&]
	{
		UAM_ASSERT(RunGitForTest(fixture.repo, "branch -D " + branch));
		UAM_ASSERT(RunGitForTest(fixture.repo, "worktree add -b " + branch + " " + ShellQuoteForTest(worktree.string())));
		UAM_ASSERT(uam::io::WriteTextFile(worktree / "other.txt", "of another chat\n"));
		UseOrdinaryPermissions(worktree);
		fixture.Age();
		fixture.Scan();
	};
	const auto copy_is_whole = [&]
	{
		const std::vector<uam::SavedWorktreeChanges> copies = uam::ListSavedWorktreeChanges(app.data_root);
		return copies.size() == 1 && copies.front().files == std::vector<std::string>{"notes.txt"};
	};
	stand_in();
	UAM_ASSERT(!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error));
	UAM_ASSERT(error.find("The whole worktree was kept.") != std::string::npos);
	UAM_ASSERT(copy_is_whole() && fs::exists(worktree / "other.txt"));
	UAM_ASSERT(uam::GitWorktreeService().DiscardChatChanges(app, app.chats.front(), fixture.QuestionFor(worktree)->state).ok);
	UAM_ASSERT(!fs::exists(worktree) && copy_is_whole());

	// Likewise without a chat.
	app.chats.clear();
	UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, "owner").Failed());
	stand_in();
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::Remove, worktree, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(!fs::exists(worktree) && copy_is_whole());

	// Nor by a chat that only records this folder and worked on another branch.
	ChatSession other;
	other.id = "other";
	other.workspace_source_directory = fixture.repo.string();
	other.workspace_directory = other.workspace_worktree_directory = worktree.string();
	other.workspace_isolation_kind = "gitWorktree";
	other.workspace_branch_name = "another-branch";
	app.chats.push_back(other);
	const uam::GitWorktreeOperationResult discarded = uam::GitWorktreeService().DiscardChatChanges(app, app.chats.front());
	if (!discarded.ok) uam_test::Fail(discarded.message.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(copy_is_whole());
}

UAM_TEST(WorktreeCleanupRestoreThatStoppedBeforeRemovingItsCopyCanSaveAgain)
{
	if (!GitAvailableForTests()) return;
	CleanupFixture fixture("uam-cleanup-restore-crash");
	const fs::path worktree = fixture.AddWorktree("owner", true);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "notes.txt", "unsaved\n"));
	UseOrdinaryPermissions(worktree);
	fixture.Age();
	fixture.Scan();
	std::string error;
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	const uam::SavedWorktreeChanges copy = uam::ListSavedWorktreeChanges(fixture.app.data_root).front();
	const fs::path aside = fixture.temp.root / "copy";
	fs::copy(copy.folder, aside, fs::copy_options::recursive);
	if (!fixture.Restore(error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	fs::copy(aside, copy.folder, fs::copy_options::recursive);
	fixture.Age();
	fixture.Scan();
	if (!fixture.Answer(uam::WorktreeCleanupAnswer::SaveChanges, worktree, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(uam::ListSavedWorktreeChanges(fixture.app.data_root).size(), std::size_t{1});
	if (!fixture.Restore(error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(worktree / "notes.txt"), std::string("unsaved\n"));
}

namespace
{
	/// Stops a save right before its worktree is removed, as when UAM is killed there.
	void InterruptSave(uam::AppState& app, const fs::path& worktree)
	{
		const auto found = std::ranges::find(app.worktree_cleanup_questions, uam::WorktreeFolderKey(worktree), &uam::WorktreeCleanupQuestion::id);
		UAM_ASSERT(found != app.worktree_cleanup_questions.end());
		std::string error;
		const auto task = uam::WorktreeRetentionService::Begin(app, uam::WorktreeCleanupAnswer::SaveChanges, found->id, found->state, error);
		if (!task) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
		const uam::GitWorktreeService stops([](const uam::GitWorktreeCleanupStage stage) { if (stage == uam::GitWorktreeCleanupStage::BeforeWorktreeRemoval) throw std::runtime_error("stopped"); });
		bool stopped = false;
		try { (void)uam::WorktreeRetentionService::Run(*task, error, stops); }
		catch (const std::runtime_error&) { stopped = true; }
		if (!stopped) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	}
}

UAM_TEST(WorktreeCleanupRemovesASnapshotAfterAnInterruptedSave)
{
	if (!GitAvailableForTests()) return;
	enum class Stopped { WithFinishedCopy, BeforeTheDescription, BeforeTheRename, DuringTheCheck };
	for (const Stopped stopped : {Stopped::WithFinishedCopy, Stopped::BeforeTheDescription, Stopped::BeforeTheRename, Stopped::DuringTheCheck})
	{
		TempDir temp("uam-cleanup-interrupted-snapshot");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		const PlainFolderSnapshot snapshot = CreatePlainFolderSnapshot(app, temp.root, "stopped-snapshot");
		app.chats.push_back(snapshot.chat);
		UAM_ASSERT(uam::io::WriteTextFile(snapshot.worktree / "notes.txt", "changed in the snapshot\n"));
		UseOrdinaryPermissions(snapshot.worktree);
		// Quitting and starting again in between: each scan is a new service.
		const auto scan = [&]
		{
			uam::WorktreeRetentionService service;
			std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
			RunRetentionPasses(service, app, now);
			service.Stop();
		};
		AgeTree(app.data_root);
		scan();
		InterruptSave(app, snapshot.worktree);
		const std::string id = uam::WorktreeFolderKey(snapshot.worktree);
		const fs::path saved = app.data_root / "worktrees" / "saved", copy = saved / id, partial = saved / (id + ".partial");
		UAM_ASSERT(RunGitForTest(snapshot.repository, "show-ref --verify refs/uam/saved/" + id));
		if (stopped != Stopped::WithFinishedCopy) UAM_ASSERT(fs::remove(copy / "copy.json"));
		if (stopped == Stopped::BeforeTheRename || stopped == Stopped::DuringTheCheck) fs::rename(copy, partial);
		if (stopped == Stopped::DuringTheCheck)
		{
			UAM_ASSERT(RunGitForTest(snapshot.repository, "update-ref -d refs/uam/saved/" + id));
			UAM_ASSERT(RunGitForTest(snapshot.repository, "worktree add --detach " + ShellQuoteForTest((partial / "checkout").string()) + " HEAD"));
		}

		// Removed soon after the restart, before what the save left behind is old enough to go by itself.
		AgeTree(app.data_root);
		for (const fs::directory_entry& entry : fs::directory_iterator(saved)) fs::last_write_time(entry.path(), fs::file_time_type::clock::now());
		scan();
		UAM_ASSERT_EQ(std::distance(fs::directory_iterator(saved), fs::directory_iterator()), std::ptrdiff_t{1});
		UAM_ASSERT_EQ(app.worktree_cleanup_questions.size(), std::size_t{1});
		const uam::GitWorktreeOperationResult removed = uam::GitWorktreeService().DiscardChatChanges(app, app.chats.front(), app.worktree_cleanup_questions.front().state);
		if (!removed.ok) uam_test::Fail(removed.message.c_str(), __FILE__, __LINE__);
		app.worktree_cleanup_questions.clear();
		app.chats.clear();
		UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, snapshot.chat.id).Failed());
		for (int pass = 0; pass < 2; ++pass)
		{
			AgeTree(app.data_root);
			scan();
		}
		// Only the empty folder that held the worktree remains.
		for (const fs::directory_entry& entry : fs::directory_iterator(snapshot.repository.parent_path())) if (!fs::is_empty(entry.path())) uam_test::Fail(entry.path().string().c_str(), __FILE__, __LINE__);
		UAM_ASSERT(fs::is_empty(saved) && app.worktree_cleanup_questions.empty());
		UAM_ASSERT(fs::exists(snapshot.folder / "notes.txt"));
	}
}

UAM_TEST(WorktreeRetentionRemovesASnapshotThatOnlyRecordedWhereItsChatStarted)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-retention-baseline");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	std::map<std::string, PlainFolderSnapshot> snapshots;
	for (const char* id : {"started", "committed", "stashed", "saved"})
	{
		const PlainFolderSnapshot& snapshot = snapshots[id] = CreatePlainFolderSnapshot(app, temp.root, id);
		std::string error;
		if (!uam::VcsCommitService().CaptureChatBaseline(app, snapshot.chat, &error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	}
	const std::string author = "-c user.name=UAM -c user.email=uam@example.test ";
	const auto change = [&](const std::string& id, const std::string& command)
	{
		const PlainFolderSnapshot& snapshot = snapshots[id];
		UAM_ASSERT(uam::io::WriteTextFile(snapshot.worktree / "notes.txt", id + "\n"));
		if (command.empty()) return;
		// Only the snapshot itself still holds the work.
		UAM_ASSERT(RunGitForTest(snapshot.worktree, author + command));
		UAM_ASSERT(RunGitForTest(snapshot.repository, "worktree remove " + ShellQuoteForTest(snapshot.worktree.string())));
	};
	change("committed", "commit -am work");
	change("stashed", "stash");
	change("saved", {});
	UseOrdinaryPermissions(snapshots["saved"].worktree);
	app.chats.push_back(snapshots["saved"].chat);
	uam::WorktreeRetentionService service;
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
	AgeTree(app.data_root);
	for (const char* id : {"started", "committed", "stashed"}) UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, id).Failed());
	RunRetentionPasses(service, app, now);
	UAM_ASSERT_EQ(app.worktree_cleanup_questions.size(), std::size_t{1});
	const uam::WorktreeCleanupQuestion question = app.worktree_cleanup_questions.front();
	std::string error;
	const auto task = uam::WorktreeRetentionService::Begin(app, uam::WorktreeCleanupAnswer::SaveChanges, question.id, question.state, error);
	if (!task || !uam::WorktreeRetentionService::Run(*task, error)) uam_test::Fail(error.c_str(), __FILE__, __LINE__);
	UAM_ASSERT(uam::FinishWorktreeTombstone(task->tombstone));
	uam::WorktreeRetentionService::Finish(app, *task, true);

	app.chats.clear();
	UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, "saved").Failed());
	for (int round = 0; round < 2; ++round)
	{
		// Removing a worktree touches its repository, which then ages again before it can go.
		AgeTree(app.data_root);
		RunRetentionPasses(service, app, now);
	}
	service.Stop();
	for (const auto& [id, snapshot] : snapshots)
	{
		UAM_ASSERT(!fs::exists(snapshot.worktree));
		if (fs::exists(snapshot.repository / ".git") != (id != "started")) uam_test::Fail(id.c_str(), __FILE__, __LINE__);
	}
	UAM_ASSERT(RunGitForTest(snapshots["committed"].repository, "rev-parse --verify " + ShellQuoteForTest(snapshots["committed"].chat.workspace_branch_name + "~1")));
	UAM_ASSERT(RunGitForTest(snapshots["stashed"].repository, "rev-parse --verify refs/stash"));
	UAM_ASSERT_EQ(uam::ListSavedWorktreeChanges(app.data_root).size(), std::size_t{1});
}
