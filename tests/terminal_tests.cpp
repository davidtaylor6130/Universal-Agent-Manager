#include "app/worktree_launch_preparation_service.h"
#include "common/runtime/terminal/terminal_output_cursor.h"
#include "test_harness.h"
#include "app/runtime_activity.h"
#include "app/chat_lifecycle_service.h"

#include <cstdlib>
#include <fstream>

#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/utils/command_line_words.h"
#include "common/runtime/terminal/terminal_launch.h"
#include "app/agent_definition_service.h"
#include "common/provider/provider_setup.h"
#include "common/provider/provider_runtime.h"
#include "common/provider/provider_native_context.h"
#include "common/chat/staged_attachment_discard.h"
#include "remote/runner_client.h"
#include "remote/runner_service_posix.h"

#if defined(__APPLE__)
#include <cerrno>
#include <cstdio>
#include <signal.h>
#include <termios.h>
#include <unistd.h>
#endif

using namespace uam_test;


std::optional<int> RunOpenCodeSessionCreateFixtureIfRequested(int argc, char* argv[])
{
	if (argc >= 2 && std::string_view(argv[1]) == "--uam-test-side-codex-context")
	{
		std::string line;
		while (std::getline(std::cin, line))
		{
			const nlohmann::json request = nlohmann::json::parse(line);
			if (!request.contains("id")) continue;
			nlohmann::json result = nlohmann::json::object();
			const std::string method = request.value("method", "");
			if (method == "thread/start") result["thread"]["id"] = "11111111-2222-4333-8444-555555555555";
			else if (method == "thread/inject_items")
			{
				const std::optional<std::string> captured = uam::env::GetNonEmptyString("UAM_TEST_SIDE_CONTEXT_CAPTURE");
				if (!captured || !uam::io::WriteTextFile(*captured, request["params"].dump())) return 12;
			}
			else if (method != "initialize") return 11;
			std::cout << nlohmann::json{{"id", request["id"]}, {"result", result}}.dump() << std::endl;
		}
		return 0;
	}
	if (argc == 4 && std::string_view(argv[1]) == "--uam-test-codex-native-context-probe")
	{
		const fs::path directory = uam::paths::PathFromUtf8(argv[2]);
		std::vector<std::string> command{"codex", "--no-alt-screen"};
		if (std::string_view(argv[3]) != "default") command.insert(command.end(), {"-p", argv[3]});
		std::string error;
		if (!uam::provider_native_context::ImportCodexContext(PlatformServicesFactory::Instance().process_service,
		    command, directory, {}, directory / "conversation.md", error))
		{
			std::cerr << error << std::endl;
			return 1;
		}
		std::cout << command[2] << std::endl;
		return 0;
	}
	if (argc >= 2 && (std::string_view(argv[1]) == "--uam-test-codex-context-config" || std::string_view(argv[1]) == "--uam-test-codex-context-stall" || std::string_view(argv[1]) == "--uam-test-codex-context-reject" || std::string_view(argv[1]) == "--uam-test-codex-context-invalid"))
	{
		if (std::find(argv, argv + argc, std::string_view("prompt-input")) != argv + argc)
		{
			nlohmann::json content = nlohmann::json::array();
			if (std::find(argv, argv + argc, std::string_view("developer_instructions=\"\"")) == argv + argc)
				content.push_back({{"type", "input_text"}, {"text", "Keep the synthetic profile instruction quince."}});
			content.push_back({{"type", "input_text"}, {"text", "Native policy preserved."}});
			std::cout << nlohmann::json::array({{{"role", "developer"}, {"content", content}}}).dump() << std::endl;
			return 0;
		}
		std::string line;
		while (std::getline(std::cin, line))
		{
			const nlohmann::json request = nlohmann::json::parse(line);
			if (std::string_view(argv[1]) == "--uam-test-codex-context-stall") continue;
			if (!request.contains("id")) continue;
			nlohmann::json result = nlohmann::json::object();
			const std::string method = request.value("method", "");
			if (method == "initialize" && !request["params"]["capabilities"].value("experimentalApi", false)) return 9;
			if (method == "thread/start")
			{
				if ((uam::env::GetNonEmptyString("UAM_TEST_EXPECT_PROFILE").has_value() && !request["params"].contains("developerInstructions")) ||
				    (request["params"].contains("developerInstructions") && request["params"]["developerInstructions"] != "Keep the synthetic profile instruction quince.")) return 12;
				result["thread"]["id"] = std::string_view(argv[1]) == "--uam-test-codex-context-invalid" ? "invalid-id" : "11111111-2222-4333-8444-555555555555";
			}
			if (method == "thread/inject_items")
			{
				if (std::string_view(argv[1]) == "--uam-test-codex-context-reject")
				{
					std::cout << nlohmann::json{{"id", request["id"]}, {"error", {{"code", -32601}, {"message", "Unsupported import"}}}}.dump() << std::endl;
					continue;
				}
				if (request["params"]["threadId"] != "11111111-2222-4333-8444-555555555555" ||
				    request["params"]["items"][0]["role"] != "assistant" ||
				    request["params"]["items"][0]["content"][0]["text"].get<std::string>().empty()) return 10;
			}
			else if (method != "initialize" && method != "thread/start") return 11;
			std::cout << nlohmann::json{{"id", request["id"]}, {"result", result}}.dump() << std::endl;
		}
		return 0;
	}
	if (argc == 4 && std::string_view(argv[1]) == "--uam-test-native-status")
	{
		const bool codex = std::string_view(argv[2]) == uam::provider_ids::kCodexCli;
		std::cout << (codex ? "OpenAI Codex (v0.159.2)\x1b]0;owned-fixture\a\n› Ask Codex to do anything\n" : "Type your message or @path/to/file\n") << std::flush;
		std::string line;
		while (std::getline(std::cin, line))
		{
			line = uam::strings::Trim(line);
			if (line == (codex ? "/status" : "/stats session"))
				std::cout << (codex ? "OpenAI Codex (v0.159.2)\n  Session: " : "Session Stats\nInteraction Summary\nSession ID: ") << argv[3] << "\nToken usage: 0 total\n" << std::flush;
			else std::cout << "USER-INPUT:" << line << "\n" << std::flush;
		}
		return 0;
	}
	if (argc >= 2 && std::string_view(argv[1]) == "--uam-test-opencode-terminal")
	{
		const char* cwd_marker = std::getenv("UAM_TEST_WORKTREE_CWD_MARKER");
		if (cwd_marker != nullptr && !uam::io::WriteTextFile(cwd_marker, uam::paths::Utf8PathString(fs::current_path()))) return 9;
		std::string line;
		while (std::getline(std::cin, line)) {}
		return 0;
	}
	if (argc != 5 || std::string_view(argv[1]) != "--uam-test-opencode-create" || std::string_view(argv[4]) != "acp") return std::nullopt;
	const std::string mode = argv[2];
	const fs::path marker = argv[3];
	const char* fixture_env = std::getenv("UAM_TEST_SESSION_CREATE");
	if (fixture_env == nullptr || std::string_view(fixture_env) != "isolated") return 8;
	std::string line;
	if (!std::getline(std::cin, line)) return 2;
	const nlohmann::json initialize = nlohmann::json::parse(line);
	if (initialize.value("method", "") != "initialize" || initialize["id"] != 1) return 3;
	if (mode == "eof") return 0;
	if (mode == "unsupported")
	{
		std::cout << R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":2}})" << std::endl;
		while (std::getline(std::cin, line)) {}
		return 0;
	}
	std::cout << R"({"jsonrpc":"2.0","id":99,"error":{"message":"unrelated"}})" << '\n';
	std::cout << R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1}})" << std::endl;
	if (!std::getline(std::cin, line)) return 4;
	const nlohmann::json request = nlohmann::json::parse(line);
	if (request.value("method", "") != "session/new" || request["id"] != 2 ||
	    !fs::equivalent(uam::paths::PathFromUtf8(request["params"]["cwd"].get<std::string>()), fs::current_path()) ||
	    request["params"]["mcpServers"] != nlohmann::json::array()) return 5;
	if (!uam::io::WriteTextFile(marker, "ready")) return 6;
	if (mode == "error") std::cout << R"({"jsonrpc":"2.0","id":2,"error":{"message":"fixture rejected"}})" << std::endl;
	else if (mode == "invalid") std::cout << R"({"jsonrpc":"2.0","id":2,"result":{"sessionId":"../invalid"}})" << std::endl;
	else if (mode != "cancel") std::cout << R"({"jsonrpc":"2.0","id":2,"result":{"sessionId":"ses_fixture123"}})" << std::endl;
	while (std::getline(std::cin, line)) {}
	if (mode == "teardown_noise")
	{
		if (!uam::io::WriteTextFile(marker, "closed")) return 6;
		std::cout << "shutdown diagnostic\n" << std::flush;
		return 0;
	}
	if (mode == "success" || mode == "teardown_error") return uam::io::WriteTextFile(marker, "closed") && mode == "success" ? 0 : 7;
	return 0;
}

UAM_TEST(OpenCodeWorkerKeepsOptionLikePromptsAsMessageText)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	ProviderProfile profile = ProviderProfileStore::DefaultOpenCodeProfile();
	profile.interactive_command = "custom-opencode --print-logs";
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(profile);
	const AppSettings settings;
	for (const std::string& prompt : {"--help", "-m unexpected", "ordinary message"})
	{
		const std::vector<std::string> argv = runtime.BuildWorkerArgv(profile, settings, prompt, "provider/model");
		UAM_ASSERT(argv.size() >= 4);
		UAM_ASSERT_EQ(argv[0], std::string("custom-opencode"));
		UAM_ASSERT_EQ(argv[1], std::string("--print-logs"));
		UAM_ASSERT_EQ(argv[2], std::string("run"));
		UAM_ASSERT_EQ(argv[argv.size() - 2], std::string("--"));
		UAM_ASSERT_EQ(argv.back(), prompt);
	}
	const ChatSession chat;
	const std::vector<std::string> discovery = runtime.BuildNativeDiscoveryArgv(profile);
	UAM_ASSERT_EQ(discovery, (std::vector<std::string>{"custom-opencode", "--print-logs", "session", "list", "--format", "json", "--pure", "--max-count", "200"}));
	const std::vector<std::string> structured = runtime.BuildStructuredLaunchArgv(profile, chat);
	UAM_ASSERT_EQ(structured, (std::vector<std::string>{"custom-opencode", "--print-logs", "acp"}));
#endif
}

UAM_TEST(OpenCodeNativeSessionCreationCorrelatesResponsesAndStopsOnFailure)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	TempDir temp("uam-opencode-create");
	ScopedEnvVar fixture_env("UAM_TEST_SESSION_CREATE", "isolated");
	const std::string executable = uam::paths::Utf8PathString(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath());
	for (const std::string mode : {"success", "teardown_error", "teardown_noise", "eof", "error", "invalid", "cancel", "unsupported"})
	{
		const fs::path marker = temp.root / (mode + ".txt");
		std::stop_source stop;
		std::jthread cancel;
		if (mode == "cancel")
		{
			cancel = std::jthread([&](std::stop_token token)
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (!token.stop_requested() && !fs::exists(marker) && std::chrono::steady_clock::now() < deadline)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				stop.request_stop();
			});
		}
		const auto started = std::chrono::steady_clock::now();
		std::string error;
		ProviderProfile profile = ProviderProfileStore::DefaultOpenCodeProfile();
		profile.interactive_command = uam::shell::JoinEscapedArgs(
		    {executable, "--uam-test-opencode-create", mode, uam::paths::Utf8PathString(marker)});
		const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(profile);
		UAM_ASSERT(runtime.RequiresNativeSessionCreation());
		const std::string session = runtime.CreateNativeSession(profile, temp.root, stop.get_token(), &error);
		cancel.request_stop();
		if (cancel.joinable()) cancel.join();
		UAM_ASSERT(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
		if (mode == "success" || mode == "teardown_error" || mode == "teardown_noise")
		{
			if (session != "ses_fixture123") throw std::runtime_error("OpenCode session fixture failed: " + error);
			UAM_ASSERT(error.empty());
			std::ifstream saved(marker);
			std::string contents;
			saved >> contents;
			UAM_ASSERT_EQ(contents, "closed");
		}
		else
		{
			UAM_ASSERT(session.empty());
			UAM_ASSERT(!error.empty());
			if (mode == "cancel")
			{
				UAM_ASSERT(fs::exists(marker));
				UAM_ASSERT(error.find("canceled") != std::string::npos);
			}
			if (mode == "error") UAM_ASSERT(error.find("fixture rejected") != std::string::npos);
			if (mode == "unsupported") UAM_ASSERT(error.find("unsupported ACP protocol version") != std::string::npos);
		}
	}
#endif
}

UAM_TEST(StoppingOrSwitchingToAcpCancelsPendingNativeSessionCreation)
{
	uam::AppState app;
	app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
	uam::CliTerminalState& terminal = *app.cli_terminals.front();
	terminal.frontend_chat_id = "pending-native";
	const std::shared_ptr<std::stop_source> first = std::make_shared<std::stop_source>();
	terminal.native_session_setup_cancel = first;
	uam::StopCliTerminal(terminal);
	UAM_ASSERT(first->stop_requested());
	UAM_ASSERT(!terminal.native_session_setup_cancel);
	const std::shared_ptr<std::stop_source> second = std::make_shared<std::stop_source>();
	terminal.native_session_setup_cancel = second;
	std::string error;
	UAM_ASSERT(uam::PrepareCliTerminalForAcpLaunch(app, terminal.frontend_chat_id, &error));
	UAM_ASSERT(second->stop_requested());
	UAM_ASSERT(!terminal.native_session_setup_cancel);
	UAM_ASSERT(!terminal.running);
}

#if defined(__APPLE__)
namespace
{
	void ReportTerminalResize(int)
	{
		constexpr char message[] = "terminal-resized\n";
		(void)write(STDOUT_FILENO, message, sizeof(message) - 1);
	}
}

std::optional<int> RunMacTerminalSignalFixtureIfRequested(int argc, char* argv[])
{
	if (argc != 2 || std::string_view(argv[1]) != "--uam-test-terminal-signals") return std::nullopt;
	sigset_t mask;
	(void)sigprocmask(SIG_SETMASK, nullptr, &mask);
	struct sigaction disposition{};
	(void)sigaction(SIGINT, nullptr, &disposition);
	const bool owns_terminal = isatty(STDIN_FILENO) && tcgetpgrp(STDIN_FILENO) == getpgrp() && getsid(0) == getpid();
	struct termios settings{};
	if (tcgetattr(STDIN_FILENO, &settings) != 0) return 2;
	cfmakeraw(&settings);
	if (tcsetattr(STDIN_FILENO, TCSANOW, &settings) != 0) return 3;
	struct sigaction resize_action{};
	resize_action.sa_handler = ReportTerminalResize;
	sigemptyset(&resize_action.sa_mask);
	if (sigaction(SIGWINCH, &resize_action, nullptr) != 0) return 4;
	std::printf("ready owns=%d blocked=%d ignored=%d\n", owns_terminal, sigismember(&mask, SIGWINCH), disposition.sa_handler == SIG_IGN);
	if (uam::env::GetNonEmptyString("UAM_TEST_TERMINAL_PRIVATE") == "one-use terminal fixture")
		std::printf("private-environment-ok\n");
	std::fflush(stdout);
	char byte;
	while (true)
	{
		const ssize_t count = read(STDIN_FILENO, &byte, 1);
		if (count == 1 && byte == 'q') return 0;
		if (count < 0 && errno == EINTR) continue;
		if (count <= 0) return 5;
	}
}

UAM_TEST(MacTerminalOwnsControllingTtyAndResetsInheritedSignals)
{
	TempDir temp("uam-terminal-signal-inheritance");
	IPlatformTerminalRuntime& runtime = PlatformServicesFactory::Instance().terminal_runtime;
	uam::CliTerminalState terminal;
	terminal.rows = 24;
	terminal.cols = 80;
	const std::string executable = "./" + uam::paths::Utf8PathString(
	    fs::relative(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()));
	sigset_t blocked, previous_mask;
	sigemptyset(&blocked);
	sigaddset(&blocked, SIGWINCH);
	UAM_ASSERT(pthread_sigmask(SIG_BLOCK, &blocked, &previous_mask) == 0);
	struct sigaction ignored{}, previous_int{};
	ignored.sa_handler = SIG_IGN;
	sigemptyset(&ignored.sa_mask);
	const bool ignored_installed = sigaction(SIGINT, &ignored, &previous_int) == 0;
	std::string error;
	const bool started = ignored_installed && runtime.StartCliTerminalProcess(terminal, temp.root, {executable, "--uam-test-terminal-signals"}, &error);
	(void)pthread_sigmask(SIG_SETMASK, &previous_mask, nullptr);
	if (ignored_installed) (void)sigaction(SIGINT, &previous_int, nullptr);
	UAM_ASSERT(started);

	std::string output;
	const auto read_until = [&](std::string_view expected)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (std::chrono::steady_clock::now() < deadline && output.find(expected) == std::string::npos)
		{
			char buffer[1024];
			const std::ptrdiff_t count = runtime.ReadCliTerminalOutput(terminal, buffer, sizeof(buffer));
			if (count > 0) output.append(buffer, static_cast<std::size_t>(count));
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	};
	read_until("ready owns=");
	const bool owned_and_reset = output.find("ready owns=1 blocked=0 ignored=0") != std::string::npos;
	terminal.rows = 31;
	terminal.cols = 99;
	runtime.ResizeCliTerminal(terminal);
	read_until("terminal-resized");
	const bool resize_delivered = output.find("terminal-resized") != std::string::npos;
	(void)runtime.WriteToCliTerminal(terminal, "q", 1);
	uam::StopCliTerminal(terminal);
	UAM_ASSERT(owned_and_reset);
	UAM_ASSERT(resize_delivered);
}

UAM_TEST(MacTerminalWatchdogReadinessSurvivesInterruptedWait)
{
	TempDir temp("uam-watchdog-signals");
	uam::CliTerminalState terminal;
	static volatile sig_atomic_t received_signal = 0;
	received_signal = 0;
	struct sigaction action{}, previous_action{};
	action.sa_handler = [](int) { received_signal = 1; };
	sigemptyset(&action.sa_mask);
	UAM_ASSERT(sigaction(SIGUSR1, &action, &previous_action) == 0);
	const pthread_t launch_thread = pthread_self();
	std::jthread signals([launch_thread](std::stop_token stop)
	{
		while (!stop.stop_requested())
		{
			(void)pthread_kill(launch_thread, SIGUSR1);
			std::this_thread::sleep_for(std::chrono::microseconds(100));
		}
	});
	std::string error;
	const bool started = PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(
	    terminal, temp.root, {"/bin/sh", "-c", "sleep 10"}, &error);
	signals.request_stop();
	signals.join();
	(void)sigaction(SIGUSR1, &previous_action, nullptr);
	uam::StopCliTerminal(terminal);
	UAM_ASSERT(received_signal != 0);
	if (!started) throw std::runtime_error(error);
}

UAM_TEST(PrivateTerminalLaunchClaimsEnvironmentOnceAndRetainsPty)
{
	TempDir temp("uam-th");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	IPlatformTerminalRuntime& runtime = PlatformServicesFactory::Instance().terminal_runtime;
	const fs::path executable = service.ResolveCurrentExecutablePath();
	const fs::path runner = executable.parent_path() / "uam-runner";
	const fs::path socket = temp.root / "r.sock";
	uam::platform::StdioProcessPlatformFields server;
	uam::CliTerminalState terminal;
	struct ProcessGuard
	{
		IPlatformProcessService& service;
		uam::platform::StdioProcessPlatformFields& server;
		uam::CliTerminalState& terminal;
		~ProcessGuard()
		{
			uam::StopCliTerminal(terminal);
			service.StopStdioProcess(server, true);
			service.CloseStdioProcessHandles(server);
		}
	} guard{service, server, terminal};
	std::string error;
	UAM_ASSERT(service.StartStdioProcess(server, temp.root,
	    {runner.string(), "serve", "--socket", socket.string()}, &error));
	for (int attempt = 0; attempt < 100 && !fs::exists(socket); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(socket));
	uam::remote::RunnerClient client(service, {runner.string(), "bridge", "--socket", socket.string()});
	const std::string channel_id = service.GenerateUuid();
	const std::string spec = uam::remote::BuildProcessProxySpec("terminal", temp.root,
	    {executable.string(), "--uam-test-terminal-signals"},
	    {{"UAM_TEST_TERMINAL_PRIVATE", "one-use terminal fixture"}});
	// The command-line entry point must continue refusing private environment values.
	UAM_ASSERT_EQ(uam::remote::RunTerminalProcess(spec), 2);
	UAM_ASSERT(client.OpenChannel(channel_id, &error, false, 10000));
	UAM_ASSERT(client.WriteChannel(channel_id, "desktopToRemote", spec, &error));
	const std::vector<std::string> ssh = uam::remote::BuildRemoteTerminalSshArgv(
	    "test-host", "macos", "test-version", temp.root, {"provider"}, {}, channel_id);
	UAM_ASSERT(!ssh.empty() && ssh.back().find("--channel " + channel_id) != std::string::npos);
	UAM_ASSERT(ssh.back().find(spec) == std::string::npos);
	UAM_ASSERT(ssh.back().find("one-use terminal fixture") == std::string::npos);
	UAM_ASSERT(uam::remote::BuildRemoteTerminalSshArgv(
	    "test-host", "macos", "test-version", temp.root, {"provider"}, {}, "bad;id").empty());
	const std::vector<std::string> windows_ssh = uam::remote::BuildRemoteTerminalSshArgv(
	    "test-host", "windows", "test-version", fs::path("C:\\Work"), {"provider"}, {}, channel_id);
	UAM_ASSERT(!windows_ssh.empty() && windows_ssh.back().ends_with("--channel " + channel_id + "\""));
	terminal.rows = 24;
	terminal.cols = 80;
	UAM_ASSERT(runtime.StartCliTerminalProcess(terminal, temp.root,
	    {runner.string(), "terminal", "--channel", channel_id, "--socket", socket.string()}, &error));
	terminal.running = true;
	std::string output;
	const auto read_until = [&](std::string_view expected)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (std::chrono::steady_clock::now() < deadline && output.find(expected) == std::string::npos)
		{
			char buffer[1024];
			const std::ptrdiff_t count = runtime.ReadCliTerminalOutput(terminal, buffer, sizeof(buffer));
			if (count > 0) output.append(buffer, static_cast<std::size_t>(count));
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	};
	read_until("private-environment-ok");
	UAM_ASSERT(output.find("ready owns=1 blocked=0 ignored=0") != std::string::npos);
	UAM_ASSERT(output.find("private-environment-ok") != std::string::npos);
	terminal.rows = 31;
	terminal.cols = 99;
	runtime.ResizeCliTerminal(terminal);
	read_until("terminal-resized");
	UAM_ASSERT(output.find("terminal-resized") != std::string::npos);
	std::string reclaimed;
	UAM_ASSERT(!client.TakeChannel(channel_id, "desktopToRemote", reclaimed, &error));
	UAM_ASSERT(reclaimed.empty());
	UAM_ASSERT(runtime.WriteToCliTerminal(terminal, "q", 1));
	uam::StopCliTerminal(terminal);
	client.Disconnect();
	UAM_ASSERT_EQ(uam::remote::StopRunnerService(socket), 0);
	int server_exit_code = -1;
	const std::chrono::steady_clock::time_point shutdown_deadline =
	    std::chrono::steady_clock::now() + std::chrono::seconds(2);
	bool server_exited = service.PollStdioProcessExited(server, &server_exit_code);
	while (!server_exited && std::chrono::steady_clock::now() < shutdown_deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		server_exited = service.PollStdioProcessExited(server, &server_exit_code);
	}
	UAM_ASSERT(server_exited);
	UAM_ASSERT_EQ(server_exit_code, 0);
}
#endif


UAM_TEST(OpenCodeTerminalLaunchPersistsTheSameSessionBeforeStarting)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	TempDir temp("uam-opencode-launch-persistence");
	uam::AppState app;
	app.data_root = temp.root / "blocked";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "storage unavailable"));
	ProviderProfile provider = ProviderProfileStore::DefaultOpenCodeProfile();
	provider.output_mode = uam::provider_profile_constants::kOutputModeCli;
	provider.interactive_command = "\"" + uam::paths::Utf8PathString(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()) + "\" --uam-test-opencode-terminal";
	app.provider_profiles = {provider};
	app.settings.active_provider_id = provider.id;
	uam::execution_hosts::Normalize(app.settings.execution_hosts);
	ChatSession chat;
	chat.id = "opencode-persist-before-launch";
	chat.provider_id = provider.id;
	chat.workspace_directory = uam::paths::Utf8PathString(temp.root);
	uam::CliTerminalState terminal;
	UAM_ASSERT(!uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT(!terminal.running);
	UAM_ASSERT(terminal.last_error.find("saved session") != std::string::npos);
	chat.native_session_id = "ses_persistedfixture";
	UAM_ASSERT(!uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT(!terminal.running);
	UAM_ASSERT(terminal.last_error.find("Could not save") != std::string::npos);
	UAM_ASSERT_EQ(chat.native_session_id, "ses_persistedfixture");
	app.data_root = temp.root / "writable";
	const bool launched = uam::StartCliTerminalForChat(app, terminal, chat, 24, 80);
	const bool running = terminal.running;
	const std::string launch_error = terminal.last_error;
	const std::string attached = terminal.attached_session_id;
	uam::StopCliTerminal(terminal, false, uam::CliTerminalStopMode::FastExit);
	if (!launched) throw std::runtime_error("OpenCode terminal fixture launch failed: " + launch_error);
	UAM_ASSERT(running);
	UAM_ASSERT_EQ(attached, "ses_persistedfixture");
	const std::vector<ChatSession> saved = ChatRepository::LoadLocalChats(app.data_root);
	UAM_ASSERT_EQ(saved.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved.front().native_session_id, "ses_persistedfixture");
	UAM_ASSERT_EQ(chat.native_session_id, saved.front().native_session_id);
#endif
}

UAM_TEST(ClaudeCliReusesItsAssignedSessionLocallyAndRemotelyAndOffersLegacyPicker)
{
	TempDir temp("uam-remote-claude-session");
	uam::AppState app;
	app.data_root = temp.root;
	uam::CliTerminalState terminal;
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kClaudeCli);
	UAM_ASSERT(chat.remote_claude_session_unstarted);
	std::vector<std::string> first_argv{"claude"};
	std::string error;
	UAM_ASSERT(uam::PrepareFreshClaudeTerminalArgv(terminal, chat, "workspace-a", first_argv, error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT_EQ(first_argv[first_argv.size() - 2], std::string("--session-id"));
	const std::string pending = first_argv.back();
	UAM_ASSERT(!pending.empty());
	// Choosing the ID is not a session: until the launch is ready the chat is neither linked nor saved.
	UAM_ASSERT(chat.native_session_id.empty() && chat.remote_claude_session_unstarted);
	UAM_ASSERT(ChatRepository::LoadLocalChats(app.data_root).empty());
	std::vector<std::string> again{"claude"};
	UAM_ASSERT(uam::PrepareFreshClaudeTerminalArgv(terminal, chat, "workspace-a", again, error));
	UAM_ASSERT_EQ(again, first_argv);
	std::vector<std::string> moved{"claude"};
	UAM_ASSERT(uam::PrepareFreshClaudeTerminalArgv(terminal, chat, "workspace-b", moved, error));
	UAM_ASSERT(moved.back() != pending);

	const std::string assigned = terminal.pending_claude_session_id;
	UAM_ASSERT(uam::BindFreshClaudeTerminalSession(app, terminal, chat, error));
	UAM_ASSERT_EQ(chat.native_session_id, assigned);
	UAM_ASSERT_EQ(terminal.attached_session_id, assigned);
	UAM_ASSERT(terminal.pending_claude_session_id.empty());
	UAM_ASSERT(!chat.remote_claude_session_unstarted);
	const std::vector<ChatSession> saved = ChatRepository::LoadLocalChats(app.data_root);
	UAM_ASSERT_EQ(saved.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(saved.front().native_session_id, chat.native_session_id);
	UAM_ASSERT(!saved.front().remote_claude_session_unstarted);

	// A process that never started leaves nothing to resume, and a provider switch still waiting for its new session keeps waiting.
	uam::UnbindFreshClaudeTerminalSession(app, terminal, chat, true);
	UAM_ASSERT(chat.native_session_reset_pending && ChatRepository::LoadLocalChats(app.data_root).front().native_session_reset_pending);
	UAM_ASSERT(chat.native_session_id.empty() && chat.remote_claude_session_unstarted && terminal.attached_session_id.empty());
	UAM_ASSERT(ChatRepository::LoadLocalChats(app.data_root).front().native_session_id.empty());

	ChatSession legacy;
	std::vector<std::string> legacy_argv{"claude"};
	UAM_ASSERT(uam::PrepareFreshClaudeTerminalArgv(terminal, legacy, "workspace-a", legacy_argv, error));
	UAM_ASSERT_EQ(legacy_argv.back(), std::string("--resume"));
	UAM_ASSERT(legacy.native_session_id.empty());

	app.data_root = temp.root / "blocked";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "storage unavailable"));
	ChatSession blocked = ChatDomainService().CreateNewChat("", uam::provider_ids::kClaudeCli);
	std::vector<std::string> blocked_argv{"claude"};
	UAM_ASSERT(uam::PrepareFreshClaudeTerminalArgv(terminal, blocked, "workspace-a", blocked_argv, error));
	UAM_ASSERT(!uam::BindFreshClaudeTerminalSession(app, terminal, blocked, error));
	UAM_ASSERT(error.find("Could not save") != std::string::npos);
	UAM_ASSERT(blocked.native_session_id.empty());
	UAM_ASSERT(blocked.remote_claude_session_unstarted);
	UAM_ASSERT(terminal.pending_claude_session_id.empty());
}

UAM_TEST(ClaudeSavedSessionIsCreatedInsteadOfResumedOnlyWhenItsTranscriptIsKnownMissing)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-unused-session");
	const fs::path config = temp.root / uam::paths::PathFromUtf8("Clau dé");
	ScopedEnvVar config_directory("CLAUDE_CONFIG_DIR", config.string()); // The environment is read as narrow text, which is not UTF-8 on Windows.
	const ProviderProfile claude = ProviderProfileStore::DefaultClaudeProfile();
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(claude);
	ChatSession chat;
	chat.provider_id = claude.id;
	chat.native_session_id = "0f8fad5b-d9cb-469f-a165-70867728950e";
	chat.claude_named_session = ClaudeNamedSessionKey(chat.native_session_id);
	const auto flag = [&](const ChatSession& source, bool structured)
	{
		const std::vector<std::string> argv = structured ? runtime.BuildStructuredLaunchArgv(claude, source) : runtime.BuildInteractiveArgv(claude, source, {});
		const auto id = std::ranges::find(argv, source.native_session_id);
		UAM_ASSERT(id != argv.begin() && id != argv.end());
		return *std::prev(id);
	};
	for (const bool structured : {false, true})
	{
		fs::remove_all(config);
		UAM_ASSERT_EQ(flag(chat, structured), std::string("--resume")); // No Claude folder to read proves nothing.
		fs::create_directories(config);
		UAM_ASSERT_EQ(flag(chat, structured), std::string("--session-id"));
		fs::create_directories(config / "projects" / "-some-workspace");
		UAM_ASSERT_EQ(flag(chat, structured), std::string("--session-id"));

		ChatSession unrecorded = chat;
		unrecorded.claude_named_session.clear();
		UAM_ASSERT_EQ(flag(unrecorded, structured), std::string("--resume"));
		{
			// The conversation may be in the folder Claude used before, so another folder without it proves nothing.
			const fs::path other = temp.root / "other-claude";
			fs::create_directories(other / "projects");
			ScopedEnvVar other_directory("CLAUDE_CONFIG_DIR", uam::paths::Utf8PathString(other));
			UAM_ASSERT_EQ(flag(chat, structured), std::string("--resume"));
		}
		ChatSession remote = chat;
		remote.execution_host_id = "ssh-host";
		UAM_ASSERT_EQ(flag(remote, structured), std::string("--resume"));
		ChatSession answered = chat;
		answered.messages.emplace_back();
		answered.messages.back().role = MessageRole::Assistant;
		UAM_ASSERT_EQ(flag(answered, structured), std::string("--resume"));
		ChatSession unloaded = chat;
		unloaded.messages_loaded = false;
		unloaded.persisted_message_count = 2;
		UAM_ASSERT_EQ(flag(unloaded, structured), std::string("--resume"));
		ChatSession structured_first = chat;
		structured_first.remote_claude_session_unstarted = true;
		UAM_ASSERT_EQ(flag(structured_first, structured), std::string("--resume"));

		UAM_ASSERT(uam::io::WriteTextFile(config / "projects" / "-some-workspace" / (chat.native_session_id + ".jsonl"), "{}\n"));
		UAM_ASSERT_EQ(flag(chat, structured), std::string("--resume"));
	}
#endif
}

UAM_TEST(ClaudeCliViewOpenedFirstLaunchesTheSameSessionAfterPreparation)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	TempDir temp("uam-claude-first-terminal");
	uam::AppState app;
	app.data_root = temp.root / "data";
	fs::create_directories(app.data_root);
	ProviderProfile provider = ProviderProfileStore::DefaultClaudeProfile();
	provider.output_mode = uam::provider_profile_constants::kOutputModeCli;
	provider.interactive_command = "\"" + uam::paths::Utf8PathString(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()) + "\" --uam-test-opencode-terminal";
	app.provider_profiles = {provider};
	app.settings.active_provider_id = provider.id;
	uam::execution_hosts::Normalize(app.settings.execution_hosts);
	ChatSession chat;
	chat.id = "claude-terminal-first";
	chat.provider_id = provider.id;
	chat.remote_claude_session_unstarted = true;
	chat.workspace_directory = uam::paths::Utf8PathString(temp.root);
	chat.service_tier_explicit = true; // A launch option that is prepared in the background.
	uam::CliTerminalState terminal;
	UAM_ASSERT(uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT(!terminal.running && terminal.context_preparation != nullptr);
	UAM_ASSERT(chat.native_session_id.empty() && terminal.attached_session_id.empty());
	const std::string pending = terminal.pending_claude_session_id;
	UAM_ASSERT(!pending.empty());
	app.cli_context_preparation_tasks.back().worker->join();
	const bool launched = uam::StartCliTerminalForChat(app, terminal, chat, 24, 80);
	const bool running = terminal.running;
	const std::string launch_error = terminal.last_error;
	const std::string attached = terminal.attached_session_id;
	uam::StopCliTerminal(terminal, false, uam::CliTerminalStopMode::FastExit);
	if (!launched) throw std::runtime_error("Claude terminal fixture launch failed: " + launch_error);
	UAM_ASSERT(running);
	UAM_ASSERT_EQ(chat.native_session_id, pending);
	UAM_ASSERT_EQ(attached, pending);
	UAM_ASSERT(terminal.pending_claude_session_id.empty());
	const ChatSession saved = ChatRepository::LoadLocalChats(app.data_root).front();
	UAM_ASSERT_EQ(saved.native_session_id, pending);
	UAM_ASSERT_EQ(saved.claude_named_session, ClaudeNamedSessionKey(pending));
#endif
}

UAM_TEST(NewProviderLaunchesUseTheDefaultIsolatedWorktree)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	UAM_ASSERT(GitAvailableForTests());
	TempDir temp("uam-default-terminal-worktree");
	uam::AppState app;
	app.data_root = temp.root / "data";
	const fs::path source = temp.root / "source";
	const fs::path marker = temp.root / "cwd.txt";
	ScopedEnvVar cwd_marker("UAM_TEST_WORKTREE_CWD_MARKER", marker.string());
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / "app.txt", "source\n"));
	ProviderProfile provider = ProviderProfileStore::DefaultOpenCodeProfile();
	provider.output_mode = uam::provider_profile_constants::kOutputModeCli;
	provider.interactive_command = ShellQuoteForTest(uam::paths::Utf8PathString(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath())) +
	    " --uam-test-opencode-terminal";
	app.provider_profiles = {provider};
	app.settings.active_provider_id = provider.id;
	uam::execution_hosts::Normalize(app.settings.execution_hosts);
	ChatSession chat = ChatDomainService().CreateNewChat("", provider.id);
	chat.title = "Terminal task";
	chat.workspace_directory = source.string();
	chat.native_session_id = "ses_worktreefixture";
	app.chats.push_back(chat);
	uam::CliTerminalState& terminal = uam::EnsureCliTerminalForChat(app, app.chats.front());
	const bool launched = uam::StartCliTerminalForChat(app, terminal, app.chats.front(), 24, 80);
	const std::string launch_error = terminal.last_error;
	// Start accepts asynchronous preparation; production polling adopts its durable workspace before dispatch.
	// Managed isolation runs about ten Git processes before launch; two seconds was too short on a loaded machine.
	for (int attempt = 0; launched && !fs::exists(marker) && attempt < 1000; ++attempt)
	{
		(void)uam::PollAllCliTerminals(nullptr, app);
		uam::FlushPendingChatSaves(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	uam::StopCliTerminal(terminal, false, uam::CliTerminalStopMode::FastExit);
	if (!launched) throw std::runtime_error("Default worktree terminal launch failed: " + launch_error);
	UAM_ASSERT_EQ(app.chats.front().workspace_isolation_kind, std::string("gitWorktree"));
	UAM_ASSERT(fs::exists(marker));
	UAM_ASSERT(fs::equivalent(uam::paths::PathFromUtf8(ReadFile(marker)), uam::paths::PathFromUtf8(app.chats.front().workspace_worktree_directory)));
	UAM_ASSERT_EQ(ReadFile(source / "app.txt"), std::string("source\n"));
	UAM_ASSERT(!fs::exists(source / ".git"));
	fs::remove(marker);
	app.provider_profiles.front().output_mode = uam::provider_profile_constants::kOutputModeStructured;
	uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id[provider.id];
	version.checked = true;
	version.supported = true;
	version.installed_version = "999.0.0";
	ChatSession structured = ChatDomainService().CreateNewChat("", provider.id);
	structured.title = "Structured task";
	structured.workspace_directory = source.string();
	app.chats.push_back(structured);
	std::string error;
	const bool sent = uam::SendAcpPrompt(app, structured.id, "Check this workspace", &error);
	for (int attempt = 0; sent && !fs::exists(marker) && attempt < 1000; ++attempt)
	{
		(void)uam::PollWorktreeLaunchPreparations(app);
		(void)uam::PollAllAcpSessions(app, nullptr);
		uam::FlushPendingChatSaves(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	(void)uam::StopAcpSession(app, structured.id);
	if (!sent) throw std::runtime_error("Default worktree ACP launch failed: " + error);
	UAM_ASSERT(fs::exists(marker));
	ChatSession* prepared_structured = ChatDomainService().FindChatById(app, structured.id);
	UAM_ASSERT(prepared_structured != nullptr);
	UAM_ASSERT_EQ(prepared_structured->workspace_isolation_kind, std::string("gitWorktree"));
	UAM_ASSERT(fs::equivalent(uam::paths::PathFromUtf8(ReadFile(marker)), uam::paths::PathFromUtf8(prepared_structured->workspace_worktree_directory)));
#endif
}

UAM_TEST(CliTerminalRejectsImportedReadOnlyTranscriptBeforeProviderLaunch)
{
	uam::AppState app;
	uam::CliTerminalState terminal;
	ChatSession chat;
	chat.id = "chat-imported-read-only";
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.imported_read_only = true;

	UAM_ASSERT(!uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT_EQ(terminal.lifecycle_state, uam::CliTerminalLifecycleState::Disabled);
	UAM_ASSERT(uam::strings::Contains(terminal.last_error, "Imported transcripts are read-only"));
}

UAM_TEST(RemoteCliHandoffWaitsWithoutErrorUntilStructuredStopIsConfirmed)
{
	TempDir temp("uam-cli-remote-handoff");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "remote-cli-handoff";
	chat.execution_host_id = "ssh-fixture";
	app.chats.push_back(chat);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->running = true;
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/d", "/s", "/c", "set /p line= & exit /b 0"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; exit 0"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(
	    *session, temp.root, argv, &error));
	app.acp_sessions.push_back(std::move(session));
	UAM_ASSERT(!uam::PrepareAcpSessionForCliTerminalLaunch(app, app.chats.front(), &error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT(app.acp_sessions.front()->remote_stop_pending);
	UAM_ASSERT(!uam::PrepareAcpSessionForCliTerminalLaunch(app, app.chats.front(), &error));
	UAM_ASSERT(error.empty());
	for (int attempt = 0; attempt < 100 && !app.pending_acp_remote_stops.empty(); ++attempt)
	{
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(app.pending_acp_remote_stops.empty());
	UAM_ASSERT(uam::PrepareAcpSessionForCliTerminalLaunch(app, app.chats.front(), &error));
	UAM_ASSERT(error.empty());
	app.acp_sessions.front()->remote_stop_unconfirmed = true;
	UAM_ASSERT(!uam::PrepareAcpSessionForCliTerminalLaunch(app, app.chats.front(), &error));
	UAM_ASSERT(!error.empty());
	app.acp_sessions.clear();
	std::unique_ptr<uam::PendingAcpRemoteStop> orphan_stop = std::make_unique<uam::PendingAcpRemoteStop>();
	orphan_stop->chat_id = chat.id;
	app.pending_acp_remote_stops.push_back(std::move(orphan_stop));
	UAM_ASSERT(!uam::PrepareAcpSessionForCliTerminalLaunch(app, app.chats.front(), &error));
	UAM_ASSERT(error.empty());
	app.pending_acp_remote_stops.clear();
	UAM_ASSERT(uam::PrepareAcpSessionForCliTerminalLaunch(app, app.chats.front(), &error));
}

#if defined(__APPLE__)
UAM_TEST(CliTerminalRoutesRemoteChatsThroughSshWithoutLaunchingTheProviderLocally)
{
	TempDir temp("uam-remote-terminal-route");
	const fs::path captured = temp.root / "ssh-argv.txt";
	const fs::path ssh = temp.root / "ssh";
	UAM_ASSERT(uam::io::WriteTextFile(
	    ssh, "#!/bin/sh\nprintf '%s\\n' \"$@\" > " + ShellQuoteForTest(captured.string()) +
	             "\nprintf 'remote-terminal-ready\\n'\n"));
	fs::permissions(ssh, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	const std::string inherited_path =
	    uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar path("PATH", temp.root.string() + ":" + inherited_path);

	uam::AppState app;
	app.data_root = temp.root;
	ProviderProfile provider = ProviderProfileStore::DefaultOpenCodeProfile();
	provider.output_mode = uam::provider_profile_constants::kOutputModeCli;
	provider.interactive_command = "/usr/bin/printf provider-must-stay-encoded";
	app.provider_profiles = {provider};
	app.settings.active_provider_id = provider.id;
	ExecutionHost host;
	host.id = "lab";
	host.label = "Lab";
	host.transport = "ssh";
	host.ssh_alias = "home-lab";
	host.runner_status = "ready";
	host.runner_version = "4.5.7";
	host.runner_protocol_version = 3;
	host.platform = "linux";
	host.architecture = "arm64";
	app.settings.execution_hosts = {host};
	uam::execution_hosts::Normalize(app.settings.execution_hosts);

	ChatSession chat;
	chat.id = "remote-terminal-chat";
	chat.provider_id = provider.id;
	chat.execution_host_id = host.id;
	chat.workspace_directory = temp.root.string();
	chat.native_session_id = "ses_remote_saved";
	uam::CliTerminalState terminal;
	for (const bool resume_enabled : {false, true})
	{
		app.provider_profiles.front().supports_resume = resume_enabled;
		app.provider_profiles.front().resume_argument = resume_enabled ? " " : provider.resume_argument;
		const bool launched = uam::StartCliTerminalForChat(app, terminal, chat, 24, 80);
		const std::string failure = terminal.last_error;
		uam::StopCliTerminal(terminal, true, uam::CliTerminalStopMode::FastExit);
		UAM_ASSERT(!launched);
		UAM_ASSERT(failure.find("enable session resume") != std::string::npos);
		UAM_ASSERT(!fs::exists(captured));
	}
	app.provider_profiles.front() = provider;
	chat.native_session_id.clear();
	UAM_ASSERT(!uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT(terminal.last_error.find("saved session") != std::string::npos);
	UAM_ASSERT(!fs::exists(captured));
	chat.native_session_id = "ses_remote_saved";
	app.data_root = temp.root / "blocked";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "storage unavailable"));
	UAM_ASSERT(!uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT(terminal.last_error.find("Could not save") != std::string::npos);
	UAM_ASSERT_EQ(chat.native_session_id, "ses_remote_saved");
	UAM_ASSERT(!fs::exists(captured));
	app.data_root = temp.root / "data";
	UAM_ASSERT(uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT_EQ(terminal.attached_session_id, chat.native_session_id);
	for (int attempt = 0; attempt < 100 &&
	     (!fs::exists(captured) ||
	      !uam::strings::Contains(uam::io::ReadTextFile(captured), "uam-runner")); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(captured));
	const std::string args = uam::io::ReadTextFile(captured);
	UAM_ASSERT(uam::strings::Contains(args, "home-lab"));
	UAM_ASSERT(uam::strings::Contains(args, "uam-runner"));
	UAM_ASSERT(uam::strings::Contains(args, "terminal"));
	UAM_ASSERT(!uam::strings::Contains(args, "provider-must-stay-encoded"));
	uam::StopCliTerminal(terminal, true, uam::CliTerminalStopMode::FastExit);
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->native_session_id, chat.native_session_id);
}
#endif

UAM_TEST(CliTurnInactivityRecoveryIgnoresProviderOutputNoiseAndUsesInterruptGrace)
{
	uam::CliTerminalState terminal;
	terminal.running = true;
	terminal.lifecycle_state = uam::CliTerminalLifecycleState::Busy;
	terminal.last_busy_time_s = 30.0;
	terminal.last_user_input_time_s = 89.0;
	terminal.last_ai_output_time_s = 89.0;
	UAM_ASSERT_EQ(uam::CliTerminalInactivityRecovery(terminal, 89.0, 60.0), uam::CliTerminalInactivityRecoveryAction::None);
	UAM_ASSERT_EQ(uam::CliTerminalInactivityRecovery(terminal, 90.0, 60.0), uam::CliTerminalInactivityRecoveryAction::Interrupt);
	terminal.inactivity_interrupt_requested_time_s = 200.0;
	UAM_ASSERT_EQ(uam::CliTerminalInactivityRecovery(terminal, 204.9, 60.0), uam::CliTerminalInactivityRecoveryAction::None);
	UAM_ASSERT_EQ(uam::CliTerminalInactivityRecovery(terminal, 205.0, 60.0), uam::CliTerminalInactivityRecoveryAction::Stop);
}

UAM_TEST(ProviderChildEnvironmentIsolationKeepsOnlySelectedProviderApiKeys)
{
	const auto value_for = [](const std::vector<std::pair<std::string, std::string>>& values, std::string_view name) -> const std::string*
	{
		const auto found = std::ranges::find_if(values, [name](const auto& value) { return value.first == name; });
		return found == values.end() ? nullptr : &found->second;
	};

	ProviderProfile codex = ProviderProfileStore::DefaultCodexProfile();
	const auto codex_environment = ProviderRuntimeRegistry::Resolve(codex).BuildInteractiveEnvironment(codex);
	UAM_ASSERT(value_for(codex_environment, "OPENAI_API_KEY") == nullptr);
	UAM_ASSERT(value_for(codex_environment, "ANTHROPIC_API_KEY") != nullptr);
	UAM_ASSERT(value_for(codex_environment, "ANTHROPIC_API_KEY")->empty());
	UAM_ASSERT(value_for(codex_environment, "GEMINI_API_KEY") != nullptr);
	UAM_ASSERT(value_for(codex_environment, "GOOGLE_API_KEY") != nullptr);

	ProviderProfile claude = ProviderProfileStore::DefaultClaudeProfile();
	const auto claude_environment = ProviderRuntimeRegistry::Resolve(claude).BuildInteractiveEnvironment(claude);
	UAM_ASSERT(value_for(claude_environment, "ANTHROPIC_API_KEY") == nullptr);
	UAM_ASSERT(value_for(claude_environment, "OPENAI_API_KEY") != nullptr);

	ProviderProfile opencode = ProviderProfileStore::DefaultOpenCodeProfile();
	UAM_ASSERT(ProviderRuntimeRegistry::Resolve(opencode).BuildInteractiveEnvironment(opencode).empty());

	uam::AppState worker_app;
	const uam::ProviderWorkerInvocation worker = uam::BuildProviderWorkerInvocation(
	    worker_app, codex, AppSettings{}, "Review without unrelated provider credentials.", "",
	    uam::ProviderWorkerPathMode::BasePath);
	UAM_ASSERT(!worker.Empty());
	UAM_ASSERT(value_for(worker.environment_overrides, "OPENAI_API_KEY") == nullptr);
	UAM_ASSERT(value_for(worker.environment_overrides, "ANTHROPIC_API_KEY") != nullptr);
	UAM_ASSERT(value_for(worker.environment_overrides, "ANTHROPIC_API_KEY")->empty());

	ScopedEnvVar preserve("UAM_PRESERVE_PROVIDER_CHILD_SECRETS", "1");
	UAM_ASSERT(ProviderRuntimeRegistry::Resolve(codex).BuildInteractiveEnvironment(codex).empty());
}

UAM_TEST(CliSilentTurnInterruptsThenStopsWithoutReplayingPrompt)
{
	TempDir temp("uam-cli-inactivity-timeout");
	uam::AppState app;
	app.settings.active_turn_inactivity_timeout_seconds = 60;
	app.settings.tool_call_timeout_seconds = 600;
	uam::CliTerminalState terminal;
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/C", "ping -n 31 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "trap '' HUP INT TERM; while :; do sleep 1; done"};
#endif
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, temp.root, argv, &error));
	terminal.running = true;
	terminal.should_launch = true;
	terminal.lifecycle_state = uam::CliTerminalLifecycleState::Busy;
	terminal.turn_state = uam::CliTerminalTurnState::Busy;
	terminal.generation_in_progress = true;
	terminal.last_busy_time_s = 1.0;
	terminal.last_user_input_time_s = 1.0;
	terminal.last_ai_output_time_s = 1.0;

	// A terminal turn may hold one long command, so the turn timeout alone does not interrupt it.
	UAM_ASSERT(!uam::HandleCliTerminalInactivityTimeout(app, terminal, 61.0));
	UAM_ASSERT(!uam::HandleCliTerminalInactivityTimeout(app, terminal, 600.0));
	UAM_ASSERT_EQ(terminal.inactivity_interrupt_requested_time_s, 0.0);
	UAM_ASSERT(uam::HandleCliTerminalInactivityTimeout(app, terminal, 601.0));
	UAM_ASSERT(terminal.running);
	UAM_ASSERT_EQ(terminal.inactivity_interrupt_requested_time_s, 601.0);
	UAM_ASSERT(uam::strings::Contains(terminal.last_error, "10-minute tool call limit"));
	UAM_ASSERT(uam::strings::Contains(terminal.last_error, "without replaying the prompt"));
	// A tool call limit set below the turn timeout does not shorten the ceiling.
	app.settings.tool_call_timeout_seconds = 60;
	app.settings.active_turn_inactivity_timeout_seconds = 900;
	uam::CliTerminalState quiet = {};
	quiet.running = true;
	quiet.lifecycle_state = uam::CliTerminalLifecycleState::Busy;
	quiet.last_busy_time_s = 1.0;
	UAM_ASSERT(!uam::HandleCliTerminalInactivityTimeout(app, quiet, 800.0));
	UAM_ASSERT_EQ(uam::CliTerminalInactivityRecovery(quiet, 901.0, 900.0), uam::CliTerminalInactivityRecoveryAction::Interrupt);
	app.settings.tool_call_timeout_seconds = 600;
	app.settings.active_turn_inactivity_timeout_seconds = 60;
	UAM_ASSERT(uam::HandleCliTerminalInactivityTimeout(app, terminal, 606.0));
	UAM_ASSERT(!terminal.running);
	UAM_ASSERT(!terminal.should_launch);
	UAM_ASSERT(uam::strings::Contains(terminal.last_error, "not replayed"));
}

UAM_TEST(GeminiPromptClassifierStripsAnsiAndDetectsPrompt)
{
	const std::string output = "\x1b[33mThinking...\x1b[0m\r\n\xe2\x94\x82 > Type your message or @path\r\n";
	UAM_ASSERT(ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultGeminiProfile()).RecentOutputIndicatesInputPrompt(output));

	const std::string stripped = uam::StripTerminalControlSequencesForLifecycle("\x1b[31mhello\x1b[0m\b!");
	UAM_ASSERT_EQ(stripped, std::string("hell!"));
	UAM_ASSERT(ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultGeminiProfile()).RecentOutputIndicatesInputPrompt(std::string_view("xx\xe2\x94\x82 > Type your message yy").substr(2, 23)));
	UAM_ASSERT(!ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultGeminiProfile()).RecentOutputIndicatesInputPrompt("tool output is still streaming\nno prompt yet"));
}

UAM_TEST(CodexPromptClassifierRecognizesCurrentIdleComposerAndRejectsActiveTurn)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	const std::string idle = "\x1b[2K\r› Ask Codex to do anything\nGPT-6.1-Sol low · workspace · 100% context left";
	UAM_ASSERT(runtime.RecentOutputIndicatesInputPrompt(idle));
	UAM_ASSERT(!runtime.RecentOutputIndicatesInputPrompt(idle + "\n• Working (5s • esc to interrupt)"));
	UAM_ASSERT(!runtime.RecentOutputIndicatesInputPrompt("• Working (5s • esc to interrupt)\n› Ask Codex to do anything\nGPT-6.1-Sol low"));
	UAM_ASSERT(runtime.RecentOutputIndicatesInputPrompt("\x1b[2K\r› Send message\n? for shortcuts"));
	UAM_ASSERT(!runtime.RecentOutputIndicatesInputPrompt("The answer mentions Ask Codex to do anything but has no composer marker."));
#endif
}

UAM_TEST(CodexNativeActivityRequiresFreshMatchingCompleteRecord)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	TempDir temp("codex-native-activity");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	const std::string id = "0194c9a0-1111-7111-8111-111111111111";
	fs::create_directories(temp.root / "sessions");
	const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
	std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n'
	    << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"old\"}}\n"
	    << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"old\"}}\n";
	uam::CliTerminalState terminal;
	terminal.running = true;
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Unavailable);
	runtime.CheckpointInteractiveSubmission(terminal);
	uam::MarkCliTerminalTurnBusy(terminal);
	std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"old\"}}\n"
	    << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"current\"}}\n"
	    << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"other\"}}\n";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"current\"}}";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	std::ofstream(rollout, std::ios::app) << '\n' << "{\"type\":";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	std::ofstream(rollout, std::ios::app) << "\"response_item\"}\n";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Complete);
	terminal.current_turn_output_bytes = "Working (5s • esc to interrupt)\n› Ask Codex to do anything";
	uam::MarkCliTerminalTurnIdle(terminal);
	UAM_ASSERT(uam::CliTerminalLifecycleIsIdleLive(terminal));
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Unavailable);
}

namespace
{
	void AppendCodexTurnEvent(const fs::path& rollout, const std::string& type, const std::string& turn_id)
	{
		std::ofstream(rollout, std::ios::app) << nlohmann::json{{"type", "event_msg"}, {"payload", {{"type", type}, {"turn_id", turn_id}}}}.dump() << '\n';
	}
} // namespace

UAM_TEST(CodexNativeActivityKeepsRunningTurnAcrossMidTurnEnter)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	TempDir temp("codex-native-mid-turn-enter");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	const std::string id = "0194c9a0-1111-7111-8111-111111111111";
	fs::create_directories(temp.root / "sessions");
	const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
	std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
	uam::CliTerminalState terminal;
	terminal.running = true;
	const auto poll = [&] { return runtime.PollInteractiveActivity(terminal, id, temp.root, false); };
	// What the desktop and phone input paths do for every write containing CR or LF.
	const auto enter = [&]
	{
		runtime.CheckpointInteractiveSubmission(terminal);
		uam::MarkCliTerminalTurnBusy(terminal);
	};
	UAM_ASSERT(poll() == ProviderTerminalActivity::Unavailable);
	enter();
	AppendCodexTurnEvent(rollout, "task_started", "current");
	UAM_ASSERT(poll() == ProviderTerminalActivity::Busy);
	// Accepting an approval with Enter answers the running turn; it starts no other.
	enter();
	UAM_ASSERT_EQ(terminal.codex_activity_turn_id, std::string("current"));
	UAM_ASSERT(!terminal.codex_activity_awaiting_turn);
	// Busy reported by the observer re-marks the terminal without forgetting the turn either.
	uam::MarkCliTerminalTurnIdle(terminal);
	uam::MarkCliTerminalTurnBusy(terminal, false);
	UAM_ASSERT_EQ(terminal.codex_activity_turn_id, std::string("current"));
	UAM_ASSERT(poll() == ProviderTerminalActivity::Busy);
	AppendCodexTurnEvent(rollout, "task_complete", "current");
	UAM_ASSERT(poll() == ProviderTerminalActivity::Complete);

	// An Enter after Codex wrote a completion but before UAM read it must not skip that completion.
	uam::MarkCliTerminalTurnIdle(terminal);
	enter();
	AppendCodexTurnEvent(rollout, "task_started", "next");
	UAM_ASSERT(poll() == ProviderTerminalActivity::Busy);
	AppendCodexTurnEvent(rollout, "task_complete", "next");
	enter();
	UAM_ASSERT(poll() == ProviderTerminalActivity::Complete);
	// The turn that Enter queued is still observed from its own start.
	AppendCodexTurnEvent(rollout, "task_started", "queued");
	UAM_ASSERT(poll() == ProviderTerminalActivity::Busy);
	AppendCodexTurnEvent(rollout, "task_complete", "queued");
	UAM_ASSERT(poll() == ProviderTerminalActivity::Complete);
}

UAM_TEST(CodexNativeActivityReleasesSubmissionThatStartsNoTurn)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	TempDir temp("codex-native-no-turn");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	const std::string id = "0194c9a0-1111-7111-8111-111111111111";
	fs::create_directories(temp.root / "sessions");
	const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
	std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
	const std::string idle_composer = "\x1b[2K\r› Ask Codex to do anything\nGPT-6.1-Sol low · workspace · 100% context left";
	uam::CliTerminalState terminal;
	terminal.running = true;
	const auto poll = [&] { return runtime.PollInteractiveActivity(terminal, id, temp.root, false); };
	// What the input paths do for a write containing CR or LF.
	const auto enter = [&]
	{
		runtime.CheckpointInteractiveSubmission(terminal);
		uam::MarkCliTerminalTurnBusy(terminal);
	};
	// Advance the receipt clock past its deadline.
	const auto expire = [](uam::CliTerminalState& target) { target.codex_activity_awaiting_since_s -= uam::kCliTerminalTurnReceiptSeconds + 1.0; };
	UAM_ASSERT(poll() == ProviderTerminalActivity::Unavailable);
	uam::MarkCliTerminalTurnIdle(terminal);
	// Enter on an empty composer or in a local slash-command menu records nothing in the rollout.
	enter();
	UAM_ASSERT(uam::IsCliTerminalTurnBusy(terminal));
	UAM_ASSERT(poll() == ProviderTerminalActivity::Busy);
	// Past the deadline with no idle composer drawn, the turn's end is unproven: Unknown, never Busy.
	expire(terminal);
	UAM_ASSERT(poll() != ProviderTerminalActivity::Busy);
	UAM_ASSERT_EQ(terminal.lifecycle_state, uam::CliTerminalLifecycleState::Unknown);
	UAM_ASSERT(!uam::IsCliTerminalTurnBusy(terminal));
	UAM_ASSERT(!terminal.codex_activity_awaiting_turn);
	UAM_ASSERT_EQ(uam::CliTerminalInactivityRecovery(terminal, uam::GetAppTimeSeconds() + 100000.0, 1.0), uam::CliTerminalInactivityRecoveryAction::None);
	// Unknown is not a dead end: Codex drawing its idle composer later still confirms Ready.
	UAM_ASSERT(terminal.current_turn_output_bytes.empty());
	UAM_ASSERT(!uam::CliTerminalPromptConfirmsTurnIdle(terminal, runtime.RecentOutputIndicatesInputPrompt("• Working (12s • esc to interrupt)"), true, uam::GetAppTimeSeconds()));
	UAM_ASSERT(!uam::CliTerminalPromptConfirmsTurnIdle(terminal, runtime.RecentOutputIndicatesInputPrompt(idle_composer), false, uam::GetAppTimeSeconds()));
	UAM_ASSERT(uam::CliTerminalPromptConfirmsTurnIdle(terminal, runtime.RecentOutputIndicatesInputPrompt(idle_composer), true, uam::GetAppTimeSeconds()));
	// With the idle composer drawn since the Enter, the terminal is Ready.
	enter();
	UAM_ASSERT_EQ(terminal.lifecycle_state, uam::CliTerminalLifecycleState::Busy);
	terminal.current_turn_output_bytes = idle_composer;
	expire(terminal);
	UAM_ASSERT(poll() == ProviderTerminalActivity::Complete);
	uam::MarkCliTerminalTurnIdle(terminal);
	UAM_ASSERT(poll() == ProviderTerminalActivity::Unavailable);
	// A turn that starts only after the deadline is still observed to its completion.
	AppendCodexTurnEvent(rollout, "task_started", "late");
	UAM_ASSERT(poll() == ProviderTerminalActivity::Busy);
	uam::MarkCliTerminalTurnBusy(terminal, false);
	AppendCodexTurnEvent(rollout, "task_complete", "late");
	UAM_ASSERT(poll() == ProviderTerminalActivity::Complete);

	// Before a rollout is bound the same rule applies instead of reporting Busy forever.
	uam::CliTerminalState unbound;
	unbound.running = true;
	uam::MarkCliTerminalTurnBusy(unbound);
	UAM_ASSERT(runtime.PollInteractiveActivity(unbound, "", temp.root, false) == ProviderTerminalActivity::Busy);
	expire(unbound);
	UAM_ASSERT(runtime.PollInteractiveActivity(unbound, "", temp.root, false) == ProviderTerminalActivity::Unavailable);
	UAM_ASSERT_EQ(unbound.lifecycle_state, uam::CliTerminalLifecycleState::Unknown);
	uam::MarkCliTerminalTurnBusy(unbound);
	unbound.current_turn_output_bytes = idle_composer;
	expire(unbound);
	UAM_ASSERT(runtime.PollInteractiveActivity(unbound, "", temp.root, false) == ProviderTerminalActivity::Complete);
}

UAM_TEST(CodexNativeActivityRejectsUnverifiedIdentityAndFailedReads)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	TempDir temp("codex-native-identity");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	const std::string id = "0194c9a0-1111-7111-8111-111111111111";
	fs::create_directories(temp.root / "sessions");
	const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
	std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
	uam::CliTerminalState terminal;
	uam::MarkCliTerminalTurnBusy(terminal);
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, true) == ProviderTerminalActivity::Busy);
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, "invalid", temp.root, false) == ProviderTerminalActivity::Busy);
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root / "other", false) == ProviderTerminalActivity::Busy);
	UAM_ASSERT(terminal.codex_activity_rollout.empty());
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"current\"}}\n";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	fs::remove(rollout);
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	std::ofstream(rollout) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"current\"}}\n";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	uam::MarkCliTerminalStopped(terminal);
	UAM_ASSERT(terminal.codex_activity_rollout.empty());
	UAM_ASSERT(terminal.codex_activity_session_id.empty());
}

UAM_TEST(CodexNativeActivityRejectsMalformedStartAfterCompletion)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	for (const std::string& malformed : {
	    std::string("{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":123}}\n"),
	    std::string("{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\"}}\n"),
	    std::string("invalid-json\n"), std::string(300000, 'x') + '\n'})
	{
		TempDir temp("codex-native-malformed");
		ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
		const std::string id = "0194c9a0-1111-7111-8111-111111111111";
		fs::create_directories(temp.root / "sessions");
		const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
		std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
		uam::CliTerminalState terminal;
		(void)runtime.PollInteractiveActivity(terminal, id, temp.root, false);
		runtime.CheckpointInteractiveSubmission(terminal);
		std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"first\"}}\n"
		    << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"first\"}}\n" << malformed;
		UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
		for (int poll = 0; poll < 8; ++poll)
			UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
		UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	}
}

UAM_TEST(CodexNativeActivityBoundsReadsAndKeepsLaterTurnBusy)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	TempDir temp("codex-native-bounded");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	const std::string id = "0194c9a0-1111-7111-8111-111111111111";
	fs::create_directories(temp.root / "sessions");
	const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
	std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
	uam::CliTerminalState terminal;
	(void)runtime.PollInteractiveActivity(terminal, id, temp.root, false);
	runtime.CheckpointInteractiveSubmission(terminal);
	const std::uintmax_t before = terminal.codex_activity_offset;
	std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"turn_started\",\"turn_id\":\"first\"}}\n"
	    << "{\"type\":\"response_item\",\"payload\":{\"text\":\"" << std::string(300000, 'x') << "\"}}\n"
	    << "{\"type\":\"future_record\",\"payload\":false}\n"
	    << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"turn_complete\",\"turn_id\":\"first\"}}\n"
	    << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"turn_started\",\"turn_id\":\"second\"}}\n";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	UAM_ASSERT(terminal.codex_activity_offset - before <= 65536);
	for (int poll = 0; poll < 8; ++poll)
	{
		UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
		UAM_ASSERT(terminal.codex_activity_partial_line.size() <= 262144);
	}
	UAM_ASSERT_EQ(terminal.codex_activity_turn_id, std::string("second"));
	std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"turn_complete\",\"turn_id\":\"second\"}}\n";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Complete);
}

UAM_TEST(CodexNativeActivityReadsOversizedCompletionAndRejectsInvalidSuffixes)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	for (const std::string& scenario : {"valid", "stale", "bad-escape", "bad-unicode", "bad-utf8", "bad-control", "bad-suffix"})
	{
		TempDir temp("codex-large-completion");
		ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
		const std::string id = "0194c9a0-1111-7111-8111-111111111111";
		fs::create_directories(temp.root / "sessions");
		const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
		std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
		uam::CliTerminalState terminal;
		(void)runtime.PollInteractiveActivity(terminal, id, temp.root, false);
		runtime.CheckpointInteractiveSubmission(terminal);
		std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"current\"}}\n";
		UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
		// Reorder metadata after the text. Split the closing string and completion across polls.
		std::string completion = "{\"payload\":{\"last_agent_message\":\"" + std::string(300000, 'x') +
		    "\\n\\t\\\"\\\\\\uD83D\\uDE00" + std::string("\xF0\x9F\x98\x80");
		if (scenario == "valid") completion += "\\uD83D";
		if (scenario == "bad-control") completion += '\t';
		if (scenario == "bad-escape") completion += "\\q";
		if (scenario == "bad-unicode") completion += "\\uD800x";
		if (scenario == "bad-utf8") completion += std::string("\xF0\x80\x80\x80");
		std::ofstream(rollout, std::ios::app) << completion;
		for (int poll = 0; poll < 8; ++poll)
		{
			const std::uintmax_t before = terminal.codex_activity_offset;
			UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
			UAM_ASSERT(terminal.codex_activity_offset - before <= 65536);
			UAM_ASSERT(terminal.codex_activity_partial_line.size() <= 262144);
			UAM_ASSERT(terminal.codex_activity_string_cursor.token.size() <= 12);
		}
		if (scenario == "valid")
		{
			std::ofstream(rollout, std::ios::app) << "\\uDE00" << std::string("\xF0\x9F");
			UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
			std::ofstream(rollout, std::ios::app) << std::string("\x98\x80");
		}
		const std::string turn_id = scenario == "stale" ? "older" : "current";
		std::ofstream(rollout, std::ios::app) << "\",\"turn_id\":\"" << turn_id << "\",\"type\":\"task_complete\"},\"type\":\"event_msg\"}"
		    << (scenario == "bad-suffix" ? "garbage\n" : "\n");
		const ProviderTerminalActivity activity = runtime.PollInteractiveActivity(terminal, id, temp.root, false);
		if (scenario == "valid") UAM_ASSERT(activity == ProviderTerminalActivity::Complete);
		else UAM_ASSERT(activity == ProviderTerminalActivity::Busy);
		if (scenario == "stale")
		{
			std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"current\"}}\n";
			UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Complete);
		}
	}
}

UAM_TEST(CodexNativeActivityReadsBothCopiesOfLargeCompletedAgentMessage)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	TempDir temp("codex-large-agent-item");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	const std::string id = "0194c9a0-1111-7111-8111-111111111111";
	fs::create_directories(temp.root / "sessions");
	const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
	std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
	uam::CliTerminalState terminal;
	(void)runtime.PollInteractiveActivity(terminal, id, temp.root, false);
	runtime.CheckpointInteractiveSubmission(terminal);
	std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"current\"}}\n";
	UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
	const std::string reply(300000, 'x');
	std::ofstream(rollout, std::ios::app) << nlohmann::json{{"type", "event_msg"}, {"payload", {{"type", "item_completed"},
	    {"item", {{"type", "AgentMessage"}, {"content", nlohmann::json::array({{{"type", "Text"}, {"text", reply}}})}}}}}}.dump() << '\n';
	for (int poll = 0; poll < 8; ++poll)
	{
		UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
		UAM_ASSERT(terminal.codex_activity_partial_line.size() <= 262144);
	}
	std::ofstream(rollout, std::ios::app) << nlohmann::json{{"type", "event_msg"}, {"payload", {{"type", "task_complete"},
	    {"turn_id", "current"}, {"last_agent_message", reply}}}}.dump() << '\n';
	ProviderTerminalActivity activity = ProviderTerminalActivity::Busy;
	for (int poll = 0; poll < 8; ++poll) activity = runtime.PollInteractiveActivity(terminal, id, temp.root, false);
	UAM_ASSERT(activity == ProviderTerminalActivity::Complete);
}

UAM_TEST(CodexNativeSubmissionCheckpointSkipsOnlyTheAbandonedRecordTail)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile());
	if (!runtime.IsEnabled()) return;
	for (const std::string& scenario : {"empty", "newline", "partial-record", "partial-completion"})
	{
		TempDir temp("codex-checkpoint-tail");
		ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
		const std::string id = "0194c9a0-1111-7111-8111-111111111111";
		fs::create_directories(temp.root / "sessions");
		const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
		std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
		uam::CliTerminalState terminal;
		(void)runtime.PollInteractiveActivity(terminal, id, temp.root, false);
		if (scenario == "empty") std::ofstream(rollout, std::ios::trunc);
		// partial-record: a record with no tracked turn is mid-write at the Enter, so its tail is abandoned.
		// partial-completion: the completion of tracked turn "old" is mid-write; the Enter answers that turn.
		const bool partial = scenario == "partial-record" || scenario == "partial-completion";
		const bool tracked = scenario == "partial-completion";
		if (partial)
		{
			if (tracked) std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"old\"}}\n";
			std::ofstream(rollout, std::ios::app) << (tracked ? "{\"payload\":{\"last_agent_message\":\"" : "{\"type\":\"response_item\",\"payload\":{\"text\":\"")
			    << std::string(300000, 'x') << "\\uD83D";
			for (int poll = 0; poll < 8; ++poll)
				UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
			UAM_ASSERT(terminal.codex_activity_string_cursor.compacting);
			UAM_ASSERT(!terminal.codex_activity_string_cursor.token.empty());
		}
		runtime.CheckpointInteractiveSubmission(terminal);
		UAM_ASSERT(terminal.codex_activity_partial_line.empty() != tracked);
		UAM_ASSERT(terminal.codex_activity_string_cursor.token.empty() != tracked);
		UAM_ASSERT(terminal.codex_activity_string_cursor.inside_string == tracked);
		UAM_ASSERT(terminal.codex_activity_string_cursor.discard_checkpoint_tail == (scenario == "partial-record"));
		if (partial)
		{
			std::ofstream(rollout, std::ios::app) << (tracked ? "\\uDE00\",\"turn_id\":\"old\",\"type\":\"task_complete\"},\"type\":\"event_msg\"}\n" : "\\uDE00\"}}\n");
			UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == (tracked ? ProviderTerminalActivity::Complete : ProviderTerminalActivity::Busy));
		}
		std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"fresh\"}}\n";
		UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Busy);
		std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"fresh\"}}\n";
		UAM_ASSERT(runtime.PollInteractiveActivity(terminal, id, temp.root, false) == ProviderTerminalActivity::Complete);
	}
}

UAM_TEST(CodexNativeCompletionClearsBusyDespiteStaleTerminalRedraws)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("codex-native-poll");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	const std::string id = "0194c9a0-1111-7111-8111-111111111111";
	fs::create_directories(temp.root / "sessions");
	const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
	std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "native-completion";
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.native_session_id = id;
	chat.workspace_directory = temp.root.string();
	app.chats.push_back(chat);
	uam::CliTerminalState terminal;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.attached_session_id = id;
	terminal.last_sync_time_s = uam::GetAppTimeSeconds();
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> argv{"cmd.exe", "/C", "ping -n 31 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv{"/bin/cat"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, temp.root, argv, &error));
	terminal.running = true;
	uam::MarkCliTerminalTurnIdle(terminal);
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	UAM_ASSERT(uam::WriteToCliTerminal(terminal, "synthetic\r", 10));
	uam::MarkCliTerminalTurnBusy(terminal);
	terminal.current_turn_output_bytes = "Working (5s • esc to interrupt)\n› Ask Codex to do anything";
	std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"current\"}}\n";
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	const bool busy_before_completion = uam::IsCliTerminalTurnBusy(terminal);
	std::ofstream(rollout, std::ios::app) << "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"current\"}}\n";
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	const bool idle_after_completion = uam::CliTerminalLifecycleIsIdleLive(terminal);
	uam::StopCliTerminal(terminal, false, uam::CliTerminalStopMode::FastExit);
	UAM_ASSERT(busy_before_completion);
	UAM_ASSERT(idle_after_completion);
#endif
}

UAM_TEST(CodexCliViewEnterWithoutNewTurnDoesNotStayBusy)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("codex-native-enter");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	const std::string id = "0194c9a0-1111-7111-8111-111111111111";
	fs::create_directories(temp.root / "sessions");
	const fs::path rollout = temp.root / "sessions" / (id + ".jsonl");
	std::ofstream(rollout) << nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", id}, {"cwd", temp.root.string()}}}}.dump() << '\n';
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "native-enter";
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.native_session_id = id;
	chat.workspace_directory = temp.root.string();
	app.chats.push_back(chat);
	uam::CliTerminalState terminal;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.attached_session_id = id;
	terminal.last_sync_time_s = uam::GetAppTimeSeconds();
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> argv{"cmd.exe", "/C", "ping -n 31 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv{"/bin/cat"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, temp.root, argv, &error));
	terminal.running = true;
	uam::MarkCliTerminalTurnIdle(terminal);
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	// Each write below is followed by what HandleWriteCliInput does for input containing CR or LF.
	const bool prompt_written = uam::WriteToCliTerminal(terminal, "run ls in the parent folder\r", 28);
	uam::MarkCliTerminalTurnBusy(terminal);
	AppendCodexTurnEvent(rollout, "task_started", "current");
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	const bool busy_in_turn = uam::IsCliTerminalTurnBusy(terminal);
	// Accepting the command approval with Enter, then the turn completes.
	const bool approval_written = uam::WriteToCliTerminal(terminal, "\r", 1);
	uam::MarkCliTerminalTurnBusy(terminal);
	AppendCodexTurnEvent(rollout, "task_complete", "current");
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	const bool idle_after_approved_turn = uam::CliTerminalLifecycleIsIdleLive(terminal);
	// Enter on the empty composer: Codex starts no turn and records nothing.
	const bool empty_enter_written = uam::WriteToCliTerminal(terminal, "\r", 1);
	uam::MarkCliTerminalTurnBusy(terminal);
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	const bool busy_within_receipt = uam::IsCliTerminalTurnBusy(terminal);
	// Past the receipt deadline with no idle composer drawn (no PTY output at all on Windows), the end is unproven.
	terminal.codex_activity_awaiting_since_s -= uam::kCliTerminalTurnReceiptSeconds + 1.0;
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	const bool unknown_after_receipt = terminal.lifecycle_state == uam::CliTerminalLifecycleState::Unknown && !uam::IsCliTerminalTurnBusy(terminal) &&
	    uam::CliTerminalInactivityRecovery(terminal, uam::GetAppTimeSeconds() + 100000.0, 1.0) == uam::CliTerminalInactivityRecoveryAction::None;
	// The same Enter when Codex redraws its idle composer returns the terminal to Ready.
	const bool second_enter_written = uam::WriteToCliTerminal(terminal, "\r", 1);
	uam::MarkCliTerminalTurnBusy(terminal);
	terminal.current_turn_output_bytes += "\x1b[2K\r› Ask Codex to do anything\nGPT-6.1-Sol low · workspace · 100% context left";
	terminal.codex_activity_awaiting_since_s -= uam::kCliTerminalTurnReceiptSeconds + 1.0;
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	const bool idle_after_receipt = uam::CliTerminalLifecycleIsIdleLive(terminal);
	const bool handoff_allowed = !uam::CliTerminalBlocksAcpHandoff(terminal);
	uam::StopCliTerminal(terminal, false, uam::CliTerminalStopMode::FastExit);
	UAM_ASSERT(prompt_written && approval_written && empty_enter_written && second_enter_written);
	UAM_ASSERT(busy_in_turn);
	UAM_ASSERT(idle_after_approved_turn);
	UAM_ASSERT(busy_within_receipt);
	UAM_ASSERT(unknown_after_receipt);
	UAM_ASSERT(idle_after_receipt);
	UAM_ASSERT(handoff_allowed);
#endif
}

UAM_TEST(CliInitialPromptCanSettleImmediately)
{
	uam::CliTerminalState terminal;
	terminal.running = true;
	uam::MarkCliTerminalTurnBusy(terminal, false);
	terminal.last_busy_time_s = 100.0;
	terminal.current_turn_output_bytes = "\xE2\x80\xBA Send message";

	UAM_ASSERT(uam::CliTerminalPromptConfirmsTurnIdle(
	    terminal,
	    ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile()).RecentOutputIndicatesInputPrompt(terminal.current_turn_output_bytes),
	    true,
	    100.05));
}

UAM_TEST(CliStalePromptCannotPoisonLaterTurnOutput)
{
	const std::string old_prompt = "\xE2\x80\xBA Send message";
	uam::CliTerminalState terminal;
	terminal.running = true;
	terminal.recent_output_bytes = old_prompt;
	terminal.current_turn_output_bytes = old_prompt;

	uam::MarkCliTerminalTurnBusy(terminal);
	terminal.last_busy_time_s = 100.0;

	terminal.current_turn_output_bytes.append(old_prompt);
	UAM_ASSERT(!uam::CliTerminalPromptConfirmsTurnIdle(
	    terminal,
	    ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile()).RecentOutputIndicatesInputPrompt(terminal.current_turn_output_bytes),
	    true,
	    100.05));
	UAM_ASSERT(terminal.current_turn_output_bytes.empty());

	terminal.current_turn_output_bytes.append("\nWorking on the next turn");
	UAM_ASSERT(!uam::CliTerminalPromptConfirmsTurnIdle(
	    terminal,
	    ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile()).RecentOutputIndicatesInputPrompt(terminal.current_turn_output_bytes),
	    true,
	    100.5));

	terminal.current_turn_output_bytes.append("\n\xE2\x80\xBA Send message");
	UAM_ASSERT(uam::CliTerminalPromptConfirmsTurnIdle(
	    terminal,
	    ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile()).RecentOutputIndicatesInputPrompt(terminal.current_turn_output_bytes),
	    true,
	    100.6));
	UAM_ASSERT_EQ(terminal.recent_output_bytes, old_prompt);
}

UAM_TEST(CliFastPromptSettlesWithoutAdditionalOutput)
{
	uam::CliTerminalState terminal;
	terminal.running = true;
	uam::MarkCliTerminalTurnBusy(terminal);
	terminal.last_busy_time_s = 100.0;
	terminal.current_turn_output_bytes = "\xE2\x80\xBA Send message";

	UAM_ASSERT(!uam::CliTerminalPromptConfirmsTurnIdle(
	    terminal,
	    ProviderRuntimeRegistry::Resolve(ProviderProfileStore::DefaultCodexProfile()).RecentOutputIndicatesInputPrompt(terminal.current_turn_output_bytes),
	    true,
	    100.05));
	UAM_ASSERT(terminal.current_turn_output_bytes.empty());
	UAM_ASSERT(uam::CliTerminalPromptConfirmsTurnIdle(terminal, false, false, 100.3));
}

UAM_TEST(CliLifecycleTransitionsDriveBackgroundShutdownEligibility)
{
	uam::AppState app;
	app.settings.cli_idle_timeout_seconds = 60;
	uam::CliTerminalState terminal;
	terminal.running = true;
	terminal.frontend_chat_id = "chat-1";
	terminal.attached_chat_id = "chat-1";
	terminal.attached_session_id = "native-1";

	uam::MarkCliTerminalTurnBusy(terminal);
	UAM_ASSERT_EQ(uam::kCliTerminalProcessingLifecycleStates.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(uam::kCliTerminalDefaultRows, 24);
	UAM_ASSERT_EQ(uam::kCliTerminalDefaultCols, 80);
	UAM_ASSERT_EQ(uam::ClampCliTerminalResizeRows(0), 1);
	UAM_ASSERT_EQ(uam::ClampCliTerminalResizeCols(0), 1);
	UAM_ASSERT_EQ(uam::ClampCliTerminalLaunchRows(0), 8);
	UAM_ASSERT_EQ(uam::ClampCliTerminalLaunchCols(0), 20);
	UAM_ASSERT_EQ(uam::CliDiagnosticQuotedField("quote\" newline\nslash\\"), std::string("\"quote\\\" newline slash\\\\\""));
	const std::string nearly_full_diagnostic_field(uam::kCliDiagnosticFieldMaxBytes - 1, 'x');
	UAM_ASSERT_EQ(uam::CliDiagnosticQuotedField(nearly_full_diagnostic_field + "\""), "\"" + nearly_full_diagnostic_field + "...\"");
	UAM_ASSERT_EQ(uam::CliDiagnosticQuotedField(nearly_full_diagnostic_field + "\\"), "\"" + nearly_full_diagnostic_field + "...\"");
	UAM_ASSERT(uam::CliTerminalLifecycleStateIsProcessing(uam::CliTerminalLifecycleState::Busy));
	UAM_ASSERT(uam::CliTerminalLifecycleStateIsProcessing(uam::CliTerminalLifecycleState::ShuttingDown));
	UAM_ASSERT(!uam::CliTerminalLifecycleStateIsProcessing(uam::CliTerminalLifecycleState::Idle));
	UAM_ASSERT_EQ(terminal.lifecycle_state, uam::CliTerminalLifecycleState::Busy);
	UAM_ASSERT_EQ(terminal.turn_state, uam::CliTerminalTurnState::Busy);
	UAM_ASSERT_EQ(uam::CliLifecycleStateLabel(terminal), std::string(uam::CliTerminalLifecycleStateLabel(terminal)));
	UAM_ASSERT_EQ(std::string(uam::CliTurnStateLabel(terminal)), std::string("busy"));
	UAM_ASSERT(terminal.generation_in_progress);
	terminal.last_idle_confirmed_time_s = 1.0;
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "chat-2", 121.0));

	uam::MarkCliTerminalTurnIdle(terminal);
	UAM_ASSERT_EQ(terminal.lifecycle_state, uam::CliTerminalLifecycleState::Idle);
	UAM_ASSERT_EQ(terminal.turn_state, uam::CliTerminalTurnState::Idle);
	UAM_ASSERT_EQ(std::string(uam::CliTurnStateLabel(terminal)), std::string("idle"));
	UAM_ASSERT(!terminal.generation_in_progress);
	terminal.last_idle_confirmed_time_s = 59.0;
	terminal.idle_interaction_started_time_s = 0.001;
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "chat-2", 120.001));
	app.settings.cli_idle_timeout_seconds = 120;
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "chat-2", 120.001));
	app.settings.cli_idle_timeout_seconds = 60;
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, std::string_view("xxchat-2yy").substr(2, 6), 120.001));
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "chat-1", 120.001));
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "native-1", 120.001));

	terminal.ui_attached = true;
	terminal.ui_attachment_id = "replacement-view";
	UAM_ASSERT(!uam::DetachCliTerminalUi(terminal, "old-view"));
	UAM_ASSERT(!uam::DetachCliTerminalUi(terminal, ""));
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "chat-2", 120.001));
	UAM_ASSERT(uam::DetachCliTerminalUi(terminal, "replacement-view"));
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "chat-2", 120.001));
	UAM_ASSERT(uam::DetachCliTerminalUi(terminal, "replacement-view"));


	app.chats_with_unseen_updates.insert("chat-1");
	uam::ClearCliReadyForChat(app, std::string_view("xx chat-1 yy").substr(2, 8));
	UAM_ASSERT(app.chats_with_unseen_updates.empty());
}

UAM_TEST(CliTerminalComposerDraftClearsOnlyOnSubmittedLine)
{
	uam::CliTerminalState terminal;
	const auto note = [&terminal](std::string_view bytes)
	{
		uam::NoteCliTerminalComposerInput(terminal, bytes);
		return uam::CliTerminalComposerMayHoldDraft(terminal);
	};
	UAM_ASSERT(!uam::CliTerminalComposerMayHoldDraft(terminal));
	UAM_ASSERT(note("delete the build folder and redeploy"));
	// Interrupts, a lone Escape, focus and mouse reports and terminal replies add no text and clear none.
	UAM_ASSERT(note("\x03"));
	UAM_ASSERT(note("\x1b"));
	UAM_ASSERT(note("\x1b[I"));
	UAM_ASSERT(!note("\r"));
	UAM_ASSERT(!note("\x03"));
	UAM_ASSERT(!note("\x1b"));
	UAM_ASSERT(!note("\x1b[O"));
	UAM_ASSERT(!note("\x1b[<0;12;5M"));
	UAM_ASSERT(!note("\x1b[12;40R"));
	// History recall and single-key answers can leave text in the composer.
	UAM_ASSERT(note("\x1b[A"));
	UAM_ASSERT(!note("ask\r"));
	UAM_ASSERT(note("y"));
	UAM_ASSERT(!note("\r\n"));
	// Line breaks inside a draft are not submissions.
	UAM_ASSERT(note("first line\x1b\r"));
	UAM_ASSERT(!note("second line\r"));
	UAM_ASSERT(note("\n"));
	UAM_ASSERT(!note("\r"));
	UAM_ASSERT(note("line\\"));
	UAM_ASSERT(note("\r"));
	UAM_ASSERT(!note("\r"));
	UAM_ASSERT(note("\x1b[200~pasted\r"));
	UAM_ASSERT(!note("\x1b[201~\r"));
	UAM_ASSERT(!note("\x1b[200~one\ntwo\x1b[201~\r"));
	// UAM's own status command sits unsubmitted in the composer until its Enter.
	terminal.native_identity_query_phase = 2;
	UAM_ASSERT(uam::CliTerminalComposerMayHoldDraft(terminal));
	terminal.native_identity_query_phase = 3;
	UAM_ASSERT(!uam::CliTerminalComposerMayHoldDraft(terminal));
	// Input typed while the status reply is pending reaches the composer once the query finishes.
	terminal.native_identity_deferred_input = "draft";
	UAM_ASSERT(uam::CliTerminalComposerMayHoldDraft(terminal));
	terminal.native_identity_deferred_input.clear();

	uam::AppState app;
	app.settings.cli_idle_timeout_seconds = 60;
	terminal.running = true;
	terminal.frontend_chat_id = "chat-1";
	terminal.attached_chat_id = "chat-1";
	uam::MarkCliTerminalTurnIdle(terminal);
	terminal.idle_interaction_started_time_s = 1.0;
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "", 1000.0));
	UAM_ASSERT(note("draft"));
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "", 1000.0));
	terminal.native_identity_query_phase = 2;
	UAM_ASSERT(note("\r"));
	UAM_ASSERT(!terminal.composer_may_hold_draft);
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "", 1000.0));
	terminal.native_identity_query_phase = 0;
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "", 1000.0));
}

UAM_TEST(CliTerminalShutdownNeverSubmitsAnUnsentDraft)
{
	TempDir temp("uam-cli-quit-draft");
	uam::AppState app;
	app.settings.cli_idle_timeout_seconds = 60;
	const fs::path submitted = temp.root / "submitted.txt";
	// The child records a line only once one is submitted; typed text without Enter stays in its input buffer.
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/C", "set /p line=&& echo submitted>submitted.txt& ping -n 31 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line && echo submitted > submitted.txt; sleep 30"};
#endif
	uam::CliTerminalState quitting;
	uam::CliTerminalState stopping;
	struct StopBoth
	{
		uam::CliTerminalState& first;
		uam::CliTerminalState& second;
		~StopBoth()
		{
			uam::StopCliTerminal(first, false, uam::CliTerminalStopMode::FastExit);
			uam::StopCliTerminal(second, false, uam::CliTerminalStopMode::FastExit);
		}
	} cleanup{quitting, stopping};
	const auto start_with_draft = [&](uam::CliTerminalState& terminal)
	{
		std::string error;
		UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, temp.root, argv, &error));
		terminal.running = true;
		terminal.frontend_chat_id = "chat-1";
		terminal.attached_chat_id = "chat-1";
		uam::MarkCliTerminalTurnIdle(terminal);
		UAM_ASSERT(uam::WriteToCliTerminal(terminal, "draft", 5));
		UAM_ASSERT(uam::CliTerminalComposerMayHoldDraft(terminal));
	};

	start_with_draft(quitting);
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, quitting, "", uam::GetAppTimeSeconds() + 3600.0));
	// Safety must not rest on the draft heuristic: Enter in a file picker or an approval overlay leaves text unsubmitted.
	quitting.composer_may_hold_draft = false;
	uam::BeginCliTerminalIdleShutdown(quitting);
	UAM_ASSERT_EQ(quitting.lifecycle_state, uam::CliTerminalLifecycleState::ShuttingDown);
	// The platform exit request ends the child without typing anything into it.
	// Drain the output while waiting: Windows reports a ConPTY exit only once its output pipe reads as broken.
	IPlatformTerminalRuntime& runtime = PlatformServicesFactory::Instance().terminal_runtime;
	bool exited = false;
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline && !fs::exists(submitted) && !exited)
	{
		char buffer[1024];
		while (runtime.ReadCliTerminalOutput(quitting, buffer, sizeof(buffer)) > 0) {}
		exited = runtime.PollCliTerminalProcessExited(quitting);
		if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	UAM_ASSERT(!fs::exists(submitted));
	UAM_ASSERT(exited);
	uam::StopCliTerminal(quitting, false, uam::CliTerminalStopMode::FastExit);
	UAM_ASSERT(!quitting.running);
	UAM_ASSERT(!uam::CliTerminalComposerMayHoldDraft(quitting));

	// The default graceful stop (StopAllCliTerminals, relaunch) typed the quit command on Windows before terminating.
	start_with_draft(stopping);
	stopping.composer_may_hold_draft = false;
	uam::StopCliTerminal(stopping);
	UAM_ASSERT(!fs::exists(submitted));
}

UAM_TEST(UnknownNativeActivityDoesNotReportReadyOrAllowAutomaticInterruption)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "unknown-native";
	chat.provider_id = ProviderProfileStore::DefaultOpenCodeProfile().id;
	chat.native_session_id = "ses_unknown";
	app.chats.push_back(chat);
	app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
	uam::CliTerminalState& terminal = *app.cli_terminals.back();
	terminal.running = true;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.uses_prompt_activity_tracking = ProviderRuntimeRegistry::ResolveById(chat.provider_id).SupportsInteractivePromptTracking();
	UAM_ASSERT(!terminal.uses_prompt_activity_tracking);
	uam::MarkCliTerminalTurnBusy(terminal);
	UAM_ASSERT_EQ(terminal.lifecycle_state, uam::CliTerminalLifecycleState::Unknown);
	UAM_ASSERT_EQ(terminal.turn_state, uam::CliTerminalTurnState::Unknown);
	UAM_ASSERT(!terminal.generation_in_progress);
	UAM_ASSERT(!uam::CliTerminalLifecycleIsProcessing(terminal));
	UAM_ASSERT(!uam::CliTerminalLifecycleIsIdleLive(terminal));
	UAM_ASSERT(!uam::CliTerminalPromptConfirmsTurnIdle(terminal, true, true, 1000.0));
	UAM_ASSERT_EQ(uam::CliTerminalInactivityRecovery(terminal, 1000.0, 1.0), uam::CliTerminalInactivityRecoveryAction::None);
	terminal.last_idle_confirmed_time_s = 1.0;
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "elsewhere", 1000.0));
	UAM_ASSERT(uam::ChatHasBusyCliTerminal(app, chat.id));
	UAM_ASSERT(uam::RuntimeShouldKeepSystemAwake(app));
	std::string error;
	UAM_ASSERT(!uam::PrepareCliTerminalForAcpLaunch(app, chat.id, &error));
	UAM_ASSERT(error.find("exit the native CLI") != std::string::npos && terminal.running);
	UAM_ASSERT(!uam::RequestCliTerminalSteer(terminal, "new instructions", false, &error));
	UAM_ASSERT(terminal.pending_steer_prompt.empty());
	terminal.pending_steer_prompt = "retain pending prompt";
	terminal.pending_steer_started_time_s = 1.0;
	UAM_ASSERT_EQ(uam::CliTerminalSteerRecovery(terminal, 1000.0), uam::CliTerminalSteerRecoveryAction::None);
	const nlohmann::json state = uam::StateSerializer::Serialize(app);
	const nlohmann::json& serialized = state["chats"][0]["cliTerminal"];
	UAM_ASSERT_EQ(serialized["lifecycleState"], "unknown");
	UAM_ASSERT_EQ(serialized["turnState"], "unknown");
	UAM_ASSERT(!serialized["processing"].get<bool>() && !serialized["active"].get<bool>());
	UAM_ASSERT(serialized["running"].get<bool>());
	terminal.running = false;
	uam::MarkCliTerminalStopped(terminal);
	UAM_ASSERT(!uam::ChatHasBusyCliTerminal(app, chat.id));
#endif
}

UAM_TEST(CliWriteTransportFailureCannotRemainRunning)
{
	uam::CliTerminalState terminal;
	terminal.running = true;
	terminal.should_launch = true;
	uam::MarkCliTerminalTurnBusy(terminal);

	constexpr char input = 'x';
	UAM_ASSERT(!uam::WriteToCliTerminal(terminal, &input, 1));
	UAM_ASSERT(!terminal.running);
	UAM_ASSERT(!terminal.should_launch);
	UAM_ASSERT_EQ(terminal.lifecycle_state, uam::CliTerminalLifecycleState::Stopped);
	UAM_ASSERT(!terminal.last_error.empty());
}

UAM_TEST(CliMissingOutputTransportCannotRemainRunning)
{
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	uam::CliTerminalState terminal;
	terminal.running = true;
	terminal.should_launch = true;
	uam::MarkCliTerminalTurnBusy(terminal);

	UAM_ASSERT(uam::PollCliTerminal(nullptr, app, terminal, false));
	UAM_ASSERT(!terminal.running);
	UAM_ASSERT(!terminal.should_launch);
	UAM_ASSERT_EQ(terminal.lifecycle_state, uam::CliTerminalLifecycleState::Stopped);
	UAM_ASSERT(!terminal.last_error.empty());
}

UAM_TEST(CliOutputDoesNotTriggerRedundantStateSerialization)
{
	TempDir temp("uam-terminal-output-change");
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "terminal-output-only";
	chat.provider_id = ProviderProfileStore::DefaultOpenCodeProfile().id;
	app.chats.push_back(chat);

	uam::CliTerminalState terminal;
	terminal.rows = 24;
	terminal.cols = 80;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.lifecycle_state = uam::CliTerminalLifecycleState::Idle;
	terminal.turn_state = uam::CliTerminalTurnState::Idle;
	terminal.last_sync_time_s = uam::GetAppTimeSeconds();
	std::string error;
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/C", "<nul set /p=raw-output & ping -n 11 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv = {"/bin/sh", "-c", "printf raw-output; sleep 10"};
#endif
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, temp.root, argv, &error));
	terminal.running = true;

	bool polled_output = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline && !polled_output)
	{
		const bool changed = uam::PollCliTerminal(nullptr, app, terminal, false);
		if (terminal.recent_output_bytes.find("raw-output") != std::string::npos)
		{
			UAM_ASSERT(!changed);
			polled_output = true;
		}
		else
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
	uam::StopCliTerminal(terminal);
	UAM_ASSERT(polled_output);
}

#if defined(__APPLE__)
UAM_TEST(CliOutputIsDrainedInBoundedUiThreadBatches)
{
	TempDir temp("uam-terminal-output-budget");
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	uam::CliTerminalState terminal;
	terminal.rows = 24;
	terminal.cols = 80;
	terminal.last_sync_time_s = uam::GetAppTimeSeconds();
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(
	    terminal, temp.root, {"/bin/sh", "-c", "yes x | head -c 131072; sleep 10"}, &error));
	terminal.running = true;
	std::size_t previous_bytes = 0;
	bool drained_multiple_batches = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline && !drained_multiple_batches)
	{
		(void)uam::PollCliTerminal(nullptr, app, terminal, false);
		const std::size_t current_bytes = terminal.recent_output_bytes.size();
		UAM_ASSERT(current_bytes - previous_bytes <= 32 * 1024);
		previous_bytes = current_bytes;
		drained_multiple_batches = current_bytes > 64 * 1024;
		if (!drained_multiple_batches) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	uam::StopCliTerminal(terminal);
	UAM_ASSERT(drained_multiple_batches);
}

UAM_TEST(RemoteTerminalFindsUserInstalledCliOutsideSshPath)
{
	TempDir temp("uam-remote-terminal-path");
	const fs::path cli_directory = temp.root / ".local/bin";
	fs::create_directories(cli_directory);
	const fs::path cli = cli_directory / "remote-cli-fixture";
	UAM_ASSERT(uam::io::WriteTextFile(cli, "#!/bin/sh\nprintf 'remote-cli-ready\\n'\n"));
	fs::permissions(cli, fs::perms::owner_exec, fs::perm_options::add);
	const fs::path runner = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
	const std::string spec = uam::remote::BuildProcessProxySpec(
	    "terminal", temp.root, {"remote-cli-fixture"}, {});
	uam::platform::StdioProcessPlatformFields process;
	std::string error;
	auto& service = PlatformServicesFactory::Instance().process_service;
	UAM_ASSERT(service.StartStdioProcess(process, temp.root, {runner.string(), "terminal", spec},
	    &error, {{"HOME", temp.root.string()}, {"PATH", "/usr/bin:/bin"}}));
	std::string output;
	bool exited = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline && !exited)
	{
		char buffer[256];
		const std::ptrdiff_t bytes = service.ReadStdioProcessStdout(process, buffer, sizeof(buffer));
		if (bytes > 0) output.append(buffer, static_cast<std::size_t>(bytes));
		exited = service.PollStdioProcessExited(process);
		if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	service.CloseStdioProcessHandles(process);
	UAM_ASSERT(exited);
	UAM_ASSERT(uam::strings::Contains(output, "remote-cli-ready"));
}
#endif

UAM_TEST(CliTerminalSteeringInputIsBracketedAndDropsUnsafeControls)
{
	const std::string input = uam::BuildCliTerminalPromptInput(std::string_view("xx  Change\x1b[31m direction\nnow  yy").substr(2, 30));
	UAM_ASSERT(input.starts_with("\x1b[200~"));
	UAM_ASSERT(input.ends_with("\x1b[201~\r"));
	UAM_ASSERT(input.find('\x1b', 1) == std::string::npos || input.find('\x1b', 1) == input.size() - 7);
	UAM_ASSERT(input.find("Change[31m direction\nnow") != std::string::npos);
	UAM_ASSERT(uam::BuildCliTerminalPromptInput(" \x01\x02 ").empty());

	uam::CliTerminalState terminal;
	terminal.running = true;
	uam::MarkCliTerminalTurnBusy(terminal);
	std::string error;
	UAM_ASSERT(!uam::RequestCliTerminalSteer(terminal, "Preserve this", false, &error));
	UAM_ASSERT_EQ(terminal.pending_steer_prompt, std::string("Preserve this"));
	UAM_ASSERT(error.find("retained for retry") != std::string::npos);
	UAM_ASSERT(!uam::RequestCliTerminalSteer(terminal, "Duplicate", false, &error));
	UAM_ASSERT_EQ(terminal.pending_steer_prompt, std::string("Preserve this"));
	UAM_ASSERT(!uam::RequestCliTerminalSteer(terminal, "Changed retry", true, &error));
	UAM_ASSERT_EQ(terminal.pending_steer_prompt, std::string("Preserve this"));

	terminal.pending_steer_started_time_s = 100.0;
	terminal.pending_steer_restart_attempted = false;
	UAM_ASSERT_EQ(uam::CliTerminalSteerRecovery(terminal, 102.9), uam::CliTerminalSteerRecoveryAction::None);
	UAM_ASSERT_EQ(uam::CliTerminalSteerRecovery(terminal, 103.0), uam::CliTerminalSteerRecoveryAction::Restart);
	terminal.pending_steer_restart_attempted = true;
	terminal.last_error.clear();
	UAM_ASSERT_EQ(uam::CliTerminalSteerRecovery(terminal, 109.9), uam::CliTerminalSteerRecoveryAction::None);
	UAM_ASSERT_EQ(uam::CliTerminalSteerRecovery(terminal, 110.0), uam::CliTerminalSteerRecoveryAction::ReportTimeout);
}

UAM_TEST(CliTerminalActiveHelpersUseTrimmedIdentity)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "chat-1";
	chat.native_session_id = " native-1 ";
	app.chats.push_back(chat);

	UAM_ASSERT(!uam::HasAnyActiveCliTerminal(app));
	UAM_ASSERT(!uam::ChatHasActiveCliTerminal(app, "chat-1"));
	UAM_ASSERT(uam::ChatExists(app, " chat-1 "));
	UAM_ASSERT(uam::NativeChatMatchesPreferredSyncId(chat, " chat-1 "));
	UAM_ASSERT(uam::NativeChatMatchesPreferredSyncId(chat, " native-1 "));
	UAM_ASSERT(!uam::NativeChatMatchesPreferredSyncId(chat, "   "));
	UAM_ASSERT(!uam::NativeChatMatchesPreferredSyncId(chat, "other-chat"));
	uam::MarkChatUnseen(app, " chat-1 ");
	UAM_ASSERT(app.chats_with_unseen_updates.contains("chat-1"));
	UAM_ASSERT(!app.chats_with_unseen_updates.contains(" chat-1 "));

	app.cli_terminals.push_back(nullptr);
	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->running = true;
	terminal->attached_chat_id = " chat-1 ";
	app.cli_terminals.push_back(std::move(terminal));

	UAM_ASSERT(uam::HasAnyActiveCliTerminal(app));
	UAM_ASSERT(uam::ChatHasActiveCliTerminal(app, "chat-1"));
	UAM_ASSERT(uam::ChatHasActiveCliTerminal(app, " chat-1 "));
	UAM_ASSERT(uam::FindCliTerminalForChat(app, std::string_view("xxchat-1yy").substr(2, 6)) != nullptr);
	UAM_ASSERT_EQ(uam::NormalizeChatSyncTargetId(std::string_view("xx chat-1 yy").substr(2, 8)), std::string("chat-1"));
	UAM_ASSERT(!uam::ChatHasActiveCliTerminal(app, "  "));
	UAM_ASSERT(!uam::ChatHasActiveCliTerminal(app, "other-chat"));
}

UAM_TEST(ChatRuntimeHelpersRecognizeAcpAndCliActiveTurns)
{
	uam::AppState app;
	UAM_ASSERT(!uam::ChatHasActiveAcpSession(app, "chat-1"));
	UAM_ASSERT(!uam::ChatHasBusyCliTerminal(app, "chat-1"));
	UAM_ASSERT(!uam::ChatHasRunningRuntime(app, "chat-1"));

	ChatSession idle_chat;
	idle_chat.id = "chat-1";
	idle_chat.native_session_id = "native-1";
	app.chats.push_back(idle_chat);
	UAM_ASSERT(!uam::ChatHasBusyCliTerminal(app, " chat-1 "));
	UAM_ASSERT(!uam::ChatHasBusyCliTerminal(app, "native-1"));
	app.chats.clear();

	auto acp = std::make_unique<uam::AcpSessionState>();
	acp->chat_id = " chat-1 ";
	acp->running = true;
	acp->waiting_for_user_input = true;
	UAM_ASSERT(uam::AcpSessionIsWaitingForInput(*acp));
	UAM_ASSERT(uam::AcpSessionHasActiveTurn(*acp));
	app.acp_sessions.push_back(std::move(acp));

	UAM_ASSERT(uam::ChatHasActiveAcpSession(app, "chat-1"));
	UAM_ASSERT(uam::ChatHasActiveAcpSession(app, " chat-1 "));
	UAM_ASSERT(uam::ChatHasActiveAcpSession(app, std::string_view("xx chat-1 yy").substr(2, 8)));
	UAM_ASSERT(uam::ChatHasRunningRuntime(app, "chat-1"));
	UAM_ASSERT(!uam::ChatHasActiveAcpSession(app, "  "));
	UAM_ASSERT(!uam::ChatHasRunningRuntime(app, "  "));

	uam::AcpSessionState canceling_session;
	canceling_session.cancel_requested = true;
	canceling_session.cancel_request_id = 7;
	UAM_ASSERT(!uam::AcpSessionHasActiveTurn(canceling_session));
	UAM_ASSERT(uam::AcpSessionHasCancelableWork(canceling_session));
	UAM_ASSERT(uam::AcpSessionHasPendingCancel(canceling_session));
	UAM_ASSERT(uam::AcpSessionHasPendingRuntimeRequest(canceling_session));
	UAM_ASSERT(uam::AcpSessionHasBlockingRuntimeWork(canceling_session));

	uam::AcpSessionState startup_model_session;
	startup_model_session.startup_model_request_id = 8;
	UAM_ASSERT(!uam::AcpSessionHasActiveTurn(startup_model_session));
	UAM_ASSERT(uam::AcpSessionHasPendingRuntimeRequest(startup_model_session));
	UAM_ASSERT(uam::AcpSessionHasBlockingRuntimeWork(startup_model_session));

	app.acp_sessions.clear();
	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->running = true;
	terminal->attached_session_id = " native-1 ";
	terminal->lifecycle_state = uam::CliTerminalLifecycleState::ShuttingDown;
	app.cli_terminals.push_back(std::move(terminal));

	UAM_ASSERT(uam::ChatHasBusyCliTerminal(app, "native-1"));
	UAM_ASSERT(uam::ChatHasBusyCliTerminal(app, std::string_view("xx native-1 yy").substr(2, 10)));
	UAM_ASSERT(uam::ChatHasRunningRuntime(app, " native-1 "));
}

UAM_TEST(NativeHistorySnapshotDigestTracksSameLengthMessageContentChanges)
{
	ChatSession chat;
	chat.id = "chat-1";
	chat.provider_id = "gemini-cli";
	chat.native_session_id = "native-1";
	chat.updated_at = "2026-05-14 10:00:00";

	Message message;
	message.role = MessageRole::Assistant;
	message.created_at = "2026-05-14 10:00:01";
	message.provider = "gemini-cli";
	message.content = "alpha";
	chat.messages.push_back(message);

	ChatSession changed = chat;
	changed.messages.back().content = "bravo";

	UAM_ASSERT_EQ(chat.messages.back().content.size(), changed.messages.back().content.size());
	UAM_ASSERT(uam::NativeHistorySnapshotDigest({chat}) != uam::NativeHistorySnapshotDigest({changed}));
}

UAM_TEST(CliTerminalIdentitySeparatesFrontendChatAndNativeSession)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "chat-local";
	chat.provider_id = "gemini-cli";
	chat.native_session_id = " native-session ";
	app.chats.push_back(chat);

	uam::CliTerminalState terminal;
	terminal.terminal_id = " term-chat-local ";
	terminal.frontend_chat_id = "chat-local";
	terminal.attached_chat_id = "chat-local";
	terminal.attached_session_id = "native-session";

	UAM_ASSERT(uam::CliTerminalMatchesTerminalId(terminal, "term-chat-local"));
	UAM_ASSERT(uam::CliTerminalMatchesTerminalId(terminal, " term-chat-local "));
	UAM_ASSERT(!uam::CliTerminalMatchesTerminalId(terminal, "other-terminal"));
	UAM_ASSERT(uam::CliTerminalMatchesChatId(terminal, "chat-local"));
	UAM_ASSERT(uam::CliTerminalMatchesChatId(terminal, "native-session"));
	UAM_ASSERT(!uam::CliTerminalMatchesChatId(terminal, "other-chat"));
	UAM_ASSERT(uam::CliTerminalMatchesChat(terminal, chat));
	UAM_ASSERT_EQ(uam::CliTerminalPrimaryChatId(terminal), std::string("chat-local"));
	UAM_ASSERT_EQ(uam::CliTerminalSyncTargetId(terminal), std::string("native-session"));
	UAM_ASSERT_EQ(uam::FindChatIndexForCliTerminal(app, terminal), 0);

	ChatSession invalid_codex_native_id = chat;
	invalid_codex_native_id.provider_id = uam::provider_ids::kCodexCli;
	invalid_codex_native_id.native_session_id = "native-session";
	UAM_ASSERT(uam::CliTerminalMatchesChat(terminal, invalid_codex_native_id));

	terminal.frontend_chat_id = " chat-local ";
	terminal.attached_chat_id = " chat-local ";
	terminal.attached_session_id = " native-session ";
	UAM_ASSERT_EQ(uam::TrimCliTerminalIdentityView(" native-session "), std::string_view("native-session"));
	UAM_ASSERT(uam::TrimmedCliTerminalIdMatches(" native-session ", " native-session "));
	UAM_ASSERT(uam::TrimmedCliTerminalIdMatches("   ", "   "));
	UAM_ASSERT(uam::CliTerminalMatchesNonEmptyIdentity(" native-session ", " native-session "));
	UAM_ASSERT(!uam::CliTerminalMatchesNonEmptyIdentity("   ", "   "));
	UAM_ASSERT(!uam::CliTerminalMatchesTerminalId(terminal, "   "));
	UAM_ASSERT(!uam::CliTerminalMatchesChatId(terminal, "   "));
	UAM_ASSERT(uam::CliTerminalMatchesChatId(terminal, " native-session "));
	UAM_ASSERT(uam::CliTerminalMatchesChat(terminal, chat));
	UAM_ASSERT_EQ(uam::CliTerminalAttachedChatId(terminal), std::string("chat-local"));
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(terminal), std::string("native-session"));
	UAM_ASSERT_EQ(uam::CliTerminalPrimaryChatId(terminal), std::string("chat-local"));
	UAM_ASSERT_EQ(uam::CliTerminalSyncTargetId(terminal), std::string("native-session"));
}

UAM_TEST(CliTerminalMatchesResolvedNativeSessionWhenRawSessionIsMissing)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "chat-opencode";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	app.chats.push_back(chat);
	app.resolved_native_sessions_by_chat_id[chat.id] = "opencode-session-1";

	uam::CliTerminalState terminal;
	terminal.frontend_chat_id = "chat-opencode";
	terminal.attached_chat_id = "chat-opencode";
	terminal.attached_session_id = "opencode-session-1";

	UAM_ASSERT(uam::CliTerminalMatchesChat(app, terminal, app.chats.front()));
	UAM_ASSERT_EQ(uam::FindChatIndexForCliTerminal(app, terminal), 0);
	UAM_ASSERT_EQ(uam::FindChatForCliTerminal(app, terminal), &app.chats.front());
}

UAM_TEST(CliTerminalMatchesResolvedNativeSessionPrefersLiveRawChatForSessionOnlyTerminal)
{
	uam::AppState app;

	ChatSession stale_chat;
	stale_chat.id = "chat-stale";
	stale_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	stale_chat.native_session_id = "stale-opencode-session";
	stale_chat.updated_at = "2026-05-31T12:00:00.000Z";
	stale_chat.last_opened_at = "2026-05-31T12:00:00.000Z";
	app.chats.push_back(stale_chat);
	app.resolved_native_sessions_by_chat_id[stale_chat.id] = "opencode-session-1";

	ChatSession live_chat;
	live_chat.id = "chat-live";
	live_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	live_chat.native_session_id = "other-session";
	live_chat.updated_at = "2026-06-01T12:00:00.000Z";
	live_chat.last_opened_at = "2026-06-01T12:00:00.000Z";
	app.chats.push_back(live_chat);
	app.resolved_native_sessions_by_chat_id[live_chat.id] = "opencode-session-1";

	uam::CliTerminalState terminal;
	terminal.attached_session_id = "opencode-session-1";

	UAM_ASSERT(uam::CliTerminalMatchesChat(app, terminal, app.chats.front()));
	UAM_ASSERT(uam::CliTerminalMatchesChat(app, terminal, app.chats.back()));
	UAM_ASSERT_EQ(uam::FindChatForCliTerminal(app, terminal), &app.chats.back());
}

UAM_TEST(CliTerminalMatchesResolvedNativeSessionPrefersLiveChatOverStaleRawCollision)
{
	uam::AppState app;

	ChatSession stale_chat;
	stale_chat.id = "chat-stale";
	stale_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	stale_chat.native_session_id = "opencode-session-1";
	app.chats.push_back(stale_chat);

	ChatSession live_chat;
	live_chat.id = "chat-live";
	live_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	live_chat.native_session_id = "stale-opencode-session";
	app.chats.push_back(live_chat);
	app.resolved_native_sessions_by_chat_id[live_chat.id] = "opencode-session-1";

	uam::CliTerminalState terminal;
	terminal.frontend_chat_id = "chat-live";
	terminal.attached_chat_id = "chat-live";
	terminal.attached_session_id = "opencode-session-1";

	UAM_ASSERT(uam::CliTerminalMatchesChat(app, terminal, app.chats.front()));
	UAM_ASSERT(uam::CliTerminalMatchesChat(app, terminal, app.chats.back()));
	UAM_ASSERT_EQ(uam::FindChatForCliTerminal(app, terminal), &app.chats.back());
}

UAM_TEST(FindCliTerminalForChatPrefersLiveTerminalOverStaleCollision)
{
	uam::AppState app;

	ChatSession stale_chat;
	stale_chat.id = "chat-stale";
	stale_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	stale_chat.native_session_id = "opencode-session-1";
	stale_chat.updated_at = "2026-05-31T12:00:00.000Z";
	stale_chat.last_opened_at = "2026-05-31T12:00:00.000Z";
	app.chats.push_back(stale_chat);
	app.resolved_native_sessions_by_chat_id[stale_chat.id] = "opencode-session-1";

	ChatSession live_chat;
	live_chat.id = "chat-live";
	live_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	live_chat.native_session_id = "opencode-session-1";
	live_chat.updated_at = "2026-06-01T12:00:00.000Z";
	live_chat.last_opened_at = "2026-06-01T12:00:00.000Z";
	app.chats.push_back(live_chat);

	auto stale_terminal = std::make_unique<uam::CliTerminalState>();
	stale_terminal->frontend_chat_id = stale_chat.id;
	stale_terminal->attached_chat_id = stale_chat.id;
	stale_terminal->attached_session_id = "opencode-session-1";
	app.cli_terminals.push_back(std::move(stale_terminal));

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->frontend_chat_id = live_chat.id;
	live_terminal->attached_chat_id = live_chat.id;
	live_terminal->attached_session_id = "opencode-session-1";
	app.cli_terminals.push_back(std::move(live_terminal));

	UAM_ASSERT_EQ(uam::FindCliTerminalIndexForChat(app, live_chat), 1);
	UAM_ASSERT_EQ(uam::FindCliTerminalForChat(app, live_chat), app.cli_terminals[1].get());
	UAM_ASSERT_EQ(uam::FindCliTerminalForChat(app, stale_chat), app.cli_terminals[0].get());
}

UAM_TEST(FindCliTerminalForChatPrefersLiveTerminalOverLaterStaleCollision)
{
	uam::AppState app;

	ChatSession live_chat;
	live_chat.id = "chat-live";
	live_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	live_chat.native_session_id = "opencode-session-1";
	live_chat.updated_at = "2026-06-01T12:00:00.000Z";
	live_chat.last_opened_at = "2026-06-01T12:00:00.000Z";
	app.chats.push_back(live_chat);

	ChatSession stale_chat;
	stale_chat.id = "chat-stale";
	stale_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	stale_chat.native_session_id = "opencode-session-1";
	app.chats.push_back(stale_chat);
	app.resolved_native_sessions_by_chat_id[live_chat.id] = "opencode-session-1";

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->frontend_chat_id = live_chat.id;
	live_terminal->attached_chat_id = live_chat.id;
	live_terminal->attached_session_id = "opencode-session-1";
	live_terminal->running = true;
	live_terminal->ui_attached = true;
	live_terminal->last_activity_time_s = 2.0;
	app.cli_terminals.push_back(std::move(live_terminal));

	auto stale_terminal = std::make_unique<uam::CliTerminalState>();
	stale_terminal->frontend_chat_id = stale_chat.id;
	stale_terminal->attached_chat_id = stale_chat.id;
	stale_terminal->attached_session_id = "opencode-session-1";
	stale_terminal->running = false;
	stale_terminal->ui_attached = false;
	stale_terminal->last_activity_time_s = 1.0;
	app.cli_terminals.push_back(std::move(stale_terminal));

	UAM_ASSERT_EQ(uam::FindCliTerminalForChat(app, live_chat), app.cli_terminals[0].get());
	UAM_ASSERT_EQ(uam::FindCliTerminalForChat(app, stale_chat), app.cli_terminals[1].get());
}

UAM_TEST(FindChatForCliTerminalPrefersLiveChatOverLaterStaleCollision)
{
	uam::AppState app;

	ChatSession live_chat;
	live_chat.id = "chat-live";
	live_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	live_chat.native_session_id = "opencode-session-1";
	live_chat.last_opened_at = "2026-06-01T12:00:00.000Z";
	live_chat.updated_at = "2026-06-01T12:00:00.000Z";
	app.chats.push_back(live_chat);

	ChatSession stale_chat;
	stale_chat.id = "chat-stale";
	stale_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	stale_chat.native_session_id = "opencode-session-1";
	stale_chat.last_opened_at = "2026-05-31T12:00:00.000Z";
	stale_chat.updated_at = "2026-05-31T12:00:00.000Z";
	app.chats.push_back(stale_chat);

	uam::CliTerminalState terminal;
	terminal.frontend_chat_id = "chat-live";
	terminal.attached_chat_id = "chat-live";
	terminal.attached_session_id = "opencode-session-1";

	UAM_ASSERT_EQ(uam::FindChatForCliTerminal(app, terminal), &app.chats.front());
}

UAM_TEST(FindCliTerminalForRoutingKeyPrefersLiveTerminalOverStaleCollision)
{
	uam::AppState app;

	auto stale_terminal = std::make_unique<uam::CliTerminalState>();
	stale_terminal->frontend_chat_id = "chat-stale";
	stale_terminal->attached_chat_id = "chat-stale";
	stale_terminal->attached_session_id = "opencode-session-1";
	app.cli_terminals.push_back(std::move(stale_terminal));

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->frontend_chat_id = "chat-live";
	live_terminal->attached_chat_id = "chat-live";
	live_terminal->attached_session_id = "opencode-session-1";
	app.cli_terminals.push_back(std::move(live_terminal));

	UAM_ASSERT_EQ(uam::FindCliTerminalForRoutingKey(app, "opencode-session-1", ""), app.cli_terminals[1].get());
}

UAM_TEST(FindCliTerminalForRoutingKeyPrefersLiveTerminalOverStaleTerminalIdCollision)
{
	uam::AppState app;

	auto stale_terminal = std::make_unique<uam::CliTerminalState>();
	stale_terminal->terminal_id = "term-chat-live";
	stale_terminal->frontend_chat_id = "chat-stale";
	stale_terminal->attached_chat_id = "chat-stale";
	stale_terminal->attached_session_id = "opencode-session-1";
	stale_terminal->last_activity_time_s = 1.0;
	app.cli_terminals.push_back(std::move(stale_terminal));

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->terminal_id = "term-chat-live";
	live_terminal->frontend_chat_id = "chat-live";
	live_terminal->attached_chat_id = "chat-live";
	live_terminal->attached_session_id = "opencode-session-1";
	live_terminal->running = true;
	live_terminal->ui_attached = true;
	live_terminal->last_activity_time_s = 2.0;
	app.cli_terminals.push_back(std::move(live_terminal));

	UAM_ASSERT_EQ(uam::FindCliTerminalForRoutingKey(app, "", "term-chat-live"), app.cli_terminals[1].get());
}

UAM_TEST(FindCliTerminalForRoutingKeyPrefersChatMatchingTerminalOverStaleTerminalIdCollision)
{
	uam::AppState app;

	auto stale_terminal = std::make_unique<uam::CliTerminalState>();
	stale_terminal->terminal_id = "term-chat-live";
	stale_terminal->frontend_chat_id = "chat-stale";
	stale_terminal->attached_chat_id = "chat-stale";
	stale_terminal->attached_session_id = "opencode-session-1";
	stale_terminal->last_activity_time_s = 5.0;
	app.cli_terminals.push_back(std::move(stale_terminal));

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->terminal_id = "term-chat-live";
	live_terminal->frontend_chat_id = "chat-live";
	live_terminal->attached_chat_id = "chat-live";
	live_terminal->attached_session_id = "opencode-session-1";
	live_terminal->last_activity_time_s = 1.0;
	app.cli_terminals.push_back(std::move(live_terminal));

	UAM_ASSERT_EQ(uam::FindCliTerminalForRoutingKey(app, "chat-live", "term-chat-live"), app.cli_terminals[1].get());
}

UAM_TEST(FindCliTerminalForChatStringPrefersLiveTerminalOverStaleCollision)
{
	uam::AppState app;

	auto stale_terminal = std::make_unique<uam::CliTerminalState>();
	stale_terminal->frontend_chat_id = "chat-stale";
	stale_terminal->attached_chat_id = "chat-stale";
	stale_terminal->attached_session_id = "opencode-session-1";
	stale_terminal->running = false;
	app.cli_terminals.push_back(std::move(stale_terminal));

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->frontend_chat_id = "chat-live";
	live_terminal->attached_chat_id = "chat-live";
	live_terminal->attached_session_id = "opencode-session-1";
	live_terminal->running = true;
	live_terminal->ui_attached = true;
	live_terminal->lifecycle_state = uam::CliTerminalLifecycleState::Idle;
	app.cli_terminals.push_back(std::move(live_terminal));

	UAM_ASSERT_EQ(uam::FindCliTerminalForChat(app, std::string_view("chat-live")), app.cli_terminals[1].get());
}

UAM_TEST(ChatRuntimeHelpersPreferBestMatchCliTerminalOverStaleCollision)
{
	uam::AppState app;

	ChatSession stale_chat;
	stale_chat.id = "chat-stale";
	stale_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	stale_chat.native_session_id = "opencode-session-1";
	stale_chat.updated_at = "2026-05-31T12:00:00.000Z";
	stale_chat.last_opened_at = "2026-05-31T12:00:00.000Z";
	app.chats.push_back(stale_chat);
	app.resolved_native_sessions_by_chat_id[stale_chat.id] = "opencode-session-1";

	ChatSession live_chat;
	live_chat.id = "chat-live";
	live_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	live_chat.native_session_id = "opencode-session-1";
	live_chat.updated_at = "2026-06-01T12:00:00.000Z";
	live_chat.last_opened_at = "2026-06-01T12:00:00.000Z";
	app.chats.push_back(live_chat);

	auto stale_terminal = std::make_unique<uam::CliTerminalState>();
	stale_terminal->frontend_chat_id = stale_chat.id;
	stale_terminal->attached_chat_id = stale_chat.id;
	stale_terminal->attached_session_id = "opencode-session-1";
	stale_terminal->running = true;
	stale_terminal->lifecycle_state = uam::CliTerminalLifecycleState::Busy;
	stale_terminal->turn_state = uam::CliTerminalTurnState::Busy;
	app.cli_terminals.push_back(std::move(stale_terminal));

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->frontend_chat_id = live_chat.id;
	live_terminal->attached_chat_id = live_chat.id;
	live_terminal->attached_session_id = "opencode-session-1";
	live_terminal->running = true;
	app.cli_terminals.push_back(std::move(live_terminal));

	UAM_ASSERT(uam::ChatHasActiveCliTerminal(app, live_chat.id));
	UAM_ASSERT(uam::ChatHasBusyCliTerminal(app, stale_chat.id));
	UAM_ASSERT(!uam::ChatHasBusyCliTerminal(app, live_chat.id));
	UAM_ASSERT(uam::ChatHasRunningRuntime(app, stale_chat.id));
}

UAM_TEST(ChatRuntimeHelpersPreferBestMatchCliTerminalForNativeSessionLookup)
{
	uam::AppState app;

	ChatSession stale_chat;
	stale_chat.id = "chat-stale";
	stale_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	stale_chat.native_session_id = "opencode-session-1";
	stale_chat.updated_at = "2026-05-31T12:00:00.000Z";
	stale_chat.last_opened_at = "2026-05-31T12:00:00.000Z";
	app.chats.push_back(stale_chat);
	app.resolved_native_sessions_by_chat_id[stale_chat.id] = "opencode-session-1";

	ChatSession live_chat;
	live_chat.id = "chat-live";
	live_chat.provider_id = uam::provider_ids::kOpenCodeCli;
	live_chat.native_session_id = "opencode-session-1";
	live_chat.updated_at = "2026-06-01T12:00:00.000Z";
	live_chat.last_opened_at = "2026-06-01T12:00:00.000Z";
	app.chats.push_back(live_chat);

	auto stale_terminal = std::make_unique<uam::CliTerminalState>();
	stale_terminal->frontend_chat_id = stale_chat.id;
	stale_terminal->attached_chat_id = stale_chat.id;
	stale_terminal->attached_session_id = "opencode-session-1";
	stale_terminal->running = true;
	stale_terminal->lifecycle_state = uam::CliTerminalLifecycleState::Busy;
	stale_terminal->turn_state = uam::CliTerminalTurnState::Busy;
	app.cli_terminals.push_back(std::move(stale_terminal));

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->frontend_chat_id = live_chat.id;
	live_terminal->attached_chat_id = live_chat.id;
	live_terminal->attached_session_id = "opencode-session-1";
	live_terminal->running = true;
	app.cli_terminals.push_back(std::move(live_terminal));

	UAM_ASSERT(uam::ChatHasActiveCliTerminal(app, "opencode-session-1"));
	UAM_ASSERT(uam::ChatHasBusyCliTerminal(app, stale_chat.id));
	UAM_ASSERT(!uam::ChatHasBusyCliTerminal(app, "opencode-session-1"));
}

UAM_TEST(LoadSidebarChatsPreservesResolvedOpenCodeSessionMappings)
{
	TempDir temp("uam-opencode-sidebar-resolved-mapping");

	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-opencode";
	chat.provider_id.clear();
	chat.native_session_id = "opencode-session-1";
	chat.title = "OpenCode";
	app.chats.push_back(chat);
	app.resolved_native_sessions_by_chat_id[chat.id] = "opencode-session-1";
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));

	ChatHistorySyncService().LoadSidebarChats(app);

	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(app.chats.front().id, std::string("chat-opencode"));
	UAM_ASSERT_EQ(app.chats.front().provider_id, std::string(uam::provider_ids::kOpenCodeCli));
	UAM_ASSERT_EQ(app.resolved_native_sessions_by_chat_id[app.chats.front().id], std::string("opencode-session-1"));
}

UAM_TEST(EnsureCliTerminalRepairsWhitespaceOnlyAttachedSessionId)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-terminal-repair";
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.native_session_id = "6a6f0f3b-1a0b-4a9c-8a01-111111111111";
	app.chats.push_back(chat);
	UAM_ASSERT_EQ(uam::CliTerminalIdForChat(chat.id), std::string("term-chat-terminal-repair"));

	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->frontend_chat_id = chat.id;
	terminal->attached_chat_id = chat.id;
	terminal->attached_session_id = "   ";
	app.cli_terminals.push_back(std::move(terminal));

	uam::CliTerminalState& ensured = uam::EnsureCliTerminalForChat(app, chat);
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(ensured), chat.native_session_id);
#endif
}

UAM_TEST(EnsureCliTerminalPrefersLiveAcpSessionIdForOpenCode)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-opencode";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.native_session_id.clear();
	app.chats.push_back(chat);

	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->provider_id = uam::provider_ids::kOpenCodeCli;
	session->protocol_kind = uam::provider_profile_constants::kProtocolOpenCodeAcp;
	session->running = true;
	session->session_id = "opencode-session-live";
	app.acp_sessions.push_back(std::move(session));

	uam::CliTerminalState& ensured = uam::EnsureCliTerminalForChat(app, app.chats.front());
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(ensured), std::string("opencode-session-live"));
#endif
}

UAM_TEST(EnsureCliTerminalUsesResolvedNativeSessionIdForOpenCode)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-opencode-resolved";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.native_session_id.clear();
	app.chats.push_back(chat);
	app.resolved_native_sessions_by_chat_id[chat.id] = "opencode-session-resolved";

	uam::CliTerminalState& ensured = uam::EnsureCliTerminalForChat(app, app.chats.front());
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(ensured), std::string("opencode-session-resolved"));
#endif
}

UAM_TEST(EnsureCliTerminalRepairsStaleAttachedSessionIdForOpenCode)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-opencode-stale-attached";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.native_session_id.clear();
	app.chats.push_back(chat);
	app.resolved_native_sessions_by_chat_id[chat.id] = "opencode-session-resolved";

	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->frontend_chat_id = chat.id;
	terminal->attached_chat_id = chat.id;
	terminal->attached_session_id = "opencode-session-stale";
	app.cli_terminals.push_back(std::move(terminal));

	uam::CliTerminalState& ensured = uam::EnsureCliTerminalForChat(app, app.chats.front());
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(ensured), std::string("opencode-session-resolved"));
#endif
}

UAM_TEST(EnsureCliTerminalRepairsAttachedChatIdForOpenCode)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-opencode-attached-chat-repair";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.native_session_id = "opencode-session-resolved";
	app.chats.push_back(chat);
	app.resolved_native_sessions_by_chat_id[chat.id] = "opencode-session-resolved";

	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->frontend_chat_id = "stale-frontend-chat";
	terminal->terminal_id = "term-stale-frontend-chat";
	terminal->attached_chat_id = "stale-chat";
	terminal->attached_session_id = "opencode-session-stale";
	app.cli_terminals.push_back(std::move(terminal));

	uam::CliTerminalState& ensured = uam::EnsureCliTerminalForChat(app, app.chats.front());
	UAM_ASSERT_EQ(ensured.frontend_chat_id, chat.id);
	UAM_ASSERT_EQ(ensured.terminal_id, uam::CliTerminalIdForChat(chat.id));
	UAM_ASSERT_EQ(uam::CliTerminalAttachedChatId(ensured), chat.id);
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(ensured), std::string("opencode-session-resolved"));
#endif
}

UAM_TEST(EnsureCliTerminalRepairsRunningOpenCodeTerminalIdentity)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-opencode-running-repair";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.native_session_id = "opencode-session-resolved";
	app.chats.push_back(chat);
	app.resolved_native_sessions_by_chat_id[chat.id] = "opencode-session-resolved";

	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->frontend_chat_id = "stale-frontend-chat";
	terminal->terminal_id = "term-stale-frontend-chat";
	terminal->attached_chat_id = "stale-chat";
	terminal->attached_session_id = "opencode-session-stale";
	terminal->running = true;
	terminal->ui_attached = true;
	app.cli_terminals.push_back(std::move(terminal));

	uam::CliTerminalState& running_terminal = *app.cli_terminals.front();
	uam::RepairCliTerminalIdentityForChat(app, running_terminal, app.chats.front(), ProviderProfileStore::DefaultOpenCodeProfile());
	UAM_ASSERT(running_terminal.running);
	UAM_ASSERT_EQ(running_terminal.frontend_chat_id, chat.id);
	UAM_ASSERT_EQ(running_terminal.terminal_id, uam::CliTerminalIdForChat(chat.id));
	UAM_ASSERT_EQ(uam::CliTerminalAttachedChatId(running_terminal), chat.id);
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(running_terminal), std::string("opencode-session-resolved"));
#endif
}

UAM_TEST(EnsureCliTerminalClearsStaleOpenCodeSessionWhenNoResumeIdExists)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-opencode-no-resume";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.native_session_id.clear();
	app.chats.push_back(chat);

	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->frontend_chat_id = "stale-frontend-chat";
	terminal->terminal_id = "term-stale-frontend-chat";
	terminal->attached_chat_id = "stale-chat";
	terminal->attached_session_id = "opencode-session-stale";
	terminal->running = true;
	app.cli_terminals.push_back(std::move(terminal));

	uam::CliTerminalState& ensured = uam::EnsureCliTerminalForChat(app, app.chats.front());
	UAM_ASSERT_EQ(ensured.frontend_chat_id, chat.id);
	UAM_ASSERT_EQ(ensured.terminal_id, uam::CliTerminalIdForChat(chat.id));
	UAM_ASSERT_EQ(uam::CliTerminalAttachedChatId(ensured), chat.id);
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(ensured), std::string(""));
#endif
}

UAM_TEST(ClearStoppedCliTerminalAttachmentForChatClearsStoppedOpenCodeDuplicate)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();

	ChatSession chat;
	chat.id = "chat-opencode-clear";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.native_session_id = "opencode-session-live";
	app.chats.push_back(chat);

	auto live_terminal = std::make_unique<uam::CliTerminalState>();
	live_terminal->frontend_chat_id = chat.id;
	live_terminal->attached_chat_id = chat.id;
	live_terminal->attached_session_id = "opencode-session-live";
	live_terminal->running = true;
	app.cli_terminals.push_back(std::move(live_terminal));

	auto stopped_terminal = std::make_unique<uam::CliTerminalState>();
	stopped_terminal->frontend_chat_id = chat.id;
	stopped_terminal->attached_chat_id = chat.id;
	stopped_terminal->attached_session_id = "opencode-session-stale";
	stopped_terminal->running = false;
	app.cli_terminals.push_back(std::move(stopped_terminal));

	uam::ClearStoppedCliTerminalAttachmentForChat(app, chat.id);

	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(*app.cli_terminals[0]), std::string("opencode-session-live"));
	UAM_ASSERT_EQ(uam::CliTerminalAttachedSessionId(*app.cli_terminals[1]), std::string(""));
	UAM_ASSERT_EQ(uam::CliTerminalAttachedChatId(*app.cli_terminals[1]), std::string(""));
	UAM_ASSERT_EQ(app.cli_terminals[1]->terminal_id, std::string(""));
#endif
}

UAM_TEST(AttachedTerminalPollingTracksWindowVisibility)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	TempDir temp("uam-opencode-discovery-interval");
	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = {ProviderProfileStore::DefaultOpenCodeProfile()};
	ChatSession chat;
	chat.id = "local-opencode-discovery";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.workspace_directory = temp.root.string();
	app.chats.push_back(chat);

	app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
	uam::CliTerminalState& terminal = *app.cli_terminals.front();
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/C", "ping -n 31 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv = {"/bin/cat"};
#endif
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, temp.root, argv, &error));
	terminal.running = true;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.ui_attached = true;
	terminal.lifecycle_state = uam::CliTerminalLifecycleState::Idle;
	terminal.turn_state = uam::CliTerminalTurnState::Idle;
	while (uam::GetAppTimeSeconds() < 0.04) std::this_thread::sleep_for(std::chrono::milliseconds(1));
	const double before_visible_poll = uam::GetAppTimeSeconds() - 0.025;
	terminal.last_polled_time_s = before_visible_poll;
	(void)uam::PollAllCliTerminals(nullptr, app);
	const bool visible_polled = terminal.last_polled_time_s > before_visible_poll;
	const double before_hidden_poll = uam::GetAppTimeSeconds() - 0.025;
	terminal.last_polled_time_s = before_hidden_poll;
	(void)uam::PollAllCliTerminals(nullptr, app, false);
	const bool hidden_waited = terminal.last_polled_time_s == before_hidden_poll;
	(void)uam::PollAllCliTerminals(nullptr, app, true);
	const bool restored_polled = terminal.last_polled_time_s > before_hidden_poll;
	terminal.ui_attached = false;
	const double before_background_poll = uam::GetAppTimeSeconds() - 0.025;
	terminal.last_polled_time_s = before_background_poll;
	(void)uam::PollAllCliTerminals(nullptr, app);
	const bool background_waited = terminal.last_polled_time_s == before_background_poll;
	uam::StopCliTerminal(terminal);

	UAM_ASSERT(visible_polled);
	UAM_ASSERT(hidden_waited);
	UAM_ASSERT(restored_polled);
	UAM_ASSERT(background_waited);
#endif
}

UAM_TEST(TerminalPollSkipsGeminiProjectScanBetweenHistoryRefreshes)
{
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	TempDir temp("uam-terminal-poll-project-scan");
	const fs::path workspace = temp.root / "workspace";
	const fs::path gemini_home = temp.root / "gemini";
	const fs::path source = gemini_home / ".gemini" / "tmp" / "workspace-source";
	fs::create_directories(workspace);
	fs::create_directories(source);
	UAM_ASSERT(uam::io::WriteTextFile(source / ".project_root", workspace.string()));
	for (int index = 0; index < 1000; ++index)
	{
		const fs::path project = gemini_home / ".gemini" / "tmp" / ("project-" + std::to_string(index));
		fs::create_directories(project);
		UAM_ASSERT(uam::io::WriteTextFile(project / ".project_root", (temp.root / ("other-" + std::to_string(index))).string()));
	}
	ScopedEnvVar gemini_env("GEMINI_CLI_HOME", gemini_home.string());
	uam::AppState app;
	app.data_root = temp.root / "data";
	const ProviderProfile provider = ProviderProfileStore::DefaultGeminiProfile();
	app.provider_profiles = {provider};
	ChatSession chat;
	chat.id = "local-poll-scan";
	chat.provider_id = provider.id;
	chat.workspace_directory = workspace.string();
	app.chats.push_back(chat);

	app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
	uam::CliTerminalState& terminal = *app.cli_terminals.front();
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/C", "ping -n 31 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv = {"/bin/cat"};
#endif
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, workspace, argv, &error));
	terminal.running = true;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.ui_attached = true;
	terminal.lifecycle_state = uam::CliTerminalLifecycleState::Idle;
	terminal.turn_state = uam::CliTerminalTurnState::Idle;

	const auto median_ms = [](std::vector<double> values)
	{
		std::sort(values.begin(), values.end());
		return values[values.size() / 2];
	};
	const auto timed_ms = [](const std::function<void()>& work)
	{
		const auto started = std::chrono::steady_clock::now();
		work();
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	};
	// Resolution creates the chats folder, so its absence proves a poll did not scan.
	terminal.last_sync_time_s = uam::GetAppTimeSeconds() + 1000.0;
	(void)uam::PollCliTerminal(nullptr, app, terminal, true);
	const bool scanned_between_refreshes = fs::exists(source / "chats");
	std::vector<double> scans;
	for (int index = 0; index < 3; ++index) scans.push_back(timed_ms([&] { (void)ChatHistorySyncService().ResolveNativeHistoryChatsDirForChat(app, chat); }));
	fs::remove_all(source / "chats");
	std::vector<double> polls;
	for (int index = 0; index < 15; ++index) polls.push_back(timed_ms([&] { (void)uam::PollCliTerminal(nullptr, app, terminal, true); }));
	const bool scanned_during_timed_polls = fs::exists(source / "chats");
	terminal.last_sync_time_s = -100.0;
	(void)uam::PollCliTerminal(nullptr, app, terminal, true);
	const bool scanned_at_refresh = fs::exists(source / "chats");
	uam::StopCliTerminal(terminal);

	const double scan_ms = median_ms(scans);
	const double poll_ms = median_ms(polls);
	std::cout << "[TIMING] terminal poll " << poll_ms << " ms; Gemini project scan " << scan_ms << " ms\n";
	UAM_ASSERT(!scanned_between_refreshes);
	UAM_ASSERT(!scanned_during_timed_polls);
	UAM_ASSERT(scanned_at_refresh);
	// Half of one scan on this machine: a poll that still performs the scan cannot pass.
	UAM_ASSERT(poll_ms < scan_ms / 2.0);
#endif
}

#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_GEMINI_CLI
namespace
{
	/// <summary>Starts argv as the only terminal, attached to a Gemini chat whose history refresh is not due.</summary>
	uam::CliTerminalState& StartAttachedPollTerminal(uam::AppState& app, const fs::path& root, const std::vector<std::string>& argv)
	{
		app.data_root = root;
		const ProviderProfile provider = ProviderProfileStore::DefaultGeminiProfile();
		app.provider_profiles = {provider};
		ChatSession chat;
		chat.id = "local-poll-drain";
		chat.provider_id = provider.id;
		chat.workspace_directory = root.string();
		app.chats.push_back(chat);
		app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
		uam::CliTerminalState& terminal = *app.cli_terminals.front();
		std::string error;
		UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, root, argv, &error));
		terminal.running = true;
		terminal.frontend_chat_id = chat.id;
		terminal.attached_chat_id = chat.id;
		terminal.ui_attached = true;
		terminal.lifecycle_state = uam::CliTerminalLifecycleState::Idle;
		terminal.turn_state = uam::CliTerminalTurnState::Idle;
		terminal.last_sync_time_s = uam::GetAppTimeSeconds() + 1000.0;
		return terminal;
	}
}
#endif

UAM_TEST(AttachedTerminalPollDrainsMoreThanOnePtyReadPerTick)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_GEMINI_CLI
	TempDir temp("uam-terminal-poll-drain");
	uam::AppState app;
	uam::CliTerminalState& terminal = StartAttachedPollTerminal(app, temp.root, {"/usr/bin/yes", std::string(70, 'x')});

	constexpr int kPolls = 30;
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	const std::uint64_t cursor_before = terminal.output_cursor;
	for (int index = 0; index < kPolls; ++index)
	{
		(void)uam::PollCliTerminal(nullptr, app, terminal, true);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	const std::uint64_t delivered = terminal.output_cursor - cursor_before;
	uam::StopCliTerminal(terminal);

	std::cout << "[TIMING] attached terminal delivered " << delivered << " bytes in " << kPolls << " polls\n";
	// A macOS PTY read returns at most 1 KB, so one read per poll stays far below this.
	UAM_ASSERT(delivered >= kPolls * 4096);
#endif
}

UAM_TEST(AttachedTerminalPollDrainWaitStaysBounded)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_GEMINI_CLI
	TempDir temp("uam-terminal-poll-wait");
	uam::AppState app;
	// A writer that keeps output arriving just inside each wait, so only the time limit ends the drain.
	uam::CliTerminalState& terminal = StartAttachedPollTerminal(app, temp.root, {"/usr/bin/perl", "-e", "$|=1; while (1) { print 'x'; select(undef, undef, undef, 0.0006); }"});

	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	std::vector<double> polls;
	for (int index = 0; index < 30; ++index)
	{
		const auto started = std::chrono::steady_clock::now();
		(void)uam::PollCliTerminal(nullptr, app, terminal, true);
		polls.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	uam::StopCliTerminal(terminal);

	std::sort(polls.begin(), polls.end());
	const double median_ms = polls[polls.size() / 2];
	std::cout << "[TIMING] slow-writer terminal poll median " << median_ms << " ms\n";
	// One wait is about 5 ms; 32 chunks of unbounded waiting would take several times this.
	UAM_ASSERT(median_ms < 12.0);
#endif
}

UAM_TEST(NativeTerminalRefreshRetriesTheSameSnapshotAfterStorageRecovers)
{
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	TempDir temp("uam-native-refresh-save-retry");
	const fs::path data_root = temp.root / "data";
	const fs::path workspace = temp.root / "workspace";
	const fs::path gemini_home = temp.root / "gemini";
	const fs::path source = gemini_home / ".gemini" / "tmp" / "workspace-source";
	fs::create_directories(workspace);
	fs::create_directories(source / "chats");
	UAM_ASSERT(uam::io::WriteTextFile(source / ".project_root", workspace.string()));
	ScopedEnvVar gemini_env("GEMINI_CLI_HOME", gemini_home.string());
	uam::AppState app;
	app.data_root = data_root;
	const ProviderProfile provider = ProviderProfileStore::DefaultGeminiProfile();
	app.provider_profiles = {provider};
	ChatSession chat;
	chat.id = "local-native-retry";
	chat.provider_id = provider.id;
	chat.native_session_id = "native-retry";
	chat.workspace_directory = workspace.string();
	chat.messages.push_back(Message{MessageRole::User, "Hello"});
	app.chats.push_back(chat);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	// Match a hydrated saved owner: blank synthetic dates/root differ from the
	// repository's canonical metadata and correctly look like unsaved edits.
	const auto canonical_owner = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(canonical_owner);
	UAM_ASSERT(!canonical_owner->created_at.empty());
	UAM_ASSERT(!canonical_owner->branch_root_chat_id.empty());
	chat = *canonical_owner;
	app.chats.front() = chat;
	ChatSession native = chat;
	native.messages.push_back(Message{MessageRole::Assistant, "Completed"});
	const std::string digest = uam::NativeHistorySnapshotDigest({native});
	const fs::path blocked = temp.root / "not-a-directory";
	UAM_ASSERT(uam::io::WriteTextFile(blocked, "blocked"));
	uam::CliTerminalState terminal;
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/C", "ping -n 31 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv = {"/bin/cat"};
#endif
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, workspace, argv, &error));
	terminal.running = true;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.attached_session_id = chat.native_session_id;
	terminal.last_native_history_snapshot_digest = "previous";
	std::string failed_digest;
	std::string failure;
	std::size_t retained_messages = 0;
	for (const bool storage_available : {false, true})
	{
		app.data_root = storage_available ? data_root : blocked;
		uam::platform::ResetAsyncNativeChatLoadTasks(app.native_chat_load_tasks);
		uam::platform::AsyncNativeChatLoadTask& task = uam::AsyncNativeChatLoadTaskFor(app, provider.id, source / "chats");
		task.running = true;
		task.state = std::make_shared<uam::platform::AsyncNativeChatLoadTask::State>();
		task.state->chats = {native};
		task.state->snapshot_digest = digest;
		task.state->completed.store(true);
		terminal.last_sync_time_s = -100.0;
		(void)uam::PollCliTerminal(nullptr, app, terminal, true);
		if (!storage_available)
		{
			failed_digest = terminal.last_native_history_snapshot_digest;
			failure = app.status_line;
			const ChatSession* retained = ChatDomainService().FindChatById(app, chat.id);
			retained_messages = retained == nullptr ? 0 : retained->messages.size();
		}
	}
	const std::string final_digest = terminal.last_native_history_snapshot_digest;
	const bool save_failure_cleared = app.status_line.empty();
	const std::string unrelated_status = "Other connection failed.";
	app.status_line = unrelated_status;
	bool load_retry_preserved_status = true;
	bool load_retry_preserved_digest = true;
	for (const std::string& load_error : {std::string("Temporary native history read failure."), std::string{}})
	{
		uam::platform::ResetAsyncNativeChatLoadTasks(app.native_chat_load_tasks);
		uam::platform::AsyncNativeChatLoadTask& task = uam::AsyncNativeChatLoadTaskFor(app, provider.id, source / "chats");
		task.running = true;
		task.state = std::make_shared<uam::platform::AsyncNativeChatLoadTask::State>();
		task.state->chats = {native};
		task.state->snapshot_digest = digest;
		task.state->error = load_error;
		task.state->completed.store(true);
		terminal.last_sync_time_s = -100.0;
		(void)uam::PollCliTerminal(nullptr, app, terminal, true);
		load_retry_preserved_status &= app.status_line == unrelated_status;
		load_retry_preserved_digest &= terminal.last_native_history_snapshot_digest == digest;
	}
	uam::StopCliTerminal(terminal, true, uam::CliTerminalStopMode::FastExit);
	uam::platform::ResetAsyncNativeChatLoadTasks(app.native_chat_load_tasks);
	UAM_ASSERT_EQ(failed_digest, std::string("previous"));
	UAM_ASSERT(uam::strings::Contains(failure, "Could not refresh the native chat history"));
	UAM_ASSERT_EQ(retained_messages, static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(final_digest, digest);
	UAM_ASSERT(save_failure_cleared);
	UAM_ASSERT(load_retry_preserved_status);
	UAM_ASSERT(load_retry_preserved_digest);
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(data_root, chat.id);
	UAM_ASSERT(saved && saved->messages.size() == 2);
	UAM_ASSERT_EQ(saved->messages.back().content, std::string("Completed"));
#endif
}

UAM_TEST(CodexTerminalBindingSaveRetriesAfterTheTerminalStops)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-codex-terminal-save-retry");
	const fs::path workspace = temp.root / "workspace";
	const fs::path codex_home = temp.root / "codex";
	fs::create_directories(workspace);
	fs::create_directories(codex_home / "sessions");
	ScopedEnvVar codex_env("CODEX_HOME", codex_home.string());
	const std::string native_id = "33333333-3333-4333-8333-333333333333";
	const nlohmann::json index = {{"id", native_id}};
	const nlohmann::json rollout = {{"type", "session_meta"}, {"payload", {{"id", native_id}, {"cwd", workspace.string()}}}};
	UAM_ASSERT(uam::io::WriteTextFile(codex_home / "session_index.jsonl", index.dump() + "\n"));
	UAM_ASSERT(uam::io::WriteTextFile(codex_home / "sessions" / ("rollout-" + native_id + ".jsonl"), rollout.dump() + "\n"));

	uam::AppState app;
	app.data_root = temp.root / "blocked";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "storage unavailable"));
	app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
	ChatSession chat;
	chat.id = "codex-terminal-save-retry";
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.workspace_directory = workspace.string();
	chat.messages.push_back(Message{MessageRole::User, "Keep this draft"});
	app.chats.push_back(chat);
	uam::CliTerminalState terminal;
#if defined(_WIN32)
	const std::vector<std::string> argv = {"cmd.exe", "/C", "ping -n 31 127.0.0.1 >NUL"};
#else
	const std::vector<std::string> argv = {"/bin/cat"};
#endif
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(terminal, workspace, argv, &error));
	terminal.running = true;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.last_sync_time_s = -100.0;
	(void)uam::PollCliTerminal(nullptr, app, terminal, false);
	const std::string attached = terminal.attached_session_id;
	uam::StopCliTerminal(terminal, true, uam::CliTerminalStopMode::FastExit);
	UAM_ASSERT_EQ(attached, native_id);
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.contains(chat.id));
	uam::FlushPendingChatSaves(app, true);
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.contains(chat.id));

	fs::remove(codex_home / "session_index.jsonl");
	app.data_root = temp.root / "data";
	uam::FlushPendingChatSaves(app, true);
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved.has_value());
	UAM_ASSERT_EQ(saved->native_session_id, native_id);
	UAM_ASSERT_EQ(saved->messages.front().content, chat.messages.front().content);
#endif
}

UAM_TEST(TerminalCompletionUsesPersistedCountsForUnloadedChats)
{
	for (const bool loaded : {false, true})
	{
		uam::AppState app;
		ChatSession chat;
		chat.id = "terminal-counts";
		chat.messages_loaded = loaded;
		chat.persisted_message_count = 2;
		if (loaded) chat.messages.resize(2);
		app.chats.push_back(chat);
		uam::CliTerminalState terminal;
		terminal.frontend_chat_id = chat.id;
		terminal.lifecycle_state = uam::CliTerminalLifecycleState::Busy;
		UAM_ASSERT(!uam::TryMarkCliTurnCompleteFromSyncedHistory(app, terminal, 2, "selected-other-chat"));
		app.chats.front().persisted_message_count = 3;
		if (loaded) app.chats.front().messages.resize(3);
		UAM_ASSERT(uam::TryMarkCliTurnCompleteFromSyncedHistory(app, terminal, 2, "selected-other-chat"));
		UAM_ASSERT(app.chats_with_unseen_updates.contains(chat.id));
	}
}

UAM_TEST(NativeHistorySyncClearsOnlyRecoveredTargetFailures)
{
	TempDir temp("uam-native-refresh-error");
	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "native-import-tombstones.json", "{"));
	UAM_ASSERT(!uam::SyncChatsFromNative(app, "native-chat", true));
	UAM_ASSERT(uam::strings::Contains(app.status_line, "Could not refresh the native chat history"));
	const std::string failure = app.status_line;
	fs::remove(temp.root / "native-import-tombstones.json");
	UAM_ASSERT(uam::SyncChatsFromLoadedNative(app, {}, "other-chat", true));
	UAM_ASSERT_EQ(app.status_line, failure);
	UAM_ASSERT(uam::SyncChatsFromLoadedNative(app, {}, " native-chat ", true));
	UAM_ASSERT(app.status_line.empty());

	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "native-import-tombstones.json", "{"));
	UAM_ASSERT(!uam::SyncChatsFromNative(app, "native-chat", true));
	app.status_line = "Other connection failed.";
	fs::remove(temp.root / "native-import-tombstones.json");
	UAM_ASSERT(uam::SyncChatsFromLoadedNative(app, {}, "native-chat", true));
	UAM_ASSERT_EQ(app.status_line, std::string("Other connection failed."));
}

UAM_TEST(ProviderInteractiveTerminalReasonMatchesSupportPredicate)
{
	ProviderProfile unknown_provider;
	unknown_provider.id = "unknown-provider";
	UAM_ASSERT(!uam::ProviderSupportsInteractiveTerminal(unknown_provider));
	UAM_ASSERT(!uam::ProviderInteractiveTerminalUnavailableReason(unknown_provider).empty());

#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	ProviderProfile opencode_provider = ProviderProfileStore::DefaultOpenCodeProfile();
	UAM_ASSERT(uam::ProviderSupportsInteractiveTerminal(opencode_provider));
	UAM_ASSERT(uam::ProviderInteractiveTerminalUnavailableReason(opencode_provider).empty());

	opencode_provider.supports_interactive = false;
	UAM_ASSERT(!uam::ProviderSupportsInteractiveTerminal(opencode_provider));
	UAM_ASSERT_EQ(uam::ProviderInteractiveTerminalUnavailableReason(opencode_provider), std::string("Provider does not expose an interactive CLI runtime."));
#endif
}

UAM_TEST(ProviderInteractiveTerminalRejectsPermissionBypassSettings)
{
	uam::AppState app;
	ProviderProfile provider = ProviderProfileStore::DefaultOpenCodeProfile();
	app.settings.provider_extra_flags = "--debug";
	UAM_ASSERT(ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());

	app.settings.provider_extra_flags = "--debug --dangerously-skip-permissions";
	UAM_ASSERT(!ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());

	app.settings.provider_extra_flags.clear();
	provider.runtime_flags = {"--ask-for-approval", "never"};
	UAM_ASSERT(!ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());

	provider.runtime_flags = {"--auto"};
	UAM_ASSERT(!ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());
	app.settings.provider_extra_flags = "--auto";
	provider.runtime_flags.clear();
	UAM_ASSERT(!ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());
}

UAM_TEST(OpenCodeInteractiveFlagsPreserveSavedSessionRouting)
{
	uam::AppState app;
	ProviderProfile provider = ProviderProfileStore::DefaultOpenCodeProfile();
	for (const std::string& flags : {"--pure --log-level debug", "--model provider/model", "-mclaude", "--hostname localhost"})
	{
		app.settings.provider_extra_flags = flags;
		UAM_ASSERT(ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());
	}
	for (const std::string& flags : {"--fork", "--fork=true", "--session ses_other", "--session=ses_other", "-s ses_other", "-sses_other", "-s=ses_other", "--continue", "--continue=true", "-c", "-c=true", "-cses_other", "-vc", "-vses_other"})
	{
		app.settings.provider_extra_flags = flags;
		UAM_ASSERT(!ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());
		app.settings.provider_extra_flags.clear();
		provider.runtime_flags = uam::command_line::SplitWords(flags);
		UAM_ASSERT(!ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());
		provider.runtime_flags.clear();
		provider.interactive_command = "opencode " + flags;
		UAM_ASSERT(!ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());
		provider.interactive_command = "opencode";
	}
	for (const std::string& resume : {"--continue", "--fork", "", "--session", "-s", " --session "})
	{
		provider.resume_argument = resume;
		const bool valid = uam::strings::Trim(resume) == "--session" || resume == "-s";
		UAM_ASSERT_EQ(ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty(), valid);
	}
	provider.id = uam::provider_ids::kCodexCli;
	app.settings.provider_extra_flags = "--session ses_other";
	UAM_ASSERT(ProviderRuntimeRegistry::Resolve(provider).InteractiveConfigurationError(provider, app.settings).empty());
}

UAM_TEST(TemporarySideCliCarriesParentReferenceIntoItsFreshNativeSession)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-side-cli-context");
	const fs::path capture = temp.root / "captured.json";
	ScopedEnvVar captured("UAM_TEST_SIDE_CONTEXT_CAPTURE", capture.string());
	ScopedEnvVar home("CODEX_HOME", (temp.root / "codex-home").string());
	uam::AppState app;
	app.data_root = temp.root / "data";
	ProviderProfile provider = ProviderProfileStore::DefaultCodexProfile();
	provider.output_mode = uam::provider_profile_constants::kOutputModeCli;
	provider.interactive_command = ShellQuoteForTest(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string()) + " --uam-test-side-codex-context";
	app.provider_profiles = {provider};
	ChatSession parent = ChatDomainService().CreateNewChat("project", provider.id);
	parent.workspace_directory = temp.root.string();
	parent.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
	ChatDomainService().AddMessage(parent, MessageRole::User, "Remember QA-SIDE-REFERENCE-6130.");
	app.chats.push_back(parent);
	std::string side_id;
	UAM_ASSERT(uam::CreateTemporarySideChat(app, parent.id, &side_id));
	ChatSession* side = ChatDomainService().FindChatById(app, side_id);
	UAM_ASSERT(side != nullptr && side->native_session_id.empty());
	uam::CliTerminalState terminal;
	struct Cleanup { uam::CliTerminalState& terminal; ~Cleanup() { uam::StopCliTerminal(terminal, false, uam::CliTerminalStopMode::FastExit); } } cleanup{terminal};
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!terminal.running && terminal.last_error.empty() && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::StartCliTerminalForChat(app, terminal, *side, 24, 80);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(terminal.running);
	UAM_ASSERT(fs::exists(capture));
	const nlohmann::json injected = nlohmann::json::parse(uam::io::ReadTextFile(capture));
	UAM_ASSERT_EQ(injected["items"][0]["role"], nlohmann::json("assistant"));
	UAM_ASSERT(uam::strings::Contains(injected["items"][0]["content"][0]["text"].get<std::string>(), "QA-SIDE-REFERENCE-6130"));
	UAM_ASSERT_EQ(side->native_session_id, std::string("11111111-2222-4333-8444-555555555555"));
	UAM_ASSERT_EQ(terminal.attached_session_id, side->native_session_id);
	UAM_ASSERT(side->native_session_id != parent.native_session_id);
	UAM_ASSERT(side->messages.empty());
	const std::optional<ChatSession> restored = ChatRepository::LoadLocalChat(app.data_root, side_id);
	UAM_ASSERT(restored.has_value());
	UAM_ASSERT_EQ(restored->native_session_id, side->native_session_id);
	UAM_ASSERT_EQ(restored->provider_handoff_cli_contexts, side->provider_handoff_cli_contexts);
	UAM_ASSERT_EQ(restored->provider_handoff_context, side->provider_handoff_context);
	UAM_ASSERT_EQ(ChatDomainService().FindChatById(app, parent.id)->native_session_id, parent.native_session_id);
#endif
}

UAM_TEST(TemporarySideCleanupWaitsForCancelledContextWorker)
{
	TempDir temp("uam-side-context-cancel");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession parent = ChatDomainService().CreateNewChat("project", "codex-cli");
	parent.workspace_directory = temp.root.string();
	app.chats.push_back(parent);
	std::string side_id;
	UAM_ASSERT(uam::CreateTemporarySideChat(app, parent.id, &side_id));
	const std::shared_ptr<uam::CliContextPreparation> state = std::make_shared<uam::CliContextPreparation>();
	state->chat_id = side_id;
	uam::CliContextPreparationTask task;
	task.state = state;
	app.cli_context_preparation_tasks.push_back(std::move(task));
	std::unique_ptr<uam::CliTerminalState> terminal = std::make_unique<uam::CliTerminalState>();
	terminal->frontend_chat_id = side_id;
	terminal->attached_chat_id = side_id;
	terminal->context_preparation = state;
	app.cli_terminals.push_back(std::move(terminal));
	UAM_ASSERT(uam::RequestTemporarySideChatCleanup(app, side_id));
	UAM_ASSERT(!uam::PollTemporarySideChatCleanup(app));
	UAM_ASSERT(state->cancellation.stop_requested());
	UAM_ASSERT(ChatDomainService().FindChatById(app, side_id) != nullptr);
	state->finished.store(true);
	ChatDomainService().FindChatById(app, side_id)->side_cleanup_retry_time_s = 0.0;
	UAM_ASSERT(uam::PollTemporarySideChatCleanup(app));
	UAM_ASSERT(ChatDomainService().FindChatById(app, side_id) == nullptr);
	UAM_ASSERT(ChatDomainService().FindChatById(app, parent.id) != nullptr);
}

UAM_TEST(ProviderSwitchCliContextUsesNativeFilesWithoutSyntheticPrompts)
{
	TempDir temp("uam-provider-cli-context");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "handoff-chat";
	chat.provider_handoff_context = "User: My favourite fruit is kumquat.\n\nAssistant: Recorded." + std::string(200000, 'x');
	ExecutionHost host;
	host.id = "local";
	ScopedEnvVar opencode("OPENCODE_CONFIG_CONTENT", R"({"permission":{"edit":"deny"},"instructions":["existing.md"]})");
	ScopedEnvVar copilot("COPILOT_CUSTOM_INSTRUCTIONS_DIRS", "existing-context");
	const fs::path gemini_settings = temp.root / "original-system.json";
	UAM_ASSERT(uam::io::WriteTextFile(gemini_settings, R"({"security":{"auth":{"selectedType":"oauth-personal"}},"context":{"fileName":["CUSTOM.md"]},"tools":{"approvalMode":"default"}})"));
	ScopedEnvVar gemini("GEMINI_CLI_SYSTEM_SETTINGS_PATH", gemini_settings.string());
	ScopedEnvVar gemini_home("GEMINI_CLI_HOME", (temp.root / "gemini-home").string());
	for (const std::string provider : {"codex-cli", "claude-cli", "copilot-cli", "gemini-cli", "opencode-cli"})
	{
		chat.provider_id = provider;
		std::vector<std::string> argv{provider};
		if (provider == "codex-cli") argv = {PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(), "--uam-test-codex-context-config"};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel;
		std::string error;
		UAM_ASSERT(PrepareCliProviderHandoff(app, chat, host, argv, environment, channel, error));
		UAM_ASSERT(channel.empty());
		for (const std::string& argument : argv) UAM_ASSERT(argument.size() < 4096);
		UAM_ASSERT_EQ(chat.provider_handoff_session_id, std::string{});
		if (provider == "codex-cli")
		{
			UAM_ASSERT_EQ(argv[1], std::string("resume"));
			UAM_ASSERT_EQ(argv[2], std::string("11111111-2222-4333-8444-555555555555"));
		}
		else if (provider == "claude-cli") UAM_ASSERT_EQ(argv[1], std::string("--append-system-prompt-file"));
		else if (provider == "copilot-cli") UAM_ASSERT(environment.back().second.ends_with(",existing-context"));
		else if (provider == "opencode-cli")
		{
			const nlohmann::json configuration = nlohmann::json::parse(environment.back().second);
			UAM_ASSERT_EQ(configuration["permission"]["edit"], nlohmann::json("deny"));
			UAM_ASSERT_EQ(configuration["instructions"].front(), nlohmann::json("existing.md"));
			UAM_ASSERT_EQ(configuration["instructions"].size(), std::size_t{2});
		}
		else if (provider == "gemini-cli")
		{
			std::ifstream input(environment.back().second);
			const nlohmann::json configuration = nlohmann::json::parse(input);
			UAM_ASSERT_EQ(configuration["security"]["auth"]["selectedType"], nlohmann::json("oauth-personal"));
			UAM_ASSERT_EQ(configuration["tools"]["approvalMode"], nlohmann::json("default"));
			UAM_ASSERT_EQ(configuration["context"]["fileName"].front(), nlohmann::json("CUSTOM.md"));
			UAM_ASSERT(configuration["context"]["loadMemoryFromIncludeDirectories"].get<bool>());
			UAM_ASSERT(fs::exists(fs::path(environment.back().second).parent_path() / "CUSTOM.md"));
		}
	}
}

UAM_TEST(CliViewStagesCustomAgentInstructionsForEachProviderOrRefuses)
{
	TempDir temp("uam-cli-view-custom-agent");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const fs::path workspace = temp.root / "workspace";
	fs::create_directories(workspace);
	uam::AgentDefinition reviewer;
	reviewer.id = "reviewer";
	reviewer.description = "Reviews release changes";
	reviewer.mode = "primary";
	reviewer.workspace_access = "write";
	reviewer.skills = {"alpha"};
	reviewer.instructions = "You are the release reviewer. Mention kumquat-role-marker in every reply.";
	std::string error;
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(app.data_root, reviewer, &error));
	ExecutionHost host;
	host.id = "local";
	ScopedEnvVar opencode("OPENCODE_CONFIG_CONTENT", R"({"instructions":["existing.md"]})");
	ScopedEnvVar copilot("COPILOT_CUSTOM_INSTRUCTIONS_DIRS", "existing-context");
	const fs::path gemini_settings = temp.root / "original-system.json";
	UAM_ASSERT(uam::io::WriteTextFile(gemini_settings, R"({"context":{"fileName":["GEMINI.md"]}})"));
	ScopedEnvVar gemini("GEMINI_CLI_SYSTEM_SETTINGS_PATH", gemini_settings.string());
	ScopedEnvVar gemini_home("GEMINI_CLI_HOME", (temp.root / "gemini-home").string());
	const std::string marker = "kumquat-role-marker";
	const std::string intro = "Follow these instructions from the UAM agent selected for this chat.";
	for (const std::string provider : {"claude-cli", "codex-cli", "copilot-cli", "gemini-cli", "opencode-cli", "antigravity-cli"})
	{
		ChatSession chat;
		chat.id = "agent-" + provider;
		chat.provider_id = provider;
		chat.workspace_directory = workspace.string();
		chat.uam_agent_id = "reviewer";
		chat.messages_loaded = true;
		std::vector<std::string> argv{provider};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel;
		const bool prepared = PrepareCliProviderHandoff(app, chat, host, argv, environment, channel, error);
		UAM_ASSERT(prepared);
		UAM_ASSERT(channel.empty());
		// Staging still works, but Gemini, Antigravity and OpenCode CLI View cannot hold the agent's skills and
		// subagents within its lists, so the launch check refuses them before any of this runs.
		const std::string agent_error = uam::ProviderInteractiveAgentError(app, chat, host);
		UAM_ASSERT_EQ(agent_error.empty(), provider != "opencode-cli" && provider != "antigravity-cli" && provider != "gemini-cli");
		if (provider == "codex-cli")
		{
			// Developer instructions in argv; no context folder is staged or registered for cleanup.
			UAM_ASSERT_EQ(argv.size(), std::size_t{3});
			UAM_ASSERT_EQ(argv[1], std::string("-c"));
			UAM_ASSERT(argv[2].starts_with("developer_instructions="));
			UAM_ASSERT_EQ(nlohmann::json::parse(argv[2].substr(std::string_view("developer_instructions=").size())).get<std::string>(),
			              std::string(uam::provider_setup::kAgentInstructionsIntro) + "\n\n" + reviewer.instructions);
			UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
			continue;
		}
		// Every context-file provider registers its staged folder for cleanup, as handoff does.
		UAM_ASSERT_EQ(chat.provider_handoff_cli_contexts.size(), std::size_t{1});
		const fs::path directory = uam::paths::PathFromUtf8(chat.provider_handoff_cli_contexts.front().directory);
		const std::string staged = uam::io::ReadTextFile(directory / "conversation.md");
		UAM_ASSERT(staged.starts_with(intro));
		UAM_ASSERT(staged.find(reviewer.instructions) != std::string::npos);
		if (provider == "claude-cli")
		{
			UAM_ASSERT_EQ(argv.size(), std::size_t{3});
			UAM_ASSERT_EQ(argv[1], std::string("--append-system-prompt-file"));
			UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::paths::PathFromUtf8(argv[2])), staged);
		}
		else if (provider == "copilot-cli")
		{
			UAM_ASSERT_EQ(environment.back().first, std::string("COPILOT_CUSTOM_INSTRUCTIONS_DIRS"));
			UAM_ASSERT_EQ(environment.back().second, uam::paths::Utf8PathString(directory) + ",existing-context");
			const std::string instructions = uam::io::ReadTextFile(directory / ".github" / "instructions" / "handoff.instructions.md");
			UAM_ASSERT(instructions.starts_with("---\napplyTo: \"**\"\n---\n" + intro));
			UAM_ASSERT(instructions.find(marker) != std::string::npos);
		}
		else if (provider == "gemini-cli")
		{
			const auto include = std::ranges::find(argv, "--include-directories");
			UAM_ASSERT(include != argv.end() && std::next(include) != argv.end());
			UAM_ASSERT_EQ(*std::next(include), uam::paths::Utf8PathString(directory));
			UAM_ASSERT(uam::io::ReadTextFile(directory / "GEMINI.md").find(marker) != std::string::npos);
		}
		else if (provider == "antigravity-cli")
		{
			// The private additional directory Central Setup also uses for Antigravity instructions.
			UAM_ASSERT_EQ(argv.size(), std::size_t{3});
			UAM_ASSERT_EQ(argv[1], std::string("--add-dir"));
			UAM_ASSERT_EQ(argv[2], uam::paths::Utf8PathString(directory));
			UAM_ASSERT(uam::io::ReadTextFile(directory / "AGENTS.md").starts_with(intro));
			UAM_ASSERT(uam::io::ReadTextFile(directory / "AGENTS.md").find(marker) != std::string::npos);
		}
		else if (provider == "opencode-cli")
		{
			UAM_ASSERT_EQ(environment.back().first, std::string("OPENCODE_CONFIG_CONTENT"));
			const nlohmann::json configuration = nlohmann::json::parse(environment.back().second);
			UAM_ASSERT_EQ(configuration["instructions"].front(), nlohmann::json("existing.md"));
			UAM_ASSERT_EQ(configuration["instructions"].back(), nlohmann::json(uam::paths::Utf8PathString(directory / "conversation.md")));
		}
	}

	// With a handoff, the agent's role precedes the saved conversation in the same staged file.
	ChatSession handoff;
	handoff.id = "agent-handoff";
	handoff.provider_id = "claude-cli";
	handoff.workspace_directory = workspace.string();
	handoff.uam_agent_id = "reviewer";
	handoff.messages_loaded = true;
	handoff.provider_handoff_context = "User: earlier saved turn";
	std::vector<std::string> argv{"claude-cli"};
	std::vector<std::pair<std::string, std::string>> environment;
	std::string channel;
	UAM_ASSERT(PrepareCliProviderHandoff(app, handoff, host, argv, environment, channel, error));
	const std::string combined = uam::io::ReadTextFile(uam::paths::PathFromUtf8(argv.back()));
	UAM_ASSERT(combined.find(marker) != std::string::npos);
	UAM_ASSERT(combined.find(marker) < combined.find("Use the saved conversation below as context."));
	UAM_ASSERT(combined.find("User: earlier saved turn") != std::string::npos);
	UAM_ASSERT_EQ(std::ranges::count(argv, std::string("--append-system-prompt-file")), std::ptrdiff_t{1});

	// Launch options stay ahead of a positional "--" that extra flags may carry.
	std::vector<std::string> positional{"claude-cli", "--", "start here"};
	handoff.provider_handoff_cli_contexts.clear();
	UAM_ASSERT(PrepareCliProviderHandoff(app, handoff, host, positional, environment, channel, error));
	UAM_ASSERT_EQ(positional[1], std::string("--append-system-prompt-file"));
	UAM_ASSERT_EQ(positional[3], std::string("--"));

	// Instructions a provider cannot carry refuse CLI View with one line; Central Setup, which already installs
	// the selected agent, neither refuses nor stages a second copy.
	uam::AgentDefinition verbose = reviewer;
	verbose.id = "verbose";
	verbose.instructions = std::string(70 * 1024, 'v');
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(app.data_root, verbose, &error));
	ChatSession central;
	central.id = "agent-central";
	central.provider_id = "codex-cli";
	central.workspace_directory = workspace.string();
	central.uam_agent_id = "verbose";
	UAM_ASSERT_EQ(uam::ProviderInteractiveAgentError(app, central, host), std::string("This agent's instructions are too long for Codex CLI View's launch arguments. Use Chat for this agent."));
	app.settings.central_provider_configuration.enabled = true;
	UAM_ASSERT(uam::ProviderInteractiveAgentError(app, central, host).empty());
	app.settings.central_provider_configuration.enabled = false;

	// A remote Antigravity agent is refused rather than failing silently.
	ChatSession remote = central;
	remote.provider_id = "antigravity-cli";
	remote.uam_agent_id = "reviewer";
	ExecutionHost ssh;
	ssh.id = "ssh-fixture";
	ssh.platform = "linux";
	// Antigravity cannot hold a custom agent's skills and subagents within its lists, so that refusal comes first.
	const std::string antigravity_refusal = "Antigravity CLI View cannot keep its own skills and subagents within this agent's lists, so UAM will not start the agent there.";
	UAM_ASSERT_EQ(uam::ProviderInteractiveAgentError(app, remote, ssh), antigravity_refusal);
	UAM_ASSERT_EQ(uam::ProviderInteractiveAgentError(app, remote, host), antigravity_refusal);

	// Build and Plan carry no custom role; an unknown agent is refused instead of launching without it.
	central.uam_agent_id = "build";
	UAM_ASSERT(uam::ProviderInteractiveAgentError(app, central, host).empty());
	central.uam_agent_id = "missing-agent";
	UAM_ASSERT(!uam::ProviderInteractiveAgentError(app, central, host).empty());
}

UAM_TEST(CliViewKeepsNativeSkillsAndSubagentsWithinCustomAgentLists)
{
	TempDir temp("uam-cli-view-agent-skills");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	uam::AgentDefinition reviewer;
	reviewer.id = "reviewer";
	reviewer.description = "Reviews release changes";
	reviewer.mode = "primary";
	reviewer.workspace_access = "write";
	reviewer.instructions = "Review the release.";
	std::string error;
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(app.data_root, reviewer, &error));
	const std::vector<std::string> claude_limits{"--disallowedTools", "Skill", "SlashCommand", "Agent", "Task", "Workflow", "SendMessage", "ListAgents", "RemoteTrigger"};
	const ExecutionHost local = uam::execution_hosts::LocalHost();
	for (const std::string provider : {"claude-cli", "codex-cli", "copilot-cli", "gemini-cli", "opencode-cli", "antigravity-cli"})
	{
		ChatSession chat;
		chat.id = "skills-" + provider;
		chat.provider_id = provider;
		chat.workspace_directory = temp.root.string();
		for (const std::string agent : {"reviewer", "build", "plan"})
		{
			chat.uam_agent_id = agent;
			const bool custom = agent == "reviewer";
			const std::vector<std::string> argv = uam::BuildProviderInteractiveArgv(app, chat);
			const auto has = [&](const std::vector<std::string>& sequence) { return std::ranges::search(argv, sequence).begin() != argv.end(); };
			UAM_ASSERT_EQ(has(claude_limits), custom && provider == "claude-cli");
			UAM_ASSERT_EQ(has({"-c", "agents.enabled=false"}) && has({"-c", "skills.include_instructions=false"}) && has({"-c", "features.skill_search=false"}),
			              custom && provider == "codex-cli");
			UAM_ASSERT_EQ(has({"--excluded-tools=skill,task,read_agent,write_agent,list_agents,run_dynamic_workflow,dynamic_workflows_manage"}), custom && provider == "copilot-cli");
			if (provider != "claude-cli") UAM_ASSERT(std::ranges::find(argv, "--disallowedTools") == argv.end());
			// OpenCode CLI View runs OpenCode's own agent, and neither Antigravity nor Gemini has a switch that is known to
			// work, so the agent is refused. Build and Plan still open on all of them.
			const std::string refusal = uam::ProviderInteractiveAgentError(app, chat, local);
			if (custom && provider == "opencode-cli")
				UAM_ASSERT_EQ(refusal, std::string("OpenCode CLI View cannot keep its own skills and subagents within this agent's lists, so UAM will not start the agent there."));
			else if (custom && provider == "antigravity-cli")
				UAM_ASSERT_EQ(refusal, std::string("Antigravity CLI View cannot keep its own skills and subagents within this agent's lists, so UAM will not start the agent there."));
			else if (custom && provider == "gemini-cli")
				UAM_ASSERT_EQ(refusal, std::string("Gemini CLI View cannot keep its own skills and subagents within this agent's lists, so UAM will not start the agent there."));
			else
				UAM_ASSERT(refusal.empty());
			// The cheap check that runs again just before launch reaches the same answer.
			UAM_ASSERT_EQ(uam::ProviderInteractiveAgentLimitsError(app, chat, local), refusal);
		}
	}
	// A user's own --available-tools is refused with a custom agent and left alone with Build.
	for (ProviderProfile& profile : app.provider_profiles)
		if (profile.id == "copilot-cli") profile.interactive_command += " --available-tools=task";
	ChatSession copilot;
	copilot.id = "skills-copilot-available-tools";
	copilot.provider_id = "copilot-cli";
	copilot.workspace_directory = temp.root.string();
	copilot.uam_agent_id = "reviewer";
	UAM_ASSERT(uam::ProviderInteractiveAgentError(app, copilot, local).starts_with("Remove --available-tools from the Copilot command"));
	copilot.uam_agent_id = "build";
	UAM_ASSERT(uam::ProviderInteractiveAgentError(app, copilot, local).empty());
}

namespace
{
	struct StagedHandoffFile
	{
		std::string path;
		std::string content;
	};

	/// Runs one provider's runtime staging against a fixed remote-style context and records what it adds.
	bool StageHandoffForRuntime(std::string_view provider_id, const std::string& platform, std::vector<StagedHandoffFile>& files,
	    std::vector<std::string>& argv, std::string& error, bool stage_succeeds = true)
	{
		const std::string directory = platform == "windows" ? "C:\\ws\\.UAM\\context\\0123456789abcdef" : "/ws/.UAM/context/0123456789abcdef";
		const std::string context_path = uam::execution_hosts::JoinRemotePath(platform, directory, "conversation.md");
		const std::string snapshot = "Use the saved conversation below as context. Do not repeat its tool actions.\n\nUser: kumquat";
		const ProviderCliHandoffStaging staging{platform, directory, context_path, snapshot,
		    [&](const std::string& path, const std::string& content)
		    {
			    files.push_back({path, content});
			    if (!stage_succeeds) error = "stage refused";
			    return stage_succeeds;
		    }};
		return ProviderRuntimeRegistry::ResolveById(provider_id).StageCliHandoffContext(staging, argv, error);
	}
} // namespace

UAM_TEST(CliHandoffStagingIsOwnedByEachProviderRuntime)
{
	const std::string snapshot = "Use the saved conversation below as context. Do not repeat its tool actions.\n\nUser: kumquat";
	std::vector<StagedHandoffFile> files;
	std::vector<std::string> argv;
	std::string error;
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kClaudeCli, "macos", files, argv, error));
	UAM_ASSERT(files.empty());
	UAM_ASSERT(argv == (std::vector<std::string>{"--append-system-prompt-file", "/ws/.UAM/context/0123456789abcdef/conversation.md"}));
	UAM_ASSERT(error.empty());
	argv.clear();
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kClaudeCli, "windows", files, argv, error));
	UAM_ASSERT(argv == (std::vector<std::string>{"--append-system-prompt-file", "C:\\ws\\.UAM\\context\\0123456789abcdef\\conversation.md"}));
	argv.clear();
#endif
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kCopilotCli, "macos", files, argv, error));
	UAM_ASSERT(argv.empty());
	UAM_ASSERT_EQ(files.size(), std::size_t{1});
	UAM_ASSERT_EQ(files[0].path, std::string("/ws/.UAM/context/0123456789abcdef/.github/instructions/handoff.instructions.md"));
	UAM_ASSERT_EQ(files[0].content, "---\napplyTo: \"**\"\n---\n" + snapshot);
	files.clear();
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kCopilotCli, "windows", files, argv, error));
	UAM_ASSERT_EQ(files[0].path, std::string("C:\\ws\\.UAM\\context\\0123456789abcdef\\.github\\instructions\\handoff.instructions.md"));
	files.clear();
	UAM_ASSERT(!StageHandoffForRuntime(uam::provider_ids::kCopilotCli, "macos", files, argv, error, false));
	UAM_ASSERT_EQ(error, std::string("stage refused"));
	UAM_ASSERT(argv.empty());
	files.clear();
	error.clear();
#endif
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kGeminiCli, "macos", files, argv, error));
	UAM_ASSERT_EQ(files.size(), std::size_t{1});
	UAM_ASSERT_EQ(files[0].path, std::string("/ws/.UAM/context/0123456789abcdef/GEMINI.md"));
	UAM_ASSERT_EQ(files[0].content, snapshot);
	UAM_ASSERT(argv == (std::vector<std::string>{"--include-directories", "/ws/.UAM/context/0123456789abcdef"}));
	files.clear();
	argv.clear();
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kGeminiCli, "windows", files, argv, error));
	UAM_ASSERT_EQ(files[0].path, std::string("C:\\ws\\.UAM\\context\\0123456789abcdef\\GEMINI.md"));
	UAM_ASSERT(argv == (std::vector<std::string>{"--include-directories", "C:\\ws\\.UAM\\context\\0123456789abcdef"}));
	files.clear();
	argv.clear();
	// A refused file write stops before the include-directory argument is added.
	UAM_ASSERT(!StageHandoffForRuntime(uam::provider_ids::kGeminiCli, "macos", files, argv, error, false));
	UAM_ASSERT_EQ(error, std::string("stage refused"));
	UAM_ASSERT(argv.empty());
	files.clear();
	error.clear();
#endif
	// Codex imports the shared conversation file into native history and OpenCode reads it from its configuration environment.
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kCodexCli, "macos", files, argv, error));
	UAM_ASSERT(files.empty() && argv.empty() && error.empty());
#endif
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kOpenCodeCli, "macos", files, argv, error));
	UAM_ASSERT(files.empty() && argv.empty() && error.empty());
#endif
#if UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI
	// Antigravity stages only a custom agent's instructions; the launcher refuses another provider's conversation first.
	UAM_ASSERT(StageHandoffForRuntime(uam::provider_ids::kAntigravityCli, "macos", files, argv, error));
	UAM_ASSERT_EQ(files.size(), std::size_t{1});
	UAM_ASSERT_EQ(files[0].path, std::string("/ws/.UAM/context/0123456789abcdef/AGENTS.md"));
	UAM_ASSERT_EQ(files[0].content, snapshot);
	UAM_ASSERT(argv == (std::vector<std::string>{"--add-dir", "/ws/.UAM/context/0123456789abcdef"}));
	UAM_ASSERT(error.empty());
	files.clear();
	argv.clear();
#endif
}

UAM_TEST(CliHandoffLauncherStagesProviderFilesAndArguments)
{
	TempDir temp("uam-provider-cli-staging");
	uam::AppState app;
	app.data_root = temp.root;
	ExecutionHost host;
	host.id = "local";
	ScopedEnvVar opencode("OPENCODE_CONFIG_CONTENT", "");
	ScopedEnvVar copilot("COPILOT_CUSTOM_INSTRUCTIONS_DIRS", "");
	ScopedEnvVar gemini("GEMINI_CLI_SYSTEM_SETTINGS_PATH", (temp.root / "missing-system.json").string());
	ScopedEnvVar gemini_defaults("GEMINI_CLI_SYSTEM_DEFAULTS_PATH", (temp.root / "missing-defaults.json").string());
	ScopedEnvVar gemini_home("GEMINI_CLI_HOME", (temp.root / "gemini-home").string());
	const std::string snapshot = "Use the saved conversation below as context. Do not repeat its tool actions.\n\nUser: My favourite fruit is kumquat.";
	std::vector<std::string> providers;
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	providers.push_back(uam::provider_ids::kClaudeCli);
#endif
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
	providers.push_back(uam::provider_ids::kCopilotCli);
#endif
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	providers.push_back(uam::provider_ids::kGeminiCli);
#endif
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	providers.push_back(uam::provider_ids::kOpenCodeCli);
#endif
	for (const std::string& provider : providers)
	{
		ChatSession chat;
		chat.id = "staging-" + provider;
		chat.provider_id = provider;
		chat.provider_handoff_context = "User: My favourite fruit is kumquat.";
		std::vector<std::string> argv{provider};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel;
		std::string error;
		UAM_ASSERT(PrepareCliProviderHandoff(app, chat, host, argv, environment, channel, error));
		UAM_ASSERT(channel.empty());
		UAM_ASSERT_EQ(chat.provider_handoff_cli_contexts.size(), std::size_t{1});
		const fs::path directory = uam::paths::PathFromUtf8(chat.provider_handoff_cli_contexts.front().directory);
		const std::string context_path = uam::paths::Utf8PathString(directory / "conversation.md");
		UAM_ASSERT_EQ(uam::io::ReadTextFile(directory / "conversation.md"), snapshot);
		[[maybe_unused]] const bool claude_argument = std::ranges::find(argv, "--append-system-prompt-file") != argv.end();
		[[maybe_unused]] const bool gemini_argument = std::ranges::find(argv, "--include-directories") != argv.end();
		[[maybe_unused]] const bool copilot_file = fs::exists(directory / ".github/instructions/handoff.instructions.md");
		[[maybe_unused]] const bool gemini_file = fs::exists(directory / "GEMINI.md");
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		if (provider == uam::provider_ids::kClaudeCli)
		{
			UAM_ASSERT(argv.size() >= 3);
			UAM_ASSERT_EQ(argv[1], std::string("--append-system-prompt-file"));
			// Compare paths: the launcher joins with '/' for an unnamed host platform, which Windows also accepts.
			UAM_ASSERT(uam::paths::PathFromUtf8(argv[2]) == directory / "conversation.md");
			UAM_ASSERT(!gemini_argument && !copilot_file && !gemini_file);
			continue;
		}
#endif
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
		if (provider == uam::provider_ids::kCopilotCli)
		{
			UAM_ASSERT_EQ(uam::io::ReadTextFile(directory / ".github/instructions/handoff.instructions.md"), "---\napplyTo: \"**\"\n---\n" + snapshot);
			UAM_ASSERT(!environment.empty());
			UAM_ASSERT_EQ(environment.back().first, std::string("COPILOT_CUSTOM_INSTRUCTIONS_DIRS"));
			UAM_ASSERT_EQ(environment.back().second, uam::paths::Utf8PathString(directory));
			UAM_ASSERT(!claude_argument && !gemini_argument && !gemini_file);
			continue;
		}
#endif
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		if (provider == uam::provider_ids::kGeminiCli)
		{
			UAM_ASSERT_EQ(uam::io::ReadTextFile(directory / "GEMINI.md"), snapshot);
			const auto include = std::ranges::find(argv, "--include-directories");
			UAM_ASSERT(include != argv.end() && include + 1 != argv.end());
			UAM_ASSERT_EQ(*(include + 1), uam::paths::Utf8PathString(directory));
			UAM_ASSERT(!claude_argument && !copilot_file);
			continue;
		}
#endif
		// OpenCode keeps the launcher's shared file only and reads it from its configuration environment.
		UAM_ASSERT(argv == std::vector<std::string>{provider});
		UAM_ASSERT(!copilot_file && !gemini_file);
		UAM_ASSERT(!environment.empty());
		const nlohmann::json configuration = nlohmann::json::parse(environment.back().second);
		UAM_ASSERT_EQ(configuration["instructions"].back(), nlohmann::json(context_path));
	}
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	{
		// A Codex thread that already imported this handoff stages nothing again.
		ChatSession chat;
		chat.id = "staging-codex-bound";
		chat.provider_id = uam::provider_ids::kCodexCli;
		chat.provider_handoff_context = "User: My favourite fruit is kumquat.";
		chat.native_session_id = "11111111-2222-4333-8444-555555555555";
		chat.provider_handoff_session_id = chat.native_session_id;
		chat.messages_loaded = true;
		const std::vector<std::string> original{"codex", "resume", chat.native_session_id};
		std::vector<std::string> argv = original;
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel;
		std::string error;
		UAM_ASSERT(PrepareCliProviderHandoff(app, chat, host, argv, environment, channel, error));
		UAM_ASSERT(argv == original);
		UAM_ASSERT(environment.empty() && channel.empty());
		UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
	}
#endif
#if UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI
	{
		ChatSession chat;
		chat.id = "staging-antigravity";
		chat.provider_id = uam::provider_ids::kAntigravityCli;
		chat.provider_handoff_context = "User: My favourite fruit is kumquat.";
		std::vector<std::string> argv{"agy"};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel;
		std::string error;
		UAM_ASSERT(!PrepareCliProviderHandoff(app, chat, host, argv, environment, channel, error));
		UAM_ASSERT(error.starts_with("Antigravity's terminal cannot import another provider's chat;"));
		UAM_ASSERT(argv == std::vector<std::string>{"agy"});
		UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
	}
#endif
}

UAM_TEST(CliViewHandoffWaitsForPriorStructuredProcessExit)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "pending-local-stop";
	chat.provider_id = "codex-cli";
	uam::AsyncAcpProcessStopTask stop;
	stop.chat_id = chat.id;
	stop.finished = std::make_shared<std::atomic<bool>>(false);
	app.acp_process_stop_tasks.push_back(std::move(stop));
	std::string error;
	UAM_ASSERT(!PrepareAcpSessionForCliTerminalLaunch(app, chat, &error));
	UAM_ASSERT(error.empty());
	app.acp_process_stop_tasks.front().finished->store(true);
	UAM_ASSERT(PrepareAcpSessionForCliTerminalLaunch(app, chat, &error));
}

UAM_TEST(ProviderContextCleanupPreservesUnrelatedFilesAndRejectsLinks)
{
	TempDir temp("uam-context-owned-cleanup");
	const fs::path directory = temp.root / "owned";
	std::string error;
	UAM_ASSERT(uam::provider_native_context::PrepareOwnedContext(directory, error));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "conversation.md", "private prior conversation"));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "unrelated.txt", "preserve"));
	UAM_ASSERT(uam::provider_native_context::RemoveOwnedContext(directory, false, error));
	UAM_ASSERT(!fs::exists(directory / "conversation.md"));
	UAM_ASSERT(fs::exists(directory / "unrelated.txt"));
	UAM_ASSERT(uam::provider_native_context::RemoveOwnedContext(directory, false, error));
#if !defined(_WIN32)
	const fs::path external = temp.root / "external";
	fs::create_directory(external);
	fs::create_directory_symlink(external, temp.root / "runtime-context");
	UAM_ASSERT(!uam::provider_native_context::PrepareOwnedContext(temp.root / "runtime-context" / "context", error));
	UAM_ASSERT(!fs::exists(external / "context"));
#endif
}

UAM_TEST(ProviderContextCleanupIntentSurvivesUnavailableHostWithoutBlockingChatDeletion)
{
	TempDir temp("uam-context-deferred-delete");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "deleted-remote-context";
	chat.provider_id = "codex-cli";
	chat.provider_handoff_cli_contexts.push_back({"removed-host", "/workspace/.UAM/context/0123456789abcdef", "original-connection"});
	UAM_ASSERT(StageCliProviderContextCleanup(app, chat, {}));
	UAM_ASSERT(ChatRepository::DeleteChatStorageFiles(app.data_root, chat.id).Failed() == false);
	RetryCliProviderContextCleanup(app, 0.0);
	app.provider_context_cleanup_worker->join();
	app.provider_context_cleanup_worker.reset();
	UAM_ASSERT(uam::RecoverPendingDeletionTransaction(app));
	const std::optional<ChatSession> pending = ChatRepository::LoadLocalChat(app.data_root / "runtime-context-cleanup", chat.id);
	UAM_ASSERT(pending.has_value());
	UAM_ASSERT_EQ(pending->provider_handoff_cli_contexts, chat.provider_handoff_cli_contexts);
	UAM_ASSERT(pending->messages.empty());
	UAM_ASSERT(pending->provider_handoff_context.empty());
}

UAM_TEST(ChatDeletionRemovesOnlyItsOwnUnsharedAttachmentCopies)
{
	TempDir temp("uam-attachment-copy-delete");
	uam::AppState app;
	app.data_root = temp.root / "data";
	const fs::path workspace = temp.root / "workspace";
	fs::create_directories(workspace / ".UAM/attachments/deleted-chat");
	const auto write = [&workspace](const std::string& relative) { UAM_ASSERT(uam::io::WriteBinaryFile(workspace / relative, "image")); return workspace / relative; };
	const fs::path owned = write(".UAM/attachments/deleted-chat/1-0-a.png");
	const fs::path shared = write(".UAM/attachments/deleted-chat/2-0-b.png");
	const fs::path user_file = write("photo.png");
	fs::create_directories(workspace / ".UAM/attachments/parent-chat");
	const fs::path inherited = write(".UAM/attachments/parent-chat/c.png");
	const fs::path escaped = write(".UAM/photo.png");
	ChatSession chat;
	chat.id = "deleted-chat";
	chat.provider_id = "antigravity-cli";
	chat.execution_host_id = "local";
	chat.workspace_directory = workspace.string();
	chat.linked_files = {".UAM/attachments/deleted-chat/1-0-a.png", ".UAM/attachments/deleted-chat/2-0-b.png", "photo.png", ".UAM/attachments/../photo.png", ".UAM/attachments/parent-chat/c.png"};
	ChatSession branch;
	branch.id = "surviving-branch";
	branch.linked_files = {".UAM/attachments/deleted-chat/2-0-b.png"};

	UAM_ASSERT(StageCliProviderContextCleanup(app, chat, {branch}));
	RetryCliProviderContextCleanup(app, 0.0);
	UAM_ASSERT(app.provider_context_cleanup_worker != nullptr);
	app.provider_context_cleanup_worker->join();
	app.provider_context_cleanup_worker.reset();

	UAM_ASSERT(!fs::exists(owned));
	UAM_ASSERT(fs::exists(shared));
	UAM_ASSERT(fs::exists(user_file));
	UAM_ASSERT(!fs::exists(inherited));
	UAM_ASSERT(fs::exists(escaped));
	UAM_ASSERT(!ChatRepository::LoadLocalChat(app.data_root / "runtime-context-cleanup", chat.id).has_value());
}

UAM_TEST(ChatDeletionSweepsItsUnsentCopiesAndEmptyAttachmentFolder)
{
	for (const int reference : {0, 1, 2})
	{
		// 0: no survivor names the shared copy; 1: a branch message does; 2: a branch's queued prompt does.
		const bool branch_keeps_one = reference != 0;
		TempDir temp("uam-attachment-folder-sweep");
		uam::AppState app;
		app.data_root = temp.root / "data";
		const fs::path workspace = temp.root / "workspace";
		const fs::path folder = workspace / ".UAM/attachments/deleted-chat";
		fs::create_directories(folder);
		// Staged in an earlier run and never sent, so no message, link or in-run record names them.
		for (const char* name : {"1-0-unsent.png", "2-0-unsent.txt", "3-0-shared.png"}) UAM_ASSERT(uam::io::WriteBinaryFile(folder / name, "copy"));
		UAM_ASSERT(uam::io::WriteBinaryFile(workspace / ".UAM/attachments/other-chat.png", "not this chat's"));
		ChatSession chat;
		chat.id = "deleted-chat";
		chat.provider_id = "antigravity-cli";
		chat.execution_host_id = "local";
		chat.workspace_directory = workspace.string();
		ChatSession branch;
		branch.id = "surviving-branch";
		Message message{MessageRole::User, "Describe this"};
		MessageAttachment shared;
		shared.kind = "image";
		shared.path = ".UAM/attachments/deleted-chat/3-0-shared.png";
		message.attachments.push_back(shared);
		if (reference == 1) branch.messages.push_back(message);
		if (reference == 2)
		{
			branch.acp_queued_prompts.emplace_back();
			branch.acp_queued_prompts.back().attachments = message.attachments;
		}
		UAM_ASSERT(StageCliProviderContextCleanup(app, chat, {branch}));
		RetryCliProviderContextCleanup(app, 0.0);
		UAM_ASSERT(app.provider_context_cleanup_worker != nullptr);
		app.provider_context_cleanup_worker->join();
		app.provider_context_cleanup_worker.reset();
		UAM_ASSERT(!fs::exists(folder / "1-0-unsent.png") && !fs::exists(folder / "2-0-unsent.txt"));
		UAM_ASSERT_EQ(fs::exists(folder / "3-0-shared.png"), branch_keeps_one);
		UAM_ASSERT_EQ(fs::exists(folder), branch_keeps_one);
		UAM_ASSERT(fs::exists(workspace / ".UAM/attachments/other-chat.png"));
		UAM_ASSERT(!ChatRepository::LoadLocalChat(app.data_root / "runtime-context-cleanup", chat.id).has_value());
	}
}

UAM_TEST(SshChatDeletionRecordsAFolderSweepForACopyStagedThisRun)
{
	TempDir temp("uam-attachment-folder-sweep-ssh");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ExecutionHost host;
	host.id = "ssh-host";
	host.platform = "linux";
	host.transport = "ssh";
	app.settings.execution_hosts.push_back(host);
	ChatSession chat;
	chat.id = "ssh-chat";
	chat.provider_id = "antigravity-cli";
	chat.execution_host_id = host.id;
	chat.workspace_directory = "/srv/project";
	// A copy staged on the host this run that no send named: the desktop cannot list the host's folder, so it remembers it.
	const std::string unsent = ".UAM/attachments/ssh-chat/1-0-unsent.png";
	UAM_ASSERT(uam::staged_attachment_discard::ExchangeUnsent(unsent, uam::staged_attachment_discard::Unsent::Stage));
	UAM_ASSERT(StageCliProviderContextCleanup(app, chat, {}));
	(void)uam::staged_attachment_discard::ExchangeUnsent(unsent, uam::staged_attachment_discard::Unsent::TakeForDiscard);
	const auto intent = ChatRepository::LoadLocalChat(app.data_root / "runtime-context-cleanup", chat.id);
	UAM_ASSERT(intent.has_value());
	const auto sweep = std::ranges::find_if(intent->linked_files, [](const std::string& entry) { return entry.starts_with('{'); });
	UAM_ASSERT(sweep != intent->linked_files.end());
	const nlohmann::json parsed = nlohmann::json::parse(*sweep);
	UAM_ASSERT_EQ(parsed.at("sweep").get<std::string>(), std::string("/srv/project/.UAM/attachments/ssh-chat"));
	UAM_ASSERT(parsed.at("keep").empty());

	// A chat that never staged or named a copy does not reach its host for a sweep.
	ChatSession quiet = chat;
	quiet.id = "quiet-ssh-chat";
	UAM_ASSERT(StageCliProviderContextCleanup(app, quiet, {}));
	UAM_ASSERT(!ChatRepository::LoadLocalChat(app.data_root / "runtime-context-cleanup", quiet.id).has_value());
}

UAM_TEST(DeletingAParentKeepsACopyItsBranchUsesUntilTheBranchIsDeleted)
{
	TempDir temp("uam-attachment-copy-branch-delete");
	uam::AppState app;
	app.data_root = temp.root / "data";
	const fs::path workspace = temp.root / "workspace";
	const std::string relative = ".UAM/attachments/parent/1-0-a.png";
	fs::create_directories(workspace / ".UAM/attachments/parent");
	UAM_ASSERT(uam::io::WriteBinaryFile(workspace / relative, "image"));
	std::string folder_id;
	UAM_ASSERT(CreateFolder(app, "Workspace", workspace.string(), &folder_id));
	for (const std::string id : {"parent", "branch"})
	{
		ChatSession chat;
		chat.id = id;
		chat.provider_id = "antigravity-cli";
		chat.execution_host_id = "local";
		chat.folder_id = folder_id;
		chat.linked_files = {relative};
		chat.messages.push_back(Message{MessageRole::User, "Describe this"});
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		app.chats.push_back(std::move(chat));
	}
	const auto run_cleanup = [&app](double now)
	{
		RetryCliProviderContextCleanup(app, now);
		if (app.provider_context_cleanup_worker == nullptr) return;
		app.provider_context_cleanup_worker->join();
		app.provider_context_cleanup_worker.reset();
	};

	UAM_ASSERT(RemoveChatById(app, "parent"));
	run_cleanup(0.0);
	UAM_ASSERT(fs::exists(workspace / relative));

	UAM_ASSERT(RemoveChatById(app, "branch"));
	run_cleanup(100.0);
	UAM_ASSERT(!fs::exists(workspace / relative));
}

UAM_TEST(WorktreeChatDeletionAlsoRemovesItsSourceCheckoutCopyUnlessAHiddenChatUsesIt)
{
	for (const bool hidden_reference : {false, true})
	{
		TempDir temp("uam-attachment-copy-worktree-delete");
		uam::AppState app;
		app.data_root = temp.root / "data";
		const std::string relative = ".UAM/attachments/chat/1-0-a.png";
		for (const char* root : {"repo", "repo/packages/app", "worktree"})
		{
			fs::create_directories(temp.root / root / ".UAM/attachments/chat");
			UAM_ASSERT(uam::io::WriteBinaryFile(temp.root / root / relative, "image"));
		}
		ChatSession chat;
		chat.id = "chat";
		chat.provider_id = "antigravity-cli";
		chat.execution_host_id = "local";
		chat.workspace_directory = (temp.root / "repo/packages/app").string();
		chat.workspace_source_directory = (temp.root / "repo").string();
		chat.workspace_isolation_kind = "gitWorktree";
		chat.workspace_worktree_directory = (temp.root / "worktree").string();
		chat.linked_files = {relative};
		if (hidden_reference)
		{
			ChatSession hidden;
			hidden.id = "hidden-branch";
			hidden.linked_files = {relative};
			app.excluded_provider_chats.push_back(hidden);
		}
		UAM_ASSERT(StageCliProviderContextCleanup(app, chat, {}));
		RetryCliProviderContextCleanup(app, 0.0);
		if (app.provider_context_cleanup_worker != nullptr)
		{
			app.provider_context_cleanup_worker->join();
			app.provider_context_cleanup_worker.reset();
		}
		UAM_ASSERT(fs::exists(temp.root / "repo" / relative));
		UAM_ASSERT_EQ(fs::exists(temp.root / "repo/packages/app" / relative), hidden_reference);
		UAM_ASSERT_EQ(fs::exists(temp.root / "worktree" / relative), hidden_reference);
	}
}

UAM_TEST(WorkspaceDeletionFindsTheStagingFolderOfAWorktreeChatWithoutAStoredDirectory)
{
	TempDir temp("uam-attachment-copy-folder-delete");
	uam::AppState app;
	app.data_root = temp.root / "data";
	const std::string relative = ".UAM/attachments/chat/1-0-a.png";
	const fs::path staged_root = temp.root / "repo/packages/app";
	fs::create_directories(staged_root / ".UAM/attachments/chat");
	UAM_ASSERT(uam::io::WriteBinaryFile(staged_root / relative, "image"));
	std::string folder_id;
	UAM_ASSERT(CreateFolder(app, "Workspace", staged_root.string(), &folder_id));
	ChatSession chat;
	chat.id = "chat";
	chat.provider_id = "antigravity-cli";
	chat.execution_host_id = "local";
	chat.folder_id = folder_id;
	chat.workspace_source_directory = (temp.root / "repo").string();
	chat.workspace_isolation_kind = "gitWorktree";
	chat.workspace_worktree_directory = (temp.root / "worktree").string();
	chat.linked_files = {relative};
	chat.messages.push_back(Message{MessageRole::User, "Describe this"});
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	app.chats.push_back(chat);

	UAM_ASSERT(DeleteFolderById(app, folder_id));
	RetryCliProviderContextCleanup(app, 0.0);
	UAM_ASSERT(app.provider_context_cleanup_worker != nullptr);
	app.provider_context_cleanup_worker->join();
	app.provider_context_cleanup_worker.reset();
	UAM_ASSERT(!fs::exists(staged_root / relative));
}

UAM_TEST(AttachmentCopyCleanupIntentStaysUntilTheSshHostCanBeReached)
{
	TempDir temp("uam-attachment-copy-unreachable");
	uam::AppState app;
	app.data_root = temp.root;
	ExecutionHost host;
	host.id = "ssh-host";
	host.platform = "linux"; // No alias, so the runner connection fails without any network use.
	app.settings.execution_hosts.push_back(host);
	ChatSession chat;
	chat.id = "chat";
	chat.provider_id = "antigravity-cli";
	chat.execution_host_id = host.id;
	chat.workspace_directory = "/srv/project";
	chat.linked_files = {".UAM/attachments/chat/a.png"};
	UAM_ASSERT(StageCliProviderContextCleanup(app, chat, {}));
	RetryCliProviderContextCleanup(app, 0.0);
	UAM_ASSERT(app.provider_context_cleanup_worker != nullptr);
	app.provider_context_cleanup_worker->join();
	app.provider_context_cleanup_worker.reset();
	const std::optional<ChatSession> pending = ChatRepository::LoadLocalChat(app.data_root / "runtime-context-cleanup", chat.id);
	UAM_ASSERT(pending.has_value());
	// The named copy, then the sweep of the chat's own folder that the host must also run.
	UAM_ASSERT_EQ(pending->linked_files, (std::vector<std::string>{"/srv/project/.UAM/attachments/chat/a.png",
	    nlohmann::json{{"sweep", "/srv/project/.UAM/attachments/chat"}, {"keep", nlohmann::json::array()}}.dump()}));

	ChatSession no_workspace = chat;
	no_workspace.id = "imported";
	no_workspace.imported_read_only = true;
	UAM_ASSERT(StageCliProviderContextCleanup(app, no_workspace, {}));
	UAM_ASSERT(!ChatRepository::LoadLocalChat(app.data_root / "runtime-context-cleanup", no_workspace.id).has_value());
}

UAM_TEST(RemoteAttachmentCopyCleanupIntentRecordsHostPaths)
{
	for (const auto& [platform, workspace, linked, expected, folder] : std::vector<std::array<std::string, 5>>{
	         {"linux", "/srv/project", ".UAM/attachments/chat/a.png", "/srv/project/.UAM/attachments/chat/a.png", "/srv/project/.UAM/attachments/chat"},
	         {"windows", R"(C:\proj)", R"(.UAM\attachments\chat\a.png)", R"(C:\proj\.UAM\attachments\chat\a.png)", R"(C:\proj\.UAM\attachments\chat)"}})
	{
		TempDir temp("uam-attachment-copy-remote-intent");
		uam::AppState app;
		app.data_root = temp.root;
		ExecutionHost host;
		host.id = "ssh-host";
		host.platform = platform;
		app.settings.execution_hosts.push_back(host);
		ChatSession chat;
		chat.id = "chat";
		chat.provider_id = "antigravity-cli";
		chat.execution_host_id = host.id;
		chat.workspace_directory = workspace;
		chat.linked_files = {linked};
		UAM_ASSERT(StageCliProviderContextCleanup(app, chat, {}));
		const std::optional<ChatSession> pending = ChatRepository::LoadLocalChat(app.data_root / "runtime-context-cleanup", chat.id);
		UAM_ASSERT(pending.has_value());
		UAM_ASSERT_EQ(pending->execution_host_id, host.id);
		UAM_ASSERT_EQ(pending->linked_files, (std::vector<std::string>{expected, nlohmann::json{{"sweep", folder}, {"keep", nlohmann::json::array()}}.dump()}));
	}
}

UAM_TEST(CliContextPreparationIsAsyncRejectsStaleAndCancelsWithoutJoiningUi)
{
	TempDir temp("uam-context-async");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "async-context";
	chat.provider_id = "codex-cli";
	chat.provider_handoff_context = "User: Synthetic context.";
	ExecutionHost host;
	host.id = "local";
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(), "--uam-test-codex-context-stall"};
	std::vector<std::pair<std::string, std::string>> environment;
	std::string channel;
	std::string error;
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
	UAM_ASSERT(terminal.context_preparation != nullptr);
	const std::shared_ptr<uam::CliContextPreparation> first = terminal.context_preparation;
	chat.provider_id = "claude-cli";
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.find("changed") != std::string::npos);
	UAM_ASSERT(first->cancellation.stop_requested());
	UAM_ASSERT(terminal.context_preparation == nullptr);
	app.cli_context_preparation_tasks.front().worker->join();
	UAM_ASSERT(first->finished.load());
	chat.provider_id = "codex-cli";
	error.clear();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	const std::shared_ptr<uam::CliContextPreparation> second = terminal.context_preparation;
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	const std::chrono::steady_clock::time_point close = std::chrono::steady_clock::now();
	StopCliTerminal(terminal);
	UAM_ASSERT(std::chrono::steady_clock::now() - close < std::chrono::milliseconds(500));
	UAM_ASSERT(second->cancellation.stop_requested());
	app.cli_context_preparation_tasks.back().worker->join();
	UAM_ASSERT(std::chrono::steady_clock::now() - close < std::chrono::seconds(2));
	UAM_ASSERT(!second->succeeded);
	UAM_ASSERT(!terminal.running);
	error.clear();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	chat.workspace_directory = temp.root.string();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.find("changed") != std::string::npos);
	app.cli_context_preparation_tasks.back().worker->join();
}

UAM_TEST(CliContextPreparationFailureNeverFallsBackWithoutContext)
{
	TempDir temp("uam-context-failure");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "failed-context";
	chat.provider_id = "codex-cli";
	chat.provider_handoff_context = "User: Synthetic context.";
	ExecutionHost host;
	host.id = "local";
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{(temp.root / "missing-provider").string()};
	std::vector<std::pair<std::string, std::string>> environment;
	std::string channel;
	std::string error;
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	app.cli_context_preparation_tasks.front().worker->join();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(!terminal.running);
	UAM_ASSERT(terminal.context_preparation == nullptr);
}

UAM_TEST(CodexCliProfileContextRetainsNativeInstructionsWithoutCopyingPolicy)
{
	TempDir temp("uam-codex-profile-context");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "profile-context";
	chat.provider_id = "codex-cli";
	chat.provider_handoff_context = "User: Synthetic prior history.";
	ExecutionHost host;
	host.id = "local";
	std::vector<std::string> argv{PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(), "--uam-test-codex-context-config", "-p", "synthetic"};
	std::vector<std::pair<std::string, std::string>> environment{{"UAM_TEST_EXPECT_PROFILE", "1"}};
	std::string channel;
	std::string error;
	UAM_ASSERT(PrepareCliProviderHandoff(app, chat, host, argv, environment, channel, error));
	UAM_ASSERT_EQ(argv[1], std::string("resume"));
	UAM_ASSERT_EQ(argv[argv.size() - 2], std::string("-p"));
	UAM_ASSERT_EQ(argv.back(), std::string("synthetic"));
}

UAM_TEST(ConcurrentFreshCliSessionsNeverClaimAnotherWorkspaceSession)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-cli-ownership");
	ScopedEnvVar codex_home("CODEX_HOME", temp.root.string());
	fs::create_directories(temp.root / "sessions");
	const fs::path workspace = temp.root / "workspace";
	fs::create_directories(workspace);
	const std::string first = "33333333-3333-4333-8333-333333333333";
	const std::string second = "44444444-4444-4444-8444-444444444444";
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "session_index.jsonl", nlohmann::json{{"id", first}}.dump() + "\n"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "sessions" / ("rollout-" + first + ".jsonl"), nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", first}, {"cwd", workspace.string()}}}}.dump() + "\n"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	for (const std::string id : {"fresh-first", "fresh-second"})
	{
		ChatSession chat;
		chat.id = id;
		chat.provider_id = "codex-cli";
		chat.workspace_directory = (id == "fresh-second" ? workspace / "." : workspace).string();
		app.chats.push_back(chat);
		std::unique_ptr<uam::CliTerminalState> terminal = std::make_unique<uam::CliTerminalState>();
		terminal->frontend_chat_id = id;
		terminal->attached_chat_id = id;
		terminal->running = true;
		terminal->lifecycle_state = uam::CliTerminalLifecycleState::Idle;
		app.cli_terminals.push_back(std::move(terminal));
	}
	for (int index = 0; index < 2; ++index)
	{
		UAM_ASSERT(!DiscoverCliTerminalNativeSession(app, *app.cli_terminals[index]));
		UAM_ASSERT(app.chats[index].native_session_id.empty());
		UAM_ASSERT(app.cli_terminals[index]->native_session_discovery_ambiguous);
		UAM_ASSERT(ChatHasBusyCliTerminal(app, app.chats[index].id));
		std::string error;
		UAM_ASSERT(!PrepareCliTerminalForAcpLaunch(app, app.chats[index].id, &error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT(app.cli_terminals[index]->running);
	}
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "session_index.jsonl", nlohmann::json{{"id", first}}.dump() + "\n" + nlohmann::json{{"id", second}}.dump() + "\n"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "sessions" / ("rollout-" + second + ".jsonl"), nlohmann::json{{"type", "session_meta"}, {"payload", {{"id", second}, {"cwd", workspace.string()}}}}.dump() + "\n"));
	app.cli_terminals[1]->running = false;
	std::string error;
	UAM_ASSERT(!PrepareCliTerminalForAcpLaunch(app, app.chats[0].id, &error));
	UAM_ASSERT(app.cli_terminals[0]->running);
	UAM_ASSERT(app.cli_terminals[0]->native_session_discovery_ambiguous);
	app.cli_terminals[0]->attached_session_id = first;
	app.cli_terminals[1]->attached_session_id = second;
	UAM_ASSERT(DiscoverCliTerminalNativeSession(app, *app.cli_terminals[0]));
	UAM_ASSERT(DiscoverCliTerminalNativeSession(app, *app.cli_terminals[1]));
	UAM_ASSERT_EQ(app.chats[0].native_session_id, first);
	UAM_ASSERT_EQ(app.chats[1].native_session_id, second);
	app.cli_terminals[0]->running = false;
	app.cli_terminals[1]->running = false;
#endif
}

UAM_TEST(OwnedNativeStatusQueriesBindConcurrentProcessesAndExcludeUserInput)
{
#if defined(__APPLE__)
	TempDir temp("uam-owned-status");
	for (const std::string provider_id : {std::string(uam::provider_ids::kCodexCli), std::string(uam::provider_ids::kGeminiCli)})
	{
		uam::AppState app;
		app.data_root = temp.root;
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		const std::string ids[2]{"01a0f73c-df28-7dd3-8253-64f706aeeebb", "01a0f73c-df28-7dd3-8253-64f706aeeebc"};
		for (int index = 0; index < 2; ++index)
		{
			ChatSession chat;
			chat.id = "owned-" + provider_id + std::to_string(index);
			chat.provider_id = provider_id;
			chat.workspace_directory = uam::paths::Utf8PathString(temp.root);
			app.chats.push_back(chat);
			std::unique_ptr<uam::CliTerminalState> terminal = std::make_unique<uam::CliTerminalState>();
			terminal->frontend_chat_id = chat.id;
			terminal->attached_chat_id = chat.id;
			terminal->native_identity_command = provider_id == uam::provider_ids::kCodexCli ? "/status" : "/stats session";
			terminal->native_identity_query_phase = 1;
			terminal->native_identity_requires_owned_reply = true;
			terminal->startup_time_s = uam::GetAppTimeSeconds();
			std::string error;
			UAM_ASSERT(PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(*terminal, temp.root,
			    {uam::paths::Utf8PathString(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()), "--uam-test-native-status", provider_id, ids[index]}, &error));
			terminal->running = true;
			uam::MarkCliTerminalTurnIdle(*terminal);
			app.cli_terminals.push_back(std::move(terminal));
		}
		const double deadline = uam::GetAppTimeSeconds() + 8.0;
		bool queued_input = false;
		while (uam::GetAppTimeSeconds() < deadline &&
		       (app.cli_terminals[0]->attached_session_id.empty() || app.cli_terminals[1]->attached_session_id.empty()))
		{
			for (const std::unique_ptr<uam::CliTerminalState>& terminal : app.cli_terminals)
			{
				char output[8192];
				const std::ptrdiff_t read = PlatformServicesFactory::Instance().terminal_runtime.ReadCliTerminalOutput(*terminal, output, sizeof(output));
				(void)uam::PollCliNativeIdentityQuery(app, *terminal, provider_id, read > 0 ? std::string_view(output, static_cast<std::size_t>(read)) : std::string_view(), uam::GetAppTimeSeconds());
				if (terminal.get() == app.cli_terminals[0].get() && terminal->native_identity_query_phase == 2 && !queued_input)
				{
					UAM_ASSERT(uam::WriteToCliTerminal(*terminal, "user input\r", 11));
					UAM_ASSERT_EQ(terminal->native_identity_deferred_input, std::string("user input\r"));
					queued_input = true;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		const std::string first = app.cli_terminals[0]->attached_session_id;
		const std::string second = app.cli_terminals[1]->attached_session_id;
		for (const std::unique_ptr<uam::CliTerminalState>& terminal : app.cli_terminals) uam::StopCliTerminal(*terminal, false, uam::CliTerminalStopMode::FastExit);
		UAM_ASSERT(queued_input);
		UAM_ASSERT_EQ(first, ids[0]);
		UAM_ASSERT_EQ(second, ids[1]);
		UAM_ASSERT_EQ(app.chats[0].native_session_id, ids[0]);
		UAM_ASSERT_EQ(app.chats[1].native_session_id, ids[1]);
	}
#endif
}

UAM_TEST(NativeStatusIdentityRequiresVersionAndCorrelatedPanel)
{
	const std::string id = "01a0f73c-df28-7dd3-8253-64f706aeeebb";
	UAM_ASSERT(uam::NativeSessionStatusCommand(uam::provider_ids::kCodexCli, "0.159.1").empty());
	UAM_ASSERT(uam::NativeSessionStatusCommand(uam::provider_ids::kGeminiCli, "0.38.0").empty());
	UAM_ASSERT_EQ(uam::NativeSessionStatusCommand(uam::provider_ids::kCodexCli, "0.159.3"), std::string("/status"));
	UAM_ASSERT_EQ(uam::NativeSessionStatusCommand(uam::provider_ids::kGeminiCli, "0.39.0"), std::string("/stats session"));
	UAM_ASSERT(uam::NativeStatusSessionId(uam::provider_ids::kCodexCli, "Assistant: Session: " + id).empty());
	UAM_ASSERT(uam::NativeStatusSessionId(uam::provider_ids::kGeminiCli, "Assistant: Session ID: " + id).empty());
	UAM_ASSERT_EQ(uam::NativeStatusSessionId(uam::provider_ids::kCodexCli, "OpenAI Codex\nSession: \x1b[22m" + id + "\nToken usage: 0"), id);
	UAM_ASSERT_EQ(uam::NativeStatusSessionId(uam::provider_ids::kGeminiCli, "Session Stats\nInteraction Summary\nSession ID: " + id + "\n"), id);
	UAM_ASSERT(uam::NativeStatusSessionId(uam::provider_ids::kCodexCli, "OpenAI Codex\nSession: " + id + "\nSession: 01a0f73c-df28-7dd3-8253-64f706aeeebc\nToken usage: 0").empty());
}

UAM_TEST(BlankNativeCliViewDetachPreservesTheSameOwnedProcessAcrossRepeatedViews)
{
	uam::AppState app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
	chat.native_session_id = "01a0f73c-df28-7dd3-8253-64f706aeeebb";
	app.chats.push_back(chat);
	std::unique_ptr<uam::CliTerminalState> owned = std::make_unique<uam::CliTerminalState>();
	owned->frontend_chat_id = chat.id;
	owned->attached_chat_id = chat.id;
	owned->attached_session_id = chat.native_session_id;
	owned->running = true;
	owned->ui_attached = true;
	owned->ui_attachment_id = "first-view";
	uam::CliTerminalState* identity = owned.get();
	app.cli_terminals.push_back(std::move(owned));
	for (int index = 0; index < 3; ++index)
	{
		UAM_ASSERT(uam::DetachCliTerminalUi(*identity, identity->ui_attachment_id));
		UAM_ASSERT(identity->running);
		UAM_ASSERT(app.chats.front().messages.empty());
		UAM_ASSERT_EQ(identity->attached_session_id, chat.native_session_id);
		UAM_ASSERT(&uam::EnsureCliTerminalForChat(app, app.chats.front()) == identity);
		identity->ui_attached = true;
		identity->ui_attachment_id = "next-view-" + std::to_string(index);
	}
	identity->running = false;
}

UAM_TEST(NativeIdentityQueryCancellationAndTimeoutNeverBindConversationOutput)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "native-query-timeout";
	chat.provider_id = uam::provider_ids::kCodexCli;
	app.chats.push_back(chat);
	uam::CliTerminalState terminal;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.native_identity_query_phase = 3;
	terminal.native_identity_query_time_s = 1.0;
	terminal.running = true;
	const std::string pending_input(16384, 'x');
	UAM_ASSERT(uam::WriteToCliTerminal(terminal, pending_input.data(), pending_input.size()));
	UAM_ASSERT(!uam::WriteToCliTerminal(terminal, "overflow", 8));
	UAM_ASSERT(!terminal.last_error.empty());
	UAM_ASSERT(terminal.native_identity_deferred_input.empty());
	UAM_ASSERT_EQ(terminal.native_identity_query_phase, 0);
	terminal.native_identity_query_phase = 3;
	UAM_ASSERT(!uam::PollCliNativeIdentityQuery(app, terminal, chat.provider_id, "", 12.0));
	UAM_ASSERT_EQ(terminal.native_identity_query_phase, 0);
	UAM_ASSERT(!uam::PollCliNativeIdentityQuery(app, terminal, chat.provider_id,
	    "OpenAI Codex\nSession: 01a0f73c-df28-7dd3-8253-64f706aeeebb\nToken usage: 0", 13.0));
	UAM_ASSERT(terminal.attached_session_id.empty());
	terminal.native_identity_query_phase = 3;
	terminal.native_identity_deferred_input = "cancelled user input\r";
	terminal.running = false;
	UAM_ASSERT(!uam::PollCliNativeIdentityQuery(app, terminal, chat.provider_id, "", 14.0));
	UAM_ASSERT(terminal.native_identity_deferred_input.empty());
	UAM_ASSERT(uam::IsNativeTerminalResponse("\x1b[1;1R"));
	UAM_ASSERT(uam::IsNativeTerminalResponse("\x1b]10;rgb:ffff/ffff/ffff\x1b\\"));
	UAM_ASSERT(!uam::IsNativeTerminalResponse("\x1b[1;1Ruser prompt"));
}

UAM_TEST(CodexNativeContextImportPersistsIdentityAndDoesNotReplayOnViewSwitch)
{
	TempDir temp("uam-codex-import-roundtrip");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "import-roundtrip";
	chat.provider_id = "codex-cli";
	chat.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
	chat.native_session_reset_pending = true;
	chat.provider_handoff_context = "User: Actual prior conversation.\n\nAssistant: Saved response.";
	ExecutionHost host;
	host.id = "local";
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(), "--uam-test-codex-context-config", "resume", chat.native_session_id};
	std::vector<std::pair<std::string, std::string>> environment;
	std::string channel;
	std::string error;
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	app.cli_context_preparation_tasks.front().worker->join();
	UAM_ASSERT(PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT_EQ(chat.native_session_id, std::string("11111111-2222-4333-8444-555555555555"));
	UAM_ASSERT_EQ(chat.provider_handoff_session_id, chat.native_session_id);
	UAM_ASSERT_EQ(terminal.attached_session_id, chat.native_session_id);
	UAM_ASSERT(!chat.native_session_reset_pending);
	const std::optional<ChatSession> reopened = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(reopened.has_value());
	UAM_ASSERT(!reopened->native_session_reset_pending);
	chat = *reopened;
	argv = {(temp.root / "must-not-run").string()};
	UAM_ASSERT(PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(PrepareCliProviderHandoff(app, chat, host, argv, environment, channel, error));
	UAM_ASSERT_EQ(app.cli_context_preparation_tasks.size(), std::size_t{1});
}

UAM_TEST(CodexNativeContextImportRejectsUnsupportedApiAndInvalidIdentity)
{
	TempDir temp("uam-codex-import-reject");
	const fs::path context = temp.root / "conversation.md";
	UAM_ASSERT(uam::io::WriteTextFile(context, "User: Prior conversation."));
	for (const std::string mode : {"--uam-test-codex-context-reject", "--uam-test-codex-context-invalid"})
	{
		std::vector<std::string> argv{PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(), mode};
		const std::vector<std::string> original = argv;
		std::string error;
		UAM_ASSERT(!uam::provider_native_context::ImportCodexContext(PlatformServicesFactory::Instance().process_service, argv, temp.root, {}, context, error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT_EQ(argv, original);
	}
}

UAM_TEST(CodexImportedRemoteIdentityWaitsForOwnedReplyInsteadOfSavedBlankThread)
{
	TempDir temp("uam-codex-remote-import-id");
	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
	ChatSession chat;
	chat.id = "remote-import";
	chat.provider_id = "codex-cli";
	chat.execution_host_id = "remote-fixture";
	chat.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
	chat.provider_handoff_context = "User: Prior context.";
	app.chats.push_back(chat);
	uam::CliTerminalState terminal;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.native_identity_requires_owned_reply = true;
	UAM_ASSERT(!uam::DiscoverCliTerminalNativeSession(app, terminal));
	UAM_ASSERT(terminal.native_session_discovery_ambiguous);
	UAM_ASSERT_EQ(app.chats[0].native_session_id, chat.native_session_id);
	terminal.attached_session_id = "11111111-2222-4333-8444-555555555555";
	UAM_ASSERT(uam::DiscoverCliTerminalNativeSession(app, terminal));
	UAM_ASSERT_EQ(app.chats[0].native_session_id, terminal.attached_session_id);
	UAM_ASSERT_EQ(app.chats[0].provider_handoff_session_id, terminal.attached_session_id);
}

UAM_TEST(CliViewIdentityCompletesNativeResetAfterProviderSwitch)
{
	TempDir temp("uam-cli-identity-after-switch");
	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession chat;
	chat.id = "cli-identity-after-switch";
	chat.provider_id = "gemini-cli";
	chat.workspace_directory = temp.root.string();
	chat.native_session_id = "gemini-native";
	chat.messages.push_back(Message{MessageRole::User, "Earlier."});
	app.chats.push_back(chat);
	UAM_ASSERT_EQ(uam::SwitchChatProvider(app, chat.id, "claude-cli"), uam::ChatProviderSwitchResult::Changed);
	UAM_ASSERT(app.chats.front().native_session_reset_pending);

	uam::CliTerminalState terminal;
	terminal.frontend_chat_id = chat.id;
	terminal.attached_chat_id = chat.id;
	terminal.attached_session_id = "claude-native";
	UAM_ASSERT(uam::DiscoverCliTerminalNativeSession(app, terminal));
	UAM_ASSERT_EQ(app.chats.front().native_session_id, std::string("claude-native"));
	UAM_ASSERT(!app.chats.front().native_session_reset_pending);
	const std::optional<ChatSession> reopened = ChatRepository::LoadLocalChat(temp.root, chat.id);
	UAM_ASSERT(reopened.has_value() && !reopened->native_session_reset_pending);

	// A record saved with the flag stuck heals when the same identity is seen again.
	app.chats.front().native_session_reset_pending = true;
	UAM_ASSERT(uam::DiscoverCliTerminalNativeSession(app, terminal));
	UAM_ASSERT(!app.chats.front().native_session_reset_pending);
	UAM_ASSERT(!uam::DiscoverCliTerminalNativeSession(app, terminal));
}

UAM_TEST(CodexNativeContextImportRefusesBlankAndOversizeHistoryBeforeStartingProvider)
{
	TempDir temp("uam-codex-import-bounds");
	const fs::path context = temp.root / "conversation.md";
	for (const std::string& contents : {std::string{}, std::string(4 * 1024 * 1024 + 1, 'x')})
	{
		UAM_ASSERT(uam::io::WriteTextFile(context, contents));
		std::vector<std::string> argv{(temp.root / "must-not-start").string()};
		std::string error;
		UAM_ASSERT(!uam::provider_native_context::ImportCodexContext(PlatformServicesFactory::Instance().process_service, argv, temp.root, {}, context, error));
		UAM_ASSERT(error.find("4 MiB") != std::string::npos);
	}
}

UAM_TEST(CodexUnboundExistingChatImportsHydratedConversationAndCompactionSummary)
{
	TempDir temp("uam-codex-existing-import");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "existing-import";
	chat.provider_id = "codex-cli";
	Message user;
	user.role = MessageRole::User;
	user.content = "The actual saved fruit is kumquat.";
	chat.messages.push_back(user);
	Message assistant;
	assistant.role = MessageRole::Assistant;
	assistant.content = "Recorded the saved fruit.";
	assistant.blocks.push_back({"context_compaction", "Saved conversation summary.", "", "compact-1"});
	chat.messages.push_back(assistant);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	chat = *ChatRepository::LoadLocalChat(app.data_root, chat.id, false);
	ExecutionHost host;
	host.id = "local";
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(), "--uam-test-codex-context-config"};
	std::vector<std::pair<std::string, std::string>> environment;
	std::string channel;
	std::string error;
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.empty());
	app.cli_context_preparation_tasks.front().worker->join();
	UAM_ASSERT(!chat.messages_loaded);
	UAM_ASSERT(chat.provider_handoff_context.empty());
	UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(!chat.messages_loaded);
	UAM_ASSERT_EQ(chat.provider_handoff_cli_contexts.size(), std::size_t{1});
	const std::optional<ChatSession> admitted = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(admitted.has_value());
	UAM_ASSERT_EQ(admitted->provider_handoff_cli_contexts, chat.provider_handoff_cli_contexts);
	UAM_ASSERT_EQ(admitted->messages.size(), std::size_t{2});
	app.cli_context_preparation_tasks.back().worker->join();
	UAM_ASSERT(PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(!chat.messages_loaded);
	UAM_ASSERT(chat.provider_handoff_context.find("User: The actual saved fruit is kumquat.") != std::string::npos);
	UAM_ASSERT(chat.provider_handoff_context.find("Assistant: Recorded the saved fruit.") != std::string::npos);
	UAM_ASSERT(chat.provider_handoff_context.find("Conversation summary: Saved conversation summary.") != std::string::npos);
	UAM_ASSERT_EQ(chat.provider_handoff_session_id, chat.native_session_id);
}

UAM_TEST(TerminalOutputCursorRejectsExpiredAndFutureReads)
{
	UAM_ASSERT_EQ(*uam::ReadTerminalOutputAfter("abcdef", 20, 14), std::string_view("abcdef"));
	UAM_ASSERT_EQ(*uam::ReadTerminalOutputAfter("abcdef", 20, 17), std::string_view("def"));
	UAM_ASSERT(uam::ReadTerminalOutputAfter("abcdef", 20, 20)->empty());
	UAM_ASSERT(!uam::ReadTerminalOutputAfter("abcdef", 20, 13));
	UAM_ASSERT(!uam::ReadTerminalOutputAfter("abcdef", 20, 21));
	// Independent observers can read the same bytes without consuming another view's output.
	UAM_ASSERT_EQ(*uam::ReadTerminalOutputAfter("abcdef", 20, 17), std::string_view("def"));
	const std::string bytes = "\xE2\x82\xAC\x1b[31m";
	UAM_ASSERT_EQ(*uam::ReadTerminalOutputAfter(bytes, bytes.size(), 1), std::string_view(bytes).substr(1));
}

UAM_TEST(CliIdleGraceActivityAndBusyGuards)
{
	uam::AppState app;
	uam::CliTerminalState terminal;
	terminal.running = true;
	terminal.frontend_chat_id = "owned";
	terminal.lifecycle_state = uam::CliTerminalLifecycleState::Idle;
	terminal.idle_interaction_started_time_s = 100;
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "owned", 159));
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "owned", 759));
	UAM_ASSERT(uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "owned", 760));
	terminal.idle_interaction_started_time_s = 200;
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "owned", 760));
	terminal.lifecycle_state = uam::CliTerminalLifecycleState::Unknown;
	UAM_ASSERT(!uam::IsCliTerminalEligibleForBackgroundIdleShutdown(app, terminal, "owned", 9999));
}

UAM_TEST(CodexColdHandoffAdmissionAndUnreadableHistoryStayOffCaller)
{
	TempDir temp("uam-cold-handoff-admission");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "missing-cold-history";
	chat.provider_id = "codex-cli";
	chat.messages_loaded = false;
	chat.persisted_message_count = 1;
	chat.persisted_messages_digest = "saved:1";
	ExecutionHost host;
	host.id = "local";
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{(temp.root / "must-not-start").string()};
	const std::vector<std::string> original = argv;
	std::vector<std::pair<std::string, std::string>> environment;
	std::string channel, error;
	const std::shared_ptr<uam::CliContextPreparation> previous = std::make_shared<uam::CliContextPreparation>();
	previous->chat_id = chat.id;
	uam::CliContextPreparationTask task;
	task.state = previous;
	app.cli_context_preparation_tasks.push_back(std::move(task));
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.find("stopping") != std::string::npos);
	UAM_ASSERT(terminal.context_preparation == nullptr);
	chat.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
	error.clear();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.find("stopping") != std::string::npos);
	chat.native_session_id.clear();
	previous->finished.store(true);
	error.clear();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT(terminal.context_preparation != nullptr);
	app.cli_context_preparation_tasks.back().worker->join();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.find("complete Codex conversation") != std::string::npos);
	UAM_ASSERT_EQ(argv, original);
	UAM_ASSERT(chat.provider_handoff_context.empty());
	UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
	UAM_ASSERT(!fs::exists(temp.root / "runtime-context"));
}

UAM_TEST(CodexColdHandoffCancelledOrStaleCompletionNeverPublishes)
{
	for (int change = 0; change < 5; ++change)
	{
		TempDir temp("uam-cold-handoff-stale");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "cold-stale";
		chat.provider_id = "codex-cli";
		Message message;
		message.role = MessageRole::User;
		message.content = "Saved original context.";
		chat.messages.push_back(message);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		chat = *ChatRepository::LoadLocalChat(app.data_root, chat.id, false);
		ExecutionHost host;
		host.id = "local";
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{(temp.root / "must-not-start").string()};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel, error;
		UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		const std::shared_ptr<uam::CliContextPreparation> state = terminal.context_preparation;
		app.cli_context_preparation_tasks.back().worker->join();
		UAM_ASSERT(state->succeeded);
		UAM_ASSERT(state->prepared_chat_save != nullptr);
		if (change == 0) state->cancellation.request_stop();
		if (change == 1) chat.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
		if (change == 2) ++chat.persisted_message_count;
		if (change == 3) chat.persisted_messages_digest += "changed";
		if (change == 4) chat.title = "Renamed during preparation";
		UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(state->cancellation.stop_requested());
		UAM_ASSERT(terminal.context_preparation == nullptr);
		UAM_ASSERT(chat.provider_handoff_context.empty());
		UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
		UAM_ASSERT_EQ(app.cli_context_preparation_tasks.size(), std::size_t{1});
		const ChatSession persisted = *ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(persisted.native_session_id.empty());
		UAM_ASSERT(persisted.provider_handoff_context.empty());
		UAM_ASSERT(persisted.provider_handoff_cli_contexts.empty());
		UAM_ASSERT_EQ(persisted.messages.front().content, message.content);
		UAM_ASSERT(!fs::exists(temp.root / "runtime-context"));
	}
}

UAM_TEST(CodexHandoffRejectsSameLengthWarmEditAndChangedColdStorage)
{
	for (int change = 0; change < 3; ++change)
	{
		const bool cold = change == 2;
		TempDir temp("uam-handoff-history-identity");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "history-identity";
		chat.provider_id = "codex-cli";
		chat.updated_at = "original";
		Message message;
		message.role = MessageRole::User;
		message.content = "fruit: apple";
		chat.messages.push_back(message);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		if (cold)
		{
			ChatSession replacement = chat;
			chat = *ChatRepository::LoadLocalChat(app.data_root, chat.id, false);
			replacement.updated_at = "changed";
			replacement.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
			replacement.messages.front().content = "fruit: guava";
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, replacement));
		}
		ExecutionHost host;
		host.id = "local";
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{(temp.root / "must-not-start").string()};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel, error;
		UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		app.cli_context_preparation_tasks.back().worker->join();
		if (change == 0) chat.messages.front().content = "fruit: guava";
		if (change == 1) chat.messages.front().blocks.push_back({"tool_call", "Changed tool result", "", "tool-1"});
		UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT(chat.provider_handoff_context.empty());
		UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
	}
}

UAM_TEST(CodexColdHandoffStopDiscardsHistoryAndImportedIdentityCompletion)
{
	TempDir temp("uam-cold-handoff-stop");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "cold-stop";
	chat.provider_id = "codex-cli";
	Message message;
	message.role = MessageRole::User;
	message.content = "Owned saved context.";
	chat.messages.push_back(message);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	chat = *ChatRepository::LoadLocalChat(app.data_root, chat.id, false);
	ExecutionHost host;
	host.id = "local";
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(), "--uam-test-codex-context-config"};
	std::vector<std::pair<std::string, std::string>> environment;
	std::string channel, error;
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	const std::shared_ptr<uam::CliContextPreparation> cancelled = terminal.context_preparation;
	StopCliTerminal(terminal);
	UAM_ASSERT(cancelled->cancellation.stop_requested());
	UAM_ASSERT(terminal.context_preparation == nullptr);
	app.cli_context_preparation_tasks.back().worker->join();
	UAM_ASSERT(chat.provider_handoff_context.empty());
	UAM_ASSERT(ChatRepository::LoadLocalChat(app.data_root, chat.id)->provider_handoff_cli_contexts.empty());
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	app.cli_context_preparation_tasks.back().worker->join();
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	const std::shared_ptr<uam::CliContextPreparation> importing = terminal.context_preparation;
	UAM_ASSERT(importing != nullptr);
	app.cli_context_preparation_tasks.back().worker->join();
	UAM_ASSERT(importing->succeeded);
	// A newly resolved native session must win over an older successful import.
	chat.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
	UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(importing->cancellation.stop_requested());
	UAM_ASSERT_EQ(chat.native_session_id, std::string("aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"));
	UAM_ASSERT(chat.provider_handoff_session_id.empty());
	UAM_ASSERT(terminal.attached_session_id.empty());
	UAM_ASSERT(channel.empty());
	const ChatSession persisted = *ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(persisted.native_session_id.empty());
	UAM_ASSERT_EQ(persisted.messages.front().content, message.content);
	UAM_ASSERT_EQ(persisted.provider_handoff_cli_contexts, chat.provider_handoff_cli_contexts);
	UAM_ASSERT_EQ(persisted.provider_handoff_cli_contexts.size(), std::size_t{1});
}

UAM_TEST(CodexColdHandoffBlankHistoryPreservesFastPathAndConfiguration)
{
	for (int variant = 0; variant < 4; ++variant)
	{
		const bool configured = (variant % 2) != 0;
		TempDir temp("uam-cold-handoff-blank");
		uam::AppState app;
		app.data_root = temp.root;
		app.settings.central_provider_configuration.enabled = configured;
		ChatSession chat;
		chat.id = "cold-blank";
		chat.provider_id = "codex-cli";
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		chat = *ChatRepository::LoadLocalChat(app.data_root, chat.id, false);
		ExecutionHost host;
		host.id = "local";
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{(temp.root / "must-not-start").string()};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel, error;
		UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		app.cli_context_preparation_tasks.back().worker->join();
		if (variant >= 2)
		{
			ChatSession replacement = *ChatRepository::LoadLocalChat(app.data_root, chat.id);
			Message message;
			message.role = MessageRole::User;
			message.content = "A newer saved conversation must not be discarded.";
			replacement.messages.push_back(message);
			replacement.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, replacement));
			UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
			UAM_ASSERT(error.find("changed") != std::string::npos);
			UAM_ASSERT_EQ(app.cli_context_preparation_tasks.size(), std::size_t{1});
			UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(app.data_root, chat.id)->messages.front().content, message.content);
			continue;
		}
		if (configured)
		{
			UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
			UAM_ASSERT(error.empty());
			app.cli_context_preparation_tasks.back().worker->join();
		}
		UAM_ASSERT(PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(error.empty());
		UAM_ASSERT(chat.provider_handoff_context.empty());
		UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
		UAM_ASSERT(!chat.messages_loaded);
	}
}

UAM_TEST(CodexColdHandoffRejectsStorageReplacementAfterWorkerCompletion)
{
	for (const bool imported : {false, true})
	{
		TempDir temp("uam-cold-handoff-storage-race");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "storage-race";
		chat.provider_id = "codex-cli";
		Message message;
		message.role = MessageRole::User;
		message.content = "fruit: apple";
		chat.messages.push_back(message);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		chat = *ChatRepository::LoadLocalChat(app.data_root, chat.id, false);
		ExecutionHost host;
		host.id = "local";
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(), "--uam-test-codex-context-config"};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel, error;
		UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		app.cli_context_preparation_tasks.back().worker->join();
		if (imported)
		{
			UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
			app.cli_context_preparation_tasks.back().worker->join();
		}
		const std::shared_ptr<uam::CliContextPreparation> state = terminal.context_preparation;
		UAM_ASSERT(state->succeeded);
		ChatSession replacement = *ChatRepository::LoadLocalChat(app.data_root, chat.id);
		replacement.messages.front().content = "fruit: guava";
		replacement.native_session_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, replacement));
		UAM_ASSERT(ChatRepository::ChatStorageRevision(app.data_root, chat.id) != state->storage_revision);
		UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT(terminal.attached_session_id.empty());
		const ChatSession persisted = *ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT_EQ(persisted.messages.front().content, replacement.messages.front().content);
		UAM_ASSERT_EQ(persisted.native_session_id, replacement.native_session_id);
		UAM_ASSERT_EQ(persisted.provider_handoff_cli_contexts, replacement.provider_handoff_cli_contexts);
		UAM_ASSERT_EQ(persisted.provider_handoff_context, replacement.provider_handoff_context);
		if (!imported) UAM_ASSERT(!fs::exists(temp.root / "runtime-context"));
	}
}

UAM_TEST(CodexHandoffWarmEditRacingCompletionNeverPublishes)
{
	for (int attempt = 0; attempt < 16; ++attempt)
	{
		TempDir temp("uam-handoff-completion-race");
		uam::AppState app;
		app.data_root = temp.root;
		ChatSession chat;
		chat.id = "warm-race";
		chat.provider_id = "codex-cli";
		Message message;
		message.role = MessageRole::User;
		message.content = std::string(65536, 'a');
		chat.messages.push_back(message);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		ExecutionHost host;
		host.id = "local";
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{(temp.root / "must-not-start").string()};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel, error;
		UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		// Edit omitted text without changing count, timestamp or handoff-budget text.
		chat.messages.front().content.front() = 'b';
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (error.empty() && std::chrono::steady_clock::now() < deadline)
		{
			UAM_ASSERT(!PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
			std::this_thread::yield();
		}
		UAM_ASSERT(error.find("changed") != std::string::npos);
		app.cli_context_preparation_tasks.back().worker->join();
		UAM_ASSERT(chat.provider_handoff_context.empty());
		UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
		const ChatSession saved = *ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT_EQ(saved.messages.front().content, message.content);
		UAM_ASSERT(saved.provider_handoff_context.empty());
		UAM_ASSERT(!fs::exists(temp.root / "runtime-context"));
	}
}

UAM_TEST(NativeHistoryDigestTracksEarlierCorrectionsAndToolThoughtUpdates)
{
	ChatSession chat;
	chat.id = "native-history-corrections";
	chat.messages.push_back({MessageRole::User, "original", "now"});
	chat.messages.push_back({MessageRole::Assistant, "answer", "now"});
	ToolCall tool;
	tool.id = "tool";
	tool.result_text = "first";
	chat.messages.back().tool_calls.push_back(tool);
	const std::string original = uam::NativeHistorySnapshotDigest({chat});
	ChatSession changed = chat;
	changed.messages.front().content = "modified";
	UAM_ASSERT(uam::NativeHistorySnapshotDigest({changed}) != original);
	changed = chat;
	changed.messages.back().thoughts = "new thoughts";
	UAM_ASSERT(uam::NativeHistorySnapshotDigest({changed}) != original);
	changed = chat;
	changed.messages.back().tool_calls.front().result_text = "later";
	UAM_ASSERT(uam::NativeHistorySnapshotDigest({changed}) != original);
}

UAM_TEST(CliStoppedTerminalRetainsItsLaunchIdentityForFinalOutput)
{
	uam::CliTerminalState terminal;
	terminal.startup_time_s = 12.5;
	uam::StopCliTerminal(terminal);
	UAM_ASSERT(!terminal.running);
	UAM_ASSERT_EQ(terminal.startup_time_s, 12.5);
}

UAM_TEST(StatePushPublishesChangedCliLaunchDespiteSelectedSummaryThrottle)
{
	uam::AppState app;
	ChatSession chat;
	chat.id = "launch-patch";
	app.chats.push_back(chat);
	app.selected_chat_index = 0;
	std::unique_ptr<uam::CliTerminalState> terminal = std::make_unique<uam::CliTerminalState>();
	terminal->terminal_id = "term-reused";
	terminal->frontend_chat_id = chat.id;
	terminal->running = true;
	terminal->startup_time_s = 1.0;
	app.cli_terminals.push_back(std::move(terminal));
	uam::PushStateUpdate(nullptr, app);
	app.chats.front().title = "updated";
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	app.cli_terminals.front()->startup_time_s = 2.0;
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT(!uam::HasDeferredStatePush());
}

UAM_TEST(TerminalSharedSetupOverridePreparesWithGlobalDisabled)
{
	for (const bool enabled : {false, true})
	{
		TempDir temp("uam-terminal-shared-override");
		uam::AppState app;
		app.data_root = temp.root;
		app.settings.central_provider_configuration.enabled = false;
		app.settings.central_provider_configuration.instructions = "PRIVATE_SHARED_OVERRIDE_MARKER";
		app.settings.central_provider_configuration.mcp_overrides.push_back({"codex-cli", "local", "shared-setup", enabled});
		ChatSession chat;
		chat.id = "shared-override";
		chat.provider_id = "codex-cli";
		chat.messages_loaded = true;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		ExecutionHost host;
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{(temp.root / "must-not-start").string()};
		std::vector<std::pair<std::string, std::string>> environment;
		std::string channel, error;
		const bool prepared = PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error);
		UAM_ASSERT_EQ(prepared, !enabled);
		UAM_ASSERT(error.empty());
		if (!enabled)
		{
			UAM_ASSERT(terminal.context_preparation == nullptr);
			UAM_ASSERT(app.cli_context_preparation_tasks.empty());
			UAM_ASSERT(!fs::exists(temp.root / "runtime" / "provider-setup"));
			continue;
		}
		UAM_ASSERT(terminal.context_preparation != nullptr);
		const std::shared_ptr<uam::CliContextPreparation> state = terminal.context_preparation;
		app.cli_context_preparation_tasks.back().worker->join();
		UAM_ASSERT(state->succeeded);
		UAM_ASSERT_EQ(ReadFile(state->provider_configuration_directory / "AGENTS.md").find("PRIVATE_SHARED_OVERRIDE_MARKER") != std::string::npos, true);
		UAM_ASSERT(PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(error.empty());
		UAM_ASSERT(channel.empty());
	}
}
