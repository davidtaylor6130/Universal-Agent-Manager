// SVN through a Git mirror that UAM owns (#521): disposable file:// repositories, real svn and git, never the person's
// SVN configuration (a private --config-dir) or Git configuration (GIT_CONFIG_GLOBAL/NOSYSTEM). The real-SVN cases need
// POSIX; Windows is a later slice (D14), so they report Skipped there. Without svn, svnadmin or git they report Skipped
// (77), and fail under UAM_REQUIRE_SVN=1.
#include "app/svn_git_mirror_service.h"
#include "common/paths/path_utils.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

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
		Check(uam::SvnIgnorePatternToGitExclude("", "#x", false) == "/\\#x" && uam::SvnIgnorePatternToGitExclude("", "!x", true) == "\\!x", "Git comment and negation characters are escaped");
		Check(uam::SvnPathToGitRef("refs/uam-svn/upstream", "branches/chat branchy 1.0") == "refs/uam-svn/upstream/branches/chat%20branchy%201%2E0", "ref segments are percent-encoded");
		Check(uam::SvnPathToGitRef("refs/uam-svn/upstream", "trunk") == "refs/uam-svn/upstream/trunk", "plain names stay readable");
		Check(uam::SvnGitMirrorDirectory("/d", "HTTPS://Svn.Example/Repo", "u") == uam::SvnGitMirrorDirectory("/d", "https://svn.example/Repo", "u"), "scheme and host ignore case");
		Check(uam::SvnGitMirrorDirectory("/d", "https://svn.example/Repo", "u") != uam::SvnGitMirrorDirectory("/d", "https://svn.example/repo", "u"), "the path keeps its case");
		Check(uam::SvnGitMirrorDirectory("/d", "https://a/r", "u") != uam::SvnGitMirrorDirectory("/d", "https://b/r", "u"), "svnsync copies share a UUID but not a URL");
		std::cout << "PASS: ignore-rule translation, ref encoding and mirror keys\n";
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
			Svn({"mkdir", "-m", "layout", url + "/trunk", url + "/branches"});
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
				else environment.emplace_back("LC_ALL", "C");
				std::string line;
				for (const auto& arg : argv) line += arg + " ";
				log.push_back(line);
				const Run run = Execute(argv, command.directory, environment);
				output = run.out;
				if (!run.ok) std::cerr << "  (mirror command failed: " << line << "\n   " << run.err << ")\n";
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
			const Run run = Execute(argv, directory.empty() ? root : directory, {{"LC_ALL", "C"}});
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
		fs::path ChatWorktree(const uam::SvnGitMirrorResult& mirror, const std::string& branch)
		{
			const fs::path worktree = root / ("chat " + branch);
			MirrorGit(mirror, {"worktree", "add", "-q", "-b", branch, worktree.string(), mirror.start_commit});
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
		Check(mirror.ok, "open the mirror: " + mirror.error);
		return mirror;
	}

	/// The tree's files as `git ls-tree` names them.
	std::set<std::string> TreeFiles(Fixture& f, const uam::SvnGitMirrorResult& mirror, const std::string& commit)
	{
		return Lines(f.MirrorGit(mirror, {"-c", "core.quotePath=false", "ls-tree", "-r", "--name-only", commit}));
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
		const std::string message = f.MirrorGit(mirror, {"log", "-1", "--format=%an <%ae>%n%B", mirror.start_commit});
		Check(message.starts_with("david <david@") && message.find("Initial content") != std::string::npos && message.find("UAM-SVN-Revision: 2\nUAM-SVN-Path: trunk") != std::string::npos, "authored as the SVN user with the revision trailers: " + message);

		// Git's copy of the rules agrees with SVN on the same probe paths, in a chat worktree and in the person's checkout.
		const fs::path chat = f.ChatWorktree(mirror, "chat/one");
		const std::vector<std::string> probes{"build/out.bin", "a.tmp", "src/a.tmp", "src/x.gen", "x.o", "src/y.o", "notes.txt", "lib[1]/z.tmp", "lib1/z.txt", "src/y.swp", "y.gen"};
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
		Check(pulled.ok, "pull: " + pulled.error);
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
#endif
}

int main(int argc, char** argv)
{
	const std::string only = argc > 1 ? argv[1] : "";
	try
	{
		IgnorePatternTranslation();
#ifdef _WIN32
		std::cout << "SKIP: the real-SVN mirror cases are POSIX only; Windows is a later slice\n";
		return 0;
#else
		const bool tools = Available("svn") && Available("svnadmin") && Available("svnlook") && Available("git");
		if (!tools)
		{
			const char* require = std::getenv("UAM_REQUIRE_SVN");
			if (require != nullptr && std::string(require) == "1")
			{
				std::cerr << "FAIL: UAM_REQUIRE_SVN=1 but svn, svnadmin, svnlook or git is not installed\n";
				return 1;
			}
			std::cout << "SKIP: svn, svnadmin, svnlook or git is not installed\n";
			return 77;
		}
		const std::vector<std::pair<std::string, void (*)()>> cases{
		    {"MirrorCreateSkipsSvnIgnored", MirrorCreateSkipsSvnIgnored},
		    {"MirrorPullIsOneWayAndKeepsChatBranches", MirrorPullIsOneWayAndKeepsChatBranches},
		    {"MirrorPullWhileChatRuns", MirrorPullWhileChatRuns},
		    {"MirrorRepairsAStopAndRefusesARefMovedOutsideUam", MirrorRepairsAStopAndRefusesARefMovedOutsideUam},
		    {"MirrorSecondWorkspaceStartsAtItsOwnRevision", MirrorSecondWorkspaceStartsAtItsOwnRevision},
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
