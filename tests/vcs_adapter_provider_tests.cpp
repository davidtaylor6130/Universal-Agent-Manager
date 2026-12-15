#include "test_harness.h"

#include "app/vcs_adapter_provider.h"

#include <chrono>
#include <fstream>
#include <string>
#include <vector>

using namespace uam_test;

// CMake passes the Python that runs the conformance self-test and the source folder holding the sample adapters.
#ifndef UAM_TEST_PYTHON
#define UAM_TEST_PYTHON "python3"
#endif
#ifndef UAM_TEST_ADAPTER_DIR
#define UAM_TEST_ADAPTER_DIR "tools/vcs-adapter"
#endif

namespace
{
	const fs::path kAdapterDir = fs::path(UAM_TEST_ADAPTER_DIR);

	/// A folder the sample adapter treats as a repository: one modified file against its `.foldervcs/base` baseline.
	fs::path MakeSampleWorkspace(const fs::path& root)
	{
		const fs::path workspace = root / "workspace";
		fs::create_directories(workspace / ".foldervcs" / "base");
		std::ofstream(workspace / ".foldervcs" / "base" / "a.txt", std::ios::binary) << "one\n";
		std::ofstream(workspace / "a.txt", std::ios::binary) << "two\n";
		return workspace;
	}

	/// The adapter process as the tests start it: no approval needed, the same transport as a registered one.
	std::unique_ptr<uam::vcs_adapter::AdapterVcsProvider> Provider(const TempDir& temp, const fs::path& workspace, std::vector<std::string> args, bool remote = false)
	{
		uam::vcs_adapter::AdapterRegistration registration;
		registration.id = "adapter-test";
		registration.name = "Folder";
		auto provider = std::make_unique<uam::vcs_adapter::AdapterVcsProvider>(registration, workspace, temp.root / "sessions", remote);
		uam::vcs_adapter::AdapterLaunch launch;
		launch.argv = {UAM_TEST_PYTHON};
		launch.argv.insert(launch.argv.end(), args.begin(), args.end());
		provider->SetLaunchForTests(std::move(launch));
		return provider;
	}

	std::vector<std::string> Misbehaving(const std::string& mode)
	{
		return {(kAdapterDir / "fixtures" / "misbehaving_adapter.py").string(), mode};
	}

	std::vector<std::string> Sample()
	{
		return {(kAdapterDir / "sample_folder_adapter.py").string()};
	}

	double SecondsSince(std::chrono::steady_clock::time_point start)
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	}
} // namespace

UAM_TEST(SampleAdapterStatusRoundTrip)
{
	TempDir temp("uam-vcs-adapter-sample");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	auto provider = Provider(temp, workspace, Sample());

	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT_EQ(status.error, std::string{});
	UAM_ASSERT(status.available);
	UAM_ASSERT_EQ(status.changed_files.size(), std::size_t{1});
	UAM_ASSERT_EQ(status.changed_files.front().path, std::string("a.txt"));
	UAM_ASSERT_EQ(status.changed_files.front().status, std::string(" M"));

	// The handshake declares read-only capabilities only, so the commit panel greys every write.
	const uam::vcs_adapter::AdapterHandshake declared = provider->Declaration();
	UAM_ASSERT_EQ(declared.id, std::string("folder-sample"));
	UAM_ASSERT(provider->Declares(uam::vcs::VcsCapability::Status));
	UAM_ASSERT(provider->Declares(uam::vcs::VcsCapability::Diff));
	UAM_ASSERT(!provider->Declares(uam::vcs::VcsCapability::Commit));

	std::string error;
	const std::string patch = provider->Diff("a.txt", &error);
	UAM_ASSERT_EQ(error, std::string{});
	UAM_ASSERT(patch.find("+two") != std::string::npos);
	UAM_ASSERT(provider->Diff("../outside.txt", &error).empty() && !error.empty());

	// The sample's fixed action reveals the workspace itself.
	uam::vcs_adapter::ResolvedAction action;
	UAM_ASSERT_EQ(provider->ResolveAction("show-folder", "", "", action), std::string{});
	UAM_ASSERT_EQ(action.kind, std::string("openFile"));
	UAM_ASSERT(fs::equivalent(action.file, workspace));

	// Only one process: the second request reuses it, and nothing was ever noticed.
	uam::VcsCommitStatus again;
	provider->Status(false, again);
	UAM_ASSERT(again.available);
	UAM_ASSERT(provider->TakeNotices().empty());
	provider->Shutdown();
	UAM_ASSERT(!fs::exists(temp.root / "sessions") || fs::is_empty(temp.root / "sessions"));
}

UAM_TEST(AdapterCrashDoesNotHangStatus)
{
	TempDir temp("uam-vcs-adapter-crash");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	auto provider = Provider(temp, workspace, Misbehaving("crash-on-status"));

	const auto start = std::chrono::steady_clock::now();
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT(SecondsSince(start) < 8.0);
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.error.find("stopped responding") != std::string::npos);
	const std::vector<std::string> notices = provider->TakeNotices();
	UAM_ASSERT_EQ(notices.size(), std::size_t{1});
	UAM_ASSERT_EQ(notices.front(), std::string("The Folder adapter stopped responding."));
	UAM_ASSERT(!provider->TurnedOff());
}

UAM_TEST(AdapterThreeStopsTurnsOff)
{
	TempDir temp("uam-vcs-adapter-stops");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	auto provider = Provider(temp, workspace, Misbehaving("crash-on-status"));

	// Each request starts the adapter again; nothing restarts it in between.
	for (int stop = 1; stop <= 3; ++stop)
	{
		uam::VcsCommitStatus status;
		provider->Status(false, status);
		UAM_ASSERT(!status.available);
		UAM_ASSERT_EQ(provider->TurnedOff(), stop == 3);
	}
	const std::vector<std::string> notices = provider->TakeNotices();
	UAM_ASSERT_EQ(notices.size(), std::size_t{3});
	UAM_ASSERT(notices.back().find("turned off for this workspace") != std::string::npos);

	// Off: the next request does not start it, and says how to turn it back on.
	const auto start = std::chrono::steady_clock::now();
	uam::VcsCommitStatus off;
	provider->Status(false, off);
	UAM_ASSERT(SecondsSince(start) < 1.0);
	UAM_ASSERT(off.error.find("Turn it back on in Settings") != std::string::npos);
	UAM_ASSERT(provider->TakeNotices().empty());

	// Turned back on, the next request starts it again (and it stops once more).
	provider->TurnOn();
	uam::VcsCommitStatus on;
	provider->Status(false, on);
	UAM_ASSERT(on.error.find("stopped responding") != std::string::npos);
	UAM_ASSERT(!provider->TurnedOff());
}

UAM_TEST(AdapterOversizeMessageStopsAdapter)
{
	TempDir temp("uam-vcs-adapter-oversize");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	// A minimal adapter whose status reply is one 5 MiB line, over the 4 MiB limit.
	const fs::path script = temp.root / "big_adapter.py";
	std::ofstream(script) << R"PY(import json, sys
for line in sys.stdin:
    message = json.loads(line)
    if message["method"] == "vcs/status":
        sys.stdout.write('{"jsonrpc":"2.0","id":%d,"result":"%s"}\n' % (message["id"], "x" * (5 * 1024 * 1024)))
    else:
        result = {"protocolVersion": 1, "adapter": {"id": "big", "name": "Big"}, "capabilities": ["status"], "actions": []} if message["method"] == "initialize" else None
        sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": result}) + "\n")
    sys.stdout.flush()
)PY";
	auto provider = Provider(temp, workspace, {script.string()});
	const auto start = std::chrono::steady_clock::now();
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT(SecondsSince(start) < 8.0);
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.changed_files.empty());
	UAM_ASSERT_EQ(provider->TakeNotices().size(), std::size_t{1});
}

UAM_TEST(AdapterActionsRejectNonHttpUrls)
{
	for (const char* refused : {"javascript:alert(1)", "file:///etc/passwd", "ftp://example.com/x", "https://user:secret@example.com/", "http://", "vscode://open",
	         "https://exa mple.com/"})
		UAM_ASSERT(!uam::vcs_adapter::CheckUrlTarget(refused).empty());
	UAM_ASSERT_EQ(uam::vcs_adapter::CheckUrlTarget("https://example.com/repo?x=1#top"), std::string{});
	UAM_ASSERT_EQ(uam::vcs_adapter::CheckUrlTarget("HTTP://[::1]:8080/"), std::string{});

	TempDir temp("uam-vcs-adapter-actions");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	fs::path resolved;
	for (const char* refused : {"../outside.txt", "//server/share/x", "\\\\server\\share\\x", "missing.txt"})
		UAM_ASSERT(!uam::vcs_adapter::CheckFileTarget(workspace, refused, resolved).empty());
	UAM_ASSERT(!uam::vcs_adapter::CheckFileTarget(workspace, (temp.root / "sessions").string(), resolved).empty());
	UAM_ASSERT_EQ(uam::vcs_adapter::CheckFileTarget(workspace, "a.txt", resolved), std::string{});

	// An adapter declaring a javascript: action is not stopped, but the action never opens.
	auto provider = Provider(temp, workspace, Misbehaving("bad-url-action"));
	uam::vcs_adapter::ResolvedAction action;
	UAM_ASSERT(!provider->ResolveAction("web", "", "", action).empty());
	UAM_ASSERT(action.url.empty());
	UAM_ASSERT(provider->TakeNotices().empty());

	// One declaring a kind that runs a command is refused at the handshake, with a plain line and no stop counted.
	auto runner = Provider(temp, workspace, Misbehaving("run-command-action"));
	uam::VcsCommitStatus status;
	runner->Status(false, status);
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.error.find("UAM refused the Folder adapter") != std::string::npos);
	UAM_ASSERT(runner->TakeNotices().empty());
}

UAM_TEST(AdapterRefusedForSshWorkspace)
{
	TempDir temp("uam-vcs-adapter-ssh");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	auto provider = Provider(temp, workspace, Sample(), true);
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.error.find("only on this computer") != std::string::npos);
	// Nothing was started: no handshake, no session folder, no stop counted.
	UAM_ASSERT(provider->Declaration().id.empty());
	UAM_ASSERT(!fs::exists(temp.root / "sessions"));
	UAM_ASSERT(provider->TakeNotices().empty());
}

UAM_TEST(UnapprovedAdapterNeverLaunches)
{
	TempDir temp("uam-vcs-adapter-unapproved");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	uam::vcs_adapter::AdapterRegistration registration;
	registration.id = "adapter-unapproved";
	registration.name = "Folder";
	registration.executable = UAM_TEST_PYTHON;
	registration.arguments = Sample();
	uam::vcs_adapter::AdapterVcsProvider provider(registration, workspace, temp.root / "sessions", false);
	uam::VcsCommitStatus status;
	provider.Status(false, status);
	UAM_ASSERT(status.error.find("Review and allow") != std::string::npos);
	UAM_ASSERT(!fs::exists(temp.root / "sessions"));
}
