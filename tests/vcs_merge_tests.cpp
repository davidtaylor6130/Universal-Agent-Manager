#include "test_harness.h"
#include "app/vcs_commit_service.h"
#include "app/vcs_provider.h"

#include <algorithm>
#include <memory>
#include <sstream>

using namespace uam_test;

namespace
{
	std::string GitOutput(const fs::path& repo, const std::string& args)
	{
		return uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(uam::paths::Utf8PathString(repo)) + " " + args, 120000).output);
	}

	/// HEAD's parents, read without `^`, which cmd.exe treats as its escape character in a test's shell command.
	std::vector<std::string> HeadParents(const fs::path& repo)
	{
		std::vector<std::string> ids;
		std::istringstream line(GitOutput(repo, "rev-list --parents -n 1 HEAD"));
		for (std::string id; line >> id;) ids.push_back(id);
		if (!ids.empty()) ids.erase(ids.begin());
		return ids;
	}

	bool FileWrite(const fs::path& path, const std::string& text)
	{
		return uam::io::WriteTextFile(path, text);
	}

	std::string FileText(const fs::path& path)
	{
		std::string text;
		UAM_ASSERT(uam::io::TryReadTextFile(path, text));
		return text;
	}

	/// A repository on `main` with one commit, plus a `feature` branch one commit ahead that touches `shared.txt`.
	struct MergeRepo
	{
		TempDir temp{"uam-vcs-merge"};
		fs::path repo = temp.root / "repo";
		uam::AppState app;
		ChatSession chat;

		MergeRepo()
		{
			fs::create_directories(repo);
			UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(uam::paths::Utf8PathString(repo))));
			UAM_ASSERT(RunGitForTest(repo, "symbolic-ref HEAD refs/heads/main"));
			UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
			UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
			UAM_ASSERT(RunGitForTest(repo, "config commit.gpgsign false"));
			UAM_ASSERT(RunGitForTest(repo, "config core.autocrlf false"));
			UAM_ASSERT(uam::io::WriteTextFile(repo / "shared.txt", "base\n"));
			UAM_ASSERT(RunGitForTest(repo, "add -- shared.txt"));
			UAM_ASSERT(RunGitForTest(repo, "commit -m base"));
			UAM_ASSERT(RunGitForTest(repo, "checkout -b feature"));
			UAM_ASSERT(uam::io::WriteTextFile(repo / "shared.txt", "feature\n"));
			UAM_ASSERT(RunGitForTest(repo, "commit -am feature"));
			UAM_ASSERT(RunGitForTest(repo, "checkout main"));
			app.settings.git_enabled = true;
			chat.id = "merge-chat";
			chat.workspace_directory = uam::paths::Utf8PathString(repo);
			app.chats.push_back(chat);
		}
	};
} // namespace

UAM_TEST(GitMergeFastForwardAndNoFf)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	UAM_ASSERT(uam::DeclaresCapability(uam::VcsProviderFor(uam::VcsType::Git), uam::vcs::VcsCapability::Merge));
	UAM_ASSERT(uam::DeclaresCapability(uam::VcsProviderFor(uam::VcsType::Svn), uam::vcs::VcsCapability::Merge));
	UAM_ASSERT_EQ(std::string(uam::vcs::VcsCapabilityId(uam::vcs::VcsCapability::Merge)), std::string("merge"));
	const std::string main_before = GitOutput(fixture.repo, "rev-parse HEAD");
	const std::string feature = GitOutput(fixture.repo, "rev-parse feature");

	// `feature` could fast-forward `main`; the merge still records a merge commit with both parents.
	const uam::VcsMergeResult merged = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature");
	UAM_ASSERT(merged.ok);
	UAM_ASSERT(!merged.conflicts);
	UAM_ASSERT(!merged.revision.empty());
	UAM_ASSERT((HeadParents(fixture.repo) == std::vector<std::string>{main_before, feature}));
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "symbolic-ref --short HEAD"), std::string("main"));
	UAM_ASSERT_EQ(FileText(fixture.repo / "shared.txt"), std::string("feature\n"));

	// Merging the current branch, an unknown branch or an option-like name is refused before git merge runs.
	UAM_ASSERT(!uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "main").ok);
	UAM_ASSERT(!uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "missing").ok);
	UAM_ASSERT(!uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "--abort").ok);

	UAM_ASSERT(!uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Git).detached_head);
	// A detached HEAD has no branch to merge into; status says so, so the panel can explain a disabled Merge.
	UAM_ASSERT(RunGitForTest(fixture.repo, "checkout --detach"));
	UAM_ASSERT(uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Git).detached_head);
	const uam::VcsMergeResult detached = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature");
	UAM_ASSERT(!detached.ok);
	UAM_ASSERT(detached.error.find("detached") != std::string::npos);

	// A Git repository is not an SVN working copy, so an SVN merge is refused there.
	UAM_ASSERT(!uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Svn, "feature").ok);
}

UAM_TEST(GitMergeRefusedWithUncommittedChanges)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	const std::string main_before = GitOutput(fixture.repo, "rev-parse HEAD");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.repo / "shared.txt", "local edit\n"));

	const uam::VcsMergeResult refused = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature");
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT(refused.error.find("uncommitted") != std::string::npos);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD"), main_before);
	UAM_ASSERT_EQ(FileText(fixture.repo / "shared.txt"), std::string("local edit\n"));
}

UAM_TEST(GitMergeConflictListsFilesAndAborts)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	UAM_ASSERT(uam::io::WriteTextFile(fixture.repo / "shared.txt", "main\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -am main"));
	const std::string main_before = GitOutput(fixture.repo, "rev-parse HEAD");

	// Nothing to abort before a merge starts.
	UAM_ASSERT(!uam::VcsCommitService().AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git).ok);

	const uam::VcsMergeResult merged = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature");
	UAM_ASSERT(merged.ok);
	UAM_ASSERT(merged.conflicts);
	UAM_ASSERT_EQ(merged.conflicted_files.size(), std::size_t{1});
	UAM_ASSERT_EQ(merged.conflicted_files.front(), std::string("shared.txt"));
	// The merge stays in progress for the person or the agent to resolve; nothing was committed.
	UAM_ASSERT(RunGitForTest(fixture.repo, "rev-parse --quiet --verify MERGE_HEAD"));
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD"), main_before);
	// A second merge is refused while this one is in progress.
	UAM_ASSERT(!uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature").ok);

	// Staging the conflicted file does not end the merge: status still reports it, so the panel keeps Abort and Commit merge.
	UAM_ASSERT(RunGitForTest(fixture.repo, "add -- shared.txt"));
	const uam::VcsCommitStatus staged = uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Git);
	UAM_ASSERT(staged.error.empty());
	UAM_ASSERT(staged.merge_in_progress);

	// A staged resolution is undone by the abort, so the workspace is back at the commit before the merge.
	const uam::VcsMergeResult aborted = uam::VcsCommitService().AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git);
	UAM_ASSERT(aborted.ok);
	UAM_ASSERT(aborted.remaining_files.empty());
	UAM_ASSERT(!uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Git).merge_in_progress);
	UAM_ASSERT(!RunGitForTest(fixture.repo, "rev-parse --quiet --verify MERGE_HEAD"));
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD"), main_before);
	UAM_ASSERT_EQ(FileText(fixture.repo / "shared.txt"), std::string("main\n"));
	UAM_ASSERT(GitOutput(fixture.repo, "status --porcelain=v1 --untracked-files=no").empty());
}

UAM_TEST(GitMergeAbortNamesUnstagedEditsGitKeeps)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "main\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -am main"));
	UAM_ASSERT(uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature").conflicts);
	// A resolution staged then unstaged is an unstaged edit: git merge --abort (reset --merge) keeps it.
	UAM_ASSERT(RunGitForTest(fixture.repo, "add -- shared.txt"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "reset -q -- shared.txt"));
	const uam::VcsMergeResult aborted = uam::VcsCommitService().AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git);
	UAM_ASSERT(aborted.ok);
	UAM_ASSERT(!RunGitForTest(fixture.repo, "rev-parse --quiet --verify MERGE_HEAD"));
	// Whatever this Git version kept, the result names exactly the files that still differ from the commit before the merge.
	const bool kept = FileText(fixture.repo / "shared.txt") != "main\n";
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "diff --name-only HEAD"), std::string(kept ? "shared.txt" : ""));
	UAM_ASSERT((aborted.remaining_files == (kept ? std::vector<std::string>{"shared.txt"} : std::vector<std::string>{})));
}

UAM_TEST(GitMergeRefusesToReplaceIgnoredFiles)
{
	if (!GitAvailableForTests()) return;
	// What the branch adds, and the ignored local file that stands in its way: at the same path, inside an ignored folder,
	// as a file where a folder goes, inside a folder that becomes a file, and in a folder renamed since the branch began.
	for (const std::pair<std::string, std::string>& item : {std::pair<std::string, std::string>{".env", ".env"}, {"private/deep/key.txt", "private/deep/key.txt"},
	         {"logs/today.txt", "logs"}, {"settings", "settings/.env"}, {"config/new.local", "conf/new.local"}})
	{
		const auto& [added, local] = item;
		MergeRepo fixture;
		const fs::path& repo = fixture.repo;
		UAM_ASSERT(FileWrite(repo / ".gitignore", ".env\nprivate/\nlogs\n*.local\n"));
		UAM_ASSERT(FileWrite(repo / "settings" / "a.txt", "a\n"));
		UAM_ASSERT(FileWrite(repo / "config" / "old.txt", "old\n"));
		UAM_ASSERT(FileWrite(repo / "work" / "here.txt", "here\n"));
		UAM_ASSERT(RunGitForTest(repo, "add -A"));
		UAM_ASSERT(RunGitForTest(repo, "commit -qm folders"));
		// A chat in a subfolder merges the whole repository, whatever part of it Git is set to show there.
		UAM_ASSERT(RunGitForTest(repo, "config diff.relative true"));
		fixture.chat.workspace_directory = (repo / "work").string();
		UAM_ASSERT(RunGitForTest(repo, "checkout -q -b incoming"));
		if (added == "settings") UAM_ASSERT(RunGitForTest(repo, "rm -rq settings"));
		UAM_ASSERT(FileWrite(repo / added, "from the branch\n"));
		UAM_ASSERT(RunGitForTest(repo, "add -A -f"));
		UAM_ASSERT(RunGitForTest(repo, "commit -qm incoming"));
		UAM_ASSERT(RunGitForTest(repo, "checkout -q main"));
		UAM_ASSERT(RunGitForTest(repo, "mv config conf"));
		UAM_ASSERT(RunGitForTest(repo, "commit -qm renamed"));
		const std::string main_before = GitOutput(repo, "rev-parse HEAD");
		UAM_ASSERT(FileWrite(repo / local, "my only copy\n"));

		// A Git too old to predict the merge compares the branches; only a renamed folder is beyond that.
		const uam::VcsCommandRunner git = uam::LocalGitRunner(repo, {});
		const uam::VcsCommandRunner older_git = [&](const std::vector<std::string>& args, const int timeout_ms)
		{
			if (args.front() != "merge-tree") return git(args, timeout_ms);
			ProcessExecutionResult unknown;
			unknown.exit_code = 129;
			return unknown;
		};
		if (added != "config/new.local") UAM_ASSERT(uam::GitMergeOverwriteRefusal(older_git, "refs/heads/incoming").find(local) != std::string::npos);

		const uam::VcsMergeResult refused = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "incoming");
		if (refused.ok) throw TestFailure("merged over " + local);
		UAM_ASSERT(refused.error.find(local) != std::string::npos);
		UAM_ASSERT_EQ(FileText(repo / local), std::string("my only copy\n"));
		UAM_ASSERT_EQ(GitOutput(repo, "rev-parse HEAD"), main_before);
		UAM_ASSERT(!RunGitForTest(repo, "rev-parse --quiet --verify MERGE_HEAD"));

		// Out of the way, it no longer stops the merge.
		fs::rename(repo / local, fixture.temp.root / "moved");
		const uam::VcsMergeResult merged = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "incoming");
		if (!merged.ok) throw TestFailure(merged.error);
	}
}

UAM_TEST(GitMergeAndAbortKeepIgnoredFiles)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	const fs::path& repo = fixture.repo;
	UAM_ASSERT(FileWrite(repo / ".gitignore", "private/\n*.local\n"));
	UAM_ASSERT(FileWrite(repo / "cfg.local", "tracked\n"));
	UAM_ASSERT(RunGitForTest(repo, "add -A -f"));
	UAM_ASSERT(RunGitForTest(repo, "commit -qm config"));
	UAM_ASSERT(RunGitForTest(repo, "checkout -q -b incoming"));
	UAM_ASSERT(RunGitForTest(repo, "rm -q cfg.local"));
	UAM_ASSERT(FileWrite(repo / "private" / "deep" / "key.txt", "from the branch\n"));
	UAM_ASSERT(FileWrite(repo / "shared.txt", "incoming\n"));
	UAM_ASSERT(RunGitForTest(repo, "add -A -f"));
	UAM_ASSERT(RunGitForTest(repo, "commit -qm incoming"));
	UAM_ASSERT(RunGitForTest(repo, "checkout -q main"));
	UAM_ASSERT(FileWrite(repo / "shared.txt", "main\n"));
	UAM_ASSERT(RunGitForTest(repo, "commit -qam main"));

	// Another ignored file in the folder the branch adds to is not in the way.
	UAM_ASSERT(FileWrite(repo / "private" / "notes.txt", "my notes\n"));
	const uam::VcsMergeResult merged = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "incoming");
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT(merged.conflicts && !fs::exists(repo / "cfg.local"));

	// A local file made during the merge, where the abort would bring a tracked one back, stops the abort.
	UAM_ASSERT(FileWrite(repo / "cfg.local", "my only copy\n"));
	const uam::VcsMergeResult refused = uam::VcsCommitService().AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git);
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT(refused.error.find("cfg.local") != std::string::npos);
	UAM_ASSERT_EQ(FileText(repo / "cfg.local"), std::string("my only copy\n"));
	UAM_ASSERT(RunGitForTest(repo, "rev-parse --quiet --verify MERGE_HEAD"));

	fs::rename(repo / "cfg.local", fixture.temp.root / "moved");
	const uam::VcsMergeResult aborted = uam::VcsCommitService().AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT_EQ(FileText(repo / "cfg.local"), std::string("tracked\n"));
	UAM_ASSERT_EQ(FileText(repo / "shared.txt"), std::string("main\n"));
	UAM_ASSERT_EQ(FileText(repo / "private" / "notes.txt"), std::string("my notes\n"));
}

UAM_TEST(GitMergeKeepsLocalFilesInASubmoduleItReplaces)
{
	if (!GitAvailableForTests()) return;
	struct Case
	{
		/// What the other branch has in the submodule's place.
		std::string added;
		/// The local file in the submodule's folder, and the name a refusal gives; empty when the merge leaves it alone.
		std::string local;
		std::string named;
		enum class Folder { CheckedOut, OwnRepository, NotCheckedOut } folder = Folder::CheckedOut;
	};
	for (const Case& item : {Case{"module", "module/.git/config", "module/", Case::Folder::OwnRepository}, Case{"module", "module/note.txt", "module/note.txt", Case::Folder::NotCheckedOut},
	         Case{"module", "module/.env", "module/.env"}, Case{"module/.env", "module/.env", "module/.env"}, Case{"module/readme.txt", "module/.env", ""}})
	{
		MergeRepo fixture;
		const fs::path& repo = fixture.repo;
		const fs::path module = repo / "module";
		UAM_ASSERT(RunGitForTest(repo, "-c protocol.file.allow=always submodule --quiet add " + ShellQuoteForTest(repo.string()) + " module"));
		UAM_ASSERT(RunGitForTest(repo, "commit -qm module"));
		UAM_ASSERT(RunGitForTest(repo, "checkout -q -b incoming"));
		UAM_ASSERT(RunGitForTest(repo, "rm -q --cached module"));
		fs::rename(module, fixture.temp.root / "module");
		UAM_ASSERT(FileWrite(repo / item.added, "from the branch\n"));
		UAM_ASSERT(RunGitForTest(repo, "add -A -f"));
		UAM_ASSERT(RunGitForTest(repo, "commit -qm replaced"));
		fs::remove_all(module);
		UAM_ASSERT(RunGitForTest(repo, "checkout -q -f main"));
		fs::remove_all(module);
		if (item.folder == Case::Folder::NotCheckedOut) fs::create_directories(module);
		else fs::rename(fixture.temp.root / "module", module);
		const fs::path git_dir = repo / ".git" / "modules" / "module";
		UAM_ASSERT(FileWrite(git_dir / "info" / "exclude", ".env\n"));
		if (item.folder == Case::Folder::OwnRepository)
		{
			fs::remove(module / ".git");
			fs::rename(git_dir, module / ".git");
			UAM_ASSERT(RunTestCommand("git config --file " + ShellQuoteForTest((module / ".git" / "config").string()) + " --unset core.worktree"));
		}
		else UAM_ASSERT(FileWrite(repo / item.local, "my only copy\n"));

		const uam::VcsMergeResult result = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "incoming");
		UAM_ASSERT(fs::exists(repo / item.local));
		if (item.named.empty())
		{
			if (!result.ok) throw TestFailure(result.error);
			UAM_ASSERT_EQ(FileText(repo / item.local), std::string("my only copy\n"));
			continue;
		}
		if (result.ok) throw TestFailure("merged over " + item.local);
		if (result.error.find("delete them: " + item.named + ".") == std::string::npos) throw TestFailure(result.error);
		if (item.folder == Case::Folder::OwnRepository) continue;
		UAM_ASSERT_EQ(FileText(repo / item.local), std::string("my only copy\n"));
		fs::remove(repo / item.local);
		const uam::VcsMergeResult merged = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "incoming");
		if (!merged.ok) throw TestFailure(merged.error);
		UAM_ASSERT_EQ(FileText(repo / item.added), std::string("from the branch\n"));
	}
}

UAM_TEST(GitMergeAbortKeepsAnIgnoredFileChangedInItsConflict)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	const fs::path& repo = fixture.repo;
	UAM_ASSERT(FileWrite(repo / ".env", "shared\n"));
	UAM_ASSERT(RunGitForTest(repo, "add -A"));
	UAM_ASSERT(RunGitForTest(repo, "commit -qm env"));
	UAM_ASSERT(RunGitForTest(repo, "checkout -q -b incoming"));
	UAM_ASSERT(FileWrite(repo / ".env", "theirs\r\n"));
	UAM_ASSERT(RunGitForTest(repo, "commit -qam theirs"));
	UAM_ASSERT(RunGitForTest(repo, "checkout -q main"));
	UAM_ASSERT(RunGitForTest(repo, "rm -q .env"));
	UAM_ASSERT(FileWrite(repo / ".gitignore", ".env\n"));
	UAM_ASSERT(RunGitForTest(repo, "add -A"));
	UAM_ASSERT(RunGitForTest(repo, "commit -qm untracked"));

	// Left as Git wrote it, the conflicted file holds nothing of the person's and the abort goes ahead, also with line
	// endings that Git would now store differently.
	UAM_ASSERT(FileWrite(repo / ".git" / "info" / "attributes", ".env text\n"));
	const uam::VcsCommitService vcs;
	UAM_ASSERT(vcs.Merge(fixture.app, fixture.chat, uam::VcsType::Git, "incoming").conflicts);
	const uam::VcsMergeResult untouched = vcs.AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git);
	if (!untouched.ok) throw TestFailure(untouched.error);
	fs::remove(repo / ".git" / "info" / "attributes");

	UAM_ASSERT(vcs.Merge(fixture.app, fixture.chat, uam::VcsType::Git, "incoming").conflicts);
	UAM_ASSERT(FileWrite(repo / ".env", "my only copy\n"));
	const uam::VcsMergeResult refused = vcs.AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git);
	UAM_ASSERT(!refused.ok && refused.error.find(".env") != std::string::npos);
	UAM_ASSERT_EQ(FileText(repo / ".env"), std::string("my only copy\n"));
	fs::rename(repo / ".env", fixture.temp.root / "moved");
	const uam::VcsMergeResult aborted = vcs.AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git);
	if (!aborted.ok) throw TestFailure(aborted.error);
}

UAM_TEST(GitMergeListsLocalBranchesWithoutAChatWorktree)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	// A remote-tracking branch of the same repository is not offered.
	UAM_ASSERT(RunGitForTest(fixture.repo, "update-ref refs/remotes/origin/feature feature"));
	uam::VcsMergeRequest request;
	request.kind = uam::VcsMergeRequest::Kind::Sources;
	const uam::VcsMergeResult listed = uam::VcsCommitService().RunMerge(fixture.app, fixture.chat, uam::VcsType::Git, request);
	if (!listed.ok) throw TestFailure(listed.error);
	UAM_ASSERT_EQ(listed.target, std::string("main"));
	UAM_ASSERT_EQ(listed.sources.size(), std::size_t{1});
	UAM_ASSERT_EQ(listed.sources.front().path, std::string("feature"));
	UAM_ASSERT(listed.sources.front().blocked.empty());
	UAM_ASSERT(uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, listed.sources.front().path).ok);
}

UAM_TEST(GitMergeRefusedWhileAgentRuns)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	UAM_ASSERT(uam::VcsMergeRefusal(fixture.app, fixture.chat, uam::VcsType::Git).empty());

	std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = fixture.chat.id;
	session->running = true;
	session->processing = true;
	fixture.app.acp_sessions.push_back(std::move(session));
	const std::string refusal = uam::VcsMergeRefusal(fixture.app, fixture.chat, uam::VcsType::Git);
	UAM_ASSERT(refusal.find("Stop the chat's agent") != std::string::npos);

	// An idle session does not block the merge, and a read-only imported chat always does.
	fixture.app.acp_sessions.back()->processing = false;
	UAM_ASSERT(uam::VcsMergeRefusal(fixture.app, fixture.chat, uam::VcsType::Git).empty());
	fixture.chat.imported_read_only = true;
	UAM_ASSERT(!uam::VcsMergeRefusal(fixture.app, fixture.chat, uam::VcsType::Git).empty());
	fixture.chat.imported_read_only = false;
	fixture.app.settings.git_enabled = false;
	UAM_ASSERT(!uam::VcsMergeRefusal(fixture.app, fixture.chat, uam::VcsType::Git).empty());
}

UAM_TEST(GitMergeCommitCommitsTheResolvedMergeWhole)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "main\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -am main"));
	const std::string main_before = GitOutput(fixture.repo, "rev-parse HEAD");
	const std::string feature = GitOutput(fixture.repo, "rev-parse feature");
	UAM_ASSERT(uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature").conflicts);

	uam::VcsMergeRequest commit;
	commit.kind = uam::VcsMergeRequest::Kind::Commit;
	// Unresolved conflicts are refused before git commit runs.
	UAM_ASSERT(!uam::VcsCommitService().RunMerge(fixture.app, fixture.chat, uam::VcsType::Git, commit).ok);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD"), main_before);

	// The resolution is edited and staged; the commit takes every tracked change, staged or not, as Git requires mid-merge.
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "resolved\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "add -- shared.txt"));
	const uam::VcsMergeResult committed = uam::VcsCommitService().RunMerge(fixture.app, fixture.chat, uam::VcsType::Git, commit);
	UAM_ASSERT(committed.ok);
	UAM_ASSERT(!committed.revision.empty());
	UAM_ASSERT((HeadParents(fixture.repo) == std::vector<std::string>{main_before, feature}));
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "log -1 --format=%s"), std::string("Merge branch 'feature' into main"));
	UAM_ASSERT(!RunGitForTest(fixture.repo, "rev-parse --quiet --verify MERGE_HEAD"));
	// Nothing left to commit.
	UAM_ASSERT(!uam::VcsCommitService().RunMerge(fixture.app, fixture.chat, uam::VcsType::Git, commit).ok);
}

UAM_TEST(GitMergeRefusedWithAModifiedSubmodule)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	const fs::path module = fixture.temp.root / "module";
	fs::create_directories(module);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(uam::paths::Utf8PathString(module))));
	UAM_ASSERT(RunGitForTest(module, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(module, "config user.name UAM"));
	UAM_ASSERT(FileWrite(module / "lib.txt", "v1\n"));
	UAM_ASSERT(RunGitForTest(module, "add -- lib.txt"));
	UAM_ASSERT(RunGitForTest(module, "commit -m lib"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "-c protocol.file.allow=always submodule add -q " + ShellQuoteForTest(uam::paths::Utf8PathString(module)) + " module"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -qm submodule"));
	const std::string main_before = GitOutput(fixture.repo, "rev-parse HEAD");
	// A change inside the submodule's checkout is an uncommitted change of the workspace.
	UAM_ASSERT(FileWrite(fixture.repo / "module" / "lib.txt", "edited\n"));

	const uam::VcsMergeResult refused = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature");
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT(refused.error.find("submodule") != std::string::npos);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD"), main_before);
}

UAM_TEST(GitMergeRefusedWhileTheChatsTerminalRuns)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	std::unique_ptr<uam::CliTerminalState> terminal = std::make_unique<uam::CliTerminalState>();
	terminal->frontend_chat_id = fixture.chat.id;
	terminal->running = true;
	fixture.app.cli_terminals.push_back(std::move(terminal));
	UAM_ASSERT(uam::VcsMergeRefusal(fixture.app, fixture.chat, uam::VcsType::Git).find("Stop the chat's agent") != std::string::npos);
	fixture.app.cli_terminals.back()->running = false;
	UAM_ASSERT(uam::VcsMergeRefusal(fixture.app, fixture.chat, uam::VcsType::Git).empty());
}

UAM_TEST(GitMergeFencesChatsSharingTheWorkingCopy)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	ChatSession sharer;
	sharer.id = "sharer-chat";
	sharer.workspace_directory = fixture.chat.workspace_directory;
	ChatSession elsewhere;
	elsewhere.id = "elsewhere-chat";
	elsewhere.workspace_directory = uam::paths::Utf8PathString(fixture.temp.root / "other");
	fixture.app.chats = {fixture.chat, sharer, elsewhere};
	const fs::path workspace = fixture.repo;

	// An idle chat in the same working copy is fenced with the merging chat for the whole merge; an unrelated one is not.
	std::vector<std::string> fenced;
	UAM_ASSERT(uam::VcsFenceWorkingCopySharers(fixture.app, fixture.chat, workspace, "merging", fenced).empty());
	UAM_ASSERT((fenced == std::vector<std::string>{fixture.chat.id, sharer.id}));

	// A sharer that is working refuses the merge, naming the step.
	std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = sharer.id;
	session->running = true;
	session->processing = true;
	fixture.app.acp_sessions.push_back(std::move(session));
	UAM_ASSERT_EQ(uam::VcsFenceWorkingCopySharers(fixture.app, fixture.chat, workspace, "merging", fenced), std::string("Another chat is working in this working copy; stop it before merging."));

	// A sharer already inside another operation refuses it too.
	fixture.app.acp_sessions.clear();
	fixture.app.worktree_operation_chat_ids.insert(sharer.id);
	UAM_ASSERT(!uam::VcsFenceWorkingCopySharers(fixture.app, fixture.chat, workspace, "merging", fenced).empty());
}

namespace
{
	ProcessExecutionResult Svn(const fs::path& cwd, const std::vector<std::string>& args)
	{
		return uam::RunSvn(cwd, args);
	}

	void SvnOk(const fs::path& cwd, const std::vector<std::string>& args)
	{
		const ProcessExecutionResult result = Svn(cwd, args);
		if (result.exit_code != 0) throw TestFailure("svn " + args.front() + " failed: " + result.output + result.error);
	}

	/// A `file://` repository with trunk, a `feature` branch copied from it at r3 and a `v1` tag, a trunk change after
	/// the copy (r5: `a.txt` changed, `n.txt` and `d/x.txt` added), and working copies of the branch and trunk.
	struct SvnMergeRepo
	{
		TempDir temp{"uam-svn-merge"};
		fs::path repository = temp.root / "repo";
		fs::path trunk = temp.root / "trunk";
		fs::path branch = temp.root / "feature";
		std::string url;
		uam::AppState app;
		ChatSession chat;

		SvnMergeRepo()
		{
			UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
			url = SvnFileUrlForTest(repository);
			SvnOk(temp.root, {"mkdir", "--non-interactive", "-m", "layout", url + "/trunk", url + "/branches", url + "/tags"});
			SvnOk(temp.root, {"checkout", "--non-interactive", url + "/trunk", uam::paths::Utf8PathString(trunk)});
			UAM_ASSERT(FileWrite(trunk / "a.txt", "base\n"));
			SvnOk(trunk, {"add", "--non-interactive", "--", "a.txt"});
			SvnOk(trunk, {"commit", "--non-interactive", "-m", "base"});
			SvnOk(temp.root, {"copy", "--non-interactive", "-m", "branch", url + "/trunk", url + "/branches/feature"});
			SvnOk(temp.root, {"copy", "--non-interactive", "-m", "tag", url + "/trunk", url + "/tags/v1"});
			UAM_ASSERT(FileWrite(trunk / "a.txt", "trunk\n"));
			UAM_ASSERT(FileWrite(trunk / "n.txt", "new\n"));
			fs::create_directories(trunk / "d");
			UAM_ASSERT(FileWrite(trunk / "d" / "x.txt", "x\n"));
			SvnOk(trunk, {"add", "--non-interactive", "--", "n.txt", "d"});
			SvnOk(trunk, {"commit", "--non-interactive", "-m", "trunk change"});
			SvnOk(temp.root, {"checkout", "--non-interactive", url + "/branches/feature", uam::paths::Utf8PathString(branch)});
			app.settings.svn_enabled = true;
			chat.id = "svn-merge-chat";
			chat.workspace_directory = uam::paths::Utf8PathString(branch);
			app.chats.push_back(chat);
		}

		uam::VcsMergeResult Run(uam::VcsMergeRequest::Kind kind, const std::string& source = {}, const std::string& revision = {}, std::vector<std::string> added = {}, const std::string& message = {})
		{
			uam::VcsMergeRequest request;
			request.kind = kind;
			request.branch = source;
			request.revision = revision;
			request.added = std::move(added);
			request.message = message;
			return uam::VcsCommitService().RunMerge(app, chat, uam::VcsType::Svn, request);
		}

		std::string Status(const fs::path& copy) { return Svn(copy, {"status", "--non-interactive"}).output; }
	};
} // namespace

UAM_TEST(SvnMergeFromTrunkRecordsMergeinfo)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	const uam::VcsMergeResult sources = fixture.Run(Kind::Sources);
	if (!sources.ok) throw TestFailure(sources.error);
	UAM_ASSERT_EQ(sources.target, std::string("/branches/feature"));
	UAM_ASSERT_EQ(sources.sources.size(), std::size_t{1});
	UAM_ASSERT_EQ(sources.sources.front().path, std::string("/trunk"));
	UAM_ASSERT(!sources.sources.front().reintegrate);
	UAM_ASSERT_EQ(sources.sources.front().eligible, std::size_t{1});

	// Merge needs the revision a Preview pinned.
	UAM_ASSERT(!fixture.Run(Kind::Merge, "/trunk").ok);
	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/trunk");
	if (!preview.ok) throw TestFailure(preview.error);
	UAM_ASSERT_EQ(preview.revision, std::string("5"));
	UAM_ASSERT(std::ranges::any_of(preview.previewed, [](const uam::VcsHistoryPath& row) { return row.action == "A" && row.path == "n.txt"; }));
	// The dry run changed nothing.
	UAM_ASSERT(fixture.Status(fixture.branch).empty());

	const uam::VcsMergeResult merged = fixture.Run(Kind::Merge, "/trunk", preview.revision);
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT(!merged.conflicts);
	UAM_ASSERT(std::ranges::find(merged.added, "n.txt") != merged.added.end());
	UAM_ASSERT_EQ(FileText(fixture.branch / "a.txt"), std::string("trunk\n"));
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Svn);
	UAM_ASSERT(status.merge_in_progress);
	// Updating mid-merge would mix revisions into the uncommitted merge tracking, so Update is refused until it is committed or aborted.
	const uam::VcsUpdateResult update = uam::VcsCommitService().Update(fixture.app, fixture.chat, uam::VcsType::Svn);
	UAM_ASSERT(!update.ok);
	UAM_ASSERT_EQ(update.error, std::string("Commit or abort the merge before updating."));

	// Nothing reached the repository until Commit merge, which commits the whole working copy.
	UAM_ASSERT(!fixture.Run(Kind::Commit, {}, {}, {}, "  ").ok);
	const uam::VcsMergeResult committed = fixture.Run(Kind::Commit, {}, {}, {}, "Merge ^/trunk into feature");
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT_EQ(committed.revision, std::string("6"));
	UAM_ASSERT(Svn(fixture.branch, {"propget", "svn:mergeinfo", "--", "."}).output.find("/trunk:") != std::string::npos);
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	const uam::VcsMergeResult after = fixture.Run(Kind::Sources);
	UAM_ASSERT_EQ(after.sources.front().eligible, std::size_t{0});
	UAM_ASSERT(!after.sources.front().blocked.empty());
	UAM_ASSERT(!uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Svn).merge_in_progress);
}

UAM_TEST(SvnMergeConflictPostponed)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	UAM_ASSERT(FileWrite(fixture.branch / "a.txt", "branch\n"));
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "branch change"});
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/trunk");
	if (!preview.ok) throw TestFailure(preview.error);
	UAM_ASSERT(preview.conflicts);
	const uam::VcsMergeResult merged = fixture.Run(Kind::Merge, "/trunk", preview.revision);
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT(merged.conflicts);
	UAM_ASSERT(merged.conflicted_files == std::vector<std::string>{"a.txt"});
	// The merge commit waits for the conflict; the existing Resolve action settles it.
	UAM_ASSERT(!fixture.Run(Kind::Commit, {}, {}, {}, "merge").ok);
	const uam::VcsResolveResult resolved = uam::VcsCommitService().Resolve(fixture.app, fixture.chat, uam::VcsType::Svn, "a.txt", "theirs-full");
	if (!resolved.ok) throw TestFailure(resolved.error);
	const uam::VcsMergeResult committed = fixture.Run(Kind::Commit, {}, {}, {}, "merge with resolution");
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT_EQ(FileText(fixture.branch / "a.txt"), std::string("trunk\n"));
}

UAM_TEST(SvnReintegrateMergeIntoTrunk)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	UAM_ASSERT(FileWrite(fixture.branch / "feature.txt", "feature work\n"));
	SvnOk(fixture.branch, {"add", "--non-interactive", "--", "feature.txt"});
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "feature work"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.trunk);

	// The branch has not caught up with trunk's r5, so it cannot be brought back yet.
	const uam::VcsMergeResult behind = fixture.Run(Kind::Sources);
	if (!behind.ok) throw TestFailure(behind.error);
	UAM_ASSERT_EQ(behind.target, std::string("/trunk"));
	const auto feature = std::ranges::find_if(behind.sources, [](const uam::VcsMergeSource& source) { return source.path == "/branches/feature"; });
	UAM_ASSERT(feature != behind.sources.end() && feature->reintegrate);
	UAM_ASSERT(feature->blocked.find("Catch /branches/feature up") != std::string::npos);
	UAM_ASSERT(!fixture.Run(Kind::Preview, "/branches/feature").ok);

	// Sync the branch, then reintegrate it.
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.branch);
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	const uam::VcsMergeResult sync_preview = fixture.Run(Kind::Preview, "/trunk");
	if (!sync_preview.ok) throw TestFailure(sync_preview.error);
	UAM_ASSERT(fixture.Run(Kind::Merge, "/trunk", sync_preview.revision).ok);
	UAM_ASSERT(fixture.Run(Kind::Commit, {}, {}, {}, "sync").ok);
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.trunk);
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	const uam::VcsMergeResult ready = fixture.Run(Kind::Sources);
	const auto synced = std::ranges::find_if(ready.sources, [](const uam::VcsMergeSource& source) { return source.path == "/branches/feature"; });
	UAM_ASSERT(synced != ready.sources.end() && synced->blocked.empty() && synced->eligible > 0);
	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/branches/feature");
	if (!preview.ok) throw TestFailure(preview.error);
	const uam::VcsMergeResult merged = fixture.Run(Kind::Merge, "/branches/feature", preview.revision);
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT_EQ(FileText(fixture.trunk / "feature.txt"), std::string("feature work\n"));
	UAM_ASSERT(Svn(fixture.trunk, {"propget", "svn:mergeinfo", "--", "."}).output.find("/branches/feature:") != std::string::npos);
}

UAM_TEST(SvnMergeRefusesMixedRevisionsAndLocalChanges)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	UAM_ASSERT(FileWrite(fixture.branch / "a.txt", "local\n"));
	const uam::VcsMergeResult dirty = fixture.Run(Kind::Preview, "/trunk");
	UAM_ASSERT(!dirty.ok);
	UAM_ASSERT(dirty.error.find("local changes") != std::string::npos);
	// Committing without updating leaves the working copy at two revisions.
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "branch change"});
	const uam::VcsMergeResult mixed = fixture.Run(Kind::Preview, "/trunk");
	UAM_ASSERT(!mixed.ok);
	UAM_ASSERT(mixed.error.find("Update it, then merge") != std::string::npos);
	UAM_ASSERT(fixture.Status(fixture.branch).empty());
}

UAM_TEST(SvnMergeAbortAndCommitNeedAMergeAndStatusCatchesMissingItems)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	// Abort reverts every local change, so without a merge waiting it is refused and the person's edit stays.
	UAM_ASSERT(FileWrite(fixture.branch / "a.txt", "my edit\n"));
	const uam::VcsMergeResult no_merge = fixture.Run(Kind::Abort);
	UAM_ASSERT(!no_merge.ok);
	UAM_ASSERT_EQ(FileText(fixture.branch / "a.txt"), std::string("my edit\n"));
	SvnOk(fixture.branch, {"revert", "--non-interactive", "--", "a.txt"});

	// Another property change on the root is not a merge: neither Commit merge nor Abort merge takes it.
	SvnOk(fixture.branch, {"propset", "--non-interactive", "custom", "value", "."});
	UAM_ASSERT(!fixture.Run(Kind::Commit, {}, {}, {}, "not a merge").ok);
	UAM_ASSERT(!fixture.Run(Kind::Abort).ok);
	UAM_ASSERT(!uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Svn).merge_in_progress);
	SvnOk(fixture.branch, {"revert", "--non-interactive", "--", "."});

	// A missing versioned file leaves svnversion clean; status catches it before anything merges.
	fs::remove(fixture.branch / "a.txt");
	const uam::VcsMergeResult missing = fixture.Run(Kind::Preview, "/trunk");
	UAM_ASSERT(!missing.ok);
	UAM_ASSERT(missing.error.find("missing") != std::string::npos);
	SvnOk(fixture.branch, {"revert", "--non-interactive", "--", "a.txt"});

	// Only the requested path is checked: one that is neither the origin nor a branch of this line is refused.
	UAM_ASSERT(!fixture.Run(Kind::Preview, "/branches/feature").ok);
	UAM_ASSERT(!fixture.Run(Kind::Preview, "/trunk/d").ok);
	UAM_ASSERT(fixture.Run(Kind::Preview, "/trunk").ok);
}

UAM_TEST(SvnMergeAbortRestoresWorkingCopy)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	UAM_ASSERT(FileWrite(fixture.branch / "mine.txt", "unversioned, not from the merge\n"));
	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/trunk");
	if (!preview.ok) throw TestFailure(preview.error);
	const uam::VcsMergeResult merged = fixture.Run(Kind::Merge, "/trunk", preview.revision);
	if (!merged.ok) throw TestFailure(merged.error);
	// Only paths the merge reported adding are deleted; a path it did not add, or one outside the working copy, is ignored.
	std::vector<std::string> added = merged.added;
	added.push_back("mine.txt");
	added.push_back("../outside.txt");
	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort, {}, {}, added);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT(!fs::exists(fixture.branch / "n.txt"));
	UAM_ASSERT(!fs::exists(fixture.branch / "d"));
	UAM_ASSERT(fs::exists(fixture.branch / "mine.txt"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "a.txt"), std::string("base\n"));
	UAM_ASSERT_EQ(uam::strings::Trim(fixture.Status(fixture.branch)), std::string("?       mine.txt"));
	UAM_ASSERT(!fixture.Run(Kind::Abort).ok);
}

UAM_TEST(SvnMergeRefusesTagsAndSubfolders)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	const fs::path tag = fixture.temp.root / "tag";
	SvnOk(fixture.temp.root, {"checkout", "--non-interactive", fixture.url + "/tags/v1", uam::paths::Utf8PathString(tag)});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(tag);
	const uam::VcsMergeResult tagged = fixture.Run(Kind::Sources);
	UAM_ASSERT(!tagged.ok);
	UAM_ASSERT(tagged.error.find("tag") != std::string::npos);

	// A folder inside the branch, as its own checkout or as a subfolder of the branch's checkout.
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	SvnOk(fixture.temp.root, {"copy", "--non-interactive", "-m", "branch with folder", fixture.url + "/trunk", fixture.url + "/branches/second"});
	const fs::path second = fixture.temp.root / "second";
	SvnOk(fixture.temp.root, {"checkout", "--non-interactive", fixture.url + "/branches/second", uam::paths::Utf8PathString(second)});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(second / "d");
	const uam::VcsMergeResult inside = fixture.Run(Kind::Sources);
	UAM_ASSERT(!inside.ok);
	UAM_ASSERT(inside.error.find("folder inside /branches/second") != std::string::npos);
}
