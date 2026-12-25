// SVN through a Git mirror that UAM owns (#521): disposable file:// repositories, real svn and git, never the person's
// SVN configuration (a private --config-dir) or Git configuration (GIT_CONFIG_GLOBAL/NOSYSTEM). The real-SVN cases need
// POSIX; Windows is a later slice (D14), so they report Skipped there. Without svn, svnadmin or git they report Skipped
// (77), and fail under UAM_REQUIRE_SVN=1.
#include "app/svn_git_mirror_service.h"
#include "app/uam_control_svn_mirror.h"
#include "common/paths/workspace_root.h"
#include "common/paths/path_utils.h"
#include "common/vcs/svn_environment.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

// This program does not link the app's process service or diagnostic writer: the agent tools' work runs through the
// fixture's runner instead of CreateSvnGitMirrorRunner, and diagnostics are dropped.
namespace
{
	uam::SvnGitMirrorRunner g_tool_runner;
}
uam::SvnGitMirrorRunner uam::CreateSvnGitMirrorRunner() { return g_tool_runner; }
namespace uam::diagnostics
{
	void Write(std::string_view) {}
}

namespace
{
	struct Failure : std::runtime_error
	{
		using std::runtime_error::runtime_error;
	};

	void Check(bool condition, const std::string& message)
	{
		if (!condition) throw Failure(message);
	}

	std::string ReadAll(const fs::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}

	void WriteAll(const fs::path& path, const std::string& text)
	{
		fs::create_directories(path.parent_path());
		std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
	}

	std::string Trimmed(std::string text)
	{
		while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
		return text;
	}

	std::set<std::string> Lines(const std::string& text)
	{
		std::set<std::string> lines;
		std::istringstream stream(text);
		for (std::string line; std::getline(stream, line);)
			if (!line.empty()) lines.insert(line);
		return lines;
	}

	// Pure cases: no svn needed, so they run on every platform.

	void IgnorePatternTranslation()
	{
		Check(uam::SvnIgnorePatternToGitExclude("", "*.o", true) == "*.o", "client and inherited global ignores cover everything");
		Check(uam::SvnIgnorePatternToGitExclude("", "build", false) == "/build", "svn:ignore on the root covers its direct children only");
		Check(uam::SvnIgnorePatternToGitExclude("src", "*.gen", true) == "/src/**/*.gen", "svn:global-ignores covers every descendant");
		Check(uam::SvnIgnorePatternToGitExclude("lib[1]", "*.tmp", false) == "/lib\\[1]/*.tmp", "folder names are literal");
		Check(uam::SvnIgnorePatternToGitExclude("", "a/b", false).empty(), "SVN never matches a pattern with a slash");
		Check(uam::SvnIgnorePatternToGitExclude("", " Build Output ", false) == "/ Build Output\\ ", "spaces in and around a pattern belong to it");
		Check(uam::SvnGitMirrorUpstreamName("refs/uam-svn/upstream/branches/rel%201%2E0") == "svn/branches/rel%201%2E0" && uam::SvnGitMirrorUpstreamName("refs/uam-svn/upstream/trunk") == "svn/trunk" && uam::SvnGitMirrorUpstreamName("").empty(), "messages name the ref as Git has it");
		Check(uam::SvnIgnorePatternToGitExclude("", "#x", false) == "/\\#x" && uam::SvnIgnorePatternToGitExclude("", "!x", true) == "\\!x", "Git comment and negation characters are escaped");
		Check(uam::SvnPathToGitRef("refs/uam-svn/upstream", "branches/chat branchy 1.0") == "refs/uam-svn/upstream/branches/chat%20branchy%201%2E0", "ref segments are percent-encoded");
		Check(uam::SvnPathToGitRef("refs/uam-svn/upstream", "trunk") == "refs/uam-svn/upstream/trunk", "plain names stay readable");
		Check(uam::SvnPathToGitRef("svn", "trunk/a b/c", true) == "svn/trunk%2F/a%20b%2F/%2Fc" && uam::SvnPathToGitRef("svn", "trunk", true) == "svn/%2Ftrunk" && uam::SvnPathToGitRef("svn", "", true) == "svn/%2F", "a ref apart is never a folder of another path's ref");
		Check(uam::SvnGitMirrorDirectory("/d", "HTTPS://Svn.Example/Repo", "u") == uam::SvnGitMirrorDirectory("/d", "https://svn.example/Repo", "u"), "scheme and host ignore case");
		Check(uam::SvnGitMirrorDirectory("/d", "https://svn.example/Repo", "u") != uam::SvnGitMirrorDirectory("/d", "https://svn.example/repo", "u"), "the path keeps its case");
		Check(uam::SvnGitMirrorDirectory("/d", "https://a/r", "u") != uam::SvnGitMirrorDirectory("/d", "https://b/r", "u"), "svnsync copies share a UUID but not a URL");
		std::cout << "PASS: ignore-rule translation, ref encoding and mirror keys\n";
	}

	/// The adapter's guard for long checkouts and updates.
	void ActivityWatchStopsAnIdleOrCanceledCommand()
	{
		using namespace std::chrono_literals;
		const auto waited = [](const uam::SvnGitMirrorActivityWatch& watch, std::chrono::milliseconds limit)
		{
			const auto deadline = std::chrono::steady_clock::now() + limit;
			while (!watch.Token().stop_requested() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(5ms);
			return watch.Token().stop_requested();
		};
		{
			uam::SvnGitMirrorActivityWatch idle({}, 100ms);
			Check(waited(idle, 5000ms) && idle.TimedOut(), "no output for the limit stops the command");
		}
		{
			uam::SvnGitMirrorActivityWatch busy({}, 400ms);
			for (int tick = 0; tick < 40; ++tick)
			{
				busy.Touch();
				std::this_thread::sleep_for(20ms);
			}
			Check(!busy.Token().stop_requested() && !busy.TimedOut(), "steady output keeps it running past the limit");
		}
		{
			std::stop_source caller;
			uam::SvnGitMirrorActivityWatch canceled(caller.get_token(), 0ms);
			caller.request_stop();
			Check(waited(canceled, 5000ms) && !canceled.TimedOut(), "the caller's stop stops it, with no inactivity limit");
		}
		std::cout << "PASS: ActivityWatchStopsAnIdleOrCanceledCommand\n";
	}

#ifndef _WIN32
	struct Run
	{
		bool ok = false;
		std::string out, err;
	};

	/// argv only, in `directory`, with extra environment: the same shape as the app's process adapter.
	Run Execute(const std::vector<std::string>& argv, const fs::path& directory, const std::vector<std::pair<std::string, std::string>>& environment = {})
	{
		char err_template[] = "/tmp/uam-mirror-stderr-XXXXXX";
		const int err_fd = mkstemp(err_template);
		int out_pipe[2];
		if (err_fd < 0 || pipe(out_pipe) != 0) throw Failure("pipe");
		const pid_t child = fork();
		if (child == 0)
		{
			dup2(out_pipe[1], 1);
			dup2(err_fd, 2);
			close(out_pipe[0]);
			close(out_pipe[1]);
			const int null_fd = open("/dev/null", O_RDONLY);
			dup2(null_fd, 0);
			if (chdir(directory.c_str()) != 0) _exit(126);
			for (const auto& [name, value] : environment) setenv(name.c_str(), value.c_str(), 1);
			std::vector<char*> args;
			for (const auto& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
			args.push_back(nullptr);
			execvp(args[0], args.data());
			_exit(127);
		}
		close(out_pipe[1]);
		Run run;
		char buffer[65536];
		for (ssize_t count; (count = read(out_pipe[0], buffer, sizeof(buffer))) > 0;) run.out.append(buffer, static_cast<std::size_t>(count));
		close(out_pipe[0]);
		int status = 0;
		waitpid(child, &status, 0);
		close(err_fd);
		run.err = ReadAll(err_template);
		unlink(err_template);
		run.ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
		return run;
	}

	bool Available(const std::string& tool)
	{
		return Execute({tool, "--version"}, fs::temp_directory_path()).ok;
	}

	/// The app's shared SVN environment (a UTF-8 locale), as the production adapter passes it.
	std::vector<std::pair<std::string, std::string>> SvnEnv() { return uam::vcs::SvnEnvironment({}); }

	/// Git without the person's configuration, so a global hook or identity never decides a result.
	const std::vector<std::pair<std::string, std::string>> kGitEnvironment{
	    {"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_TERMINAL_PROMPT", "0"}, {"LC_ALL", "C"},
	    {"GIT_AUTHOR_NAME", "Agent"}, {"GIT_AUTHOR_EMAIL", "agent@example.invalid"}, {"GIT_COMMITTER_NAME", "Agent"}, {"GIT_COMMITTER_EMAIL", "agent@example.invalid"}};

	/// A repository with the standard layout, the person's checkout of trunk at r2 and a second user's checkout.
	struct Fixture
	{
		fs::path root, repository, config, data, checkout, other;
		std::string url;
		std::vector<std::string> log; // every command the mirror ran
		uam::SvnGitMirrorRunner runner;
		/// A test's stand-in for a step: return a result to replace the real command, or nothing to run it.
		std::function<std::optional<std::pair<bool, std::string>>(const uam::SvnGitMirrorCommand&)> intercept;

		Fixture()
		{
			char name[] = "/tmp/uam-svn-mirror-XXXXXX";
			Check(mkdtemp(name) != nullptr, "temporary folder");
			root = fs::path(name);
			repository = root / "repository";
			config = root / "svn-config";
			data = root / "data root";
			checkout = root / "person checkout";
			other = root / "bob";
			fs::create_directories(config);
			fs::create_directories(data);
			// A fixed client list, so the run never reads the person's ~/.subversion/config.
			WriteAll(config / "config", "[miscellany]\nglobal-ignores = *.o *.swp\n  .DS_Store\n");
			Check(Execute({"svnadmin", "create", repository.string()}, root).ok, "svnadmin create");
			url = "file://" + repository.string();
			// The layout and an inherited svn:global-ignores on the repository root in one revision (r1).
			const Run layout = Execute({"svnmucc", "--non-interactive", "--config-dir", config.string(), "-U", url, "-m", "layout", "mkdir", "trunk", "mkdir", "branches", "propset", "svn:global-ignores", "*.inh", ""}, root, SvnEnv());
			Check(layout.ok, "svnmucc layout: " + layout.err);
			Svn({"checkout", url + "/trunk", checkout.string()});
			WriteAll(checkout / "README.txt", "hello\n");
			WriteAll(checkout / "src" / "main.c", "int main() { return 0; }\n");
			WriteAll(checkout / "keep.o", "versioned object\n");
			WriteAll(checkout / "id.txt", "$Id$\n");
			WriteAll(checkout / "run.sh", "#!/bin/sh\necho run\n");
			WriteAll(checkout / "lib[1]" / "x.txt", "bracket folder\n");
			Svn({"add", "--force", "--", "README.txt@", "src@", "keep.o@", "id.txt@", "run.sh@", "lib[1]@"}, checkout);
			Svn({"propset", "svn:keywords", "Id", "--", "id.txt@"}, checkout);
			Svn({"propset", "svn:executable", "*", "--", "run.sh@"}, checkout);
			Svn({"propset", "svn:ignore", "build\n*.tmp\n", "--", ".@"}, checkout);
			Svn({"propset", "svn:global-ignores", "*.gen", "--", "src@"}, checkout);
			Svn({"commit", "-m", "Initial content", "--", ".@"}, checkout);
			Svn({"update", "--", ".@"}, checkout);
			Svn({"checkout", url + "/trunk", other.string()}, root, "bob");
			runner = [this](const uam::SvnGitMirrorCommand& command, std::string& output)
			{
				std::vector<std::string> argv{command.git ? "git" : "svn"};
				argv.insert(argv.end(), command.args.begin(), command.args.end());
				auto environment = command.environment;
				if (command.git) environment.insert(environment.begin(), kGitEnvironment.begin(), kGitEnvironment.end());
				else environment = SvnEnv();
				std::string line;
				for (const auto& arg : argv) line += arg + " ";
				log.push_back(line);
				if (intercept)
					if (const auto handled = intercept(command)) return output = handled->second, handled->first;
				const Run run = Execute(argv, command.directory, environment);
				output = run.ok ? run.out : run.err;
				if (!run.ok) std::cerr << "  (mirror command failed, which a case may expect: " << line << "\n   " << run.err << ")\n";
				return run.ok;
			};
		}
		~Fixture()
		{
			if (std::getenv("UAM_KEEP_MIRROR_FIXTURE") == nullptr)
			{
				std::error_code error;
				fs::remove_all(root, error);
			}
		}

		std::string Svn(std::vector<std::string> args, const fs::path& directory = {}, const std::string& user = "david")
		{
			std::vector<std::string> argv{"svn", "--non-interactive", "--config-dir", config.string(), "--username", user};
			argv.insert(argv.end(), args.begin(), args.end());
			const Run run = Execute(argv, directory.empty() ? root : directory, SvnEnv());
			Check(run.ok, "fixture svn " + args.front() + ": " + run.err);
			return run.out;
		}

		std::string Git(std::vector<std::string> args, const fs::path& directory = {})
		{
			std::vector<std::string> argv{"git"};
			argv.insert(argv.end(), args.begin(), args.end());
			const Run run = Execute(argv, directory.empty() ? root : directory, kGitEnvironment);
			Check(run.ok, "fixture git " + args.front() + ": " + run.err);
			return run.out;
		}

		bool GitOk(std::vector<std::string> args, const fs::path& directory)
		{
			std::vector<std::string> argv{"git"};
			argv.insert(argv.end(), args.begin(), args.end());
			return Execute(argv, directory, kGitEnvironment).ok;
		}

		uam::SvnGitMirrorScope Scope() const { return {data, checkout, config}; }

		long long Youngest() { return std::stoll(Trimmed(Execute({"svnlook", "youngest", repository.string()}, root).out)); }

		std::string MirrorGit(const uam::SvnGitMirrorResult& mirror, std::vector<std::string> args)
		{
			args.insert(args.begin(), "--git-dir=" + mirror.git_dir.string());
			return Git(std::move(args));
		}

		/// A chat: an ordinary Git worktree of the mirror on its own branch, as chat isolation will create it.
		fs::path ChatWorktree(const uam::SvnGitMirrorResult& mirror, const std::string& branch, const std::string& start = {})
		{
			std::string name = branch;
			std::replace(name.begin(), name.end(), '/', '-');
			const fs::path worktree = root / ("chat " + name);
			MirrorGit(mirror, {"worktree", "add", "-q", "-b", branch, worktree.string(), start.empty() ? mirror.start_commit : start});
			return worktree;
		}

		/// bob writes and commits from his own checkout.
		void BobCommit(const std::function<void()>& change, const std::string& message)
		{
			Svn({"update", "--", ".@"}, other, "bob");
			change();
			Svn({"commit", "-m", message, "--", ".@"}, other, "bob");
		}

		std::size_t RevisionMapLines(const uam::SvnGitMirrorResult& mirror) { return Lines(ReadAll(mirror.git_dir.parent_path() / "revmap.jsonl")).size(); }
	};

	uam::SvnGitMirrorResult Open(Fixture& f)
	{
		const auto mirror = uam::OpenSvnGitMirror(f.Scope(), f.runner);
		Check(mirror.ok, "open the mirror: " + mirror.error + " [" + mirror.diagnostic + "]");
		return mirror;
	}

	/// The tree's files as `git ls-tree` names them.
	std::set<std::string> TreeFiles(Fixture& f, const uam::SvnGitMirrorResult& mirror, const std::string& commit)
	{
		std::string names = f.MirrorGit(mirror, {"ls-tree", "-r", "-z", "--name-only", commit});
		std::replace(names.begin(), names.end(), '\0', '\n');
		return Lines(names);
	}

	/// SVN's own file list of trunk at `revision`.
	std::set<std::string> SvnFiles(Fixture& f, long long revision)
	{
		std::set<std::string> files;
		for (const auto& line : Lines(f.Svn({"list", "-R", "--", f.url + "/trunk@" + std::to_string(revision)})))
			if (!line.ends_with('/')) files.insert(line);
		return files;
	}

	void MirrorCreateSkipsSvnIgnored()
	{
		Fixture f;
		// The person's own state: ignored junk, an unversioned file and an uncommitted edit.
		WriteAll(f.checkout / "README.txt", "hello\nperson's uncommitted edit\n");
		WriteAll(f.checkout / "build" / "out.bin", "ignored\n");
		WriteAll(f.checkout / "a.tmp", "ignored\n");
		WriteAll(f.checkout / "src" / "x.gen", "ignored\n");
		WriteAll(f.checkout / "x.o", "ignored\n");
		WriteAll(f.checkout / "notes.txt", "unversioned\n");
		const auto mirror = Open(f);
		Check(mirror.revision == 2 && mirror.svn_path == "trunk" && mirror.upstream_ref == "refs/uam-svn/upstream/trunk", "the mirror starts at the checkout's own revision");
		Check(mirror.git_dir.parent_path().parent_path() == f.data / "svn-mirrors", "the mirror lives under the data root");
		Check(!fs::exists(f.checkout / ".git"), "nothing is written into the person's checkout");
		const std::set<std::string> expected{"README.txt", "id.txt", "keep.o", "lib[1]/x.txt", "run.sh", "src/main.c"};
		Check(TreeFiles(f, mirror, mirror.start_commit) == expected, "the first commit holds exactly SVN's versioned files, including the committed keep.o");
		Check(f.MirrorGit(mirror, {"show", mirror.start_commit + ":id.txt"}) == "$Id$\n", "keywords stay unexpanded");
		Check(f.MirrorGit(mirror, {"show", mirror.start_commit + ":README.txt"}) == "hello\n", "the person's uncommitted edit stays in their checkout");
		Check(f.MirrorGit(mirror, {"ls-tree", mirror.start_commit, "run.sh"}).starts_with("100755"), "svn:executable becomes the executable mode");
		Check(Trimmed(f.MirrorGit(mirror, {"rev-parse", mirror.upstream_ref})) == mirror.start_commit, "the upstream ref holds the first commit");
		Check(ReadAll(mirror.git_dir / "info" / "exclude").empty(), "the file every path of the mirror shares holds no rules");
		const fs::path repository = f.root / "chat repository";
		const auto created = uam::CreateSvnGitMirrorChatRepository(f.Scope(), repository, f.runner);
		Check(created.ok && created.start_commit == mirror.start_commit, "chat repository: " + created.error);
		const std::string exclude = ReadAll(repository / ".git" / "info" / "exclude");
		Check(exclude.find("\n*.inh\n") != std::string::npos && exclude.find("\n/build\n") != std::string::npos && exclude.find("\n/src/**/*.gen\n") != std::string::npos, "inherited, folder and client ignores are all mapped: " + exclude);
		const std::string message = f.MirrorGit(mirror, {"log", "-1", "--format=%an <%ae>%n%B", mirror.start_commit});
		Check(message.starts_with("david <david@") && message.find("Initial content") != std::string::npos && message.find("UAM-SVN-Revision: 2\nUAM-SVN-Path: trunk") != std::string::npos, "authored as the SVN user with the revision trailers: " + message);

		// Git's copy of the rules agrees with SVN on the same probe paths, in a chat worktree and in the person's checkout.
		const fs::path chat = f.root / "chat one";
		f.Git({"worktree", "add", "-q", "-b", "chat/one", chat.string(), created.start_commit}, repository);
		const std::vector<std::string> probes{"build/out.bin", "a.tmp", "src/a.tmp", "src/x.gen", "x.o", "src/y.o", "notes.txt", "lib[1]/z.tmp", "lib1/z.txt", "src/y.swp", "y.gen", "x.inh", "src/deep.inh"};
		for (const auto& probe : probes)
		{
			WriteAll(chat / probe, "probe\n");
			WriteAll(f.checkout / probe, "probe\n");
		}
		std::map<std::string, bool> svn_ignored;
		for (const auto& line : Lines(f.Svn({"status", "--no-ignore", "--", ".@"}, f.checkout)))
		{
			std::string path = line.substr(8);
			svn_ignored[path] = line[0] == 'I';
		}
		int ignored = 0;
		for (const auto& probe : probes)
		{
			// SVN reports an unversioned folder's contents through the folder; it decides for every file inside it.
			std::string svn_name = probe;
			while (!svn_ignored.contains(svn_name) && svn_name.find('/') != std::string::npos) svn_name = svn_name.substr(0, svn_name.rfind('/'));
			Check(svn_ignored.contains(svn_name), "svn status lists " + probe);
			const bool git = f.GitOk({"check-ignore", "-q", "--", probe}, chat);
			Check(git == svn_ignored[svn_name], "Git and SVN agree on " + probe);
			ignored += git ? 1 : 0;
		}
		Check(ignored >= 6, "the probes include ignored names");
		Check(f.Svn({"status", "--", "README.txt@"}, f.checkout).starts_with("M"), "the person's checkout keeps its edit");
		Check(Trimmed(f.Svn({"info", "--show-item", "revision", "--", ".@"}, f.checkout)) == "2", "and its revision");

		// Opening again refreshes without importing anything twice.
		const std::size_t lines = f.RevisionMapLines(mirror);
		const auto again = Open(f);
		Check(again.start_commit == mirror.start_commit && f.RevisionMapLines(again) == lines, "a second open attaches nothing new");
		std::cout << "PASS: MirrorCreateSkipsSvnIgnored\n";
	}

	void MirrorPullIsOneWayAndKeepsChatBranches()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/work");
		WriteAll(chat / "feature.txt", "agent work\n");
		f.Git({"add", "feature.txt"}, chat);
		f.Git({"commit", "-q", "-m", "Agent work"}, chat);
		const std::string chat_tip = Trimmed(f.Git({"rev-parse", "HEAD"}, chat));
		f.BobCommit([&]()
		{
			WriteAll(f.other / "README.txt", "hello\nfrom bob\n");
			WriteAll(f.other / "docs" / "guide.md", "guide\n");
			WriteAll(f.other / "id.txt", "$Id$\nmore\n");
			f.Svn({"add", "--", "docs@"}, f.other, "bob");
			f.Svn({"rm", "--", "lib[1]/x.txt@"}, f.other, "bob");
			f.Svn({"propdel", "svn:executable", "--", "run.sh@"}, f.other, "bob");
		}, "Bob changes trunk");
		f.Svn({"mkdir", "-m", "Outside trunk", f.url + "/branches/elsewhere"}, {}, "bob");
		f.BobCommit([&]() { WriteAll(f.other / "src" / "main.c", "int main() { return 1; }\n"); }, "Bob edits main");
		const long long youngest = f.Youngest();
		Check(youngest == 5, "fixture revisions");

		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok, "pull: " + pulled.error + " [" + pulled.diagnostic + "]");
		Check(pulled.imported == std::vector<long long>{3, 5} && pulled.revision == 5, "only the revisions that changed trunk are imported, oldest first");
		Check(f.Youngest() == youngest, "Pull writes nothing to SVN");
		for (const std::string& command : f.log)
			Check(!command.starts_with("svn commit") && !command.starts_with("svn copy") && !command.starts_with("svn mkdir") && !command.starts_with("svn propset") && !command.starts_with("svn import"), "Pull runs no SVN write: " + command);
		const std::string tip = Trimmed(f.MirrorGit(pulled, {"rev-parse", pulled.upstream_ref}));
		Check(TreeFiles(f, pulled, tip) == SvnFiles(f, 5), "the upstream tree is exactly trunk@5");
		Check(TreeFiles(f, pulled, tip + "~1") == SvnFiles(f, 3), "and its parent exactly trunk@3");
		Check(f.MirrorGit(pulled, {"show", tip + ":README.txt"}) == "hello\nfrom bob\n" && f.MirrorGit(pulled, {"show", tip + ":src/main.c"}) == "int main() { return 1; }\n", "changed content arrives");
		Check(f.MirrorGit(pulled, {"show", tip + ":id.txt"}) == "$Id$\nmore\n", "a changed keyword file stays unexpanded");
		Check(f.MirrorGit(pulled, {"ls-tree", tip, "run.sh"}).starts_with("100644"), "removing svn:executable drops the executable mode");
		Check(Trimmed(f.MirrorGit(pulled, {"rev-parse", tip + "~2"})) == mirror.start_commit, "the imported revisions build on the first commit");
		const std::string message = f.MirrorGit(pulled, {"log", "-1", "--format=%an%n%B", tip});
		Check(message.starts_with("bob\n") && message.find("Bob edits main") != std::string::npos && message.find("UAM-SVN-Revision: 5") != std::string::npos, "authored as bob: " + message);
		Check(Trimmed(f.Git({"rev-parse", "chat/work"}, chat)) == chat_tip && Trimmed(f.Git({"rev-parse", "HEAD"}, chat)) == chat_tip, "the chat's branch is not moved");
		Check(ReadAll(chat / "README.txt") == "hello\n", "the chat's worktree is not updated");
		Check(Trimmed(f.Svn({"info", "--show-item", "revision", "--", ".@"}, f.checkout)) == "2", "the person's checkout stays at its revision");
		// The chat brings the revisions in itself, with an ordinary rebase.
		f.Git({"rebase", "-q", pulled.upstream_ref}, chat);
		Check(ReadAll(chat / "README.txt") == "hello\nfrom bob\n" && ReadAll(chat / "feature.txt") == "agent work\n", "an ordinary rebase brings the pulled revisions in");

		const std::size_t lines = f.RevisionMapLines(pulled);
		const auto again = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(again.ok && again.imported.empty() && f.RevisionMapLines(again) == lines, "a second pull imports nothing");
		std::cout << "PASS: MirrorPullIsOneWayAndKeepsChatBranches\n";
	}

	void MirrorPullWhileChatRuns()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/running");
		// An agent mid-turn: a staged new file, an unstaged edit and an untracked file.
		WriteAll(chat / "staged.txt", "staged\n");
		f.Git({"add", "staged.txt"}, chat);
		WriteAll(chat / "README.txt", "hello\nagent edit in progress\n");
		WriteAll(chat / "scratch.txt", "untracked\n");
		const std::string status = f.Git({"status", "--porcelain"}, chat);
		const std::string head = Trimmed(f.Git({"rev-parse", "HEAD"}, chat));
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nbob meanwhile\n"); }, "Bob meanwhile");
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3}, "pull while the chat works: " + pulled.error);
		Check(f.Git({"status", "--porcelain"}, chat) == status && Trimmed(f.Git({"rev-parse", "HEAD"}, chat)) == head, "the chat's index, branch and status are unchanged");
		Check(ReadAll(chat / "README.txt") == "hello\nagent edit in progress\n" && ReadAll(chat / "scratch.txt") == "untracked\n" && ReadAll(chat / "staged.txt") == "staged\n", "the chat's files are untouched");
		Check(f.MirrorGit(pulled, {"show", pulled.upstream_ref + ":README.txt"}) == "hello\nbob meanwhile\n", "only the upstream ref moved");
		std::cout << "PASS: MirrorPullWhileChatRuns\n";
	}

	void MirrorRepairsAStopAndRefusesARefMovedOutsideUam()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/ref");
		WriteAll(chat / "agent.txt", "agent\n");
		f.Git({"add", "agent.txt"}, chat);
		f.Git({"commit", "-q", "-m", "Agent commit"}, chat);
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok, "pull r3");
		const std::string r3 = Trimmed(f.MirrorGit(pulled, {"rev-parse", pulled.upstream_ref}));
		// A stop between the revision-map line and the ref move leaves the ref one step behind.
		f.MirrorGit(pulled, {"update-ref", pulled.upstream_ref, mirror.start_commit});
		const std::size_t lines = f.RevisionMapLines(pulled);
		pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported.empty() && f.RevisionMapLines(pulled) == lines, "the next pull repairs the ref without importing twice: " + pulled.error);
		Check(Trimmed(f.MirrorGit(pulled, {"rev-parse", pulled.upstream_ref})) == r3, "the ref is back on the mapped commit");
		// An agent moves the shared ref from its worktree: nothing is pulled.
		f.Git({"update-ref", pulled.upstream_ref, "HEAD"}, chat);
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r4\n"); }, "r4");
		const auto refused = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(!refused.ok && refused.error == "The mirror of trunk was changed outside UAM, so nothing was pulled or published.", "a ref moved outside UAM is refused: " + refused.error);
		Check(f.RevisionMapLines(pulled) == lines, "nothing was imported");
		f.MirrorGit(pulled, {"update-ref", pulled.upstream_ref, r3});
		const auto restored = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(restored.ok && restored.imported == std::vector<long long>{4}, "with the ref restored the pull proceeds");
		std::cout << "PASS: MirrorRepairsAStopAndRefusesARefMovedOutsideUam\n";
	}

	void MirrorSecondWorkspaceStartsAtItsOwnRevision()
	{
		Fixture f;
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		const auto mirror = Open(f); // the person's checkout is still at r2
		Check(mirror.revision == 2, "attached at r2");
		// bob's checkout (r3) is a second workspace of the same repository: the mirror has not checked r3 yet.
		f.Svn({"update", "--", ".@"}, f.other, "bob");
		const auto second = uam::OpenSvnGitMirror({f.data, f.other, f.config}, f.runner);
		Check(second.ok && second.git_dir == mirror.git_dir, "one mirror per repository: " + second.error);
		Check(f.MirrorGit(second, {"show", second.start_commit + ":README.txt"}) == "r3\n", "the second workspace's chats start from its own revision");
		Check(Trimmed(f.MirrorGit(second, {"rev-parse", "refs/uam-svn/start/trunk/r3"})) == second.start_commit, "held by a start ref of its own");
		Check(Trimmed(f.MirrorGit(second, {"rev-parse", second.upstream_ref})) == mirror.start_commit, "the upstream ref and revision map are unaffected");
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3}, "the shared path still pulls r3");
		const auto third = uam::OpenSvnGitMirror({f.data, f.other, f.config}, f.runner);
		Check(third.ok && third.start_commit == Trimmed(f.MirrorGit(third, {"rev-parse", third.upstream_ref})), "once pulled, the workspace starts from the mapped commit");
		std::cout << "PASS: MirrorSecondWorkspaceStartsAtItsOwnRevision\n";
	}
	std::string Show(Fixture& f, const uam::SvnGitMirrorResult& mirror, const std::string& spec) { return f.MirrorGit(mirror, {"show", spec}); }

	void MirrorPullRetriesAnInterruptedUpdate()
	{
		Fixture f;
		const auto mirror = Open(f);
		f.BobCommit([&]()
		{
			WriteAll(f.other / "README.txt", "hello\nr3\n");
			WriteAll(f.other / "docs" / "guide.md", "guide\n");
			f.Svn({"add", "--", "docs@"}, f.other, "bob");
			f.Svn({"rm", "--", "lib[1]/x.txt@"}, f.other, "bob");
		}, "r3");
		// The bridge's update stops after bringing in one file: the next `svn update -r 3` would report only the rest.
		bool stopped = false;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (stopped || command.git || command.args.front() != "update" || std::find(command.args.begin(), command.args.end(), "3") == command.args.end()) return std::nullopt;
			stopped = true;
			f.Svn({"update", "-q", "-r", "3", "--", "README.txt@"}, command.directory);
			return std::pair<bool, std::string>{false, "svn: E200015: Caught signal"};
		};
		const auto failed = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(!failed.ok && stopped, "the interrupted pull fails");
		f.intercept = nullptr;
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3}, "the retried pull imports r3: " + pulled.error);
		const std::string tip = Trimmed(f.MirrorGit(pulled, {"rev-parse", pulled.upstream_ref}));
		Check(TreeFiles(f, pulled, tip) == SvnFiles(f, 3) && Show(f, pulled, tip + ":README.txt") == "hello\nr3\n", "the retried pull commits r3's own tree, the file the stopped update applied included");
		// A working copy svn left unfinished is cleaned up and the step retried once.
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nr4\n"); }, "r4");
		bool locked = false;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (locked || command.git || command.args.front() != "update") return std::nullopt;
			locked = true;
			return std::pair<bool, std::string>{false, "svn: E155037: Previous operation has not finished; run 'cleanup' if it was interrupted"};
		};
		const std::size_t before = f.log.size();
		const auto cleaned = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(cleaned.ok && cleaned.imported == std::vector<long long>{4} && locked, "a locked bridge is cleaned and the pull goes on: " + cleaned.error);
		Check(std::any_of(f.log.begin() + static_cast<std::ptrdiff_t>(before), f.log.end(), [](const std::string& line) { return line.starts_with("svn cleanup "); }), "svn cleanup ran");
		Check(Show(f, cleaned, cleaned.upstream_ref + ":README.txt") == "hello\nr4\n", "r4 arrives");
		std::cout << "PASS: MirrorPullRetriesAnInterruptedUpdate\n";
	}

	void MirrorPullKeepsNonAsciiNames()
	{
		Fixture f;
		const auto mirror = Open(f);
		f.BobCommit([&]()
		{
			WriteAll(f.other / "\xC3\xA9t\xC3\xA9.txt", "summer\n");
			WriteAll(f.other / "dossier \xC3\xA9" / "f.txt", "inside\n");
			f.Svn({"add", "--", "\xC3\xA9t\xC3\xA9.txt@", "dossier \xC3\xA9@"}, f.other, "bob");
		}, "Accented names");
		auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok, "pull accented names: " + pulled.error);
		Check(TreeFiles(f, pulled, pulled.upstream_ref) == SvnFiles(f, 3), "non-ASCII names arrive as SVN lists them");
		Check(Show(f, pulled, pulled.upstream_ref + ":\xC3\xA9t\xC3\xA9.txt") == "summer\n", "with their content");
		f.BobCommit([&]()
		{
			WriteAll(f.other / "\xC3\xA9t\xC3\xA9.txt", "autumn\n");
			f.Svn({"rm", "--", "dossier \xC3\xA9@"}, f.other, "bob");
		}, "Change and remove accented names");
		pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && TreeFiles(f, pulled, pulled.upstream_ref) == SvnFiles(f, 4), "changed and removed non-ASCII names follow SVN: " + pulled.error);
		Check(Show(f, pulled, pulled.upstream_ref + ":\xC3\xA9t\xC3\xA9.txt") == "autumn\n", "a changed non-ASCII file is not taken for deleted");
		std::cout << "PASS: MirrorPullKeepsNonAsciiNames\n";
	}

	void MirrorStagesBytesAsSvnHoldsThem()
	{
		Fixture f;
		const auto mirror = Open(f);
		Check(!mirror.externals_skipped, "no externals yet");
		f.BobCommit([&]()
		{
			// A committed .gitattributes that would make `git add` convert line endings and run a filter.
			WriteAll(f.other / ".gitattributes", "*.txt text eol=crlf\n*.dat filter=missing\n");
			WriteAll(f.other / "lf.txt", "a\nb\n");
			WriteAll(f.other / "crlf.txt", "a\r\nb\r\n");
			WriteAll(f.other / "data.dat", "raw\n");
			fs::create_symlink("README.txt", f.other / "link");
			f.Svn({"add", "--", ".gitattributes@", "lf.txt@", "crlf.txt@", "data.dat@", "link@"}, f.other, "bob");
			f.Svn({"propset", "svn:externals", "ext " + f.url + "/branches", "--", ".@"}, f.other, "bob");
		}, "Bytes");
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok, "pull: " + pulled.error + " [" + pulled.diagnostic + "]");
		Check(Show(f, pulled, pulled.upstream_ref + ":lf.txt") == "a\nb\n" && Show(f, pulled, pulled.upstream_ref + ":crlf.txt") == "a\r\nb\r\n" && Show(f, pulled, pulled.upstream_ref + ":data.dat") == "raw\n", "bytes are staged as SVN holds them");
		Check(f.MirrorGit(pulled, {"ls-tree", pulled.upstream_ref, "link"}).starts_with("120000") && Show(f, pulled, pulled.upstream_ref + ":link") == "README.txt", "a link is staged as a link");
		Check(pulled.externals_skipped, "the externals the mirror does not follow are reported");
		std::cout << "PASS: MirrorStagesBytesAsSvnHoldsThem\n";
	}

	void MirrorRecordsSurviveATornLineAndALostState()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path home = mirror.git_dir.parent_path();
		{
			std::ofstream(home / "revmap.jsonl", std::ios::binary | std::ios::app) << "{\"rev\":3,\"pa";
		}
		WriteAll(home / "state.json", "not json");
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3} && pulled.revision == 3, "the state is rebuilt from the revision map and the pull goes on: " + pulled.error);
		const std::string map = ReadAll(home / "revmap.jsonl");
		Check(map.find("\"pa\n{") != std::string::npos, "the next line starts after the torn one");
		const auto again = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(again.ok && again.imported.empty() && Show(f, again, again.upstream_ref + ":README.txt") == "r3\n", "the new line is read back");
		std::cout << "PASS: MirrorRecordsSurviveATornLineAndALostState\n";
	}

	void MirrorWaitsForAnotherInstance()
	{
		Fixture f;
		const auto mirror = Open(f);
		// Another UAM instance holds the mirror's lock file.
		const int held = open((mirror.git_dir.parent_path() / "lock").c_str(), O_RDWR | O_CREAT, 0600);
		Check(held >= 0 && flock(held, LOCK_EX | LOCK_NB) == 0, "the other instance takes the lock");
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		const auto refused = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(!refused.ok && refused.error == "Another SVN mirror action is running for this repository; try again when it has finished.", "refused while held: " + refused.error);
		close(held);
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3}, "proceeds once released");
		std::cout << "PASS: MirrorWaitsForAnotherInstance\n";
	}

	void MirrorRemovesGitLocksAnEndedProcessLeft()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path home = mirror.git_dir.parent_path();
		fs::path index;
		for (const auto& entry : fs::directory_iterator(home))
			if (entry.path().filename().string().starts_with("index-")) index = entry.path();
		Check(!index.empty(), "the bridge has its own index");
		const std::vector<fs::path> locks{index.string() + ".lock", mirror.git_dir / "config.lock", mirror.git_dir / "refs" / "uam-svn" / "upstream" / "trunk.lock"};
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		for (const auto& lock : locks) WriteAll(lock, "");
		// While a process that names this mirror still runs, the locks may be its own.
		int ready[2], hold[2];
		Check(pipe(ready) == 0 && pipe(hold) == 0, "pipes");
		const pid_t running = fork();
		if (running == 0)
		{
			const std::string git_dir = "--git-dir=" + mirror.git_dir.string();
			dup2(hold[0], 0);
			dup2(ready[1], 1);
			execlp("sh", "sh", "-c", "echo ready; read never", "git", git_dir.c_str(), static_cast<char*>(nullptr));
			_exit(127);
		}
		char byte = 0;
		Check(running > 0 && read(ready[0], &byte, 1) == 1, "the other process runs");
		const auto refused = uam::PullSvnGitMirror(f.Scope(), f.runner);
		kill(running, SIGKILL);
		waitpid(running, nullptr, 0);
		for (const int end : {ready[0], ready[1], hold[0], hold[1]}) close(end);
		Check(!refused.ok && std::all_of(locks.begin(), locks.end(), [](const fs::path& lock) { return fs::exists(lock); }), "a lock in use is left alone");
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3}, "the next pull removes the left-over locks and goes on: " + pulled.error + " [" + pulled.diagnostic + "]");
		Check(std::none_of(locks.begin(), locks.end(), [](const fs::path& lock) { return fs::exists(lock); }), "no lock is left");
		std::cout << "PASS: MirrorRemovesGitLocksAnEndedProcessLeft\n";
	}

	/// SVN's own content of every file of `path` at `revision`, compared with the mirror's commit.
	void CheckExactFiles(Fixture& f, const uam::SvnGitMirrorResult& mirror, const std::string& commit, const std::string& path, long long revision, const std::string& what)
	{
		const std::string at = "@" + std::to_string(revision);
		std::set<std::string> files;
		for (const auto& line : Lines(f.Svn({"list", "-R", "--", f.url + "/" + path + at})))
			if (!line.ends_with('/')) files.insert(line);
		Check(TreeFiles(f, mirror, commit) == files, what + ": the same files");
		for (const auto& file : files)
			if (file != "id.txt") Check(f.MirrorGit(mirror, {"show", commit + ":" + file}) == f.Svn({"cat", "--", f.url + "/" + path + "/" + file + at}), what + ": " + file);
	}

	/// A second workspace on `branches/<name>`, copied from trunk, with a file of its own and without trunk's src folder.
	fs::path BranchWorkspace(Fixture& f, const std::string& name)
	{
		const fs::path work = f.root / ("work " + name);
		f.Svn({"copy", "-m", "Make the branch", f.url + "/trunk", f.url + "/branches/" + name});
		f.Svn({"checkout", f.url + "/branches/" + name, work.string()});
		WriteAll(work / "only-here.txt", "from the first branch\n");
		WriteAll(work / "README.txt", "the first branch\n");
		f.Svn({"add", "--", "only-here.txt@"}, work);
		f.Svn({"rm", "--", "src@"}, work);
		f.Svn({"commit", "-m", "Work on the branch", "--", ".@"}, work);
		f.Svn({"update", "--", ".@"}, work);
		return work;
	}

	void MirrorPullFollowsAPathThatWasMadeAgain()
	{
		const std::string branch = "branches/b";
		// How SVN people start a branch over: in one commit, in two, or in two with work on trunk in between.
		for (const std::string& form : {std::string("one commit"), std::string("two commits"), std::string("trunk in between"), std::string("an unrelated folder")})
		{
			Fixture f;
			const fs::path work = BranchWorkspace(f, "b"); // r3, r4
			const uam::SvnGitMirrorScope scope{f.data, work, f.config};
			const auto mirror = uam::OpenSvnGitMirror(scope, f.runner);
			Check(mirror.ok && mirror.revision == 4, "attach the branch: " + mirror.error);
			std::vector<long long> expected;
			f.BobCommit([&]() { WriteAll(f.other / "README.txt", "trunk moves on\n"); }, "Trunk"); // r5
			if (form == "one commit")
			{
				// Replaces the branch in a working copy of the folder above it.
				const fs::path above = f.root / "branches wc";
				f.Svn({"checkout", f.url + "/branches", above.string()});
				f.Svn({"rm", "--", "b@"}, above);
				f.Svn({"copy", "--", f.url + "/trunk@5", "b"}, above);
				f.Svn({"commit", "-m", "Start over", "--", ".@"}, above); // r6
				expected = {6};
			}
			else
			{
				f.Svn({"rm", "-m", "Remove the branch", f.url + "/" + branch}); // r6
				if (form == "trunk in between") f.BobCommit([&]() { WriteAll(f.other / "src" / "main.c", "int main() { return 7; }\n"); }, "Trunk again"); // r7
				if (form == "an unrelated folder") f.Svn({"mkdir", "-m", "A new folder", f.url + "/" + branch}); // r7
				else f.Svn({"copy", "-m", "Start over", f.url + "/trunk", f.url + "/" + branch}); // r7 or r8
				expected = {f.Youngest()};
			}
			const fs::path again = f.root / "again";
			f.Svn({"checkout", f.url + "/" + branch, again.string()});
			WriteAll(again / "after.txt", "after\n");
			f.Svn({"add", "--", "after.txt@"}, again);
			f.Svn({"commit", "-m", "After", "--", ".@"}, again);
			expected.push_back(f.Youngest());
			const auto pulled = uam::PullSvnGitMirror(scope, f.runner);
			Check(pulled.ok && pulled.imported == expected, form + ": the pull brings in the new branch: " + pulled.error + " [" + pulled.diagnostic + "]");
			CheckExactFiles(f, pulled, pulled.upstream_ref + "~1", branch, expected.front(), form + ", when it was made again");
			CheckExactFiles(f, pulled, pulled.upstream_ref, branch, expected.back(), form + ", afterwards");
		}
		// Renamed away and back, with a commit in between on the other name.
		Fixture f;
		const fs::path work = BranchWorkspace(f, "b"); // r3, r4
		const uam::SvnGitMirrorScope scope{f.data, work, f.config};
		Check(uam::OpenSvnGitMirror(scope, f.runner).ok, "attach the branch");
		f.Svn({"move", "-m", "Away", f.url + "/" + branch, f.url + "/branches/other"}); // r5
		const fs::path other = f.root / "other name";
		f.Svn({"checkout", f.url + "/branches/other", other.string()});
		WriteAll(other / "only-here.txt", "changed under the other name\n");
		f.Svn({"commit", "-m", "Under the other name", "--", ".@"}, other); // r6
		f.Svn({"move", "-m", "Back", f.url + "/branches/other", f.url + "/" + branch}); // r7
		const auto pulled = uam::PullSvnGitMirror(scope, f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{7}, "renamed away and back: " + pulled.error + " [" + pulled.diagnostic + "]");
		CheckExactFiles(f, pulled, pulled.upstream_ref, branch, 7, "renamed away and back");
		std::cout << "PASS: MirrorPullFollowsAPathThatWasMadeAgain\n";
	}

	void MirrorCorrectsFilesOfAPathThatWasMadeAgain()
	{
		Fixture f;
		const fs::path work = BranchWorkspace(f, "b"); // r3, r4
		const uam::SvnGitMirrorScope scope{f.data, work, f.config};
		const auto mirror = uam::OpenSvnGitMirror(scope, f.runner);
		f.Svn({"rm", "-m", "Remove the branch", f.url + "/branches/b"}); // r5
		f.Svn({"copy", "-m", "Start over", f.url + "/trunk", f.url + "/branches/b"}); // r6
		auto pulled = uam::PullSvnGitMirror(scope, f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{6}, "pull: " + pulled.error);
		// As an earlier UAM left it: r6 recorded with the deleted branch's files, and no note that the path was checked.
		const fs::path home = pulled.git_dir.parent_path();
		const std::string right = Trimmed(f.MirrorGit(pulled, {"rev-parse", pulled.upstream_ref}));
		const std::string wrong = Trimmed(f.MirrorGit(pulled, {"commit-tree", mirror.start_commit + "^{tree}", "-p", mirror.start_commit, "-m", "r6 with old files"}));
		std::string records = ReadAll(home / "revmap.jsonl");
		records.replace(records.rfind(right), right.size(), wrong);
		WriteAll(home / "revmap.jsonl", records);
		f.MirrorGit(pulled, {"update-ref", pulled.upstream_ref, wrong});
		auto state = nlohmann::json::parse(ReadAll(home / "state.json"));
		state["paths"]["branches/b"].erase("remade_checked");
		WriteAll(home / "state.json", state.dump());
		pulled = uam::PullSvnGitMirror(scope, f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{6}, "the next pull reports the corrected revision: " + pulled.error + " [" + pulled.diagnostic + "]");
		CheckExactFiles(f, pulled, pulled.upstream_ref, "branches/b", 6, "corrected");
		Check(Trimmed(f.MirrorGit(pulled, {"rev-parse", pulled.upstream_ref + "~1"})) == wrong, "on top of what the mirror held, so no chat loses its base");
		const std::size_t lines = f.RevisionMapLines(pulled);
		pulled = uam::PullSvnGitMirror(scope, f.runner);
		Check(pulled.ok && pulled.imported.empty() && f.RevisionMapLines(pulled) == lines, "and only once");
		std::cout << "PASS: MirrorCorrectsFilesOfAPathThatWasMadeAgain\n";
	}

	void MirrorAttachResumesAnInterruptedCheckout()
	{
		Fixture f;
		bool stopped = false;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (stopped || command.git || command.args.front() != "checkout") return std::nullopt;
			stopped = true;
			std::vector<std::string> argv{"svn"};
			argv.insert(argv.end(), command.args.begin(), command.args.end());
			Check(Execute(argv, command.directory, SvnEnv()).ok, "the real checkout");
			return std::pair<bool, std::string>{false, "svn: E200015: Caught signal"};
		};
		Check(!uam::OpenSvnGitMirror(f.Scope(), f.runner).ok && stopped, "the stopped attach fails");
		f.intercept = nullptr;
		const std::size_t before = f.log.size();
		const auto mirror = Open(f);
		Check(std::none_of(f.log.begin() + static_cast<std::ptrdiff_t>(before), f.log.end(), [](const std::string& line) { return line.starts_with("svn checkout "); }), "the partial checkout is completed, not fetched again");
		Check(TreeFiles(f, mirror, mirror.start_commit) == SvnFiles(f, 2), "and the first commit is exact");
		std::cout << "PASS: MirrorAttachResumesAnInterruptedCheckout\n";
	}
	// ----- Publish (Git to SVN).

	void ChatCommit(Fixture& f, const fs::path& chat, const std::vector<std::pair<std::string, std::string>>& files, const std::string& message, const std::vector<std::string>& removed = {})
	{
		for (const auto& [name, text] : files) WriteAll(chat / name, text);
		for (const auto& name : removed) f.Git({"rm", "-q", "--", name}, chat);
		f.Git({"add", "-A"}, chat);
		f.Git({"commit", "-q", "-m", message}, chat);
	}

	uam::SvnGitPublishResult Publish(Fixture& f, const std::string& branch, uam::SvnGitPublishApproval approval = {uam::SvnGitMirrorRequester::Person}, const std::string& path = {}, std::function<bool(const uam::SvnGitPublishStep&)> approve = {})
	{
		uam::SvnGitPublishRequest request;
		request.branch = branch;
		request.new_svn_path = path;
		request.approval = approval;
		request.approve = std::move(approve);
		return uam::PublishSvnGitBranch(f.Scope(), request, f.runner);
	}

	std::string SvnMessage(Fixture& f, long long revision) { return f.Svn({"propget", "--revprop", "-r", std::to_string(revision), "svn:log", "--", f.url}); }

	std::set<std::string> SvnFilesAt(Fixture& f, const std::string& path, long long revision)
	{
		std::set<std::string> files;
		for (const auto& line : Lines(f.Svn({"list", "-R", "--", f.url + "/" + path + "@" + std::to_string(revision)})))
			if (!line.ends_with('/')) files.insert(line);
		return files;
	}

	fs::path BridgeOf(const uam::SvnGitMirrorResult& mirror)
	{
		for (const auto& entry : fs::directory_iterator(mirror.git_dir.parent_path() / "bridges")) return entry.path();
		throw Failure("no bridge");
	}

	void PublishOneRevisionPerCommitInOrder()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/publish");
		ChatCommit(f, chat, {{"icon@2x.png", "png\n"}, {"-dash.txt", "dash\n"}}, "Add icons\n\nWith a body line.");
		WriteAll(chat / "docs" / "new" / "a.md", "new folder\n");
		fs::permissions(chat / "src" / "main.c", fs::perms::owner_exec, fs::perm_options::add);
		ChatCommit(f, chat, {}, "Add docs and make main executable");
		ChatCommit(f, chat, {{"README.txt", "hello\nedited\n"}}, "Empty lib[1]", {"lib[1]/x.txt"});
		std::vector<std::string> order;
		std::istringstream stream(f.Git({"rev-list", "--reverse", mirror.start_commit + "..HEAD"}, chat));
		for (std::string line; std::getline(stream, line);) order.push_back(line);
		Check(order.size() == 3, "three chat commits");

		const auto published = Publish(f, "chat/publish");
		Check(published.ok, "publish: " + published.error);
		Check(published.published.size() == 3 && published.published[0].second == 3 && published.published[1].second == 4 && published.published[2].second == 5, "one revision per commit, in order");
		for (std::size_t index = 0; index < 3; ++index)
		{
			const long long revision = published.published[index].second;
			Check(published.published[index].first == order[index], "revision " + std::to_string(revision) + " is commit " + std::to_string(index + 1));
			Check(Trimmed(SvnMessage(f, revision)) == Trimmed(f.Git({"log", "-1", "--format=%B", order[index]}, chat)), "the original message");
			Check(SvnFilesAt(f, "trunk", revision) == TreeFiles(f, mirror, order[index]), "SVN's tree equals the commit's tree at r" + std::to_string(revision));
			Check(Trimmed(f.Svn({"propget", "--revprop", "-r", std::to_string(revision), "uam:git-commit", "--", f.url})) == order[index], "the revision names its Git commit");
		}
		Check(f.Svn({"cat", "--", f.url + "/trunk/icon@2x.png@3"}) == "png\n" && f.Svn({"cat", "--", f.url + "/trunk/-dash.txt@3"}) == "dash\n", "names with @ and a leading dash");
		Check(!Trimmed(f.Svn({"propget", "svn:executable", "--", f.url + "/trunk/src/main.c@4"})).empty(), "the executable bit becomes svn:executable");
		Check(f.Svn({"list", "--", f.url + "/trunk@5"}).find("lib[1]") == std::string::npos, "the folder the commit emptied is deleted");
		Check(Trimmed(f.MirrorGit(published, {"rev-parse", published.upstream_ref})) == order[2], "the upstream ref fast-forwards to the chat's own commits");
		Check(Trimmed(f.Svn({"info", "--show-item", "revision", "--", ".@"}, f.checkout)) == "2", "the person's checkout is unchanged");
		const auto again = Publish(f, "chat/publish");
		Check(again.ok && again.published.empty() && f.Youngest() == 5, "publishing again writes nothing");
		std::cout << "PASS: PublishOneRevisionPerCommitInOrder\n";
	}

	void PublishStopsWhenSvnAhead()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/ahead");
		ChatCommit(f, chat, {{"agent.txt", "agent\n"}}, "Agent change");
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nbob\n"); }, "Bob first");
		auto refused = Publish(f, "chat/ahead");
		Check(!refused.ok && refused.error == "SVN has newer changes on trunk; pull them and rebase before publishing." && f.Youngest() == 3, "SVN ahead: nothing is written: " + refused.error);
		Check(uam::PullSvnGitMirror(f.Scope(), f.runner).ok, "pull");
		f.Git({"rebase", "-q", mirror.upstream_ref}, chat);
		// Someone commits a different file between the checks and the commit: SVN accepts both.
		bool raced = false;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (!raced && !command.git && command.args.front() == "commit")
			{
				raced = true;
				f.BobCommit([&]() { WriteAll(f.other / "src" / "main.c", "int main() { return 2; }\n"); }, "Bob races");
			}
			return std::nullopt;
		};
		refused = Publish(f, "chat/ahead");
		Check(!refused.ok && raced && refused.error == "\"Agent change\" is in SVN, but SVN also has newer revisions from someone else; pull them, rebase and publish the rest." && refused.published.size() == 1, "Publish stops without importing the other revision: " + refused.error);
		Check(f.Youngest() == 5, "bob's r4 and the agent's r5");
		f.intercept = nullptr;
		refused = Publish(f, "chat/ahead");
		Check(!refused.ok && refused.error == "SVN has newer revisions on trunk; pull trunk, rebase and publish again.", "Publish refuses until a Pull: " + refused.error);
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{4, 5} && !fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), "the Pull imports both and settles the journal: " + pulled.error);
		f.Git({"rebase", "-q", mirror.upstream_ref}, chat);
		Check(Trimmed(f.Git({"rev-list", mirror.upstream_ref + "..HEAD"}, chat)).empty(), "after a rebase Git drops the already published commit");
		const auto nothing = Publish(f, "chat/ahead");
		Check(nothing.ok && nothing.published.empty() && f.Youngest() == 5, "nothing is published twice");
		std::cout << "PASS: PublishStopsWhenSvnAhead\n";
	}

	void PublishConflictKeepsGitCommits()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/conflict");
		ChatCommit(f, chat, {{"first.txt", "first\n"}}, "First");
		ChatCommit(f, chat, {{"README.txt", "hello\nagent\n"}}, "Agent edits README");
		const std::string tip = Trimmed(f.Git({"rev-parse", "HEAD"}, chat));
		int commits = 0;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (!command.git && command.args.front() == "commit" && ++commits == 2) f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nbob\n"); }, "Bob edits README");
			return std::nullopt;
		};
		const auto refused = Publish(f, "chat/conflict");
		f.intercept = nullptr;
		Check(!refused.ok && refused.error == "SVN has a newer change to a file in \"Agent edits README\"; pull, rebase and publish again.", "out of date: " + refused.error);
		Check(refused.published.size() == 1 && refused.published[0].second == 3, "the earlier commit stays published");
		Check(Trimmed(f.Git({"rev-parse", "chat/conflict"}, chat)) == tip, "the chat's commits stay on its branch");
		Check(Trimmed(f.Svn({"status", "--", ".@"}, BridgeOf(mirror))).empty() && !fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), "the bridge is reset and the journal cleared");
		Check(uam::PullSvnGitMirror(f.Scope(), f.runner).ok, "pull");
		const Run rebase = Execute({"git", "rebase", mirror.upstream_ref}, chat, kGitEnvironment);
		Check(!rebase.ok, "the rebase stops at a real Git conflict");
		WriteAll(chat / "README.txt", "hello\nbob\nagent\n");
		f.Git({"add", "README.txt"}, chat);
		auto environment = kGitEnvironment;
		environment.emplace_back("GIT_EDITOR", "true");
		Check(Execute({"git", "rebase", "--continue"}, chat, environment).ok, "resolved");
		const auto published = Publish(f, "chat/conflict");
		Check(published.ok && published.published.size() == 1, "the resolved commit publishes: " + published.error);
		Check(f.Svn({"cat", "--", f.url + "/trunk/README.txt"}) == "hello\nbob\nagent\n", "both changes are in SVN");
		std::cout << "PASS: PublishConflictKeepsGitCommits\n";
	}

	void PublishNewBranchUsesSvnCopy()
	{
		Fixture f;
		const auto mirror = Open(f);
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nr3\n"); }, "r3");
		Check(uam::PullSvnGitMirror(f.Scope(), f.runner).ok, "pull r3");
		const fs::path chat = f.ChatWorktree(mirror, "chat/branchy", mirror.upstream_ref);
		ChatCommit(f, chat, {{"branch.txt", "on the branch\n"}}, "Branch work");
		const std::string path = "branches/chat branchy 1.0";
		const auto published = Publish(f, "chat/branchy", {uam::SvnGitMirrorRequester::Person}, path);
		Check(published.ok && published.copy_revision == 4 && published.published.size() == 1 && published.published[0].second == 5, "copy then the commit: " + published.error);
		const std::string log = f.Svn({"log", "-v", "--xml", "-r", "4", "--", f.url});
		Check(log.find("copyfrom-path=\"/trunk\"") != std::string::npos && log.find("copyfrom-rev=\"3\"") != std::string::npos, "a server-side copy of /trunk at the revision the branch starts from, not the person's r2: " + log);
		Check(Trimmed(f.Svn({"propget", "--revprop", "-r", "4", "uam:git-branch", "--", f.url})) == "chat/branchy", "the copy names its Git branch");
		Check(f.Svn({"cat", "--", f.url + "/branches/chat%20branchy%201.0/branch.txt@5"}) == "on the branch\n", "the branch's commit is on the new path");
		Check(published.upstream_ref == "refs/uam-svn/upstream/branches/chat%20branchy%201%2E0" && Trimmed(f.MirrorGit(published, {"rev-parse", published.upstream_ref})) == Trimmed(f.Git({"rev-parse", "HEAD"}, chat)), "the encoded ref holds the chat's commit");
		Check(SvnFilesAt(f, "trunk", 5) == SvnFiles(f, 3), "trunk is untouched");
		std::cout << "PASS: PublishNewBranchUsesSvnCopy\n";
	}

	void PublishAlwaysAsksBelowYolo()
	{
		using Requester = uam::SvnGitMirrorRequester;
		Check(uam::SvnGitPublishNeedsApproval({Requester::Agent, false, false}), "an agent's publish waits below YOLO");
		Check(!uam::SvnGitPublishNeedsApproval({Requester::Agent, true, false}), "YOLO has no checks");
		Check(!uam::SvnGitPublishNeedsApproval({Requester::Agent, false, true}), "the hidden setting turns the rule off");
		Check(!uam::SvnGitPublishNeedsApproval({Requester::Person, false, false}), "the person's own Publish is the approval");
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/agent");
		ChatCommit(f, chat, {{"one.txt", "1\n"}}, "One");
		ChatCommit(f, chat, {{"two.txt", "2\n"}}, "Two\n\nSecond body");
		auto refused = Publish(f, "chat/agent", {Requester::Agent});
		Check(!refused.ok && refused.error == "Publishing to SVN waits for your approval, so nothing was written." && f.Youngest() == 2, "no approval card, no write");
		std::vector<uam::SvnGitPublishStep> asked;
		refused = Publish(f, "chat/agent", {Requester::Agent}, {}, [&](const uam::SvnGitPublishStep& step) { asked.push_back(step); return false; });
		Check(!refused.ok && refused.error == "Publishing \"One\" was not approved; it and the commits after it stay on the branch." && f.Youngest() == 2, "declined: nothing written: " + refused.error);
		Check(asked.size() == 1 && !asked[0].copy && asked[0].svn_path == "trunk" && asked[0].message == "One", "the card names the path and the commit");
		asked.clear();
		const auto published = Publish(f, "chat/agent", {Requester::Agent}, {}, [&](const uam::SvnGitPublishStep& step) { asked.push_back(step); return true; });
		Check(published.ok && published.published.size() == 2 && asked.size() == 2 && asked[1].message == "Two\n\nSecond body", "one approval per commit: " + published.error);
		// A new SVN branch asks for the copy too.
		const fs::path branch = f.ChatWorktree(mirror, "chat/agent-branch", mirror.upstream_ref);
		ChatCommit(f, branch, {{"three.txt", "3\n"}}, "Three");
		asked.clear();
		refused = Publish(f, "chat/agent-branch", {Requester::Agent}, "branches/agent", [&](const uam::SvnGitPublishStep& step) { asked.push_back(step); return false; });
		Check(!refused.ok && asked.size() == 1 && asked[0].copy && asked[0].from_path == "trunk" && asked[0].from_revision == 4 && f.Youngest() == 4, "the copy waits for approval first: " + refused.error);
		// YOLO publishes without a card.
		ChatCommit(f, chat, {{"four.txt", "4\n"}}, "Four");
		asked.clear();
		const auto yolo = Publish(f, "chat/agent", {Requester::Agent, true, false}, {}, [&](const uam::SvnGitPublishStep& step) { asked.push_back(step); return false; });
		Check(yolo.ok && asked.empty() && yolo.published.size() == 1, "YOLO does not ask");
		// A commit to SVN is never stopped once started.
		ChatCommit(f, chat, {{"five.txt", "5\n"}}, "Five");
		std::stop_source stop;
		uam::SvnGitMirrorScope scope = f.Scope();
		scope.stop = stop.get_token();
		bool commit_seen = false;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (!command.git && (command.args.front() == "commit" || command.args.front() == "copy"))
			{
				commit_seen = true;
				Check(!command.stop.stop_possible() && command.long_running && command.inactivity_timeout_ms == 0, "svn commit has no stop token, time limit or inactivity stop");
			}
			return std::nullopt;
		};
		uam::SvnGitPublishRequest request;
		request.branch = "chat/agent";
		request.approval = {Requester::Person};
		Check(uam::PublishSvnGitBranch(scope, request, f.runner).ok && commit_seen, "published");
		f.intercept = nullptr;
		std::cout << "PASS: PublishAlwaysAsksBelowYolo\n";
	}

	void PublishRecoversAfterAStop()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/stop");
		ChatCommit(f, chat, {{"stop.txt", "stop\n"}}, "Stops after commit");
		const std::string tip = Trimmed(f.Git({"rev-parse", "HEAD"}, chat));
		// UAM stops right after `svn commit` succeeded, before recording it.
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git || command.args.front() != "commit") return std::nullopt;
			std::vector<std::string> argv{"svn"};
			argv.insert(argv.end(), command.args.begin(), command.args.end());
			Check(Execute(argv, command.directory, SvnEnv()).ok, "the real commit");
			throw std::runtime_error("simulated stop after the SVN commit");
		};
		Check(!Publish(f, "chat/stop").ok && f.Youngest() == 3 && fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), "the journal shows the publish in progress");
		f.intercept = nullptr;
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && Trimmed(f.MirrorGit(pulled, {"rev-parse", pulled.upstream_ref})) == tip && !fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), "recovery maps r3 to the chat's commit from uam:git-commit: " + pulled.error);
		const auto again = Publish(f, "chat/stop");
		Check(again.ok && again.published.empty() && f.Youngest() == 3, "and it is never published twice");
		std::cout << "PASS: PublishRecoversAfterAStop\n";
	}

	void PublishNeverReachesThroughALinkOverAnSvnFolder()
	{
		Fixture f;
		// A folder of the person's own, outside the mirror, and versioned SVN folders that hold no files, which Git cannot show.
		const fs::path outside = f.root / "outside";
		const auto intact = [&]() { return ReadAll(outside / "keep.txt") == "keep\n" && ReadAll(outside / "sub" / "deep.txt") == "deep\n"; };
		WriteAll(outside / "keep.txt", "keep\n");
		WriteAll(outside / "sub" / "deep.txt", "deep\n");
		fs::create_directory_symlink(outside, outside / "loop");
		f.Svn({"mkdir", "-m", "Folders without files", f.url + "/trunk/data", f.url + "/trunk/lib[1]/tmp"}, {}, "bob");
		f.Svn({"update", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const fs::path journal = mirror.git_dir.parent_path() / "publish-journal.json";
		// A commit adding a link with the folder's name is refused before the link reaches the bridge.
		const fs::path chat = f.ChatWorktree(mirror, "chat/link");
		fs::create_directory_symlink(outside, chat / "data");
		ChatCommit(f, chat, {}, "Link data");
		auto refused = Publish(f, "chat/link");
		Check(!refused.ok && refused.error == "\"Link data\" adds data, but SVN has a folder of that name that Git does not show; use another name, or delete the folder in SVN first." && f.Youngest() == 3, "a link over an SVN folder is refused: " + refused.error);
		Check(intact() && !fs::exists(journal) && Trimmed(f.Svn({"status", "--", ".@"}, BridgeOf(mirror))).empty(), "nothing is deleted and the bridge is clean");
		// The two-commit form: the first commit empties the folder but SVN still has lib[1]/tmp.
		const fs::path split = f.ChatWorktree(mirror, "chat/split");
		ChatCommit(f, split, {}, "Remove lib[1]", {"lib[1]/x.txt"});
		fs::create_directory_symlink(outside, split / "lib[1]");
		ChatCommit(f, split, {}, "Link lib[1]");
		refused = Publish(f, "chat/split");
		Check(!refused.ok && refused.published.size() == 1 && f.Youngest() == 4 && intact() && !fs::exists(journal), "the first commit is published, the second is refused and nothing outside is touched: " + refused.error);
		// The split UAM recommends still publishes: once its last file is gone, the folder is gone from SVN too.
		const fs::path replace = f.ChatWorktree(mirror, "chat/replace", mirror.upstream_ref);
		ChatCommit(f, replace, {}, "Remove src", {"src/main.c"});
		ChatCommit(f, replace, {{"src", "now a file\n"}}, "Add src as a file");
		const auto published = Publish(f, "chat/replace");
		Check(published.ok && published.published.size() == 2 && f.Svn({"cat", "--", f.url + "/trunk/src"}) == "now a file\n", "a folder replaced by a file in two commits: " + published.error);
		std::cout << "PASS: PublishNeverReachesThroughALinkOverAnSvnFolder\n";
	}

	void MirrorRecoversABridgeLeftWithALinkOverAFolder()
	{
		Fixture f;
		const fs::path outside = f.root / "outside";
		const auto intact = [&]() { return ReadAll(outside / "keep.txt") == "keep\n" && ReadAll(outside / "sub" / "deep.txt") == "deep\n"; };
		WriteAll(outside / "keep.txt", "keep\n");
		WriteAll(outside / "sub" / "deep.txt", "deep\n");
		fs::create_directory_symlink(outside / "sub", outside / "link");
		f.Svn({"mkdir", "-m", "A folder without files", f.url + "/trunk/data"}, {}, "bob");
		f.Svn({"update", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const fs::path home = mirror.git_dir.parent_path(), bridge = BridgeOf(mirror), journal = home / "publish-journal.json";
		const fs::path chat = f.ChatWorktree(mirror, "chat/stuck");
		ChatCommit(f, chat, {{"new.txt", "new\n"}}, "New file");
		const std::string tip = Trimmed(f.Git({"rev-parse", "HEAD"}, chat));
		// What a publish that failed part-way left behind: its journal, and a link where SVN has a folder.
		const auto leave = [&]()
		{
			WriteAll(journal, nlohmann::json{{"path", "trunk"}, {"branch", "chat/stuck"}, {"commit", tip}, {"parent", mirror.start_commit}, {"base_rev", 3}, {"state", "publishing"}}.dump());
			fs::remove_all(bridge / "data");
			fs::create_directory_symlink(outside, bridge / "data");
			WriteAll(bridge / "half.txt", "half\n");
		};
		leave();
		// A new chat of a newer checkout stages the bridge without settling the publish: it must not reach through either.
		f.BobCommit([&]() { WriteAll(f.other / "data" / "bob.txt", "bob\n"); f.Svn({"add", "--", "data/bob.txt@"}, f.other, "bob"); }, "r4");
		f.Svn({"update", "--", ".@"}, f.other, "bob");
		const auto newer = uam::OpenSvnGitMirror({f.data, f.other, f.config}, f.runner);
		Check(newer.ok && TreeFiles(f, newer, newer.start_commit) == SvnFiles(f, 4) && intact() && !fs::exists(outside / "bob.txt"), "the newer checkout's start commit is exactly r4: " + newer.error);
		leave();
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{4} && !fs::exists(journal), "the next pull recovers: " + pulled.error + " [" + pulled.diagnostic + "]");
		Check(intact() && fs::is_symlink(outside / "link"), "the linked folder keeps everything");
		Check(TreeFiles(f, pulled, pulled.upstream_ref) == SvnFiles(f, 4) && Trimmed(f.Svn({"status", "--", ".@"}, bridge)).empty(), "the bridge holds SVN's files again");
		std::cout << "PASS: MirrorRecoversABridgeLeftWithALinkOverAFolder\n";
	}

	void MirrorNeverReachesThroughALinkOverADeletedFolder()
	{
		Fixture f;
		const fs::path outside = f.root / "outside";
		const auto fill = [&]() { WriteAll(outside / "keep.txt", "keep\n"); WriteAll(outside / "sub" / "deep.txt", "deep\n"); };
		fill();
		f.BobCommit([&]()
		{
			fs::create_directories(f.other / "data" / "sub");
			fs::create_symlink("README.txt", f.other / "own link");
			f.Svn({"add", "--", "data@", "own link@"}, f.other, "bob");
		}, "Folders without files, and a link"); // r3
		f.Svn({"update", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const fs::path home = mirror.git_dir.parent_path(), bridge = BridgeOf(mirror), journal = home / "publish-journal.json";
		const fs::path chat = f.ChatWorktree(mirror, "chat/link");
		ChatCommit(f, chat, {{"new.txt", "new\n"}}, "New file");
		const std::string tip = Trimmed(f.Git({"rev-parse", "HEAD"}, chat));
		// What an earlier UAM left behind: a link over a folder it had not finished publishing, and an update of the
		// checkout to the revision that deletes the folder and back. svn then calls the folder deleted, not covered.
		WriteAll(journal, nlohmann::json{{"path", "trunk"}, {"branch", "chat/link"}, {"commit", tip}, {"parent", mirror.start_commit}, {"base_rev", 3}, {"state", "publishing"}}.dump());
		f.BobCommit([&]() { f.Svn({"rm", "--", "data@"}, f.other, "bob"); }, "The folder goes"); // r4
		fs::remove_all(bridge / "data");
		fs::create_directory_symlink(outside, bridge / "data");
		for (const char* revision : {"4", "3"}) (void)Execute({"svn", "--non-interactive", "update", "-q", "--accept", "postpone", "-r", revision, "--", ".@"}, bridge, SvnEnv());
		fill();
		const std::string status = f.Svn({"status", "--", ".@"}, bridge);
		Check(status.starts_with("D     C data") && status.find('~') == std::string::npos, "svn does not report the link as covering a folder: " + status);
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(ReadAll(outside / "keep.txt") == "keep\n" && ReadAll(outside / "sub" / "deep.txt") == "deep\n", "the linked folder keeps everything");
		Check(pulled.ok && pulled.imported == std::vector<long long>{4} && !fs::exists(journal), "the pull recovers: " + pulled.error + " [" + pulled.diagnostic + "]");
		Check(TreeFiles(f, pulled, pulled.upstream_ref) == SvnFiles(f, 4) && fs::is_symlink(bridge / "own link") && Trimmed(f.Svn({"status", "--", ".@"}, bridge)).empty(), "the bridge holds SVN's files again, its own link too");
		std::cout << "PASS: MirrorNeverReachesThroughALinkOverADeletedFolder\n";
	}

	void MirrorReplacesABridgeSvnCannotRead()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path bridge = BridgeOf(mirror), journal = mirror.git_dir.parent_path() / "publish-journal.json";
		const std::string bad = "bad\xFF.txt";
		const fs::path chat = f.ChatWorktree(mirror, "chat/bytes");
		std::ofstream(chat / bad) << "bytes\n";
		if (!fs::exists(chat / bad))
		{
			std::cout << "PASS: MirrorReplacesABridgeSvnCannotRead (this file system refuses such names)\n";
			return;
		}
		ChatCommit(f, chat, {}, "Raw name");
		const auto refused = Publish(f, "chat/bytes");
		Check(!refused.ok && refused.error == "\"Raw name\" has a file name that is not valid UTF-8, which SVN cannot store." && !fs::exists(journal), "refused before anything is written: " + refused.error);
		// A mirror such a publish has already left stuck: svn cannot even list the bridge.
		const auto leave = [&]()
		{
			WriteAll(journal, nlohmann::json{{"path", "trunk"}, {"branch", "chat/bytes"}, {"commit", Trimmed(f.Git({"rev-parse", "HEAD"}, chat))}, {"parent", mirror.start_commit}, {"base_rev", 2}, {"state", "publishing"}}.dump());
			std::ofstream(bridge / bad) << "bytes\n";
		};
		leave();
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		// While SVN cannot be reached, the old checkout is kept.
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git || command.args.front() != "info" || !command.args.back().starts_with(f.url)) return std::nullopt;
			return std::pair<bool, std::string>{false, "svn: E170013: Unable to connect to a repository"};
		};
		Check(!uam::PullSvnGitMirror(f.Scope(), f.runner).ok && fs::exists(bridge / ".svn"), "nothing is given up while SVN is away");
		f.intercept = nullptr;
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3} && !fs::exists(journal) && !fs::exists(bridge / bad), "the next pull replaces the bridge and goes on: " + pulled.error + " [" + pulled.diagnostic + "]");
		Check(TreeFiles(f, pulled, pulled.upstream_ref) == SvnFiles(f, 3) && Show(f, pulled, pulled.upstream_ref + ":id.txt") == "$Id$\n", "with SVN's own content");
		std::cout << "PASS: MirrorReplacesABridgeSvnCannotRead\n";
	}

	void MirrorLeavesOutGitsOwnPaths()
	{
		Fixture f;
		const auto mirror = Open(f);
		Check(mirror.warning.empty() && mirror.left_out.empty(), "nothing is left out of an ordinary path");
		// Somebody commits a folder with its own Git repository in it, and the other spellings Git refuses.
		const auto commit = [&](const std::string& message, const std::vector<std::pair<std::string, std::string>>& files)
		{
			f.BobCommit([&]()
			{
				for (const auto& [path, text] : files)
				{
					WriteAll(f.other / path, text);
					f.Svn({"add", "--force", "--parents", "--no-ignore", "--", path + "@"}, f.other, "bob");
				}
			}, message);
		};
		commit("Vendor a library", {{"vendor/lib/lib.c", "int lib;\n"}, {"vendor/lib/.git/config", "[core]\n"}, {"vendor/lib/.git/refs/heads/main", "0\n"}, {"README.txt", "r3\n"}}); // r3
		commit("Odd names", {{"odd/.GIT", "gitdir: x\n"}, {"odd/git~1", "x\n"}, {"odd/.git. ", "x\n"}, {"odd/.gitignore", "*.log\n"}, {"odd/.github/a.yml", "a\n"}, {"odd/git~2", "kept\n"}}); // r4
		auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3, 4}, "the pull goes on: " + pulled.error + " [" + pulled.diagnostic + "]");
		const std::set<std::string> files{"README.txt", "id.txt", "keep.o", "lib[1]/x.txt", "odd/.gitignore", "odd/.github/a.yml", "odd/git~2", "run.sh", "src/main.c", "vendor/lib/lib.c"};
		Check(TreeFiles(f, pulled, pulled.upstream_ref) == files, "everything Git can hold is there");
		std::vector<std::string> named;
		for (const auto& item : pulled.left_out) named.push_back(item.path + "@" + std::to_string(item.revision));
		Check(named == std::vector<std::string>{"trunk/odd/.GIT@4", "trunk/odd/.git. @4", "trunk/odd/git~1@4", "trunk/vendor/lib/.git@3"}, "each path once, with its revision");
		Check(pulled.warning.starts_with("Left out of the Git mirror: trunk/odd/.GIT (SVN r4), ") && pulled.warning.find("trunk/vendor/lib/.git (SVN r3). Git keeps those names for its own files") != std::string::npos &&
		      pulled.warning.find("UAM cannot tell which of the two those folders should follow, so it keeps following SVN.") != std::string::npos, "in plain words: " + pulled.warning);
		// A change inside a path already named is not reported again; a new one is.
		commit("Inside", {{"vendor/lib/.git/config", "[core]\n\tbare = false\n"}, {"vendor/lib/lib.c", "int lib = 5;\n"}}); // r5
		pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{5} && pulled.warning.empty() && Show(f, pulled, pulled.upstream_ref + ":vendor/lib/lib.c") == "int lib = 5;\n", "the next revision comes in quietly: " + pulled.error + pulled.warning);
		// A chat works, publishes next to it, and SVN keeps the folder.
		const fs::path chat = f.ChatWorktree(pulled, "chat/vendor", pulled.upstream_ref);
		ChatCommit(f, chat, {{"vendor/lib/more.c", "int more;\n"}}, "More");
		const auto published = Publish(f, "chat/vendor"); // r6
		Check(published.ok && f.Svn({"cat", "--", f.url + "/trunk/vendor/lib/.git/config"}) == "[core]\n\tbare = false\n", "publishing leaves SVN's folder alone: " + published.error);
		// A new chat is told everything its workspace's path leaves out.
		f.Svn({"update", "--", ".@"}, f.checkout);
		const auto opened = Open(f);
		Check(opened.left_out.size() == 4 && !opened.warning.empty(), "a new chat is told: " + opened.warning);
		f.BobCommit([&]() { f.Svn({"rm", "--", "odd@"}, f.other, "bob"); f.Svn({"rm", "--", "vendor/lib/.git@"}, f.other, "bob"); }, "Clean up"); // r7
		pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.warning.empty() && Open(f).left_out.empty(), "removed in SVN, no longer reported: " + pulled.error);
		// A mirror that starts at such a revision, in one path or for a second workspace.
		commit("Again", {{".git/HEAD", "ref: x\n"}}); // r8
		f.Svn({"update", "--", ".@"}, f.other, "bob");
		const auto second = uam::OpenSvnGitMirror({f.data, f.other, f.config}, f.runner);
		Check(second.ok && second.left_out.size() == 1 && second.warning.starts_with("Left out of the Git mirror: trunk/.git (SVN r8). Git keeps that name for its own files, so it stays in SVN only."), "a start commit: " + second.error + second.warning);
		const auto fresh = uam::OpenSvnGitMirror({f.root / "other data", f.other, f.config}, f.runner);
		Check(fresh.ok && fresh.left_out.size() == 1 && !TreeFiles(f, fresh, fresh.start_commit).contains(".git/HEAD"), "a new mirror: " + fresh.error + " [" + fresh.diagnostic + "]");
		std::cout << "PASS: MirrorLeavesOutGitsOwnPaths\n";
	}

	void MirrorStillNamesALeftOutPathAfterAFailedPull()
	{
		Fixture f;
		const auto mirror = Open(f);
		f.BobCommit([&]()
		{
			WriteAll(f.other / "lib" / ".git" / "HEAD", "ref: x\n");
			fs::create_symlink("README.txt", f.other / ".gitmodules");
			f.Svn({"add", "--force", "--", "lib@", ".gitmodules@"}, f.other, "bob");
		}, "r3");
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r4\n"); }, "r4");
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git || command.args.front() != "diff" || command.args.back().find("@4") == std::string::npos) return std::nullopt;
			return std::pair<bool, std::string>{false, "svn: E170013: Unable to connect to a repository"};
		};
		auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(!pulled.ok && f.MirrorGit(mirror, {"rev-list", "--count", mirror.upstream_ref}) == "2\n", "r3 comes in, r4 does not: " + pulled.error);
		f.intercept = nullptr;
		pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{4} && pulled.left_out.size() == 2, "the next pull goes on: " + pulled.error);
		Check(pulled.warning.starts_with("Left out of the Git mirror: trunk/.gitmodules (SVN r3), trunk/lib/.git (SVN r3)."), "and names what the failed one left out: " + pulled.warning);
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r5\n"); fs::remove(f.other / ".gitmodules"); f.Svn({"rm", "--", ".gitmodules@"}, f.other, "bob"); }, "r5");
		f.BobCommit([&]() { WriteAll(f.other / ".gitmodules", "[submodule]\n"); f.Svn({"add", "--", ".gitmodules@"}, f.other, "bob"); }, "r6");
		pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.warning.empty() && Show(f, pulled, pulled.upstream_ref + ":.gitmodules") == "[submodule]\n", "told once, and an ordinary file of that name stays: " + pulled.error + pulled.warning);
		std::cout << "PASS: MirrorStillNamesALeftOutPathAfterAFailedPull\n";
	}

	void NewChatStartsWhileSvnCannotBeReached()
	{
		Fixture f;
		const auto mirror = Open(f);
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		Check(uam::PullSvnGitMirror(f.Scope(), f.runner).ok, "a second revision");
		// A mirror from an earlier UAM, which has not been checked for a path that was made again.
		const fs::path state = mirror.git_dir.parent_path() / "state.json";
		nlohmann::json records = nlohmann::json::parse(ReadAll(state));
		records["paths"]["trunk"].erase("remade_checked");
		WriteAll(state, records.dump());
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git || command.args.back().find("file://") == std::string::npos) return std::nullopt;
			return std::pair<bool, std::string>{false, "svn: E170013: Unable to connect to a repository"};
		};
		const auto opened = Open(f);
		Check(opened.ok && opened.start_commit == mirror.start_commit, "the new chat starts: " + opened.error + " [" + opened.diagnostic + "]");
		Check(!uam::PullSvnGitMirror(f.Scope(), f.runner).ok && !nlohmann::json::parse(ReadAll(state))["paths"]["trunk"].contains("remade_checked"), "the check is still to do");
		f.intercept = nullptr;
		Check(uam::PullSvnGitMirror(f.Scope(), f.runner).ok && nlohmann::json::parse(ReadAll(state))["paths"]["trunk"].contains("remade_checked"), "the next pull does it");
		std::cout << "PASS: NewChatStartsWhileSvnCannotBeReached\n";
	}

	/// Leaves a publish of `path` in progress, as a stop between its journal and its result does.
	void LeavePublishInProgress(const uam::SvnGitMirrorResult& mirror, const std::string& path, const std::string& commit, long long base, const std::string& state = "publishing")
	{
		WriteAll(mirror.git_dir.parent_path() / "publish-journal.json", nlohmann::json{{"path", path}, {"branch", "chat/stopped"}, {"commit", commit}, {"parent", mirror.start_commit}, {"base_rev", base}, {"state", state}, {"rev", base + 1}}.dump());
	}

	void InterruptedPublishOnADeletedPathDoesNotBlockTheMirror()
	{
		for (const std::string state : {"publishing", "awaiting-pull"})
		{
			Fixture f;
			f.Svn({"copy", "-m", "Branch", f.url + "/trunk", f.url + "/branches/b"}, {}, "bob"); // r3
			const auto mirror = Open(f);
			f.Svn({"checkout", f.url + "/branches/b", (f.root / "b").string()}, {}, "bob");
			const auto branch = uam::OpenSvnGitMirror({f.data, f.root / "b", f.config}, f.runner);
			Check(branch.ok, "the branch is mirrored: " + branch.error);
			const fs::path chat = f.ChatWorktree(branch, "chat/stopped");
			ChatCommit(f, chat, {{"new.txt", "new\n"}}, "New file");
			LeavePublishInProgress(branch, "branches/b", Trimmed(f.Git({"rev-parse", "HEAD"}, chat)), 3, state);
			f.Svn({"rm", "-m", "The branch goes", f.url + "/branches/b"}, {}, "bob"); // r4
			f.BobCommit([&]() { WriteAll(f.other / "README.txt", "trunk\n"); }, "Trunk goes on"); // r5
			const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
			Check(pulled.ok && pulled.imported == std::vector<long long>{5} && !fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), state + ": trunk goes on: " + pulled.error + " [" + pulled.diagnostic + "]");
			const fs::path trunk = f.ChatWorktree(pulled, "chat/trunk", pulled.upstream_ref);
			ChatCommit(f, trunk, {{"more.txt", "more\n"}}, "More");
			const auto published = Publish(f, "chat/trunk");
			Check(published.ok, state + ": and publishes: " + published.error);
		}
		std::cout << "PASS: InterruptedPublishOnADeletedPathDoesNotBlockTheMirror\n";
	}

	void MirrorWaitsForAPublishThatIsStillRunning()
	{
		Fixture f;
		f.Svn({"copy", "-m", "Branch", f.url + "/trunk", f.url + "/branches/b"}, {}, "bob"); // r3
		const auto mirror = Open(f);
		const fs::path bridge = BridgeOf(mirror); // Before the branch adds a second one.
		f.Svn({"checkout", f.url + "/branches/b", (f.root / "b").string()}, {}, "bob");
		const uam::SvnGitMirrorScope other{f.data, f.root / "b", f.config};
		Check(uam::OpenSvnGitMirror(other, f.runner).ok, "the branch is mirrored");
		const fs::path chat = f.ChatWorktree(mirror, "chat/stopped");
		ChatCommit(f, chat, {{"new.txt", "new\n"}}, "New file");
		LeavePublishInProgress(mirror, "trunk", Trimmed(f.Git({"rev-parse", "HEAD"}, chat)), 2);
		WriteAll(bridge / "new.txt", "new\n");
		int hold[2], ready[2];
		Check(pipe(hold) == 0 && pipe(ready) == 0, "pipes");
		const pid_t running = fork();
		if (running == 0)
		{
			const std::string message = (mirror.git_dir.parent_path() / "publish-message.txt").string();
			dup2(hold[0], 0);
			dup2(ready[1], 1);
			execlp("sh", "sh", "-c", "echo ready; read never", "svn", "commit", "-F", message.c_str(), static_cast<char*>(nullptr));
			_exit(127);
		}
		char byte = 0;
		Check(running > 0 && read(ready[0], &byte, 1) == 1, "the svn commit runs");
		const auto waiting = uam::PullSvnGitMirror(f.Scope(), f.runner);
		const auto elsewhere = uam::PullSvnGitMirror(other, f.runner);
		kill(running, SIGKILL);
		waitpid(running, nullptr, 0);
		for (const int end : {ready[0], ready[1], hold[0], hold[1]}) close(end);
		Check(!waiting.ok && waiting.error == "An earlier publish to SVN is still running; try again when it has finished." && fs::exists(bridge / "new.txt"), "its checkout is left alone: " + waiting.error);
		Check(!elsewhere.ok && elsewhere.error == waiting.error, "and another path's pull does not give its journal up: " + elsewhere.error);
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && !fs::exists(bridge / "new.txt") && !fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), "settled once it has ended: " + pulled.error);
		std::cout << "PASS: MirrorWaitsForAPublishThatIsStillRunning\n";
	}

	void MirrorStuckOnAGitPathGoesOn()
	{
		Fixture f;
		const auto mirror = Open(f);
		f.BobCommit([&]() { WriteAll(f.other / "lib" / ".git" / "HEAD", "ref: x\n"); f.Svn({"add", "--force", "--", "lib@"}, f.other, "bob"); }, "r3");
		// What an earlier UAM left behind when Git refused the path: the bridge at r3, nothing recorded for it.
		WriteAll(mirror.git_dir.parent_path() / ("moving-" + BridgeOf(mirror).filename().string()), "3");
		f.Svn({"update", "-r", "3", "--", ".@"}, BridgeOf(mirror));
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3} && pulled.warning.find("trunk/lib/.git (SVN r3)") != std::string::npos, "the stuck mirror goes on: " + pulled.error + " [" + pulled.diagnostic + "]");
		std::cout << "PASS: MirrorStuckOnAGitPathGoesOn\n";
	}

	void RecoveryFindsACommitBeforeARenameAwayAndBack()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/renamed");
		ChatCommit(f, chat, {{"new.txt", "new\n"}}, "New file");
		// The commit reaches SVN (r3) but the reply is lost, and SVN stays away while UAM asks what happened.
		bool lost = false;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git) return std::nullopt;
			if (lost) return std::pair<bool, std::string>{false, "svn: E170013: Unable to connect to a repository"};
			if (command.args.front() != "commit") return std::nullopt;
			std::vector<std::string> argv{"svn"};
			argv.insert(argv.end(), command.args.begin(), command.args.end());
			Check(Execute(argv, command.directory, SvnEnv()).ok, "the real commit");
			lost = true;
			return std::pair<bool, std::string>{false, "svn: E170013: Connection reset"};
		};
		Check(!Publish(f, "chat/renamed").ok && f.Youngest() == 3, "the publish cannot be confirmed");
		f.intercept = nullptr;
		f.Svn({"move", "-m", "Away", f.url + "/trunk", f.url + "/elsewhere"}, {}, "bob"); // r4
		f.Svn({"move", "-m", "Back", f.url + "/elsewhere", f.url + "/trunk"}, {}, "bob"); // r5
		const auto again = Publish(f, "chat/renamed");
		Check(!again.ok && again.error.find("pull trunk") != std::string::npos && f.Youngest() == 5, "the commit is not published a second time: " + again.error);
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{5} && Show(f, pulled, pulled.upstream_ref + ":new.txt") == "new\n", "a pull brings it in: " + pulled.error);
		std::cout << "PASS: RecoveryFindsACommitBeforeARenameAwayAndBack\n";
	}

	void PublishStopsBetweenCommits()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/stopped");
		for (const char* name : {"one", "two", "three"}) ChatCommit(f, chat, {{std::string(name) + ".txt", std::string(name) + "\n"}}, std::string("Add ") + name);
		uam::SvnGitPublishRequest request;
		request.branch = "chat/stopped";
		request.approval = {uam::SvnGitMirrorRequester::Person};
		const fs::path journal = mirror.git_dir.parent_path() / "publish-journal.json";
		const auto settled = [&] { return !fs::exists(journal) && Trimmed(f.Svn({"status", "--", ".@"}, BridgeOf(mirror))).empty(); };
		// Requests a stop as the named svn command starts; the command itself still runs.
		const auto publish_stopped_at = [&](const std::string& command_name)
		{
			std::stop_source stop;
			uam::SvnGitMirrorScope scope = f.Scope();
			scope.stop = stop.get_token();
			f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
			{
				if (!command.git && command.args.front() == command_name) stop.request_stop();
				return std::nullopt;
			};
			const auto result = uam::PublishSvnGitBranch(scope, request, f.runner);
			f.intercept = nullptr;
			return result;
		};
		// Before the first `svn commit`: nothing is written and the mirror is clean again at once.
		const auto unwritten = publish_stopped_at("add");
		Check(!unwritten.ok && unwritten.stopped && unwritten.published.empty() && f.Youngest() == 2, "a stop before the commit writes nothing: " + unwritten.error);
		Check(settled(), "and leaves no journal and a clean bridge");
		// During `svn commit`: that commit is finished, recorded and reported; the next one never starts.
		const auto first = publish_stopped_at("commit");
		Check(!first.ok && first.stopped && first.published.size() == 1 && first.published[0].second == 3 && f.Youngest() == 3, "a stop during the commit reports the revision it wrote: " + first.error);
		Check(settled() && Trimmed(f.MirrorGit(first, {"rev-parse", first.upstream_ref})) == first.published[0].first, "and the mirror has recorded it");
		const auto rest = Publish(f, "chat/stopped");
		Check(rest.ok && rest.published.size() == 2 && rest.published[0].second == 4 && rest.published[1].second == 5 && f.Youngest() == 5, "the next publish writes only the rest: " + rest.error);
		// The commit is in SVN but reading it back fails: the reported outcome still names its revision.
		ChatCommit(f, chat, {{"four.txt", "four\n"}}, "Add four");
		bool committed = false;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git) return std::nullopt;
			if (command.args.front() == "commit") committed = true;
			else if (committed && command.args.front() == "log") return std::pair<bool, std::string>{false, "svn: E170013: Unable to connect"};
			return std::nullopt;
		};
		const auto unread = uam::PublishSvnGitBranch(f.Scope(), request, f.runner);
		f.intercept = nullptr;
		Check(!unread.ok && !unread.stopped && unread.published.size() == 1 && unread.published[0].second == 6, "a commit SVN accepted is reported although recording it failed: " + unread.error);
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && settled() && Trimmed(f.MirrorGit(pulled, {"rev-parse", pulled.upstream_ref})) == unread.published[0].first, "and the next pull records it: " + pulled.error);
		std::cout << "PASS: PublishStopsBetweenCommits\n";
	}

	void PublishFallsBackWhenAHookRefusesRevisionProperties()
	{
		Fixture f;
		const std::string svnlook = Trimmed(Execute({"sh", "-c", "command -v svnlook"}, f.root).out);
		const fs::path hook = f.repository / "hooks" / "start-commit";
		WriteAll(hook, "#!/bin/sh\n'" + svnlook + "' proplist --revprop -t \"$4\" \"$1\" | grep -q 'uam:' && { echo 'Custom revision properties are not allowed' >&2; exit 1; }\nexit 0\n");
		fs::permissions(hook, fs::perms::owner_all, fs::perm_options::add);
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/hook");
		ChatCommit(f, chat, {{"one.txt", "1\n"}}, "One");
		ChatCommit(f, chat, {{"two.txt", "2\n"}}, "Two");
		const auto published = Publish(f, "chat/hook");
		Check(published.ok && published.published.size() == 2, "published without the property: " + published.error);
		const std::string first = published.published[0].first;
		Check(Trimmed(SvnMessage(f, 3)) == "One\nUAM-Git-Commit: " + first, "one trailer line is the only change to the message: " + SvnMessage(f, 3));
		Check(Trimmed(f.MirrorGit(published, {"rev-parse", published.upstream_ref})) == published.published[1].first, "the trailer maps the revisions to the chat's commits");
		// A new branch's copy carries its trailer on a line of its own too. No argument holds a line break: Windows would drop it.
		const fs::path branching = f.ChatWorktree(mirror, "chat/branched");
		ChatCommit(f, branching, {{"three.txt", "3\n"}}, "Three");
		f.log.clear();
		const auto branched = Publish(f, "chat/branched", {uam::SvnGitMirrorRequester::Person}, "branches/branched");
		Check(branched.ok && branched.copy_revision == 5, "the branch is created without the property: " + branched.error);
		Check(Trimmed(SvnMessage(f, 5)).ends_with("\nUAM-Git-Branch: chat/branched"), "the copy's trailer has its own line: " + SvnMessage(f, 5));
		Check(std::none_of(f.log.begin(), f.log.end(), [](const std::string& line) { return line.starts_with("svn ") && line.find('\n') != std::string::npos; }), "svn gets no line break in an argument");
		std::cout << "PASS: PublishFallsBackWhenAHookRefusesRevisionProperties\n";
	}

	void PublishRefusesWhatSvnWouldRewrite()
	{
		Fixture f;
		const auto mirror = Open(f);
		const auto refuse = [&](const std::string& branch, const std::function<void(const fs::path&)>& change, const std::string& expected)
		{
			const fs::path chat = f.ChatWorktree(mirror, branch);
			change(chat);
			const auto refused = Publish(f, branch);
			Check(!refused.ok && refused.error == expected && f.Youngest() == 2, "refused before anything is written: " + refused.error);
			Check(Trimmed(f.Svn({"status", "--", ".@"}, BridgeOf(mirror))).empty() && !fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), "the bridge stays clean");
		};
		refuse("chat/keyword", [&](const fs::path& chat) { ChatCommit(f, chat, {{"id.txt", "$Id: id.txt 2 david $\n"}}, "Expand"); }, "id.txt contains an expanded $Id$ keyword; change it back to $Id$ before publishing.");
		refuse("chat/tab", [&](const fs::path& chat) { ChatCommit(f, chat, {{"a\tb.txt", "tab\n"}}, "Tab name"); }, "\"Tab name\" has a file name with a control character, which SVN cannot store.");
		refuse("chat/ignored", [&](const fs::path& chat)
		{
			WriteAll(chat / "build" / "forced.txt", "forced\n");
			f.Git({"add", "-f", "build/forced.txt"}, chat);
			f.Git({"commit", "-q", "-m", "Force an ignored file"}, chat);
		}, "build/forced.txt is ignored by SVN and would not be published; remove it from the branch.");
		refuse("chat/empty", [&](const fs::path& chat) { f.Git({"commit", "-q", "--allow-empty", "-m", "Nothing"}, chat); }, "\"Nothing\" changes no files, and SVN cannot record an empty commit.");
		std::cout << "PASS: PublishRefusesWhatSvnWouldRewrite\n";
	}

	void MirrorStopsWhenTheCallerCancels()
	{
		Fixture f;
		std::stop_source stop;
		uam::SvnGitMirrorScope scope = f.Scope();
		scope.stop = stop.get_token();
		scope.inactivity_timeout_ms = 1234;
		std::vector<uam::SvnGitMirrorCommand> seen;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			seen.push_back(command);
			return std::nullopt;
		};
		Check(uam::OpenSvnGitMirror(scope, f.runner).ok, "open");
		const auto checkout = std::find_if(seen.begin(), seen.end(), [](const auto& command) { return !command.git && command.args.front() == "checkout"; });
		Check(checkout != seen.end() && checkout->long_running && checkout->inactivity_timeout_ms == 1234 && checkout->stop.stop_possible(), "a checkout carries the inactivity limit and the caller's stop");
		Check(std::all_of(seen.begin(), seen.end(), [](const auto& command) { return command.stop.stop_possible() && (command.long_running || command.inactivity_timeout_ms == 0); }), "every command can be stopped; only long ones have the inactivity limit");
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		// The person cancels while the bridge is updating; the process sees the stop and ends.
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git || command.args.front() != "update") return std::nullopt;
			Check(command.inactivity_timeout_ms == 1234, "the update has the inactivity limit");
			stop.request_stop();
			return std::pair<bool, std::string>{false, "svn: E200015: Caught signal"};
		};
		const std::size_t before = f.log.size();
		const auto stopped = uam::PullSvnGitMirror(scope, f.runner);
		Check(!stopped.ok && stopped.error == "The SVN mirror action was stopped; the next one tidies up after it.", "a stopped pull says so: " + stopped.error);
		Check(std::none_of(f.log.begin() + static_cast<std::ptrdiff_t>(before), f.log.end(), [](const std::string& line) { return line.starts_with("svn cleanup") || (line.starts_with("git ") && line.find("commit-tree") != std::string::npos); }), "nothing runs after the stop");
		f.intercept = nullptr;
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3} && Show(f, pulled, pulled.upstream_ref + ":README.txt") == "r3\n", "the next pull tidies up and imports r3: " + pulled.error);
		std::cout << "PASS: MirrorStopsWhenTheCallerCancels\n";
	}

	void MirrorKeepsLiteralKeywordText()
	{
		Fixture f;
		const auto mirror = Open(f);
		// Committed with text that looks like an expanded keyword, before svn:keywords was set on it.
		f.BobCommit([&]()
		{
			WriteAll(f.other / "literal.txt", "$Id: literal value $\nand $Id$\n");
			f.Svn({"add", "--", "literal.txt@"}, f.other, "bob");
		}, "Literal");
		// Set on the server: a commit from a working copy would contract the text as it sends it.
		const Run keywords = Execute({"svnmucc", "--non-interactive", "--config-dir", f.config.string(), "-m", "Keywords on", "propset", "svn:keywords", "Id", f.url + "/trunk/literal.txt"}, f.root, SvnEnv());
		Check(keywords.ok && f.Svn({"cat", "--ignore-keywords", "--", f.url + "/trunk/literal.txt@4"}) == "$Id: literal value $\nand $Id$\n", "the repository keeps the literal text: " + keywords.err);
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok, "pull: " + pulled.error + " [" + pulled.diagnostic + "]");
		Check(Show(f, pulled, pulled.upstream_ref + ":literal.txt") == "$Id: literal value $\nand $Id$\n", "the stored text, not a contraction of it: " + Show(f, pulled, pulled.upstream_ref + ":literal.txt"));
		Check(Show(f, pulled, pulled.upstream_ref + ":id.txt") == "$Id$\n", "an ordinary keyword file is still contracted");
		std::cout << "PASS: MirrorKeepsLiteralKeywordText\n";
	}
	void PublishConfirmsACommitWhoseReplyWasLost()
	{
		Fixture f;
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/lost");
		ChatCommit(f, chat, {{"one.txt", "1\n"}}, "One");
		ChatCommit(f, chat, {{"two.txt", "2\n"}}, "Two");
		const std::string tip = Trimmed(f.Git({"rev-parse", "HEAD"}, chat));
		// The first commit lands, but its reply is lost (a dropped connection).
		bool lost = false;
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (lost || command.git || command.args.front() != "commit") return std::nullopt;
			lost = true;
			std::vector<std::string> argv{"svn"};
			argv.insert(argv.end(), command.args.begin(), command.args.end());
			Check(Execute(argv, command.directory, SvnEnv()).ok, "the real commit");
			return std::pair<bool, std::string>{false, "svn: E175002: Connection reset by peer"};
		};
		const auto published = Publish(f, "chat/lost");
		f.intercept = nullptr;
		Check(published.ok && lost && published.published.size() == 2 && published.published[0].second == 3 && published.published[1].second == 4, "the landed commit is confirmed from SVN's record and the rest publish: " + published.error + " [" + published.diagnostic + "]");
		Check(f.Youngest() == 4 && Trimmed(f.MirrorGit(published, {"rev-parse", published.upstream_ref})) == tip, "nothing is published twice");
		// A failure that did not land is reported as SVN's refusal, with nothing kept in the journal.
		ChatCommit(f, chat, {{"three.txt", "3\n"}}, "Three");
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git || command.args.front() != "commit") return std::nullopt;
			return std::pair<bool, std::string>{false, "svn: E175002: Connection reset by peer"};
		};
		const auto refused = Publish(f, "chat/lost");
		f.intercept = nullptr;
		Check(!refused.ok && refused.error == "SVN refused \"Three\"; the diagnostic log has SVN's reason." && f.Youngest() == 4 && !fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), "a commit that did not land: " + refused.error);
		Check(Trimmed(f.Svn({"status", "--", ".@"}, BridgeOf(mirror))).empty(), "the bridge is clean");
		std::cout << "PASS: PublishConfirmsACommitWhoseReplyWasLost\n";
	}

	void PublishRefusesWhatAutoPropsWouldRewrite()
	{
		Fixture f;
		// Inherited from the repository root, set on the server.
		const Run rules = Execute({"svnmucc", "--non-interactive", "--config-dir", f.config.string(), "-m", "Auto-props", "propset", "svn:auto-props", "*.txt = svn:eol-style=native\n*.k[wx] = svn:keywords=Id;svn:eol-style=LF\n", f.url}, f.root, SvnEnv());
		Check(rules.ok, "svnmucc auto-props: " + rules.err);
		f.Svn({"update", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const auto refuse = [&](const std::string& branch, const std::vector<std::pair<std::string, std::string>>& files, const std::string& expected)
		{
			const fs::path chat = f.ChatWorktree(mirror, branch);
			ChatCommit(f, chat, files, "Add " + files.front().first);
			const auto refused = Publish(f, branch);
			Check(!refused.ok && refused.error == expected && f.Youngest() == 3, "refused before anything is written: " + refused.error + " [" + refused.diagnostic + "]");
		};
		refuse("chat/crlf", {{"docs/new.txt", "a\r\nb\r\n"}}, "docs/new.txt has Windows line endings, but SVN stores it with Unix ones; convert it before publishing.");
		refuse("chat/upper", {{"docs/README.TXT", "a\r\nb\r\n"}}, "docs/README.TXT has Windows line endings, but SVN stores it with Unix ones; convert it before publishing.");
		refuse("chat/upper-set", {{"src/NEW.KX", "$Id: NEW.KX 9 x $\n"}}, "src/NEW.KX contains an expanded $Id$ keyword; change it back to $Id$ before publishing.");
		refuse("chat/keyword", {{"src/new.kw", "$Id: new.kw 9 x $\n"}}, "src/new.kw contains an expanded $Id$ keyword; change it back to $Id$ before publishing.");
		// A file no rule matches publishes as it is.
		const fs::path chat = f.ChatWorktree(mirror, "chat/plain");
		ChatCommit(f, chat, {{"plain.md", "a\r\nb\r\n"}}, "Plain");
		const auto published = Publish(f, "chat/plain");
		Check(published.ok && published.published.size() == 1, "an unmatched file publishes: " + published.error);
		Check(uam::PullSvnGitMirror(f.Scope(), f.runner).ok, "pull");
		// The root commit and file-to-folder messages.
		const fs::path folder = f.ChatWorktree(mirror, "chat/folder", mirror.upstream_ref);
		f.Git({"rm", "-q", "--", "keep.o"}, folder);
		WriteAll(folder / "keep.o" / "inside.md", "now a folder\n");
		f.Git({"add", "-f", "--", "keep.o/inside.md"}, folder);
		f.Git({"commit", "-q", "-m", "File to folder"}, folder);
		const auto replaced = Publish(f, "chat/folder");
		Check(!replaced.ok && replaced.error == "\"File to folder\" replaces keep.o with a folder of the same name or back, which UAM does not publish yet; split it into two commits.", "file to folder: " + replaced.error);
		const fs::path orphan = f.ChatWorktree(mirror, "chat/orphan", mirror.upstream_ref);
		f.Git({"checkout", "-q", "--orphan", "chat/root"}, orphan);
		ChatCommit(f, orphan, {{"root.md", "root\n"}}, "Root");
		f.Git({"merge", "-q", "--allow-unrelated-histories", "-s", "ours", "-m", "Join", mirror.upstream_ref}, orphan);
		const auto rooted = Publish(f, "chat/root");
		Check(!rooted.ok && (rooted.error == "\"Root\" has no parent commit; make it on the pulled revisions." || rooted.error == "\"Join\" is a merge; publish a linear branch."), "a root commit or merge is refused: " + rooted.error);
		std::cout << "PASS: PublishRefusesWhatAutoPropsWouldRewrite\n";
	}
	void MirrorChatWorksInItsOwnCloneAndPublishesWhatWasShown()
	{
		Fixture f;
		const fs::path repository = f.root / "chat repository";
		const auto created = uam::CreateSvnGitMirrorChatRepository(f.Scope(), repository, f.runner);
		Check(created.ok && created.upstream_remote_ref == "refs/remotes/svn/trunk", "chat repository: " + created.error + " [" + created.diagnostic + "]");
		Check(uam::SvnGitMirrorOfChatRepository({f.data}, repository, f.runner) == created.git_dir.lexically_normal(), "the chat repository names its mirror");
		Check(uam::SvnGitMirrorOfChatRepository({f.root / "elsewhere"}, repository, f.runner).empty(), "a mirror outside the data root is not one UAM owns");
		Check(ReadAll(repository / ".git" / "info" / "exclude").find("\n/build\n") != std::string::npos, "the mirror's ignore rules apply in the chat");
		Check(Trimmed(f.Git({"rev-parse", "refs/remotes/svn/trunk"}, repository)) == created.start_commit, "the chat sees the upstream as svn/trunk");
		const fs::path worktree = f.root / "chat worktree";
		f.Git({"worktree", "add", "-q", "-b", "uam/chat-1", worktree.string(), created.start_commit}, repository);
		Check(ReadAll(worktree / "id.txt") == "$Id$\n" && !fs::exists(worktree / "notes.txt"), "the worktree holds the committed revision only");
		ChatCommit(f, worktree, {{"chat.txt", "chat\n"}, {"src/more.c", "more\n"}}, "Chat work");
		auto state = uam::ReadSvnGitMirrorChatState(f.Scope(), repository, "uam/chat-1", f.runner);
		Check(state.ok && state.mirror && state.svn_path == "trunk" && state.commits.size() == 1 && state.commits[0].subject == "Chat work" &&
		        state.commits[0].files == std::vector<std::string>{"chat.txt", "src/more.c"}, "the state lists the commit and its files: " + state.error);
		const std::string shown = state.commits[0].commit;
		// Pull while the chat works: only the remote-tracking ref moves.
		WriteAll(worktree / "README.txt", "hello\nuncommitted\n");
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nbob\n"); }, "Bob");
		const auto pulled = uam::PullSvnGitMirrorChat(f.Scope(), repository, "uam/chat-1", f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{3}, "pull: " + pulled.error);
		Check(Trimmed(f.Git({"rev-parse", "HEAD"}, worktree)) == shown && ReadAll(worktree / "README.txt") == "hello\nuncommitted\n", "the chat's branch and files are unchanged");
		Check(f.Git({"show", "refs/remotes/svn/trunk:README.txt"}, repository) == "hello\nbob\n", "the chat sees r3 as svn/trunk");
		WriteAll(worktree / "README.txt", "hello\n");
		f.Git({"rebase", "-q", "svn/trunk"}, worktree);
		// The list the person saw changed with the rebase: nothing is published.
		uam::SvnGitPublishRequest request;
		request.approval = {uam::SvnGitMirrorRequester::Person};
		auto refused = uam::PublishSvnGitMirrorChat(f.Scope(), repository, "chat-1", "uam/chat-1", {shown}, "trunk", request, f.runner);
		Check(!refused.ok && refused.changed && f.Youngest() == 3, "a changed list is not published: " + refused.error);
		state = uam::ReadSvnGitMirrorChatState(f.Scope(), repository, "uam/chat-1", f.runner);
		Check(state.ok && state.commits.size() == 1, "the rebased commit is listed");
		const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), repository, "chat-1", "uam/chat-1", {state.commits[0].commit}, "trunk", request, f.runner);
		Check(published.ok && published.published.size() == 1 && published.published[0].second == 4, "publish: " + published.error + " [" + published.diagnostic + "]");
		Check(f.Svn({"cat", "--", f.url + "/trunk/chat.txt@4"}) == "chat\n" && Trimmed(SvnMessage(f, 4)) == "Chat work", "the chat's commit is r4 with its message");
		Check(Trimmed(f.Git({"rev-parse", "refs/remotes/svn/trunk"}, repository)) == Trimmed(f.Git({"rev-parse", "HEAD"}, worktree)), "the chat sees its own commit upstream");
		state = uam::ReadSvnGitMirrorChatState(f.Scope(), repository, "uam/chat-1", f.runner);
		Check(state.ok && state.commits.empty(), "nothing is left to publish");
		// The mirror's own records name a published commit even when the chat's references do not show it.
		const std::string sent = published.published[0].first;
		Check(uam::SvnGitMirrorPublished({f.data}, repository, {sent}, f.runner) && !uam::SvnGitMirrorPublished({f.data}, repository, {shown}, f.runner), "a published commit is known by the mirror's record");
		LeavePublishInProgress(published, "trunk", shown, 4, "awaiting-pull");
		Check(uam::SvnGitMirrorPublished({f.data}, repository, {shown}, f.runner), "so is one that waits for a pull");
		fs::remove(published.git_dir.parent_path() / "publish-journal.json");
		const auto plain = uam::ReadSvnGitMirrorChatState(f.Scope(), f.root, "main", f.runner);
		Check(plain.ok && !plain.mirror, "a folder that is no chat repository is not in the mode");
		std::cout << "PASS: MirrorChatWorksInItsOwnCloneAndPublishesWhatWasShown\n";
	}
	void AgentPublishCardListsEveryCommitAndPublishesOnlyThatList()
	{
		namespace tools = uam::uam_control_svn_mirror;
		Check(tools::NeedsCard("svn_pull") && tools::NeedsCard("svn_publish") && !tools::NeedsCard("svn_publish_preview"), "pull and publish ask, the preview does not");
		Check(tools::ValidArguments("svn_pull", nlohmann::json::object()) && !tools::ValidArguments("svn_pull", {{"x", 1}}), "pull takes no arguments");
		Check(!tools::ValidArguments("svn_publish", {{"commits", nlohmann::json::array()}}) && !tools::ValidArguments("svn_publish", {{"commits", {"HEAD"}}}), "publish takes commit ids");
		Fixture f;
		g_tool_runner = f.runner;
		const fs::path repository = f.root / "chat repository";
		const auto created = uam::CreateSvnGitMirrorChatRepository(f.Scope(), repository, f.runner);
		Check(created.ok, "chat repository: " + created.error);
		const fs::path worktree = f.root / "chat worktree";
		f.Git({"worktree", "add", "-q", "-b", "uam/chat-2", worktree.string(), created.start_commit}, repository);
		ChatCommit(f, worktree, {{"a.txt", "a\n"}}, "First change");
		ChatCommit(f, worktree, {{"b.txt", "b\n"}, {"src/c.c", "c\n"}}, "Second change");
		ChatSession chat;
		chat.id = "chat-2";
		chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		chat.workspace_worktree_directory = worktree.string();
		chat.workspace_source_directory = f.checkout.string();
		chat.workspace_directory = f.checkout.string();
		chat.workspace_branch_name = "uam/chat-2";
		// The tools read the mirror with SVN's default client configuration; nothing here depends on its ignore list.
		// Below YOLO: the card was shown, so the service asks the approval callback for each commit and its path.
		const uam::SvnGitPublishApproval card{uam::SvnGitMirrorRequester::Agent, false, false};
		const auto preview = tools::MakeWork("svn_publish_preview", f.data, chat, nlohmann::json::object(), card, nlohmann::json())({});
		Check(preview.ok && preview.result["svnPath"] == "trunk" && preview.result["commits"].size() == 2, "the preview lists both commits: " + preview.error);
		const nlohmann::json ids = {preview.result["commits"][0]["commit"], preview.result["commits"][1]["commit"]};
		std::string refusal;
		const std::string question = tools::CardQuestion("svn_publish", {{"commits", ids}}, preview.result, refusal);
		Check(refusal.empty() && question.starts_with("Publish 2 commits to SVN path trunk, one revision each, in this order?") &&
		        question.find("\n1. First change\n    a.txt\n2. Second change\n    b.txt\n    src/c.c") != std::string::npos,
		    "one card lists every commit with every file and the path: " + question);
		// The first few, in order, may go as a smaller batch; any other selection is refused.
		Check(tools::CardQuestion("svn_publish", {{"commits", {ids[0]}}}, preview.result, refusal).starts_with("Publish 1 commit to SVN path trunk, as one revision?") && refusal.empty(), "a leading batch is asked for");
		(void)tools::CardQuestion("svn_publish", {{"commits", {ids[1]}}}, preview.result, refusal);
		Check(!refusal.empty(), "a selection that skips a commit is refused");
		(void)tools::CardQuestion("svn_publish", {{"commits", {ids[1], ids[0]}}}, preview.result, refusal);
		Check(!refusal.empty(), "a list other than the preview's is refused");
		(void)tools::CardQuestion("svn_publish", {{"commits", ids}}, nlohmann::json(), refusal);
		Check(!refusal.empty(), "without a preview there is nothing to approve");
		// A new commit after the approval: the approved list no longer matches, so nothing is published.
		ChatCommit(f, worktree, {{"d.txt", "d\n"}}, "Third change");
		auto stale = tools::MakeWork("svn_publish", f.data, chat, {{"commits", ids}}, card, preview.result)({});
		Check(!stale.ok && stale.error.find("changed since the preview") != std::string::npos && f.Youngest() == 2, "a changed list asks again: " + stale.error);
		const auto again = tools::MakeWork("svn_publish_preview", f.data, chat, nlohmann::json::object(), card, nlohmann::json())({});
		nlohmann::json all = nlohmann::json::array();
		for (const auto& commit : again.result["commits"]) all.push_back(commit["commit"]);
		// The SVN path is part of the approval: a preview naming another path publishes nothing.
		nlohmann::json moved = again.result;
		moved["svnPath"] = "branches/elsewhere";
		const auto wrong_path = tools::MakeWork("svn_publish", f.data, chat, {{"commits", all}}, card, moved)({});
		Check(!wrong_path.ok && wrong_path.error.find("changed since the preview") != std::string::npos && f.Youngest() == 2, "a changed path asks again: " + wrong_path.error);
		// A batch: the card approved only the first commit of the previewed three.
		const auto batch = tools::MakeWork("svn_publish", f.data, chat, {{"commits", {all[0]}}}, card, again.result)({});
		Check(batch.ok && batch.result["published"].size() == 1 && f.Youngest() == 3, "only the approved first commit is written: " + batch.error);
		const auto rest = tools::MakeWork("svn_publish_preview", f.data, chat, nlohmann::json::object(), card, nlohmann::json())({});
		nlohmann::json remaining = nlohmann::json::array();
		for (const auto& commit : rest.result["commits"]) remaining.push_back(commit["commit"]);
		const auto published = tools::MakeWork("svn_publish", f.data, chat, {{"commits", remaining}}, card, rest.result)({});
		Check(published.ok && published.result["published"].size() == 2 && f.Youngest() == 5, "the approved list publishes in order: " + published.error);
		Check(Trimmed(SvnMessage(f, 3)) == "First change" && Trimmed(SvnMessage(f, 5)) == "Third change", "with the original messages");
		const auto pulled = tools::MakeWork("svn_pull", f.data, chat, nlohmann::json::object(), card, nlohmann::json())({});
		Check(pulled.ok && pulled.result["upstream"] == "svn/trunk", "an agent's pull: " + pulled.error);
		ChatSession plain;
		plain.id = "plain";
		plain.workspace_directory = f.checkout.string();
		const auto refused = tools::MakeWork("svn_pull", f.data, plain, nlohmann::json::object(), card, nlohmann::json())({});
		Check(!refused.ok && refused.error.find("does not work through SVN through Git") != std::string::npos, "a chat outside the mode is refused");
		g_tool_runner = nullptr;
		std::cout << "PASS: AgentPublishCardListsEveryCommitAndPublishesOnlyThatList\n";
	}
	/// A chat repository with a worktree on `branch`, for the publish identity cases.
	struct MirrorChat
	{
		fs::path repository, worktree;
		std::string branch;
	};

	MirrorChat MakeMirrorChat(Fixture& f, const std::string& name, const std::string& branch)
	{
		MirrorChat chat{f.root / (name + " repository"), f.root / (name + " worktree"), branch};
		const auto created = uam::CreateSvnGitMirrorChatRepository(f.Scope(), chat.repository, f.runner);
		Check(created.ok, "chat repository: " + created.error);
		f.Git({"worktree", "add", "-q", "-b", branch, chat.worktree.string(), created.start_commit}, chat.repository);
		return chat;
	}

	/// svn:ignore says `build`, which on a disk that ignores case Git also reads as `Build`.
	void PublishTellsUpperAndLowerCaseApartInIgnoredNames()
	{
		Fixture f;
		const MirrorChat chat = MakeMirrorChat(f, "case", "agents/case");
		f.Git({"config", "core.ignorecase", "true"}, fs::path(Trimmed(f.Git({"config", "--get", "remote.svn.url"}, chat.repository))));
		const std::string rules = ReadAll(chat.repository / ".git" / "info" / "exclude");
		Check(rules.ends_with(std::string(uam::kSvnExceptionsHeading) + "\n" + std::string(uam::kSvnExceptionsEnd) + "\n"), "the chat's rules end with the place for exceptions: " + rules);
		const auto publish = [&]
		{
			const auto state = uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner);
			Check(state.ok && state.mirror, "state: " + state.error);
			std::vector<std::string> shown;
			for (const auto& commit : state.commits) shown.push_back(commit.commit);
			uam::SvnGitPublishRequest request;
			request.approval = {uam::SvnGitMirrorRequester::Person};
			return uam::PublishSvnGitMirrorChat(f.Scope(), chat.repository, "chat-case", chat.branch, shown, "trunk", request, f.runner);
		};
		const auto commit = [&](const fs::path& file)
		{
			WriteAll(chat.worktree / file, "new\n");
			f.Git({"add", "-f", file.generic_string()}, chat.worktree);
			f.Git({"commit", "-q", "-m", "Add a file"}, chat.worktree);
		};
		commit(fs::path("Build") / "a.txt");
		WriteAll(chat.repository / ".git" / "info" / "exclude", rules + "notes.txt\n");
		const auto published = publish();
		Check(published.ok && f.Svn({"cat", "--", f.url + "/trunk/Build/a.txt"}) == "new\n", "a name SVN does not ignore is published: " + published.error);
		// SVN holds Build now, so its new files show whatever this repository makes of upper and lower case.
		std::string later = rules;
		later.insert(later.find(uam::kSvnExceptionsHeading), "!/Build/\n");
		Check(ReadAll(chat.repository / ".git" / "info" / "exclude") == later + "notes.txt\n", "a rule somebody added to the chat stays: " + ReadAll(chat.repository / ".git" / "info" / "exclude"));
		commit(fs::path("deep") / "forced.o");
		const auto refused = publish();
		Check(!refused.ok && refused.error == "deep/forced.o is ignored by SVN and would not be published; remove it from the branch.", "an ignored name is still refused: " + refused.error);
		std::cout << "PASS: PublishTellsUpperAndLowerCaseApartInIgnoredNames\n";
	}

	std::vector<std::string> Shown(Fixture& f, const MirrorChat& chat)
	{
		const auto state = uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner);
		Check(state.ok && state.mirror, "state: " + state.error);
		std::vector<std::string> ids;
		for (const auto& commit : state.commits) ids.push_back(commit.commit);
		return ids;
	}

	void ChatStaysOnItsSvnPathAfterTheCheckoutIsSwitched()
	{
		// A chat of today notes its path; one made before that has its branch's Git upstream only.
		for (const bool noted : {true, false})
		{
			Fixture f;
			const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/stay");
			f.Git({"branch", "-q", "--set-upstream-to=svn/trunk", chat.branch}, chat.repository);
			if (!noted) f.Git({"config", "--unset", "uam.svnUpstream"}, chat.repository);
			ChatCommit(f, chat.worktree, {{"chat.txt", "chat\n"}}, "Chat work");
			f.Svn({"copy", "-m", "A release branch", f.url + "/trunk", f.url + "/branches/release 1"}); // r3
			f.Svn({"switch", f.url + "/branches/release 1", "."}, f.checkout);
			f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nbob on trunk\n"); }, "Bob on trunk"); // r4
			auto state = uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner);
			Check(state.ok && state.svn_path == "trunk" && state.commits.size() == 1, "the chat still shows trunk: " + state.svn_path + " " + state.error);
			const auto pulled = uam::PullSvnGitMirrorChat(f.Scope(), chat.repository, chat.branch, f.runner);
			Check(pulled.ok && pulled.svn_path == "trunk" && pulled.imported == std::vector<long long>{4}, "Pull brings in trunk's revisions: " + pulled.error);
			f.Git({"rebase", "-q", "svn/trunk"}, chat.worktree);
			uam::SvnGitPublishRequest request;
			request.approval = {uam::SvnGitMirrorRequester::Person};
			const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), chat.repository, "chat-stay", chat.branch, Shown(f, chat), "trunk", request, f.runner);
			Check(published.ok && published.svn_path == "trunk" && f.Svn({"cat", "--", f.url + "/trunk/chat.txt"}) == "chat\n", "Publish writes to trunk: " + published.error);
			Check(f.Svn({"list", "--", f.url + "/branches/release 1"}).find("chat.txt") == std::string::npos, "and nothing to the branch the checkout is on now");
			// A chat made now is on that branch, and both go on side by side.
			const MirrorChat now = MakeMirrorChat(f, "chat now", "agents/now");
			state = uam::ReadSvnGitMirrorChatState(f.Scope(), now.repository, now.branch, f.runner);
			Check(state.ok && state.svn_path == "branches/release 1", "a new chat takes the checkout's path: " + state.svn_path + " " + state.error);
			Check(uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner).svn_path == "trunk", "the first chat keeps its own");
		}
		std::cout << "PASS: ChatStaysOnItsSvnPathAfterTheCheckoutIsSwitched\n";
	}

	void ChatPullClearsALockItsOwnFetchLeft()
	{
		Fixture f;
		const MirrorChat chat = MakeMirrorChat(f, "locked", "agents/locked");
		const fs::path refs = chat.repository / ".git" / "refs";
		const fs::path ours = refs / "remotes" / "svn" / "trunk.lock", theirs = refs / "heads" / "main.lock";
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r3\n"); }, "r3");
		for (const auto& lock : {ours, theirs}) WriteAll(lock, "");
		Check(!uam::PullSvnGitMirrorChat(f.Scope(), chat.repository, chat.branch, f.runner).ok && fs::exists(ours), "a lock that may be in use stays");
		for (const auto& lock : {ours, theirs}) fs::last_write_time(lock, fs::file_time_type::clock::now() - std::chrono::minutes(2));
		const auto pulled = uam::PullSvnGitMirrorChat(f.Scope(), chat.repository, chat.branch, f.runner);
		Check(pulled.ok && f.Git({"show", "svn/trunk:README.txt"}, chat.repository) == "r3\n", "an old one is cleared: " + pulled.error + " [" + pulled.diagnostic + "]");
		Check(!fs::exists(ours) && fs::exists(theirs), "the chat's own locks are left to it");
		std::cout << "PASS: ChatPullClearsALockItsOwnFetchLeft\n";
	}

	void BranchedChatPullsAndPublishesLikeItsParent()
	{
		Fixture f;
		const MirrorChat parent = MakeMirrorChat(f, "parent", "agents/parent");
		ChatCommit(f, parent.worktree, {{"one.txt", "one\n"}}, "One");
		const std::string checkpoint = Trimmed(f.Git({"rev-parse", "HEAD"}, parent.worktree));
		ChatCommit(f, parent.worktree, {{"two.txt", "two\n"}}, "Two");
		// The checkpoint is no longer on any branch of the parent, which has been switched to other work meanwhile.
		f.Git({"reset", "-q", "--hard", "HEAD~2"}, parent.worktree);
		f.Svn({"copy", "-m", "A release branch", f.url + "/trunk", f.url + "/branches/release"}); // r3
		f.Svn({"switch", f.url + "/branches/release", "."}, f.checkout);
		const MirrorChat branch{f.root / "branch repository", f.root / "branch worktree", "agents/branch"};
		const auto created = uam::BranchSvnGitMirrorChatRepository(f.Scope(), parent.repository, parent.branch, checkpoint, branch.repository, f.runner);
		Check(created.ok && created.svn_path == "trunk" && created.upstream_remote_ref == "refs/remotes/svn/trunk", "the branch's repository: " + created.error + " [" + created.diagnostic + "]");
		f.Git({"worktree", "add", "-q", "-b", branch.branch, branch.worktree.string(), checkpoint}, branch.repository);
		Check(ReadAll(branch.worktree / "one.txt") == "one\n" && !fs::exists(branch.worktree / "two.txt"), "it starts at the checkpoint");
		Check(ReadAll(branch.repository / ".git" / "info" / "exclude").find("\n/build\n") != std::string::npos, "SVN's ignore rules apply");
		// It does not need the parent's repository any more.
		fs::remove_all(parent.worktree);
		fs::remove_all(parent.repository);
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nbob\n"); }, "Bob"); // r4
		const auto pulled = uam::PullSvnGitMirrorChat(f.Scope(), branch.repository, branch.branch, f.runner);
		Check(pulled.ok && pulled.svn_path == "trunk" && pulled.imported == std::vector<long long>{4} && f.Git({"show", "svn/trunk:README.txt"}, branch.repository) == "hello\nbob\n", "Pull: " + pulled.error);
		f.Git({"rebase", "-q", "svn/trunk"}, branch.worktree);
		uam::SvnGitPublishRequest request;
		request.approval = {uam::SvnGitMirrorRequester::Person};
		const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), branch.repository, "chat-branch", branch.branch, Shown(f, branch), "trunk", request, f.runner);
		Check(published.ok && published.published.size() == 1 && f.Svn({"cat", "--", f.url + "/trunk/one.txt"}) == "one\n", "Publish: " + published.error);
		const auto plain = uam::BranchSvnGitMirrorChatRepository(f.Scope(), f.root, "main", checkpoint, f.root / "none", f.runner);
		Check(!plain.ok && !fs::exists(f.root / "none"), "a chat outside the mode is not branched this way");
		std::cout << "PASS: BranchedChatPullsAndPublishesLikeItsParent\n";
	}

	std::string ExcludeOf(const MirrorChat& chat) { return ReadAll(chat.repository / ".git" / "info" / "exclude"); }

	uam::SvnGitPublishResult PublishChat(Fixture& f, const MirrorChat& chat, const std::string& path)
	{
		uam::SvnGitPublishRequest request;
		request.approval = {uam::SvnGitMirrorRequester::Person};
		return uam::PublishSvnGitMirrorChat(f.Scope(), chat.repository, "chat " + chat.branch, chat.branch, Shown(f, chat), path, request, f.runner);
	}

	/// One mirror, two SVN paths with different ignore properties: each chat follows its own path's rules only.
	void MirrorKeepsEachPathsOwnIgnoreRules()
	{
		Fixture f;
		const MirrorChat trunk = MakeMirrorChat(f, "trunk", "agents/trunk");
		const std::string rules = ExcludeOf(trunk);
		f.Svn({"copy", "-m", "Release", f.url + "/trunk", f.url + "/branches/rel-1.0"}); // r3
		f.Svn({"switch", f.url + "/branches/rel-1.0", "."}, f.checkout);
		f.Svn({"propset", "svn:ignore", "*.dat\n", "--", ".@"}, f.checkout);
		f.Svn({"commit", "-m", "Ignore data", "--", ".@"}, f.checkout); // r4
		f.Svn({"update", "--", ".@"}, f.checkout);
		const MirrorChat release = MakeMirrorChat(f, "release", "agents/release");
		Check(ExcludeOf(release).find("\n/*.dat\n") != std::string::npos && ExcludeOf(release).find("\n/build\n") == std::string::npos, "the branch's chat has the branch's rules: " + ExcludeOf(release));
		// Pull with nothing to import, then Publish: trunk keeps trunk's rules and accepts what only the branch ignores.
		const auto pulled = uam::PullSvnGitMirrorChat(f.Scope(), trunk.repository, trunk.branch, f.runner);
		Check(pulled.ok && pulled.imported.empty() && ExcludeOf(trunk) == rules, "Pull keeps trunk's rules: " + pulled.error + ExcludeOf(trunk));
		ChatCommit(f, trunk.worktree, {{"table.dat", "data\n"}}, "Add a table");
		const auto published = PublishChat(f, trunk, "trunk");
		Check(published.ok && f.Svn({"cat", "--", f.url + "/trunk/table.dat"}) == "data\n" && ExcludeOf(trunk) == rules, "Publish checks trunk's rules: " + published.error);
		WriteAll(release.worktree / "table.dat", "data\n");
		f.Git({"add", "-f", "--", "table.dat"}, release.worktree);
		f.Git({"commit", "-q", "-m", "Forced"}, release.worktree);
		const auto refused = PublishChat(f, release, "branches/rel-1.0");
		Check(!refused.ok && refused.error == "table.dat is ignored by SVN and would not be published; remove it from the branch.", "the branch still refuses it: " + refused.error);
		// A mirror from an earlier version: one shared file with the last path's rules, and no file per path.
		const fs::path home = pulled.git_dir.parent_path();
		for (const auto& entry : std::vector<fs::directory_entry>(fs::directory_iterator(home), fs::directory_iterator()))
			if (entry.path().filename().string().starts_with("exclude-")) fs::remove(entry.path());
		WriteAll(pulled.git_dir / "info" / "exclude", "/more.txt\n");
		const std::string head = Trimmed(f.Git({"rev-parse", "HEAD"}, trunk.worktree));
		const fs::path copy = f.root / "branched repository";
		const auto branched = uam::BranchSvnGitMirrorChatRepository(f.Scope(), trunk.repository, trunk.branch, head, copy, f.runner);
		Check(branched.ok && ReadAll(copy / ".git" / "info" / "exclude") == rules, "a chat branched before the next Pull has its parent's rules: " + branched.error);
		ChatCommit(f, trunk.worktree, {{"more.txt", "more\n"}}, "More");
		const auto after = PublishChat(f, trunk, "trunk");
		Check(after.ok && ReadAll(pulled.git_dir / "info" / "exclude").empty() && ExcludeOf(trunk) == rules, "the shared file no longer counts: " + after.error);
		std::cout << "PASS: MirrorKeepsEachPathsOwnIgnoreRules\n";
	}

	/// svn:ignore holds one pattern per line, spaces included.
	void MirrorKeepsSpacesInIgnorePatterns()
	{
		Fixture f;
		f.Svn({"propset", "svn:ignore", "Build Output\n lead\ntrail \n", "--", "src@"}, f.checkout);
		f.Svn({"propset", "svn:global-ignores", "*.my cache\n", "--", "src@"}, f.checkout);
		f.Svn({"commit", "-m", "Patterns with spaces", "--", ".@"}, f.checkout);
		f.Svn({"update", "--", ".@"}, f.checkout);
		const Run inherited = Execute({"svnmucc", "--non-interactive", "--config-dir", f.config.string(), "-m", "Inherited", "propset", "svn:global-ignores", "Old Logs", f.url}, f.root, SvnEnv());
		Check(inherited.ok, "inherited rule: " + inherited.err);
		f.Svn({"update", "--", ".@"}, f.checkout);
		const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/spaces");
		const std::vector<std::pair<std::string, bool>> probes{{"src/Build Output", true}, {"src/Build", false}, {"src/Output", false}, {"src/ lead", true}, {"src/lead", false}, {"src/trail ", true}, {"src/trail", false},
		    {"src/a.my cache", true}, {"src/cache", false}, {"Old Logs", true}, {"Logs", false}};
		for (const auto& [name, ignored] : probes)
		{
			WriteAll(f.checkout / name, "probe\n");
			Check(f.Svn({"status", "--no-ignore", "--", name + "@"}, f.checkout).starts_with(ignored ? "I" : "?"), "SVN on '" + name + "'");
			Check(f.GitOk({"check-ignore", "-q", "--", name}, chat.worktree) == ignored, "Git agrees on '" + name + "': " + ExcludeOf(chat));
		}
		ChatCommit(f, chat.worktree, {{"src/Build/make.txt", "make\n"}}, "Add the real Build folder");
		const auto published = PublishChat(f, chat, "trunk");
		Check(published.ok && f.Svn({"cat", "--", f.url + "/trunk/src/Build/make.txt"}) == "make\n", "publish: " + published.error);
		std::cout << "PASS: MirrorKeepsSpacesInIgnorePatterns\n";
	}

	/// SVN never ignores a versioned folder: a new file in one is Git's to show and Publish's to write, even when an
	/// ignore pattern matches the folder's name. Everything else the rules match stays ignored.
	void MirrorShowsNewFilesInVersionedFoldersARuleMatches()
	{
		Fixture f;
		f.Svn({"propset", "svn:global-ignores", "*.gen\nbin\n", "--", "src@"}, f.checkout);
		WriteAll(f.checkout / "build" / "make.txt", "make\n");
		WriteAll(f.checkout / "src" / "bin" / "deep" / "tool.txt", "tool\n");
		WriteAll(f.checkout / "odd [1].tmp" / "x.txt", "x\n");
		f.Svn({"add", "-q", "--no-ignore", "--", "build@", "src/bin@", "odd [1].tmp@"}, f.checkout);
		f.Svn({"commit", "-m", "Versioned folders with ignored names", "--", ".@"}, f.checkout); // r3
		f.Svn({"update", "--", ".@"}, f.checkout);
		const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/folders");
		const std::vector<std::pair<std::string, bool>> probes{{"build/new.txt", false}, {"src/bin/new.txt", false}, {"src/bin/deep/new.txt", false}, {"odd [1].tmp/new.txt", false},
		    {"build/new.o", true}, {"src/bin/deep/new.gen", true}, {"src/bin/deep/bin", true}, {"other.tmp", true}};
		for (const auto& [name, ignored] : probes)
		{
			WriteAll(f.checkout / name, "new\n");
			Check(f.Svn({"status", "--no-ignore", "--", name + "@"}, f.checkout).starts_with(ignored ? "I" : "?"), "SVN on '" + name + "'");
			WriteAll(chat.worktree / name, "new\n");
			Check(f.GitOk({"check-ignore", "-q", "--", name}, chat.worktree) == ignored, "Git agrees on '" + name + "': " + ExcludeOf(chat));
		}
		// A plain `git add`, as an agent runs it.
		f.Git({"add", "-A"}, chat.worktree);
		f.Git({"commit", "-q", "-m", "New files"}, chat.worktree);
		const auto published = PublishChat(f, chat, "trunk");
		Check(published.ok && f.Youngest() == 4, "publish: " + published.error);
		const std::set<std::string> files = SvnFilesAt(f, "trunk", 4);
		for (const auto& [name, ignored] : probes) Check(files.contains(name) != ignored, "SVN after the publish, on '" + name + "'");
		// Without its versioned folder the name is an ignored one again.
		f.Git({"rm", "-r", "-q", "--", "build"}, chat.worktree);
		f.Git({"commit", "-q", "-m", "Remove build"}, chat.worktree);
		const auto removed = PublishChat(f, chat, "trunk");
		Check(removed.ok && f.Youngest() == 5, "publish the removal: " + removed.error);
		WriteAll(chat.worktree / "build" / "new.txt", "new\n");
		Check(f.GitOk({"check-ignore", "-q", "--", "build/new.txt"}, chat.worktree), "build is ignored again: " + ExcludeOf(chat));
		f.Git({"add", "-f", "--", "build/new.txt"}, chat.worktree);
		f.Git({"commit", "-q", "-m", "Forced"}, chat.worktree);
		const auto refused = PublishChat(f, chat, "trunk");
		Check(!refused.ok && refused.error == "build/new.txt is ignored by SVN and would not be published; remove it from the branch.", "and refused: " + refused.error);
		std::cout << "PASS: MirrorShowsNewFilesInVersionedFoldersARuleMatches\n";
	}

	/// A Pull that stops after the revision that changed the ignore rules: the next action applies them.
	void MirrorAppliesIgnoreRulesOfAStoppedPull()
	{
		for (const bool publish : {false, true})
		{
			Fixture f;
			const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/stopped");
			f.BobCommit([&]()
			{
				f.Svn({"propset", "svn:ignore", "fresh\n", "--", ".@"}, f.other, "bob");
				f.Svn({"propset", "svn:externals", "^/branches ext\n", "--", ".@"}, f.other, "bob");
			}, "New rules"); // r3
			f.BobCommit([&]() { WriteAll(f.other / "README.txt", "r4\n"); }, "r4");
			f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
			{
				if (!command.git && command.args.front() == "update" && std::find(command.args.begin(), command.args.end(), "4") != command.args.end()) return std::pair(false, std::string("svn: E170013: Unable to connect"));
				return std::nullopt;
			};
			auto pulled = uam::PullSvnGitMirrorChat(f.Scope(), chat.repository, chat.branch, f.runner);
			Check(!pulled.ok && ExcludeOf(chat).find("\n/build\n") != std::string::npos, "the Pull stopped after r3");
			f.intercept = nullptr;
			if (publish)
			{
				// Everything the mirror has is on the branch; r4 stays on the server, so only the checks run.
				f.Git({"fetch", "-q", "svn"}, chat.repository);
				f.Git({"rebase", "-q", "svn/trunk"}, chat.worktree);
				WriteAll(chat.worktree / "build", "now an ordinary file\n");
				f.Git({"add", "-f", "--", "build"}, chat.worktree);
				f.Git({"commit", "-q", "-m", "Build"}, chat.worktree);
				const auto refused = PublishChat(f, chat, "trunk");
				Check(!refused.ok && refused.error == "SVN has newer changes on trunk; pull them and rebase before publishing.", "the rule r3 removed no longer refuses a file: " + refused.error);
			}
			else
			{
				pulled = uam::PullSvnGitMirrorChat(f.Scope(), chat.repository, chat.branch, f.runner);
				Check(pulled.ok && pulled.imported == std::vector<long long>{4} && pulled.externals_skipped, "the next Pull goes on and reports externals: " + pulled.error);
			}
			Check(ExcludeOf(chat).find("\n/fresh\n") != std::string::npos && ExcludeOf(chat).find("\n/build\n") == std::string::npos, "with r3's rules: " + ExcludeOf(chat));
		}
		std::cout << "PASS: MirrorAppliesIgnoreRulesOfAStoppedPull\n";
	}

	/// Names SVN accepts and that SVN's text output, target files or Git's path syntax could misread.
	void MirrorHandlesUnusualFileNames()
	{
		Fixture f;
		const std::vector<std::string> names{"dev-disk\\x2duuid.mount", " notes.txt", "notes.txt", "trailing ", ":colon.txt", "quote\"d.txt", "Report revision 2024.txt", "Committed revision 9.", "d i r\\x/ in side.txt"};
		for (const auto& name : names) WriteAll(f.checkout / name, name + "\n");
		f.Svn({"add", "-q", "--force", "--", ".@"}, f.checkout);
		f.Svn({"commit", "-m", "Unusual names", "--", ".@"}, f.checkout); // r3
		f.Svn({"update", "--", ".@"}, f.checkout);
		const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/names");
		for (const auto& name : names) Check(ReadAll(chat.worktree / name) == name + "\n", "the chat has '" + name + "'");

		// Deleting ` notes.txt` keeps `notes.txt`, and the preview names the right one.
		fs::remove(chat.worktree / " notes.txt");
		ChatCommit(f, chat.worktree, {{"Report revision 2024.txt", "edited\n"}, {"new\\file.txt", "n\n"}, {" new.txt", "n\n"}, {":!new", "n\n"}, {"Committed revision 7.", "n\n"}, {"sub revision 3./x", "n\n"}}, "Unusual changes");
		const auto state = uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner);
		const std::set<std::string> listed = state.commits.empty() ? std::set<std::string>{} : std::set<std::string>(state.commits[0].files.begin(), state.commits[0].files.end());
		Check(state.ok && listed == std::set<std::string>{" new.txt", " notes.txt", ":!new", "Committed revision 7.", "Report revision 2024.txt", "new\\file.txt", "sub revision 3./x"}, "the preview gives each name exactly");
		nlohmann::json preview{{"svnPath", "trunk"}, {"commits", {{{"commit", state.commits[0].commit}, {"subject", "s"}, {"files", state.commits[0].files}}}}};
		std::string refusal;
		const nlohmann::json arguments{{"commits", {state.commits[0].commit}}};
		Check(uam::uam_control_svn_mirror::CardQuestion("svn_publish", arguments, preview, refusal).find("\n     notes.txt\n") != std::string::npos &&
		        uam::uam_control_svn_mirror::CardData("svn_publish", arguments, preview)["commits"][0]["files"][1] == " notes.txt", "so does the agent's card");
		ChatCommit(f, chat.worktree, {{"README.txt", "second\n"}}, "Second");
		const auto published = PublishChat(f, chat, "trunk");
		Check(published.ok && published.published.size() == 2 && published.published[0].second == 4 && published.published[1].second == 5, "both commits publish with their own revisions: " + published.error + " [" + published.diagnostic + "]");
		const std::set<std::string> files = SvnFilesAt(f, "trunk", 5);
		Check(files.contains("notes.txt") && !files.contains(" notes.txt") && files == TreeFiles(f, published, published.upstream_ref), "SVN holds exactly the branch's files");
		WriteAll(chat.worktree / "a\\b\"c.tmp", "w\n");
		f.Git({"add", "-f", "--", "a\\b\"c.tmp"}, chat.worktree);
		f.Git({"commit", "-q", "-m", "Ignored"}, chat.worktree);
		const auto refused = PublishChat(f, chat, "trunk");
		Check(refused.error == "a\\b\"c.tmp is ignored by SVN and would not be published; remove it from the branch.", "a refusal gives the name exactly: " + refused.error);
		std::cout << "PASS: MirrorHandlesUnusualFileNames\n";
	}

	/// Before `svn commit`, what SVN would send is compared with the Git commit; a difference publishes nothing.
	void PublishRefusesWhenSvnWouldRecordOtherChanges()
	{
		for (const bool wrong_file : {true, false})
		{
			Fixture f;
			const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/other");
			fs::remove(chat.worktree / "README.txt");
			ChatCommit(f, chat.worktree, {{"id.txt", "$Id$\nmore\n"}, {"new/a.txt", "a\n"}}, "Mixed");
			f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
			{
				if (command.git || command.args.front() != "rm") return std::nullopt;
				// svn removes another file than the one named, or as well as it.
				if (wrong_file) f.Svn({"rm", "-q", "--force", "--", "run.sh@"}, command.directory);
				else f.Svn({"revert", "-q", "--", "id.txt@"}, command.directory);
				return std::nullopt;
			};
			const auto refused = PublishChat(f, chat, "trunk");
			f.intercept = nullptr;
			Check(!refused.ok && refused.published.empty() && f.Youngest() == 2 && refused.error.starts_with(wrong_file ? "SVN would record other changes than \"Mixed\"" : "SVN would not record every change \"Mixed\""), "nothing is published: " + refused.error);
			const auto published = PublishChat(f, chat, "trunk");
			Check(published.ok && f.Youngest() == 3, "the bridge is clean again and the commit publishes: " + published.error);
		}
		std::cout << "PASS: PublishRefusesWhenSvnWouldRecordOtherChanges\n";
	}

	/// SVN calls such a file modified in every checkout, but a publish that does not touch it neither sends it nor gets stuck on it.
	void PublishLeavesLiteralKeywordTextAlone()
	{
		Fixture f;
		const std::string literal = "$Id: literal value $\n";
		f.BobCommit([&]()
		{
			WriteAll(f.other / "literal.txt", literal);
			f.Svn({"add", "--", "literal.txt@"}, f.other, "bob");
		}, "Literal");
		const Run keywords = Execute({"svnmucc", "--non-interactive", "--config-dir", f.config.string(), "-m", "Keywords on", "propset", "svn:keywords", "Id", f.url + "/trunk/literal.txt"}, f.root, SvnEnv());
		Check(keywords.ok, "keywords on: " + keywords.err);
		f.Svn({"update"}, f.checkout);
		const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/literal");
		ChatCommit(f, chat.worktree, {{"a.txt", "a\n"}}, "Add a");
		f.intercept = [](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git || command.args.front() != "add") return std::nullopt;
			return std::pair<bool, std::string>{false, "svn: E000028: No space left on device"};
		};
		const auto failed = PublishChat(f, chat, "trunk");
		f.intercept = nullptr;
		Check(!failed.ok && f.Youngest() == 4 && failed.error.find("could not be returned") == std::string::npos, "the failed publish tidies up after itself: " + failed.error);
		const auto published = PublishChat(f, chat, "trunk");
		Check(published.ok && f.Youngest() == 5, "the next publish works: " + published.error);
		const std::string changed = f.Svn({"diff", "--summarize", "-c", "5", "--", f.url + "/trunk"});
		Check(changed.find("a.txt") != std::string::npos && changed.find("literal.txt") == std::string::npos, "SVN records only the commit's own file: " + changed);
		Check(f.Svn({"cat", "--ignore-keywords", "--", f.url + "/trunk/literal.txt"}) == literal, "the literal text is unchanged in SVN");
		std::cout << "PASS: PublishLeavesLiteralKeywordTextAlone\n";
	}

	/// Only SVN's rules decide what SVN ignores: a committed `.gitignore` or the person's own Git exclude file does not.
	void PublishIgnoresGitignoreFiles()
	{
		Fixture f;
		const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/gitignore");
		ChatCommit(f, chat.worktree, {{".gitignore", "*.log\n"}}, "Ignore logs in Git");
		Check(PublishChat(f, chat, "trunk").ok, "the .gitignore publishes");
		WriteAll(f.root / "global-ignore", "*.txt\n");
		f.Git({"config", "core.excludesFile", (f.root / "global-ignore").string()}, chat.repository);
		const auto mirror = uam::PullSvnGitMirrorChat(f.Scope(), chat.repository, chat.branch, f.runner);
		f.MirrorGit(mirror, {"config", "core.excludesFile", (f.root / "global-ignore").string()});
		WriteAll(chat.worktree / "sample.log", "log\n");
		WriteAll(chat.worktree / "global.txt", "text\n");
		f.Git({"add", "-f", "--", "sample.log", "global.txt"}, chat.worktree);
		f.Git({"commit", "-q", "-m", "A sample log"}, chat.worktree);
		const auto published = PublishChat(f, chat, "trunk");
		Check(published.ok && f.Svn({"cat", "--", f.url + "/trunk/sample.log"}) == "log\n", "a file only Git ignores publishes: " + published.error);
		std::cout << "PASS: PublishIgnoresGitignoreFiles\n";
	}

	/// The upstream is named as Git has it, so the agent's or the person's `git rebase` finds it.
	void MirrorNamesTheUpstreamAsGitHasIt()
	{
		namespace tools = uam::uam_control_svn_mirror;
		Fixture f;
		g_tool_runner = f.runner;
		f.Svn({"copy", "-m", "Release", f.url + "/trunk", f.url + "/branches/rel 1.0"}); // r3
		f.Svn({"switch", f.url + "/branches/rel 1.0", "."}, f.checkout);
		const MirrorChat made = MakeMirrorChat(f, "chat", "agents/upstream");
		ChatSession chat;
		chat.id = "chat-upstream";
		chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		chat.workspace_worktree_directory = made.worktree.string();
		chat.workspace_source_directory = f.checkout.string();
		chat.workspace_directory = f.checkout.string();
		chat.workspace_branch_name = made.branch;
		const uam::SvnGitPublishApproval card{uam::SvnGitMirrorRequester::Agent, false, false};
		WriteAll(f.checkout / "README.txt", "r4\n");
		f.Svn({"commit", "-m", "r4", "--", ".@"}, f.checkout);
		const auto pulled = tools::MakeWork("svn_pull", f.data, chat, nlohmann::json::object(), card, nlohmann::json())({});
		const std::string upstream = pulled.ok ? pulled.result.value("upstream", "") : pulled.error;
		Check(upstream == "svn/branches/rel%201%2E0", "svn_pull names the upstream: " + upstream);
		Check(pulled.result.value("rebaseCommand", "") == "git rebase " + upstream && pulled.result["note"].get<std::string>().find("`git rebase " + upstream + "`") != std::string::npos, "and the rebase to run: " + pulled.result.dump());
		const auto preview = tools::MakeWork("svn_publish_preview", f.data, chat, nlohmann::json::object(), card, nlohmann::json())({});
		Check(preview.ok && preview.result.value("rebaseRequired", false) && preview.result["note"].get<std::string>().find("Call svn_pull, which also shows this chat what other chats pulled or published, rebase onto " + upstream + " with `git rebase " + upstream + "`, then preview again.") != std::string::npos, "so does the preview's note: " + preview.result.dump());
		f.Git({"rebase", "-q", upstream}, made.worktree);
		Check(ReadAll(made.worktree / "README.txt") == "r4\n", "and Git finds it");
		const auto nothing = tools::MakeWork("svn_pull", f.data, chat, nlohmann::json::object(), card, nlohmann::json())({});
		Check(nothing.ok && !nothing.result.contains("rebaseCommand") && nothing.result["note"].get<std::string>().find("already contain") != std::string::npos, "after which no rebase is asked for: " + nothing.result.dump());
		g_tool_runner = nullptr;
		std::cout << "PASS: MirrorNamesTheUpstreamAsGitHasIt\n";
	}

	void PublishShowsEachCommitExactlyAsItWillBePublished()
	{
		Fixture f;
		const MirrorChat chat = MakeMirrorChat(f, "chat", "agents/shown");
		ChatCommit(f, chat.worktree, {{"first.txt", "first\n"}}, "First");
		const std::string first = Trimmed(f.Git({"rev-parse", "HEAD"}, chat.worktree));
		ChatCommit(f, chat.worktree, {{"second.txt", "second\n"}, {"src/main.c", "int main() { return 2; }\n"}}, "Second");
		const std::string second = Trimmed(f.Git({"rev-parse", "HEAD"}, chat.worktree));
		const auto exact = [&](const std::string& what)
		{
			const auto state = uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner);
			Check(state.ok && state.commits.size() == 2 && state.commits[0].commit == first && state.commits[0].subject == "First" && state.commits[0].files == std::vector<std::string>{"first.txt"} &&
			          state.commits[1].commit == second && state.commits[1].subject == "Second" && state.commits[1].files == std::vector<std::string>{"second.txt", "src/main.c"}, what + ": " + state.error);
		};
		exact("both commits with their own files");
		// Each commit is shown exactly as it will be published.
		const std::string other = Trimmed(f.Git({"commit-tree", first + "^{tree}", "-p", first, "-m", "Other text"}, chat.repository));
		f.Git({"replace", second, other}, chat.repository);
		exact("shown as published, first");
		const std::string mirror_git = Trimmed(f.Git({"config", "--get", "remote.svn.url"}, chat.repository));
		f.Git({"--git-dir=" + mirror_git, "fetch", "-q", chat.repository.string(), "+refs/replace/*:refs/replace/*"});
		exact("shown as published, second");
		WriteAll(fs::path(mirror_git) / "info" / "grafts", second + " " + Trimmed(f.Git({"rev-parse", first + "^"}, chat.repository)) + "\n");
		exact("shown as published, third");
		uam::SvnGitPublishRequest request;
		request.approval = {uam::SvnGitMirrorRequester::Person};
		const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), chat.repository, "chat-shown", chat.branch, {first, second}, "trunk", request, f.runner);
		Check(published.ok && published.published.size() == 2 && Trimmed(SvnMessage(f, 4)) == "Second" && f.Svn({"cat", "--", f.url + "/trunk/second.txt@4"}) == "second\n", "and exactly that is published: " + published.error);
		// The list is exactly what will be published, or none is shown.
		ChatCommit(f, chat.worktree, {{"third.txt", "third\n"}}, "Third");
		const std::string third = Trimmed(f.Git({"rev-parse", "HEAD"}, chat.worktree));
		ChatCommit(f, chat.worktree, {{"fourth.txt", "fourth\n"}}, "Fourth");
		WriteAll(chat.repository / ".git" / "info" / "grafts", Trimmed(f.Git({"rev-parse", "HEAD"}, chat.worktree)) + " " + second + "\n");
		const auto state = uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner);
		Check(!state.ok || (state.commits.size() == 2 && state.commits[0].commit == third), "the whole list or none: " + state.error);
		std::cout << "PASS: PublishShowsEachCommitExactlyAsItWillBePublished\n";
	}

	void PublishPublishesOnlyTheShownListOntoTheShownPath()
	{
		Fixture f;
		uam::SvnGitPublishRequest person;
		person.approval = {uam::SvnGitMirrorRequester::Person};
		const MirrorChat a = MakeMirrorChat(f, "chat a", "agents/fix-login");
		ChatCommit(f, a.worktree, {{"a1.txt", "a1\n"}}, "A one");
		ChatCommit(f, a.worktree, {{"a2.txt", "a2\n"}}, "A two");
		const std::vector<std::string> shown = Shown(f, a);
		Check(shown.size() == 2, "both commits are shown");
		// An agent moves the chat repository's own view of the upstream: the shown list still comes from the mirror.
		f.Git({"update-ref", "refs/remotes/svn/trunk", shown[0]}, a.repository);
		Check(Shown(f, a) == shown, "the shown list is taken against the mirror's upstream, not the chat's remote ref");
		// A dialog that showed fewer commits than the branch holds publishes nothing.
		auto refused = uam::PublishSvnGitMirrorChat(f.Scope(), a.repository, "chat-a", a.branch, {shown[1]}, "trunk", person, f.runner);
		Check(!refused.ok && refused.changed && f.Youngest() == 2, "a list that skips a commit is refused: " + refused.error);
		// A commit the agent adds after the dialog opened: the branch no longer matches what was shown, so nothing is published.
		ChatCommit(f, a.worktree, {{"a3.txt", "a3\n"}}, "A three");
		refused = uam::PublishSvnGitMirrorChat(f.Scope(), a.repository, "chat-a", a.branch, shown, "trunk", person, f.runner);
		Check(!refused.ok && refused.changed && f.Youngest() == 2, "a commit added after the dialog opened is refused: " + refused.error);
		const std::vector<std::string> shown_again = Shown(f, a);
		Check(shown_again.size() == 3, "the dialog shows all three again");
		// The SVN path is part of the approval: the same list onto another path publishes nothing.
		refused = uam::PublishSvnGitMirrorChat(f.Scope(), a.repository, "chat-a", a.branch, shown, "branches/elsewhere", person, f.runner);
		Check(!refused.ok && refused.changed && f.Youngest() == 2, "a changed path is refused: " + refused.error);
		// A second chat with the same branch name: its fetch lands under its own ref and cannot change chat A's list.
		const MirrorChat b = MakeMirrorChat(f, "chat b", "agents/fix-login");
		ChatCommit(f, b.worktree, {{"b1.txt", "b1\n"}}, "B one");
		const std::vector<std::string> b_shown = Shown(f, b);
		refused = uam::PublishSvnGitMirrorChat(f.Scope(), b.repository, "chat-b", b.branch, shown, "trunk", person, f.runner);
		Check(!refused.ok && refused.changed && f.Youngest() == 2, "another chat's list is refused for chat B: " + refused.error);
		const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), a.repository, "chat-a", a.branch, shown_again, "trunk", person, f.runner);
		Check(published.ok && published.published.size() == 3 && f.Youngest() == 5, "exactly the shown list publishes: " + published.error + " [" + published.diagnostic + "]");
		Check(SvnFilesAt(f, "trunk", 5).contains("a3.txt") && !SvnFilesAt(f, "trunk", 5).contains("b1.txt"), "chat B's commit is not in SVN");
		Check(Shown(f, a).empty(), "nothing is left to publish");
		// Chat B's shown list is now behind the upstream: it publishes nothing until it rebases.
		refused = uam::PublishSvnGitMirrorChat(f.Scope(), b.repository, "chat-b", b.branch, b_shown, "trunk", person, f.runner);
		Check(!refused.ok && f.Youngest() == 5, "a list made before the upstream moved is refused: " + refused.error);
		std::cout << "PASS: PublishPublishesOnlyTheShownListOntoTheShownPath\n";
	}

	void AgentCardRefusesWhatItCannotShowAndCapsLongNames()
	{
		namespace tools = uam::uam_control_svn_mirror;
		nlohmann::json preview{{"svnPath", "trunk"}, {"commits", nlohmann::json::array()}};
		nlohmann::json ids = nlohmann::json::array();
		for (int index = 0; index < 120; ++index)
		{
			const std::string commit = std::string(37, '0') + std::to_string(100 + index);
			preview["commits"].push_back({{"commit", commit}, {"subject", "Change " + std::to_string(index)}, {"files", {"src/file" + std::to_string(index) + ".c"}}});
			ids.push_back(commit);
		}
		std::string refusal;
		Check(tools::CardQuestion("svn_publish", {{"commits", ids}}, preview, refusal).empty() && refusal.find("do not fit on one approval card") != std::string::npos,
		    "a list longer than the card is refused, not cut");
		const std::string first_ten = tools::CardQuestion("svn_publish", {{"commits", nlohmann::json(std::vector<nlohmann::json>(ids.begin(), ids.begin() + 10))}}, preview, refusal);
		Check(refusal.empty() && first_ten.find("10. Change 9\n    src/file9.c") != std::string::npos, "a smaller batch shows every commit and file");
		nlohmann::json one{{"svnPath", "trunk"}, {"commits", {{{"commit", ids[0]}, {"subject", std::string(5000, 'x')}, {"files", {"a.txt"}}}, {{"commit", ids[1]}, {"subject", "Second"}, {"files", {"b.txt"}}}}}};
		const std::string capped = tools::CardQuestion("svn_publish", {{"commits", {ids[0], ids[1]}}}, one, refusal);
		Check(refusal.empty() && capped.find("2. Second\n    b.txt") != std::string::npos && capped.size() < 600, "a long subject is capped and cannot hide the rest: " + std::to_string(capped.size()));
		// The card's structured data: exactly the requested commits, bounded like the text, with the path.
		const nlohmann::json data = tools::CardData("svn_publish", {{"commits", {ids[0], ids[1]}}}, one);
		Check(data["svnPath"] == "trunk" && data["commits"].size() == 2 && data["commits"][0]["subject"].get<std::string>().size() <= 125 &&
		        data["commits"][1]["subject"] == "Second" && data["commits"][1]["files"] == nlohmann::json::array({"b.txt"}), "the card data matches the approved list");
		Check(tools::CardData("svn_publish", {{"commits", ids}}, preview).is_null() && tools::CardData("svn_pull", nlohmann::json::object(), one).is_null(),
		    "no card data where no card would be shown, or for a pull");
		std::cout << "PASS: AgentCardRefusesWhatItCannotShowAndCapsLongNames\n";
	}

	/// Workspaces on trunk and on a folder of it, opened in either order: the one opened first has the ref it always had.
	void MirrorHoldsPathsInsideEachOther()
	{
		for (const bool folder_first : {false, true})
		{
			Fixture f;
			const std::string plain = "refs/uam-svn/upstream/", order = folder_first ? "folder first: " : "trunk first: ";
			const uam::SvnGitMirrorScope inner{f.data, f.root / "inner", f.config};
			f.Svn({"checkout", f.url + "/trunk/src", inner.checkout.string()});
			const auto first = uam::OpenSvnGitMirror(folder_first ? inner : f.Scope(), f.runner);
			Check(first.ok && first.upstream_ref == plain + (folder_first ? "trunk/src" : "trunk"), order + "the first path: " + first.error + " " + first.upstream_ref);
			// The chat of the second path.
			const fs::path repository = f.root / "second repository", worktree = f.root / "second worktree";
			const auto second = uam::CreateSvnGitMirrorChatRepository(folder_first ? f.Scope() : inner, repository, f.runner);
			Check(second.ok && second.git_dir == first.git_dir && second.upstream_ref == plain + (folder_first ? "%2Ftrunk" : "trunk%2F/%2Fsrc"), order + "the second path opens: " + second.error + " " + second.upstream_ref);
			f.Git({"worktree", "add", "-q", "-b", "uam/second", worktree.string(), second.start_commit}, repository);
			const std::string prefix = folder_first ? "src/" : "", upstream = uam::SvnGitMirrorUpstreamName(second.upstream_ref);
			Check(Trimmed(f.Git({"rev-parse", upstream}, repository)) == second.start_commit && fs::exists(worktree / (prefix + "main.c")), order + "the chat sees it as " + upstream);
			// Someone else's r3 reaches both paths; the chat takes it and publishes onto its own path.
			f.BobCommit([&]() { WriteAll(f.other / "src" / "main.c", "int main() { return 3; }\n"); }, "r3");
			const auto pulled = uam::PullSvnGitMirrorChat(f.Scope(), repository, "uam/second", f.runner);
			Check(pulled.ok && pulled.svn_path == second.svn_path && pulled.imported == std::vector<long long>{3}, order + "Pull follows the chat's path: " + pulled.error);
			ChatCommit(f, worktree, {{prefix + "more.c", "more\n"}}, "More");
			f.Git({"rebase", "-q", upstream}, worktree);
			const auto shown = uam::ReadSvnGitMirrorChatState(f.Scope(), repository, "uam/second", f.runner);
			Check(shown.ok && shown.upstream_ref == second.upstream_ref && shown.commits.size() == 1, order + "one commit to publish: " + shown.error);
			uam::SvnGitPublishRequest request;
			request.approval = {uam::SvnGitMirrorRequester::Person};
			const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), repository, "second", "uam/second", {shown.commits[0].commit}, second.svn_path, request, f.runner);
			Check(published.ok && f.Svn({"cat", "--", f.url + "/trunk/src/more.c"}) == "more\n", order + "publish: " + published.error);
			const auto other = uam::PullSvnGitMirror(folder_first ? inner : f.Scope(), f.runner);
			Check(other.ok && other.upstream_ref == first.upstream_ref && other.imported == std::vector<long long>{3, 4}, order + "the first path pulls both under its own ref: " + other.error);
			const auto again = uam::OpenSvnGitMirror(folder_first ? f.Scope() : inner, f.runner);
			Check(again.ok && again.upstream_ref == second.upstream_ref, order + "opening it again keeps its ref: " + again.error);
		}
		{
			Fixture f;
			const auto trunk = Open(f);
			const uam::SvnGitMirrorScope inner{f.data, f.root / "inner", f.config};
			f.Svn({"checkout", f.url + "/trunk/src", inner.checkout.string()});
			const auto opened = uam::OpenSvnGitMirror(inner, f.runner);
			Check(opened.ok, "trunk/src: " + opened.error);
			f.MirrorGit(trunk, {"update-ref", "-d", opened.upstream_ref});
			const auto repaired = uam::OpenSvnGitMirror(inner, f.runner);
			Check(repaired.ok && repaired.upstream_ref == opened.upstream_ref && repaired.start_commit == opened.start_commit, "a path recorded without its ref, as after a refused or stopped start, is repaired: " + repaired.error);
			// A checkout newer than the mirror: its start ref lies beside trunk's too.
			f.BobCommit([&]() { WriteAll(f.other / "src" / "main.c", "int main() { return 3; }\n"); }, "r3");
			f.Svn({"update", "--", ".@"}, inner.checkout);
			const auto newer = uam::OpenSvnGitMirror(inner, f.runner);
			Check(newer.ok && Trimmed(f.MirrorGit(trunk, {"rev-parse", "refs/uam-svn/start/trunk%2F/%2Fsrc/r3"})) == newer.start_commit, "its start commit has a ref: " + newer.error);
		}
		std::cout << "PASS: MirrorHoldsPathsInsideEachOther\n";
	}

	void MirrorChatFromANewerCheckoutMustRebaseFirst()
	{
		namespace tools = uam::uam_control_svn_mirror;
		Fixture f;
		const auto mirror = Open(f); // the person's checkout, at r2
		f.BobCommit([&]()
		{
			WriteAll(f.other / "README.txt", "r3\n");
			WriteAll(f.other / "gone.txt", "gone in r4\n");
			f.Svn({"add", "--", "gone.txt@"}, f.other, "bob");
		}, "r3");
		f.Svn({"update", "--", ".@"}, f.other, "bob");
		// A chat of bob's workspace (r3): the mirror has not pulled r3, so the chat starts from a start commit of its own.
		const fs::path repository = f.root / "newer repository";
		const auto created = uam::CreateSvnGitMirrorChatRepository({f.data, f.other, f.config}, repository, f.runner);
		Check(created.ok && created.start_commit != mirror.start_commit, "chat repository: " + created.error);
		const fs::path worktree = f.root / "newer worktree";
		f.Git({"worktree", "add", "-q", "-b", "uam/newer", worktree.string(), created.start_commit}, repository);
		ChatCommit(f, worktree, {{"newer.txt", "n\n"}}, "Newer work");
		const auto state = uam::ReadSvnGitMirrorChatState({f.data, f.other, f.config}, repository, "uam/newer", f.runner);
		Check(state.ok && state.mirror && state.rebase_required && state.commits.empty(), "no list is offered until the chat rebases: " + state.error);
		// A plain rebase would replay the start commit, r3, as the chat's work and bring gone.txt back.
		const std::string command = "git rebase --onto svn/trunk " + created.start_commit;
		Check(state.rebase_command == command, "the command names the commit the chat started from: " + state.rebase_command);
		f.BobCommit([&]() { f.Svn({"rm", "--", "gone.txt@"}, f.other, "bob"); }, "r4");
		g_tool_runner = f.runner;
		ChatSession chat;
		chat.id = "newer";
		chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		chat.workspace_worktree_directory = worktree.string();
		chat.workspace_source_directory = f.other.string();
		chat.workspace_directory = f.other.string();
		chat.workspace_branch_name = "uam/newer";
		const auto preview = tools::MakeWork("svn_publish_preview", f.data, chat, nlohmann::json::object(), {}, nlohmann::json())({});
		const auto pulled = tools::MakeWork("svn_pull", f.data, chat, nlohmann::json::object(), {}, nlohmann::json())({});
		g_tool_runner = nullptr;
		for (const auto* reply : {&preview, &pulled})
			Check(reply->ok && reply->result.value("rebaseCommand", "") == command && reply->result["note"].get<std::string>().find("`" + command + "`") != std::string::npos, "the agent gets the same command: " + reply->error + reply->result.dump());
		std::istringstream words(command.substr(std::string("git ").size()));
		f.Git(std::vector<std::string>(std::istream_iterator<std::string>(words), {}), worktree);
		const auto shown = uam::ReadSvnGitMirrorChatState(f.Scope(), repository, "uam/newer", f.runner);
		Check(shown.ok && shown.commits.size() == 1 && shown.commits[0].subject == "Newer work" && !fs::exists(worktree / "gone.txt"), "only the chat's own commit is left to publish: " + shown.error);
		uam::SvnGitPublishRequest request;
		request.approval = {uam::SvnGitMirrorRequester::Person};
		const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), repository, "newer", "uam/newer", {shown.commits[0].commit}, "trunk", request, f.runner);
		Check(published.ok && !SvnFiles(f, 5).contains("gone.txt") && SvnFiles(f, 5).contains("newer.txt"), "and the file deleted in SVN stays deleted: " + published.error);
		std::cout << "PASS: MirrorChatFromANewerCheckoutMustRebaseFirst\n";
	}

	/// A property's value on a path of the repository, empty when it is not set.
	std::string SvnProperty(Fixture& f, const std::string& name, const std::string& path)
	{
		const Run run = Execute({"svn", "--non-interactive", "--config-dir", f.config.string(), "propget", name, "--", f.url + "/" + path + "@"}, f.root, SvnEnv());
		return run.ok ? Trimmed(run.out) : std::string{};
	}

	/// The bytes SVN stores, without the working-copy conversions `svn cat` applies.
	std::string SvnStored(Fixture& f, const std::string& path)
	{
		return Execute({"svnlook", "cat", f.repository.string(), path}, f.root).out;
	}

	void MirrorTakesKeywordFilesSvnKeepsReadOnly()
	{
		// SVN checks a svn:needs-lock file out read-only (root could write it anyway, so run this as an ordinary user).
		Fixture f;
		const auto lockable = [&](const fs::path& folder, const std::string& name)
		{
			WriteAll(folder / name, "$Id$\nlocked\n");
			f.Svn({"add", "--", name + "@"}, folder);
			f.Svn({"propset", "svn:keywords", "Id", "--", name + "@"}, folder);
			f.Svn({"propset", "svn:needs-lock", "*", "--", name + "@"}, folder);
		};
		lockable(f.checkout, "first.txt");
		f.Svn({"commit", "-m", "Lockable", "--", ".@"}, f.checkout);
		f.Svn({"update", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const auto read_only = [&](const std::string& name) { return (fs::status(BridgeOf(mirror) / name).permissions() & fs::perms::owner_write) == fs::perms::none; };
		Check(Show(f, mirror, mirror.start_commit + ":first.txt") == "$Id$\nlocked\n" && read_only("first.txt"), "the mirror is made, and the file stays read-only as SVN keeps it");
		f.BobCommit([&]() { lockable(f.other, "second.txt"); }, "Another");
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && Show(f, pulled, pulled.upstream_ref + ":second.txt") == "$Id$\nlocked\n" && read_only("second.txt"), "a pull takes one too: " + pulled.error);
		const fs::path chat = f.ChatWorktree(mirror, "chat/lockable", mirror.upstream_ref);
		ChatCommit(f, chat, {{"first.txt", "$Id$\nedited\n"}}, "Edit a lockable file");
		const auto published = Publish(f, "chat/lockable");
		Check(published.ok && published.published.size() == 1 && SvnStored(f, "trunk/first.txt") == "$Id$\nedited\n", "and an edit of one publishes: " + published.error);
		std::cout << "PASS: MirrorTakesKeywordFilesSvnKeepsReadOnly\n";
	}

	void MirrorWorksWithoutAccessToTheRepositoryRoot()
	{
		Fixture f;
		Check(Available("svnserve"), "svnserve comes with svn");
		// joe may use trunk and the branches, but neither the root nor `private`. A tunnel runs svnserve without a port.
		f.Svn({"mkdir", "-m", "Private", f.url + "/private"}); // r3 changes nothing joe can read
		WriteAll(f.repository / "conf" / "svnserve.conf", "[general]\nanon-access = none\nauth-access = write\nauthz-db = authz\n");
		WriteAll(f.repository / "conf" / "authz", "[/]\n* =\n[/trunk]\njoe = rw\n[/branches]\njoe = rw\n");
		WriteAll(f.root / "tunnel.sh", "exec svnserve -t --tunnel-user joe -r '" + f.root.string() + "'\n");
		WriteAll(f.config / "config", ReadAll(f.config / "config") + "[tunnels]\njoe = sh " + (f.root / "tunnel.sh").string() + "\n");
		const std::string url = "svn+joe://localhost/repository";
		const fs::path joe = f.root / "joe";
		f.Svn({"checkout", url + "/trunk", joe.string()}, {}, "joe");
		const uam::SvnGitMirrorScope scope{f.data, joe, f.config};
		const auto mirror = uam::OpenSvnGitMirror(scope, f.runner);
		Check(mirror.ok && mirror.revision == 3 && TreeFiles(f, mirror, mirror.start_commit) == SvnFiles(f, 3), "the mirror is made from the project path alone: " + mirror.error + " [" + mirror.diagnostic + "]");
		f.BobCommit([&]() { WriteAll(f.other / "README.txt", "hello\nr4\n"); }, "Bob & <co>");
		const auto pulled = uam::PullSvnGitMirror(scope, f.runner);
		Check(pulled.ok && pulled.imported == std::vector<long long>{4} && f.MirrorGit(pulled, {"log", "-1", "--format=%an|%s", pulled.upstream_ref}) == "bob|Bob & <co>\n", "a pull keeps the author and message: " + pulled.error);
		const fs::path chat = f.ChatWorktree(mirror, "chat/joe", mirror.upstream_ref);
		ChatCommit(f, chat, {{"joe.txt", "joe\n"}}, "Joe's work");
		uam::SvnGitPublishRequest request;
		request.branch = "chat/joe";
		request.approval = {uam::SvnGitMirrorRequester::Person};
		const auto published = uam::PublishSvnGitBranch(scope, request, f.runner);
		Check(published.ok && published.published.size() == 1 && published.published[0].second == 5, "a publish: " + published.error + " [" + published.diagnostic + "]");
		request.new_svn_path = "branches/joe";
		ChatCommit(f, chat, {{"more.txt", "more\n"}}, "On a branch");
		const auto branched = uam::PublishSvnGitBranch(scope, request, f.runner);
		Check(branched.ok && branched.copy_revision == 6 && branched.published.size() == 1, "and a new branch: " + branched.error + " [" + branched.diagnostic + "]");
		std::cout << "PASS: MirrorWorksWithoutAccessToTheRepositoryRoot\n";
	}

	void PublishSendsTheCommitsExactBytesWhateverGitattributesSay()
	{
		Fixture f;
		f.BobCommit([&]()
		{
			WriteAll(f.other / ".gitattributes", "*.bat text eol=crlf\n*.new text eol=crlf\n*.dat filter=missing\n*.idn ident\n*.u16 text working-tree-encoding=UTF-16\n");
			WriteAll(f.other / "build.bat", "echo\r\nbuild\r\n");
			f.Svn({"add", "--", ".gitattributes@", "build.bat@"}, f.other, "bob");
		}, "Attributes");
		f.Svn({"update", "--", ".@"}, f.checkout);
		const MirrorChat chat = MakeMirrorChat(f, "attributes", "uam/attributes");
		Check(Trimmed(f.Git({"status", "--porcelain"}, chat.worktree)).empty() && ReadAll(chat.worktree / "build.bat") == "echo\r\nbuild\r\n", "a new chat's checkout holds SVN's bytes");
		const std::vector<std::pair<std::string, std::string>> files{{"lf.new", "one\ntwo\n"}, {"crlf.new", "one\r\ntwo\r\n"}, {"raw.dat", "raw\n"}, {"id.idn", "$Id$ $Id: kept $\n"}, {"wide.u16", "plain\n"}};
		ChatCommit(f, chat.worktree, files, "New files");
		ChatCommit(f, chat.worktree, {{"README.txt", "hello\nagain\n"}}, "Another file");
		const auto state = uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner);
		Check(state.ok && state.commits.size() == 2 && state.commits[1].files == std::vector<std::string>{"README.txt"}, "`git add -A` takes no unedited file along: " + state.error);
		uam::SvnGitPublishRequest request;
		request.approval = {uam::SvnGitMirrorRequester::Person};
		const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), chat.repository, "attributes", chat.branch, {state.commits[0].commit, state.commits[1].commit}, "trunk", request, f.runner);
		Check(published.ok && published.published.size() == 2, "both commits publish: " + published.error + " [" + published.diagnostic + "]");
		for (const auto& [name, text] : files) Check(SvnStored(f, "trunk/" + name) == text, name + " has the commit's bytes in SVN");
		Check(SvnStored(f, "trunk/build.bat") == "echo\r\nbuild\r\n", "and the unedited file is as it was");
		// A chat and a mirror from before UAM wrote the rule get it, after whatever the file already holds.
		const fs::path rule = chat.repository / ".git" / "info" / "attributes";
		const std::string exact = ReadAll(rule);
		WriteAll(rule, "*.png -diff");
		fs::remove(published.git_dir / "info" / "attributes");
		Check(uam::ReadSvnGitMirrorChatState(f.Scope(), chat.repository, chat.branch, f.runner).ok && ReadAll(rule) == "*.png -diff\n" + exact, "an earlier chat gets the rule: " + ReadAll(rule));
		Check(uam::PullSvnGitMirrorChat(f.Scope(), chat.repository, chat.branch, f.runner).ok && ReadAll(rule) == "*.png -diff\n" + exact && ReadAll(published.git_dir / "info" / "attributes") == exact, "and so does the mirror, once each");
		std::cout << "PASS: PublishSendsTheCommitsExactBytesWhateverGitattributesSay\n";
	}

	/// A mirror of trunk and one of branches/x, each with a chat branch holding one commit.
	struct TwoPaths
	{
		Fixture f;
		uam::SvnGitMirrorResult trunk, branch;
		uam::SvnGitMirrorScope branch_scope;
		fs::path journal;

		TwoPaths()
		{
			f.Svn({"copy", "-m", "Branch x", f.url + "/trunk", f.url + "/branches/x"}); // r3
			f.Svn({"checkout", f.url + "/branches/x", (f.root / "x").string()});
			branch_scope = {f.data, f.root / "x", f.config};
			trunk = Open(f);
			branch = uam::OpenSvnGitMirror(branch_scope, f.runner);
			Check(branch.ok, "open branches/x: " + branch.error);
			journal = trunk.git_dir.parent_path() / "publish-journal.json";
			ChatCommit(f, f.ChatWorktree(trunk, "chat/trunk"), {{"trunk.txt", "trunk\n"}}, "Trunk work");
			ChatCommit(f, f.ChatWorktree(branch, "chat/x"), {{"x.txt", "x\n"}}, "Branch work");
		}

		uam::SvnGitPublishResult PublishX()
		{
			uam::SvnGitPublishRequest request;
			request.branch = "chat/x";
			request.approval = {uam::SvnGitMirrorRequester::Person};
			return uam::PublishSvnGitBranch(branch_scope, request, f.runner);
		}

		/// Whether the check behind Roll back turn knows that SVN has, or may have, the commit of chat/x.
		bool XPublished()
		{
			const fs::path repository = f.root / "any chat repository";
			if (!fs::exists(repository))
			{
				f.Git({"init", "-q", repository.string()});
				f.Git({"config", "remote.svn.url", trunk.git_dir.string()}, repository);
			}
			return uam::SvnGitMirrorPublished({f.data}, repository, {Trimmed(f.MirrorGit(trunk, {"rev-parse", "chat/x"}))}, f.runner);
		}

		/// The commit lands in SVN and UAM stops before it records that.
		void StopAfterTheCommit()
		{
			f.intercept = [](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
			{
				if (command.git || command.args.front() != "commit") return std::nullopt;
				std::vector<std::string> argv{"svn"};
				argv.insert(argv.end(), command.args.begin(), command.args.end());
				Check(Execute(argv, command.directory, SvnEnv()).ok, "the real commit");
				throw std::runtime_error("simulated stop after the SVN commit");
			};
			Check(!PublishX().ok && fs::exists(journal), "the journal shows the publish in progress");
			f.intercept = nullptr;
		}
	};

	void ADeletedBranchNeverHoldsUpOtherPaths()
	{
		const std::string gone = "branches/x is no longer in SVN; its last revision there is r5.";
		{
			// Someone else's revision lands just before the commit, so the publish waits for a Pull; then the branch is deleted.
			TwoPaths t;
			bool raced = false;
			t.f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
			{
				if (raced || command.git || command.args.front() != "commit") return std::nullopt;
				raced = true;
				WriteAll(t.f.root / "x" / "README.txt", "raced\n");
				t.f.Svn({"commit", "-m", "Raced", "--", ".@"}, t.f.root / "x", "bob");
				return std::nullopt;
			};
			const auto waiting = t.PublishX();
			t.f.intercept = nullptr;
			Check(!waiting.ok && waiting.published.size() == 1 && fs::exists(t.journal), "the publish waits for a pull: " + waiting.error);
			t.f.Svn({"delete", "-m", "Delete x", t.f.url + "/branches/x"}); // r6
			const auto pulled = uam::PullSvnGitMirror(t.branch_scope, t.f.runner);
			Check(pulled.ok && pulled.imported == std::vector<long long>{4, 5} && pulled.warning == gone && !fs::exists(t.journal), "a pull takes what the branch still had and settles the publish: " + pulled.error + " " + pulled.warning);
			const auto again = uam::PullSvnGitMirror(t.branch_scope, t.f.runner);
			Check(again.ok && again.imported.empty() && again.warning == gone, "and says so again: " + again.error);
			const auto refused = t.PublishX();
			Check(!refused.ok && refused.published.empty() && t.f.Youngest() == 6, "nothing is written to a deleted branch: " + refused.error);
		}
		{
			// The same, without a pull of the branch: trunk publishes and takes the journal over, and the branch still waits.
			TwoPaths t;
			bool raced = false;
			t.f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
			{
				if (raced || command.git || command.args.front() != "commit") return std::nullopt;
				raced = true;
				WriteAll(t.f.root / "x" / "README.txt", "raced\n");
				t.f.Svn({"commit", "-m", "Raced", "--", ".@"}, t.f.root / "x", "bob");
				return std::nullopt;
			};
			Check(!t.XPublished(), "nothing of the branch is published yet");
			Check(!t.PublishX().ok && fs::exists(t.journal), "the publish waits for a pull");
			t.f.intercept = nullptr;
			auto published = Publish(t.f, "chat/trunk");
			Check(published.ok && published.published.size() == 1 && published.published[0].second == 6, "trunk publishes meanwhile: " + published.error);
			Check(t.XPublished(), "and the branch's commit, which SVN has, still cannot be rolled back");
			const auto refused = t.PublishX();
			Check(!refused.ok && refused.error == "SVN has newer changes on branches/x; pull them and rebase before publishing." && t.f.Youngest() == 6, "the branch still waits for its pull: " + refused.error);
			t.f.Svn({"delete", "-m", "Delete x", t.f.url + "/branches/x"}); // r7
			const auto pulled = uam::PullSvnGitMirror(t.branch_scope, t.f.runner);
			Check(pulled.ok && pulled.imported == std::vector<long long>{4, 5}, "which still finds both revisions: " + pulled.error);
			Check(t.XPublished() && ReadAll(t.trunk.git_dir.parent_path() / "state.json").find("unpulled_publishes") == std::string::npos, "the pull's own record protects the commit from then on");
			Check(ReadAll(t.trunk.git_dir.parent_path() / "revmap.jsonl").find("\"published_from\":\"" + Trimmed(t.f.MirrorGit(t.trunk, {"rev-parse", "chat/x"})) + "\"") != std::string::npos, "and which commit r5 came from");
		}
		{
			// The branch is deleted while its publish waits: trunk's pull drops the waiting entry, and the branch's own pull still finds the commit.
			TwoPaths t;
			bool raced = false;
			t.f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
			{
				if (raced || command.git || command.args.front() != "commit") return std::nullopt;
				raced = true;
				WriteAll(t.f.root / "x" / "README.txt", "raced\n");
				t.f.Svn({"commit", "-m", "Raced", "--", ".@"}, t.f.root / "x", "bob");
				return std::nullopt;
			};
			Check(!t.PublishX().ok && fs::exists(t.journal), "the publish waits for a pull");
			t.f.intercept = nullptr;
			Check(uam::PullSvnGitMirror(t.f.Scope(), t.f.runner).ok && fs::exists(t.journal), "trunk's pull leaves it while the branch exists");
			t.f.Svn({"delete", "-m", "Delete x", t.f.url + "/branches/x"}); // r6
			Check(uam::PullSvnGitMirror(t.f.Scope(), t.f.runner).ok && !fs::exists(t.journal), "and drops it once the branch is gone");
			Check(t.XPublished(), "but not that SVN has its commit");
			const auto pulled = uam::PullSvnGitMirror(t.branch_scope, t.f.runner);
			Check(pulled.ok && pulled.imported == std::vector<long long>{4, 5} && pulled.warning == gone, "the branch's pull takes both revisions: " + pulled.error);
			Check(ReadAll(t.trunk.git_dir.parent_path() / "revmap.jsonl").find("\"published_from\":\"" + Trimmed(t.f.MirrorGit(t.trunk, {"rev-parse", "chat/x"})) + "\"") != std::string::npos, "and which commit r5 came from");
		}
		{
			// UAM stops between the commit and its record, and the branch is deleted before the next action.
			TwoPaths t;
			t.StopAfterTheCommit();
			t.f.Svn({"delete", "-m", "Delete x", t.f.url + "/branches/x"}); // r5
			const auto pulled = uam::PullSvnGitMirror(t.f.Scope(), t.f.runner);
			Check(pulled.ok && !fs::exists(t.journal), "a pull of trunk settles the interrupted publish: " + pulled.error);
			Check(Trimmed(t.f.MirrorGit(t.trunk, {"rev-parse", t.branch.upstream_ref})) == Trimmed(t.f.MirrorGit(t.trunk, {"rev-parse", "chat/x"})), "from SVN's own record of it");
			const auto published = Publish(t.f, "chat/trunk");
			Check(published.ok && published.published.size() == 1, "and trunk publishes: " + published.error);
		}
		{
			// SVN no longer lets the person read the branch: trunk goes on, and the branch is settled by its own next pull.
			TwoPaths t;
			t.StopAfterTheCommit();
			t.f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
			{
				if (command.git || command.args.back().find("/branches/x") == std::string::npos) return std::nullopt;
				return std::pair<bool, std::string>{false, "svn: E170001: Authorization failed"};
			};
			const auto published = Publish(t.f, "chat/trunk");
			Check(published.ok && published.published.size() == 1 && !fs::exists(t.journal), "trunk publishes: " + published.error);
			Check(t.XPublished(), "and the commit SVN may have still cannot be rolled back");
			t.f.intercept = nullptr;
			const auto pulled = uam::PullSvnGitMirror(t.branch_scope, t.f.runner);
			Check(pulled.ok && pulled.imported == std::vector<long long>{4} && Trimmed(t.f.MirrorGit(t.trunk, {"rev-parse", t.branch.upstream_ref})) == Trimmed(t.f.MirrorGit(t.trunk, {"rev-parse", "chat/x"})), "the branch's pull maps its commit: " + pulled.error);
		}
		std::cout << "PASS: ADeletedBranchNeverHoldsUpOtherPaths\n";
	}

	void PublishKeepsThePropertiesOfRenamedPaths()
	{
		Fixture f;
		const std::string binary("\x01\x02\xff\n", 4), externals = "ext " + f.url + "/branches";
		f.BobCommit([&]()
		{
			WriteAll(f.other / "tool" / "deep" / "a.txt", "$Id$\none\ntwo\nthree\nfour\n");
			WriteAll(f.other / "tool" / "run.sh", "#!/bin/sh\necho tool\n");
			WriteAll(f.other / "single@2.txt", "$Id$\nsingle\n");
			f.Svn({"add", "--", "tool@", "single@2.txt@"}, f.other, "bob");
			for (const std::string& name : {std::string("tool/deep/a.txt"), std::string("single@2.txt")})
			{
				f.Svn({"propset", "svn:keywords", "Id", "--", name + "@"}, f.other, "bob");
				f.Svn({"propset", "svn:eol-style", "LF", "--", name + "@"}, f.other, "bob");
				f.Svn({"propset", "svn:mime-type", "text/x-tool", "--", name + "@"}, f.other, "bob");
			}
			WriteAll(f.root / "binary", binary);
			f.Svn({"propset", "team:stamp", "-F", (f.root / "binary").string(), "--", "tool/deep/a.txt@"}, f.other, "bob");
			f.Svn({"propset", "svn:executable", "*", "--", "tool/run.sh@"}, f.other, "bob");
			f.Svn({"propset", "svn:needs-lock", "*", "--", "tool/run.sh@"}, f.other, "bob");
			f.Svn({"propset", "svn:externals", externals, "--", "tool@"}, f.other, "bob");
			f.Svn({"propset", "svn:ignore", "*.cache\n*.tmp\n", "--", "tool/deep@"}, f.other, "bob");
		}, "Properties");
		// A rule for new files must not add to what a renamed one already has.
		WriteAll(f.config / "config", ReadAll(f.config / "config") + "enable-auto-props = yes\n[auto-props]\n*.txt = team:new=yes\n");
		f.Svn({"update", "--ignore-externals", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/rename");
		// The folder moves with an edit inside it; one file loses its executable bit on the way.
		f.Git({"mv", "tool", "kit"}, chat);
		f.Git({"mv", "single@2.txt", "docs@2.txt"}, chat);
		WriteAll(chat / "kit" / "deep" / "a.txt", "$Id$\none\ntwo\nthree\nfour\nfive\n");
		ChatCommit(f, chat, {{"new.txt", "new\n"}}, "Rename tool to kit");
		// A later commit of the same branch moves one of them again and drops the executable bit of another.
		f.Git({"mv", "docs@2.txt", "kit/manual.txt"}, chat);
		fs::permissions(chat / "kit" / "run.sh", fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::remove);
		f.Git({"mv", "kit/run.sh", "kit/start.sh"}, chat);
		ChatCommit(f, chat, {}, "Move again");
		const auto published = Publish(f, "chat/rename");
		Check(published.ok && published.published.size() == 2, "publish: " + published.error + " [" + published.diagnostic + "]");
		for (const std::string& path : {std::string("trunk/kit/deep/a.txt"), std::string("trunk/kit/manual.txt")})
			Check(SvnProperty(f, "svn:keywords", path) == "Id" && SvnProperty(f, "svn:eol-style", path) == "LF" && SvnProperty(f, "svn:mime-type", path) == "text/x-tool" && SvnProperty(f, "team:new", path).empty(), path + " keeps its properties and gets no others");
		Check(Execute({"svnlook", "propget", f.repository.string(), "team:stamp", "trunk/kit/deep/a.txt"}, f.root).out == binary, "a value that is not text too");
		Check(SvnProperty(f, "svn:externals", "trunk/kit") == externals && SvnProperty(f, "svn:ignore", "trunk/kit/deep") == "*.cache\n*.tmp", "and so do the folders: " + SvnProperty(f, "svn:externals", "trunk/kit"));
		Check(SvnProperty(f, "svn:needs-lock", "trunk/kit/start.sh") == "*" && SvnProperty(f, "svn:executable", "trunk/kit/start.sh").empty() && SvnProperty(f, "team:new", "trunk/new.txt") == "yes", "the Git mode decides executable, and a new file gets its auto-props");
		Check(f.Svn({"list", "--", f.url + "/trunk"}).find("tool/") == std::string::npos, "the old folder is gone");
		Check(SvnFilesAt(f, "trunk", 5) == TreeFiles(f, mirror, "chat/rename") && SvnStored(f, "trunk/kit/deep/a.txt") == "$Id$\none\ntwo\nthree\nfour\nfive\n", "SVN holds the approved files");
		// The kept properties count in the checks before anything is written, also for a file an earlier commit renamed.
		f.Git({"mv", "kit/manual.txt", "kit/guide.txt"}, chat);
		ChatCommit(f, chat, {}, "Rename the manual");
		ChatCommit(f, chat, {{"kit/guide.txt", "$Id$\r\nsingle\r\n"}}, "Windows line endings");
		const auto refused = Publish(f, "chat/rename");
		Check(!refused.ok && refused.error == "kit/guide.txt has Windows line endings, but SVN stores it with Unix ones; convert it before publishing." && f.Youngest() == 5, "refused before anything is written: " + refused.error);
		std::cout << "PASS: PublishKeepsThePropertiesOfRenamedPaths\n";
	}

	void ChatPullsBeforeItRebasesAfterAnotherChatPublished()
	{
		namespace tools = uam::uam_control_svn_mirror;
		Fixture f;
		const MirrorChat first = MakeMirrorChat(f, "first", "uam/first"), second = MakeMirrorChat(f, "second", "uam/second");
		ChatCommit(f, first.worktree, {{"first.txt", "1\n"}}, "First");
		ChatCommit(f, second.worktree, {{"second.txt", "2\n"}}, "Second");
		uam::SvnGitPublishRequest request;
		request.approval = {uam::SvnGitMirrorRequester::Person};
		Check(uam::PublishSvnGitMirrorChat(f.Scope(), first.repository, "first", first.branch, Shown(f, first), "trunk", request, f.runner).ok, "the first chat publishes");
		const auto behind = uam::ReadSvnGitMirrorChatState(f.Scope(), second.repository, second.branch, f.runner);
		Check(behind.ok && behind.rebase_required, "the second chat is behind");
		// Its own svn/trunk is still the old one, so a rebase alone does nothing; the preview says to pull first.
		f.Git({"rebase", "-q", "svn/trunk"}, second.worktree);
		Check(uam::ReadSvnGitMirrorChatState(f.Scope(), second.repository, second.branch, f.runner).rebase_required, "a rebase alone does not help");
		g_tool_runner = f.runner;
		ChatSession chat;
		chat.id = "second";
		chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		chat.workspace_worktree_directory = second.worktree.string();
		chat.workspace_source_directory = f.checkout.string();
		chat.workspace_directory = f.checkout.string();
		chat.workspace_branch_name = second.branch;
		const auto preview = tools::MakeWork("svn_publish_preview", f.data, chat, nlohmann::json::object(), {}, nlohmann::json())({});
		g_tool_runner = nullptr;
		const std::string note = preview.ok ? preview.result.value("note", std::string{}) : preview.error;
		Check(note.find("svn_pull") != std::string::npos && note.find("svn_pull") < note.find("rebase onto svn/trunk"), "the preview says to pull, then rebase: " + note);
		const auto pulled = uam::PullSvnGitMirrorChat(f.Scope(), second.repository, second.branch, f.runner);
		Check(pulled.ok && pulled.imported.empty(), "the pull has nothing new to import: " + pulled.error);
		f.Git({"rebase", "-q", "svn/trunk"}, second.worktree);
		const auto published = uam::PublishSvnGitMirrorChat(f.Scope(), second.repository, "second", second.branch, Shown(f, second), "trunk", request, f.runner);
		Check(published.ok && published.published.size() == 1 && f.Youngest() == 4, "and then the chat publishes: " + published.error);
		std::cout << "PASS: ChatPullsBeforeItRebasesAfterAnotherChatPublished\n";
	}

	void PublishReplacesALinkWithAFolderInTwoCommits()
	{
		Fixture f;
		f.BobCommit([&]()
		{
			fs::create_symlink("src", f.other / "dep");
			WriteAll(f.other / ".gitignore", "*.made\n");
			f.Svn({"add", "--", "dep@", ".gitignore@"}, f.other, "bob");
		}, "Link");
		f.Svn({"update", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/link");
		ChatCommit(f, chat, {}, "Remove the link", {"dep"});
		ChatCommit(f, chat, {{"dep/f.txt", "f\n"}, {"dep/main.c", "own main\n"}}, "Add the folder");
		ChatCommit(f, chat, {{"dep/f.txt", "f2\n"}}, "Edit in the folder");
		// SVN does not know a committed .gitignore, so a file forced past it is not one SVN ignores.
		WriteAll(chat / "forced.made", "made\n");
		f.Git({"add", "-f", "--", "forced.made"}, chat);
		f.Git({"commit", "-q", "-m", "Force a file"}, chat);
		const auto published = Publish(f, "chat/link");
		Check(published.ok && published.published.size() == 4 && SvnStored(f, "trunk/dep/f.txt") == "f2\n" && SvnStored(f, "trunk/dep/main.c") == "own main\n" && SvnStored(f, "trunk/forced.made") == "made\n", "the branch publishes as a whole: " + published.error + " [" + published.diagnostic + "]");
		Check(SvnStored(f, "trunk/src/main.c") == "int main() { return 0; }\n", "and what the link pointed to is untouched");
		std::cout << "PASS: PublishReplacesALinkWithAFolderInTwoCommits\n";
	}

	void PublishTakesTheExecutableBitFromGitNotAutoProps()
	{
		Fixture f;
		WriteAll(f.config / "config", ReadAll(f.config / "config") + "enable-auto-props = yes\n[auto-props]\n*.sh = svn:executable;team:script=yes\n");
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/scripts");
		ChatCommit(f, chat, {{"plain@1.sh", "echo plain\n"}}, "Plain script");
		WriteAll(chat / "tool.sh", "echo tool\n");
		fs::permissions(chat / "tool.sh", fs::perms::owner_exec, fs::perm_options::add);
		ChatCommit(f, chat, {}, "Executable script");
		const auto published = Publish(f, "chat/scripts");
		Check(published.ok && published.published.size() == 2, "both commits publish: " + published.error);
		Check(SvnProperty(f, "svn:executable", "trunk/plain@1.sh").empty() && SvnProperty(f, "team:script", "trunk/plain@1.sh") == "yes" && SvnProperty(f, "svn:executable", "trunk/tool.sh") == "*", "executable as committed, with the other auto-props");
		std::cout << "PASS: PublishTakesTheExecutableBitFromGitNotAutoProps\n";
	}

	/// As on Windows: the mirror's checkout shows every file as executable, and Git there does not look at the disk's mode.
	void ShowEveryFileAsExecutable(Fixture& f)
	{
		f.intercept = [&f](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			if (command.git || (command.args.front() != "checkout" && command.args.front() != "update")) return std::nullopt;
			std::vector<std::string> argv{"svn"};
			argv.insert(argv.end(), command.args.begin(), command.args.end());
			const Run run = Execute(argv, command.directory, SvnEnv());
			for (const auto& home : fs::directory_iterator(f.data / "svn-mirrors"))
			{
				f.Git({"--git-dir=" + (home.path() / "mirror.git").string(), "config", "core.fileMode", "false"});
				for (fs::recursive_directory_iterator file(home.path() / "bridges"), end; file != end; ++file)
				{
					if (file->path().filename() == ".svn") file.disable_recursion_pending();
					else if (file->is_regular_file() && !file->is_symlink()) fs::permissions(file->path(), fs::perms::all);
				}
			}
			return std::pair<bool, std::string>{run.ok, run.ok ? run.out : run.err};
		};
	}

	void MirrorTakesTheExecutableBitFromSvn()
	{
		Fixture f;
		ShowEveryFileAsExecutable(f);
		const auto mirror = Open(f);
		const auto executables = [&](const std::string& commit)
		{
			std::string found;
			for (const auto& line : Lines(f.MirrorGit(mirror, {"ls-tree", "-r", commit})))
				if (line.starts_with("100755")) found += line.substr(line.find('\t') + 1) + ";";
			return found;
		};
		Check(executables(mirror.start_commit) == "run.sh;", "only svn:executable makes a file executable: " + executables(mirror.start_commit));
		f.BobCommit([&]() { WriteAll(f.other / "bob.txt", "bob\n"); f.Svn({"add", "--", "bob.txt@"}, f.other, "bob"); f.Svn({"propdel", "svn:executable", "--", "run.sh@"}, f.other, "bob"); f.Svn({"propset", "svn:executable", "*", "--", "README.txt@"}, f.other, "bob"); }, "Modes");
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && executables(pulled.upstream_ref) == "README.txt;", "and so in a pulled revision: " + pulled.error + executables(pulled.upstream_ref));
		const fs::path chat = f.ChatWorktree(mirror, "chat/modes", pulled.upstream_ref);
		ChatCommit(f, chat, {{"agent.txt", "new\n"}, {"src/main.c", "int main() { return 1; }\n"}}, "New and changed file");
		f.Git({"mv", "id.txt", "renamed.txt"}, chat);
		ChatCommit(f, chat, {}, "Renamed file");
		const auto published = Publish(f, "chat/modes");
		Check(published.ok && published.published.size() == 2 && Trimmed(f.MirrorGit(mirror, {"rev-parse", mirror.upstream_ref})) == Trimmed(f.Git({"rev-parse", "HEAD"}, chat)), "SVN holds what the chat committed: " + published.error);
		Check(SvnProperty(f, "svn:executable", "trunk/renamed.txt").empty() && SvnProperty(f, "svn:executable", "trunk/agent.txt").empty(), "and nothing became executable there");
		std::cout << "PASS: MirrorTakesTheExecutableBitFromSvn\n";
	}

	void MirrorCorrectsExecutableBitsOfAnEarlierUam()
	{
		Fixture f;
		ShowEveryFileAsExecutable(f);
		const auto mirror = Open(f);
		// As an earlier UAM left it on Windows: every file executable, and no note that the path was checked.
		const fs::path home = mirror.git_dir.parent_path(), index = f.root / "wrong-index";
		std::vector<std::string> modes{"env", "GIT_INDEX_FILE=" + index.string(), "git", "--git-dir=" + mirror.git_dir.string(), "update-index", "--add"};
		for (const auto& name : TreeFiles(f, mirror, mirror.start_commit)) modes.insert(modes.end(), {"--cacheinfo", "100755," + Trimmed(f.MirrorGit(mirror, {"rev-parse", mirror.start_commit + ":" + name})) + "," + name});
		Check(Execute(modes, f.root, kGitEnvironment).ok, "stage the wrong modes");
		const std::string tree = Trimmed(Execute({"env", "GIT_INDEX_FILE=" + index.string(), "git", "--git-dir=" + mirror.git_dir.string(), "write-tree"}, f.root, kGitEnvironment).out);
		const std::string wrong = Trimmed(f.MirrorGit(mirror, {"commit-tree", tree, "-m", "r2 with wrong modes"}));
		std::string records = ReadAll(home / "revmap.jsonl");
		records.replace(records.rfind(mirror.start_commit), mirror.start_commit.size(), wrong);
		WriteAll(home / "revmap.jsonl", records);
		f.MirrorGit(mirror, {"update-ref", mirror.upstream_ref, wrong});
		auto state = nlohmann::json::parse(ReadAll(home / "state.json"));
		state["paths"]["trunk"].erase("modes_checked");
		WriteAll(home / "state.json", state.dump());
		const fs::path chat = f.ChatWorktree(mirror, "chat/before", wrong);
		ChatCommit(f, chat, {{"agent.txt", "new\n"}, {"README.txt", "hello\nedited\n"}}, "Made before the update");
		const auto refused = Publish(f, "chat/before");
		Check(!refused.ok && refused.error.find("rebase it onto the pulled revisions first") != std::string::npos && f.Youngest() == 2, "nothing is written until the chat has the corrected files: " + refused.error);
		Check(Trimmed(f.MirrorGit(mirror, {"rev-parse", mirror.upstream_ref + "~1"})) == wrong && f.MirrorGit(mirror, {"diff", mirror.start_commit, mirror.upstream_ref}).empty(), "one correcting commit on top, with SVN's modes");
		f.Git({"rebase", "-q", mirror.upstream_ref}, chat);
		const std::size_t lines = f.RevisionMapLines(mirror);
		const auto published = Publish(f, "chat/before");
		Check(published.ok && published.published.size() == 1 && f.RevisionMapLines(mirror) == lines + 1, "then the chat publishes, and the mirror is corrected only once: " + published.error);
		std::cout << "PASS: MirrorCorrectsExecutableBitsOfAnEarlierUam\n";
	}

	void PublishCommitsOnlyWhatTheGitCommitChanged()
	{
		Fixture f;
		// Text that looks like an expanded keyword, stored as it is: only server-side tools leave a file like this.
		const auto store = [&](const std::string& text)
		{
			WriteAll(f.root / "literal", text);
			const Run put = Execute({"svnmucc", "--non-interactive", "--config-dir", f.config.string(), "-m", "Import", "put", (f.root / "literal").string(), f.url + "/trunk/k.c", "propset", "svn:keywords", "Id", f.url + "/trunk/k.c"}, f.root, SvnEnv());
			Check(put.ok, "svnmucc: " + put.err);
		};
		const std::string literal = "$Id: from cvs 1.2 joe $\ntext\n";
		store(literal); // r3
		f.Svn({"update", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/one");
		ChatCommit(f, chat, {{"q.txt", "q\n"}, {"new/deep/n.txt", "n\n"}}, "Only q", {"lib[1]/x.txt"});
		auto published = Publish(f, "chat/one");
		Check(published.ok && published.published.size() == 1 && SvnStored(f, "trunk/k.c") == literal, "the other file keeps its text: " + published.error);
		const std::string log = f.Svn({"log", "-q", "-v", "-r", "4", "--", f.url});
		Check(log.find("k.c") == std::string::npos && log.find("A /trunk/new/deep/n.txt") != std::string::npos && log.find("D /trunk/lib[1]") != std::string::npos && log.find("A /trunk/q.txt") != std::string::npos, "one revision with exactly the commit's changes: " + log);
		// The file svn calls modified never keeps the private checkout from being reset or updated either.
		WriteAll(chat / "build", "forced\n");
		f.Git({"add", "-f", "--", "build"}, chat);
		f.Git({"commit", "-q", "-m", "Conflicts"}, chat);
		f.intercept = [&](const uam::SvnGitMirrorCommand& command) -> std::optional<std::pair<bool, std::string>>
		{
			// Past Git's copy of the ignore rules, so that SVN's own check refuses it in the private checkout.
			if (!command.git || std::find(command.args.begin(), command.args.end(), "check-ignore") == command.args.end()) return std::nullopt;
			return std::pair<bool, std::string>{false, ""};
		};
		auto refused = Publish(f, "chat/one");
		f.intercept = nullptr;
		Check(!refused.ok && refused.error == "build is ignored by SVN and would not be published; remove it from the branch." && !fs::exists(mirror.git_dir.parent_path() / "publish-journal.json"), "a refused publish is undone: " + refused.error);
		f.Git({"reset", "-q", "--hard", "HEAD~1"}, chat);
		store("$Id: from cvs 1.3 ann $\nnew text\n"); // r5
		const auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && Show(f, pulled, pulled.upstream_ref + ":k.c") == "$Id: from cvs 1.3 ann $\nnew text\n", "a pull takes its new text: " + pulled.error);
		f.Git({"rebase", "-q", mirror.upstream_ref}, chat);
		ChatCommit(f, chat, {{"k.c", "$Id$\nedited\n"}}, "Edit it");
		published = Publish(f, "chat/one");
		Check(published.ok && published.published.size() == 1 && SvnStored(f, "trunk/k.c") == "$Id$\nedited\n", "and an edit of it publishes: " + published.error);
		std::cout << "PASS: PublishCommitsOnlyWhatTheGitCommitChanged\n";
	}

	void PublishFollowsRenamesOnlyWhereTheyReallyWent()
	{
		Fixture f;
		const std::string externals = "ext " + f.url + "/branches";
		f.BobCommit([&]()
		{
			for (const std::string& name : {std::string("a"), std::string("b"), std::string("c"), std::string("d")}) WriteAll(f.other / "vendor" / (name + ".txt"), name + name + name + "\nown text of " + name + "\n");
			WriteAll(f.other / "old.lock", "");
			WriteAll(f.other / "rules" / "first.txt", "first\r\n");
			WriteAll(f.other / "raw.bin", std::string("\0\1\2\3\0", 5));
			f.Svn({"add", "--", "vendor@", "old.lock@", "rules@", "raw.bin@"}, f.other, "bob");
			f.Svn({"propdel", "svn:mime-type", "--", "raw.bin@"}, f.other, "bob");
			f.Svn({"propset", "svn:externals", externals, "--", "vendor@"}, f.other, "bob");
			f.Svn({"propset", "svn:mime-type", "image/png", "--", "old.lock@"}, f.other, "bob");
			f.Svn({"propset", "svn:auto-props", "*.txt = svn:eol-style=CRLF", "--", "rules@"}, f.other, "bob");
		}, "Folders");
		f.Svn({"update", "--ignore-externals", "--", ".@"}, f.checkout);
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/moves");
		fs::create_directories(chat / "notes");
		f.Git({"mv", "vendor/a.txt", "notes/a.txt"}, chat);
		f.Git({"mv", "raw.bin", "data.bin"}, chat);
		ChatCommit(f, chat, {{"pkg/__init__.py", ""}}, "Drop vendor, keep a note", {"vendor/b.txt", "vendor/c.txt", "vendor/d.txt", "old.lock"});
		f.Git({"mv", "rules", "guide"}, chat);
		ChatCommit(f, chat, {{"guide/second.txt", "second\r\n"}}, "Rename rules and add to it");
		const auto published = Publish(f, "chat/moves");
		Check(published.ok && published.published.size() == 2, "publish: " + published.error + " [" + published.diagnostic + "]");
		Check(SvnProperty(f, "svn:externals", "trunk/notes").empty(), "one file out of four does not take the folder's properties along");
		Check(SvnProperty(f, "svn:mime-type", "trunk/pkg/__init__.py").empty(), "an unrelated empty file is not a rename");
		Check(SvnProperty(f, "svn:mime-type", "trunk/data.bin").empty(), "a renamed binary file gets no media type it did not have");
		Check(!SvnProperty(f, "svn:auto-props", "trunk/guide").empty() && SvnProperty(f, "svn:eol-style", "trunk/guide/second.txt") == "CRLF" && SvnProperty(f, "svn:eol-style", "trunk/guide/first.txt").empty(), "a new file gets the renamed folder's auto-props at once");
		ChatCommit(f, chat, {{"guide/third.txt", "third\n"}}, "Unix endings");
		f.Git({"mv", "guide", "manual"}, chat);
		ChatCommit(f, chat, {}, "Rename again");
		ChatCommit(f, chat, {{"manual/fourth.txt", "fourth\n"}}, "More");
		f.Git({"rm", "-q", "--", "manual/third.txt"}, chat);
		f.Git({"commit", "-q", "-m", "Third gone"}, chat);
		auto refused = Publish(f, "chat/moves");
		Check(!refused.ok && refused.error.starts_with("guide/third.txt has Unix line endings") && f.Youngest() == 5, "refused before anything is written: " + refused.error);
		f.Git({"reset", "-q", "--hard", "HEAD~4"}, chat);
		f.Git({"mv", "guide", "manual"}, chat);
		ChatCommit(f, chat, {}, "Rename again");
		ChatCommit(f, chat, {{"manual/fourth.txt", "fourth\n"}}, "More");
		refused = Publish(f, "chat/moves");
		Check(!refused.ok && refused.error.starts_with("manual/fourth.txt has Unix line endings") && f.Youngest() == 5, "also in a folder the branch renamed: " + refused.error);
		std::cout << "PASS: PublishFollowsRenamesOnlyWhereTheyReallyWent\n";
	}

	void PublishTakesAnyNameInShortAndLongLists()
	{
		Fixture f;
		const std::vector<std::string> names{" lead.txt", "-dash.txt", "icon@2x.txt", "\xC3\xBC mlaut.txt"};
		const auto mirror = Open(f);
		const fs::path chat = f.ChatWorktree(mirror, "chat/names");
		std::vector<std::pair<std::string, std::string>> files, edited;
		for (const auto& name : names) files.emplace_back(name, "one\n");
		ChatCommit(f, chat, files, "Short list");
		// More than fits on a Windows command line, so svn gets the names from a file.
		for (int index = 0; index < 200; ++index) files.emplace_back("many/" + std::string(90, 'n') + std::to_string(index), "new\n");
		for (auto& [name, text] : files)
			if (text == "one\n") text = "two\n";
		ChatCommit(f, chat, files, "Long list");
		for (const auto& name : names) edited.emplace_back(name, "three\n");
		ChatCommit(f, chat, edited, "Edit");
		const auto published = Publish(f, "chat/names");
		Check(published.ok && published.published.size() == 3, "publish: " + published.error + " [" + published.diagnostic + "]");
		Check(std::any_of(f.log.begin(), f.log.end(), [](const std::string& line) { return line.starts_with("svn commit ") && line.find("--targets") != std::string::npos; }), "the long list goes through a file");
		Check(SvnFilesAt(f, "trunk", 5) == TreeFiles(f, mirror, "chat/names") && SvnStored(f, "trunk/ lead.txt") == "three\n", "every name reached SVN");
		std::cout << "PASS: PublishTakesAnyNameInShortAndLongLists\n";
	}

	void MirrorFollowsAKeywordTextFileThatIsDeletedOrNotThereYet()
	{
		Fixture f;
		// A file whose stored text looks expanded, which svn calls modified in the private checkout.
		WriteAll(f.root / "literal", "$Id: from cvs 1.2 joe $\ntext\n");
		const auto server = [&](std::vector<std::string> steps)
		{
			std::vector<std::string> argv{"svnmucc", "--non-interactive", "--config-dir", f.config.string(), "-m", "Server side"};
			argv.insert(argv.end(), steps.begin(), steps.end());
			const Run run = Execute(argv, f.root, SvnEnv());
			Check(run.ok, "svnmucc: " + run.err);
		};
		const std::string file = f.url + "/trunk/k.c";
		server({"put", (f.root / "literal").string(), file, "propset", "svn:keywords", "Id", file}); // r3
		const auto mirror = uam::OpenSvnGitMirror({f.data, f.checkout, f.config}, f.runner); // the person is still at r2
		Check(mirror.ok, "open: " + mirror.error);
		auto pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && Show(f, pulled, pulled.upstream_ref + ":k.c") == ReadAll(f.root / "literal"), "pull r3: " + pulled.error);
		// A chat from a newer checkout makes the mirror; one from the older revision then needs the file gone for a moment.
		Fixture g;
		WriteAll(g.root / "literal", ReadAll(f.root / "literal"));
		const std::string other = g.url + "/trunk/k.c";
		Check(Execute({"svnmucc", "--non-interactive", "--config-dir", g.config.string(), "-m", "Server side", "put", (g.root / "literal").string(), other, "propset", "svn:keywords", "Id", other}, g.root, SvnEnv()).ok, "svnmucc");
		g.Svn({"update", "--", ".@"}, g.other, "bob");
		Check(uam::OpenSvnGitMirror({g.data, g.other, g.config}, g.runner).ok, "open at r3");
		const auto older = uam::OpenSvnGitMirror(g.Scope(), g.runner);
		Check(older.ok && TreeFiles(g, older, older.start_commit) == SvnFiles(g, 2), "open at r2 afterwards: " + older.error + " [" + older.diagnostic + "]");
		// Deleted, and made again with other text.
		server({"rm", file}); // r4
		pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && TreeFiles(f, pulled, pulled.upstream_ref) == SvnFiles(f, 4), "the deletion is pulled: " + pulled.error + " [" + pulled.diagnostic + "]");
		WriteAll(f.root / "literal", "$Id: from cvs 2.0 ann $\nagain\n");
		server({"put", (f.root / "literal").string(), file, "propset", "svn:keywords", "Id", file}); // r5
		pulled = uam::PullSvnGitMirror(f.Scope(), f.runner);
		Check(pulled.ok && Show(f, pulled, pulled.upstream_ref + ":k.c") == ReadAll(f.root / "literal"), "and so is its new text: " + pulled.error);
		std::cout << "PASS: MirrorFollowsAKeywordTextFileThatIsDeletedOrNotThereYet\n";
	}

	void APullThatStoppedAtItsLastStepsIsFinishedByTheNext()
	{
		TwoPaths t;
		const std::string tip = Trimmed(t.f.MirrorGit(t.trunk, {"rev-parse", "chat/x"}));
		Check(t.PublishX().ok, "publish");
		// As a Pull leaves it that recorded the revision and stopped before it settled the waiting publish.
		WriteAll(t.journal, nlohmann::json{{"path", "branches/x"}, {"branch", "chat/x"}, {"commit", tip}, {"parent", t.branch.start_commit}, {"base_rev", 3}, {"rev", 4}, {"state", "awaiting-pull"}}.dump());
		Check(!t.PublishX().ok, "it still waits");
		const auto pulled = uam::PullSvnGitMirror(t.branch_scope, t.f.runner);
		Check(pulled.ok && !fs::exists(t.journal) && t.PublishX().ok, "the next pull settles it though nothing is new: " + pulled.error);
		std::cout << "PASS: APullThatStoppedAtItsLastStepsIsFinishedByTheNext\n";
	}
#endif
}

int main(int argc, char** argv)
{
	const std::string only = argc > 1 ? argv[1] : "";
	try
	{
		IgnorePatternTranslation();
		ActivityWatchStopsAnIdleOrCanceledCommand();
#ifdef _WIN32
		std::cout << "SKIP: the real-SVN mirror cases are POSIX only; Windows is a later slice\n";
		return 0;
#else
		const bool tools = Available("svn") && Available("svnadmin") && Available("svnlook") && Available("svnmucc") && Available("git");
		if (!tools)
		{
			const char* require = std::getenv("UAM_REQUIRE_SVN");
			if (require != nullptr && std::string(require) == "1")
			{
				std::cerr << "FAIL: UAM_REQUIRE_SVN=1 but svn, svnadmin, svnlook, svnmucc or git is not installed\n";
				return 1;
			}
			std::cout << "SKIP: svn, svnadmin, svnlook, svnmucc or git is not installed\n";
			return 77;
		}
		const std::vector<std::pair<std::string, void (*)()>> cases{
		    {"MirrorCreateSkipsSvnIgnored", MirrorCreateSkipsSvnIgnored},
		    {"MirrorPullIsOneWayAndKeepsChatBranches", MirrorPullIsOneWayAndKeepsChatBranches},
		    {"MirrorPullWhileChatRuns", MirrorPullWhileChatRuns},
		    {"MirrorRepairsAStopAndRefusesARefMovedOutsideUam", MirrorRepairsAStopAndRefusesARefMovedOutsideUam},
		    {"MirrorSecondWorkspaceStartsAtItsOwnRevision", MirrorSecondWorkspaceStartsAtItsOwnRevision},
		    {"MirrorHoldsPathsInsideEachOther", MirrorHoldsPathsInsideEachOther},
		    {"MirrorPullRetriesAnInterruptedUpdate", MirrorPullRetriesAnInterruptedUpdate},
		    {"MirrorPullKeepsNonAsciiNames", MirrorPullKeepsNonAsciiNames},
		    {"MirrorStagesBytesAsSvnHoldsThem", MirrorStagesBytesAsSvnHoldsThem},
		    {"MirrorRecordsSurviveATornLineAndALostState", MirrorRecordsSurviveATornLineAndALostState},
		    {"MirrorWaitsForAnotherInstance", MirrorWaitsForAnotherInstance},
		    {"MirrorRemovesGitLocksAnEndedProcessLeft", MirrorRemovesGitLocksAnEndedProcessLeft},
		    {"MirrorLeavesOutGitsOwnPaths", MirrorLeavesOutGitsOwnPaths},
		    {"MirrorStuckOnAGitPathGoesOn", MirrorStuckOnAGitPathGoesOn},
		    {"MirrorPullFollowsAPathThatWasMadeAgain", MirrorPullFollowsAPathThatWasMadeAgain},
		    {"MirrorCorrectsFilesOfAPathThatWasMadeAgain", MirrorCorrectsFilesOfAPathThatWasMadeAgain},
		    {"RecoveryFindsACommitBeforeARenameAwayAndBack", RecoveryFindsACommitBeforeARenameAwayAndBack},
		    {"MirrorAttachResumesAnInterruptedCheckout", MirrorAttachResumesAnInterruptedCheckout},
		    {"PublishOneRevisionPerCommitInOrder", PublishOneRevisionPerCommitInOrder},
		    {"PublishStopsWhenSvnAhead", PublishStopsWhenSvnAhead},
		    {"PublishConflictKeepsGitCommits", PublishConflictKeepsGitCommits},
		    {"PublishNewBranchUsesSvnCopy", PublishNewBranchUsesSvnCopy},
		    {"PublishAlwaysAsksBelowYolo", PublishAlwaysAsksBelowYolo},
		    {"PublishRecoversAfterAStop", PublishRecoversAfterAStop},
		    {"PublishNeverReachesThroughALinkOverAnSvnFolder", PublishNeverReachesThroughALinkOverAnSvnFolder},
		    {"MirrorRecoversABridgeLeftWithALinkOverAFolder", MirrorRecoversABridgeLeftWithALinkOverAFolder},
		    {"MirrorReplacesABridgeSvnCannotRead", MirrorReplacesABridgeSvnCannotRead},
		    {"PublishStopsBetweenCommits", PublishStopsBetweenCommits},
		    {"PublishFallsBackWhenAHookRefusesRevisionProperties", PublishFallsBackWhenAHookRefusesRevisionProperties},
		    {"PublishRefusesWhatSvnWouldRewrite", PublishRefusesWhatSvnWouldRewrite},
		    {"PublishConfirmsACommitWhoseReplyWasLost", PublishConfirmsACommitWhoseReplyWasLost},
		    {"PublishRefusesWhatAutoPropsWouldRewrite", PublishRefusesWhatAutoPropsWouldRewrite},
		    {"MirrorChatWorksInItsOwnCloneAndPublishesWhatWasShown", MirrorChatWorksInItsOwnCloneAndPublishesWhatWasShown},
		    {"AgentPublishCardListsEveryCommitAndPublishesOnlyThatList", AgentPublishCardListsEveryCommitAndPublishesOnlyThatList},
		    {"ChatStaysOnItsSvnPathAfterTheCheckoutIsSwitched", ChatStaysOnItsSvnPathAfterTheCheckoutIsSwitched},
		    {"PublishTellsUpperAndLowerCaseApartInIgnoredNames", PublishTellsUpperAndLowerCaseApartInIgnoredNames},
		    {"MirrorNeverReachesThroughALinkOverADeletedFolder", MirrorNeverReachesThroughALinkOverADeletedFolder},
		    {"MirrorStillNamesALeftOutPathAfterAFailedPull", MirrorStillNamesALeftOutPathAfterAFailedPull},
		    {"NewChatStartsWhileSvnCannotBeReached", NewChatStartsWhileSvnCannotBeReached},
		    {"InterruptedPublishOnADeletedPathDoesNotBlockTheMirror", InterruptedPublishOnADeletedPathDoesNotBlockTheMirror},
		    {"MirrorWaitsForAPublishThatIsStillRunning", MirrorWaitsForAPublishThatIsStillRunning},
		    {"ChatPullClearsALockItsOwnFetchLeft", ChatPullClearsALockItsOwnFetchLeft},
		    {"BranchedChatPullsAndPublishesLikeItsParent", BranchedChatPullsAndPublishesLikeItsParent},
		    {"PublishShowsEachCommitExactlyAsItWillBePublished", PublishShowsEachCommitExactlyAsItWillBePublished},
		    {"PublishPublishesOnlyTheShownListOntoTheShownPath", PublishPublishesOnlyTheShownListOntoTheShownPath},
		    {"AgentCardRefusesWhatItCannotShowAndCapsLongNames", AgentCardRefusesWhatItCannotShowAndCapsLongNames},
		    {"MirrorChatFromANewerCheckoutMustRebaseFirst", MirrorChatFromANewerCheckoutMustRebaseFirst},
		    {"MirrorStopsWhenTheCallerCancels", MirrorStopsWhenTheCallerCancels},
		    {"MirrorKeepsLiteralKeywordText", MirrorKeepsLiteralKeywordText},
		    {"MirrorTakesKeywordFilesSvnKeepsReadOnly", MirrorTakesKeywordFilesSvnKeepsReadOnly},
		    {"MirrorWorksWithoutAccessToTheRepositoryRoot", MirrorWorksWithoutAccessToTheRepositoryRoot},
		    {"PublishSendsTheCommitsExactBytesWhateverGitattributesSay", PublishSendsTheCommitsExactBytesWhateverGitattributesSay},
		    {"ADeletedBranchNeverHoldsUpOtherPaths", ADeletedBranchNeverHoldsUpOtherPaths},
		    {"PublishKeepsThePropertiesOfRenamedPaths", PublishKeepsThePropertiesOfRenamedPaths},
		    {"ChatPullsBeforeItRebasesAfterAnotherChatPublished", ChatPullsBeforeItRebasesAfterAnotherChatPublished},
		    {"PublishReplacesALinkWithAFolderInTwoCommits", PublishReplacesALinkWithAFolderInTwoCommits},
		    {"PublishTakesTheExecutableBitFromGitNotAutoProps", PublishTakesTheExecutableBitFromGitNotAutoProps},
		    {"MirrorTakesTheExecutableBitFromSvn", MirrorTakesTheExecutableBitFromSvn},
		    {"MirrorCorrectsExecutableBitsOfAnEarlierUam", MirrorCorrectsExecutableBitsOfAnEarlierUam},
		    {"PublishCommitsOnlyWhatTheGitCommitChanged", PublishCommitsOnlyWhatTheGitCommitChanged},
		    {"PublishFollowsRenamesOnlyWhereTheyReallyWent", PublishFollowsRenamesOnlyWhereTheyReallyWent},
		    {"PublishTakesAnyNameInShortAndLongLists", PublishTakesAnyNameInShortAndLongLists},
		    {"MirrorFollowsAKeywordTextFileThatIsDeletedOrNotThereYet", MirrorFollowsAKeywordTextFileThatIsDeletedOrNotThereYet},
		    {"APullThatStoppedAtItsLastStepsIsFinishedByTheNext", APullThatStoppedAtItsLastStepsIsFinishedByTheNext},
		    {"PublishLeavesLiteralKeywordTextAlone", PublishLeavesLiteralKeywordTextAlone},
		    {"MirrorKeepsEachPathsOwnIgnoreRules", MirrorKeepsEachPathsOwnIgnoreRules},
		    {"MirrorKeepsSpacesInIgnorePatterns", MirrorKeepsSpacesInIgnorePatterns},
		    {"MirrorShowsNewFilesInVersionedFoldersARuleMatches", MirrorShowsNewFilesInVersionedFoldersARuleMatches},
		    {"MirrorAppliesIgnoreRulesOfAStoppedPull", MirrorAppliesIgnoreRulesOfAStoppedPull},
		    {"MirrorHandlesUnusualFileNames", MirrorHandlesUnusualFileNames},
		    {"PublishRefusesWhenSvnWouldRecordOtherChanges", PublishRefusesWhenSvnWouldRecordOtherChanges},
		    {"PublishIgnoresGitignoreFiles", PublishIgnoresGitignoreFiles},
		    {"MirrorNamesTheUpstreamAsGitHasIt", MirrorNamesTheUpstreamAsGitHasIt},
		};
		for (const auto& [name, run] : cases)
			if (only.empty() || only == name) run();
		return 0;
#endif
	}
	catch (const std::exception& error)
	{
		std::cerr << "FAIL: " << error.what() << "\n";
		return 1;
	}
}
