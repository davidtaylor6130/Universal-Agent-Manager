#include "test_harness.h"
#include "app/svn_branch_service.h"
#include "app/svn_history.h"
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

	// A branch with nothing left to merge changes nothing and says so.
	const std::string merged_head = GitOutput(fixture.repo, "rev-parse HEAD");
	const uam::VcsMergeResult again = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature");
	UAM_ASSERT(again.ok && again.up_to_date && !merged.up_to_date);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD"), merged_head);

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

UAM_TEST(GitMergeCommitUsesGitsMessageWithoutItsConflictComment)
{
	if (!GitAvailableForTests()) return;
	MergeRepo fixture;
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "main\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -am main"));
	UAM_ASSERT(uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature").conflicts);
	UAM_ASSERT(FileText(fixture.repo / ".git" / "MERGE_MSG").find("# Conflicts:") != std::string::npos);
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "resolved\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "add -- shared.txt"));
	uam::VcsMergeRequest commit;
	commit.kind = uam::VcsMergeRequest::Kind::Commit;
	UAM_ASSERT(uam::VcsCommitService().RunMerge(fixture.app, fixture.chat, uam::VcsType::Git, commit).ok);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "log -1 --format=%B"), std::string("Merge branch 'feature' into main"));
}

UAM_TEST(GitMergeCommitKeepsTheSubmoduleUpdateItMerged)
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
	UAM_ASSERT(RunGitForTest(module, "commit -m v1"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "-c protocol.file.allow=always submodule add -q " + ShellQuoteForTest(uam::paths::Utf8PathString(module)) + " module"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -qm submodule"));
	const fs::path checkout = fixture.repo / "module";
	const std::string old_version = GitOutput(checkout, "rev-parse HEAD");
	// `update` branches off here, moves the submodule and changes the shared file; main changes the shared file too.
	UAM_ASSERT(RunGitForTest(fixture.repo, "checkout -qb update"));
	UAM_ASSERT(RunGitForTest(checkout, "-c user.email=uam@example.test -c user.name=UAM commit -q --allow-empty -m v2"));
	const std::string new_version = GitOutput(checkout, "rev-parse HEAD");
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "update\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -qam update"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "checkout -q main"));
	UAM_ASSERT(RunGitForTest(checkout, "checkout -q " + old_version));
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "main\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -qam main"));

	UAM_ASSERT(uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "update").conflicts);
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "resolved\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "add -- shared.txt"));
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "resolved, edited after staging\n"));
	uam::VcsMergeRequest commit;
	commit.kind = uam::VcsMergeRequest::Kind::Commit;
	const uam::VcsMergeResult committed = uam::VcsCommitService().RunMerge(fixture.app, fixture.chat, uam::VcsType::Git, commit);
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD:module"), new_version);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "show HEAD:shared.txt"), std::string("resolved, edited after staging"));
	// The folder itself is still on the old commit, so it is named for `git submodule update`.
	UAM_ASSERT_EQ(GitOutput(checkout, "rev-parse HEAD"), old_version);
	UAM_ASSERT((committed.remaining_files == std::vector<std::string>{"module"}));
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

		uam::VcsMergeResult Run(uam::VcsMergeRequest::Kind kind, const std::string& source = {}, const std::string& revision = {}, const std::string& message = {})
		{
			uam::VcsMergeRequest request;
			request.kind = kind;
			request.branch = source;
			request.revision = revision;
			request.message = message;
			return uam::VcsCommitService().RunMerge(app, chat, uam::VcsType::Svn, request);
		}

		/// Previews trunk and merges it into the chat's working copy.
		uam::VcsMergeResult MergeTrunk()
		{
			const uam::VcsMergeResult preview = Run(uam::VcsMergeRequest::Kind::Preview, "/trunk");
			if (!preview.ok) throw TestFailure(preview.error);
			uam::VcsMergeResult merged = Run(uam::VcsMergeRequest::Kind::Merge, "/trunk", preview.revision);
			if (!merged.ok) throw TestFailure(merged.error);
			return merged;
		}

		/// Copies trunk as it is now to a new branch, checks that out and moves the chat there.
		void Branch(const std::string& name)
		{
			SvnOk(temp.root, {"copy", "--non-interactive", "-m", "branch " + name, url + "/trunk", url + "/branches/" + name});
			branch = temp.root / name;
			SvnOk(temp.root, {"checkout", "--non-interactive", url + "/branches/" + name, uam::paths::Utf8PathString(branch)});
			chat.workspace_directory = uam::paths::Utf8PathString(branch);
		}

		// SVN prints backslashes on Windows.
		std::string Status(const fs::path& copy)
		{
			std::string output = Svn(copy, {"status", "--non-interactive"}).output;
			std::ranges::replace(output, '\\', '/');
			return output;
		}
	};
} // namespace

#if !defined(_WIN32)
UAM_TEST(CommitMessagesKeepTheirLineBreaksWithoutPassingThemAsArguments)
{
	if (!GitAvailableForTests()) return;
	// Windows flattens line breaks in an argument, so here `git` and `svn` refuse one that has any.
	TempDir wrappers("uam-vcs-arguments");
	const bool svn_available = RealSvnAvailable();
	const auto wrap = [&](const std::string& tool)
	{
		const std::string real = uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand("command -v " + tool, 120000).output);
		UAM_ASSERT(FileWrite(wrappers.root / tool, "#!/bin/sh\ncase \"$*\" in *'\n'*) echo 'A line break in an argument.' >&2; exit 98;; esac\nexec \"" + real + "\" \"$@\"\n"));
		fs::permissions(wrappers.root / tool, fs::perms::owner_all);
	};
	wrap("git");
	if (svn_available) wrap("svn");
	const ScopedEnvVar path("PATH", wrappers.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
	const std::string message = "Caf\xC3\xA9 title\n\n- first line\n- second line";

	MergeRepo fixture;
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "main\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "commit -am main"));
	UAM_ASSERT(uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature").conflicts);
	UAM_ASSERT(FileWrite(fixture.repo / "shared.txt", "resolved\n"));
	UAM_ASSERT(RunGitForTest(fixture.repo, "add -- shared.txt"));
	uam::VcsMergeRequest commit;
	commit.kind = uam::VcsMergeRequest::Kind::Commit;
	commit.message = message;
	const uam::VcsMergeResult merged = uam::VcsCommitService().RunMerge(fixture.app, fixture.chat, uam::VcsType::Git, commit);
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "log -1 --format=%B"), message);
	if (!svn_available) return;

	SvnMergeRepo svn;
	const auto logged = [&](const std::string& url) { return Svn(svn.temp.root, {"log", "--non-interactive", "-l", "1", url}).output.find("\n\n" + message + "\n---") != std::string::npos; };
	// The merge commit.
	(void)svn.MergeTrunk();
	const uam::VcsMergeResult svn_merged = svn.Run(uam::VcsMergeRequest::Kind::Commit, {}, {}, message);
	if (!svn_merged.ok) throw TestFailure(svn_merged.error);
	UAM_ASSERT(logged(svn.url + "/branches/feature"));
	// A commit of selected files.
	UAM_ASSERT(FileWrite(svn.branch / "a.txt", "edited\n"));
	const uam::VcsCommitResult selected = uam::VcsCommitService().Commit(svn.app, svn.chat, uam::VcsType::Svn, message, {"a.txt"});
	if (!selected.ok) throw TestFailure(selected.error);
	UAM_ASSERT(logged(svn.url + "/branches/feature"));
	// Creating a branch.
	std::string output, failure;
	if (!uam::CreateSvnBranchRunner()({"copy", "--non-interactive", "--force-log", "-m", message, "--", svn.url + "/trunk", svn.url + "/branches/new"}, 120000, output, failure)) throw TestFailure(failure);
	UAM_ASSERT(logged(svn.url + "/branches/new"));
}
#endif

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
	UAM_ASSERT(merged.skipped.empty());
	UAM_ASSERT_EQ(FileText(fixture.branch / "n.txt"), std::string("new\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "a.txt"), std::string("trunk\n"));
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Svn);
	UAM_ASSERT(status.merge_in_progress);
	// Updating mid-merge would mix revisions into the uncommitted merge tracking, so Update is refused until it is committed or aborted.
	const uam::VcsUpdateResult update = uam::VcsCommitService().Update(fixture.app, fixture.chat, uam::VcsType::Svn);
	UAM_ASSERT(!update.ok);
	UAM_ASSERT_EQ(update.error, std::string("Commit or abort the merge before updating."));

	// Nothing reached the repository until Commit merge, which commits the whole working copy.
	UAM_ASSERT(!fixture.Run(Kind::Commit, {}, {}, "  ").ok);
	const uam::VcsMergeResult committed = fixture.Run(Kind::Commit, {}, {}, "Merge ^/trunk into feature");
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
	UAM_ASSERT(!fixture.Run(Kind::Commit, {}, {}, "merge").ok);
	const uam::VcsResolveResult resolved = uam::VcsCommitService().Resolve(fixture.app, fixture.chat, uam::VcsType::Svn, "a.txt", "theirs-full");
	if (!resolved.ok) throw TestFailure(resolved.error);
	const uam::VcsMergeResult committed = fixture.Run(Kind::Commit, {}, {}, "merge with resolution");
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
	UAM_ASSERT(fixture.Run(Kind::Commit, {}, {}, "sync").ok);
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
	UAM_ASSERT(!fixture.Run(Kind::Commit, {}, {}, "not a merge").ok);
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
	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT(!fs::exists(fixture.branch / "n.txt"));
	UAM_ASSERT(!fs::exists(fixture.branch / "d"));
	UAM_ASSERT(fs::exists(fixture.branch / "mine.txt"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "a.txt"), std::string("base\n"));
	UAM_ASSERT_EQ(uam::strings::Trim(fixture.Status(fixture.branch)), std::string("?       mine.txt"));
	// It was unversioned all along, so the abort does not report it as something it kept.
	UAM_ASSERT(aborted.remaining_files.empty());
	UAM_ASSERT(!fixture.Run(Kind::Abort).ok);
}

UAM_TEST(SvnMergeAbortKeepsFilesThePersonMade)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	// `d` exists before the merge, unversioned, and the merge brings in a folder of that name.
	fs::create_directories(fixture.branch / "d");
	UAM_ASSERT(FileWrite(fixture.branch / "d" / "before.txt", "here before the merge\n"));
	fixture.MergeTrunk();
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "x.txt"), std::string("x\n"));
	fs::create_directories(fixture.branch / "d" / "notes");
	UAM_ASSERT(FileWrite(fixture.branch / "d" / "notes" / "n.txt", "unversioned\n"));
	UAM_ASSERT(FileWrite(fixture.branch / "d" / "built.o", "ignored\n"));
	UAM_ASSERT(FileWrite(fixture.branch / "d" / "added.txt", "added with svn\n"));
	SvnOk(fixture.branch, {"add", "--non-interactive", "--", "d/added.txt"});
	// svn's revert deletes every copied file, so copies and moves the person made need their own care.
	SvnOk(fixture.branch, {"copy", "--non-interactive", "--", "a.txt", "copy.txt"});
	UAM_ASSERT(FileWrite(fixture.branch / "copy.txt", "copied, then edited\n"));
	SvnOk(fixture.branch, {"copy", "--non-interactive", "--", "a.txt", "d/copy.txt"});
	SvnOk(fixture.branch, {"mkdir", "--non-interactive", "--", "own"});
	SvnOk(fixture.branch, {"copy", "--non-interactive", "--", "n.txt", "own/n.txt"});
	SvnOk(fixture.branch, {"copy", "--non-interactive", "--", "d", "whole"});
	UAM_ASSERT(FileWrite(fixture.branch / "whole" / "more.txt", "in a copied folder\n"));

	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT(!fs::exists(fixture.branch / "n.txt"));
	UAM_ASSERT(!fs::exists(fixture.branch / "d" / "x.txt"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "a.txt"), std::string("base\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "before.txt"), std::string("here before the merge\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "notes" / "n.txt"), std::string("unversioned\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "built.o"), std::string("ignored\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "added.txt"), std::string("added with svn\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "copy.txt"), std::string("trunk\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "copy.txt"), std::string("copied, then edited\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "own" / "n.txt"), std::string("new\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "whole" / "x.txt"), std::string("x\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "whole" / "more.txt"), std::string("in a copied folder\n"));
	// Nothing is left of the merge, and what was kept is named: a folder of the person's own as a whole.
	UAM_ASSERT_EQ(Svn(fixture.branch, {"status", "--quiet", "--non-interactive"}).output, std::string());
	UAM_ASSERT(aborted.remaining_files == std::vector<std::string>({"copy.txt", "d/added.txt", "d/before.txt", "d/built.o", "d/copy.txt", "d/notes", "own", "whole"}));
}

UAM_TEST(SvnMergeAbortRefusesToReplaceFilesThePersonMade)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	// A branch that still has what trunk deletes next.
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	UAM_ASSERT(FileWrite(fixture.trunk / "gone.txt", "gone\n"));
	SvnOk(fixture.trunk, {"add", "--non-interactive", "--", "gone.txt"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "to be deleted"});
	fixture.Branch("second");
	SvnOk(fixture.trunk, {"delete", "--non-interactive", "--", "gone.txt", "d"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "delete"});
	fixture.MergeTrunk();
	UAM_ASSERT(!fs::exists(fixture.branch / "gone.txt"));
	UAM_ASSERT(!fs::exists(fixture.branch / "d"));

	// svn would put the versioned file back over this one; its status does not even show it.
	UAM_ASSERT(FileWrite(fixture.branch / "gone.txt", "my own file\n"));
	const std::string before = fixture.Status(fixture.branch);
	const uam::VcsMergeResult refused = fixture.Run(Kind::Abort);
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT(refused.error.find("'gone.txt'") != std::string::npos);
	UAM_ASSERT_EQ(FileText(fixture.branch / "gone.txt"), std::string("my own file\n"));
	UAM_ASSERT_EQ(fixture.Status(fixture.branch), before);
	// The same once it is added, and for a folder in its place.
	SvnOk(fixture.branch, {"add", "--non-interactive", "--", "gone.txt"});
	UAM_ASSERT(!fixture.Run(Kind::Abort).ok);
	UAM_ASSERT_EQ(FileText(fixture.branch / "gone.txt"), std::string("my own file\n"));
	SvnOk(fixture.branch, {"delete", "--force", "--non-interactive", "--", "gone.txt"});
	fs::create_directories(fixture.branch / "gone.txt");
	UAM_ASSERT(FileWrite(fixture.branch / "gone.txt" / "inside.txt", "inside\n"));
	UAM_ASSERT(!fixture.Run(Kind::Abort).ok);
	UAM_ASSERT_EQ(FileText(fixture.branch / "gone.txt" / "inside.txt"), std::string("inside\n"));
	// A translated client keeps svn's error codes, not its sentences.
	uam::VcsMergeRequest abort;
	abort.kind = Kind::Abort;
	const uam::VcsMergeResult translated = uam::svn_history::Merge([&](const std::vector<std::string>& args, const int timeout_ms)
	{
		ProcessExecutionResult result = uam::RunSvn(fixture.branch, args, timeout_ms);
		for (std::string* text : {&result.output, &result.error})
			for (std::size_t at = text->find("svn: E"); at != std::string::npos; at = text->find("svn: E", at + 1))
				if (const std::size_t sentence = at + 13; sentence < text->size()) text->replace(sentence, std::min(text->find('\n', sentence), text->size()) - sentence, " \xC3\x9C" "bersetzt");
		return result;
	}, abort);
	UAM_ASSERT(!translated.ok);
	UAM_ASSERT(translated.error.find("'gone.txt'") != std::string::npos);
	UAM_ASSERT_EQ(FileText(fixture.branch / "gone.txt" / "inside.txt"), std::string("inside\n"));
	fs::rename(fixture.branch / "gone.txt", fixture.branch / "moved-away");
	// A link that leads nowhere is theirs too, though svn does not say which item it stands in for.
	std::error_code no_links;
	fs::create_symlink("nowhere", fixture.branch / "gone.txt", no_links);
	if (!no_links)
	{
		UAM_ASSERT(!fixture.Run(Kind::Abort).ok);
		UAM_ASSERT(fs::is_symlink(fixture.branch / "gone.txt"));
		fs::remove(fixture.branch / "gone.txt");
	}
	// Nor is a file they put where the merge deleted a folder replaced by that folder.
	UAM_ASSERT(FileWrite(fixture.branch / "d", "my own file\n"));
	UAM_ASSERT(!fixture.Run(Kind::Abort).ok);
	UAM_ASSERT_EQ(FileText(fixture.branch / "d"), std::string("my own file\n"));
	fs::remove(fixture.branch / "d");

	// A folder the merge deleted comes back around what the person put in one of that name, but not over a file that comes back.
	fs::create_directories(fixture.branch / "d");
	UAM_ASSERT(FileWrite(fixture.branch / "d" / "x.txt", "my own file\n"));
	const uam::VcsMergeResult inside = fixture.Run(Kind::Abort);
	UAM_ASSERT(!inside.ok);
	UAM_ASSERT(inside.error.find("'d/x.txt'") != std::string::npos);
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "x.txt"), std::string("my own file\n"));
	fs::remove(fixture.branch / "d" / "x.txt");
	UAM_ASSERT(FileWrite(fixture.branch / "d" / "new.txt", "new\n"));
	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT_EQ(FileText(fixture.branch / "gone.txt"), std::string("gone\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "x.txt"), std::string("x\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "new.txt"), std::string("new\n"));
	UAM_ASSERT(fs::exists(fixture.branch / "moved-away" / "inside.txt"));
}

UAM_TEST(SvnMergeAbortKeepsFilesInAFolderTheMergeReplaced)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	// Trunk replaces a file with a folder, a folder with another of the same name that no longer has d/x.txt or the folder d/was,
	// and a folder with one that has the same names in it.
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fs::create_directories(fixture.trunk / "same");
	UAM_ASSERT(FileWrite(fixture.trunk / "same" / "s.txt", "before\n"));
	fs::create_directories(fixture.trunk / "d" / "was");
	UAM_ASSERT(FileWrite(fixture.trunk / "d" / "was" / "w.txt", "w\n"));
	SvnOk(fixture.trunk, {"add", "--non-interactive", "--", "same", "d/was"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "before the branch"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.Branch("second");
	SvnOk(fixture.trunk, {"delete", "--non-interactive", "--", "n.txt", "d", "same"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "delete"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fs::create_directories(fixture.trunk / "n.txt");
	fs::create_directories(fixture.trunk / "d");
	fs::create_directories(fixture.trunk / "same");
	UAM_ASSERT(FileWrite(fixture.trunk / "n.txt" / "part.txt", "part\n"));
	UAM_ASSERT(FileWrite(fixture.trunk / "d" / "y.txt", "y\n"));
	UAM_ASSERT(FileWrite(fixture.trunk / "same" / "s.txt", "after\n"));
	SvnOk(fixture.trunk, {"add", "--non-interactive", "--", "n.txt", "d", "same"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "replace"});
	fixture.MergeTrunk();
	UAM_ASSERT(fs::is_directory(fixture.branch / "n.txt"));
	UAM_ASSERT(!fs::exists(fixture.branch / "d" / "x.txt"));

	const auto refused_for = [&](const std::string& path, const bool added)
	{
		UAM_ASSERT(FileWrite(fixture.branch / path, "mine\n"));
		if (added) SvnOk(fixture.branch, {"add", "--non-interactive", "--", path});
		const uam::VcsMergeResult refused = fixture.Run(Kind::Abort);
		UAM_ASSERT(!refused.ok);
		// SVN 1.15 cannot list a merge that turned a file into a folder, so it is refused without naming the file.
		if (refused.error.find("'" + path + "'") == std::string::npos && refused.error.find("svn revert --recursive .") == std::string::npos) throw TestFailure(refused.error);
		UAM_ASSERT_EQ(FileText(fixture.branch / path), std::string("mine\n"));
		if (added) SvnOk(fixture.branch, {"revert", "--non-interactive", "--", path});
		fs::remove(fixture.branch / path);
	};
	// The file comes back in the folder's place, and d/x.txt and d/was in the folder that comes back.
	for (const char* path : {"n.txt/mine.txt", "d/x.txt", "d/was"})
		for (const bool added : {false, true}) refused_for(path, added);

	// Nothing comes back where these are, so they are no reason to refuse.
	UAM_ASSERT(FileWrite(fixture.branch / "d" / "mine.txt", "mine\n"));
	UAM_ASSERT(FileWrite(fixture.branch / "same" / "built.o", "ignored\n"));
	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
	if (!aborted.ok)
	{
		if (aborted.error.find("svn revert --recursive .") == std::string::npos) throw TestFailure(aborted.error);
		SvnOk(fixture.branch, {"revert", "--recursive", "--non-interactive", "--", "."});
	}
	UAM_ASSERT_EQ(FileText(fixture.branch / "same" / "s.txt"), std::string("before\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "same" / "built.o"), std::string("ignored\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "n.txt"), std::string("new\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "x.txt"), std::string("x\n"));
	UAM_ASSERT(!fs::exists(fixture.branch / "d" / "y.txt"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "mine.txt"), std::string("mine\n"));
	UAM_ASSERT_EQ(uam::strings::Trim(fixture.Status(fixture.branch)), std::string("?       d/mine.txt"));
}

UAM_TEST(SvnMergeAbortHandlesAFolderWhereAFileWasInAReplacedFolder)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	UAM_ASSERT(FileWrite(fixture.trunk / "d" / "part", "a file\n"));
	SvnOk(fixture.trunk, {"add", "--non-interactive", "--", "d/part"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "before the branch"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.Branch("second");
	SvnOk(fixture.trunk, {"delete", "--non-interactive", "--", "d"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "delete"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fs::create_directories(fixture.trunk / "d" / "part");
	UAM_ASSERT(FileWrite(fixture.trunk / "d" / "part" / "p.txt", "p\n"));
	SvnOk(fixture.trunk, {"add", "--non-interactive", "--", "d"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "replace"});
	fixture.MergeTrunk();

	const fs::path mine = fixture.branch / "d" / "part" / "mine.txt";
	UAM_ASSERT(FileWrite(mine, "mine\n"));
	const uam::VcsMergeResult refused = fixture.Run(uam::VcsMergeRequest::Kind::Abort);
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT_EQ(FileText(mine), std::string("mine\n"));
	fs::remove(mine);
	const uam::VcsMergeResult aborted = fixture.Run(uam::VcsMergeRequest::Kind::Abort);
	if (!aborted.ok)
	{
		// SVN 1.15 cannot list this case, so nothing is touched and the reason names the command that restores it.
		if (aborted.error.find("svn revert --recursive .") == std::string::npos) throw TestFailure(aborted.error);
		UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "part" / "p.txt"), std::string("p\n"));
		SvnOk(fixture.branch, {"revert", "--recursive", "--non-interactive", "--", "."});
	}
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "part"), std::string("a file\n"));
}

UAM_TEST(SvnMergeAbortKeepsAFileBroughtBackFromTheSource)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.Branch("second");
	SvnOk(fixture.branch, {"delete", "--non-interactive", "--", "n.txt"});
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "delete on the branch"});
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	UAM_ASSERT(FileWrite(fixture.trunk / "later.txt", "later\n"));
	SvnOk(fixture.trunk, {"add", "--non-interactive", "--", "later.txt"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "later"});
	fixture.MergeTrunk();
	// It has the merged path and revision of a file the merge brought in, but this merge did not.
	SvnOk(fixture.branch, {"copy", "--non-interactive", "--", fixture.url + "/trunk/n.txt", "n.txt"});
	UAM_ASSERT(FileWrite(fixture.branch / "n.txt", "brought back, then edited\n"));
	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT_EQ(FileText(fixture.branch / "n.txt"), std::string("brought back, then edited\n"));
	UAM_ASSERT(!fs::exists(fixture.branch / "later.txt"));
	UAM_ASSERT(aborted.remaining_files == std::vector<std::string>{"n.txt"});
}

UAM_TEST(SvnMergeAbortRemovesFilesOlderThanTheMergedRevisions)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.Branch("second");
	SvnOk(fixture.trunk, {"delete", "--non-interactive", "--", "n.txt", "d"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "delete"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	// The branch catches up but keeps both, so bringing it back adds them to trunk again.
	fixture.MergeTrunk();
	SvnOk(fixture.branch, {"revert", "--depth", "infinity", "--non-interactive", "--", "n.txt", "d"});
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "catch up, keep"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.trunk);
	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/branches/second");
	if (!preview.ok) throw TestFailure(preview.error);
	const uam::VcsMergeResult merged = fixture.Run(Kind::Merge, "/branches/second", preview.revision);
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT(fs::exists(fixture.trunk / "n.txt") && fs::exists(fixture.trunk / "d" / "x.txt"));
	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT(aborted.remaining_files.empty());
	UAM_ASSERT_EQ(fixture.Status(fixture.trunk), std::string());
}

UAM_TEST(SvnMergeAbortChecksManyDeletedFilesAtOnce)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	std::vector<std::string> add = {"add", "--non-interactive", "--"}, remove = {"delete", "--non-interactive", "--"};
	for (int index = 0; index < 40; ++index)
	{
		const std::string name = "d/old" + std::to_string(index) + ".txt";
		UAM_ASSERT(FileWrite(fixture.trunk / name, "old\n"));
		add.push_back(name);
		remove.push_back(name);
	}
	SvnOk(fixture.trunk, add);
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "many"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.Branch("second");
	SvnOk(fixture.trunk, remove);
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "delete many"});
	fixture.MergeTrunk();
	uam::VcsMergeRequest abort;
	abort.kind = uam::VcsMergeRequest::Kind::Abort;
	int commands = 0;
	const uam::VcsMergeResult aborted = uam::svn_history::Merge([&](const std::vector<std::string>& args, const int timeout_ms)
	{
		++commands;
		return uam::RunSvn(fixture.branch, args, timeout_ms);
	}, abort);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT(fs::exists(fixture.branch / "d" / "old39.txt"));
	UAM_ASSERT(commands < 20);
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

/// Already having one revision from the middle splits the merge: svn stops at the first part's conflicts and exits with an error.
UAM_TEST(SvnMergeStoppedHalfwayByConflictsIsFinishedByMergingAgain)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	const auto commit = [](const fs::path& copy, const std::string& file, const std::string& text)
	{
		UAM_ASSERT(FileWrite(copy / file, text));
		SvnOk(copy, {"commit", "--non-interactive", "-m", "edit " + file});
		SvnOk(copy, {"update", "--non-interactive"});
	};
	// Trunk: a.txt edited (r5, conflicts), n.txt edited (taken over alone), then d/x.txt edited.
	commit(fixture.trunk, "n.txt", "newer\n");
	const std::string picked = uam::strings::Trim(Svn(fixture.trunk, {"info", "--show-item", "revision"}).output);
	commit(fixture.trunk, "d/x.txt", "later\n");
	commit(fixture.branch, "a.txt", "mine\n");
	SvnOk(fixture.branch, {"merge", "--non-interactive", "--record-only", "-c", picked, "^/trunk", "."});
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "one revision taken over"});
	SvnOk(fixture.branch, {"update", "--non-interactive"});

	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/trunk");
	if (!preview.ok) throw TestFailure(preview.error);
	UAM_ASSERT(preview.conflicts && preview.revisions_left && !preview.previewed.empty());
	const uam::VcsMergeResult merged = fixture.Run(Kind::Merge, "/trunk", preview.revision);
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT(merged.conflicts && merged.revisions_left);
	UAM_ASSERT_EQ(merged.conflicted_files, std::vector<std::string>{"a.txt"});

	UAM_ASSERT(uam::VcsCommitService().Resolve(fixture.app, fixture.chat, uam::VcsType::Svn, "a.txt", "working").ok);
	const uam::VcsMergeResult committed = fixture.Run(Kind::Commit, {}, {}, "first part");
	if (!committed.ok) throw TestFailure(committed.error);
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	const uam::VcsMergeResult rest = fixture.MergeTrunk();
	UAM_ASSERT(!rest.conflicts && !rest.revisions_left);
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "x.txt"), std::string("later\n"));
}

/// `branches/team/feature` is a branch root: a folder that only groups branches is not one.
UAM_TEST(SvnMergeAcceptsBranchesGroupedInAFolder)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	SvnOk(fixture.temp.root, {"mkdir", "--non-interactive", "-m", "group", fixture.url + "/branches/team"});
	SvnOk(fixture.temp.root, {"copy", "--non-interactive", "-m", "grouped branch", fixture.url + "/trunk", fixture.url + "/branches/team/deep"});
	const fs::path deep = fixture.temp.root / "deep";
	SvnOk(fixture.temp.root, {"checkout", "--non-interactive", fixture.url + "/branches/team/deep", uam::paths::Utf8PathString(deep)});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	UAM_ASSERT(FileWrite(fixture.trunk / "n.txt", "newer\n"));
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "trunk moves on"});

	fixture.chat.workspace_directory = uam::paths::Utf8PathString(deep / "d");
	UAM_ASSERT(fixture.Run(Kind::Sources).error.find("folder inside /branches/team/deep") != std::string::npos);
	SvnOk(deep, {"update", "--non-interactive"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(deep);
	(void)fixture.MergeTrunk();
	UAM_ASSERT(fixture.Run(Kind::Commit, {}, {}, "sync").ok);
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.trunk);
	const uam::VcsMergeResult sources = fixture.Run(Kind::Sources);
	if (!sources.ok) throw TestFailure(sources.error);
	std::vector<std::string> paths;
	for (const uam::VcsMergeSource& source : sources.sources) paths.push_back(source.path);
	UAM_ASSERT_EQ(paths, (std::vector<std::string>{"/branches/feature", "/branches/team/deep"}));
	UAM_ASSERT(sources.sources[1].reintegrate && sources.sources[1].blocked.empty());
	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/branches/team/deep");
	if (!preview.ok) throw TestFailure(preview.error);
}

/// A branch, its main line, or both can be renamed: they still merge with each other under the names they have now.
UAM_TEST(SvnMergeFollowsRenamedBranchesAndMainLines)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	SvnOk(fixture.temp.root, {"move", "--non-interactive", "-m", "rename branch", fixture.url + "/branches/feature", fixture.url + "/branches/renamed"});
	SvnOk(fixture.branch, {"switch", "--non-interactive", fixture.url + "/branches/renamed"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.trunk);
	const uam::VcsMergeResult branches = fixture.Run(Kind::Sources);
	UAM_ASSERT(branches.ok && branches.sources.size() == 1 && branches.sources[0].path == "/branches/renamed");

	SvnOk(fixture.temp.root, {"move", "--non-interactive", "-m", "rename main line", fixture.url + "/trunk", fixture.url + "/work"});
	SvnOk(fixture.temp.root, {"mkdir", "--non-interactive", "-m", "unrelated", fixture.url + "/other"});
	SvnOk(fixture.temp.root, {"move", "--non-interactive", "-m", "rename main line again", fixture.url + "/work", fixture.url + "/main"});
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.branch);
	const uam::VcsMergeResult sync = fixture.Run(Kind::Sources);
	if (!sync.ok) throw TestFailure(sync.error);
	UAM_ASSERT_EQ(sync.sources.size(), std::size_t{1});
	UAM_ASSERT_EQ(sync.sources[0].path, std::string("/main"));
	UAM_ASSERT(sync.sources[0].blocked.empty() && sync.sources[0].eligible > 0);
	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/main");
	if (!preview.ok) throw TestFailure(preview.error);
	const uam::VcsMergeResult merged = fixture.Run(Kind::Merge, "/main", preview.revision);
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT_EQ(FileText(fixture.branch / "a.txt"), std::string("trunk\n"));
	UAM_ASSERT(fixture.Run(Kind::Commit, {}, {}, "sync").ok);

	SvnRepositoryLayout layout;
	layout.repository = fixture.url;
	layout.trunk = "main";
	layout.branches = "branches";
	fixture.app.settings.svn_repository_layouts = {layout};
	SvnOk(fixture.trunk, {"switch", "--non-interactive", fixture.url + "/main"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.trunk);
	const uam::VcsMergeResult back = fixture.Run(Kind::Preview, "/branches/renamed");
	if (!back.ok) throw TestFailure(back.error);

	// Gone altogether: nothing to merge from, said plainly.
	SvnOk(fixture.temp.root, {"delete", "--non-interactive", "-m", "delete main line", fixture.url + "/main"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.branch);
	const uam::VcsMergeResult gone = fixture.Run(Kind::Sources);
	UAM_ASSERT(gone.ok && gone.sources.size() == 1 && gone.sources[0].blocked.find("was deleted from the repository") != std::string::npos);
}

/// svn refuses to bring a branch back while a folder in it with its own merge record lacks a trunk revision.
UAM_TEST(SvnReintegrateWaitsForFoldersWithTheirOwnMergeRecord)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	(void)fixture.MergeTrunk();
	UAM_ASSERT(fixture.Run(Kind::Commit, {}, {}, "sync").ok);
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	UAM_ASSERT(FileWrite(fixture.trunk / "d" / "x.txt", "trunk again\n"));
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "trunk edits the folder"});
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	const std::string newest = uam::strings::Trim(Svn(fixture.trunk, {"info", "--show-item", "revision"}).output);
	// The root records the revision, but the folder's own record says it does not have it.
	SvnOk(fixture.branch, {"merge", "--non-interactive", "--record-only", "-c", newest, "^/trunk", "."});
	SvnOk(fixture.branch, {"propset", "svn:mergeinfo", "/trunk/d:5", "d"});
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "folder left behind"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.trunk);
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	const uam::VcsMergeResult sources = fixture.Run(Kind::Sources);
	UAM_ASSERT(sources.ok && sources.sources.size() == 1);
	UAM_ASSERT(sources.sources[0].blocked.find("Catch /branches/feature up") != std::string::npos);

	SvnOk(fixture.branch, {"update", "--non-interactive"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.branch);
	(void)fixture.MergeTrunk();
	UAM_ASSERT(fixture.Run(Kind::Commit, {}, {}, "folder caught up").ok);
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.trunk);
	const uam::VcsMergeResult preview = fixture.Run(Kind::Preview, "/branches/feature");
	if (!preview.ok) throw TestFailure(preview.error);
	const uam::VcsMergeResult merged = fixture.Run(Kind::Merge, "/branches/feature", preview.revision);
	if (!merged.ok) throw TestFailure(merged.error);
}

UAM_TEST(SvnMergeRefusesWhatSvnWouldLeaveOut)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	// svn skips an incoming file when an unversioned or ignored one is in its place, exits 0 and records it as merged.
	UAM_ASSERT(FileWrite(fixture.branch / "n.txt", "mine\n"));
	const uam::VcsMergeResult unversioned = fixture.Run(Kind::Preview, "/trunk");
	UAM_ASSERT(!unversioned.ok);
	UAM_ASSERT(unversioned.error.find("'n.txt'") != std::string::npos);
	// Merge repeats the check, for something that appeared after the preview.
	UAM_ASSERT(!fixture.Run(Kind::Merge, "/trunk", "5").ok);
	UAM_ASSERT_EQ(FileText(fixture.branch / "n.txt"), std::string("mine\n"));
	UAM_ASSERT(!uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Svn).merge_in_progress);
	fs::remove(fixture.branch / "n.txt");

	// svn merges into an unversioned folder of the same name, so only a file inside it that is also incoming is in the way. The dry
	// run does not report that one.
	fs::create_directories(fixture.branch / "d");
	UAM_ASSERT(FileWrite(fixture.branch / "d" / "x.txt", "mine too\n"));
	const uam::VcsMergeResult inside = fixture.Run(Kind::Preview, "/trunk");
	UAM_ASSERT(!inside.ok);
	UAM_ASSERT(inside.error.find("'d/x.txt'") != std::string::npos);
	fs::rename(fixture.branch / "d" / "x.txt", fixture.branch / "d" / "other.txt");
	UAM_ASSERT(fixture.MergeTrunk().skipped.empty());
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "x.txt"), std::string("x\n"));
	UAM_ASSERT_EQ(FileText(fixture.branch / "d" / "other.txt"), std::string("mine too\n"));
	UAM_ASSERT(fixture.Run(Kind::Abort).ok);

	// An ignored file is as much in the way, though status does not list it.
	SvnOk(fixture.trunk, {"update", "--non-interactive"});
	UAM_ASSERT(FileWrite(fixture.trunk / "lib.o", "library\n"));
	SvnOk(fixture.trunk, {"add", "--non-interactive", "--no-ignore", "--", "lib.o"});
	SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "ignored name"});
	UAM_ASSERT(FileWrite(fixture.branch / "lib.o", "built here\n"));
	const uam::VcsMergeResult ignored = fixture.Run(Kind::Preview, "/trunk");
	UAM_ASSERT(!ignored.ok);
	UAM_ASSERT(ignored.error.find("'lib.o'") != std::string::npos);
}

UAM_TEST(SvnMergeReportsWhatSvnLeftOutAfterAll)
{
	if (!RealSvnAvailable()) return;
	// The file appears between the last check and the merge itself. svn's sentence is also read from a translated client.
	for (const bool translated : {false, true})
	{
		SvnMergeRepo fixture;
		const uam::VcsCommandRunner svn = [&](const std::vector<std::string>& args, const int timeout_ms)
		{
			if (args.front() == "svnversion") return uam::RunSvnVersion(fixture.branch, {args.begin() + 1, args.end()}, timeout_ms);
			const bool merge = args.front() == "merge" && args[1] != "--dry-run";
			if (merge) UAM_ASSERT(FileWrite(fixture.branch / "n.txt", "just made\n"));
			ProcessExecutionResult result = uam::RunSvn(fixture.branch, args, timeout_ms);
			const std::string sentence = "Skipped 'n.txt'";
			if (const std::size_t at = result.output.find(sentence); merge && translated && at != std::string::npos) result.output.replace(at, sentence.size(), "\xC3\x9C" "bersprungen \xC2\xBBn.txt\xC2\xAB");
			return result;
		};
		uam::VcsMergeRequest request;
		request.kind = uam::VcsMergeRequest::Kind::Merge;
		request.branch = "/trunk";
		request.revision = "5";
		const uam::VcsMergeResult merged = uam::svn_history::Merge(svn, request);
		if (!merged.ok) throw TestFailure(merged.error);
		UAM_ASSERT(merged.skipped == std::vector<std::string>({"n.txt"}));
		UAM_ASSERT_EQ(FileText(fixture.branch / "n.txt"), std::string("just made\n"));
	}
}

UAM_TEST(SvnMergeNeedsItsOwnBranchUpToDate)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	const fs::path other = fixture.temp.root / "other";
	SvnOk(fixture.temp.root, {"checkout", "--non-interactive", fixture.url + "/branches/feature", uam::paths::Utf8PathString(other)});
	const auto commit_elsewhere = [&](const std::string& name)
	{
		UAM_ASSERT(FileWrite(other / name, "from elsewhere\n"));
		SvnOk(other, {"add", "--non-interactive", "--", name});
		SvnOk(other, {"commit", "--non-interactive", "-m", "add " + name});
		SvnOk(other, {"update", "--non-interactive"});
	};
	// The branch moved on in the repository: a merge here could not be committed, so it is not started.
	commit_elsewhere("first.txt");
	const uam::VcsMergeResult behind = fixture.Run(Kind::Preview, "/trunk");
	UAM_ASSERT(!behind.ok);
	UAM_ASSERT(behind.error.find("/branches/feature has newer commits") != std::string::npos);
	UAM_ASSERT(behind.error.find("Update it, then merge") != std::string::npos);
	const uam::VcsCommitService vcs;
	UAM_ASSERT(vcs.Update(fixture.app, fixture.chat, uam::VcsType::Svn).ok);
	fixture.MergeTrunk();

	// Up to date, so there is nothing an update is needed for and it stays refused.
	const uam::VcsUpdateResult refused = vcs.Update(fixture.app, fixture.chat, uam::VcsType::Svn);
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT_EQ(refused.error, std::string("Commit or abort the merge before updating."));

	// The branch moves on while the merge waits: the commit says so, and exactly that update is allowed.
	commit_elsewhere("second.txt");
	const uam::VcsMergeResult out_of_date = fixture.Run(Kind::Commit, {}, {}, "merge");
	UAM_ASSERT(!out_of_date.ok);
	UAM_ASSERT(out_of_date.update_needed);
	const uam::VcsUpdateResult update = vcs.Update(fixture.app, fixture.chat, uam::VcsType::Svn);
	if (!update.ok) throw TestFailure(update.error);
	UAM_ASSERT(fs::exists(fixture.branch / "second.txt"));
	UAM_ASSERT(vcs.Status(fixture.app, fixture.chat, uam::VcsType::Svn).merge_in_progress);
	UAM_ASSERT(!vcs.Update(fixture.app, fixture.chat, uam::VcsType::Svn).ok);
	const uam::VcsMergeResult committed = fixture.Run(Kind::Commit, {}, {}, "merge");
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT(!committed.update_needed);
	UAM_ASSERT(Svn(fixture.branch, {"propget", "svn:mergeinfo", "--", "."}).output.find("/trunk:") != std::string::npos);
}

UAM_TEST(SvnMergeAlreadyCommittedElsewhereIsAbortedNotUpdated)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	const uam::VcsCommitService vcs;
	// Someone else merges the same revisions into the branch and commits first.
	const fs::path other = fixture.temp.root / "other";
	SvnOk(fixture.temp.root, {"checkout", "--non-interactive", fixture.url + "/branches/feature", uam::paths::Utf8PathString(other)});
	SvnOk(other, {"merge", "--non-interactive", "--", "^/trunk", "."});
	// A commit that has nothing to do with it makes this merge record one revision more than theirs.
	SvnOk(fixture.temp.root, {"mkdir", "--non-interactive", "-m", "unrelated", fixture.url + "/branches/unrelated"});
	fixture.MergeTrunk();
	SvnOk(other, {"commit", "--non-interactive", "-m", "the same merge"});

	const uam::VcsMergeResult refused = fixture.Run(Kind::Commit, {}, {}, "merge");
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT(!refused.update_needed);
	UAM_ASSERT(refused.error.find("Abort this merge, then update") != std::string::npos);
	// That update would bury the merge under conflicts with its own files.
	UAM_ASSERT_EQ(vcs.Update(fixture.app, fixture.chat, uam::VcsType::Svn).error, refused.error);
	UAM_ASSERT(vcs.Status(fixture.app, fixture.chat, uam::VcsType::Svn).merge_in_progress);
	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
	if (!aborted.ok) throw TestFailure(aborted.error);
	const uam::VcsUpdateResult update = vcs.Update(fixture.app, fixture.chat, uam::VcsType::Svn);
	if (!update.ok) throw TestFailure(update.error);
	UAM_ASSERT_EQ(fixture.Status(fixture.branch), std::string());
	UAM_ASSERT_EQ(FileText(fixture.branch / "n.txt"), std::string("new\n"));
}

UAM_TEST(SvnMergeWithAConflictOnTheRootFolderIsStillAMerge)
{
	if (!RealSvnAvailable()) return;
	using Kind = uam::VcsMergeRequest::Kind;
	for (const bool abort : {false, true})
	{
		SvnMergeRepo fixture;
		// The same property set differently on trunk's and the branch's root conflicts there, next to the merge tracking.
		SvnOk(fixture.trunk, {"update", "--non-interactive"});
		SvnOk(fixture.trunk, {"propset", "--non-interactive", "svn:ignore", "trunk-build", "."});
		SvnOk(fixture.trunk, {"commit", "--non-interactive", "-m", "ignore on trunk"});
		SvnOk(fixture.branch, {"propset", "--non-interactive", "svn:ignore", "branch-build", "."});
		SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "ignore on branch"});
		SvnOk(fixture.branch, {"update", "--non-interactive"});
		const uam::VcsMergeResult merged = fixture.MergeTrunk();
		UAM_ASSERT(merged.conflicts);
		UAM_ASSERT(merged.conflicted_files == std::vector<std::string>{"."});

		const uam::VcsCommitService vcs;
		UAM_ASSERT(vcs.Status(fixture.app, fixture.chat, uam::VcsType::Svn).merge_in_progress);
		UAM_ASSERT_EQ(vcs.Update(fixture.app, fixture.chat, uam::VcsType::Svn).error, std::string("Commit or abort the merge before updating."));
		const uam::VcsMergeResult conflicted = fixture.Run(Kind::Commit, {}, {}, "merge");
		UAM_ASSERT(!conflicted.ok);
		UAM_ASSERT(conflicted.error.find("Resolve every conflict") != std::string::npos);
		if (abort)
		{
			const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
			if (!aborted.ok) throw TestFailure(aborted.error);
			UAM_ASSERT_EQ(fixture.Status(fixture.branch), std::string());
			UAM_ASSERT_EQ(uam::strings::Trim(Svn(fixture.branch, {"propget", "svn:ignore", "--", "."}).output), std::string("branch-build"));
			continue;
		}
		const uam::VcsResolveResult resolved = vcs.Resolve(fixture.app, fixture.chat, uam::VcsType::Svn, ".", "working");
		if (!resolved.ok) throw TestFailure(resolved.error);
		const uam::VcsMergeResult committed = fixture.Run(Kind::Commit, {}, {}, "merge");
		if (!committed.ok) throw TestFailure(committed.error);
	}
}

UAM_TEST(SvnMergeDoesNotCountExternalsAsLocalChanges)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	using Kind = uam::VcsMergeRequest::Kind;
	SvnOk(fixture.temp.root, {"mkdir", "--non-interactive", "-m", "library", fixture.url + "/library"});
	const fs::path library = fixture.temp.root / "library";
	SvnOk(fixture.temp.root, {"checkout", "--non-interactive", fixture.url + "/library", uam::paths::Utf8PathString(library)});
	UAM_ASSERT(FileWrite(library / "h.txt", "shared\n"));
	SvnOk(library, {"add", "--non-interactive", "--", "h.txt"});
	SvnOk(library, {"commit", "--non-interactive", "-m", "shared file"});
	// From a file, because a Windows command line drops the line break.
	const fs::path externals = fixture.branch.parent_path() / "externals.txt";
	UAM_ASSERT(FileWrite(externals, "^/library ext\n^/library/h.txt h.txt\n"));
	SvnOk(fixture.branch, {"propset", "--non-interactive", "svn:externals", "-F", externals.string(), "."});
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "externals"});
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	UAM_ASSERT(fs::exists(fixture.branch / "ext" / "h.txt"));
	UAM_ASSERT(fs::exists(fixture.branch / "h.txt"));

	const uam::VcsCommitService vcs;
	const auto external = [&](const std::string& path)
	{
		const uam::VcsCommitStatus status = vcs.Status(fixture.app, fixture.chat, uam::VcsType::Svn);
		const auto found = std::ranges::find_if(status.changed_files, [&](const uam::VcsChangedFile& file) { return fs::path(file.path).generic_string() == path; });
		UAM_ASSERT(found != status.changed_files.end());
		return found->external;
	};
	UAM_ASSERT(external("ext"));
	UAM_ASSERT(external("h.txt"));
	UAM_ASSERT(fixture.Run(Kind::Preview, "/trunk").ok);

	// A folder external is a working copy of its own, so an edit inside it is not a change here either.
	UAM_ASSERT(FileWrite(fixture.branch / "ext" / "h.txt", "edited in the library\n"));
	UAM_ASSERT(external("ext/h.txt"));
	UAM_ASSERT(fixture.Run(Kind::Preview, "/trunk").ok);

	// A file external belongs to this working copy, so editing it is a change, named as what it is.
	UAM_ASSERT(FileWrite(fixture.branch / "h.txt", "edited here\n"));
	UAM_ASSERT(!external("h.txt"));
	const uam::VcsMergeResult edited = fixture.Run(Kind::Preview, "/trunk");
	UAM_ASSERT(!edited.ok);
	UAM_ASSERT(edited.error.find("'h.txt' comes from svn:externals") != std::string::npos);
	SvnOk(fixture.branch, {"revert", "--non-interactive", "--", "h.txt"});

	// Reverting would undo an edit made to it during the merge, which is no part of the merge.
	fixture.MergeTrunk();
	UAM_ASSERT(FileWrite(fixture.branch / "h.txt", "edited during the merge\n"));
	const uam::VcsMergeResult refused = fixture.Run(Kind::Abort);
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT(refused.error.find("'h.txt' comes from svn:externals") != std::string::npos);
	UAM_ASSERT_EQ(FileText(fixture.branch / "h.txt"), std::string("edited during the merge\n"));
	SvnOk(fixture.branch, {"revert", "--non-interactive", "--", "h.txt"});
	const uam::VcsMergeResult aborted = fixture.Run(Kind::Abort);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT_EQ(FileText(fixture.branch / "ext" / "h.txt"), std::string("edited in the library\n"));
	UAM_ASSERT(aborted.remaining_files.empty());
}

UAM_TEST(SvnMergeIsRefusedWhereAnExternalIsInItsWay)
{
	if (!RealSvnAvailable()) return;
	SvnMergeRepo fixture;
	SvnOk(fixture.temp.root, {"mkdir", "--non-interactive", "-m", "library", fixture.url + "/library"});
	SvnOk(fixture.branch, {"propset", "--non-interactive", "svn:externals", "^/library d", "."});
	SvnOk(fixture.branch, {"commit", "--non-interactive", "-m", "external folder"});
	SvnOk(fixture.branch, {"update", "--non-interactive"});
	// Trunk adds a folder of that name. svn's dry run shows nothing wrong, but the merge would stop halfway.
	const uam::VcsMergeResult preview = fixture.Run(uam::VcsMergeRequest::Kind::Preview, "/trunk");
	UAM_ASSERT(!preview.ok);
	UAM_ASSERT(preview.error.find("'d'") != std::string::npos);
}
