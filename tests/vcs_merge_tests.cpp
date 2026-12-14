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
	UAM_ASSERT(!uam::DeclaresCapability(uam::VcsProviderFor(uam::VcsType::Svn), uam::vcs::VcsCapability::Merge));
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
