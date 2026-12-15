#include "test_harness.h"
#include "app/worktree_retention_service.h"
#include "common/config/settings_frontend_json.h"
#include "common/utils/hash_utils.h"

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

	void WaitForRetention(uam::WorktreeRetentionService& service, const uam::AppState& app, std::chrono::steady_clock::time_point now)
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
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
	UAM_ASSERT_EQ(loaded.worktree_retention_days, 30);
	const nlohmann::json frontend = uam::settings_frontend_json::SerializeCommonSettingsFields(loaded);
	UAM_ASSERT_EQ(frontend.at("worktreeCleanupEnabled"), nlohmann::json(false));
	UAM_ASSERT_EQ(frontend.at("worktreeRetentionDays"), nlohmann::json(30));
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
	void RunRetentionPasses(uam::WorktreeRetentionService& service, const uam::AppState& app, std::chrono::steady_clock::time_point& now)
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
		    uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(uam::paths::NormalizedPortablePathString(snapshot.folder))) /
		    ("managed-repository-" + uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(id)));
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
	PlainFolderSnapshot live = CreatePlainFolderSnapshot(app, temp.root, "snapshot-live");
	PlainFolderSnapshot orphan = CreatePlainFolderSnapshot(app, temp.root, "snapshot-orphan");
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
	// Committed agent work keeps the repository and its branch once the clean worktree is gone.
	UAM_ASSERT(!fs::exists(committed.worktree));
	UAM_ASSERT(fs::exists(committed.repository / ".git"));
	UAM_ASSERT(RunGitForTest(committed.repository, "show-ref --verify " + ShellQuoteForTest("refs/heads/" + committed.chat.workspace_branch_name)));
	// Unsaved files keep the repository.
	UAM_ASSERT(fs::exists(dirty.repository / "unsaved.txt"));
	UAM_ASSERT(fs::exists(orphan.folder / "notes.txt") && fs::exists(dirty.folder / "notes.txt"));

	UAM_ASSERT(!fs::exists(patches / "old-chat-1.patch"));
	UAM_ASSERT(fs::exists(patches / "new-chat-2.patch"));
	UAM_ASSERT(fs::exists(patches / "notes.txt"));
}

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

namespace
{
	/// An id whose snapshot folder and chat both hash to a key with a leading zero, so the unpadded form is shorter than 16.
	std::string LeadingZeroSnapshotId(const fs::path& base, const std::string& prefix)
	{
		for (int index = 0; index < (1 << 20); ++index)
		{
			const std::string id = prefix + std::to_string(index);
			const std::uint64_t folder = uam::hashing::Fnv1a64(uam::paths::NormalizedPortablePathString(base / (id + "-folder")));
			if (uam::hashing::Hex64(folder).size() < 16 && uam::hashing::Hex64(uam::hashing::Fnv1a64(id)).size() < 16) return id;
		}
		throw TestFailure("No id with leading-zero keys was found.");
	}

	std::string Unpadded(const std::string& key) { return key.substr(key.find_first_not_of('0')); }

	/// Renames a snapshot made with padded keys to the unpadded names written before keys were padded, lets Git repair the
	/// links between the repository and its worktree (they record absolute paths) and points the chat at the moved worktree.
	void MoveToUnpaddedKeys(const uam::AppState& app, PlainFolderSnapshot& snapshot)
	{
		const fs::path bucket = snapshot.repository.parent_path();
		const std::string repository_key = uam::paths::Utf8PathString(snapshot.repository.filename()).substr(std::string_view("managed-repository-").size());
		const fs::path legacy_bucket = bucket.parent_path() / Unpadded(uam::paths::Utf8PathString(bucket.filename()));
		const fs::path relative_worktree = snapshot.worktree.lexically_relative(bucket);
		fs::rename(bucket, legacy_bucket);
		const fs::path legacy_repository = legacy_bucket / ("managed-repository-" + Unpadded(repository_key));
		fs::rename(legacy_bucket / snapshot.repository.filename(), legacy_repository);
		const std::string old_worktree = snapshot.chat.workspace_worktree_directory;
		snapshot.repository = legacy_repository;
		snapshot.worktree = legacy_bucket / relative_worktree;
		UAM_ASSERT(RunGitForTest(snapshot.repository, "worktree repair " + ShellQuoteForTest(uam::paths::Utf8PathString(snapshot.worktree))));
		UAM_ASSERT(RunGitForTest(snapshot.worktree, "status --short"));
		snapshot.chat.workspace_worktree_directory = uam::paths::Utf8PathString(snapshot.worktree);
		if (snapshot.chat.workspace_directory == old_worktree) snapshot.chat.workspace_directory = snapshot.chat.workspace_worktree_directory;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, snapshot.chat));
	}

	/// A committed Git repository under `base` whose source key has a leading zero. Worktrees are keyed by the top level
	/// Git reports (a resolved path), so the key is read back from Git rather than from `base`.
	std::pair<fs::path, std::uint64_t> LeadingZeroGitSource(const fs::path& base)
	{
		for (int index = 0; index < 1024; ++index)
		{
			const fs::path folder = base / ("git-source-" + std::to_string(index));
			fs::create_directories(folder);
			UAM_ASSERT(RunGitForTest(folder, "init --template="));
			const std::string top = uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand(
			    "git -C " + ShellQuoteForTest(uam::paths::Utf8PathString(folder)) + " rev-parse --show-toplevel").output);
			const std::uint64_t key = uam::hashing::Fnv1a64(uam::paths::NormalizedPortablePathString(uam::paths::PathFromUtf8(top)));
			if (!top.empty() && uam::hashing::Hex64(key).size() < 16)
			{
				UAM_ASSERT(uam::io::WriteTextFile(folder / "keep.txt", "original\n"));
				UAM_ASSERT(RunGitForTest(folder, "add keep.txt"));
				UAM_ASSERT(RunGitForTest(folder, "-c user.name=UAM -c user.email=uam@example.test commit -m baseline"));
				return {folder, key};
			}
			fs::remove_all(folder);
		}
		throw TestFailure("No source with a leading-zero key was found.");
	}
}

UAM_TEST(WorktreeRetentionPadsLeadingZeroKeysAndStillCleansUnpaddedOnes)
{
	// Keys are written as 16 hex digits; the unpadded form older versions wrote is still recognised.
	UAM_ASSERT_EQ(uam::hashing::WorktreeStorageKey(0x0123456789abcdefULL), std::string("0123456789abcdef"));
	for (const std::string_view key : {"0", "123456789abcdef", "0123456789abcdef", "0000000000000000"}) UAM_ASSERT(uam::hashing::IsWorktreeStorageKey(key));
	for (const std::string_view key : {"", "00", "0123456789abcde", "00123456789abcdef", "0123456789ABCDEF", "12345678g"})
		UAM_ASSERT(!uam::hashing::IsWorktreeStorageKey(key));
	UAM_ASSERT(uam::hashing::MatchesWorktreeStorageKey("0123456789abcdef", 0x0123456789abcdefULL));
	UAM_ASSERT(uam::hashing::MatchesWorktreeStorageKey("123456789abcdef", 0x0123456789abcdefULL));
	UAM_ASSERT(!uam::hashing::MatchesWorktreeStorageKey("23456789abcdef", 0x0123456789abcdefULL));
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-retention-leading-zero");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	// A new snapshot whose keys start with zero is stored under padded names.
	PlainFolderSnapshot padded = CreatePlainFolderSnapshot(app, temp.root, LeadingZeroSnapshotId(temp.root, "padded-"));
	const std::string padded_bucket = uam::paths::Utf8PathString(padded.repository.parent_path().filename());
	UAM_ASSERT(padded_bucket.size() == 16 && padded_bucket.front() == '0');
	UAM_ASSERT_EQ(uam::paths::Utf8PathString(padded.repository.filename()).size(), std::string_view("managed-repository-").size() + 16);

	// Snapshots written before keys were padded: one still used by a live chat, one orphaned.
	PlainFolderSnapshot live = CreatePlainFolderSnapshot(app, temp.root, LeadingZeroSnapshotId(temp.root, "live-"));
	PlainFolderSnapshot orphan = CreatePlainFolderSnapshot(app, temp.root, LeadingZeroSnapshotId(temp.root, "orphan-"));
	MoveToUnpaddedKeys(app, live);
	MoveToUnpaddedKeys(app, orphan);
	const fs::path live_bucket = live.repository.parent_path();
	UAM_ASSERT(uam::paths::Utf8PathString(orphan.repository.parent_path().filename()).size() < 16);
	// The live chat still finds its snapshot under the older names.
	UAM_ASSERT(uam::DescribeLocalSnapshotSource(app, live.chat) == uam::LocalSnapshotSourceKind::Folder);
	UAM_ASSERT(uam::GitWorktreeService().Status(app, live.chat).managed_repository);
	// A new chat for a source that already has an unpadded bucket reuses that bucket.
	ChatSession sibling = ChatDomainService().CreateNewChat("", "codex-cli", false);
	sibling.workspace_directory = uam::paths::Utf8PathString(live.folder);
	UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, sibling).ok);
	UAM_ASSERT(uam::paths::IsSameOrInsideRoot(uam::paths::PathFromUtf8(sibling.workspace_worktree_directory), live_bucket));
	UAM_ASSERT(!fs::exists(live_bucket.parent_path() / uam::hashing::WorktreeStorageKey(uam::hashing::Fnv1a64(uam::paths::NormalizedPortablePathString(live.folder)))));
	app.chats.push_back(live.chat);
	app.chats.push_back(sibling);
	for (const PlainFolderSnapshot* snapshot : {&padded, &orphan})
		UAM_ASSERT(!ChatRepository::DeleteChatStorageFiles(app.data_root, snapshot->chat.id).Failed());
	for (const PlainFolderSnapshot* snapshot : {&padded, &live, &orphan})
	{
		AgeTree(snapshot->repository);
		AgeTree(snapshot->worktree);
	}

	uam::WorktreeRetentionService service;
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
	RunRetentionPasses(service, app, now);
	// Removing a worktree touches its repository, which then ages again before it can go.
	for (const PlainFolderSnapshot* snapshot : {&padded, &live, &orphan}) AgeTree(snapshot->repository);
	RunRetentionPasses(service, app, now);
	service.Stop();

	// Orphans go under either key form; the live chat keeps its older-named snapshot and worktree.
	UAM_ASSERT(!fs::exists(padded.worktree) && !fs::exists(padded.repository));
	UAM_ASSERT(!fs::exists(orphan.worktree) && !fs::exists(orphan.repository));
	UAM_ASSERT(fs::exists(live.worktree / ".git") && fs::exists(live.repository / ".git"));
}

UAM_TEST(WorktreeOwnershipAcceptsBothKeySpellingsWhenBothBucketsExist)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-worktree-both-buckets");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.settings.git_auto_worktree = false;
	const auto [source, source_key] = LeadingZeroGitSource(temp.root);
	const std::string key = uam::hashing::WorktreeStorageKey(source_key);
	const fs::path padded_bucket = app.data_root / "worktrees" / key;
	const fs::path legacy_bucket = app.data_root / "worktrees" / Unpadded(key);

	// Two Git worktrees made while buckets were unpadded, then a padded bucket for the same source (upgrade, downgrade, upgrade).
	std::vector<ChatSession> chats{ChatDomainService().CreateNewChat("", "codex-cli", false), ChatDomainService().CreateNewChat("", "codex-cli", false)};
	for (std::size_t index = 0; index < chats.size(); ++index)
	{
		chats[index].workspace_directory = uam::paths::Utf8PathString(source);
		const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chats[index]);
		if (!created.ok) throw TestFailure(created.message);
		UAM_ASSERT(!created.status.managed_repository);
	}
	UAM_ASSERT(fs::is_directory(padded_bucket));
	fs::rename(padded_bucket, legacy_bucket);
	for (ChatSession& chat : chats)
	{
		const fs::path moved = legacy_bucket / uam::paths::PathFromUtf8(chat.workspace_worktree_directory).lexically_relative(padded_bucket);
		chat.workspace_worktree_directory = uam::paths::Utf8PathString(moved);
		chat.workspace_directory = chat.workspace_worktree_directory;
	}
	UAM_ASSERT(RunGitForTest(source, "worktree repair " + ShellQuoteForTest(chats[0].workspace_worktree_directory) + " " + ShellQuoteForTest(chats[1].workspace_worktree_directory)));
	fs::create_directories(padded_bucket);
	UAM_ASSERT(fs::is_directory(padded_bucket) && fs::is_directory(legacy_bucket));

	// Retention still recognises an aged worktree in the unpadded bucket as owned.
	const fs::path aged = uam::paths::PathFromUtf8(chats[1].workspace_worktree_directory);
	AgeWorktree(source, aged);
	uam::GitWorktreeRetentionCandidate candidate;
	UAM_ASSERT(uam::GitWorktreeService().InspectRetentionCandidate(app.data_root, source, aged, {}, candidate, {}, 1));
	// Removing an unused branch's worktree accepts its unpadded bucket.
	std::string error;
	if (!uam::GitWorktreeService().RemoveUnusedBranchWorktree(app, chats[0], &error)) throw TestFailure(error);
	UAM_ASSERT(!fs::exists(uam::paths::PathFromUtf8(chats[0].workspace_worktree_directory)));
}
