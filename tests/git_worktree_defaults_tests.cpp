#include "test_harness.h"
#include "app/svn_git_mirror_service.h"
#include "common/config/settings_frontend_json.h"

using namespace uam_test;

UAM_TEST(GitWorktreeDefaultsRoundTripAndLegacyDefaults)
{
	TempDir temp("uam-worktree-default-settings");
	AppSettings settings;
	UAM_ASSERT(settings.git_auto_worktree);
	UAM_ASSERT(settings.git_default_base_branch.empty());
	settings.git_auto_worktree = false;
	settings.git_default_base_branch = " feature/base ";
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
	AppSettings loaded;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", loaded).loaded);
	UAM_ASSERT(!loaded.git_auto_worktree);
	UAM_ASSERT_EQ(loaded.git_default_base_branch, "feature/base");
	const nlohmann::json frontend = uam::settings_frontend_json::SerializeCommonSettingsFields(loaded);
	UAM_ASSERT_EQ(frontend.at("gitAutoWorktree").get<bool>(), false);
	UAM_ASSERT_EQ(frontend.at("gitDefaultBaseBranch").get<std::string>(), "feature/base");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "legacy.txt", "git_enabled=true\nsvn_enabled=true\n"));
	AppSettings legacy;
	UAM_ASSERT(SettingsStore::Load(temp.root / "legacy.txt", legacy).loaded);
	UAM_ASSERT(legacy.git_auto_worktree);
	UAM_ASSERT(legacy.git_default_base_branch.empty());
}

UAM_TEST(GitWorktreeAutomaticOptOutPreservesCreationAndOwnedIsolation)
{
	TempDir temp("uam-worktree-auto-optout");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.git_auto_worktree = false;
	ChatSession chat = ChatDomainService().CreateNewChat("folder", "codex-cli", app.settings.git_enabled && app.settings.git_auto_worktree);
	UAM_ASSERT(chat.workspace_isolation_kind.empty());
	UAM_ASSERT_EQ(chat.folder_id, "folder");
	UAM_ASSERT_EQ(chat.provider_id, "codex-cli");
	UAM_ASSERT(!chat.id.empty());
	UAM_ASSERT_EQ(chat.branch_root_chat_id, chat.id);
	ChatSession pending = ChatDomainService().CreateNewChat("folder", "codex-cli");
	UAM_ASSERT_EQ(pending.workspace_isolation_kind, uam::paths::kPendingGitWorktreeIsolationKind);
	pending.workspace_directory = (temp.root / "absent-source").string();
	UAM_ASSERT(uam::GitWorktreeService().PrepareForFirstLaunch(app, pending));
	UAM_ASSERT(pending.workspace_isolation_kind.empty());
	UAM_ASSERT_EQ(pending.workspace_directory, (temp.root / "absent-source").string());
	ChatSession isolated = pending;
	isolated.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
	isolated.workspace_worktree_directory = (temp.root / "owned-worktree").string();
	isolated.workspace_source_directory = pending.workspace_directory;
	isolated.workspace_branch_name = "owned-branch";
	UAM_ASSERT(uam::GitWorktreeService().PrepareForFirstLaunch(app, isolated));
	UAM_ASSERT_EQ(isolated.workspace_isolation_kind, uam::paths::kGitWorktreeIsolationKind);
	UAM_ASSERT_EQ(isolated.workspace_worktree_directory, (temp.root / "owned-worktree").string());
	UAM_ASSERT_EQ(isolated.workspace_branch_name, "owned-branch");
	UAM_ASSERT(!fs::exists(app.data_root / "worktrees"));
}

UAM_TEST(GitWorktreeDefaultBaseUsesLocalCommitAndPreservesExplicitBranches)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-worktree-default-base");
	const fs::path repo = temp.root / "repo";
	fs::create_directories(repo);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repo.string())));
	UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "app.txt", "base\n"));
	UAM_ASSERT(RunGitForTest(repo, "add app.txt"));
	UAM_ASSERT(RunGitForTest(repo, "commit -m base"));
	UAM_ASSERT(RunGitForTest(repo, "branch feature/base"));
	UAM_ASSERT(RunGitForTest(repo, "tag tag-only"));
	const ProcessExecutionResult base = PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(repo.string()) + " rev-parse HEAD", 10000);
	UAM_ASSERT(base.ok && base.exit_code == 0);
	UAM_ASSERT(uam::io::WriteTextFile(repo / "app.txt", "head\n"));
	UAM_ASSERT(RunGitForTest(repo, "add app.txt"));
	UAM_ASSERT(RunGitForTest(repo, "commit -m head"));
	const ProcessExecutionResult head = PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(repo.string()) + " rev-parse HEAD", 10000);
	UAM_ASSERT(head.ok && head.exit_code == 0);
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.git_auto_worktree = false;
	app.settings.git_default_base_branch = "feature/base";
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli", false);
	chat.workspace_directory = repo.string();
	const uam::GitWorktreeService git;
	UAM_ASSERT(git.CreateForChat(app, chat).ok);
	UAM_ASSERT_EQ(chat.workspace_base_ref, uam::strings::Trim(base.output));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::paths::PathFromUtf8(chat.workspace_worktree_directory) / "app.txt"), "base\n");
	for (const std::string& branch : {std::string("absent"), std::string("tag-only"), std::string("--help"), std::string("feature/../escape")})
	{
		uam::AppState invalid;
		invalid.data_root = temp.root / ("invalid-" + uam::hashing::Hex64(uam::hashing::Fnv1a64(branch)));
		invalid.settings.git_default_base_branch = branch;
		ChatSession rejected = ChatDomainService().CreateNewChat("", "codex-cli");
		rejected.workspace_directory = repo.string();
		const uam::GitWorktreeOperationResult result = git.CreateForChat(invalid, rejected);
		UAM_ASSERT(!result.ok);
		UAM_ASSERT(!result.message.empty());
		UAM_ASSERT(rejected.workspace_worktree_directory.empty());
		UAM_ASSERT(!fs::exists(invalid.data_root / "worktrees"));
	}
	app.settings.git_default_base_branch = "absent";
	ChatSession checkpoint = ChatDomainService().CreateNewChat("", "codex-cli", false);
	checkpoint.workspace_directory = repo.string();
	UAM_ASSERT(git.CreateBranchForChat(app, chat, checkpoint, uam::strings::Trim(head.output)).ok);
	UAM_ASSERT_EQ(checkpoint.workspace_base_ref, uam::strings::Trim(head.output));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::paths::PathFromUtf8(checkpoint.workspace_worktree_directory) / "app.txt"), "head\n");
	app.settings.git_default_base_branch.clear();
	ChatSession current = ChatDomainService().CreateNewChat("", "codex-cli", false);
	current.workspace_directory = repo.string();
	UAM_ASSERT(git.CreateForChat(app, current).ok);
	UAM_ASSERT_EQ(current.workspace_base_ref, uam::strings::Trim(head.output));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(repo / "app.txt"), "head\n");
}

UAM_TEST(GitWorktreeDefaultBasePreservesManagedAndSvnSnapshots)
{
	const ScopedCleanSvnStatus clean_svn;
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-worktree-managed-default-base");
	for (const bool svn : {false, true})
	{
		const fs::path source = temp.root / (svn ? "svn-source" : "plain-source");
		fs::create_directories(source);
		if (svn) fs::create_directories(source / ".svn");
		UAM_ASSERT(uam::io::WriteTextFile(source / "content.txt", "preserved baseline\n"));
		uam::AppState app;
		app.data_root = temp.root / (svn ? "svn-data" : "plain-data");
		app.settings.git_default_base_branch = "missing-git-only-branch";
		app.settings.git_auto_worktree = false;
		ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli", false);
		chat.workspace_directory = source.string();
		const uam::GitWorktreeOperationResult result = uam::GitWorktreeService().CreateForChat(app, chat);
		UAM_ASSERT(result.ok);
		UAM_ASSERT(result.status.managed_repository);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::paths::PathFromUtf8(chat.workspace_worktree_directory) / "content.txt"), "preserved baseline\n");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(source / "content.txt"), "preserved baseline\n");
		if (svn) UAM_ASSERT(fs::is_directory(source / ".svn"));
	}
}

UAM_TEST(BranchedSnapshotChatKeepsItsParentsIgnoreRulesAndSettings)
{
	const ScopedCleanSvnStatus clean_svn;
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-worktree-branched-snapshot");
	const fs::path source = temp.root / "source";
	fs::create_directories(source / ".svn");
	UAM_ASSERT(uam::io::WriteTextFile(source / "content.txt", "baseline\n"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession parent = ChatDomainService().CreateNewChat("", "codex-cli", false);
	parent.id = "snapshot-parent";
	parent.workspace_directory = source.string();
	uam::GitWorktreeService service;
	UAM_ASSERT(service.CreateForChat(app, parent).ok);
	const auto output = [](const fs::path& worktree, const std::string& arguments)
	{
		return uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(worktree.string()) + " " + arguments, 10000).output);
	};
	const fs::path parent_worktree = uam::paths::PathFromUtf8(parent.workspace_worktree_directory);
	// What the snapshot of an SVN working copy records for an item SVN ignores.
	UAM_ASSERT(uam::io::WriteTextFile(fs::path(output(parent_worktree, "rev-parse --path-format=absolute --git-common-dir")) / "info" / "exclude", "/build\n"));
	ChatSession branch = ChatDomainService().CreateNewChat("", "codex-cli", false);
	branch.id = "snapshot-branch";
	branch.workspace_directory = source.string();
	const uam::GitWorktreeOperationResult branched = service.CreateBranchForChat(app, parent, branch, parent.workspace_base_ref);
	if (!branched.ok) uam_test::Fail(branched.message.c_str(), __FILE__, __LINE__);
	const fs::path worktree = uam::paths::PathFromUtf8(branch.workspace_worktree_directory);
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "build", "ignored\n"));
	UAM_ASSERT_EQ(output(worktree, "status --porcelain"), std::string());
	UAM_ASSERT_EQ(output(worktree, "config --local --get user.name"), std::string("UAM"));
	UAM_ASSERT_EQ(output(worktree, "config --local --get core.symlinks"), std::string("true"));
	UAM_ASSERT_EQ(output(worktree, "remote"), std::string());
}

UAM_TEST(SvnSnapshotIgnoresWhatSvnWouldIgnoreLater)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	TempDir temp("uam-worktree-svn-ignore-rules");
	const fs::path repository = temp.root / "repository", source = temp.root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const std::string separator = repository.generic_string().starts_with('/') ? "file://" : "file:///";
	UAM_ASSERT(RunTestCommand("svn checkout --non-interactive -q " + ShellQuoteForTest(separator + repository.generic_string()) + " " + ShellQuoteForTest(source.string())));
	const auto svn = [&](const std::string& arguments) { UAM_ASSERT(RunTestCommand("svn " + arguments)); };
	const auto at = [&](const char* path) { return ShellQuoteForTest((source / path).string()); };
	UAM_ASSERT(uam::io::WriteTextFile(source / "code.txt", "code\n"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "folder [1]" / "a.txt", "a\n"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "vendor" / "inner" / "v.txt", "versioned although its name is ignored\n"));
	svn("add --non-interactive -q " + at("code.txt") + " " + at("folder [1]") + " " + at("vendor"));
	svn("propset --non-interactive -q svn:ignore build " + ShellQuoteForTest(source.string()));
	svn("propset --non-interactive -q svn:ignore out " + at("folder [1]"));
	// Quoting for the Windows shell turns a line break into a space, so the list comes from a file.
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ignored-names", "*.gen\nvendor\n"));
	svn("propset --non-interactive -q svn:global-ignores -F " + ShellQuoteForTest((temp.root / "ignored-names").string()) + " " + ShellQuoteForTest(source.string()));
	svn("commit --non-interactive -q -m setup " + ShellQuoteForTest(source.string()));
	UAM_ASSERT(uam::io::WriteTextFile(source / "old.gen", "ignored when the snapshot was made\n"));

	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession parent = ChatDomainService().CreateNewChat("", "codex-cli", false);
	parent.id = "svn-snapshot-parent";
	parent.workspace_directory = source.string();
	parent.messages.push_back(Message{MessageRole::User, "Build"});
	parent.messages.push_back(Message{MessageRole::Assistant, "Done"});
	const uam::GitWorktreeService service;
	const uam::GitWorktreeOperationResult created = service.CreateForChat(app, parent);
	if (!created.ok) throw TestFailure(created.message);
	ChatSession branch = ChatDomainService().CreateNewChat("", "codex-cli", false);
	branch.id = "svn-snapshot-branch";
	branch.workspace_directory = source.string();
	branch.messages = parent.messages;
	const uam::GitWorktreeOperationResult branched = service.CreateBranchForChat(app, parent, branch, parent.workspace_base_ref);
	if (!branched.ok) throw TestFailure(branched.message);
	for (ChatSession* chat : {&parent, &branch})
	{
		const fs::path worktree = uam::paths::PathFromUtf8(chat->workspace_worktree_directory);
		UAM_ASSERT(!fs::exists(worktree / "old.gen"));
		UAM_ASSERT(fs::exists(worktree / "vendor" / "inner" / "v.txt"));
		// Build output an agent makes later, and work SVN would not ignore.
		for (const char* ignored : {"build/output.bin", "folder [1]/out", "folder [1]/deep.gen", "crash.o"}) UAM_ASSERT(uam::io::WriteTextFile(worktree / ignored, "built\n"));
		for (const char* kept : {"folder [1]/build", "out", "vendor/inner/new.txt"}) UAM_ASSERT(uam::io::WriteTextFile(worktree / kept, "work\n"));
		const uam::GitTurnCheckpointResult checkpoint = service.CreateTurnCheckpoint(app, *chat, 1);
		if (!checkpoint.changed) throw TestFailure(checkpoint.message);
		const std::string committed = uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(worktree.string()) + " show --name-only --format= HEAD", 10000).output);
		if (committed != "folder [1]/build\nout\nvendor/inner/new.txt") throw TestFailure(committed);
	}
}

UAM_TEST(SvnSnapshotKeepsNewFilesWhoseNameDiffersFromAnIgnoredOneOnlyInCase)
{
	const ScopedCleanSvnStatus clean_svn;
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-worktree-svn-ignore-case");
	const fs::path source = temp.root / "source";
	fs::create_directories(source / ".svn");
	UAM_ASSERT(uam::io::WriteTextFile(source / "code.txt", "code\n"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "Tools" / "old.txt", "versioned\n"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli", false);
	chat.id = "svn-ignore-case";
	chat.workspace_directory = source.string();
	chat.messages.push_back(Message{MessageRole::User, "Build"});
	chat.messages.push_back(Message{MessageRole::Assistant, "Done"});
	chat.messages.push_back(Message{MessageRole::User, "Again"});
	chat.messages.push_back(Message{MessageRole::Assistant, "Done"});
	const uam::GitWorktreeService service;
	const uam::GitWorktreeOperationResult created = service.CreateForChat(app, chat);
	if (!created.ok) throw TestFailure(created.message);
	const fs::path worktree = uam::paths::PathFromUtf8(chat.workspace_worktree_directory);
	const auto output = [&](const std::string& arguments)
	{
		return uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(worktree.string()) + " " + arguments, 10000).output);
	};
	// Git's own setting on a disk that ignores case, so the test means the same on Linux.
	output("config core.ignorecase true");
	const fs::path exclude = fs::path(output("rev-parse --path-format=absolute --git-common-dir")) / "info" / "exclude";
	const std::string rules = "build\ntools\nout\n*.gen\ntools.db\n";
	// The person's own ignore list, which UAM leaves alone.
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "personal-ignores", ".env\n.idea/\nnode_modules/\nTools.db\n"));
	output("config core.excludesFile " + ShellQuoteForTest((temp.root / "personal-ignores").string()));
	UAM_ASSERT(uam::io::WriteTextFile(exclude, uam::WithSvnExceptionList(rules)));
	const auto write = [&](std::initializer_list<const char*> names) { for (const char* name : names) UAM_ASSERT(uam::io::WriteTextFile(worktree / name, std::string(name) + "\n")); };
	const auto checkpoint = [&](const int message)
	{
		const uam::GitTurnCheckpointResult result = service.CreateTurnCheckpoint(app, chat, message);
		if (!result.changed) throw TestFailure(result.message);
		return output("show --name-only --format= HEAD");
	};

	// Nothing but such files: the turn still changed something.
	write({"Build/a.txt", "Build/OUT/b.txt", "Build/x.gen", "Build/y.GEN", "Tools/new.txt", "docs/out/c.txt", "Build/.env", "Build/.idea/w.xml", "node_modules/a/Build/i.js", "node_modules/a/index.js", "Tools.db"});
	const std::string first = checkpoint(1);
	if (first != "Build/OUT/b.txt\nBuild/a.txt\nBuild/y.GEN\nTools/new.txt") throw TestFailure(first);
	UAM_ASSERT(uam::io::ReadTextFile(exclude).starts_with(rules));

	std::string reason;
	if (!service.CanCheckpointTurn(app, chat, &reason)) throw TestFailure(reason);

	// Rules a person or agent adds to the copy stay and are read as Git reads them, inside UAM's list, below it and without a
	// last line break too.
	write({"Build/OUT/new/OUT/e.txt"});
	UAM_ASSERT(!service.CanCheckpointTurn(app, chat));
	std::string edited = uam::io::ReadTextFile(exclude);
	UAM_ASSERT(edited.find("\n!/Build/OUT") != std::string::npos);
	edited.insert(edited.find(uam::kSvnExceptionsEnd), "inside.txt\n");
	UAM_ASSERT(uam::io::WriteTextFile(exclude, edited + "secrets\n*.key\nnotes.txt"));
	write({"notes.txt", "inside.txt", "Secrets/token", "prod.KEY", "Build/in.KEY"});
	UAM_ASSERT(!service.CanCheckpointTurn(app, chat));
	fs::remove_all(worktree / "Build" / "OUT" / "new");
	if (!service.CanCheckpointTurn(app, chat, &reason)) throw TestFailure(reason);
	const std::string kept_text = "\n" + uam::io::ReadTextFile(exclude);
	for (const std::string rule : {"build", "tools", "out", "*.gen", "tools.db", "inside.txt", "secrets", "*.key"}) if (kept_text.find("\n" + rule + "\n") == std::string::npos) throw TestFailure(kept_text);

	// A new file beside versioned ones of such a folder, and the changes panel before the next checkpoint.
	write({"Build/later.txt"});
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(app, chat);
	UAM_ASSERT_EQ(status.error, std::string());
	UAM_ASSERT(std::ranges::any_of(status.changed_files, [](const uam::VcsChangedFile& file) { return file.path == "Build/later.txt"; }));
	const std::string second = checkpoint(3);
	if (second != "Build/later.txt") throw TestFailure(second);
	UAM_ASSERT(uam::io::ReadTextFile(exclude).ends_with("\nnotes.txt"));

	// What was excepted once is ignored again when it has the ignored name itself.
	fs::remove_all(worktree / "docs");
	write({"docs/Out/d.txt"});
	UAM_ASSERT(!service.CanCheckpointTurn(app, chat));
	fs::remove_all(worktree / "docs");
	write({"docs/out/d.txt"});
	if (!service.CanCheckpointTurn(app, chat, &reason)) throw TestFailure(reason);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(exclude).find("ocs"), std::string::npos);
	for (const fs::directory_entry& entry : fs::directory_iterator(exclude.parent_path())) UAM_ASSERT_EQ(entry.path().filename().string(), std::string("exclude"));

	// More rules than UAM reads, which Git still takes: the changes panel still lists what Git shows, and Port back leaves nothing out silently.
	UAM_ASSERT(uam::io::WriteTextFile(exclude, uam::WithSvnExceptionList(rules) + "#" + std::string(17 * 1024 * 1024, 'x') + "\n"));
	write({"plain.txt"});
	const uam::VcsCommitStatus unchecked = uam::VcsCommitService().Status(app, chat);
	UAM_ASSERT_EQ(unchecked.error, std::string());
	UAM_ASSERT(unchecked.warning.find("SVN's ignore rules") != std::string::npos);
	UAM_ASSERT(std::ranges::any_of(unchecked.changed_files, [](const uam::VcsChangedFile& file) { return file.path == "plain.txt"; }));
	const uam::GitWorktreeOperationResult refused = service.PortChatChanges(app, chat);
	UAM_ASSERT(!refused.ok);
	if (refused.message.find("SVN's ignore rules") == std::string::npos) throw TestFailure(refused.message);
	UAM_ASSERT(!fs::exists(source / "plain.txt"));
}

UAM_TEST(NewFilesOnlyGitIgnoresLeavesThePersonsOwnRepositoryAloneAndFollowsRelativeWorktrees)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-svn-ignore-case-owner");
	// The person's ignore list in Git's usual place, with no setting that names it.
	ScopedEnvVar home("HOME", (temp.root / "home").string()), config_home("XDG_CONFIG_HOME", "");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "home" / ".config" / "git" / "ignore", "node_modules/\n"));
	const std::string rules = "build\n";
	const auto make = [&](const fs::path& repository)
	{
		fs::create_directories(repository);
		const auto git = [&](const std::string& arguments) { UAM_ASSERT(RunTestCommand("git -C " + ShellQuoteForTest(repository.string()) + " " + arguments)); };
		git("init -q");
		git("config user.name Test");
		git("config user.email test@example.invalid");
		git("config core.ignorecase true");
		git("remote add svn https://example.invalid/project");
		git("commit -q --allow-empty -m start");
		UAM_ASSERT(uam::io::WriteTextFile(repository / ".git" / "info" / "exclude", rules));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "Build" / "a.txt", "new\n"));
	};
	std::string error;
	const fs::path own = temp.root / "project";
	make(own);
	UAM_ASSERT(uam::ShowNewFilesOnlyGitIgnores(own, &error));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(own / ".git" / "info" / "exclude"), rules);

	const fs::path copy = temp.root / "worktrees" / "1a" / "managed-repository-2b", worktree = temp.root / "worktrees" / "1a" / "chat";
	make(copy);
	UAM_ASSERT(RunTestCommand("git -C " + ShellQuoteForTest(copy.string()) + " worktree add -q --detach " + ShellQuoteForTest(worktree.string())));
	UAM_ASSERT(uam::io::WriteTextFile(copy / ".git" / "info" / "exclude", uam::WithSvnExceptionList(rules)));
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "Build" / "a.txt", "new\n"));
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "node_modules" / "Build" / "i.js", "installed\n"));
	// As Git writes it with `worktree.useRelativePaths`.
	UAM_ASSERT(uam::io::WriteTextFile(worktree / ".git", "gitdir: ../managed-repository-2b/.git/worktrees/chat\n"));
	UAM_ASSERT(uam::ShowNewFilesOnlyGitIgnores(worktree, &error));
	const std::string shown = uam::io::ReadTextFile(copy / ".git" / "info" / "exclude");
	if (shown.find("\n!/Build\n") == std::string::npos || shown.find("node_modules") != std::string::npos) throw TestFailure(shown);
}

#if defined(__linux__)
UAM_TEST(NewFilesOnlyGitIgnoresKeepsARuleAddedDuringTheCheck)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-svn-ignore-case-race");
	const fs::path copy = temp.root / "worktrees" / "1a" / "managed-repository-2b", exclude = copy / ".git" / "info" / "exclude", bin = temp.root / "bin";
	fs::create_directories(copy);
	UAM_ASSERT(RunTestCommand("git -C " + ShellQuoteForTest(copy.string()) + " init -q"));
	UAM_ASSERT(RunTestCommand("git -C " + ShellQuoteForTest(copy.string()) + " config core.ignorecase true"));
	UAM_ASSERT(uam::io::WriteTextFile(exclude, uam::WithSvnExceptionList("build\n")));
	UAM_ASSERT(uam::io::WriteTextFile(copy / "Build" / "a.txt", "new\n"));
	// A stand-in git that adds a rule, as an agent would, while the files are listed.
	const char* path = std::getenv("PATH");
	const std::string old_path = path == nullptr ? "/usr/bin:/bin" : path;
	UAM_ASSERT(uam::io::WriteTextFile(bin / "git", "#!/bin/sh\ncase \"$*\" in *ls-files*) grep -q late.txt " + ShellQuoteForTest(exclude.string()) + " || echo late.txt >> " + ShellQuoteForTest(exclude.string()) +
	    ";; esac\nPATH=" + ShellQuoteForTest(old_path) + "\nexec git \"$@\"\n"));
	fs::permissions(bin / "git", fs::perms::owner_all);
	const ScopedEnvVar changed("PATH", bin.string() + ":" + old_path);
	std::string error;
	UAM_ASSERT(uam::ShowNewFilesOnlyGitIgnores(copy, &error));
	const std::string text = uam::io::ReadTextFile(exclude);
	if (text.find("\n!/Build\n") == std::string::npos || !text.ends_with("\nlate.txt\n")) throw TestFailure(text);
}
#endif

UAM_TEST(ManagedSnapshotPolicySeparatesSvnAndPlainFoldersBeforeOwnedIntent)
{
	UAM_ASSERT(GitAvailableForTests());
	for (const bool svn : {false, true})
	{
		TempDir temp("uam-snapshot-policy-disabled");
		const fs::path source = temp.root / "source";
		fs::create_directories(svn ? source / ".svn" : source);
		UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
		uam::AppState app;
		app.data_root = temp.root / "data";
		const fs::path settings = temp.root / "settings.txt";
		UAM_ASSERT(uam::io::WriteTextFile(settings, std::string("svn_enabled=false\ngit_snapshot_svn=") + (svn ? "false" : "true") + "\ngit_snapshot_plain_folders=" + (svn ? "true" : "false") + "\n"));
		UAM_ASSERT(SettingsStore::Load(settings, app.settings).loaded);
		ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
		chat.workspace_directory = source.string();
		const ChatSession original = chat;
		int intents = 0;
		const uam::GitWorktreeIntentRecorder record = [&intents](const uam::GitWorktreeCreationIntent&, std::string&) { ++intents; return true; };
		const uam::GitWorktreeOperationResult refused = uam::GitWorktreeService().PrepareForChat(app, chat, record, {}, true);
		UAM_ASSERT(!refused.ok);
		UAM_ASSERT(refused.message.find("snapshot") != std::string::npos);
		UAM_ASSERT_EQ(intents, 0);
		UAM_ASSERT(!fs::exists(app.data_root / "worktrees"));
		UAM_ASSERT(uam::GitWorktreeService().PrepareForFirstLaunch(app, chat));
		UAM_ASSERT(chat.workspace_isolation_kind.empty());
		UAM_ASSERT(chat.workspace_worktree_directory.empty());
		UAM_ASSERT_EQ(chat.workspace_directory, original.workspace_directory);
		UAM_ASSERT_EQ(ReadFile(source / "keep.txt"), std::string("original"));
		UAM_ASSERT(!fs::exists(source / ".git"));
	}
}

UAM_TEST(ManagedSnapshotOptOutKeepsExistingOwnedWorktree)
{
	UAM_ASSERT(GitAvailableForTests());
	TempDir temp("uam-snapshot-policy-existing");
	uam::AppState app;
	app.data_root = temp.root / "data";
	const fs::path source = temp.root / "source";
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = source.string();
	UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, chat).ok);
	const ChatSession owned = chat;
	const fs::path settings = temp.root / "settings.txt";
	UAM_ASSERT(uam::io::WriteTextFile(settings, "git_snapshot_svn=false\ngit_snapshot_plain_folders=false\n"));
	UAM_ASSERT(SettingsStore::Load(settings, app.settings).loaded);
	UAM_ASSERT(uam::GitWorktreeService().PrepareForFirstLaunch(app, chat));
	UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, chat).ok);
	UAM_ASSERT_EQ(chat.workspace_worktree_directory, owned.workspace_worktree_directory);
	UAM_ASSERT_EQ(chat.workspace_branch_name, owned.workspace_branch_name);
	UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "keep.txt"), std::string("original"));
}

UAM_TEST(ManagedSnapshotIgnoresEmptyAncestorGitDirectory)
{
	UAM_ASSERT(GitAvailableForTests());
	TempDir temp("uam-snapshot-empty-ancestor-git");
	uam::AppState app;
	app.data_root = temp.root / "data";
	// Git itself ignores an empty .git directory, such as one left in a home folder.
	fs::create_directories(temp.root / "home" / ".git");
	const fs::path source = temp.root / "home" / "source";
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = source.string();
	const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, chat);
	UAM_ASSERT(created.ok);
	UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "keep.txt"), std::string("original"));
	// A non-empty but broken .git is still a Git marker and keeps strict validation.
	fs::create_directories(temp.root / "broken" / ".git");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "broken" / ".git" / "stray", "not a repository"));
	const fs::path guarded = temp.root / "broken" / "source";
	fs::create_directories(guarded);
	UAM_ASSERT(uam::io::WriteTextFile(guarded / "keep.txt", "original"));
	ChatSession refused = ChatDomainService().CreateNewChat("", "codex-cli");
	refused.workspace_directory = guarded.string();
	const uam::GitWorktreeOperationResult blocked = uam::GitWorktreeService().CreateForChat(app, refused);
	UAM_ASSERT(!blocked.ok);
	UAM_ASSERT(blocked.message.find("Source Git metadata could not be verified") != std::string::npos);
}

UAM_TEST(ManagedSnapshotClassificationKeepsGitPrecedenceAndStrictMarkers)
{
	TempDir temp("uam-snapshot-classification");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.git_snapshot_svn = false;
	app.settings.git_snapshot_plain_folders = false;
	const auto reason = [&](const fs::path& source)
	{
		fs::create_directories(source);
		ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
		chat.workspace_directory = source.string();
		return uam::ManagedSnapshotDisabledReason(app, chat);
	};
	const std::string svn = "Managed Git snapshots for SVN workspaces are disabled in VCS settings.";
	const std::string plain = "Managed Git snapshots for plain folders are disabled in VCS settings.";

	// Git classification returns no reason. A nearer .svn must not hide an enclosing Git repository.
	fs::create_directories(temp.root / "git" / ".git");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "git" / ".git" / "HEAD", "ref: refs/heads/main\n"));
	fs::create_directories(temp.root / "git" / "checkout" / ".svn");
	UAM_ASSERT_EQ(reason(temp.root / "git" / "checkout"), std::string{});

	// Bare repositories count as Git through each accepted marker combination.
	fs::create_directories(temp.root / "bare" / "objects");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "bare" / "HEAD", "ref: refs/heads/main\n"));
	UAM_ASSERT_EQ(reason(temp.root / "bare" / "src"), std::string{});
	fs::create_directories(temp.root / "bare-refs" / "refs");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "bare-refs" / "HEAD", "ref: refs/heads/main\n"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "bare-refs" / "config", "[core]\n"));
	UAM_ASSERT_EQ(reason(temp.root / "bare-refs" / "src"), std::string{});
	fs::create_directories(temp.root / "bare-objects" / "objects");
	fs::create_directories(temp.root / "bare-objects" / "refs");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "bare-objects" / "config", "[core]\n"));
	UAM_ASSERT_EQ(reason(temp.root / "bare-objects" / "src"), std::string{});
	fs::create_directories(temp.root / "head-only");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "head-only" / "HEAD", "not a repository\n"));
	UAM_ASSERT_EQ(reason(temp.root / "head-only" / "src"), plain);

	// An empty .git is ignored, so the walk keeps looking and reports what lies above it.
	fs::create_directories(temp.root / "empty-git" / ".git");
	UAM_ASSERT_EQ(reason(temp.root / "empty-git" / "src"), plain);
	fs::create_directories(temp.root / "svn-above-empty" / ".svn");
	fs::create_directories(temp.root / "svn-above-empty" / "checkout" / ".git");
	UAM_ASSERT_EQ(reason(temp.root / "svn-above-empty" / "checkout"), svn);

	fs::create_directories(temp.root / "svn" / ".svn");
	UAM_ASSERT_EQ(reason(temp.root / "svn" / "deep" / "child"), svn);
	UAM_ASSERT_EQ(reason(temp.root / "plain" / "child"), plain);

#if !defined(_WIN32)
	// Markers are not followed, so a dangling link still counts rather than falling through to a plain folder.
	fs::create_directories(temp.root / "dangling-git");
	fs::create_symlink(temp.root / "missing-git-target", temp.root / "dangling-git" / ".git");
	UAM_ASSERT_EQ(reason(temp.root / "dangling-git" / "src"), std::string{});
	fs::create_directories(temp.root / "dangling-svn");
	fs::create_symlink(temp.root / "missing-svn-target", temp.root / "dangling-svn" / ".svn");
	UAM_ASSERT_EQ(reason(temp.root / "dangling-svn" / "src"), svn);
	if (::geteuid() != 0)
	{
		// An unreadable marker stays Unknown, so it is neither a plain folder nor reported as Git metadata.
		const fs::path locked = temp.root / "locked";
		fs::create_directories(locked);
		fs::permissions(locked, fs::perms::none);
		const std::string locked_reason = reason(locked);
		ChatSession locked_chat = ChatDomainService().CreateNewChat("", "codex-cli");
		locked_chat.workspace_directory = locked.string();
		const std::string locked_message = uam::GitWorktreeService().CreateForChat(app, locked_chat).message;
		fs::permissions(locked, fs::perms::owner_all);
		UAM_ASSERT_EQ(locked_reason, std::string{});
		UAM_ASSERT(locked_message.find("The source folder is unavailable") != std::string::npos);

		// An existing .git that cannot be listed still counts as Git and keeps strict validation.
		const fs::path unreadable_git = temp.root / "unreadable-git";
		fs::create_directories(unreadable_git / ".git");
		fs::permissions(unreadable_git / ".git", fs::perms::none);
		const std::string unreadable_reason = reason(unreadable_git);
		ChatSession unreadable_chat = ChatDomainService().CreateNewChat("", "codex-cli");
		unreadable_chat.workspace_directory = unreadable_git.string();
		const std::string unreadable_message = uam::GitWorktreeService().CreateForChat(app, unreadable_chat).message;
		fs::permissions(unreadable_git / ".git", fs::perms::owner_all);
		UAM_ASSERT_EQ(unreadable_reason, std::string{});
		UAM_ASSERT(unreadable_message.find("Source Git metadata could not be verified") != std::string::npos);
	}
#endif
}

UAM_TEST(ManagedSnapshotIndependentOptInAndRealGitRemainAvailable)
{
	const ScopedCleanSvnStatus clean_svn;
	UAM_ASSERT(GitAvailableForTests());
	for (const std::string_view kind : {"svn", "plain", "git"})
	{
		TempDir temp("uam-snapshot-policy-enabled");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.settings.git_snapshot_svn = kind == "svn";
		app.settings.git_snapshot_plain_folders = kind == "plain";
		app.settings.svn_enabled = false;
		const fs::path source = temp.root / "source";
		fs::create_directories(kind == "svn" ? source / ".svn" : source);
		UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
		if (kind == "git")
		{
			UAM_ASSERT(RunGitForTest(source, "init --template="));
			UAM_ASSERT(RunGitForTest(source, "config user.email uam@example.test"));
			UAM_ASSERT(RunGitForTest(source, "config user.name UAM"));
			UAM_ASSERT(RunGitForTest(source, "add keep.txt"));
			UAM_ASSERT(RunGitForTest(source, "commit -m baseline"));
		}
		ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
		chat.workspace_directory = source.string();
		UAM_ASSERT(uam::GitWorktreeService().CreateForChat(app, chat).ok);
		UAM_ASSERT(!chat.workspace_worktree_directory.empty());
		UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "keep.txt"), std::string("original"));
		UAM_ASSERT_EQ(fs::exists(source / ".git"), kind == "git");
	}
}

UAM_TEST(ManagedSnapshotOptOutDoesNotBypassUnknownWorkspaceValidation)
{
	TempDir temp("uam-snapshot-policy-unknown");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.git_snapshot_svn = false;
	app.settings.git_snapshot_plain_folders = false;
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = (temp.root / "missing").string();
	UAM_ASSERT(uam::ManagedSnapshotDisabledReason(app, chat).empty());
	std::string error;
	UAM_ASSERT(!uam::GitWorktreeService().PrepareForFirstLaunch(app, chat, &error));
	UAM_ASSERT(!error.empty());
	const fs::path source = temp.root / "malformed";
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / ".git", "gitdir: missing\n"));
	chat.workspace_directory = source.string();
	UAM_ASSERT(uam::ManagedSnapshotDisabledReason(app, chat).empty());
	int intents = 0;
	const uam::GitWorktreeOperationResult refused = uam::GitWorktreeService().PrepareForChat(app, chat,
	    [&intents](const uam::GitWorktreeCreationIntent&, std::string&) { ++intents; return true; }, {}, true);
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT(!refused.message.empty());
	UAM_ASSERT_EQ(intents, 0);
	UAM_ASSERT(!fs::exists(app.data_root / "worktrees"));
	UAM_ASSERT_EQ(chat.workspace_isolation_kind, uam::paths::kPendingGitWorktreeIsolationKind);
}


UAM_TEST(ManagedSnapshotUnbornSkipsIgnoredDependencyLinks)
{
	UAM_ASSERT(GitAvailableForTests());
	TempDir temp("uam-unborn-ignored-dependencies");
	const fs::path source = temp.root / "source";
	const fs::path dependency = source / ".build/checkouts/swift-argument-parser/Plugins";
	fs::create_directories(dependency);
	fs::create_directories(temp.root / "external");
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(source.string())));
	UAM_ASSERT(uam::io::WriteTextFile(source / ".gitignore", ".build/\n"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "app.txt", "authored source\n"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "external/private.txt", "must not snapshot\n"));
	fs::create_directory_symlink(temp.root / "external", dependency / "GenerateCommon");
	const std::string original_head = ReadFile(source / ".git/HEAD");
	uam::AppState app; app.data_root = temp.root / "data";
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = source.string();
	const auto result = uam::GitWorktreeService().PrepareForChat(app, chat,
	    [](const uam::GitWorktreeCreationIntent&, std::string&) { return true; }, {});
	if (!result.ok) throw std::runtime_error(result.message);
	UAM_ASSERT(result.ok);
	const fs::path isolated = chat.workspace_worktree_directory;
	UAM_ASSERT_EQ(ReadFile(isolated / "app.txt"), std::string("authored source\n"));
	UAM_ASSERT(!fs::exists(isolated / ".build"));
	UAM_ASSERT_EQ(ReadFile(source / ".git/HEAD"), original_head);
	UAM_ASSERT_EQ(ReadFile(temp.root / "external/private.txt"), std::string("must not snapshot\n"));
	UAM_ASSERT(fs::is_symlink(fs::symlink_status(dependency / "GenerateCommon")));
}

UAM_TEST(ManagedSnapshotPreservesRelativeSymlinkNodes)
{
	const ScopedCleanSvnStatus clean_svn;
	UAM_ASSERT(GitAvailableForTests());
	for (const int kind : {0, 1, 2})
	{
		TempDir temp("uam-managed-relative-link");
		const fs::path source = temp.root / "source";
		fs::create_directories(source / "Sources/Common");
		fs::create_directories(source / "Plugins");
		if (kind == 1) fs::create_directories(source / ".svn");
		if (kind == 2) UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(source.string())));
		UAM_ASSERT(uam::io::WriteTextFile(source / "Sources/Common/code.swift", "original source\n"));
		fs::create_directory_symlink("../Sources/Common", source / "Plugins/GenerateCommon");
		fs::create_symlink("Sources/Common/code.swift", source / "entry.swift");
		uam::AppState app; app.data_root = temp.root / "data";
		ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli"); chat.workspace_directory = source.string();
		const auto result = uam::GitWorktreeService().PrepareForChat(app, chat,
		    [](const uam::GitWorktreeCreationIntent&, std::string&) { return true; }, {});
		if (!result.ok) throw std::runtime_error(result.message);
	UAM_ASSERT(result.ok);
		const fs::path isolated = chat.workspace_worktree_directory;
		UAM_ASSERT(fs::is_symlink(fs::symlink_status(isolated / "Plugins/GenerateCommon")));
		UAM_ASSERT_EQ(fs::read_symlink(isolated / "Plugins/GenerateCommon"), fs::path("../Sources/Common"));
		UAM_ASSERT_EQ(fs::read_symlink(isolated / "entry.swift"), fs::path("Sources/Common/code.swift"));
		UAM_ASSERT_EQ(ReadFile(isolated / "Plugins/GenerateCommon/code.swift"), std::string("original source\n"));
		const auto mode = PlatformServicesFactory::Instance().process_service.ExecuteCommand(
		    "git -C " + ShellQuoteForTest(isolated.string()) + " ls-files --stage -- Plugins/GenerateCommon entry.swift", 10000);
		UAM_ASSERT(mode.ok && mode.exit_code == 0 && mode.output.starts_with("120000 "));
		UAM_ASSERT(mode.output.find("\n120000 ") != std::string::npos);
		// The guarded UAM file writer deliberately refuses linked ancestors; a normal
		// filesystem write still must resolve into the isolated target, never the source.
		{ std::ofstream edit(isolated / "Plugins/GenerateCommon/code.swift"); edit << "isolated edit\n"; UAM_ASSERT(edit.good()); }
		UAM_ASSERT_EQ(ReadFile(source / "Sources/Common/code.swift"), std::string("original source\n"));
		UAM_ASSERT_EQ(fs::read_symlink(source / "Plugins/GenerateCommon"), fs::path("../Sources/Common"));
	}
}

UAM_TEST(ManagedSnapshotPreservesBrokenInternalSymlink)
{
	UAM_ASSERT(GitAvailableForTests());
	TempDir temp("uam-managed-broken-link");
	const fs::path source = temp.root / "source"; fs::create_directories(source);
	fs::create_symlink("generated/missing.swift", source / "future.swift");
	uam::AppState app; app.data_root = temp.root / "data";
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli"); chat.workspace_directory = source.string();
	const auto result = uam::GitWorktreeService().CreateForChat(app, chat);
	if (!result.ok) throw std::runtime_error(result.message);
	UAM_ASSERT(result.ok);
	const fs::path isolated = chat.workspace_worktree_directory;
	UAM_ASSERT(fs::is_symlink(fs::symlink_status(isolated / "future.swift")));
	UAM_ASSERT_EQ(fs::read_symlink(isolated / "future.swift"), fs::path("generated/missing.swift"));
	UAM_ASSERT(!fs::exists(isolated / "future.swift"));
	UAM_ASSERT(fs::is_symlink(fs::symlink_status(source / "future.swift")));
}

UAM_TEST(ManagedSnapshotSkipsEscapingSymlinkNodesWithWarning)
{
	UAM_ASSERT(GitAvailableForTests());
	for (const int kind : {0, 1, 2})
	{
		TempDir temp("uam-managed-escaping-link");
		const fs::path source = temp.root / "source"; fs::create_directories(source);
		fs::create_directories(temp.root / "outside");
		UAM_ASSERT(uam::io::WriteTextFile(temp.root / "outside/keep.txt", "external survivor"));
		UAM_ASSERT(uam::io::WriteTextFile(source / "app.txt", "authored source"));
		if (kind == 0) fs::create_directory_symlink("../outside", source / "escape");
		if (kind == 1) fs::create_directory_symlink(temp.root / "outside", source / "escape");
		if (kind == 2) { fs::create_directory_symlink("../outside", source / "indirect"); fs::create_directory_symlink("indirect", source / "escape"); }
		uam::AppState app; app.data_root = temp.root / "data";
		ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli"); chat.workspace_directory = source.string();
		const auto result = uam::GitWorktreeService().CreateForChat(app, chat);
		if (!result.ok) throw std::runtime_error(result.message);
		// The link is left out of the copy, never recreated pointing outside it, and the chat is told.
		const fs::path isolated = chat.workspace_worktree_directory;
		UAM_ASSERT_EQ(ReadFile(isolated / "app.txt"), std::string("authored source"));
		UAM_ASSERT(!fs::exists(fs::symlink_status(isolated / "escape")));
		UAM_ASSERT(!fs::exists(fs::symlink_status(isolated / "indirect")));
		UAM_ASSERT(result.status.warning.find("escape") != std::string::npos);
		UAM_ASSERT_EQ(ReadFile(temp.root / "outside/keep.txt"), std::string("external survivor"));
		UAM_ASSERT(fs::is_symlink(fs::symlink_status(source / "escape")));
	}
}

UAM_TEST(ManagedSnapshotPlainFolderSkipsNestedRepositoryIgnoredContent)
{
	// A plain folder of client sites, one of which is its own repository with an ignored virtualenv whose
	// interpreter links outside the workspace: the ignored environment is left out and the snapshot succeeds.
	UAM_ASSERT(GitAvailableForTests());
	TempDir temp("uam-plain-nested-ignored");
	const fs::path source = temp.root / "source";
	const fs::path site = source / "site";
	const fs::path tool = site / "tools/export";
	fs::create_directories(tool / ".venv/bin");
	fs::create_directories(temp.root / "python");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "python/python3.12", "external interpreter"));
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(site.string())));
	UAM_ASSERT(uam::io::WriteTextFile(tool / ".gitignore", ".venv/\n"));
	UAM_ASSERT(uam::io::WriteTextFile(tool / "export.py", "print('export')\n"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "notes.txt", "plain folder file\n"));
	UAM_ASSERT(uam::io::WriteTextFile(tool / ".venv/pyvenv.cfg", "home = outside\n"));
	fs::create_symlink(temp.root / "python/python3.12", tool / ".venv/bin/python3.12");
	fs::create_symlink("python3.12", tool / ".venv/bin/python3");
	// A nested folder Git cannot read as a repository is still copied whole, with a warning.
	fs::create_directories(source / "broken");
	UAM_ASSERT(uam::io::WriteTextFile(source / "broken/.git", "gitdir: missing-administrative-folder\n"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "broken/kept.txt", "broken nested repository file\n"));
	// Git ignores an empty .git folder, and so does the snapshot.
	fs::create_directories(source / "empty/.git");
	UAM_ASSERT(uam::io::WriteTextFile(source / "empty/kept.txt", "empty marker file\n"));
	uam::AppState app; app.data_root = temp.root / "data";
	ChatSession chat = ChatDomainService().CreateNewChat("", "claude-cli"); chat.workspace_directory = source.string();
	const auto result = uam::GitWorktreeService().CreateForChat(app, chat);
	if (!result.ok) throw std::runtime_error(result.message);
	const fs::path isolated = chat.workspace_worktree_directory;
	UAM_ASSERT_EQ(ReadFile(isolated / "notes.txt"), std::string("plain folder file\n"));
	UAM_ASSERT_EQ(ReadFile(isolated / "site/tools/export/export.py"), std::string("print('export')\n"));
	UAM_ASSERT(fs::exists(isolated / "site/tools/export/.gitignore"));
	UAM_ASSERT(!fs::exists(isolated / "site/tools/export/.venv/pyvenv.cfg"));
	UAM_ASSERT(!fs::exists(fs::symlink_status(isolated / "site/tools/export/.venv")));
	UAM_ASSERT(!fs::exists(isolated / "site/.git"));
	UAM_ASSERT_EQ(ReadFile(isolated / "broken/kept.txt"), std::string("broken nested repository file\n"));
	UAM_ASSERT_EQ(ReadFile(isolated / "empty/kept.txt"), std::string("empty marker file\n"));
	UAM_ASSERT(result.status.warning.find("broken") != std::string::npos);
	UAM_ASSERT(result.status.warning.find("empty") == std::string::npos);
	UAM_ASSERT(result.status.warning.find("symbolic") == std::string::npos);
	UAM_ASSERT(fs::is_symlink(fs::symlink_status(tool / ".venv/bin/python3")));
}


UAM_TEST(ManagedSnapshotUnbornUsesWorkingTreeAfterStagedDeletion)
{
	UAM_ASSERT(GitAvailableForTests()); TempDir temp("uam-snapshot-staged-deletion");
	const fs::path source = temp.root / "source"; fs::create_directories(source);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(source.string())));
	UAM_ASSERT(uam::io::WriteTextFile(source / "deleted.txt", "old staged bytes"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "current source"));
	UAM_ASSERT(RunGitForTest(source, "add deleted.txt")); fs::remove(source / "deleted.txt");
	uam::AppState app; app.data_root = temp.root / "data";
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli"); chat.workspace_directory = source.string();
	const auto result = uam::GitWorktreeService().PrepareForChat(app, chat,
	    [](const uam::GitWorktreeCreationIntent&, std::string&) { return true; }, {});
	UAM_ASSERT(result.ok);
	const fs::path isolated = chat.workspace_worktree_directory;
	UAM_ASSERT(!fs::exists(isolated / "deleted.txt"));
	UAM_ASSERT_EQ(ReadFile(isolated / "keep.txt"), std::string("current source"));
	UAM_ASSERT(!fs::exists(source / "deleted.txt"));
}

UAM_TEST(ManagedSnapshotUnbornRetainsNestedRepositoryFiles)
{
	UAM_ASSERT(GitAvailableForTests()); TempDir temp("uam-snapshot-nested-source");
	const fs::path source = temp.root / "source"; fs::create_directories(source / "nested");
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(source.string())));
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest((source / "nested").string())));
	UAM_ASSERT(uam::io::WriteTextFile(source / "nested/keep.txt", "nested current source"));
	uam::AppState app; app.data_root = temp.root / "data";
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli"); chat.workspace_directory = source.string();
	const auto result = uam::GitWorktreeService().PrepareForChat(app, chat,
	    [](const uam::GitWorktreeCreationIntent&, std::string&) { return true; }, {});
	UAM_ASSERT(result.ok);
	const fs::path isolated = chat.workspace_worktree_directory;
	UAM_ASSERT_EQ(ReadFile(isolated / "nested/keep.txt"), std::string("nested current source"));
	UAM_ASSERT(!fs::exists(isolated / "nested/.git"));
	UAM_ASSERT(fs::is_directory(source / "nested/.git"));
}

UAM_TEST(ManagedSnapshotUnbornRefusesStagedPathBehindReplacedLink)
{
	UAM_ASSERT(GitAvailableForTests()); TempDir temp("uam-snapshot-staged-parent-link");
	const fs::path source = temp.root / "source"; fs::create_directories(source / "vendor");
	fs::create_directories(temp.root / "outside");
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(source.string())));
	UAM_ASSERT(uam::io::WriteTextFile(source / ".gitignore", "vendor\n"));
	UAM_ASSERT(uam::io::WriteTextFile(source / "vendor/a.txt", "old staged bytes"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "outside/a.txt", "outside canary must not be imported"));
	UAM_ASSERT(RunGitForTest(source, "add -f vendor/a.txt"));
	fs::remove_all(source / "vendor"); fs::create_directory_symlink(temp.root / "outside", source / "vendor");
	uam::AppState app; app.data_root = temp.root / "data";
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli"); chat.workspace_directory = source.string();
	const auto result = uam::GitWorktreeService().PrepareForChat(app, chat,
	    [](const uam::GitWorktreeCreationIntent&, std::string&) { return true; }, {});
	UAM_ASSERT(!result.ok);
	UAM_ASSERT(chat.workspace_worktree_directory.empty());
	UAM_ASSERT_EQ(ReadFile(temp.root / "outside/a.txt"), std::string("outside canary must not be imported"));
	UAM_ASSERT(fs::is_symlink(fs::symlink_status(source / "vendor")));
}


UAM_TEST(ManagedSnapshotAcceptsEquivalentSourceRootSpellings)
{
	const ScopedCleanSvnStatus clean_svn;
	UAM_ASSERT(GitAvailableForTests());
	for (const int kind : {0, 1, 2})
	{
		for (const int spelling : {0, 1, 2})
		{
			TempDir temp("uam-snapshot-root-spelling");
			const fs::path source = temp.root / "source";
			fs::create_directories(source / "Sources/Common");
			fs::create_directories(source / "Plugins");
			if (kind == 1) fs::create_directories(source / ".svn");
			if (kind == 2) UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(source.string())));
			UAM_ASSERT(uam::io::WriteTextFile(source / "Sources/Common/code.swift", "authored bytes\n"));
			fs::create_directory_symlink("../Sources/Common", source / "Plugins/GenerateCommon");
			fs::path stored = source / "";
			if (spelling == 1) stored = source / ".";
			if (spelling == 2) stored = source / "Sources/..";
			uam::AppState app; app.data_root = temp.root / "data";
			ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
			chat.workspace_directory = stored.string();
			const auto result = uam::GitWorktreeService().PrepareForChat(app, chat,
			    [](const uam::GitWorktreeCreationIntent&, std::string&) { return true; }, {});
			if (!result.ok) throw std::runtime_error(result.message);
			UAM_ASSERT(result.ok);
			const fs::path isolated = chat.workspace_worktree_directory;
			UAM_ASSERT_EQ(ReadFile(isolated / "Sources/Common/code.swift"), std::string("authored bytes\n"));
			UAM_ASSERT(fs::is_symlink(fs::symlink_status(isolated / "Plugins/GenerateCommon")));
			UAM_ASSERT_EQ(fs::read_symlink(isolated / "Plugins/GenerateCommon"), fs::path("../Sources/Common"));
			UAM_ASSERT_EQ(ReadFile(isolated / "Plugins/GenerateCommon/code.swift"), std::string("authored bytes\n"));
			UAM_ASSERT_EQ(ReadFile(source / "Sources/Common/code.swift"), std::string("authored bytes\n"));
			UAM_ASSERT_EQ(fs::read_symlink(source / "Plugins/GenerateCommon"), fs::path("../Sources/Common"));
		}
	}
}
