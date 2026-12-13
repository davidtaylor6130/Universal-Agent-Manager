#include "test_harness.h"
#include "app/vcs_commit_service.h"
#include "app/vcs_provider.h"

#include <algorithm>
#include <memory>

using namespace uam_test;

namespace
{
	std::string GitOutput(const fs::path& repo, const std::string& args)
	{
		return uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(uam::paths::Utf8PathString(repo)) + " " + args, 120000).output);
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
	UAM_ASSERT(!uam::DeclaresCapability(uam::VcsProviderFor(uam::VcsType::Svn), uam::vcs::VcsCapability::Merge));
	UAM_ASSERT_EQ(std::string(uam::vcs::VcsCapabilityId(uam::vcs::VcsCapability::Merge)), std::string("merge"));
	const std::string main_before = GitOutput(fixture.repo, "rev-parse HEAD");
	const std::string feature = GitOutput(fixture.repo, "rev-parse feature");

	// `feature` could fast-forward `main`; the merge still records a merge commit with both parents.
	const uam::VcsMergeResult merged = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature");
	UAM_ASSERT(merged.ok);
	UAM_ASSERT(!merged.conflicts);
	UAM_ASSERT(!merged.revision.empty());
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD^1"), main_before);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD^2"), feature);
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "symbolic-ref --short HEAD"), std::string("main"));
	UAM_ASSERT_EQ(FileText(fixture.repo / "shared.txt"), std::string("feature\n"));

	// Merging the current branch, an unknown branch or an option-like name is refused before git merge runs.
	UAM_ASSERT(!uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "main").ok);
	UAM_ASSERT(!uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "missing").ok);
	UAM_ASSERT(!uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "--abort").ok);

	// A detached HEAD has no branch to merge into.
	UAM_ASSERT(RunGitForTest(fixture.repo, "checkout --detach"));
	const uam::VcsMergeResult detached = uam::VcsCommitService().Merge(fixture.app, fixture.chat, uam::VcsType::Git, "feature");
	UAM_ASSERT(!detached.ok);
	UAM_ASSERT(detached.error.find("detached") != std::string::npos);

	// SVN does not declare Merge yet, so the service refuses it without running anything.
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

	const uam::VcsMergeResult aborted = uam::VcsCommitService().AbortMerge(fixture.app, fixture.chat, uam::VcsType::Git);
	UAM_ASSERT(aborted.ok);
	UAM_ASSERT(!RunGitForTest(fixture.repo, "rev-parse --quiet --verify MERGE_HEAD"));
	UAM_ASSERT_EQ(GitOutput(fixture.repo, "rev-parse HEAD"), main_before);
	UAM_ASSERT_EQ(FileText(fixture.repo / "shared.txt"), std::string("main\n"));
	UAM_ASSERT(GitOutput(fixture.repo, "status --porcelain=v1 --untracked-files=no").empty());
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
