#include "test_harness.h"

#include "app/vcs_adapter_provider.h"

#include "app/vcs_adapter_registry.h"
#include "common/paths/path_utils.h"
#include "common/platform/adapter_process_platform.h"
#include "common/platform/platform_services.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <string>
#include <thread>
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

	/// A minimal adapter the tests shape with its first argument; the second, when given, is a file it appends one line
	/// to each time it starts, so a test can count launches.
	fs::path WriteFakeAdapter(const fs::path& folder)
	{
		fs::create_directories(folder);
		const fs::path script = folder / "fake_adapter.py";
		std::ofstream(script) << R"PY(import json, os, sys, time
mode = sys.argv[1] if len(sys.argv) > 1 else ""
if len(sys.argv) > 2:
    with open(sys.argv[2], "a") as starts:
        starts.write("start\n")
def send(message):
    sys.stdout.write(json.dumps(message) + "\n")
    sys.stdout.flush()
for line in sys.stdin:
    message = json.loads(line)
    method, ident = message.get("method"), message.get("id")
    if method == "initialize" and mode.startswith("init-error-once:") and not os.path.exists(mode.split(":", 1)[1]):
        open(mode.split(":", 1)[1], "w").close()
        send({"jsonrpc": "2.0", "id": ident, "error": {"code": -32603, "message": "The server is not reachable."}})
    elif method == "initialize":
        count = 9 if mode == "nine-actions" else 1
        actions = [{"id": "web-%d" % index, "label": "Web %d" % index, "kind": "openUrl", "target": "https://example.com/%d" % index} for index in range(count)]
        send({"jsonrpc": "2.0", "id": ident, "result": {"protocolVersion": 1, "adapter": {"id": "fake", "name": "Fake"}, "capabilities": ["status"], "actions": actions}})
    elif method == "vcs/status" and mode == "big":
        sys.stdout.write('{"jsonrpc":"2.0","id":%d,"result":"%s"}\n' % (ident, "x" * (5 * 1024 * 1024)))
        sys.stdout.flush()
    elif method == "vcs/status" and mode == "stderr-forever":
        end = time.time() + 30
        while time.time() < end:
            sys.stderr.write("noise " * 1000 + "\n")
    elif method == "vcs/status" and mode.startswith("files:"):
        count = int(mode.split(":")[1])
        files = [{"path": "f%d.txt" % index, "status": "modified"} for index in range(count)]
        send({"jsonrpc": "2.0", "id": ident, "result": {"branchOrRevision": "b", "files": files, "truncated": mode.endswith(":truncated")}})
    elif method == "vcs/status":
        send({"jsonrpc": "2.0", "id": ident, "result": {"branchOrRevision": "b", "files": []}})
    elif method == "shutdown":
        send({"jsonrpc": "2.0", "id": ident, "result": None})
        break
    else:
        send({"jsonrpc": "2.0", "id": ident, "error": {"code": -32601, "message": "Unknown method."}})
)PY";
		return script;
	}

	std::size_t CountLines(const fs::path& file)
	{
		std::ifstream input(file);
		std::size_t lines = 0;
		for (std::string line; std::getline(input, line);) ++lines;
		return lines;
	}

	/// Records what UAM asks the file manager to do, so a test can prove an action is only ever revealed.
	class RecordingFileManager final : public IPlatformFileDialogService
	{
	  public:
		mutable std::vector<std::string> calls;
		bool SupportsNativeDialogs() const override { return true; }
		bool BrowsePath(PlatformPathBrowseTarget, const std::filesystem::path&, std::string*, std::string*) const override { calls.push_back("browse"); return false; }
		bool OpenFolderInFileManager(const std::filesystem::path&, std::string*, const std::filesystem::path&) const override { calls.push_back("open-folder"); return true; }
		bool OpenFolderInEditorPreset(const std::filesystem::path&, const std::string&, std::string*) const override { calls.push_back("open-editor"); return true; }
		bool RevealPathInFileManager(const std::filesystem::path& path, std::string*) const override { calls.push_back("reveal-or-open-parent:" + path.filename().string()); return true; }
		bool SelectPathInFileManager(const std::filesystem::path& path, std::string*) const override { calls.push_back("select:" + path.filename().string()); return true; }
		bool OpenFileInTextEditor(const std::filesystem::path&, std::string*) const override { calls.push_back("open-text"); return true; }
		bool OpenFileWithDefaultApplication(const std::filesystem::path&, std::string*) const override { calls.push_back("open-default"); return true; }
	};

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
	// Its status reply is one 5 MiB line, over the 4 MiB limit.
	auto provider = Provider(temp, workspace, {WriteFakeAdapter(temp.root / "fake").string(), "big"});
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

UAM_TEST(AdapterDeeplyNestedReplyStopsAdapter)
{
	TempDir temp("uam-vcs-adapter-deep");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	// A complete message 100,000 levels deep: copying it would overflow the stack, so it must be refused while read.
	auto provider = Provider(temp, workspace, Misbehaving("deep-nesting"));
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.error.find("stopped responding") != std::string::npos);
	UAM_ASSERT_EQ(provider->TakeNotices().size(), std::size_t{1});
}

UAM_TEST(AdapterHangTimesOut)
{
	TempDir temp("uam-vcs-adapter-hang");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	auto provider = Provider(temp, workspace, Misbehaving("hang-on-status"));
	provider->SetRequestTimeoutForTests(1500);
	const auto start = std::chrono::steady_clock::now();
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	// The fixture sleeps 30 s: only the request limit ends this.
	UAM_ASSERT(SecondsSince(start) < 6.0);
	UAM_ASSERT(status.error.find("stopped responding") != std::string::npos);
	UAM_ASSERT_EQ(provider->TakeNotices().size(), std::size_t{1});
}

UAM_TEST(AdapterStandardErrorCannotOutrunTheLimit)
{
	TempDir temp("uam-vcs-adapter-stderr");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	// A burst far larger than a pipe buffer is drained and the adapter still answers; only the last 64 KiB is kept.
	auto flood = Provider(temp, workspace, Misbehaving("stderr-flood"));
	uam::VcsCommitStatus status;
	flood->Status(false, status);
	UAM_ASSERT(status.available);
	UAM_ASSERT(!flood->StderrTail().empty());
	UAM_ASSERT(flood->StderrTail().size() <= uam::vcs_adapter::kMaxStderrBytes);

	// An adapter writing standard error without pause, and never answering, is still stopped at the request limit.
	auto writer = Provider(temp, workspace, {WriteFakeAdapter(temp.root / "fake").string(), "stderr-forever"});
	writer->SetRequestTimeoutForTests(1500);
	const auto start = std::chrono::steady_clock::now();
	uam::VcsCommitStatus endless;
	writer->Status(false, endless);
	UAM_ASSERT(SecondsSince(start) < 8.0);
	UAM_ASSERT(!endless.available);
	UAM_ASSERT_EQ(writer->TakeNotices().size(), std::size_t{1});
}

UAM_TEST(AdapterStrayOutputStopsAdapter)
{
	TempDir temp("uam-vcs-adapter-stray");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	// An answer to another request, or anything else on standard output, breaks the protocol.
	for (const char* mode : {"wrong-id", "noise-on-status"})
	{
		auto provider = Provider(temp, workspace, Misbehaving(mode));
		uam::VcsCommitStatus status;
		provider->Status(false, status);
		UAM_ASSERT(!status.available);
		UAM_ASSERT(status.error.find("stopped responding") != std::string::npos);
		UAM_ASSERT_EQ(provider->TakeNotices().size(), std::size_t{1});
	}
}

UAM_TEST(AdapterStatusAndActionLimits)
{
	TempDir temp("uam-vcs-adapter-limits");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	const std::string script = WriteFakeAdapter(temp.root / "fake").string();

	// Exactly 10,000 files, marked truncated, is a status with a warning.
	auto full = Provider(temp, workspace, {script, "files:10000:truncated"});
	uam::VcsCommitStatus status;
	full->Status(false, status);
	UAM_ASSERT(status.available);
	UAM_ASSERT_EQ(status.changed_files.size(), uam::vcs_adapter::kMaxStatusFiles);
	UAM_ASSERT(!status.warning.empty());

	// One more is a status UAM cannot read (not a stop: the adapter answered in time and in form).
	auto over = Provider(temp, workspace, {script, "files:10001"});
	uam::VcsCommitStatus refused;
	over->Status(false, refused);
	UAM_ASSERT(!refused.available);
	UAM_ASSERT(refused.changed_files.empty());
	UAM_ASSERT(refused.error.find("cannot read") != std::string::npos);

	// Nine actions are refused at the handshake, and the refusal stands without starting the adapter again.
	const fs::path starts = temp.root / "starts.txt";
	auto many = Provider(temp, workspace, {script, "nine-actions", starts.string()});
	uam::VcsCommitStatus first;
	many->Status(false, first);
	UAM_ASSERT(first.error.find("more than 8 actions") != std::string::npos);
	uam::VcsCommitStatus second;
	many->Status(false, second);
	UAM_ASSERT_EQ(second.error, first.error);
	UAM_ASSERT_EQ(CountLines(starts), std::size_t{1});
	UAM_ASSERT(many->TakeNotices().empty());
}

UAM_TEST(AdapterFileActionsAreOnlyRevealed)
{
	TempDir temp("uam-vcs-adapter-reveal");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	// A folder that macOS or Windows would run if it were opened, and a plain file: both are only selected.
	fs::create_directories(workspace / "Tool.app" / "Contents");
	RecordingFileManager files;
	for (const char* target : {"Tool.app", "a.txt", "."})
	{
		uam::vcs_adapter::ResolvedAction action;
		action.kind = "openFile";
		UAM_ASSERT_EQ(uam::vcs_adapter::CheckFileTarget(workspace, target, action.file), std::string{});
		UAM_ASSERT_EQ(uam::vcs_adapter::RevealResolvedFile(action, files), std::string{});
	}
	// Only the select-only reveal: the ordinary one opens the parent folder when the item has gone.
	UAM_ASSERT_EQ(files.calls.size(), std::size_t{3});
	for (const std::string& call : files.calls) UAM_ASSERT(call.starts_with("select:"));
	UAM_ASSERT_EQ(files.calls.front(), std::string("select:Tool.app"));

	// An item that disappears after its check is refused without asking the file manager for anything, so a missing
	// Tool.app/README can never become a request to open Tool.app.
	fs::create_directories(workspace / "Tool.app" / "Contents");
	std::ofstream(workspace / "Tool.app" / "README") << "x";
	uam::vcs_adapter::ResolvedAction vanished;
	vanished.kind = "openFile";
	UAM_ASSERT_EQ(uam::vcs_adapter::CheckFileTarget(workspace, "Tool.app/README", vanished.file), std::string{});
	fs::remove(workspace / "Tool.app" / "README");
	UAM_ASSERT(!uam::vcs_adapter::RevealResolvedFile(vanished, files).empty());
	UAM_ASSERT_EQ(files.calls.size(), std::size_t{3});

	// A web address is never handed to the file manager.
	uam::vcs_adapter::ResolvedAction web;
	web.kind = "openUrl";
	web.url = "https://example.com/";
	UAM_ASSERT(!uam::vcs_adapter::RevealResolvedFile(web, files).empty());
	UAM_ASSERT_EQ(files.calls.size(), std::size_t{3});

	// A link inside the workspace that points outside it is refused after resolving links.
	fs::create_directories(temp.root / "outside");
	std::error_code link_error;
	fs::create_directory_symlink(temp.root / "outside", workspace / "escape", link_error);
	if (!link_error)
	{
		fs::path resolved;
		UAM_ASSERT(!uam::vcs_adapter::CheckFileTarget(workspace, "escape", resolved).empty());
		UAM_ASSERT(!uam::vcs_adapter::CheckFileTarget(workspace, (workspace / "escape").string(), resolved).empty());
	}
}

UAM_TEST(AdapterStartsAgainAfterAnInitializeError)
{
	TempDir temp("uam-vcs-adapter-init-error");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	const fs::path script = WriteFakeAdapter(temp.root / "fake");
	const fs::path starts = temp.root / "starts.txt";
	auto provider = Provider(temp, workspace, {script.string(), "init-error-once:" + (temp.root / "failed-once").string(), starts.string()});

	// It answered, so nothing is counted or notified, and no process that never handshook is left behind.
	uam::VcsCommitStatus first;
	provider->Status(false, first);
	UAM_ASSERT(!first.available);
	UAM_ASSERT(first.error.find("The server is not reachable.") != std::string::npos);
	UAM_ASSERT(provider->TakeNotices().empty());
	UAM_ASSERT(fs::is_empty(temp.root / "sessions"));

	uam::VcsCommitStatus second;
	provider->Status(false, second);
	UAM_ASSERT_EQ(second.error, std::string{});
	UAM_ASSERT(second.available);
	UAM_ASSERT_EQ(CountLines(starts), std::size_t{2});
}

UAM_TEST(AdapterRemovedDuringARequestReturnsAtOnce)
{
	TempDir temp("uam-vcs-adapter-removed");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	auto provider = Provider(temp, workspace, Misbehaving("hang-on-status"));
	uam::VcsCommitStatus status;
	const auto start = std::chrono::steady_clock::now();
	std::thread request([&] { provider->Status(false, status); });
	std::this_thread::sleep_for(std::chrono::milliseconds(800));
	// Removed in Settings while the adapter hangs: the request does not hold it for the full 10 s, and it is not a stop.
	provider->Shutdown(true);
	request.join();
	UAM_ASSERT(SecondsSince(start) < 8.0);
	UAM_ASSERT(status.error.find("changed in Settings") != std::string::npos);
	UAM_ASSERT(provider->TakeNotices().empty());
	UAM_ASSERT(fs::is_empty(temp.root / "sessions"));
}

UAM_TEST(AdapterStopEndsEarlyWhenUamCloses)
{
	TempDir temp("uam-vcs-adapter-closing");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	auto provider = Provider(temp, workspace, Misbehaving("ignores-shutdown"));
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT(status.available);
	const auto start = std::chrono::steady_clock::now();
	std::thread closing([&]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		provider->Abort();
	});
	provider->Shutdown(true);
	closing.join();
	// It would otherwise wait the full 2 s for the adapter to exit by itself.
	UAM_ASSERT(SecondsSince(start) < 1.8);
}

UAM_TEST(AdapterPathsMayHoldAColonThatIsNoDrive)
{
	TempDir temp("uam-vcs-adapter-colon");
	auto provider = Provider(temp, MakeSampleWorkspace(temp.root), Misbehaving("colon-in-name"));
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT_EQ(status.error, std::string{});
	UAM_ASSERT(std::ranges::find(status.changed_files, "1:notes.txt", &uam::VcsChangedFile::path) != status.changed_files.end());
}

UAM_TEST(AdapterFileActionsAcceptAWorkspaceWithATrailingSeparator)
{
	TempDir temp("uam-vcs-adapter-separator");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	fs::path resolved;
	for (const char* target : {".", "a.txt"})
	{
		UAM_ASSERT_EQ(uam::vcs_adapter::CheckFileTarget(workspace / "", target, resolved), std::string{});
		UAM_ASSERT(uam::paths::IsSameOrInsideRoot(workspace, resolved));
	}
	UAM_ASSERT(!uam::vcs_adapter::CheckFileTarget(workspace / "", "../outside.txt", resolved).empty());
	UAM_ASSERT(!uam::vcs_adapter::CheckFileTarget(workspace / "", (temp.root / "workspace-other").string(), resolved).empty());
}

UAM_TEST(AdapterEnvironmentUsesTheLaunchersSearchFolders)
{
	const auto value = [](const std::vector<std::pair<std::string, std::string>>& environment, std::string_view name)
	{
		std::string found;
		for (const auto& [key, text] : environment)
			if (key == name) found += "[" + text + "]";
		return found;
	};
#if defined(_WIN32)
	const std::string joined = "[/first folder;/second]";
#else
	const std::string joined = "[/first folder:/second]";
#endif
	// The platform's search folders replace PATH: an app opened from the macOS Dock has only the system ones in it.
	const auto given = uam::platform::MinimalEnvironment({"/first folder", "/second"});
	UAM_ASSERT_EQ(value(given, "PATH"), joined);
	UAM_ASSERT_EQ(value(given, "PYTHONDONTWRITEBYTECODE"), std::string{"[1]"});
	const std::string own_path = value(uam::platform::MinimalEnvironment(), "PATH");
	UAM_ASSERT(!own_path.empty() && own_path != joined);
}

UAM_TEST(AdapterTurnOnNeverWaitsForARequest)
{
	TempDir temp("uam-vcs-adapter-turn-on");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	auto provider = Provider(temp, workspace, Misbehaving("hang-on-status"));
	provider->SetRequestTimeoutForTests(3000);
	std::atomic<bool> done{false};
	std::thread request([&]
	{
		uam::VcsCommitStatus status;
		provider->Status(false, status);
		done = true;
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(800));
	// Settings reads and turns on adapters from other threads while a request holds this one.
	const auto start = std::chrono::steady_clock::now();
	UAM_ASSERT(!provider->TurnedOff());
	provider->TurnOn();
	UAM_ASSERT(SecondsSince(start) < 0.5);
	UAM_ASSERT(!done);
	request.join();
}

#if !defined(_WIN32)
namespace
{
	/// A real adapter registration, as Settings saves it: a program in a folder of its own that starts the sample adapter
	/// and first reports, on standard error, the names of the variables it was given.
	uam::vcs_adapter::AdapterRegistration RealRegistration(const fs::path& folder)
	{
		fs::create_directories(folder);
		std::ofstream(folder / "env_probe.py") << "import os, runpy, sys\n"
		                                         "sys.stderr.write('ENV:' + ','.join(sorted(os.environ)) + ' CWD:' + os.getcwd() + '\\n')\n"
		                                         "sys.stderr.flush()\n"
		                                         "sys.argv = [sys.argv[0]]\n"
		                                         "runpy.run_path(" << nlohmann::json((kAdapterDir / "sample_folder_adapter.py").string()).dump() << ", run_name='__main__')\n";
		const fs::path program = folder / "adapter";
		std::ofstream(program) << "#!/bin/sh\nexec " << nlohmann::json(std::string(UAM_TEST_PYTHON)).dump() << " " << nlohmann::json((folder / "env_probe.py").string()).dump() << "\n";
		fs::permissions(program, fs::perms::owner_all, fs::perm_options::add);
		uam::vcs_adapter::AdapterRegistration registration;
		registration.name = "Probe";
		registration.executable = program.string();
		return registration;
	}
} // namespace

UAM_TEST(ApprovedAdapterLaunchesWithMinimalEnvironment)
{
	TempDir temp("uam-vcs-adapter-real");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	ScopedEnvVar secret("UAM_TEST_PROVIDER_SECRET", "must-not-reach-adapters");
	uam::vcs_adapter::Registry registry;
	UAM_ASSERT_EQ(uam::vcs_adapter::Add(registry, RealRegistration(temp.root / "probe"), {workspace}), std::string{});
	std::string error;
	const std::string fingerprint = uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error);
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, registry.adapters.front().id, fingerprint, {workspace}), std::string{});
	UAM_ASSERT(uam::vcs_adapter::Save(temp.root / "data", registry, &error));
	const std::string id = registry.adapters.front().id;

	// Through the same path the commit panel uses: the registry, the approval check and `env -i`.
	const std::shared_ptr<uam::vcs_adapter::AdapterVcsProvider> provider = uam::vcs_adapter::AdapterFor(temp.root / "data", id, workspace, false, error);
	UAM_ASSERT(provider != nullptr);
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT_EQ(status.error, std::string{});
	UAM_ASSERT(status.available);
	const std::string reported = provider->StderrTail();
	UAM_ASSERT(reported.find("ENV:") != std::string::npos);
	UAM_ASSERT(reported.find("PATH") != std::string::npos);
	UAM_ASSERT(reported.find("UAM_TEST_PROVIDER_SECRET") == std::string::npos);
	// It runs in its own empty folder under UAM's data folder, never the workspace.
	UAM_ASSERT(reported.find("vcs-adapter-sessions") != std::string::npos);
	UAM_ASSERT(reported.find(" CWD:" + workspace.string()) == std::string::npos);

	// An SSH chat never reaches the adapter.
	UAM_ASSERT(uam::vcs_adapter::AdapterFor(temp.root / "data", id, workspace, true, error) == nullptr);

	// Removed in Settings: it stops, and nothing starts it again.
	uam::vcs_adapter::ForgetAdapter(id);
	uam::VcsCommitStatus after_remove;
	provider->Status(false, after_remove);
	UAM_ASSERT(!after_remove.available);
	UAM_ASSERT(after_remove.error.find("changed in Settings") != std::string::npos);
	UAM_ASSERT(!fs::exists(temp.root / "data" / "vcs-adapter-sessions") || fs::is_empty(temp.root / "data" / "vcs-adapter-sessions"));
}

UAM_TEST(ApprovedAdapterRefusedAfterCoveredFileChanges)
{
	TempDir temp("uam-vcs-adapter-changed");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	uam::vcs_adapter::Registry registry;
	UAM_ASSERT_EQ(uam::vcs_adapter::Add(registry, RealRegistration(temp.root / "probe"), {workspace}), std::string{});
	std::string error;
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, registry.adapters.front().id, uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error), {workspace}), std::string{});
	const uam::vcs_adapter::AdapterRegistration approved = registry.adapters.front();

	// The approval covers every file in the adapter's folder: an added line asks again before the next launch.
	std::ofstream(temp.root / "probe" / "env_probe.py", std::ios::app) << "# changed\n";
	uam::vcs_adapter::AdapterVcsProvider provider(approved, workspace, temp.root / "sessions", false);
	uam::VcsCommitStatus status;
	provider.Status(false, status);
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.error.find("Review and allow") != std::string::npos);
	UAM_ASSERT(!fs::exists(temp.root / "sessions"));
}

UAM_TEST(AdapterKeepsItsApprovalAfterLoadingItsOwnModule)
{
	TempDir temp("uam-vcs-adapter-module");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	uam::vcs_adapter::AdapterRegistration registration = RealRegistration(temp.root / "probe");
	std::ofstream(temp.root / "probe" / "probe_helper.py") << "LOADED = True\n";
	{
		std::ifstream input(temp.root / "probe" / "env_probe.py");
		const std::string source{std::istreambuf_iterator<char>(input), {}};
		input.close();
		std::ofstream(temp.root / "probe" / "env_probe.py") << "import probe_helper\n" << source;
	}
	uam::vcs_adapter::Registry registry;
	UAM_ASSERT_EQ(uam::vcs_adapter::Add(registry, registration, {workspace}), std::string{});
	std::string error;
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, registry.adapters.front().id, uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error), {workspace}), std::string{});
	const uam::vcs_adapter::AdapterRegistration approved = registry.adapters.front();

	// Python would write `__pycache__` beside the module, which changes the approved folder and asks for approval again.
	for (int run = 0; run < 2; ++run)
	{
		uam::vcs_adapter::AdapterVcsProvider provider(approved, workspace, temp.root / "sessions", false);
		uam::VcsCommitStatus status;
		provider.Status(false, status);
		UAM_ASSERT_EQ(status.error, std::string{});
		UAM_ASSERT(status.available);
	}
	UAM_ASSERT(!fs::exists(temp.root / "probe" / "__pycache__"));
}

UAM_TEST(ApprovedAdapterRefusedInsideAnotherRegisteredWorkspace)
{
	TempDir temp("uam-vcs-adapter-other-workspace");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	uam::vcs_adapter::Registry registry;
	UAM_ASSERT_EQ(uam::vcs_adapter::Add(registry, RealRegistration(temp.root / "other" / "probe"), {workspace}), std::string{});
	std::string error;
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, registry.adapters.front().id, uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error), {workspace}), std::string{});
	UAM_ASSERT(uam::vcs_adapter::Save(temp.root / "data", registry, &error));
	const std::string id = registry.adapters.front().id;

	// The folder above the adapter became a workspace after it was allowed: Settings says so, and it is not started either.
	const auto refused = uam::vcs_adapter::AdapterFor(temp.root / "data", id, workspace, false, error, {workspace, temp.root / "other"});
	UAM_ASSERT(refused != nullptr);
	uam::VcsCommitStatus status;
	refused->Status(false, status);
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.error.find("Review and allow") != std::string::npos);

	// Without that workspace the same approval stands.
	const auto allowed = uam::vcs_adapter::AdapterFor(temp.root / "data", id, workspace, false, error, {workspace});
	UAM_ASSERT(allowed != nullptr);
	uam::VcsCommitStatus after;
	allowed->Status(false, after);
	UAM_ASSERT_EQ(after.error, std::string{});
	uam::vcs_adapter::ForgetAdapter(id);
}

UAM_TEST(AdapterStopAlsoStopsDescendantsThatLeftItsGroup)
{
	TempDir temp("uam-vcs-adapter-setsid");
	const fs::path workspace = MakeSampleWorkspace(temp.root);
	// The adapter starts a child in a new session (outside its process group) that writes a marker after 3 s, then
	// hangs; stopping the adapter must stop that child too.
	const fs::path marker = temp.root / "survived.txt";
	const fs::path script = temp.root / "escaping_adapter.py";
	std::ofstream(script) << "import json, subprocess, sys, time\n"
	                         "child = \"import sys, time; time.sleep(3); open(sys.argv[1], 'w').write('alive')\"\n"
	                         "for line in sys.stdin:\n"
	                         "    m = json.loads(line)\n"
	                         "    if m['method'] == 'initialize':\n"
	                         "        print(json.dumps({'jsonrpc': '2.0', 'id': m['id'], 'result': {'protocolVersion': 1, 'adapter': {'id': 'escape', 'name': 'Escape'}, 'capabilities': ['status'], 'actions': []}}), flush=True)\n"
	                         "    else:\n"
	                         "        subprocess.Popen([sys.executable, '-c', child, sys.argv[1]], start_new_session=True, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
	                         "        time.sleep(30)\n";
	auto provider = Provider(temp, workspace, {script.string(), marker.string()});
	provider->SetRequestTimeoutForTests(1000);
	uam::VcsCommitStatus status;
	provider->Status(false, status);
	UAM_ASSERT(!status.available);
	std::this_thread::sleep_for(std::chrono::milliseconds(3500));
	UAM_ASSERT(!fs::exists(marker));
}
#endif

#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

UAM_TEST(AdapterStopNeverKillsAReusedProcessNumber)
{
	// A process standing in for a descendant whose number the system has since given to a new process.
	const pid_t child = fork();
	if (child == 0)
	{
		execl("/bin/sleep", "sleep", "30", static_cast<char*>(nullptr));
		_exit(127);
	}
	UAM_ASSERT(child > 0);
	std::optional<uam::vcs_adapter::ProcessIdentity> identity;
	for (int attempt = 0; attempt < 100 && !identity; ++attempt)
	{
		identity = uam::vcs_adapter::ReadProcessIdentity(child);
		if (!identity) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(identity.has_value());

	// A different start time: the recorded process is gone, so the number is left alone.
	uam::vcs_adapter::ProcessIdentity reused = *identity;
	reused.start += 1;
	UAM_ASSERT_EQ(uam::vcs_adapter::KillUnchangedProcesses({reused}), std::size_t{0});
	UAM_ASSERT_EQ(::kill(child, 0), 0);

	// The same start time: still the recorded process, so it is stopped.
	UAM_ASSERT_EQ(uam::vcs_adapter::KillUnchangedProcesses({*identity}), std::size_t{1});
	int status = 0;
	UAM_ASSERT_EQ(waitpid(child, &status, 0), child);
	UAM_ASSERT(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}
#endif
