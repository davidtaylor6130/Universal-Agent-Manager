#include "test_harness.h"
#include "common/config/svn_repository_layout.h"
#include "common/config/svn_git_mirror_workspaces.h"
#include "common/config/vcs_workspace_choices.h"
#include "app/git_worktree_service.h"
#include "app/vcs_commit_service.h"
#include "common/config/settings_frontend_json.h"
#include "common/paths/workspace_root.h"

using namespace uam_test;

UAM_TEST(TemporarySideChatNeverInheritsAutomaticWorktreeCreation)
{
	TempDir temp("uam-side-chat-workspace");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession parent = ChatDomainService().CreateNewChat("", "codex-cli");
	parent.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
	parent.workspace_directory = (temp.root / "source").string();
	parent.workspace_source_directory = parent.workspace_directory;
	parent.workspace_worktree_directory = (temp.root / "parent-worktree").string();
	parent.workspace_branch_name = "build/parent";
	fs::create_directories(parent.workspace_worktree_directory);
	ChatDomainService().AddMessage(parent, MessageRole::User, "Keep using this workspace");
	app.chats.push_back(parent);
	std::string side_id;
	UAM_ASSERT(uam::CreateTemporarySideChat(app, parent.id, &side_id));
	const ChatSession* side = ChatDomainService().FindChatById(app, side_id);
	UAM_ASSERT(side != nullptr);
	UAM_ASSERT(side->workspace_isolation_kind.empty());
	UAM_ASSERT(side->workspace_worktree_directory.empty());
	UAM_ASSERT(side->workspace_branch_name.empty());
	UAM_ASSERT_EQ(uam::paths::ResolveWorkspaceRootPath(app, *side), fs::path(parent.workspace_worktree_directory));
	UAM_ASSERT_EQ(app.chats.front().workspace_branch_name, parent.workspace_branch_name);
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, side_id);
	UAM_ASSERT(persisted.has_value() && persisted->workspace_isolation_kind.empty());
	UAM_ASSERT(!fs::exists(app.data_root / "worktrees"));
}

UAM_TEST(PersistedTemporarySideChatSkipsFirstLaunchWorktreePreparation)
{
	TempDir temp("uam-side-chat-legacy-workspace");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession side = ChatDomainService().CreateNewChat("", "codex-cli");
	side.temporary_parent_chat_id = "parent";
	side.workspace_directory = (temp.root / "unavailable-parent-workspace").string();
	const ChatSession before = side;
	std::string error;
	UAM_ASSERT(uam::GitWorktreeService().PrepareForFirstLaunch(app, side, &error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT_EQ(side.workspace_directory, before.workspace_directory);
	UAM_ASSERT_EQ(side.workspace_isolation_kind, before.workspace_isolation_kind);
	UAM_ASSERT(side.workspace_worktree_directory.empty());
	UAM_ASSERT(!fs::exists(app.data_root / "worktrees"));
}

UAM_TEST(VcsSettingsPersistAndDefaultExistingInstallationsToEnabled)
{
	TempDir temp("uam-vcs-settings");
	AppSettings settings;
	UAM_ASSERT(settings.git_enabled && settings.svn_enabled);
	settings.git_enabled = false; settings.svn_enabled = true;
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
	AppSettings restored;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", restored).loaded);
	UAM_ASSERT(!restored.git_enabled && restored.svn_enabled);
	const nlohmann::json json = uam::settings_frontend_json::SerializeCommonSettingsFields(restored);
	UAM_ASSERT_EQ(json["gitEnabled"].get<bool>(), false); UAM_ASSERT_EQ(json["svnEnabled"].get<bool>(), true);
	restored.git_enabled = true; restored.svn_enabled = false;
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", restored));
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", settings).loaded);
	UAM_ASSERT(settings.git_enabled && !settings.svn_enabled);
}

UAM_TEST(SvnUpdateBeforeChatSettingsDefaultOffAndPersistThroughJson)
{
	TempDir temp("uam-svn-update-settings");
	AppSettings settings;
	const nlohmann::json defaults = uam::settings_frontend_json::SerializeCommonSettingsFields(settings);
	UAM_ASSERT(defaults.contains("svnUpdateBeforeChat"));
	UAM_ASSERT_EQ(defaults.at("svnUpdateBeforeChat").get<bool>(), false);
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "settings.txt", "svn_enabled=true\nsvn_update_before_chat=true\n"));
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", settings).loaded);
	UAM_ASSERT_EQ(uam::settings_frontend_json::SerializeCommonSettingsFields(settings).at("svnUpdateBeforeChat").get<bool>(), true);
	UAM_ASSERT(SettingsStore::Save(temp.root / "roundtrip.txt", settings));
	AppSettings restored;
	UAM_ASSERT(SettingsStore::Load(temp.root / "roundtrip.txt", restored).loaded);
	UAM_ASSERT_EQ(uam::settings_frontend_json::SerializeCommonSettingsFields(restored).at("svnUpdateBeforeChat").get<bool>(), true);
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "legacy.txt", "svn_enabled=true\n"));
	AppSettings legacy;
	UAM_ASSERT(SettingsStore::Load(temp.root / "legacy.txt", legacy).loaded);
	UAM_ASSERT_EQ(uam::settings_frontend_json::SerializeCommonSettingsFields(legacy).at("svnUpdateBeforeChat").get<bool>(), false);
}

UAM_TEST(SvnRepositoryLayoutsDefaultToStandardAndPersistPerRepository)
{
	TempDir temp("uam-svn-layout-settings");
	AppSettings settings;
	UAM_ASSERT(uam::settings_frontend_json::SerializeCommonSettingsFields(settings).at("svnRepositoryLayouts").empty());
	const SvnRepositoryLayout standard;
	UAM_ASSERT(standard.trunk == "trunk" && standard.branches == "branches" && standard.tags == "tags");

	std::vector<SvnRepositoryLayout> parsed;
	UAM_ASSERT(uam::svn_layout::Parse(nlohmann::json::parse(R"([
	    {"repository":" https://svn.example.test/repo/ ","trunk":"main","branches":"lines/dev","tags":"releases"},
	    {"repository":"d7397596-24e3-4444-990a-c95097028d41","trunk":"trunk","branches":"branches","tags":"tags"}])"), parsed));
	UAM_ASSERT_EQ(parsed.size(), std::size_t{2});
	// The key is trimmed and loses its trailing slash so it matches what svn reports.
	UAM_ASSERT_EQ(parsed[0].repository, std::string("https://svn.example.test/repo"));
	UAM_ASSERT_EQ(parsed[0].branches, std::string("lines/dev"));

	settings.svn_repository_layouts = parsed;
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
	AppSettings restored;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", restored).loaded);
	UAM_ASSERT(restored.svn_repository_layouts == parsed);
	const nlohmann::json json = uam::settings_frontend_json::SerializeCommonSettingsFields(restored).at("svnRepositoryLayouts");
	UAM_ASSERT_EQ(json.at(0).at("trunk").get<std::string>(), std::string("main"));
	UAM_ASSERT_EQ(json.at(1).at("repository").get<std::string>(), std::string("d7397596-24e3-4444-990a-c95097028d41"));

	// One bad entry rejects the whole list and leaves the saved one alone.
	for (const char* bad : {
	         R"([{"repository":"","trunk":"trunk","branches":"branches","tags":"tags"}])",
	         R"([{"repository":"r","trunk":"/trunk","branches":"branches","tags":"tags"}])",
	         R"([{"repository":"r","trunk":"trunk","branches":"a/../b","tags":"tags"}])",
	         R"([{"repository":"r","trunk":"trunk","branches":"branches","tags":""}])",
	         R"([{"repository":"r","trunk":"trunk","branches":"branches"}])",
	         R"([{"repository":"r","trunk":"t","branches":"b","tags":"g"},{"repository":"r/","trunk":"t","branches":"b","tags":"g"}])",
	         R"([{"repository":"ABC","trunk":"t","branches":"b","tags":"g"},{"repository":"abc","trunk":"t","branches":"b","tags":"g"}])",
	         R"({"repository":"r"})"})
	{
		UAM_ASSERT(!uam::svn_layout::Parse(nlohmann::json::parse(bad), parsed));
		UAM_ASSERT_EQ(parsed.size(), std::size_t{2});
	}

	// A damaged saved value falls back to the standard layout instead of failing the load.
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "damaged.txt", "svn_enabled=true\nsvn_repository_layouts=not json\n"));
	AppSettings damaged;
	UAM_ASSERT(SettingsStore::Load(temp.root / "damaged.txt", damaged).loaded);
	UAM_ASSERT(damaged.svn_repository_layouts.empty());
}

UAM_TEST(VcsSettingsSvnGitMirrorWorkspacesRoundTripAndMatchFolders)
{
	TempDir temp("uam-svn-git-mirror-settings");
	AppSettings settings;
	UAM_ASSERT(uam::settings_frontend_json::SerializeCommonSettingsFields(settings).at("svnGitMirrorWorkspaces").empty());
	const std::string checkout = uam::paths::Utf8PathString(temp.root / "checkout");
	std::vector<std::string> parsed;
	UAM_ASSERT(uam::svn_git_mirror::ParseWorkspaces(nlohmann::json::array({checkout, checkout}), parsed));
	UAM_ASSERT(parsed == std::vector<std::string>{checkout});
	settings.svn_git_mirror_workspaces = parsed;
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
	AppSettings restored;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", restored).loaded);
	UAM_ASSERT(restored.svn_git_mirror_workspaces == parsed);
	UAM_ASSERT_EQ(uam::settings_frontend_json::SerializeCommonSettingsFields(restored).at("svnGitMirrorWorkspaces").at(0).get<std::string>(), checkout);
	// The folder itself and folders inside it use the mirror; a neighbour with a shared prefix does not.
	UAM_ASSERT(uam::svn_git_mirror::UsesMirror(parsed, temp.root / "checkout"));
	UAM_ASSERT(uam::svn_git_mirror::UsesMirror(parsed, temp.root / "checkout" / "src"));
	UAM_ASSERT(!uam::svn_git_mirror::UsesMirror(parsed, temp.root / "checkout-other"));
	UAM_ASSERT(!uam::svn_git_mirror::UsesMirror(parsed, temp.root));
	// One bad entry rejects the whole list and leaves the previous one alone.
	for (const nlohmann::json& bad : {nlohmann::json("x"), nlohmann::json::array({"relative/folder"}), nlohmann::json::array({""}), nlohmann::json::array({1})})
	{
		UAM_ASSERT(!uam::svn_git_mirror::ParseWorkspaces(bad, parsed));
		UAM_ASSERT(parsed == std::vector<std::string>{checkout});
	}
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "damaged.txt", "svn_enabled=true\nsvn_git_mirror_workspaces=not json\n"));
	AppSettings damaged;
	UAM_ASSERT(SettingsStore::Load(temp.root / "damaged.txt", damaged).loaded);
	UAM_ASSERT(damaged.svn_git_mirror_workspaces.empty());
}

UAM_TEST(VcsSettingsWorkspaceChoicesRoundTripPerComputerAndRejectDamage)
{
	TempDir temp("uam-vcs-workspace-choices");
	const std::string checkout = uam::paths::Utf8PathString(temp.root / "checkout");
	const auto choice = [](const std::string& host, const std::string& directory, const std::string& type)
	{ return nlohmann::json{{"executionHostId", host}, {"directory", directory}, {"vcsType", type}}; };
	std::vector<VcsWorkspaceChoice> parsed;
	// The last choice for a folder wins, and the same folder on another computer is a different one.
	UAM_ASSERT(uam::vcs_choice::ParseChoices(nlohmann::json::array({choice("", checkout, "git"), choice("local", checkout, "svn"),
	    choice("build-box", "/work/game", "git"), choice("windows-box", "D:\\work\\game", "svn")}), parsed));
	const std::vector<VcsWorkspaceChoice> expected{{"local", checkout, "svn"}, {"build-box", "/work/game", "git"}, {"windows-box", "D:\\work\\game", "svn"}};
	UAM_ASSERT(parsed == expected);
	AppSettings settings;
	UAM_ASSERT(uam::settings_frontend_json::SerializeCommonSettingsFields(settings).at("vcsWorkspaceChoices").empty());
	settings.vcs_workspace_choices = parsed;
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
	AppSettings restored;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", restored).loaded);
	UAM_ASSERT(restored.vcs_workspace_choices == expected);
	UAM_ASSERT_EQ(uam::settings_frontend_json::SerializeCommonSettingsFields(restored).at("vcsWorkspaceChoices").at(1), choice("build-box", "/work/game", "git"));
	for (const nlohmann::json& bad : {nlohmann::json("x"), nlohmann::json::array({"/work"}), nlohmann::json::array({choice("local", "relative", "git")}),
	         nlohmann::json::array({choice("build-box", "relative", "git")}), nlohmann::json::array({choice("local", checkout, "hg")}), nlohmann::json::array({choice("local", checkout, "")})})
	{
		UAM_ASSERT(!uam::vcs_choice::ParseChoices(bad, parsed));
		UAM_ASSERT(parsed == expected);
	}
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "damaged.txt", "svn_enabled=true\nvcs_workspace_choices=not json\n"));
	AppSettings damaged;
	UAM_ASSERT(SettingsStore::Load(temp.root / "damaged.txt", damaged).loaded);
	UAM_ASSERT(damaged.vcs_workspace_choices.empty());
}

UAM_TEST(VcsConflictIsFoundOnlyWhereBothSystemsClaimTheFolder)
{
	TempDir temp("uam-vcs-conflict");
	const fs::path root = fs::canonical(temp.root);
	const auto repository = [](const fs::path& folder)
	{
		fs::create_directories(folder / ".git");
		UAM_ASSERT(uam::io::WriteTextFile(folder / ".git" / "HEAD", "ref: refs/heads/main\n"));
	};
	AppSettings settings;
	const auto follow = [&](const fs::path& folder) { return uam::vcs_choice::Decide(settings, folder).follow; };
	using uam::vcs_choice::Follow;

	// Both in one folder, and a working copy inside a repository's folder, are conflicts for everything below them.
	const fs::path same = root / "same";
	repository(same);
	fs::create_directories(same / ".svn");
	fs::create_directories(same / "src");
	const uam::vcs_choice::Decision asked = uam::vcs_choice::Decide(settings, same / "src");
	UAM_ASSERT(asked.follow == Follow::Undecided);
	UAM_ASSERT(asked.conflict->directory == same && asked.conflict->git_path == same / ".git" && asked.conflict->svn_path == same / ".svn");
	const fs::path inside = root / "outer" / "vendor";
	repository(root / "outer");
	fs::create_directories(inside / ".svn");
	const uam::vcs_choice::Decision nested = uam::vcs_choice::Decide(settings, inside);
	UAM_ASSERT(nested.follow == Follow::Undecided);
	UAM_ASSERT(nested.conflict->directory == inside && nested.conflict->git_path == root / "outer" / ".git");

	// A repository inside a working copy owns its files, an empty .git folder is no repository, and one system is no conflict.
	const fs::path checkout = root / "checkout";
	fs::create_directories(checkout / ".svn");
	repository(checkout / "library");
	fs::create_directories(checkout / "empty" / ".git");
	for (const fs::path& folder : {checkout, checkout / "library", checkout / "empty", root / "outer", root})
		UAM_ASSERT(follow(folder) == Follow::NoConflict);

	// The choice belongs to the working copy, so every folder in it follows it and no other working copy does.
	settings.vcs_workspace_choices = {{"other-computer", same.string(), "svn"}, {"local", same.string(), "git"}};
	UAM_ASSERT(follow(same) == Follow::Git && follow(same / "src") == Follow::Git);
	UAM_ASSERT(follow(inside) == Follow::Undecided);
	settings.vcs_workspace_choices = {{"local", (same / ".").string(), "svn"}};
	UAM_ASSERT(follow(same / "src") == Follow::Svn);
	// SVN through Git answers the question too, unless plain SVN was chosen afterwards.
	settings.svn_git_mirror_workspaces = {same.string()};
	UAM_ASSERT(follow(same) == Follow::Svn && !uam::vcs_choice::UsesSvnThroughGit(settings, same));
	settings.vcs_workspace_choices.clear();
	UAM_ASSERT(follow(same) == Follow::SvnThroughGit && uam::vcs_choice::UsesSvnThroughGit(settings, same));
#if !defined(_WIN32)
	// A workspace opened through a link is still that working copy.
	fs::create_directory_symlink(same / "src", root / "linked");
	UAM_ASSERT(follow(root / "linked") == Follow::SvnThroughGit);
#endif
	// With one system switched off there is nothing to choose.
	settings.svn_enabled = false;
	UAM_ASSERT(follow(same) == Follow::Git);
	settings.svn_enabled = true;
	settings.git_enabled = false;
	UAM_ASSERT(follow(inside) == Follow::Svn);
}

UAM_TEST(VcsNewChoiceReplacesOlderOnesSavedByAnotherPath)
{
	TempDir temp("uam-vcs-choice-other-path");
	const fs::path real = fs::canonical(temp.root) / "real";
	fs::create_directories(real / ".git");
	UAM_ASSERT(uam::io::WriteTextFile(real / ".git" / "HEAD", "ref: refs/heads/main\n"));
	fs::create_directories(real / ".svn");
	fs::create_directories(real / "src");
	fs::create_directories(temp.root / "other");
	const fs::path link = fs::canonical(temp.root) / "link";
#if defined(_WIN32)
	UAM_ASSERT(RunTestCommand("cmd.exe /d /c mklink /J " + ShellQuoteForTest(uam::paths::Utf8PathString(link)) + " " + ShellQuoteForTest(uam::paths::Utf8PathString(real))));
#else
	fs::create_directory_symlink(real, link);
#endif
	const std::string real_path = uam::paths::Utf8PathString(real);
	const std::string link_path = uam::paths::Utf8PathString(link);
	const std::string other_path = uam::paths::Utf8PathString(temp.root / "other");
	using uam::vcs_choice::Follow;
	const auto follows = [&](const AppSettings& settings, const Follow expected)
	{
		for (const fs::path& folder : {real, real / "src", link, link / "src"}) UAM_ASSERT(uam::vcs_choice::Decide(settings, folder).follow == expected);
	};
	// What Settings saves: the list the screen sent, which still holds the older row because its text is different.
	const auto save = [](AppSettings previous, const std::vector<VcsWorkspaceChoice>& choices, const std::vector<std::string>& mirrored)
	{
		AppSettings settings = previous;
		UAM_ASSERT(uam::vcs_choice::ParseChoices(uam::vcs_choice::ToJson(choices), settings.vcs_workspace_choices));
		settings.svn_git_mirror_workspaces = mirrored;
		uam::vcs_choice::DropReplacedAnswers(previous, settings);
		return settings;
	};
	// The same folder on an SSH host and another folder here are different answers and stay.
	const VcsWorkspaceChoice remote{"build-box", real_path, "git"}, neighbour{"local", other_path, "git"};
	for (const auto& [older, newer] : {std::pair{link_path, real_path}, std::pair{real_path, link_path}})
	{
		const AppSettings git = save({}, {{"local", older, "git"}, remote, neighbour}, {other_path});
		follows(git, Follow::Git);
		const AppSettings svn = save(git, {{"local", older, "git"}, remote, neighbour, {"local", newer, "svn"}}, {other_path});
		follows(svn, Follow::Svn);
		UAM_ASSERT((svn.vcs_workspace_choices == std::vector<VcsWorkspaceChoice>{remote, neighbour, {"local", newer, "svn"}}));
		// A changed row in Settings keeps its place in the list, so it wins over a later row too.
		follows(save(git, {{"local", newer, "svn"}, {"local", older, "git"}, remote, neighbour}, {other_path}), Follow::Svn);

		const AppSettings connected = save(git, {{"local", older, "git"}, remote, neighbour}, {other_path, newer});
		follows(connected, Follow::SvnThroughGit);
		UAM_ASSERT((connected.vcs_workspace_choices == std::vector<VcsWorkspaceChoice>{remote, neighbour}));
		// Choosing plain Git again, by the other path, ends the connection instead of leaving it to return later.
		const AppSettings again = save(connected, {remote, neighbour, {"local", older, "git"}}, {other_path, newer});
		follows(again, Follow::Git);
		UAM_ASSERT(again.svn_git_mirror_workspaces == std::vector<std::string>{other_path});
	}
	// Two rows for one folder that were both saved before: the later one is the newer choice.
	AppSettings stored;
	stored.vcs_workspace_choices = {{"local", link_path, "git"}, {"local", real_path, "svn"}};
	follows(stored, Follow::Svn);
#if defined(_WIN32)
	fs::remove(link);
#endif
}

UAM_TEST(VcsSettingsDisabledTypedOperationsStopBeforeLocalOrRemoteAccess)
{
	uam::AppState app; app.settings.git_enabled = false; app.settings.svn_enabled = false;
	ChatSession chat; chat.id = "disabled-vcs"; chat.execution_host_id = "missing-remote-host";
	const uam::VcsCommitService service;
	const uam::VcsCommitStatus status = service.Status(app, chat);
	UAM_ASSERT(!status.available); UAM_ASSERT(status.vcs_types.empty()); UAM_ASSERT(status.warning.find("disabled") != std::string::npos);
	for (const uam::VcsType type : {uam::VcsType::Git, uam::VcsType::Svn})
	{
		std::string error;
		UAM_ASSERT(service.Diff(app, chat, "file.cpp", type, &error).empty()); UAM_ASSERT(error.find("disabled") != std::string::npos);
		UAM_ASSERT(service.Commit(app, chat, type, "Commit", {"file.cpp"}).error.find("disabled") != std::string::npos);
		UAM_ASSERT(service.GenerateMessage(app, chat, type, {"file.cpp"}).error.find("disabled") != std::string::npos);
	}
	chat.execution_host_id = "local";
	UAM_ASSERT(!service.Status(app, chat).available);
	std::string reason;
	const uam::GitWorktreeService worktrees;
	UAM_ASSERT(!worktrees.CanCheckpointTurn(app, chat, &reason)); UAM_ASSERT(reason.find("disabled") != std::string::npos);
	UAM_ASSERT(!worktrees.CreateForChat(app, chat).ok);
	ChatSession branch; UAM_ASSERT(!worktrees.CreateBranchForChat(app, chat, branch, "").ok);
	UAM_ASSERT(!worktrees.DiscardChatChanges(app, chat).ok); UAM_ASSERT(!worktrees.PortChatChanges(app, chat).ok);
	UAM_ASSERT(!worktrees.CreateTurnCheckpoint(app, chat, 0).ok); UAM_ASSERT(!worktrees.PreviewTurnRollback(app, chat, 0).ok);
}

UAM_TEST(VcsSettingsFilterDetectedSystemsAndRestoreThemWhenEnabled)
{
	TempDir temp("uam-vcs-filter");
	uam::AppState app; ChatSession chat; chat.workspace_directory = temp.root.string();
	fs::create_directories(temp.root / ".svn");
	app.settings.git_enabled = false;
	const uam::VcsCommitService service;
	UAM_ASSERT(service.Status(app, chat).vcs_types == std::vector<uam::VcsType>{uam::VcsType::Svn});
	app.settings.svn_enabled = false; UAM_ASSERT(!service.Status(app, chat).available);
	if (!GitAvailableForTests()) return;
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(temp.root.string())));
	app.settings.git_enabled = true;
	UAM_ASSERT(service.Status(app, chat).vcs_types == std::vector<uam::VcsType>{uam::VcsType::Git});
	UAM_ASSERT(!service.Status(app, chat).conflict);
	app.settings.svn_enabled = true;
	// With both on again there are two systems to choose between, so neither is used yet.
	const uam::VcsCommitStatus both = service.Status(app, chat);
	UAM_ASSERT(both.vcs_types.empty() && both.conflict && both.conflict->follow.empty());
}

UAM_TEST(VcsSettingsDisabledGitKeepsOwnedPathsAndSkipsOnlyUncreatedDefaults)
{
	TempDir temp("uam-vcs-default-worktree");
	uam::AppState app; app.settings.git_enabled = false;
	ChatSession pending; pending.workspace_directory = temp.root.string(); pending.workspace_isolation_kind = uam::paths::kPendingGitWorktreeIsolationKind;
	const uam::GitWorktreeService service;
	UAM_ASSERT(service.PrepareForFirstLaunch(app, pending));
	UAM_ASSERT(pending.workspace_isolation_kind.empty()); UAM_ASSERT_EQ(pending.workspace_directory, temp.root.string());
	ChatSession isolated; isolated.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
	isolated.workspace_worktree_directory = temp.root.string(); isolated.workspace_directory = temp.root.string(); isolated.workspace_branch_name = "owned-branch";
	UAM_ASSERT(service.PrepareForFirstLaunch(app, isolated));
	UAM_ASSERT_EQ(isolated.workspace_isolation_kind, uam::paths::kGitWorktreeIsolationKind);
	UAM_ASSERT_EQ(isolated.workspace_worktree_directory, temp.root.string());
	const uam::GitWorktreeStatus status = service.Status(app, isolated);
	UAM_ASSERT(status.isolated); UAM_ASSERT_EQ(status.branch_name, "owned-branch"); UAM_ASSERT(!status.worktree_missing);
}

UAM_TEST(ManagedSnapshotSettingsDefaultOnAndPersistIndependently)
{
	TempDir temp("uam-snapshot-settings");
	AppSettings settings;
	const nlohmann::json defaults = uam::settings_frontend_json::SerializeCommonSettingsFields(settings);
	UAM_ASSERT(defaults.value("gitSnapshotSvn", false));
	UAM_ASSERT(defaults.value("gitSnapshotPlainFolders", false));
	UAM_ASSERT(defaults.value("gitRollbackUndoCommits", false));
	for (const bool svn : {false, true})
	{
		const fs::path path = temp.root / "settings.txt";
		UAM_ASSERT(uam::io::WriteTextFile(path, std::string("git_snapshot_svn=") + (svn ? "true" : "false") + "\ngit_snapshot_plain_folders=" + (svn ? "false" : "true") + "\ngit_rollback_undo_commits=" + (svn ? "false" : "true") + "\n"));
		UAM_ASSERT(SettingsStore::Load(path, settings).loaded);
		UAM_ASSERT(SettingsStore::Save(path, settings));
		AppSettings loaded;
		UAM_ASSERT(SettingsStore::Load(path, loaded).loaded);
		const nlohmann::json projected = uam::settings_frontend_json::SerializeCommonSettingsFields(loaded);
		UAM_ASSERT_EQ(projected.value("gitSnapshotSvn", !svn), svn);
		UAM_ASSERT_EQ(projected.value("gitSnapshotPlainFolders", svn), !svn);
		UAM_ASSERT_EQ(projected.value("gitRollbackUndoCommits", svn), !svn);
	}
}
