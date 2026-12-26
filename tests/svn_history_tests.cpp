#include "common/runtime/acp/acp_session_internal.h"
#include "test_harness.h"
#include "app/chat_domain_service.h"
#include "app/chat_lifecycle_service.h"
#include "app/svn_branch_service.h"
#include "app/svn_history.h"
#include "app/vcs_provider.h"
#include "app/worktree_launch_preparation_service.h"
#include "cef/pending_operation_gate.h"
#include "common/platform/platform_services.h"

#include <algorithm>
#include <regex>
#include <stop_token>
#include <thread>

#if !defined(_WIN32)
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace uam_test;

namespace
{
	std::vector<std::string> Revisions(const uam::VcsHistoryPage& page)
	{
		std::vector<std::string> revisions;
		for (const uam::VcsHistoryEntry& entry : page.entries) revisions.push_back(entry.revision);
		return revisions;
	}

	bool Has(const std::vector<std::string>& args, const std::string& value)
	{
		return std::ranges::find(args, value) != args.end();
	}

	ProcessExecutionResult Exit(const int code, std::string output = {})
	{
		ProcessExecutionResult result;
		result.ok = true;
		result.exit_code = code;
		result.output = std::move(output);
		return result;
	}

	std::string LogXml(const int newest, const int oldest)
	{
		std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<log>\n";
		for (int revision = newest; revision >= oldest; --revision)
			xml += "<logentry\n   revision=\"" + std::to_string(revision) + "\">\n<author>dev</author>\n<date>2026-01-02T03:04:05.000000Z</date>\n<msg>change " + std::to_string(revision) + "</msg>\n</logentry>\n";
		return xml + "</log>\n";
	}

	std::string InfoXml(const std::string& revision, const std::string& relative_url, const std::string& root = "https://svn.example.test/repo")
	{
		return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n<info>\r\n<entry\r\n   path=\".\"\r\n   revision=\"" + revision + "\"\r\n   kind=\"dir\">\r\n<url>" + root + relative_url.substr(1) +
		       "</url>\r\n<relative-url>" + relative_url + "</relative-url>\r\n<repository>\r\n<root>" + root + "</root>\r\n<uuid>d7397596-24e3-4444-990a-c95097028d41</uuid>\r\n</repository>\r\n<commit\r\n   revision=\"3\">\r\n</commit>\r\n</entry>\r\n</info>\r\n";
	}

	void Svn(const fs::path& cwd, std::vector<std::string> args)
	{
		args.insert(args.begin() + 1, "--non-interactive");
		const ProcessExecutionResult result = uam::RunSvn(cwd, args);
		if (!result.ok || result.exit_code != 0) throw TestFailure("svn " + args.front() + " failed: " + result.output + result.error);
	}

	/// Disposable file:// repository with a trunk, one branch copied from it and a working copy switched to that branch.
	struct SvnHistoryRepository
	{
		TempDir temp{"uam-svn-history"};
		fs::path checkout = temp.root / "checkout";
		std::string url;
		uam::AppState app;
		ChatSession chat;
		static constexpr const char* kOddName = "we@ird %41.txt";

		SvnHistoryRepository()
		{
			const fs::path repository = temp.root / "repository";
			UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
			const std::string generic = repository.generic_string();
			url = "file://" + std::string(generic.starts_with('/') ? "" : "/") + generic;
			Svn(temp.root, {"mkdir", url + "/trunk", url + "/branches", "-m", "layout"});
			Svn(temp.root, {"checkout", url + "/trunk", checkout.string()});
			UAM_ASSERT(uam::io::WriteTextFile(checkout / "a.txt", "one\n"));
			UAM_ASSERT(uam::io::WriteTextFile(checkout / kOddName, "x\n"));
			Svn(checkout, {"add", "--", "a.txt", std::string(kOddName) + "@"});
			// From a file: a multi-line message with quotes does not survive every platform's argument quoting.
			UAM_ASSERT(uam::io::WriteTextFile(temp.root / "message.txt", "add files\n\nwith <markup> & \"quotes\""));
			Svn(checkout, {"commit", "-F", (temp.root / "message.txt").string()});
			UAM_ASSERT(uam::io::WriteTextFile(checkout / "a.txt", "one\ntwo\n"));
			Svn(checkout, {"commit", "-m", "edit a"});
			Svn(checkout, {"delete", "--", "a.txt"});
			Svn(checkout, {"commit", "-m", "delete a"});
			Svn(temp.root, {"copy", url + "/trunk", url + "/branches/feat", "-m", "branch feat"});
			Svn(checkout, {"switch", url + "/branches/feat", "."});
			UAM_ASSERT(uam::io::WriteTextFile(checkout / kOddName, "x\ny\n"));
			Svn(checkout, {"commit", "-m", "branch edit"});
			Svn(checkout, {"update"});
			// Revision 7 exists only in the repository: the working copy stays at 6.
			Svn(temp.root, {"mkdir", url + "/branches/feat/incoming", "-m", "incoming folder"});
			chat.workspace_directory = checkout.string();
			app.settings.svn_enabled = true;
		}
	};
} // namespace

UAM_TEST(SvnLogXmlKeepsOnlyCompleteEntriesAndDecodesText)
{
	const std::string xml =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<log>\n"
	    "<logentry\n   revision=\"12\">\n<author>a &amp; b</author>\n<date>2026-01-02T03:04:05.000000Z</date>\n"
	    "<paths>\n<path\n   prop-mods=\"false\"\n   text-mods=\"false\"\n   kind=\"dir\"\n   copyfrom-path=\"/trunk\"\n   copyfrom-rev=\"9\"\n   action=\"A\">/branches/a&lt;b</path>\n"
	    "<path\n   action=\"M\"\n   kind=\"file\">/branches/a&lt;b/caf&#233;.txt</path>\n</paths>\n"
	    "<msg>first &lt;line&gt;&#10;second &quot;line&quot; &unknown; &#x1F600;</msg>\n</logentry>\n"
	    "<logentry\r\n   revision=\"11\">\r\n<date>2026-01-01T00:00:00.000000Z</date>\r\n<msg>windows\r\nline &#13;kept</msg>\r\n</logentry>\r\n"
	    "<logentry\n   revision=\"10\">\n<author>cut";
	const std::vector<uam::VcsHistoryEntry> entries = uam::svn_history::ParseLogXml(xml);
	UAM_ASSERT_EQ(entries.size(), std::size_t{2});
	UAM_ASSERT_EQ(entries[0].revision, std::string("12"));
	UAM_ASSERT_EQ(entries[0].author, std::string("a & b"));
	UAM_ASSERT_EQ(entries[0].date, std::string("2026-01-02T03:04:05.000000Z"));
	UAM_ASSERT_EQ(entries[0].message, std::string("first <line>\nsecond \"line\" &unknown; \xF0\x9F\x98\x80"));
	UAM_ASSERT_EQ(entries[0].paths.size(), std::size_t{2});
	UAM_ASSERT_EQ(entries[0].paths[0].action, std::string("A"));
	UAM_ASSERT_EQ(entries[0].paths[0].path, std::string("/branches/a<b"));
	UAM_ASSERT_EQ(entries[0].paths[0].kind, std::string("dir"));
	UAM_ASSERT_EQ(entries[0].paths[0].copy_from_path, std::string("/trunk"));
	UAM_ASSERT_EQ(entries[0].paths[0].copy_from_revision, std::string("9"));
	UAM_ASSERT_EQ(entries[0].paths[1].path, std::string("/branches/a<b/caf\xC3\xA9.txt"));
	UAM_ASSERT(entries[0].paths[1].copy_from_path.empty());
	UAM_ASSERT(entries[1].author.empty());
	// Text-mode CRLF is the stream's, not the message's; a carriage return svn escaped is.
	UAM_ASSERT_EQ(entries[1].message, std::string("windows\nline \rkept"));
	UAM_ASSERT(entries[1].paths.empty());

	const std::vector<uam::VcsHistoryEntry> capped = uam::svn_history::ParseLogXml(xml, 1);
	UAM_ASSERT_EQ(capped[0].paths.size(), std::size_t{1});
	UAM_ASSERT_EQ(capped[0].paths_omitted, std::size_t{1});
}

UAM_TEST(SvnLogPagesWithOneExtraEntryAndFollowsTheCursor)
{
	std::vector<std::vector<std::string>> calls;
	const uam::VcsCommandRunner svn = [&](const std::vector<std::string>& args, int)
	{
		calls.push_back(args);
		if (args.front() == "info") return Exit(0, InfoXml("8", "^/project%20a/trunk"));
		return Exit(0, Has(args, "HEAD:0") ? LogXml(9, 7) : LogXml(6, 6));
	};
	uam::VcsHistoryRequest request;
	request.limit = 2;
	const uam::VcsHistoryPage first = uam::svn_history::Log(svn, request);
	UAM_ASSERT(first.error.empty());
	UAM_ASSERT(Revisions(first) == std::vector<std::string>({"9", "8"}));
	UAM_ASSERT_EQ(first.next, std::string("7"));
	UAM_ASSERT_EQ(first.working_revision, std::string("8"));
	// The location is the repository path itself, not its URL-encoded form.
	UAM_ASSERT_EQ(first.location, std::string("^/project a/trunk"));
	UAM_ASSERT_EQ(first.repository_root, std::string("https://svn.example.test/repo"));
	UAM_ASSERT_EQ(first.repository_uuid, std::string("d7397596-24e3-4444-990a-c95097028d41"));
	UAM_ASSERT(calls[0] == std::vector<std::string>({"log", "--xml", "--non-interactive", "--limit", "3", "--revision", "HEAD:0", "--verbose", "--", "."}));

	calls.clear();
	request.before = first.next;
	request.search = "  fix  ";
	const uam::VcsHistoryPage second = uam::svn_history::Log(svn, request);
	UAM_ASSERT(Revisions(second) == std::vector<std::string>({"6"}));
	UAM_ASSERT(second.next.empty());
	UAM_ASSERT(Has(calls[0], "7:0"));
	UAM_ASSERT(Has(calls[0], "--search") && Has(calls[0], "fix"));
	// Only the newest page asks where the working copy is.
	UAM_ASSERT_EQ(calls.size(), std::size_t{1});

	request.before = "HEAD; rm";
	UAM_ASSERT(!uam::svn_history::Log(svn, request).error.empty());
	request.before = "-3";
	UAM_ASSERT(!uam::svn_history::Log(svn, request).error.empty());
}

UAM_TEST(SvnLogFallsBackToTheWorkingCopyRevisionAndSurvivesOversizedOutput)
{
	// The branch no longer exists at HEAD: history is read from the working copy's own revision.
	const uam::VcsCommandRunner moved = [&](const std::vector<std::string>& args, int)
	{
		if (args.front() == "info") return Exit(0, "5\n");
		return Has(args, "HEAD:0") ? Exit(1, "svn: E160013: path not found\n") : Exit(0, LogXml(5, 4));
	};
	const uam::VcsHistoryPage fallback = uam::svn_history::Log(moved, {});
	UAM_ASSERT(fallback.error.empty());
	UAM_ASSERT(Revisions(fallback) == std::vector<std::string>({"5", "4"}));

	// Output cut at the capture limit keeps the whole entries and continues after them.
	const uam::VcsCommandRunner cut = [&](const std::vector<std::string>& args, int)
	{
		if (args.front() == "info") return Exit(0, "9\n");
		ProcessExecutionResult result = Exit(0, LogXml(9, 8) + "<logentry\n   revision=\"7\">\n<author>partial");
		result.output_truncated = true;
		return result;
	};
	const uam::VcsHistoryPage partial = uam::svn_history::Log(cut, {});
	UAM_ASSERT(Revisions(partial) == std::vector<std::string>({"9", "8"}));
	UAM_ASSERT_EQ(partial.next, std::string("7"));

	// One revision too large to list with its paths is listed without them.
	const uam::VcsCommandRunner huge = [&](const std::vector<std::string>& args, int)
	{
		if (args.front() == "info") return Exit(0, "9\n");
		if (!Has(args, "--verbose")) return Exit(0, LogXml(9, 8));
		ProcessExecutionResult result = Exit(-1);
		result.ok = false;
		result.error = std::string(uam::platform::kCapturedCommandOutputLimitError);
		return result;
	};
	const uam::VcsHistoryPage brief = uam::svn_history::Log(huge, {});
	UAM_ASSERT(brief.error.empty());
	UAM_ASSERT(Revisions(brief) == std::vector<std::string>({"9"}));
	UAM_ASSERT_EQ(brief.entries[0].paths_omitted, std::size_t{1});
	UAM_ASSERT_EQ(brief.next, std::string("8"));

	const uam::VcsCommandRunner broken = [](const std::vector<std::string>&, int) { return Exit(1, "svn: E155007: '/tmp/x' is not a working copy\n"); };
	UAM_ASSERT(uam::svn_history::Log(broken, {}).error.find("E155007") != std::string::npos);
}

UAM_TEST(SvnRevisionDiffEncodesThePathAndRetriesBeforeADeletion)
{
	std::vector<std::string> targets;
	const uam::VcsCommandRunner svn = [&](const std::vector<std::string>& args, int)
	{
		UAM_ASSERT(args[0] == "diff" && Has(args, "--internal-diff") && Has(args, "--non-interactive"));
		UAM_ASSERT(args[args.size() - 2] == "--");
		targets.push_back(args.back());
		return args.back().ends_with("@41") ? Exit(0, "Index: gone.txt\n-old\n") : Exit(1, "svn: E160013: not found\n");
	};
	std::string error;
	const std::string patch = uam::svn_history::RevisionDiff(svn, "42", "/trunk/a b/we@ird %41 \xC3\xA9.txt", error);
	UAM_ASSERT(error.empty());
	UAM_ASSERT(patch.find("-old") != std::string::npos);
	UAM_ASSERT(targets == std::vector<std::string>({"^/trunk/a%20b/we%40ird%20%2541%20%C3%A9.txt@42", "^/trunk/a%20b/we%40ird%20%2541%20%C3%A9.txt@41"}));

	// Nothing reaches svn unless the revision is a number and the path is a repository path.
	targets.clear();
	for (const auto& [revision, path] : std::vector<std::pair<std::string, std::string>>{{"HEAD", "/trunk/a"}, {"0", "/trunk/a"}, {"4 --old", "/trunk/a"}, {"4", "trunk/a"}, {"4", "--config-dir"}, {"4", "/"}, {"4", "/trunk/a\nb"}, {"4", ""}})
	{
		error.clear();
		UAM_ASSERT(uam::svn_history::RevisionDiff(svn, revision, path, error).empty());
		UAM_ASSERT(!error.empty());
	}
	UAM_ASSERT(targets.empty());

	const uam::VcsCommandRunner large = [](const std::vector<std::string>&, int)
	{
		ProcessExecutionResult result = Exit(0, "Index: big\n");
		result.output_truncated = true;
		return result;
	};
	error.clear();
	UAM_ASSERT(uam::svn_history::RevisionDiff(large, "4", "/trunk/big", error).empty());
	UAM_ASSERT(error.find("too large") != std::string::npos);
}

UAM_TEST(SvnUpdatePostponesConflictsAndReportsThem)
{
	std::vector<std::string> update_args;
	const uam::VcsCommandRunner svn = [&](const std::vector<std::string>& args, int)
	{
		if (args.front() == "info") return Exit(0, InfoXml("14", "^/trunk"));
		update_args = args;
		return Exit(0, "Updating '.':\nC    a.txt\nUpdated to revision 14.\nSummary of conflicts:\n  Text conflicts: 1\n");
	};
	const uam::VcsUpdateResult update = uam::svn_history::Update(svn);
	UAM_ASSERT(update.ok);
	UAM_ASSERT(update.conflicts);
	UAM_ASSERT_EQ(update.revision, std::string("14"));
	UAM_ASSERT(update_args == std::vector<std::string>({"update", "--non-interactive", "--accept", "postpone", "--", "."}));

	// Conflicts are read from the status columns, so a translated client reports them too; ordinary lines do not.
	for (const auto& [output, conflicted] : std::vector<std::pair<std::string, bool>>{
	         {"Aktualisiere \xC2\xBB.\xC2\xAB:\r\nC    a.txt\r\nAktualisiert zu Revision 14.\r\nKonflikt\xC3\xBC" "bersicht:\r\n", true},
	         {"Updating '.':\n C   dir\nUpdated to revision 14.\n", true},
	         {"Updating '.':\n   C tree\n", true},
	         {"Updating '.':\nU    Calc.cpp\nA    C\nUpdated to revision 14.\n", false},
	         {"Updating '.':\nAt revision 14.\n", false}})
	{
		const uam::VcsCommandRunner translated = [&](const std::vector<std::string>& args, int) { return Exit(0, args.front() == "info" ? InfoXml("14", "^/trunk") : output); };
		UAM_ASSERT_EQ(uam::svn_history::Update(translated).conflicts, conflicted);
	}

	const uam::VcsCommandRunner locked = [](const std::vector<std::string>&, int) { return Exit(1, "svn: E155004: Working copy '/x' locked.\n"); };
	const uam::VcsUpdateResult failed = uam::svn_history::Update(locked);
	UAM_ASSERT(!failed.ok);
	UAM_ASSERT(failed.error.find("E155004") != std::string::npos);
}

UAM_TEST(SvnUpdateIsRefusedWhileAMergeIsUncommitted)
{
	bool updated = false;
	bool merge_pending = true;
	std::string root_row = " M      .\n", newest = "14", version = "14M", eligible = "r4\n";
	const uam::VcsCommandRunner svn = [&](const std::vector<std::string>& args, int)
	{
		if (args.front() == "info" && std::ranges::find(args, "last-changed-revision") != args.end()) return newest.empty() ? Exit(1, "svn: E170013: Unable to connect\n") : Exit(0, newest + "\n");
		if (args.front() == "info") return Exit(0, InfoXml("14", "^/branches/x"));
		if (args.front() == "svnversion") return Exit(0, version);
		if (args.front() == "status") return Exit(0, root_row);
		if (args.front() == "mergeinfo") return Exit(0, eligible);
		if (args.front() == "diff") return Exit(0, merge_pending ? "Property changes on: .\nModified: svn:mergeinfo\n   Merged /trunk:r3-5\n" : "Property changes on: .\nAdded: custom\n");
		updated = true;
		return Exit(0, "Updating '.':\nAt revision 14.\n");
	};
	const uam::VcsUpdateResult refused = uam::svn_history::Update(svn);
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT_EQ(refused.error, std::string(uam::svn_history::kUpdateDuringMerge));
	// The merge also left another root property in conflict: still a merge.
	root_row = " C      .\n";
	UAM_ASSERT_EQ(uam::svn_history::Update(svn).error, std::string(uam::svn_history::kUpdateDuringMerge));
	// Whether the branch has newer commits is unknown, so the update waits rather than guesses.
	newest.clear();
	UAM_ASSERT(uam::svn_history::Update(svn).error.find("E170013") != std::string::npos);
	UAM_ASSERT(!updated);
	// Newer commits on the merge's own branch: without them svn refuses the merge's commit, so this update runs.
	newest = "15";
	UAM_ASSERT(uam::svn_history::Update(svn).ok);
	UAM_ASSERT(updated);
	// One that was stopped leaves items behind although the root already says the newest revision; it can be run again.
	updated = false;
	version = "14:15M";
	UAM_ASSERT(uam::svn_history::Update(svn).ok);
	UAM_ASSERT(updated);
	// The newer commits are this same merge: nothing of it is left for the branch, so an update would only bury it under conflicts.
	updated = false;
	eligible.clear();
	UAM_ASSERT(uam::svn_history::Update(svn).error.find("Abort this merge, then update") != std::string::npos);
	UAM_ASSERT(!updated);
	// Another root property change is not a merge, so the update runs.
	newest = "14";
	version = "14M";
	merge_pending = false;
	UAM_ASSERT(uam::svn_history::Update(svn).ok);
	UAM_ASSERT(updated);
}

UAM_TEST(SvnUpdateTreatsABrokenExternalAsAWarningAndStillReportsConflicts)
{
	// What svn 1.14 and 1.15 print when an svn:externals definition cannot be reached: the working copy itself was updated.
	const std::string externals_output =
	    "Updating '.':\nC    a.txt\n   C d/x.txt\nU    y.txt\n"
	    "svn: warning: W205011: Error handling externals definition for 'ext':\n"
	    "svn: warning: W170013: Unable to connect to a repository at URL 'file:///missing'\n"
	    "Updated to revision 2.\nSummary of conflicts:\n  Text conflicts: 1\n  Tree conflicts: 1\n"
	    "svn: warning: W205011: Error handling externals definition for 'vendor/lib':\n"
	    "svn: E205011: Failure occurred processing one or more externals definitions\n";
	const uam::VcsCommandRunner externals = [&](const std::vector<std::string>& args, int) { return args.front() == "info" ? Exit(0, InfoXml("2", "^/trunk")) : Exit(1, externals_output); };
	const uam::VcsUpdateResult update = uam::svn_history::Update(externals);
	if (!update.ok) throw TestFailure(update.error);
	UAM_ASSERT(update.conflicts);
	UAM_ASSERT_EQ(update.revision, std::string("2"));
	UAM_ASSERT(update.warnings == std::vector<std::string>({"External 'ext' could not be updated.", "External 'vendor/lib' could not be updated."}));

	// Over SSH the runner keeps svn's stderr apart in `error`; the outcome and the externals are read from both.
	ProcessExecutionResult remote = Exit(1, "Updating '.':\nC    a.txt\nUpdated to revision 2.\n");
	remote.error = "svn: warning: W205011: Error handling externals definition for 'ext':\r\nsvn: warning: W170013: Unable to connect\r\nsvn: E205011: Failure occurred processing one or more externals definitions\r\n";
	const uam::VcsCommandRunner over_ssh = [&](const std::vector<std::string>& args, int) { return args.front() == "info" ? Exit(0, InfoXml("2", "^/trunk")) : remote; };
	const uam::VcsUpdateResult remote_update = uam::svn_history::Update(over_ssh);
	if (!remote_update.ok) throw TestFailure(remote_update.error);
	UAM_ASSERT(remote_update.conflicts);
	UAM_ASSERT(remote_update.warnings == std::vector<std::string>({"External 'ext' could not be updated."}));
	ProcessExecutionResult transport = remote;
	transport.error += " Remote process cleanup failed: lost connection";
	UAM_ASSERT(!uam::svn_history::UpdateFinished(transport));
	ProcessExecutionResult remote_locked = remote;
	remote_locked.error += "svn: E155004: Working copy '/x' locked.\n";
	UAM_ASSERT(!uam::svn_history::UpdateFinished(remote_locked));

	// Any other error, a stop or a timeout leaves the update unfinished, even next to E205011.
	ProcessExecutionResult locked = Exit(1, externals_output + "svn: E155004: Working copy '/x' locked.\n");
	UAM_ASSERT(!uam::svn_history::UpdateFinished(locked));
	ProcessExecutionResult late = Exit(1, externals_output);
	late.timed_out = true;
	UAM_ASSERT(!uam::svn_history::UpdateFinished(late));
	UAM_ASSERT(!uam::svn_history::UpdateFinished(Exit(1, "svn: warning: W205011: Error handling externals definition for 'ext':\n")));
	UAM_ASSERT(uam::svn_history::UpdateFinished(Exit(0, "Updating '.':\nAt revision 2.\n")));
	UAM_ASSERT(uam::svn_history::ExternalUpdateWarnings("svn: warning: W205011: Fehler bei Externals-Definition \xC2\xBB" "ext\xC2\xAB:\n") == std::vector<std::string>({"An external could not be updated."}));
}

UAM_TEST(SvnFailureSummaryNamesTheErrorRatherThanAnEarlierWarning)
{
	ProcessExecutionResult externals = Exit(1,
	    "svn: warning: W205011: Error handling externals definition for 'ext':\n"
	    "svn: warning: W170013: Unable to connect to a repository at URL 'file:///missing'\n"
	    "svn: E205011: Failure occurred processing one or more externals definitions\n");
	UAM_ASSERT_EQ(uam::SvnFailureSummary(externals), std::string("E205011: Failure occurred processing one or more externals definitions"));
	// Without an error the first warning is the summary, without its trailing colon.
	UAM_ASSERT_EQ(uam::SvnFailureSummary(Exit(1, "svn: warning: W205011: Error handling externals definition for 'ext':\n")), std::string("W205011: Error handling externals definition for 'ext'"));
	ProcessExecutionResult split = Exit(1, "svn: warning: W200017: Property 'svn:mergeinfo' not found.\n");
	split.error = "svn: E155004: Run 'svn cleanup' to remove locks.";
	UAM_ASSERT_EQ(uam::SvnFailureSummary(split), std::string("E155004: Run 'svn cleanup' to remove locks"));
}

UAM_TEST(SvnConflictLeftoversComeFromEachConflictedEntry)
{
	const std::string xml =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<info>\n"
	    // A text conflict in a subfolder: svn reports absolute paths beside the file.
	    "<entry\n   path=\"d/a &amp; b.txt\"\n   revision=\"2\"\n   kind=\"file\">\n<conflict\n   operation=\"update\"\n   type=\"text\">\n"
	    "<version\n   kind=\"file\"\n   path-in-repos=\"d/a &amp; b.txt\"/>\n"
	    "<prev-base-file>/Users/dev/wc/d/a &amp; b.txt.r1</prev-base-file>\n<prev-wc-file>/Users/dev/wc/d/a &amp; b.txt.mine</prev-wc-file>\n<cur-base-file>/Users/dev/wc/d/a &amp; b.txt.r2</cur-base-file>\n</conflict>\n</entry>\n"
	    // The workspace folder's own property conflict leaves its reject file inside it.
	    "<entry\n   path=\".\"\n   kind=\"dir\">\n<conflict\n   operation=\"update\"\n   type=\"property\">\n<prop-file>/Users/dev/wc/dir_conflicts.prej</prop-file>\n</conflict>\n</entry>\n"
	    // svn 1.14 names the `.rN` as the reject file of an item with both conflicts.
	    "<entry\n   kind=\"file\"\n   path=\"both.txt\">\n<conflict\n   type=\"text\">\n<prev-wc-file>/Users/dev/wc/both.txt.mine</prev-wc-file>\n<cur-base-file>/Users/dev/wc/both.txt.r2</cur-base-file>\n</conflict>\n"
	    "<conflict\n   type=\"property\">\n<prop-file>/Users/dev/wc/both.txt.r2</prop-file>\n</conflict>\n</entry>\n"
	    // Windows svn spells both the entry and its leftovers with backslashes.
	    "<entry\r\n   path=\"src\\main.c\"\r\n   kind=\"file\">\r\n<conflict\r\n   type=\"text\">\r\n<prev-wc-file>C:\\wc\\src\\main.c.working</prev-wc-file>\r\n<prev-base-file>C:\\wc\\src\\main.c.merge-left.r4</prev-base-file>\r\n</conflict>\r\n</entry>\r\n"
	    // A tree conflict leaves nothing behind.
	    "<entry\n   path=\"gone.txt\"\n   kind=\"file\">\n<tree-conflict\n   victim=\"gone.txt\"\n   action=\"delete\"\n   reason=\"edit\">\n</tree-conflict>\n</entry>\n</info>\n";
	const std::vector<std::string> leftovers = uam::svn_history::ParseConflictLeftovers(xml);
	UAM_ASSERT(leftovers == std::vector<std::string>({"d/a & b.txt.r1", "d/a & b.txt.mine", "d/a & b.txt.r2", "dir_conflicts.prej", "both.txt.mine", "both.txt.r2", "both.txt.prej", "src/main.c.merge-left.r4", "src/main.c.working"}));

	std::vector<std::vector<std::string>> calls;
	const uam::VcsCommandRunner svn = [&](const std::vector<std::string>& args, int)
	{
		calls.push_back(args);
		return Exit(0, xml);
	};
	const std::vector<uam::VcsChangedFile> files = {
	    {"d/a & b.txt", "C"}, {"d/a & b.txt.mine", "?"}, {"d/a & b.txt.r1", "?"}, {"d/a & b.txt.r2", "?"}, {"d/notes.txt", "?"},
	    {"both.txt", "CC"}, {"both.txt.prej", "?"}, {"src\\main.c", "C"}, {"src\\main.c.working", "?"}, {"gone.txt", "A  +  C"}, {"both.txt.mine", "M"}};
	std::vector<std::string> found;
	std::string error;
	UAM_ASSERT(uam::svn_history::ConflictLeftovers(svn, files, found, error));
	// Only unversioned rows are leftovers; a versioned file with a leftover's name stays listed.
	UAM_ASSERT(found == std::vector<std::string>({"d/a & b.txt.mine", "d/a & b.txt.r1", "d/a & b.txt.r2", "both.txt.prej", "src\\main.c.working"}));
	UAM_ASSERT_EQ(calls.size(), std::size_t{1});
	UAM_ASSERT(calls[0] == std::vector<std::string>({"info", "--xml", "--non-interactive", "--", "d/a & b.txt@", "both.txt@", "src\\main.c@", "gone.txt@"}));

	const uam::VcsCommandRunner failing = [](const std::vector<std::string>&, int) { return Exit(1, "svn: E155007: '/x' is not a working copy\n"); };
	UAM_ASSERT(!uam::svn_history::ConflictLeftovers(failing, files, found, error));
	UAM_ASSERT(error.find("E155007") != std::string::npos);
	// Nothing conflicted asks svn nothing.
	calls.clear();
	UAM_ASSERT(uam::svn_history::ConflictLeftovers(svn, {{"a.txt", "M"}, {"b.txt", "?"}}, found, error) && found.empty() && calls.empty());
}

UAM_TEST(SvnVersionReadsTheWorkingCopyRevisionRange)
{
	UAM_ASSERT_EQ(uam::svn_history::ParseSvnVersion("5"), std::string("5"));
	UAM_ASSERT_EQ(uam::svn_history::ParseSvnVersion("3:5\n"), std::string("3:5"));
	UAM_ASSERT_EQ(uam::svn_history::ParseSvnVersion("3:5MSP\r\n"), std::string("3:5"));
	UAM_ASSERT_EQ(uam::svn_history::ParseSvnVersion("4M"), std::string("4"));
	for (const char* none : {"", "Unversioned directory", "Uncommitted local addition, copy or move", "exported", "3:", ":5", "3:5X"})
		UAM_ASSERT(uam::svn_history::ParseSvnVersion(none).empty());
}

UAM_TEST(SvnResolveChecksThePathAndTheChoiceBeforeRunningSvn)
{
	std::vector<std::vector<std::string>> calls;
	std::string state = "C       we@ird.txt\n";
	const uam::VcsCommandRunner svn = [&](const std::vector<std::string>& args, int)
	{
		calls.push_back(args);
		return args.front() == "status" ? Exit(0, state) : Exit(0, "Resolved conflicted state of 'we@ird.txt'\n");
	};
	std::string output;
	UAM_ASSERT(uam::svn_history::Resolve(svn, "we@ird.txt", "theirs-full", output).empty());
	UAM_ASSERT(calls.back() == std::vector<std::string>({"resolve", "--non-interactive", "--accept", "theirs-full", "--", "we@ird.txt@"}));
	UAM_ASSERT_EQ(output, std::string("Resolved conflicted state of 'we@ird.txt'"));
	calls.clear();
	for (const char* path : {"", "../outside.txt", "/abs.txt", "C:\\abs.txt", "d/.svn/wc.db", "a\nb"})
		UAM_ASSERT(!uam::svn_history::Resolve(svn, path, "working", output).empty());
	UAM_ASSERT(!uam::svn_history::Resolve(svn, "we@ird.txt", "base", output).empty());
	UAM_ASSERT(calls.empty());
	// A tree conflict takes only `working`; a path that is no longer conflicted is not touched.
	state = "A  +  C we@ird.txt\n      >   local file edit, incoming file delete or move upon update\n";
	UAM_ASSERT(uam::svn_history::Resolve(svn, "we@ird.txt", "mine-full", output).find("tree conflict") != std::string::npos);
	UAM_ASSERT(uam::svn_history::Resolve(svn, "we@ird.txt", "working", output).empty());
	state = "M       we@ird.txt\n";
	UAM_ASSERT(uam::svn_history::Resolve(svn, "we@ird.txt", "working", output).find("no longer conflicted") != std::string::npos);
	UAM_ASSERT(std::ranges::count_if(calls, [](const std::vector<std::string>& args) { return args.front() == "resolve"; }) == 1);
}

UAM_TEST(VcsHistoryAndUpdateAreDeclinedForSystemsThatDoNotDeclareThem)
{
	uam::AppState app;
	ChatSession chat;
	chat.workspace_directory = fs::temp_directory_path().string();
	const uam::VcsCommitService vcs;
	app.settings.git_enabled = true;
	UAM_ASSERT(vcs.History(app, chat, uam::VcsType::Git, {}).error.find("Git history is not available") != std::string::npos);
	UAM_ASSERT(vcs.Update(app, chat, uam::VcsType::Git).error.find("Git update is not available") != std::string::npos);
	UAM_ASSERT(vcs.Resolve(app, chat, uam::VcsType::Git, "a.txt", "working").error.find("Git conflict resolution is not available") != std::string::npos);
	std::string error;
	(void)vcs.RevisionDiff(app, chat, uam::VcsType::Git, "1", "/a", &error);
	UAM_ASSERT(error.find("Git history is not available") != std::string::npos);

	app.settings.svn_enabled = false;
	UAM_ASSERT(vcs.History(app, chat, uam::VcsType::Svn, {}).error.find("disabled") != std::string::npos);
	UAM_ASSERT(vcs.Update(app, chat, uam::VcsType::Svn).error.find("disabled") != std::string::npos);
	UAM_ASSERT(vcs.Resolve(app, chat, uam::VcsType::Svn, "a.txt", "working").error.find("disabled") != std::string::npos);

	const auto declares = [](const uam::VcsType type, const uam::vcs::VcsCapability capability)
	{
		return uam::ranges::Contains(uam::VcsProviderFor(type).Declaration().capabilities, capability);
	};
	UAM_ASSERT(declares(uam::VcsType::Svn, uam::vcs::VcsCapability::History) && declares(uam::VcsType::Svn, uam::vcs::VcsCapability::Update));
	UAM_ASSERT(!declares(uam::VcsType::Git, uam::vcs::VcsCapability::History) && !declares(uam::VcsType::Git, uam::vcs::VcsCapability::Update));
	UAM_ASSERT(declares(uam::VcsType::Svn, uam::vcs::VcsCapability::Resolve) && !declares(uam::VcsType::Git, uam::vcs::VcsCapability::Resolve));
	UAM_ASSERT_EQ(std::string(uam::vcs::VcsCapabilityId(uam::vcs::VcsCapability::Resolve)), std::string("resolve"));
	UAM_ASSERT_EQ(std::string(uam::vcs::VcsCapabilityId(uam::vcs::VcsCapability::History)), std::string("history"));
	UAM_ASSERT_EQ(std::string(uam::vcs::VcsCapabilityId(uam::vcs::VcsCapability::Update)), std::string("update"));
}

UAM_TEST(SvnHistoryPagesARealRepositoryAcrossItsBranchPoint)
{
	if (!RealSvnAvailable()) return;
	SvnHistoryRepository repository;
	const uam::VcsCommitService vcs;

	uam::VcsHistoryRequest request;
	request.limit = 3;
	const uam::VcsHistoryPage first = vcs.History(repository.app, repository.chat, uam::VcsType::Svn, request);
	if (!first.error.empty()) throw TestFailure(first.error);
	// Revision 7 is newer than the working copy and still listed.
	UAM_ASSERT(Revisions(first) == std::vector<std::string>({"7", "6", "5"}));
	UAM_ASSERT_EQ(first.working_revision, std::string("6"));
	UAM_ASSERT_EQ(first.location, std::string("^/branches/feat"));
	UAM_ASSERT_EQ(first.next, std::string("4"));
	UAM_ASSERT_EQ(first.entries[1].message, std::string("branch edit"));
	UAM_ASSERT(!first.entries[1].author.empty() && first.entries[1].date.size() >= 20);
	UAM_ASSERT_EQ(first.entries[1].paths.size(), std::size_t{1});
	UAM_ASSERT_EQ(first.entries[1].paths[0].path, std::string("/branches/feat/") + SvnHistoryRepository::kOddName);
	UAM_ASSERT_EQ(first.entries[1].paths[0].action, std::string("M"));
	const uam::VcsHistoryPath& branch_point = first.entries[2].paths.at(0);
	UAM_ASSERT_EQ(branch_point.path, std::string("/branches/feat"));
	UAM_ASSERT_EQ(branch_point.copy_from_path, std::string("/trunk"));
	UAM_ASSERT_EQ(branch_point.copy_from_revision, std::string("4"));

	// History continues on trunk before the copy.
	request.before = first.next;
	const uam::VcsHistoryPage second = vcs.History(repository.app, repository.chat, uam::VcsType::Svn, request);
	UAM_ASSERT(Revisions(second) == std::vector<std::string>({"4", "3", "2"}));
	UAM_ASSERT_EQ(second.next, std::string("1"));
	UAM_ASSERT(second.working_revision.empty());
	UAM_ASSERT_EQ(second.entries[2].message, std::string("add files\n\nwith <markup> & \"quotes\""));
	request.before = second.next;
	const uam::VcsHistoryPage last = vcs.History(repository.app, repository.chat, uam::VcsType::Svn, request);
	UAM_ASSERT(Revisions(last) == std::vector<std::string>({"1"}));
	UAM_ASSERT(last.next.empty());

	request.before.clear();
	request.search = "delete";
	UAM_ASSERT(Revisions(vcs.History(repository.app, repository.chat, uam::VcsType::Svn, request)) == std::vector<std::string>({"4"}));

	std::stop_source stopped;
	stopped.request_stop();
	UAM_ASSERT(!vcs.History(repository.app, repository.chat, uam::VcsType::Svn, {}, stopped.get_token()).error.empty());
}

UAM_TEST(SvnRevisionDiffShowsEditsAdditionsDeletionsAndOddNames)
{
	if (!RealSvnAvailable()) return;
	SvnHistoryRepository repository;
	const uam::VcsCommitService vcs;
	const auto diff = [&](const std::string& revision, const std::string& path)
	{
		std::string error;
		const std::string patch = vcs.RevisionDiff(repository.app, repository.chat, uam::VcsType::Svn, revision, path, &error);
		if (!error.empty()) throw TestFailure(error);
		return patch;
	};
	UAM_ASSERT(diff("2", "/trunk/a.txt").find("+one") != std::string::npos);
	UAM_ASSERT(diff("3", "/trunk/a.txt").find("+two") != std::string::npos);
	const std::string deleted = diff("4", "/trunk/a.txt");
	UAM_ASSERT(deleted.find("-one") != std::string::npos && deleted.find("-two") != std::string::npos);
	UAM_ASSERT(diff("6", std::string("/branches/feat/") + SvnHistoryRepository::kOddName).find("+y") != std::string::npos);
	// A copied folder has no text of its own to show.
	UAM_ASSERT(diff("5", "/branches/feat").find("@@") == std::string::npos);

	std::string error;
	UAM_ASSERT(vcs.RevisionDiff(repository.app, repository.chat, uam::VcsType::Svn, "3", "/trunk/never-existed.txt", &error).empty());
	UAM_ASSERT(!error.empty());
}

UAM_TEST(SvnUpdateBringsInNewRevisionsAndPostponesAConflict)
{
	if (!RealSvnAvailable()) return;
	SvnHistoryRepository repository;
	const uam::VcsCommitService vcs;
	const uam::VcsUpdateResult clean = vcs.Update(repository.app, repository.chat, uam::VcsType::Svn);
	if (!clean.ok) throw TestFailure(clean.error);
	UAM_ASSERT(!clean.conflicts);
	UAM_ASSERT_EQ(clean.revision, std::string("7"));
	UAM_ASSERT(fs::is_directory(repository.checkout / "incoming"));

	// Another working copy commits to the same line that this one edits locally.
	const fs::path other = repository.temp.root / "other";
	Svn(repository.temp.root, {"checkout", repository.url + "/branches/feat", other.string()});
	UAM_ASSERT(uam::io::WriteTextFile(other / SvnHistoryRepository::kOddName, "theirs\n"));
	Svn(other, {"commit", "-m", "their edit"});
	UAM_ASSERT(uam::io::WriteTextFile(repository.checkout / SvnHistoryRepository::kOddName, "mine\n"));
	const uam::VcsUpdateResult conflicted = vcs.Update(repository.app, repository.chat, uam::VcsType::Svn);
	if (!conflicted.ok) throw TestFailure(conflicted.error);
	UAM_ASSERT(conflicted.conflicts);
	UAM_ASSERT_EQ(conflicted.revision, std::string("8"));
	// The local edit is kept for the user to resolve; nothing was committed or discarded.
	UAM_ASSERT(uam::io::ReadTextFile(repository.checkout / SvnHistoryRepository::kOddName).find("mine") != std::string::npos);
	const uam::VcsCommitStatus status = vcs.Status(repository.app, repository.chat, uam::VcsType::Svn, false);
	UAM_ASSERT(std::ranges::any_of(status.changed_files, [](const uam::VcsChangedFile& file) { return file.status.starts_with("C"); }));
}

UAM_TEST(SvnUpdateOntoAnUntrackedItemKeepsBothVersions)
{
	if (!RealSvnAvailable()) return;
	TempDir temp("uam-svn-blocked-add");
	const fs::path repository = temp.root / "repository";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
	const std::string generic = repository.generic_string();
	const std::string url = "file://" + std::string(generic.starts_with('/') ? "" : "/") + generic;
	const fs::path mine = temp.root / "mine";
	const fs::path theirs = temp.root / "theirs";
	Svn(temp.root, {"mkdir", "-m", "layout", url + "/trunk", url + "/trunk/d"});
	Svn(temp.root, {"checkout", url + "/trunk", mine.string()});
	Svn(temp.root, {"checkout", url + "/trunk", theirs.string()});
	const std::vector<std::string> files = {"d/keep@2 x.txt", "take.txt", "same.txt"};
	for (const std::string& file : files) UAM_ASSERT(uam::io::WriteTextFile(theirs / file, "theirs\n"));
	for (const char* folder : {"keep", "take"})
	{
		fs::create_directories(theirs / folder);
		UAM_ASSERT(uam::io::WriteTextFile(theirs / folder / "x.txt", "theirs\n"));
	}
	fs::create_directories(theirs / "file-here");
	Svn(theirs, {"add", "--force", "."});
	Svn(theirs, {"propset", "note", "kept", "d/keep@2 x.txt@"});
	Svn(theirs, {"commit", "-m", "they add these"});
	// A later edit, so going back to just before the item existed is not simply one revision back.
	UAM_ASSERT(uam::io::WriteTextFile(theirs / files[0], "theirs again\n"));
	Svn(theirs, {"commit", "-m", "they edit one"});

	for (const std::string& file : files) UAM_ASSERT(uam::io::WriteTextFile(mine / file, file == "same.txt" ? "theirs\n" : "mine\n"));
	UAM_ASSERT(uam::io::WriteTextFile(mine / "file-here", "mine\n"));
	UAM_ASSERT(uam::io::WriteTextFile(mine / "take.txt.local", "older\n"));
	for (const char* folder : {"keep", "take"})
	{
		fs::create_directories(mine / folder);
		UAM_ASSERT(uam::io::WriteTextFile(mine / folder / "x.txt", "mine\n"));
		// Ignored by svn's defaults, so it must be moved along on purpose.
		UAM_ASSERT(uam::io::WriteTextFile(mine / folder / "built.o", "object"));
	}

	uam::AppState app;
	app.settings.svn_enabled = true;
	ChatSession chat;
	chat.workspace_directory = mine.string();
	const uam::VcsCommitService vcs;
	const uam::VcsUpdateResult update = vcs.Update(app, chat, uam::VcsType::Svn);
	if (!update.ok) throw TestFailure(update.error);
	UAM_ASSERT(update.conflicts);
	const auto status_of = [&](std::string path)
	{
#if defined(_WIN32)
		std::ranges::replace(path, '/', '\\');
#endif
		const uam::VcsCommitStatus status = vcs.Status(app, chat, uam::VcsType::Svn, false);
		const auto row = std::ranges::find(status.changed_files, path, &uam::VcsChangedFile::path);
		return row == status.changed_files.end() ? uam::VcsChangedFile{} : *row;
	};
	const auto resolve = [&](const std::string& path, const std::string& accept)
	{
		const uam::VcsResolveResult result = vcs.Resolve(app, chat, uam::VcsType::Svn, path, accept);
		if (!result.ok) throw TestFailure(path + ": " + result.error);
		return result.output;
	};
	const auto text = [&](const std::string& path) { return uam::strings::Trim(uam::io::ReadTextFile(mine / path)); };
	for (const char* path : {"d/keep@2 x.txt", "take.txt", "same.txt", "keep", "take", "file-here"})
	{
		UAM_ASSERT(status_of(path).blocks_incoming && uam::svn_history::IsConflicted(status_of(path)));
		// As it is, the repository's item is scheduled for deletion.
		const uam::VcsResolveResult as_is = vcs.Resolve(app, chat, uam::VcsType::Svn, path, "working");
		UAM_ASSERT(!as_is.ok && as_is.error.find("would delete the repository's") != std::string::npos);
	}

	resolve(files[0], "mine-full");
	UAM_ASSERT_EQ(status_of(files[0]).status, std::string("M"));
	UAM_ASSERT(!status_of(files[0]).blocks_incoming);
	UAM_ASSERT_EQ(text(files[0]), std::string("mine"));
	resolve("same.txt", "mine-full");
	UAM_ASSERT(status_of("same.txt").path.empty());
	resolve("keep", "mine-full");
	UAM_ASSERT(status_of("keep").path.empty());
	UAM_ASSERT_EQ(status_of("keep/x.txt").status, std::string("M"));
	UAM_ASSERT_EQ(text("keep/x.txt"), std::string("mine"));
	UAM_ASSERT(fs::exists(mine / "keep" / "built.o"));

	UAM_ASSERT(resolve("take.txt", "theirs-full").find("'take.txt.local-2'") != std::string::npos);
	UAM_ASSERT_EQ(text("take.txt"), std::string("theirs"));
	UAM_ASSERT_EQ(text("take.txt.local"), std::string("older"));
	UAM_ASSERT_EQ(text("take.txt.local-2"), std::string("mine"));
	UAM_ASSERT_EQ(status_of("take.txt.local-2").status, std::string("?"));
	resolve("take", "theirs-full");
	UAM_ASSERT(status_of("take").path.empty() && status_of("take/x.txt").path.empty());
	UAM_ASSERT_EQ(text("take/x.txt"), std::string("theirs"));
	UAM_ASSERT_EQ(text("take.local/x.txt"), std::string("mine"));
	UAM_ASSERT_EQ(text("take.local/built.o"), std::string("object"));
	UAM_ASSERT(!fs::exists(mine / "take" / "built.o"));

	// A file cannot become an edit of a folder: nothing is lost and the choice is still open.
	const uam::VcsResolveResult mismatch = vcs.Resolve(app, chat, uam::VcsType::Svn, "file-here", "mine-full");
	UAM_ASSERT(!mismatch.ok && mismatch.error.find("folder in the repository and a file here") != std::string::npos);
	UAM_ASSERT(status_of("file-here").blocks_incoming);
	resolve("file-here", "theirs-full");
	UAM_ASSERT(fs::is_directory(mine / "file-here"));
	UAM_ASSERT_EQ(text("file-here.local"), std::string("mine"));

	// Nothing is left that a commit would delete.
	Svn(mine, {"commit", "-m", "my versions"});
	Svn(theirs, {"update"});
	for (const char* path : {"take.txt", "same.txt", "take/x.txt", "file-here"}) UAM_ASSERT(fs::exists(theirs / path));
	UAM_ASSERT_EQ(uam::strings::Trim(uam::io::ReadTextFile(theirs / files[0])), std::string("mine"));
}

UAM_TEST(SvnUntrackedItemConflictsResolveInSubfoldersAndNextToOtherWorkingCopies)
{
	if (!RealSvnAvailable()) return;
	TempDir temp("uam-svn-blocked-sub");
	const fs::path repository = temp.root / "repository";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
	const std::string generic = repository.generic_string();
	const std::string url = "file://" + std::string(generic.starts_with('/') ? "" : "/") + generic;
	const fs::path mine = temp.root / "mine";
	const fs::path theirs = temp.root / "theirs";
	Svn(temp.root, {"mkdir", "-m", "layout", url + "/trunk", url + "/trunk/d", url + "/other", url + "/other/inner"});
	Svn(temp.root, {"checkout", url + "/trunk", mine.string()});
	Svn(temp.root, {"checkout", url + "/trunk", theirs.string()});
	fs::create_directories(theirs / "d" / "lib");
	UAM_ASSERT(uam::io::WriteTextFile(theirs / "d" / "lib" / "a.txt", "theirs\n"));
	UAM_ASSERT(uam::io::WriteTextFile(theirs / "d" / "n.txt", "theirs\n"));
	UAM_ASSERT(uam::io::WriteTextFile(theirs / "d" / "again.txt", "first\n"));
	Svn(theirs, {"add", "--force", "."});
	Svn(theirs, {"commit", "-m", "they add these"});
	// The same name again in one commit is another item, so the revision before it still has one.
	Svn(theirs, {"delete", "d/again.txt"});
	UAM_ASSERT(uam::io::WriteTextFile(theirs / "d" / "again.txt", "second\n"));
	Svn(theirs, {"add", "d/again.txt"});
	Svn(theirs, {"commit", "-m", "they replace one"});
	UAM_ASSERT(uam::io::WriteTextFile(mine / "d" / "n.txt", "mine\n"));
	UAM_ASSERT(uam::io::WriteTextFile(mine / "d" / "again.txt", "mine\n"));
	fs::create_directories(mine / "d" / "lib");
	UAM_ASSERT(uam::io::WriteTextFile(mine / "d" / "lib" / "a.txt", "mine\n"));
	Svn(temp.root, {"checkout", url + "/other", (mine / "d" / "lib" / "nested").string()});

	uam::AppState app;
	app.settings.svn_enabled = true;
	ChatSession chat;
	chat.workspace_directory = (mine / "d").string();
	const uam::VcsCommitService vcs;
	const uam::VcsUpdateResult update = vcs.Update(app, chat, uam::VcsType::Svn);
	if (!update.ok) throw TestFailure(update.error);
	const auto status_of = [&](const std::string& path)
	{
		const uam::VcsCommitStatus status = vcs.Status(app, chat, uam::VcsType::Svn, false);
		const auto row = std::ranges::find(status.changed_files, path, &uam::VcsChangedFile::path);
		return row == status.changed_files.end() ? uam::VcsChangedFile{} : *row;
	};
	const uam::VcsResolveResult taken = vcs.Resolve(app, chat, uam::VcsType::Svn, "n.txt", "theirs-full");
	if (!taken.ok) throw TestFailure(taken.error);
	UAM_ASSERT_EQ(uam::strings::Trim(uam::io::ReadTextFile(mine / "d" / "n.txt")), std::string("theirs"));
	UAM_ASSERT_EQ(uam::strings::Trim(uam::io::ReadTextFile(mine / "d" / "n.txt.local")), std::string("mine"));
	const uam::VcsResolveResult kept = vcs.Resolve(app, chat, uam::VcsType::Svn, "again.txt", "mine-full");
	if (!kept.ok) throw TestFailure(kept.error);
	UAM_ASSERT_EQ(status_of("again.txt").status, std::string("M"));

	// Whether svn can move a folder with another working copy in it depends on that copy; either way nothing is lost or left to be deleted.
	UAM_ASSERT(uam::io::WriteTextFile(mine / "d" / "lib" / "nested" / "inner" / "new.txt", "mine\n"));
	const uam::VcsResolveResult nested = vcs.Resolve(app, chat, uam::VcsType::Svn, "lib", "theirs-full");
	if (nested.ok)
	{
		UAM_ASSERT_EQ(uam::strings::Trim(uam::io::ReadTextFile(mine / "d" / "lib.local" / "a.txt")), std::string("mine"));
		UAM_ASSERT(fs::exists(mine / "d" / "lib.local" / "nested"));
		UAM_ASSERT(status_of("lib").path.empty());
	}
	else
	{
		UAM_ASSERT(status_of("lib").blocks_incoming);
		UAM_ASSERT_EQ(uam::strings::Trim(uam::io::ReadTextFile(mine / "d" / "lib" / "a.txt")), std::string("mine"));
		UAM_ASSERT(fs::exists(mine / "d" / "lib" / "nested"));
		const uam::VcsResolveResult mine_kept = vcs.Resolve(app, chat, uam::VcsType::Svn, "lib", "mine-full");
		if (!mine_kept.ok) throw TestFailure(mine_kept.error);
	}
	Svn(mine, {"commit", "-m", "my versions"});
	Svn(theirs, {"update"});
	UAM_ASSERT(fs::exists(theirs / "d" / "lib" / "a.txt") && fs::exists(theirs / "d" / "n.txt") && fs::exists(theirs / "d" / "again.txt"));
}

UAM_TEST(SvnResolveNeverLeavesAnUntrackedItemAsADeletionWhenAStepFails)
{
	const std::string info = "<entry kind=\"file\" path=\"a.txt\" revision=\"5\"><tree-conflict victim=\"a.txt\" reason=\"unversioned\" action=\"add\" operation=\"update\">"
	                         "<version side=\"source-right\" kind=\"file\" revision=\"5\" path-in-repos=\"trunk/a.txt\"/></tree-conflict></entry>";
	std::vector<std::vector<std::string>> calls;
	std::string failing;
	const uam::VcsCommandRunner svn = [&](const std::vector<std::string>& args, int)
	{
		calls.push_back(args);
		if (args.front() == failing) return Exit(1, "svn: E170013: Unable to connect");
		if (args.front() == "status") return Exit(0, args[1] == "--verbose" ? "" : "D     C a.txt\n");
		if (args.front() == "info") return Exit(0, info);
		if (args.front() == "log" && args.back().ends_with("@3")) return Exit(1, "svn: E160013: File not found: revision 3");
		if (args.front() == "log") return Exit(0, "<log><logentry revision=\"4\"></logentry></log>");
		return Exit(0, "");
	};
	std::string output;
	// Going back fails, so the local item is made a replacement; when only the last step fails, the conflict comes back.
	failing = "update";
	UAM_ASSERT(uam::svn_history::Resolve(svn, "a.txt", "mine-full", output).find("Your version of 'a.txt' was kept") != std::string::npos);
	UAM_ASSERT(calls.back().front() == "add");
	calls.clear();
	failing = "move";
	UAM_ASSERT(uam::svn_history::Resolve(svn, "a.txt", "theirs-full", output).find("the conflict is still there") != std::string::npos);
	UAM_ASSERT(calls.back() == std::vector<std::string>({"update", "--non-interactive", "--ignore-externals", "--accept", "postpone", "--revision", "5", "--", "a.txt@"}));
	// When the server cannot say where to go back to, the conflict is not touched.
	calls.clear();
	failing = "log";
	UAM_ASSERT(!uam::svn_history::Resolve(svn, "a.txt", "mine-full", output).empty());
	UAM_ASSERT(calls.back().front() == "log");
}

UAM_TEST(SvnUpdatePastABrokenExternalHidesConflictLeftoversAndResolves)
{
	if (!RealSvnAvailable()) return;
	TempDir temp("uam-svn-conflicts");
	const fs::path repository = temp.root / "repository";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
	const std::string generic = repository.generic_string();
	const std::string url = "file://" + std::string(generic.starts_with('/') ? "" : "/") + generic;
	const fs::path mine = temp.root / "mine";
	const fs::path theirs = temp.root / "theirs";
	Svn(temp.root, {"checkout", url, mine.string()});
	fs::create_directories(mine / "d");
	UAM_ASSERT(uam::io::WriteTextFile(mine / "a.txt", "a\n"));
	UAM_ASSERT(uam::io::WriteTextFile(mine / "d" / "x.txt", "x\n"));
	Svn(mine, {"add", "--", "a.txt", "d"});
	Svn(mine, {"commit", "-m", "start"});
	// The other copy edits a.txt, deletes d/x.txt and adds an external whose repository does not exist.
	Svn(temp.root, {"checkout", url, theirs.string()});
	UAM_ASSERT(uam::io::WriteTextFile(theirs / "a.txt", "theirs\n"));
	Svn(theirs, {"delete", "--", "d/x.txt"});
	Svn(theirs, {"propset", "svn:externals", "ext " + url + "-missing", "."});
	Svn(theirs, {"commit", "-m", "theirs"});
	UAM_ASSERT(uam::io::WriteTextFile(mine / "a.txt", "mine\n"));
	UAM_ASSERT(uam::io::WriteTextFile(mine / "d" / "x.txt", "x\nmine\n"));

	uam::AppState app;
	app.settings.svn_enabled = true;
	ChatSession chat;
	chat.workspace_directory = mine.string();
	const uam::VcsCommitService vcs;
	// svn exits 1 (E205011) here although the working copy was updated: the update reports it, its conflicts and the external.
	const uam::VcsUpdateResult update = vcs.Update(app, chat, uam::VcsType::Svn);
	if (!update.ok) throw TestFailure(update.error);
	UAM_ASSERT(update.conflicts);
	UAM_ASSERT_EQ(update.revision, std::string("2"));
	UAM_ASSERT_EQ(update.warnings.size(), std::size_t{1});
	UAM_ASSERT(update.warnings[0].ends_with("ext' could not be updated."));

	uam::VcsCommitStatus status = vcs.Status(app, chat, uam::VcsType::Svn, false);
	// Rows keep svn's own spelling, which uses `\` on Windows.
	const auto row = [&](std::string path)
	{
#if defined(_WIN32)
		std::ranges::replace(path, '/', '\\');
#endif
		return std::ranges::find(status.changed_files, path, &uam::VcsChangedFile::path);
	};
	UAM_ASSERT(row("a.txt") != status.changed_files.end() && row("a.txt")->status == "C");
	UAM_ASSERT(row("d/x.txt") != status.changed_files.end() && uam::svn_history::IsConflicted(*row("d/x.txt")) && row("d/x.txt")->status.front() != 'C');
	for (const char* leftover : {"a.txt.mine", "a.txt.r1", "a.txt.r2"})
	{
		UAM_ASSERT(fs::exists(mine / leftover));
		UAM_ASSERT(row(leftover) == status.changed_files.end());
		UAM_ASSERT(std::ranges::find(status.conflict_leftovers, std::string(leftover)) != status.conflict_leftovers.end());
	}
	UAM_ASSERT(!status.conflict_leftovers_unknown);

#if !defined(_WIN32)
	{
		// When svn cannot say which files are leftovers, they stay listed but no new file can be committed.
		const fs::path tools = temp.root / "tools";
		fs::create_directories(tools);
		const std::string real = uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand("command -v svn").output);
		UAM_ASSERT(!real.empty());
		UAM_ASSERT(uam::io::WriteTextFile(tools / "svn", "#!/bin/sh\nif [ \"$1\" = info ] && [ \"$2\" = --xml ]; then echo 'svn: E170013: scripted failure' >&2; exit 1; fi\nexec \"" + real + "\" \"$@\"\n"));
		fs::permissions(tools / "svn", fs::perms::owner_all);
		const std::string inherited = uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
		ScopedEnvVar path("PATH", tools.string() + ":" + inherited);
		const uam::VcsCommitStatus unknown = vcs.Status(app, chat, uam::VcsType::Svn, false);
		UAM_ASSERT(unknown.conflict_leftovers_unknown);
		UAM_ASSERT(unknown.warning.find("E170013") != std::string::npos);
		UAM_ASSERT(std::ranges::find(unknown.changed_files, std::string("a.txt.mine"), &uam::VcsChangedFile::path) != unknown.changed_files.end());
		UAM_ASSERT(uam::io::WriteTextFile(mine / "other.txt", "other\n"));
		const uam::VcsCommitResult refused = vcs.Commit(app, chat, uam::VcsType::Svn, "unknown", {"other.txt"});
		UAM_ASSERT(!refused.ok);
		UAM_ASSERT(refused.error.find("could not read its conflict details") != std::string::npos);
		fs::remove(mine / "other.txt");
	}
#endif

	// A scripted or stale selection of a leftover is refused before anything is scheduled; a real new file still commits.
	const uam::VcsCommitResult leaked = vcs.Commit(app, chat, uam::VcsType::Svn, "leak", {"a.txt.r2"});
	UAM_ASSERT(!leaked.ok);
	UAM_ASSERT(leaked.error.find("left beside a conflict") != std::string::npos);
	UAM_ASSERT(uam::io::WriteTextFile(mine / "new.txt", "new\n"));
	const uam::VcsCommitResult added = vcs.Commit(app, chat, uam::VcsType::Svn, "add new", {"new.txt"});
	if (!added.ok) throw TestFailure(added.error);
	const ProcessExecutionResult listed = uam::RunSvn(temp.root, {"list", "--non-interactive", "--", url});
	UAM_ASSERT(listed.output.find("new.txt") != std::string::npos);
	UAM_ASSERT(listed.output.find("a.txt.r2") == std::string::npos && listed.output.find("a.txt.mine") == std::string::npos);
	// new.txt is at r3 while the rest of the working copy is still at r2.
	status = vcs.Status(app, chat, uam::VcsType::Svn, false);
	UAM_ASSERT_EQ(status.branch_or_revision, std::string("2:3"));

#if !defined(_WIN32)
	// A path that leads out of the workspace through a link is refused before svn runs, whatever it points at.
	fs::create_directory_symlink(theirs, mine / "elsewhere");
	UAM_ASSERT_EQ(vcs.Resolve(app, chat, uam::VcsType::Svn, "elsewhere/a.txt", "working").error, std::string("Select a conflicted path in this workspace."));
	fs::remove(mine / "elsewhere");
#endif
	// Whole-file choices apply to the text conflict; the tree conflict accepts only the working copy as it is.
	UAM_ASSERT(vcs.Resolve(app, chat, uam::VcsType::Svn, "d/x.txt", "theirs-full").error.find("tree conflict") != std::string::npos);
	const uam::VcsResolveResult tree = vcs.Resolve(app, chat, uam::VcsType::Svn, "d/x.txt", "working");
	if (!tree.ok) throw TestFailure(tree.error);
	const uam::VcsResolveResult text = vcs.Resolve(app, chat, uam::VcsType::Svn, "a.txt", "theirs-full");
	if (!text.ok) throw TestFailure(text.error);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(mine / "a.txt"), std::string("theirs\n"));
	UAM_ASSERT(!fs::exists(mine / "a.txt.mine") && !fs::exists(mine / "a.txt.r2"));
	UAM_ASSERT(vcs.Resolve(app, chat, uam::VcsType::Svn, "a.txt", "working").error.find("no longer conflicted") != std::string::npos);
	status = vcs.Status(app, chat, uam::VcsType::Svn, false);
	UAM_ASSERT(std::ranges::none_of(status.changed_files, [](const uam::VcsChangedFile& file) { return uam::svn_history::IsConflicted(file); }));
	UAM_ASSERT(status.conflict_leftovers.empty());

	// Update in a folder SVN does not track would report "At revision N." and change nothing; it is refused.
	fs::create_directories(mine / "scratch");
	ChatSession untracked;
	untracked.workspace_directory = (mine / "scratch").string();
	UAM_ASSERT_EQ(vcs.Update(app, untracked, uam::VcsType::Svn).error, std::string(uam::svn_history::kNotVersionedFolder));
}

namespace
{
	/// Scripted svn for the origin comparison: a branch copied in r20 from `/trunk a@19`, with switches for what fails.
	struct OriginScript
	{
		std::string relative_url = "^/branches/feat%20x";
		bool copied = true;
		bool mergeinfo_works = true;
		bool origin_exists = true;
		std::string recorded_merges;
		std::vector<std::vector<std::string>> calls;

		uam::VcsCommandRunner Runner()
		{
			return [this](const std::vector<std::string>& args, int)
			{
				calls.push_back(args);
				if (args.front() == "info") return Exit(0, InfoXml("31", relative_url));
				if (args.front() == "log" && Has(args, "0:HEAD"))
					return Exit(0, copied
					    ? "<log>\n<logentry\n   revision=\"20\">\n<author>dev</author>\n<paths>\n<path\n   kind=\"dir\"\n   copyfrom-path=\"/trunk a\"\n   copyfrom-rev=\"19\"\n   action=\"A\">/branches/feat x</path>\n</paths>\n<msg>branch</msg>\n</logentry>\n</log>\n"
					    : "<log>\n<logentry\n   revision=\"1\">\n<paths>\n<path\n   kind=\"dir\"\n   action=\"A\">/trunk a</path>\n</paths>\n<msg>start</msg>\n</logentry>\n</log>\n");
				if (args.front() == "mergeinfo") return mergeinfo_works ? Exit(0, "r24\r\nr27*\r\nr22\r\n") : Exit(1, "svn: E195016: merge tracking not supported\n");
				if (args.front() == "log" && Has(args, "--quiet")) return origin_exists ? Exit(0, LogXml(27, 21)) : Exit(1, "svn: E160013: '/trunk a' path not found\n");
				if (args.front() == "propget") return recorded_merges.empty() ? Exit(1, "svn: warning: W200017: Property 'svn:mergeinfo' not found\n") : Exit(0, recorded_merges);
				if (args.front() == "log" && Has(args, "HEAD:0")) return Exit(0, LogXml(31, 29) + LogXml(20, 18));
				if (args.front() == "log")
				{
					// One `--revision N` per requested revision, answered in the order asked.
					std::string xml;
					for (std::size_t index = 0; index + 1 < args.size(); ++index)
						if (args[index] == "--revision") xml += LogXml(std::stoi(args[index + 1]), std::stoi(args[index + 1]));
					return Exit(0, xml);
				}
				return Exit(1, "svn: E000000: unexpected\n");
			};
		}
	};
} // namespace

UAM_TEST(SvnOriginSummaryFindsTheCopyPointAndTheOriginsRevisions)
{
	OriginScript script;
	script.recorded_merges = "/trunk a:20-23\n";
	const uam::VcsOriginReply summary = uam::svn_history::Origin(script.Runner(), {});
	UAM_ASSERT(summary.error.empty());
	UAM_ASSERT_EQ(summary.branch_path, std::string("/branches/feat x"));
	UAM_ASSERT_EQ(summary.origin_path, std::string("/trunk a"));
	UAM_ASSERT_EQ(summary.copy_revision, std::string("20"));
	UAM_ASSERT_EQ(summary.origin_revision, std::string("19"));
	UAM_ASSERT(summary.behind_revisions == std::vector<std::string>({"27", "24", "22"}));
	UAM_ASSERT(summary.merges_recorded && !summary.behind_from_log);
	// Records the branch inherited from its origin say nothing about merges from the origin.
	OriginScript inherited;
	inherited.recorded_merges = "/branches/other:3-8\n/trunk another:2-9\n";
	UAM_ASSERT(!uam::svn_history::Origin(inherited.Runner(), {}).merges_recorded);
	const auto mergeinfo = std::ranges::find_if(script.calls, [](const std::vector<std::string>& args) { return args.front() == "mergeinfo"; });
	UAM_ASSERT(*mergeinfo == std::vector<std::string>({"mergeinfo", "--show-revs", "eligible", "--recursive", "--non-interactive", "--", "^/trunk%20a@HEAD", "^/branches/feat%20x@HEAD"}));

	// A working copy of a folder inside the branch is compared with the same folder inside the origin.
	OriginScript inside;
	inside.relative_url = "^/branches/feat%20x/src/app";
	const uam::VcsOriginReply nested = uam::svn_history::Origin(inside.Runner(), {});
	UAM_ASSERT_EQ(nested.origin_path, std::string("/trunk a/src/app"));
	UAM_ASSERT_EQ(nested.branch_path, std::string("/branches/feat x/src/app"));

	// A main line has no origin; that is an answer, not an error, and nothing else is asked of svn.
	OriginScript trunk;
	trunk.relative_url = "^/trunk%20a";
	trunk.copied = false;
	const uam::VcsOriginReply none = uam::svn_history::Origin(trunk.Runner(), {});
	UAM_ASSERT(none.error.empty() && none.origin_path.empty() && none.behind_revisions.empty());
	UAM_ASSERT_EQ(trunk.calls.size(), std::size_t{2});

	// Its own revisions since the copy come from its log, which carries on into the origin: the page ends at the copy.
	OriginScript own;
	uam::VcsOriginRequest ahead;
	ahead.view = "ahead";
	const uam::VcsOriginReply page = uam::svn_history::Origin(own.Runner(), ahead);
	UAM_ASSERT(Revisions(page.page) == std::vector<std::string>({"31", "30", "29"}));
	UAM_ASSERT(page.page.next.empty());
}

UAM_TEST(SvnOriginBehindFallsBackToTheOriginLogWithoutMergeTracking)
{
	OriginScript script;
	script.mergeinfo_works = false;
	const uam::VcsOriginReply summary = uam::svn_history::Origin(script.Runner(), {});
	UAM_ASSERT(summary.error.empty());
	UAM_ASSERT(summary.behind_from_log && !summary.merges_recorded);
	// Every origin revision after the one that was copied.
	UAM_ASSERT_EQ(summary.behind_revisions.size(), std::size_t{7});
	UAM_ASSERT_EQ(summary.behind_revisions.front(), std::string("27"));
	const auto fallback = std::ranges::find_if(script.calls, [](const std::vector<std::string>& args) { return args.front() == "log" && Has(args, "--quiet") && args.back() == "^/trunk%20a@HEAD"; });
	UAM_ASSERT(fallback != script.calls.end() && Has(*fallback, "HEAD:20"));

	// The origin was deleted: the copy point is still known and the origin's side is simply empty.
	OriginScript gone;
	gone.mergeinfo_works = false;
	gone.origin_exists = false;
	const uam::VcsOriginReply partial = uam::svn_history::Origin(gone.Runner(), {});
	UAM_ASSERT(partial.error.empty());
	UAM_ASSERT_EQ(partial.copy_revision, std::string("20"));
	UAM_ASSERT(partial.behind_revisions.empty() && !partial.behind_from_log);
}

UAM_TEST(SvnOriginBehindPageKeepsOnlyTheRequestedRevisions)
{
	OriginScript script;
	uam::VcsOriginRequest request;
	request.view = "behind";
	request.revisions = {"22", "27", "24"};
	const uam::VcsOriginReply page = uam::svn_history::Origin(script.Runner(), request);
	UAM_ASSERT(page.error.empty());
	UAM_ASSERT(Revisions(page.page) == std::vector<std::string>({"27", "24", "22"}));
	// Each revision is asked for by itself, so nothing between them is read.
	UAM_ASSERT(script.calls.back() == std::vector<std::string>({"log", "--xml", "--verbose", "--non-interactive", "--revision", "22", "--revision", "27", "--revision", "24", "--", "^/trunk%20a@HEAD"}));

	for (const std::string& bad : {std::string("HEAD"), std::string("27 --revprop"), std::string("-1")})
	{
		OriginScript refused;
		request.revisions = {"27", bad};
		UAM_ASSERT(!uam::svn_history::Origin(refused.Runner(), request).error.empty());
		// Refused before svn is asked anything.
		UAM_ASSERT(refused.calls.empty());
	}
}

UAM_TEST(SvnOriginComparesARealBranchWithItsTrunk)
{
	if (!RealSvnAvailable()) return;
	SvnHistoryRepository repository;
	const uam::VcsCommitService vcs;
	// Trunk moves on after the copy.
	const fs::path trunk = repository.temp.root / "trunk";
	Svn(repository.temp.root, {"checkout", repository.url + "/trunk", trunk.string()});
	UAM_ASSERT(uam::io::WriteTextFile(trunk / SvnHistoryRepository::kOddName, "x\ntrunk\n"));
	Svn(trunk, {"commit", "-m", "trunk edit"});
	UAM_ASSERT(uam::io::WriteTextFile(trunk / "only on trunk.txt", "t\n"));
	Svn(trunk, {"add", "--", "only on trunk.txt"});
	Svn(trunk, {"commit", "-m", "trunk add"});
	UAM_ASSERT(uam::io::WriteTextFile(repository.checkout / "only on branch.txt", "b1\nb2"));
	Svn(repository.checkout, {"add", "--", "only on branch.txt"});
	Svn(repository.checkout, {"update"});
	Svn(repository.checkout, {"commit", "-m", "branch add"});

	const auto origin = [&](uam::VcsOriginRequest request)
	{
		const uam::VcsOriginReply reply = vcs.Origin(repository.app, repository.chat, uam::VcsType::Svn, request);
		if (!reply.error.empty()) throw TestFailure(request.view + ": " + reply.error);
		return reply;
	};
	const uam::VcsOriginReply summary = origin({});
	UAM_ASSERT_EQ(summary.origin_path, std::string("/trunk"));
	UAM_ASSERT_EQ(summary.branch_path, std::string("/branches/feat"));
	UAM_ASSERT_EQ(summary.copy_revision, std::string("5"));
	UAM_ASSERT_EQ(summary.origin_revision, std::string("4"));
	UAM_ASSERT(summary.behind_revisions == std::vector<std::string>({"9", "8"}));
	UAM_ASSERT(!summary.merges_recorded && !summary.behind_from_log);

	uam::VcsOriginRequest ahead;
	ahead.view = "ahead";
	ahead.limit = 2;
	const uam::VcsOriginReply first = origin(ahead);
	UAM_ASSERT(Revisions(first.page) == std::vector<std::string>({"10", "7"}));
	ahead.before = first.page.next;
	// The copy revision ends the branch's own history and is not listed.
	UAM_ASSERT(Revisions(origin(ahead).page) == std::vector<std::string>({"6"}));

	uam::VcsOriginRequest behind;
	behind.view = "behind";
	behind.revisions = summary.behind_revisions;
	const uam::VcsOriginReply missing = origin(behind);
	UAM_ASSERT(Revisions(missing.page) == std::vector<std::string>({"9", "8"}));
	UAM_ASSERT_EQ(missing.page.entries[0].message, std::string("trunk add"));
	UAM_ASSERT_EQ(missing.page.entries[0].paths.at(0).path, std::string("/trunk/only on trunk.txt"));

	// Recording a merge of r8 takes it out of what the branch is missing.
	UAM_ASSERT(uam::io::WriteTextFile(repository.checkout / SvnHistoryRepository::kOddName, "x\ny\n"));
	Svn(repository.checkout, {"update"});
	Svn(repository.checkout, {"merge", "--record-only", "-c", "8", repository.url + "/trunk", "."});
	Svn(repository.checkout, {"commit", "-m", "record trunk r8"});
	const uam::VcsOriginReply merged = origin({});
	UAM_ASSERT(merged.merges_recorded);
	UAM_ASSERT(merged.behind_revisions == std::vector<std::string>({"9"}));

	// Renaming the branch keeps its origin: the comparison follows the rename back to the copy from trunk.
	Svn(repository.temp.root, {"move", repository.url + "/branches/feat", repository.url + "/branches/feat renamed", "-m", "rename branch"});
	Svn(repository.checkout, {"switch", "--ignore-ancestry", repository.url + "/branches/feat renamed", "."});
	const uam::VcsOriginReply renamed = origin({});
	UAM_ASSERT_EQ(renamed.branch_path, std::string("/branches/feat renamed"));
	UAM_ASSERT_EQ(renamed.origin_path, std::string("/trunk"));
	UAM_ASSERT_EQ(renamed.copy_revision, std::string("5"));
	UAM_ASSERT(renamed.behind_revisions == std::vector<std::string>({"9"}));
	uam::VcsOriginRequest renamed_ahead;
	renamed_ahead.view = "ahead";
	UAM_ASSERT(Revisions(origin(renamed_ahead).page) == std::vector<std::string>({"12", "11", "10", "7", "6"}));

	// Trunk itself was not copied from anywhere.
	ChatSession trunk_chat;
	trunk_chat.workspace_directory = trunk.string();
	const uam::VcsOriginReply main_line = vcs.Origin(repository.app, trunk_chat, uam::VcsType::Svn, {});
	UAM_ASSERT(main_line.error.empty() && main_line.origin_path.empty());
	UAM_ASSERT(vcs.Origin(repository.app, repository.chat, uam::VcsType::Git, {}).error.find("Git origin comparison is not available") != std::string::npos);
}

UAM_TEST(SvnOriginTreatsALineRestoredFromItsOwnPastAsAMainLine)
{
	// trunk deleted, then restored with `svn cp ^/trunk@9 ^/trunk`: the copy's source is the line itself.
	uam::VcsCommandRunner svn = [](const std::vector<std::string>& args, int)
	{
		if (args.front() == "info") return Exit(0, InfoXml("12", "^/trunk"));
		return Exit(0, "<log>\n<logentry\n   revision=\"11\">\n<paths>\n<path\n   kind=\"dir\"\n   copyfrom-path=\"/trunk\"\n   copyfrom-rev=\"9\"\n   action=\"A\">/trunk</path>\n</paths>\n<msg>restore</msg>\n</logentry>\n</log>\n");
	};
	const uam::VcsOriginReply reply = uam::svn_history::Origin(svn, {});
	UAM_ASSERT(reply.error.empty());
	UAM_ASSERT(reply.origin_path.empty());

	uam::VcsOriginRequest unknown;
	unknown.view = "changes";
	UAM_ASSERT(!uam::svn_history::Origin(svn, unknown).error.empty());
}

UAM_TEST(DirectoriesOverlapComparesPathsAsTheirHostWould)
{
	using uam::paths::DirectoriesOverlap;
	UAM_ASSERT(DirectoriesOverlap("/work/repo", "/work/repo", false));
	UAM_ASSERT(DirectoriesOverlap("/work/repo/", "/work/repo/src", false));
	UAM_ASSERT(DirectoriesOverlap("/work/repo/src", "/work/./repo", false));
	UAM_ASSERT(!DirectoriesOverlap("/work/repo", "/work/repository", false));
	UAM_ASSERT(!DirectoriesOverlap("/work/repo", "/work/other", false));
	// An unknown workspace overlaps nothing, so it can never block an update.
	UAM_ASSERT(!DirectoriesOverlap("", "/work/repo", false));
	UAM_ASSERT(!DirectoriesOverlap("/work/repo", "", false));
	// A Windows host's paths, compared on any controller.
	UAM_ASSERT(DirectoriesOverlap("C:\\wc", "C:\\wc\\sub", true));
	UAM_ASSERT(DirectoriesOverlap("C:\\WC", "c:/wc/sub", true));
	UAM_ASSERT(!DirectoriesOverlap("/Users/x/Repo", "/Users/x/repo", false));
	UAM_ASSERT(DirectoriesOverlap("/Users/x/Repo", "/Users/x/repo", true));
}

UAM_TEST(SvnBranchRunnerReadsANonAsciiWorkingCopyWithoutALaunchLocale)
{
	if (!RealSvnAvailable()) return;
	// A Finder launch has no locale; the composer's SVN folder runner must still let svn read a non-ASCII path.
	ScopedEnvVar no_all("LC_ALL", ""), no_lang("LANG", ""), no_ctype("LC_CTYPE", "");
	TempDir temp{"uam-svn-branch-locale"};
	const fs::path root = fs::canonical(temp.root);
	const fs::path repository = root / "repository";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
	const std::string generic = repository.generic_string();
	const std::string url = "file://" + std::string(generic.starts_with('/') ? "" : "/") + generic;
	const fs::path checkout = root / uam::paths::PathFromUtf8("wc\xC3\xA9");
	Svn(root, {"mkdir", url + "/lines", url + "/lines/main", "-m", "layout"});
	// A branch copied from the main line: svn refuses to switch between two folders made separately (E195012, no common ancestry).
	Svn(root, {"copy", url + "/lines/main", url + "/lines/feature", "-m", "branch"});
	Svn(root, {"checkout", url + "/lines/main", uam::paths::Utf8PathString(checkout)});
	const uam::SvnBranchScope scope{checkout, checkout, {}, true};
	const uam::SvnBranchResult found = uam::DiscoverSvnBranches(scope, "^/lines", uam::CreateSvnBranchRunner());
	if (!found.ok) throw TestFailure("discovery failed: " + found.error);
	UAM_ASSERT_EQ(found.branches.size(), std::size_t{2});
	const uam::SvnBranchResult switched = uam::SwitchSvnBranch(scope, found.context, "^/lines/feature", uam::CreateSvnBranchRunner());
	if (!switched.ok) throw TestFailure("switch failed: " + switched.error);
	UAM_ASSERT(switched.context.url.ends_with("/lines/feature"));
}

UAM_TEST(SvnBranchRunnerNeverStartsACommandThatChangesTheRepositoryAfterAStop)
{
	// A stop that came first means a copy commit or a switch never starts; no svn is needed, because neither reaches the client.
	std::stop_source stopped;
	stopped.request_stop();
	const uam::SvnBranchRunner run = uam::CreateSvnBranchRunner(stopped.get_token());
	for (const std::vector<std::string>& args : {std::vector<std::string>{"copy", "--non-interactive", "--", "^/a@1", "^/b"}, std::vector<std::string>{"switch", "--non-interactive", "--", "^/b@2", "."}})
	{
		UAM_ASSERT(uam::SvnCommandChangesRepository(args));
		std::string output = "stale", failure;
		UAM_ASSERT(!run(args, 1000, output, failure));
		UAM_ASSERT(output.empty());
		UAM_ASSERT_EQ(failure, std::string("Canceled."));
	}
	UAM_ASSERT(!uam::SvnCommandChangesRepository({"info", "--show-item", "revision"}));
}

UAM_TEST(SvnBranchStopEndsASwitchButNeverACommitOrTheCleanup)
{
	for (const char* command : {"copy", "log", "cleanup"}) UAM_ASSERT(uam::SvnCommandRunsToItsEnd({command, "--non-interactive"}));
	for (const char* command : {"switch", "info", "status", "list", "propget"}) UAM_ASSERT(!uam::SvnCommandRunsToItsEnd({command, "--non-interactive"}));
	UAM_ASSERT(!uam::SvnCommandRunsToItsEnd({}));
	if (!RealSvnAvailable()) return;
	const SvnHistoryRepository svn;
	const std::string directory = uam::paths::Utf8PathString(svn.checkout);
	std::string output, failure;
#if !defined(_WIN32)
	// A server that takes the connection and never answers holds svn for as long as it is allowed to run.
	const int listener = socket(AF_INET, SOCK_STREAM, 0);
	UAM_ASSERT(listener >= 0);
	struct Guard { int socket; ~Guard() { close(socket); } } guard{listener};
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t size = sizeof(address);
	UAM_ASSERT(bind(listener, reinterpret_cast<const sockaddr*>(&address), size) == 0 && listen(listener, 4) == 0 && getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
	std::stop_source stop;
	const uam::SvnBranchRunner run = uam::CreateSvnBranchRunner(stop.get_token());
	std::jthread stopper([&stop] { std::this_thread::sleep_for(std::chrono::milliseconds(500)); stop.request_stop(); });
	UAM_ASSERT(!run({"switch", "--quiet", "--non-interactive", "--", "svn://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/repository/trunk", directory}, 20000, output, failure));
	UAM_ASSERT_EQ(failure, std::string("Canceled."));
#endif
	// The cleanup that unlocks the working copy still runs after that stop, or it would stay locked.
	std::stop_source stopped;
	stopped.request_stop();
	const bool cleaned = uam::CreateSvnBranchRunner(stopped.get_token())({"cleanup", "--non-interactive", "--", directory + "@"}, 60000, output, failure);
	if (!cleaned) throw TestFailure("cleanup after a stop failed: " + failure);
}

namespace
{
	/// Ends an svn command part way, at the same place every time, where it reads the one file changed in this revision.
	class DamagedRevision
	{
	  public:
		DamagedRevision(const fs::path& repository, const int revision) : m_path(repository / "db" / "revs" / "0" / std::to_string(revision)), m_intact(ReadFile(m_path)), m_damaged(m_intact)
		{
			std::smatch digest;
			UAM_ASSERT(std::regex_search(m_intact, digest, std::regex(R"(type: file[^]*?text: \d+ \d+ \d+ \d+ ([0-9a-f]{32}))")));
			char& first = m_damaged[static_cast<std::size_t>(digest.position(1))];
			first = first == '0' ? '1' : '0';
			fs::permissions(m_path, fs::perms::owner_write, fs::perm_options::add);
		}
		void Damage() const { Write(m_damaged); }
		void Repair() const { Write(m_intact); }

	  private:
		void Write(const std::string& bytes) const { std::ofstream(m_path, std::ios::binary | std::ios::trunc) << bytes; }
		fs::path m_path;
		std::string m_intact, m_damaged;
	};
} // namespace

UAM_TEST(SvnStoppedUpdateBesideASwitchedFolderRunsAgain)
{
	// Windows svn writes `\`; something added has no revision; the last line of a long listing can be cut off.
	UAM_ASSERT(uam::SvnUpdateStopped("7          .\r\n5          a\\1.txt\r\n", {"z"}));
	UAM_ASSERT(!uam::SvnUpdateStopped("7          .\r\n7          a\r\n           a\\new.txt\r\n5          z\\deep\r\n5          z\\deep\\1.txt\r\n5          a\\1", {"z\\deep"}));
	UAM_ASSERT(uam::SvnUpdateStopped("7          wc @1\n5          wc @1/a\n", {"z"}));
	UAM_ASSERT(!uam::SvnUpdateStopped("7          wc @1\n7          wc @1/a\n5          wc @1/z\n5          wc @1/z/1.txt\n", {"z"}));
	UAM_ASSERT(!uam::SvnUpdateStopped({}, {"z"}));

	if (!RealSvnAvailable()) return;
	TempDir temp{"uam-svn-stopped-update"};
	const fs::path root = fs::canonical(temp.root), repository = root / "repository", checkout = root / "wc", other = root / "other";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
	const std::string generic = repository.generic_string();
	const std::string url = "file://" + std::string(generic.starts_with('/') ? "" : "/") + generic;
	Svn(root, {"mkdir", url + "/trunk", url + "/vendor", url + "/branches", "-m", "layout"});
	Svn(root, {"checkout", url + "/trunk", uam::paths::Utf8PathString(checkout)});
	for (const char* folder : {"a", "m", "z"})
	{
		fs::create_directories(checkout / folder);
		for (const char* file : {"1.txt", "2.txt"}) UAM_ASSERT(uam::io::WriteTextFile(checkout / folder / file, "trunk\n"));
		Svn(checkout, {"add", folder});
	}
	Svn(checkout, {"commit", "-m", "files"});
	Svn(root, {"copy", url + "/trunk/z", url + "/vendor/z", "-m", "vendor"});
	Svn(checkout, {"update"});
	Svn(checkout, {"switch", "^/vendor/z", "z"});
	Svn(root, {"checkout", url + "/trunk", uam::paths::Utf8PathString(other)});
	UAM_ASSERT(uam::io::WriteTextFile(other / "m" / "2.txt", "newer\n"));
	Svn(other, {"commit", "-m", "middle"});

	uam::AppState app;
	app.settings.svn_enabled = true;
	ChatSession chat;
	chat.workspace_directory = uam::paths::Utf8PathString(checkout);
	const DamagedRevision middle(repository, 4);
	middle.Damage();
	UAM_ASSERT(!uam::VcsCommitService().Update(app, chat, uam::VcsType::Svn).ok);
	middle.Repair();
	Svn(checkout, {"cleanup"});
	const std::string status = uam::RunSvn(checkout, {"status"}).output;
	if (!status.starts_with("!       .") || status.find("    S   z") == std::string::npos) throw TestFailure("the update did not stop part way: " + status);

	// Choosing a branch would move the folder the person switched on purpose, so it refuses and names the update first.
	const std::vector<SvnRepositoryLayout> layouts;
	const uam::SvnBranchRunner run = uam::CreateSvnBranchRunner();
	const uam::SvnBranchScope scope{checkout, checkout, {}, true};
	const uam::SvnBranchResult found = uam::DiscoverSvnBranches(scope, "^/", run, &layouts);
	const uam::SvnBranchResult refused = uam::SwitchSvnBranch(scope, found.context, "^/trunk", run, &layouts);
	if (refused.ok || !refused.error.starts_with("An update or a switch of this working copy did not finish. After an update, update again.")) throw TestFailure(found.error + refused.error);
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "a" / "1.txt", "mine\n"));
	const std::string committed = uam::VcsCommitService().Commit(app, chat, uam::VcsType::Svn, "mine", {"a/1.txt"}).error;
	if (!committed.empty()) throw TestFailure(committed);

	const auto updated = uam::VcsCommitService().Update(app, chat, uam::VcsType::Svn);
	if (!updated.ok) throw TestFailure(updated.error);
	UAM_ASSERT(ReadFile(checkout / "m" / "2.txt").starts_with("newer"));
	UAM_ASSERT(uam::RunSvn(checkout, {"info", "--show-item", "url", "z"}).output.starts_with(url + "/vendor/z"));
	UAM_ASSERT(!uam::RunSvn(checkout, {"status"}).output.starts_with('!'));
}

UAM_TEST(SvnInterruptedSwitchCanBeFinishedOrUndoneFromThePicker)
{
	if (!RealSvnAvailable()) return;
	TempDir temp{"uam-svn-interrupted-switch"};
	const fs::path root = fs::canonical(temp.root), repository = root / "repository", checkout = root / "wc @1", other = root / "other";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
	const std::string generic = repository.generic_string();
	const std::string url = "file://" + std::string(generic.starts_with('/') ? "" : "/") + generic;
	Svn(root, {"mkdir", url + "/trunk", url + "/branches", "-m", "layout"});
	// Named as a destination, svn takes "@1" for a revision, and on Windows the checkout then lands in "wc@1".
	fs::create_directories(checkout);
	Svn(checkout, {"checkout", url + "/trunk", "."});
	for (const char* folder : {"a", "m", "z"})
	{
		fs::create_directories(checkout / folder);
		for (const char* file : {"1.txt", "2.txt", "3.txt"}) UAM_ASSERT(uam::io::WriteTextFile(checkout / folder / file, "trunk\n"));
		Svn(checkout, {"add", folder});
	}
	Svn(checkout, {"commit", "-m", "files"});
	Svn(checkout, {"update"});
	Svn(root, {"copy", url + "/trunk", url + "/branches/x", "-m", "branch"});
	Svn(root, {"checkout", url + "/branches/x", uam::paths::Utf8PathString(other)});
	// Revision 4 holds one changed file and revision 5 the others, so damaging revision 4 ends a switch part way, as a
	// stopped download does, at the same place every time.
	UAM_ASSERT(uam::io::WriteTextFile(other / "m" / "2.txt", "branch\n"));
	Svn(other, {"commit", "-m", "middle"});
	UAM_ASSERT(uam::io::WriteTextFile(other / "a" / "1.txt", "branch\n"));
	UAM_ASSERT(uam::io::WriteTextFile(other / "z" / "3.txt", "branch\n"));
	Svn(other, {"commit", "-m", "edges"});
	const DamagedRevision middle(repository, 4);

	const uam::SvnBranchScope scope{checkout, checkout, {}, true};
	const std::vector<SvnRepositoryLayout> svn_layouts;
	int cleanups = 0;
	const uam::SvnBranchRunner run = [&cleanups, svn = uam::CreateSvnBranchRunner()](const std::vector<std::string>& args, const int timeout, std::string& output, std::string& failure)
	{
		if (args.front() == "cleanup") ++cleanups;
		return svn(args, timeout, output, failure);
	};
	const auto switch_to = [&](const std::string& path)
	{
		const uam::SvnBranchResult found = uam::DiscoverSvnBranches(scope, "^/branches", run, &svn_layouts);
		if (!found.ok) throw TestFailure("an interrupted working copy is still listed: " + found.error);
		return uam::SwitchSvnBranch(scope, found.context, path, run, &svn_layouts);
	};
	const auto interrupt = [&]()
	{
		middle.Damage();
		const uam::SvnBranchResult stopped = switch_to("^/branches/x");
		middle.Repair();
		if (stopped.ok || stopped.error.find("To finish it, choose ^/branches/x in the branch picker, or the previous folder to go back.") == std::string::npos) throw TestFailure("the switch did not stop part way: " + stopped.error);
		UAM_ASSERT_EQ(uam::DiscoverSvnBranches(scope, {}, run).context.url, url + "/branches/x");
	};

	interrupt();
	// A colleague's commit in between does not make the second interruption look like a stopped update.
	UAM_ASSERT(uam::io::WriteTextFile(other / "a" / "2.txt", "later\n"));
	Svn(other, {"commit", "-m", "later"});
	interrupt();
	UAM_ASSERT_EQ(cleanups, 2);
	// An update or a commit would settle the mix of two branches instead of finishing the switch.
	uam::AppState app;
	app.settings.svn_enabled = true;
	ChatSession chat;
	chat.workspace_directory = uam::paths::Utf8PathString(checkout);
	UAM_ASSERT_EQ(uam::VcsCommitService().Update(app, chat, uam::VcsType::Svn).error, std::string(uam::svn_history::kUnfinishedSwitch));
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "z" / "1.txt", "mine\n"));
	UAM_ASSERT_EQ(uam::VcsCommitService().Commit(app, chat, uam::VcsType::Svn, "mixed", {"z/1.txt"}).error, std::string(uam::svn_history::kUnfinishedSwitch));
	// The person's own edit still refuses, as in any other working copy.
	UAM_ASSERT(!switch_to("^/branches/x").ok);
	UAM_ASSERT_EQ(ReadFile(checkout / "z" / "1.txt"), std::string("mine\n"));
	Svn(checkout, {"revert", "z/1.txt"});

	const uam::SvnBranchResult finished = switch_to("^/branches/x");
	if (!finished.ok) throw TestFailure("choosing the new folder again finishes the switch: " + finished.error);
	for (const char* file : {"a/1.txt", "m/2.txt", "z/3.txt"}) UAM_ASSERT(ReadFile(checkout / file).starts_with("branch"));

	UAM_ASSERT(switch_to("^/trunk").ok);
	interrupt();
	const uam::SvnBranchResult back = switch_to("^/trunk");
	if (!back.ok) throw TestFailure("choosing the previous folder goes back: " + back.error);
	for (const char* file : {"a/1.txt", "m/2.txt", "z/3.txt"}) UAM_ASSERT(ReadFile(checkout / file).starts_with("trunk"));
}

UAM_TEST(BranchSwitchClosesOnlyItsOwnFolderToOtherChats)
{
	TempDir temp{"uam-branch-switch-folder"};
	const fs::path switched = temp.root / "switched", elsewhere = temp.root / "elsewhere", moved = temp.root / "moved";
	for (const fs::path& folder : {switched, elsewhere, moved}) fs::create_directories(folder);
	uam::AppState app;
	app.data_root = temp.root / "data";
	const auto add = [&](const std::string& id, const fs::path& directory)
	{
		ChatFolder folder;
		folder.id = "folder-" + id;
		folder.title = id;
		folder.directory = uam::paths::Utf8PathString(directory);
		app.folders.push_back(folder);
		ChatSession chat;
		chat.id = id;
		chat.folder_id = folder.id;
		chat.workspace_directory = folder.directory;
		app.chats.push_back(chat);
	};
	add("switching", switched);
	add("other", elsewhere);
	// Created while the switch runs: one below the same folder, one at the same path on another computer.
	ChatSession added;
	added.id = "added";
	added.workspace_directory = uam::paths::Utf8PathString(switched / "below");
	app.chats.push_back(added);
	added.id = "remote";
	added.execution_host_id = "ssh-host";
	app.chats.push_back(added);
	const auto chat = [&](const std::string& id) -> ChatSession& { return *ChatDomainService().FindChatById(app, id); };
	const auto deletable = [&](const std::string& id) { uam::WorkspaceDeletionTask task; return uam::PrepareChatDeletion(app, {id}, task); };

	const std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease = app.worktree_retention_gate.TryAcquireMutation();
	app.worktree_operation_chat_ids.insert("switching");
	app.branch_switch_folders["switching"] = switched;
	// What a commit, an update or a new chat elsewhere needs stays available; only worktree cleanup waits.
	UAM_ASSERT(app.worktree_retention_gate.TryAcquireMutation());
	UAM_ASSERT(!app.worktree_retention_gate.TryAcquireCleanup());
	UAM_ASSERT(!uam::VcsWorkingCopyBeingSwitched(app, chat("other")));
	UAM_ASSERT(!uam::VcsWorkingCopyBeingSwitched(app, chat("remote")));
	UAM_ASSERT(uam::VcsWorkingCopyBeingSwitched(app, chat("added")));
	UAM_ASSERT(uam::PrepareWorktreeForLaunch(app, chat("other")).state == uam::WorktreeLaunchPreparationState::Ready);
	UAM_ASSERT(uam::PrepareWorktreeForLaunch(app, chat("added")).state == uam::WorktreeLaunchPreparationState::Pending);
	for (const char* action : {"commitVcsChanges", "updateVcsWorkspace", "createSession"})
		UAM_ASSERT(uam::cef::PendingOperationRefusal(action, uam::VcsWorkingCopyBeingSwitched(app, chat("other")), true, false).empty());
	UAM_ASSERT(uam::cef::PendingOperationRefusal("cancelVcsRequest", true, true, false).empty());
	UAM_ASSERT(!deletable("switching"));
	UAM_ASSERT(!deletable("added"));
	// Neither the switched folder's own record nor another one can be pointed at different files meanwhile.
	UAM_ASSERT(!RenameFolderById(app, "folder-switching", "switching", uam::paths::Utf8PathString(moved)));
	UAM_ASSERT(!RenameFolderById(app, "folder-other", "other", uam::paths::Utf8PathString(switched / "below")));

	// On an SSH host the switch keeps helper setup away all the while, but only other work there holds a deletion back.
	{
		app.branch_switch_folders["switching-remote"] = "/srv/switched";
		for (const char* id : {"switching-remote", "below-remote", "elsewhere-remote"})
		{
			ChatSession on_host;
			on_host.id = id;
			on_host.execution_host_id = "ssh-host";
			on_host.workspace_directory = std::string(id) == "switching-remote" ? "/srv/switched" : std::string(id) == "below-remote" ? "/srv/switched/below" : "/srv/elsewhere";
			app.chats.push_back(on_host);
		}
		const uam::RemoteVcsActivity& host = app.remote_vcs_operation_leases_by_host_id["ssh-host"];
		std::shared_ptr<void> held = host.HoldForSwitch();
		UAM_ASSERT(!host.expired() && !host.idle());
		UAM_ASSERT(!deletable("below-remote"));
		std::shared_ptr<void> commit = host.Hold();
		UAM_ASSERT(!deletable("elsewhere-remote"));
		commit.reset();
		if (!deletable("elsewhere-remote")) throw TestFailure(app.status_line);
		held.reset();
		UAM_ASSERT(host.idle());
		// A chat that lost its connection takes its process back only after the switch.
		uam::AcpSessionState dropped;
		dropped.chat_id = "below-remote";
		dropped.recovering_remote_process = true;
		UAM_ASSERT(uam::acp_detail::PrepareAcpWorkspaceForLaunch(app, dropped, chat("below-remote")) == uam::WorktreeLaunchPreparationState::Pending);
		dropped.chat_id = "elsewhere-remote";
		UAM_ASSERT(uam::acp_detail::PrepareAcpWorkspaceForLaunch(app, dropped, chat("elsewhere-remote")) == uam::WorktreeLaunchPreparationState::Ready);
		const std::shared_ptr<void> fence = host.Fence();
		UAM_ASSERT(!host.HoldForSwitch() && host.idle());
		app.branch_switch_folders.erase("switching-remote");
		dropped.chat_id = "below-remote";
		UAM_ASSERT(uam::acp_detail::PrepareAcpWorkspaceForLaunch(app, dropped, chat("below-remote")) == uam::WorktreeLaunchPreparationState::Ready);
	}

	app.worktree_operation_chat_ids.clear();
	app.branch_switch_folders.clear();
	UAM_ASSERT(uam::PrepareWorktreeForLaunch(app, chat("added")).state == uam::WorktreeLaunchPreparationState::Ready);
	UAM_ASSERT(RenameFolderById(app, "folder-other", "other", uam::paths::Utf8PathString(moved)));
}

UAM_TEST(BranchSwitchRunsOnItsOwnThreadAndCanBeCanceled)
{
	// The handler needs a browser, so its wiring is read from the source; the services above are run for real.
	const std::string source = ReadFile(fs::path(__FILE__).parent_path().parent_path() / "src/cef/chat_branch_handlers.cpp");
	const auto body = [&](const std::string& name)
	{
		const std::size_t begin = source.find("void UamQueryHandler::" + name + "(");
		UAM_ASSERT(begin != std::string::npos);
		return source.substr(begin, source.find("\nvoid UamQueryHandler::", begin + 1) - begin);
	};
	const std::string submitted = body("HandleSwitchChatBranch"), switching = body("ContinueSwitchChatBranch"), ended = body("EndBranchSwitch");
	UAM_ASSERT(submitted.find("TrackVcsRequest(request_id, stop_source, cb") < submitted.find("RunAsyncCefQuery"));
	UAM_ASSERT(switching.find("TryAcquireCleanup") == std::string::npos);
	UAM_ASSERT(switching.find("worktree_retention_gate.TryAcquireMutation()") < switching.find("RunAsyncCefQuery"));
	UAM_ASSERT(switching.find("branch_switch_folders[chat->id]") < switching.find("RunAsyncCefQuery"));
	UAM_ASSERT(switching.find("CefThread::CreateThread(\"uam-svn-switch\")") < switching.find("RunAsyncCefQuery"));
	UAM_ASSERT(switching.find("worktree_operation_chat_ids.erase") == std::string::npos);
	for (const char* state : {"worktree_operation_chat_ids", "branch_switch_folders", "m_branchSwitches"}) UAM_ASSERT(ended.find(std::string(state) + ".erase(chat_id)") != std::string::npos);
}
