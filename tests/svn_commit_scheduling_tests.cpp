#include "test_harness.h"
#include "app/svn_git_mirror_service.h"
#include "app/svn_history.h"
#include "common/security/command_safety.h"
#include "common/security/read_only_command.h"

using namespace uam_test;

#ifndef _WIN32
namespace
{
	struct SvnSchedulingFixture
	{
		TempDir temporary{"uam-svn-scheduling"};
		fs::path workspace = temporary.root / "checkout with spaces";
		fs::path commands = temporary.root / "commands";
		uam::AppState app;
		ChatSession chat;
		std::unique_ptr<ScopedEnvVar> path;

		SvnSchedulingFixture()
		{
			fs::create_directories(workspace / ".svn");
			chat.workspace_directory = workspace.string();
			app.settings.svn_enabled = true;
			app.settings.git_enabled = false;
			const fs::path shim = temporary.root / "svn";
			const std::string script = "#!/bin/sh\n"
				"printf '%s\\n' \"$*\" >> " + ShellQuoteForTest(commands.string()) + "\n"
				"printf '\"%s\" ' \"$@\" >> " + ShellQuoteForTest((temporary.root / "argv").string()) + "\n"
				"printf '\\n' >> " + ShellQuoteForTest((temporary.root / "argv").string()) + "\n"
				"case \"$1\" in\n"
				"info) printf '1\\n';;\n"
				// Like real svn, a query echoes paths in the form of its target (absolute targets print absolute paths).
				"status) for arg do target=\"$arg\"; done; cat " + ShellQuoteForTest((temporary.root / "noise").string()) + "; if test \"$target\" = .; then cat " + ShellQuoteForTest((temporary.root / "rows").string()) + "; else printf '?       %s/new.txt\\n!       %s/missing.txt\\n' \"$target\" \"$target\"; fi;;\n"
				"add|delete) test ! -f " + ShellQuoteForTest((temporary.root / "fail").string()) + ";;\n"
				"commit) test ! -f " + ShellQuoteForTest((temporary.root / "fail-commit").string()) + " || exit 1; test ! -f " + ShellQuoteForTest((temporary.root / "retained").string()) + " || exit 0; grep -q '^add ' " + ShellQuoteForTest(commands.string()) + " && grep -q '^delete ' " + ShellQuoteForTest(commands.string()) + ";;\n"
				"diff) :;;\n"
				"*) exit 1;;\nesac\n";
			UAM_ASSERT(uam::io::WriteTextFile(shim, script));
			fs::permissions(shim, fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write);
			path = std::make_unique<ScopedEnvVar>("PATH", temporary.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or(""));
			UAM_ASSERT(uam::io::WriteTextFile(workspace / "new.txt", "selected\n"));
			SetRows("?       new.txt\n!       missing.txt\n");
			// Changelist, external and tree-conflict lines that real `svn status` interleaves with file rows.
			UAM_ASSERT(uam::io::WriteTextFile(temporary.root / "noise", "\n--- Changelist 'review':\nX       vendor\n\nPerforming status on external item at 'vendor':\n      >   local file edit, incoming file delete or move upon update\nSummary of conflicts:\n  Tree conflicts: 1\n"));
		}

		/// The changed rows `svn status` lists for the whole workspace.
		void SetRows(const std::string& rows) const { UAM_ASSERT(uam::io::WriteTextFile(temporary.root / "rows", rows)); }

		std::vector<std::vector<std::string>> Calls(const std::string& action) const
		{
			std::vector<std::vector<std::string>> calls;
			std::istringstream lines(uam::io::ReadTextFile(temporary.root / "argv"));
			std::string line;
			while (std::getline(lines, line))
			{
				std::vector<std::string> argv = uam::command_line::SplitWords(line);
				if (!argv.empty() && argv.front() == action) calls.push_back(std::move(argv));
			}
			return calls;
		}
	};
}

UAM_TEST(SvnExplicitCommitSchedulesSelectedAddedAndMissingPaths)
{
	SvnSchedulingFixture fixture;
	const uam::VcsCommitResult result = uam::VcsCommitService().Commit(fixture.app, fixture.chat, uam::VcsType::Svn, "private fixture", {"new.txt", "missing.txt"});
	UAM_ASSERT(result.ok);
	const std::string commands = uam::io::ReadTextFile(fixture.commands);
	// A selected new item is added with its contents (for a file this equals empty depth).
	UAM_ASSERT(commands.find("add --non-interactive --depth infinity -- new.txt@") != std::string::npos);
	UAM_ASSERT(commands.find("delete --non-interactive --keep-local -- ") != std::string::npos);
	UAM_ASSERT(commands.find("commit --non-interactive --depth empty ") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.workspace / "new.txt"), "selected\n");
}

UAM_TEST(SvnExplicitCommitRefusesEscapingSelectionBeforeScheduling)
{
	SvnSchedulingFixture fixture;
	const uam::VcsCommitResult result = uam::VcsCommitService().Commit(fixture.app, fixture.chat, uam::VcsType::Svn, "private fixture", {"../outside.txt"});
	UAM_ASSERT(!result.ok);
	const std::string commands = uam::io::ReadTextFile(fixture.commands);
	UAM_ASSERT(commands.find("\nadd ") == std::string::npos);
	UAM_ASSERT(commands.find("\ncommit ") == std::string::npos);
}

UAM_TEST(SvnSchedulingFailureRetainsFilesAndNeverPublishes)
{
	SvnSchedulingFixture fixture;
	UAM_ASSERT(uam::io::WriteTextFile(fixture.temporary.root / "fail", "fail\n"));
	const uam::VcsCommitResult result = uam::VcsCommitService().Commit(fixture.app, fixture.chat, uam::VcsType::Svn, "private fixture", {"new.txt"});
	UAM_ASSERT(!result.ok);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.workspace / "new.txt"), "selected\n");
	UAM_ASSERT(uam::io::ReadTextFile(fixture.commands).find("\ncommit ") == std::string::npos);
}
UAM_TEST(SvnNestedPegNamedAdditionSchedulesOnlyShallowParents)
{
	SvnSchedulingFixture fixture;
	fs::create_directories(fixture.workspace / "nested");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.workspace / "nested" / "name@.txt", "nested selected\n"));
	UAM_ASSERT(uam::io::WriteTextFile(fixture.workspace / "nested" / "unselected.txt", "retain\n"));
	fixture.SetRows("?       nested\n");
	(void)uam::VcsCommitService().Commit(fixture.app, fixture.chat, uam::VcsType::Svn, "private fixture", {"nested/name@.txt"});
	const std::string commands = uam::io::ReadTextFile(fixture.commands);
	UAM_ASSERT(commands.find("name@.txt@") != std::string::npos);
	bool parent_added = false;
	bool leaf_added = false;
	for (const std::vector<std::string>& argv : fixture.Calls("add"))
	{
		UAM_ASSERT_EQ(argv.size(), 6U);
		UAM_ASSERT_EQ(argv[4], "--");
		// Workspace-relative peg targets; only the selected leaf brings its own contents.
		parent_added = parent_added || (argv.back() == "nested@" && argv[3] == "empty");
		leaf_added = leaf_added || (argv.back() == "nested/name@.txt@" && argv[3] == "infinity");
	}
	UAM_ASSERT(parent_added);
	UAM_ASSERT(leaf_added);
	UAM_ASSERT(commands.find("unselected.txt") == std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.workspace / "nested" / "unselected.txt"), "retain\n");
}

UAM_TEST(SvnPublicationFailureNeverRevertsOrRetriesLocalScheduling)
{
	SvnSchedulingFixture fixture;
	UAM_ASSERT(uam::io::WriteTextFile(fixture.temporary.root / "fail-commit", "fail\n"));
	const uam::VcsCommitResult result = uam::VcsCommitService().Commit(fixture.app, fixture.chat, uam::VcsType::Svn, "private fixture", {"new.txt", "missing.txt"});
	UAM_ASSERT(!result.ok);
	const std::string commands = uam::io::ReadTextFile(fixture.commands);
	const std::size_t commit = commands.find("\ncommit ");
	UAM_ASSERT(commit != std::string::npos);
	UAM_ASSERT(commands.find("\ncommit ", commit + 1) == std::string::npos);
	UAM_ASSERT(commands.find("revert") == std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.workspace / "new.txt"), "selected\n");
}
UAM_TEST(SvnRetainedSchedulingRetryIncludesAddedParentWithoutUnselectedChildren)
{
	SvnSchedulingFixture fixture;
	fs::create_directories(fixture.workspace / "nested");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.workspace / "nested" / "name@.txt", "selected\n"));
	UAM_ASSERT(uam::io::WriteTextFile(fixture.workspace / "nested" / "unselected.txt", "retain\n"));
	UAM_ASSERT(uam::io::WriteTextFile(fixture.temporary.root / "fail-commit", "fail\n"));
	fixture.SetRows("?       nested\n!       missing.txt\n");
	UAM_ASSERT(!uam::VcsCommitService().Commit(fixture.app, fixture.chat, uam::VcsType::Svn, "first attempt", {"nested/name@.txt", "missing.txt"}).ok);
	fixture.SetRows("A       nested\nA       nested/name@.txt\nD       missing.txt\n");
	fs::remove(fixture.temporary.root / "fail-commit");
	UAM_ASSERT(uam::io::WriteTextFile(fixture.temporary.root / "retained", "scheduled\n"));
	UAM_ASSERT(uam::io::WriteTextFile(fixture.commands, ""));
	const uam::VcsCommitResult retry = uam::VcsCommitService().Commit(fixture.app, fixture.chat, uam::VcsType::Svn, "explicit retry", {"nested/name@.txt"});
	UAM_ASSERT(retry.ok);
	const std::string commands = uam::io::ReadTextFile(fixture.commands);
	const std::size_t commit = commands.find("commit --non-interactive --depth empty ");
	UAM_ASSERT(commit != std::string::npos);
	const std::string publication = commands.substr(commit);
	UAM_ASSERT(publication.find(" nested@ ") != std::string::npos);
	UAM_ASSERT(publication.find("name@.txt@") != std::string::npos);
	UAM_ASSERT(commands.find("add ") == std::string::npos);
	UAM_ASSERT(commands.find("unselected.txt") == std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(fixture.workspace / "nested" / "unselected.txt"), "retain\n");
}
#endif

#ifndef _WIN32
UAM_TEST(SvnPanelStatusPathsCommitWhenSvnEchoesAbsoluteTargets)
{
	// Regression: `svn status <absolute workspace>` printed absolute rows that the commit then rejected.
	SvnSchedulingFixture fixture;
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(fixture.app, fixture.chat, uam::VcsType::Svn, false);
	UAM_ASSERT(status.error.empty());
	UAM_ASSERT_EQ(status.changed_files.size(), 3U);
	std::vector<std::string> selected;
	for (const uam::VcsChangedFile& file : status.changed_files)
		if (file.status != "X") selected.push_back(file.path);
	UAM_ASSERT_EQ(selected.size(), 2U);
	UAM_ASSERT_EQ(selected[0], "new.txt");
	UAM_ASSERT_EQ(selected[1], "missing.txt");
	const uam::VcsCommitResult result = uam::VcsCommitService().Commit(fixture.app, fixture.chat, uam::VcsType::Svn, "private fixture", selected);
	UAM_ASSERT(result.ok);
	for (const std::vector<std::string>& argv : fixture.Calls("status"))
		UAM_ASSERT(!uam::paths::PathFromUtf8(argv.back()).is_absolute());
}
#endif

UAM_TEST(SvnStatusParserAcceptsOnlyValidStatusRows)
{
	const std::string output =
	    "M       plain.txt\n"
	    " M      props-only\n"
	    "A  +    copied.txt\n"
	    "      C tree.txt\n"
	    "      >   local file edit, incoming file delete or move upon update\n"
	    "     K  lock-only.txt\n"
	    "M    K  locked-edit.txt\n"
	    "\n--- Changelist 'review':\n"
	    "M       in-list.txt\n"
	    "    S   switched\n"
	    "    SK  switched-locked.txt\n"
	    "M   S   switched-edit.txt\n"
	    "D       old\n"
	    "        > moved to /workspace/root/new\n"
	    "A  +    new\n"
	    "        > moved from /workspace/root/old\n"
	    "R  +    left\n"
	    "        > swapped places with right\n"
	    "X       vendor\n"
	    "    X   shared.h\n"
	    "M   X   shared-edit.h\n"
	    "\nPerforming status on external item at 'vendor':\n"
	    "M       vendor/lib.c\n"
	    "Summary of conflicts:\n"
	    "  Tree conflicts: 1\n"
	    "svn: warning: W155010: The node 'private' was not found.\n"
	    "?       caf\xC3\xA9 name.txt\r\n"
	    "?       /workspace/root/absolute.txt\n";
	const std::vector<uam::VcsChangedFile> files = uam::ParseSvnStatusOutput(output, "/workspace/root");
	const std::vector<std::pair<std::string, std::string>> expected = {
	    {"plain.txt", "M"}, {"props-only", " M"}, {"copied.txt", "A  +"}, {"tree.txt", "      C"}, {"locked-edit.txt", "M    K"}, {"in-list.txt", "M"},
	    {"switched-edit.txt", "M   S"}, {"old", "D"}, {"new", "A  +"}, {"left", "R  +"},
	    {"vendor", "X"}, {"shared.h", "    X"}, {"shared-edit.h", "M   X"}, {"vendor/lib.c", "M"}, {"caf\xC3\xA9 name.txt", "?"}, {"absolute.txt", "?"}};
	UAM_ASSERT_EQ(files.size(), expected.size());
	for (std::size_t index = 0; index < expected.size(); ++index)
	{
		UAM_ASSERT_EQ(files[index].path, expected[index].first);
		UAM_ASSERT_EQ(files[index].status, expected[index].second);
		// Unchanged externals and everything inside an external folder are no change here; an edited file external is.
		UAM_ASSERT_EQ(files[index].external, files[index].path == "vendor" || files[index].path == "shared.h" || files[index].path == "vendor/lib.c");
	}
	const auto row = [&](const std::string& path) { return *std::ranges::find(files, path, &uam::VcsChangedFile::path); };
	UAM_ASSERT_EQ(row("old").moved_to, "new");
	UAM_ASSERT(row("old").moved_from.empty());
	UAM_ASSERT_EQ(row("new").moved_from, "old");
	UAM_ASSERT_EQ(row("left").moved_from, "right");
	UAM_ASSERT_EQ(row("left").moved_to, "right");
	UAM_ASSERT(row("tree.txt").moved_from.empty() && row("tree.txt").moved_to.empty());
}

UAM_TEST(SvnRemoteSchedulingUsesPegTargetsEmptyDepthAndFolderContents)
{
	std::vector<std::vector<std::string>> calls;
	const auto svn = [&](const std::vector<std::string>& args)
	{
		calls.push_back(args);
		ProcessExecutionResult result;
		result.ok = true;
		result.exit_code = 0;
		const bool scheduled = std::ranges::any_of(calls, [](const std::vector<std::string>& call) { return call.front() == "add"; });
		if (args[0] == "status") result.output = std::string("M       -dash.txt\nM       a@b.txt\n!       gone.txt\nA       other\n") + (scheduled ? "A       dir\nA       dir/f.txt\n" : "?       dir\n");
		return result;
	};
	const auto find = [&](const std::string& action)
	{
		const auto found = std::ranges::find_if(calls, [&](const std::vector<std::string>& call) { return call.front() == action; });
		return found == calls.end() ? std::vector<std::string>{} : *found;
	};
	std::string error;
	UAM_ASSERT(uam::VcsCommitService::CommitSvnSelectionForTests(svn, "-message", {"dir", "gone.txt", "-dash.txt", "a@b.txt"}, error));
	UAM_ASSERT_EQ(find("add"), (std::vector<std::string>{"add", "--non-interactive", "--depth", "infinity", "--", "dir@"}));
	UAM_ASSERT_EQ(find("delete"), (std::vector<std::string>{"delete", "--non-interactive", "--keep-local", "--", "gone.txt@"}));
	UAM_ASSERT_EQ(find("commit"), (std::vector<std::string>{"commit", "--non-interactive", "--depth", "empty", "--force-log", "-m", "-message", "--",
	                                                       "-dash.txt@", "a@b.txt@", "dir@", "gone.txt@", "dir/f.txt@"}));

	// Escaping and no longer changed selections are refused before any scheduling.
	for (const std::vector<std::string>& selection : std::vector<std::vector<std::string>>{{"clean.txt"}, {"../outside.txt"}, {"/absolute.txt"}, {"dir/.svn/entries"}})
	{
		calls.clear();
		UAM_ASSERT(!uam::VcsCommitService::CommitSvnSelectionForTests(svn, "message", selection, error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT(find("add").empty() && find("delete").empty() && find("commit").empty());
	}
}

UAM_TEST(SvnLineStatsFallBackToEachFileAndOlderPegSpelling)
{
	// A failed workspace diff still counts each file; an older client that needs the peg '@' still diffs '@' names.
	std::vector<std::vector<std::string>> calls;
	const auto svn = [&](const std::vector<std::string>& args)
	{
		calls.push_back(args);
		ProcessExecutionResult result;
		result.ok = true;
		const std::string& target = args.back();
		result.exit_code = target == "edit.txt" || target == "a@1.txt@" || target == "a@1.txt" ? 0 : 1;
		if (target == "edit.txt") result.output = "Index: edit.txt\n--- edit.txt\n+++ edit.txt\n@@ -1 +1,2 @@\n-old\n+new\n+more\n";
		else if (target == "a@1.txt@") result.output = "Index: a@1.txt\n--- a@1.txt\n+++ a@1.txt\n@@ -1,2 +1 @@\n-x\n-y\n+z\n";
		// An older client reads the unescaped name as a peg revision of another path and succeeds with the wrong diff.
		else if (target == "a@1.txt") result.output = "Index: a\n--- a\n+++ a\n@@ -1 +1,9 @@\n+wrong\n";
		else if (target == "huge.txt") { result.ok = false; result.output_truncated = true; }
		else if (target == "image.bin") { result.exit_code = 0; result.output = "Index: image.bin\nCannot display: file marked as a binary type.\n"; }
		else if (target == "after.txt" || target == "late.txt" || target == "b@2.txt") { result.exit_code = 0; result.output = "Index: " + target + "\n@@ -0,0 +1 @@\n+x\n"; }
		// SVN 1.15 rejects the peg spelling; the plain retry is accepted only when it diffed that path.
		else if (target == "b@2.txt@" || target == "c@3.txt@") result.error = "svn: E155010: The node '" + target + "' was not found.";
		else if (target == "c@3.txt") { result.exit_code = 0; result.output = "Index: c\n@@ -0,0 +1 @@\n+wrong\n"; }
		return result;
	};
	// A file whose own diff exceeds the capture limit keeps 0/0 without stopping later rows; any other failure stops them.
	std::vector<uam::VcsChangedFile> files = {{"edit.txt", "M", true}, {"a@1.txt", "M", true}, {"new.txt", "?", true}, {"huge.txt", "M", true},
	                                          {"image.bin", "M", true}, {"after.txt", "M", true}, {"b@2.txt", "M", true}, {"c@3.txt", "M", true}, {"late.txt", "M", true}};
	uam::VcsCommitService::ApplySvnLineStatsForTests(svn, files);
	UAM_ASSERT_EQ(files[0].additions, 2);
	UAM_ASSERT_EQ(files[0].deletions, 1);
	UAM_ASSERT_EQ(files[1].additions, 1);
	UAM_ASSERT_EQ(files[1].deletions, 2);
	UAM_ASSERT_EQ(files[2].additions, 0);
	UAM_ASSERT_EQ(files[3].additions, 0);
	UAM_ASSERT(files[4].binary);
	UAM_ASSERT_EQ(files[5].additions, 1);
	UAM_ASSERT_EQ(files[6].additions, 1);
	UAM_ASSERT_EQ(files[7].additions, 0);
	UAM_ASSERT_EQ(files[8].additions, 0);
	for (const std::vector<std::string>& call : calls)
		UAM_ASSERT(call.back() != "new.txt" && call.back() != "new.txt@");

	// A successful workspace diff never spawns per-file diffs, even for a sectionless scheduled folder.
	calls.clear();
	const auto workspace = [&](const std::vector<std::string>& args)
	{
		calls.push_back(args);
		ProcessExecutionResult result;
		result.ok = true;
		result.exit_code = 0;
		if (args.back() == ".") result.output = "Index: dir/f.txt\n@@ -0,0 +1 @@\n+x\n";
		return result;
	};
	std::vector<uam::VcsChangedFile> scheduled = {{"dir", "A", true}, {"dir/f.txt", "A", true}};
	uam::VcsCommitService::ApplySvnLineStatsForTests(workspace, scheduled);
	UAM_ASSERT_EQ(calls.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(scheduled[0].additions, 0);
	UAM_ASSERT_EQ(scheduled[1].additions, 1);
}

UAM_TEST(SvnLineCountsIncludeChangedLinesThatLookLikeFileHeaders)
{
	const auto svn = [](const std::vector<std::string>&)
	{
		ProcessExecutionResult result;
		result.ok = true;
		result.exit_code = 0;
		// A removed SQL comment `-- old` prints as `--- old`, and an added `++ i` as `+++ i`.
		result.output = "Index: a.sql\n===\n--- a.sql\t(revision 1)\n+++ a.sql\t(working copy)\n@@ -1,2 +1,2 @@\n--- old\n-x\n+++ i\n+y\n"
		                "Index: b.txt\n===\n--- b.txt\n+++ b.txt\n\nProperty changes on: b.txt\n___\nAdded: svn:keywords\n## -0,0 +1 ##\n+Id\n";
		return result;
	};
	std::vector<uam::VcsChangedFile> files = {{"a.sql", "M", true}, {"b.txt", " M", true}};
	uam::VcsCommitService::ApplySvnLineStatsForTests(svn, files);
	UAM_ASSERT_EQ(files[0].additions, 2);
	UAM_ASSERT_EQ(files[0].deletions, 2);
	UAM_ASSERT_EQ(files[1].additions, 1);
	UAM_ASSERT_EQ(files[1].deletions, 0);
}

UAM_TEST(SvnReadOnlyCommandsAvoidPromptsWithoutAllowingWritesOrDiffHelpers)
{
	using uam::command_safety::RiskLevel;
	const uam::command_safety::ReadScope scope{.workspace = fs::temp_directory_path() / "uam-svn-read-scope", .resolve_executables = false};
	const auto ClassifyCommand = [&](std::string_view command) { return uam::command_safety::ClassifyCommand(command, scope); };
	for (const std::string_view command : {"svn status", "svn st -u", "svn info --show-item url", "svn log -l 5 -v", "svn ls -R",
	         "svn cat -r 3 README.md", "svn blame README.md", "svn propget svn:ignore .", "svn proplist -v .", "svn diff --internal-diff -r 3 -- README.md"})
	{
		UAM_ASSERT(uam::command_safety::IsReadOnlyCommand(command, scope));
		UAM_ASSERT_EQ(ClassifyCommand(command), RiskLevel::Allowed);
	}
	for (const std::string_view command : {"svn", "svn diff", "svn diff --diff-cmd writer --internal-diff", "svn log --diff", "svn commit -m change",
	         "svn update", "svn revert -R .", "svn propset svn:ignore x .", "svn cleanup", "svn status --config-option config:helpers:diff-cmd=writer",
	         "svn diff -- notes--internal-diff.txt", "svn diff x--internal-diff", "svn diff -- --internal-diff"})
	{
		UAM_ASSERT(!uam::command_safety::IsReadOnlyCommand(command, scope));
		UAM_ASSERT_EQ(ClassifyCommand(command), RiskLevel::WarnHigh);
	}
}

UAM_TEST(NearestVcsRootKindsAndProbeStopAreHonoured)
{
	TempDir temp("uam-vcs-root-kinds");
	const fs::path git = temp.root / "git";
	const fs::path svn = git / "svn";
	const fs::path source = svn / "src";
	fs::create_directories(git / ".git");
	fs::create_directories(svn / ".svn");
	fs::create_directories(source);

	const uam::paths::NearestVcsRoot nearest = uam::paths::FindNearestVcsRoot(source);
	UAM_ASSERT(nearest.svn && !nearest.git);
	UAM_ASSERT_EQ(nearest.root, svn);

	const uam::paths::NearestVcsRoot git_only = uam::paths::FindNearestVcsRoot(source, uam::paths::VcsRootKinds::GitOnly);
	UAM_ASSERT(git_only.git && git_only.svn);
	UAM_ASSERT_EQ(git_only.root, git);

	const uam::paths::NearestVcsRoot no_git = uam::paths::FindNearestVcsRoot(temp.root / "absent", uam::paths::VcsRootKinds::GitOnly);
	UAM_ASSERT(!no_git.git && !no_git.svn && !no_git.stop && no_git.root.empty());

	int probes = 0;
	const uam::paths::NearestVcsRoot stopped = uam::paths::FindNearestVcsRoot(source, uam::paths::VcsRootKinds::GitOnly, [&](const fs::path&)
	{
		++probes;
		uam::paths::VcsMarkers markers;
		markers.stop = probes == 2;
		return markers;
	});
	UAM_ASSERT(stopped.stop && !stopped.git && stopped.root.empty());
	UAM_ASSERT_EQ(probes, 2);
}

UAM_TEST(NearestVcsRootLabelsGitNestedInsideSvnCheckoutAsGit)
{
	TempDir temp("uam-nearest-vcs-root");
	const fs::path outer = temp.root / "outer";
	const fs::path inner = outer / "inner";
	fs::create_directories(outer / ".svn");
	fs::create_directories(inner / ".git");
	fs::create_directories(inner / "src");
	fs::create_directories(outer / "plain");
	const uam::paths::NearestVcsRoot nested = uam::paths::FindNearestVcsRoot(inner / "src");
	UAM_ASSERT(nested.git && !nested.svn);
	UAM_ASSERT_EQ(nested.root, inner);
	const uam::paths::NearestVcsRoot svn = uam::paths::FindNearestVcsRoot(outer / "plain");
	UAM_ASSERT(svn.svn && !svn.git);
	UAM_ASSERT_EQ(svn.root, outer);

	uam::AppState app;
	app.settings.git_enabled = false;
	app.settings.svn_enabled = true;
	ChatSession chat;
	chat.workspace_directory = inner.string();
	UAM_ASSERT(!uam::VcsCommitService().Status(app, chat, uam::VcsType::Svn, false).available);
	std::vector<uam::GitChatBranch> branches;
	bool is_svn = true;
	std::string error;
	(void)uam::GitWorktreeService().ListChatBranches(app, chat, branches, is_svn, error);
	UAM_ASSERT(!is_svn);
	chat.workspace_directory = (outer / "plain").string();
	(void)uam::GitWorktreeService().ListChatBranches(app, chat, branches, is_svn, error);
	UAM_ASSERT(is_svn);
}

UAM_TEST(SvnCommitHoldsWorkspaceLeaseAndChatOperationGuard)
{
	const fs::path source_root = fs::path(__FILE__).parent_path().parent_path();
	const std::string source = ReadFile(source_root / "src/cef/vcs_handlers.cpp");
	const std::size_t begin = source.find("void UamQueryHandler::HandleCommitVcsChanges");
	UAM_ASSERT(begin != std::string::npos);
	const std::string body = source.substr(begin, source.find("void UamQueryHandler::", begin + 1) - begin);
	const std::size_t lease = body.find("worktree_retention_gate.TryAcquireMutation()");
	const std::size_t guard = body.find("worktree_operation_chat_ids.insert(chat_id)");
	UAM_ASSERT(lease != std::string::npos && guard != std::string::npos);
	UAM_ASSERT(lease < body.find("RunAsyncCefQuery") && guard < body.find("RunAsyncCefQuery"));
	UAM_ASSERT(body.find("files, lease, remote_vcs_lease]") != std::string::npos);
	UAM_ASSERT(body.find("live_app->worktree_operation_chat_ids.erase(chat_id)") != std::string::npos);
}

#ifndef _WIN32
namespace
{
	struct RealSvnCheckout
	{
		TempDir temporary{"uam-real-svn"};
		fs::path repository = temporary.root / "repository";
		fs::path workspace = temporary.root / "checkout";
		std::string url;
		uam::AppState app;
		ChatSession chat;
		bool ready = false;

		RealSvnCheckout()
		{
			if (!RealSvnAvailable()) return;
			UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
			url = "file://" + uam::paths::Utf8PathString(repository);
			UAM_ASSERT(Svn(temporary.root, {"checkout", url, "checkout"}));
			chat.workspace_directory = workspace.string();
			app.settings.svn_enabled = true;
			app.settings.git_enabled = false;
			ready = true;
		}

		bool Svn(const fs::path& cwd, std::vector<std::string> args) const
		{
			args.insert(args.begin() + 1, "--non-interactive");
			const ProcessExecutionResult result = uam::RunSvn(cwd, args);
			return result.ok && result.exit_code == 0;
		}

		bool Svn(std::vector<std::string> args) const { return Svn(workspace, std::move(args)); }

		std::set<std::string> ChangedPaths() const
		{
			std::set<std::string> paths;
			const uam::VcsCommitStatus status = uam::VcsCommitService().Status(app, chat, uam::VcsType::Svn, false);
			UAM_ASSERT(status.error.empty());
			for (const uam::VcsChangedFile& file : status.changed_files) paths.insert(file.path);
			return paths;
		}
	};
}

UAM_TEST(SvnRealLocalCommitPublishesSelectedChangesWithUtf8Paths)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	// A GUI launch can inherit the C locale; svn must still exchange UTF-8 paths with UAM.
	ScopedEnvVar locale("LC_ALL", "C");
	ScopedEnvVar language("LANG", "C");
	const std::string cafe = "caf\xC3\xA9.txt";
	for (const std::string& name : {std::string("tracked.txt"), std::string("-dash.txt"), std::string("at@name.txt"), cafe, std::string("doomed.txt"), std::string("unselected.txt")})
		UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / uam::paths::PathFromUtf8(name), "v1\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "tracked.txt", "-dash.txt", "at@name.txt@", cafe, "doomed.txt", "unselected.txt"}));
	UAM_ASSERT(svn.Svn({"propset", "svn:global-ignores", "*.log", "."}));
	UAM_ASSERT(svn.Svn({"commit", "-m", "baseline"}));
	for (const std::string& name : {std::string("tracked.txt"), std::string("-dash.txt"), std::string("at@name.txt"), cafe, std::string("unselected.txt")})
		UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / uam::paths::PathFromUtf8(name), "v2\n"));
	fs::remove(svn.workspace / "doomed.txt");
	fs::create_directories(svn.workspace / "newdir" / "sub");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "newdir" / "a.txt", "new\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "newdir" / "sub" / "b.txt", "new\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "newdir" / "skip.log", "ignored\n"));
	UAM_ASSERT(svn.Svn({"changelist", "review", "tracked.txt"}));

	const std::set<std::string> changed = svn.ChangedPaths();
	UAM_ASSERT_EQ(changed, (std::set<std::string>{"tracked.txt", "-dash.txt", "at@name.txt", cafe, "doomed.txt", "unselected.txt", "newdir"}));
	std::vector<std::string> selected;
	for (const std::string& path : changed)
		if (path != "unselected.txt") selected.push_back(path);
	const uam::VcsCommitResult result = uam::VcsCommitService().Commit(svn.app, svn.chat, uam::VcsType::Svn, "Publish selection\nwith 50% detail", selected);
	if (!result.ok) std::fprintf(stderr, "commit: %s\n", result.error.c_str());
	UAM_ASSERT(result.ok);
	UAM_ASSERT_EQ(svn.ChangedPaths(), (std::set<std::string>{"unselected.txt"}));
	const ProcessExecutionResult listed = uam::RunSvn(svn.workspace, {"list", "--non-interactive", "-R", "--", svn.url});
	UAM_ASSERT(listed.output.find("newdir/sub/b.txt") != std::string::npos);
	UAM_ASSERT(listed.output.find("newdir/a.txt") != std::string::npos);
	UAM_ASSERT(listed.output.find("skip.log") == std::string::npos);
	UAM_ASSERT(listed.output.find("doomed.txt") == std::string::npos);
	UAM_ASSERT(listed.output.find(cafe) != std::string::npos);
	const ProcessExecutionResult log = uam::RunSvn(svn.workspace, {"log", "--non-interactive", "-l", "1", "--", svn.url});
	UAM_ASSERT(log.output.find("Publish selection\nwith 50% detail") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(svn.workspace / "unselected.txt"), "v2\n");
}

UAM_TEST(SvnRealChatChangesCountAndOpenTrackedAndNewFiles)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	for (const std::string name : {"tracked.txt", "at@name.txt"})
		UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / name, "one\ntwo\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "image.bin", std::string("a\0b", 3)));
	UAM_ASSERT(svn.Svn({"add", "--", "tracked.txt", "at@name.txt@", "image.bin"}));
	UAM_ASSERT(svn.Svn({"commit", "-m", "baseline"}));
	// "Changes from this chat" needs the chat's baseline (#310); without one it reports the baseline unavailable rather
	// than listing the working copy. Record it here, so the edits below are the chat's.
	svn.app.data_root = svn.temporary.root / "data";
	svn.chat.id = "svn-real-chat-changes";
	std::string baseline_error;
	if (!uam::VcsCommitService().CaptureChatBaseline(svn.app, svn.chat, &baseline_error)) std::fprintf(stderr, "baseline: %s\n", baseline_error.c_str());
	UAM_ASSERT(baseline_error.empty());
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "image.bin", std::string("c\0d", 3)));
	fs::create_directories(svn.workspace / "added");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "added" / "f.txt", "x\ny\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "added"}));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "tracked.txt", "one\nchanged\nthree\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "at@name.txt", "one\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "new.txt", "a\nb\nc"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "bin.dat", std::string("x\0y", 3)));
	fs::create_directories(svn.workspace / "newdir");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "newdir" / "inner.txt", "inner\n"));

	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, true, "chat");
	if (!status.error.empty()) std::fprintf(stderr, "status: %s\n", status.error.c_str());
	UAM_ASSERT(status.error.empty());
	std::map<std::string, uam::VcsChangedFile> files;
	for (const uam::VcsChangedFile& file : status.changed_files) files[file.path] = file;
	UAM_ASSERT_EQ(files.size(), static_cast<std::size_t>(8));
	// The scheduled folder's own row must not repeat its child's lines.
	UAM_ASSERT_EQ(files["added"].additions, 0);
	UAM_ASSERT_EQ(files["added/f.txt"].additions, 2);
	UAM_ASSERT(files["image.bin"].binary);
	UAM_ASSERT_EQ(files["tracked.txt"].additions, 2);
	UAM_ASSERT_EQ(files["tracked.txt"].deletions, 1);
	UAM_ASSERT_EQ(files["at@name.txt"].additions, 0);
	UAM_ASSERT_EQ(files["at@name.txt"].deletions, 1);
	UAM_ASSERT_EQ(files["new.txt"].additions, 3);
	UAM_ASSERT(files["bin.dat"].binary);
	UAM_ASSERT_EQ(files["newdir"].additions, 0);

	const auto diff = [&](const std::string& path, std::string& error) { return uam::VcsCommitService().Diff(svn.app, svn.chat, path, uam::VcsType::Svn, &error, "chat"); };
	std::string error;
	UAM_ASSERT(diff("tracked.txt", error).find("+changed\n+three") != std::string::npos);
	UAM_ASSERT(error.empty());
	UAM_ASSERT(diff("at@name.txt", error).find("-two") != std::string::npos);
	UAM_ASSERT(error.empty());
	const std::string added = diff("new.txt", error);
	UAM_ASSERT(added.find("@@ -0,0 +1,3 @@\n+a\n+b\n+c\n\\ No newline at end of file") != std::string::npos);
	UAM_ASSERT(error.empty());
	UAM_ASSERT(diff("bin.dat", error).find("binary") != std::string::npos);
	UAM_ASSERT(diff("newdir", error).empty());
	UAM_ASSERT(!error.empty());
}

UAM_TEST(SvnRealStatusSkipsExternalHeadersAndRefusesExternals)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	UAM_ASSERT(svn.Svn(svn.temporary.root, {"mkdir", "-m", "external", "--", svn.url + "/ext"}));
	UAM_ASSERT(svn.Svn({"update"}));
	UAM_ASSERT(svn.Svn({"propset", "svn:externals", "^/ext vendor", "."}));
	UAM_ASSERT(svn.Svn({"commit", "-m", "externals"}));
	UAM_ASSERT(svn.Svn({"update"}));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "vendor" / "lib.txt", "external change\n"));
	const std::set<std::string> changed = svn.ChangedPaths();
	UAM_ASSERT(changed.contains("vendor"));
	for (const std::string& path : changed)
		UAM_ASSERT(path == "vendor" || path.starts_with("vendor"));
	UAM_ASSERT(changed.contains("vendor/lib.txt"));
	for (const std::string& selection : {"vendor", "vendor/lib.txt"})
	{
		const uam::VcsCommitResult result = uam::VcsCommitService().Commit(svn.app, svn.chat, uam::VcsType::Svn, "external", {selection});
		UAM_ASSERT(!result.ok);
		// The refusal names what was selected.
		UAM_ASSERT_EQ(result.error, "'" + selection + "' comes from svn:externals, which this commit leaves alone. Commit it from its own checkout, or with svn.");
	}
	// Refusal happens before scheduling: the external file stays unversioned.
	UAM_ASSERT(svn.ChangedPaths().contains("vendor/lib.txt"));
}

namespace
{
	const uam::VcsChangedFile& ChangedRow(const uam::VcsCommitStatus& status, const std::string& path)
	{
		const auto found = std::ranges::find(status.changed_files, path, &uam::VcsChangedFile::path);
		if (found == status.changed_files.end()) throw TestFailure("no changed row for " + path);
		return *found;
	}

	/// Commits folders `name`, each holding a.txt and sub/b.txt.
	void AddFolders(const RealSvnCheckout& svn, const std::vector<std::string>& names)
	{
		for (const std::string& name : names)
		{
			fs::create_directories(svn.workspace / name / "sub");
			UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / name / "a.txt", "a\n"));
			UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / name / "sub" / "b.txt", "b\n"));
			UAM_ASSERT(svn.Svn({"add", "--", name}));
		}
		UAM_ASSERT(svn.Svn({"commit", "-m", "baseline"}));
		UAM_ASSERT(svn.Svn({"update"}));
	}

	uam::VcsCommitResult CommitPaths(const RealSvnCheckout& svn, const std::vector<std::string>& files)
	{
		return uam::VcsCommitService().Commit(svn.app, svn.chat, uam::VcsType::Svn, "selection", files);
	}

	std::string Listed(const RealSvnCheckout& svn)
	{
		return uam::RunSvn(svn.workspace, {"list", "--non-interactive", "-R", "--", svn.url}).output;
	}
}

UAM_TEST(SvnRealFolderReplacedByAFileIsConfirmedAsWhole)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"dir", "plain"});
	UAM_ASSERT(svn.Svn({"delete", "--", "dir", "plain/a.txt"}));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "dir", "now a file\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "plain" / "a.txt", "new file\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "dir", "plain/a.txt"}));
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false);
	UAM_ASSERT(ChangedRow(status, "dir").whole_folder);
	UAM_ASSERT(!ChangedRow(status, "plain/a.txt").whole_folder);
	const uam::VcsCommitResult result = CommitPaths(svn, {"dir", "plain/a.txt"});
	if (!result.ok) throw TestFailure(result.error);
	UAM_ASSERT(Listed(svn).starts_with("dir\nplain/\n"));
}

UAM_TEST(SvnRealStatusTellsFoldersFromFiles)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"gone", "deleted", "props"});
	for (const char* name : {"added", "loose"}) fs::create_directories(svn.workspace / name);
	for (const char* name : {"added/f.txt", "loose.txt"}) UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / name, "text\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "added"}));
	UAM_ASSERT(svn.Svn({"delete", "--", "deleted"}));
	UAM_ASSERT(svn.Svn({"propset", "note", "x", "--", "props", "props/a.txt"}));
	fs::remove_all(svn.workspace / "gone");
	std::set<std::string> folders;
	for (const uam::VcsChangedFile& file : uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false).changed_files)
		if (file.folder) folders.insert(file.path);
	UAM_ASSERT(folders.contains("added") && folders.contains("loose") && folders.contains("deleted") && folders.contains("props") && folders.contains("gone") && folders.contains("gone/sub"));
	for (const char* file : {"added/f.txt", "loose.txt", "deleted/a.txt", "props/a.txt", "gone/a.txt"}) UAM_ASSERT(!folders.contains(file));
}

UAM_TEST(SvnRealNewWorkspaceFolderCommitsWithItsContents)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"dir"});
	UAM_ASSERT(svn.Svn({"copy", "--", "dir", "copied"}));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "copied" / "a.txt", "edited\n"));
	fs::create_directories(svn.workspace / "added");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "added" / "f.txt", "f\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "added"}));
	const fs::path checkout = svn.workspace;
	const auto open = [&](const char* folder)
	{
		svn.chat.workspace_directory = (checkout / folder).string();
		return uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false);
	};
	UAM_ASSERT(ChangedRow(open("copied"), "a.txt").commit_with == std::vector<std::string>{"."});
	const uam::VcsCommitResult apart = CommitPaths(svn, {"a.txt"});
	UAM_ASSERT_EQ(apart.error, "'a.txt' is inside '.', a copied, moved or replaced folder that is not committed yet. Select that folder too.");
	const uam::VcsCommitResult copied = CommitPaths(svn, {".", "a.txt"});
	if (!copied.ok) throw TestFailure(copied.error);

	UAM_ASSERT(ChangedRow(open("added"), ".").commit_with == std::vector<std::string>{"f.txt"});
	UAM_ASSERT_EQ(CommitPaths(svn, {"."}).error, "Select the scheduled items inside this new SVN folder too; committing the folder alone would leave them unpublished.");
	const uam::VcsCommitResult added = CommitPaths(svn, {"f.txt"});
	if (!added.ok) throw TestFailure(added.error);
	UAM_ASSERT(Listed(svn).find("added/f.txt\n") != std::string::npos);
}

UAM_TEST(SvnRealItemsGoneAfterSchedulingDoNotStopACommit)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"dir"});
	fs::create_directories(svn.workspace / "new");
	for (const char* name : {"loose.txt", "new/kept.txt", "new/gone.txt"}) UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / name, "text\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "loose.txt", "new"}));
	fs::remove(svn.workspace / "loose.txt");
	fs::remove(svn.workspace / "new" / "gone.txt");
	const uam::VcsCommitResult nothing = CommitPaths(svn, {"loose.txt"});
	UAM_ASSERT(!nothing.ok && nothing.error.starts_with("Nothing was sent to SVN:"));
	const uam::VcsCommitResult rest = CommitPaths(svn, {"new", "new/kept.txt", "new/gone.txt"});
	if (!rest.ok) throw TestFailure(rest.error);
	UAM_ASSERT(Listed(svn).ends_with("new/\nnew/kept.txt\n"));
	UAM_ASSERT(svn.ChangedPaths().empty());
}

UAM_TEST(SvnRealRowsACommitWouldRefuseSayWhy)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"dir", "blocked", "keep"});
	UAM_ASSERT(svn.Svn({"delete", "--", "dir"}));
	fs::create_directories(svn.workspace / "dir");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "dir" / "new.txt", "new\n"));
	fs::remove_all(svn.workspace / "blocked");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "blocked", "in the way\n"));
	UAM_ASSERT(svn.Svn(svn.workspace, {"checkout", svn.url + "/keep", "nested"}));
	fs::create_directories(svn.workspace / "holder");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "holder" / "beside.txt", "beside\n"));
	UAM_ASSERT(svn.Svn(svn.workspace, {"checkout", svn.url + "/keep", "holder/inner"}));
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false);
	const std::map<std::string, std::string> expected = {
	    {"dir/new.txt", "Its folder 'dir' is being deleted. Commit that deletion first."},
	    {"blocked", "Something else is in its place. Move that away first."},
	    {"nested", "It is an SVN working copy of its own. Commit it from there."},
	};
	for (const auto& [path, reason] : expected) UAM_ASSERT_EQ(ChangedRow(status, path).commit_blocked, reason);
	UAM_ASSERT(ChangedRow(status, "dir").commit_blocked.empty());
	UAM_ASSERT_EQ(CommitPaths(svn, {"dir/new.txt"}).error, "'dir/new.txt' cannot be committed. " + expected.at("dir/new.txt"));
	// The folder around a nested working copy is refused before anything in it is scheduled.
	UAM_ASSERT(CommitPaths(svn, {"holder"}).error.starts_with("'holder/inner' is an SVN working copy of its own"));
	UAM_ASSERT(ChangedRow(uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false), "holder").status == "?");
}

UAM_TEST(SvnRealDeletedAndMissingFoldersCommitWhole)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"dir", "gone", "keep"});
	UAM_ASSERT(svn.Svn({"delete", "--", "dir", "keep/a.txt"}));
	fs::remove_all(svn.workspace / "gone");
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false);
	// svn lists only the deleted folder, so the row says that its contents go with it.
	UAM_ASSERT(ChangedRow(status, "dir").whole_folder);
	UAM_ASSERT(ChangedRow(status, "dir").commit_with.empty());
	UAM_ASSERT(!ChangedRow(status, "keep/a.txt").whole_folder);
	const uam::VcsCommitResult deleted = CommitPaths(svn, {"dir"});
	if (!deleted.ok) throw TestFailure(deleted.error);
	UAM_ASSERT(Listed(svn).find("dir/") == std::string::npos);
	// What was not selected is still only local.
	UAM_ASSERT(Listed(svn).find("keep/a.txt") != std::string::npos);

	// A folder removed outside svn lists what was in it; deleting the folder needs those rows too.
	const uam::VcsCommitResult partial = CommitPaths(svn, {"gone"});
	UAM_ASSERT(!partial.ok);
	UAM_ASSERT_EQ(partial.error, "Select the missing items inside 'gone' too; SVN deletes the folder with everything in it.");
	const uam::VcsCommitResult missing = CommitPaths(svn, {"gone", "gone/a.txt", "gone/sub", "gone/sub/b.txt"});
	if (!missing.ok) throw TestFailure(missing.error);
	UAM_ASSERT_EQ(Listed(svn), std::string("keep/\nkeep/a.txt\nkeep/sub/\nkeep/sub/b.txt\n"));
	UAM_ASSERT_EQ(svn.ChangedPaths(), (std::set<std::string>{"keep/a.txt"}));
}

UAM_TEST(SvnRealMovedFolderCommitsBothSidesAndKeepsUnselectedEdits)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"old", "outer", "copied"});
	UAM_ASSERT(svn.Svn({"move", "--", "old", "new"}));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "new" / "a.txt", "edited\n"));
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false);
	UAM_ASSERT(ChangedRow(status, "old").whole_folder && ChangedRow(status, "new").whole_folder);
	UAM_ASSERT_EQ(ChangedRow(status, "old").commit_with, (std::vector<std::string>{"new"}));
	UAM_ASSERT_EQ(ChangedRow(status, "new").commit_with, (std::vector<std::string>{"old"}));
	UAM_ASSERT_EQ(ChangedRow(status, "new/a.txt").commit_with, (std::vector<std::string>{"new"}));

	const std::string before = Listed(svn);
	UAM_ASSERT_EQ(CommitPaths(svn, {"new"}).error, "'new' and 'old' are two sides of one move, which SVN commits together. Select both.");
	UAM_ASSERT_EQ(CommitPaths(svn, {"old"}).error, "'old' and 'new' are two sides of one move, which SVN commits together. Select both.");
	// An unselected copied folder is never published just because a file in it was selected.
	UAM_ASSERT_EQ(CommitPaths(svn, {"new/a.txt"}).error, "'new/a.txt' is inside 'new', a copied, moved or replaced folder that is not committed yet. Select that folder too.");
	UAM_ASSERT_EQ(Listed(svn), before);

	const uam::VcsCommitResult moved = CommitPaths(svn, {"old", "new"});
	if (!moved.ok) throw TestFailure(moved.error);
	UAM_ASSERT(Listed(svn).find("old/") == std::string::npos);
	UAM_ASSERT(Listed(svn).find("new/sub/b.txt") != std::string::npos);
	UAM_ASSERT_EQ(svn.ChangedPaths(), (std::set<std::string>{"new/a.txt"}));
	UAM_ASSERT_EQ(uam::RunSvn(svn.workspace, {"cat", "--non-interactive", "--", svn.url + "/new/a.txt"}).output, std::string("a\n"));
	const uam::VcsCommitResult edited = CommitPaths(svn, {"new/a.txt"});
	if (!edited.ok) throw TestFailure(edited.error);

	// A folder moved out of one that was then deleted belongs with that outer deletion. Everything listed commits at once.
	UAM_ASSERT(svn.Svn({"update"}));
	UAM_ASSERT(svn.Svn({"move", "--", "outer/sub", "rescued"}));
	UAM_ASSERT(svn.Svn({"delete", "--", "outer"}));
	UAM_ASSERT(svn.Svn({"copy", "--", "copied", "copy"}));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "copy" / "a.txt", "edited\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "copy" / "new.txt", "new\n"));
	const uam::VcsCommitStatus nested = uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false);
	UAM_ASSERT_EQ(ChangedRow(nested, "rescued").commit_with, (std::vector<std::string>{"outer"}));
	UAM_ASSERT_EQ(ChangedRow(nested, "copy/new.txt").commit_with, (std::vector<std::string>{"copy"}));
	const std::set<std::string> all = svn.ChangedPaths();
	const uam::VcsCommitResult everything = CommitPaths(svn, {all.begin(), all.end()});
	if (!everything.ok) throw TestFailure(everything.error);
	UAM_ASSERT(svn.ChangedPaths().empty());

	// A replaced folder goes with its new contents, and the other way round.
	UAM_ASSERT(svn.Svn({"update"}));
	UAM_ASSERT(svn.Svn({"delete", "--", "copied"}));
	fs::create_directories(svn.workspace / "copied");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "copied" / "fresh.txt", "fresh\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "copied"}));
	UAM_ASSERT(!CommitPaths(svn, {"copied"}).ok);
	UAM_ASSERT(!CommitPaths(svn, {"copied/fresh.txt"}).ok);
	const uam::VcsCommitResult replaced = CommitPaths(svn, {"copied", "copied/fresh.txt"});
	if (!replaced.ok) throw TestFailure(replaced.error);
	UAM_ASSERT(svn.ChangedPaths().empty());
	UAM_ASSERT(Listed(svn).find("copied/a.txt") == std::string::npos);
}

UAM_TEST(SvnRealMoveOutOfTheWorkspaceFolderIsRefusedByName)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"inner", "elsewhere"});
	UAM_ASSERT(svn.Svn({"move", "--", "elsewhere/a.txt", "inner/moved.txt"}));
	svn.chat.workspace_directory = (svn.workspace / "inner").string();
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(svn.app, svn.chat, uam::VcsType::Svn, false);
	UAM_ASSERT_EQ(ChangedRow(status, "moved.txt").commit_with, (std::vector<std::string>{"../elsewhere/a.txt"}));
	UAM_ASSERT_EQ(CommitPaths(svn, {"moved.txt"}).error, "'moved.txt' is one side of a move whose other side, '../elsewhere/a.txt', is outside this workspace. SVN commits both together: use a chat at the checkout's root, or svn itself.");
}

UAM_TEST(SvnRealSwitchedFolderIsNoChangeButItsFilesCommit)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	AddFolders(svn, {"lib"});
	UAM_ASSERT(svn.Svn({"copy", "-m", "branch", "--", svn.url + "/lib", svn.url + "/lib2"}));
	UAM_ASSERT(svn.Svn({"switch", "--ignore-ancestry", "--", svn.url + "/lib2", "lib"}));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "lib" / "a.txt", "switched edit\n"));
	// The switched folder itself has nothing to commit, so it is not listed; what changed inside it is.
	UAM_ASSERT_EQ(svn.ChangedPaths(), (std::set<std::string>{"lib/a.txt"}));
	const uam::VcsCommitResult committed = CommitPaths(svn, {"lib/a.txt"});
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT(svn.ChangedPaths().empty());
}

UAM_TEST(SvnCommitReadsStatusOnceForManyNestedFiles)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	std::vector<std::string> files;
	for (int index = 0; index < 200; ++index)
	{
		const std::string path = "one/two" + std::to_string(index % 4) + "/three/four/f" + std::to_string(index) + ".txt";
		fs::create_directories((svn.workspace / path).parent_path());
		UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / path, "v1\n"));
		files.push_back(path);
	}
	UAM_ASSERT(svn.Svn({"add", "--", "one"}));
	UAM_ASSERT(svn.Svn({"commit", "-m", "baseline"}));
	for (const std::string& path : files) UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / path, "v2\n"));
	std::map<std::string, int> calls;
	const auto counted = [&](const std::vector<std::string>& args) { ++calls[args.front()]; return uam::RunSvn(svn.workspace, args); };
	std::string error;
	if (!uam::VcsCommitService::CommitSvnSelectionForTests(counted, "many", files, error)) throw TestFailure(error);
	UAM_ASSERT_EQ(calls, (std::map<std::string, int>{{"commit", 1}, {"status", 1}}));
	UAM_ASSERT(svn.ChangedPaths().empty());

	// Files that are new and in new folders are read once more after they are scheduled.
	calls.clear();
	files.clear();
	for (int index = 0; index < 4; ++index)
	{
		const std::string path = "new/deep/f" + std::to_string(index) + ".txt";
		fs::create_directories((svn.workspace / path).parent_path());
		UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / path, "new\n"));
		if (index != 3) files.push_back(path);
	}
	if (!uam::VcsCommitService::CommitSvnSelectionForTests(counted, "new", files, error)) throw TestFailure(error);
	UAM_ASSERT_EQ(calls["status"], 2);
	UAM_ASSERT_EQ(svn.ChangedPaths(), (std::set<std::string>{"new/deep/f3.txt"}));
}

UAM_TEST(SvnSnapshotSkipsSvnIgnoredItemsAndKeepsThemUntracked)
{
	RealSvnCheckout svn;
	if (!svn.ready || !GitAvailableForTests()) return;
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "app.txt", "tracked\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "app.txt"}));
	UAM_ASSERT(svn.Svn({"propset", "svn:ignore", "Library\ntrail*", "."}));
	UAM_ASSERT(svn.Svn({"commit", "-m", "ignore"}));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "Library" / "cache.bin", "large generated cache\n"));
	// Git drops unescaped trailing spaces from exclude patterns, so this name needs escaping.
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "trail " / "cache.bin", "ignored\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "draft.txt", "unversioned\n"));
	svn.app.settings.git_enabled = true;
	svn.app.data_root = svn.temporary.root / "data";
	svn.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatFolder folder;
	folder.id = "folder";
	folder.directory = svn.workspace.string();
	svn.app.folders.push_back(folder);
	ChatSession chat = ChatDomainService().CreateNewChat(folder.id, "codex-cli");
	chat.workspace_directory = svn.workspace.string();
	svn.app.chats.push_back(chat);
	const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(svn.app, svn.app.chats.front());
	if (!created.ok) std::fprintf(stderr, "snapshot: %s\n", created.message.c_str());
	UAM_ASSERT(created.ok && created.status.managed_repository && created.status.is_svn_workspace);
	const fs::path worktree = svn.app.chats.front().workspace_worktree_directory;
	UAM_ASSERT_EQ(ReadFile(worktree / "app.txt"), std::string("tracked\n"));
	UAM_ASSERT_EQ(ReadFile(worktree / "draft.txt"), std::string("unversioned\n"));
	UAM_ASSERT(!fs::exists(worktree / "Library"));
	UAM_ASSERT(!fs::exists(worktree / "trail "));
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "Library" / "rebuilt.bin", "agent output\n"));
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "trail " / "rebuilt.bin", "agent output\n"));
	const ProcessExecutionResult status = PlatformServicesFactory::Instance().process_service.ExecuteCommand("git -C " + ShellQuoteForTest(worktree.string()) + " status --porcelain", 120000);
	UAM_ASSERT(status.ok && status.exit_code == 0);
	UAM_ASSERT(uam::strings::IsBlank(status.output));
	UAM_ASSERT_EQ(ReadFile(svn.workspace / "Library" / "cache.bin"), std::string("large generated cache\n"));
}

UAM_TEST(SvnSnapshotReadsAndUpdatesSourceWorkingCopyAndPortsBackAsPatchUnderMerge)
{
	RealSvnCheckout svn;
	if (!svn.ready || !GitAvailableForTests()) return;
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "app.txt", "r1\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "app.txt"}));
	UAM_ASSERT(svn.Svn({"commit", "-m", "first"}));
	// A second checkout commits r2, so the snapshot's source working copy is one revision behind.
	const fs::path other = svn.temporary.root / "other";
	UAM_ASSERT(svn.Svn(svn.temporary.root, {"checkout", svn.url, "other"}));
	UAM_ASSERT(uam::io::WriteTextFile(other / "later.txt", "r2\n"));
	UAM_ASSERT(svn.Svn(other, {"add", "--", "later.txt"}));
	UAM_ASSERT(svn.Svn(other, {"commit", "-m", "second"}));

	svn.app.settings.git_enabled = true;
	svn.app.settings.git_port_method = GitPortMethod::Merge;
	svn.app.data_root = svn.temporary.root / "data";
	svn.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = svn.workspace.string();
	svn.app.chats.push_back(chat);
	ChatSession& isolated = svn.app.chats.front();
	const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(svn.app, isolated);
	if (!created.ok) std::fprintf(stderr, "snapshot: %s\n", created.message.c_str());
	UAM_ASSERT(created.ok && created.status.managed_repository && created.status.is_svn_workspace);
	const fs::path worktree = isolated.workspace_worktree_directory;
	UAM_ASSERT(!fs::exists(worktree / ".svn"));

	// The panel's SVN history and update use the source working copy, not the hidden Git copy.
	const uam::VcsCommitStatus panel = uam::VcsCommitService().Status(svn.app, isolated, uam::VcsType::Git, false);
	UAM_ASSERT(panel.available && panel.active_vcs_type == uam::VcsType::Git);
	UAM_ASSERT_EQ(panel.snapshot_source_kind, std::string("svn"));
	const uam::VcsHistoryPage history = uam::VcsCommitService().History(svn.app, isolated, uam::VcsType::Svn, {}, {});
	if (!history.error.empty()) std::fprintf(stderr, "history: %s\n", history.error.c_str());
	UAM_ASSERT(history.error.empty() && !history.entries.empty());
	UAM_ASSERT_EQ(history.entries.front().revision, std::string("2"));
	const uam::VcsUpdateResult update = uam::VcsCommitService().Update(svn.app, isolated, uam::VcsType::Svn, {});
	if (!update.ok) std::fprintf(stderr, "update: %s\n", update.error.c_str());
	UAM_ASSERT(update.ok && !update.conflicts);
	UAM_ASSERT_EQ(update.revision, std::string("2"));
	UAM_ASSERT_EQ(ReadFile(svn.workspace / "later.txt"), std::string("r2\n"));
	UAM_ASSERT(!fs::exists(worktree / "later.txt"));

	// Merge is configured, yet the snapshot ports back as a patch the source working copy can then publish to SVN.
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "app.txt", "chat change\n"));
	UAM_ASSERT(RunGitForTest(worktree, "-c user.email=fixture@example.test -c user.name=Fixture commit -am chat"));
	std::stop_source never;
	UAM_ASSERT(uam::GitWorktreeService().PortCommittedChanges(svn.app, isolated, never.get_token()).requires_patch_port);
	const uam::GitWorktreeOperationResult ported = uam::GitWorktreeService().PortChatChanges(svn.app, isolated);
	if (!ported.ok) std::fprintf(stderr, "port: %s\n", ported.message.c_str());
	UAM_ASSERT(ported.ok && ported.message.find(uam::kSnapshotPatchPortNotice) != std::string::npos);
	UAM_ASSERT_EQ(ReadFile(svn.workspace / "app.txt"), std::string("chat change\n"));
	UAM_ASSERT_EQ(svn.ChangedPaths(), (std::set<std::string>{"app.txt"}));
}

namespace
{
void PortMirrorChatBack(const bool own_branch)
{
	RealSvnCheckout svn;
	if (!svn.ready || !GitAvailableForTests()) return;
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "app.txt", "$Id$\nfirst\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "plain.txt", "plain\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "old@2.txt", "$Rev$\n"));
	UAM_ASSERT(svn.Svn({"add", "--", "app.txt", "plain.txt", "old@2.txt@"}));
	UAM_ASSERT(svn.Svn({"propset", "svn:keywords", "Id Rev", "--", "app.txt", "old@2.txt@"}));
	UAM_ASSERT(svn.Svn({"commit", "-m", "first"}));
	UAM_ASSERT(svn.Svn({"update"}));
	const std::string expanded = ReadFile(svn.workspace / "app.txt");
	UAM_ASSERT(expanded.starts_with("$Id: app.txt "));

	svn.app.settings.git_enabled = true;
	svn.app.settings.svn_git_mirror_workspaces = {svn.workspace.string()};
	svn.app.data_root = svn.temporary.root / "data";
	svn.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli");
	chat.workspace_directory = svn.workspace.string();
	svn.app.chats.push_back(chat);
	ChatSession& isolated = svn.app.chats.front();
	const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(svn.app, isolated);
	if (!created.ok) throw TestFailure(created.message);
	const fs::path worktree = isolated.workspace_worktree_directory;
	UAM_ASSERT_EQ(ReadFile(worktree / "app.txt"), std::string("$Id$\nfirst\n"));

	// Another person commits; the chat pulls the revision and moves its work on top of it.
	const fs::path other = svn.temporary.root / "other";
	UAM_ASSERT(svn.Svn(svn.temporary.root, {"checkout", svn.url, "other"}));
	UAM_ASSERT(uam::io::WriteTextFile(other / "plain.txt", "theirs\n"));
	UAM_ASSERT(svn.Svn(other, {"commit", "-m", "second"}));
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "app.txt", "$Id$\nfirst\nchat line\n"));
	fs::remove(worktree / "old@2.txt");
	UAM_ASSERT(RunGitForTest(worktree, "-c user.email=fixture@example.test -c user.name=Fixture commit -am chat"));
	const fs::path repository = uam::SvnGitMirrorChatRepositoryOf(worktree, uam::CreateSvnGitMirrorRunner());
	const uam::SvnGitMirrorResult pulled = uam::PullSvnGitMirrorChat({svn.app.data_root, svn.workspace, {}, {}}, repository, isolated.workspace_branch_name, uam::CreateSvnGitMirrorRunner());
	if (!pulled.ok) throw TestFailure(pulled.error);
	UAM_ASSERT(RunGitForTest(worktree, "-c user.email=fixture@example.test -c user.name=Fixture rebase"));
	UAM_ASSERT_EQ(ReadFile(worktree / "plain.txt"), std::string("theirs\n"));
	if (own_branch)
	{
		// The chat carries on in another branch that tracks its first one, named as the mirror's own empty branch.
		const std::string head = uam::strings::Trim(ReadFile(repository / ".git" / "HEAD"));
		const std::string name = head.substr(head.rfind('/') + 1);
		UAM_ASSERT(!name.empty());
		UAM_ASSERT(RunGitForTest(worktree, "switch -c " + name + " --track " + isolated.workspace_branch_name));
	}
	UAM_ASSERT(uam::io::WriteTextFile(worktree / "new.txt", "chat file\n"));

	// An edit in the working copy to a file the chat also changed is refused and stays as it was.
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "app.txt", expanded + "mine\n"));
	const uam::GitWorktreeOperationResult conflicted = uam::GitWorktreeService().PortChatChanges(svn.app, isolated);
	UAM_ASSERT(!conflicted.ok && conflicted.message.find("Source changed after the isolation baseline at app.txt") != std::string::npos);
	UAM_ASSERT_EQ(ReadFile(svn.workspace / "app.txt"), expanded + "mine\n");
	UAM_ASSERT(svn.Svn({"revert", "--", "app.txt"}));

	const uam::GitWorktreeOperationResult ported = uam::GitWorktreeService().PortChatChanges(svn.app, isolated);
	if (!ported.ok) throw TestFailure(ported.message);
	UAM_ASSERT_EQ(ReadFile(svn.workspace / "app.txt"), std::string("$Id$\nfirst\nchat line\n"));
	UAM_ASSERT(!fs::exists(svn.workspace / "old@2.txt"));
	UAM_ASSERT_EQ(ReadFile(svn.workspace / "new.txt"), std::string("chat file\n"));
	UAM_ASSERT(isolated.workspace_worktree_directory.empty() && !fs::exists(worktree));
	std::set<std::string> changed{"app.txt", "old@2.txt", "new.txt"};
	// The other person's revision still comes from SVN, not from the port. Only a branch that tracks SVN shows which that is.
	if (own_branch) changed.insert("plain.txt");
	UAM_ASSERT_EQ(ReadFile(svn.workspace / "plain.txt"), own_branch ? std::string("theirs\n") : std::string("plain\n"));
	UAM_ASSERT_EQ(svn.ChangedPaths(), changed);
}
}

UAM_TEST(SvnMirrorChatPortsBackToItsWorkingCopy)
{
	PortMirrorChatBack(false);
	PortMirrorChatBack(true);
}
#endif

#ifndef _WIN32
UAM_TEST(SvnRealNewFolderRetryRequiresScheduledContentsSelection)
{
	RealSvnCheckout svn;
	if (!svn.ready) return;
	// A pre-commit hook rejects the first publication, leaving the folder scheduled for addition.
	const fs::path refuse = svn.temporary.root / "refuse";
	UAM_ASSERT(uam::io::WriteTextFile(refuse, "refuse\n"));
	const fs::path hook = svn.repository / "hooks" / "pre-commit";
	UAM_ASSERT(uam::io::WriteTextFile(hook, "#!/bin/sh\ntest ! -f " + ShellQuoteForTest(refuse.string()) + "\n"));
	fs::permissions(hook, fs::perms::owner_all);
	fs::create_directories(svn.workspace / "newdir" / "sub");
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "newdir" / "a.txt", "new\n"));
	UAM_ASSERT(uam::io::WriteTextFile(svn.workspace / "newdir" / "sub" / "b.txt", "new\n"));
	UAM_ASSERT(!uam::VcsCommitService().Commit(svn.app, svn.chat, uam::VcsType::Svn, "first", {"newdir"}).ok);
	UAM_ASSERT(svn.ChangedPaths().contains("newdir/sub/b.txt"));
	fs::remove(refuse);
	// The scheduled contents are now their own rows: selecting only the folder is refused rather than publishing an
	// empty folder or rows the user left unticked.
	const uam::VcsCommitResult partial = uam::VcsCommitService().Commit(svn.app, svn.chat, uam::VcsType::Svn, "retry", {"newdir"});
	UAM_ASSERT(!partial.ok);
	UAM_ASSERT_EQ(partial.error, "Select the scheduled items inside this new SVN folder too; committing the folder alone would leave them unpublished.");
	const std::set<std::string> rows = svn.ChangedPaths();
	UAM_ASSERT_EQ(rows, (std::set<std::string>{"newdir", "newdir/a.txt", "newdir/sub", "newdir/sub/b.txt"}));
	const uam::VcsCommitResult retry = uam::VcsCommitService().Commit(svn.app, svn.chat, uam::VcsType::Svn, "retry", std::vector<std::string>(rows.begin(), rows.end()));
	if (!retry.ok) std::fprintf(stderr, "retry: %s\n", retry.error.c_str());
	UAM_ASSERT(retry.ok);
	UAM_ASSERT(svn.ChangedPaths().empty());
	const ProcessExecutionResult listed = uam::RunSvn(svn.workspace, {"list", "--non-interactive", "-R", "--", svn.url});
	UAM_ASSERT(listed.output.find("newdir/sub/b.txt") != std::string::npos);
	UAM_ASSERT(listed.output.find("newdir/a.txt") != std::string::npos);
}

UAM_TEST(SvnSnapshotStopsWhenIgnoreRulesCannotBeRead)
{
	if (!GitAvailableForTests()) return;
	// Real svn reports a non-checkout as a warning with exit 0; an error exit must fail the same way.
	for (const std::string& mode : {"error", "warning"})
	{
	TempDir temp("uam-svn-ignore-failure");
	const fs::path source = temp.root / "source";
	fs::create_directories(source / ".svn");
	UAM_ASSERT(uam::io::WriteTextFile(source / "app.txt", "tracked\n"));
	const fs::path shim = temp.root / "bin" / "svn";
	UAM_ASSERT(uam::io::WriteTextFile(shim, mode == "error" ? "#!/bin/sh\nprintf '%s\\n' \"svn: E155007: '$PWD' is not a working copy\" >&2\nexit 1\n" : "#!/bin/sh\nprintf '%s\\n' \"svn: warning: W155007: '$PWD' is not a working copy\" >&2\nexit 0\n"));
	fs::permissions(shim, fs::perms::owner_all);
	ScopedEnvVar path("PATH", shim.parent_path().string() + ":" + uam::env::GetNonEmptyString("PATH").value_or(""));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatFolder folder;
	folder.id = "folder";
	folder.directory = source.string();
	app.folders.push_back(folder);
	ChatSession chat = ChatDomainService().CreateNewChat(folder.id, "codex-cli");
	chat.workspace_directory = source.string();
	app.chats.push_back(chat);
	const uam::GitWorktreeOperationResult created = uam::GitWorktreeService().CreateForChat(app, app.chats.front());
	UAM_ASSERT(!created.ok);
	UAM_ASSERT(created.message.find("Could not read the SVN ignore rules") != std::string::npos);
	UAM_ASSERT(created.message.find(mode == "error" ? "E155007" : "W155007") != std::string::npos);
	UAM_ASSERT(app.chats.front().workspace_worktree_directory.empty());
	UAM_ASSERT_EQ(ReadFile(source / "app.txt"), std::string("tracked\n"));
	}
}
#endif
