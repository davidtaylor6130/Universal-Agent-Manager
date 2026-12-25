#include "test_harness.h"

#include <algorithm>
#include <chrono>
#include <set>

using namespace uam_test;

// Real-svn cases for the SVN chat baseline (#310): "Changes from this chat" lists only what changed after the chat began,
// against disposable file:// repositories.
namespace
{
	void Svn(const fs::path& cwd, std::vector<std::string> args)
	{
		const std::string command = args.front();
		args.insert(args.begin() + 1, "--non-interactive");
		const ProcessExecutionResult result = uam::RunSvn(cwd, args);
		if (!result.ok || result.exit_code != 0) throw TestFailure("svn " + command + " failed: " + result.output + result.error);
	}

	void Write(const fs::path& path, const std::string& text)
	{
		fs::create_directories(path.parent_path());
		UAM_ASSERT(uam::io::WriteTextFile(path, text));
	}

	/// Restores the default limits however a case ends.
	struct ScopedSvnBaselineLimits
	{
		ScopedSvnBaselineLimits(std::size_t files, std::uintmax_t bytes, std::size_t folder_files, std::uintmax_t folder_bytes, std::chrono::milliseconds time_budget = std::chrono::seconds(10))
		{
			uam::VcsCommitService::SetSvnBaselineLimitsForTests(files, bytes, folder_files, folder_bytes, time_budget);
		}
		~ScopedSvnBaselineLimits() { uam::VcsCommitService::ResetSvnBaselineLimitsForTests(); }
	};

	std::set<std::string> Paths(const uam::VcsCommitStatus& status)
	{
		std::set<std::string> paths;
		for (const uam::VcsChangedFile& file : status.changed_files) paths.insert(file.path);
		return paths;
	}

	const uam::VcsChangedFile& Row(const uam::VcsCommitStatus& status, const std::string& path)
	{
		const auto found = std::ranges::find(status.changed_files, path, &uam::VcsChangedFile::path);
		if (found == status.changed_files.end()) throw TestFailure("no changed row for " + path);
		return *found;
	}

	/// A chat whose workspace is a plain SVN working copy (no Git snapshot), and a second copy for another user's commits.
	struct SvnBaselineChat
	{
		TempDir temp{"uam-svn-chat-baseline"};
		fs::path repository = temp.root / "repository";
		fs::path checkout = temp.root / "checkout";
		fs::path other = temp.root / "other";
		uam::AppState app;
		ChatSession chat;
		uam::VcsCommitService vcs;

		SvnBaselineChat()
		{
			UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
			const std::string url = SvnFileUrlForTest(repository);
			Svn(temp.root, {"checkout", url, uam::paths::Utf8PathString(checkout)});
			app.settings.svn_enabled = true;
			app.settings.git_enabled = false;
			app.data_root = temp.root / "data";
			chat.id = "svn-baseline-chat";
			chat.workspace_directory = uam::paths::Utf8PathString(checkout);
			Write(checkout / "a.txt", "one\ntwo\n");
			Write(checkout / "b.txt", "b\n");
			Write(checkout / "c.txt", "c\n");
			Svn(checkout, {"add", "--", "a.txt", "b.txt", "c.txt"});
			Svn(checkout, {"commit", "-m", "baseline"});
			Svn(checkout, {"update"});
			Svn(temp.root, {"checkout", url, uam::paths::Utf8PathString(other)});
		}

		void Capture()
		{
			std::string error;
			if (!vcs.CaptureChatBaseline(app, chat, &error)) throw TestFailure("capture: " + error);
		}

		uam::VcsCommitStatus SinceChat() { return vcs.Status(app, chat, uam::VcsType::Svn, true, "chat"); }

		std::string Diff(const std::string& path)
		{
			std::string error;
			const std::string diff = vcs.Diff(app, chat, path, uam::VcsType::Svn, &error, "chat");
			if (!error.empty()) throw TestFailure("diff " + path + ": " + error);
			return diff;
		}
	};
} // namespace

UAM_TEST(SvnBaselineExcludesPreexistingChanges)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "a.txt", "one\ntwo\nlocal\n");
	Write(fixture.checkout / "pre.txt", "already here\n");
	Write(fixture.checkout / "predir" / "x.txt", "x\n");
	fixture.Capture();
	Write(fixture.checkout / "b.txt", "b2\n");
	Write(fixture.checkout / "new.txt", "new\n");
	Write(fixture.checkout / "predir" / "y.txt", "y\n");
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT_EQ(status.error, std::string());
	UAM_ASSERT(!status.baseline_unavailable);
	// a.txt, pre.txt and predir/x.txt were already changed when the chat began.
	UAM_ASSERT_EQ(Paths(status), (std::set<std::string>{"b.txt", "new.txt", "predir/y.txt"}));
	UAM_ASSERT_EQ(Row(status, "b.txt").additions, 1);
	UAM_ASSERT_EQ(Row(status, "b.txt").deletions, 1);
	UAM_ASSERT_EQ(Row(status, "predir/y.txt").additions, 1);
	UAM_ASSERT(fixture.Diff("b.txt").find("+b2") != std::string::npos);
	UAM_ASSERT(fixture.Diff("predir/y.txt").find("+y") != std::string::npos);
	// The commit panel's plain status still lists the whole working copy.
	UAM_ASSERT(Paths(fixture.vcs.Status(fixture.app, fixture.chat, uam::VcsType::Svn, false)).contains("a.txt"));
}

UAM_TEST(SvnBaselineIncludesSameLineCountEdit)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "a.txt", "one\nTWO\n");
	Write(fixture.checkout / "c.txt", "c\nlocal\n");
	Write(fixture.checkout / "pre.txt", "kept\n");
	fixture.Capture();
	// Same line count as at the start, so only the content says it changed.
	Write(fixture.checkout / "a.txt", "one\nthree\n");
	Svn(fixture.checkout, {"revert", "--", "c.txt"});
	fs::remove(fixture.checkout / "pre.txt");
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT_EQ(status.error, std::string());
	UAM_ASSERT_EQ(Paths(status), (std::set<std::string>{"a.txt", "c.txt", "pre.txt"}));
	UAM_ASSERT_EQ(Row(status, "a.txt").additions, 1);
	UAM_ASSERT_EQ(Row(status, "a.txt").deletions, 1);
	UAM_ASSERT_EQ(Row(status, "c.txt").deletions, 1);
	UAM_ASSERT_EQ(Row(status, "pre.txt").status, std::string("D"));
	const std::string diff = fixture.Diff("a.txt");
	// Against the state at chat start, not BASE: the pre-existing TWO edit is the old side.
	UAM_ASSERT(diff.find("-TWO") != std::string::npos);
	UAM_ASSERT(diff.find("+three") != std::string::npos);
	UAM_ASSERT(diff.find("-two") == std::string::npos);
	UAM_ASSERT(diff.find("--- a.txt") != std::string::npos);
	UAM_ASSERT(fixture.Diff("c.txt").find("-local") != std::string::npos);
}

UAM_TEST(SvnBaselineIgnoresIncomingUpdate)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "pre.txt", "already here\n");
	fixture.Capture();
	Write(fixture.other / "b.txt", "b\nincoming\n");
	Write(fixture.other / "d.txt", "incoming file\n");
	Svn(fixture.other, {"add", "--", "d.txt"});
	Svn(fixture.other, {"commit", "-m", "incoming"});
	Write(fixture.checkout / "a.txt", "one\ntwo\nchat\n");
	Svn(fixture.checkout, {"update"});
	UAM_ASSERT_EQ(ReadFile(fixture.checkout / "b.txt"), std::string("b\nincoming\n"));
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT_EQ(status.error, std::string());
	// Files clean at chat start compare against the updated BASE, so incoming revisions are not the chat's changes.
	UAM_ASSERT_EQ(Paths(status), (std::set<std::string>{"a.txt"}));
	UAM_ASSERT_EQ(Row(status, "a.txt").additions, 1);
	UAM_ASSERT_EQ(Row(status, "a.txt").deletions, 0);
}

UAM_TEST(SvnBaselineReportsStaleAfterUpdatingAnEditedWorkingCopy)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "c.txt", "c\nlocal\n");
	fixture.Capture();
	Write(fixture.other / "b.txt", "b\nincoming\n");
	Svn(fixture.other, {"commit", "-m", "incoming"});
	Svn(fixture.checkout, {"update"});
	// c.txt's saved copy predates the update; an incoming change to it could not be told apart, so nothing is invented.
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT(status.baseline_unavailable);
	UAM_ASSERT(status.error.find("updated") != std::string::npos);
	UAM_ASSERT(status.changed_files.empty());
}

UAM_TEST(SvnBaselineMissingReportedNotInvented)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "a.txt", "one\ntwo\nlocal\n");
	uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT(status.baseline_unavailable);
	UAM_ASSERT(!status.error.empty());
	UAM_ASSERT(status.changed_files.empty());
	std::string error;
	UAM_ASSERT(fixture.vcs.Diff(fixture.app, fixture.chat, "a.txt", uam::VcsType::Svn, &error, "chat").empty());
	UAM_ASSERT(!error.empty());

	// A chat that already has messages cannot start a baseline late.
	ChatSession resumed = fixture.chat;
	resumed.id = "svn-baseline-resumed";
	resumed.persisted_message_count = 2;
	UAM_ASSERT(!fixture.vcs.CaptureChatBaseline(fixture.app, resumed, &error));

	// A record marked incomplete (too many local changes at the start) is reported, never used.
	fixture.Capture();
	const fs::path record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(fixture.chat.id)) + ".json");
	nlohmann::json saved = nlohmann::json::parse(ReadFile(record));
	UAM_ASSERT_EQ(saved["kind"].get<std::string>(), std::string("svn"));
	saved["complete"] = false;
	UAM_ASSERT(uam::io::WriteTextFile(record, saved.dump()));
	status = fixture.SinceChat();
	UAM_ASSERT(status.baseline_unavailable);
	UAM_ASSERT(status.changed_files.empty());

	// A record for another workspace does not apply.
	saved["complete"] = true;
	UAM_ASSERT(uam::io::WriteTextFile(record, saved.dump()));
	UAM_ASSERT(!fixture.SinceChat().baseline_unavailable);
	fixture.chat.workspace_directory = uam::paths::Utf8PathString(fixture.other);
	UAM_ASSERT(fixture.SinceChat().baseline_unavailable);
}

UAM_TEST(SvnBaselineCancelledOnChatDelete)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	for (int index = 0; index < 50; ++index) Write(fixture.checkout / "pre" / ("f" + std::to_string(index) + ".txt"), std::string(4096, 'x'));
	fixture.app.chats.push_back(fixture.chat);
	const fs::path record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(fixture.chat.id)) + ".json");
	const fs::path copies = fs::path(record).replace_extension(".svn");
	std::string error;
	UAM_ASSERT(uam::PrepareChatRepositoryBaseline(fixture.app, fixture.chat, &error) == uam::ChatBaselineReadiness::Pending);
	// Deleting the chat cancels the capture; a capture that already finished keeps its complete record.
	uam::CancelChatRepositoryBaseline(fixture.app, fixture.chat.id);
	const uam::ChatBaselineReadiness readiness = uam::WaitForChatRepositoryBaseline(fixture.app.repository_baseline_preparations.at(fixture.chat.id), {}, &error);
	if (readiness == uam::ChatBaselineReadiness::Ready) UAM_ASSERT(fs::exists(record) && fs::exists(copies));
	else
	{
		UAM_ASSERT(readiness == uam::ChatBaselineReadiness::Failed);
		UAM_ASSERT(!fs::exists(record));
		UAM_ASSERT(!fs::exists(copies));
	}

	// Deleting the chat removes a finished SVN record and its saved copies, not only a running capture.
	uam::DeleteChatRepositoryBaseline(fixture.app, fixture.chat.id);
	fixture.Capture();
	UAM_ASSERT(fs::exists(record) && fs::exists(copies / "0"));
	uam::DeleteChatRepositoryBaseline(fixture.app, fixture.chat.id);
	UAM_ASSERT(!fs::exists(record));
	UAM_ASSERT(!fs::exists(copies));

	// A capture stopped before it starts leaves nothing behind.
	ChatSession stopped_chat = fixture.chat;
	stopped_chat.id = "svn-baseline-stopped";
	const fs::path stopped_record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(stopped_chat.id)) + ".json");
	std::stop_source stop;
	stop.request_stop();
	UAM_ASSERT(!fixture.vcs.CaptureChatBaseline(fixture.app, stopped_chat, &error, stop.get_token()));
	UAM_ASSERT(!fs::exists(stopped_record));
	UAM_ASSERT(!fs::exists(fs::path(stopped_record).replace_extension(".svn")));

	// Without SVN enabled, a plain working copy gets no baseline, as before.
	fixture.app.settings.svn_enabled = false;
	ChatSession disabled = fixture.chat;
	disabled.id = "svn-baseline-disabled";
	UAM_ASSERT(uam::PrepareChatRepositoryBaseline(fixture.app, disabled, &error) == uam::ChatBaselineReadiness::Unavailable);
}

#ifndef _WIN32
namespace
{
	/// Puts a program that sleeps first in front of the real `tool` for the fixture's lifetime, so a stop or the time budget always
	/// arrives while it runs. `when` limits the delay to calls whose first argument it names.
	struct SlowToolForTest
	{
		TempDir bin{"uam-slow-tool"};
		std::unique_ptr<ScopedEnvVar> path;

		SlowToolForTest(const std::string& tool, const std::string& when)
		{
			const std::string previous = uam::env::GetNonEmptyString("PATH").value_or("");
			const fs::path shim = bin.root / tool;
			UAM_ASSERT(uam::io::WriteTextFile(shim, "#!/bin/sh\ncase \"$1\" in " + when + ") sleep 20;; esac\nPATH=" + ShellQuoteForTest(previous) + " exec " + tool + " \"$@\"\n"));
			fs::permissions(shim, fs::perms::owner_all);
			path = std::make_unique<ScopedEnvVar>("PATH", bin.root.string() + ":" + previous);
		}
	};
}

UAM_TEST(SvnBaselineAlreadySavedSurvivesAStopButNotAChatDelete)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "a.txt", "one\ntwo\nlocal\n");
	fixture.Capture();
	const fs::path record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(fixture.chat.id)) + ".json");
	const fs::path copies = fs::path(record).replace_extension(".svn");
	const std::string saved = ReadFile(record);
	// After a restart the chat has messages, so a removed baseline could never be recorded again.
	fixture.chat.persisted_message_count = 2;
	std::string error;
	{
		const SlowToolForTest slow("git", "*");
		UAM_ASSERT(uam::PrepareChatRepositoryBaseline(fixture.app, fixture.chat, &error) == uam::ChatBaselineReadiness::Pending);
		uam::CancelChatRepositoryBaseline(fixture.app, fixture.chat.id);
		UAM_ASSERT(uam::WaitForChatRepositoryBaseline(fixture.app.repository_baseline_preparations.at(fixture.chat.id), {}, &error) == uam::ChatBaselineReadiness::Failed);
	}
	UAM_ASSERT_EQ(ReadFile(record), saved);
	UAM_ASSERT(fs::exists(copies / "0"));
	// The next launch reads it again.
	UAM_ASSERT(uam::PrepareChatRepositoryBaseline(fixture.app, fixture.chat, &error) == uam::ChatBaselineReadiness::Pending);
	UAM_ASSERT(uam::WaitForChatRepositoryBaseline(fixture.app.repository_baseline_preparations.at(fixture.chat.id), {}, &error) == uam::ChatBaselineReadiness::Ready);
	Write(fixture.checkout / "b.txt", "b2\n");
	UAM_ASSERT_EQ(Paths(fixture.SinceChat()), (std::set<std::string>{"b.txt"}));

	// Deleting the chat during the same read still removes everything.
	fixture.app.repository_baseline_preparations.clear();
	{
		const SlowToolForTest slow("git", "*");
		UAM_ASSERT(uam::PrepareChatRepositoryBaseline(fixture.app, fixture.chat, &error) == uam::ChatBaselineReadiness::Pending);
		uam::DeleteChatRepositoryBaseline(fixture.app, fixture.chat.id);
		UAM_ASSERT(uam::WaitForChatRepositoryBaseline(fixture.app.repository_baseline_preparations.at(fixture.chat.id), {}, &error) == uam::ChatBaselineReadiness::Failed);
	}
	UAM_ASSERT(!fs::exists(record));
	UAM_ASSERT(!fs::exists(copies));
}

UAM_TEST(SvnBaselineTimeBudgetIncludesSvnCommands)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "a.txt", "one\ntwo\nlocal\n");
	Write(fixture.checkout / "notes" / "n.txt", "n\n");
	const fs::path record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(fixture.chat.id)) + ".json");
	const ScopedSvnBaselineLimits limits(5000, 64ull * 1024 * 1024, 1000, 16ull * 1024 * 1024, std::chrono::milliseconds(1500));
	// Whichever svn command is slow, the launch waits for the budget only, and the record says that it is incomplete.
	for (const std::string command : {"status", "info", "propget"})
	{
		fs::remove(record);
		const auto started = std::chrono::steady_clock::now();
		{
			const SlowToolForTest slow("svn", command);
			fixture.Capture();
		}
		UAM_ASSERT(std::chrono::steady_clock::now() - started < std::chrono::seconds(10));
		UAM_ASSERT(!nlohmann::json::parse(ReadFile(record))["complete"].get<bool>());
		UAM_ASSERT(!fs::exists(fs::path(record).replace_extension(".svn")));
	}
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT(status.baseline_unavailable);
	UAM_ASSERT(status.changed_files.empty());
}
#endif

UAM_TEST(SvnBaselineShowsBinaryChangesAsBinary)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	// A versioned text file svn treats as binary through svn:mime-type, and an unversioned file with a NUL byte.
	Write(fixture.checkout / "typed.txt", "typed\n");
	Svn(fixture.checkout, {"add", "--", "typed.txt"});
	Svn(fixture.checkout, {"propset", "svn:mime-type", "application/octet-stream", "typed.txt"});
	Svn(fixture.checkout, {"commit", "-m", "typed"});
	Svn(fixture.checkout, {"update"});
	Write(fixture.checkout / "typed.txt", "typed\nlocal\n");
	Write(fixture.checkout / "blob.dat", std::string("a\0b", 3));
	fixture.Capture();
	Write(fixture.checkout / "typed.txt", "typed\nchat\n");
	Write(fixture.checkout / "blob.dat", std::string("a\0c", 3));
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT_EQ(status.error, std::string());
	UAM_ASSERT_EQ(Paths(status), (std::set<std::string>{"blob.dat", "typed.txt"}));
	UAM_ASSERT(Row(status, "typed.txt").binary);
	UAM_ASSERT(Row(status, "blob.dat").binary);
	UAM_ASSERT(fixture.Diff("typed.txt").find("Cannot display: file marked as a binary type.") != std::string::npos);
	UAM_ASSERT(fixture.Diff("blob.dat").find("Cannot display: file marked as a binary type.") != std::string::npos);
}

UAM_TEST(SvnBaselineSkipsLargeUnversionedFolderAndIgnoredFiles)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	const ScopedSvnBaselineLimits limits(5000, 64ull * 1024 * 1024, 5, 16ull * 1024 * 1024);
	for (int index = 0; index < 10; ++index) Write(fixture.checkout / "build" / ("out" + std::to_string(index) + ".txt"), "out\n");
	Write(fixture.checkout / "notes" / "keep.txt", "keep\n");
	Write(fixture.checkout / "notes" / "cache.o", "object\n");
	Write(fixture.checkout / "a.txt", "one\ntwo\nlocal\n");
	fixture.Capture();
	const fs::path record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(fixture.chat.id)) + ".json");
	const nlohmann::json saved = nlohmann::json::parse(ReadFile(record));
	// The oversized folder is skipped on its own; the rest of the record is complete and ignored names are not copied.
	UAM_ASSERT(saved["complete"].get<bool>());
	UAM_ASSERT_EQ(saved["skipped"], nlohmann::json::array({"build"}));
	UAM_ASSERT(saved.dump().find("cache.o") == std::string::npos);
	Write(fixture.checkout / "build" / "out0.txt", "changed\n");
	Write(fixture.checkout / "notes" / "cache.o", "rebuilt\n");
	Write(fixture.checkout / "notes" / "new.txt", "new\n");
	Write(fixture.checkout / "b.txt", "b2\n");
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT_EQ(status.error, std::string());
	UAM_ASSERT_EQ(Paths(status), (std::set<std::string>{"b.txt", "notes/new.txt"}));
	UAM_ASSERT(status.warning.find("build") != std::string::npos);
}

UAM_TEST(SvnBaselineIncompleteAtCapsIsReported)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "a.txt", "one\ntwo\nlocal\n");
	Write(fixture.checkout / "b.txt", "b\nlocal\n");
	Write(fixture.checkout / "c.txt", "c\nlocal\n");
	{
		const ScopedSvnBaselineLimits limits(2, 64ull * 1024 * 1024, 1000, 16ull * 1024 * 1024);
		fixture.Capture();
	}
	const fs::path record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(fixture.chat.id)) + ".json");
	UAM_ASSERT(!nlohmann::json::parse(ReadFile(record))["complete"].get<bool>());
	UAM_ASSERT(!fs::exists(fs::path(record).replace_extension(".svn") / "0"));
	uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT(status.baseline_unavailable);
	UAM_ASSERT(status.changed_files.empty());

	// A capture past its time budget is incomplete too, rather than delaying the provider launch.
	fs::remove(record);
	{
		const ScopedSvnBaselineLimits limits(5000, 64ull * 1024 * 1024, 1000, 16ull * 1024 * 1024, std::chrono::milliseconds(0));
		fixture.Capture();
	}
	status = fixture.SinceChat();
	UAM_ASSERT(status.baseline_unavailable);
	UAM_ASSERT(status.changed_files.empty());
}

UAM_TEST(SvnBaselineReportsStaleAfterCommitFromChat)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "c.txt", "c\nlocal\n");
	fixture.Capture();
	Write(fixture.checkout / "a.txt", "one\ntwo\nchat\n");
	Svn(fixture.checkout, {"commit", "-m", "from the chat", "--", "a.txt"});
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT(status.baseline_unavailable);
	UAM_ASSERT(status.error.find("committed") != std::string::npos);
}

UAM_TEST(SvnBaselineMixedRevisionsAtStartStayExact)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Write(fixture.checkout / "a.txt", "one\ntwo\nthree\n");
	Svn(fixture.checkout, {"commit", "-m", "edit a"});
	// The root stays at the first revision and a.txt is at the second: a mixed working copy.
	Write(fixture.checkout / "c.txt", "c\nlocal\n");
	fixture.Capture();
	const fs::path record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(fixture.chat.id)) + ".json");
	UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(record))["revision"].get<std::string>(), std::string("1:2"));
	Write(fixture.checkout / "b.txt", "b2\n");
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT_EQ(status.error, std::string());
	UAM_ASSERT_EQ(Paths(status), (std::set<std::string>{"b.txt"}));
}

UAM_TEST(SvnBaselineReportsStaleAfterExternalUpdate)
{
	if (!RealSvnAvailable()) return;
	SvnBaselineChat fixture;
	Svn(fixture.other, {"update"});
	Write(fixture.other / "lib" / "x.txt", "x\n");
	Write(fixture.other / "lib" / "y.txt", "y\n");
	Svn(fixture.other, {"add", "--", "lib"});
	Svn(fixture.other, {"commit", "-m", "library"});
	Svn(fixture.checkout, {"update"});
	Svn(fixture.checkout, {"propset", "svn:externals", "^/lib ext", "."});
	Svn(fixture.checkout, {"commit", "-m", "external"});
	Svn(fixture.checkout, {"update"});
	UAM_ASSERT_EQ(ReadFile(fixture.checkout / "ext" / "x.txt"), std::string("x\n"));
	Write(fixture.checkout / "ext" / "x.txt", "x\nlocal\n");
	fixture.Capture();
	const fs::path record = fixture.app.data_root / "repository-review" / (uam::hashing::Hex64(uam::hashing::Fnv1a64(fixture.chat.id)) + ".json");
	UAM_ASSERT(nlohmann::json::parse(ReadFile(record))["externals"].contains("ext"));
	UAM_ASSERT(!fixture.SinceChat().baseline_unavailable);
	Write(fixture.other / "lib" / "y.txt", "y\nincoming\n");
	Svn(fixture.other, {"commit", "-m", "library change"});
	// Only the external moves; the root keeps its revision.
	Svn(fixture.checkout / "ext", {"update"});
	const uam::VcsCommitStatus status = fixture.SinceChat();
	UAM_ASSERT(status.baseline_unavailable);
	UAM_ASSERT(status.error.find("updated") != std::string::npos);
}
