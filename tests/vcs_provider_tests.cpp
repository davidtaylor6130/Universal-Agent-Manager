#include "test_harness.h"
#include "app/vcs_provider.h"
#include "app/vcs_command.h"
#include "common/constants/app_constants.h"
#include "common/security/read_only_command.h"
#include "remote/runner_startup.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>

using namespace uam_test;

UAM_TEST(VcsCommandHelpersNameTheStreamsTheyReturn)
{
	ProcessExecutionResult result;
	result.output = "  committed abc123  \n";
	result.error = " hint: pushed nothing ";
	UAM_ASSERT_EQ(uam::vcs_command::CommandOutputAndError(result), std::string("committed abc123\nhint: pushed nothing"));
	UAM_ASSERT_EQ(uam::vcs_command::CommandStdoutOr(result, "fallback"), std::string("committed abc123"));
	result.output.clear();
	UAM_ASSERT_EQ(uam::vcs_command::CommandOutputAndErrorOr(result, "fallback"), std::string("hint: pushed nothing"));
	UAM_ASSERT_EQ(uam::vcs_command::CommandStdoutOr(result, "fallback"), std::string("fallback"));
	result.diagnostic_tail = "warning: from a local command\n";
	UAM_ASSERT_EQ(uam::vcs_command::CommandOutputAndError(result), std::string("warning: from a local command\nhint: pushed nothing"));
	result.diagnostic_tail.clear();
	result.error.clear();
	UAM_ASSERT_EQ(uam::vcs_command::CommandOutputAndErrorOr(result, "fallback"), std::string("fallback"));
	UAM_ASSERT(uam::vcs_command::IsGitObjectId(std::string(40, 'a')) && uam::vcs_command::IsGitObjectId(std::string(64, 'F')));
	UAM_ASSERT(!uam::vcs_command::IsGitObjectId(std::string(39, 'a')) && !uam::vcs_command::IsGitObjectId(std::string(39, 'a') + "g"));
}

UAM_TEST(ParsedCommandsKeepStandardErrorOutOfTheirOutput)
{
	const ProcessExecutionResult parsed = uam::vcs_command::RunCommand("echo out&& echo problem>&2", 30000);
	UAM_ASSERT(parsed.ok && parsed.error.empty());
	UAM_ASSERT_EQ(uam::strings::Trim(parsed.output), std::string("out"));
	UAM_ASSERT_EQ(uam::strings::Trim(parsed.diagnostic_tail), std::string("problem"));
	// Text for a person keeps both, as before.
	const ProcessExecutionResult shown = PlatformServicesFactory::Instance().process_service.ExecuteCommand("echo out&& echo problem>&2", 30000);
	UAM_ASSERT(shown.output.find("out") != std::string::npos && shown.output.find("problem") != std::string::npos);
	const ProcessExecutionResult failed = uam::vcs_command::RunCommand("echo reason>&2&& exit 3", 30000);
	UAM_ASSERT(!uam::vcs_command::CommandSucceeded(failed) && failed.exit_code == 3 && failed.output.empty());
	UAM_ASSERT_EQ(uam::vcs_command::CommandOutputAndError(failed), std::string("reason"));
#if !defined(_WIN32)
	// More standard error than a pipe holds must not stall the command; its end is what is kept.
	const ProcessExecutionResult flood = uam::vcs_command::RunCommand("i=0; while [ $i -lt 20000 ]; do echo 'warning: the same long line again' >&2; i=$((i+1)); done; echo last >&2; echo done", 60000);
	UAM_ASSERT(flood.ok);
	UAM_ASSERT_EQ(flood.output, std::string("done\n"));
	UAM_ASSERT(flood.diagnostic_tail.size() <= 4096 && flood.diagnostic_tail.ends_with("last\n"));
#endif
}

namespace
{
#if !defined(_WIN32)
	std::string ResolvedTool(const std::string& name)
	{
		return uam::strings::Trim(PlatformServicesFactory::Instance().process_service.ExecuteCommand("command -v " + name).output);
	}

	/// Installs a wrapper that holds `tool` to a Windows command line: no line breaks in an argument and 8,191 characters in all.
	void WriteWindowsLimitsWrapper(const fs::path& directory, const std::string& tool)
	{
		const fs::path wrapper = directory / tool;
		const std::string real = ResolvedTool(tool);
		UAM_ASSERT(uam::io::WriteTextFile(wrapper, "#!/bin/sh\nall=\"$*\"\nif [ \"${#all}\" -gt 8191 ]; then echo 'The command line is too long.' >&2; exit 97; fi\ncase \"$all\" in *'\n'*) echo 'A line break in an argument.' >&2; exit 98;; esac\nexec \"" + real + "\" \"$@\"\n"));
		fs::permissions(wrapper, fs::perms::owner_all);
	}

#endif

#if !defined(_WIN32) && UAM_ENABLE_SSH
	/// Installs a same-named wrapper on PATH that hides the tool's output for `subcommand` only.
	void WriteSilentWrapper(const fs::path& directory, const std::string& tool, const std::string& subcommand)
	{
		const std::string real = ResolvedTool(tool);
		const fs::path wrapper = directory / tool;
		UAM_ASSERT(uam::io::WriteTextFile(wrapper, "#!/bin/sh\nfor a in \"$@\"; do [ \"$a\" = " + subcommand + " ] && exec \"" + real + "\" \"$@\" >/dev/null 2>&1; done\nexec \"" + real + "\" \"$@\"\n"));
		fs::permissions(wrapper, fs::perms::owner_all);
	}

	bool ChangedPathStatus(const uam::VcsCommitStatus& status, const std::string& path, const std::string& code)
	{
		return std::ranges::any_of(status.changed_files, [&](const uam::VcsChangedFile& file) { return file.path == path && file.status == code; });
	}

	/// Real runner service reached through a fake `ssh`, so remote VCS commands execute against temporary repositories.
	struct RemoteVcsHost
	{
		TempDir temp{"uam-vcs-remote"};
		fs::path socket = temp.root / "r.sock";
		fs::path fake_ssh = temp.root / "ssh";
		uam::platform::StdioProcessPlatformFields process;
		std::optional<ScopedEnvVar> path;
		std::optional<ScopedEnvVar> runner_env;
		std::optional<ScopedEnvVar> socket_env;
		uam::AppState app;
		ChatSession chat;

		/// `tool_directory` goes first on PATH for the runner and for directly spawned tools.
		explicit RemoteVcsHost(const fs::path& tool_directory = {})
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
			const std::string inherited_path = uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
			path.emplace("PATH", (tool_directory.empty() ? std::string() : tool_directory.string() + ":") + temp.root.string() + ":" + inherited_path);
			std::string error;
			UAM_ASSERT(service.StartStdioProcess(process, temp.root, {runner.string(), "serve", "--socket", socket.string()}, &error));
			for (int attempt = 0; attempt < 500 && !fs::exists(socket); ++attempt)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			UAM_ASSERT(fs::exists(socket));
			UAM_ASSERT(uam::io::WriteTextFile(fake_ssh, "#!/bin/sh\nexec \"$UAM_TEST_RUNNER\" bridge --socket \"$UAM_TEST_SOCKET\"\n"));
			fs::permissions(fake_ssh, fs::perms::owner_all);
			runner_env.emplace("UAM_TEST_RUNNER", runner.string());
			socket_env.emplace("UAM_TEST_SOCKET", socket.string());
			ExecutionHost host;
			host.id = "remote-vcs-provider";
			host.label = "Remote VCS provider";
			host.transport = "ssh";
			host.ssh_alias = "test-host";
			host.platform = "linux";
			host.architecture = "arm64";
			host.runner_version = std::string(uam::constants::kAppVersion).substr(1);
			host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
			host.runner_status = "ready";
			app.settings.execution_hosts.push_back(host);
			chat.id = "remote-vcs-provider-chat";
			chat.execution_host_id = host.id;
			app.data_root = temp.root / "data";
		}

		~RemoteVcsHost()
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(process, true);
			service.CloseStdioProcessHandles(process);
		}
	};

	/// Gives up on a dropped connection after `window` instead of the minute the app allows.
	struct ScopedReconnectWindow
	{
		explicit ScopedReconnectWindow(std::chrono::milliseconds window) { uam::SetRemoteVcsReconnectWindowForTests(window); }
		~ScopedReconnectWindow() { uam::SetRemoteVcsReconnectWindowForTests(std::chrono::seconds(60)); }
	};

	/// Shell command that drops only the host's connection; its helper and every command it runs stay up.
	std::string DropConnection(const RemoteVcsHost& host)
	{
		return "pkill -9 -f " + ShellQuoteForTest("bridge --socket " + host.socket.string());
	}

	void WriteGitWrapper(const fs::path& directory, const std::string& cases)
	{
		static const std::string real = ResolvedTool("git"); // Before any wrapper is on PATH.
		UAM_ASSERT(uam::io::WriteTextFile(directory / "git", "#!/bin/sh\nreal=\"" + real + "\"\ncase \" $* \" in " + cases + " esac\nexec \"$real\" \"$@\"\n"));
		fs::permissions(directory / "git", fs::perms::owner_all);
	}

	/// A repository with one commit and `tracked.txt` changed since.
	fs::path MakeChangedRepository(const RemoteVcsHost& host, const std::string& name)
	{
		const fs::path repository = host.temp.root / name;
		fs::create_directories(repository);
		UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repository.string())));
		UAM_ASSERT(RunGitForTest(repository, "config user.email uam@example.test"));
		UAM_ASSERT(RunGitForTest(repository, "config user.name UAM"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "tracked.txt", "v1\n"));
		UAM_ASSERT(RunGitForTest(repository, "add tracked.txt"));
		UAM_ASSERT(RunGitForTest(repository, "commit -m baseline"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "tracked.txt", "v2\n"));
		return repository;
	}
#endif

	/// A repository with one commit, for a commit made from the panel.
	void StartGitRepository(const fs::path& repository, const std::vector<std::pair<std::string, std::string>>& files)
	{
		fs::create_directories(repository);
		UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(uam::paths::Utf8PathString(repository))));
		for (const char* setting : {"user.email uam@example.test", "user.name UAM", "commit.gpgsign false", "core.autocrlf false", "core.quotePath true"})
			UAM_ASSERT(RunGitForTest(repository, std::string("config ") + setting));
		for (const auto& [path, text] : files)
		{
			fs::create_directories((repository / uam::paths::PathFromUtf8(path)).parent_path());
			UAM_ASSERT(uam::io::WriteTextFile(repository / uam::paths::PathFromUtf8(path), text));
		}
		UAM_ASSERT(RunGitForTest(repository, "add --all"));
		UAM_ASSERT(RunGitForTest(repository, "commit -m base"));
	}

	/// `git args...` run without a shell, with its output untouched.
	std::string GitText(const fs::path& repository, const std::vector<std::string>& args)
	{
		return uam::LocalGitRunner(repository, {})(args, 120000).output;
	}

	/// What the last commit changed, as `<status> <path>` rows with renames shown as a removal and an addition.
	std::set<std::string> LastCommitChanges(const fs::path& repository)
	{
		std::set<std::string> rows;
		std::istringstream fields(GitText(repository, {"-c", "core.quotePath=false", "show", "--format=", "--name-status", "--no-renames", "HEAD"}));
		for (std::string row; std::getline(fields, row);)
			if (!row.empty()) { std::ranges::replace(row, '\t', ' '); rows.insert(row); }
		return rows;
	}

	/// Runs `check` for a chat on this computer and, where the test runner exists, for one on an SSH host. `windows_limits` holds
	/// git to a Windows command line, so those cases are covered on every platform.
	void ForLocalAndRemoteGit(const std::function<void(const uam::AppState& app, ChatSession& chat, const fs::path& root)>& check, [[maybe_unused]] const bool windows_limits = false)
	{
		if (!GitAvailableForTests()) return;
		fs::path tools;
#if !defined(_WIN32)
		TempDir wrappers("uam-vcs-limits");
		std::optional<ScopedEnvVar> path;
		if (windows_limits)
		{
			tools = wrappers.root;
			WriteWindowsLimitsWrapper(tools, "git");
			path.emplace("PATH", tools.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
		}
#endif
		{
			TempDir temp("uam-vcs-commit");
			uam::AppState app;
			ChatSession chat;
			app.data_root = temp.root / "data";
			chat.id = "local-commit-chat";
			check(app, chat, temp.root);
		}
#if !defined(_WIN32) && UAM_ENABLE_SSH
		RemoteVcsHost host(tools);
		check(host.app, host.chat, host.temp.root);
#endif
	}

	void CommitOk(const uam::AppState& app, const ChatSession& chat, const std::string& message, const std::vector<std::string>& files)
	{
		const uam::VcsCommitResult committed = uam::VcsCommitService().Commit(app, chat, uam::VcsType::Git, message, files);
		if (!committed.ok) throw TestFailure(committed.error);
	}

	std::vector<std::string> ChangedPaths(const uam::VcsCommitStatus& status)
	{
		std::vector<std::string> paths;
		for (const uam::VcsChangedFile& file : status.changed_files) paths.push_back(file.path);
		return paths;
	}
}

UAM_TEST(VcsProvidersRegisterGitThenSvnWithTheirOwnDeclarations)
{
	const auto providers = uam::VcsProviders();
	UAM_ASSERT_EQ(providers.size(), std::size_t{2});
	UAM_ASSERT_EQ(providers[0]->Type(), uam::VcsType::Git);
	UAM_ASSERT_EQ(providers[1]->Type(), uam::VcsType::Svn);
	UAM_ASSERT_EQ(&uam::VcsProviderFor(uam::VcsType::Git), providers[0]);
	UAM_ASSERT_EQ(&uam::VcsProviderFor(uam::VcsType::Svn), providers[1]);
	UAM_ASSERT_EQ(std::string(uam::VcsProviderFor(uam::VcsType::Git).Declaration().display_name), std::string("Git"));
	UAM_ASSERT_EQ(std::string(uam::VcsProviderFor(uam::VcsType::Svn).Declaration().display_name), std::string("SVN"));
	for (std::size_t index = 0; index < providers.size(); ++index)
		UAM_ASSERT_EQ(&providers[index]->Declaration(), uam::vcs::kVcsProviderDeclarations[index]);

	UAM_ASSERT_EQ(uam::VcsTypeToString(uam::VcsType::Git), std::string("git"));
	UAM_ASSERT_EQ(uam::VcsTypeToString(uam::VcsType::Svn), std::string("svn"));

	const auto declares_branch_create = [](const uam::VcsType type)
	{
		return uam::ranges::Contains(uam::VcsProviderFor(type).Declaration().capabilities, uam::vcs::VcsCapability::BranchCreate);
	};
	UAM_ASSERT(declares_branch_create(uam::VcsType::Git));
	// SVN creates a branch as a server-side copy, then switches to it.
	UAM_ASSERT(declares_branch_create(uam::VcsType::Svn));
}

UAM_TEST(VcsSelectionFallsBackToTheSystemThatIsActuallyPresent)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-vcs-select");
	uam::AppState app;
	ChatSession chat;
	const uam::VcsCommitService service;
	const fs::path svn_only = temp.root / "svn";
	fs::create_directories(svn_only / ".svn");
	chat.workspace_directory = svn_only.string();
	UAM_ASSERT_EQ(service.Status(app, chat, uam::VcsType::Git, false, {}, false).active_vcs_type, uam::VcsType::Svn);
	const fs::path git_only = temp.root / "git";
	fs::create_directories(git_only);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(git_only.string())));
	chat.workspace_directory = git_only.string();
	UAM_ASSERT_EQ(service.Status(app, chat, uam::VcsType::Svn, false, {}, false).active_vcs_type, uam::VcsType::Git);
}

UAM_TEST(VcsProviderSettingsGateFollowsEachSystemsOwnSwitch)
{
	uam::AppState app;
	ChatSession chat;
	chat.execution_host_id = "missing-remote-host";
	const uam::VcsCommitService service;
	const auto gated = [&](const uam::VcsType type)
	{
		std::string diff_error;
		(void)service.Diff(app, chat, "file.cpp", type, &diff_error);
		return diff_error.find("disabled") != std::string::npos;
	};
	app.settings.git_enabled = false;
	app.settings.svn_enabled = true;
	UAM_ASSERT(gated(uam::VcsType::Git));
	UAM_ASSERT(!gated(uam::VcsType::Svn));
	UAM_ASSERT(service.Commit(app, chat, uam::VcsType::Git, "m", {"file.cpp"}).error.find("disabled") != std::string::npos);
	UAM_ASSERT(service.Commit(app, chat, uam::VcsType::Svn, "m", {"file.cpp"}).error.find("disabled") == std::string::npos);
	UAM_ASSERT(service.GenerateMessage(app, chat, uam::VcsType::Git, {"file.cpp"}).error.find("disabled") != std::string::npos);
	UAM_ASSERT(service.GenerateMessage(app, chat, uam::VcsType::Svn, {"file.cpp"}).error.find("disabled") == std::string::npos);
	app.settings.git_enabled = true;
	app.settings.svn_enabled = false;
	UAM_ASSERT(!gated(uam::VcsType::Git));
	UAM_ASSERT(gated(uam::VcsType::Svn));
	UAM_ASSERT(service.Commit(app, chat, uam::VcsType::Svn, "m", {"file.cpp"}).error.find("disabled") != std::string::npos);
}

UAM_TEST(VcsProviderReadOnlyListsApplyOnlyToTheirOwnExecutable)
{
	const uam::command_safety::ReadScope scope{.workspace = fs::temp_directory_path() / "uam-vcs-read-scope", .resolve_executables = false};
	const auto IsReadOnlyCommand = [&](std::string_view command) { return uam::command_safety::IsReadOnlyCommand(command, scope); };
	UAM_ASSERT(IsReadOnlyCommand("git status --short --ignore-submodules"));
	UAM_ASSERT(IsReadOnlyCommand("git --no-pager status --ignore-submodules"));
	UAM_ASSERT(IsReadOnlyCommand("svn status --quiet"));
	UAM_ASSERT(IsReadOnlyCommand("svn log --limit 2"));
	// One system's actions and leading flag must not leak into the other's grammar.
	UAM_ASSERT(!IsReadOnlyCommand("svn show"));
	UAM_ASSERT(!IsReadOnlyCommand("git info"));
	UAM_ASSERT(!IsReadOnlyCommand("git st"));
	UAM_ASSERT(!IsReadOnlyCommand("svn --no-pager status"));
	UAM_ASSERT(!IsReadOnlyCommand("git"));
	UAM_ASSERT(!IsReadOnlyCommand("svn"));
	UAM_ASSERT(!IsReadOnlyCommand("hg status"));
}

namespace
{
	/// The provider's "open in" actions for a repository whose address read prints `address`, recording what it ran.
	std::vector<uam::VcsOpenInAction> OpenInFor(const uam::VcsType type, const std::string& address, const bool local = true, std::vector<std::string>* ran = nullptr, const bool read_ok = true)
	{
		const uam::VcsCommandRunner run = [&](const std::vector<std::string>& args, int)
		{
			if (ran != nullptr) *ran = args;
			ProcessExecutionResult result;
			result.ok = read_ok;
			result.exit_code = read_ok ? 0 : 1;
			result.output = address + "\n";
			return result;
		};
		return uam::VcsProviderFor(type).OpenIn(run, local);
	}

	std::string BrowserUrlOf(const std::vector<uam::VcsOpenInAction>& actions)
	{
		const auto found = std::ranges::find_if(actions, [](const uam::VcsOpenInAction& action) { return action.id == "browser"; });
		return found == actions.end() ? std::string("<none>") : found->url;
	}
}

UAM_TEST(OpenInActionsRejectNonHttpUrls)
{
	for (const uam::VcsType type : {uam::VcsType::Git, uam::VcsType::Svn})
		UAM_ASSERT(uam::ranges::Contains(uam::VcsProviderFor(type).Declaration().capabilities, uam::vcs::VcsCapability::OpenIn));
	UAM_ASSERT_EQ(std::string(uam::vcs::VcsCapabilityId(uam::vcs::VcsCapability::OpenIn)), std::string("openIn"));

	std::vector<std::string> ran;
	const std::vector<uam::VcsOpenInAction> svn = OpenInFor(uam::VcsType::Svn, "https://svn.example.org/repos/project/trunk", true, &ran);
	UAM_ASSERT_EQ(ran, (std::vector<std::string>{"info", "--non-interactive", "--show-item", "url", "--", "."}));
	UAM_ASSERT_EQ(svn.size(), std::size_t{2});
	UAM_ASSERT_EQ(svn[0].id, std::string("browser"));
	UAM_ASSERT_EQ(svn[0].url, std::string("https://svn.example.org/repos/project/trunk"));
	UAM_ASSERT_EQ(svn[1].id, std::string("reveal"));
	UAM_ASSERT_EQ(OpenInFor(uam::VcsType::Git, "http://git.example.org/team/app.git", true, &ran)[0].url, std::string("http://git.example.org/team/app"));
	UAM_ASSERT_EQ(ran, (std::vector<std::string>{"remote", "get-url", "origin"}));

	// Only http(s) reaches the browser: SVN's own protocols, local repositories and Git's daemon protocol give no web page.
	for (const char* address : {"svn://svn.example.org/repos/project/trunk", "svn+ssh://alice@svn.example.org/repos/project/trunk", "file:///srv/svn/project/trunk", "javascript:alert(1)"})
	{
		const std::vector<uam::VcsOpenInAction> actions = OpenInFor(uam::VcsType::Svn, address);
		UAM_ASSERT_EQ(BrowserUrlOf(actions), std::string("<none>"));
		UAM_ASSERT_EQ(actions.size(), std::size_t{1});
		UAM_ASSERT_EQ(actions[0].id, std::string("reveal"));
	}
	for (const char* address : {"git://github.com/owner/repo.git", "file:///srv/git/repo.git", "/srv/git/repo.git", "C:/repos/app", "../shared/repo.git", "ftp://example.org/repo", "https://exa mple.org/repo", ""})
		UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, address)), std::string("<none>"));
	// A repository without an origin offers only the folder.
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, "https://github.com/owner/repo", true, nullptr, false)), std::string("<none>"));
}

UAM_TEST(OpenInStripsCredentialsFromRemote)
{
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, "https://user:ghp_secret@github.com/owner/repo.git")), std::string("https://github.com/owner/repo"));
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, "https://oauth2:p@ss@gitlab.example.com:8443/group/repo/")), std::string("https://gitlab.example.com:8443/group/repo"));
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Svn, "https://alice:hunter2@svn.example.org/repos/project/branches/feature")), std::string("https://svn.example.org/repos/project/branches/feature"));
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Svn, "HTTP://bob@svn.example.org:8080/repos/p")), std::string("http://svn.example.org:8080/repos/p"));
	// A password with an unencoded `/`, `?` or `#` cuts the authority short; the rest of it must never reach the browser.
	for (const char* address : {"https://u:12/x@github.com/owner/repo", "https://u:12#x@github.com/owner/repo", "https://u:12?x@github.com/owner/repo"})
	{
		UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, address)), std::string("<none>"));
		UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Svn, address)), std::string("<none>"));
	}
	for (const uam::VcsOpenInAction& action : OpenInFor(uam::VcsType::Git, "git@github.com:owner/repo.git"))
		UAM_ASSERT(action.url.find('@') == std::string::npos);
}

UAM_TEST(OpenInGitSshRemoteMapsToHttps)
{
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, "git@github.com:owner/repo.git")), std::string("https://github.com/owner/repo"));
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, "github.com:owner/repo")), std::string("https://github.com/owner/repo"));
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, "ssh://git@gitlab.example.com/group/sub/repo.git")), std::string("https://gitlab.example.com/group/sub/repo"));
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, "ssh://git@github.com:22/owner/repo.git")), std::string("https://github.com/owner/repo"));
	// Ambiguous: another SSH port, a host alias from ssh config, an absolute or home path, or a single path segment.
	for (const char* address : {"ssh://git@git.example.com:2222/owner/repo.git", "gh:owner/repo", "git@github.com:/srv/repo.git", "git@github.com:~alice/repo.git",
	         "ssh://git@github.com/~alice/repo", "git@github.com:repo.git", "ssh://git@github.com/repo", "git@github.com:owner/../repo", "git@github.com:owner/repo?x=1"})
		UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, address)), std::string("<none>"));
	// SVN addresses are never rewritten: an scp-style string is not an SVN URL.
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Svn, "git@github.com:owner/repo.git")), std::string("<none>"));
}

UAM_TEST(OpenInAzureSshRemoteMapsToItsWebPage)
{
	for (const char* address : {"git@ssh.dev.azure.com:v3/org/My%20Project/repo", "ssh://git@ssh.dev.azure.com/v3/org/My%20Project/repo", "ssh://git@SSH.dev.azure.com:22/v3/org/My%20Project/repo/", "org@vs-ssh.visualstudio.com:v3/org/My%20Project/repo"})
		UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, address)), std::string("https://dev.azure.com/org/My%20Project/_git/repo"));
	for (const char* address : {"git@ssh.dev.azure.com:org/project/repo", "git@ssh.dev.azure.com:v3/org/repo", "git@ssh.dev.azure.com:v3/org/project/repo/extra"})
		UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, address)), std::string("<none>"));
}

UAM_TEST(OpenInOffersNoWebPageForAnSshAlias)
{
	for (const char* address : {"git@github.com-work:owner/repo.git", "ssh://git@github.com-work/owner/repo.git", "git@10.0.0.5:team/repo.git", "git@example.com.:team/repo.git"})
		UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, address)), std::string("<none>"));
	// An http address names the web host itself, so it is kept.
	UAM_ASSERT_EQ(BrowserUrlOf(OpenInFor(uam::VcsType::Git, "http://10.0.0.5/team/repo.git")), std::string("http://10.0.0.5/team/repo"));
}

UAM_TEST(OpenInRevealRefusedForSshChat)
{
	for (const uam::VcsType type : {uam::VcsType::Git, uam::VcsType::Svn})
	{
		const std::vector<uam::VcsOpenInAction> local = OpenInFor(type, "https://example.org/owner/repo", true);
		const std::vector<uam::VcsOpenInAction> remote = OpenInFor(type, "https://example.org/owner/repo", false);
		UAM_ASSERT_EQ(remote.size(), std::size_t{2});
		UAM_ASSERT_EQ(remote.back().id, std::string("reveal"));
		UAM_ASSERT(local.back().disabled_reason.empty());
		UAM_ASSERT(!remote.back().disabled_reason.empty());
		// The web page stays available for an SSH chat: it is the repository's, not the host's.
		UAM_ASSERT(remote.front().disabled_reason.empty());
	}

	// Through the service: an SSH chat whose host cannot be reached still offers the folder action, unavailable with its reason.
	uam::AppState app;
	ChatSession chat;
	chat.execution_host_id = "missing-remote-host";
	chat.workspace_directory = "/home/alice/project";
	app.settings.git_enabled = true;
	const uam::VcsOpenInReply reply = uam::VcsCommitService().OpenIn(app, chat, uam::VcsType::Git);
	UAM_ASSERT(reply.error.empty());
	UAM_ASSERT_EQ(reply.actions.size(), std::size_t{1});
	UAM_ASSERT_EQ(reply.actions[0].id, std::string("reveal"));
	UAM_ASSERT(!reply.actions[0].disabled_reason.empty());
	app.settings.git_enabled = false;
	UAM_ASSERT(uam::VcsCommitService().OpenIn(app, chat, uam::VcsType::Git).error.find("disabled") != std::string::npos);
}

UAM_TEST(VcsBranchPickerRoutesThroughEachSystemsProvider)
{
	const uam::VcsProvider& git = uam::VcsProviderFor(uam::VcsType::Git);
	const uam::VcsProvider& svn = uam::VcsProviderFor(uam::VcsType::Svn);
	// The picker's vcsType must match a declared id exactly; anything else keeps the default (Git), as the bridge always did.
	UAM_ASSERT_EQ(&uam::VcsProviderForId("svn"), &svn);
	UAM_ASSERT_EQ(&uam::VcsProviderForId("git"), &git);
	for (const char* other : {"", "SVN", " svn", "hg"}) UAM_ASSERT_EQ(&uam::VcsProviderForId(other), &git);
	UAM_ASSERT(!git.BranchesAreLocated());
	UAM_ASSERT(svn.BranchesAreLocated());
	UAM_ASSERT(uam::DeclaresCapability(git, uam::vcs::VcsCapability::BranchCreate));
	UAM_ASSERT(uam::DeclaresCapability(svn, uam::vcs::VcsCapability::BranchCreate));
	// Only Git records a new branch for an unused chat and creates it on the first message; SVN creation is a commit made now.
	UAM_ASSERT(git.DefersBranchCreation());
	UAM_ASSERT(!svn.DefersBranchCreation());

	// Git's listing answers SVN for an SVN working copy, and its switch check sends the picker to the SVN selector.
	TempDir temp("uam-vcs-branches");
	const fs::path working_copy = temp.root / "copy";
	fs::create_directories(working_copy / ".svn");
	uam::AppState snapshot;
	ChatSession chat;
	chat.id = "chat-1";
	chat.workspace_directory = uam::paths::Utf8PathString(working_copy);
	const uam::VcsBranchListing listing = git.ListBranches(snapshot, chat, {});
	UAM_ASSERT(listing.ok);
	UAM_ASSERT_EQ(listing.type, uam::VcsType::Svn);
	UAM_ASSERT(listing.branches.empty());
	const uam::VcsBranchOutcome refused = git.CheckBranchSwitch(snapshot, chat, {"main", false, {}});
	UAM_ASSERT(!refused.ok);
	UAM_ASSERT(!refused.conflict);
	UAM_ASSERT_EQ(refused.error, std::string("Open the SVN folder selector for this working copy."));

	// SVN refuses a chat outside its editable scope (SVN switched off here), and a selection it cannot recheck is a conflict.
	snapshot.settings.svn_enabled = false;
	UAM_ASSERT(!svn.ListBranches(snapshot, chat, "^/lines").ok);
	const uam::VcsBranchOutcome outside_scope = svn.CheckBranchSelection(snapshot, chat, {"^/lines/a", false, {}});
	UAM_ASSERT(!outside_scope.ok);
	UAM_ASSERT(outside_scope.conflict);
	UAM_ASSERT(!outside_scope.error.empty());
	// SVN creation checks its name and message before reaching the repository: a plain refusal, not a conflict.
	uam::VcsBranchSelection nested{"a/b", true, {}};
	nested.create_message = "Create branch";
	const uam::VcsBranchOutcome named = svn.CheckBranchSelection(snapshot, chat, nested);
	UAM_ASSERT(!named.ok);
	UAM_ASSERT(!named.conflict);
	UAM_ASSERT(named.error.find("letters, digits") != std::string::npos);
	uam::VcsBranchSelection unexplained{"feature", true, {}};
	const uam::VcsBranchOutcome silent = svn.CheckBranchSelection(snapshot, chat, unexplained);
	UAM_ASSERT(!silent.ok);
	UAM_ASSERT(!silent.conflict);
	UAM_ASSERT(silent.error.find("commit message") != std::string::npos);

	// The bridge names no system's branch operations itself.
	const std::string bridge = ReadFile(fs::path(__FILE__).parent_path().parent_path() / "src/cef/chat_branch_handlers.cpp");
	UAM_ASSERT(bridge.find("void UamQueryHandler::HandleSwitchChatBranch(") != std::string::npos);
	UAM_ASSERT(bridge.find("->SwitchBranch(") != std::string::npos);
	for (const char* direct : {"GitWorktreeService().ListChatBranches", "GitWorktreeService().ValidateChatBranchSelection", "GitWorktreeService().SwitchChatBranch",
	         "DiscoverSvnBranches", "SwitchSvnBranch", "BuildSvnBranchScope", "== \"svn\""})
		UAM_ASSERT(bridge.find(direct) == std::string::npos);
}

#if !defined(_WIN32) && UAM_ENABLE_SSH
UAM_TEST(VcsCommitNoticeNamesGitWhenTheToolPrintsNothing)
{
	if (!GitAvailableForTests()) return;
	TempDir wrappers("uam-vcs-tools");
	WriteSilentWrapper(wrappers.root, "git", "log"); // The summary of the new commit.
	RemoteVcsHost host(wrappers.root);

	// Local Git cannot be covered here: its shell is a login shell, which reorders PATH ahead of the wrapper.
	const fs::path repo = host.temp.root / "git";
	fs::create_directories(repo);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repo.string())));
	UAM_ASSERT(RunGitForTest(repo, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repo, "config user.name UAM"));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "a.txt", "a\n"));
	host.chat.workspace_directory = repo.string();
	const uam::VcsCommitResult git = uam::VcsCommitService().Commit(host.app, host.chat, uam::VcsType::Git, "first", {"a.txt"});
	if (!git.ok) throw TestFailure(git.error);
	UAM_ASSERT_EQ(git.message, std::string("Git commit created."));
}

UAM_TEST(VcsCommitNoticeNamesSvnWhenTheToolPrintsNothing)
{
	if (!RealSvnAvailable()) return;
	TempDir wrappers("uam-vcs-tools");
	WriteSilentWrapper(wrappers.root, "svn", "commit");
	RemoteVcsHost host(wrappers.root);
	const uam::VcsCommitService vcs;

	const fs::path svn_repository = host.temp.root / "repository";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(svn_repository.string())));
	const fs::path checkout = host.temp.root / "checkout";
	UAM_ASSERT(uam::RunSvn(host.temp.root, {"checkout", "--non-interactive", "file://" + uam::paths::Utf8PathString(svn_repository), checkout.string()}).exit_code == 0);
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "remote.txt", "a\n"));
	host.chat.workspace_directory = checkout.string();
	const uam::VcsCommitResult remote_svn = vcs.Commit(host.app, host.chat, uam::VcsType::Svn, "remote", {"remote.txt"});
	if (!remote_svn.ok) throw TestFailure(remote_svn.error);
	UAM_ASSERT_EQ(remote_svn.message, std::string("SVN commit created."));

	UAM_ASSERT(uam::io::WriteTextFile(checkout / "local.txt", "a\n"));
	ChatSession local_chat;
	local_chat.workspace_directory = checkout.string();
	const uam::VcsCommitResult local_svn = vcs.Commit(host.app, local_chat, uam::VcsType::Svn, "local", {"local.txt"});
	if (!local_svn.ok) throw TestFailure(local_svn.error);
	UAM_ASSERT_EQ(local_svn.message, std::string("SVN commit created."));
}

UAM_TEST(RemoteSvnStatusDiffAndCommitGoThroughTheSvnProvider)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	RemoteVcsHost host;
	const fs::path repository = host.temp.root / "repository";
	const fs::path checkout = host.temp.root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const std::string url = "file://" + uam::paths::Utf8PathString(repository);
	UAM_ASSERT(uam::RunSvn(host.temp.root, {"checkout", "--non-interactive", url, checkout.string()}).exit_code == 0);
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "tracked.txt", "v1\n"));
	UAM_ASSERT(uam::RunSvn(checkout, {"add", "--non-interactive", "--", "tracked.txt"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(checkout, {"commit", "--non-interactive", "-m", "baseline"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(checkout, {"update", "--non-interactive"}).exit_code == 0);
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "tracked.txt", "v2\n"));
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "new.txt", "brand new\n"));
	UAM_ASSERT(uam::RunSvn(checkout, {"mkdir", "--non-interactive", "--", "folder"}).exit_code == 0);
	host.chat.workspace_directory = checkout.string();

	const uam::VcsCommitService vcs;
	const uam::VcsCommitStatus status = vcs.Status(host.app, host.chat, uam::VcsType::Svn);
	for (const uam::VcsChangedFile& file : status.changed_files) UAM_ASSERT_EQ(file.folder, file.path == "folder");
	if (!status.error.empty()) throw TestFailure(status.error);
	UAM_ASSERT(status.vcs_types == std::vector<uam::VcsType>{uam::VcsType::Svn});
	UAM_ASSERT_EQ(status.active_vcs_type, uam::VcsType::Svn);
	UAM_ASSERT(!status.branch_or_revision.empty());
	UAM_ASSERT(ChangedPathStatus(status, "tracked.txt", "M"));
	UAM_ASSERT(ChangedPathStatus(status, "new.txt", "?"));

	std::string error;
	const std::string tracked_patch = vcs.Diff(host.app, host.chat, "tracked.txt", uam::VcsType::Svn, &error);
	if (!error.empty()) throw TestFailure(error);
	UAM_ASSERT(tracked_patch.find("+v2") != std::string::npos);
	const std::string new_patch = vcs.Diff(host.app, host.chat, "new.txt", uam::VcsType::Svn, &error);
	if (!error.empty()) throw TestFailure(error);
	UAM_ASSERT(new_patch.find("+brand new") != std::string::npos);

	const uam::VcsCommitResult committed = vcs.Commit(host.app, host.chat, uam::VcsType::Svn, "remote svn publish", {"tracked.txt"});
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT(committed.message.find("Committed revision") != std::string::npos);
	UAM_ASSERT(ChangedPathStatus(committed.status, "new.txt", "?"));
	UAM_ASSERT(!ChangedPathStatus(committed.status, "tracked.txt", "M"));
	UAM_ASSERT(uam::RunSvn(checkout, {"log", "--non-interactive", "-l", "1", url}).output.find("remote svn publish") != std::string::npos);
}

UAM_TEST(RemoteSvnMergePreviewsMergesAndCommitsThroughTheRunner)
{
	if (!RealSvnAvailable()) return;
	RemoteVcsHost host;
	const fs::path repository = host.temp.root / "repository";
	const fs::path trunk = host.temp.root / "trunk";
	const fs::path branch = host.temp.root / "branch";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const std::string url = SvnFileUrlForTest(repository);
	UAM_ASSERT(uam::RunSvn(host.temp.root, {"mkdir", "--non-interactive", "-m", "layout", url + "/trunk", url + "/branches"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(host.temp.root, {"checkout", "--non-interactive", url + "/trunk", trunk.string()}).exit_code == 0);
	UAM_ASSERT(uam::io::WriteTextFile(trunk / "a.txt", "base\n"));
	UAM_ASSERT(uam::RunSvn(trunk, {"add", "--non-interactive", "--", "a.txt"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(trunk, {"commit", "--non-interactive", "-m", "base"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(host.temp.root, {"copy", "--non-interactive", "-m", "branch", url + "/trunk", url + "/branches/feature"}).exit_code == 0);
	UAM_ASSERT(uam::io::WriteTextFile(trunk / "a.txt", "trunk\n"));
	UAM_ASSERT(uam::RunSvn(trunk, {"commit", "--non-interactive", "-m", "trunk change"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(host.temp.root, {"checkout", "--non-interactive", url + "/branches/feature", branch.string()}).exit_code == 0);
	host.app.settings.svn_enabled = true;
	host.chat.workspace_directory = branch.string();

	// Every step, including the svnversion check, runs on the host through the runner.
	const uam::VcsCommitService vcs;
	uam::VcsMergeRequest request;
	request.kind = uam::VcsMergeRequest::Kind::Preview;
	request.branch = "/trunk";
	const uam::VcsMergeResult preview = vcs.RunMerge(host.app, host.chat, uam::VcsType::Svn, request);
	if (!preview.ok) throw TestFailure(preview.error);
	request.kind = uam::VcsMergeRequest::Kind::Merge;
	request.revision = preview.revision;
	const uam::VcsMergeResult merged = vcs.RunMerge(host.app, host.chat, uam::VcsType::Svn, request);
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT(vcs.Status(host.app, host.chat, uam::VcsType::Svn).merge_in_progress);
	request.kind = uam::VcsMergeRequest::Kind::Commit;
	request.message = "remote merge";
	const uam::VcsMergeResult committed = vcs.RunMerge(host.app, host.chat, uam::VcsType::Svn, request);
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT(uam::RunSvn(branch, {"log", "--non-interactive", "-l", "1", url + "/branches/feature"}).output.find("remote merge") != std::string::npos);
}

UAM_TEST(SvnBranchListOverSshUsesRemoteRunner)
{
	if (!RealSvnAvailable()) return;
	// The repository and working copy exist before the runner starts, so only branch selection runs through the wrapper below.
	TempDir fixture("uam-vcs-svn-ssh-branches");
	const fs::path root = fs::canonical(fixture.root);
	const fs::path repository = root / "repository";
	const fs::path checkout = root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const std::string url = "file://" + uam::paths::Utf8PathString(repository);
	UAM_ASSERT(uam::RunSvn(root, {"mkdir", "--non-interactive", "-m", "layout", url + "/trunk", url + "/branches"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(root, {"copy", "--non-interactive", "-m", "branch", url + "/trunk", url + "/branches/feature"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(root, {"checkout", "--non-interactive", url + "/trunk", checkout.string()}).exit_code == 0);
	// The runner runs each command in the remote workspace; this computer's branch runner runs in the temporary folder.
	TempDir tools("uam-vcs-svn-ssh-tools");
	const fs::path record = tools.root / "svn-directories";
	UAM_ASSERT(uam::io::WriteTextFile(tools.root / "svn", "#!/bin/sh\npwd -P >> '" + record.string() + "'\nexec \"" + ResolvedTool("svn") + "\" \"$@\"\n"));
	fs::permissions(tools.root / "svn", fs::perms::owner_all);
	RemoteVcsHost host(tools.root);
	host.app.settings.svn_enabled = true;
	ChatFolder folder;
	folder.id = "ssh-svn-folder";
	folder.directory = uam::paths::Utf8PathString(checkout);
	folder.execution_host_id = host.chat.execution_host_id;
	host.app.folders.push_back(folder);
	host.chat.folder_id = folder.id;
	host.chat.workspace_directory = folder.directory;
	const uam::VcsProvider& svn = uam::VcsProviderForId("svn");

	const uam::VcsBranchListing listing = svn.ListBranches(host.app, host.chat, "^/branches");
	if (!listing.ok) throw TestFailure(listing.error);
	UAM_ASSERT(listing.switch_refusal.empty());
	UAM_ASSERT_EQ(listing.branches.size(), std::size_t{2});
	UAM_ASSERT_EQ(listing.branches[0].name, std::string("feature"));
	UAM_ASSERT_EQ(listing.branches[1].path, std::string("^/trunk"));
	UAM_ASSERT(listing.branches[1].current);
	const std::string directories = ReadFile(record);
	UAM_ASSERT(!directories.empty());
	std::istringstream lines(directories);
	for (std::string line; std::getline(lines, line);) UAM_ASSERT_EQ(line, checkout.string());

	const uam::VcsBranchSelection selection{listing.branches[0].path, false, listing.context};
	const uam::VcsBranchOutcome checked = svn.CheckBranchSelection(host.app, host.chat, selection);
	if (!checked.ok) throw TestFailure(checked.error);
	const uam::VcsBranchOutcome switched = svn.SwitchBranch(host.app, host.chat, selection);
	if (!switched.ok) throw TestFailure(switched.error);
	UAM_ASSERT(switched.context.url.ends_with("/branches/feature"));
	UAM_ASSERT(uam::RunSvn(root, {"info", "--non-interactive", "--show-item", "url", "--", checkout.string()}).output.find("/branches/feature") != std::string::npos);
	// The sidebar's context read names where the working copy now is, with its revision, from the same svn info.
	const uam::VcsCommitStatus context = uam::VcsCommitService().Status(host.app, host.chat, uam::VcsType::Svn, false, {}, true);
	UAM_ASSERT_EQ(context.svn_location, std::string("^/branches/feature"));
	UAM_ASSERT_EQ(context.branch_or_revision, std::string("2"));
}

UAM_TEST(SvnBranchSwitchOverSshStopsOnCancelAndUnlocksOnlyWhileConnected)
{
	if (!RealSvnAvailable()) return;
	TempDir fixture("uam-vcs-svn-ssh-cancel");
	const fs::path root = fs::canonical(fixture.root), repository = root / "repository", checkout = root / "checkout", record = root / "record";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const std::string url = "file://" + uam::paths::Utf8PathString(repository);
	UAM_ASSERT(uam::RunSvn(root, {"mkdir", "--non-interactive", "-m", "layout", url + "/trunk", url + "/branches", url + "/branches/feature"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(root, {"checkout", "--non-interactive", url + "/trunk", checkout.string()}).exit_code == 0);
	// The host's svn holds a switch for two minutes and records it, and each cleanup.
	TempDir tools("uam-vcs-svn-ssh-cancel-tools");
	UAM_ASSERT(uam::io::WriteTextFile(tools.root / "svn", "#!/bin/sh\ncase \" $* \" in\n*' switch '*) echo switch $$ >> '" + record.string() + "'; exec sleep 120 ;;\n*' cleanup '*) echo cleanup 0 >> '" + record.string() + "' ;;\nesac\nexec \"" + ResolvedTool("svn") + "\" \"$@\"\n"));
	fs::permissions(tools.root / "svn", fs::perms::owner_all);
	RemoteVcsHost host(tools.root);
	host.app.settings.svn_enabled = true;
	ChatFolder folder;
	folder.id = "ssh-svn-folder";
	folder.directory = uam::paths::Utf8PathString(checkout);
	folder.execution_host_id = host.chat.execution_host_id;
	host.app.folders.push_back(folder);
	host.chat.folder_id = folder.id;
	host.chat.workspace_directory = folder.directory;
	const uam::VcsProvider& svn = uam::VcsProviderForId("svn");
	const uam::VcsBranchListing listing = svn.ListBranches(host.app, host.chat, "^/branches");
	if (!listing.ok) throw TestFailure(listing.error);
	const auto recorded = [&](const std::string& command)
	{
		std::vector<long> found;
		std::istringstream lines(fs::exists(record) ? ReadFile(record) : std::string());
		long pid = 0;
		for (std::string name; lines >> name >> pid;) if (name == command) found.push_back(pid);
		return found;
	};
	/// Switches, runs `interrupt` once the host's svn runs, and returns the refusal.
	const auto interrupted = [&](const std::size_t count, const std::function<void(std::stop_source&)>& interrupt)
	{
		std::stop_source stop;
		std::jthread stopper([&]
		{
			for (int attempt = 0; attempt < 3000 && recorded("switch").size() < count; ++attempt) std::this_thread::sleep_for(std::chrono::milliseconds(10));
			interrupt(stop);
		});
		const uam::VcsBranchOutcome outcome = svn.SwitchBranch(host.app, host.chat, {"^/branches/feature", false, listing.context}, stop.get_token());
		stopper.join();
		UAM_ASSERT(!outcome.ok);
		UAM_ASSERT_EQ(recorded("switch").size(), count);
		return outcome.error;
	};

	const std::string canceled = interrupted(1, [](std::stop_source& stop) { stop.request_stop(); });
	if (canceled.find("Nothing was rolled back.") == std::string::npos || canceled.find("^/branches/feature in the branch picker") == std::string::npos) throw TestFailure(canceled);
	UAM_ASSERT_EQ(recorded("cleanup").size(), std::size_t{1});
	const std::string pid = std::to_string(recorded("switch").front());
	UAM_ASSERT(RunTestCommand("for i in $(seq 100); do kill -0 " + pid + " 2>/dev/null || exit 0; sleep 0.1; done; exit 1"));

	// The host may still be switching when it stops answering, so its lock is left alone, also when it answers again.
	const ScopedReconnectWindow window(std::chrono::milliseconds(300));
	const std::string refused = (root / "refused").string();
	bool dropped = false;
	const std::string lost = interrupted(2, [&](std::stop_source&)
	{
		// exec, or pkill would also end the shell whose command line names the connection.
		dropped = uam::io::WriteTextFile(host.fake_ssh, "#!/bin/sh\n[ -e '" + refused + "' ] || { : > '" + refused + "'; sleep 1; exit 255; }\nexec \"$UAM_TEST_RUNNER\" bridge --socket \"$UAM_TEST_SOCKET\"\n");
		fs::permissions(host.fake_ssh, fs::perms::owner_all);
		dropped = dropped && RunTestCommand("exec " + DropConnection(host));
	});
	UAM_ASSERT(dropped);
	(void)RunTestCommand("kill " + std::to_string(recorded("switch").back()) + " 2>/dev/null");
	UAM_ASSERT_EQ(recorded("cleanup").size(), std::size_t{1});
	if (lost.find("its result is unknown") == std::string::npos) throw TestFailure(lost);
	// The working copy was read again, so the host was there for a cleanup too.
	if (!lost.ends_with("The working copy is still on ^/trunk.")) throw TestFailure(lost);
}

UAM_TEST(RemoteGitStatusDiffAndCommitGoThroughTheGitProvider)
{
	if (!GitAvailableForTests()) return;
	RemoteVcsHost host;
	const fs::path repository = host.temp.root / "repository";
	fs::create_directories(repository);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repository.string())));
	UAM_ASSERT(RunGitForTest(repository, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repository, "config user.name UAM"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "tracked.txt", "v1\n"));
	UAM_ASSERT(RunGitForTest(repository, "add tracked.txt"));
	UAM_ASSERT(RunGitForTest(repository, "commit -m baseline"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "tracked.txt", "v2\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "new.txt", "brand new\n"));
	host.chat.workspace_directory = repository.string();

	const uam::VcsCommitService vcs;
	const uam::VcsCommitStatus status = vcs.Status(host.app, host.chat, uam::VcsType::Git);
	if (!status.error.empty()) throw TestFailure(status.error);
	UAM_ASSERT(status.vcs_types == std::vector<uam::VcsType>{uam::VcsType::Git});
	UAM_ASSERT(!status.branch_or_revision.empty());
	UAM_ASSERT(ChangedPathStatus(status, "tracked.txt", " M"));
	UAM_ASSERT(ChangedPathStatus(status, "new.txt", "??"));

	std::string error;
	UAM_ASSERT(vcs.Diff(host.app, host.chat, "tracked.txt", uam::VcsType::Git, &error).find("+v2") != std::string::npos);
	UAM_ASSERT(error.empty());
	UAM_ASSERT(vcs.Diff(host.app, host.chat, "new.txt", uam::VcsType::Git, &error).find("+brand new") != std::string::npos);
	UAM_ASSERT(error.empty());

	const uam::VcsCommitResult committed = vcs.Commit(host.app, host.chat, uam::VcsType::Git, "remote git publish", {"tracked.txt"});
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT(RunGitForTest(repository, "log -1 --format=%s | grep -qx 'remote git publish'"));
	UAM_ASSERT(ChangedPathStatus(committed.status, "new.txt", "??"));
	UAM_ASSERT(!ChangedPathStatus(committed.status, "tracked.txt", " M"));
}

UAM_TEST(RemoteGitMergeRunsThroughTheRunnerAndReportsAMergeInProgress)
{
	if (!GitAvailableForTests()) return;
	RemoteVcsHost host;
	const fs::path repository = host.temp.root / "repository";
	fs::create_directories(repository);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repository.string())));
	UAM_ASSERT(RunGitForTest(repository, "symbolic-ref HEAD refs/heads/main"));
	UAM_ASSERT(RunGitForTest(repository, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repository, "config user.name UAM"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "shared.txt", "base\n"));
	UAM_ASSERT(RunGitForTest(repository, "add shared.txt"));
	UAM_ASSERT(RunGitForTest(repository, "commit -m base"));
	UAM_ASSERT(RunGitForTest(repository, "checkout -b feature"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "shared.txt", "feature\n"));
	UAM_ASSERT(RunGitForTest(repository, "commit -am feature"));
	UAM_ASSERT(RunGitForTest(repository, "checkout main"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / ".gitignore", ".env\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "shared.txt", "main\n"));
	UAM_ASSERT(RunGitForTest(repository, "add .gitignore shared.txt"));
	UAM_ASSERT(RunGitForTest(repository, "commit -m main"));
	UAM_ASSERT(RunGitForTest(repository, "checkout -b tracked-env"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / ".env", "from the branch\n"));
	UAM_ASSERT(RunGitForTest(repository, "add -f .env"));
	UAM_ASSERT(RunGitForTest(repository, "commit -m environment"));
	UAM_ASSERT(RunGitForTest(repository, "checkout main"));
	host.app.settings.git_enabled = true;
	host.chat.workspace_directory = repository.string();

	const uam::VcsCommitService vcs;
	// The branch list and the check for local files in the way read the remote repository too.
	uam::VcsMergeRequest request;
	request.kind = uam::VcsMergeRequest::Kind::Sources;
	const uam::VcsMergeResult listed = vcs.RunMerge(host.app, host.chat, uam::VcsType::Git, request);
	if (!listed.ok) throw TestFailure(listed.error);
	UAM_ASSERT_EQ(listed.target, std::string("main"));
	std::set<std::string> branches;
	for (const uam::VcsMergeSource& source : listed.sources) branches.insert(source.path);
	UAM_ASSERT_EQ(branches, (std::set<std::string>{"feature", "tracked-env"}));
	UAM_ASSERT(uam::io::WriteTextFile(repository / ".env", "my only copy\n"));
	const uam::VcsMergeResult refused = vcs.Merge(host.app, host.chat, uam::VcsType::Git, "tracked-env");
	UAM_ASSERT(!refused.ok && refused.error.find(".env") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(repository / ".env"), std::string("my only copy\n"));

	const uam::VcsMergeResult merged = vcs.Merge(host.app, host.chat, uam::VcsType::Git, "feature");
	if (!merged.ok) throw TestFailure(merged.error);
	UAM_ASSERT(merged.conflicts);
	UAM_ASSERT(merged.conflicted_files == std::vector<std::string>{"shared.txt"});
	const uam::VcsCommitStatus status = vcs.Status(host.app, host.chat, uam::VcsType::Git);
	if (!status.error.empty()) throw TestFailure(status.error);
	UAM_ASSERT(status.merge_in_progress);
	UAM_ASSERT(ChangedPathStatus(status, "shared.txt", "UU"));

	const uam::VcsMergeResult aborted = vcs.AbortMerge(host.app, host.chat, uam::VcsType::Git);
	if (!aborted.ok) throw TestFailure(aborted.error);
	UAM_ASSERT(!vcs.Status(host.app, host.chat, uam::VcsType::Git).merge_in_progress);
}

UAM_TEST(RemoteGitStatusUsesTheWorkspaceWhenTheRootIsReportedEmpty)
{
	if (!GitAvailableForTests()) return;
	TempDir tools("uam-vcs-empty-root");
	const fs::path wrapper = tools.root / "git";
	UAM_ASSERT(uam::io::WriteTextFile(wrapper, "#!/bin/sh\ncase \" $* \" in *\" --show-toplevel \"*) exit 0;; esac\nexec \"" + ResolvedTool("git") + "\" \"$@\"\n"));
	fs::permissions(wrapper, fs::perms::owner_all);
	RemoteVcsHost host(tools.root);
	const fs::path repository = host.temp.root / "repository";
	fs::create_directories(repository);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repository.string())));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "new.txt", "new\n"));
	host.chat.workspace_directory = repository.string();
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(host.app, host.chat, uam::VcsType::Git);
	if (!status.error.empty()) throw TestFailure(status.error);
	UAM_ASSERT(ChangedPathStatus(status, "new.txt", "??"));
}
#endif

// Needs only the svn client tools, not SSH.
#if !defined(_WIN32)
UAM_TEST(SvnBranchListCheckAndSwitchGoThroughTheSvnProvider)
{
	if (!RealSvnAvailable()) return;
	TempDir temp("uam-vcs-svn-branches");
	// SVN selection refuses linked ancestors (such as macOS /var), so work under the resolved path.
	const fs::path root = fs::canonical(temp.root);
	const fs::path repository = root / "repository";
	const fs::path checkout = root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const std::string url = "file://" + uam::paths::Utf8PathString(repository);
	UAM_ASSERT(uam::RunSvn(root, {"mkdir", "--non-interactive", "-m", "layout", url + "/lines", url + "/lines/main"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(root, {"copy", "--non-interactive", "-m", "branch", url + "/lines/main", url + "/lines/feature"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(root, {"checkout", "--non-interactive", url + "/lines/main", checkout.string()}).exit_code == 0);
	uam::AppState snapshot;
	snapshot.settings.svn_enabled = true;
	ChatFolder folder;
	folder.id = "folder-1";
	folder.directory = uam::paths::Utf8PathString(checkout);
	snapshot.folders.push_back(folder);
	ChatSession chat;
	chat.id = "chat-1";
	chat.folder_id = folder.id;
	chat.workspace_directory = folder.directory;
	const ChatSession before = chat;
	const uam::VcsProvider& svn = uam::VcsProviderForId("svn");

	const uam::VcsBranchListing listing = svn.ListBranches(snapshot, chat, "^/lines");
	if (!listing.ok) throw TestFailure(listing.error);
	UAM_ASSERT_EQ(listing.type, uam::VcsType::Svn);
	UAM_ASSERT_EQ(listing.context.parent, std::string("^/lines"));
	const auto feature = std::ranges::find(listing.branches, std::string("feature"), &uam::VcsBranch::name);
	UAM_ASSERT(feature != listing.branches.end() && !feature->current && !feature->path.empty());
	UAM_ASSERT(std::ranges::any_of(listing.branches, [](const uam::VcsBranch& branch) { return branch.name == "main" && branch.current; }));

	const uam::VcsBranchSelection selection{feature->path, false, listing.context};
	const uam::VcsBranchOutcome checked = svn.CheckBranchSelection(snapshot, chat, selection);
	if (!checked.ok) throw TestFailure(checked.error);
	UAM_ASSERT(svn.CheckBranchSwitch(snapshot, chat, selection).ok);
	const uam::VcsBranchOutcome switched = svn.SwitchBranch(snapshot, chat, selection);
	if (!switched.ok) throw TestFailure(switched.error);
	UAM_ASSERT(!switched.chat_updated);
	UAM_ASSERT(switched.context.url.ends_with("/lines/feature"));
	// The working copy moved; the chat's saved branch fields did not, and the old listing is now stale.
	UAM_ASSERT_EQ(chat.workspace_branch_name, before.workspace_branch_name);
	UAM_ASSERT_EQ(chat.updated_at, before.updated_at);
	UAM_ASSERT(uam::RunSvn(checkout, {"info", "--non-interactive", "--show-item", "url"}).output.find("/lines/feature") != std::string::npos);
	const uam::VcsBranchOutcome stale = svn.CheckBranchSelection(snapshot, chat, selection);
	UAM_ASSERT(!stale.ok);
	UAM_ASSERT(stale.conflict);
}
#endif

#if !defined(_WIN32) && UAM_ENABLE_SSH
UAM_TEST(RemoteVcsStatusReportsALostConnectionInsteadOfNoRepository)
{
	if (!GitAvailableForTests()) return;
	// Detection whose probe loses the runner must not read as "no repository": the chat summary would vanish (#310).
	TempDir tools("uam-vcs-dropped-host");
	RemoteVcsHost host(tools.root);
	// The runner's environment is fixed at start, so its pid is written into the wrapper rather than passed in.
	const fs::path wrapper = tools.root / "git";
	UAM_ASSERT(uam::io::WriteTextFile(wrapper, "#!/bin/sh\ncase \" $* \" in *\" --show-toplevel \"*) kill -9 " + std::to_string(host.process.child_pid) + "; sleep 2; exit 0;; esac\nexec \"" + ResolvedTool("git") + "\" \"$@\"\n"));
	fs::permissions(wrapper, fs::perms::owner_all);
	const fs::path repository = host.temp.root / "repository";
	fs::create_directories(repository);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repository.string())));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "new.txt", "new\n"));
	host.chat.workspace_directory = repository.string();

	const ScopedReconnectWindow no_reconnect(std::chrono::milliseconds(0));
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(host.app, host.chat, uam::VcsType::Git, true, "chat");
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.warning.empty());
	UAM_ASSERT(status.vcs_types.empty());
	// One fixed sentence: the runner's own failure text goes to the diagnostic log, not the summary.
	UAM_ASSERT_EQ(status.error, std::string("Lost the connection to the remote host while reading the repository."));
}

UAM_TEST(RemoteVcsStatusDoesNotFallBackToSvnWhenTheGitProbeLosesItsConnection)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	// A Git+SVN checkout: the Git probe drops only the bridge, so the reconnect lets the SVN probe succeed. The summary asks
	// for Git, so whole-working-copy SVN rows must not stand in for the Git read that could not answer.
	TempDir tools("uam-vcs-mixed-drop");
	RemoteVcsHost host(tools.root);
	const fs::path wrapper = tools.root / "git";
	UAM_ASSERT(uam::io::WriteTextFile(wrapper, "#!/bin/sh\ncase \" $* \" in *\" --show-toplevel \"*) pkill -9 -f " + ShellQuoteForTest("bridge --socket " + host.socket.string()) + "; sleep 2; exit 0;; esac\nexec \"" + ResolvedTool("git") + "\" \"$@\"\n"));
	fs::permissions(wrapper, fs::perms::owner_all);
	const fs::path repository = host.temp.root / "repository";
	const fs::path checkout = host.temp.root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	UAM_ASSERT(uam::RunSvn(host.temp.root, {"checkout", "--non-interactive", "file://" + uam::paths::Utf8PathString(repository), checkout.string()}).exit_code == 0);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(checkout.string())));
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "new.txt", "new\n"));
	host.chat.workspace_directory = checkout.string();

	const ScopedReconnectWindow no_reconnect(std::chrono::milliseconds(0));
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(host.app, host.chat, uam::VcsType::Git, true, "chat");
	UAM_ASSERT(!status.available);
	UAM_ASSERT(status.vcs_types.empty());
	UAM_ASSERT(status.changed_files.empty());
	UAM_ASSERT_EQ(status.error, std::string("Lost the connection to the remote host while reading the repository."));
}

UAM_TEST(RemoteGitCountsAndChatChangesMatchTheirDiffs)
{
	if (!GitAvailableForTests()) return;
	RemoteVcsHost host;
	const fs::path repo = host.temp.root / "repo";
	fs::create_directories(repo);
	UAM_ASSERT(RunTestCommand("git init -q " + ShellQuoteForTest(repo.string())));
	for (const char* arguments : {"config user.email uam@example.test", "config user.name UAM", "config core.checkStat minimal", "config core.trustctime false"})
		UAM_ASSERT(RunGitForTest(repo, arguments));
	host.chat.workspace_directory = repo.string();
	const uam::VcsCommitService service;
	const auto file = [&](const uam::VcsCommitStatus& status, const std::string& path)
	{
		if (!status.error.empty()) throw TestFailure(status.error);
		const auto found = std::ranges::find(status.changed_files, path, &uam::VcsChangedFile::path);
		UAM_ASSERT(found != status.changed_files.end());
		return *found;
	};
	std::string error;

	// Before the first commit a staged file is compared with nothing.
	const fs::file_time_type second = fs::file_time_type::clock::now() - std::chrono::hours(1);
	UAM_ASSERT(uam::io::WriteTextFile(repo / "version.txt", "1.2.3\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "old.txt", "1\n2\n3\n4\n5\n"));
	fs::last_write_time(repo / "version.txt", second);
	UAM_ASSERT(RunGitForTest(repo, "add -A"));
	UAM_ASSERT_EQ(file(service.Status(host.app, host.chat, uam::VcsType::Git), "old.txt").additions, 5);
	UAM_ASSERT(service.Diff(host.app, host.chat, "version.txt", uam::VcsType::Git, &error).find("+1.2.3") != std::string::npos);
	UAM_ASSERT(RunGitForTest(repo, "commit -q -m initial"));

	// An edit of the same size in the second the index was written is still seen, through the copied index.
	UAM_ASSERT(service.CaptureChatBaseline(host.app, host.chat, &error));
	UAM_ASSERT(uam::io::WriteTextFile(repo / "version.txt", "1.2.9\n"));
	fs::last_write_time(repo / "version.txt", second);
	fs::last_write_time(repo / ".git" / "index", second);
	UAM_ASSERT_EQ(file(service.Status(host.app, host.chat, uam::VcsType::Git, true, "chat"), "version.txt").additions, 1);
	UAM_ASSERT(service.Diff(host.app, host.chat, "version.txt", uam::VcsType::Git, &error, "chat").find("-1.2.3\n+1.2.9") != std::string::npos);

	UAM_ASSERT(RunGitForTest(repo, "mv old.txt new.txt"));
	const uam::VcsChangedFile renamed = file(service.Status(host.app, host.chat, uam::VcsType::Git), "new.txt");
	UAM_ASSERT_EQ(renamed.previous_path, std::string("old.txt"));
	UAM_ASSERT_EQ(renamed.additions, 0);
	UAM_ASSERT(service.Diff(host.app, host.chat, "new.txt", uam::VcsType::Git, &error).find("rename from old.txt") != std::string::npos);
}

UAM_TEST(RemoteGitCommitAndDiffSurviveADroppedConnection)
{
	if (!GitAvailableForTests()) return;
	TempDir tools("uam-vcs-brief-drop");
	RemoteVcsHost host(tools.root);
	const fs::path repository = MakeChangedRepository(host, "d\xC3\xA9p\xC3\xB4t");
	std::string changed;
	for (int line = 0; line < 200; ++line) changed += "changed line " + std::to_string(line) + "\n";
	UAM_ASSERT(uam::io::WriteTextFile(repository / "tracked.txt", changed));
	host.chat.workspace_directory = repository.string();
	UAM_ASSERT(RunTestCommand("git -C " + ShellQuoteForTest(repository.string()) + " diff HEAD -- tracked.txt > " + ShellQuoteForTest((host.temp.root / "expected.diff").string())));
	// Half of the diff is written before the drop and half after it, and the commit starts only once the connection is gone.
	const std::string half = ShellQuoteForTest((host.temp.root / "half").string());
	WriteGitWrapper(tools.root,
	    "*\" diff HEAD -- tracked.txt \"*) \"$real\" \"$@\" > " + half + "; head -c 900 " + half + "; sleep 0.3; " + DropConnection(host) + "; tail -c +901 " + half + "; echo note >&2; exit 0;; "
	    "*\" update-ref -m \"*) " + DropConnection(host) + "; sleep 0.5;;");

	const uam::VcsCommitService vcs;
	std::string error;
	const std::string diff = vcs.Diff(host.app, host.chat, "tracked.txt", uam::VcsType::Git, &error);
	UAM_ASSERT_EQ(error, std::string());
	UAM_ASSERT_EQ(diff, uam::strings::Trim(ReadFile(host.temp.root / "expected.diff")));

	const uam::VcsCommitResult committed = vcs.Commit(host.app, host.chat, uam::VcsType::Git, "after the drop", {"tracked.txt"});
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT(RunGitForTest(repository, "log -1 --format=%s | grep -qx 'after the drop'"));
	UAM_ASSERT(RunGitForTest(repository, "rev-list --count HEAD | grep -qx 2"));
	UAM_ASSERT(RunGitForTest(repository, "diff --cached --quiet"));
	UAM_ASSERT(committed.status.changed_files.empty());
}

UAM_TEST(RemoteGitCommitWhoseAnswerIsLostKeepsTheNewStagingArea)
{
	if (!GitAvailableForTests()) return;
	TempDir tools("uam-vcs-lost-answer");
	RemoteVcsHost host(tools.root);
	const fs::path repository = MakeChangedRepository(host, "repository");
	host.chat.workspace_directory = repository.string();
	const std::string commit = "*\" update-ref -m \"*) ";
	const std::string drop = "sleep 0.3; " + DropConnection(host) + "; sleep 2; exit 0;;";
	const ScopedReconnectWindow no_reconnect(std::chrono::milliseconds(0));

	// The commit is created, then the connection goes: restoring the old staging area would stage its reverse.
	WriteGitWrapper(tools.root, commit + "\"$real\" \"$@\"; " + drop);
	const uam::VcsCommitService vcs;
	const uam::VcsCommitResult landed = vcs.Commit(host.app, host.chat, uam::VcsType::Git, "answer lost", {"tracked.txt"});
	if (!landed.ok) throw TestFailure(landed.error);
	UAM_ASSERT(RunGitForTest(repository, "log -1 --format=%s | grep -qx 'answer lost'"));
	UAM_ASSERT(RunGitForTest(repository, "diff --cached --quiet"));
	UAM_ASSERT(RunGitForTest(repository, "status --porcelain | wc -l | grep -qx ' *0'"));

	// Nothing was committed before the drop: the staging area goes back to what it was and the failure is reported.
	UAM_ASSERT(uam::io::WriteTextFile(repository / "tracked.txt", "v3\n"));
	WriteGitWrapper(tools.root, commit + drop);
	const uam::VcsCommitResult lost = vcs.Commit(host.app, host.chat, uam::VcsType::Git, "never created", {"tracked.txt"});
	UAM_ASSERT(!lost.ok);
	UAM_ASSERT(lost.error.find("result is unknown") != std::string::npos);
	UAM_ASSERT(RunGitForTest(repository, "log -1 --format=%s | grep -qx 'answer lost'"));
	UAM_ASSERT(RunGitForTest(repository, "diff --cached --quiet"));
	UAM_ASSERT_EQ(ReadFile(repository / "tracked.txt"), std::string("v3\n"));
	for (const fs::directory_entry& entry : fs::directory_iterator(repository / ".git"))
		UAM_ASSERT(entry.path().filename().string().find("uam-") == std::string::npos);

	// Someone else's commit during the drop is not taken for this one, which then goes on top of it.
	const std::string once = ShellQuoteForTest((host.temp.root / "once").string());
	WriteGitWrapper(tools.root, commit + "if [ ! -e " + once + " ]; then : > " + once + "; \"$real\" commit -q --only --allow-empty -m theirs; " + drop.substr(0, drop.size() - 1) + " fi;;");
	const uam::VcsCommitResult other = vcs.Commit(host.app, host.chat, uam::VcsType::Git, "ours", {"tracked.txt"});
	if (!other.ok) throw TestFailure(other.error);
	UAM_ASSERT_EQ(GitText(repository, {"log", "-3", "--format=%s"}), std::string("ours\ntheirs\nanswer lost\n"));
}

UAM_TEST(RemoteGitCommitShowsGitsOwnErrorWhenGitEndsBeforeItsInputArrives)
{
	if (!GitAvailableForTests()) return;
	ScopedEnvVar global_config("GIT_CONFIG_GLOBAL", "/dev/null"), system_config("GIT_CONFIG_NOSYSTEM", "1"); // No name or email from this computer.
	TempDir tools("uam-vcs-early-end");
	RemoteVcsHost host(tools.root);
	// Holds back what is sent to the host: every request by the first argument, one that carries input by the second as well.
	UAM_ASSERT(uam::io::WriteTextFile(host.temp.root / "slow.py", R"PY(import os, subprocess, sys, time
runner = subprocess.Popen([os.environ["UAM_TEST_RUNNER"], "bridge", "--socket", os.environ["UAM_TEST_SOCKET"]], stdin=subprocess.PIPE)
while sent := os.read(0, 65536):
    time.sleep(float(sys.argv[1]) + (float(sys.argv[2]) if b'"process.write"' in sent else 0))
    runner.stdin.write(sent)
    runner.stdin.flush()
runner.stdin.close()
sys.exit(runner.wait())
)PY"));
	const fs::path repository = MakeChangedRepository(host, "repository");
	for (const char* setting : {"--unset user.name", "--unset user.email", "user.useConfigOnly true"}) UAM_ASSERT(RunGitForTest(repository, std::string("config ") + setting));
	host.chat.workspace_directory = repository.string();
	for (const char* delays : {"0 0", "0.01 0", "0.03 0", "0 0.5"})
	{
		UAM_ASSERT(uam::io::WriteTextFile(host.fake_ssh, "#!/bin/sh\nexec python3 -I " + ShellQuoteForTest((host.temp.root / "slow.py").string()) + " " + delays + "\n"));
		fs::permissions(host.fake_ssh, fs::perms::owner_all);
		const auto fails_with = [&](const std::string& reason)
		{
			const uam::VcsCommitResult result = uam::VcsCommitService().Commit(host.app, host.chat, uam::VcsType::Git, "refused", {"tracked.txt"});
			UAM_ASSERT(!result.ok);
			if (result.error.find(reason) == std::string::npos || result.error.find("has exited") != std::string::npos) throw TestFailure(std::string(delays) + ": " + result.error);
			UAM_ASSERT_EQ(GitText(repository, {"status", "--porcelain"}), std::string(" M tracked.txt\n"));
		};
		fs::remove(tools.root / "git");
		fails_with("auto-detection is disabled");
		// A Git too old for this option refuses it before it reads the file list.
		WriteGitWrapper(tools.root, "*\" --pathspec-from-file=- \"*) echo 'error: unknown option pathspec-from-file' >&2; exit 129;;");
		fails_with("unknown option pathspec-from-file");
	}
}

UAM_TEST(RemoteStatusCountsManyNewFilesInAFewCommands)
{
	if (!GitAvailableForTests()) return;
	TempDir tools("uam-vcs-new-files");
	RemoteVcsHost host(tools.root);
	const fs::path calls = host.temp.root / "calls";
	const fs::path repository = MakeChangedRepository(host, "repository");
	host.chat.workspace_directory = repository.string();
	for (int index = 0; index < 60; ++index)
		UAM_ASSERT(uam::io::WriteTextFile(repository / ("new " + std::to_string(index) + ".txt"), "one\ntwo\n"));
	const std::string wide = "d\xC3\xA9p\xC3\xB4t [x]*? \xE6\x97\xA5";
	const std::map<std::string, int> special{{"open end", 2}, {"empty", 0}, {wide, 1}, {":(top)y", 1}};
	UAM_ASSERT(uam::io::WriteTextFile(repository / "open end", "one\ntwo"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "empty", ""));
	UAM_ASSERT(uam::io::WriteTextFile(repository / uam::paths::PathFromUtf8(wide), "one\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / ":(top)y", "one\n"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "binary", std::string("a\0b\n", 4)));
	WriteGitWrapper(tools.root, "*) echo \"$*\" >> " + ShellQuoteForTest(calls.string()) + ";;");

	const uam::VcsCommitService vcs;
	const uam::VcsCommitStatus status = vcs.Status(host.app, host.chat, uam::VcsType::Git);
	if (!status.error.empty()) throw TestFailure(status.error);
	UAM_ASSERT_EQ(status.changed_files.size(), std::size_t{66});
	for (const uam::VcsChangedFile& file : status.changed_files)
	{
		const auto expected = special.find(file.path);
		const int additions = expected != special.end() ? expected->second : file.path == "tracked.txt" ? 1 : file.path == "binary" ? 0 : 2;
		if (file.additions != additions) throw TestFailure(file.path + ": " + std::to_string(file.additions));
		UAM_ASSERT_EQ(file.binary, file.path == "binary");
	}
	UAM_ASSERT(CountSubstring(ReadFile(calls), "\n") < 12);

	// Opening one file reads no other file's contents.
	fs::remove(calls);
	std::string error;
	UAM_ASSERT(vcs.Diff(host.app, host.chat, "new 7.txt", uam::VcsType::Git, &error).find("+two") != std::string::npos);
	UAM_ASSERT_EQ(error, std::string());
	UAM_ASSERT(ReadFile(calls).find("hash-object") == std::string::npos);
	UAM_ASSERT(CountSubstring(ReadFile(calls), "\n") < 10);
}

UAM_TEST(RemoteSvnStatusCountsNewFilesWithoutReadingNewFolders)
{
	if (!GitAvailableForTests() || !RealSvnAvailable()) return;
	RemoteVcsHost host;
	const fs::path repository = host.temp.root / "repository";
	const fs::path checkout = host.temp.root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	UAM_ASSERT(uam::RunSvn(host.temp.root, {"checkout", "--non-interactive", "file://" + uam::paths::Utf8PathString(repository), checkout.string()}).exit_code == 0);
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "new.txt", "one\ntwo\nthree\n"));
	fs::create_directories(checkout / "folder");
	UAM_ASSERT(uam::io::WriteTextFile(checkout / "folder" / "inside.txt", "one\n"));
	host.chat.workspace_directory = checkout.string();

	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(host.app, host.chat, uam::VcsType::Svn);
	if (!status.error.empty()) throw TestFailure(status.error);
	UAM_ASSERT_EQ(status.changed_files.size(), std::size_t{2});
	for (const uam::VcsChangedFile& file : status.changed_files)
	{
		UAM_ASSERT_EQ(file.additions, file.path == "new.txt" ? 3 : 0);
		UAM_ASSERT(!file.binary);
	}
}

UAM_TEST(RemoteVcsStatusStillReportsAPlainFolderAsHavingNoRepository)
{
	RemoteVcsHost host;
	const fs::path folder = host.temp.root / "plain";
	fs::create_directories(folder);
	host.chat.workspace_directory = folder.string();

	// A completed probe that finds nothing (or a runner that cannot start svn) is not a lost connection.
	const uam::VcsCommitStatus status = uam::VcsCommitService().Status(host.app, host.chat, uam::VcsType::Git);
	if (!status.error.empty()) throw TestFailure(status.error);
	UAM_ASSERT(!status.available);
	UAM_ASSERT_EQ(status.warning, std::string("No Git or SVN repository detected for this remote workspace."));
}
#endif

UAM_TEST(ProviderIsolationRoutesGitAndSvn)
{
	const ScopedCleanSvnStatus clean_svn;
	if (!GitAvailableForTests()) return;
	const uam::VcsProvider& git = uam::VcsProviderFor(uam::VcsType::Git);
	const uam::VcsProvider& svn = uam::VcsProviderFor(uam::VcsType::Svn);
	UAM_ASSERT(uam::DeclaresCapability(git, uam::vcs::VcsCapability::WorkspaceIsolation));
	UAM_ASSERT(uam::DeclaresCapability(svn, uam::vcs::VcsCapability::WorkspaceIsolation));
	TempDir temp("uam-vcs-isolation");
	// A Git repository isolates in a linked worktree through Git; an SVN working copy in a managed snapshot through SVN;
	// a plain folder's snapshot is a managed Git repository, so Git isolates it.
	for (const std::string_view kind : {"git", "svn", "plain"})
	{
		const fs::path source = temp.root / std::string(kind);
		fs::create_directories(kind == "svn" ? source / ".svn" : source);
		UAM_ASSERT(uam::io::WriteTextFile(source / "keep.txt", "original"));
		if (kind == "git")
		{
			UAM_ASSERT(RunGitForTest(source, "init --template="));
			UAM_ASSERT(RunGitForTest(source, "config user.email uam@example.test"));
			UAM_ASSERT(RunGitForTest(source, "config user.name UAM"));
			UAM_ASSERT(RunGitForTest(source, "add keep.txt"));
			UAM_ASSERT(RunGitForTest(source, "commit -m baseline"));
		}
		uam::AppState app;
		app.data_root = temp.root / ("data-" + std::string(kind));
		app.settings.git_auto_worktree = false;
		ChatSession chat = ChatDomainService().CreateNewChat("", "codex-cli", false);
		chat.workspace_directory = source.string();
		const uam::VcsProvider* const expected = kind == "svn" ? &svn : &git;
		// A chat with no isolated or pending copy gets the default system without looking at the disk.
		UAM_ASSERT_EQ(&uam::IsolationProviderFor(app, chat), &git);
		// A pending copy is routed by the workspace it will be made from.
		ChatSession pending = chat;
		pending.workspace_isolation_kind = uam::paths::kPendingGitWorktreeIsolationKind;
		const uam::VcsProvider& isolating = uam::IsolationProviderFor(app, pending);
		UAM_ASSERT_EQ(&isolating, expected);
		const uam::GitWorktreeOperationResult created = isolating.CreateIsolation(app, chat);
		if (!created.ok) throw TestFailure(created.message);
		UAM_ASSERT_EQ(created.status.managed_repository, kind != "git");
		UAM_ASSERT_EQ(ReadFile(fs::path(chat.workspace_worktree_directory) / "keep.txt"), std::string("original"));
		// The isolated chat keeps routing to the system it was isolated from.
		UAM_ASSERT_EQ(&uam::IsolationProviderFor(app, chat), expected);
		const uam::GitWorktreeStatus status = isolating.IsolationStatus(app, chat);
		UAM_ASSERT(status.isolated);
		UAM_ASSERT_EQ(status.worktree_directory, chat.workspace_worktree_directory);
	}

	// Callers reach isolation through the provider, not GitWorktreeService by name.
	const fs::path src = fs::path(__FILE__).parent_path().parent_path() / "src";
	for (const char* file : {"cef/vcs_handlers.cpp", "app/chat_domain_service.cpp", "app/chat_lifecycle_service.cpp",
	         "app/worktree_launch_preparation_service.cpp", "common/runtime/terminal/terminal_launch.h"})
	{
		const std::string text = ReadFile(src / file);
		for (const char* direct : {"GitWorktreeService::CreateForChat", "GitWorktreeService::DiscardChatChanges", "GitWorktreeService::PortChatChanges",
		         "GitWorktreeService().Status(", "GitWorktreeService().PortCommittedChanges(", "GitWorktreeService().PrepareForChat(",
		         "GitWorktreeService().PrepareForFirstLaunch(", "GitWorktreeService().CreateBranchForChat(", "GitWorktreeService().RemoveUnusedBranchWorktree(",
		         "const uam::GitWorktreeService service;"})
			if (text.find(direct) != std::string::npos) throw TestFailure(std::string(file) + " calls " + direct);
	}
}

// Needs only the svn client tools, not SSH; RealSvnAvailable skips it where they are missing.
UAM_TEST(ReferenceContextCapturesSvnBranch)
{
	if (!RealSvnAvailable()) return;
	TempDir temp("uam-vcs-svn-reference");
	const fs::path root = fs::canonical(temp.root);
	const fs::path repository = root / "repository";
	const fs::path checkout = root / "checkout";
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest(repository.string())));
	const std::string url = SvnFileUrlForTest(repository);
	UAM_ASSERT(uam::RunSvn(root, {"mkdir", "--non-interactive", "-m", "layout", url + "/trunk"}).exit_code == 0);
	UAM_ASSERT(uam::RunSvn(root, {"checkout", "--non-interactive", url + "/trunk", checkout.string()}).exit_code == 0);
	uam::AppState snapshot;
	snapshot.settings.svn_enabled = true;
	ChatSession chat;
	chat.id = "chat-1";
	chat.workspace_directory = uam::paths::Utf8PathString(checkout);

	// An SVN working copy is referenced by its revision, read through the SVN provider rather than refused as "not Git".
	const uam::VcsChatReference branch = uam::CaptureVcsChatReference(snapshot, chat, "branch");
	if (!branch.ok) throw TestFailure(branch.error);
	UAM_ASSERT_EQ(branch.type, uam::VcsType::Svn);
	UAM_ASSERT_EQ(branch.branch_name, std::string("1"));
	UAM_ASSERT(fs::equivalent(uam::paths::PathFromUtf8(branch.workspace_directory), checkout));
	UAM_ASSERT(branch.worktree_directory.empty());
	// SVN declares no worktree a reference can name, so that kind is refused with its reason.
	const uam::VcsChatReference worktree = uam::CaptureVcsChatReference(snapshot, chat, "worktree");
	UAM_ASSERT(!worktree.ok);
	UAM_ASSERT(!worktree.conflict);
	UAM_ASSERT_EQ(worktree.error, std::string(uam::VcsProviderFor(uam::VcsType::Svn).WorktreeReferenceRefusal()));

	// Git keeps its named-branch and worktree references.
	if (!GitAvailableForTests()) return;
	const fs::path git_root = root / "git";
	fs::create_directories(git_root);
	UAM_ASSERT(uam::io::WriteTextFile(git_root / "keep.txt", "original"));
	UAM_ASSERT(RunGitForTest(git_root, "init --template="));
	UAM_ASSERT(RunGitForTest(git_root, "checkout -b reference-line"));
	UAM_ASSERT(RunGitForTest(git_root, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(git_root, "config user.name UAM"));
	UAM_ASSERT(RunGitForTest(git_root, "add keep.txt"));
	UAM_ASSERT(RunGitForTest(git_root, "commit -m baseline"));
	chat.workspace_directory = uam::paths::Utf8PathString(git_root);
	const uam::VcsChatReference git_branch = uam::CaptureVcsChatReference(snapshot, chat, "branch");
	if (!git_branch.ok) throw TestFailure(git_branch.error);
	UAM_ASSERT_EQ(git_branch.type, uam::VcsType::Git);
	UAM_ASSERT_EQ(git_branch.branch_name, std::string("reference-line"));
	const uam::VcsChatReference git_worktree = uam::CaptureVcsChatReference(snapshot, chat, "worktree");
	if (!git_worktree.ok) throw TestFailure(git_worktree.error);
	UAM_ASSERT_EQ(git_worktree.worktree_directory, git_worktree.workspace_directory);
}

UAM_TEST(GitCommitFromASubfolderCommitsTheRootsFile)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-subfolder";
		StartGitRepository(repository, {{"app.txt", "root\n"}, {"sub/app.txt", "sub\n"}, {"other.txt", "other\n"}});
		UAM_ASSERT(uam::io::WriteTextFile(repository / "app.txt", "root changed\n"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "sub" / "app.txt", "sub changed\n"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "other.txt", "other changed\n"));
		chat.workspace_directory = uam::paths::Utf8PathString(repository / "sub");

		CommitOk(app, chat, "root file", {"app.txt"});
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"M app.txt"}));
		CommitOk(app, chat, "file above the workspace", {"other.txt"});
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"M other.txt"}));

		// A selection that is not a listed change is refused before anything is staged.
		const std::string head = GitText(repository, {"rev-parse", "HEAD"});
		const uam::VcsCommitResult stale = uam::VcsCommitService().Commit(app, chat, uam::VcsType::Git, "stale", {"sub/app.txt", "app.txt"});
		UAM_ASSERT(!stale.ok);
		UAM_ASSERT_EQ(stale.error, std::string("A selected file is no longer changed: app.txt"));
		UAM_ASSERT_EQ(GitText(repository, {"rev-parse", "HEAD"}), head);
		UAM_ASSERT(GitText(repository, {"diff", "--cached", "--name-only"}).empty());
	});
}

UAM_TEST(GitCommitRecordsStagedRenamesCopiesAndDeletionsWhole)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-staged";
		const std::string text = "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\n";
		StartGitRepository(repository, {{"old.txt", text}, {"source.txt", "copy " + text}, {"gone.txt", "gone\n"}, {"untrack.txt", "kept on disk\n"}, {"missing.txt", "missing\n"}, {"kept.txt", "kept\n"}});
		UAM_ASSERT(RunGitForTest(repository, "config status.renames copies"));
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		UAM_ASSERT(RunGitForTest(repository, "mv old.txt new.txt"));
		UAM_ASSERT(RunGitForTest(repository, "rm -q gone.txt"));
		UAM_ASSERT(RunGitForTest(repository, "rm -q --cached untrack.txt"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "kept.txt", "staged, not selected\n"));
		UAM_ASSERT(RunGitForTest(repository, "add kept.txt"));
		fs::remove(repository / "missing.txt");

		CommitOk(app, chat, "rename", {"new.txt"});
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"A new.txt", "D old.txt"}));
		CommitOk(app, chat, "delete", {"gone.txt", "missing.txt", "untrack.txt"});
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"D gone.txt", "D missing.txt", "D untrack.txt"}));
		UAM_ASSERT_EQ(ReadFile(repository / "untrack.txt"), std::string("kept on disk\n"));
		UAM_ASSERT((ChangedPaths(uam::VcsCommitService().Status(app, chat, uam::VcsType::Git, false)) == std::vector<std::string>{"kept.txt", "untrack.txt"}));

		// A copy's source is a change of its own.
		UAM_ASSERT(uam::io::WriteTextFile(repository / "copied.txt", "copy " + text));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "source.txt", "copy " + text + "nine\n"));
		UAM_ASSERT(RunGitForTest(repository, "add copied.txt source.txt"));
		CommitOk(app, chat, "copy", {"copied.txt"});
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"A copied.txt"}));

		// What was staged but not selected is still staged.
		UAM_ASSERT_EQ(GitText(repository, {"diff", "--cached", "--name-only"}), std::string("kept.txt\nsource.txt\n"));
	});
}

UAM_TEST(GitCommitTakesFoldersReplacedByLinksAndFilesReplacedByFolders)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-replaced";
		StartGitRepository(repository, {{"folder/a.txt", "a\n"}, {"folder/b.txt", "b\n"}, {"moved/a.txt", "a\n"}, {"file", "file\n"}});
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		fs::remove_all(repository / "folder");
		std::error_code link_error;
		// The link leads to a folder with the same names, so every old path still seems to be there.
		fs::create_directory_symlink("moved", repository / "folder", link_error);
		if (link_error) return; // Windows without permission to create links.
		fs::remove(repository / "file");
		fs::create_directories(repository / "file");
		UAM_ASSERT(uam::io::WriteTextFile(repository / "file" / "inside.txt", "inside\n"));

		CommitOk(app, chat, "replaced", ChangedPaths(uam::VcsCommitService().Status(app, chat, uam::VcsType::Git, false)));
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"A folder", "D folder/a.txt", "D folder/b.txt", "D file", "A file/inside.txt"}));
		UAM_ASSERT(GitText(repository, {"status", "--porcelain"}).empty());
	});
}

UAM_TEST(GitCommitKeepsTheMessageAsTyped)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-message";
		StartGitRepository(repository, {{"app.txt", "1\n"}});
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		UAM_ASSERT(uam::io::WriteTextFile(repository / "app.txt", "2\n"));
		const std::string message = "Caf\xC3\xA9 \"quoted\" 100% title\n\n- first line\n- second line\n# not a comment";
		CommitOk(app, chat, message, {"app.txt"});
		UAM_ASSERT_EQ(uam::strings::Trim(GitText(repository, {"log", "-1", "--format=%B"})), message);
	}, true);
}

UAM_TEST(GitCommitTakesMoreFilesThanACommandLineHolds)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-many";
		StartGitRepository(repository, {{"base.txt", "base\n"}});
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		// Past the 32,767 characters Windows gives a process, so neither a shell nor an argument list could carry them.
		// Together also past the 256 KiB an SSH host's runner takes in one write.
		const std::string folder = std::string(60, 'a') + "/" + std::string(60, 'b');
		fs::create_directories(repository / folder);
		std::vector<std::string> files;
		for (int index = 0; index < 1700; ++index)
		{
			files.push_back(folder + "/generated-file-with-a-long-name-" + std::to_string(index) + ".txt");
			UAM_ASSERT(uam::io::WriteTextFile(repository / files.back(), "x\n"));
		}
		UAM_ASSERT(uam::io::WriteTextFile(repository / "left.txt", "left\n"));
		CommitOk(app, chat, "many files", files);
		UAM_ASSERT_EQ(LastCommitChanges(repository).size(), files.size());
		UAM_ASSERT_EQ(GitText(repository, {"status", "--porcelain"}), std::string("?? left.txt\n"));
	}, true);
}

UAM_TEST(GitCommitAndCountsUseFileNamesExactly)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-names";
		const std::string accented = "caf\xC3\xA9/\xE2\x98\x83.txt";
		const std::string text = "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\n";
		StartGitRepository(repository, {{"app.txt", "1\n"}, {" app.txt", "1\n"}, {accented, "1\n"}, {"notes.txt", "1\n"}, {"old.txt", text}});
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		const std::string base = uam::strings::Trim(GitText(repository, {"rev-parse", "HEAD"}));
		const uam::VcsCommitService vcs;
		std::string error;
		if (!vcs.CaptureChatBaseline(app, chat, &error)) throw TestFailure(error);
		const std::string renamed = "r\xC3\xA9nam\xC3\xA9.txt";
		for (const std::string& path : {std::string("app.txt"), std::string(" app.txt"), accented, std::string("notes.txt")})
			UAM_ASSERT(uam::io::WriteTextFile(repository / uam::paths::PathFromUtf8(path), "2\n3\n"));
		(void)GitText(repository, {"mv", "old.txt", renamed});
		UAM_ASSERT(uam::io::WriteTextFile(repository / uam::paths::PathFromUtf8(renamed), text + "nine\n"));

		// Uncommitted changes, changes since a commit and changes since the chat started all count the same lines.
		for (const std::string& comparison : {std::string(), base, std::string("chat")})
		{
			const uam::VcsCommitStatus status = vcs.Status(app, chat, uam::VcsType::Git, true, comparison);
			if (!status.error.empty()) throw TestFailure(status.error);
			for (const auto& [path, additions, deletions] : std::vector<std::tuple<std::string, int, int>>{{" app.txt", 2, 1}, {accented, 2, 1}, {renamed, 1, 0}})
			{
				const auto file = std::ranges::find(status.changed_files, path, &uam::VcsChangedFile::path);
				UAM_ASSERT(file != status.changed_files.end());
				UAM_ASSERT_EQ(file->additions, additions);
				UAM_ASSERT_EQ(file->deletions, deletions);
			}
		}

		UAM_ASSERT(!vcs.Diff(app, chat, " app.txt", uam::VcsType::Git, &error).empty());
		UAM_ASSERT(error.empty());
		CommitOk(app, chat, "edge space", {"", " app.txt"});
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"M  app.txt"}));
		CommitOk(app, chat, "accents", {accented, renamed});
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"M " + accented, "A " + renamed, "D old.txt"}));
	});
}

UAM_TEST(GitCommitKeepsAStagedExecutableBitTheDiskDoesNotShow)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-mode";
		StartGitRepository(repository, {{"run.sh", "run\n"}});
		UAM_ASSERT(RunGitForTest(repository, "config core.fileMode false"));
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		UAM_ASSERT(uam::io::WriteTextFile(repository / "new.sh", "new\n"));
		UAM_ASSERT(RunGitForTest(repository, "add new.sh"));
		UAM_ASSERT(RunGitForTest(repository, "update-index --chmod=+x run.sh new.sh"));
		CommitOk(app, chat, "executable", {"run.sh", "new.sh"});
		UAM_ASSERT(GitText(repository, {"ls-tree", "HEAD", "run.sh"}).starts_with("100755 "));
		UAM_ASSERT(GitText(repository, {"ls-tree", "HEAD", "new.sh"}).starts_with("100755 "));
		UAM_ASSERT(GitText(repository, {"status", "--porcelain"}).empty());
	});
}

UAM_TEST(GitCommitIgnoresOnlyWhatStatusLeavesOut)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		// A file added despite an ignore rule is a listed change, and is not in the last commit yet.
		const fs::path repository = root / "commit-ignored";
		StartGitRepository(repository, {{".gitignore", "*.log\n"}});
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		UAM_ASSERT(uam::io::WriteTextFile(repository / "wanted.log", "wanted\n"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "ignored.log", "ignored\n"));
		UAM_ASSERT(RunGitForTest(repository, "add --force wanted.log"));
		CommitOk(app, chat, "forced", {"wanted.log"});
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"A wanted.log"}));
	});
}

#if !defined(_WIN32) && UAM_ENABLE_SSH
namespace
{
	/// Commits from the panel once for every gap between two of its Git commands, with someone else's commit in that gap; that one takes
	/// only its own file, or everything staged with `whole_index`. `tools` is on PATH.
	void CheckOtherCommitsAreKept(const uam::AppState& app, ChatSession& chat, const fs::path& root, const fs::path& tools, const std::vector<bool>& whole_indexes)
	{
		const fs::path repository = root / "other-commits";
		fs::remove(tools / "git");
		StartGitRepository(repository, {{"ours.txt", "0\n"}, {"theirs.txt", "0\n"}});
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		// Someone else commits right before the command that `turn` numbers, so each round tries the next gap between two commands.
		// The commands counted run from the check for a merge in progress to the summary of the new commit.
		const std::string turn = ShellQuoteForTest((root / "turn").string()), count = ShellQuoteForTest((root / "count").string()), all = ShellQuoteForTest((root / "all").string()), begun = ShellQuoteForTest((root / "begun").string());
		WriteGitWrapper(tools,
		    "*) case \"$*\" in *'--quiet --verify MERGE_HEAD') : > " + begun + ";; esac; if [ -e " + turn + " ] && [ -e " + begun + " ]; then n=$(($(cat " + count + ") + 1)); echo $n > " + count + "; if [ $n = $(cat " + turn + ") ]; then "
		    "(unset GIT_INDEX_FILE; cd " + ShellQuoteForTest(repository.string()) + " || exit; echo $n > theirs.txt; \"$real\" add theirs.txt; "
		    "if [ -e " + all + " ]; then \"$real\" commit -q -m theirs; else \"$real\" commit -q -m theirs -- theirs.txt; fi) || exit 99; fi; case \"$*\" in *--shortstat*) rm " + turn + ";; esac; fi;;");
		for (const bool whole_index : whole_indexes)
		{
			if (whole_index) UAM_ASSERT(uam::io::WriteTextFile(root / "all", ""));
			int gaps = 0;
			for (int round = 1;; ++round)
			{
				const std::string content = std::to_string(round) + (whole_index ? " all\n" : "\n"), subject = "ours " + std::to_string(round) + (whole_index ? " all" : "");
				UAM_ASSERT(uam::io::WriteTextFile(repository / "ours.txt", content));
				UAM_ASSERT(uam::io::WriteTextFile(root / "count", "0\n"));
				UAM_ASSERT(uam::io::WriteTextFile(root / "turn", std::to_string(round) + "\n"));
				const uam::VcsCommitResult result = uam::VcsCommitService().Commit(app, chat, uam::VcsType::Git, subject, {"ours.txt"});
				fs::remove(root / "turn");
				fs::remove(root / "begun");
				const bool interrupted = std::stoi(ReadFile(root / "count")) >= round;
				const std::string at = "round " + std::to_string(round) + (whole_index ? " (all staged): " : ": ");
				// A plain `git commit` takes everything staged, so it can take the selected file as well. Nothing is lost then.
				if (!result.ok && !(whole_index && interrupted && result.error.find("Another commit changed 'ours.txt' at the same moment") != std::string::npos)) throw TestFailure(at + result.error);
				if (interrupted && GitText(repository, {"show", "HEAD:theirs.txt"}) != std::to_string(round) + "\n") throw TestFailure(at + "the other commit was undone");
				if (GitText(repository, {"show", "HEAD:ours.txt"}) != content) throw TestFailure(at + "the selected file was not committed");
				if (result.ok && GitText(repository, {"log", "-1", "--format=", "--name-only", "--grep=^" + subject + "$"}) != "ours.txt\n") throw TestFailure(at + "the commit holds more than the selected file");
				if (!GitText(repository, {"status", "--porcelain"}).empty()) throw TestFailure(at + "the staging area does not match the commits");
				if (!interrupted) break;
				++gaps;
			}
			UAM_ASSERT(gaps > 8);
		}
	}
}

UAM_TEST(GitCommitKeepsACommitMadeAtAnyMomentDuringIt)
{
	if (!GitAvailableForTests()) return;
	TempDir tools("uam-vcs-other-commits"), temp("uam-vcs-commit");
	ScopedEnvVar path("PATH", tools.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
	uam::AppState app;
	ChatSession chat;
	app.data_root = temp.root / "data";
	chat.id = "local-commit-chat";
	CheckOtherCommitsAreKept(app, chat, temp.root, tools.root, {false, true});
}

UAM_TEST(RemoteGitCommitKeepsACommitMadeAtAnyMomentDuringIt)
{
	if (!GitAvailableForTests()) return;
	TempDir tools("uam-vcs-other-commits");
	RemoteVcsHost host(tools.root);
	CheckOtherCommitsAreKept(host.app, host.chat, host.temp.root, tools.root, {false}); // The steps are the same code; each round is slower.
}
#endif

#if !defined(_WIN32) && UAM_ENABLE_SSH
UAM_TEST(GitCommitIsRefusedWhenAnotherOneTouchesTheSelectionAtTheSameMoment)
{
	if (!GitAvailableForTests()) return;
	TempDir tools("uam-vcs-same-file");
	RemoteVcsHost host(tools.root);
	const fs::path repository = host.temp.root / "same-file", once = host.temp.root / "once";
	StartGitRepository(repository, {{"app.txt", "1\n"}, {"folder/old.txt", "old\n"}, {"other.txt", "1\n"}});
	host.chat.workspace_directory = repository.string();
	// The other commit is made elsewhere, as from another worktree: this workspace's staging area does not know it.
	const auto other_commit = [&](const std::string& path)
	{
		fs::remove(once);
		WriteGitWrapper(tools.root, "*\" update-ref -m \"*) if [ ! -e " + ShellQuoteForTest(once.string()) + " ]; then : > " + ShellQuoteForTest(once.string()) + "; "
		    "(export GIT_INDEX_FILE=" + ShellQuoteForTest((host.temp.root / "elsewhere").string()) + "; cd " + ShellQuoteForTest(repository.string()) + " && \"$real\" read-tree HEAD && "
		    "\"$real\" update-index --add --cacheinfo 100644,$(echo theirs | \"$real\" hash-object -w --stdin)," + path + " && \"$real\" commit -q -m theirs) || exit 99; fi;;");
	};
	const auto refused = [&](const std::string& subject, const std::vector<std::string>& files, const std::string& path)
	{
		const uam::VcsCommitResult result = uam::VcsCommitService().Commit(host.app, host.chat, uam::VcsType::Git, subject, files);
		UAM_ASSERT(!result.ok);
		if (result.error.find("Another commit changed '" + path + "' at the same moment, so nothing was committed.") == std::string::npos) throw TestFailure(result.error);
		UAM_ASSERT_EQ(GitText(repository, {"log", "-1", "--format=%s"}), std::string("theirs\n"));
		UAM_ASSERT_EQ(GitText(repository, {"show", "HEAD:" + path}), std::string("theirs\n"));
	};
	UAM_ASSERT(uam::io::WriteTextFile(repository / "app.txt", "ours\n"));
	other_commit("app.txt");
	refused("same file", {"app.txt"}, "app.txt");
	UAM_ASSERT_EQ(ReadFile(repository / "app.txt"), std::string("ours\n"));

	// A file that replaces a folder would also remove what was just added inside that folder.
	UAM_ASSERT(RunGitForTest(repository, "reset -q --hard"));
	fs::remove_all(repository / "folder");
	UAM_ASSERT(uam::io::WriteTextFile(repository / "folder", "a file now\n"));
	other_commit("folder/new.txt");
	refused("same folder", {"folder", "folder/old.txt"}, "folder/new.txt");
}
#endif

UAM_TEST(GitCommitIsSignedAndKeepsACommitMadeWhileItWaitsForTheSignature)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-signed";
		StartGitRepository(repository, {{"ours.txt", "1\n"}, {"theirs.txt", "1\n"}});
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		// Stands in for gpg: someone else commits while it runs, the first time.
		UAM_ASSERT(uam::io::WriteTextFile(root / "sign",
		    "#!/bin/sh\ncat > /dev/null\nunset GIT_INDEX_FILE\nif [ ! -e ../signed ]; then\n\t: > ../signed\n\techo 2 > theirs.txt\n\tgit -c commit.gpgsign=false commit -q -m theirs -- theirs.txt >&2 || exit 1\nfi\n"
		    "printf '\\n[GNUPG:] SIG_CREATED D 1 8 00 1 UAM\\n' >&2\nprintf -- '-----BEGIN PGP SIGNATURE-----\\n\\nstand-in\\n-----END PGP SIGNATURE-----\\n'\n"));
		fs::permissions(root / "sign", fs::perms::owner_all);
		(void)GitText(repository, {"config", "gpg.program", uam::paths::Utf8PathString(root / "sign")});
		(void)GitText(repository, {"config", "user.signingkey", "UAM"});
		(void)GitText(repository, {"config", "commit.gpgsign", "true"});
		UAM_ASSERT(uam::io::WriteTextFile(repository / "ours.txt", "2\n"));
		CommitOk(app, chat, "ours", {"ours.txt"});
		UAM_ASSERT(fs::exists(root / "signed"));
		UAM_ASSERT_EQ(GitText(repository, {"log", "--no-show-signature", "--format=%s"}), std::string("ours\ntheirs\nbase\n"));
		UAM_ASSERT((LastCommitChanges(repository) == std::set<std::string>{"M ours.txt"}));
		UAM_ASSERT(GitText(repository, {"cat-file", "commit", "HEAD"}).find("\ngpgsig -----BEGIN PGP SIGNATURE-----\n") != std::string::npos);
		UAM_ASSERT(GitText(repository, {"status", "--porcelain"}).empty());
	});
}

UAM_TEST(FailedGitCommitTakesBackOnlyItsOwnStaging)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		for (const bool other_commit : {false, true})
		{
			const fs::path repository = root / (other_commit ? "commit-failed-behind" : "commit-failed");
			StartGitRepository(repository, {{"partly.txt", "1\n"}, {"again.txt", "1\n"}, {"gone.txt", "1\n"}, {"kept.txt", "1\n"}, {"late.txt", "1\n"}, {"folder/a.txt", "1\n"}, {"other.txt", "1\n"}});
			chat.workspace_directory = uam::paths::Utf8PathString(repository);
			for (const char* path : {"partly.txt", "kept.txt"}) UAM_ASSERT(uam::io::WriteTextFile(repository / path, "staged before\n"));
			UAM_ASSERT(RunGitForTest(repository, "add partly.txt kept.txt"));
			for (const char* path : {"partly.txt", "again.txt", "new.txt"}) UAM_ASSERT(uam::io::WriteTextFile(repository / path, "selected\n"));
			UAM_ASSERT(RunGitForTest(repository, "add --intent-to-add new.txt"));
			fs::remove(repository / "gone.txt");
			fs::remove_all(repository / "folder");
			UAM_ASSERT(uam::io::WriteTextFile(repository / "folder", "a file now\n"));
			// Stands in for gpg: someone else stages files while it runs, one of them selected, edits them again, and then it fails.
			UAM_ASSERT(uam::io::WriteTextFile(root / "sign",
			    "#!/bin/sh\ncat > /dev/null\nunset GIT_INDEX_FILE\nfor f in late.txt again.txt; do echo 'staged meanwhile' > $f; git add $f || exit 1; echo 'edited since' > $f; done\n" +
			    std::string(other_commit ? "echo 2 > other.txt\ngit -c commit.gpgsign=false commit -q -m theirs -- other.txt || exit 1\n" : "") + "echo 'no signature' >&2\nexit 1\n"));
			fs::permissions(root / "sign", fs::perms::owner_all);
			(void)GitText(repository, {"config", "gpg.program", uam::paths::Utf8PathString(root / "sign")});
			(void)GitText(repository, {"config", "user.signingkey", "UAM"});
			(void)GitText(repository, {"config", "commit.gpgsign", "true"});

			const uam::VcsCommitResult result = uam::VcsCommitService().Commit(app, chat, uam::VcsType::Git, "unsigned", {"partly.txt", "again.txt", "new.txt", "gone.txt", "folder"});
			UAM_ASSERT(!result.ok);
			if (result.error.find("no signature") == std::string::npos || result.error.find("staging area") != std::string::npos) throw TestFailure(result.error);
			UAM_ASSERT_EQ(GitText(repository, {"log", "-1", "--format=%s"}), std::string(other_commit ? "theirs\n" : "base\n"));
			UAM_ASSERT_EQ(GitText(repository, {"show", ":partly.txt"}), std::string("staged before\n"));
			UAM_ASSERT_EQ(GitText(repository, {"show", ":kept.txt"}), std::string("staged before\n"));
			UAM_ASSERT_EQ(GitText(repository, {"show", ":late.txt"}), std::string("staged meanwhile\n"));
			UAM_ASSERT_EQ(GitText(repository, {"show", ":again.txt"}), std::string("staged meanwhile\n"));
			UAM_ASSERT_EQ(GitText(repository, {"status", "--porcelain"}), std::string("MM again.txt\n D folder/a.txt\n D gone.txt\nM  kept.txt\nMM late.txt\n A new.txt\nMM partly.txt\n?? folder\n"));
			UAM_ASSERT_EQ(ReadFile(repository / "late.txt"), std::string("edited since\n"));
		}
	});
}

UAM_TEST(GitCommitClearsTheMessageASquashLeft)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-squash";
		StartGitRepository(repository, {{"app.txt", "1\n"}});
		UAM_ASSERT(RunGitForTest(repository, "checkout -q -b side"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "app.txt", "2\n"));
		UAM_ASSERT(RunGitForTest(repository, "commit -q -am side"));
		UAM_ASSERT(RunGitForTest(repository, "checkout -q -"));
		UAM_ASSERT(RunGitForTest(repository, "merge -q --squash side"));
		UAM_ASSERT(fs::exists(repository / ".git" / "SQUASH_MSG"));
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		CommitOk(app, chat, "squashed", {"app.txt"});
		// Git would offer it as the message of the next, unrelated commit.
		UAM_ASSERT(!fs::exists(repository / ".git" / "SQUASH_MSG"));
		UAM_ASSERT_EQ(uam::strings::Trim(GitText(repository, {"log", "-g", "-1", "--format=%gs"})), std::string("commit: squashed"));
	});
}

UAM_TEST(GitCommitOfSelectedFilesIsRefusedDuringACherryPick)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "commit-cherry-pick";
		StartGitRepository(repository, {{"shared.txt", "base\n"}, {"other.txt", "base\n"}});
		UAM_ASSERT(RunGitForTest(repository, "checkout -b side"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "shared.txt", "side\n"));
		UAM_ASSERT(RunGitForTest(repository, "commit -am side"));
		UAM_ASSERT(RunGitForTest(repository, "checkout -"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "shared.txt", "ours\n"));
		UAM_ASSERT(RunGitForTest(repository, "commit -am ours"));
		UAM_ASSERT(!RunGitForTest(repository, "cherry-pick side"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "other.txt", "changed\n"));
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		const std::string head = GitText(repository, {"rev-parse", "HEAD"});
		const std::string staged = GitText(repository, {"ls-files", "--stage"});

		const auto refused = [&](const std::string& path, const std::string& reason)
		{
			const uam::VcsCommitResult result = uam::VcsCommitService().Commit(app, chat, uam::VcsType::Git, "partial", {path});
			UAM_ASSERT(!result.ok);
			UAM_ASSERT(result.error.find(reason) != std::string::npos);
			UAM_ASSERT_EQ(GitText(repository, {"rev-parse", "HEAD"}), head);
			UAM_ASSERT_EQ(GitText(repository, {"ls-files", "--stage"}), staged);
		};
		refused("shared.txt", "Resolve the conflict in 'shared.txt'");
		refused("other.txt", "cherry-pick or rebase is in progress");
	});
}

UAM_TEST(GitCountsCompareOnlyListedRenamesWithTheirOldName)
{
	ForLocalAndRemoteGit([](const uam::AppState& app, ChatSession& chat, const fs::path& root)
	{
		const fs::path repository = root / "count-renames";
		const std::string text = "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\n";
		StartGitRepository(repository, {{"half.txt", "half " + text}, {"whole.txt", text}});
		chat.workspace_directory = uam::paths::Utf8PathString(repository);
		// Only the new name is staged, so status lists an added and a deleted file.
		fs::rename(repository / "half.txt", repository / "half-new.txt");
		UAM_ASSERT(uam::io::WriteTextFile(repository / "half-new.txt", "half " + text + "nine\n"));
		UAM_ASSERT(RunGitForTest(repository, "add half-new.txt"));
		UAM_ASSERT(RunGitForTest(repository, "mv whole.txt whole-new.txt"));
		UAM_ASSERT(uam::io::WriteTextFile(repository / "whole-new.txt", text + "nine\n"));

		const uam::VcsCommitStatus status = uam::VcsCommitService().Status(app, chat, uam::VcsType::Git);
		if (!status.error.empty()) throw TestFailure(status.error);
		std::map<std::string, std::string> counts;
		for (const uam::VcsChangedFile& file : status.changed_files)
			counts[file.path] = uam::strings::Trim(file.status) + " +" + std::to_string(file.additions) + " -" + std::to_string(file.deletions);
		UAM_ASSERT((counts == std::map<std::string, std::string>{{"half-new.txt", "A +9 -0"}, {"half.txt", "D +0 -8"}, {"whole-new.txt", "RM +1 -0"}}));
	});
}

#if !defined(_WIN32)
namespace
{
	/// Runs `check` for a new SVN working copy on this computer and, where the test runner exists, for one on an SSH host. svn is held to a
	/// Windows command line. The workspace is a folder inside the working copy, which holds the committed `tracked.txt`.
	void ForLocalAndRemoteSvn(const std::function<void(const uam::AppState& app, ChatSession& chat, const fs::path& root, const fs::path& workspace)>& check)
	{
		if (!RealSvnAvailable()) return;
		TempDir wrappers("uam-svn-limits");
		WriteWindowsLimitsWrapper(wrappers.root, "svn");
		ScopedEnvVar path("PATH", wrappers.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
		const auto run = [&](uam::AppState& app, ChatSession& chat, const fs::path& root)
		{
			const auto svn = [&](const fs::path& cwd, const std::vector<std::string>& args) { UAM_ASSERT(uam::vcs_command::CommandSucceeded(uam::RunSvn(cwd, args))); };
			UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest((root / "repository").string())));
			svn(root, {"checkout", "--non-interactive", "file://" + uam::paths::Utf8PathString(root / "repository"), "checkout"});
			const fs::path workspace = root / "checkout" / "workspace";
			fs::create_directories(workspace);
			UAM_ASSERT(uam::io::WriteTextFile(workspace / "tracked.txt", "1\n"));
			svn(root / "checkout", {"add", "--non-interactive", "--", "workspace"});
			svn(root / "checkout", {"commit", "--non-interactive", "-m", "base"});
			app.settings.svn_enabled = true;
			app.settings.git_enabled = false;
			chat.workspace_directory = uam::paths::Utf8PathString(workspace);
			check(app, chat, root, workspace);
		};
		{
			TempDir temp("uam-svn-commit");
			uam::AppState app;
			ChatSession chat;
			app.data_root = temp.root / "data";
			chat.id = "local-svn-chat";
			run(app, chat, temp.root);
		}
#if UAM_ENABLE_SSH
		RemoteVcsHost host(wrappers.root);
		run(host.app, host.chat, host.temp.root);
#endif
	}
}

UAM_TEST(SvnCommitTakesMoreFilesThanACommandLineHolds)
{
	ForLocalAndRemoteSvn([](const uam::AppState& app, ChatSession& chat, const fs::path& root, const fs::path& workspace)
	{
		const uam::VcsCommitService vcs;
		const auto changed = [&]
		{
			const uam::VcsCommitStatus status = vcs.Status(app, chat, uam::VcsType::Svn, false);
			if (!status.error.empty()) throw TestFailure(status.error);
			return ChangedPaths(status);
		};
		// Names svn would read as an option or a revision, or in another encoding.
		std::vector<std::string> names{"-dash.txt", "--targets", "at@2.txt", "end@", "sp ace.txt", "#hash.txt", "caf\xC3\xA9-\xE2\x98\x83.txt"};
		for (int index = 0; index < 300; ++index) names.push_back("generated-file-with-a-long-name-" + std::to_string(index) + ".txt");
		fs::create_directories(workspace / "many");
		for (const std::string& name : names) UAM_ASSERT(uam::io::WriteTextFile(workspace / "many" / uam::paths::PathFromUtf8(name), "x\n"));
		for (const char* name : {"-top.txt", "left.txt"}) UAM_ASSERT(uam::io::WriteTextFile(workspace / name, "x\n"));

		// A refused commit leaves every file scheduled as a row of its own, and those commit too.
		const fs::path refuse = root / "refuse";
		const fs::path hook = root / "repository" / "hooks" / "pre-commit";
		UAM_ASSERT(uam::io::WriteTextFile(refuse, "refuse\n"));
		UAM_ASSERT(uam::io::WriteTextFile(hook, "#!/bin/sh\n[ ! -f " + ShellQuoteForTest(refuse.string()) + " ] || { echo not today >&2; exit 1; }\n"));
		fs::permissions(hook, fs::perms::owner_all);
		const uam::VcsCommitResult refused = vcs.Commit(app, chat, uam::VcsType::Svn, "many files", {"many", "-top.txt"});
		UAM_ASSERT(!refused.ok);
		if (refused.error.find("not today") == std::string::npos) throw TestFailure(refused.error);
		const fs::path temporary = root / "checkout" / ".svn" / "tmp";
		UAM_ASSERT(fs::is_empty(temporary));
		fs::remove(refuse);

		std::vector<std::string> rows = changed();
		UAM_ASSERT_EQ(rows.size(), names.size() + 3);
		std::erase(rows, "left.txt");
		const std::string message = "Caf\xC3\xA9\n\n- second line";
		const uam::VcsCommitResult committed = vcs.Commit(app, chat, uam::VcsType::Svn, message, rows);
		if (!committed.ok) throw TestFailure(committed.error);
		UAM_ASSERT(changed() == std::vector<std::string>{"left.txt"});
		UAM_ASSERT(fs::is_empty(temporary));
		UAM_ASSERT(uam::RunSvn(workspace, {"log", "--non-interactive", "-l", "1", "-r", "HEAD"}).output.find(message) != std::string::npos);
	});
}

#if UAM_ENABLE_SSH
UAM_TEST(RemoteSvnCommitThatLosesItsConnectionLeavesNoListFile)
{
	if (!RealSvnAvailable()) return;
	TempDir tools("uam-svn-drop");
	const std::string real = ResolvedTool("svn");
	RemoteVcsHost host(tools.root);
	const fs::path checkout = host.temp.root / "checkout";
	const std::string listed = ShellQuoteForTest((host.temp.root / "listed").string());
	UAM_ASSERT(uam::io::WriteTextFile(tools.root / "svn", "#!/bin/sh\nif [ \"$1\" = commit ]; then cat " + ShellQuoteForTest((checkout / ".svn" / "tmp").string()) + "/* > " + listed + "; sleep 0.3; " + DropConnection(host) + "; sleep 2; exit 0; fi\nexec \"" + real + "\" \"$@\"\n"));
	fs::permissions(tools.root / "svn", fs::perms::owner_all);
	UAM_ASSERT(RunTestCommand("svnadmin create " + ShellQuoteForTest((host.temp.root / "repository").string())));
	UAM_ASSERT(uam::vcs_command::CommandSucceeded(uam::RunSvn(host.temp.root, {"checkout", "--non-interactive", "file://" + uam::paths::Utf8PathString(host.temp.root / "repository"), "checkout"})));
	std::vector<std::string> files;
	for (int index = 0; index < 250; ++index)
	{
		files.push_back("f" + std::to_string(index) + ".txt");
		UAM_ASSERT(uam::io::WriteTextFile(checkout / files.back(), "x\n"));
	}
	host.chat.workspace_directory = uam::paths::Utf8PathString(checkout);
	const ScopedReconnectWindow no_reconnect(std::chrono::milliseconds(0));
	UAM_ASSERT(!uam::VcsCommitService().Commit(host.app, host.chat, uam::VcsType::Svn, "drop", files).ok);
	UAM_ASSERT(ReadFile(host.temp.root / "listed").find("f249.txt@\n") != std::string::npos);
	UAM_ASSERT(fs::is_empty(checkout / ".svn" / "tmp"));
}
#endif

UAM_TEST(SvnCommitTakesALinkThatLeadsNowhere)
{
	ForLocalAndRemoteSvn([](const uam::AppState& app, ChatSession& chat, const fs::path&, const fs::path& workspace)
	{
		fs::create_symlink("gone", workspace / "link");
		fs::create_directories(workspace / "folder");
		fs::create_symlink("../gone", workspace / "folder" / "link");
		const uam::VcsCommitResult committed = uam::VcsCommitService().Commit(app, chat, uam::VcsType::Svn, "links", {"link", "folder"});
		if (!committed.ok) throw TestFailure(committed.error);
		UAM_ASSERT(ChangedPaths(committed.status).empty());
		UAM_ASSERT_EQ(uam::RunSvn(workspace, {"cat", "--non-interactive", "-r", "HEAD", "--", "link"}).output, std::string("link gone"));
		UAM_ASSERT_EQ(uam::RunSvn(workspace, {"cat", "--non-interactive", "-r", "HEAD", "--", "folder/link"}).output, std::string("link ../gone"));
	});
}
#endif
