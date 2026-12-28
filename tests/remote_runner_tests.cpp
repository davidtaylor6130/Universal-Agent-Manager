#include "common/usage/antigravity_accounting.h"
#include "common/config/execution_host_config.h"
#include "remote/remote_workspace_terminal.h"
#include "remote/runner_startup.h"
#include "app/chat_lifecycle_service.h"
#include "app/memory_service.h"
#include "app/provider_configuration_service.h"
#include "app/execution_routing_integration.h"
#include "test_harness.h"
#include "bootstrap_metadata/windows_command_assertions.h"
#include "runner_bootstrap_probe_cases.h"
#include "common/utils/base64.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/hash_utils.h"
#include "common/platform/platform_incremental_sha256.h"
#include "common/usage/usage_collector.h"
#include "app/uam_control_service.h"
#include "common/provider/provider_runtime.h"
#include "common/provider/provider_setup.h"
#include "common/provider/provider_native_context.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "app/agent_run_ledger.h"
#include "app/agent_run_scheduler.h"
#include "common/runtime/acp/claude_quota_continuation.h"
#include "common/runtime/acp/acp_control_capability_retention.h"
#include "common/utils/time_utils.h"
#include "common/runtime/acp/acp_model_json.h"
#include "common/runtime/structured_framing.h"
#include "common/chat/acp_prompt_recovery.h"
#include "common/chat/attachment_payload.h"
#include "common/chat/staged_attachment_discard.h"
#include "remote/last_stderr_line.h"
#include "remote/runner_service_posix.h"
#include "injected_acp_input.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

#if defined(__APPLE__)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#if defined(_WIN32)
#include "remote/runner_service_windows.h"
#include <fcntl.h>
#include <io.h>
#include <sddl.h>
#endif

using namespace uam_test;

namespace
{
	constexpr std::string_view kProcessControlToken = "test-process-control-token";
	const std::string kBootstrapSourceFingerprint(64, 'b');

	// A deterministic test settings owner acknowledges the acquired nonce/identity.
	uam::remote::BootstrapResult ExecuteTestBootstrapPlan(const uam::remote::BootstrapPlan& plan, std::stop_token stop = {})
	{
		auto acquired = uam::remote::AcquireBootstrapPlan(plan, stop);
		if (!acquired.ok) return acquired;
		const auto identity = uam::remote::BootstrapInstallIdentity(plan, acquired);
		return uam::remote::ExecuteBootstrapPlan(plan, std::move(acquired), plan.nonce, identity, stop);
	}

	bool WriteBootstrapManifest(const fs::path& runner)
	{
		return uam::io::WriteTextFile(runner.parent_path() / "uam-runner.manifest.json",
		    nlohmann::json{{"sourceFingerprint", kBootstrapSourceFingerprint},
		        {"protocolVersion", uam::remote::kRunnerProtocolVersion}}.dump());
	}
}

// One provider child for the proxy cases, so macOS and Windows run the same program.
std::optional<int> RunProxyProviderFixture(int argc, char** argv)
{
	if (argc < 3 || std::string_view(argv[1]) != "--uam-test-proxy-provider") return std::nullopt;
#if defined(_WIN32)
	(void)_setmode(_fileno(stdin), _O_BINARY);
	(void)_setmode(_fileno(stdout), _O_BINARY);
#endif
	const std::string_view mode = argv[2];
	if (mode == "exit") return std::atoi(argv[3]);
	if (mode == "print")
	{
		for (int index = 3; index < argc; ++index)
		{
			std::fputs(argv[index], stdout);
			std::fputc('\n', stdout);
		}
		return 0;
	}
	if (mode == "mark")
	{
		std::ofstream marker(argv[3], std::ios::binary | std::ios::app);
		marker << 'x';
		marker.close();
		if (argc == 4) return 0;
		while (std::fgetc(stdin) != EOF) {}
		std::fputs(argv[4], stdout);
		return 0;
	}
	if (mode == "cat")
	{
		for (int character = std::fgetc(stdin); character != EOF; character = std::fgetc(stdin))
		{
			std::fputc(character, stdout);
			std::fflush(stdout);
		}
		return 0;
	}
	if (mode == "line-sizes")
	{
		std::size_t size = 0;
		for (int character = std::fgetc(stdin); character != EOF; character = std::fgetc(stdin))
		{
			if (character != '\n') { ++size; continue; }
			std::fputs(("size:" + std::to_string(std::exchange(size, 0)) + "\n").c_str(), stdout);
			std::fflush(stdout);
		}
		return 0;
	}
	if (mode == "echo-lines")
	{
		std::string line;
		for (int character = std::fgetc(stdin); character != EOF; character = std::fgetc(stdin))
		{
			if (character != '\n')
			{
				line.push_back(static_cast<char>(character));
				continue;
			}
			std::fputs(argv[3], stdout);
			std::fputs(line.c_str(), stdout);
			std::fputc('\n', stdout);
			std::fflush(stdout);
			line.clear();
		}
		if (argc > 4) std::this_thread::sleep_for(std::chrono::seconds(std::atoi(argv[4])));
		return 0;
	}
	return 64;
}

// A stand-in bridge for RunnerClient waits, so the same cases run on macOS and Windows.
// --uam-test-bridge <launch log> <stderr text, - for none> <behaviour>[,<behaviour>...]: launch N uses behaviour N and the last repeats.
std::optional<int> RunBridgeFixture(int argc, char** argv)
{
	if (argc != 5 || std::string_view(argv[1]) != "--uam-test-bridge") return std::nullopt;
#if defined(_WIN32)
	(void)_setmode(_fileno(stdin), _O_BINARY);
	(void)_setmode(_fileno(stdout), _O_BINARY);
#endif
	// One file per event: appends to a shared file from several processes are not atomic on Windows.
	const fs::path prefix = uam::paths::PathFromUtf8(argv[2]);
	const auto log = [&](const char* event)
	{
		const auto now = std::chrono::system_clock::now().time_since_epoch().count();
		std::ofstream(prefix.string() + "." + std::to_string(now) + "." + std::to_string(std::random_device{}()) + "." + event) << event;
	};
	log("s");
	std::size_t launch = 0;
	for (const fs::directory_entry& entry : fs::directory_iterator(prefix.parent_path()))
		launch += entry.path().filename().string().starts_with(prefix.filename().string() + ".") && entry.path().extension() == ".s" ? 1 : 0;
	std::vector<std::string> behaviours;
	for (std::string_view rest = argv[4]; !rest.empty();)
	{
		const std::size_t comma = rest.find(',');
		behaviours.emplace_back(rest.substr(0, comma));
		rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
	}
	const std::string behaviour = behaviours[std::min(std::max<std::size_t>(launch, 1), behaviours.size()) - 1];
	if (std::string text = argv[3]; text != "-")
	{
		// '|' stands for a line break and '^' for a control byte, which argv cannot carry portably.
		std::ranges::replace(text, '|', '\n');
		std::ranges::replace(text, '^', '\001');
		std::fputs((text + "\n").c_str(), stderr);
	}
	if (behaviour == "flood") std::fputs(std::string(400000, 'x').c_str(), stderr);
	std::fflush(stderr);
	if (behaviour == "exit") return 255;
	if (behaviour == "silent")
	{
		std::this_thread::sleep_for(std::chrono::seconds(30));
		return 0;
	}
	uam::remote::RunnerState state;
	nlohmann::json request;
	uam_test::UseBinaryFrameStdio();
	while (uam::remote::ReadFrame(std::cin, request) == uam::remote::FrameReadResult::Ok)
	{
		const std::string type = request.value("type", "");
		nlohmann::json response = {{"id", request["id"]}, {"ok", true}, {"result", nlohmann::json::object()}};
		const auto refuse = [&](const char* code, const char* message)
		{
			response = {{"id", request["id"]}, {"ok", false}, {"error", {{"code", code}, {"message", message}}}};
		};
		if (type == "hello")
		{
			if (behaviour == "slowhello") std::this_thread::sleep_for(std::chrono::milliseconds(300));
			log("e");
			response = uam::remote::HandleRunnerRequest(request, "development", &state);
		}
		else if (behaviour == "stall")
		{
			std::this_thread::sleep_for(std::chrono::seconds(30));
			return 0;
		}
		else if (behaviour == "slowread" && (type.starts_with("provider.history.") || type == "usage.accounting"))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(600));
			refuse("history_unavailable", "The slow read finished.");
		}
		else if (behaviour == "dropstart" && type == "process.start") return 0;
		else if (behaviour == "rejectstart" && type == "process.start") refuse("invalid_request", "The working directory does not exist.");
		else if (behaviour == "rejectstart" && type.starts_with("process.")) refuse("session_not_found", "The remote process does not exist.");
		else if (behaviour == "finish" && type == "process.start") response["result"]["inputSequence"] = std::uint64_t{0};
		else if (behaviour == "finish" && type == "process.poll")
			response["result"] = {{"running", false}, {"exitCode", 0}, {"stdoutBase64", uam::base64::Encode("done\n")}, {"stderrBase64", ""},
			    {"stdoutCursor", std::uint64_t{5}}, {"stderrCursor", std::uint64_t{0}}};
		else if (behaviour == "finish" && type == "process.ack") std::this_thread::sleep_for(std::chrono::milliseconds(1500));
		if (!uam::remote::WriteFrame(std::cout, response)) return 5;
		std::cout.flush();
	}
	return 0;
}

std::optional<int> RunRemoteCodexSetupFixture(int argc, char** argv)
{
	if (const std::optional<int> result = RunBridgeFixture(argc, argv)) return result;
	// Dispatched from here so a new proxy fixture needs no change to the shared test main.
	if (const std::optional<int> result = RunProxyProviderFixture(argc, argv)) return result;
	if (argc < 2 || std::string_view(argv[1]) != "--uam-test-codex-setup") return std::nullopt;
	std::string line;
	while (std::getline(std::cin, line)) std::cout << line << std::endl;
	return 0;
}

std::optional<int> RunRemoteEmptyArgumentsFixture(int argc, char** argv)
{
	if (argc < 2 || std::string_view(argv[1]) != "--uam-test-empty-arguments") return std::nullopt;
	nlohmann::json arguments = nlohmann::json::array();
	for (int index = 2; index < argc; ++index) arguments.push_back(argv[index]);
	std::cout << arguments.dump();
	return 0;
}

std::optional<int> RunRemoteOpenCodeCreateFixture(int argc, char** argv)
{
	if (argc != 2 || std::string_view(argv[1]) != "--uam-test-remote-opencode-create") return std::nullopt;
	const std::string log_path = uam::env::GetNonEmptyString("UAM_TEST_CREATE_LOG").value_or("");
	const std::string mode = uam::env::GetNonEmptyString("UAM_TEST_CREATE_MODE").value_or("");
	uam::remote::RunnerState state;
	std::string output;
	std::uint64_t stdout_cursor = 0;
	std::uint64_t input_sequence = 0;
	int command_poll_count = 0;
	nlohmann::json request;
	uam_test::UseBinaryFrameStdio();
	while (uam::remote::ReadFrame(std::cin, request) == uam::remote::FrameReadResult::Ok)
	{
		{
			std::ofstream log(log_path, std::ios::app);
			log << request.dump() << '\n';
		}
		const std::string type = request.value("type", "");
		if (mode == "handshake-offline" && type == "hello") return 0;
		nlohmann::json result = nlohmann::json::object();
		if (mode == "command-lost-start" && type == "process.start") return 0;
		if (mode == "teardown-lost-reply" && type == "process.closeInput") return 0;
		if (mode == "startup-write-exited" && type == "process.poll")
		{
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!fs::exists(log_path + ".input-sent") && std::chrono::steady_clock::now() < deadline)
				std::this_thread::yield();
			const std::string startup_error = "fixture Codex startup: invalid provider configuration\n";
			result = {{"running", false}, {"exitCode", 23}, {"stdoutBase64", ""},
			          {"stderrBase64", uam::base64::Encode(startup_error)},
			          {"stdoutCursor", std::uint64_t{0}}, {"stderrCursor", startup_error.size()}};
		}
		else if (mode == "command-lost-start" && type == "process.poll")
		{
			++command_poll_count;
			result = {{"running", command_poll_count == 1}, {"exitCode", 7},
			          {"stdoutBase64", uam::base64::Encode(command_poll_count == 1 ? "first\n" : "last\n")},
			          {"stderrBase64", uam::base64::Encode(command_poll_count == 1 ? "warning\n" : "")},
			          {"stdoutCursor", std::uint64_t(command_poll_count == 1 ? 6 : 11)},
			          {"stderrCursor", std::uint64_t{8}}};
		}
		else if (mode == "usage-snapshot" && type == "usage.accounting")
		{
			const std::string wire = uam::env::GetNonEmptyString("UAM_TEST_USAGE_SNAPSHOT").value_or("{}");
			const std::size_t offset = request.value("offset", std::size_t{0});
			const std::string_view chunk = std::string_view(wire).substr(std::min(offset, wire.size()), 512 * 1024);
			result = {{"dataBase64", uam::base64::Encode(chunk)}, {"offset", offset}, {"totalBytes", wire.size()},
			    {"fingerprint", uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(wire))}};
		}
		else if ((mode == "native-result-shape" && type == "opencode.native") ||
		         (mode == "generic-result-shape" && type == "process.poll"))
		{
			if (request.value("sessionId", "") != "typed-native-session" || request.value("controlToken", "") != "typed-native-control") return 8;
			const auto path = uam::env::GetNonEmptyString("UAM_TEST_NATIVE_RESULT_PATH");
			if (!path) return 7;
			result = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(*path)));
		}
		else if (type == "process.write")
		{
			std::string decoded;
			if (!uam::base64::Decode(request.value("dataBase64", ""), decoded)) return 2;
			const nlohmann::json rpc = nlohmann::json::parse(decoded);
			input_sequence = request.value("inputSequence", std::uint64_t{0});
			if (rpc.value("method", "") == "initialize")
				output = R"({"jsonrpc":"2.0","id":999,"error":{"message":"unrelated"}})" "\n"
				         R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1}})" "\n";
			else if (rpc.value("method", "") == "session/new")
			{
				if (rpc["params"]["cwd"] != R"(C:\Work\Project)" || rpc["params"]["mcpServers"] != nlohmann::json::array()) return 3;
				if (!uam::io::WriteTextFile(log_path + ".session-new", "accepted")) return 6;
				if (mode == "error") output = R"({"jsonrpc":"2.0","id":2,"error":{"message":"creation refused"}})" "\n";
				else if (mode == "invalid") output = R"({"jsonrpc":"2.0","id":2,"result":{"sessionId":"../invalid"}})" "\n";
				else if (mode == "cancel") output.clear();
				else output = R"({"jsonrpc":"2.0","id":2,"result":{"sessionId":"ses_remotecreated"}})" "\n";
			}
			else return 4;
			result["inputSequence"] = input_sequence;
		}
		else if (type == "process.poll")
		{
			stdout_cursor += output.size();
			result = {{"running", true}, {"stdoutBase64", uam::base64::Encode(output)},
			          {"stderrBase64", ""}, {"stdoutCursor", stdout_cursor},
			          {"stderrCursor", std::uint64_t{0}}, {"inputSequence", input_sequence}};
			output.clear();
		}
		const bool teardown_error = mode == "teardown-error" &&
		    (type == "process.closeInput" || type == "process.stop" || type == "process.remove");
		nlohmann::json response = teardown_error
		    ? nlohmann::json{{"id", request["id"]}, {"ok", false}, {"error", {{"message", "fixture teardown rejected"}}}}
		    : type == "hello"
		    ? uam::remote::HandleRunnerRequest(request, "development", &state)
		    : nlohmann::json{{"id", request["id"]}, {"ok", true}, {"result", result}};
		if (mode == "native-result-missing" && type == "opencode.native") response.erase("result");
		if (type == "configuration.prepare") response["result"]["missing"] = nlohmann::json::array();
		if (mode == "old-gemini-options" && type == "hello") response["capabilities"].erase("geminiThinkingConfiguration");
		if (mode == "old-host-instructions" && type == "hello") response["capabilities"].erase("hostInstructionsOnlyConfiguration");
		if (mode == "old-claude-options" && type == "hello") response["capabilities"].erase("claudeTerminalFastConfiguration");
		if (mode == "old-context-capability" && type == "hello") response["capabilities"].erase("providerNativeContext");
		if (mode == "handshake-version" && type == "hello") response["runnerVersion"] = "incompatible";
		if (mode == "handshake-protocol" && type == "hello") response["protocolVersion"] = 99;
		if (mode == "startup-write-exited" && type == "process.write")
			response = {{"id", request["id"]}, {"ok", false},
			            {"error", {{"code", "process_exited"}, {"message", "The remote process has exited."}}}};
		if (!uam::remote::WriteFrame(std::cout, response)) return 5;
		std::cout.flush();
	}
	return 0;
}

UAM_TEST(RemoteRunnerConnectionAttemptsIgnoreCachedHealthButRejectInvalidConfiguration)
{
	ExecutionHost host{"lab", "Lab", "ssh", "lab", "error", "development", "linux", "x86_64", "", "runner", uam::remote::kRunnerProtocolVersion};
	for (const std::string status : {"ready", "error", "offline"})
	{
		host.runner_status = status;
		UAM_ASSERT(uam::remote::CanAttemptRunnerConnection(host));
	}
	const ExecutionHost installed = host;
	for (int change = 0; change < 10; ++change)
	{
		host = installed;
		switch (change)
		{
		case 0: host.runner_status = "uninstalled"; break;
		case 1: host.runner_status = "installing"; break;
		case 2: host.runner_status = "disabled"; break;
		case 3: host.runner_version.clear(); break;
		case 4: host.runner_protocol_version = 0; break;
		case 5: host.runner_protocol_version = uam::remote::kRunnerProtocolVersion + 1; break;
		case 6: host.ssh_alias = "-foreign"; break;
		case 7: host.runner_directory = "../foreign"; break;
		case 8: host.transport = "foreign"; break;
		case 9: host.platform = "foreign"; break;
		}
		UAM_ASSERT(!uam::remote::CanAttemptRunnerConnection(host));
	}
}

UAM_TEST(RemoteRunnerCachedErrorsStillRequireACompatibleLiveHandshake)
{
	TempDir temp("uam-cached-health-handshake");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	for (const std::string status : {"ready", "error", "offline"})
	for (const std::string mode : {"healthy", "handshake-offline", "handshake-version", "handshake-protocol"})
	{
		ExecutionHost host{"lab", "Lab", "ssh", "lab", status, "development", "linux", "x86_64", "", "runner", uam::remote::kRunnerProtocolVersion};
		UAM_ASSERT(uam::remote::CanAttemptRunnerConnection(host));
		const fs::path log = temp.root / (status + "-" + mode + ".jsonl");
		ScopedEnvVar log_env("UAM_TEST_CREATE_LOG", log.string());
		ScopedEnvVar mode_env("UAM_TEST_CREATE_MODE", mode);
		uam::remote::RunnerClient client(service,
		    {service.ResolveCurrentExecutablePath().string(), "--uam-test-remote-opencode-create"}, host.runner_version, host.runner_protocol_version);
		std::string error;
		UAM_ASSERT_EQ(client.Connect(&error), mode == "healthy");
		UAM_ASSERT_EQ(client.IsConnected(), mode == "healthy");
		client.Disconnect();
		std::istringstream requests(ReadFile(log));
		std::string line;
		int hellos = 0;
		while (std::getline(requests, line))
		{
			UAM_ASSERT_EQ(nlohmann::json::parse(line).at("type").get<std::string>(), "hello");
			++hellos;
		}
		UAM_ASSERT_EQ(hellos, 1);
	}
}

UAM_TEST(RemoteCliVersionRecheckCanRecoverAnInstalledHelperWithCachedErrors)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-cached-health-cli-check");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh", "#!/bin/sh\nexec \"$UAM_TEST_RUNNER\" bridge-direct\n"));
	// Keep this private fixture's executable path independent of the machine's login profile.
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "sh", "#!/bin/sh\nexec /bin/sh -c \"$2\"\n"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "codex", "#!/bin/sh\nprintf 'checked\\n' >> \"$UAM_TEST_CLI_CHECK_LOG\"\nprintf 'codex-cli 0.162.1\\n'\n"));
	for (const char* executable : {"ssh", "sh", "codex"})
		fs::permissions(temp.root / executable, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	ScopedEnvVar path("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
	ScopedEnvVar test_runner("UAM_TEST_RUNNER", runner.string());
	ScopedEnvVar check_log("UAM_TEST_CLI_CHECK_LOG", (temp.root / "checks.txt").string());
	for (const std::string status : {"error", "offline"})
	{
		uam::AppState app;
		app.data_root = temp.root / status;
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		ExecutionHost host{"lab", "Lab", "ssh", "lab", status,
		    std::string(uam::constants::kAppVersion).substr(1), "macos", "arm64", "", "runner", uam::remote::kRunnerProtocolVersion};
		app.settings.execution_hosts = {host};
		std::string error;
		ProviderCliCompatibilityService compatibility;
		UAM_ASSERT(compatibility.StartProviderVersionCheck(app, uam::provider_ids::kCodexCli, true, host.id, &error));
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (app.runtime_cli_version_check_task.running && std::chrono::steady_clock::now() < deadline)
		{
			compatibility.Poll(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(!app.runtime_cli_version_check_task.running);
		const auto& version = app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey(uam::provider_ids::kCodexCli, host.id));
		UAM_ASSERT_EQ(version.installed_version, "0.162.1");
		UAM_ASSERT(version.check_error.empty());
		UAM_ASSERT_EQ(app.settings.execution_hosts.front().runner_status, "ready");
	}
	UAM_ASSERT_EQ(ReadFile(temp.root / "checks.txt"), "checked\nchecked\n");
#endif
}

UAM_TEST(RemoteCommandRecoversLostStartWithoutReplayingAndPreservesOutputAndExit)
{
	TempDir temp("uam-remote-command");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path log = temp.root / "requests.jsonl";
	ScopedEnvVar log_env("UAM_TEST_CREATE_LOG", log.string());
	ScopedEnvVar mode_env("UAM_TEST_CREATE_MODE", "command-lost-start");
	uam::remote::RunnerClient client(service,
	    {service.ResolveCurrentExecutablePath().string(), "--uam-test-remote-opencode-create"});
	const ProcessExecutionResult result = client.ExecuteCommand(
	    "cli-update-fixture", uam::paths::PathFromUtf8(R"(C:\Work\Project)"), {"fixture"}, 5000);
	client.Disconnect();
	UAM_ASSERT(!result.ok && result.exit_code == 7 && result.error.empty());
	UAM_ASSERT_EQ(result.output, std::string("first\nwarning\nlast\n"));
	std::ifstream stream(log);
	std::string line, token;
	int starts = 0, polls = 0, acknowledgements = 0, removes = 0, closes = 0;
	while (std::getline(stream, line))
	{
		const nlohmann::json request = nlohmann::json::parse(line);
		const std::string type = request.value("type", "");
		if (type == "hello") continue;
		if (type == "process.start")
		{
			++starts;
			token = request.at("controlToken").get<std::string>();
			UAM_ASSERT(!request.at("attachIfExists").get<bool>());
			UAM_ASSERT_EQ(request.at("transientLeaseMs").get<int>(), 60000);
		}
		UAM_ASSERT_EQ(request.at("sessionId").get<std::string>(), std::string("cli-update-fixture"));
		UAM_ASSERT_EQ(request.at("controlToken").get<std::string>(), token);
		polls += type == "process.poll";
		acknowledgements += type == "process.ack";
		removes += type == "process.remove";
		closes += type == "process.closeInput";
	}
	UAM_ASSERT_EQ(starts, 1);
	UAM_ASSERT_EQ(polls, 2);
	UAM_ASSERT_EQ(acknowledgements, 2);
	UAM_ASSERT_EQ(removes, 1);
	UAM_ASSERT_EQ(closes, 1);
	std::stop_source canceled;
	canceled.request_stop();
	UAM_ASSERT(client.ExecuteCommand("never-started", temp.root, {"fixture"}, 5000,
	    canceled.get_token()).canceled);
}

UAM_TEST(RemoteOpenCodeCreationUsesCorrelatedHandshakeAndCleansUp)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_OPENCODE_CLI
	TempDir temp("uam-remote-opencode-create");
	const fs::path ssh = temp.root / "ssh";
	UAM_ASSERT(uam::io::WriteTextFile(ssh, "#!/bin/sh\nexec \"$UAM_TEST_CREATE_EXECUTABLE\" --uam-test-remote-opencode-create\n"));
	fs::permissions(ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
	ScopedEnvVar executable("UAM_TEST_CREATE_EXECUTABLE", PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string());
	ExecutionHost host;
	host.id = "remote-create";
	host.transport = "ssh";
	host.ssh_alias = "fixture";
	host.platform = "windows";
	host.runner_status = "ready";
	host.runner_version = "development";
	host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
	for (const std::string mode : {"success", "invalid", "error", "cancel", "teardown-error", "teardown-lost-reply"})
	{
		const fs::path log = temp.root / (mode + ".jsonl");
		ScopedEnvVar log_env("UAM_TEST_CREATE_LOG", log.string());
		ScopedEnvVar mode_env("UAM_TEST_CREATE_MODE", mode);
		std::stop_source stop;
		std::jthread cancel;
		if (mode == "cancel") cancel = std::jthread([&](std::stop_token token)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!token.stop_requested() && std::chrono::steady_clock::now() < deadline)
			{
				if (fs::exists(log.string() + ".session-new")) break;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			stop.request_stop();
		});
		std::string error;
		const ProviderProfile profile = ProviderProfileStore::DefaultOpenCodeProfile();
		const std::string id = ProviderRuntimeRegistry::Resolve(profile).CreateNativeSession(
		    profile, fs::path(R"(C:\Work\Project)"), stop.get_token(), &error, &host);
		cancel.request_stop();
		if (cancel.joinable()) cancel.join();
		const bool expected_success = mode == "success" || mode == "teardown-error" || mode == "teardown-lost-reply";
		if (expected_success && id != "ses_remotecreated") throw std::runtime_error("Remote creation fixture failed: " + error);
		if (!expected_success) UAM_ASSERT(id.empty() && !error.empty());
		if (mode == "error") UAM_ASSERT(error.find("creation refused") != std::string::npos);
		if (mode == "cancel") UAM_ASSERT(error.find("canceled") != std::string::npos);
		std::ifstream stream(log);
		std::string line, process_id, control_token;
		bool stopped = false, removed = false, input_closed = false;
		int session_new_count = 0;
		while (std::getline(stream, line))
		{
			const nlohmann::json request = nlohmann::json::parse(line);
			const std::string type = request.value("type", "");
			if (type == "hello") continue;
			if (type == "process.start")
			{
				process_id = request.at("sessionId").get<std::string>();
				control_token = request.at("controlToken").get<std::string>();
				UAM_ASSERT(!process_id.empty() && !control_token.empty());
				UAM_ASSERT_EQ(request.at("cwd").get<std::string>(), std::string(R"(C:\Work\Project)"));
				UAM_ASSERT_EQ(request.at("transientLeaseMs").get<int>(), 60000);
			}
			UAM_ASSERT_EQ(request.at("sessionId").get<std::string>(), process_id);
			UAM_ASSERT_EQ(request.at("controlToken").get<std::string>(), control_token);
			if (type == "process.write")
			{
				std::string decoded;
				UAM_ASSERT(uam::base64::Decode(request.at("dataBase64").get<std::string>(), decoded));
				if (nlohmann::json::parse(decoded).value("method", "") == "session/new") ++session_new_count;
			}
			input_closed = input_closed || type == "process.closeInput";
			stopped = stopped || type == "process.stop";
			removed = removed || type == "process.remove";
		}
		UAM_ASSERT(stopped && removed);
		UAM_ASSERT_EQ(session_new_count, 1);
		if (expected_success) UAM_ASSERT(input_closed);
	}
#endif
}

std::optional<int> RunRemoteMcpLostAckFixture(int argc, char** argv)
{
#if !defined(_WIN32)
	const std::optional<std::string> log_path = uam::env::GetNonEmptyString("UAM_TEST_MCP_LOST_ACK_LOG");
	const std::optional<std::string> idle_poll_log = uam::env::GetNonEmptyString("UAM_TEST_MCP_IDLE_POLL_LOG");
	if ((!log_path && !idle_poll_log) || argc < 2) return std::nullopt;
	if (std::string_view(argv[1]) == "--uam-test-mcp-lost-ack")
		return uam::remote::RunRemoteMcpShim("lost-ack", fs::path("unused.sock"));
	if (std::string_view(argv[1]) != "bridge") return std::nullopt;
	uam::remote::RunnerState state;
	nlohmann::json request;
	uam_test::UseBinaryFrameStdio();
	while (uam::remote::ReadFrame(std::cin, request) == uam::remote::FrameReadResult::Ok)
	{
		const std::string type = request.value("type", "");
		if (idle_poll_log && type == "channel.poll")
		{
			std::ofstream log(*idle_poll_log, std::ios::app);
			log << "poll\n";
		}
		if (log_path && type == "channel.write")
		{
			std::ofstream log(*log_path, std::ios::app);
			log << request.at("writeSequence").get<std::uint64_t>() << '\n';
			// Accept the bytes, then lose every response, including the same-sequence retry.
			return 0;
		}
		const nlohmann::json response = type == "hello"
		    ? uam::remote::HandleRunnerRequest(request, "development", &state)
		    : idle_poll_log && type == "channel.poll"
		    ? nlohmann::json{{"id", request["id"]}, {"ok", true},
		        {"result", {{"dataBase64", ""}, {"cursor", 0}}}}
		    : nlohmann::json{{"id", request["id"]}, {"ok", true},
		        {"result", {{"remoteToDesktopWriteSequence", log_path && fs::exists(*log_path) ? 1 : 0}}}};
		if (!uam::remote::WriteFrame(std::cout, response)) return 1;
		std::cout.flush();
	}
	return 0;
#else
	(void)argc;
	(void)argv;
	return std::nullopt;
#endif
}

UAM_TEST(RemoteMcpShimBoundsIdleChannelPolling)
{
#if !defined(_WIN32)
	TempDir temp("uam-mcp-idle-poll");
	const fs::path log = temp.root / "polls.txt";
	ScopedEnvVar idle_log("UAM_TEST_MCP_IDLE_POLL_LOG", log.string());
	auto& service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields shim;
	std::string error;
	UAM_ASSERT(service.StartStdioProcess(
	    shim, temp.root,
	    {service.ResolveCurrentExecutablePath().string(), "--uam-test-mcp-lost-ack"},
	    &error));
	const auto startup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (ReadFile(log).empty() && std::chrono::steady_clock::now() < startup_deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	const bool polling_started = !ReadFile(log).empty();
	// The polling budget starts after the child process and its bridge are ready.
	std::this_thread::sleep_for(std::chrono::milliseconds(250));
	service.StopStdioProcess(shim, true);
	const std::string polls = ReadFile(log);
	UAM_ASSERT(polling_started);
	UAM_ASSERT(std::count(polls.begin(), polls.end(), '\n') <= 10);
#endif
}

UAM_TEST(RemoteMcpShimDoesNotReplayAcceptedInputAfterLostAcknowledgements)
{
#if !defined(_WIN32)
	TempDir temp("uam-mcp-lost-ack");
	const fs::path log = temp.root / "writes.txt";
	auto& service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields shim;
	std::string error;
	UAM_ASSERT(service.StartStdioProcess(shim, temp.root,
	    {service.ResolveCurrentExecutablePath().string(), "--uam-test-mcp-lost-ack"}, &error,
	    {{"UAM_TEST_MCP_LOST_ACK_LOG", log.string()}}));
	struct ProcessGuard
	{
		uam::platform::StdioProcessPlatformFields& process;
		~ProcessGuard() { PlatformServicesFactory::Instance().process_service.StopStdioProcess(process, true); }
	} guard{shim};
	const std::string input = "{\"id\":1,\"method\":\"tools/call\"}\n";
	UAM_ASSERT(service.WriteToStdioProcess(shim, input.data(), input.size(), &error));
	int exit_code = -1;
	bool exited = false;
	for (int attempt = 0; attempt < 300 && !exited; ++attempt)
	{
		exited = service.PollStdioProcessExited(shim, &exit_code);
		if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(exited);
	UAM_ASSERT_EQ(exit_code, 70);
	UAM_ASSERT_EQ(ReadFile(log), std::string("1\n1\n"));
#endif
}

UAM_TEST(RemoteRunnerClientRejectsMalformedHandshakeFieldsWithoutThrowing)
{
#if !defined(_WIN32)
	TempDir temp("uam-runner-malformed-response");
	const std::vector<nlohmann::json> malformed = {
	    {{"id", 12}, {"ok", true}},
	    {{"id", "1"}, {"ok", "yes"}},
	    {{"id", "1"}, {"ok", false}, {"error", {{"message", nlohmann::json::array()}}}},
	    {{"id", "1"}, {"ok", true}, {"nonce", 12}}
	};
	for (const auto& response : malformed)
	{
		std::ostringstream wire;
		std::string error;
		UAM_ASSERT(uam::remote::WriteFrame(wire, response, &error));
		const fs::path reply = temp.root / "response.bin";
		UAM_ASSERT(uam::io::WriteTextFile(reply, wire.str()));
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
		    {"/bin/sh", "-c", "/bin/cat \"$1\"; /bin/sleep 5", "uam-malformed-bridge", reply.string()});
		UAM_ASSERT(!client.Connect(&error));
		UAM_ASSERT(!error.empty());
	}
#endif
}

UAM_TEST(RemoteRunnerClientRejectsMalformedResultsBeforeUpdatingSessionState)
{
#if !defined(_WIN32)
	const std::vector<std::pair<std::string, nlohmann::json>> cases = {
	    {"poll", nullptr},
	    {"poll", {{"running", "yes"}}},
	    {"poll", {{"stdoutBase64", 12}}},
	    {"poll", {{"stderrBase64", nlohmann::json::array()}}},
	    {"poll", {{"stdoutCursor", -1}}},
	    {"poll", {{"stderrCursor", 1.5}}},
	    {"poll", {{"stdoutBase64", "eA=="}, {"stdoutCursor", 0}}},
	    {"poll", {{"stdoutBase64", "eA=="}}},
	    {"poll", {{"exitCode", 4294967296ULL}}},
	    {"poll", {{"running", false}, {"stdoutBase64", "eA=="}, {"stderrBase64", "!"}}},
	    {"start", {{"inputSequence", "bad"}}},
	    {"write", {{"inputSequence", -1}}},
	    {"open", {{"remoteToDesktopCursor", 9}, {"desktopToRemoteCursor", "bad"}}},
	    {"channel", {{"dataBase64", "eA=="}, {"cursor", -1}}},
	    {"channel", {{"dataBase64", "!"}}}
	};
	const std::string executable = PlatformServicesFactory::Instance().process_service
	    .ResolveCurrentExecutablePath().string();
	for (const auto& [operation, result] : cases)
	{
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
		    {executable, "--uam-test-runner-result", result.dump()});
		std::string error;
		UAM_ASSERT(client.Connect(&error));
		client.SetProcessControlToken("session", "token");
		if (operation == "poll")
		{
			uam::remote::ProcessPollResult polled;
			polled.running = true;
			polled.standard_output = "retained";
			polled.stdout_cursor = 7;
			UAM_ASSERT(!client.PollProcess("session", polled, &error));
			UAM_ASSERT(polled.running);
			UAM_ASSERT_EQ(polled.standard_output, std::string("retained"));
			UAM_ASSERT_EQ(polled.stdout_cursor, std::uintmax_t{7});
		}
		else if (operation == "start")
			UAM_ASSERT(!client.StartProcess("session", fs::current_path(), {"unused"}, {}, &error));
		else if (operation == "write")
			UAM_ASSERT(!client.WriteProcess("session", "input", &error));
		else if (operation == "open")
			UAM_ASSERT(!client.OpenChannel("channel", &error));
		else
		{
			std::string bytes = "retained";
			std::uintmax_t cursor = 7;
			UAM_ASSERT(!client.PollChannel("channel", "remoteToDesktop", bytes, &error, &cursor));
			UAM_ASSERT_EQ(bytes, std::string("retained"));
			UAM_ASSERT_EQ(cursor, std::uintmax_t{7});
		}
		UAM_ASSERT(!error.empty());
	}
#endif
}

UAM_TEST(RemoteNativeHistoryCancellationInterruptsStalledPollAndCleansUp)
{
#if !defined(_WIN32)
	TempDir temp("uam-remote-history-cancel");
	const fs::path log = temp.root / "requests.txt";
	const fs::path ssh = temp.root / "ssh";
	const std::string executable = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string();
	UAM_ASSERT(uam::io::WriteTextFile(ssh, "#!/bin/sh\nexec " + ShellQuoteForTest(executable) +
	    " --uam-test-runner-result '{}' " + ShellQuoteForTest(log.string()) + "\n"));
	fs::permissions(ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	ScopedEnvVar path("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
	ExecutionHost host;
	host.id = "history-lab";
	host.ssh_alias = "history-lab";
	host.transport = "ssh";
	host.platform = "windows";
	host.runner_status = "ready";
	host.runner_version = "test";
	host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
	ChatSession chat;
	chat.id = "history-cancel";
	chat.execution_host_id = host.id;
	chat.workspace_directory = "C:\\workspace";
	for (const bool codex : {true, false})
	{
		fs::remove(log);
		chat.native_session_id = codex ? "33333333-3333-4333-8333-333333333333" : "ses_cancel";
		std::stop_source stop;
		std::jthread cancel([&](std::stop_token done)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!done.stop_requested() && std::chrono::steady_clock::now() < deadline)
			{
				if (uam::io::ReadTextFile(log).find("process.poll ") != std::string::npos)
				{
					stop.request_stop();
					return;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		});
		const auto started = std::chrono::steady_clock::now();
		const std::string error = codex
		    ? ChatHistorySyncService().LoadRemoteCodexTranscript(host, chat, stop.get_token()).error
		    : ChatHistorySyncService().LoadRemoteOpenCodeTranscript(host, chat, ProviderProfileStore::DefaultOpenCodeProfile(), stop.get_token()).error;
		const auto elapsed = std::chrono::steady_clock::now() - started;
		cancel.request_stop();
		cancel.join();
		UAM_ASSERT(stop.stop_requested());
		UAM_ASSERT(elapsed < std::chrono::seconds(3));
		UAM_ASSERT(error.find("canceled") != std::string::npos);
		const std::string requests = uam::io::ReadTextFile(log);
		UAM_ASSERT(requests.find("process.stop ") != std::string::npos);
		UAM_ASSERT(requests.find("process.remove ") != std::string::npos);
		fs::remove(log);
		if (codex) (void)ChatHistorySyncService().LoadRemoteCodexTranscript(host, chat, stop.get_token());
		else (void)ChatHistorySyncService().LoadRemoteOpenCodeTranscript(host, chat, ProviderProfileStore::DefaultOpenCodeProfile(), stop.get_token());
		UAM_ASSERT(!fs::exists(log));
	}
#endif
}

UAM_TEST(RemoteRunnerProtocolIsBoundedVersionedAndComputerUseFree)
{
	const nlohmann::json hello = {
	    {"id", "request-1"}, {"type", "hello"},
	    {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "nonce-1"}};
	std::stringstream wire;
	std::string error;
	UAM_ASSERT(uam::remote::WriteFrame(wire, hello, &error));
	nlohmann::json decoded;
	UAM_ASSERT_EQ(uam::remote::ReadFrame(wire, decoded, &error),
	              uam::remote::FrameReadResult::Ok);
	UAM_ASSERT_EQ(decoded, hello);

	const nlohmann::json response = uam::remote::HandleRunnerRequest(decoded, "test-version");
	UAM_ASSERT(response.value("ok", false));
	UAM_ASSERT_EQ(response.value("nonce", ""), std::string("nonce-1"));
	UAM_ASSERT_EQ(response.value("runnerVersion", ""), std::string("test-version"));
	UAM_ASSERT(!response["capabilities"].value("computerUse", true));
	UAM_ASSERT(!response["capabilities"].value("directoryBrowsing", true));
	UAM_ASSERT(!response["capabilities"].value("fileCopy", true));
	UAM_ASSERT(!response["capabilities"].value("processExecution", true));
	UAM_ASSERT(!response["capabilities"].value("processOutputAcknowledgement", true));

	const nlohmann::json mismatch = uam::remote::HandleRunnerRequest(
	    {{"id", "request-2"}, {"type", "hello"}, {"protocolVersion", 99},
	     {"nonce", "nonce-2"}},
	    "test-version");
	UAM_ASSERT(!mismatch.value("ok", true));
	UAM_ASSERT_EQ(mismatch["error"].value("code", ""), std::string("protocol_mismatch"));

	std::string oversized_header("\x00\x10\x00\x01", 4);
	std::stringstream oversized(oversized_header);
	UAM_ASSERT_EQ(uam::remote::ReadFrame(oversized, decoded, &error),
	              uam::remote::FrameReadResult::Error);
	UAM_ASSERT(error.find("size") != std::string::npos);

	std::stringstream truncated(std::string("\x00\x00\x00\x05{}", 6));
	UAM_ASSERT_EQ(uam::remote::ReadFrame(truncated, decoded, &error),
	              uam::remote::FrameReadResult::Error);
	UAM_ASSERT(error.find("truncated") != std::string::npos);
}

UAM_TEST(RemoteRunnerEndpointsCanSelectTheLegacyProtocolForReconnect)
{
	UAM_ASSERT_EQ(uam::remote::RunnerEndpointName("4.9.0-alpha-2", 2),
	              std::string("uam"));
	const std::vector<std::string> argv = uam::remote::SshBridgeArgv(
	    "test-host", "linux", "4.9.0-alpha-2", {}, 2);
	UAM_ASSERT(!argv.empty());
	UAM_ASSERT(argv.back().find("/uam.sock") != std::string::npos);
	// Protocol 2 has no output ACK/source-exit handshake. Its final poll bytes must
	// be written before the proxy removes the exited process, even when a modern
	// GUI supplied a non-empty delivery token while recovering an old chat.
	UAM_ASSERT(!uam::remote::UsesDurableRemoteOutputHandshake(2, "delivery-token"));
	UAM_ASSERT(uam::remote::UsesDurableRemoteOutputHandshake(3, "delivery-token"));
}

UAM_TEST(RemoteRunnerListsOnlyBoundedDirectChildDirectories)
{
	TempDir temp("uam-runner-directory-list");
	for (int index = 0; index < 205; ++index)
		fs::create_directory(temp.root / ("folder-" + std::to_string(1000 + index)));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "not-a-directory.txt", "ignored"));

	uam::remote::RunnerState state;
	const nlohmann::json hello = uam::remote::HandleRunnerRequest(
	    {{"id", "hello-list"}, {"type", "hello"},
	     {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "list"}},
	    "test-version", &state);
	UAM_ASSERT(hello["capabilities"].value("directoryBrowsing", false));
	UAM_ASSERT(hello["capabilities"].value("fileCopy", false));
	const std::filesystem::path home = uam::env::GetUserHomePath().value_or(std::filesystem::path{});
	UAM_ASSERT(home.is_absolute());
	const nlohmann::json listed_home = uam::remote::HandleRunnerRequest(
	    {{"id", "list-home"}, {"type", "directory.list"}, {"path", ""}},
	    "test-version", &state);
	UAM_ASSERT(listed_home.value("ok", false));
	UAM_ASSERT_EQ(listed_home["result"].value("directory", ""),
	              uam::paths::Utf8PathString(home.lexically_normal()));

	const nlohmann::json listed = uam::remote::HandleRunnerRequest(
	    {{"id", "list-1"}, {"type", "directory.list"}, {"path", temp.root.string()}},
	    "test-version", &state);
	UAM_ASSERT(listed.value("ok", false));
	UAM_ASSERT_EQ(listed["result"].value("directory", ""), temp.root.string());
	UAM_ASSERT_EQ(listed["result"]["directories"].size(), static_cast<std::size_t>(200));
	UAM_ASSERT(listed["result"].value("truncated", false));
	std::string previous;
	for (const nlohmann::json& entry : listed["result"]["directories"])
	{
		const std::string name = entry.value("name", "");
		UAM_ASSERT(name.starts_with("folder-"));
		UAM_ASSERT(previous.empty() || previous < name);
		previous = name;
	}

	const nlohmann::json relative = uam::remote::HandleRunnerRequest(
	    {{"id", "list-2"}, {"type", "directory.list"}, {"path", "relative"}},
	    "test-version", &state);
	UAM_ASSERT(!relative.value("ok", true));
	UAM_ASSERT_EQ(relative["error"].value("code", ""), std::string("invalid_request"));

	const nlohmann::json file = uam::remote::HandleRunnerRequest(
	    {{"id", "list-3"}, {"type", "directory.list"},
	     {"path", (temp.root / "not-a-directory.txt").string()}},
	    "test-version", &state);
	UAM_ASSERT(!file.value("ok", true));
	UAM_ASSERT_EQ(file["error"].value("code", ""), std::string("not_directory"));
}

UAM_TEST(RemoteRunnerAnswersARequestItCannotHandleOrSendWithAnError)
{
	const nlohmann::json request = {{"id", "bad-answer"}, {"type", "directory.list"}};
	const auto answer = [&request](const std::function<nlohmann::json()>& handle)
	{
		std::string body;
		const nlohmann::json response = uam::remote::AnswerRunnerRequest(request, handle, body);
		UAM_ASSERT(!body.empty() && body.size() <= uam::remote::kMaxRunnerFrameBytes);
		UAM_ASSERT_EQ(nlohmann::json::parse(body), response); // What is sent is what the caller sees as sent.
		UAM_ASSERT_EQ(response["id"], request["id"]);
		return response;
	};
	const nlohmann::json good = {{"id", "bad-answer"}, {"ok", true}, {"result", {{"name", "caf\xC3\xA9"}}}};
	UAM_ASSERT_EQ(answer([&good] { return good; }), good);

	for (const nlohmann::json& refused : {
	         answer([]() -> nlohmann::json { throw std::runtime_error("caf\xE9"); }),
	         answer([]() -> nlohmann::json { throw 1; }),
	         answer([]() -> nlohmann::json { return {{"id", "bad-answer"}, {"ok", true}, {"result", "caf\xE9"}}; }),
	         answer([]() -> nlohmann::json { return {{"id", "bad-answer"}, {"ok", true}, {"result", std::string(uam::remote::kMaxRunnerFrameBytes, 'x')}}; })})
	{
		UAM_ASSERT(!refused.value("ok", true));
		UAM_ASSERT(!refused["error"].value("message", "").empty());
	}
	// A refusal keeps its own code and reason: clients act on the code, and the reason names what to look at.
	const nlohmann::json reason = answer([]() -> nlohmann::json
	{ return {{"id", "bad-answer"}, {"ok", false}, {"error", {{"code", "start_failed"}, {"message", "Cannot open caf\xE9."}}}}; });
	UAM_ASSERT_EQ(reason["error"].value("code", ""), std::string("start_failed"));
	UAM_ASSERT_EQ(reason["error"].value("message", ""), std::string("Cannot open caf\xEF\xBF\xBD."));

	std::ostringstream wire;
	std::string error;
	UAM_ASSERT(!uam::remote::WriteFrame(wire, {{"name", "caf\xE9"}}, &error));
	UAM_ASSERT(wire.str().empty() && !error.empty());
	UAM_ASSERT_EQ(uam::remote::RunnerRequestType({{"type", 5}}), std::string());
	UAM_ASSERT_EQ(uam::remote::RunnerRequestType(request), std::string("directory.list"));
}

UAM_TEST(RemoteRunnerKeepsListingsWhenOneNameOrMemoryIsNotText)
{
	TempDir temp("uam-runner-unreadable-text");
	uam::remote::RunnerState state;
	const std::string workspace = uam::paths::Utf8PathString(fs::canonical(temp.root));
	const auto request = [&](const char* type, const char* field)
	{
		std::string body;
		const nlohmann::json message = {{"id", type}, {"type", type}, {field, workspace}};
		return uam::remote::AnswerRunnerRequest(message, [&] { return uam::remote::HandleRunnerRequest(message, "test-version", &state); }, body);
	};
	const std::string category = uam::memory::SupportedCategories().front();
	const fs::path memories = temp.root / ".UAM" / category;
	fs::create_directories(memories);
	const auto entry = [&category](const std::string& title, const std::string& memory)
	{ return "# " + title + "\n\nCategory: " + category + "\n\n## Memory\n\n" + memory + "\n"; };
	UAM_ASSERT(uam::io::WriteTextFile(memories / "readable.md", entry("Caf\xE9 order", "One caf\xE9 to go")));
#if defined(_WIN32)
	const fs::path unreadable(L"caf\xD800");
#else
	const fs::path unreadable("caf\xE9");
#endif
	UAM_ASSERT(!uam::paths::ValidUtf8PathString(unreadable));
	std::error_code refused;
	const bool created = fs::create_directory(temp.root / unreadable, refused);
#if !defined(__APPLE__)
	UAM_ASSERT(created); // Windows and Linux file systems accept a name that is not text; macOS refuses to create one.
#endif
	if (created)
	{
		fs::path unreadable_memory = memories / unreadable;
		unreadable_memory += ".md";
		std::ofstream(unreadable_memory, std::ios::binary) << entry("Unreadable name", "Hidden");
		UAM_ASSERT(fs::exists(unreadable_memory));
	}
	fs::create_directory(temp.root / "alpha");

	const nlohmann::json directories = request("directory.list", "path");
	UAM_ASSERT(directories.value("ok", false));
	std::vector<std::string> names;
	for (const nlohmann::json& directory : directories["result"]["directories"]) names.push_back(directory.value("name", ""));
	UAM_ASSERT_EQ(names, (std::vector<std::string>{".UAM", "alpha"}));

	const nlohmann::json listed = request("memory.list", "workspace");
	UAM_ASSERT(listed.value("ok", false));
	UAM_ASSERT_EQ(listed["result"]["entries"].size(), std::size_t{1});
	UAM_ASSERT_EQ(listed["result"]["entries"][0].value("id", ""), category + "/readable.md");
	UAM_ASSERT_EQ(listed["result"]["entries"][0].value("title", ""), std::string("Caf\xEF\xBF\xBD order"));
	UAM_ASSERT_EQ(listed["result"]["entries"][0].value("preview", ""), std::string("One caf\xEF\xBF\xBD to go"));

	const nlohmann::json recalled = request("context.memory", "workspace");
	UAM_ASSERT(recalled.value("ok", false));
	UAM_ASSERT(recalled["result"].value("text", "").find("One caf\xEF\xBF\xBD to go") != std::string::npos);
	UAM_ASSERT(recalled["result"].value("text", "").find("Hidden") == std::string::npos);
}

UAM_TEST(RemoteDirectoryAttachmentAcceptsOnlyTheRequestedHelperDirectory)
{
	TempDir temp("uam-runner-directory-attachment");
	fs::create_directory(temp.root / "alpha");
	uam::remote::RunnerState state;
	(void)uam::remote::HandleRunnerRequest(
	    {{"id", "hello-attach"}, {"type", "hello"},
	     {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "attach"}},
	    "test-version", &state);
#if defined(_WIN32)
	const std::string platform = "windows";
#else
	const std::string platform = "linux";
#endif
	const std::string root = uam::paths::Utf8PathString(temp.root);
	// A trailing separator names the same directory; the helper reports it without one, with a distinct parent.
	const std::string requested = uam::paths::Utf8PathString(temp.root / "alpha") + "/";
	const nlohmann::json listed = uam::remote::HandleRunnerRequest(
	    {{"id", "list-trailing"}, {"type", "directory.list"}, {"path", requested}}, "test-version", &state);
	UAM_ASSERT(listed.value("ok", false));
	const std::string reported = listed["result"].value("directory", "");
	UAM_ASSERT_EQ(reported, uam::paths::Utf8PathString(temp.root / "alpha"));
	UAM_ASSERT_EQ(listed["result"].value("parentDirectory", ""), root);
	UAM_ASSERT(uam::execution_hosts::RemoteDirectoryMatchesRequest(platform, requested, reported));
	UAM_ASSERT(uam::execution_hosts::RemoteDirectoryMatchesRequest(platform, requested + ".", reported));

	// A helper that answers with a relative or a different folder is refused, so no attachment is recorded.
	UAM_ASSERT(!uam::execution_hosts::RemoteDirectoryMatchesRequest(platform, requested, "alpha"));
	UAM_ASSERT(!uam::execution_hosts::RemoteDirectoryMatchesRequest(platform, requested, ""));
	UAM_ASSERT(!uam::execution_hosts::RemoteDirectoryMatchesRequest(platform, requested, root));
	UAM_ASSERT(!uam::execution_hosts::RemoteDirectoryMatchesRequest("linux", "/srv/x", "/srv/other"));
	UAM_ASSERT(uam::execution_hosts::RemoteDirectoryMatchesRequest("linux", "/srv/x/./y/..", "/srv/x"));
	UAM_ASSERT(uam::execution_hosts::RemoteDirectoryMatchesRequest("windows", "C:/Work/x", "c:\\work\\X\\"));
	UAM_ASSERT(!uam::execution_hosts::RemoteDirectoryMatchesRequest("windows", "C:/Work/x", "D:\\Work\\x"));
	UAM_ASSERT_EQ(uam::execution_hosts::LexicalRemotePath("windows", "\\\\srv\\share\\a\\.."), std::string("//srv/share"));
}

UAM_TEST(RemoteRunnerExecutesOnlyValidatedTypedProcessRequests)
{
	uam::remote::RunnerState state;
	const nlohmann::json invalid = uam::remote::HandleRunnerRequest(
	    {{"id", "bad-1"}, {"type", "process.start"}, {"sessionId", "bad session"},
	     {"cwd", fs::temp_directory_path().string()}, {"argv", nlohmann::json::array({"printf"})}},
	    "test-version", &state);
	UAM_ASSERT(!invalid.value("ok", true));
	UAM_ASSERT_EQ(invalid["error"].value("code", ""), std::string("invalid_request"));

#if defined(__APPLE__)
	const std::vector<std::string> arguments = {"/usr/bin/printf", "remote-ok"};
#elif defined(_WIN32)
	const std::vector<std::string> arguments = {"cmd.exe", "/d", "/s", "/c", "<nul set /p =remote-ok"};
#endif

	const nlohmann::json started = uam::remote::HandleRunnerRequest(
	    {{"id", "start-1"}, {"type", "process.start"}, {"sessionId", "session-1"},
	     {"controlToken", kProcessControlToken},
	     {"cwd", fs::temp_directory_path().string()}, {"argv", arguments}},
	    "test-version", &state);
	UAM_ASSERT(started.value("ok", false));

	std::string output;
	bool exited = false;
	for (int attempt = 0; attempt < 100 && !exited; ++attempt)
	{
		const nlohmann::json polled = uam::remote::HandleRunnerRequest(
		    {{"id", "poll-1"}, {"type", "process.poll"}, {"sessionId", "session-1"},
		     {"controlToken", kProcessControlToken}},
		    "test-version", &state);
		UAM_ASSERT(polled.value("ok", false));
		std::string chunk;
		UAM_ASSERT(uam::base64::Decode(polled["result"].value("stdoutBase64", ""), chunk));
		output += chunk;
		exited = !polled["result"].value("running", true);
		if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(exited);
	UAM_ASSERT_EQ(output, std::string("remote-ok"));

	const nlohmann::json removed = uam::remote::HandleRunnerRequest(
	    {{"id", "remove-1"}, {"type", "process.remove"}, {"sessionId", "session-1"},
	     {"controlToken", kProcessControlToken}},
	    "test-version", &state);
	UAM_ASSERT(removed.value("ok", false));
}

UAM_TEST(WindowsRemoteRunnerStartsWhenTemporaryDirectoryIsUnavailable)
{
#if defined(_WIN32)
	TempDir workspace("uam-runner-spool-location");
	TempDir temporary("uam-runner-temporary-location");
	ScopedEnvVar tmp("TMP", temporary.root.string());
	ScopedEnvVar temp("TEMP", temporary.root.string());
	uam::remote::RunnerState state;
	std::error_code remove_error;
	fs::remove_all(temporary.root, remove_error);
	UAM_ASSERT(!remove_error);
	const nlohmann::json started = uam::remote::HandleRunnerRequest(
	    {{"id", "start-no-temp"}, {"type", "process.start"},
	     {"sessionId", "no-temp"}, {"controlToken", kProcessControlToken},
	     {"cwd", workspace.root.string()},
	     {"argv", nlohmann::json::array({"cmd.exe", "/d", "/s", "/c", "exit /b 0"})}},
	    "test-version", &state);
	UAM_ASSERT(started.value("ok", false));
	bool exited = false;
	for (int attempt = 0; attempt < 100 && !exited; ++attempt)
	{
		const nlohmann::json polled = uam::remote::HandleRunnerRequest(
		    {{"id", "poll-no-temp"}, {"type", "process.poll"},
		     {"sessionId", "no-temp"}, {"controlToken", kProcessControlToken}},
		    "test-version", &state);
		UAM_ASSERT(polled.value("ok", false));
		exited = !polled["result"].value("running", true);
		if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(exited);
	const nlohmann::json removed = uam::remote::HandleRunnerRequest(
	    {{"id", "remove-no-temp"}, {"type", "process.remove"},
	     {"sessionId", "no-temp"}, {"controlToken", kProcessControlToken}},
	    "test-version", &state);
	UAM_ASSERT(removed.value("ok", false));
#endif
}

UAM_TEST(RemoteProxyErrorLinesStayWholeWhenTwoThreadsWriteThem)
{
	std::ostringstream written;
	struct Restore
	{
		std::streambuf* previous;
		~Restore() { std::cerr.rdbuf(previous); }
	} restore{std::cerr.rdbuf(written.rdbuf())};
	constexpr int kLines = 2000;
	std::string last;
	std::string unfinished;
	{
		uam::remote::LastStderrLine line;
		const auto write = [](std::string_view name)
		{
			for (int index = 0; index < kLines; ++index)
				std::cerr << name << " line " << index << " ends " << name << '\n';
		};
		std::thread relay(write, "relay");
		write("proxy");
		relay.join();

		// An unfinished line shows on a flush, as provider output must; another thread then starts on its own line.
		std::cerr << "half" << std::flush;
		unfinished = written.str().substr(written.str().rfind('\n') + 1);
		std::thread([] { std::cerr << "relay " << "stopped" << '\n'; }).join();
		last = line.Line();
		std::cerr << " done" << '\n';
		UAM_ASSERT_EQ(line.Line(), "half done");
		std::cerr << "no end";
	}
	UAM_ASSERT_EQ(unfinished, "half");
	UAM_ASSERT_EQ(last, "relay stopped");
	UAM_ASSERT(written.str().ends_with("\nhalf\nrelay stopped\n done\nno end"));
	std::map<std::string, int> next;
	std::istringstream lines(written.str());
	std::string text;
	for (int index = 0; index < 2 * kLines; ++index)
	{
		UAM_ASSERT(static_cast<bool>(std::getline(lines, text)));
		const std::string name = text.substr(0, text.find(' '));
		UAM_ASSERT(name == "relay" || name == "proxy");
		UAM_ASSERT_EQ(text, name + " line " + std::to_string(next[name]++) + " ends " + name);
	}
}

UAM_TEST(RemoteRunnerReplaysPolledOutputUntilItIsAcknowledged)
{
#if defined(__APPLE__)
	uam::remote::RunnerState state;
	const nlohmann::json started = uam::remote::HandleRunnerRequest(
	    {{"id", "start-ack"}, {"type", "process.start"}, {"sessionId", "session-ack"},
	     {"controlToken", kProcessControlToken},
	     {"cwd", fs::temp_directory_path().string()},
	     {"argv", nlohmann::json::array({"/usr/bin/printf", "ack-once"})}},
	    "test-version", &state);
	UAM_ASSERT(started.value("ok", false));

	nlohmann::json first;
	std::string first_output;
	for (int attempt = 0; attempt < 100 && first_output.empty(); ++attempt)
	{
		first = uam::remote::HandleRunnerRequest(
		    {{"id", "poll-ack-1"}, {"type", "process.poll"},
		     {"sessionId", "session-ack"}, {"controlToken", kProcessControlToken},
		     {"acknowledgedOutput", true}},
		    "test-version", &state);
		UAM_ASSERT(first.value("ok", false));
		UAM_ASSERT(uam::base64::Decode(first["result"].value("stdoutBase64", ""), first_output));
		if (first_output.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT_EQ(first_output, std::string("ack-once"));

	const nlohmann::json replay = uam::remote::HandleRunnerRequest(
	    {{"id", "poll-ack-2"}, {"type", "process.poll"},
	     {"sessionId", "session-ack"}, {"controlToken", kProcessControlToken},
	     {"acknowledgedOutput", true}},
	    "test-version", &state);
	std::string replay_output;
	UAM_ASSERT(uam::base64::Decode(replay["result"].value("stdoutBase64", ""), replay_output));
	UAM_ASSERT_EQ(replay_output, first_output);

	const nlohmann::json acknowledged = uam::remote::HandleRunnerRequest(
	    {{"id", "ack-1"}, {"type", "process.ack"}, {"sessionId", "session-ack"},
	     {"controlToken", kProcessControlToken},
	     {"stdoutCursor", first["result"]["stdoutCursor"]},
	     {"stderrCursor", first["result"]["stderrCursor"]}},
	    "test-version", &state);
	UAM_ASSERT(acknowledged.value("ok", false));

	const nlohmann::json final_poll = uam::remote::HandleRunnerRequest(
	    {{"id", "poll-ack-3"}, {"type", "process.poll"},
	     {"sessionId", "session-ack"}, {"controlToken", kProcessControlToken},
	     {"acknowledgedOutput", true}},
	    "test-version", &state);
	UAM_ASSERT(final_poll.value("ok", false));
	UAM_ASSERT(!final_poll["result"].value("running", true));
	UAM_ASSERT_EQ(final_poll["result"].value("stdoutBase64", ""), std::string(""));

	const nlohmann::json removed = uam::remote::HandleRunnerRequest(
	    {{"id", "remove-ack"}, {"type", "process.remove"}, {"sessionId", "session-ack"},
	     {"controlToken", kProcessControlToken}},
	    "test-version", &state);
	UAM_ASSERT(removed.value("ok", false));
#endif
}

UAM_TEST(RemoteRunnerReclaimsAcknowledgedSpoolPrefixesWithoutChangingCursors)
{
#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
#if defined(_WIN32)
	const fs::path spool_parent = PlatformServicesFactory::Instance().process_service
	    .ResolveCurrentExecutablePath().parent_path();
	std::set<fs::path> previous_spools;
	for (const fs::directory_entry& entry : fs::directory_iterator(spool_parent))
		if (entry.is_directory() && entry.path().filename().string().starts_with("uam-runner-spool-"))
			previous_spools.insert(entry.path());
	const std::string session_id(128, 's');
	const std::vector<std::string> arguments = {"cmd.exe", "/d", "/s", "/c",
	    "(<nul set /p =12345678)&(<nul set /p =87654321)1>&2&set /p reply=&"
	    "(<nul set /p =abcdefgh)&(<nul set /p =hgfedcba)1>&2&set /p reply=&"
	    "(<nul set /p =ABCDEFGH)&(<nul set /p =HGFEDCBA)1>&2"};
#else
	const std::string session_id = "rollover";
	const std::vector<std::string> arguments = {"/bin/sh", "-c",
	    "printf 12345678; printf 87654321 >&2; read reply; "
	    "printf abcdefgh; printf hgfedcba >&2; read reply; "
	    "printf ABCDEFGH; printf HGFEDCBA >&2"};
#endif
	std::unique_ptr<uam::remote::RunnerState> state = std::make_unique<uam::remote::RunnerState>(8);
#if defined(_WIN32)
	fs::path spool_directory;
	for (const fs::directory_entry& entry : fs::directory_iterator(spool_parent))
		if (entry.is_directory() && entry.path().filename().string().starts_with("uam-runner-spool-") &&
		    !previous_spools.contains(entry.path()))
		{
			UAM_ASSERT(spool_directory.empty());
			spool_directory = entry.path();
		}
	UAM_ASSERT(!spool_directory.empty());
	const fs::path stdout_path = spool_directory / (session_id + ".stdout");
	const fs::path stderr_path = spool_directory / (session_id + ".stderr");
	const auto native_path = [](const fs::path& path)
	{
		fs::path converted;
		std::string error;
		UAM_ASSERT(uam::io::NativeFilePath(path, converted, error));
		return converted;
	};
	if (uam::env::GetNonEmptyString("UAM_TEST_REQUIRE_LONG_SPOOL").value_or("") == "1")
	{
		UAM_ASSERT(stdout_path.native().size() > 260);
		UAM_ASSERT(stderr_path.native().size() > 260);
	}
#endif
	const nlohmann::json started = uam::remote::HandleRunnerRequest(
	    {{"id", "rollover-start"}, {"type", "process.start"}, {"sessionId", session_id},
	     {"controlToken", kProcessControlToken}, {"cwd", fs::temp_directory_path().string()},
	     {"argv", arguments}},
	    "test-version", state.get());
	UAM_ASSERT(started.value("ok", false));
	const auto poll = [&](const char* id, std::uint64_t cursor)
	{
		return uam::remote::HandleRunnerRequest(
		    {{"id", id}, {"type", "process.poll"}, {"sessionId", session_id},
		     {"controlToken", kProcessControlToken}, {"acknowledgedOutput", true},
		     {"stdoutCursor", cursor}, {"stderrCursor", cursor}},
		    "test-version", state.get());
	};
	nlohmann::json first;
	std::string first_output;
	std::string first_error;
	for (int attempt = 0; attempt < 100 && (first_output.empty() || first_error.empty()); ++attempt)
	{
		first = poll("rollover-poll-1", 0);
		UAM_ASSERT(first.value("ok", false));
		UAM_ASSERT(uam::base64::Decode(first["result"].value("stdoutBase64", ""), first_output));
		UAM_ASSERT(uam::base64::Decode(first["result"].value("stderrBase64", ""), first_error));
		if (first_output.empty() || first_error.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT_EQ(first_output, std::string("12345678"));
	UAM_ASSERT_EQ(first_error, std::string("87654321"));
	const std::uint64_t first_cursor = first["result"]["stdoutCursor"].get<std::uint64_t>();
	UAM_ASSERT_EQ(first_cursor, std::uint64_t{8});
	UAM_ASSERT_EQ(first["result"]["stderrCursor"].get<std::uint64_t>(), std::uint64_t{8});
	const nlohmann::json ack = uam::remote::HandleRunnerRequest(
	    {{"id", "rollover-ack-1"}, {"type", "process.ack"}, {"sessionId", session_id},
	     {"controlToken", kProcessControlToken}, {"stdoutCursor", first_cursor},
	     {"stderrCursor", first_cursor}}, "test-version", state.get());
	UAM_ASSERT(ack.value("ok", false));
	const auto advance = [&](const char* id, std::uint64_t input_sequence)
	{
		return uam::remote::HandleRunnerRequest(
		    {{"id", id}, {"type", "process.write"}, {"sessionId", session_id},
		     {"controlToken", kProcessControlToken}, {"dataBase64", uam::base64::Encode("next\n")},
		     {"inputSequence", input_sequence}}, "test-version", state.get());
	};
	UAM_ASSERT(advance("rollover-write-1", 1).value("ok", false));
	nlohmann::json second;
	std::string second_output;
	std::string second_error;
	for (int attempt = 0; attempt < 100 && (second_output.empty() || second_error.empty()); ++attempt)
	{
		second = poll("rollover-poll-2", first_cursor);
		UAM_ASSERT(second.value("ok", false));
		UAM_ASSERT(uam::base64::Decode(second["result"].value("stdoutBase64", ""), second_output));
		UAM_ASSERT(uam::base64::Decode(second["result"].value("stderrBase64", ""), second_error));
		if (second_output.empty() || second_error.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT_EQ(second_output, std::string("abcdefgh"));
	UAM_ASSERT_EQ(second_error, std::string("hgfedcba"));
	UAM_ASSERT_EQ(second["result"]["stdoutCursor"].get<std::uint64_t>(), std::uint64_t{16});
	UAM_ASSERT_EQ(second["result"]["stderrCursor"].get<std::uint64_t>(), std::uint64_t{16});
	const nlohmann::json duplicate_ack = uam::remote::HandleRunnerRequest(
	    {{"id", "rollover-ack-replay"}, {"type", "process.ack"}, {"sessionId", session_id},
	     {"controlToken", kProcessControlToken}, {"stdoutCursor", first_cursor},
	     {"stderrCursor", first_cursor}}, "test-version", state.get());
	UAM_ASSERT(duplicate_ack.value("ok", false));
	const nlohmann::json ack_second = uam::remote::HandleRunnerRequest(
	    {{"id", "rollover-ack-2"}, {"type", "process.ack"}, {"sessionId", session_id},
	     {"controlToken", kProcessControlToken}, {"stdoutCursor", std::uint64_t{16}},
	     {"stderrCursor", std::uint64_t{16}}}, "test-version", state.get());
	UAM_ASSERT(ack_second.value("ok", false));
	UAM_ASSERT(advance("rollover-write-2", 2).value("ok", false));
	nlohmann::json third;
	std::string third_output;
	std::string third_error;
	for (int attempt = 0; attempt < 100 && (third_output.empty() || third_error.empty()); ++attempt)
	{
		third = poll("rollover-poll-3", 16);
		UAM_ASSERT(third.value("ok", false));
		UAM_ASSERT(uam::base64::Decode(third["result"].value("stdoutBase64", ""), third_output));
		UAM_ASSERT(uam::base64::Decode(third["result"].value("stderrBase64", ""), third_error));
		if (third_output.empty() || third_error.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT_EQ(third_output, std::string("ABCDEFGH"));
	UAM_ASSERT_EQ(third_error, std::string("HGFEDCBA"));
	for (int attempt = 0; attempt < 100 && third["result"].value("running", true); ++attempt)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		third = poll("rollover-poll-exit", 16);
		UAM_ASSERT(third.value("ok", false));
	}
	UAM_ASSERT(!third["result"].value("running", true));
	const nlohmann::json removed = uam::remote::HandleRunnerRequest(
	    {{"id", "rollover-remove"}, {"type", "process.remove"}, {"sessionId", session_id},
	     {"controlToken", kProcessControlToken}}, "test-version", state.get());
	UAM_ASSERT(removed.value("ok", false));
#if defined(_WIN32)
	UAM_ASSERT(!fs::exists(native_path(stdout_path)));
	UAM_ASSERT(!fs::exists(native_path(stderr_path)));
#endif
	// Leave a restarted process registered so destruction must clean its spools too.
	const nlohmann::json restarted = uam::remote::HandleRunnerRequest(
	    {{"id", "rollover-restart"}, {"type", "process.start"}, {"sessionId", session_id},
	     {"controlToken", kProcessControlToken}, {"cwd", fs::temp_directory_path().string()},
	     {"argv", arguments}}, "test-version", state.get());
	UAM_ASSERT(restarted.value("ok", false));
#if defined(_WIN32)
	UAM_ASSERT(fs::exists(native_path(stdout_path)));
	UAM_ASSERT(fs::exists(native_path(stderr_path)));
#endif
	state.reset();
#if defined(_WIN32)
	UAM_ASSERT(!fs::exists(native_path(stdout_path)));
	UAM_ASSERT(!fs::exists(native_path(stderr_path)));
	UAM_ASSERT(!fs::exists(native_path(spool_directory)));
#endif
#endif
}

UAM_TEST(StdioProcessWithInputAcceptsAnEmptyWorkingDirectory)
{
#if defined(__APPLE__) || defined(__linux__)
	// The runner's native OpenCode curl probe passes no working directory; Linux rejected it.
	auto& service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields process;
	std::string error;
	UAM_ASSERT(service.StartStdioProcessWithInput(process, {}, {"/bin/sh", "-c", "cat"}, "empty-cwd-ok", &error));
	std::string output;
	std::array<char, 64> buffer{};
	int exit_code = -1;
	for (int attempt = 0; attempt < 300; ++attempt)
	{
		const std::ptrdiff_t read = service.ReadStdioProcessStdout(process, buffer.data(), buffer.size(), &error);
		if (read > 0) { output.append(buffer.data(), static_cast<std::size_t>(read)); continue; }
		if (service.PollStdioProcessExited(process, &exit_code) && read == 0) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	service.CloseStdioProcessHandles(process);
	UAM_ASSERT_EQ(exit_code, 0);
	UAM_ASSERT_EQ(output, std::string("empty-cwd-ok"));
#endif
}

UAM_TEST(RemoteRunnerKeepsTheSpoolLimitForUnreadDisconnectedOutput)
{
	uam::remote::RunnerState state(8);
#if defined(_WIN32)
	const nlohmann::json argv = nlohmann::json::array({"cmd.exe", "/d", "/s", "/c", "echo 12345678abcdefgh"});
#else
	const nlohmann::json argv = nlohmann::json::array({"/bin/sh", "-c", "printf 12345678abcdefgh"});
#endif
	const auto start = [&]
	{
		return uam::remote::HandleRunnerRequest(
		    {{"id", "unread-cap-start"}, {"type", "process.start"}, {"sessionId", "unread-cap"},
		     {"controlToken", kProcessControlToken}, {"cwd", fs::temp_directory_path().string()}, {"argv", argv}},
		    "test-version", &state);
	};
	UAM_ASSERT(start().value("ok", false));
	nlohmann::json polled;
	for (int attempt = 0; attempt < 100; ++attempt)
	{
		polled = uam::remote::HandleRunnerRequest(
		    {{"id", "unread-cap-poll"}, {"type", "process.poll"}, {"sessionId", "unread-cap"},
		     {"controlToken", kProcessControlToken}, {"acknowledgedOutput", true}},
		    "test-version", &state);
		if (!polled.value("ok", false)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	UAM_ASSERT(!polled.value("ok", true));
	UAM_ASSERT_EQ(polled["error"].value("code", ""), std::string("read_failed"));
	const std::string message = polled["error"].value("message", "");
	UAM_ASSERT(message.find("disconnect spool limit") != std::string::npos);
	// Clients settle the turn on this suffix instead of reattaching to a process that can deliver nothing more.
	UAM_ASSERT(message.ends_with(uam::remote::kRemoteSpoolEndedSuffix));
	// That answer also dropped the record and its spool: a later attach hears the process is gone, and a new launch starts.
	const nlohmann::json again = uam::remote::HandleRunnerRequest(
	    {{"id", "unread-cap-again"}, {"type", "process.poll"}, {"sessionId", "unread-cap"}, {"controlToken", kProcessControlToken}},
	    "test-version", &state);
	UAM_ASSERT_EQ(again["error"].value("code", ""), std::string("session_not_found"));
	UAM_ASSERT(start().value("ok", false));
	nlohmann::json removed;
	for (int attempt = 0; attempt < 250; ++attempt)
	{
		removed = uam::remote::HandleRunnerRequest(
		    {{"id", "unread-cap-remove"}, {"type", "process.remove"}, {"sessionId", "unread-cap"}, {"controlToken", kProcessControlToken}},
		    "test-version", &state);
		if (removed.value("ok", false) || removed["error"].value("code", "") == "session_not_found") break;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	UAM_ASSERT(removed.value("ok", false) || removed["error"].value("code", "") == "session_not_found");
}

UAM_TEST(RemoteRunnerProcessProxySpecStaysOffTheCommandLineAndReconnectCanAttach)
{
	TempDir temp("uam-proxy-unicode");
	const fs::path workspace = temp.root / uam::paths::PathFromUtf8("r\xc3\xa9sum\xc3\xa9-\xe9\xa1\xb9\xe7\x9b\xae");
	fs::create_directories(workspace);
	const std::string encoded = uam::remote::BuildProcessProxySpec(
	    "acp-chat-1", workspace, {"provider", "--stdio"},
	    {{"PATH", "/usr/bin"}}, true, "delivery-token", 123, 45);
	std::string decoded;
	UAM_ASSERT(uam::base64::Decode(encoded, decoded));
	const nlohmann::json spec = nlohmann::json::parse(decoded);
	UAM_ASSERT_EQ(spec.value("sessionId", ""), std::string("acp-chat-1"));
	UAM_ASSERT_EQ(spec.value("cwd", ""), uam::paths::Utf8PathString(workspace));
	UAM_ASSERT_EQ(spec["argv"].size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(spec["environment"].value("PATH", ""), std::string("/usr/bin"));
	UAM_ASSERT(spec.value("attachOnly", false));
	UAM_ASSERT_EQ(spec.value("deliveryToken", ""), std::string("delivery-token"));
	UAM_ASSERT_EQ(spec.value("deliveredStdoutCursor", 0), 123);
	UAM_ASSERT_EQ(spec.value("deliveredStderrCursor", 0), 45);

	uam::remote::RunnerState state;
#if defined(__APPLE__)
	const std::vector<std::string> arguments = {"/bin/sh", "-c", "sleep 0.2"};
#elif defined(_WIN32)
	const std::vector<std::string> arguments = {"cmd.exe", "/d", "/s", "/c", "ping -n 2 127.0.0.1 >nul"};
#endif
	const nlohmann::json started = uam::remote::HandleRunnerRequest(
	    {{"id", "start"}, {"type", "process.start"}, {"sessionId", "acp-chat-1"},
	     {"controlToken", kProcessControlToken},
	     {"cwd", uam::paths::Utf8PathString(workspace)}, {"argv", arguments}},
	    "test-version", &state);
	UAM_ASSERT(started.value("ok", false));
	const nlohmann::json attached = uam::remote::HandleRunnerRequest(
	    {{"id", "attach"}, {"type", "process.start"}, {"sessionId", "acp-chat-1"},
	     {"controlToken", kProcessControlToken},
	     {"cwd", uam::paths::Utf8PathString(workspace)}, {"argv", arguments},
	     {"attachIfExists", true}},
	    "test-version", &state);
	UAM_ASSERT(attached.value("ok", false));
	UAM_ASSERT(attached["result"].value("attached", false));
	const nlohmann::json conflict = uam::remote::HandleRunnerRequest(
	    {{"id", "conflict"}, {"type", "process.start"}, {"sessionId", "acp-chat-1"},
	     {"controlToken", kProcessControlToken},
	     {"cwd", uam::paths::Utf8PathString(workspace)},
	     {"argv", nlohmann::json::array({"/usr/bin/printf", "different"})},
	     {"attachIfExists", true}},
	    "test-version", &state);
	UAM_ASSERT(!conflict.value("ok", true));
	UAM_ASSERT_EQ(conflict["error"].value("code", ""), std::string("session_conflict"));
}

UAM_TEST(RemoteRunnerInputDeliveryIsAcknowledgedAndDeduplicatedByStableId)
{
	const std::string delivery_line = uam::remote::BuildRemoteInputDeliveryLine(
	    "delivery-token", "prompt-17", "{\"jsonrpc\":\"2.0\"}\n");
	UAM_ASSERT(delivery_line.starts_with(
	    std::string(uam::remote::kRemoteInputDeliveryPrefix) +
	    "delivery-token prompt-17 "));
	UAM_ASSERT(delivery_line.ends_with("\n"));
	UAM_ASSERT(uam::remote::BuildRemoteInputDeliveryLine(
	               "bad token", "prompt-17", "payload").empty());

	uam::remote::RunnerState state;
#if defined(__APPLE__)
	const std::vector<std::string> arguments = {"/bin/cat"};
#elif defined(_WIN32)
	const std::vector<std::string> arguments = {
	    "cmd.exe", "/d", "/s", "/c", "more"};
#else
	return;
#endif
	const nlohmann::json started = uam::remote::HandleRunnerRequest(
	    {{"id", "delivery-start"}, {"type", "process.start"},
	     {"sessionId", "delivery-session"}, {"controlToken", kProcessControlToken},
	     {"cwd", fs::temp_directory_path().string()}, {"argv", arguments}},
	    "test-version", &state);
	UAM_ASSERT(started.value("ok", false));
	const std::string encoded = uam::base64::Encode("prompt-once\n");
	const nlohmann::json first = uam::remote::HandleRunnerRequest(
	    {{"id", "delivery-write-1"}, {"type", "process.write"},
	     {"sessionId", "delivery-session"}, {"controlToken", kProcessControlToken},
	     {"dataBase64", encoded}, {"inputSequence", std::uint64_t{1}},
	     {"deliveryId", "prompt-17.0.1"}},
	    "test-version", &state);
	UAM_ASSERT(first.value("ok", false));
	UAM_ASSERT(!first["result"].value("duplicate", false));
	const nlohmann::json replay = uam::remote::HandleRunnerRequest(
	    {{"id", "delivery-write-2"}, {"type", "process.write"},
	     {"sessionId", "delivery-session"}, {"controlToken", kProcessControlToken},
	     {"dataBase64", encoded}, {"inputSequence", std::uint64_t{2}},
	     {"deliveryId", "prompt-17.0.1"}},
	    "test-version", &state);
	UAM_ASSERT(replay.value("ok", false));
	UAM_ASSERT(replay["result"].value("duplicate", false));
	UAM_ASSERT_EQ(replay["result"].value("inputSequence", 0), 1);
	const nlohmann::json conflict = uam::remote::HandleRunnerRequest(
	    {{"id", "delivery-write-3"}, {"type", "process.write"},
	     {"sessionId", "delivery-session"}, {"controlToken", kProcessControlToken},
	     {"dataBase64", uam::base64::Encode("different\n")},
	     {"inputSequence", std::uint64_t{2}}, {"deliveryId", "prompt-17.0.1"}},
	    "test-version", &state);
	UAM_ASSERT(!conflict.value("ok", true));
	UAM_ASSERT_EQ(conflict["error"].value("code", ""), std::string("input_conflict"));
	(void)uam::remote::HandleRunnerRequest(
	    {{"id", "delivery-stop"}, {"type", "process.stop"},
	     {"sessionId", "delivery-session"}, {"controlToken", kProcessControlToken}},
	    "test-version", &state);
	(void)uam::remote::HandleRunnerRequest(
	    {{"id", "delivery-remove"}, {"type", "process.remove"},
	     {"sessionId", "delivery-session"}, {"controlToken", kProcessControlToken}},
	    "test-version", &state);
}

UAM_TEST(RemoteRunnerTransientLeaseReclaimsAnAbandonedLiveProcess)
{
#if defined(__APPLE__)
	const std::vector<std::string> arguments = {"/bin/sh", "-c", "sleep 10"};
#elif defined(_WIN32)
	const std::vector<std::string> arguments = {
	    "cmd.exe", "/d", "/s", "/c", "ping -n 11 127.0.0.1 >nul"};
#else
	return;
#endif
	uam::remote::RunnerState state;
	const nlohmann::json started = uam::remote::HandleRunnerRequest(
	    {{"id", "lease-start"}, {"type", "process.start"},
	     {"sessionId", "leased-session"}, {"controlToken", "leased-token"},
	     {"transientLeaseMs", 250}, {"cwd", fs::temp_directory_path().string()},
	     {"argv", arguments}},
	    "test-version", &state);
	UAM_ASSERT(started.value("ok", false));
	UAM_ASSERT(state.HasManagedProcesses());
	std::this_thread::sleep_for(std::chrono::milliseconds(350));
	UAM_ASSERT(!state.HasManagedProcesses());
}

UAM_TEST(RemoteEphemeralDiscoveryLeasePreservesOwnedAuthorityAndDurableChats)
{
#if defined(__APPLE__)
	for (const int kind : {0, 1, 2, 3, 4})
	{
		TempDir temp("uam-discovery-lease");
		const fs::path log = temp.root / "requests.jsonl";
		UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh", "#!/bin/sh\nexec \"$UAM_TEST_CREATE_EXECUTABLE\" --uam-test-remote-opencode-create\n"));
		fs::permissions(temp.root / "ssh", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
		ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
		ScopedEnvVar executable("UAM_TEST_CREATE_EXECUTABLE", PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string());
		ScopedEnvVar log_env("UAM_TEST_CREATE_LOG", log.string());
		ScopedEnvVar mode_env("UAM_TEST_CREATE_MODE", "success");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.provider_profiles = {ProviderProfileStore::DefaultOpenCodeProfile()};
		ExecutionHost host{"private-lease", "Private", "ssh", "private-fixture", "ready", "development", "linux", "x86_64", "", "runner", kind == 4 ? 2 : 3};
		app.settings.execution_hosts.push_back(host);
		// Version admission and code-mode setup are covered separately from process lease ownership.
		uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", host.id)];
		version.execution_host = host;
		version.checked = true;
		version.supported = true;
		version.installed_version = "1.15.13";
		ChatSession chat;
		chat.id = "private-lease-chat";
		chat.provider_id = "opencode-cli";
		chat.execution_host_id = host.id;
		chat.workspace_directory = temp.root.string();
		chat.memory_enabled = false; chat.memory_level = "off";
		chat.remote_process_control_token = "private-owned-discovery-token";
		const bool ephemeral = kind >= 3;
		if (ephemeral) app.model_discovery_chats.push_back(chat);
		else app.chats.push_back(chat);
		ChatSession& launched = ephemeral ? app.model_discovery_chats.front() : app.chats.front();
		uam::AcpSessionState session;
		session.chat_id = chat.id;
		session.model_discovery_only = kind == 1 || ephemeral;
		session.ephemeral_model_discovery = ephemeral;
		session.goal_internal_session = kind == 2;
		std::string error;
		// A new chat's pre-launch repository baseline makes this direct Start return false while Pending
		// (product callers queue and retry); settle it, then drop its runner probe so only the provider launch is inspected.
		if (!session.model_discovery_only && uam::PrepareChatRepositoryBaseline(app, launched, &error) == uam::ChatBaselineReadiness::Pending)
			UAM_ASSERT(uam::WaitForChatRepositoryBaseline(app.repository_baseline_preparations.at(chat.id), {}, &error) == uam::ChatBaselineReadiness::Unavailable);
		error.clear();
		(void)fs::remove(log);
		const bool started = uam::acp_detail::StartAcpProcessForChat(app, session, launched, &error);
		struct Guard
		{
			uam::AcpSessionState& session;
			~Guard()
			{
				PlatformServicesFactory::Instance().process_service.StopStdioProcess(session, true);
				PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(session);
			}
		} guard{session};
		if (kind == 4)
		{
			UAM_ASSERT(!started && error.find("Update the SSH helper") != std::string::npos);
			UAM_ASSERT(!session.running && !fs::exists(log));
			continue;
		}
		UAM_ASSERT(started);
		nlohmann::json start;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (start.is_null() && std::chrono::steady_clock::now() < deadline)
		{
			std::ifstream requests(log);
			std::string line;
			while (std::getline(requests, line))
			{
				const nlohmann::json request = nlohmann::json::parse(line, nullptr, false);
				if (request.is_object() && request.value("type", "") == "process.start") start = request;
			}
			if (start.is_null()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		UAM_ASSERT(!start.is_null());
		UAM_ASSERT_EQ(start.value("controlToken", ""), chat.remote_process_control_token);
		UAM_ASSERT_EQ(start.value("transientLeaseMs", 0), ephemeral ? 60000 : 0);
		UAM_ASSERT_EQ(session.remote_output_delivery_token, chat.remote_process_control_token);
		if (ephemeral) UAM_ASSERT(!ChatRepository::LoadLocalChat(app.data_root, chat.id));
	}
#endif
}

UAM_TEST(RemoteDiscoveryLeaseRenewalIsolationAndExpiredBusyCleanup)
{
#if defined(__APPLE__)
	uam::remote::RunnerState state;
	const auto request = [&](std::string type, std::string id, std::string token)
	{
		return uam::remote::HandleRunnerRequest({{"id", "lease-check"}, {"type", type},
		    {"sessionId", id}, {"controlToken", token}}, "test-version", &state);
	};
	// Pace the lease from observed renewal times, not from sleeps that oversleep on a loaded host.
	using Clock = std::chrono::steady_clock;
	constexpr auto kLease = std::chrono::milliseconds(250);
	Clock::time_point renewed = Clock::now(); // No later than the transient start's own renewal.
	Clock::time_point renewed_by = renewed;
	for (const bool transient : {false, true})
	{
		nlohmann::json start = {{"id", "lease-start"}, {"type", "process.start"},
		    {"sessionId", transient ? "discovery" : "user-chat"}, {"controlToken", "owned-token"},
		    {"cwd", fs::temp_directory_path().string()}, {"argv", {"/bin/sh", "-c", "sleep 10"}}};
		if (transient) start["transientLeaseMs"] = 250;
		UAM_ASSERT(uam::remote::HandleRunnerRequest(start, "test-version", &state).value("ok", false));
		renewed_by = Clock::now();
	}
	const auto require_unexpired = [&]()
	{
		if (Clock::now() - renewed >= kLease) throw TestFailure("The host stalled this test past the discovery lease; renewal cannot be proven.");
	};
	// Owned heartbeats keep the transient process alive for two whole leases.
	for (const auto begun = renewed; Clock::now() - begun < 2 * kLease;)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		const Clock::time_point before = Clock::now();
		const nlohmann::json polled = request("process.poll", "discovery", "owned-token");
		require_unexpired();
		UAM_ASSERT(polled.value("ok", false) && polled["result"].value("running", false));
		renewed = before;
		renewed_by = Clock::now();
	}
	// A wrong token is refused while the lease is live and does not renew it.
	const nlohmann::json denied = request("process.poll", "discovery", "wrong-token");
	require_unexpired();
	UAM_ASSERT(!denied.value("ok", true) && denied["error"].value("code", "") == "unauthorized");
	std::this_thread::sleep_until(renewed_by + kLease + std::chrono::milliseconds(50));
	UAM_ASSERT(state.HasManagedProcesses());
	nlohmann::json expired = request("process.poll", "discovery", "owned-token");
	// Expiry rejects access immediately; owned nonblocking retirement can still need confirmation.
	const auto cleanup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (!expired.value("ok", true) && expired["error"].value("code", "") == "process_retiring" &&
	       std::chrono::steady_clock::now() < cleanup_deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		expired = request("process.poll", "discovery", "owned-token");
	}
	if (expired.value("ok", true) || expired.value("error", nlohmann::json::object()).value("code", "") != "session_not_found")
		throw TestFailure("Expired discovery lease poll response: " + expired.dump().substr(0, 2048));
	UAM_ASSERT(!expired.value("ok", true) && expired["error"].value("code", "") == "session_not_found");
	const nlohmann::json durable = request("process.poll", "user-chat", "owned-token");
	UAM_ASSERT(durable.value("ok", false) && durable["result"].value("running", false));
	UAM_ASSERT(request("process.stop", "user-chat", "owned-token").value("ok", false));
	UAM_ASSERT(request("process.remove", "user-chat", "owned-token").value("ok", false));
	UAM_ASSERT(!state.HasManagedProcesses());
#endif
}

UAM_TEST(RemoteTerminalUsesAForcedSshPtyAndExecutesOnlyTheEncodedArgv)
{
	TempDir temp("uam-terminal-unicode");
#if defined(__APPLE__)
	const fs::path cwd = temp.root / uam::paths::PathFromUtf8("r\xc3\xa9sum\xc3\xa9-\xe9\xa1\xb9\xe7\x9b\xae");
	fs::create_directories(cwd);
#else
	const fs::path cwd = uam::paths::PathFromUtf8("/tmp/r\xc3\xa9sum\xc3\xa9-\xe9\xa1\xb9\xe7\x9b\xae");
#endif
	const std::vector<std::string> provider_argv = {"/usr/bin/printf", "terminal-ok"};
	const std::vector<std::string> ssh_argv =
	    uam::remote::BuildRemoteTerminalSshArgv("home-lab", "linux", "4.5.7", cwd,
	                                             provider_argv);
	UAM_ASSERT(!ssh_argv.empty());
	UAM_ASSERT_EQ(ssh_argv.front(), std::string("ssh"));
	UAM_ASSERT(uam::ranges::Contains(ssh_argv, std::string("-tt")));
	UAM_ASSERT(ssh_argv.back().starts_with(
	    "~/.local/share/uam/runner/4.5.7/uam-runner terminal "));
	UAM_ASSERT(!uam::remote::BuildRemoteTerminalSshArgv(
	                 "-oProxyCommand=bad", "linux", "4.5.7", cwd, provider_argv)
	                 .size());

	const std::string encoded_spec =
	    ssh_argv.back().substr(ssh_argv.back().rfind(' ') + 1);
	std::string decoded;
	UAM_ASSERT(uam::base64::Decode(encoded_spec, decoded));
	const nlohmann::json spec = nlohmann::json::parse(decoded);
	UAM_ASSERT_EQ(spec.value("cwd", ""), uam::paths::Utf8PathString(cwd));
	UAM_ASSERT_EQ(spec["argv"].get<std::vector<std::string>>(), provider_argv);
	UAM_ASSERT(spec["environment"].empty());

	const std::vector<std::string> windows_ssh =
	    uam::remote::BuildRemoteTerminalSshArgv(
	        "windows-lab", "windows", "4.5.7", uam::paths::PathFromUtf8("C:\\Work\\r\xc3\xa9sum\xc3\xa9-\xe9\xa1\xb9\xe7\x9b\xae"),
	        {"opencode.cmd", "--help"});
	UAM_ASSERT(!windows_ssh.empty());
	UAM_ASSERT(windows_ssh.back().starts_with("powershell.exe "));
	UAM_ASSERT(windows_ssh.back().find("(Join-Path $HOME '.local/bin') + ';' + $env:PATH") !=
	           std::string::npos);
	const std::string windows_command = windows_ssh.back();
	const std::size_t spec_end = windows_command.rfind("'\"");
	UAM_ASSERT(spec_end != std::string::npos);
	const std::size_t spec_start = windows_command.rfind("'", spec_end - 1);
	UAM_ASSERT(spec_start != std::string::npos);
	std::string windows_decoded;
	UAM_ASSERT(uam::base64::Decode(windows_command.substr(spec_start + 1, spec_end - spec_start - 1), windows_decoded));
	UAM_ASSERT_EQ(nlohmann::json::parse(windows_decoded).value("cwd", ""), std::string("C:\\Work\\r\xc3\xa9sum\xc3\xa9-\xe9\xa1\xb9\xe7\x9b\xae"));
	UAM_ASSERT(windows_ssh.back().find(".uam/runner/4.5.7/uam-runner.exe") !=
	           std::string::npos);

#if defined(__APPLE__)
	const fs::path runner =
	    PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()
	        .parent_path() / "uam-runner";
	uam::platform::StdioProcessPlatformFields process;
	std::string error;
	auto& service = PlatformServicesFactory::Instance().process_service;
	UAM_ASSERT(service.StartStdioProcess(process, cwd,
	                                     {runner.string(), "terminal", encoded_spec},
	                                     &error));
	std::string output;
	std::array<char, 64> buffer{};
	int exit_code = -1;
	for (int attempt = 0; attempt < 100; ++attempt)
	{
		const std::ptrdiff_t read = service.ReadStdioProcessStdout(
		    process, buffer.data(), buffer.size(), &error);
		if (read > 0) output.append(buffer.data(), static_cast<std::size_t>(read));
		if (service.PollStdioProcessExited(process, &exit_code)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	service.CloseStdioProcessHandles(process);
	UAM_ASSERT_EQ(exit_code, 0);
	UAM_ASSERT_EQ(output, std::string("terminal-ok"));
#endif
}

UAM_TEST(RemoteRunnerBootstrapUsesOnlyAValidatedSshAliasAndVerifiedUserInstall)
{
	TempDir temp("uam-runner-bootstrap-artifact");
	const fs::path runner = temp.root / "uam-runner";
	UAM_ASSERT(uam::io::WriteTextFile(runner, "runner"));
	UAM_ASSERT(WriteBootstrapManifest(runner));
	uam::remote::BootstrapPlan plan;
	std::string error;
	const std::string checksum(64, 'a');
	const std::vector<uam::remote::RunnerArtifact> artifacts = {
	    {"linux", "arm64", runner, checksum}};
	UAM_ASSERT(uam::remote::BuildBootstrapPlan("home-lab", "4.5.7", "install-1",
	                                           artifacts, plan, &error));
	UAM_ASSERT_EQ(plan.steps.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(plan.install_directory,
	              std::string("the recommended private UAM folder under the remote user's home directory"));
	UAM_ASSERT(plan.runner_directory.empty());
	UAM_ASSERT_EQ(plan.artifacts.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(plan.artifacts.front().sha256, checksum);
	UAM_ASSERT_EQ(plan.artifacts.front().source_fingerprint, kBootstrapSourceFingerprint);
	const std::string preview = uam::remote::BootstrapPlanPreview(plan);
	UAM_ASSERT(preview.find("password") == std::string::npos);
	UAM_ASSERT(preview.find("identity_file") == std::string::npos);
	UAM_ASSERT(preview.find("SHA-256") != std::string::npos);

	UAM_ASSERT(!uam::remote::BuildBootstrapPlan("-oProxyCommand=bad", "4.5.7",
	                                            "install-1", artifacts, plan, &error));
	UAM_ASSERT(!uam::remote::BuildBootstrapPlan("home-lab;touch-bad", "4.5.7",
	                                            "install-1", artifacts, plan, &error));
	UAM_ASSERT(!uam::remote::BuildBootstrapPlan("home-lab", "4.5.7", "install-1",
	                                            artifacts, plan, &error, "../outside"));
	UAM_ASSERT(!uam::remote::BuildBootstrapPlan("home-lab", "4.5.7", "install-1",
	                                            artifacts, plan, &error, "/opt/uam"));
	UAM_ASSERT(uam::remote::SshBridgeArgv("-oProxyCommand=bad", "linux", "4.5.7").empty());
	const std::vector<std::string> windows_bridge =
	    uam::remote::SshBridgeArgv("windows-lab", "windows", "4.5.7");
	UAM_ASSERT(!windows_bridge.empty());
	UAM_ASSERT(windows_bridge.back().find("Join-Path $HOME '.uam/runner/4.5.7/uam-runner.exe'") !=
	           std::string::npos);
	UAM_ASSERT(windows_bridge.back().find("'$HOME") == std::string::npos);
	const std::vector<std::string> custom_bridge =
	    uam::remote::SshBridgeArgv("windows-lab", "windows", "4.5.7", "tools/uam");
	UAM_ASSERT(custom_bridge.back().find("Join-Path $HOME 'tools/uam/4.5.7/uam-runner.exe'") !=
	           std::string::npos);
	const std::vector<std::string> linux_bridge =
	    uam::remote::SshBridgeArgv("linux-lab", "linux", "4.5.7", "tools/uam");
	UAM_ASSERT(linux_bridge.back().find(
	    "tools/uam/uam-4.5.7-p" +
	    std::to_string(uam::remote::kRunnerProtocolVersion) + ".sock") !=
	    std::string::npos);
}

UAM_TEST(RemoteRunnerBootstrapRejectsMissingMalformedAndIncompatibleSourceManifests)
{
	TempDir temp("uam-runner-manifest-validation");
	const fs::path runner = temp.root / "uam-runner";
	const fs::path manifest = temp.root / "uam-runner.manifest.json";
	UAM_ASSERT(uam::io::WriteTextFile(runner, "runner"));
	uam::remote::BootstrapPlan plan;
	std::string error;
	const auto build = [&]()
	{
		return uam::remote::BuildBootstrapPlan("fixture", "4.5.7", "manifest",
		    {{"linux", "x86_64", runner, std::string(64, 'a'), kBootstrapSourceFingerprint}}, plan, &error);
	};
	UAM_ASSERT(!build());
	for (const std::string& bytes : std::vector<std::string>{"{", "[]",
	    nlohmann::json{{"sourceFingerprint", std::string(64, 'B')}, {"protocolVersion", uam::remote::kRunnerProtocolVersion}}.dump(),
	    nlohmann::json{{"sourceFingerprint", kBootstrapSourceFingerprint}, {"protocolVersion", 0}}.dump(),
	    nlohmann::json{{"sourceFingerprint", kBootstrapSourceFingerprint}, {"protocolVersion", "3"}}.dump(),
	    std::string(4097, ' ')})
	{
		UAM_ASSERT(uam::io::WriteTextFile(manifest, bytes));
		UAM_ASSERT(!build());
	}
	UAM_ASSERT(WriteBootstrapManifest(runner));
	UAM_ASSERT(build());
	UAM_ASSERT_EQ(plan.artifacts.front().source_fingerprint, kBootstrapSourceFingerprint);
}

#if defined(__APPLE__)
UAM_TEST(RemoteRunnerPathsFailRecoverablyWhenProcessWorkingDirectoryDisappears)
{
	TempDir temp("uam-missing-runner-cwd");
	const fs::path original_path = fs::current_path();
	struct CurrentPathGuard
	{
		fs::path path;
		~CurrentPathGuard()
		{
			std::error_code error;
			fs::current_path(path, error);
		}
	} restore_path{original_path};
	const fs::path missing_path = temp.root / "gone";
	fs::create_directories(missing_path);
	fs::current_path(missing_path);
	fs::remove_all(missing_path);

	std::string error;
	uam::remote::RunnerClient client(
	    PlatformServicesFactory::Instance().process_service,
	    {PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string()});
	UAM_ASSERT(!client.Connect(&error));
	UAM_ASSERT_EQ(error, std::string("The remote runner bridge working directory is unavailable."));

	uam::remote::BootstrapPlan plan;
	plan.ssh_alias = "missing-cwd";
	plan.runner_directory = {};
	plan.steps = {{"probe", {"ssh", "missing-cwd"}, ""},
	              {"fallback", {"ssh", "missing-cwd"}, ""}};
	uam::remote::RunnerArtifact artifact;
	artifact.platform = "linux";
	artifact.architecture = "x86_64";
	artifact.sha256 = std::string(64, 'a');
	plan.artifacts.push_back(std::move(artifact));
	const uam::remote::BootstrapResult bootstrap = ExecuteTestBootstrapPlan(plan);
	UAM_ASSERT(!bootstrap.ok);
	UAM_ASSERT_EQ(bootstrap.error,
	              std::string("The remote setup working directory is unavailable."));
}

UAM_TEST(RemoteRunnerBootstrapCancellationPreventsSshLaunch)
{
	TempDir temp("uam-runner-canceled-bootstrap");
	const fs::path runner = temp.root / "uam-runner";
	const fs::path ssh = temp.root / "ssh";
	const fs::path log = temp.root / "ssh.log";
	UAM_ASSERT(uam::io::WriteTextFile(runner, "unused-runner"));
	UAM_ASSERT(WriteBootstrapManifest(runner));
	UAM_ASSERT(uam::io::WriteTextFile(ssh,
	    "#!/bin/sh\nprintf launched >> \"$UAM_TEST_BOOTSTRAP_LOG\"\nexit 1\n"));
	fs::permissions(ssh, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	ScopedEnvVar scoped_path("PATH", temp.root.string());
	ScopedEnvVar scoped_log("UAM_TEST_BOOTSTRAP_LOG", log.string());
	uam::remote::BootstrapPlan plan;
	std::string error;
	UAM_ASSERT(uam::remote::BuildBootstrapPlan(
	    "canceled-lab", "4.5.7", "nonce-1",
	    {{"linux", "x86_64", runner, std::string(64, 'a')}}, plan, &error));
	std::stop_source canceled;
	canceled.request_stop();
	const uam::remote::BootstrapResult result =
	    ExecuteTestBootstrapPlan(plan, canceled.get_token());
	UAM_ASSERT(!result.ok);
	UAM_ASSERT_EQ(result.error, std::string("Remote setup was canceled."));
	uam::remote::BootstrapResult installed;
	installed.platform = "linux";
	UAM_ASSERT(!uam::remote::FinalizeBootstrapPlan(
	    plan, installed, false, &error, canceled.get_token()));
	UAM_ASSERT_EQ(error, std::string("Remote setup was canceled."));
	UAM_ASSERT(!fs::exists(log));
}

UAM_TEST(RemoteRunnerBootstrapRollbackNeverStopsThePreviousLinuxService)
{
	TempDir temp("uam-runner-linux-rollback");
	const fs::path runner = temp.root / "uam-runner";
	const fs::path log = temp.root / "ssh.log";
	const fs::path ssh = temp.root / "ssh";
	const fs::path scp = temp.root / "scp";
	UAM_ASSERT(uam::io::WriteTextFile(runner, "linux-runner"));
	UAM_ASSERT(WriteBootstrapManifest(runner));
	UAM_ASSERT(uam::io::WriteTextFile(ssh, R"(#!/bin/sh
last=
for arg in "$@"; do last=$arg; done
lock_token=$(python3 -c 'import base64,re,sys
value=sys.argv[1]
if "-EncodedCommand " in value:
 try: value=base64.b64decode(value.rsplit(" ",1)[1]).decode("utf-16-le")
 except Exception: pass
if "-Command " in value:
 match=re.search(r"FromBase64String\(\x27([A-Za-z0-9+/=]+)\x27[)]",value)
 if match: value=base64.b64decode(match.group(1)).decode()
match=re.search(r"UAM_INSTALL_LOCK_READY:[A-Za-z0-9_.-]+",value)
print(match.group(0).split(":")[1] if match else "")' "$last")
if [ -n "$lock_token" ]; then
  printf 'UAM_INSTALL_LOCK_READY:%s\n' "$lock_token"
  IFS= read -r authorization
  test "$authorization" = "UAM_INSTALL_AUTHORIZE:$lock_token" || exit 2
  while IFS= read -r request; do
    request_id=${request%%:*}; request=${request#*:}
    command=$(python3 -c 'import base64,sys; print(base64.b64decode(sys.argv[1]).decode())' "$request")
    case "$last" in *-EncodedCommand*|*FromBase64String*) command="powershell.exe -EncodedCommand $(python3 -c 'import base64,sys; print(base64.b64encode(sys.argv[1].encode("utf-16-le")).decode())' "$command") ";; esac
    output=$("$0" "$command" 2>&1); status=$?
    encoded=$(python3 -c 'import base64,sys; print(base64.b64encode(sys.argv[1].encode()).decode())' "$output")
    printf 'UAM_INSTALL_RESULT:%s:%s:%s\n' "$request_id" "$status" "$encoded"
  done
  exit 0
fi
printf '%s\n' "$last" >> "$UAM_TEST_BOOTSTRAP_LOG"
lines=$(wc -l < "$UAM_TEST_BOOTSTRAP_LOG")
if [ "$lines" -eq 1 ]; then printf 'Linux\nx86_64\n'; fi
case "$last" in *" --version") printf '4.5.7\n';; esac
case "$last" in *" --protocol-version") printf '%s\n' ")" +
	    std::to_string(uam::remote::kRunnerProtocolVersion) + R"(";; esac
)"));
	UAM_ASSERT(uam::io::WriteTextFile(scp, "#!/bin/sh\nexit 0\n"));
	fs::permissions(ssh, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	fs::permissions(scp, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	const std::string inherited_path =
	    uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar scoped_path("PATH", temp.root.string() + ":" + inherited_path);
	ScopedEnvVar scoped_log("UAM_TEST_BOOTSTRAP_LOG", log.string());
	uam::remote::BootstrapPlan plan;
	std::string error;
	UAM_ASSERT(uam::remote::BuildBootstrapPlan(
	    "linux-lab", "4.5.7", "nonce-1",
	    {{"linux", "x86_64", runner, std::string(64, 'a')}}, plan, &error,
	    "tools/uam"));
	plan.previous_platform = "linux";
	plan.previous_version = "4.4.0";
	plan.previous_runner_directory = "old-tools/uam";
	plan.previous_protocol_version = uam::remote::kRunnerProtocolVersion;
	const uam::remote::BootstrapResult result = ExecuteTestBootstrapPlan(plan);
	UAM_ASSERT(result.ok);
	UAM_ASSERT(uam::remote::FinalizeBootstrapPlan(plan, result, false, &error));

	const std::string commands = uam::io::ReadTextFile(log);
	UAM_ASSERT(commands.find("old-tools/uam/4.4.0/uam-runner") == std::string::npos);
	UAM_ASSERT(commands.find("installed=~/tools/uam/4.5.7/uam-runner") !=
	           std::string::npos);
	UAM_ASSERT(commands.find("\"$installed\" stop --socket ~/tools/uam/uam-4.5.7-p" +
	                         std::to_string(uam::remote::kRunnerProtocolVersion) + ".sock") !=
	           std::string::npos);
}

UAM_TEST(RemoteRunnerBootstrapRollsBackWhenSshLosesActivationAcknowledgement)
{
	TempDir temp("uam-runner-linux-activation-transport-failure");
	const fs::path runner = temp.root / "uam-runner";
	const std::string temp_name = temp.root.filename().string();
	const std::string temp_prefix = "uam-runner-linux-activation-transport-failure-";
	const fs::path remote_home = fs::path("/tmp") / ("uam-" + temp_name.substr(temp_prefix.size()));
	struct RemoteHomeCleanup
	{
		fs::path path;
		~RemoteHomeCleanup()
		{
			std::error_code error;
			fs::remove_all(path, error);
		}
	} remote_home_cleanup{remote_home};
	fs::create_directories(remote_home);
	const fs::path installed = remote_home / "tools/uam/4.5.7/uam-runner";
	const fs::path log = temp.root / "ssh.log";
	const fs::path ssh = temp.root / "ssh";
	const fs::path scp = temp.root / "scp";
	const fs::path sha256sum = temp.root / "sha256sum";
	const std::string new_runner = "#!/bin/sh\ncase \"$1\" in stop|start) exit 0;; --source-fingerprint) echo " + kBootstrapSourceFingerprint + ";; --version) echo 4.5.7;; --protocol-version) echo " +
	    std::to_string(uam::remote::kRunnerProtocolVersion) + ";; esac\n";
	const std::string old_runner = "#!/bin/sh\ncase \"$1\" in stop|start) exit 0;; --version) echo 4.4.0;; --protocol-version) echo " +
	    std::to_string(uam::remote::kRunnerProtocolVersion) + ";; esac\n";
	UAM_ASSERT(uam::io::WriteTextFile(runner, new_runner));
	UAM_ASSERT(WriteBootstrapManifest(runner));
	UAM_ASSERT(uam::io::WriteTextFile(installed, old_runner));
	const fs::path manifest = installed.parent_path() / "uam-runner.manifest.json";
	const fs::path checksum = installed.parent_path() / "uam-runner.sha256";
	UAM_ASSERT(uam::io::WriteTextFile(manifest, "historical manifest bytes\n"));
	UAM_ASSERT(uam::io::WriteTextFile(checksum, "historical checksum bytes\n"));
	fs::permissions(installed, fs::perms::owner_read | fs::perms::owner_write |
	                            fs::perms::owner_exec);
	UAM_ASSERT(uam::io::WriteTextFile(ssh, R"(#!/bin/sh
last=
for arg in "$@"; do last=$arg; done
lock_token=$(python3 -c 'import base64,re,sys
value=sys.argv[1]
if "-EncodedCommand " in value:
 try: value=base64.b64decode(value.rsplit(" ",1)[1]).decode("utf-16-le")
 except Exception: pass
if "-Command " in value:
 match=re.search(r"FromBase64String\(\x27([A-Za-z0-9+/=]+)\x27[)]",value)
 if match: value=base64.b64decode(match.group(1)).decode()
match=re.search(r"UAM_INSTALL_LOCK_READY:[A-Za-z0-9_.-]+",value)
print(match.group(0).split(":")[1] if match else "")' "$last")
if [ -n "$lock_token" ]; then
  printf 'UAM_INSTALL_LOCK_READY:%s\n' "$lock_token"
  IFS= read -r authorization
  test "$authorization" = "UAM_INSTALL_AUTHORIZE:$lock_token" || exit 2
  while IFS= read -r request; do
    request_id=${request%%:*}; request=${request#*:}
    command=$(python3 -c 'import base64,sys; print(base64.b64decode(sys.argv[1]).decode())' "$request")
    case "$last" in *-EncodedCommand*|*FromBase64String*) command="powershell.exe -EncodedCommand $(python3 -c 'import base64,sys; print(base64.b64encode(sys.argv[1].encode("utf-16-le")).decode())' "$command") ";; esac
    output=$("$0" "$command" 2>&1); status=$?
    encoded=$(python3 -c 'import base64,sys; print(base64.b64encode(sys.argv[1].encode()).decode())' "$output")
    printf 'UAM_INSTALL_RESULT:%s:%s:%s\n' "$request_id" "$status" "$encoded"
  done
  exit 0
fi
printf '%s\n' "$last" >> "$UAM_TEST_BOOTSTRAP_LOG"
if [ "$last" = "uname -s && uname -m" ]; then printf 'Linux\nx86_64\n'; exit 0; fi
eval "$last"
status=$?
case "$last" in *': > "$marker"; if mv'*) if [ "$status" -eq 0 ]; then exit 255; fi;; esac
exit "$status"
)"));
	UAM_ASSERT(uam::io::WriteTextFile(scp, R"(#!/bin/sh
previous=
last=
for arg in "$@"; do previous=$last; last=$arg; done
destination=${last#*:}
cp "$previous" "$HOME/$destination"
)"));
	UAM_ASSERT(uam::io::WriteTextFile(sha256sum, "#!/bin/sh\ncat >/dev/null\nexit 0\n"));
	fs::permissions(ssh, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	fs::permissions(scp, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	fs::permissions(sha256sum, fs::perms::owner_read | fs::perms::owner_write |
	                             fs::perms::owner_exec);
	const std::string inherited_path =
	    uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar scoped_path("PATH", temp.root.string() + ":" + inherited_path);
	ScopedEnvVar scoped_home("HOME", remote_home.string());
	ScopedEnvVar scoped_log("UAM_TEST_BOOTSTRAP_LOG", log.string());
	uam::remote::BootstrapPlan plan;
	std::string error;
	UAM_ASSERT(uam::remote::BuildBootstrapPlan(
	    "linux-lab", "4.5.7", "nonce-transport",
	    {{"linux", "x86_64", runner, std::string(64, 'a')}}, plan, &error,
	    "tools/uam"));
	const uam::remote::BootstrapResult result = ExecuteTestBootstrapPlan(plan);
	UAM_ASSERT(!result.ok);
	UAM_ASSERT(result.error.find("Verify and activate runner") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(installed), old_runner);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(manifest), std::string("historical manifest bytes\n"));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(checksum), std::string("historical checksum bytes\n"));
	UAM_ASSERT(!fs::exists(remote_home / "tools/uam/4.5.7/uam-runner.rollback-nonce-transport"));
	UAM_ASSERT(!fs::exists(remote_home / "tools/uam/4.5.7/uam-runner.activation-nonce-transport"));
	const std::string commands = uam::io::ReadTextFile(log);
	UAM_ASSERT(commands.find("rm -f \"$marker\"") != std::string::npos);
	UAM_ASSERT(commands.find("rm -f \"$backup\"") != std::string::npos);
	UAM_ASSERT(commands.find("exit \"$status\"; fi") != std::string::npos);
}

UAM_TEST(RemoteRunnerBootstrapRejectsAnOversizedLinuxSocketBeforeCopy)
{
	TempDir temp("uam-runner-linux-long-socket");
	const fs::path runner = temp.root / "uam-runner";
	const fs::path command_log = temp.root / "ssh.log";
	const fs::path copy_log = temp.root / "scp.log";
	const fs::path ssh = temp.root / "ssh";
	const fs::path scp = temp.root / "scp";
	UAM_ASSERT(uam::io::WriteTextFile(runner, "linux-runner"));
	UAM_ASSERT(WriteBootstrapManifest(runner));
	UAM_ASSERT(uam::io::WriteTextFile(ssh, R"(#!/bin/sh
last=
for arg in "$@"; do last=$arg; done
lock_token=$(python3 -c 'import base64,re,sys
value=sys.argv[1]
if "-EncodedCommand " in value:
 try: value=base64.b64decode(value.rsplit(" ",1)[1]).decode("utf-16-le")
 except Exception: pass
if "-Command " in value:
 match=re.search(r"FromBase64String\(\x27([A-Za-z0-9+/=]+)\x27[)]",value)
 if match: value=base64.b64decode(match.group(1)).decode()
match=re.search(r"UAM_INSTALL_LOCK_READY:[A-Za-z0-9_.-]+",value)
print(match.group(0).split(":")[1] if match else "")' "$last")
if [ -n "$lock_token" ]; then
  printf 'UAM_INSTALL_LOCK_READY:%s\n' "$lock_token"
  IFS= read -r authorization
  test "$authorization" = "UAM_INSTALL_AUTHORIZE:$lock_token" || exit 2
  while IFS= read -r request; do
    request_id=${request%%:*}; request=${request#*:}
    command=$(python3 -c 'import base64,sys; print(base64.b64decode(sys.argv[1]).decode())' "$request")
    case "$last" in *-EncodedCommand*|*FromBase64String*) command="powershell.exe -EncodedCommand $(python3 -c 'import base64,sys; print(base64.b64encode(sys.argv[1].encode("utf-16-le")).decode())' "$command") ";; esac
    output=$("$0" "$command" 2>&1); status=$?
    encoded=$(python3 -c 'import base64,sys; print(base64.b64encode(sys.argv[1].encode()).decode())' "$output")
    printf 'UAM_INSTALL_RESULT:%s:%s:%s\n' "$request_id" "$status" "$encoded"
  done
  exit 0
fi
printf '%s\n' "$last" >> "$UAM_TEST_BOOTSTRAP_LOG"
case "$last" in
  "uname -s && uname -m") printf 'Linux\nx86_64\n' ;;
  *'root="$HOME/'*) HOME="$UAM_TEST_RECOVERY_HOME" /bin/sh -c "$last" ;;
  *'socket="$HOME/'*) HOME="$UAM_TEST_LONG_HOME" /bin/sh -c "$last" ;;
  *) exit 9 ;;
esac
)"));
	UAM_ASSERT(uam::io::WriteTextFile(
	    scp, "#!/bin/sh\nprintf 'copied' > \"$UAM_TEST_COPY_LOG\"\n"));
	fs::permissions(ssh, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	fs::permissions(scp, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	const std::string inherited_path =
	    uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar scoped_path("PATH", temp.root.string() + ":" + inherited_path);
	ScopedEnvVar scoped_command_log("UAM_TEST_BOOTSTRAP_LOG", command_log.string());
	ScopedEnvVar scoped_copy_log("UAM_TEST_COPY_LOG", copy_log.string());
	ScopedEnvVar scoped_long_home("UAM_TEST_LONG_HOME", "/" + std::string(128, 'a'));
	const fs::path recovery_home = temp.root / "recovery-home";
	fs::create_directories(recovery_home);
	ScopedEnvVar scoped_recovery_home("UAM_TEST_RECOVERY_HOME", recovery_home.string());
	uam::remote::BootstrapPlan plan;
	std::string error;
	UAM_ASSERT(uam::remote::BuildBootstrapPlan(
	    "linux-lab", "4.9.0-alpha-8", "nonce-1",
	    {{"linux", "x86_64", runner, std::string(64, 'a')}}, plan, &error,
	    "tools/uam"));
	const fs::path log = temp.root / "diagnostic.log";
	UAM_ASSERT(uam::diagnostics::StartFileLog(log, error, 0));
	struct StopLog { ~StopLog() { uam::diagnostics::StopFileLog(); } } stop_log;
	const uam::remote::BootstrapResult result = ExecuteTestBootstrapPlan(plan);
	UAM_ASSERT(!result.ok);
	// The user sees one line; the helper's own reason stays in the diagnostic log.
	UAM_ASSERT(result.error.find("Remote setup step failed") != std::string::npos);
	uam::diagnostics::FlushFileLog();
	UAM_ASSERT(uam::io::ReadTextFile(log).find("runner socket path too long") != std::string::npos);
	UAM_ASSERT(!uam::paths::PathExistsNoThrow(copy_log));
	const std::string commands = uam::io::ReadTextFile(command_log);
	UAM_ASSERT(commands.find("socket=\"$HOME/tools/uam/") != std::string::npos);
	UAM_ASSERT(commands.find("mkdir -p") == std::string::npos);
}

UAM_TEST(WindowsBootstrapLockFitsOpenSshCommandLimit)
{
	uam::remote::BootstrapPlan plan;
	plan.ssh_alias = "windows-lab";
	plan.version = std::string(64, 'v');
	plan.nonce = std::string(64, 'n');
	plan.runner_directory = std::string(240, 'd');
	const std::vector<std::string> argv = uam::remote::BuildBootstrapLockArgv(plan, "windows");
	uam_test::bootstrap_command_checks::WindowsLock(plan, argv);
}

UAM_TEST(RemoteRunnerBootstrapSelectsAndHardensTheWindowsArtifact)
{
	TempDir temp("uam-runner-windows-bootstrap");
	const fs::path runner = temp.root / "uam-runner.exe";
	const fs::path log = temp.root / "ssh.log";
	const fs::path ssh = temp.root / "ssh";
	const fs::path scp = temp.root / "scp";
	UAM_ASSERT(uam::io::WriteTextFile(runner, "windows-runner"));
	UAM_ASSERT(WriteBootstrapManifest(runner));
	UAM_ASSERT(uam::io::WriteTextFile(ssh, R"(#!/bin/sh
last=
for arg in "$@"; do last=$arg; done
lock_token=$(python3 -c 'import base64,re,sys
value=sys.argv[1]
if "-EncodedCommand " in value:
 try: value=base64.b64decode(value.rsplit(" ",1)[1]).decode("utf-16-le")
 except Exception: pass
if "-Command " in value:
 match=re.search(r"FromBase64String\(\x27([A-Za-z0-9+/=]+)\x27[)]",value)
 if match: value=base64.b64decode(match.group(1)).decode()
match=re.search(r"UAM_INSTALL_LOCK_READY:[A-Za-z0-9_.-]+",value)
print(match.group(0).split(":")[1] if match else "")' "$last")
if [ -n "$lock_token" ]; then
  printf 'UAM_INSTALL_LOCK_READY:%s\r\n' "$lock_token"
  # Windows guard cannot exchange live PowerShell stdin requests.
  while IFS= read -r request; do exit 7; done
  exit 0
fi
printf '%s\n' "$last" >> "$UAM_TEST_BOOTSTRAP_LOG"
python3 -c 'import base64,re,sys
match=re.search(r"FromBase64String\(\x27([A-Za-z0-9+/=]+)\x27[)]",sys.argv[1])
if match:
 value=base64.b64decode(match.group(1)).decode()
 receipt=re.search(r"UAM_INSTALL_COMMITTED:[A-Za-z0-9_.-]+",value)
 if receipt: print(receipt.group(0))' "$last"
case "$last" in
  "uname -s && uname -m") exit 1 ;;
  *-EncodedCommand*)
    decoded=$(python3 -c 'import base64,sys;print(base64.b64decode(sys.argv[1]).decode("utf-16-le"))' "${last##* }")
    case "$decoded" in *PROCESSOR_ARCHITECTURE*) printf 'Windows\nAMD64\n';; *--version*) printf '4.5.7\n';; *--protocol-version*) printf '%s\n' ")" +
	    std::to_string(uam::remote::kRunnerProtocolVersion) + R"(";; esac
    ;;
esac
)"));
	UAM_ASSERT(uam::io::WriteTextFile(scp, "#!/bin/sh\nexit 0\n"));
	fs::permissions(ssh, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	fs::permissions(scp, fs::perms::owner_read | fs::perms::owner_write |
	                         fs::perms::owner_exec);
	const std::string inherited_path =
	    uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar scoped_path("PATH", temp.root.string() + ":" + inherited_path);
	ScopedEnvVar scoped_log("UAM_TEST_BOOTSTRAP_LOG", log.string());
	uam::remote::BootstrapPlan plan;
	std::string error;
	UAM_ASSERT(uam::remote::BuildBootstrapPlan(
	    "windows-lab", "4.5.7", "nonce-1",
	    {{"windows", "x86_64", runner, std::string(64, 'a')}}, plan, &error,
	    "tools/uam"));
	plan.previous_platform = "windows";
	plan.previous_version = "4.4.0";
	plan.previous_runner_directory = "old-tools/uam";
	plan.previous_protocol_version = uam::remote::kRunnerProtocolVersion;
	const uam::remote::BootstrapResult result =
	    ExecuteTestBootstrapPlan(plan);
	UAM_ASSERT(result.ok);
	UAM_ASSERT_EQ(result.platform, std::string("windows"));
	UAM_ASSERT_EQ(result.architecture, std::string("x86_64"));
	UAM_ASSERT(uam::remote::FinalizeBootstrapPlan(plan, result, true, &error));
	const std::string commands = uam::io::ReadTextFile(log);
	UAM_ASSERT(commands.find("-EncodedCommand") != std::string::npos);
	UAM_ASSERT(commands.find("-Command \"& ([scriptblock]::Create") != std::string::npos);
	std::string decoded_commands;
	std::istringstream command_lines(commands);
	for (std::string command; std::getline(command_lines, command);)
	{
		// Windows OpenSSH runs each command through cmd.exe, which stops at 8191 characters.
		UAM_ASSERT(command.size() < 8000);
		const std::string marker = "-EncodedCommand ";
		const std::size_t offset = command.find(marker);
		if (offset != std::string::npos)
		{
			std::string utf16_le;
			UAM_ASSERT(uam::base64::Decode(command.substr(offset + marker.size()), utf16_le));
			for (std::size_t index = 0; index + 1 < utf16_le.size(); index += 2)
				decoded_commands.push_back(utf16_le[index]);
		}
		else
		{
			const std::string utf8_marker = "FromBase64String('";
			const std::size_t begin = command.find(utf8_marker);
			if (begin == std::string::npos) continue;
			const std::size_t start = begin + utf8_marker.size();
			const std::size_t end = command.find("'", start);
			std::string utf8;
			UAM_ASSERT(uam::base64::Decode(command.substr(start, end - start), utf8));
			decoded_commands += utf8;
		}
		decoded_commands.push_back('\n');
	}
	uam_test::bootstrap_command_checks::WindowsArtifact(plan, decoded_commands);
	// Activation retires the host's other idle helpers in its own command after the commit, keeping both under cmd.exe's limit.
	const std::size_t commit = decoded_commands.rfind("UAM_INSTALL_COMMITTED:nonce-1");
	const std::size_t retire = decoded_commands.find("$uamCurrent=(Join-Path $HOME 'tools/uam/4.5.7')+'/uam-runner.exe';");
	UAM_ASSERT(commit != std::string::npos && retire != std::string::npos && commit < retire);
	UAM_ASSERT(decoded_commands.find('\n', commit) < retire);
	UAM_ASSERT(decoded_commands.find("UAM_HELPER_RETIRED:", commit) > decoded_commands.find('\n', commit));
	UAM_ASSERT(decoded_commands.find("UAM_HELPER_RETIRED:", retire) != std::string::npos);
	UAM_ASSERT(commands.find(runner.string()) == std::string::npos);
}
#endif

UAM_TEST(RemoteRunnerClientRoundTripsThroughTheRealBridgeProcess)
{
	const fs::path test_executable =
	    PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath();
	const fs::path runner = test_executable.parent_path() /
#if defined(_WIN32)
	                        "uam-runner.exe";
#else
	                        "uam-runner";
#endif
	UAM_ASSERT(fs::exists(runner));
	uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
	                                 {uam::paths::Utf8PathString(runner), "bridge-direct"});
	std::string error;
	UAM_ASSERT(client.Connect(&error));
	TempDir upload("uam-runner-upload");
	const fs::path workspace = upload.root / uam::paths::PathFromUtf8("r\xc3\xa9sum\xc3\xa9-\xe9\xa1\xb9\xe7\x9b\xae");
	fs::create_directories(workspace);
	UAM_ASSERT(uam::io::WriteTextFile(workspace / "cwd-marker.txt", "bridge-ok"));
#if !defined(_WIN32)
	const std::vector<std::string> arguments = {"/bin/cat", "cwd-marker.txt"};
#elif defined(_WIN32)
	const std::vector<std::string> arguments = {"cmd.exe", "/d", "/s", "/c", "type cwd-marker.txt"};
#endif
	UAM_ASSERT(client.StartProcess("bridge-session", workspace, arguments, {},
	                               &error));
	std::string output;
	bool exited = false;
	for (int attempt = 0; attempt < 100 && !exited; ++attempt)
	{
		uam::remote::ProcessPollResult polled;
		UAM_ASSERT(client.PollProcess("bridge-session", polled, &error));
		output += polled.standard_output;
		UAM_ASSERT(client.AcknowledgeProcessOutput("bridge-session", polled, &error));
		exited = !polled.running;
		if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(exited);
	UAM_ASSERT_EQ(output, std::string("bridge-ok"));
	UAM_ASSERT(client.RemoveProcess("bridge-session", &error));
	const fs::path nested = workspace / uam::paths::PathFromUtf8("caf\xc3\xa9-\xe6\x96\x87\xe6\xa1\xa3");
	const fs::path uploaded = nested / uam::paths::PathFromUtf8("pi\xc3\xa8" "ce-\xe9\x99\x84\xe4\xbb\xb6.txt");
	UAM_ASSERT(client.UploadFile("upload-1", uploaded, "attachment-ok", &error));
	std::string uploaded_bytes;
	UAM_ASSERT(uam::io::TryReadBinaryFile(uploaded, uploaded_bytes));
	UAM_ASSERT_EQ(uploaded_bytes, std::string("attachment-ok"));
	const fs::path copied = nested / uam::paths::PathFromUtf8("copi\xc3\xa9-\xe5\x89\xaf\xe6\x9c\xac.txt");
	UAM_ASSERT(client.CopyFile("copy-1", uploaded, copied, false, &error));
	UAM_ASSERT(uam::io::TryReadBinaryFile(copied, uploaded_bytes));
	UAM_ASSERT_EQ(uploaded_bytes, std::string("attachment-ok"));
	UAM_ASSERT(!client.CopyFile("copy-2", uploaded, copied, false, &error));
	UAM_ASSERT(client.CopyFile("copy-3", uploaded, copied, true, &error));
	UAM_ASSERT(!client.UploadFile("upload-2", uploaded, "must-not-overwrite", &error));
	UAM_ASSERT(uam::io::TryReadBinaryFile(uploaded, uploaded_bytes));
	UAM_ASSERT_EQ(uploaded_bytes, std::string("attachment-ok"));
	uam::remote::DirectoryListing listing;
	UAM_ASSERT(client.ListDirectories(workspace, listing, &error));
	UAM_ASSERT_EQ(listing.directory, uam::paths::Utf8PathString(workspace));
	UAM_ASSERT_EQ(listing.directories.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(listing.directories.front().first, uam::paths::Utf8PathString(nested.filename()));
	UAM_ASSERT_EQ(listing.directories.front().second, uam::paths::Utf8PathString(nested));
	UAM_ASSERT(client.RemoveFile("remove-copy", copied, &error));
	UAM_ASSERT(!fs::exists(copied));
	UAM_ASSERT(client.RemoveFile("remove-upload", uploaded, &error));
	UAM_ASSERT(!fs::exists(uploaded));
	client.Disconnect();
}

UAM_TEST(RemoteRunnerRejectsIncompleteOrCorruptFileUploadsWithoutPublishingThem)
{
	TempDir temp("uam-runner-upload-validation");
	uam::remote::RunnerState state;
	const auto request = [&](std::string id, nlohmann::json body)
	{
		body["id"] = std::move(id);
		return uam::remote::HandleRunnerRequest(body, "test-version", &state);
	};
	const fs::path target = temp.root / "attachment.txt";
	UAM_ASSERT(request("begin", {{"type", "file.begin"}, {"uploadId", "upload-bad"},
	                              {"path", target.string()}, {"size", 4},
	                              {"digest", "0000000000000000"}})
	               .value("ok", false));
	UAM_ASSERT(request("write", {{"type", "file.write"}, {"uploadId", "upload-bad"},
	                              {"dataBase64", uam::base64::Encode("data")}})
	               .value("ok", false));
	const nlohmann::json commit = request(
	    "commit", {{"type", "file.commit"}, {"uploadId", "upload-bad"}});
	UAM_ASSERT(!commit.value("ok", true));
	UAM_ASSERT_EQ(commit["error"].value("code", ""), std::string("digest_mismatch"));
	UAM_ASSERT(!fs::exists(target));
	UAM_ASSERT(request("abort", {{"type", "file.abort"}, {"uploadId", "upload-bad"}})
	               .value("ok", false));
	UAM_ASSERT(!fs::exists(temp.root / ".uam-upload-upload-bad.tmp"));
}

UAM_TEST(RemoteAttachmentUploadDeliversALargeBinaryFileCompleteOrFailsVisibly)
{
	const fs::path runner = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().parent_path() /
#if defined(_WIN32)
	                        "uam-runner.exe";
#else
	                        "uam-runner";
#endif
	UAM_ASSERT(fs::exists(runner));
	TempDir temp("uam-attachment-upload");
	// Every byte value, and a length that ends partway through a 256 KiB transfer chunk.
	std::string video(3 * 1024 * 1024 + 17, '\0');
	for (std::size_t index = 0; index < video.size(); ++index) video[index] = static_cast<char>((index * 131 + index / 251) & 0xff);
	const fs::path source = temp.root / "clip.MOV";
	UAM_ASSERT(uam::io::WriteBinaryFile(source, video));

	// The shared staging loader: a path attachment loads whole, and a hollow inline payload never reaches a host.
	std::string bytes;
	std::string error;
	int status = 0;
	UAM_ASSERT(uam::attachment_payload::Load({{"path", source.string()}, {"size", 1}}, uam::paths::Utf8PathString(source), bytes, status, error));
	UAM_ASSERT(bytes == video);
	std::string refused;
	// What the composer sent for a video too large for the browser to read: no data, and the real size.
	UAM_ASSERT(!uam::attachment_payload::Load({{"dataBase64", ""}, {"size", video.size()}}, "", refused, status, error));
	UAM_ASSERT_EQ(status, 400);
	UAM_ASSERT(error.find("empty") != std::string::npos);
	UAM_ASSERT(!uam::attachment_payload::Load({{"dataBase64", ""}}, "", refused, status, error));
	UAM_ASSERT(!uam::attachment_payload::Load({{"dataBase64", uam::base64::Encode("part")}, {"size", video.size()}}, "", refused, status, error));
	UAM_ASSERT(error.find("incompletely") != std::string::npos);
	UAM_ASSERT(uam::attachment_payload::Load({{"dataBase64", uam::base64::Encode("part")}}, "", refused, status, error));
	// A file that really is empty stays attachable on both routes.
	UAM_ASSERT(uam::io::WriteBinaryFile(temp.root / "empty.txt", ""));
	UAM_ASSERT(uam::attachment_payload::Load(nlohmann::json::object(), uam::paths::Utf8PathString(temp.root / "empty.txt"), refused, status, error));
	UAM_ASSERT(uam::attachment_payload::Load({{"dataBase64", ""}, {"size", 0u}}, "", refused, status, error));

	{
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, {uam::paths::Utf8PathString(runner), "bridge-direct"});
		UAM_ASSERT(client.Connect(&error));
		const fs::path target = temp.root / "workspace" / ".UAM" / "attachments" / "chat-1" / "0-clip.MOV";
		UAM_ASSERT(client.UploadFile("attachment-large", target, bytes, &error));
		std::string arrived;
		UAM_ASSERT(uam::io::TryReadBinaryFile(target, arrived));
		UAM_ASSERT_EQ(fs::file_size(target), static_cast<std::uintmax_t>(video.size()));
		UAM_ASSERT(arrived == video);
		// A refused upload names its cause and leaves the published copy untouched.
		error.clear();
		UAM_ASSERT(!client.UploadFile("attachment-again", target, "other", &error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT_EQ(fs::file_size(target), static_cast<std::uintmax_t>(video.size()));
		client.Disconnect();
	}
#if !defined(_WIN32)
	const std::string executable = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string();
	// A host that publishes fewer bytes than were sent (a full disk, say) must fail the upload and have the copy removed.
	const fs::path requests = temp.root / "requests.log";
	{
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, {executable, "--uam-test-runner-result", R"({"path":"/remote/clip.MOV","size":0})", requests.string(), "--without-central-config"});
		UAM_ASSERT(client.Connect(&error));
		error.clear();
		UAM_ASSERT(!client.UploadFile("attachment-short", "/remote/clip.MOV", "video-bytes", &error));
		UAM_ASSERT(error.find("incomplete on the host (0 of 11 bytes)") != std::string::npos);
		const std::string seen = uam_test::ReadFile(requests);
		UAM_ASSERT(seen.find("file.commit") < seen.find("file.remove"));
	}
	// A helper from before the size report keeps working on its own commit check.
	{
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, {executable, "--uam-test-runner-result", R"({"path":"/remote/clip.MOV"})"});
		UAM_ASSERT(client.Connect(&error));
		UAM_ASSERT(client.UploadFile("attachment-older-helper", "/remote/clip.MOV", "video-bytes", &error));
	}
#endif
}

UAM_TEST(RemovingAnUnsentAttachmentDiscardsOnlyACopyNothingReferences)
{
	using namespace uam::staged_attachment_discard;
	const std::string copy = ".UAM/attachments/chat-1/1-0-clip.MOV";
	// Only a file directly inside this chat's staging folder qualifies: never a directory reference or another chat's copy.
	UAM_ASSERT(IsStagedCopyPath(copy, "chat-1"));
	UAM_ASSERT(IsStagedCopyPath(".UAM\\attachments\\chat-1\\1-0-clip.MOV", "chat-1"));
	for (const char* refused : {"/Users/me/Documents", "C:\\Users\\me\\Documents", ".UAM/attachments/chat-2/1-0-clip.MOV", ".UAM/attachments/chat-1/", ".UAM/attachments/chat-1/..",
	                            ".UAM/attachments/chat-1/sub/file", ".UAM/attachments/chat-1/../../secret", "x/.UAM/attachments/chat-1/file", ""})
		UAM_ASSERT(!IsStagedCopyPath(refused, "chat-1"));
	UAM_ASSERT(!IsStagedCopyPath(copy, ""));

	uam::AppState app;
	ChatSession chat;
	chat.id = "chat-1";
	app.chats.push_back(chat);
	UAM_ASSERT(!IsReferenced(app, copy));
	MessageAttachment attachment;
	attachment.path = ".UAM\\attachments\\chat-1\\1-0-clip.MOV";
	// A sent message, a recorded link, a queued prompt and a branch each keep the copy.
	Message sent;
	sent.attachments = {attachment};
	app.chats[0].messages.push_back(sent);
	UAM_ASSERT(IsReferenced(app, copy));
	app.chats[0].messages.clear();
	UAM_ASSERT(!IsReferenced(app, copy));
	app.chats[0].linked_files = {copy};
	UAM_ASSERT(IsReferenced(app, copy));
	app.chats[0].linked_files.clear();
	uam::AcpQueuedUserPromptState queued;
	queued.attachments = {attachment};
	app.chats[0].acp_queued_prompts.push_back(queued);
	UAM_ASSERT(IsReferenced(app, copy));
	app.chats[0].acp_queued_prompts.clear();
	ChatSession branch;
	branch.id = "chat-branch";
	branch.linked_files = {copy};
	app.chats.push_back(branch);
	UAM_ASSERT(IsReferenced(app, copy));
	UAM_ASSERT(!IsReferenced(app, ".UAM/attachments/chat-1/2-0-other.MOV"));

	// Only a copy staged in this run that no send has named may be discarded, and only once.
	const std::string staged = ".UAM/attachments/chat-1/3-0-new.MOV";
	UAM_ASSERT(!ExchangeUnsent(staged, Unsent::TakeForDiscard)); // Never staged here, e.g. a draft restored after a restart.
	UAM_ASSERT(ExchangeUnsent(".UAM\\attachments\\chat-1\\3-0-new.MOV", Unsent::Stage));
	UAM_ASSERT(ExchangeUnsent(staged, Unsent::TakeForDiscard));
	UAM_ASSERT(!ExchangeUnsent(staged, Unsent::TakeForDiscard));
	// A send that names the copy, even one still preparing or later refused, keeps it for good.
	UAM_ASSERT(ExchangeUnsent(staged, Unsent::Stage));
	UAM_ASSERT(ExchangeUnsent(staged, Unsent::Submit));
	UAM_ASSERT(!ExchangeUnsent(staged, Unsent::TakeForDiscard));
}

UAM_TEST(LargeAttachmentStreamsFromDiskCompleteWithProgressOrFailsVisibly)
{
	const fs::path runner = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().parent_path() /
#if defined(_WIN32)
	                        "uam-runner.exe";
#else
	                        "uam-runner";
#endif
	UAM_ASSERT(fs::exists(runner));
	TempDir temp("uam-attachment-stream");
	// Larger than the in-memory limit and not a whole number of transfer chunks.
	const std::uintmax_t size = uam::attachment_payload::kMaxBytes + 5 * 1024 * 1024 + 123;
	const fs::path source = temp.root / "clip.MOV";
	{
		std::ofstream out(source, std::ios::binary);
		std::string block(1024 * 1024, '\0');
		for (std::uintmax_t written = 0; written < size;)
		{
			for (std::size_t index = 0; index < block.size(); ++index) block[index] = static_cast<char>((written + index * 7 + index / 255) & 0xff);
			const std::size_t count = static_cast<std::size_t>(std::min<std::uintmax_t>(block.size(), size - written));
			out.write(block.data(), static_cast<std::streamsize>(count));
			written += count;
		}
	}
	UAM_ASSERT_EQ(fs::file_size(source), size);
	const auto same_bytes = [&source](const fs::path& other)
	{
		std::ifstream a(source, std::ios::binary), b(other, std::ios::binary);
		std::string left(1024 * 1024, '\0'), right(1024 * 1024, '\0');
		while (a && b)
		{
			a.read(left.data(), static_cast<std::streamsize>(left.size()));
			b.read(right.data(), static_cast<std::streamsize>(right.size()));
			if (a.gcount() != b.gcount() || std::memcmp(left.data(), right.data(), static_cast<std::size_t>(a.gcount())) != 0) return false;
		}
		return a.eof() && b.eof();
	};

	// Only a path file over the in-memory limit takes the streamed route; inline data never does.
	fs::path resolved;
	std::uintmax_t resolved_size = 0;
	int status = 0;
	std::string error;
	UAM_ASSERT(uam::attachment_payload::IsStreamedSource(nlohmann::json::object(), uam::paths::Utf8PathString(source), resolved, resolved_size, status, error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT_EQ(resolved_size, size);
	UAM_ASSERT(uam::io::WriteBinaryFile(temp.root / "small.txt", "small"));
	UAM_ASSERT(!uam::attachment_payload::IsStreamedSource(nlohmann::json::object(), uam::paths::Utf8PathString(temp.root / "small.txt"), resolved, resolved_size, status, error));
	UAM_ASSERT(!uam::attachment_payload::IsStreamedSource({{"dataBase64", "eA=="}}, uam::paths::Utf8PathString(source), resolved, resolved_size, status, error));

	// Local workspace copy: complete, with progress that ends at the total, and nothing left behind on failure.
	std::vector<std::uintmax_t> local_progress;
	const fs::path local_target = temp.root / "workspace" / "clip.MOV";
	fs::create_directories(local_target.parent_path());
	UAM_ASSERT(uam::attachment_payload::CopyStreamed(source, local_target, size, [&](const std::uintmax_t copied, const std::uintmax_t total) { UAM_ASSERT_EQ(total, size); local_progress.push_back(copied); }, error));
	UAM_ASSERT(same_bytes(local_target));
	UAM_ASSERT(local_progress.size() > 1 && std::ranges::is_sorted(local_progress) && local_progress.back() == size);
	const fs::path short_target = temp.root / "workspace" / "short.MOV";
	UAM_ASSERT(!uam::attachment_payload::CopyStreamed(source, short_target, size + 1, {}, error));
	UAM_ASSERT(error.find("incompletely") != std::string::npos);
	UAM_ASSERT(!fs::exists(short_target));
	// A source larger than the size it was admitted with stops early instead of filling the disk.
	UAM_ASSERT(!uam::attachment_payload::CopyStreamed(source, short_target, 3 * 1024 * 1024, {}, error));
	UAM_ASSERT(error.find("changed while") != std::string::npos);
	UAM_ASSERT(!fs::exists(short_target));
	// Removing the chip cancels a running copy and leaves nothing behind.
	UAM_ASSERT(!uam::attachment_payload::ExchangeCanceled("att-removed", false));
	UAM_ASSERT(uam::attachment_payload::ExchangeCanceled("att-removed", true));
	UAM_ASSERT(!uam::attachment_payload::CopyStreamed(source, short_target, size, {}, error, [] { return uam::attachment_payload::ExchangeCanceled("att-removed", false); }));
	UAM_ASSERT(error.find("canceled") != std::string::npos);
	UAM_ASSERT(!fs::exists(short_target));
	// Shutting down cancels every running copy the same way.
	uam::attachment_payload::ShuttingDown().store(true);
	const bool copied_during_shutdown = uam::attachment_payload::CopyStreamed(source, short_target, size, {}, error, [] { return uam::attachment_payload::ExchangeCanceled("att-other", false); });
	uam::attachment_payload::ShuttingDown().store(false);
	UAM_ASSERT(!copied_during_shutdown);
	UAM_ASSERT(!fs::exists(short_target));

	{
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, {uam::paths::Utf8PathString(runner), "bridge-direct"});
		UAM_ASSERT(client.Connect(&error));
		const fs::path target = temp.root / "host" / ".UAM" / "attachments" / "chat-1" / "0-clip.MOV";
		std::vector<std::uintmax_t> progress;
		UAM_ASSERT(client.UploadFileFromPath("attachment-stream", target, source, [&](const std::uintmax_t sent, const std::uintmax_t total) { UAM_ASSERT_EQ(total, size); progress.push_back(sent); }, &error));
		UAM_ASSERT_EQ(fs::file_size(target), size);
		UAM_ASSERT(same_bytes(target));
		UAM_ASSERT(progress.size() > 100 && std::ranges::is_sorted(progress) && progress.back() == size);
		// A cancel between chunks stops the upload, and the helper drops its partial file.
		std::stop_source cancel;
		const fs::path canceled_target = temp.root / "host" / "canceled.MOV";
		UAM_ASSERT(!client.UploadFileFromPath("attachment-canceled", canceled_target, source, [&cancel](const std::uintmax_t sent, std::uintmax_t) { if (sent > 1024 * 1024) cancel.request_stop(); }, &error, cancel.get_token()));
		UAM_ASSERT(!fs::exists(canceled_target));
		UAM_ASSERT(!fs::exists(temp.root / "host" / ".uam-upload-attachment-canceled.tmp"));
		// A refused upload names its cause and publishes nothing.
		error.clear();
		UAM_ASSERT(!client.UploadFileFromPath("attachment-missing", temp.root / "host" / "missing.MOV", temp.root / "absent.MOV", {}, &error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT(!fs::exists(temp.root / "host" / "missing.MOV"));
		client.Disconnect();
	}

	// The helper states its limit, and refuses a declared size beyond it before any byte is written.
	uam::remote::RunnerState state;
	const nlohmann::json hello = uam::remote::HandleRunnerRequest({{"id", "1"}, {"type", "hello"}, {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "n"}}, "test-version", &state);
	UAM_ASSERT_EQ(hello["capabilities"].value("maxUploadBytes", std::uintmax_t{0}), uam::remote::kMaxUploadBytes);
	UAM_ASSERT_EQ(uam::remote::kMaxUploadBytes, uam::attachment_payload::kMaxStreamedBytes);
	const nlohmann::json oversized = uam::remote::HandleRunnerRequest({{"id", "2"}, {"type", "file.begin"}, {"uploadId", "upload-oversized"},
	    {"path", (temp.root / "host" / "oversized.bin").string()}, {"size", uam::remote::kMaxUploadBytes + 1}, {"digest", "0000000000000000"}}, "test-version", &state);
	UAM_ASSERT(!oversized.value("ok", true));
	UAM_ASSERT(!fs::exists(temp.root / "host" / ".uam-upload-upload-oversized.tmp"));
#if !defined(_WIN32)
	// A helper from before large uploads is never sent a file over its 25 MB limit; the user is told to update it.
	{
		const std::string executable = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string();
		const fs::path requests = temp.root / "requests.log";
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, {executable, "--uam-test-runner-result", R"({"legacyUploadLimit":true})", requests.string(), "--without-central-config"});
		UAM_ASSERT(client.Connect(&error));
		error.clear();
		UAM_ASSERT(!client.UploadFileFromPath("attachment-legacy", "/remote/clip.MOV", source, {}, &error));
		UAM_ASSERT(error.find("Update the SSH helper") != std::string::npos);
		UAM_ASSERT(uam_test::ReadFile(requests).find("file.begin") == std::string::npos);
	}
#endif
}

UAM_TEST(RemoteRunnerConcurrentProcessRemovalHasExactlyOneOwner)
{
	uam::remote::RunnerState state;
	const auto request = [&](std::string id, nlohmann::json body)
	{
		body["id"] = std::move(id);
		body["controlToken"] = kProcessControlToken;
		return uam::remote::HandleRunnerRequest(body, "test-version", &state);
	};
#if defined(_WIN32)
	const std::vector<std::string> arguments = {
	    "cmd.exe", "/d", "/s", "/c", "ping -n 30 127.0.0.1 >nul"};
#else
	const std::vector<std::string> arguments = {"/bin/sh", "-c", "sleep 30"};
#endif
	UAM_ASSERT(request("start", {{"type", "process.start"}, {"sessionId", "remove-race"},
	                             {"cwd", fs::temp_directory_path().string()},
	                             {"argv", arguments}})
	               .value("ok", false));
	const nlohmann::json forged_stop = uam::remote::HandleRunnerRequest(
	    {{"id", "forged-stop"}, {"type", "process.stop"},
	     {"sessionId", "remove-race"}, {"controlToken", "wrong-token"}},
	    "test-version", &state);
	UAM_ASSERT(!forged_stop.value("ok", true));
	UAM_ASSERT_EQ(forged_stop["error"].value("code", ""), std::string("unauthorized"));
	UAM_ASSERT(request("stop", {{"type", "process.stop"}, {"sessionId", "remove-race"}})
	               .value("ok", false));

	constexpr std::size_t request_count = 16;
	std::atomic<std::size_t> ready{0};
	std::atomic<bool> start{false};
	std::vector<nlohmann::json> results(request_count);
	std::vector<std::jthread> workers;
	workers.reserve(request_count);
	for (std::size_t index = 0; index < request_count; ++index)
	{
		workers.emplace_back([&, index]
		{
			ready.fetch_add(1, std::memory_order_release);
			while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
			results[index] = request(
			    "remove-" + std::to_string(index),
			    {{"type", "process.remove"}, {"sessionId", "remove-race"}});
		});
	}
	while (ready.load(std::memory_order_acquire) != request_count) std::this_thread::yield();
	start.store(true, std::memory_order_release);
	workers.clear();

	std::size_t successes = 0;
	for (const nlohmann::json& result : results)
	{
		if (result.value("ok", false))
		{
			++successes;
			continue;
		}
		UAM_ASSERT_EQ(result["error"].value("code", ""), std::string("session_not_found"));
	}
	UAM_ASSERT_EQ(successes, static_cast<std::size_t>(1));
}

UAM_TEST(RemoteRunnerConcurrentUploadFinalizationRejectsLateRequestsAndLeavesNoTemporaryFile)
{
	TempDir temp("uam-runner-upload-race");
	uam::remote::RunnerState state;
	const auto request = [&](std::string id, nlohmann::json body)
	{
		body["id"] = std::move(id);
		return uam::remote::HandleRunnerRequest(body, "test-version", &state);
	};
	const std::string bytes = "data";
	const fs::path target = temp.root / "attachment.txt";
	const fs::path temporary = temp.root / ".uam-upload-upload-race.tmp";
	UAM_ASSERT(request("begin", {{"type", "file.begin"}, {"uploadId", "upload-race"},
	                             {"path", target.string()}, {"size", bytes.size()},
	                             {"digest", uam::hashing::Hex64Padded(
	                                            uam::hashing::Fnv1a64(bytes))}})
	               .value("ok", false));
	UAM_ASSERT(request("write", {{"type", "file.write"}, {"uploadId", "upload-race"},
	                             {"dataBase64", uam::base64::Encode(bytes)}})
	               .value("ok", false));

	constexpr std::size_t request_count = 16;
	std::atomic<std::size_t> ready{0};
	std::atomic<bool> start{false};
	std::vector<nlohmann::json> results(request_count);
	std::vector<std::jthread> workers;
	workers.reserve(request_count);
	for (std::size_t index = 0; index < request_count; ++index)
	{
		workers.emplace_back([&, index]
		{
			ready.fetch_add(1, std::memory_order_release);
			while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
			results[index] = request(
			    "finish-" + std::to_string(index),
			    {{"type", index % 2 == 0 ? "file.commit" : "file.abort"},
			     {"uploadId", "upload-race"}});
		});
	}
	while (ready.load(std::memory_order_acquire) != request_count) std::this_thread::yield();
	start.store(true, std::memory_order_release);
	workers.clear();

	std::size_t successes = 0;
	bool committed = false;
	for (std::size_t index = 0; index < results.size(); ++index)
	{
		if (results[index].value("ok", false))
		{
			++successes;
			committed = index % 2 == 0;
			continue;
		}
		const std::string code = results[index]["error"].value("code", "");
		UAM_ASSERT(code == "upload_finished" || code == "upload_not_found");
	}
	UAM_ASSERT_EQ(successes, static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(fs::exists(target), committed);
	if (committed) UAM_ASSERT_EQ(uam::io::ReadTextFile(target), bytes);
	UAM_ASSERT(!fs::exists(temporary));

	for (const std::string_view type : {"file.write", "file.commit", "file.abort"})
	{
		nlohmann::json body = {{"type", type}, {"uploadId", "upload-race"}};
		if (type == "file.write") body["dataBase64"] = uam::base64::Encode("late");
		const nlohmann::json late = request("late-" + std::string(type), std::move(body));
		UAM_ASSERT(!late.value("ok", true));
		UAM_ASSERT_EQ(late["error"].value("code", ""), std::string("upload_not_found"));
		UAM_ASSERT(!fs::exists(temporary));
	}
}

UAM_TEST(RemoteRunnerLeasedChannelsAreBoundedAndConsumedOnce)
{
	uam::remote::RunnerState state;
	const std::function<nlohmann::json(nlohmann::json)> request = [&](nlohmann::json body)
	{
		body["id"] = "lease-test";
		return uam::remote::HandleRunnerRequest(body, "test-version", &state);
	};
	const std::function<bool(const std::string&, std::int64_t)> open = [&](const std::string& id, std::int64_t lease)
	{
		return request({{"type", "channel.open"}, {"channelId", id}, {"leaseMs", lease}, {"attachIfExists", false}}).value("ok", false);
	};
	const std::function<nlohmann::json(const std::string&)> take = [&](const std::string& id)
	{
		return request({{"type", "channel.take"}, {"channelId", id}, {"direction", "desktopToRemote"}});
	};
	UAM_ASSERT(!open("invalid", -1));
	UAM_ASSERT(!open("invalid", 60001));
	UAM_ASSERT(!request({{"type", "channel.open"}, {"channelId", "invalid"}, {"leaseMs", "100"}}).value("ok", false));
	UAM_ASSERT(open("ordinary", 0));
	UAM_ASSERT(!take("ordinary").value("ok", false));
	UAM_ASSERT(!state.HasManagedProcesses());
	UAM_ASSERT(open("secret", 60000));
	UAM_ASSERT(state.HasManagedProcesses());
	UAM_ASSERT(!open("secret", 60000));
	UAM_ASSERT(!request({{"type", "channel.open"}, {"channelId", "secret"}, {"attachIfExists", true}}).value("ok", false));
	const std::string payload(65536, 'x');
	const nlohmann::json write = {{"type", "channel.write"}, {"channelId", "secret"},
	    {"direction", "desktopToRemote"}, {"writeSequence", std::uint64_t{1}}, {"dataBase64", uam::base64::Encode(payload)}};
	UAM_ASSERT(request(write).value("ok", false));
	UAM_ASSERT(request(write)["result"].value("duplicate", false));
	UAM_ASSERT(!request({{"type", "channel.write"}, {"channelId", "secret"}, {"direction", "remoteToDesktop"},
	    {"dataBase64", uam::base64::Encode("x")}}).value("ok", false));
	UAM_ASSERT(!request({{"type", "channel.poll"}, {"channelId", "secret"}, {"direction", "desktopToRemote"}}).value("ok", false));
	UAM_ASSERT(!request({{"type", "channel.take"}, {"channelId", "secret"}, {"direction", "invalid"}}).value("ok", false));
	const nlohmann::json claimed = take("secret");
	std::string decoded;
	UAM_ASSERT(claimed.value("ok", false));
	UAM_ASSERT(uam::base64::Decode(claimed["result"].value("dataBase64", ""), decoded));
	UAM_ASSERT_EQ(decoded, payload);
	UAM_ASSERT(!take("secret").value("ok", false));
	UAM_ASSERT(!request(write).value("ok", false));
	UAM_ASSERT(!state.HasManagedProcesses());
	UAM_ASSERT(open("canceled", 60000));
	UAM_ASSERT(request({{"type", "channel.close"}, {"channelId", "canceled"}}).value("ok", false));
	UAM_ASSERT(!take("canceled").value("ok", false));
	UAM_ASSERT(open("expired", 1));
	std::this_thread::sleep_for(std::chrono::milliseconds(5));
	UAM_ASSERT(!take("expired").value("ok", false));
	UAM_ASSERT(!state.HasManagedProcesses());
	for (int index = 0; index < 64; ++index) UAM_ASSERT(open("bounded-" + std::to_string(index), 60000));
	UAM_ASSERT(!open("over-limit", 60000));
}

UAM_TEST(RemoteRunnerChannelFencesAReplacedDesktopToolServer)
{
	uam::remote::RunnerState state;
	int serial = 0;
	const auto request = [&](nlohmann::json body)
	{
		body["id"] = "request-" + std::to_string(++serial);
		body["channelId"] = "control-1";
		return uam::remote::HandleRunnerRequest(body, "test-version", &state);
	};
	const auto shim_write = [&](std::string_view bytes)
	{ return request({{"type", "channel.write"}, {"direction", "remoteToDesktop"}, {"dataBase64", uam::base64::Encode(bytes)}}); };
	const auto desktop_poll = [&]
	{ return request({{"type", "channel.poll"}, {"direction", "remoteToDesktop"}}); };
	const auto polled = [](const nlohmann::json& response)
	{
		std::string bytes;
		UAM_ASSERT(response.value("ok", false));
		UAM_ASSERT(uam::base64::Decode(response["result"].value("dataBase64", ""), bytes));
		return bytes;
	};
	// The shim opens first; what it sends before any desktop attaches is delivered to the first one.
	UAM_ASSERT(request({{"type", "channel.open"}, {"attachIfExists", true}}).value("ok", false));
	nlohmann::json written = shim_write("initialize\n");
	UAM_ASSERT_EQ(written["result"].value("desktopEpoch", "?"), std::string());
	UAM_ASSERT(written["result"].value("desktopIdleMs", std::int64_t{-1}) >= 0);
	UAM_ASSERT(!request({{"type", "channel.open"}, {"attachIfExists", true}, {"desktopEpoch", "not valid!"}}).value("ok", true));
	UAM_ASSERT(request({{"type", "channel.open"}, {"attachIfExists", true}, {"desktopEpoch", "server-1"}}).value("ok", false));
	UAM_ASSERT_EQ(polled(desktop_poll()), std::string("initialize\n"));

	// A replacement tool server never receives what was sent to the one before it, and an unfinished reply is ended.
	UAM_ASSERT_EQ(shim_write("call-for-server-1\n")["result"].value("desktopEpoch", ""), std::string("server-1"));
	UAM_ASSERT(request({{"type", "channel.write"}, {"direction", "desktopToRemote"}, {"dataBase64", uam::base64::Encode("{\"half")}}).value("ok", false));
	UAM_ASSERT(request({{"type", "channel.open"}, {"attachIfExists", true}, {"desktopEpoch", "server-2"}}).value("ok", false));
	UAM_ASSERT_EQ(polled(desktop_poll()), std::string());
	const nlohmann::json shim_poll = request({{"type", "channel.poll"}, {"direction", "desktopToRemote"}});
	UAM_ASSERT_EQ(polled(shim_poll), std::string("{\"half\n"));
	UAM_ASSERT_EQ(shim_poll["result"].value("desktopEpoch", ""), std::string("server-2"));

	// The shim fences a desktop it gave up on: that server is refused, and its unread calls are gone for good.
	(void)shim_write("call-for-server-2\n");
	UAM_ASSERT(request({{"type", "channel.open"}, {"attachIfExists", true}, {"fenceDesktop", true}}).value("ok", false));
	UAM_ASSERT_EQ(request({{"type", "channel.poll"}, {"direction", "desktopToRemote"}})["result"].value("desktopIdleMs", std::int64_t{0}), std::int64_t{-1});
	UAM_ASSERT_EQ(desktop_poll()["error"].value("code", ""), std::string("channel_fenced"));
	UAM_ASSERT(!request({{"type", "channel.write"}, {"direction", "desktopToRemote"}, {"dataBase64", uam::base64::Encode("late\n")}}).value("ok", true));
	UAM_ASSERT(!request({{"type", "channel.open"}, {"attachIfExists", true}, {"desktopEpoch", "server-2"}}).value("ok", true));
	UAM_ASSERT(request({{"type", "channel.open"}, {"attachIfExists", true}, {"desktopEpoch", "server-3"}}).value("ok", false));
	UAM_ASSERT_EQ(polled(desktop_poll()), std::string());
	UAM_ASSERT(request({{"type", "channel.poll"}, {"direction", "desktopToRemote"}})["result"].value("desktopIdleMs", std::int64_t{-1}) >= 0);

	// A desktop that never names a tool server (from before epochs) could never clear a fence, so it is not fenced;
	// the calls the shim failed are still dropped unread (#898).
	UAM_ASSERT(request({{"type", "channel.close"}}).value("ok", false));
	UAM_ASSERT(request({{"type", "channel.open"}, {"attachIfExists", true}}).value("ok", false));
	(void)shim_write("call-for-unnamed-desktop\n");
	UAM_ASSERT(request({{"type", "channel.open"}, {"attachIfExists", true}, {"fenceDesktop", true}}).value("ok", false));
	UAM_ASSERT_EQ(polled(desktop_poll()), std::string());
	UAM_ASSERT(request({{"type", "channel.write"}, {"direction", "desktopToRemote"}, {"dataBase64", uam::base64::Encode("reply\n")}}).value("ok", false));
	UAM_ASSERT(request({{"type", "channel.poll"}, {"direction", "desktopToRemote"}})["result"].value("desktopIdleMs", std::int64_t{-1}) >= 0);
}

UAM_TEST(RemoteMcpShimAnswersForADesktopThatIsNotConnected)
{
	const auto call = [](int id, const char* tool)
	{ return nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/call"}, {"params", {{"name", tool}, {"arguments", nlohmann::json::object()}}}}.dump() + "\n"; };
	const auto lines = [](const std::string& text)
	{
		std::vector<nlohmann::json> parsed;
		std::istringstream stream(text);
		for (std::string line; std::getline(stream, line);) parsed.push_back(nlohmann::json::parse(line));
		return parsed;
	};
	std::string replies;
	{
		// A call made while the desktop is silent is answered at once and never sent.
		uam::remote::RemoteMcpShimFilter filter;
		UAM_ASSERT_EQ(filter.FromProvider(call(1, "agent_delegate"), false, replies), std::string());
		const auto refused = lines(replies);
		UAM_ASSERT_EQ(refused.size(), std::size_t{1});
		UAM_ASSERT_EQ(refused[0]["id"], nlohmann::json(1));
		UAM_ASSERT(refused[0]["result"].value("isError", false));
		UAM_ASSERT(refused[0]["result"]["content"][0].value("text", "").find("UAM desktop is not connected") != std::string::npos);
		// Other requests get a protocol error; notifications still pass.
		replies.clear();
		const std::string notification = R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n";
		UAM_ASSERT_EQ(filter.FromProvider(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})" "\n" + notification, false, replies), notification);
		UAM_ASSERT_EQ(lines(replies)[0]["error"].value("code", 0), -32000);
	}
	{
		// A call in flight when the desktop goes silent is failed, the channel is fenced, and its late reply is dropped.
		uam::remote::RemoteMcpShimFilter filter;
		replies.clear();
		const std::string sent = call(3, "agent_delegate");
		// A call split across two reads is held until its line is complete.
		UAM_ASSERT_EQ(filter.FromProvider(sent.substr(0, 20), true, replies), std::string());
		UAM_ASSERT_EQ(filter.FromProvider(sent.substr(20), true, replies), sent);
		filter.Sent("server-1");
		UAM_ASSERT(!filter.Observe(true, "server-1", replies) && replies.empty());
		UAM_ASSERT(filter.Observe(false, "server-1", replies));
		UAM_ASSERT_EQ(lines(replies)[0]["id"], nlohmann::json(3));
		replies.clear();
		// A fence request that failed stays owed, without failing the call twice, until the helper accepts it.
		UAM_ASSERT(filter.FenceOwed() && filter.Observe(false, "server-1", replies) && replies.empty());
		UAM_ASSERT(filter.Observe(true, "server-1", replies) && replies.empty());
		filter.Fenced();
		UAM_ASSERT(!filter.FenceOwed());
		UAM_ASSERT(!filter.Observe(false, "server-1", replies) && replies.empty());
		// An owed fence is dropped once the tool server is replaced: the helper discarded its unread calls itself.
		const std::string again = call(8, "agent_delegate");
		UAM_ASSERT_EQ(filter.FromProvider(again, true, replies), again);
		filter.Sent("server-1");
		UAM_ASSERT(filter.Observe(false, "server-1", replies));
		replies.clear();
		UAM_ASSERT(!filter.Observe(true, "server-2", replies) && !filter.FenceOwed() && replies.empty());
		const std::string other = R"({"jsonrpc":"2.0","id":9,"result":{}})" "\n";
		UAM_ASSERT_EQ(filter.FromDesktop(R"({"jsonrpc":"2.0","id":3,"result":{}})" "\n" + other + "{\"half\n\n"), other);
	}
	{
		// A question waits for the user through a silent desktop (a sleeping laptop) and is answered normally.
		uam::remote::RemoteMcpShimFilter filter;
		replies.clear();
		(void)filter.FromProvider(call(4, "user_question"), true, replies);
		filter.Sent(""); // Sent before any desktop attached: the first tool server to attach owns it.
		UAM_ASSERT(!filter.Observe(true, "server-1", replies));
		UAM_ASSERT(!filter.Observe(false, "server-1", replies) && replies.empty());
		const std::string answer = R"({"jsonrpc":"2.0","id":4,"result":{"content":[]}})" "\n";
		UAM_ASSERT_EQ(filter.FromDesktop(answer), answer);
		// A question its provider cancelled gets no reply, so it must not keep later calls waiting through a silence.
		(void)filter.FromProvider(call(6, "user_question"), true, replies);
		(void)filter.FromProvider(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":6}})" "\n", true, replies);
		(void)filter.FromProvider(call(7, "agent_delegate"), true, replies);
		filter.Sent("server-1");
		UAM_ASSERT(filter.Observe(false, "server-1", replies));
		UAM_ASSERT_EQ(lines(replies).size(), std::size_t{1});
		UAM_ASSERT_EQ(lines(replies)[0]["id"], nlohmann::json(7));
		replies.clear();
		// The same question fails clearly once its tool server is replaced: the card it showed is gone.
		(void)filter.FromProvider(call(5, "user_question"), true, replies);
		filter.Sent("server-1");
		UAM_ASSERT(!filter.Observe(true, "server-2", replies));
		UAM_ASSERT_EQ(lines(replies)[0]["id"], nlohmann::json(5));
		UAM_ASSERT(lines(replies)[0]["result"]["content"][0].value("text", "").find("connection was lost") != std::string::npos);
	}
	{
		// Every UAM card tool waits through a silent desktop, as the desktop tool server's card methods do.
		int id = 20;
		for (const char* tool : {"user_question", "goal_create", "chat_create", "computer_use_request", "secret_request", "chat_message", "handoff"})
		{
			uam::remote::RemoteMcpShimFilter filter;
			replies.clear();
			(void)filter.FromProvider(call(++id, tool), true, replies);
			filter.Sent("server-1");
			UAM_ASSERT(!filter.Observe(true, "server-1", replies));
			UAM_ASSERT(!filter.Observe(false, "server-1", replies) && replies.empty());
		}
	}
	{
		// So does any other call once the desktop says that a permission rule or the permission mode holds it.
		int id = 40;
		for (const char* tool : {"agent_delegate", "agent_cancel", "pr_watch", "pr_unwatch", "schedule"})
		{
			uam::remote::RemoteMcpShimFilter filter;
			replies.clear();
			(void)filter.FromProvider(call(++id, tool), true, replies);
			filter.Sent("server-1");
			const std::string notice = nlohmann::json{{"jsonrpc", "2.0"}, {"method", "notifications/uam_held"}, {"params", {{"requestId", id}}}}.dump() + "\n";
			UAM_ASSERT_EQ(filter.FromDesktop(notice), std::string()); // The provider never sees it.
			UAM_ASSERT(!filter.Observe(false, "server-1", replies) && replies.empty());
			const std::string answer = nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"content", nlohmann::json::array()}}}}.dump() + "\n";
			UAM_ASSERT_EQ(filter.FromDesktop(answer), answer);
		}
	}
}

UAM_TEST(RemoteRunnerChannelsRelayBoundedBytesInBothDirections)
{
	uam::remote::RunnerState state;
	const auto request = [&](std::string id, nlohmann::json body)
	{
		body["id"] = std::move(id);
		return uam::remote::HandleRunnerRequest(body, "test-version", &state);
	};
	UAM_ASSERT(request("open", {{"type", "channel.open"}, {"channelId", "control-1"}})
	               .value("ok", false));
	UAM_ASSERT(request("write-up", {{"type", "channel.write"}, {"channelId", "control-1"},
	                                {"direction", "remoteToDesktop"},
	                                {"dataBase64", uam::base64::Encode("request\n")}})
	               .value("ok", false));
	const nlohmann::json upstream = request(
	    "poll-up", {{"type", "channel.poll"}, {"channelId", "control-1"},
	                {"direction", "remoteToDesktop"}});
	std::string decoded;
	UAM_ASSERT(upstream.value("ok", false));
	UAM_ASSERT(uam::base64::Decode(upstream["result"].value("dataBase64", ""), decoded));
	UAM_ASSERT_EQ(decoded, std::string("request\n"));

	UAM_ASSERT(request("write-down", {{"type", "channel.write"}, {"channelId", "control-1"},
	                                  {"direction", "desktopToRemote"},
	                                  {"dataBase64", uam::base64::Encode("response\n")}})
	               .value("ok", false));
	const nlohmann::json downstream = request(
	    "poll-down", {{"type", "channel.poll"}, {"channelId", "control-1"},
	                  {"direction", "desktopToRemote"}});
	UAM_ASSERT(downstream.value("ok", false));
	UAM_ASSERT(uam::base64::Decode(downstream["result"].value("dataBase64", ""), decoded));
	UAM_ASSERT_EQ(decoded, std::string("response\n"));

	UAM_ASSERT(request("write-durable", {{"type", "channel.write"},
	                                     {"channelId", "control-1"},
	                                     {"direction", "remoteToDesktop"},
	                                     {"writeSequence", std::uint64_t{1}},
	                                     {"dataBase64", uam::base64::Encode("durable\n")}})
	               .value("ok", false));
	const nlohmann::json duplicate_write = request(
	    "write-durable-retry", {{"type", "channel.write"}, {"channelId", "control-1"},
	                              {"direction", "remoteToDesktop"},
	                              {"writeSequence", std::uint64_t{1}},
	                              {"dataBase64", uam::base64::Encode("durable\n")}});
	UAM_ASSERT(duplicate_write["result"].value("duplicate", false));
	const nlohmann::json durable = request(
	    "poll-durable", {{"type", "channel.poll"}, {"channelId", "control-1"},
	                     {"direction", "remoteToDesktop"},
	                     {"acknowledgedOutput", true},
	                     {"cursor", std::uintmax_t{8}}});
	UAM_ASSERT(durable.value("ok", false));
	UAM_ASSERT(uam::base64::Decode(durable["result"].value("dataBase64", ""), decoded));
	UAM_ASSERT_EQ(decoded, std::string("durable\n"));
	const nlohmann::json replay = request(
	    "poll-durable-replay", {{"type", "channel.poll"}, {"channelId", "control-1"},
	                            {"direction", "remoteToDesktop"},
	                            {"acknowledgedOutput", true},
	                            {"cursor", std::uintmax_t{8}}});
	std::string replayed;
	UAM_ASSERT(uam::base64::Decode(replay["result"].value("dataBase64", ""), replayed));
	UAM_ASSERT_EQ(replayed, decoded);
	UAM_ASSERT(request("ack-durable", {{"type", "channel.ack"},
	                                   {"channelId", "control-1"},
	                                   {"direction", "remoteToDesktop"},
	                                   {"cursor", durable["result"]["cursor"]}})
	               .value("ok", false));
	const nlohmann::json after_ack = request(
	    "poll-after-ack", {{"type", "channel.poll"}, {"channelId", "control-1"},
	                       {"direction", "remoteToDesktop"},
	                       {"acknowledgedOutput", true},
	                       {"cursor", durable["result"]["cursor"]}});
	UAM_ASSERT_EQ(after_ack["result"].value("dataBase64", ""), std::string(""));

	const nlohmann::json bad_direction = request(
	    "bad-direction", {{"type", "channel.poll"}, {"channelId", "control-1"},
	                      {"direction", "sideways"}});
	UAM_ASSERT(!bad_direction.value("ok", true));
	const nlohmann::json bad_base64 = request(
	    "bad-base64", {{"type", "channel.write"}, {"channelId", "control-1"},
	                   {"direction", "remoteToDesktop"}, {"dataBase64", "%%%"}});
	UAM_ASSERT(!bad_base64.value("ok", true));
	UAM_ASSERT_EQ(bad_base64["error"].value("code", ""), std::string("invalid_request"));
	UAM_ASSERT(request("close", {{"type", "channel.close"}, {"channelId", "control-1"}})
	               .value("ok", false));
}

UAM_TEST(RemoteRunnerProcessInputSequenceIsIdempotent)
{
#if defined(__APPLE__)
	uam::remote::RunnerState state;
	const auto request = [&](std::string id, nlohmann::json body)
	{
		body["id"] = std::move(id);
		body["controlToken"] = kProcessControlToken;
		return uam::remote::HandleRunnerRequest(body, "test-version", &state);
	};
	UAM_ASSERT(request("start", {{"type", "process.start"}, {"sessionId", "input-seq"},
	                             {"cwd", fs::temp_directory_path().string()},
	                             {"argv", nlohmann::json::array({"/bin/cat"})}})
	               .value("ok", false));
	const nlohmann::json write = {{"type", "process.write"}, {"sessionId", "input-seq"},
	                              {"inputSequence", std::uint64_t{1}},
	                              {"dataBase64", uam::base64::Encode("once\n")}};
	UAM_ASSERT(request("write", write).value("ok", false));
	UAM_ASSERT(request("write-retry", write)["result"].value("duplicate", false));
	UAM_ASSERT(request("close", {{"type", "process.closeInput"},
	                             {"sessionId", "input-seq"}}).value("ok", false));
	std::string output;
	for (int attempt = 0; attempt < 100; ++attempt)
	{
		const nlohmann::json poll = request(
		    "poll-" + std::to_string(attempt),
		    {{"type", "process.poll"}, {"sessionId", "input-seq"}});
		std::string chunk;
		UAM_ASSERT(uam::base64::Decode(poll["result"].value("stdoutBase64", ""), chunk));
		output += chunk;
		if (!poll["result"].value("running", true)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT_EQ(output, std::string("once\n"));
	UAM_ASSERT(request("remove", {{"type", "process.remove"},
	                              {"sessionId", "input-seq"}}).value("ok", false));
#endif
}

#if defined(_WIN32)
UAM_TEST(WindowsRemoteRunnerServiceSupportsReconnectConcurrentChatsAndCleanShutdown)
{
	TempDir isolated("uam-win-service");
	ScopedEnvVar service_namespace("UAM_RUNNER_SERVICE_NAMESPACE", isolated.root.string());
	const fs::path runner =
	    PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()
	        .parent_path() / "uam-runner.exe";
	UAM_ASSERT(fs::exists(runner));
	auto& service = PlatformServicesFactory::Instance().process_service;
	const auto run_runner = [&](const std::string& command)
	{
		uam::platform::StdioProcessPlatformFields process;
		std::string error;
		UAM_ASSERT(service.StartStdioProcess(process, fs::temp_directory_path(),
		                                     {runner.string(), command}, &error));
		service.CloseStdioProcessInput(process);
		int exit_code = -1;
		for (int attempt = 0; attempt < 500 &&
		     !service.PollStdioProcessExited(process, &exit_code); ++attempt)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		service.CloseStdioProcessHandles(process);
		UAM_ASSERT_EQ(exit_code, 0);
	};
	run_runner("stop");
	uam::platform::StdioProcessPlatformFields runner_service;
	std::string error;
	UAM_ASSERT(service.StartStdioProcess(runner_service, fs::temp_directory_path(),
	                                     {runner.string(), "serve"}, &error));
	service.CloseStdioProcessInput(runner_service);
	run_runner("start");
	struct StopGuard
	{
		const fs::path& runner;
		uam::platform::StdioProcessPlatformFields& runner_service;
		~StopGuard()
		{
			uam::platform::StdioProcessPlatformFields process;
			std::string ignored;
			auto& service = PlatformServicesFactory::Instance().process_service;
			if (service.StartStdioProcess(process, fs::temp_directory_path(),
			                              {runner.string(), "stop"}, &ignored))
			{
				service.CloseStdioProcessInput(process);
				int exit_code = -1;
				for (int attempt = 0; attempt < 500 &&
				     !service.PollStdioProcessExited(process, &exit_code); ++attempt)
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				service.CloseStdioProcessHandles(process);
			}
			service.CloseStdioProcessHandles(runner_service);
		}
	} stop_guard{runner, runner_service};

	uam::remote::RunnerClient first(service, {runner.string(), "bridge"});
	uam::remote::RunnerClient second(service, {runner.string(), "bridge"});
	UAM_ASSERT(first.Connect(&error));
	UAM_ASSERT(second.Connect(&error));
	const std::vector<std::string> waiting_command = {
	    "cmd.exe", "/d", "/v:on", "/s", "/c",
	    "set /p value=& <nul set /p =!value!"};
	UAM_ASSERT(first.StartProcess(
	    "windows-chat-a", fs::temp_directory_path(), waiting_command, {}, &error, false,
	    "windows-chat-a-token"));
	UAM_ASSERT(second.StartProcess(
	    "windows-chat-b", fs::temp_directory_path(),
	    {"cmd.exe", "/d", "/s", "/c", "<nul set /p =concurrent"}, {}, &error));
	auto poll_until_exit = [&](const std::string& session_id)
	{
		std::string output;
		bool exited = false;
		for (int attempt = 0; attempt < 500 && !exited; ++attempt)
		{
			uam::remote::ProcessPollResult poll;
			UAM_ASSERT(second.PollProcess(session_id, poll, &error));
			output += poll.standard_output;
			UAM_ASSERT(second.AcknowledgeProcessOutput(session_id, poll, &error));
			exited = !poll.running;
			if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(exited);
		return output;
	};
	UAM_ASSERT_EQ(poll_until_exit("windows-chat-b"), std::string("concurrent"));
	UAM_ASSERT(second.RemoveProcess("windows-chat-b", &error));
	first.Disconnect();
	UAM_ASSERT(second.StartProcess(
	    "windows-chat-a", fs::temp_directory_path(), waiting_command, {}, &error, true,
	    "windows-chat-a-token"));
	uam::remote::ProcessPollResult attached;
	UAM_ASSERT(second.PollProcess("windows-chat-a", attached, &error));
	UAM_ASSERT(attached.running);
	UAM_ASSERT(second.WriteProcess("windows-chat-a", "reconnected\r\n", &error));
	UAM_ASSERT(second.CloseProcessInput("windows-chat-a", &error));
	UAM_ASSERT_EQ(poll_until_exit("windows-chat-a"), std::string("reconnected"));
	UAM_ASSERT(second.RemoveProcess("windows-chat-a", &error));
	run_runner("stop");
	int runner_service_exit = -1;
	for (int attempt = 0; attempt < 500 &&
	     !service.PollStdioProcessExited(runner_service, &runner_service_exit); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT_EQ(runner_service_exit, 0);
	second.Disconnect();
}

UAM_TEST(WindowsRunnerServiceSurvivesClientsThatConnectAndCloseAtOnce)
{
	// Every `start` probes the service by connecting and closing. A probe that had closed before the service reached
	// ConnectNamedPipe made that call fail, which ended the service and, on Windows, every process it ran.
	TempDir isolated("uam-win-service-probes");
	ScopedEnvVar service_namespace("UAM_RUNNER_SERVICE_NAMESPACE", isolated.root.string());
	auto& processes = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = processes.ResolveCurrentExecutablePath().parent_path() / "uam-runner.exe";
	UAM_ASSERT(fs::exists(runner));
	struct ServiceProcess
	{
		uam::platform::StdioProcessPlatformFields fields;
		~ServiceProcess() { PlatformServicesFactory::Instance().process_service.StopStdioProcess(fields, true); }
	} service;
	std::string error;
	UAM_ASSERT(processes.StartStdioProcess(service.fields, fs::temp_directory_path(), {runner.string(), "serve"}, &error));
	processes.CloseStdioProcessInput(service.fields);
	const std::wstring pipe = uam::remote::RunnerServicePipeName(std::string(uam::constants::kAppVersion).substr(1));
	UAM_ASSERT(!pipe.empty());
	int exit_code = -1;
	int connected = 0;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (connected < 2000 && std::chrono::steady_clock::now() < deadline && !processes.PollStdioProcessExited(service.fields, &exit_code))
	{
		const HANDLE probe = CreateFileW(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (probe != INVALID_HANDLE_VALUE)
		{
			CloseHandle(probe);
			++connected;
		}
		else if (GetLastError() == ERROR_PIPE_BUSY)
			(void)WaitNamedPipeW(pipe.c_str(), 250);
		else
			Sleep(1); // Not listening yet.
	}
	UAM_ASSERT_EQ(connected, 2000);
	UAM_ASSERT(!processes.PollStdioProcessExited(service.fields, &exit_code));
	uam::remote::RunnerClient client(processes, {runner.string(), "bridge"});
	UAM_ASSERT(client.Connect(&error));
	client.Disconnect();
}

UAM_TEST(WindowsRunnerBridgeEndsWhenItsClientLeavesDuringAStalledServiceReply)
{
	// Win32-OpenSSH keeps a session alive while its child runs and does not end that child when the client drops.
	// A bridge waiting on a service that never answers must still end once its client's stdin is gone.
	TempDir isolated("uam-win-bridge-client-gone");
	ScopedEnvVar service_namespace("UAM_RUNNER_SERVICE_NAMESPACE", isolated.root.string());
	auto& processes = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = processes.ResolveCurrentExecutablePath().parent_path() / "uam-runner.exe";
	UAM_ASSERT(fs::exists(runner));
	const std::wstring pipe = uam::remote::RunnerServicePipeName(std::string(uam::constants::kAppVersion).substr(1));
	UAM_ASSERT(!pipe.empty());
	// Owned by this user like the real service: clients refuse a pipe owned by anyone else, and an elevated
	// session's default owner is the Administrators group.
	HANDLE token = nullptr;
	UAM_ASSERT(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
	DWORD user_bytes = 0;
	(void)GetTokenInformation(token, TokenUser, nullptr, 0, &user_bytes);
	std::vector<unsigned char> user(user_bytes);
	const bool read_user = GetTokenInformation(token, TokenUser, user.data(), user_bytes, &user_bytes) != FALSE;
	CloseHandle(token);
	UAM_ASSERT(read_user);
	LPWSTR sid = nullptr;
	UAM_ASSERT(ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &sid));
	const std::wstring sddl = std::wstring(L"O:") + sid + L"D:P(A;;GA;;;" + sid + L")";
	LocalFree(sid);
	PSECURITY_DESCRIPTOR descriptor = nullptr;
	UAM_ASSERT(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr));
	SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
	// A listening instance the bridge can connect to, which accepts its request and never replies.
	struct SilentService
	{
		HANDLE pipe;
		~SilentService() { if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe); }
	} service{CreateNamedPipeW(pipe.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
	                           1, 64 * 1024, 64 * 1024, 0, &security)};
	LocalFree(descriptor);
	const HANDLE silent = service.pipe;
	UAM_ASSERT(silent != INVALID_HANDLE_VALUE);
	struct Bridge
	{
		uam::platform::StdioProcessPlatformFields fields;
		~Bridge() { PlatformServicesFactory::Instance().process_service.StopStdioProcess(fields, true); }
	} bridge;
	std::string error;
	UAM_ASSERT(processes.StartStdioProcess(bridge.fields, fs::temp_directory_path(), {runner.string(), "bridge"}, &error));
	std::stringstream wire;
	const nlohmann::json hello = {{"id", "1"}, {"type", "hello"}, {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "n"}};
	UAM_ASSERT(uam::remote::WriteFrame(wire, hello, &error));
	const std::string frame = wire.str();
	UAM_ASSERT(processes.WriteToStdioProcess(bridge.fields, frame.data(), frame.size(), &error));
	// Polled, not blocking, so a bridge that never connects fails this test instead of hanging it.
	DWORD forwarded = 0;
	const auto forward_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (forwarded < frame.size() && std::chrono::steady_clock::now() < forward_deadline)
		if (!PeekNamedPipe(silent, nullptr, 0, nullptr, &forwarded, nullptr) || forwarded < frame.size())
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
	// The bridge has forwarded the request and is now waiting on the silent service.
	UAM_ASSERT_EQ(static_cast<std::size_t>(forwarded), frame.size());
	int exit_code = -1;
	UAM_ASSERT(!processes.PollStdioProcessExited(bridge.fields, &exit_code));
	processes.CloseStdioProcessInput(bridge.fields);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!processes.PollStdioProcessExited(bridge.fields, &exit_code) && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	UAM_ASSERT_EQ(exit_code, 0);
}

UAM_TEST(WindowsHelperActivationRetiresOnlyOtherIdleHelpersAndTheirLoginEntries)
{
	TempDir temp("uam-helper-retire");
	// Process paths are long paths; an 8.3 TEMP spelling would make the script skip every helper unseen.
	const fs::path root = fs::canonical(temp.root);
	ScopedEnvVar no_namespace("UAM_RUNNER_SERVICE_NAMESPACE", "");
	auto& service = PlatformServicesFactory::Instance().process_service;
	const fs::path built = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner.exe";
	UAM_ASSERT(fs::exists(built));
	const auto install = [&](const std::string& name)
	{
		const fs::path executable = root / name / "4.11.0" / "uam-runner.exe";
		fs::create_directories(executable.parent_path());
		fs::copy_file(built, executable);
		return executable;
	};
	const fs::path current = install("current"), idle = install("idle"), busy = install("busy"), unregistered = install("unregistered");
	// The current root's earlier version shares its Run value name, so the value is repointed, not removed.
	const fs::path previous = root / "current" / "4.10.0" / "uam-runner.exe";
	const fs::path gone = root / "gone" / "4.10.0" / "uam-runner.exe";
	// The script exceeds cmd.exe's command-line limit as -EncodedCommand, so run it from a file.
	int script_index = 0;
	const auto powershell = [&](const std::string& script)
	{
		const fs::path file = temp.root / ("script-" + std::to_string(script_index++) + ".ps1");
		// No assertion here: cleanup also calls this from a destructor.
		if (!uam::io::WriteTextFile(file, script)) return ProcessExecutionResult{};
		return service.ExecuteCommand("powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + file.string() + "\"", 180000);
	};
	const auto runner = [&](const fs::path& executable, const std::string& command)
	{ return service.ExecuteCommand("\"" + executable.string() + "\" " + command, 30000).exit_code; };
	const std::string run_key = "HKCU:\\Software\\UAM-Tests\\" + service.GenerateUuid() + "\\Run";
	struct Cleanup
	{
		std::function<void()> run;
		~Cleanup() { run(); }
	};
	std::optional<uam::remote::RunnerClient> busy_client;
	std::vector<uam::platform::StdioProcessPlatformFields> services(4);
	Cleanup cleanup{[&]
	{
		// Runs during unwinding after a failed assertion, so nothing here may throw.
		try {
		// The busy helper refuses stop while it owns the waiting command, so release that first.
		std::string ignored;
		if (busy_client) { (void)busy_client->CloseProcessInput("retire-busy", &ignored); std::this_thread::sleep_for(std::chrono::milliseconds(500)); (void)busy_client->RemoveProcess("retire-busy", &ignored); busy_client->Disconnect(); }
		for (const fs::path& executable : {current, idle, busy, unregistered}) (void)runner(executable, "stop");
		for (auto& fields : services) { service.TerminateStdioProcess(fields, true); service.CloseStdioProcessHandles(fields); }
		(void)powershell("Remove-Item -LiteralPath '" + fs::path(run_key).parent_path().string() + "' -Recurse -Force -ErrorAction SilentlyContinue");
		} catch (...) {}
	}};
	UAM_ASSERT_EQ(powershell("$key='" + run_key + "'; New-Item -Path $key -Force | Out-Null; "
	    "foreach ($entry in @(@('uam-runner-current','" + previous.string() + "'),@('uam-runner-idle','" + idle.string() + "'),"
	    "@('uam-runner-busy','" + busy.string() + "'),@('uam-runner-gone','" + gone.string() + "'),@('Other','" + idle.string() + "'))) "
	    "{ New-ItemProperty -LiteralPath $key -Name $entry[0] -Value ('\"'+$entry[1]+'\" start') | Out-Null }").exit_code, 0);
	// ExecuteCommand's kill-on-close job forbids the breakaway `start` uses, so launch each service directly.
	const std::array<fs::path, 4> executables{current, idle, busy, unregistered};
	for (std::size_t index = 0; index < executables.size(); ++index)
	{
		std::string start_error;
		UAM_ASSERT(service.StartStdioProcess(services[index], fs::temp_directory_path(), {executables[index].string(), "serve"}, &start_error));
		service.CloseStdioProcessInput(services[index]);
		bool ready = false;
		for (int attempt = 0; attempt < 100 && !ready; ++attempt)
		{
			uam::remote::RunnerClient probe(service, {executables[index].string(), "bridge"});
			ready = probe.Connect(&start_error);
			if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		UAM_ASSERT(ready);
	}

	// A helper that still owns a provider process refuses its own stop and must survive.
	busy_client.emplace(service, std::vector<std::string>{busy.string(), "bridge"});
	std::string error;
	UAM_ASSERT(busy_client->Connect(&error));
	UAM_ASSERT(busy_client->StartProcess("retire-busy", fs::temp_directory_path(),
	    {"cmd.exe", "/d", "/v:on", "/s", "/c", "set /p value=& <nul set /p =!value!"}, {}, &error));

	const ProcessExecutionResult retired = powershell("$uamHelperRoot='" + root.string() + "'; $uamRunKey='" + run_key +
	    "'; $uamCurrent='" + current.string() + "'; " + uam::remote::WindowsHelperRetirementScript() +
	    "; 'REMAINING:'+(((Get-Item -LiteralPath $uamRunKey).GetValueNames() | Sort-Object) -join ','); "
	    "'CURRENT:'+(Get-Item -LiteralPath $uamRunKey).GetValue('uam-runner-current')");
	UAM_ASSERT(retired.output.find("UAM_HELPER_RETIRED:" + idle.string()) != std::string::npos);
	UAM_ASSERT(retired.output.find("UAM_HELPER_RETIRED:" + gone.string()) != std::string::npos);
	UAM_ASSERT(retired.output.find("UAM_HELPER_RETIRED:" + previous.string()) != std::string::npos);
	UAM_ASSERT(retired.output.find("CURRENT:\"" + current.string() + "\" start") != std::string::npos);
	UAM_ASSERT(retired.output.find("UAM_HELPER_KEPT_CHILDREN:" + busy.string()) != std::string::npos);
	// A resident helper without a login entry is found from its serve process.
	UAM_ASSERT(retired.output.find("UAM_HELPER_RETIRED:" + unregistered.string()) != std::string::npos);
	UAM_ASSERT(retired.output.find("UAM_HELPER_RETIRED:" + current.string()) == std::string::npos);
	UAM_ASSERT(retired.output.find("UAM_HELPER_KEPT_BUSY:" + current.string()) == std::string::npos);
	UAM_ASSERT(retired.output.find("UAM_HELPER_RETIREMENT_FAILED") == std::string::npos);
	UAM_ASSERT(retired.output.find("REMAINING:Other,uam-runner-busy,uam-runner-current") != std::string::npos);
	for (const fs::path& executable : {idle, unregistered})
	{
		uam::remote::RunnerClient stopped_client(service, {executable.string(), "bridge"});
		UAM_ASSERT(!stopped_client.Connect(&error));
	}
	uam::remote::RunnerClient current_client(service, {current.string(), "bridge"});
	UAM_ASSERT(current_client.Connect(&error));
	current_client.Disconnect();
}
#endif

#if defined(__APPLE__)
UAM_TEST(RemoteGitInitialCommitDoesNotRequireAnExistingIndexFile)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-git0");
	const fs::path runner =
	    PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()
	        .parent_path() / "uam-runner";
	const fs::path socket = temp.root / "r.sock";
	auto& process_service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields runner_service;
	std::string error;
	UAM_ASSERT(process_service.StartStdioProcess(
	    runner_service, temp.root,
	    {runner.string(), "serve", "--socket", socket.string()}, &error));
	struct ServiceGuard
	{
		uam::platform::StdioProcessPlatformFields& process;
		~ServiceGuard()
		{
			PlatformServicesFactory::Instance().process_service.StopStdioProcess(process, true);
			PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(process);
		}
	} service_guard{runner_service};
	for (int attempt = 0; attempt < 100 && !fs::exists(socket); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(socket));

	const fs::path fake_ssh = temp.root / "ssh";
	UAM_ASSERT(uam::io::WriteTextFile(
	    fake_ssh,
	    "#!/bin/sh\nexec \"$UAM_TEST_RUNNER\" bridge --socket \"$UAM_TEST_SOCKET\"\n"));
	fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write |
	                              fs::perms::owner_exec);
	const std::string inherited_path =
	    uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar scoped_path("PATH", temp.root.string() + ":" + inherited_path);
	ScopedEnvVar scoped_runner("UAM_TEST_RUNNER", runner.string());
	ScopedEnvVar scoped_socket("UAM_TEST_SOCKET", socket.string());

	const fs::path repository = temp.root / "repository";
	fs::create_directories(repository);
	UAM_ASSERT(RunTestCommand("git init " + ShellQuoteForTest(repository.string())));
	UAM_ASSERT(RunGitForTest(repository, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repository, "config user.name UAM"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "first.txt", "first\n"));
	UAM_ASSERT(!fs::exists(repository / ".git" / "index"));

	uam::AppState app;
	ExecutionHost host;
	host.id = "remote-initial-git";
	host.label = "Remote initial Git";
	host.transport = "ssh";
	host.ssh_alias = "test-host";
	host.platform = "linux";
	host.architecture = "arm64";
	host.runner_version = std::string(uam::constants::kAppVersion).substr(1);
	host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
	host.runner_status = "ready";
	app.settings.execution_hosts.push_back(host);
	ChatSession chat;
	chat.id = "remote-initial-git-chat";
	chat.execution_host_id = host.id;
	chat.workspace_directory = repository.string();
	app.data_root = temp.root / "data";
	const uam::VcsCommitService vcs;
	UAM_ASSERT(vcs.CaptureChatBaseline(app, chat, &error));
	UAM_ASSERT(!fs::exists(repository / ".git" / "index"));
	UAM_ASSERT(vcs.Status(app, chat, uam::VcsType::Git, true, "chat").changed_files.empty());
	UAM_ASSERT(uam::io::WriteTextFile(repository / "first.txt", "changed by chat\n"));
	const uam::VcsCommitStatus changed = vcs.Status(app, chat, uam::VcsType::Git, true, "chat");
	UAM_ASSERT(changed.error.empty());
	UAM_ASSERT_EQ(changed.changed_files.size(), static_cast<std::size_t>(1));
	const std::string patch = vcs.Diff(app, chat, "first.txt", uam::VcsType::Git, &error, "chat");
	UAM_ASSERT(error.empty());
	UAM_ASSERT(patch.find("-first") != std::string::npos);
	UAM_ASSERT(patch.find("+changed by chat") != std::string::npos);
	UAM_ASSERT(!fs::exists(repository / ".git" / "index"));
	const uam::VcsCommitResult committed = uam::VcsCommitService().Commit(
	    app, chat, uam::VcsType::Git, "Initial remote commit", {"first.txt"});
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT(fs::exists(repository / ".git" / "index"));
	UAM_ASSERT(RunGitForTest(repository, "log --oneline --grep 'Initial remote commit'"));
	app.settings.execution_hosts.back().ssh_alias = "changed-host";
	UAM_ASSERT(uam::PrepareChatRepositoryBaseline(app, chat, &error) == uam::ChatBaselineReadiness::Pending);
	UAM_ASSERT(uam::WaitForChatRepositoryBaseline(app.repository_baseline_preparations.at(chat.id), {}, &error) == uam::ChatBaselineReadiness::Unavailable);
	UAM_ASSERT(!vcs.Status(app, chat, uam::VcsType::Git, true, "chat").error.empty());
	app.settings.execution_hosts.back().ssh_alias = host.ssh_alias;
	UAM_ASSERT(vcs.Status(app, chat, uam::VcsType::Git, true, "chat").error.empty());
}

#endif

#if defined(__APPLE__) || defined(_WIN32)
namespace
{
	// These loops end on success. Windows gets a longer bound for slow hosted runners; other platforms keep theirs.
	constexpr int ProxyPollAttempts(int posix_attempts)
	{
#if defined(_WIN32)
		(void)posix_attempts;
		return 3000;
#else
		return posix_attempts;
#endif
	}

	std::vector<std::string> ProxyProvider(std::initializer_list<std::string> arguments)
	{
		std::vector<std::string> command = {
		    PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string(),
		    "--uam-test-proxy-provider"};
		command.insert(command.end(), arguments);
		return command;
	}

	fs::path RunnerBesideTests()
	{
		const fs::path directory =
		    PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().parent_path();
#if defined(_WIN32)
		return directory / "uam-runner.exe";
#else
		return directory / "uam-runner";
#endif
	}

	// Puts a stand-in `ssh` first on PATH that opens the given runner bridge, and returns that PATH.
	std::vector<std::pair<std::string, std::string>> InstallFakeSsh(
	    const fs::path& directory, const fs::path& runner, const std::string& bridge_arguments)
	{
#if defined(_WIN32)
		UAM_ASSERT(uam::io::WriteTextFile(
		    directory / "ssh.cmd", "@\"" + runner.string() + "\" " + bridge_arguments + "\r\n"));
		const char separator = ';';
#else
		const fs::path script = directory / "ssh";
		UAM_ASSERT(uam::io::WriteTextFile(
		    script, "#!/bin/sh\nexec \"" + runner.string() + "\" " + bridge_arguments + "\n"));
		fs::permissions(script, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
		const char separator = ':';
#endif
		return {{"PATH", directory.string() + separator + uam::env::GetNonEmptyString("PATH").value_or("")}};
	}

	// A private helper service reached through the stand-in `ssh`, as a controller reaches a saved host.
	struct ProxyTestHost
	{
		struct ServiceProcess
		{
			uam::platform::StdioProcessPlatformFields fields;
			~ServiceProcess()
			{
				auto& processes = PlatformServicesFactory::Instance().process_service;
				processes.StopStdioProcess(fields, true);
				processes.CloseStdioProcessHandles(fields);
			}
		};

#if defined(_WIN32)
		ScopedEnvVar service_namespace;
#endif
		fs::path root;
		fs::path runner = RunnerBesideTests();
		std::string version = std::string(uam::constants::kAppVersion).substr(1);
		ServiceProcess service;
		std::vector<std::string> bridge;
		std::vector<std::pair<std::string, std::string>> environment;

		explicit ProxyTestHost(const fs::path& directory)
		    :
#if defined(_WIN32)
		      service_namespace("UAM_RUNNER_SERVICE_NAMESPACE", directory.string()),
#endif
		      root(directory)
		{
			auto& processes = PlatformServicesFactory::Instance().process_service;
			std::string error;
#if defined(_WIN32)
			bridge = {runner.string(), "bridge"};
			UAM_ASSERT(processes.StartStdioProcess(service.fields, root, {runner.string(), "serve"}, &error));
			processes.CloseStdioProcessInput(service.fields);
			environment = InstallFakeSsh(root, runner, "bridge");
#else
			const std::string socket = (root / "runner.sock").string();
			bridge = {runner.string(), "bridge", "--socket", socket};
			UAM_ASSERT(processes.StartStdioProcess(
			    service.fields, root, {runner.string(), "serve", "--socket", socket}, &error));
			environment = InstallFakeSsh(root, runner, "bridge --socket \"" + socket + "\"");
#endif
			bool ready = false;
			for (int attempt = 0; attempt < 600 && !ready; ++attempt)
			{
				uam::remote::RunnerClient probe(processes, bridge, version);
				ready = probe.Connect(&error);
				if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
			if (!ready) throw TestFailure("The private runner service did not start: " + error);
		}

		void StartProxy(uam::platform::StdioProcessPlatformFields& proxy, const std::string& spec,
		                std::initializer_list<std::string> extra_arguments = {}) const
		{
			auto& processes = PlatformServicesFactory::Instance().process_service;
			std::vector<std::string> argv = {runner.string(), "proxy", "--alias", "test-host",
			                                 "--platform", "linux", "--version", version};
			argv.insert(argv.end(), extra_arguments);
			auto proxy_environment = environment;
			proxy_environment.emplace_back(uam::remote::kRemoteProcessSpecEnvironment, spec);
			std::string error;
			UAM_ASSERT(processes.StartStdioProcess(proxy, root, argv, &error, proxy_environment));
		}

		// Runs one proxy to its exit, acknowledging output and the source exit as the app does.
		int RunProxy(const std::string& spec, std::string& output) const
		{
			auto& processes = PlatformServicesFactory::Instance().process_service;
			uam::platform::StdioProcessPlatformFields proxy;
			StartProxy(proxy, spec);
			std::string error;
			std::array<char, 256> buffer{};
			int exit_code = -1;
			bool source_exit_acknowledged = false;
			for (int attempt = 0; attempt < ProxyPollAttempts(500); ++attempt)
			{
				const std::ptrdiff_t count = processes.ReadStdioProcessStdout(
				    proxy, buffer.data(), buffer.size(), &error);
				if (count > 0) output.append(buffer.data(), static_cast<std::size_t>(count));
				for (std::size_t marker = output.find(uam::remote::kRemoteOutputMarkerPrefix);
				     marker != std::string::npos;
				     marker = output.find(uam::remote::kRemoteOutputMarkerPrefix))
				{
					const std::size_t end = output.find('\n', marker);
					if (end == std::string::npos) break;
					const std::string ack = std::string(uam::remote::kRemoteOutputAckPrefix) +
					    output.substr(marker + uam::remote::kRemoteOutputMarkerPrefix.size(),
					                  end - marker - uam::remote::kRemoteOutputMarkerPrefix.size()) + "\n";
					UAM_ASSERT(processes.WriteToStdioProcess(proxy, ack.data(), ack.size(), &error));
					output.erase(marker, end - marker + 1);
				}
				const std::size_t source_exit = output.find(uam::remote::kRemoteSourceExitPrefix);
				if (!source_exit_acknowledged && source_exit != std::string::npos)
				{
					const std::size_t end = output.find('\n', source_exit);
					if (end != std::string::npos)
					{
						const std::string ack = std::string(uam::remote::kRemoteSourceExitAckPrefix) +
						    output.substr(source_exit + uam::remote::kRemoteSourceExitPrefix.size(),
						                  end - source_exit - uam::remote::kRemoteSourceExitPrefix.size()) + "\n";
						UAM_ASSERT(processes.WriteToStdioProcess(proxy, ack.data(), ack.size(), &error));
						source_exit_acknowledged = true;
					}
				}
				if (processes.PollStdioProcessExited(proxy, &exit_code)) break;
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			processes.CloseStdioProcessHandles(proxy);
			return exit_code;
		}
	};

	// Sends the stop line, then requires a clean exit and the helper's acknowledged outcome.
	void AssertProxyStopAcknowledged(uam::platform::StdioProcessPlatformFields& proxy, const std::string& delivery_token)
	{
		auto& service = PlatformServicesFactory::Instance().process_service;
		std::string error;
		UAM_ASSERT(service.WriteToStdioProcess(
		    proxy, uam::remote::kRemoteStopControlLine.data(),
		    uam::remote::kRemoteStopControlLine.size(), &error));
		int exit_code = -1;
		for (int attempt = 0; attempt < ProxyPollAttempts(300) &&
		     !service.PollStdioProcessExited(proxy, &exit_code); ++attempt)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		std::array<char, 256> buffer{};
		const std::ptrdiff_t read = service.ReadStdioProcessStdout(
		    proxy, buffer.data(), buffer.size(), &error);
		const std::ptrdiff_t diagnostic_read = service.ReadStdioProcessStderr(
		    proxy, buffer.data(), buffer.size(), &error);
		const std::string diagnostics = diagnostic_read > 0
		    ? std::string(buffer.data(), static_cast<std::size_t>(diagnostic_read)) : std::string{};
		service.CloseStdioProcessHandles(proxy);
		if (exit_code != 0) throw TestFailure("Remote stop proxy exit=" + std::to_string(exit_code) +
		    " stderr=" + diagnostics + " transport=" + error);
		UAM_ASSERT(read <= 0);
		// Only the outcomes the helper acknowledges count; a missing, unknown or failed one is not a stop.
		const std::string outcome = std::string(uam::remote::kRemoteStopOutcomePrefix) + delivery_token + " ";
		UAM_ASSERT(diagnostics.find(outcome + "graceful\n") != std::string::npos ||
		           diagnostics.find(outcome + "forced\n") != std::string::npos);
	}

	/// One proxy driven as the app drives it: output batches are acknowledged and a failed or stalled input ends the wait.
	struct AppSideProxy
	{
		uam::platform::StdioProcessPlatformFields process;
		std::string token;
		std::string output;
		std::string diagnostics;
		int exit_code = -1;
		bool exited = false;

		explicit AppSideProxy(std::string delivery_token) : token(std::move(delivery_token)) {}
		~AppSideProxy()
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(process, true);
			service.CloseStdioProcessHandles(process);
		}

		void Send(std::string_view line)
		{
			std::string error;
			if (!PlatformServicesFactory::Instance().process_service.WriteToStdioProcess(process, line.data(), line.size(), &error))
				throw TestFailure("The proxy input was refused: " + error + " stderr=" + diagnostics);
		}

		bool Until(const std::function<bool()>& done)
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			const std::string marker = std::string(uam::remote::kRemoteOutputMarkerPrefix) + token + " ";
			std::string error;
			std::array<char, 4096> bytes{};
			for (int attempt = 0; attempt < ProxyPollAttempts(3000); ++attempt)
			{
				// Looked at before the reads, so the last bytes of an exited proxy are still collected.
				const bool ended = exited || service.PollStdioProcessExited(process, &exit_code);
				bool read_any = false;
				for (auto count = service.ReadStdioProcessStdout(process, bytes.data(), bytes.size(), &error); count > 0;
				     count = service.ReadStdioProcessStdout(process, bytes.data(), bytes.size(), &error))
					{ output.append(bytes.data(), static_cast<std::size_t>(count)); read_any = true; }
				for (auto count = service.ReadStdioProcessStderr(process, bytes.data(), bytes.size(), &error); count > 0;
				     count = service.ReadStdioProcessStderr(process, bytes.data(), bytes.size(), &error))
					{ diagnostics.append(bytes.data(), static_cast<std::size_t>(count)); read_any = true; }
				exited = ended && !read_any;
				for (std::size_t start = output.find(marker); start != std::string::npos; start = output.find(marker))
				{
					const std::size_t end = output.find('\n', start);
					if (end == std::string::npos) break;
					if (!ended) Send(std::string(uam::remote::kRemoteOutputAckPrefix) + token + " " + output.substr(start + marker.size(), end - start - marker.size()) + "\n");
					output.erase(start, end - start + 1);
				}
				if (done()) return true;
				if (exited || (!ended && process.stdin_writer->FailureOrStall(&error))) break;
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			diagnostics += " exit=" + std::to_string(exit_code) + " transport=" + error;
			return false;
		}
	};

	// The longest delivery line the app can send, for a prompt of the largest accepted size.
	std::string LargestDeliveryLine(const std::string& token, const std::string& id)
	{
		return uam::remote::BuildRemoteInputDeliveryLine(token, id, std::string(uam::remote::kMaxRemoteInputDeliveryBytes - 1, 'x') + "\n");
	}

	std::string DeliveryReceipt(const std::string& token, const std::string& id)
	{
		return std::string(uam::remote::kRemoteInputReceiptPrefix) + token + " " + id + "\n";
	}
}

// Windows gave up on more than 1 MiB of waiting input, so a prompt near the 2 MiB limit ended the proxy, and the
// reconnect sent it again to end the next one. A stop queued behind the prompt never reached the host.
UAM_TEST(RemoteRunnerProxyDeliversTheLargestPromptAndStopsBehindIt)
{
	TempDir temp("uam-proxy-large-prompt");
	const ProxyTestHost host(temp.root);
	const std::string token = "large-prompt-token";
	const std::string size = "size:" + std::to_string(uam::remote::kMaxRemoteInputDeliveryBytes - 1) + "\n";
	AppSideProxy proxy(token);
	host.StartProxy(proxy.process, uam::remote::BuildProcessProxySpec(
	    "large-prompt", temp.root, ProxyProvider({"line-sizes"}), {}, false, token));
	proxy.Send(LargestDeliveryLine(token, "prompt-1"));
	if (!proxy.Until([&] { return proxy.output.find(DeliveryReceipt(token, "prompt-1")) != std::string::npos && proxy.output.find(size) != std::string::npos; }))
		throw TestFailure("The largest prompt was not delivered: " + proxy.diagnostics);

	proxy.Send(LargestDeliveryLine(token, "prompt-2"));
	proxy.Send(uam::remote::kRemoteStopControlLine);
	if (!proxy.Until([&] { return proxy.exited; }) || proxy.exit_code != 0)
		throw TestFailure("The stop behind the largest prompt was lost: " + proxy.diagnostics);
	const std::string outcome = std::string(uam::remote::kRemoteStopOutcomePrefix) + token + " ";
	UAM_ASSERT(proxy.diagnostics.find(outcome + "graceful\n") != std::string::npos || proxy.diagnostics.find(outcome + "forced\n") != std::string::npos);
}

// The app replays an unconfirmed prompt as soon as it starts a reattaching proxy and ends a proxy whose input does not
// move for five seconds, while a connection can take longer than that. The proxy must take the prompt before it is through.
UAM_TEST(RemoteRunnerProxyTakesLargePromptsWhileTheHostIsStillConnecting)
{
	TempDir temp("uam-proxy-slow-connect");
	const ProxyTestHost host(temp.root);
	const std::string token = "slow-connect-token";
	std::string error;
	uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, host.bridge, host.version);
	const std::vector<std::string> command = ProxyProvider({"line-sizes"});
	UAM_ASSERT(client.Connect(&error));
	UAM_ASSERT(client.StartProcess("slow-connect", temp.root, command, {}, &error, false, token));
	client.Disconnect();

	const fs::path gate = temp.root / "connected";
	std::string bridge;
	for (const std::string& argument : host.bridge) bridge += (bridge.empty() ? "\"" : " \"") + argument + "\"";
#if defined(_WIN32)
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh.cmd", "@echo off\r\n:wait\r\nif exist \"" + gate.string() +
	    "\" goto open\r\nping -n 2 127.0.0.1 >nul\r\ngoto wait\r\n:open\r\n" + bridge + "\r\n"));
#else
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh", "#!/bin/sh\nwhile [ ! -e \"" + gate.string() + "\" ]; do sleep 0.05; done\nexec " + bridge + "\n"));
	fs::permissions(temp.root / "ssh", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
#endif
	AppSideProxy proxy(token);
	host.StartProxy(proxy.process, uam::remote::BuildProcessProxySpec("slow-connect", temp.root, command, {}, true, token));
	proxy.Send(LargestDeliveryLine(token, "prompt-1"));
	if (!proxy.Until([&] { return proxy.process.stdin_writer->PendingBytes() == 0; }))
		throw TestFailure("The prompt did not leave the app while the host was connecting: " + proxy.diagnostics);
	// More than Windows holds at once: the rest waits in the pipe instead of ending the proxy.
	proxy.Send(LargestDeliveryLine(token, "prompt-2"));
	const auto queued_at = std::chrono::steady_clock::now();
	UAM_ASSERT(proxy.Until([&] { return proxy.process.stdin_writer->PendingBytes() == 0 || std::chrono::steady_clock::now() - queued_at > std::chrono::seconds(3); }));
	UAM_ASSERT(proxy.output.empty());
	UAM_ASSERT(uam::io::WriteTextFile(gate, "x"));
	if (!proxy.Until([&] { return proxy.output.find(DeliveryReceipt(token, "prompt-1")) != std::string::npos && proxy.output.find(DeliveryReceipt(token, "prompt-2")) != std::string::npos; }))
		throw TestFailure("The prompts were not delivered after the host connected: " + proxy.diagnostics);
	proxy.Send(uam::remote::kRemoteStopControlLine);
	UAM_ASSERT(proxy.Until([&] { return proxy.exited; }));
	UAM_ASSERT_EQ(proxy.exit_code, 0);
}

#if !defined(_WIN32)
UAM_TEST(RemoteRunnerProxyTakesALargePromptWhileTheHostConfirmsOutput)
{
	TempDir temp("uam-proxy-slow-ack");
	const ProxyTestHost host(temp.root);
	const std::string token = "slow-ack-token";
	const std::vector<std::string> command = ProxyProvider({"line-sizes"});
	std::string error;
	uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, host.bridge, host.version);
	UAM_ASSERT(client.Connect(&error));
	UAM_ASSERT(client.StartProcess("slow-ack", temp.root, command, {}, &error, false, token));
	client.Disconnect();

	// The stand-in for ssh records its process id, so the test can hold the link still the way a stalled network does.
	const fs::path links = temp.root / "links";
	std::string script = "#!/bin/sh\necho $$ >> " + ShellQuoteForTest(links.string()) + "\nexec";
	for (const std::string& argument : host.bridge) script += " " + ShellQuoteForTest(argument);
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh", script + "\n"));
	fs::permissions(temp.root / "ssh", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	const auto signal_links = [&links](int signal)
	{
		std::ifstream pids(links);
		for (pid_t pid = 0; pids >> pid;) (void)::kill(pid, signal);
	};

	AppSideProxy proxy(token);
	host.StartProxy(proxy.process, uam::remote::BuildProcessProxySpec("slow-ack", temp.root, command, {}, true, token));
	proxy.Send(LargestDeliveryLine(token, "prompt-1"));
	// Read without answering, so the confirmation of this output is still to come when the link stops.
	const std::string marker = std::string(uam::remote::kRemoteOutputMarkerPrefix) + token + " ";
	std::array<char, 4096> bytes{};
	for (int attempt = 0; attempt < ProxyPollAttempts(3000); ++attempt)
	{
		const auto count = PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(proxy.process, bytes.data(), bytes.size(), &error);
		if (count > 0) proxy.output.append(bytes.data(), static_cast<std::size_t>(count));
		const std::size_t start = proxy.output.find(marker);
		if (start != std::string::npos && proxy.output.find('\n', start) != std::string::npos) break;
		if (count <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(proxy.output.find(marker) != std::string::npos);
	signal_links(SIGSTOP);
	bool queued = false;
	const bool taken = proxy.Until([&]
	{
		if (!queued) proxy.Send(LargestDeliveryLine(token, "prompt-2"));
		queued = true;
		return proxy.process.stdin_writer->PendingBytes() == 0;
	});
	signal_links(SIGCONT);
	if (!taken) throw TestFailure("The prompt did not leave the app while the host was confirming output: " + proxy.diagnostics);
	if (!proxy.Until([&] { return proxy.output.find(DeliveryReceipt(token, "prompt-2")) != std::string::npos; }))
		throw TestFailure("The prompt was not delivered after the link recovered: " + proxy.diagnostics);
	proxy.Send(uam::remote::kRemoteStopControlLine);
	UAM_ASSERT(proxy.Until([&] { return proxy.exited; }));
	UAM_ASSERT_EQ(proxy.exit_code, 0);
}

// Over SSH every connection is a new bridge to the one resident helper, so a connection that drops (a lost network,
// a sleeping laptop, a killed ssh) ends only that bridge, in the middle of whatever it carried. A streamed upload cut
// off that way left its partial temporary file and upload record on the host, and the attachment batch could not
// remove the copies it had already committed. The client now reaches the helper again for both.
UAM_TEST(RemoteStreamedUploadCutOffByADroppedConnectionLeavesNothingOnTheHost)
{
	TempDir temp("uam-upload-drop");
	const ProxyTestHost host(temp.root);
	// The stand-in bridge records its process id, so the test can end it the way a lost ssh process ends.
	const fs::path bridge_pid = temp.root / "bridge.pid";
	std::string script = "#!/bin/sh\necho $$ > " + ShellQuoteForTest(bridge_pid.string()) + "\nexec";
	for (const std::string& argument : host.bridge) script += " " + ShellQuoteForTest(argument);
	const fs::path bridge = temp.root / "bridge.sh";
	UAM_ASSERT(uam::io::WriteTextFile(bridge, script + "\n"));
	const auto current_bridge = [&bridge_pid] { return static_cast<pid_t>(std::stol(ReadFile(bridge_pid))); };
	const auto drop_connection = [&current_bridge]
	{
		const pid_t pid = current_bridge();
		const bool killed = pid > 0 && ::kill(pid, SIGKILL) == 0;
		// Let the killed bridge end before the client writes its next request to it.
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		return killed ? pid : pid_t{0};
	};

	// Several transfer chunks, not a whole number of them.
	const std::uintmax_t size = 4 * 256 * 1024 + 123;
	const fs::path source = temp.root / "clip.bin";
	{
		std::ofstream out(source, std::ios::binary);
		for (std::uintmax_t index = 0; index < size; ++index) out.put(static_cast<char>(index * 31 % 251));
	}
	const fs::path folder = temp.root / "workspace" / ".UAM" / "attachments" / "chat-drop";
	const auto partial = [&folder](const std::string& upload_id) { return folder / (".uam-upload-" + upload_id + ".tmp"); };
	uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
	    std::vector<std::string>{"/bin/sh", bridge.string()}, host.version);
	std::string error;
	UAM_ASSERT(client.Connect(&error));

	// The batch's first attachment commits.
	const fs::path first = folder / "0-first.bin";
	UAM_ASSERT(client.UploadFileFromPath("attachment-first", first, source, {}, &error));
	UAM_ASSERT_EQ(fs::file_size(first), size);

	// The connection drops once the second attachment's first chunk is on the host.
	const fs::path second = folder / "1-second.bin";
	bool partial_written = false;
	pid_t dropped = 0;
	error.clear();
	UAM_ASSERT(!client.UploadFileFromPath("attachment-second", second, source,
	    [&](std::uintmax_t, std::uintmax_t)
	    {
		    if (dropped != 0) return;
		    partial_written = fs::exists(partial("attachment-second"));
		    dropped = drop_connection();
	    }, &error));
	UAM_ASSERT(partial_written);
	UAM_ASSERT(dropped != 0);
	UAM_ASSERT(!error.empty());
	// The client reached the helper again through a new bridge and aborted: no partial file and no upload record,
	// so the same upload id begins afresh instead of being refused as in use.
	UAM_ASSERT(!fs::exists(partial("attachment-second")));
	UAM_ASSERT(!fs::exists(second));
	UAM_ASSERT(client.IsConnected());
	UAM_ASSERT(current_bridge() != dropped);
	const fs::path retry = folder / "2-retry.bin";
	UAM_ASSERT(client.UploadFile("attachment-second", retry, "retry", &error));

	// The batch then removes its committed copy over a connection that has also dropped: the removal reconnects once.
	UAM_ASSERT(drop_connection() != 0);
	UAM_ASSERT(client.RemoveFile("cleanup-0", first, &error));
	UAM_ASSERT(!fs::exists(first));
	// A removal on a client that is already disconnected connects first.
	client.Disconnect();
	UAM_ASSERT(client.RemoveFile("cleanup-1", retry, &error));
	UAM_ASSERT(!fs::exists(retry));
	client.Disconnect();
}
#endif

UAM_TEST(RemoteGitCommitWorksInAFolderWithANonAsciiName)
{
	if (!GitAvailableForTests()) return;
	TempDir temp("uam-vcs-folder-name");
	const ProxyTestHost service(temp.root);
	const ScopedEnvVar path("PATH", service.environment.front().second);
	// A Windows controller reads a narrow path in its own code page, so the folder name must be handed over as UTF-8.
	const fs::path repository = temp.root / uam::paths::PathFromUtf8("d\xC3\xA9p\xC3\xB4t \xE6\x97\xA5\xE6\x9C\xAC");
	fs::create_directories(repository);
	UAM_ASSERT(RunGitForTest(repository, "init"));
	UAM_ASSERT(RunGitForTest(repository, "config user.email uam@example.test"));
	UAM_ASSERT(RunGitForTest(repository, "config user.name UAM"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "tracked.txt", "v1\n"));
	UAM_ASSERT(RunGitForTest(repository, "add tracked.txt"));
	UAM_ASSERT(RunGitForTest(repository, "commit -m baseline"));
	UAM_ASSERT(uam::io::WriteTextFile(repository / "tracked.txt", "v2\n"));

	uam::AppState app;
	app.data_root = temp.root / "data";
	ExecutionHost host;
	host.id = "folder-name-host";
	host.label = "Folder name host";
	host.transport = "ssh";
	host.ssh_alias = "test-host";
#if defined(_WIN32)
	host.platform = "windows";
#else
	host.platform = "linux";
#endif
	host.architecture = "arm64";
	host.runner_version = service.version;
	host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
	host.runner_status = "ready";
	app.settings.execution_hosts.push_back(host);
	ChatSession chat;
	chat.id = "folder-name-chat";
	chat.execution_host_id = host.id;
	chat.workspace_directory = uam::paths::Utf8PathString(repository);

	// The commit copies and removes the staging area by path as well as running Git in the folder.
	const uam::VcsCommitResult committed = uam::VcsCommitService().Commit(app, chat, uam::VcsType::Git, "from a named folder", {"tracked.txt"});
	if (!committed.ok) throw TestFailure(committed.error);
	UAM_ASSERT(committed.status.changed_files.empty());
	UAM_ASSERT(RunGitForTest(repository, "diff --quiet HEAD"));
	for (const fs::directory_entry& entry : fs::directory_iterator(repository / ".git"))
		UAM_ASSERT(uam::paths::Utf8PathString(entry.path().filename()).find("uam-backup") == std::string::npos);
}

UAM_TEST(RemoteRunnerProxyUsesTheConfiguredVersionAndAttachOnlyNeverStartsOrDuplicates)
{
	TempDir temp("uam-runner-proxy-reattach");
	const ProxyTestHost host(temp.root);
	auto& process_service = PlatformServicesFactory::Instance().process_service;
	std::string error;
	const auto run_proxy = [&](const std::string& spec, std::string& output)
	{ return host.RunProxy(spec, output); };

	const fs::path missing_marker = temp.root / "missing-started";
	std::string output;
	UAM_ASSERT_EQ(run_proxy(uam::remote::BuildProcessProxySpec(
	                            "missing-session", temp.root,
	                            ProxyProvider({"mark", missing_marker.string()}), {}, true),
	                        output),
	              70);
	UAM_ASSERT(!fs::exists(missing_marker));

	const fs::path starts = temp.root / "starts";
	const std::vector<std::string> command = ProxyProvider({"mark", starts.string(), "recovered"});
	uam::remote::RunnerClient client(process_service, host.bridge, host.version);
	UAM_ASSERT(client.Connect(&error));
	const std::string existing_token = "existing-process-token";
	UAM_ASSERT(client.StartProcess("existing-session", temp.root, command, {}, &error,
	                               false, existing_token));
	for (int attempt = 0; attempt < ProxyPollAttempts(100) && !fs::exists(starts); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(starts));
	UAM_ASSERT(client.CloseProcessInput("existing-session", &error));
	client.Disconnect();

	output.clear();
	UAM_ASSERT_EQ(run_proxy(uam::remote::BuildProcessProxySpec(
	                            "existing-session", temp.root, command, {}, false,
	                            existing_token),
	                        output),
	              70);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(starts), std::string("x"));

	output.clear();
	UAM_ASSERT_EQ(run_proxy(uam::remote::BuildProcessProxySpec(
	                            "existing-session", temp.root, command, {}, true,
	                            existing_token),
	                        output),
	              0);
	UAM_ASSERT(output.starts_with(
	    std::string(R"({"jsonrpc":"2.0","method":"uam/remoteAttached"})") +
	    "\nrecovered"));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(starts), std::string("x"));

	const std::vector<std::string> rewind_command = ProxyProvider({"print", "batch-one", "batch-two"});
	UAM_ASSERT(client.Connect(&error));
	const std::string rewind_token = "rewind-process-token";
	UAM_ASSERT(client.StartProcess(
	    "rewind-session", temp.root, rewind_command, {}, &error, false, rewind_token));
	uam::remote::ProcessPollResult committed;
	for (int attempt = 0; attempt < ProxyPollAttempts(100); ++attempt)
	{
		UAM_ASSERT(client.PollProcess("rewind-session", committed, &error));
		if (!committed.standard_output.empty() && !committed.running) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT_EQ(committed.standard_output, std::string("batch-one\nbatch-two\n"));
	UAM_ASSERT(client.AcknowledgeProcessOutput("rewind-session", committed, &error));
	uam::remote::ProcessPollResult stale_ack;
	stale_ack.stdout_cursor = std::string("batch-one\n").size();
	stale_ack.acknowledgement_required = true;
	UAM_ASSERT(client.AcknowledgeProcessOutput("rewind-session", stale_ack, &error));
	client.Disconnect();

	output.clear();
	UAM_ASSERT_EQ(run_proxy(uam::remote::BuildProcessProxySpec(
	                            "rewind-session", temp.root, rewind_command, {}, true, rewind_token,
	                            std::string("batch-one\n").size(), 0),
	                        output),
	              0);
	const std::string expected_replayed_output = "batch-two\n";
	if (output.find("batch-one") != std::string::npos ||
	    output.find(expected_replayed_output) == std::string::npos ||
	    output.find(std::string(uam::remote::kRemoteSourceExitPrefix) +
	                rewind_token + " 0\n") == std::string::npos)
		throw TestFailure("Unexpected replayed proxy output: " + nlohmann::json(output).dump());

	const std::vector<std::string> source_exit_command = ProxyProvider({"exit", "70"});
	UAM_ASSERT(client.Connect(&error));
	UAM_ASSERT(client.StartProcess(
	    "source-exit-session", temp.root, source_exit_command, {}, &error, false,
	    "source-exit-token"));
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	output.clear();
	const std::string source_exit_token = "source-exit-token";
	UAM_ASSERT_EQ(run_proxy(uam::remote::BuildProcessProxySpec(
	                            "source-exit-session", temp.root,
	                            source_exit_command, {}, true, source_exit_token),
	                        output),
	              70);
	UAM_ASSERT(output.find(R"({"jsonrpc":"2.0","method":"uam/remoteAttached"})") !=
	           std::string::npos);
	UAM_ASSERT(output.find(std::string(uam::remote::kRemoteSourceExitPrefix) +
	                       source_exit_token + " 70\n") != std::string::npos);
}

#if !defined(_WIN32)
#include <sys/file.h>
#include <unistd.h>
UAM_TEST(RemoteRunnerProxyReportsAHelperThatIsVerifiablyNotRunningOnlyForAttach)
{
	// The stand-in `ssh` fails the bridge as a host does once the helper folder is deleted, and answers the process check as told.
	const fs::path runner = RunnerBesideTests();
	auto& processes = PlatformServicesFactory::Instance().process_service;
	const auto last_stderr_line = [&](const std::string& check, bool attach_only, int& exit_code)
	{
		TempDir temp("uam-runner-proxy-helper-gone");
		const fs::path script = temp.root / "ssh";
		UAM_ASSERT(uam::io::WriteTextFile(script, "#!/bin/sh\nfor last; do :; done\ncase \"$last\" in\n*" +
		    std::string(uam::remote::kRemoteHelperNotRunningToken) + "*) " + check + ";;\n"
		    "*) echo 'sh: uam-runner: No such file or directory' >&2; exit 127;;\nesac\n"));
		fs::permissions(script, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
		uam::platform::StdioProcessPlatformFields proxy;
		std::string error;
		UAM_ASSERT(processes.StartStdioProcess(proxy, temp.root,
		    {runner.string(), "proxy", "--alias", "test-host", "--platform", "linux", "--version", "1.2.3"}, &error,
		    {{"PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin")},
		     {std::string(uam::remote::kRemoteProcessSpecEnvironment),
		      uam::remote::BuildProcessProxySpec("gone-session", temp.root, {"/bin/true"}, {}, attach_only, "gone-token")}}));
		std::string diagnostic;
		std::array<char, 256> buffer{};
		exit_code = -1;
		bool exited = false;
		for (int attempt = 0; attempt < ProxyPollAttempts(3000); ++attempt)
		{
			const std::ptrdiff_t count = processes.ReadStdioProcessStderr(proxy, buffer.data(), buffer.size(), &error);
			if (count > 0) { diagnostic.append(buffer.data(), static_cast<std::size_t>(count)); continue; }
			if (exited) break;
			exited = processes.PollStdioProcessExited(proxy, &exit_code);
			if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		processes.StopStdioProcess(proxy, true);
		processes.CloseStdioProcessHandles(proxy);
		UAM_ASSERT(exited);
		const std::string_view trimmed = uam::strings::TrimAsciiView(diagnostic);
		const std::size_t line = trimmed.find_last_of('\n');
		return std::string(line == std::string_view::npos ? trimmed : trimmed.substr(line + 1));
	};
	const std::string gone(uam::remote::kRemoteHelperNotRunningLine);
	const std::string token(uam::remote::kRemoteHelperNotRunningToken);
	int exit_code = -1;
	// Reachable host, bridge cannot run, and the host lists no helper of that version: the attach says so as its last line.
	UAM_ASSERT_EQ(last_stderr_line("echo " + token, true, exit_code), gone);
	UAM_ASSERT_EQ(exit_code, 70);
	// A helper still running, an unreachable host, a failed check or extra output is never reported as gone.
	for (const std::string& check : {std::string("echo UAM_HELPER_RUNNING"), std::string("exit 255"), "echo " + token + "; exit 1",
	         "echo warning; echo " + token, std::string("exit 3")})
	{
		UAM_ASSERT(last_stderr_line(check, true, exit_code) != gone);
		UAM_ASSERT_EQ(exit_code, 70);
	}
	// A fresh launch never asks: it has no saved process to settle.
	UAM_ASSERT(last_stderr_line("echo " + token, false, exit_code) != gone);
	// No check exists for a platform without a readable process table, or for input that is not plain text.
	UAM_ASSERT(!uam::remote::RemoteProcessCheckCommand("windows", "1.2.3", "sid", "").empty());
	UAM_ASSERT(uam::remote::RemoteProcessCheckCommand("windows", "1.2.3", "sid", "", false).empty());
	UAM_ASSERT(uam::remote::RemoteProcessCheckCommand("macos", "1.2.3", "sid", "/w").empty());
	UAM_ASSERT(uam::remote::RemoteProcessCheckCommand("linux", "1.2.3; rm -rf x", "sid", "/w").empty());
	UAM_ASSERT(uam::remote::RemoteProcessCheckCommand("linux", "1.2.3", "sid'; x", "/w").empty());
	UAM_ASSERT(uam::remote::RemoteProcessCheckCommand("linux", "1.2.3", "sid", "").empty());
	UAM_ASSERT(uam::remote::RemoteProcessCheckCommand("linux", "1.2.3", "sid", "relative/workspace").empty());
	// What the host found is reported as its own closing line, and none of those lines settles a stop.
	UAM_ASSERT_EQ(last_stderr_line("echo UAM_SESSION_PROCESS_RUNNING", true, exit_code), std::string(uam::remote::kRemoteSessionProcessRunningLine));
	UAM_ASSERT_EQ(last_stderr_line("echo UAM_HELPER_RUNNING", true, exit_code), std::string(uam::remote::kRemoteHelperUnreachableLine));
}

UAM_TEST(RemoteRunnerProxyAsksTheHostBeforeAnAbsentAnswerStands)
{
	// A real helper that has no record of the session answers "does not exist"; on Linux the host's process table decides
	// whether that stands. The stand-in `ssh` opens the real bridge and answers the process check as told.
	TempDir temp("uam-runner-proxy-absent-answer");
	const ProxyTestHost host(temp.root);
	auto& processes = PlatformServicesFactory::Instance().process_service;
	const auto last_stderr_line = [&](const std::string& check, const std::string& platform)
	{
		std::string bridge;
		for (const std::string& part : host.bridge) bridge += " \"" + part + "\"";
		const fs::path script = temp.root / "ssh";
		UAM_ASSERT(uam::io::WriteTextFile(script, "#!/bin/sh\nfor last; do :; done\ncase \"$last\" in\n*" +
		    std::string(uam::remote::kRemoteHelperNotRunningToken) + "*) " + check + ";;\n*) exec" + bridge + ";;\nesac\n"));
		fs::permissions(script, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
		uam::platform::StdioProcessPlatformFields proxy;
		std::string error;
		auto environment = host.environment;
		environment.emplace_back(std::string(uam::remote::kRemoteProcessSpecEnvironment),
		    uam::remote::BuildProcessProxySpec("never-started-session", temp.root, {"/bin/true"}, {}, true, "never-started-token"));
		UAM_ASSERT(processes.StartStdioProcess(proxy, temp.root,
		    {host.runner.string(), "proxy", "--alias", "test-host", "--platform", platform, "--version", host.version}, &error, environment));
		std::string diagnostic;
		std::array<char, 256> buffer{};
		int exit_code = -1;
		bool exited = false;
		for (int attempt = 0; attempt < ProxyPollAttempts(3000); ++attempt)
		{
			const std::ptrdiff_t count = processes.ReadStdioProcessStderr(proxy, buffer.data(), buffer.size(), &error);
			if (count > 0) { diagnostic.append(buffer.data(), static_cast<std::size_t>(count)); continue; }
			if (exited) break;
			exited = processes.PollStdioProcessExited(proxy, &exit_code);
			if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		processes.StopStdioProcess(proxy, true);
		processes.CloseStdioProcessHandles(proxy);
		UAM_ASSERT(exited);
		UAM_ASSERT_EQ(exit_code, 70);
		const std::string_view trimmed = uam::strings::TrimAsciiView(diagnostic);
		const std::size_t line = trimmed.find_last_of('\n');
		return std::string(line == std::string_view::npos ? trimmed : trimmed.substr(line + 1));
	};
	const std::string absent = "The remote process does not exist.";
	const std::string token(uam::remote::kRemoteHelperNotRunningToken);
	// Nothing of the session is left on the host: the helper's answer stands, as before.
	UAM_ASSERT_EQ(last_stderr_line("echo " + token, "linux"), absent);
	// A process outlived the earlier helper, or the host could not be read: the answer no longer closes the attach.
	UAM_ASSERT_EQ(last_stderr_line("echo UAM_SESSION_PROCESS_RUNNING", "linux"), std::string(uam::remote::kRemoteSessionProcessRunningLine));
	UAM_ASSERT_EQ(last_stderr_line("exit 3", "linux"), std::string(uam::remote::kRemoteProcessUncheckedLine));
	UAM_ASSERT_EQ(last_stderr_line("exit 255", "linux"), std::string(uam::remote::kRemoteProcessUncheckedLine));
	UAM_ASSERT_EQ(last_stderr_line("echo warning; echo " + token, "linux"), std::string(uam::remote::kRemoteProcessUncheckedLine));
	// The scan after an answer looks only for the session's processes; the helper that just answered is not a finding.
	UAM_ASSERT(uam::remote::RemoteProcessCheckCommand("linux", "1.2.3", "sid", "/w", false).find("UAM_HELPER_RUNNING") == std::string::npos);
	UAM_ASSERT(uam::remote::RemoteProcessCheckCommand("linux", "1.2.3", "sid", "/w", true).find("UAM_HELPER_RUNNING") != std::string::npos);
}

namespace
{
	// Runs one shell command to its exit and returns its trimmed standard output.
	std::string RunShellForTest(const std::vector<std::string>& argv, int& exit_code, const std::vector<std::pair<std::string, std::string>>& environment = {})
	{
		auto& processes = PlatformServicesFactory::Instance().process_service;
		uam::platform::StdioProcessPlatformFields process;
		std::string error;
		TempDir temp("uam-helper-check-shell");
		UAM_ASSERT(processes.StartStdioProcess(process, temp.root, argv, &error, environment));
		processes.CloseStdioProcessInput(process);
		std::string output;
		std::array<char, 256> buffer{};
		exit_code = -1;
		bool exited = false;
		for (int attempt = 0; attempt < 3000; ++attempt)
		{
			const std::ptrdiff_t count = processes.ReadStdioProcessStdout(process, buffer.data(), buffer.size(), &error);
			if (count > 0) { output.append(buffer.data(), static_cast<std::size_t>(count)); continue; }
			if (exited) break;
			exited = processes.PollStdioProcessExited(process, &exit_code);
			if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		processes.StopStdioProcess(process, true);
		processes.CloseStdioProcessHandles(process);
		UAM_ASSERT(exited);
		return std::string(uam::strings::TrimAsciiView(output));
	}
}

UAM_TEST(RemoteHelperCheckScriptRunsAgainstAProcessTableAndFailsClosed)
{
	// The real Linux script, run by sh against a process table laid out as files, so every branch executes on any POSIX machine.
	TempDir temp("uam-helper-check-table");
	const fs::path root = temp.root / "proc";
	// The awkward folder name is the point: it is passed through the shell as data.
	const fs::path workspace = temp.root / "work space 'quoted' \"too\"";
	fs::create_directories(root / "self");
	fs::create_directories(workspace / "nested");
	fs::create_directories(temp.root / "elsewhere");
	fs::create_symlink("/bin/sh", root / "self" / "exe");
	const std::string token(uam::remote::kRemoteHelperNotRunningToken);
	const std::string marker = std::string(uam::remote::kRemoteSessionEnvironment) + "=session-1";
	const std::string other_marker = std::string(uam::remote::kRemoteSessionEnvironment) + "=session-2";
	int next_pid = 100;
	// session_leader 0 means the process leads its own session.
	const auto add = [&](const std::string& exe, const std::string& name, const std::string& environ, const std::string& cwd,
	    const std::string& state = "S (sleeping)", int session_leader = 0)
	{
		const int pid = next_pid++;
		const fs::path process = root / std::to_string(pid);
		fs::create_directories(process);
		UAM_ASSERT(uam::io::WriteTextFile(process / "status", "Name:\t" + name + "\nState:\t" + state + "\n"));
		UAM_ASSERT(uam::io::WriteTextFile(process / "stat", std::to_string(pid) + " (" + name + " (x)) S 1 " + std::to_string(pid) + " " +
		    std::to_string(session_leader == 0 ? pid : session_leader) + " 0 -1\n"));
		if (!exe.empty()) fs::create_symlink(exe, process / "exe");
		UAM_ASSERT(uam::io::WriteTextFile(process / "environ", environ));
		if (!cwd.empty()) fs::create_symlink(cwd, process / "cwd");
		return process;
	};
	const auto run_in = [&](const fs::path& folder, bool check_helper, int& exit_code)
	{
		const std::string script = uam::remote::RemoteProcessCheckCommand("linux", "1.2.3", "session-1", folder.string(), check_helper, root.string());
		UAM_ASSERT(!script.empty());
		if (fs::exists("/bin/zsh"))
		{
			// The account's login shell only starts sh, so what it makes of the script's patterns cannot change the answer.
			int zsh_exit = -1;
			const std::string through_zsh = RunShellForTest({"/bin/zsh", "-c", script}, zsh_exit);
			const std::string through_sh = RunShellForTest({"/bin/sh", "-c", script}, exit_code);
			UAM_ASSERT_EQ(through_zsh, through_sh);
			UAM_ASSERT_EQ(zsh_exit, exit_code);
			return through_sh;
		}
		return RunShellForTest({"/bin/sh", "-c", script}, exit_code);
	};
	const auto expect_in = [&](const fs::path& folder, const fs::path& process, const std::string& output, int expected_exit = 0, bool check_helper = true)
	{
		int exit_code = -1;
		const std::string actual = run_in(folder, check_helper, exit_code);
		fs::permissions(process / "environ", fs::perms::owner_read | fs::perms::owner_write);
		fs::remove_all(process);
		if (actual != output || exit_code != expected_exit)
			throw TestFailure("Expected '" + output + "' exit " + std::to_string(expected_exit) + ", got '" + actual + "' exit " + std::to_string(exit_code));
	};
	const auto expect = [&](const fs::path& process, const std::string& output, int expected_exit = 0, bool check_helper = true)
	{ expect_in(workspace, process, output, expected_exit, check_helper); };
	const std::string plain = std::string("HOME=/home/u") + '\0' + "PATH=/usr/bin" + '\0';
	const std::string resolved_workspace = fs::canonical(workspace).string();
	// Unrelated processes of this account: another helper version, another session's process elsewhere, and the SSH
	// session's own server process, which hides its details from its own account.
	add("/home/u/.uam/9.9.9/uam-runner", "uam-runner", plain, "/");
	add("/usr/bin/node", "node", plain + other_marker + '\0', (temp.root / "elsewhere").string());
	add("", "sshd", "", "");
	int exit_code = -1;
	UAM_ASSERT_EQ(run_in(workspace, true, exit_code), token);
	UAM_ASSERT_EQ(exit_code, 0);
	// A helper of this version, also once its file was deleted or its folder renamed with the version kept, or when only its name can be read.
	expect(add("/home/u/.uam/1.2.3/uam-runner", "uam-runner", plain, "/"), "UAM_HELPER_RUNNING");
	expect(add("/home/u/.uam/1.2.3/uam-runner (deleted)", "uam-runner", plain, "/"), "UAM_HELPER_RUNNING");
	expect(add("/home/u/.uam/1.2.3.old/uam-runner", "uam-runner", plain, "/"), "UAM_HELPER_RUNNING");
	expect(add("", "uam-runner", "", ""), "UAM_HELPER_RUNNING");
	// After the helper itself answered, a helper is not a finding.
	expect(add("/home/u/.uam/1.2.3/uam-runner", "uam-runner", plain, "/"), token, 0, false);
	expect(add("", "uam-runner", "", ""), token, 0, false);
	// A process of this session that outlived its helper: marked by a new helper, or unmarked and working in the workspace.
	expect(add("/usr/bin/node", "node", plain + marker + '\0', "/"), "UAM_SESSION_PROCESS_RUNNING");
	expect(add("/usr/bin/node", "node", marker + '\0' + plain, "/"), "UAM_SESSION_PROCESS_RUNNING", 0, false);
	expect(add("/usr/bin/node", "node", plain, resolved_workspace), "UAM_SESSION_PROCESS_RUNNING");
	expect(add("/usr/bin/node", "node", plain, resolved_workspace + "/nested"), "UAM_SESSION_PROCESS_RUNNING", 0, false);
	// Another session's process working in the same folder is that session's, not a survivor of this one.
	expect(add("/usr/bin/node", "node", plain + other_marker + '\0', resolved_workspace), token);
	// A marker that only contains this session's text, a sibling folder and a dead process prove nothing.
	expect(add("/usr/bin/node", "node", plain + marker + "-other" + '\0', "/"), token);
	expect(add("/usr/bin/node", "node", plain, resolved_workspace + "-sibling"), token);
	expect(add("/usr/bin/node", "node", plain + marker + '\0', resolved_workspace, "Z (zombie)"), token);
	// A process that cannot be judged gives no answer: one that hides its details and is not a known exception, or one
	// whose environment or folder cannot be read.
	expect(add("", "ssh-agent", "", ""), "", 3);
	// systemd's per-user PAM holder hides its details on every systemd login; it must not leave a lost process unconfirmable forever.
	expect(add("", "(sd-pam)", "", ""), token);
	expect(add("", "(sd-pam)x", "", ""), "", 3);
	{
		const fs::path hidden = add("/usr/bin/node", "node", plain, "/");
		fs::permissions(hidden / "environ", fs::perms::none);
		expect(hidden, "", 3);
	}
	expect(add("/usr/bin/node", "node", plain, ""), "", 3);
	// A workspace that was deleted still matches the folder its processes were left in.
	{
		const fs::path gone = temp.root / "elsewhere" / "deleted workspace";
		const std::string resolved_gone = fs::canonical(temp.root / "elsewhere").string() + "/deleted workspace";
		expect_in(gone, add("/usr/bin/node", "node", plain, resolved_gone + " (deleted)"), "UAM_SESSION_PROCESS_RUNNING");
		expect_in(gone, add("/usr/bin/node", "node", plain, resolved_gone + "/sub (deleted)"), "UAM_SESSION_PROCESS_RUNNING");
		expect_in(gone, add("/usr/bin/node", "node", plain, resolved_workspace), token);
	}
	// The root as a workspace matches every folder below it.
	expect_in("/", add("/usr/bin/node", "node", plain, "/srv/project"), "UAM_SESSION_PROCESS_RUNNING");
	// Nothing is assumed about who sits in the workspace: your own shell there counts too.
	expect(add("/bin/bash", "bash", plain, resolved_workspace), "UAM_SESSION_PROCESS_RUNNING");
	// A process table that cannot be read gives no answer at all.
	fs::remove(root / "self" / "exe");
	UAM_ASSERT_EQ(run_in(workspace, true, exit_code), std::string());
	UAM_ASSERT_EQ(exit_code, 3);
}

UAM_TEST(RunnerStopRefusesAServiceThatHoldsItsLockButDoesNotAnswer)
{
	TempDir temp("uam-runner-stop-unreachable");
	const fs::path socket = temp.root / "runner.sock";
	const fs::path runner = RunnerBesideTests();
	int exit_code = -1;
	// No service was ever here.
	(void)RunShellForTest({runner.string(), "stop", "--socket", socket.string()}, exit_code);
	UAM_ASSERT_EQ(exit_code, 0);
	// A service that still holds its lock with no reachable socket may own processes: replacing it is refused.
	const int lock = open((socket.string() + ".lock").c_str(), O_RDWR | O_CREAT, 0600);
	UAM_ASSERT(lock >= 0);
	UAM_ASSERT_EQ(flock(lock, LOCK_EX | LOCK_NB), 0);
	(void)RunShellForTest({runner.string(), "stop", "--socket", socket.string()}, exit_code);
	UAM_ASSERT_EQ(exit_code, 2);
	// Once it has exited, its lock is free and the stop is a no-op again.
	UAM_ASSERT_EQ(flock(lock, LOCK_UN), 0);
	(void)close(lock);
	(void)RunShellForTest({runner.string(), "stop", "--socket", socket.string()}, exit_code);
	UAM_ASSERT_EQ(exit_code, 0);
}

UAM_TEST(RemoteHelperMarksEveryProcessItStartsWithItsSession)
{
	TempDir temp("uam-runner-session-marker");
	const ProxyTestHost host(temp.root);
	uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, host.bridge, host.version);
	std::string error;
	UAM_ASSERT(client.Connect(&error));
	const fs::path seen = temp.root / "seen-session";
	UAM_ASSERT(client.StartProcess("marked-session", temp.root,
	    {"/bin/sh", "-c", "printf %s \"$" + std::string(uam::remote::kRemoteSessionEnvironment) + "\" > '" + seen.string() + ".tmp' && mv '" + seen.string() + ".tmp' '" + seen.string() + "'"},
	    {}, &error, false, "marked-session-token"));
	for (int attempt = 0; attempt < ProxyPollAttempts(300) && !fs::exists(seen); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(seen), std::string("marked-session"));
	client.Disconnect();
}

#if defined(__linux__)
UAM_TEST(RemoteHelperCheckScriptReadsTheRealLinuxProcessTable)
{
	// The same script against /proc: a live copy of the helper under a version folder, then a marked process, then neither.
	TempDir temp("uam-helper-check-linux");
	const std::string version = "0.0.0-helper-check-fixture";
	const fs::path workspace = temp.root / "workspace";
	fs::create_directories(workspace);
	fs::create_directories(temp.root / version);
	const fs::path helper = temp.root / version / "uam-runner";
	fs::copy_file(RunnerBesideTests(), helper);
	const std::string script = uam::remote::RemoteProcessCheckCommand("linux", version, "linux-check-session", workspace.string());
	auto& processes = PlatformServicesFactory::Instance().process_service;
	std::string error;
	int exit_code = -1;
	UAM_ASSERT_EQ(RunShellForTest({"/bin/sh", "-c", script}, exit_code), std::string(uam::remote::kRemoteHelperNotRunningToken));
	UAM_ASSERT_EQ(exit_code, 0);
	{
		uam::platform::StdioProcessPlatformFields running;
		UAM_ASSERT(processes.StartStdioProcess(running, temp.root, {helper.string(), "bridge-direct"}, &error));
		UAM_ASSERT_EQ(RunShellForTest({"/bin/sh", "-c", script}, exit_code), std::string("UAM_HELPER_RUNNING"));
		processes.StopStdioProcess(running, true);
		processes.CloseStdioProcessHandles(running);
	}
	{
		uam::platform::StdioProcessPlatformFields marked;
		UAM_ASSERT(processes.StartStdioProcess(marked, temp.root, {"/bin/sleep", "30"}, &error,
		    {{std::string(uam::remote::kRemoteSessionEnvironment), "linux-check-session"}}));
		UAM_ASSERT_EQ(RunShellForTest({"/bin/sh", "-c", script}, exit_code), std::string("UAM_SESSION_PROCESS_RUNNING"));
		processes.StopStdioProcess(marked, true);
		processes.CloseStdioProcessHandles(marked);
	}
	{
		uam::platform::StdioProcessPlatformFields working;
		UAM_ASSERT(processes.StartStdioProcess(working, workspace, {"/bin/sleep", "30"}, &error));
		UAM_ASSERT_EQ(RunShellForTest({"/bin/sh", "-c", script}, exit_code), std::string("UAM_SESSION_PROCESS_RUNNING"));
		processes.StopStdioProcess(working, true);
		processes.CloseStdioProcessHandles(working);
	}
	UAM_ASSERT_EQ(RunShellForTest({"/bin/sh", "-c", script}, exit_code), std::string(uam::remote::kRemoteHelperNotRunningToken));
}
#endif
#else
UAM_TEST(RemoteHelperCheckScriptRunsOnWindows)
{
	// The real PowerShell check against this machine: a live copy of the helper under a version folder, then none.
	TempDir temp("uam-helper-check-windows");
	const std::string version = "0.0.0-helper-check-fixture";
	fs::create_directories(temp.root / version);
	const fs::path helper = temp.root / version / "uam-runner.exe";
	fs::copy_file(RunnerBesideTests(), helper);
	const std::string command = uam::remote::RemoteProcessCheckCommand("windows", version, "windows-check-session", "");
	std::vector<std::string> argv;
	for (std::size_t start = 0; start < command.size();)
	{
		const std::size_t end = std::min(command.find(' ', start), command.size());
		argv.push_back(command.substr(start, end - start));
		start = end + 1;
	}
	auto& processes = PlatformServicesFactory::Instance().process_service;
	const auto run = [&]
	{
		uam::platform::StdioProcessPlatformFields process;
		std::string error;
		UAM_ASSERT(processes.StartStdioProcess(process, temp.root, argv, &error));
		processes.CloseStdioProcessInput(process);
		std::string output;
		std::array<char, 256> buffer{};
		int exit_code = -1;
		bool exited = false;
		for (int attempt = 0; attempt < 6000; ++attempt)
		{
			const std::ptrdiff_t count = processes.ReadStdioProcessStdout(process, buffer.data(), buffer.size(), &error);
			if (count > 0) { output.append(buffer.data(), static_cast<std::size_t>(count)); continue; }
			if (exited) break;
			exited = processes.PollStdioProcessExited(process, &exit_code);
			if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		processes.StopStdioProcess(process, true);
		processes.CloseStdioProcessHandles(process);
		UAM_ASSERT(exited);
		UAM_ASSERT_EQ(exit_code, 0);
		return std::string(uam::strings::TrimAsciiView(output));
	};
	// A helper process whose path cannot be read counts as running. Other tests start and stop helpers at the same time, and
	// one that is starting or exiting has no readable path for a moment, so "not running" is given a few tries.
	const auto not_running_soon = [&]
	{
		std::string last;
		for (int attempt = 0; attempt < 20; ++attempt)
		{
			last = run();
			if (last == uam::remote::kRemoteHelperNotRunningToken) return;
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
		}
		throw TestFailure("No helper is under the fixture folder, yet the check kept answering: " + last);
	};
	not_running_soon();
	uam::platform::StdioProcessPlatformFields running;
	std::string error;
	UAM_ASSERT(processes.StartStdioProcess(running, temp.root, {helper.string(), "bridge-direct"}, &error));
	UAM_ASSERT_EQ(run(), std::string("UAM_HELPER_RUNNING"));
	processes.StopStdioProcess(running, true);
	processes.CloseStdioProcessHandles(running);
	not_running_soon();
}
#endif

UAM_TEST(RemoteRunnerProxyRelaysRealProviderStdioWithoutBlockingTheAppTransport)
{
	TempDir temp("uam-runner-proxy");
	const ProxyTestHost host(temp.root);
	auto& service = PlatformServicesFactory::Instance().process_service;
	std::string error;
	const std::string delivery_token = "test-delivery-token";
	const std::string spec = uam::remote::BuildProcessProxySpec(
	    "acp-proxy-test", temp.root,
	    ProxyProvider({"echo-lines", "reply:"}),
	    {}, false, delivery_token);
	uam::platform::StdioProcessPlatformFields proxy;
	host.StartProxy(proxy, spec);

	std::string output;
	std::array<char, 256> buffer{};
	const auto acknowledge_output = [&]
	{
		const std::string marker = std::string(uam::remote::kRemoteOutputMarkerPrefix) +
		                           delivery_token + " ";
		for (std::size_t start = output.find(marker); start != std::string::npos;
		     start = output.find(marker))
		{
			const std::size_t end = output.find('\n', start);
			if (end == std::string::npos) break;
			const std::string ack = std::string(uam::remote::kRemoteOutputAckPrefix) +
			                        delivery_token + " " +
			                        output.substr(start + marker.size(), end - start - marker.size()) +
			                        "\n";
			UAM_ASSERT(service.WriteToStdioProcess(proxy, ack.data(), ack.size(), &error));
			output.erase(start, end - start + 1);
		}
	};
	for (int message = 0; message < 16; ++message)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(message));
		const std::string input = "line-" + std::to_string(message) + "\n";
		UAM_ASSERT(service.WriteToStdioProcess(proxy, input.data(), input.size(), &error));
		const std::string expected = "reply:line-" + std::to_string(message) + "\n";
		for (int attempt = 0; attempt < ProxyPollAttempts(300) && output.find(expected) == std::string::npos;
		     ++attempt)
		{
			const std::ptrdiff_t read = service.ReadStdioProcessStdout(
			    proxy, buffer.data(), buffer.size(), &error);
			if (read > 0) output.append(buffer.data(), static_cast<std::size_t>(read));
			acknowledge_output();
			if (output.find(expected) == std::string::npos)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		if (output.find(expected) == std::string::npos)
		{
			std::string diagnostics;
			const std::ptrdiff_t diagnostic_read = service.ReadStdioProcessStderr(
			    proxy, buffer.data(), buffer.size(), &error);
			if (diagnostic_read > 0)
				diagnostics.assign(buffer.data(), static_cast<std::size_t>(diagnostic_read));
			int early_exit_code = -1;
			const bool exited = service.PollStdioProcessExited(proxy, &early_exit_code);
			throw TestFailure("Missing relayed response " + expected + " after: " + output +
			                  " stderr: " + diagnostics + " exited=" +
			                  (exited ? std::to_string(early_exit_code) : "false"));
		}
	}
	service.CloseStdioProcessInput(proxy);

	int exit_code = -1;
	for (int attempt = 0; attempt < ProxyPollAttempts(500); ++attempt)
	{
		const std::ptrdiff_t read = service.ReadStdioProcessStdout(
		    proxy, buffer.data(), buffer.size(), &error);
		if (read > 0) output.append(buffer.data(), static_cast<std::size_t>(read));
		acknowledge_output();
		if (service.PollStdioProcessExited(proxy, &exit_code)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	service.CloseStdioProcessHandles(proxy);
	UAM_ASSERT_EQ(exit_code, 0);
	for (int message = 0; message < 16; ++message)
		UAM_ASSERT(output.find("reply:line-" + std::to_string(message) + "\n") !=
		           std::string::npos);

	// Closing the local proxy transport is a detach, not authority to close the
	// helper-owned provider stdin. A fresh bridge must reach the same process.
	uam::remote::RunnerClient reattached(service, host.bridge, host.version);
	reattached.SetProcessControlToken("acp-proxy-test", delivery_token);
	UAM_ASSERT(reattached.Connect(&error));
	uam::remote::ProcessPollResult still_running;
	UAM_ASSERT(reattached.PollProcess("acp-proxy-test", still_running, &error));
	UAM_ASSERT(still_running.running);
	UAM_ASSERT(reattached.WriteProcess("acp-proxy-test", "after-reconnect\n", &error));
	UAM_ASSERT(reattached.CloseProcessInput("acp-proxy-test", &error));
	std::string recovered_output;
	for (int attempt = 0; attempt < ProxyPollAttempts(300); ++attempt)
	{
		uam::remote::ProcessPollResult polled;
		UAM_ASSERT(reattached.PollProcess("acp-proxy-test", polled, &error));
		recovered_output += polled.standard_output;
		UAM_ASSERT(reattached.AcknowledgeProcessOutput("acp-proxy-test", polled, &error));
		if (!polled.running) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(recovered_output.find("reply:after-reconnect\n") != std::string::npos);
	UAM_ASSERT(reattached.RemoveProcess("acp-proxy-test", &error));
}

UAM_TEST(RemoteRunnerProxyPreservesFragmentedNativeFramesAndControlReceipts)
{
	TempDir temp("uam-runner-framed-proxy");
	const ProxyTestHost host(temp.root);
	auto& service = PlatformServicesFactory::Instance().process_service;
	std::string error;
	struct ProcessGuard
	{
		uam::platform::StdioProcessPlatformFields& process;
		~ProcessGuard()
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(process, true);
			service.CloseStdioProcessHandles(process);
		}
	};
	const std::string token = "framed-proxy-private-token";
	const std::string spec = uam::remote::BuildProcessProxySpec("framed-proxy", temp.root,
	    ProxyProvider({"cat", "--headless", "--stdio"}), {}, false, token);
	uam::platform::StdioProcessPlatformFields proxy;
	ProcessGuard proxy_guard{proxy};
	host.StartProxy(proxy, spec, {"--protocol", "3"});
	const std::string body = nlohmann::json{{"id", 1}, {"method", "test"}, {"params", {{"text", std::string(18000, 'x') + "\nlast"}}}}.dump();
	const std::string frame = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
	// A small final read used to trigger the legacy line protocol flush after an
	// incomplete native frame, losing the retained prefix on the next read.
	const std::size_t prefix = frame.size() - 7;
	UAM_ASSERT(service.WriteToStdioProcess(proxy, frame.data(), prefix, &error));
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	UAM_ASSERT(service.WriteToStdioProcess(proxy, frame.data() + prefix, 7, &error));
	const std::string second = "Content-Length: 8\r\n\r\n{\"id\":2}";
	const std::string delivery = uam::remote::BuildRemoteInputDeliveryLine(token, "second-frame", second);
	UAM_ASSERT(service.WriteToStdioProcess(proxy, delivery.data(), delivery.size(), &error));
	std::string output;
	std::array<char, 32768> bytes{};
	const std::string expected = frame + second;
	const std::string marker = std::string(uam::remote::kRemoteOutputMarkerPrefix) + token + " ";
	const std::string receipt = std::string(uam::remote::kRemoteInputReceiptPrefix) + token + " second-frame\n";
	bool received = false;
	for (int attempt = 0; attempt < ProxyPollAttempts(500); ++attempt)
	{
		const auto count = service.ReadStdioProcessStdout(proxy, bytes.data(), bytes.size(), &error);
		if (count > 0) output.append(bytes.data(), static_cast<std::size_t>(count));
		for (auto start = output.find(marker); start != std::string::npos; start = output.find(marker))
		{
			const auto end = output.find('\n', start);
			if (end == std::string::npos) break;
			const std::string ack = std::string(uam::remote::kRemoteOutputAckPrefix) + token + " " + output.substr(start + marker.size(), end - start - marker.size()) + "\n";
			UAM_ASSERT(service.WriteToStdioProcess(proxy, ack.data(), ack.size(), &error));
			output.erase(start, end - start + 1);
		}
		if (auto start = output.find(receipt); start != std::string::npos)
		{
			received = true;
			output.erase(start, receipt.size());
		}
		if (received && output == expected) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(received);
	UAM_ASSERT_EQ(output, expected);
	uam::remote::RunnerClient client(service, host.bridge, host.version);
	client.SetProcessControlToken("framed-proxy", token);
	UAM_ASSERT(client.Connect(&error));
	UAM_ASSERT(client.StopProcess("framed-proxy", &error));
	UAM_ASSERT(client.RemoveProcess("framed-proxy", &error));
}

UAM_TEST(RemoteRunnerProxyStopsAndRemovesTheProviderOnlyOnTheExplicitControlLine)
{
	TempDir temp("uam-runner-proxy-stop");
	const fs::path runner = RunnerBesideTests();
	auto proxy_environment = InstallFakeSsh(temp.root, runner, "bridge-direct");
	const std::string runner_version = std::string(uam::constants::kAppVersion).substr(1);
	const std::string spec = uam::remote::BuildProcessProxySpec(
	    "acp-proxy-stop", temp.root,
	    ProxyProvider({"echo-lines", "unexpected:", "10"}),
	    {}, false, "proxy-stop-token");
	uam::platform::StdioProcessPlatformFields proxy;
	std::string error;
	auto& service = PlatformServicesFactory::Instance().process_service;
	proxy_environment.emplace_back(uam::remote::kRemoteProcessSpecEnvironment, spec);
	UAM_ASSERT(service.StartStdioProcess(
	    proxy, temp.root, {runner.string(), "proxy", "--alias", "test-host",
	                       "--platform", "linux", "--version", runner_version}, &error,
	    proxy_environment));
	AssertProxyStopAcknowledged(proxy, "proxy-stop-token");
}

UAM_TEST(RemoteRunnerProxyStopsThroughTheHelperServiceWithAnAcknowledgedOutcome)
{
	TempDir temp("uam-proxy-service-stop");
	const ProxyTestHost host(temp.root);
	const std::string session = "acp-proxy-service-stop";
	const std::string token = "proxy-service-stop-token";
	uam::platform::StdioProcessPlatformFields proxy;
	host.StartProxy(proxy, uam::remote::BuildProcessProxySpec(
	    session, temp.root, ProxyProvider({"echo-lines", "unexpected:"}), {}, false, token));
	AssertProxyStopAcknowledged(proxy, token);
	uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, host.bridge, host.version);
	client.SetProcessControlToken(session, token);
	std::string error;
	UAM_ASSERT(client.Connect(&error));
	uam::remote::ProcessPollResult removed;
	UAM_ASSERT(!client.PollProcess(session, removed, &error));
	UAM_ASSERT(error.find("does not exist") != std::string::npos);
}

// Model discovery stops on its answer before acknowledging the batch that carried it, and a chat can be stopped
// while a streamed batch waits for its acknowledgement. The stop drain must start after that delivered batch:
// starting at the last acknowledged cursor wrote the reply again, which the app logged as an unknown id.
UAM_TEST(RemoteRunnerProxyStopDoesNotReplayADeliveredUnacknowledgedBatch)
{
	TempDir temp("uam-proxy-stop-replay");
	const ProxyTestHost host(temp.root);
	const std::string token = "proxy-stop-replay-token";
	auto& service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields proxy;
	host.StartProxy(proxy, uam::remote::BuildProcessProxySpec(
	    "acp-proxy-stop-replay", temp.root, ProxyProvider({"echo-lines", "reply:"}), {}, false, token));
	std::string error;
	const std::string request = "{\"id\":2}\n";
	UAM_ASSERT(service.WriteToStdioProcess(proxy, request.data(), request.size(), &error));
	const std::string reply = "reply:{\"id\":2}\n";
	const std::string marker = std::string(uam::remote::kRemoteOutputMarkerPrefix) + token + " ";
	std::string output;
	std::array<char, 4096> buffer{};
	const auto marked = [&]
	{
		const std::size_t start = output.find(marker);
		return output.find(reply) != std::string::npos && start != std::string::npos && output.find('\n', start) != std::string::npos;
	};
	for (int attempt = 0; attempt < ProxyPollAttempts(500) && !marked(); ++attempt)
	{
		const std::ptrdiff_t count = service.ReadStdioProcessStdout(proxy, buffer.data(), buffer.size(), &error);
		if (count > 0) output.append(buffer.data(), static_cast<std::size_t>(count));
		else std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(marked());
	// No acknowledgement: the app stops first, exactly as discovery does.
	UAM_ASSERT(service.WriteToStdioProcess(proxy, uam::remote::kRemoteStopControlLine.data(), uam::remote::kRemoteStopControlLine.size(), &error));
	int exit_code = -1;
	for (int attempt = 0; attempt < ProxyPollAttempts(500); ++attempt)
	{
		const std::ptrdiff_t count = service.ReadStdioProcessStdout(proxy, buffer.data(), buffer.size(), &error);
		if (count > 0)
		{
			output.append(buffer.data(), static_cast<std::size_t>(count));
			continue;
		}
		if (service.PollStdioProcessExited(proxy, &exit_code)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	for (std::ptrdiff_t count = service.ReadStdioProcessStdout(proxy, buffer.data(), buffer.size(), &error); count > 0;
	     count = service.ReadStdioProcessStdout(proxy, buffer.data(), buffer.size(), &error))
		output.append(buffer.data(), static_cast<std::size_t>(count));
	service.CloseStdioProcessHandles(proxy);
	UAM_ASSERT_EQ(exit_code, 0);
	std::size_t replies = 0;
	for (std::size_t found = output.find(reply); found != std::string::npos; found = output.find(reply, found + reply.size())) ++replies;
	UAM_ASSERT_EQ(replies, static_cast<std::size_t>(1));
}

UAM_TEST(RemoteProxyKeepsWindowsDriveAndUncWorkspacePathsIntact)
{
	const std::vector<std::string> argv = {"codex", "--version"};
	for (const std::string& text : {std::string("C:\\Project space\\app"), std::string("\\\\server\\share\\work tree")})
	{
		const fs::path workspace = uam::paths::PathFromUtf8(text);
		const std::string spec = uam::remote::BuildProcessProxySpec("terminal", workspace, argv, {});
		std::string decoded;
		UAM_ASSERT(uam::base64::Decode(spec, decoded));
		UAM_ASSERT_EQ(nlohmann::json::parse(decoded).value("cwd", ""), text);
		const std::vector<std::string> windows_host =
		    uam::remote::BuildRemoteTerminalSshArgv("test-host", "windows", "1.2.3", workspace, argv);
		UAM_ASSERT(!windows_host.empty());
		UAM_ASSERT(windows_host.back().find(spec) != std::string::npos);
		// A Windows path is not a valid working directory on a Linux host.
		UAM_ASSERT(uam::remote::BuildRemoteTerminalSshArgv("test-host", "linux", "1.2.3", workspace, argv).empty());
#if defined(_WIN32)
		UAM_ASSERT(uam::remote::BuildRemoteMcpControlLine("channel", workspace, argv, {})
		               .starts_with(uam::remote::kRemoteMcpControlPrefix));
#endif
	}
}

#if defined(_WIN32)
UAM_TEST(WindowsControllerProxyStartsProvidersInDriveLetterAndUncWorkspaces)
{
	TempDir temp("uam-win-proxy-workspace");
	// Process paths are long paths, so an 8.3 TEMP spelling cannot form the admin-share path below.
	const fs::path root = fs::canonical(temp.root);
	// The service runs outside the workspace, so the marker appears there only if the requested directory was used.
	const fs::path workspace = root / "workspace";
	fs::create_directory(workspace);
	const ProxyTestHost host(root);
	const auto start_in = [&](const std::string& session, const fs::path& directory)
	{
		std::string output;
		UAM_ASSERT_EQ(host.RunProxy(uam::remote::BuildProcessProxySpec(
		                                session, directory, ProxyProvider({"mark", session + "-started"}),
		                                {}, false, session + "-token"),
		                            output),
		              0);
		UAM_ASSERT(fs::exists(workspace / (session + "-started")));
	};
	start_in("drive-workspace", workspace);
	const std::string drive_path = workspace.string();
	const fs::path unc_path = "\\\\localhost\\" + drive_path.substr(0, 1) + "$" + drive_path.substr(2);
	std::error_code unavailable;
	const bool share_available = fs::is_directory(unc_path, unavailable);
	// Hosted CI must run the UNC start; a developer machine can lack the administrative share.
	UAM_ASSERT(share_available || !uam::env::GetNonEmptyString("GITHUB_ACTIONS").has_value());
	if (share_available) start_in("unc-workspace", unc_path);
}
#endif
#endif

#if defined(__APPLE__)
UAM_TEST(RemoteRunnerMcpShimRelaysTheActualUamControlProtocolOverTheSharedService)
{
	TempDir temp("uam-runner-mcp-relay");
	const fs::path runner =
	    PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()
	        .parent_path() / "uam-runner";
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession chat;
	chat.id = "remote-control-relay";
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.uam_control_enabled = true;
	app.chats.push_back(std::move(chat));
	auto acp_session = std::make_unique<uam::AcpSessionState>();
	acp_session->chat_id = app.chats.front().id;
	acp_session->provider_id = app.chats.front().provider_id;
	acp_session->running = true;
	uam::AcpSessionState* raw_session = acp_session.get();
	app.acp_sessions.push_back(std::move(acp_session));
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(
	    app, *raw_session, app.chats.front(), "session/new", setup, &error));
	const fs::path in_progress_request =
	    app.uam_control_capabilities.front().directory / "requests" / "pending.json.tmp.1";
	UAM_ASSERT(uam::io::WriteTextFile(in_progress_request, "partial"));
	UAM_ASSERT(!uam::UamControlService::ProcessPendingRequests(app));
	UAM_ASSERT(fs::exists(in_progress_request));
	uam::paths::RemoveFileNoThrow(in_progress_request);
	const nlohmann::json& local_server = setup["params"]["mcpServers"][0];
	std::vector<std::string> local_argv = {local_server.value("command", "")};
	local_argv.push_back("--uam-test-control-mcp");
	std::vector<std::pair<std::string, std::string>> local_environment;
	for (const nlohmann::json& entry : local_server["env"])
		local_environment.emplace_back(entry.value("name", ""), entry.value("value", ""));
	const fs::path socket = temp.root / "runner.sock";
	uam::platform::StdioProcessPlatformFields service_process;
	auto& service = PlatformServicesFactory::Instance().process_service;
	UAM_ASSERT(service.StartStdioProcess(
	    service_process, temp.root,
	    {runner.string(), "serve", "--socket", socket.string()}, &error));
	struct ServiceGuard
	{
		uam::platform::StdioProcessPlatformFields& process;
		~ServiceGuard()
		{
			PlatformServicesFactory::Instance().process_service.StopStdioProcess(process, true);
			PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(process);
		}
	} guard{service_process};
	for (int attempt = 0; attempt < 100 && !fs::exists(socket); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(socket));

	const fs::path fake_ssh = temp.root / "ssh";
	UAM_ASSERT(uam::io::WriteTextFile(
	    fake_ssh, "#!/bin/sh\nexec \"$UAM_TEST_RUNNER\" bridge --socket \"$UAM_TEST_SOCKET\"\n"));
	fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write |
	                              fs::perms::owner_exec);
	const std::string inherited_path =
	    uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	const std::string runner_version = std::string(uam::constants::kAppVersion).substr(1);
	const std::string process_spec = uam::remote::BuildProcessProxySpec(
	    "mcp-provider", temp.root, {"/bin/sh", "-c", "sleep 30"}, {}, false,
	    "mcp-provider-token");
	uam::platform::StdioProcessPlatformFields proxy;
	ServiceGuard proxy_guard{proxy};
	UAM_ASSERT(service.StartStdioProcess(
	    proxy, temp.root, {runner.string(), "proxy", "--alias", "test-host",
	                       "--platform", "linux", "--version", runner_version}, &error,
	    {{uam::remote::kRemoteProcessSpecEnvironment, process_spec},
	     {"PATH", temp.root.string() + ":" + inherited_path},
	     {"UAM_TEST_RUNNER", runner.string()}, {"UAM_TEST_SOCKET", socket.string()}}));
	const std::string channel_id = "control-relay-test";
	const std::string control_line = uam::remote::BuildRemoteMcpControlLine(
	    channel_id, temp.root, local_argv, local_environment);
	UAM_ASSERT(service.WriteToStdioProcess(proxy, control_line.data(), control_line.size(), &error));

	uam::platform::StdioProcessPlatformFields shim;
	ServiceGuard shim_guard{shim};
	UAM_ASSERT(service.StartStdioProcess(
	    shim, temp.root,
	    {runner.string(), "mcp", "--channel", channel_id, "--socket", socket.string()},
	    &error));
	const std::string initialize =
	    R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})" "\n";
	UAM_ASSERT(service.WriteToStdioProcess(
	    shim, initialize.data(), initialize.size(), &error));
	std::string output;
	std::array<char, 256> buffer{};
	for (int attempt = 0; attempt < 500 && output.find("uam-control") == std::string::npos;
	     ++attempt)
	{
		const std::ptrdiff_t read = service.ReadStdioProcessStdout(
		    shim, buffer.data(), buffer.size(), &error);
		if (read > 0) output.append(buffer.data(), static_cast<std::size_t>(read));
		if (output.find("uam-control") == std::string::npos)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(output.find("uam-control") != std::string::npos);
	const std::string goal_get =
	    R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"goal_get","arguments":{}}})" "\n";
	UAM_ASSERT(service.WriteToStdioProcess(shim, goal_get.data(), goal_get.size(), &error));
	const auto has_goal_response = [&output]
	{
		const std::size_t response = output.find("\"id\":2");
		return response != std::string::npos &&
		       output.find("\"isError\":false", response) != std::string::npos;
	};
	for (int attempt = 0; attempt < 1200 && !has_goal_response(); ++attempt)
	{
		(void)uam::UamControlService::ProcessPendingRequests(app);
		const std::ptrdiff_t read = service.ReadStdioProcessStdout(
		    shim, buffer.data(), buffer.size(), &error);
		if (read > 0) output.append(buffer.data(), static_cast<std::size_t>(read));
		if (!has_goal_response()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(has_goal_response());
	output.clear();
	const std::string initialized = R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n";
	UAM_ASSERT(service.WriteToStdioProcess(shim, initialized.data(), initialized.size(), &error));
	const std::string list = R"({"jsonrpc":"2.0","id":20,"method":"tools/list"})" "\n";
	UAM_ASSERT(service.WriteToStdioProcess(shim, list.data(), list.size(), &error));
	const auto read_response = [&](int id) -> nlohmann::json
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::UamControlService::ProcessPendingRequests(app);
			const std::ptrdiff_t read = service.ReadStdioProcessStdout(shim, buffer.data(), buffer.size(), &error);
			if (read > 0) output.append(buffer.data(), static_cast<std::size_t>(read));
			std::size_t newline = output.find('\n');
			while (newline != std::string::npos)
			{
				const nlohmann::json response = nlohmann::json::parse(output.substr(0, newline), nullptr, false);
				output.erase(0, newline + 1);
				if (response.is_object() && response.value("id", -1) == id) return response;
				newline = output.find('\n');
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return nullptr;
	};
	const nlohmann::json definitions = read_response(20);
	UAM_ASSERT(definitions.is_object() && definitions.contains("result"));
	UAM_ASSERT(std::ranges::any_of(definitions["result"]["tools"], [](const nlohmann::json& tool) { return tool.value("name", "") == "user_question"; }));
	UAM_ASSERT(!app.uam_control_capabilities.front().mcp_connection_id.empty());
	const std::string question = R"({"jsonrpc":"2.0","id":21,"method":"tools/call","params":{"name":"user_question","arguments":{"question":"Which file should I inspect?","options":["Source","Tests"]}}})" "\n";
	UAM_ASSERT(service.WriteToStdioProcess(shim, question.data(), question.size(), &error));
	const std::chrono::steady_clock::time_point question_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	std::optional<uam::AcpPendingUserInputState> pending;
	while (!pending && std::chrono::steady_clock::now() < question_deadline)
	{
		(void)uam::UamControlService::ProcessPendingRequests(app);
		pending = uam::UamControlService::PendingApprovalForChat(app, app.chats.front().id);
		if (!pending) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(pending && pending->questions.front().question == "Which file should I inspect?");
	UAM_ASSERT(pending->questions.front().options.size() == 2 && pending->questions.front().is_other);
	UAM_ASSERT(uam::UamControlService::ResolveApproval(app, app.chats.front().id, pending->request_id_json,
	    {{"userQuestion", {"Review the README first"}}}, &error));
	const nlohmann::json answer = read_response(21);
	UAM_ASSERT(answer.is_object() && answer.contains("result") && !answer["result"].value("isError", true));
	UAM_ASSERT_EQ(nlohmann::json::parse(answer["result"]["content"][0]["text"].get<std::string>())["answer"], "Review the README first");
	UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(app, app.chats.front().id));
	// A relay must drain the child's final response after observing its exit.
	const std::string final_response =
	    "{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":\"" + std::string(128 * 1024 + 7, 'x') + "\"}\n";
	const fs::path final_response_path = temp.root / "final-response.json";
	UAM_ASSERT(uam::io::WriteTextFile(final_response_path, final_response));
	const std::string final_control_line = uam::remote::BuildRemoteMcpControlLine(
	    channel_id, temp.root, {"/bin/sh", "-c", "exec cat \"$1\"", "mcp-final-response",
	                           final_response_path.string()}, {});
	output.clear();
	UAM_ASSERT(service.WriteToStdioProcess(
	    proxy, final_control_line.data(), final_control_line.size(), &error));
	std::array<char, 16 * 1024> final_buffer{};
	for (int attempt = 0; attempt < 500 && output.find(final_response) == std::string::npos;
	     ++attempt)
	{
		const std::ptrdiff_t read = service.ReadStdioProcessStdout(
		    shim, final_buffer.data(), final_buffer.size(), &error);
		if (read > 0) output.append(final_buffer.data(), static_cast<std::size_t>(read));
		if (output.find(final_response) == std::string::npos)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(output.find(final_response) != std::string::npos);
	// Pipe backpressure must retain channel input until the asynchronous writer drains.
	const fs::path input_release = temp.root / "release-input";
	const fs::path input_ready = temp.root / "input-ready";
	const fs::path received_input = temp.root / "received-input";
	const std::string blocked_input(512 * 1024, 'q');
	const std::string blocked_control_line = uam::remote::BuildRemoteMcpControlLine(
	    channel_id, temp.root,
	    {"/bin/sh", "-c",
	     ": > \"$3\"; while [ ! -f \"$1\" ]; do sleep 0.01; done; exec cat > \"$2\"",
	     "mcp-blocked-input", input_release.string(), received_input.string(),
	     input_ready.string()}, {});
	UAM_ASSERT(service.WriteToStdioProcess(
	    proxy, blocked_control_line.data(), blocked_control_line.size(), &error));
	for (int attempt = 0; attempt < 500 && !fs::exists(input_ready); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(input_ready));
	uam::remote::RunnerClient observer(
	    service, {runner.string(), "bridge", "--socket", socket.string()}, runner_version);
	UAM_ASSERT(observer.OpenChannel(channel_id, &error, true));
	std::string retained_input;
	std::uintmax_t initial_input_cursor = 0;
	UAM_ASSERT(observer.PollChannel(
	    channel_id, "remoteToDesktop", retained_input, &error, &initial_input_cursor));
	UAM_ASSERT(retained_input.empty());
	UAM_ASSERT(observer.WriteChannel(channel_id, "remoteToDesktop",
	    std::string_view(blocked_input).substr(0, 256 * 1024), &error));
	UAM_ASSERT(observer.WriteChannel(channel_id, "remoteToDesktop",
	    std::string_view(blocked_input).substr(256 * 1024), &error));
	std::uintmax_t observed_input_cursor = initial_input_cursor;
	bool acknowledged_while_blocked = false;
	const std::chrono::steady_clock::time_point blocked_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	while (std::chrono::steady_clock::now() < blocked_deadline && !acknowledged_while_blocked)
	{
		UAM_ASSERT(observer.OpenChannel(channel_id, &error, true));
		// The relay may advance the acknowledged cursor between open and poll.
		if (!observer.PollChannel(
		        channel_id, "remoteToDesktop", retained_input, &error, &observed_input_cursor))
			continue;
		acknowledged_while_blocked = retained_input.empty() &&
		    observed_input_cursor == initial_input_cursor + blocked_input.size();
		if (!acknowledged_while_blocked)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	const bool retained_while_blocked = !retained_input.empty();
	UAM_ASSERT(uam::io::WriteTextFile(input_release, "release"));
	bool input_delivered_and_acknowledged = false;
	const std::chrono::steady_clock::time_point delivered_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < delivered_deadline && !input_delivered_and_acknowledged)
	{
		UAM_ASSERT(observer.OpenChannel(channel_id, &error, true));
		if (!observer.PollChannel(
		        channel_id, "remoteToDesktop", retained_input, &error, &observed_input_cursor))
			continue;
		input_delivered_and_acknowledged = retained_input.empty() &&
		    observed_input_cursor == initial_input_cursor + blocked_input.size() &&
		    ReadFile(received_input) == blocked_input;
		if (!input_delivered_and_acknowledged)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(!acknowledged_while_blocked);
	UAM_ASSERT(retained_while_blocked);
	UAM_ASSERT(input_delivered_and_acknowledged);
	UAM_ASSERT(service.WriteToStdioProcess(
	    proxy, uam::remote::kRemoteStopControlLine.data(),
	    uam::remote::kRemoteStopControlLine.size(), &error));
	service.CloseStdioProcessInput(shim);
	service.StopStdioProcess(shim, true);
	service.CloseStdioProcessHandles(shim);
	service.StopStdioProcess(proxy, true);
	service.CloseStdioProcessHandles(proxy);
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(RemoteRunnerServiceSupportsConcurrentChatsAndBridgeReconnects)
{
	TempDir temp("uam-runner-service");
	const fs::path test_executable =
	    PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath();
	const fs::path runner = test_executable.parent_path() / "uam-runner";
	const fs::path socket = temp.root / "runner.sock";
	uam::platform::StdioProcessPlatformFields service;
	std::string error;
	UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(
	    service, temp.root, {runner.string(), "serve", "--socket", socket.string()}, &error));
	struct ServiceGuard
	{
		uam::platform::StdioProcessPlatformFields& process;
		~ServiceGuard()
		{
			PlatformServicesFactory::Instance().process_service.StopStdioProcess(process, true);
		}
	} guard{service};
	for (int attempt = 0; attempt < 100 && !fs::exists(socket); ++attempt)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(socket));

	uam::remote::RunnerClient first(
	    PlatformServicesFactory::Instance().process_service,
	    {runner.string(), "bridge", "--socket", socket.string()});
	UAM_ASSERT(first.Connect(&error));
	UAM_ASSERT(first.StartProcess(
	    "persistent-session", temp.root,
	    {"/bin/sh", "-c", "sleep 0.1; /usr/bin/yes x | /usr/bin/head -c 524288; /usr/bin/printf persistent-ok"}, {}, &error,
	    false, "persistent-process-token"));

	uam::remote::RunnerClient simultaneous(
	    PlatformServicesFactory::Instance().process_service,
	    {runner.string(), "bridge", "--socket", socket.string()});
	UAM_ASSERT(simultaneous.Connect(&error));
	UAM_ASSERT(simultaneous.StartProcess(
	    "parallel-session", temp.root, {"/usr/bin/printf", "parallel-ok"}, {}, &error));
	std::string parallel_output;
	bool parallel_exited = false;
	for (int attempt = 0; attempt < 100 && !parallel_exited; ++attempt)
	{
		uam::remote::ProcessPollResult polled;
		UAM_ASSERT(simultaneous.PollProcess("parallel-session", polled, &error));
		parallel_output += polled.standard_output;
		UAM_ASSERT(simultaneous.AcknowledgeProcessOutput("parallel-session", polled,
		                                                  &error));
		parallel_exited = !polled.running;
		if (!parallel_exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(parallel_exited);
	UAM_ASSERT_EQ(parallel_output, std::string("parallel-ok"));
	UAM_ASSERT(simultaneous.RemoveProcess("parallel-session", &error));
	first.Disconnect();
	simultaneous.Disconnect();
	UAM_ASSERT_EQ(uam::remote::StopRunnerService(socket), 2);
	std::this_thread::sleep_for(std::chrono::milliseconds(350));

	uam::remote::RunnerClient second(
	    PlatformServicesFactory::Instance().process_service,
	    {runner.string(), "bridge", "--socket", socket.string()});
	second.SetProcessControlToken("persistent-session", "persistent-process-token");
	UAM_ASSERT(second.Connect(&error));
	std::string output;
	bool exited = false;
	for (int attempt = 0; attempt < 100 && !exited; ++attempt)
	{
		uam::remote::ProcessPollResult polled;
		UAM_ASSERT(second.PollProcess("persistent-session", polled, &error));
		output += polled.standard_output;
		UAM_ASSERT(second.AcknowledgeProcessOutput("persistent-session", polled,
		                                            &error));
		exited = !polled.running;
		if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(exited);
	UAM_ASSERT_EQ(output.size(), static_cast<std::size_t>(524288 + 13));
	UAM_ASSERT(output.ends_with("persistent-ok"));
	UAM_ASSERT(second.RemoveProcess("persistent-session", &error));
	second.Disconnect();
	UAM_ASSERT_EQ(uam::remote::StopRunnerService(socket), 0);
}
#endif

UAM_TEST(RemoteNativeContextRequiresCapabilityAndOwnedPrivateLaunch)
{
	TempDir temp("uam-remote-native-context");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	ScopedEnvVar old_mode("UAM_TEST_CREATE_MODE", "old-context-capability");
	uam::remote::RunnerClient old(service, {service.ResolveCurrentExecutablePath().string(), "--uam-test-remote-opencode-create"});
	std::string error;
	UAM_ASSERT(old.Connect(&error));
	UAM_ASSERT(!old.SupportsProviderNativeContext());
	uam::remote::RunnerState state;
	const nlohmann::json hello = uam::remote::HandleRunnerRequest({{"id", "hello"}, {"type", "hello"}, {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "test"}}, "test", &state);
	UAM_ASSERT(hello["capabilities"].value("providerNativeContext", false));
	const fs::path directory = temp.root / ".UAM/context/0123456789abcdef";
	const nlohmann::json prepared = state.HandleProcessRequest({{"id", "prepare"}, {"type", "context.prepare"}, {"directory", directory.string()}});
	UAM_ASSERT(prepared.value("ok", false));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "conversation.md", "User: Favourite fruit is kumquat."));
	std::vector<std::pair<std::string, std::string>> environment;
	ScopedEnvVar inherited("OPENCODE_CONFIG_CONTENT", R"({"permission":{"edit":"deny"},"instructions":["existing.md"]})");
	UAM_ASSERT(uam::provider_native_context::ConfigureEnvironment("opencode-cli", directory, environment, error, temp.root, true));
	UAM_ASSERT_EQ(nlohmann::json::parse(environment.back().second)["permission"]["edit"], nlohmann::json("deny"));
	const std::string direct = uam::remote::BuildProcessProxySpec("terminal", temp.root, {"/usr/bin/true"}, {}, false, {}, 0, 0, "opencode-cli", directory.string());
	UAM_ASSERT_EQ(uam::remote::RunTerminalProcess(direct), 2);
	UAM_ASSERT(!state.HandleProcessRequest({{"id", "remove-busy"}, {"type", "context.remove"}, {"directory", directory.string()}}).value("ok", false));
	std::ifstream manifest_input(directory / "owner.json");
	nlohmann::json manifest = nlohmann::json::parse(manifest_input);
	manifest_input.close();
	manifest["runnerPid"] = 0;
	UAM_ASSERT(uam::io::WriteTextFile(directory / "owner.json", manifest.dump()));
	UAM_ASSERT(state.HandleProcessRequest({{"id", "remove"}, {"type", "context.remove"}, {"directory", directory.string()}}).value("ok", false));
	UAM_ASSERT(!fs::exists(directory / "conversation.md"));
	UAM_ASSERT(fs::exists(directory / "owner.json"));
	UAM_ASSERT(state.HandleProcessRequest({{"id", "retry-remove"}, {"type", "context.remove"}, {"directory", directory.string()}}).value("ok", false));
}

UAM_TEST(RemoteTerminalPrivateContextConsumesOnceAndPreservesExecutingHostConfig)
{
#if defined(__APPLE__)
	TempDir temp("uam-ctx");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
	const fs::path socket = temp.root / "runner.sock";
	UAM_ASSERT(socket.string().size() < 104);
	const fs::path directory = temp.root / ".UAM/context/0123456789abcdef";
	uam::platform::StdioProcessPlatformFields server;
	std::string error;
	UAM_ASSERT(service.StartStdioProcess(server, temp.root, {runner.string(), "serve", "--socket", socket.string()}, &error));
	struct Guard
	{
		uam::platform::StdioProcessPlatformFields& process;
		~Guard()
		{
			PlatformServicesFactory::Instance().process_service.StopStdioProcess(process, true);
			PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(process);
		}
	} guard{server};
	for (int attempt = 0; attempt < 100 && !fs::exists(socket); ++attempt) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	if (!fs::exists(socket))
	{
		std::array<char, 4096> diagnostic{};
		const std::ptrdiff_t read = service.ReadStdioProcessStderr(server, diagnostic.data(), diagnostic.size(), nullptr);
		throw std::runtime_error("Isolated runner socket startup failed: " +
		    (read > 0 ? std::string(diagnostic.data(), static_cast<std::size_t>(read)) : "no startup diagnostic"));
	}
	uam::remote::RunnerClient client(service, {runner.string(), "bridge", "--socket", socket.string()});
	UAM_ASSERT(client.Connect(&error));
	UAM_ASSERT(client.SupportsProviderNativeContext());
	UAM_ASSERT(client.PrepareProviderContext(directory, &error));
	UAM_ASSERT(client.UploadFile("context-fixture", directory / "conversation.md", "User: Favourite fruit is kumquat.", &error));
	const std::string channel = "private-native-context";
	UAM_ASSERT(client.OpenChannel(channel, &error, false, 60000));
	const std::string spec = uam::remote::BuildProcessProxySpec("terminal", temp.root,
	    {"/bin/sh", "-c", "printf '%s' \"$OPENCODE_CONFIG_CONTENT\""}, {}, false, {}, 0, 0, "opencode-cli", directory.string());
	UAM_ASSERT(client.WriteChannel(channel, "desktopToRemote", spec, &error));
	uam::platform::StdioProcessPlatformFields terminal;
	UAM_ASSERT(service.StartStdioProcess(terminal, temp.root, {runner.string(), "terminal", "--channel", channel, "--socket", socket.string()}, &error,
	    {{"OPENCODE_CONFIG_CONTENT", R"({"permission":{"edit":"deny"},"instructions":["existing.md"]})"}}));
	std::string output;
	std::array<char, 4096> buffer{};
	int exit_code = -1;
	for (int attempt = 0; attempt < 300; ++attempt)
	{
		const std::ptrdiff_t read = service.ReadStdioProcessStdout(terminal, buffer.data(), buffer.size(), &error);
		if (read > 0) output.append(buffer.data(), static_cast<std::size_t>(read));
		if (service.PollStdioProcessExited(terminal, &exit_code)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	service.CloseStdioProcessHandles(terminal);
	UAM_ASSERT_EQ(exit_code, 0);
	const nlohmann::json configuration = nlohmann::json::parse(output);
	UAM_ASSERT_EQ(configuration["permission"]["edit"], nlohmann::json("deny"));
	UAM_ASSERT_EQ(configuration["instructions"], nlohmann::json::array({"existing.md", (directory / "conversation.md").string()}));
	std::string replay;
	UAM_ASSERT(!client.TakeChannel(channel, "desktopToRemote", replay, &error));
	UAM_ASSERT(client.RemoveProviderContext(directory, &error));
	UAM_ASSERT(!fs::exists(directory / "conversation.md"));
#endif
}

UAM_TEST(RemoteTerminalConfiguredLaunchRetainsExecutingHostCliDiscovery)
{
#if defined(__APPLE__)
	TempDir temp("uam-configured-cli-path");
	auto& service = PlatformServicesFactory::Instance().process_service;
	const fs::path root = fs::canonical(temp.root);
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
	const fs::path socket = temp.root / "runner.sock";
	const fs::path home = root / "home";
	const fs::path executable = home / ".local/bin/uam-private-cli-fixture";
	UAM_ASSERT(uam::io::WriteTextFile(executable, "#!/bin/sh\nprintf 'native:%s' \"$UAM_FIXTURE_AUTH\"\n"));
	fs::permissions(executable, fs::perms::owner_all);
	ScopedEnvVar helper_home("HOME", home.string());
	AppSettings settings;
	ChatSession chat;
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	ExecutionHost host;
	host.id = "ssh-test";
	host.transport = "ssh";
	host.instruction_text = "Host marker";
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(root / "controller", settings, chat, host, root, bundle, error));
	uam::platform::StdioProcessPlatformFields server;
	UAM_ASSERT(service.StartStdioProcess(server, temp.root, {runner.string(), "serve", "--socket", socket.string()}, &error));
	struct Guard
	{
		uam::platform::StdioProcessPlatformFields& process;
		~Guard()
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(process, true);
			service.CloseStdioProcessHandles(process);
		}
	} server_guard{server};
	for (int attempt = 0; attempt < 100 && !fs::exists(socket); ++attempt) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(socket));
	uam::remote::RunnerClient client(service, {runner.string(), "bridge", "--socket", socket.string()});
	UAM_ASSERT(client.Connect(&error));
	fs::path target;
	UAM_ASSERT(client.ProviderConfigurationLocation(bundle.local_directory, root, target, &error));
	UAM_ASSERT(client.InstallProviderConfiguration(bundle.local_directory, target, &error));
	const std::string channel = "configured-cli-environment";
	UAM_ASSERT(client.OpenChannel(channel, &error, false, 60000));
	const std::string spec = uam::remote::BuildProcessProxySpec("terminal", temp.root,
	    {"uam-private-cli-fixture"}, {{"HOME", home.string()}, {"PATH", "/usr/bin:/bin"}, {"UAM_FIXTURE_AUTH", "leased"}}, false, {}, 0, 0, {}, {}, "opencode-cli", target.string());
	UAM_ASSERT(client.WriteChannel(channel, "desktopToRemote", spec, &error));
	uam::platform::StdioProcessPlatformFields terminal;
	UAM_ASSERT(service.StartStdioProcess(terminal, temp.root, {runner.string(), "terminal", "--channel", channel, "--socket", socket.string()}, &error));
	Guard terminal_guard{terminal};
	std::string output;
	std::array<char, 4096> buffer{};
	int exit_code = -1;
	for (int attempt = 0; attempt < 300; ++attempt)
	{
		const auto count = service.ReadStdioProcessStdout(terminal, buffer.data(), buffer.size(), &error);
		if (count > 0) output.append(buffer.data(), static_cast<std::size_t>(count));
		if (service.PollStdioProcessExited(terminal, &exit_code)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT_EQ(exit_code, 0);
	UAM_ASSERT_EQ(output, std::string("native:leased"));
#endif
}

UAM_TEST(RemoteTerminalPrivateEnvironmentRetainsExecutingHostCliDiscovery)
{
#if defined(__APPLE__)
	TempDir temp("uam-private-cli-path");
	auto& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
	const fs::path socket = temp.root / "runner.sock";
	const fs::path home = temp.root / "home";
	const fs::path executable = home / ".local/bin/uam-private-cli-fixture";
	UAM_ASSERT(uam::io::WriteTextFile(executable, "#!/bin/sh\nprintf 'native:%s' \"$UAM_FIXTURE_AUTH\"\n"));
	fs::permissions(executable, fs::perms::owner_all);
	uam::platform::StdioProcessPlatformFields server;
	std::string error;
	UAM_ASSERT(service.StartStdioProcess(server, temp.root, {runner.string(), "serve", "--socket", socket.string()}, &error));
	struct Guard
	{
		uam::platform::StdioProcessPlatformFields& process;
		~Guard()
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(process, true);
			service.CloseStdioProcessHandles(process);
		}
	} server_guard{server};
	for (int attempt = 0; attempt < 100 && !fs::exists(socket); ++attempt) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(socket));
	uam::remote::RunnerClient client(service, {runner.string(), "bridge", "--socket", socket.string()});
	UAM_ASSERT(client.Connect(&error));
	const std::string channel = "private-cli-environment";
	UAM_ASSERT(client.OpenChannel(channel, &error, false, 60000));
	const std::string spec = uam::remote::BuildProcessProxySpec("terminal", temp.root,
	    {"uam-private-cli-fixture"}, {{"HOME", home.string()}, {"PATH", "/usr/bin:/bin"}, {"UAM_FIXTURE_AUTH", "leased"}});
	UAM_ASSERT(client.WriteChannel(channel, "desktopToRemote", spec, &error));
	uam::platform::StdioProcessPlatformFields terminal;
	UAM_ASSERT(service.StartStdioProcess(terminal, temp.root, {runner.string(), "terminal", "--channel", channel, "--socket", socket.string()}, &error));
	Guard terminal_guard{terminal};
	std::string output;
	std::array<char, 4096> buffer{};
	int exit_code = -1;
	for (int attempt = 0; attempt < 300; ++attempt)
	{
		const auto count = service.ReadStdioProcessStdout(terminal, buffer.data(), buffer.size(), &error);
		if (count > 0) output.append(buffer.data(), static_cast<std::size_t>(count));
		if (service.PollStdioProcessExited(terminal, &exit_code)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT_EQ(exit_code, 0);
	UAM_ASSERT_EQ(output, std::string("native:leased"));
#endif
}

UAM_TEST(RemoteRunnerHandshakeCancellationBoundsCleanupShutdown)
{
#if !defined(_WIN32)
	TempDir temp("uam-cleanup-cancel");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	std::stop_source stop;
	std::jthread cancel([&](std::stop_token)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		stop.request_stop();
	});
	uam::remote::RunnerClient client(service, {"/bin/sh", "-c", "sleep 30"});
	std::string error;
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	UAM_ASSERT(!client.Connect(&error, stop.get_token()));
	UAM_ASSERT(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
	UAM_ASSERT(!client.IsConnected());
#endif
}

UAM_TEST(RemoteRunnerReportsObservedGracefulAndForcedShutdown)
{
	for (bool cooperative : {true, false})
	{
		TempDir temp("uam-runner-observed-stop");
		uam::remote::RunnerState state;
#if defined(_WIN32)
		const std::vector<std::string> argv = {"cmd.exe", "/d", "/s", "/c", cooperative ? "more > NUL & echo final-output & exit /b 0" : "ping -n 11 127.0.0.1 > NUL"};
#else
		const std::vector<std::string> argv = {"/bin/sh", "-c", cooperative ? "cat >/dev/null; printf 'final-output\\n'; exit 0" : "trap '' TERM; sleep 10"};
#endif
		const auto request = [&](nlohmann::json value)
		{
			value["sessionId"] = "observed-stop";
			value["controlToken"] = kProcessControlToken;
			return uam::remote::HandleRunnerRequest(std::move(value), "test-version", &state);
		};
		UAM_ASSERT(request({{"id", "start"}, {"type", "process.start"}, {"cwd", temp.root.string()}, {"argv", argv}}).value("ok", false));
		const nlohmann::json stopped = request({{"id", "stop"}, {"type", "process.stop"}, {"graceful", true}});
		UAM_ASSERT(stopped.value("ok", false));
		UAM_ASSERT_EQ(stopped["result"].value("stopOutcome", ""), cooperative ? std::string("graceful") : std::string("forced"));
		if (cooperative)
		{
			const nlohmann::json polled = request({{"id", "poll"}, {"type", "process.poll"}});
			UAM_ASSERT(polled.value("ok", false));
			std::string output;
			UAM_ASSERT(uam::base64::Decode(polled["result"].value("stdoutBase64", ""), output));
			UAM_ASSERT(output.find("final-output") != std::string::npos);
			UAM_ASSERT_EQ(polled["result"].value("exitCode", -1), 0);
		}
		UAM_ASSERT(request({{"id", "remove"}, {"type", "process.remove"}}).value("ok", false));
	}
}
UAM_TEST(RemoteWorkspaceTerminalQuotesHostilePathsWithoutControllerInterpolation)
{
	ExecutionHost host;
	host.id = "linux-lab";
	host.ssh_alias = "home-lab";
	host.platform = "linux";
	for (const std::string& directory : std::vector<std::string>{"/tmp/project space", "/tmp/a'b;$(touch bad)&x", "/tmp/项目"})
	{
		const std::vector<std::string> argv = uam::remote::BuildRemoteWorkspaceTerminalArgv(host, directory);
		UAM_ASSERT_EQ(argv.size(), static_cast<std::size_t>(14));
		UAM_ASSERT_EQ(argv[1], std::string("-tt"));
		// A dropped network must end the session, not leave a half-open one on the host.
		UAM_ASSERT(std::ranges::find(argv, "ServerAliveInterval=15") != argv.end());
		UAM_ASSERT_EQ(argv[12], host.ssh_alias);
		UAM_ASSERT(argv.back().starts_with("cd -- '"));
		UAM_ASSERT(argv.back().ends_with(" && exec \"${SHELL:-/bin/sh}\" -l"));
		if (directory.find('\'') != std::string::npos) UAM_ASSERT(argv.back().find("'\\''") != std::string::npos);
	}
	UAM_ASSERT(uam::remote::BuildRemoteWorkspaceTerminalArgv(host, "C:\\local").empty());
	UAM_ASSERT(uam::remote::BuildRemoteWorkspaceTerminalArgv(host, "relative").empty());
	host.ssh_alias = "-oProxyCommand=bad";
	UAM_ASSERT(uam::remote::BuildRemoteWorkspaceTerminalArgv(host, "/tmp/project").empty());
}

UAM_TEST(RemoteWorkspaceWindowsTerminalEncodesUnicodeDriveAndUncPaths)
{
	ExecutionHost host;
	host.id = "windows-lab";
	host.ssh_alias = "windows-lab";
	host.platform = "windows";
	for (const std::string& directory : std::vector<std::string>{"C:\\Project space\\项目", "\\\\server\\share\\a';&%PATH%!^", "C:/a';&$(bad)"})
	{
		const std::vector<std::string> argv = uam::remote::BuildRemoteWorkspaceTerminalArgv(host, directory);
		UAM_ASSERT(!argv.empty());
		UAM_ASSERT(argv.back().starts_with("powershell.exe -NoLogo -NoProfile -NoExit -EncodedCommand "));
		UAM_ASSERT(argv.back().find(directory) == std::string::npos);
		std::string utf16;
		UAM_ASSERT(uam::base64::Decode(argv.back().substr(argv.back().find_last_of(' ') + 1), utf16));
		std::string script;
		for (std::size_t index = 0; index < utf16.size(); index += 2) script += utf16[index];
		UAM_ASSERT(script.find("Set-Location -LiteralPath $directory") != std::string::npos);
		UAM_ASSERT(script.find(uam::base64::Encode(directory)) != std::string::npos);
		std::string controller_encoded;
		UAM_ASSERT(uam::base64::Decode(uam::remote::WindowsTerminalEncodedCommand(argv), controller_encoded));
		UAM_ASSERT(controller_encoded.find("cmd.exe") == std::string::npos);
	}
	host.id = "local";
	UAM_ASSERT(uam::remote::BuildRemoteWorkspaceTerminalArgv(host, "C:/project").empty());
}

#if defined(__APPLE__)
namespace
{
	std::shared_ptr<uam::remote::BootstrapInstallLease> AcquireAcknowledgedTestLease(uam::remote::BootstrapPlan plan, std::string& error)
	{
		plan.steps = {{"probe", {"ssh", plan.ssh_alias, "uname -s && uname -m"}, ""}, {"fallback", {"ssh", plan.ssh_alias, "unused"}, ""}};
		plan.artifacts = {{"linux", "x86_64", {}, std::string(64,'a'), kBootstrapSourceFingerprint}};
		auto acquired = uam::remote::AcquireBootstrapPlan(plan);
		if (!acquired.ok) { error = acquired.error; return {}; }
		const auto identity = uam::remote::BootstrapInstallIdentity(plan, acquired);
		if (!uam::remote::RecoverBootstrapInstallation(plan, acquired, plan.nonce, identity)) { error = acquired.error; return {}; }
		return acquired.install_lease;
	}

	void WriteBootstrapLockTransport(const fs::path& root)
	{
		const std::string python = "/Library/Frameworks/Python.framework/Versions/3.12/bin/python3";
		const std::string interpreter = fs::exists(python) ? python : "/usr/bin/python3";
		UAM_ASSERT(uam::io::WriteTextFile(root / "ssh", "#!" + interpreter + R"(
import os,sys
if sys.argv[-1]=='uname -s && uname -m':
 print('Linux\nx86_64'); sys.exit(0)
with open(os.environ['UAM_TEST_LOCK_PID'],'w') as output: output.write(str(os.getpid()))
shell=os.environ.get('UAM_TEST_LOGIN_SHELL') or '/bin/sh'
os.execv(shell,[os.path.basename(shell),'-c',sys.argv[-1]])
)"));
		UAM_ASSERT(uam::io::WriteTextFile(root / "flock", "#!" + interpreter + R"(
import fcntl,sys
try: fcntl.flock(int(sys.argv[-1]),fcntl.LOCK_EX|fcntl.LOCK_NB)
except BlockingIOError: sys.exit(1)
)"));
		UAM_ASSERT(uam::io::WriteTextFile(root / "base64", "#!" + interpreter + R"(
import base64,sys
value=sys.stdin.buffer.read()
sys.stdout.buffer.write(base64.b64decode(value) if '-d' in sys.argv else base64.b64encode(value))
)"));
		for (const std::string& name : {"ssh", "flock", "base64"}) fs::permissions(root / name, fs::perms::owner_all);
	}

	bool WaitForLockFixture(const std::function<bool()>& condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (condition()) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return false;
	}

	void CheckBootstrapMetadataTransaction(std::string_view mode)
	{
		TempDir temp("uam-bootstrap-metadata");
		const fs::path home = fs::path("/tmp") / ("uam-md-" + uam::time::SteadyEpochNanosecondsTokenNow());
		struct HomeCleanup
		{
			fs::path path;
			~HomeCleanup() { std::error_code error; fs::remove_all(path, error); }
		} cleanup{home};
		WriteBootstrapLockTransport(temp.root);
		UAM_ASSERT(uam::io::WriteTextFile(temp.root / "scp", R"(#!/bin/sh
previous=
last=
for arg in "$@"; do previous=$last; last=$arg; done
cp "$previous" "$HOME/${last#*:}"
)"));
		UAM_ASSERT(uam::io::WriteTextFile(temp.root / "sha256sum", "#!/bin/sh\nexec /usr/bin/shasum -a 256 \"$@\"\n"));
		UAM_ASSERT(uam::io::WriteTextFile(temp.root / "mv", R"(#!/bin/sh
if [ "$UAM_TEST_METADATA_MODE" = publication-failure ]; then
  for arg in "$@"; do case "$arg" in */uam-runner.sha256.new) exit 27;; esac; done
fi
exec /bin/mv "$@"
)"));
		for (const std::string& name : {"scp", "sha256sum", "mv"}) fs::permissions(temp.root / name, fs::perms::owner_all);
		ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
		ScopedEnvVar scoped_home("HOME", home.string());
		ScopedEnvVar pid("UAM_TEST_LOCK_PID", (temp.root / "pid").string());
		ScopedEnvVar scoped_mode("UAM_TEST_METADATA_MODE", std::string(mode));
		const fs::path runner = temp.root / "uam-runner";
		const std::string bytes = "#!/bin/sh\ncase \"$1\" in\n"
		    "stop) echo stop >> \"$HOME/stops\"; test \"$UAM_TEST_METADATA_MODE\" != busy;;\n"
		    "start) exit 0;;\n--version) echo 4.5.7;;\n--protocol-version) echo " +
		    std::to_string(uam::remote::kRunnerProtocolVersion) + ";;\n--source-fingerprint) "
		    "if test \"$UAM_TEST_METADATA_MODE\" = source-mismatch; then echo wrong; else echo " +
		    kBootstrapSourceFingerprint + "; fi;;\nesac\n";
		UAM_ASSERT(uam::io::WriteTextFile(runner, bytes));
		UAM_ASSERT(WriteBootstrapManifest(runner));
		uam::platform::IncrementalSha256 hash;
		UAM_ASSERT(hash.Add(bytes));
		const std::string digest = hash.Finish();
		UAM_ASSERT_EQ(digest.size(), static_cast<std::size_t>(64));
		const fs::path directory = home / "r/4.5.7";
		fs::create_directories(directory);
		const fs::path installed = directory / "uam-runner";
		const fs::path manifest = directory / "uam-runner.manifest.json";
		const fs::path checksum = directory / "uam-runner.sha256";
		const bool first_install = mode == "rollback-first";
		const std::string old_runner = "#!/bin/sh\n# prior installed bytes\nexit 0\n";
		const std::string old_manifest = "historical manifest bytes retained verbatim\n";
		if (!first_install)
		{
			UAM_ASSERT(uam::io::WriteTextFile(installed, old_runner));
			fs::permissions(installed, fs::perms::owner_all);
			UAM_ASSERT(uam::io::WriteTextFile(manifest, old_manifest));
			// A missing prior checksum must stay absent on rollback, not be inferred.
		}
		uam::remote::BootstrapPlan plan;
		std::string error;
		UAM_ASSERT(uam::remote::BuildBootstrapPlan("fixture", "4.5.7", "metadata",
		    {{"linux", "x86_64", runner, digest}}, plan, &error, "r"));
		uam::remote::BootstrapResult result = ExecuteTestBootstrapPlan(plan);
		const bool rejected = mode == "source-mismatch" || mode == "busy" || mode == "publication-failure";
		UAM_ASSERT_EQ(result.ok, !rejected);
		if (result.ok)
		{
			UAM_ASSERT_EQ(uam::io::ReadTextFile(installed), bytes);
			const nlohmann::json published = nlohmann::json::parse(uam::io::ReadTextFile(manifest));
			UAM_ASSERT_EQ(published["sourceFingerprint"].get<std::string>(), kBootstrapSourceFingerprint);
			UAM_ASSERT_EQ(published["protocolVersion"].get<int>(), uam::remote::kRunnerProtocolVersion);
			UAM_ASSERT_EQ(uam::io::ReadTextFile(checksum), digest + "\n");
			UAM_ASSERT(fs::exists(directory / "uam-runner.activation-metadata"));
			if (mode == "abandoned")
			{
				result.install_lease.reset();
				UAM_ASSERT(WaitForLockFixture([&]() { return !fs::exists(directory / "uam-runner.activation-metadata") && !fs::exists(directory / "uam-runner.metadata-metadata"); }));
			}
			else UAM_ASSERT(uam::remote::FinalizeBootstrapPlan(plan, result, mode == "commit", &error));
		}
		if (mode == "commit")
		{
			// The next update fails before it touches the helper: the committed install must not look interrupted.
			UAM_ASSERT(uam::io::WriteTextFile(temp.root / "scp", "#!/bin/sh\nexit 1\n"));
			fs::permissions(temp.root / "scp", fs::perms::owner_all);
			uam::remote::BootstrapPlan next;
			UAM_ASSERT(uam::remote::BuildBootstrapPlan("fixture", "4.5.7", "next", {{"linux", "x86_64", runner, digest}}, next, &error, "r"));
			result = ExecuteTestBootstrapPlan(next);
			UAM_ASSERT(!result.ok);
			UAM_ASSERT(!result.recovery_required);
			UAM_ASSERT(result.PreviousInstallationConfirmed());
			UAM_ASSERT_EQ(uam::io::ReadTextFile(installed), bytes);
		}
		else
		{
			if (first_install) { UAM_ASSERT(!fs::exists(installed)); UAM_ASSERT(!fs::exists(manifest)); }
			else
			{
				UAM_ASSERT_EQ(uam::io::ReadTextFile(installed), old_runner);
				UAM_ASSERT_EQ(uam::io::ReadTextFile(manifest), old_manifest);
			}
			UAM_ASSERT(!fs::exists(checksum));
		}
		UAM_ASSERT(!fs::exists(directory / "uam-runner.activation-metadata"));
		UAM_ASSERT(!fs::exists(directory / "uam-runner.metadata-metadata"));
		if (mode == "source-mismatch") UAM_ASSERT(!fs::exists(home / "stops"));
	}
}

UAM_TEST(RemoteBootstrapPublishesVerifiedLinuxMetadataUnderInstallLease)
{
	CheckBootstrapMetadataTransaction("commit");
}

UAM_TEST(RemoteBootstrapInstallsThroughAZshLoginShell)
{
	ScopedEnvVar shell("UAM_TEST_LOGIN_SHELL", "/bin/zsh");
	CheckBootstrapMetadataTransaction("commit");
}

UAM_TEST(RemoteBootstrapRollsBackLinuxMetadataIncludingPriorAbsence)
{
	CheckBootstrapMetadataTransaction("rollback");
	CheckBootstrapMetadataTransaction("rollback-first");
}

UAM_TEST(RemoteBootstrapRestoresLinuxMetadataAfterPartialPublication)
{
	CheckBootstrapMetadataTransaction("publication-failure");
}

UAM_TEST(RemoteBootstrapRefusesSourceMismatchAndBusyHelperBeforePublication)
{
	CheckBootstrapMetadataTransaction("source-mismatch");
	CheckBootstrapMetadataTransaction("busy");
}

UAM_TEST(RemoteBootstrapAbandonedLeaseRestoresLinuxMetadata)
{
	CheckBootstrapMetadataTransaction("abandoned");
}

UAM_TEST(RemoteBootstrapGuardDoesNotLeakInstallLockIntoChildCommands)
{
	TempDir temp("uam-bootstrap-no-inherited-lock");
	WriteBootstrapLockTransport(temp.root);
	ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
	ScopedEnvVar home("HOME", (temp.root / "home").string());
	ScopedEnvVar pid("UAM_TEST_LOCK_PID", (temp.root / "pid").string());
	uam::remote::BootstrapPlan plan;
	plan.ssh_alias = "fixture"; plan.version = "4.11.0"; plan.nonce = "noinherit"; plan.runner_directory = "tools/uam";
	const std::vector<std::string> argv = uam::remote::BuildBootstrapLockArgv(plan, "linux");
	std::string error;
	uam::platform::StdioProcessPlatformFields process;
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const std::unique_ptr<uam::platform::StdioProcessPlatformFields, std::function<void(uam::platform::StdioProcessPlatformFields*)>> cleanup(&process, [&](uam::platform::StdioProcessPlatformFields* fields) { service.StopStdioProcess(*fields, true); service.CloseStdioProcessHandles(*fields); });
	UAM_ASSERT(service.StartStdioProcess(process, temp.root, argv, &error));
	std::string output;
	const auto read_until = [&](std::string_view marker)
	{
		return WaitForLockFixture([&]()
		{
			std::array<char, 4096> bytes{};
			const std::ptrdiff_t count = service.ReadStdioProcessStdout(process, bytes.data(), bytes.size(), &error);
			if (count > 0) output.append(bytes.data(), static_cast<std::size_t>(count));
			return output.find(marker) != std::string::npos;
		});
	};
	UAM_ASSERT(read_until("UAM_INSTALL_LOCK_READY:noinherit"));
	const std::string command = "UAM_INSTALL_AUTHORIZE:noinherit\n1:" + uam::base64::Encode("test ! -e /dev/fd/9") + "\n";
	UAM_ASSERT(service.WriteToStdioProcess(process, command.data(), command.size(), &error));
	UAM_ASSERT(read_until("UAM_INSTALL_RESULT:"));
	UAM_ASSERT(output.find("UAM_INSTALL_RESULT:1:0:") != std::string::npos);
}

UAM_TEST(RemoteBootstrapGuardRollsBackAndReleasesItsLocksWhenTheControllerGoesSilent)
{
	TempDir temp("uam-bootstrap-guard-idle");
	WriteBootstrapLockTransport(temp.root);
	// Faithful timeout(1): macOS has none, and Linux hosts use coreutils' or BusyBox's.
	const std::string python = fs::exists("/Library/Frameworks/Python.framework/Versions/3.12/bin/python3") ? "/Library/Frameworks/Python.framework/Versions/3.12/bin/python3" : "/usr/bin/python3";
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "timeout", "#!" + python + R"(
import subprocess,sys
try: sys.exit(subprocess.run(sys.argv[2:],timeout=float(sys.argv[1])).returncode)
except subprocess.TimeoutExpired: sys.exit(124)
)"));
	fs::permissions(temp.root / "timeout", fs::perms::owner_all);
	ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
	ScopedEnvVar home("HOME", (temp.root / "home").string());
	ScopedEnvVar pid("UAM_TEST_LOCK_PID", (temp.root / "pid").string());
	uam::remote::BootstrapPlan plan;
	plan.ssh_alias = "fixture"; plan.version = "4.11.0"; plan.nonce = "silent"; plan.runner_directory = "tools/uam";
	std::vector<std::string> argv = uam::remote::BuildBootstrapLockArgv(plan, "linux");
	UAM_ASSERT(uam::ranges::Contains(argv, std::string("ServerAliveInterval=15")));
	UAM_ASSERT(uam::ranges::Contains(argv, std::string("ServerAliveCountMax=3")));
	// Ten idle minutes in production; one second here.
	const std::string idle = "$uam_timeout 600}";
	const std::size_t at = argv.back().find(idle);
	UAM_ASSERT(at != std::string::npos);
	argv.back().replace(at, idle.size(), "$uam_timeout 1}");
	const fs::path marker = temp.root / "home/tools/uam/4.11.0/uam-runner.activation-silent";
	fs::create_directories(marker.parent_path());
	UAM_ASSERT(uam::io::WriteTextFile(marker, ""));
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields process;
	const std::unique_ptr<uam::platform::StdioProcessPlatformFields, std::function<void(uam::platform::StdioProcessPlatformFields*)>> cleanup(&process, [&](uam::platform::StdioProcessPlatformFields* fields) { service.StopStdioProcess(*fields, true); });
	std::string error;
	UAM_ASSERT(service.StartStdioProcess(process, temp.root, argv, &error));
	std::string output;
	UAM_ASSERT(WaitForLockFixture([&]()
	{
		std::array<char, 4096> bytes{};
		const std::ptrdiff_t count = service.ReadStdioProcessStdout(process, bytes.data(), bytes.size(), &error);
		if (count > 0) output.append(bytes.data(), static_cast<std::size_t>(count));
		return output.find("UAM_INSTALL_LOCK_READY:silent") != std::string::npos;
	}));
	const std::string authorization = "UAM_INSTALL_AUTHORIZE:silent\n";
	UAM_ASSERT(service.WriteToStdioProcess(process, authorization.data(), authorization.size(), &error));
	// Input stays open but silent, as with a sleeping laptop: the guard must give up, roll back and exit by itself.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	while (!service.PollStdioProcessExited(process) && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(20));
	UAM_ASSERT(service.PollStdioProcessExited(process));
	UAM_ASSERT(!fs::exists(marker));
	plan.nonce = "next";
	UAM_ASSERT(uam::remote::AcquireBootstrapInstallLease(plan, "linux", error) != nullptr);
}

UAM_TEST(RemoteBootstrapGuardFallsBackWhenTimeoutRejectsTheModernSyntax)
{
	TempDir temp("uam-bootstrap-guard-old-timeout");
	WriteBootstrapLockTransport(temp.root);
	// BusyBox before 1.30 accepts only `timeout -t SECONDS COMMAND`; the guard must not let it reject every read.
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "timeout", "#!/bin/sh\ncase \"$1\" in -t) shift 2; exec \"$@\";; esac\necho 'timeout: invalid number' >&2\nexit 1\n"));
	fs::permissions(temp.root / "timeout", fs::perms::owner_all);
	ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
	ScopedEnvVar home("HOME", (temp.root / "home").string());
	ScopedEnvVar pid("UAM_TEST_LOCK_PID", (temp.root / "pid").string());
	uam::remote::BootstrapPlan plan;
	plan.ssh_alias = "fixture"; plan.version = "4.11.0"; plan.nonce = "oldtimeout"; plan.runner_directory = "tools/uam";
	const std::vector<std::string> argv = uam::remote::BuildBootstrapLockArgv(plan, "linux");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields process;
	const std::unique_ptr<uam::platform::StdioProcessPlatformFields, std::function<void(uam::platform::StdioProcessPlatformFields*)>> cleanup(&process, [&](uam::platform::StdioProcessPlatformFields* fields) { service.StopStdioProcess(*fields, true); });
	std::string error;
	UAM_ASSERT(service.StartStdioProcess(process, temp.root, argv, &error));
	std::string output;
	const auto read_until = [&](std::string_view marker)
	{
		return WaitForLockFixture([&]()
		{
			std::array<char, 4096> bytes{};
			const std::ptrdiff_t count = service.ReadStdioProcessStdout(process, bytes.data(), bytes.size(), &error);
			if (count > 0) output.append(bytes.data(), static_cast<std::size_t>(count));
			return output.find(marker) != std::string::npos;
		});
	};
	UAM_ASSERT(read_until("UAM_INSTALL_LOCK_READY:oldtimeout"));
	const std::string command = "UAM_INSTALL_AUTHORIZE:oldtimeout\n1:" + uam::base64::Encode("printf guarded") + "\n";
	UAM_ASSERT(service.WriteToStdioProcess(process, command.data(), command.size(), &error));
	UAM_ASSERT(read_until("UAM_INSTALL_RESULT:"));
	UAM_ASSERT(output.find("UAM_INSTALL_RESULT:1:0:" + uam::base64::Encode("guarded")) != std::string::npos);
}

UAM_TEST(RemoteBootstrapLockCompetingAliasesShareTargetRootAndRecoverAfterRelease)
{
	TempDir temp("uam-bootstrap-lock");
	WriteBootstrapLockTransport(temp.root);
	ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
	ScopedEnvVar home("HOME", (temp.root / "home").string());
	ScopedEnvVar pid("UAM_TEST_LOCK_PID", (temp.root / "pid").string());
	uam::remote::BootstrapPlan first;
	first.ssh_alias = "host-first"; first.version = "4.9.0"; first.nonce = "first"; first.runner_directory = "tools/uam";
	std::string error;
	std::shared_ptr<uam::remote::BootstrapInstallLease> owner = uam::remote::AcquireBootstrapInstallLease(first, "linux", error);
	if (owner == nullptr) throw std::runtime_error(error);
	uam::remote::BootstrapPlan second = first;
	second.ssh_alias = "host-second"; second.nonce = "second";
	UAM_ASSERT(uam::remote::AcquireBootstrapInstallLease(second, "linux", error) == nullptr);
	UAM_ASSERT(error.find("busy") != std::string::npos);
	second.runner_directory = "tools/unrelated";
	std::shared_ptr<uam::remote::BootstrapInstallLease> independent = uam::remote::AcquireBootstrapInstallLease(second, "linux", error);
	UAM_ASSERT(independent != nullptr);
	independent.reset();
	owner.reset();
	second.runner_directory = first.runner_directory;
	UAM_ASSERT(WaitForLockFixture([&]() { owner = uam::remote::AcquireBootstrapInstallLease(second, "linux", error); return owner != nullptr; }));
}

UAM_TEST(RemoteBootstrapLockRecoversKilledGuardReceiptWithoutTouchingCommittedVersion)
{
	TempDir temp("uam-bootstrap-lock-crash");
	WriteBootstrapLockTransport(temp.root);
	ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
	ScopedEnvVar home("HOME", (temp.root / "home").string());
	ScopedEnvVar pid("UAM_TEST_LOCK_PID", (temp.root / "pid").string());
	uam::remote::BootstrapPlan plan;
	plan.ssh_alias = "host-first"; plan.version = "4.9.0"; plan.nonce = "crashed"; plan.runner_directory = "tools/uam";
	std::string error;
	std::shared_ptr<uam::remote::BootstrapInstallLease> owner = uam::remote::AcquireBootstrapInstallLease(plan, "linux", error);
	if (owner == nullptr) throw std::runtime_error(error);
	const fs::path root = temp.root / "home/tools/uam";
	const fs::path installed = root / "4.9.0/uam-runner";
	const fs::path backup = root / "4.9.0/uam-runner.rollback-crashed";
	const fs::path marker = root / "4.9.0/uam-runner.activation-crashed";
	const fs::path metadata = root / "4.9.0/uam-runner.metadata-crashed";
	const fs::path manifest = installed.parent_path() / "uam-runner.manifest.json";
	const fs::path checksum = installed.parent_path() / "uam-runner.sha256";
	const std::string old = "#!/bin/sh\n# old runner\nexit 0\n";
	UAM_ASSERT(uam::io::WriteTextFile(installed, "#!/bin/sh\n# new runner\nexit 0\n"));
	UAM_ASSERT(uam::io::WriteTextFile(backup, old));
	fs::permissions(installed, fs::perms::owner_all); fs::permissions(backup, fs::perms::owner_all);
	UAM_ASSERT(uam::io::WriteTextFile(marker, ""));
	fs::create_directory(metadata);
	UAM_ASSERT(uam::io::WriteTextFile(metadata / "uam-runner.manifest.json", "previous manifest\n"));
	UAM_ASSERT(uam::io::WriteTextFile(metadata / "ready", ""));
	UAM_ASSERT(uam::io::WriteTextFile(manifest, "candidate manifest\n"));
	UAM_ASSERT(uam::io::WriteTextFile(checksum, "candidate checksum\n"));
	UAM_ASSERT(uam::io::WriteTextFile(root / "install.transaction", "4.9.0\ncrashed\n3\n"));
	const pid_t guard_pid = static_cast<pid_t>(std::stoi(uam::io::ReadTextFile(temp.root / "pid")));
	UAM_ASSERT_EQ(kill(guard_pid, SIGKILL), 0);
	owner.reset();
	plan.nonce = "next";
	UAM_ASSERT(WaitForLockFixture([&]() { owner = uam::remote::AcquireBootstrapInstallLease(plan, "linux", error); return owner != nullptr; }));
	UAM_ASSERT(fs::exists(marker) && fs::exists(metadata));
	owner.reset();
	UAM_ASSERT(WaitForLockFixture([&]() { owner = AcquireAcknowledgedTestLease(plan, error); return owner != nullptr; }));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(installed), old);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(manifest), std::string("previous manifest\n"));
	UAM_ASSERT(!fs::exists(checksum));
	UAM_ASSERT(!fs::exists(metadata));
	UAM_ASSERT(!fs::exists(marker)); UAM_ASSERT(!fs::exists(backup));
	owner.reset();
	UAM_ASSERT(uam::io::WriteTextFile(root / "install.transaction", "4.9.0\ncommitted\n3\n"));
	UAM_ASSERT(WaitForLockFixture([&]() { owner = uam::remote::AcquireBootstrapInstallLease(plan, "linux", error); return owner != nullptr; }));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(installed), old);
}

UAM_TEST(RemoteBootstrapAbandonedUiResultRollsBackWithoutWaitingOnTheOwnerThread)
{
	TempDir temp("uam-bootstrap-abandoned-ui");
	WriteBootstrapLockTransport(temp.root);
	ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
	ScopedEnvVar home("HOME", (temp.root / "home").string());
	ScopedEnvVar pid("UAM_TEST_LOCK_PID", (temp.root / "pid").string());
	uam::remote::BootstrapPlan plan;
	plan.ssh_alias = "host-first"; plan.version = "4.9.0"; plan.nonce = "abandoned"; plan.runner_directory = "tools/uam";
	std::string error;
	std::shared_ptr<uam::remote::BootstrapInstallLease> owner = AcquireAcknowledgedTestLease(plan, error);
	if (owner == nullptr) throw std::runtime_error(error);
	const fs::path root = temp.root / "home/tools/uam/4.9.0";
	const fs::path installed = root / "uam-runner";
	const fs::path marker = root / "uam-runner.activation-abandoned";
	UAM_ASSERT(uam::io::WriteTextFile(installed, "#!/bin/sh\nsleep 0.4\nexit 0\n"));
	UAM_ASSERT(uam::io::WriteTextFile(marker, ""));
	fs::permissions(installed, fs::perms::owner_all);
	const auto started = std::chrono::steady_clock::now();
	owner.reset();
	UAM_ASSERT(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(250));
	UAM_ASSERT(WaitForLockFixture([&]() { return !fs::exists(marker); }));
	UAM_ASSERT(!fs::exists(installed));
}
#endif

UAM_TEST(RemoteContextReadUsesTargetFilesAndRejectsUnsafeOrUnboundedInputs)
{
	TempDir temp("uam-remote-context");
	for (const std::pair<std::string, std::string>& names :
	     std::vector<std::pair<std::string, std::string>>{{"ASCII workspace", "host instructions.md"}, {"Unicode café workspace", "host café instructions.md"}})
	{
		uam::remote::RunnerState state;
		const fs::path workspace = fs::canonical(temp.root) / uam::paths::PathFromUtf8(names.first);
		UAM_ASSERT(fs::create_directory(workspace));
		const fs::path file = workspace / uam::paths::PathFromUtf8(names.second);
		UAM_ASSERT(uam::io::WriteTextFile(file, "Host instructions\n"));
		const auto read = [&state](const fs::path& path)
		{
			return uam::remote::HandleRunnerRequest({{"id", "context"}, {"type", "context.read"},
			    {"path", uam::paths::Utf8PathString(path)}}, "4.9.0", &state);
		};
		UAM_ASSERT_EQ(read(file)["result"].value("text", ""), "Host instructions\n");
		UAM_ASSERT(!read("relative.md").value("ok", true));
		const fs::path missing = workspace / "missing.md";
		const nlohmann::json missing_error = read(missing)["error"];
		UAM_ASSERT_EQ(missing_error.value("code", ""), "not_found");
		UAM_ASSERT(missing_error.value("message", "").starts_with("This file is missing: " + uam::paths::Utf8PathString(missing)));
		const nlohmann::json folder_error = read(workspace)["error"];
		UAM_ASSERT_EQ(folder_error.value("code", ""), "not_found");
		UAM_ASSERT(folder_error.value("message", "").starts_with("This file is a folder, not a file: " + uam::paths::Utf8PathString(workspace)));
		UAM_ASSERT(uam::io::WriteTextFile(file, std::string(256 * 1024 + 1, 'x')));
		UAM_ASSERT_EQ(read(file)["error"].value("code", ""), "too_large");
		UAM_ASSERT(uam::io::WriteTextFile(file, std::string("bad\0text", 8)));
		UAM_ASSERT(!read(file).value("ok", true));
#if !defined(_WIN32)
		const fs::path link = workspace / "linked.md";
		fs::create_symlink(file, link);
		UAM_ASSERT_EQ(read(link)["error"].value("code", ""), "unsafe_path");
		UAM_ASSERT(read(link)["error"].value("message", "").find(uam::paths::Utf8PathString(link) + " is a symbolic link") != std::string::npos);
		const fs::path linked_directory = workspace / "linked directory";
		fs::create_directory_symlink(workspace, linked_directory);
		UAM_ASSERT_EQ(read(linked_directory / file.filename())["error"].value("code", ""), "unsafe_path");
#endif
	}
}

#if !defined(_WIN32)
UAM_TEST(RemoteProjectMemoryAllowsALinkAboveTheWorkspaceButNotInsideIt)
{
	TempDir temp("uam-target-memory-link");
	const fs::path root = fs::canonical(temp.root);
	const fs::path real = root / "real";
	UAM_ASSERT(uam::io::WriteTextFile(real / ".UAM/Lessons/User_Lessons/lesson.md", "Category: Lessons\n## Memory\nLinked workspace lesson"));
	const fs::path linked = root / "linked";
	fs::create_directory_symlink(real, linked);
	uam::remote::RunnerState state;
	const nlohmann::json read = uam::remote::HandleRunnerRequest({{"id", "memory"}, {"type", "context.memory"}, {"workspace", uam::paths::Utf8PathString(linked)}, {"budget", 512}}, "4.9.0", &state);
	UAM_ASSERT(read.value("ok", false));
	UAM_ASSERT_EQ(read["result"].value("text", ""), "- Linked workspace lesson\n");
	const nlohmann::json detailed = uam::remote::HandleRunnerRequest({{"id", "details"}, {"type", "context.memory"}, {"workspace", uam::paths::Utf8PathString(linked)}, {"budget", 2048}, {"detailReferences", true}}, "4.9.0", &state);
	UAM_ASSERT(detailed.value("ok", false));
	UAM_ASSERT(detailed["result"].value("text", "").find("[details:") != std::string::npos);
	const fs::path other = root / "other";
	UAM_ASSERT(uam::io::WriteTextFile(other / "Lessons/User_Lessons/lesson.md", "Category: Lessons\n## Memory\nRedirected lesson"));
	fs::remove_all(real / ".UAM");
	fs::create_directory_symlink(other, real / ".UAM");
	const nlohmann::json refused = uam::remote::HandleRunnerRequest({{"id", "refused"}, {"type", "context.memory"}, {"workspace", uam::paths::Utf8PathString(linked)}, {"budget", 512}}, "4.9.0", &state);
	UAM_ASSERT_EQ(refused["error"].value("code", ""), "unsafe_path");
}
#endif

UAM_TEST(RemoteProjectMemoryReadsOnlyTheSelectedTargetAndUsesTheRecallBudget)
{
	TempDir temp("uam-target-memory");
	const fs::path workspace = fs::canonical(temp.root);
	const fs::path memory = workspace / ".UAM/Lessons/User_Lessons/lesson.md";
	UAM_ASSERT(uam::io::WriteTextFile(memory, "Category: Lessons\n## Memory\nTarget-only lesson"));
	uam::remote::RunnerState state;
	const nlohmann::json response = uam::remote::HandleRunnerRequest({{"id", "memory"}, {"type", "context.memory"},
	    {"workspace", uam::paths::Utf8PathString(workspace)}, {"budget", 512}}, "4.9.0", &state);
	UAM_ASSERT(response.value("ok", false));
	UAM_ASSERT_EQ(response["result"].value("text", ""), "- Target-only lesson\n");
	const nlohmann::json missing = uam::remote::HandleRunnerRequest({{"id", "empty"}, {"type", "context.memory"},
	    {"workspace", uam::paths::Utf8PathString(workspace / "other")}, {"budget", 512}}, "4.9.0", &state);
	UAM_ASSERT(missing.value("ok", false));
	UAM_ASSERT(missing["result"].value("text", "").empty());
	UAM_ASSERT(!uam::remote::HandleRunnerRequest({{"id", "large"}, {"type", "context.memory"},
	    {"workspace", uam::paths::Utf8PathString(workspace)}, {"budget", 65537}}, "4.9.0", &state).value("ok", true));
}

#if defined(__APPLE__)
UAM_TEST(RemoteLinuxStartupIsReversibleIdempotentAndRollsBackFailedRegistration)
{
	TempDir temp("uam-startup-registration");
	const fs::path home = fs::canonical(temp.root);
	const fs::path manager = home / "systemctl";
	UAM_ASSERT(uam::io::WriteTextFile(manager,
	    "#!/bin/sh\nif test \"$UAM_STARTUP_FAIL\" = yes; then echo 'Fixture user session unavailable' >&2; exit 1; fi\n"
	    "case \"$2\" in\nis-enabled) if test -f \"$UAM_STARTUP_MARKER\"; then echo enabled; else echo disabled; exit 1; fi;;\n"
	    "enable) touch \"$UAM_STARTUP_MARKER\";;\ndisable) rm -f \"$UAM_STARTUP_MARKER\";;\nesac\n"));
	fs::permissions(manager, fs::perms::owner_all);
	ScopedEnvVar path("PATH", home.string() + ":/usr/bin:/bin");
	ScopedEnvVar fail("UAM_STARTUP_FAIL", "no");
	ScopedEnvVar marker("UAM_STARTUP_MARKER", (home / "enabled").string());
	const fs::path executable = home / "runner/4.9.0/uam-runner";
	const fs::path socket = home / "runner/uam-4.9.0-p3.sock";
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	std::string error;
	UAM_ASSERT(uam::remote::ConfigureLinuxRunnerStartup(service, home, executable, socket, true, error));
	const fs::path unit = home / ".config/systemd/user" / (uam::remote::RunnerStartupIdentity(executable) + ".service");
	const std::string original = uam::io::ReadTextFile(unit);
	UAM_ASSERT(uam::remote::ConfigureLinuxRunnerStartup(service, home, executable, socket, true, error));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(unit), original);
	UAM_ASSERT(uam::remote::ConfigureLinuxRunnerStartup(service, home, executable, socket, false, error));
	UAM_ASSERT(!fs::exists(unit));
	{
		ScopedEnvVar broken("UAM_STARTUP_FAIL", "yes");
		UAM_ASSERT(!uam::remote::ConfigureLinuxRunnerStartup(service, home, executable, socket, true, error));
		UAM_ASSERT(error.find("systemd user session") != std::string::npos);
		UAM_ASSERT(error.find("Fixture user session unavailable") != std::string::npos);
		UAM_ASSERT(!fs::exists(unit));
	}
	UAM_ASSERT(uam::io::WriteTextFile(unit, "foreign entry"));
	UAM_ASSERT(!uam::remote::ConfigureLinuxRunnerStartup(service, home, executable, socket, true, error));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(unit), "foreign entry");
	UAM_ASSERT(uam::remote::LinuxRunnerStartupUnit("/tmp/bad\nrunner", socket).empty());
	const std::string quoted = uam::remote::SystemdArgument("/tmp/price$100%/quoted\"file");
	UAM_ASSERT(quoted.find("$$100%%") != std::string::npos);
}
#endif

UAM_TEST(RemoteProjectMemoryLibraryUsesTargetStorageAndRejectsEscapes)
{
	TempDir temp("uam-target-memory-library");
	for (const std::string& workspace_name : {std::string("ASCII workspace"), std::string("Unicode café workspace")})
	{
		const fs::path workspace = fs::canonical(temp.root) / uam::paths::PathFromUtf8(workspace_name);
		UAM_ASSERT(fs::create_directory(workspace));
		uam::remote::RunnerState state;
		const std::string path = uam::paths::Utf8PathString(workspace);
		const nlohmann::json draft = {{"category", "Lessons/User_Lessons"}, {"title", "Target lesson"},
		    {"memory", "Only this host"}, {"evidence", "Fixture"}, {"confidence", "high"}, {"sourceChatId", "chat"}};
		const nlohmann::json created = uam::remote::HandleRunnerRequest({{"id", "create"}, {"type", "memory.create"}, {"workspace", path}, {"draft", draft}}, "4.9.0", &state);
		UAM_ASSERT(created.value("ok", false));
		const std::string id = created["result"]["entry"].value("id", "");
		UAM_ASSERT(!id.empty());
		UAM_ASSERT(fs::exists(workspace / ".UAM" / uam::paths::PathFromUtf8(id)));
		const nlohmann::json listed = uam::remote::HandleRunnerRequest({{"id", "list"}, {"type", "memory.list"}, {"workspace", path}}, "4.9.0", &state);
		UAM_ASSERT(listed.value("ok", false));
		UAM_ASSERT_EQ(listed["result"]["entries"].size(), 1U);
		UAM_ASSERT_EQ(listed["result"]["entries"][0].value("preview", ""), "Only this host");
		UAM_ASSERT(!uam::remote::HandleRunnerRequest({{"id", "escape"}, {"type", "memory.delete"}, {"workspace", path}, {"entryId", "../outside.md"}}, "4.9.0", &state).value("ok", true));
		UAM_ASSERT(uam::remote::HandleRunnerRequest({{"id", "delete"}, {"type", "memory.delete"}, {"workspace", path}, {"entryId", id}}, "4.9.0", &state).value("ok", false));
		UAM_ASSERT(!fs::exists(workspace / ".UAM" / uam::paths::PathFromUtf8(id)));
#if !defined(_WIN32)
		const fs::path linked_workspace = fs::canonical(temp.root) / uam::paths::PathFromUtf8("linked " + workspace_name);
		fs::create_directory_symlink(workspace, linked_workspace);
		UAM_ASSERT_EQ(uam::remote::HandleRunnerRequest({{"id", "linked-workspace"}, {"type", "memory.list"},
		    {"workspace", uam::paths::Utf8PathString(linked_workspace)}}, "4.9.0", &state)["error"].value("code", ""), "unsafe_path");
		const fs::path other = workspace / "other";
		fs::create_directories(other);
		fs::remove_all(workspace / ".UAM");
		fs::create_directory_symlink(other, workspace / ".UAM");
		UAM_ASSERT_EQ(uam::remote::HandleRunnerRequest({{"id", "linked"}, {"type", "memory.create"}, {"workspace", path}, {"draft", draft}}, "4.9.0", &state)["error"].value("code", ""), "unsafe_path");
		UAM_ASSERT(fs::is_empty(other));
#endif
	}
}

UAM_TEST(RemoteTextWorkersUseOwnedPrivatePoliciesAndRejectUnknownProviders)
{
	uam::remote::RunnerState state;
	for (const std::string& provider : {std::string("gemini-cli"), std::string("codex-cli"), std::string("opencode-cli"), std::string("claude-cli"), std::string("copilot-cli")})
	{
		const std::string id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
		const nlohmann::json prepared = uam::remote::HandleRunnerRequest({{"id", "prepare"}, {"type", "worker.prepare"}, {"workerId", id}, {"providerId", provider}}, "4.9.0", &state);
		UAM_ASSERT(prepared.value("ok", false));
		const fs::path directory = uam::paths::PathFromUtf8(prepared["result"].value("directory", ""));
		UAM_ASSERT(fs::is_directory(directory));
		if (provider == "gemini-cli") UAM_ASSERT(uam::io::ReadTextFile(directory / "deny-all-tools.toml").find("decision = \"deny\"") != std::string::npos);
		if (provider == "opencode-cli") UAM_ASSERT(uam::io::ReadTextFile(directory / "opencode.json").find("\"*\":\"deny\"") != std::string::npos);
#if !defined(_WIN32)
		UAM_ASSERT((fs::status(directory).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
#endif
		UAM_ASSERT(uam::remote::HandleRunnerRequest({{"id", "remove"}, {"type", "worker.remove"}, {"workerId", id}}, "4.9.0", &state).value("ok", false));
		UAM_ASSERT(!fs::exists(directory));
	}
	UAM_ASSERT(!uam::remote::HandleRunnerRequest({{"id", "unknown"}, {"type", "worker.prepare"}, {"workerId", "aaaaaaaaaaaaaaaa"}, {"providerId", "unknown-cli"}}, "4.9.0", &state).value("ok", true));
	UAM_ASSERT(!uam::remote::HandleRunnerRequest({{"id", "escape"}, {"type", "worker.remove"}, {"workerId", "../../aaaaaaaaaaaaaaaa"}}, "4.9.0", &state).value("ok", true));
}

#if !defined(_WIN32)
UAM_TEST(RemoteRunnerCancellationRefusesWritesWithoutDisconnecting)
{
	TempDir temp("uam-remote-cancel-write");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
	uam::remote::RunnerClient client(service, {runner.string(), "bridge-direct"});
	const fs::path workspace = fs::canonical(temp.root);
	std::string error;
	UAM_ASSERT(client.Connect(&error));
	uam::remote::ProcessPollResult poll;
	bool interrupted = false;
	client.SetProcessControlToken("not-created", "owned-cancel-control");
	UAM_ASSERT(!client.PollProcess("not-created", poll, &error, []() { return true; }, &interrupted));
	UAM_ASSERT(interrupted);
	UAM_ASSERT_EQ(error, "The remote runner request was canceled.");
	UAM_ASSERT(client.IsConnected());
	// A refused write must leave no unmatched reply in the stream.
	std::vector<MemoryLibraryStore::Entry> entries;
	UAM_ASSERT(client.ListMemoryEntries(workspace, entries, &error));
	UAM_ASSERT(entries.empty());
	std::stop_source stop;
	stop.request_stop();
	MemoryLibraryStore::Draft draft;
	draft.title = "Refused fixture";
	draft.memory = "Never persisted.";
	MemoryLibraryStore::Entry created;
	UAM_ASSERT(!client.CreateMemoryEntry(workspace, draft, created, &error, stop.get_token()));
	UAM_ASSERT(client.ListMemoryEntries(workspace, entries, &error));
	UAM_ASSERT(entries.empty());
}

UAM_TEST(RemoteCommandDeliversBoundedStdinAndCleansItsOwnedWorker)
{
	TempDir temp("uam-remote-worker-stdin");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
	uam::remote::RunnerClient client(service, {runner.string(), "bridge-direct"});
	const std::string id = service.GenerateUuid();
	fs::path directory;
	std::string error;
	UAM_ASSERT(client.PrepareTextWorker(id, "opencode-cli", directory, &error));
	const std::string input(70000, 'x');
	const ProcessExecutionResult result = client.ExecuteCommand(id, directory,
	    {"/bin/sh", "-c", "test -f opencode.json || exit 2; wc -c | tr -d ' '"}, 5000, {}, input);
	UAM_ASSERT(result.ok);
	UAM_ASSERT_EQ(uam::strings::Trim(result.output), "70000");
	UAM_ASSERT(client.RemoveTextWorker(id, &error));
	UAM_ASSERT(!fs::exists(directory));
}
#endif

#if defined(_WIN32)
UAM_TEST(RemoteWindowsStartupOwnsOnlyItsPrivateRegistryEntryAndAllowsVersionReplacement)
{
	TempDir temp("uam-windows-startup");
	const fs::path helper_root = fs::canonical(temp.root) / "runner";
	fs::create_directories(helper_root / "4.9.0");
	fs::create_directories(helper_root / "4.9.1");
	const fs::path first = helper_root / "4.9.0/uam-runner.exe";
	const fs::path next = helper_root / "4.9.1/uam-runner.exe";
	const std::wstring fixture_key = L"Software\\UAMTestFixtures\\" + uam::paths::PathFromUtf8(PlatformServicesFactory::Instance().process_service.GenerateUuid()).native();
	struct RegistryFixture
	{
		HKEY key = nullptr;
		std::wstring path;
		bool overridden = false;
		~RegistryFixture()
		{
			if (overridden) RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
			if (key != nullptr) RegCloseKey(key);
			RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
		}
	} registry;
	registry.path = fixture_key;
	UAM_ASSERT_EQ(RegCreateKeyExW(HKEY_CURRENT_USER, fixture_key.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &registry.key, nullptr), ERROR_SUCCESS);
	UAM_ASSERT_EQ(RegOverridePredefKey(HKEY_CURRENT_USER, registry.key), ERROR_SUCCESS);
	registry.overridden = true;
	std::string error;
	UAM_ASSERT(uam::remote::ConfigureWindowsRunnerStartup(first, true, error));
	UAM_ASSERT(uam::remote::ConfigureWindowsRunnerStartup(first, true, error));
	UAM_ASSERT(uam::remote::ConfigureWindowsRunnerStartup(next, true, error));
	UAM_ASSERT(uam::remote::ConfigureWindowsRunnerStartup(next, false, error));
	UAM_ASSERT(uam::remote::ConfigureWindowsRunnerStartup(next, false, error));
	HKEY run_key = nullptr;
	UAM_ASSERT_EQ(RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &run_key), ERROR_SUCCESS);
	const std::wstring name = uam::paths::PathFromUtf8(uam::remote::RunnerStartupIdentity(next)).native();
	const std::wstring foreign = L"unrelated application";
	const LSTATUS written = RegSetValueExW(run_key, name.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(foreign.c_str()), static_cast<DWORD>((foreign.size() + 1) * sizeof(wchar_t)));
	RegCloseKey(run_key);
	UAM_ASSERT_EQ(written, ERROR_SUCCESS);
	UAM_ASSERT(!uam::remote::ConfigureWindowsRunnerStartup(next, true, error));
	UAM_ASSERT(!uam::remote::ConfigureWindowsRunnerStartup(next, false, error));
	UAM_ASSERT(error.find("Another entry owns") != std::string::npos);
}
#endif


UAM_TEST(RemoteFreshStartupWriteRejectionDrainsOriginalProviderErrorWithoutInputReceipt)
{
#if !defined(_WIN32)
	for (int input_kind = 0; input_kind < 3; ++input_kind)
	{
		TempDir temp("uam-proxy-startup-error");
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		const fs::path executable = service.ResolveCurrentExecutablePath();
		const fs::path runner = executable.parent_path() / "uam-runner";
		const fs::path log = temp.root / "requests.jsonl";
		const fs::path fake_ssh = temp.root / "ssh";
		UAM_ASSERT(uam::io::WriteTextFile(fake_ssh,
		    "#!/bin/sh\nexec \"$UAM_TEST_FIXTURE\" --uam-test-remote-opencode-create\n"));
		fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
		const std::string version = "development";
		const std::string token = "startup-fixture-token";
		const std::string spec = uam::remote::BuildProcessProxySpec(
		    "fresh-startup-fixture", temp.root, {"fixture-codex"}, {}, false, token);
		uam::platform::StdioProcessPlatformFields proxy;
		std::string error;
		UAM_ASSERT(service.StartStdioProcess(proxy, temp.root,
		    {runner.string(), "proxy", "--alias", "fixture-host", "--platform", "linux", "--version", version},
		    &error, {{uam::remote::kRemoteProcessSpecEnvironment, spec},
		             {"PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin")},
		             {"UAM_TEST_FIXTURE", executable.string()}, {"UAM_TEST_CREATE_LOG", log.string()},
		             {"UAM_TEST_CREATE_MODE", "startup-write-exited"}}));
		struct ProcessGuard
		{
			uam::platform::StdioProcessPlatformFields& process;
			~ProcessGuard()
			{
				PlatformServicesFactory::Instance().process_service.StopStdioProcess(process, true);
				PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(process);
			}
		} guard{proxy};
		const std::string initialize = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}\n";
		const std::string input = input_kind == 0
		    ? std::string(uam::remote::kRemoteInputDeliveryPrefix) + token + " startup-init " + uam::base64::Encode(initialize) + "\n"
		    : input_kind == 1 ? initialize : initialize.substr(0, initialize.size() - 1);
		UAM_ASSERT(service.WriteToStdioProcess(proxy, input.data(), input.size(), &error));
		UAM_ASSERT(uam::io::WriteTextFile(log.string() + ".input-sent", "ready"));
		std::string output, stderr_output;
		std::array<char, 4096> buffer{};
		int exit_code = -1;
		bool exit_acknowledged = false;
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::ptrdiff_t stdout_bytes = service.ReadStdioProcessStdout(proxy, buffer.data(), buffer.size(), &error);
			if (stdout_bytes > 0) output.append(buffer.data(), static_cast<std::size_t>(stdout_bytes));
			const std::ptrdiff_t stderr_bytes = service.ReadStdioProcessStderr(proxy, buffer.data(), buffer.size(), &error);
			if (stderr_bytes > 0) stderr_output.append(buffer.data(), static_cast<std::size_t>(stderr_bytes));
			for (std::size_t marker = output.find(uam::remote::kRemoteOutputMarkerPrefix); marker != std::string::npos; marker = output.find(uam::remote::kRemoteOutputMarkerPrefix))
			{
				const std::size_t end = output.find('\n', marker);
				if (end == std::string::npos) break;
				const std::string ack = std::string(uam::remote::kRemoteOutputAckPrefix) + output.substr(marker + uam::remote::kRemoteOutputMarkerPrefix.size(), end - marker - uam::remote::kRemoteOutputMarkerPrefix.size()) + "\n";
				UAM_ASSERT(service.WriteToStdioProcess(proxy, ack.data(), ack.size(), &error));
				output.erase(marker, end - marker + 1);
			}
			const std::size_t exit_marker = output.find(uam::remote::kRemoteSourceExitPrefix);
			if (!exit_acknowledged && exit_marker != std::string::npos)
			{
				const std::size_t end = output.find('\n', exit_marker);
				if (end != std::string::npos)
				{
					const std::string ack = std::string(uam::remote::kRemoteSourceExitAckPrefix) + output.substr(exit_marker + uam::remote::kRemoteSourceExitPrefix.size(), end - exit_marker - uam::remote::kRemoteSourceExitPrefix.size()) + "\n";
					UAM_ASSERT(service.WriteToStdioProcess(proxy, ack.data(), ack.size(), &error));
					exit_acknowledged = true;
				}
			}
			if (service.PollStdioProcessExited(proxy, &exit_code)) break;
			std::this_thread::yield();
		}
		int starts = 0, writes = 0;
		std::ifstream requests(log);
		std::string line;
		while (std::getline(requests, line))
		{
			const nlohmann::json request = nlohmann::json::parse(line);
			if (request.value("type", "") == "process.start") ++starts;
			if (request.value("type", "") == "process.write") ++writes;
		}
		UAM_ASSERT_EQ(starts, 1);
		UAM_ASSERT_EQ(writes, 1);
		UAM_ASSERT(stderr_output.find("fixture Codex startup: invalid provider configuration") != std::string::npos);
		UAM_ASSERT_EQ(exit_code, 23);
		UAM_ASSERT(output.find(uam::remote::kRemoteInputReceiptPrefix) == std::string::npos);
	}
#endif
}

namespace
{
	/// <summary>Exercises unanswered request delivery through the real proxy and a local helper, without any external provider or SSH host.</summary>
	void VerifyRemoteExitNoticeBeforeUnansweredOutputAcknowledgement(bool exit_before_attach)
	{
#if !defined(_WIN32)
		for (const std::string& request_method : {std::string("session/request_permission"), std::string("item/tool/requestUserInput")})
		{
			TempDir temp("uam-r10");
			IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
			const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
			const fs::path socket = temp.root / "runner.sock";
			const std::string version = std::string(uam::constants::kAppVersion).substr(1);
			uam::platform::StdioProcessPlatformFields helper;
			std::string error;
			UAM_ASSERT(service.StartStdioProcess(helper, temp.root, {runner.string(), "serve", "--socket", socket.string()}, &error));
			struct ProcessGuard
			{
				uam::platform::StdioProcessPlatformFields& process;
				~ProcessGuard()
				{
					PlatformServicesFactory::Instance().process_service.StopStdioProcess(process, true);
					PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(process);
				}
			} helper_guard{helper};
			const std::chrono::steady_clock::time_point startup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!fs::exists(socket) && std::chrono::steady_clock::now() < startup_deadline) std::this_thread::yield();
			UAM_ASSERT(fs::exists(socket));
			const fs::path fake_ssh = temp.root / "ssh";
			UAM_ASSERT(uam::io::WriteTextFile(fake_ssh, "#!/bin/sh\nexec \"$UAM_TEST_RUNNER\" bridge --socket \"$UAM_TEST_SOCKET\"\n"));
			fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
			const std::string token = "unanswered-source-exit-authority";
			const std::string session_id = "unanswered-source-exit";
			const std::string request = nlohmann::json({{"jsonrpc", "2.0"}, {"id", 17}, {"method", request_method}, {"params", {{"question", "Fixture unanswered request"}}}}).dump() + "\n";
			const std::string tail = request_method == "session/request_permission"
			    ? std::string("{\"long\":\"") + std::string(300 * 1024, 'x') + "\"}" : "retained-tail";
			const fs::path tail_file = temp.root / "tail";
			UAM_ASSERT(uam::io::WriteTextFile(tail_file, tail));
			const fs::path request_file = temp.root / "request.jsonl";
			UAM_ASSERT(uam::io::WriteTextFile(request_file, request));
			const std::vector<std::string> arguments = {"/bin/sh", "-c", "cat \"$1\"; IFS= read -r line; cat \"$2\"; exit 23", "fixture", request_file.string(), tail_file.string()};
			uam::remote::RunnerClient client(service, {runner.string(), "bridge", "--socket", socket.string()}, version);
			UAM_ASSERT(client.StartProcess(session_id, temp.root, arguments, {}, &error, false, token));
			struct OwnedProviderGuard
			{
				uam::remote::RunnerClient& client;
				const std::string& session_id;
				~OwnedProviderGuard()
				{
					(void)client.StopProcess(session_id);
					(void)client.RemoveProcess(session_id);
				}
			} provider_guard{client, session_id};
			const auto wait_for_helper = [&](bool running)
			{
				uam::remote::ProcessPollResult polled;
				uam::remote::ProcessPollResult cursor;
				std::string retained_output;
				bool have_cursor = false;
				const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				do
				{
					UAM_ASSERT(client.PollProcess(session_id, polled, &error, {}, nullptr, have_cursor ? &cursor : nullptr));
					retained_output += polled.standard_output;
					cursor = polled;
					have_cursor = true;
					if (polled.running == running && retained_output == request + (running ? "" : tail))
					{
						polled.standard_output = retained_output;
						return polled;
					}
					std::this_thread::yield();
				} while (std::chrono::steady_clock::now() < deadline);
				UAM_ASSERT(polled.running == running && retained_output == request + (running ? "" : tail));
				return polled;
			};
			(void)wait_for_helper(true);
			if (exit_before_attach)
			{
				UAM_ASSERT(client.CloseProcessInput(session_id, &error));
				UAM_ASSERT_EQ(wait_for_helper(false).exit_code, 23);
			}
			uam::platform::StdioProcessPlatformFields proxy;
			const std::string spec = uam::remote::BuildProcessProxySpec(session_id, temp.root, arguments, {}, true, token);
			UAM_ASSERT(service.StartStdioProcess(proxy, temp.root, {runner.string(), "proxy", "--alias", "fixture-host", "--platform", "linux", "--version", version}, &error,
			    {{uam::remote::kRemoteProcessSpecEnvironment, spec}, {"PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin")}, {"UAM_TEST_RUNNER", runner.string()}, {"UAM_TEST_SOCKET", socket.string()}}));
			ProcessGuard proxy_guard{proxy};
			std::string output;
			std::array<char, 4096> buffer{};
			const std::string output_marker = std::string(uam::remote::kRemoteOutputMarkerPrefix) + token + " ";
			const std::string source_marker = std::string(uam::remote::kRemoteSourceExitPrefix) + token + " 23\n";
			const auto read_until = [&](const std::string& marker)
			{
				const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (output.find(marker) == std::string::npos && std::chrono::steady_clock::now() < deadline)
				{
					const std::ptrdiff_t count = service.ReadStdioProcessStdout(proxy, buffer.data(), buffer.size(), &error);
					if (count > 0) output.append(buffer.data(), static_cast<std::size_t>(count));
					else std::this_thread::yield();
				}
			};
			read_until(output_marker);
			UAM_ASSERT(output.find(request) != std::string::npos);
			UAM_ASSERT(output.find(output_marker) != std::string::npos);
			if (!exit_before_attach)
			{
				// The same unanswered delivery is healthy until this owned control causes actual source death.
				UAM_ASSERT(output.find(uam::remote::kRemoteSourceExitPrefix) == std::string::npos);
				UAM_ASSERT(wait_for_helper(true).running);
				UAM_ASSERT(client.CloseProcessInput(session_id, &error));
				UAM_ASSERT_EQ(wait_for_helper(false).exit_code, 23);
			}
			read_until(source_marker);
			uam::remote::ProcessPollResult retained;
			retained = wait_for_helper(false);
			UAM_ASSERT(!retained.running && retained.exit_code == 23);
			UAM_ASSERT_EQ(retained.standard_output, request + tail);
			UAM_ASSERT(retained.acknowledgement_required);
			int proxy_exit = -1;
			UAM_ASSERT(!service.PollStdioProcessExited(proxy, &proxy_exit));
			// No output ACK was sent: authenticated death must still be visible, without consuming or removing the unanswered bytes.
			UAM_ASSERT(output.find(source_marker) != std::string::npos);
			const std::string forged_exit_ack = std::string(uam::remote::kRemoteSourceExitAckPrefix) + "wrong-authority 23\n";
			UAM_ASSERT(service.WriteToStdioProcess(proxy, forged_exit_ack.data(), forged_exit_ack.size(), &error));
			const std::string premature_exit_ack = std::string(uam::remote::kRemoteSourceExitAckPrefix) + token + " 23\n";
			UAM_ASSERT(service.WriteToStdioProcess(proxy, premature_exit_ack.data(), premature_exit_ack.size(), &error));
			const std::chrono::steady_clock::time_point early_ack_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
			while (std::chrono::steady_clock::now() < early_ack_deadline)
			{
				retained = wait_for_helper(false);
				UAM_ASSERT_EQ(retained.standard_output, request + tail);
				UAM_ASSERT(!service.PollStdioProcessExited(proxy, &proxy_exit));
			}
			const auto acknowledge_marker = [&](std::size_t marker)
			{
				const std::size_t end = output.find('\n', marker);
				UAM_ASSERT(end != std::string::npos);
				const std::string ack = std::string(uam::remote::kRemoteOutputAckPrefix) + output.substr(marker + uam::remote::kRemoteOutputMarkerPrefix.size(), end - marker - uam::remote::kRemoteOutputMarkerPrefix.size()) + "\n";
				UAM_ASSERT(service.WriteToStdioProcess(proxy, ack.data(), ack.size(), &error));
			};
			const std::size_t first_marker = output.find(output_marker);
			acknowledge_marker(first_marker);
			read_until(tail);
			UAM_ASSERT(output.find(tail) != std::string::npos);
			const std::chrono::steady_clock::time_point tail_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			std::size_t final_marker = output.find(output_marker, first_marker + output_marker.size());
			while (final_marker == std::string::npos && std::chrono::steady_clock::now() < tail_deadline)
			{
				const std::ptrdiff_t count = service.ReadStdioProcessStdout(proxy, buffer.data(), buffer.size(), &error);
				if (count > 0) output.append(buffer.data(), static_cast<std::size_t>(count));
				else std::this_thread::yield();
				final_marker = output.find(output_marker, first_marker + output_marker.size());
			}
			UAM_ASSERT(final_marker != std::string::npos);
			uam::remote::ProcessPollResult tail_cursor;
			std::string retained_tail;
			bool first_tail_chunk = true;
			do
			{
				UAM_ASSERT(client.PollProcess(session_id, retained, &error, {}, nullptr, first_tail_chunk ? nullptr : &tail_cursor));
				retained_tail += retained.standard_output;
				tail_cursor = retained;
				first_tail_chunk = false;
			} while (retained.running);
			UAM_ASSERT_EQ(retained_tail, tail);
			acknowledge_marker(final_marker);
			const std::chrono::steady_clock::time_point exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!service.PollStdioProcessExited(proxy, &proxy_exit) && std::chrono::steady_clock::now() < exit_deadline) std::this_thread::yield();
			UAM_ASSERT_EQ(proxy_exit, 23);
		}
#else
		(void)exit_before_attach;
#endif
	}
}

UAM_TEST(RemoteDeadSourceBeforeAttachNotifiesWhileUnansweredOutputRemainsDurable)
{
	VerifyRemoteExitNoticeBeforeUnansweredOutputAcknowledgement(true);
}

UAM_TEST(RemoteDeadSourceAfterUnansweredBatchNotifiesWithoutAcknowledgingOrRemovingIt)
{
	VerifyRemoteExitNoticeBeforeUnansweredOutputAcknowledgement(false);
}

UAM_TEST(RemoteStopProjectsAndPersistsTheFinalUnterminatedProviderMessage)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_CODEX_CLI
	std::vector<std::string> providers = {uam::provider_ids::kCodexCli};
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	providers.push_back(uam::provider_ids::kClaudeCli);
#endif
	for (const std::string& provider : providers)
	for (const bool shutdown : {false, true})
	for (const bool pressure : {false, true})
	for (const bool terminated : {false, true})
	{
		TempDir temp("uam-stop-final-line");
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
		const fs::path fake_ssh = temp.root / "ssh";
		UAM_ASSERT(uam::io::WriteTextFile(fake_ssh, "#!/bin/sh\nexec \"$UAM_TEST_RUNNER\" bridge-direct\n"));
		fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
		const fs::path tail = temp.root / "final.json";
		const std::string expected = (pressure ? std::string(128 * 1024, 'x') : "") + "Final shutdown text.";
		const std::string final_message = (provider == uam::provider_ids::kCodexCli
		    ? nlohmann::json{{"method", "item/agentMessage/delta"}, {"params", {{"itemId", "stop-tail"}, {"delta", expected}}}}
		    : nlohmann::json{{"type", "assistant"}, {"message", {{"content", nlohmann::json::array({{{"type", "text"}, {"text", expected}}})}}}}).dump();
		const fs::path noise = temp.root / "stderr.txt";
		const fs::path ready = temp.root / "ready";
		UAM_ASSERT(uam::io::WriteTextFile(noise, pressure ? std::string(128 * 1024, 'e') + "\n" : ""));
		UAM_ASSERT(uam::io::WriteTextFile(tail, final_message + (terminated ? "\n" : "")));
		uam::AppState app;
		app.data_root = temp.root / "data";
		ChatSession chat = ChatDomainService().CreateNewChat("", provider);
		chat.execution_host_id = "ssh-fixture";
		app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = chat.id;
		session->provider_id = chat.provider_id;
		session->protocol_kind = provider == uam::provider_ids::kCodexCli ? "codex-app-server" : "claude-stream-json";
		session->processing = !shutdown;
		session->running = shutdown;
		session->remote_stop_pending = !shutdown;
		session->remote_output_delivery_token = "final-line-authority";
		uam::AcpSessionState* raw_session = session.get();
		app.acp_sessions.push_back(std::move(session));
		std::unique_ptr<uam::PendingAcpRemoteStop> pending = std::make_unique<uam::PendingAcpRemoteStop>();
		pending->chat_id = chat.id;
		pending->deadline_time_s = uam::GetAppTimeSeconds() + 5.0;
		const std::string spec = uam::remote::BuildProcessProxySpec(chat.id, temp.root,
		    {"/bin/sh", "-c", "printf ready > \"$3\"; cat >/dev/null; cat \"$2\" >&2; cat \"$1\"", "fixture", tail.string(), noise.string(), ready.string()}, {}, false, "final-line-authority");
		std::string error;
		UAM_ASSERT(service.StartStdioProcess(shutdown ? static_cast<uam::platform::StdioProcessPlatformFields&>(*raw_session) : *pending, temp.root,
		    {runner.string(), "proxy", "--alias", "fixture-host", "--platform", "linux", "--version", std::string(uam::constants::kAppVersion).substr(1)}, &error,
		    {{uam::remote::kRemoteProcessSpecEnvironment, spec}, {"PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin")}, {"UAM_TEST_RUNNER", runner.string()}}));
		const std::chrono::steady_clock::time_point ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (!fs::exists(ready) && std::chrono::steady_clock::now() < ready_deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		UAM_ASSERT(fs::exists(ready));
		if (shutdown) uam::FastStopAcpSessionsForExit(app);
		else
		{
			UAM_ASSERT(service.WriteToStdioProcess(*pending, uam::remote::kRemoteStopControlLine.data(), uam::remote::kRemoteStopControlLine.size(), &error));
			app.pending_acp_remote_stops.push_back(std::move(pending));
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
			while (!app.pending_acp_remote_stops.empty() && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::PollAllAcpSessions(app);
				std::this_thread::yield();
			}
			UAM_ASSERT(app.pending_acp_remote_stops.empty());
			UAM_ASSERT(!app.acp_sessions.front()->remote_stop_unconfirmed);
		}
		std::cout << "proxy provider=" << provider << " shutdown=" << shutdown << " pressure=" << pressure << " terminated=" << terminated << " messages=" << app.chats.front().messages.size() << " cleanup=" << app.chats.front().remote_stop_cleanup_pending << std::endl;
		// Codex deliberately rejects item deltas without an active turn; keep that control.
		const std::size_t expected_messages = shutdown && provider == uam::provider_ids::kCodexCli ? 0 : 1;
		UAM_ASSERT_EQ(app.chats.front().messages.size(), expected_messages);
		if (expected_messages != 0) UAM_ASSERT_EQ(app.chats.front().messages.front().content, expected);
		UAM_ASSERT(!app.chats.front().remote_stop_cleanup_pending);
		UAM_ASSERT(!app.chats.front().remote_process_exists);
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(loaded.has_value());
		UAM_ASSERT(!loaded->remote_stop_cleanup_pending);
		UAM_ASSERT(!loaded->remote_process_exists);
		UAM_ASSERT_EQ(loaded->messages.size(), expected_messages);
		if (expected_messages != 0) UAM_ASSERT_EQ(loaded->messages.front().content, expected);
	}
#endif
}

UAM_TEST(RemoteStopOutputCannotChangeTheReplacementSessionDuringPollOrShutdown)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_CODEX_CLI
	for (const bool shutdown : {false, true})
	{
		TempDir temp("uam-stop-replacement-output");
		uam::AppState app;
		app.data_root = temp.root / "data";
		ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
		chat.execution_host_id = "ssh-fixture";
		Message assistant;
		assistant.role = MessageRole::Assistant;
		assistant.content = "Replacement answer.";
		chat.messages.push_back(assistant);
		app.chats.push_back(chat);
		const fs::path tail = temp.root / "old-proxy.jsonl";
		const fs::path finished = temp.root / "old-proxy-finished";
		UAM_ASSERT(uam::io::WriteTextFile(tail, R"({"method":"item/agentMessage/delta","params":{"itemId":"old-stop","delta":"Old provider tail."}})" "\n"));
		std::unique_ptr<uam::AcpSessionState> original = std::make_unique<uam::AcpSessionState>();
		original->chat_id = chat.id;
		original->running = true;
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		std::string error;
		UAM_ASSERT(service.StartStdioProcess(*original, temp.root, {"/bin/sh", "-c", "IFS= read -r line; cat \"$1\"; printf done > \"$2\"", "fixture", tail.string(), finished.string()}, &error));
		app.acp_sessions.push_back(std::move(original));
		UAM_ASSERT(!uam::StopAcpSession(app, chat.id));
		UAM_ASSERT_EQ(app.pending_acp_remote_stops.size(), std::size_t{1});
		app.acp_sessions.clear();
		std::unique_ptr<uam::AcpSessionState> replacement = std::make_unique<uam::AcpSessionState>();
		replacement->chat_id = chat.id;
		replacement->provider_id = chat.provider_id;
		replacement->protocol_kind = "codex-app-server";
		replacement->session_ready = true;
		replacement->processing = true;
		replacement->current_assistant_message_index = 0;
		app.acp_sessions.push_back(std::move(replacement));
		app.chats.front().remote_turn_reconnect_pending = true;
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (!fs::exists(finished) && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
		UAM_ASSERT(fs::exists(finished));
		if (shutdown) uam::FinalizePendingAcpRemoteStopsForExit(app);
		else
		{
			while (!app.pending_acp_remote_stops.empty() && std::chrono::steady_clock::now() < deadline)
				(void)uam::PollAllAcpSessions(app);
		}
		UAM_ASSERT(app.pending_acp_remote_stops.empty());
		UAM_ASSERT(app.acp_sessions.front()->session_ready);
		UAM_ASSERT_EQ(app.chats.front().messages.size(), chat.messages.size());
		UAM_ASSERT_EQ(app.chats.front().messages.front().content, assistant.content);
		UAM_ASSERT(app.acp_sessions.front()->stdout_buffer.empty());
		UAM_ASSERT(app.chats.front().remote_turn_reconnect_pending);
		UAM_ASSERT_EQ(app.acp_sessions.front()->stop_outcome, uam::platform::ProcessStopOutcome::Unknown);
	}
#endif
}

namespace
{
	void VerifyMacRemoteStopExitAfterMultipleDrainPolls(bool shutdown, int helper_exit_code)
	{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_CODEX_CLI
		TempDir temp("uam-stop-exit-retention");
		uam::AppState app;
		app.data_root = temp.root / "data";
		ChatSession chat = ChatDomainService().CreateNewChat("", uam::provider_ids::kCodexCli);
		chat.execution_host_id = "disposable-helper";
		chat.remote_turn_reconnect_pending = true;
		app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = chat.id;
		session->provider_id = chat.provider_id;
		session->protocol_kind = "codex-app-server";
		session->processing = true;
		session->running = true;
		uam::AcpSessionState* raw_session = session.get();
		const fs::path tail = temp.root / "shutdown.jsonl";
		const std::string line = R"({"method":"item/agentMessage/delta","params":{"itemId":"stop-tail","delta":"x"}})" "\n";
		std::string output;
		for (int index = 0; index < 1024; ++index) output += line;
		UAM_ASSERT(uam::io::WriteTextFile(tail, output));
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		struct PendingStopCleanup
		{
			uam::AppState& app;
			IPlatformProcessService& service;
			~PendingStopCleanup()
			{
				for (const std::unique_ptr<uam::PendingAcpRemoteStop>& stop : app.pending_acp_remote_stops)
					if (stop != nullptr) service.StopStdioProcess(*stop, true);
			}
		} cleanup{app, service};
		std::string error;
		UAM_ASSERT(service.StartStdioProcess(*session, temp.root,
		    {"/bin/sh", "-c", "IFS= read -r stop; cat \"$1\"; exit \"$2\"", "fixture", tail.string(), std::to_string(helper_exit_code)}, &error));
		app.acp_sessions.push_back(std::move(session));
		UAM_ASSERT(!uam::StopAcpSession(app, chat.id));
		UAM_ASSERT_EQ(app.pending_acp_remote_stops.size(), std::size_t{1});
		uam::PendingAcpRemoteStop& pending = *app.pending_acp_remote_stops.front();
		// Stage the large tail without reaping, so the runtime observes exit before its bounded line drain finishes.
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		siginfo_t exit_info{};
		std::array<char, 16384> buffer{};
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::ptrdiff_t read = service.ReadStdioProcessStdout(pending, buffer.data(), buffer.size());
			if (read > 0) raw_session->stdout_buffer.append(buffer.data(), static_cast<std::size_t>(read));
			UAM_ASSERT_EQ(waitid(P_PID, static_cast<id_t>(pending.child_pid), &exit_info, WEXITED | WNOHANG | WNOWAIT), 0);
			if (exit_info.si_pid == pending.child_pid && read <= 0) break;
			std::this_thread::yield();
		}
		UAM_ASSERT_EQ(exit_info.si_pid, pending.child_pid);
		UAM_ASSERT_EQ(exit_info.si_status, helper_exit_code);
		UAM_ASSERT_EQ(raw_session->stdout_buffer, output);
		(void)uam::PollAllAcpSessions(app);
		UAM_ASSERT_EQ(app.pending_acp_remote_stops.size(), std::size_t{1});
		UAM_ASSERT_EQ(pending.child_pid, pid_t{-1});
		UAM_ASSERT(raw_session->remote_stop_pending);
		UAM_ASSERT(raw_session->stdout_buffer.find('\n') != std::string::npos);
		if (shutdown) uam::FinalizePendingAcpRemoteStopsForExit(app);
		else
		{
			while (!app.pending_acp_remote_stops.empty() && std::chrono::steady_clock::now() < deadline)
				(void)uam::PollAllAcpSessions(app);
		}
		UAM_ASSERT(app.pending_acp_remote_stops.empty());
		UAM_ASSERT_EQ(app.chats.front().messages.size(), std::size_t{1});
		UAM_ASSERT_EQ(app.chats.front().messages.front().content, std::string(1024, 'x'));
		UAM_ASSERT(!raw_session->remote_stop_pending);
		UAM_ASSERT_EQ(raw_session->remote_stop_unconfirmed, helper_exit_code != 0);
		UAM_ASSERT_EQ(app.chats.front().remote_stop_cleanup_pending, helper_exit_code != 0);
		UAM_ASSERT_EQ(app.chats.front().remote_process_exists, helper_exit_code != 0);
		UAM_ASSERT_EQ(app.chats.front().remote_turn_reconnect_pending, helper_exit_code != 0);
		if (helper_exit_code == 0) UAM_ASSERT_EQ(raw_session->lifecycle_state, std::string("stopped"));
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(loaded.has_value());
		UAM_ASSERT_EQ(loaded->messages.front().content, std::string(1024, 'x'));
		UAM_ASSERT_EQ(loaded->remote_stop_cleanup_pending, helper_exit_code != 0);
#endif
	}
}

UAM_TEST(MacRemoteStopRetainsSuccessfulExitAcrossMultipleDrainPolls)
{
	VerifyMacRemoteStopExitAfterMultipleDrainPolls(false, 0);
}

namespace
{
	void VerifyPendingRemoteStopConfirmation(bool shutdown, int helper_exit_code, const std::string& diagnostic, bool confirmed, bool restart = false,
	    const std::string& expected_outcome = {})
	{
		TempDir temp("uam-stop-confirmation");
		uam::AppState app;
		app.data_root = temp.root / "data";
		ChatSession chat;
		chat.id = "stop-confirmation";
		chat.execution_host_id = "disposable-helper";
		chat.remote_turn_reconnect_pending = true;
		chat.messages.push_back({.role = MessageRole::User, .content = "Retry safely."});
		chat.messages.push_back({.role = MessageRole::Assistant, .content = ""});
		chat.provider_id = "gemini-cli";
		// Captured inert proxy ownership; no SSH alias or usable runner is configured.
		ExecutionHost fixture_host;
		fixture_host.id = chat.execution_host_id;
		fixture_host.transport = "ssh";
		fixture_host.platform = "linux";
		fixture_host.runner_status = "missing";
		fixture_host.runner_protocol_version = 3;
		app.settings.execution_hosts.push_back(fixture_host);
		chat.remote_process_exists = true;
		chat.remote_process_control_token = "private-r19-inert-proxy";
		app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = chat.id;
		session->provider_id = app.chats.front().provider_id;
		session->process_execution_host_id = app.chats.front().execution_host_id;
		session->session_id = app.chats.front().native_session_id;
		session->remote_output_delivery_token = app.chats.front().remote_process_control_token;
		session->remote_runner_protocol_version = 3;
		session->running = true;
		session->processing = true;
		session->queued_prompt = "Retry safely.";
		session->current_assistant_message_index = 1;
		session->turn_assistant_message_index = 1;
		uam::AcpSessionState* raw_session = session.get();
		const fs::path stderr_file = temp.root / "diagnostic.txt";
		UAM_ASSERT(uam::io::WriteTextFile(stderr_file, diagnostic));
#if defined(_WIN32)
		const std::vector<std::string> argv = {"cmd.exe", "/d", "/s", "/c", "set /p line= & type diagnostic.txt 1>&2 & exit /b " + std::to_string(helper_exit_code)};
#else
		const std::vector<std::string> argv = {"/bin/sh", "-c", "IFS= read -r line; cat \"$1\" >&2; exit \"$2\"", "fixture", stderr_file.string(), std::to_string(helper_exit_code)};
#endif
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		struct StopCleanup
		{
			uam::AppState& app;
			IPlatformProcessService& service;
			~StopCleanup()
			{
				for (const std::unique_ptr<uam::PendingAcpRemoteStop>& pending : app.pending_acp_remote_stops)
					if (pending != nullptr) service.StopStdioProcess(*pending, true);
			}
		} cleanup{app, service};
		std::string error;
		UAM_ASSERT(service.StartStdioProcess(*session, temp.root, argv, &error));
		raw_session->last_process_id = uam::acp_detail::AcpProcessHandleLabel(*raw_session);
		app.acp_sessions.push_back(std::move(session));
		UAM_ASSERT(!(restart ? uam::acp_detail::StopAcpProcessForRestart(app, *raw_session, app.chats.front()) : uam::StopAcpSession(app, chat.id)));
		UAM_ASSERT_EQ(app.pending_acp_remote_stops.size(), std::size_t{1});
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		int exit_code = -1;
		bool exited = false;
		while (!(exited = service.PollStdioProcessExited(*app.pending_acp_remote_stops.front(), &exit_code)) && std::chrono::steady_clock::now() < deadline)
			std::this_thread::yield();
		UAM_ASSERT(exited);
		UAM_ASSERT_EQ(exit_code, helper_exit_code);
		if (shutdown) uam::FinalizePendingAcpRemoteStopsForExit(app);
		else
		{
			while (!app.pending_acp_remote_stops.empty() && std::chrono::steady_clock::now() < deadline)
				(void)uam::PollAllAcpSessions(app);
		}
		UAM_ASSERT(app.pending_acp_remote_stops.empty());
		UAM_ASSERT(!raw_session->remote_stop_pending);
		UAM_ASSERT_EQ(raw_session->remote_stop_unconfirmed, !confirmed);
		UAM_ASSERT_EQ(app.chats.front().remote_stop_cleanup_pending, !confirmed);
		UAM_ASSERT_EQ(app.chats.front().remote_process_exists, !confirmed);
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT_EQ(saved->remote_stop_cleanup_pending, !confirmed);
		if (shutdown && confirmed && restart) UAM_ASSERT(saved->messages.back().interrupted);
		if (!expected_outcome.empty())
		{
			const auto logged = std::ranges::find(raw_session->diagnostics, std::string("unconfirmed"), &uam::AcpDiagnosticEntryState::reason);
			UAM_ASSERT(logged != raw_session->diagnostics.end());
			UAM_ASSERT_EQ(logged->event, std::string("remote_stop"));
			UAM_ASSERT_EQ(logged->detail, "outcome=" + expected_outcome);
		}
	}
}

// A stop that stays unconfirmed is retried every minute by a path that logs none of the helper's answer, so the
// reason was invisible. The log names it as a fixed word and never repeats the helper's own text.
UAM_TEST(PendingRemoteStopLogsWhyItStayedUnconfirmed)
{
	const std::string missing = "The remote process does not exist.\n";
	VerifyPendingRemoteStopConfirmation(false, 70, missing + std::string(uam::remote::kRemoteSessionProcessRunningLine) + "\n", false, false, "process_in_chat_folder");
	VerifyPendingRemoteStopConfirmation(false, 70, missing + std::string(uam::remote::kRemoteProcessUncheckedLine) + "\n", false, false, "host_not_checked");
	VerifyPendingRemoteStopConfirmation(false, 70, std::string(uam::remote::kRemoteHelperUnreachableLine) + "\n", false, false, "helper_unreachable");
	VerifyPendingRemoteStopConfirmation(false, 23, missing, false, false, "unexpected_exit_code");
	VerifyPendingRemoteStopConfirmation(false, 70, "ssh: connect to host private.example port 22\n", false, false, "other");
}

UAM_TEST(PendingRemoteStopConfirmsExactMissingDiagnosticsDuringPollAndShutdown)
{
	for (const bool shutdown : {false, true})
	{
		VerifyPendingRemoteStopConfirmation(shutdown, 0, "", true);
		for (const std::string& diagnostic : {"The remote process does not exist.\n", "The remote process is no longer available.\r\n", "The remote process has exited."})
			VerifyPendingRemoteStopConfirmation(shutdown, 70, diagnostic, true);
	}
}

UAM_TEST(PendingRemoteStopRejectsUncertainDiagnosticsDuringPollAndShutdown)
{
	for (const bool shutdown : {false, true})
	{
		for (const std::string& diagnostic : {"", "The remote process does not exist. Maybe.\n", "warning: The remote process does not exist.\n", "The remote process does not exist.\nRemote bridge connection failed.\n"})
			VerifyPendingRemoteStopConfirmation(shutdown, 70, diagnostic, false);
		VerifyPendingRemoteStopConfirmation(shutdown, 23, "The remote process does not exist.\n", false);
	}
}

UAM_TEST(ShutdownMissingRemoteProcessSettlesRestartAsInterrupted)
{
	VerifyPendingRemoteStopConfirmation(true, 70, "The remote process does not exist.\n", true, true);
}

UAM_TEST(MacPendingRemoteStopReadsMissingDiagnosticBeyondFirstStderrDrain)
{
#if defined(__APPLE__)
	for (const bool shutdown : {false, true})
		VerifyPendingRemoteStopConfirmation(shutdown, 70, std::string(20000, 'x') + "\nThe remote process does not exist.\n", true);
#endif
}

UAM_TEST(MacPendingRemoteStopRejectsFailureBeyondFirstStderrDrain)
{
#if defined(__APPLE__)
	const std::string missing = "The remote process does not exist.\n";
	// Put a misleading diagnostic exactly at the bounded drain boundary.
	const std::string diagnostic = std::string(16384 - missing.size() - 1, 'x') + "\n" + missing + std::string(10000, 'y') + "\nRemote bridge connection failed.\n";
	for (const bool shutdown : {false, true})
		VerifyPendingRemoteStopConfirmation(shutdown, 70, diagnostic, false);
#endif
}

UAM_TEST(MacShutdownRetainsSuccessfulExitAfterAPendingStopDrainPoll)
{
	VerifyMacRemoteStopExitAfterMultipleDrainPolls(true, 0);
}

UAM_TEST(MacRemoteStopPreservesFailureAcrossDrainPollsAndShutdown)
{
	VerifyMacRemoteStopExitAfterMultipleDrainPolls(false, 23);
	VerifyMacRemoteStopExitAfterMultipleDrainPolls(true, 23);
}

UAM_TEST(MacStdioExitStatusFollowsOwnershipUntilHandlesCloseOrProcessRestarts)
{
#if defined(__APPLE__)
	TempDir temp("uam-stdio-exit-retention");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields process;
	struct ProcessCleanup
	{
		IPlatformProcessService& service;
		uam::platform::StdioProcessPlatformFields& process;
		~ProcessCleanup() { service.StopStdioProcess(process, true); }
	} cleanup{service, process};
	std::string error;
	for (const int expected : {23, 0, 128 + SIGTERM})
	{
		const std::string command = expected == 128 + SIGTERM ? "kill -TERM $$" : "exit " + std::to_string(expected);
		UAM_ASSERT(service.StartStdioProcess(process, temp.root, {"/bin/sh", "-c", command}, &error));
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		bool exited = false;
		while (!(exited = service.PollStdioProcessExited(process)) && std::chrono::steady_clock::now() < deadline)
			std::this_thread::yield();
		UAM_ASSERT(exited);
		int exit_code = -1;
		UAM_ASSERT(service.PollStdioProcessExited(process, &exit_code));
		UAM_ASSERT_EQ(exit_code, expected);
		uam::platform::StdioProcessPlatformFields transferred;
		ProcessCleanup transferred_cleanup{service, transferred};
		uam::TransferStdioProcessFields(process, transferred);
		UAM_ASSERT(service.PollStdioProcessExited(transferred, &exit_code));
		UAM_ASSERT_EQ(exit_code, expected);
		UAM_ASSERT(service.PollStdioProcessExited(process, &exit_code));
		UAM_ASSERT_EQ(exit_code, -1);
		service.CloseStdioProcessHandles(transferred);
		UAM_ASSERT(service.PollStdioProcessExited(transferred, &exit_code));
		UAM_ASSERT_EQ(exit_code, -1);
	}
	UAM_ASSERT(service.StartStdioProcess(process, temp.root, {"/bin/sh", "-c", "cat >/dev/null; exit 0"}, &error));
	service.TerminateStdioProcess(process, true);
	int exit_code = -1;
	UAM_ASSERT(service.PollStdioProcessExited(process, &exit_code));
	UAM_ASSERT_EQ(exit_code, 128 + SIGKILL);
	// Reusing a reaped owner must not retain the preceding forced exit.
	service.CloseStdioProcessHandles(process);
	UAM_ASSERT(service.StartStdioProcess(process, temp.root, {"/bin/sh", "-c", "exit 0"}, &error));
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	bool exited = false;
	while (!(exited = service.PollStdioProcessExited(process, &exit_code)) && std::chrono::steady_clock::now() < deadline)
		std::this_thread::yield();
	UAM_ASSERT(exited);
	UAM_ASSERT_EQ(exit_code, 0);
#endif
}


UAM_TEST(RemoteWorkspaceFilePreviewRequiresScopedPathsAndAdvertisesItsCapability)
{
	TempDir temp("uam-remote-file-preview");
	uam::remote::RunnerState state;
	const fs::path workspace = temp.root / "workspace";
	fs::create_directory(workspace);
	UAM_ASSERT(uam::io::WriteTextFile(workspace / "file.txt", "remote source"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "outside.txt", "outside"));
	const nlohmann::json hello = uam::remote::HandleRunnerRequest({{"id", "hello"}, {"type", "hello"},
	    {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "file-preview"}}, "4.11.0", &state);
	UAM_ASSERT(hello["capabilities"].value("workspaceFileRead", false));
	const std::function<nlohmann::json(const std::string&)> read = [&state, &workspace](const std::string& path)
	{
		return uam::remote::HandleRunnerRequest({{"id", "preview"}, {"type", "workspace.file.read"},
		    {"workspace", uam::paths::Utf8PathString(workspace)}, {"path", path}}, "4.11.0", &state);
	};
	const nlohmann::json source = read("file.txt")["result"];
	std::string decoded;
	UAM_ASSERT(uam::base64::Decode(source.value("dataBase64", ""), decoded));
	UAM_ASSERT_EQ(decoded, "remote source");
	UAM_ASSERT(!read("../outside.txt").value("ok", true));
	UAM_ASSERT(!read("missing.txt").value("ok", true));
	UAM_ASSERT(!uam::remote::HandleRunnerRequest({{"id", "bad"}, {"type", "workspace.file.read"},
	    {"workspace", 5}, {"path", "file.txt"}}, "4.11.0", &state).value("ok", true));
}

UAM_TEST(RemoteWorkspaceFilePreviewChunksFitFramesAndRejectChangedSnapshots)
{
	TempDir temp("uam-remote-file-preview-chunks");
	uam::remote::RunnerState state;
	const std::string content(1024 * 1024, '\t');
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "large.txt", content));
	const nlohmann::json request = {{"id", "chunk"}, {"type", "workspace.file.read"},
	    {"workspace", uam::paths::Utf8PathString(temp.root)}, {"path", "large.txt"}};
	const nlohmann::json first = state.HandleProcessRequest(request);
	UAM_ASSERT(first.value("ok", false));
	UAM_ASSERT(first.dump().size() < uam::remote::kMaxRunnerFrameBytes);
	std::string decoded;
	UAM_ASSERT(uam::base64::Decode(first["result"].value("dataBase64", ""), decoded));
	UAM_ASSERT_EQ(decoded.size(), std::size_t{512 * 1024});
	nlohmann::json next = request;
	next["offset"] = decoded.size();
	next["fingerprint"] = first["result"]["fingerprint"];
	const nlohmann::json second = state.HandleProcessRequest(next);
	UAM_ASSERT(second.value("ok", false));
	UAM_ASSERT(second.dump().size() < uam::remote::kMaxRunnerFrameBytes);
	UAM_ASSERT(uam::base64::Decode(second["result"].value("dataBase64", ""), decoded));
	UAM_ASSERT_EQ(decoded, content.substr(512 * 1024));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "large.txt", std::string(1024 * 1024, 'x')));
	UAM_ASSERT(!state.HandleProcessRequest(next).value("ok", true));
	next.erase("fingerprint");
	next["offset"] = -1;
	UAM_ASSERT(!state.HandleProcessRequest(next).value("ok", true));
}

UAM_TEST(RemoteWorkspaceFilePreviewClientReassemblesLargeUnicodeSources)
{
	TempDir temp("uam-file-preview-client");
	ScopedEnvVar data_root("UAM_DATA_DIR", (temp.root / "data").string());
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() /
#if defined(_WIN32)
	    "uam-runner.exe";
#else
	    "uam-runner";
#endif
	uam::remote::RunnerClient client(service, {uam::paths::Utf8PathString(runner), "bridge-direct"});
	std::string content(1024 * 1024, '\t');
	content.replace(512 * 1024 - 1, 3, "\xe2\x82\xac");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "source.txt", content));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "empty.txt", ""));
	std::string error;
	nlohmann::json file;
	UAM_ASSERT(client.ReadWorkspaceFile(uam::paths::Utf8PathString(temp.root), "source.txt", file, &error));
	UAM_ASSERT_EQ(file.value("text", ""), content);
	UAM_ASSERT_EQ(file.value("path", ""), "source.txt");
	UAM_ASSERT(client.ReadWorkspaceFile(uam::paths::Utf8PathString(temp.root), "empty.txt", file, &error));
	UAM_ASSERT_EQ(file.value("text", "nonempty"), "");
	UAM_ASSERT(!client.ReadWorkspaceFile(uam::paths::Utf8PathString(temp.root), "missing.txt", file, &error));
	UAM_ASSERT(file.is_null());
	UAM_ASSERT(!error.empty());
}

UAM_TEST(RemoteRunnerCentralConfigurationAcceptsTrailingWorkspaceSeparatorsAndRejectsOtherWorkspaces)
{
	TempDir temp("uam-runner-central-workspace");
	const fs::path workspace = temp.root / "workspace";
	const nlohmann::json manifest = {{"format", 1}, {"mcpOnly", true}, {"files", nlohmann::json::object()}};
	const fs::path configuration = workspace / ".UAM" / "provider-setup" / uam::provider_setup::Digest(manifest.dump());
	fs::create_directories(configuration);
	UAM_ASSERT(uam::io::WriteTextFile(configuration / "owner.json", manifest.dump()));
	const std::string executable = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string();
	const std::string cwd = uam::paths::Utf8PathString(workspace);
	for (const std::string& spelling : {cwd, cwd + std::string(1, fs::path::preferred_separator), cwd + "/./"})
	{
		uam::remote::RunnerState state;
		nlohmann::json start = {{"id", "start"}, {"type", "process.start"}, {"sessionId", "central-path"},
		    {"controlToken", kProcessControlToken}, {"cwd", spelling},
		    {"argv", nlohmann::json::array({executable, "--uam-test-empty-arguments"})},
		    {"configurationDirectory", uam::paths::Utf8PathString(configuration)}, {"configurationProvider", "opencode-cli"}};
		const nlohmann::json started = state.HandleProcessRequest(start);
		UAM_ASSERT(started.value("ok", false));
	}
	for (const fs::path& outside : {temp.root / ".UAM" / "provider-setup" / "fixture",
	    workspace / ".UAM" / "wrong-directory" / "fixture", workspace / "other" / ".UAM" / "provider-setup" / "fixture"})
	{
		uam::remote::RunnerState state;
		const nlohmann::json rejected = state.HandleProcessRequest({{"id", "outside"}, {"type", "process.start"},
		    {"sessionId", "central-path"}, {"controlToken", kProcessControlToken}, {"cwd", cwd + "/"},
		    {"argv", nlohmann::json::array({executable, "--uam-test-empty-arguments"})},
		    {"configurationDirectory", uam::paths::Utf8PathString(outside)}, {"configurationProvider", "opencode-cli"}});
		UAM_ASSERT(!rejected.value("ok", true));
		UAM_ASSERT_EQ(rejected["error"].value("message", ""), "Central resource folder does not belong to this workspace.");
	}
}

UAM_TEST(RemoteRunnerPreservesEmptyOptionValuesButRejectsAnEmptyExecutable)
{
	TempDir temp("uam-runner-empty-argv");
	uam::remote::RunnerState state;
	const std::string executable = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath().string();
	nlohmann::json start = {{"id", "start-empty"}, {"type", "process.start"}, {"sessionId", "empty-option-values"},
	                        {"controlToken", kProcessControlToken}, {"cwd", temp.root.string()},
	                        {"argv", nlohmann::json::array({executable, "--uam-test-empty-arguments", "--tools", "", "--setting-sources", "", "after"})}};
	for (const std::string invalid : {std::string{}, std::string("bad\0executable", 14), std::string(32769, 'x')})
	{
		nlohmann::json malformed = start;
		malformed["argv"][0] = invalid;
		UAM_ASSERT(!uam::remote::HandleRunnerRequest(malformed, "test-version", &state).value("ok", true));
	}
	nlohmann::json nul_argument = start;
	nul_argument["argv"][3] = std::string("bad\0argument", 12);
	UAM_ASSERT(!uam::remote::HandleRunnerRequest(nul_argument, "test-version", &state).value("ok", true));
	const nlohmann::json started = uam::remote::HandleRunnerRequest(start, "test-version", &state);
	UAM_ASSERT(started.value("ok", false));
	std::string output;
	bool exited = false;
	for (int attempt = 0; attempt < 300 && !exited; ++attempt)
	{
		const nlohmann::json polled = uam::remote::HandleRunnerRequest(
		    {{"id", "poll-empty"}, {"type", "process.poll"}, {"sessionId", "empty-option-values"}, {"controlToken", kProcessControlToken}}, "test-version", &state);
		UAM_ASSERT(polled.value("ok", false));
		std::string chunk;
		UAM_ASSERT(uam::base64::Decode(polled["result"].value("stdoutBase64", ""), chunk));
		output += chunk;
		exited = !polled["result"].value("running", true);
		if (!exited) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		else UAM_ASSERT_EQ(polled["result"].value("exitCode", -1), 0);
	}
	UAM_ASSERT(exited);
	UAM_ASSERT_EQ(nlohmann::json::parse(output), nlohmann::json::array({"--tools", "", "--setting-sources", "", "after"}));
	UAM_ASSERT(uam::remote::HandleRunnerRequest(
	    {{"id", "remove-empty"}, {"type", "process.remove"}, {"sessionId", "empty-option-values"}, {"controlToken", kProcessControlToken}}, "test-version", &state).value("ok", false));
}

UAM_TEST(RemoteUsageAccountingRunnerClientReassemblesDurableFactsInsideBoundedFrames)
{
	TempDir temp("uam-remote-usage-accounting");
	ScopedEnvVar home("HOME", temp.root.string());
	ScopedEnvVar user_profile("USERPROFILE", temp.root.string());
	ScopedEnvVar codex_home("CODEX_HOME", (temp.root / "codex").string());
	ScopedEnvVar claude_home("CLAUDE_CONFIG_DIR", (temp.root / "claude").string());
	ScopedEnvVar gemini_home("GEMINI_CLI_HOME", temp.root.string());
	ScopedEnvVar copilot_home("COPILOT_HOME", (temp.root / "copilot").string());
	ScopedEnvVar xdg_data("XDG_DATA_HOME", (temp.root / "xdg").string());
	ScopedEnvVar antigravity_home("ANTIGRAVITY_DATA_DIR", (temp.root / "antigravity").string());
	ScopedEnvVar opencode_db("OPENCODE_DB", (temp.root / "missing.db").string());
	uam::usage::Store store(temp.root / ".uam" / "runner-usage");
	std::vector<uam::usage::Record> records;
	for (int index = 0; index < 100; ++index)
	{
		uam::usage::Record record;
		record.provider_id = uam::provider_ids::kClaudeCli; record.model_id = "claude-sonnet";
		record.session_id = std::string(8000, 's'); record.dedupe_key = std::string(8000, 'r') + std::to_string(index);
		record.timestamp_ms = uam::time::SystemEpochMillisecondsNow() - 3000;
		record.tokens.input = 12; record.tokens.output = 3;
		records.push_back(std::move(record));
	}
	uam::usage::Record old_native;
	old_native.provider_id = uam::provider_ids::kCodexCli; old_native.model_id = "test-model";
	old_native.session_id = "old-session"; old_native.dedupe_key = "old-native-receipt";
	old_native.timestamp_ms = uam::time::SystemEpochMillisecondsNow() - 180LL * 86400000;
	old_native.tokens.input = 8;
	records.push_back(old_native);
	for (int index = 0; index < 4; ++index)
	{
		uam::usage::AntigravityUsageCandidate candidate;
		candidate.record.provider_id = uam::provider_ids::kAntigravityCli; candidate.record.model_id = "gemini-3-pro"; candidate.record.session_id = "session"; candidate.record.tokens.input = 4;
		candidate.location_id = nlohmann::json::array({"antigravity","session","step",index/2,0}).dump();
		candidate.aliases = {nlohmann::json::array({12,index<2 ? "old-request" : "future-request"}).dump()};
		candidate.timestamp_quality = index%2 ? 0 : 2;
		const std::int64_t now = uam::time::SystemEpochMillisecondsNow();
		candidate.record.timestamp_ms = index%2 ? now-3000 : index==0 ? now-100*86400000LL : now+86400000;
		const std::optional<uam::usage::Record> record = uam::usage::EncodeAntigravityAccountingRecord(candidate); UAM_ASSERT(record); records.push_back(*record);
	}
	std::vector<uam::usage::SourceRecord> references;
	for (std::size_t index = 0; index < records.size(); ++index) references.push_back({&records[index], "fixture", index});
	std::string error;
	UAM_ASSERT(store.Import(references, error));
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() /
#if defined(_WIN32)
	    "uam-runner.exe";
#else
	    "uam-runner";
#endif
	uam::remote::RunnerClient client(service, {uam::paths::Utf8PathString(runner), "bridge-direct"});
	nlohmann::json snapshot;
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	do
	{
		UAM_ASSERT(client.ReadUsageAccounting(snapshot, &error));
		if (snapshot.contains("facts")) break;
		UAM_ASSERT(snapshot.value("pending", false));
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	} while (std::chrono::steady_clock::now() < deadline);
	UAM_ASSERT(snapshot.contains("facts"));
	UAM_ASSERT_EQ(snapshot["facts"].size(), std::size_t{105});
	UAM_ASSERT_EQ(snapshot["version"], nlohmann::json(2));
	UAM_ASSERT_EQ(snapshot["range"], nlohmann::json("all-recorded"));
	UAM_ASSERT(snapshot.dump().size() > 1024 * 1024);
	std::vector<uam::usage::AccountingRecord> transferred;
	for (const nlohmann::json& row : snapshot["facts"]) { const std::optional<uam::usage::AccountingRecord> record = uam::usage::DecodeAccountingRecord(row); UAM_ASSERT(record); transferred.push_back(*record); }
	std::vector<const uam::usage::Record*> accounting;
	for (const uam::usage::AccountingRecord& record : transferred) accounting.push_back(&record.record);
	const std::int64_t as_of = snapshot["asOfMs"].get<std::int64_t>();
	const std::optional<uam::usage::Ledger> ledger = uam::usage::Ledger::Create(accounting,as_of); UAM_ASSERT(ledger);
	UAM_ASSERT_EQ(ledger->Query(ledger->WindowStart(7),as_of)->total.tokens.Total(),1500LL);
	const std::optional<uam::usage::Ledger> lifetime = uam::usage::Ledger::Create(accounting, as_of, uam::usage::LedgerRange::AllRecorded);
	UAM_ASSERT(lifetime);
	UAM_ASSERT_EQ(lifetime->Query(0, as_of)->total.tokens.Total(), 1512LL);
	UAM_ASSERT(uam::usage::DecodeAccountingRecord(snapshot["facts"][0]));
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	std::stop_source cancellation; cancellation.request_stop();
	UAM_ASSERT(!client.ReadUsageAccounting(snapshot, &error, cancellation.get_token()));
	UAM_ASSERT(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
}

UAM_TEST(RemoteUsageAccountingRequestRejectsInvalidOffsetsAndSnapshotFingerprints)
{
	TempDir temp("uam-usage-runner-validation");
	const std::shared_ptr<uam::usage::Collector> collector = std::make_shared<uam::usage::Collector>(temp.root, std::vector<uam::usage::HistorySource>{}, uam::usage::RateFetcher{}, true);
	uam::remote::RunnerState state(1024 * 1024, collector);
	const nlohmann::json hello = uam::remote::HandleRunnerRequest({{"id", "hello"}, {"type", "hello"}, {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "usage"}}, "test", &state);
	UAM_ASSERT(hello["capabilities"].value("usageAccounting", false));
	for (const nlohmann::json& value : {nlohmann::json(-1), nlohmann::json("0"), nlohmann::json(64 * 1024 * 1024 + 1)})
		UAM_ASSERT(!state.HandleProcessRequest({{"id", "offset"}, {"type", "usage.accounting"}, {"offset", value}}).value("ok", true));
	UAM_ASSERT(!state.HandleProcessRequest({{"id", "snapshot"}, {"type", "usage.accounting"}, {"fingerprint", 42}}).value("ok", true));
}

UAM_TEST(RemoteUsageClientValidatesLifetimeScopeAndKeepsLegacyRollingReceipts)
{
	TempDir temp("uam-usage-client-scopes");
	ScopedEnvVar log_env("UAM_TEST_CREATE_LOG", (temp.root / "requests.jsonl").string());
	ScopedEnvVar mode_env("UAM_TEST_CREATE_MODE", "usage-snapshot");
	uam::usage::Record record;
	record.provider_id = uam::provider_ids::kCodexCli; record.model_id = "test-model";
	record.dedupe_key = "old-native"; record.timestamp_ms = uam::time::SystemEpochMillisecondsNow() - 180LL * 86400000; record.tokens.input = 8;
	const std::string identity = nlohmann::json::array({"native", record.provider_id, record.dedupe_key}).dump();
	const nlohmann::json valid{{"version", 2}, {"range", "all-recorded"}, {"asOfMs", uam::time::SystemEpochMillisecondsNow()}, {"metadata", uam::usage::EmptyHistoryMetadata()},
	    {"facts", nlohmann::json::array({uam::usage::EncodeAccountingRecord({identity, record})})}};
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	for (const int scenario : {0, 1, 2, 3, 4, 5, 6})
	{
		nlohmann::json wire = valid;
		if (scenario == 1) wire.erase("range");
		if (scenario == 2) wire["range"] = "rolling";
		if (scenario == 3) wire["version"] = 1;
		if (scenario == 4) { wire["version"] = 1; wire.erase("range"); }
		if (scenario == 5)
		{
			wire["version"] = 1; wire.erase("range");
			wire["facts"][0][1] = uam::time::SystemEpochMillisecondsNow() - 3000;
		}
		if (scenario == 6) wire["facts"].push_back(wire["facts"][0]);
		ScopedEnvVar snapshot_env("UAM_TEST_USAGE_SNAPSHOT", wire.dump());
		uam::remote::RunnerClient client(service, {service.ResolveCurrentExecutablePath().string(), "--uam-test-remote-opencode-create"});
		nlohmann::json result;
		std::string error;
		const bool accepted = client.ReadUsageAccounting(result, &error);
		UAM_ASSERT_EQ(accepted, scenario == 0 || scenario == 5);
		if (accepted) { UAM_ASSERT_EQ(result, wire); UAM_ASSERT(error.empty()); }
		else { UAM_ASSERT(!error.empty()); UAM_ASSERT(!result.contains("facts")); }
	}
}

UAM_TEST(RemoteUsageAccountingStreamsBeyondDocumentLimitAndCancellationPreservesCache)
{
	TempDir temp("uam-remote-usage-streamed");
	ScopedEnvVar home("HOME", temp.root.string()), user_profile("USERPROFILE", temp.root.string());
	ScopedEnvVar codex_home("CODEX_HOME", (temp.root / "codex").string()), claude_home("CLAUDE_CONFIG_DIR", (temp.root / "claude").string());
	ScopedEnvVar gemini_home("GEMINI_CLI_HOME", temp.root.string()), copilot_home("COPILOT_HOME", (temp.root / "copilot").string());
	ScopedEnvVar xdg_data("XDG_DATA_HOME", (temp.root / "xdg").string()), antigravity_home("ANTIGRAVITY_DATA_DIR", (temp.root / "antigravity").string()), opencode_db("OPENCODE_DB", (temp.root / "missing.db").string());
	uam::usage::Store store(temp.root / ".uam" / "runner-usage"); std::string error;
	for (int batch_index = 0; batch_index < 3; ++batch_index)
	{
		std::vector<uam::usage::Record> records;
		for (int index = 0; index < 1500; ++index)
		{
			uam::usage::Record record; record.provider_id = "codex-cli"; record.model_id = "old-model"; record.session_id = std::string(8000, 's'); record.dedupe_key = std::string(8000, 'r') + std::to_string(batch_index * 1500 + index);
			record.timestamp_ms = uam::time::SystemEpochMillisecondsNow() - 180LL * 86400000; record.tokens.input = 2; records.push_back(std::move(record));
		}
		std::vector<uam::usage::SourceRecord> references; for (const uam::usage::Record& record : records) references.push_back({&record, "fixture", 0}); UAM_ASSERT(store.Import(references, error));
	}
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() /
#if defined(_WIN32)
	    "uam-runner.exe";
#else
	    "uam-runner";
#endif
	uam::remote::RunnerClient client(service, {uam::paths::Utf8PathString(runner), "bridge-direct"});
	const fs::path destination = temp.root / "download" / "receipts.jsonl"; nlohmann::json progress;
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	do
	{
		UAM_ASSERT(client.ReadUsageAccountingFile(destination, progress, &error));
		if (!progress.is_object()) break;
		UAM_ASSERT(progress.value("pending", false)); UAM_ASSERT(progress.value("collectionError", "").empty()); std::this_thread::sleep_for(std::chrono::milliseconds(5));
	} while (std::chrono::steady_clock::now() < deadline);
	UAM_ASSERT(!progress.is_object()); UAM_ASSERT(fs::file_size(destination) > 64 * 1024 * 1024);
	const std::shared_ptr<const uam::usage::ReceiptSnapshot> snapshot = uam::usage::ReadReceiptSnapshot(destination, error); UAM_ASSERT(snapshot); UAM_ASSERT(snapshot->lifetime);
	std::size_t count = 0; std::int64_t tokens = 0;
	UAM_ASSERT(snapshot->Visit([&](const uam::usage::AccountingRecord& entry) { ++count; tokens += entry.record.tokens.input; UAM_ASSERT(entry.record.timestamp_ms < snapshot->as_of - 90LL * 86400000); return true; }, error));
	UAM_ASSERT_EQ(count, std::size_t{4500}); UAM_ASSERT_EQ(tokens, 9000LL);
	std::stop_source cancellation; cancellation.request_stop(); UAM_ASSERT(!client.ReadUsageAccountingFile(destination, progress, &error, cancellation.get_token()));
	UAM_ASSERT_EQ(uam::usage::ReadReceiptSnapshot(destination, error)->fingerprint, snapshot->fingerprint);
	for (const fs::directory_entry& entry : fs::directory_iterator(destination.parent_path())) UAM_ASSERT(entry.path().filename().string().find(".download-") == std::string::npos);
}

#if defined(__APPLE__) || defined(__linux__)
namespace
{
	struct RemoteAdmissionFixture
	{
		struct RunnerOwner
		{
			uam::platform::StdioProcessPlatformFields process;
			~RunnerOwner()
			{
				IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
				service.StopStdioProcess(process, true);
				service.CloseStdioProcessHandles(process);
			}
		};
		TempDir temp{"uam-remote-admission"};
		RunnerOwner runner_service;
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;
		fs::path runner;
		fs::path socket;
		fs::path input_log;
		std::string version;
		const std::string token = "private-admission-authority";

		explicit RemoteAdmissionFixture(const std::string& helper_preamble = {})
		{
			IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
			runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
			socket = temp.root / "runner.sock";
			input_log = temp.root / "provider-input.jsonl";
			const fs::path helper_started = temp.root / "helper-started";
			version = std::string(uam::constants::kAppVersion).substr(1);
			std::string error;
			UAM_ASSERT(service.StartStdioProcess(runner_service.process, temp.root,
			    {runner.string(), "serve", "--socket", socket.string()}, &error));
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!fs::exists(socket) && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			if (!fs::exists(socket))
			{
				std::array<char, 8192> bytes{};
				const std::ptrdiff_t error_bytes = service.ReadStdioProcessStderr(runner_service.process, bytes.data(), bytes.size(), &error);
				const std::string child_error = error_bytes > 0 ? std::string(bytes.data(), static_cast<std::size_t>(error_bytes)) : "";
				const std::ptrdiff_t output_bytes = service.ReadStdioProcessStdout(runner_service.process, bytes.data(), bytes.size(), &error);
				const std::string child_output = output_bytes > 0 ? std::string(bytes.data(), static_cast<std::size_t>(output_bytes)) : "";
				int exit_code = -1;
				const bool exited = service.PollStdioProcessExited(runner_service.process, &exit_code);
				std::cerr << "[private-runner-setup] runner=" << runner.string() << " socket=" << socket.string()
				          << " socket_bytes=" << socket.string().size() << " exited=" << exited << " exit=" << exit_code
				          << " stderr=" << child_error << " stdout=" << child_output << '\n';
			}
			UAM_ASSERT(fs::exists(socket));
			const fs::path fake_ssh = temp.root / "ssh";
			UAM_ASSERT(uam::io::WriteTextFile(fake_ssh,
			    "#!/bin/sh\nexec \"$UAM_TEST_RUNNER\" bridge --socket \"$UAM_TEST_SOCKET\"\n"));
			fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);

			app.data_root = temp.root / "data";
			app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
			ChatSession chat;
			chat.id = "private-remote-admission";
			chat.provider_id = "gemini-cli";
			chat.execution_host_id = "private-host";
			chat.workspace_directory = temp.root.string();
			chat.native_session_id = "private-native-session";
			chat.memory_enabled = false; chat.memory_level = "off";
			chat.messages.push_back({.role = MessageRole::User, .content = "Previously saved remote history"});
			ExecutionHost host;
			host.id = chat.execution_host_id;
			host.transport = "ssh";
			host.ssh_alias = "private-test-host";
			host.platform = "linux";
			host.runner_status = "ready";
			host.runner_version = version;
			host.runner_protocol_version = 3;
			UAM_ASSERT(uam::remote::CanAttemptRunnerConnection(host));
			app.settings.execution_hosts.push_back(host);
			app.chats.push_back(std::move(chat));
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
			std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
			owned->chat_id = app.chats.front().id;
			owned->provider_id = app.chats.front().provider_id;
			owned->session_id = app.chats.front().native_session_id;
			owned->process_execution_host_id = host.id;
			owned->current_mode_id = "default";
			owned->remote_runner_protocol_version = 3;
			owned->remote_output_delivery_token = token;
			session = owned.get();
			app.acp_sessions.push_back(std::move(owned));
			const std::string inherited_path = uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
			const std::string spec = uam::remote::BuildProcessProxySpec("acp-" + app.chats.front().id,
			    temp.root, {"/bin/sh", "-c", ": > \"$UAM_TEST_HELPER_STARTED\"; " + helper_preamble + "while IFS= read -r line; do printf '%s\\n' \"$line\" >> \"$UAM_TEST_INPUT_LOG\"; done"},
			    {{"UAM_TEST_INPUT_LOG", input_log.string()}, {"UAM_TEST_HELPER_STARTED", helper_started.string()}}, false, token);
			UAM_ASSERT(service.StartStdioProcess(*session, temp.root,
			    {runner.string(), "proxy", "--alias", host.ssh_alias, "--platform", "linux", "--version", version}, &error,
			    {{uam::remote::kRemoteProcessSpecEnvironment, spec}, {"PATH", temp.root.string() + ":" + inherited_path},
			     {"UAM_TEST_RUNNER", runner.string()}, {"UAM_TEST_SOCKET", socket.string()}}));
			session->running = true;
			session->session_ready = true;
			// The proxy has to start a bridge and send its start request before the helper owns the process, which takes
			// seconds on a busy machine. A test that detaches and discards the proxy sooner would kill it before the process
			// existed. Its later stop could then never settle, because this fixture's fake ssh cannot answer the process-table check (#875).
			const std::chrono::steady_clock::time_point started_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (!fs::exists(helper_started) && std::chrono::steady_clock::now() < started_deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			if (!fs::exists(helper_started))
			{
				std::array<char, 8192> bytes{};
				const std::ptrdiff_t error_bytes = service.ReadStdioProcessStderr(*session, bytes.data(), bytes.size(), &error);
				std::cerr << "[private-runner-setup] helper process not started; proxy stderr=" << (error_bytes > 0 ? std::string(bytes.data(), static_cast<std::size_t>(error_bytes)) : "") << '\n';
			}
			UAM_ASSERT(fs::exists(helper_started));
		}
		~RemoteAdmissionFixture()
		{
			if (session == nullptr) return;
			IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
			std::string error;
			(void)service.WriteToStdioProcess(*session, uam::remote::kRemoteStopControlLine.data(),
			    uam::remote::kRemoteStopControlLine.size(), &error);
			int code = -1;
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!service.PollStdioProcessExited(*session, &code) && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			service.StopStdioProcess(*session, true);
			service.CloseStdioProcessHandles(*session);
		}
		void RestartProxyAttached()
		{
			IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
			service.CloseStdioProcessInput(*session);
			int code = -1;
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!service.PollStdioProcessExited(*session, &code) && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			service.StopStdioProcess(*session, true);
			service.CloseStdioProcessHandles(*session);
			const std::string inherited_path = uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
			const std::string spec = uam::remote::BuildProcessProxySpec("acp-" + app.chats.front().id, temp.root, {"/bin/sh"}, {}, true, token);
			std::string error;
			UAM_ASSERT(service.StartStdioProcess(*session, temp.root,
			    {runner.string(), "proxy", "--alias", "private-test-host", "--platform", "linux", "--version", version}, &error,
			    {{uam::remote::kRemoteProcessSpecEnvironment, spec}, {"PATH", temp.root.string() + ":" + inherited_path},
			     {"UAM_TEST_RUNNER", runner.string()}, {"UAM_TEST_SOCKET", socket.string()}}));
			session->running = session->session_ready = true;
		}
		void AwaitDeliveryReceipt(const std::string& id)
		{
			std::string output, error;
			std::array<char, 4096> bytes{};
			const std::string expected = std::string(uam::remote::kRemoteInputReceiptPrefix) + token + " " + id;
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (output.find(expected) == std::string::npos && std::chrono::steady_clock::now() < deadline)
			{
				const std::ptrdiff_t count = PlatformServicesFactory::Instance().process_service.ReadStdioProcessStdout(*session, bytes.data(), bytes.size(), &error);
				if (count > 0) output.append(bytes.data(), static_cast<std::size_t>(count));
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			UAM_ASSERT(output.find(expected) != std::string::npos);
		}
		void AwaitSave()
		{
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!app.pending_chat_save_at_by_chat_id.empty() && std::chrono::steady_clock::now() < deadline)
			{
				uam::FlushPendingChatSaves(app);
				std::this_thread::yield();
			}
			UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
		}
		void AwaitInput()
		{
			const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while ((!fs::exists(input_log) || ReadFile(input_log).empty()) && std::chrono::steady_clock::now() < deadline)
			{
				uam::FlushPendingChatSaves(app);
				(void)uam::acp_detail::SendQueuedPromptIfReady(app, *session, app.chats.front());
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			UAM_ASSERT(fs::exists(input_log) && !ReadFile(input_log).empty());
		}
	};
}
#endif

// The injected fixture runs in-process on every platform, so the receipt-failure regression below also runs on Windows.
namespace
{
	struct InjectedRemoteAdmissionFixture
	{
		TempDir temp{"uam-injected-remote-admission"};
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;
		InjectedAcpInput input;
		const std::string token = "private-injected-authority";
		InjectedRemoteAdmissionFixture()
		{
			app.data_root = temp.root / "data";
			app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
			ChatSession chat;
			chat.id = "injected-remote-admission";
			chat.provider_id = "gemini-cli";
			chat.execution_host_id = "injected-host";
			chat.workspace_directory = temp.root.string();
			chat.native_session_id = "private-native-session";
			chat.remote_process_exists = true;
			chat.remote_process_control_token = token;
			chat.memory_enabled = false; chat.memory_level = "off";
			chat.messages.push_back({.role = MessageRole::User, .content = "Previously saved remote history"});
			ExecutionHost host;
			host.id = chat.execution_host_id;
			host.transport = "ssh";
			host.ssh_alias = "never-connected.invalid";
			host.platform = "linux";
			host.runner_status = "ready";
			host.runner_version = std::string(uam::constants::kAppVersion).substr(1);
			host.runner_protocol_version = 3;
			app.settings.execution_hosts.push_back(host);
			app.chats.push_back(std::move(chat));
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
			auto owned = std::make_unique<uam::AcpSessionState>();
			owned->chat_id = app.chats.front().id;
			owned->provider_id = app.chats.front().provider_id;
			owned->session_id = app.chats.front().native_session_id;
			owned->process_execution_host_id = host.id;
			owned->current_mode_id = "default";
			// This represents an owned launch with known Default options, not an unknown reattachment.
			owned->launch_model_options_captured = true;
			owned->remote_runner_protocol_version = 3;
			owned->remote_output_delivery_token = token;
			session = owned.get();
			app.acp_sessions.push_back(std::move(owned));
			input.Attach(*session);
		}
		~InjectedRemoteAdmissionFixture()
		{
			PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(*session);
		}
		void AwaitSave()
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!app.pending_chat_save_at_by_chat_id.empty() && std::chrono::steady_clock::now() < deadline)
			{
				uam::FlushPendingChatSaves(app);
				std::this_thread::yield();
			}
			UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
		}
		void AwaitInput()
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (input.Bytes().empty() && std::chrono::steady_clock::now() < deadline)
			{
				uam::FlushPendingChatSaves(app);
				(void)uam::acp_detail::SendQueuedPromptIfReady(app, *session, app.chats.front());
				std::this_thread::yield();
			}
			UAM_ASSERT(!input.Bytes().empty());
		}
		std::string InputPayload()
		{
			UAM_ASSERT(input.writer->Flush(std::chrono::seconds(5)));
			const auto wire = input.Bytes();
			UAM_ASSERT(wire.starts_with(uam::remote::kRemoteInputDeliveryPrefix));
			UAM_ASSERT_EQ(std::count(wire.begin(), wire.end(), '\n'), 1);
			std::string decoded;
			UAM_ASSERT(uam::base64::Decode(wire.substr(wire.rfind(' ') + 1), decoded));
			return decoded; // Inspection of attempted bytes only; no runner ACK is synthesized.
		}
		void AssertInputRemainsUnconfirmed()
		{
			const auto& chat = app.chats.front();
			const int row = static_cast<int>(chat.messages.size()) - 1;
			UAM_ASSERT(chat.messages.back().role == MessageRole::User);
			UAM_ASSERT(!chat.messages.back().input_write_completed);
			const auto known = uam::KnownUnsentAcpMessageIndices(app, chat);
			const auto recoverable = uam::RecoverableUnsentAcpMessageIndices(app, chat);
			UAM_ASSERT(std::ranges::find(known, row) == known.end());
			UAM_ASSERT(std::ranges::find(recoverable, row) == recoverable.end());
		}
	};
}

UAM_TEST(AcpRemoteUnconfirmedReceiptReturnsThePromptUnsentWithoutAHeldQueue)
{
	// A remote prompt whose owned receipt save fails was never written. It must come back as an unsent message the user
	// can Retry or Remove, not as a hidden prepared head that keeps the queue held across restarts.
	InjectedRemoteAdmissionFixture fixture;
	auto& app = fixture.app;
	auto& session = *fixture.session;
	auto& chat = app.chats.front();
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Remote input whose receipt cannot be saved.", &error));
	fixture.AwaitSave();
	UAM_ASSERT(error.empty() && uam::acp_detail::CanDeferRemotePromptAdmission(app, session, chat));
	const auto real_root = app.data_root;
	app.data_root = fixture.temp.root / "blocked-receipt-storage";
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "This private storage root is a regular file."));
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
	UAM_ASSERT(session.pending_prompt_delivery);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (session.pending_prompt_delivery && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(app);
		(void)uam::acp_detail::SendQueuedPromptIfReady(app, session, chat);
		std::this_thread::yield();
	}
	UAM_ASSERT(!session.pending_prompt_delivery);
	UAM_ASSERT_EQ(session.last_error, std::string("The remote prompt was not sent because UAM could not confirm it was saved."));
	UAM_ASSERT(fixture.input.Bytes().empty());
	UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
	UAM_ASSERT(chat.acp_queued_prompts.empty() && chat.acp_dispatched_queued_prompt_count == 0);
	UAM_ASSERT(!session.queue_held && !chat.acp_queue_held);
	UAM_ASSERT(!session.processing && session.prompt_request_id == 0);
	UAM_ASSERT(chat.remote_prompt_delivery_id.empty() && !chat.remote_turn_reconnect_pending);
	app.data_root = real_root;
	(void)uam::FlushPendingChatSaves(app, true);
}

UAM_TEST(AcpRemoteMessageSentInAReplacementClaudeSessionIsDeliveredOnce)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	// The message was still waiting to be written when Claude answered that it has no such conversation.
	// A continuation after a usage limit is an ordinary message in the new session.
	for (const bool after_limit : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& session = *fixture.session;
		auto& chat = app.chats.front();
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		chat.provider_id = session.provider_id = "claude-cli";
		session.protocol_kind = chat.remote_structured_protocol = "claude-code-stream-json";
		chat.native_session_id = session.session_id = "77777777-7777-4777-8777-777777777777";
		chat.messages.push_back({.role = MessageRole::Assistant, .content = "The door is blue."});
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Which door?", &error));
		if (after_limit)
		{
			chat.claude_quota_continuation.id = session.claude_quota_delivery_id = "after-the-limit";
			chat.claude_quota_continuation.state = "claimed";
			chat.acp_queued_prompts.front().claude_quota_continuation_id = "after-the-limit";
		}
		const auto count = [](const std::string& text, std::string_view part)
		{
			std::size_t found = 0;
			for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size())) ++found;
			return found;
		};
		// What a restart sends by itself: a saved copy of a message is sent again, a message row is not.
		const auto resent_after_crash = [&]() -> std::optional<std::string>
		{
			std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id, true);
			UAM_ASSERT(saved.has_value());
			uam::AppState restarted;
			restarted.data_root = app.data_root;
			restarted.provider_profiles = app.provider_profiles;
			restarted.settings = app.settings;
			restarted.settings.execution_hosts.clear(); // Nothing may start from this copy.
			saved->remote_process_exists = false;
			restarted.chats.push_back(std::move(*saved));
			(void)uam::RestoreRemoteAcpSessionsAfterRestart(restarted, true);
			const uam::AcpSessionState* restored = uam::FindAcpSessionForChat(restarted, chat.id);
			if (restored == nullptr || restored->queued_prompt.empty()) return std::nullopt;
			return restored->queued_prompt;
		};

		UAM_ASSERT(uam::acp_detail::PrepareReplacementNativeSession(app, session, chat));
		UAM_ASSERT(chat.native_session_id.empty() && session.processing && session.prompt_request_id == 0);
		// Before it is written again, a crash still sends it once, with the earlier conversation.
		const std::optional<std::string> waiting = resent_after_crash();
		UAM_ASSERT(waiting.has_value());
		UAM_ASSERT_EQ(count(*waiting, "Which door?"), std::size_t{1});
		UAM_ASSERT_EQ(count(*waiting, "The door is blue."), std::size_t{1});

		fixture.AwaitInput(); // The new session reads it.
		const std::string input = fixture.InputPayload();
		UAM_ASSERT_EQ(count(input, "Which door?"), std::size_t{1});
		UAM_ASSERT_EQ(count(input, "The door is blue."), std::size_t{1});
		UAM_ASSERT(chat.acp_queued_prompts.empty());
		UAM_ASSERT_EQ(chat.acp_dispatched_queued_prompt_count, std::size_t{0});

		// The helper's receipt settles the delivery marker; this fixture has no output pipe to read it from.
		chat.remote_prompt_delivery_session_id.clear();
		chat.remote_prompt_delivery_id.clear();
		chat.remote_prompt_delivery_payload.clear();
		chat.remote_prompt_delivery_input_ids.clear();
		const std::string native = "88888888-8888-4888-8888-888888888888";
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, nlohmann::json{{"type", "assistant"}, {"session_id", native},
		    {"message", {{"role", "assistant"}, {"content", {{{"type", "text"}, {"text", "The blue one."}}}}}}}.dump()));
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, nlohmann::json{{"type", "result"}, {"subtype", "success"}, {"session_id", native}, {"result", "The blue one."}}.dump()));
		UAM_ASSERT(!session.processing);
		UAM_ASSERT_EQ(chat.native_session_id, native);
		fixture.AwaitSave();
		UAM_ASSERT(!resent_after_crash().has_value());

		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "And the window?", &error));
		UAM_ASSERT_EQ(error, std::string{});
		UAM_ASSERT(session.processing);
		UAM_ASSERT_EQ(count(session.queued_prompt, "And the window?"), std::size_t{1});
		UAM_ASSERT(session.queued_prompt.find("Which door?") == std::string::npos);
		fixture.AwaitSave();
	}
#endif
}

UAM_TEST(AcpRemoteMessageKeepsItsTextWhenTheReplacementSessionCannotBeSaved)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (const bool written : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& session = *fixture.session;
		auto& chat = app.chats.front();
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		chat.provider_id = session.provider_id = "claude-cli";
		session.protocol_kind = chat.remote_structured_protocol = "claude-code-stream-json";
		chat.native_session_id = session.session_id = "77777777-7777-4777-8777-777777777777";
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Which door?", &error));
		const std::string waiting = session.queued_prompt;
		UAM_ASSERT_EQ(chat.acp_queued_prompts.front().text, waiting);
		if (written) // Claude refused it after it was written, so nothing is queued and only its text is kept.
		{
			session.resumed_prompt = std::exchange(session.queued_prompt, std::string{});
			chat.acp_queued_prompts.clear();
			chat.acp_dispatched_queued_prompt_count = 0;
		}
		const auto real_root = app.data_root;
		app.data_root = fixture.temp.root / "blocked-storage";
		UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "This private storage root is a regular file."));
		UAM_ASSERT(uam::acp_detail::PrepareReplacementNativeSession(app, session, chat));
		UAM_ASSERT_EQ(chat.native_session_id, std::string("77777777-7777-4777-8777-777777777777"));
		UAM_ASSERT(chat.provider_handoff_context.empty());
		// The message and its saved copy agree, so whichever is sent next retires the other.
		UAM_ASSERT(session.queued_prompt.empty() || session.queued_prompt == waiting);
		for (const uam::AcpQueuedUserPromptState& prompt : chat.acp_queued_prompts) UAM_ASSERT_EQ(prompt.text, session.queued_prompt);
		if (written)
		{
			// Its turn has ended, with the message left for Retry.
			UAM_ASSERT(!session.processing && session.queued_prompt.empty());
			UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
		}
		app.data_root = real_root;
		(void)uam::FlushPendingChatSaves(app, true);
	}
#endif
}

UAM_TEST(RestartReturnsAHeldUnwrittenRemotePromptAsUnsentWithoutAHeldQueue)
{
	// The shape a failed receipt saved before #1010: a held prepared head and an unsent row never marked interrupted.
	// With nothing that could have reached the host it restarts as an unsent row; uncertain input stays held untouched.
	for (const bool uncertain : {false, true})
	{
		decltype(uam::AppState::acp_sessions) restarted_without; // Outlives the fixture, whose teardown still closes this session.
		InjectedRemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		restarted_without.swap(app.acp_sessions);
		chat.remote_process_exists = false;
		chat.remote_process_control_token.clear();
		if (uncertain) chat.remote_prompt_delivery_id = "saved-delivery-marker";
		chat.messages.push_back({.role = MessageRole::User, .content = "Remote input whose receipt was never saved."});
		chat.messages.back().acp_prompt_not_sent = true;
		chat.messages.back().created_at = "2026-11-16 00:30:00"; // Saved rows carry it; a native-session Retry needs it.
		uam::AcpQueuedUserPromptState head;
		head.text = chat.messages.back().content;
		head.append_user_message = false;
		head.direct_admission = head.prepared_for_delivery = true;
		head.prepared_user_message_count = 1;
		chat.acp_queued_prompts = {head};
		chat.acp_dispatched_queued_prompt_count = 1;
		chat.acp_queue_held = true;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		(void)uam::RestoreRemoteAcpSessionsAfterRestart(app, true);
		UAM_ASSERT(fixture.input.Bytes().empty());
		UAM_ASSERT_EQ(chat.messages.back().content, head.text);
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && !chat.messages.back().acp_prompt_discarded);
		UAM_ASSERT_EQ(chat.acp_queued_prompts.empty(), !uncertain);
		UAM_ASSERT_EQ(chat.acp_queue_held, uncertain);
		if (uncertain)
		{
			UAM_ASSERT(chat.acp_queued_prompts.front().prepared_for_delivery && chat.acp_dispatched_queued_prompt_count == 1);
			UAM_ASSERT_EQ(chat.remote_prompt_delivery_id, std::string("saved-delivery-marker"));
			continue;
		}
		UAM_ASSERT(chat.messages.back().interrupted && chat.acp_dispatched_queued_prompt_count == 0);
		UAM_ASSERT(uam::FindAcpSessionForChat(app, chat.id) == nullptr);
		const int row = static_cast<int>(chat.messages.size()) - 1;
		UAM_ASSERT(uam::RecoverableUnsentAcpMessageIndices(app, chat) == std::vector<int>{row});
		fixture.AwaitSave();
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id, true);
		UAM_ASSERT(saved.has_value() && saved->acp_queued_prompts.empty() && !saved->acp_queue_held);
		UAM_ASSERT(saved->messages.back().acp_prompt_not_sent && saved->messages.back().interrupted);
	}
}

UAM_TEST(RestartSettlesAHeldNeverDispatchedRemoteSendAsUnsent)
{
	// A Send held at a restart before it was ever dispatched: no row yet, nothing on the host. Restart settles it as
	// opening the chat would, into an unsent row with Retry and no held queue. Goal prompts and uncertain input stay held.
	enum class Variant { Ordinary, Goal, Uncertain };
	for (const Variant variant : {Variant::Ordinary, Variant::Goal, Variant::Uncertain})
	{
		decltype(uam::AppState::acp_sessions) restarted_without; // Outlives the fixture, whose teardown still closes this session.
		InjectedRemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		restarted_without.swap(app.acp_sessions);
		chat.remote_process_exists = false;
		if (variant == Variant::Uncertain) chat.remote_prompt_delivery_id = "saved-delivery-marker";
		uam::AcpQueuedUserPromptState prompt;
		prompt.id = "held-never-dispatched";
		prompt.text = "Authored remote input held before it was dispatched.";
		prompt.append_user_message = prompt.direct_admission = true;
		prompt.uam_agent_definition_hash = "builtin-build-v2";
		prompt.uam_agent_definition_snapshot = "builtin:build:v2";
		prompt.uam_agent_instructions = "Implement and verify within the chat policy.";
		if (variant == Variant::Goal) { prompt.goal_mode = true; prompt.goal_id = "goal-held"; }
		chat.acp_queued_prompts = {prompt};
		chat.acp_dispatched_queued_prompt_count = 0;
		chat.acp_queue_held = true;
		const std::size_t rows = chat.messages.size();
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		(void)uam::RestoreRemoteAcpSessionsAfterRestart(app, true);
		UAM_ASSERT(fixture.input.Bytes().empty());
		const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat.id);
		UAM_ASSERT(session != nullptr && !session->running && !session->reconnect_pending && !session->processing);
		if (variant != Variant::Ordinary)
		{
			UAM_ASSERT(chat.acp_queue_held && session->queue_held);
			UAM_ASSERT(chat.acp_queued_prompts.size() == 1 && chat.acp_queued_prompts.front() == prompt);
			UAM_ASSERT_EQ(chat.messages.size(), rows);
			continue;
		}
		UAM_ASSERT(!chat.acp_queue_held && !session->queue_held && chat.acp_queued_prompts.empty() && session->queued_user_prompts.empty());
		UAM_ASSERT_EQ(chat.messages.size(), rows + 1);
		const auto& row = chat.messages.back();
		UAM_ASSERT(row.role == MessageRole::User && row.content == prompt.text);
		UAM_ASSERT(row.acp_prompt_not_sent && row.interrupted && !row.acp_prompt_discarded);
		UAM_ASSERT(uam::RecoverableUnsentAcpMessageIndices(app, chat) == std::vector<int>{static_cast<int>(rows)});
		fixture.AwaitSave();
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id, true);
		UAM_ASSERT(saved.has_value() && saved->acp_queued_prompts.empty() && !saved->acp_queue_held);
		UAM_ASSERT(saved->messages.back().content == prompt.text && saved->messages.back().acp_prompt_not_sent);
	}
}

#if defined(__APPLE__) || defined(__linux__)
namespace
{
	void PrepareRemoteQuotaManual(InjectedRemoteAdmissionFixture& fixture, bool small_model = false)
	{
		auto& chat = fixture.app.chats.front();
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		if (small_model)
		{
			chat.small_model_mode = true;
			Goal goal;
			goal.id = chat.active_goal_id = "manual-quota-goal";
			goal.objective = "Manual input replaces the waiting quota attempt";
			chat.goals.push_back(goal);
		}
		chat.provider_id = fixture.session->provider_id = "claude-cli";
		chat.native_session_id = fixture.session->session_id = "55555555-5555-4555-8555-555555555555";
		fixture.session->protocol_kind = "claude-code-stream-json";
		chat.claude_quota_continuation.id = "remote-manual-quota-owner";
		chat.claude_quota_continuation.state = "waiting";
		auto& quota = chat.claude_quota_continuation;
		quota.chat_id = chat.id;
		quota.native_session_id = chat.native_session_id;
		quota.context = uam::acp_detail::ClaudeQuotaContext(fixture.app, chat);
		quota.observed_at_epoch_s = uam::time::TimestampNowSec();
		quota.resets_at_epoch_s = quota.observed_at_epoch_s + 60;
		quota.user_message_index = 0;
		quota.message_count = chat.messages.size();
		std::uint64_t digest = uam::hashing::kFnv1a64OffsetBasis;
		uam::hashing::UpdateFnv1a64WithSeparator(digest, chat.messages.front().content);
		uam::hashing::UpdateFnv1a64WithSeparator(digest, chat.messages.front().created_at);
		quota.accepted_message_digest = uam::hashing::Hex64Padded(digest);
		chat.remote_process_exists = true;
		chat.remote_process_control_token = fixture.token;
		chat.remote_structured_protocol = fixture.session->protocol_kind;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	}

	void PrepareRemoteDirectSteer(InjectedRemoteAdmissionFixture& fixture, bool copilot = false)
	{
		auto& chat = fixture.app.chats.front();
		auto& session = *fixture.session;
		fixture.app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		chat.provider_id = session.provider_id = copilot ? "copilot-cli" : "codex-cli";
		chat.native_session_id = session.session_id = "66666666-6666-4666-8666-666666666666";
		session.protocol_kind = copilot ? "copilot-sdk" : "codex-app-server";
		session.codex_thread_id = session.session_id;
		session.codex_turn_id = "remote-parent-turn";
		session.processing = true;
		session.prompt_request_id = 17;
		session.turn_serial = 7;
		session.turn_first_user_message_index = session.turn_user_message_index = 0;
		chat.remote_process_exists = true;
		chat.remote_process_control_token = fixture.token;
		chat.remote_structured_protocol = session.protocol_kind;
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, chat));
	}
}

UAM_TEST(AcpRemoteManualQuotaCancellationWaitsForFullAdmissionBeforeMarker)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (bool small_model : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareRemoteQuotaManual(fixture, small_model);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto before = ReadFile(primary);
		const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
		UAM_ASSERT(prepared);
		std::promise<void> entered;
		auto locked = entered.get_future();
		std::jthread publication([&entered, prepared]()
		{
			(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
			{
				entered.set_value();
				std::this_thread::sleep_for(std::chrono::milliseconds(350));
				return false;
			});
		});
		UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
		std::string error;
		const auto started = std::chrono::steady_clock::now();
		const bool accepted = uam::SendAcpPrompt(app, chat.id, "Manual SSH input replaces quota wait", &error);
		const auto elapsed = std::chrono::steady_clock::now() - started;
		publication.join();
		UAM_ASSERT(accepted && elapsed <= std::chrono::milliseconds(100));
		UAM_ASSERT_EQ(ReadFile(primary), before);
		UAM_ASSERT(fixture.input.Bytes().empty());
		fixture.AwaitSave();
		const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(saved && saved->claude_quota_continuation.state == "cancelled");
		UAM_ASSERT_EQ(saved->messages.back().content, std::string("Manual SSH input replaces quota wait"));
		UAM_ASSERT(saved->messages.back().acp_prompt_not_sent && saved->remote_prompt_delivery_id.empty());
		UAM_ASSERT(fixture.input.Bytes().empty());
		fixture.AwaitInput();
		const auto input = fixture.InputPayload();
		UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
		UAM_ASSERT(input.find("Manual SSH input replaces quota wait") != std::string::npos);
		UAM_ASSERT(input.find("Previously saved remote history") == std::string::npos);
		fixture.AssertInputRemainsUnconfirmed();
	}
#endif
}

UAM_TEST(AcpRemoteManualQuotaFailureRetainsWaitingPrimaryAndUnsentInput)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (bool small_model : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareRemoteQuotaManual(fixture, small_model);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto before = ReadFile(primary);
		app.data_root = fixture.temp.root / "blocked-remote-manual-quota";
		UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked"));
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Retain failed remote manual input", &error));
		const auto results = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (results->empty() && std::chrono::steady_clock::now() < deadline)
		{
			uam::FlushPendingChatSaves(app);
			std::this_thread::yield();
		}
		UAM_ASSERT_EQ(results->size(), std::size_t{1});
		UAM_ASSERT(!results->front());
		UAM_ASSERT_EQ(ReadFile(primary), before);
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
		UAM_ASSERT(fixture.input.Bytes().empty());
	}
#endif
}

UAM_TEST(AcpRemoteManualQuotaMarkerRejectsChangedSavedProcessAuthority)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (bool small_model : {false, true})
	for (bool after_receipt : {false, true})
	for (const std::string mutation : {"token", "exists", "writer", "transport", "shutdown", "cleanup"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareRemoteQuotaManual(fixture, small_model);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Retain manual quota input under changed saved authority", &error));
		fixture.AwaitSave();
		(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
		UAM_ASSERT(fixture.session->pending_prompt_delivery && fixture.input.Bytes().empty());
		if (after_receipt) fixture.AwaitSave();
		if (mutation == "token") chat.remote_process_control_token = "replacement-saved-token";
		if (mutation == "exists") chat.remote_process_exists = false;
		if (mutation == "cleanup") chat.side_cleanup_requested = true;
		if (mutation == "writer") fixture.session->stdin_writer.reset();
		if (mutation == "transport") fixture.session->transport_ownership_error = "Retained native refusal";
		if (mutation == "shutdown") (void)uam::AgentRunScheduler::QuiesceInitialForShutdown(app);
		fixture.AwaitSave();
		(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
		UAM_ASSERT(fixture.input.Bytes().empty());
		UAM_ASSERT(!fixture.session->pending_prompt_delivery && fixture.session->queued_prompt.empty());
		// Changed authority sends nothing: the prompt returns as unsent for the user's Retry or Remove, with no hidden
		// prepared head holding the queue and no automatic goal resume.
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
		UAM_ASSERT(chat.acp_queued_prompts.empty() && !chat.acp_queue_held && fixture.session->goal_resume_suppressed);
		UAM_ASSERT_EQ(chat.claude_quota_continuation.state, std::string("cancelled"));
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	}
#endif
}

UAM_TEST(AcpRemoteManualQuotaClosedOrRejectedTransportRetainsImmediateRefusal)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	for (bool small_model : {false, true})
	for (bool closed : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareRemoteQuotaManual(fixture, small_model);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto before = ReadFile(primary);
		const auto messages = chat.messages;
		if (closed) PlatformServicesFactory::Instance().process_service.CloseStdioProcessInput(*fixture.session);
		else fixture.session->transport_ownership_error = "Retained native refusal";
		app.data_root = fixture.temp.root / "blocked-refused-quota-input";
		UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "not a directory"));
		std::string error;
		UAM_ASSERT(!uam::SendAcpPrompt(app, chat.id, "Refused remote manual input", &error));
		UAM_ASSERT(!error.empty());
		UAM_ASSERT_EQ(chat.messages, messages);
		UAM_ASSERT_EQ(ReadFile(primary), before);
		UAM_ASSERT(fixture.input.Bytes().empty() && fixture.session->queued_user_prompts.empty());
	}
#endif
}

UAM_TEST(AcpRemoteDirectSteerPublishesExactEnvelopeBeforeOneControl)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	InjectedRemoteAdmissionFixture fixture;
	PrepareRemoteDirectSteer(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const auto before = ReadFile(primary);
	const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	auto locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	std::string error;
	const auto started = std::chrono::steady_clock::now();
	const bool accepted = uam::SteerAcpPrompt(app, chat.id, "One owned remote steer", {}, {}, false, &error);
	const auto elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(accepted && elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(ReadFile(primary), before);
	UAM_ASSERT_EQ(chat.remote_pending_requests.size(), std::size_t{1});
	const auto envelope = chat.remote_pending_requests.front();
	UAM_ASSERT(!envelope.delivery_id.empty() && !envelope.payload.empty());
	UAM_ASSERT(fixture.input.Bytes().empty());
	fixture.AwaitSave();
	const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved && saved->remote_pending_requests.size() == 1);
	UAM_ASSERT(saved->remote_pending_requests.front() == envelope);
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 17);
	fixture.AwaitInput();
	const auto input = fixture.InputPayload();
	UAM_ASSERT(input.find("One owned remote steer") != std::string::npos);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
	UAM_ASSERT(fixture.session->pending_local_steer_abandon.empty());
	fixture.AssertInputRemainsUnconfirmed();
#endif
}

UAM_TEST(AcpRemoteDirectSteerStaleOrFailedReceiptPreservesParentAndUnsentIntent)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	for (const std::string mutation : {"storage", "token", "authority-token", "authority-exists", "turn", "cancel", "host", "root", "transport", "shutdown", "cleanup", "question", "compaction", "hold"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareRemoteDirectSteer(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		std::string error;
		UAM_ASSERT(uam::SteerAcpPrompt(app, chat.id, "Retain revoked remote steer", {}, {}, false, &error));
		const auto request = chat.remote_pending_requests.front();
		uam::AcpRemotePendingRequestState unrelated;
		unrelated.request_id = 99;
		unrelated.method = "unrelated/request";
		unrelated.delivery_id = "unrelated-delivery-id";
		unrelated.payload = "unrelated captured envelope";
		chat.remote_pending_requests.push_back(unrelated);
		if (mutation == "storage")
		{
			fs::rename(app.data_root, fixture.temp.root / "saved-before-remote-steer");
			UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked"));
		}
		if (mutation == "root") app.data_root = fixture.temp.root / "new-steer-root";
		if (mutation == "token") fixture.session->remote_output_delivery_token = "replacement-proxy-token";
		if (mutation == "cleanup") chat.side_cleanup_requested = true;
		if (mutation == "question") fixture.session->waiting_for_user_input = true;
		if (mutation == "compaction") fixture.session->manual_compaction_pending = true;
		if (mutation == "hold") fixture.session->queue_held = true;
		if (mutation == "authority-token") chat.remote_process_control_token = "replacement-saved-token";
		if (mutation == "authority-exists") chat.remote_process_exists = false;
		if (mutation == "turn") fixture.session->codex_turn_id = "replacement-parent-turn";
		if (mutation == "cancel") fixture.session->cancel_requested = true;
		if (mutation == "host") app.settings.execution_hosts.back().ssh_alias = "replacement-host";
		if (mutation == "transport") fixture.session->transport_ownership_error = "Retained rejected transport";
		if (mutation == "shutdown") (void)uam::AgentRunScheduler::QuiesceInitialForShutdown(app);
		const auto results = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (results->empty() && std::chrono::steady_clock::now() < deadline)
		{
			uam::FlushPendingChatSaves(app);
			std::this_thread::yield();
		}
		UAM_ASSERT_EQ(results->size(), std::size_t{1}); // Generic storage ACK does not authorize this control.
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
		UAM_ASSERT(std::ranges::none_of(chat.remote_pending_requests, [&request](const auto& item) { return item == request; }));
		UAM_ASSERT(std::ranges::find(chat.remote_pending_requests, unrelated) != chat.remote_pending_requests.end());
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 17);
		UAM_ASSERT(fixture.session->processing);
		UAM_ASSERT(fixture.input.Bytes().empty());
	}
#endif
}

UAM_TEST(AcpRemoteDirectSteerUncertainWriteKeepsCommittedEnvelopeWithoutKnownUnsent)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	InjectedRemoteAdmissionFixture fixture;
	PrepareRemoteDirectSteer(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	std::string error;
	UAM_ASSERT(fixture.session->stdin_writer == fixture.input.writer);
	UAM_ASSERT(uam::SteerAcpPrompt(app, chat.id, "Remote write outcome remains unknown", {}, {}, false, &error));
	const auto envelope = chat.remote_pending_requests.front();
	fixture.input.writer->Stop(); // Same captured writer now refuses enqueue; no process or reconnect is launched.
	const auto results = std::make_shared<std::vector<bool>>();
	UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (results->empty() && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(app);
		std::this_thread::yield();
	}
	UAM_ASSERT_EQ(results->size(), std::size_t{1});
	UAM_ASSERT(results->front());
	UAM_ASSERT(std::ranges::find(chat.remote_pending_requests, envelope) != chat.remote_pending_requests.end());
	UAM_ASSERT(!chat.messages.back().acp_prompt_not_sent);
	UAM_ASSERT(fixture.session->pending_local_steer_abandon.empty());
	fixture.AssertInputRemainsUnconfirmed();
	UAM_ASSERT(fixture.input.Bytes().empty());
#endif
}

namespace
{
	void PrepareColdAuthority(InjectedRemoteAdmissionFixture& fixture)
	{
		auto& chat = fixture.app.chats.front();
		auto& session = *fixture.session;
		session.running = session.initialized = session.session_ready = false;
		session.processing = false;
		session.lifecycle_state = "starting";
		chat.remote_uam_control_channel_id = "private-staged-channel";
		chat.remote_structured_protocol = session.protocol_kind;
	}

	void BindColdInput(InjectedRemoteAdmissionFixture& fixture, bool include_parent_output = false)
	{
		auto& session = *fixture.session;
		auto& chat = fixture.app.chats.front();
		session.processing = true;
		++session.turn_serial;
		session.queued_prompt = "Retained cold launch input";
		chat.messages.push_back({.role = MessageRole::User, .content = session.queued_prompt});
		chat.messages.back().acp_prompt_not_sent = true;
		session.turn_first_user_message_index = static_cast<int>(chat.messages.size()) - 1;
		if (include_parent_output)
		{
			chat.messages.push_back({.role = MessageRole::Assistant, .content = "Preserve parent output inside the captured span"});
			chat.messages.push_back({.role = MessageRole::User, .content = session.queued_prompt});
		}
		session.turn_user_message_index = static_cast<int>(chat.messages.size()) - 1;
		uam::acp_detail::BindPendingAcpColdLaunch(fixture.app, session, chat);
	}
}

UAM_TEST(AcpColdLaunchPublishesFullAuthorityAndBoundInputBeforeOneAttempt)
{
	for (bool failed_start : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdAuthority(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto before = ReadFile(primary);
		const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
		UAM_ASSERT(prepared);
		std::promise<void> entered;
		auto locked = entered.get_future();
		std::jthread publication([&entered, prepared]()
		{
			(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
			{
				entered.set_value();
				std::this_thread::sleep_for(std::chrono::milliseconds(350));
				return false;
			});
		});
		UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
		int attempts = 0;
		const auto started = std::chrono::steady_clock::now();
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [&attempts, failed_start](uam::AppState& owner, uam::AcpSessionState& native, ChatSession& stored)
		{
			++attempts;
			const auto saved = ChatRepository::LoadLocalChat(owner.data_root, stored.id);
			UAM_ASSERT(saved && saved->remote_process_exists);
			UAM_ASSERT_EQ(saved->remote_process_control_token, stored.remote_process_control_token);
			UAM_ASSERT_EQ(saved->remote_uam_control_channel_id, stored.remote_uam_control_channel_id);
			UAM_ASSERT(saved->messages == stored.messages);
			// Inject only process creation, never initialize/readiness/native input acknowledgement.
			native.running = !failed_start;
			return !failed_start;
		}));
		BindColdInput(fixture);
		const auto elapsed = std::chrono::steady_clock::now() - started;
		UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
		UAM_ASSERT_EQ(attempts, 0);
		UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, 0);
		publication.join();
		UAM_ASSERT_EQ(ReadFile(primary), before);
		fixture.AwaitSave();
		UAM_ASSERT_EQ(attempts, 0); // Storage completion itself never starts a transport.
		UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat) == !failed_start);
		UAM_ASSERT_EQ(attempts, 1);
		UAM_ASSERT(!uam::acp_detail::HasPendingAcpColdLaunch(*fixture.session));
		uam::acp_detail::BindPendingAcpColdLaunch(app, *fixture.session, chat);
		uam::FlushPendingChatSaves(app);
		UAM_ASSERT_EQ(attempts, 1);
		UAM_ASSERT(!fixture.session->initialized && !fixture.session->session_ready);
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && !chat.messages.back().input_write_completed);
		UAM_ASSERT(fixture.input.Bytes().empty());
	}
}

UAM_TEST(AcpColdLaunchRevokesChangedAuthorityBeforeAndAfterFullReceipt)
{
	for (bool after_receipt : {false, true})
	for (const std::string mutation : {"native", "agent", "host", "token", "channel", "cancel", "stop", "row", "queue", "root"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdAuthority(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		int attempts = 0;
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [&attempts](uam::AppState&, uam::AcpSessionState&, ChatSession&) { ++attempts; return true; }));
		BindColdInput(fixture);
		if (after_receipt) fixture.AwaitSave();
		if (mutation == "native") chat.native_session_id = "replacement-native";
		if (mutation == "agent") fixture.session->active_uam_agent_definition_hash = "replacement-agent";
		if (mutation == "host") app.settings.execution_hosts.back().ssh_alias = "replacement.invalid";
		if (mutation == "token") chat.remote_process_control_token = "replacement-token";
		if (mutation == "channel") chat.remote_uam_control_channel_id = "replacement-channel";
		if (mutation == "cancel") fixture.session->cancel_requested = true;
		if (mutation == "stop") fixture.session->remote_stop_pending = true;
		if (mutation == "row") chat.messages.back().content = "replacement input";
		if (mutation == "queue") fixture.session->queued_user_prompts.push_back({.text = "Later input", .id = "replacement-raw"});
		if (mutation == "root") app.data_root = fixture.temp.root / "replacement-root";
		UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, 0);
		UAM_ASSERT(!uam::acp_detail::HasPendingAcpColdLaunch(*fixture.session));
		UAM_ASSERT(fixture.session->queue_held && fixture.input.Bytes().empty());
		UAM_ASSERT(!chat.messages.front().acp_prompt_not_sent && !chat.messages.front().interrupted);
		fixture.AwaitSave();
		UAM_ASSERT_EQ(attempts, 0);
		if (mutation == "root") UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(app.data_root, chat.id)));
	}
}

UAM_TEST(AcpColdSshLaunchGoesOnWhenAMessageIsQueuedBehindIt)
{
	// The next message arrives while the start waits for its save, or once that save is on disk.
	for (const bool after_receipt : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdAuthority(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		int attempts = 0;
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [&attempts](uam::AppState&, uam::AcpSessionState& native, ChatSession&) { ++attempts; return native.running = true; }));
		BindColdInput(fixture);
		if (after_receipt) fixture.AwaitSave();
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Second message.", {}, {}, false, &error));
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Third message.", {}, {}, false, &error));
		fixture.AwaitSave();
		UAM_ASSERT(uam::acp_detail::HasPendingAcpColdLaunch(*fixture.session));
		UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, 1);
		UAM_ASSERT(!fixture.session->queue_held && !chat.acp_queue_held && fixture.session->processing);
		UAM_ASSERT_EQ(fixture.session->queued_prompt, std::string("Retained cold launch input"));
		const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(saved && fixture.session->queued_user_prompts.size() == 2 && saved->acp_queued_prompts.size() == 2);
		UAM_ASSERT_EQ(saved->acp_queued_prompts.front().text, std::string("Second message."));
		UAM_ASSERT_EQ(saved->acp_queued_prompts.back().text, std::string("Third message."));
	}
}


// A send that has to start the provider first is not a running session yet. Memory took the chat for idle and
// stamped its progress into the queue record the staged launch owned, so the launch was given up and the first
// message after an app start came back as unsent.
UAM_TEST(AcpColdLaunchIsNotGivenUpByMemoryProgressForItsUnsentInput)
{
	InjectedRemoteAdmissionFixture fixture;
	PrepareColdAuthority(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	chat.memory_enabled = true;
	chat.memory_level = "strict"; // The new row has no durable signal, so memory skips it by stamping progress at once.
	chat.memory_last_processed_message_count = static_cast<int>(chat.messages.size());
	int attempts = 0;
	UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
	    [&attempts](uam::AppState&, uam::AcpSessionState& native, ChatSession&) { ++attempts; native.running = true; return true; }));
	BindColdInput(fixture);
	fixture.AwaitSave(); // The launch now owns its saved receipt and starts on the next poll.
	const int processed = chat.memory_last_processed_message_count;
	const std::string processed_at = chat.memory_last_processed_at;
	(void)MemoryService::ProcessDueMemoryWork(app);
	UAM_ASSERT_EQ(chat.memory_last_processed_message_count, processed);
	UAM_ASSERT_EQ(chat.memory_last_processed_at, processed_at);
	UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
	UAM_ASSERT_EQ(attempts, 1);
	UAM_ASSERT(!fixture.session->queue_held && !chat.acp_queue_held && !chat.messages.back().interrupted);
	// Memory is only deferred: once the turn is over the same rows are stamped as before.
	fixture.session->running = fixture.session->processing = false;
	fixture.session->queued_prompt.clear();
	fixture.AwaitSave();
	(void)MemoryService::ProcessDueMemoryWork(app);
	UAM_ASSERT_EQ(chat.memory_last_processed_message_count, static_cast<int>(chat.messages.size()));
}

UAM_TEST(AcpColdLaunchGiveUpNamesTheOwnershipCheckThatFailed)
{
	for (const std::string mutation : {"queue", "stop", "configuration"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdAuthority(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [](uam::AppState&, uam::AcpSessionState&, ChatSession&) { return true; }));
		BindColdInput(fixture);
		fixture.AwaitSave();
		if (mutation == "queue") chat.memory_last_processed_at = "a later memory stamp";
		if (mutation == "stop") fixture.session->remote_stop_pending = true;
		if (mutation == "configuration") fixture.session->active_uam_agent_definition_hash = "replacement-agent";
		UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		const auto& diagnostics = fixture.session->diagnostics;
		const auto lost = std::ranges::find(diagnostics, std::string("cold_ownership_lost"), &uam::AcpDiagnosticEntryState::reason);
		UAM_ASSERT(lost != diagnostics.end());
		UAM_ASSERT_EQ(lost->event, std::string("process_launch"));
		const std::string expected = mutation == "configuration" ? "check=configuration,changed_fields=agent_definition,delivery_configuration" : "check=" + mutation;
		UAM_ASSERT_EQ(lost->detail, expected);
		// Fixed words only: nothing from the chat or its host can reach the log line.
		UAM_ASSERT(lost->detail.find_first_not_of("abcdefghijklmnopqrstuvwxyz_=,") == std::string::npos);
	}
}

namespace
{
	// Binds the fixture session to a running managed run so the scheduler owns its outcome.
	std::string BindManagedRunForLaunchFailure(uam::AppState& app, uam::AcpSessionState& session, const std::string& transcript_id)
	{
		AgentRun run;
		run.id = uam::AgentRunLedger::NewRunId();
		run.root_chat_id = "managed-launch-root";
		run.transcript_chat_id = transcript_id;
		run.agent_id = "reviewer";
		run.provider_id = session.provider_id;
		run.definition_snapshot = "Review safely.";
		run.task = "Review.";
		run.effective_workspace_access = "read";
		run.status = "running";
		run.depth = 1;
		run.created_at = run.updated_at = uam::time::TimestampNow();
		UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, run));
		app.agent_runs.push_back(run);
		session.managed_agent_run_id = run.id;
		return run.id;
	}

	void AssertManagedLaunchFailed(uam::AppState& app)
	{
		(void)uam::AgentRunScheduler::PollAtForTests(app, 1000);
		UAM_ASSERT_EQ(app.agent_runs.front().status, std::string("failed"));
		UAM_ASSERT_EQ(app.agent_runs.front().diagnostic_code, std::string("managed_launch_failed"));
		UAM_ASSERT(!uam::strings::Contains(app.agent_runs.front().diagnostic, "Retry"));
	}
}

UAM_TEST(AcpColdLaunchOwnershipLossFailsManagedRun)
{
	InjectedRemoteAdmissionFixture fixture;
	PrepareColdAuthority(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	(void)BindManagedRunForLaunchFailure(app, *fixture.session, chat.id);
	int attempts = 0;
	UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
	    [&attempts](uam::AppState&, uam::AcpSessionState&, ChatSession&) { ++attempts; return true; }));
	BindColdInput(fixture);
	chat.native_session_id = "replacement-native"; // Revokes the staged launch's ownership.
	UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
	UAM_ASSERT(fixture.session->queue_held && !fixture.session->managed_launch_attempted);
	fixture.AwaitSave();
	UAM_ASSERT_EQ(attempts, 0);
	AssertManagedLaunchFailed(app);
}

namespace
{
	void PrepareColdReattachment(InjectedRemoteAdmissionFixture& fixture)
	{
		PrepareColdAuthority(fixture);
		auto& chat = fixture.app.chats.front();
		auto& session = *fixture.session;
		session.protocol_kind = chat.remote_structured_protocol = "acp";
		session.recovering_remote_turn = session.processing = true;
		session.turn_serial = chat.remote_turn_serial = 9;
		session.turn_first_user_message_index = session.turn_user_message_index = chat.remote_turn_user_message_index = 0;
		session.prompt_request_id = 17;
		session.pending_request_methods[17] = "session/prompt";
		chat.remote_turn_reconnect_pending = true;
		chat.remote_active_turn_id = "existing-native-turn";
		chat.remote_prompt_delivery_session_id = "acp-" + chat.id;
		chat.remote_prompt_delivery_id = "existing-delivery";
		chat.remote_prompt_delivery_payload = uam::acp_detail::BuildPromptRequest(17, chat.native_session_id,
		    "Previously attempted input remains unknown").dump() + "\n";
		uam::AcpRemotePendingRequestState request;
		request.request_id = 17;
		request.method = "session/prompt";
		request.delivery_id = chat.remote_prompt_delivery_id;
		request.payload = chat.remote_prompt_delivery_payload;
		request.user_message_index = 0;
		request.turn_serial = 9;
		request.provider_turn_id = chat.remote_active_turn_id;
		chat.remote_pending_requests.push_back(request);
	}
}

UAM_TEST(AcpColdReattachmentOwnsSavedEnvelopesWithoutReclassifyingUnknownInput)
{
	for (bool after_receipt : {false, true})
	for (const std::string mutation : {"none", "request", "cursor", "response", "token", "cancel"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdReattachment(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto input = chat.messages.front();
		int attempts = 0;
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [&attempts](uam::AppState& owner, uam::AcpSessionState&, ChatSession& stored)
		{
			++attempts;
			const auto saved = ChatRepository::LoadLocalChat(owner.data_root, stored.id);
			UAM_ASSERT(saved && saved->remote_pending_requests == stored.remote_pending_requests);
			UAM_ASSERT_EQ(saved->remote_prompt_delivery_id, stored.remote_prompt_delivery_id);
			return true; // Inject attachment only; no provider readiness or delivery is fabricated.
		}));
		if (after_receipt) fixture.AwaitSave();
		if (mutation == "request") chat.remote_pending_requests.front().payload += "replacement";
		if (mutation == "cursor") ++chat.remote_delivered_stdout_cursor;
		if (mutation == "response") chat.remote_interaction_responses.push_back({"18", "{\"result\":true}"});
		if (mutation == "token") chat.remote_process_control_token = "replacement-token";
		if (mutation == "cancel") fixture.session->cancel_requested = true;
		if (mutation != "none")
		{
			UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
			UAM_ASSERT_EQ(attempts, 0);
			UAM_ASSERT(chat.remote_process_exists && chat.remote_turn_reconnect_pending);
			UAM_ASSERT_EQ(chat.remote_pending_requests.size(), std::size_t{1});
			UAM_ASSERT(chat.messages.front() == input); // An unattempted attachment says nothing about prior input delivery.
		}
		else
		{
			UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
			UAM_ASSERT_EQ(attempts, after_receipt ? 1 : 0);
		}
		fixture.AwaitSave();
		if (mutation == "none" && !after_receipt)
			UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, mutation == "none" ? 1 : 0);
		UAM_ASSERT(chat.messages.front() == input && fixture.input.Bytes().empty());
		UAM_ASSERT(!fixture.session->initialized && !fixture.session->session_ready);
	}
}

UAM_TEST(AcpColdReattachmentFailedSavePreservesProcessAuthorityAndUnknownDelivery)
{
	InjectedRemoteAdmissionFixture fixture;
	PrepareColdReattachment(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const auto before = ReadFile(primary);
	const auto input = chat.messages.front();
	const auto requests = chat.remote_pending_requests;
	int attempts = 0;
	UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
	    [&attempts](uam::AppState&, uam::AcpSessionState&, ChatSession&) { ++attempts; return true; }));
	fs::rename(app.data_root, fixture.temp.root / "retained-attachment-primary");
	UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked attachment publication"));
	const auto results = std::make_shared<std::vector<bool>>();
	UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (results->empty() && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(app);
		std::this_thread::yield();
	}
	UAM_ASSERT_EQ(results->size(), std::size_t{1});
	UAM_ASSERT(!results->front());
	UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
	UAM_ASSERT_EQ(attempts, 0);
	UAM_ASSERT(chat.remote_process_exists && chat.remote_turn_reconnect_pending);
	UAM_ASSERT(chat.remote_pending_requests == requests && chat.messages.front() == input);
	UAM_ASSERT_EQ(ReadFile(AppPaths::UamChatFilePath(fixture.temp.root / "retained-attachment-primary", chat.id)), before);
	UAM_ASSERT(fixture.input.Bytes().empty());
}

UAM_TEST(AcpColdControlReservationStaysNonCallableThroughReceiptAndExpiresOwned)
{
	for (const std::string mutation : {"cancel", "host", "native", "expiry", "directory"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdAuthority(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		chat.uam_control_enabled = true;
		app.settings.acp_setup_inactivity_timeout_seconds = 60;
		std::string error;
		UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
		nlohmann::json request = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
		UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, *fixture.session, chat, "session/new", request, &error));
		UAM_ASSERT_EQ(app.uam_control_capabilities.size(), std::size_t{1});
		const auto capability = app.uam_control_capabilities.front();
		int attempts = 0;
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [&attempts](uam::AppState&, uam::AcpSessionState&, ChatSession&) { ++attempts; return true; }));
		BindColdInput(fixture);
		const auto now_ms = uam::time::SystemEpochMillisecondsNow();
		const auto now_s = uam::GetAppTimeSeconds();
		UAM_ASSERT(uam::acp_detail::ShouldRetainPendingLocalAcpControlCapability(app, capability, now_ms, now_s));
		UAM_ASSERT(!uam::acp_detail::ShouldRetainPendingLocalAcpControlCapability(app, capability, now_ms, -1.0));
		UAM_ASSERT(!uam::acp_detail::ShouldRetainPendingLocalAcpControlCapability(app, capability, now_ms, now_s + 60.0));
		const auto probe = capability.directory / "requests" / "cold-reservation-probe.json";
		const auto response = capability.directory / "responses" / "cold-reservation-probe.json";
		UAM_ASSERT(uam::io::WriteTextFile(probe, nlohmann::json({{"requestId", "cold-reservation-probe"},
		    {"method", "_mcp_connected"}, {"arguments", {{"connectionId", "private-injected-control"}}}}).dump()));
		(void)uam::UamControlService::ProcessPendingRequests(app);
		UAM_ASSERT(fs::exists(probe) && !fs::exists(response));
		UAM_ASSERT_EQ(app.uam_control_capabilities.size(), std::size_t{1});
		fixture.AwaitSave();
		(void)uam::UamControlService::ProcessPendingRequests(app);
		UAM_ASSERT(fs::exists(probe) && !fs::exists(response)); // A save ACK still grants no callable authority.
		UAM_ASSERT_EQ(attempts, 0);
		if (mutation == "cancel") fixture.session->cancel_requested = true;
		if (mutation == "host") app.settings.execution_hosts.back().ssh_alias = "replacement.invalid";
		if (mutation == "native") chat.native_session_id = "replacement-native";
		if (mutation == "expiry") app.uam_control_capabilities.front().expires_at_epoch_ms = 0;
		if (mutation == "directory") fs::remove_all(capability.directory);
		// Runtime polling precedes control-request polling; final launch must revoke stale authority itself.
		UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, 0);
		(void)uam::UamControlService::ProcessPendingRequests(app);
		UAM_ASSERT(app.uam_control_capabilities.empty() && fixture.session->uam_control_capability_id.empty());
		UAM_ASSERT(!fs::exists(response) && fixture.input.Bytes().empty());
		UAM_ASSERT_EQ(attempts, 0);
	}
}

UAM_TEST(AcpColdLaunchSmallModelScopeRechecksExactGoalBeforeAttempt)
{
	for (bool after_receipt : {false, true})
	for (const std::string mutation : {"objective", "budget", "incarnation"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdAuthority(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		chat.small_model_mode = true;
		Goal goal;
		goal.id = chat.active_goal_id = "cold-owned-goal";
		goal.objective = "Retain the exact cold launch goal";
		chat.goals.push_back(goal);
		int attempts = 0;
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [&attempts](uam::AppState&, uam::AcpSessionState&, ChatSession&) { ++attempts; return true; }));
		BindColdInput(fixture);
		if (after_receipt) fixture.AwaitSave();
		if (mutation == "objective") chat.goals.front().objective = "Replacement objective without a revision bump";
		if (mutation == "budget") ++chat.goals.front().token_budget;
		if (mutation == "incarnation") chat.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, 0);
		UAM_ASSERT(fixture.session->queue_held && !fixture.session->running && fixture.input.Bytes().empty());
		fixture.AwaitSave();
	}
}

UAM_TEST(AcpColdLaunchStorageFailureRetainsInputAndNeverCreatesTransport)
{
	for (bool include_parent_output : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdAuthority(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		int attempts = 0;
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [&attempts](uam::AppState&, uam::AcpSessionState&, ChatSession&) { ++attempts; return true; }));
		BindColdInput(fixture, include_parent_output);
		const std::optional<Message> parent_output = include_parent_output
		    ? std::optional<Message>(chat.messages[chat.messages.size() - 2]) : std::nullopt;
		fs::rename(app.data_root, fixture.temp.root / "retained-cold-primary");
		UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked cold publication"));
		const auto results = std::make_shared<std::vector<bool>>();
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (results->empty() && std::chrono::steady_clock::now() < deadline)
		{
			uam::FlushPendingChatSaves(app);
			std::this_thread::yield();
		}
		UAM_ASSERT_EQ(results->size(), std::size_t{1});
		UAM_ASSERT(!results->front());
		UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, 0);
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
		UAM_ASSERT(!chat.messages.front().acp_prompt_not_sent && !chat.messages.front().interrupted);
		if (parent_output)
		{
			UAM_ASSERT(chat.messages[chat.messages.size() - 2] == *parent_output);
			UAM_ASSERT(chat.messages[chat.messages.size() - 3].acp_prompt_not_sent &&
			    chat.messages[chat.messages.size() - 3].interrupted);
		}
		UAM_ASSERT_EQ(chat.messages.back().content, std::string("Retained cold launch input"));
		UAM_ASSERT(chat.acp_queue_held && fixture.input.Bytes().empty());
		const auto saved = ChatRepository::LoadLocalChat(fixture.temp.root / "retained-cold-primary", chat.id);
		UAM_ASSERT(saved && saved->messages.size() == 1);
	}
}

UAM_TEST(AcpColdQuotaSettlementBindsClaimedInputBeforeLaunchAuthority)
{
	for (bool after_receipt : {false, true})
	for (const std::string mutation : {"none", "memory", "quota"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareColdAuthority(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		app.provider_profiles = {ProviderProfileStore::DefaultClaudeProfile()};
		chat.provider_id = fixture.session->provider_id = "claude-cli";
		chat.native_session_id = fixture.session->session_id = "77777777-7777-4777-8777-777777777777";
		fixture.session->protocol_kind = "claude-code-stream-json";
		chat.remote_structured_protocol = fixture.session->protocol_kind;
		chat.claude_quota_continuation.chat_id = chat.id;
		chat.claude_quota_continuation.native_session_id = chat.native_session_id;
		chat.claude_quota_continuation.observed_at_epoch_s = uam::time::TimestampNowSec();
		chat.claude_quota_continuation.resets_at_epoch_s = chat.claude_quota_continuation.observed_at_epoch_s + 60;
		chat.claude_quota_continuation.user_message_index = 0;
		chat.claude_quota_continuation.message_count = chat.messages.size();
		std::uint64_t digest = uam::hashing::kFnv1a64OffsetBasis;
		uam::hashing::UpdateFnv1a64WithSeparator(digest, chat.messages.front().content);
		uam::hashing::UpdateFnv1a64WithSeparator(digest, chat.messages.front().created_at);
		chat.claude_quota_continuation.accepted_message_digest = uam::hashing::Hex64Padded(digest);
		chat.claude_quota_continuation.context = uam::acp_detail::ClaudeQuotaContext(app, chat);
		chat.claude_quota_continuation.id = app.claude_quota_dispatch_id = "private-cold-quota-claim";
		chat.claude_quota_continuation.state = "claimed";
		int attempts = 0;
		UAM_ASSERT(uam::acp_detail::StageAcpColdLaunch(app, *fixture.session, chat,
		    [&attempts](uam::AppState&, uam::AcpSessionState&, ChatSession&) { ++attempts; return true; }));
		fixture.session->claude_quota_delivery_id = app.claude_quota_dispatch_id;
		BindColdInput(fixture);
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
		UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, 0);
		chat.claude_quota_continuation.state = "continued";
		chat.claude_quota_continuation.context = uam::acp_detail::ClaudeQuotaContext(app, chat);
		uam::acp_detail::BindPendingAcpColdLaunch(app, *fixture.session, chat, true);
		app.claude_quota_dispatch_id.clear();
		if (after_receipt) fixture.AwaitSave();
		if (mutation == "memory") chat.memory_level = "normal";
		if (mutation == "quota") chat.claude_quota_continuation.accepted_message_digest += "-replacement";
		if (mutation != "none")
		{
			UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
			UAM_ASSERT_EQ(attempts, 0);
			UAM_ASSERT(fixture.session->queue_held && !fixture.session->running && fixture.input.Bytes().empty());
			fixture.AwaitSave();
			continue;
		}
		fixture.AwaitSave();
		const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(AppPaths::UamChatFilePath(app.data_root, chat.id)))["claude_quota_continuation"]["state"].get<std::string>(), std::string("continued"));
		UAM_ASSERT(saved && saved->claude_quota_continuation.state == "held"); // Restart never auto-replays claimed/continued input.
		UAM_ASSERT(saved->messages == chat.messages);
		UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, *fixture.session, chat));
		UAM_ASSERT_EQ(attempts, 1);
		UAM_ASSERT(fixture.input.Bytes().empty());
	}
}

namespace
{
	void PrepareRawRemoteSteerQueue(InjectedRemoteAdmissionFixture& fixture, bool copilot = false, bool small_model = false)
	{
		PrepareRemoteDirectSteer(fixture, copilot);
		auto& chat = fixture.app.chats.front();
		chat.small_model_mode = small_model;
		if (small_model)
		{
			Goal goal;
			goal.id = chat.active_goal_id = "raw-promotion-goal";
			goal.objective = "Promote only the selected raw input";
			chat.goals.push_back(goal);
		}
		std::string error;
		for (const std::string text : {"Raw FIFO A", "Raw FIFO B", "Raw FIFO C"})
			UAM_ASSERT(uam::SendAcpPrompt(fixture.app, chat.id, text, &error));
		fixture.AwaitSave();
		UAM_ASSERT_EQ(fixture.session->queued_user_prompts.size(), std::size_t{3});
		UAM_ASSERT(fixture.input.Bytes().empty());
	}
}

UAM_TEST(AcpRemoteQueuedSteerPublishesOwnedPromotionBeforeOneControl)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI && UAM_ENABLE_RUNTIME_COPILOT_CLI
	for (bool copilot : {false, true})
	for (bool small_model : {false, true})
	for (bool failed_write : {false, true})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareRawRemoteSteerQueue(fixture, copilot, small_model);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto original = fixture.session->queued_user_prompts;
		const auto selected = original[1];
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto before = ReadFile(primary);
		const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
		UAM_ASSERT(prepared);
		std::promise<void> entered;
		auto locked = entered.get_future();
		std::jthread publication([&entered, prepared]()
		{
			(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
			{
				entered.set_value();
				std::this_thread::sleep_for(std::chrono::milliseconds(350));
				return false;
			});
		});
		UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
		std::string error;
		const auto started = std::chrono::steady_clock::now();
		const bool accepted = uam::SteerQueuedAcpPrompt(app, chat.id, 1, &error, std::make_pair(selected.id, selected.revision));
		const auto elapsed = std::chrono::steady_clock::now() - started;
		if (failed_write) fixture.input.writer->Stop(); // Stop while publication still holds the repository mutex.
		publication.join();
		UAM_ASSERT(accepted && elapsed <= std::chrono::milliseconds(100));
		UAM_ASSERT_EQ(ReadFile(primary), before);
		UAM_ASSERT(fixture.input.Bytes().empty());
		const auto envelope = chat.remote_pending_requests.back();
		const auto row = envelope.user_message_index;
		UAM_ASSERT_EQ(chat.messages[row].content, selected.text);
		UAM_ASSERT_EQ(chat.acp_unsent_prompt_recoveries.size(), std::size_t{1});
		UAM_ASSERT(uam::prompt_recovery::BindingsMatch(chat));
		// Append remains FIFO-safe; raw edits/removal/reorder and another steer wait for this receipt.
		const auto pending_queue = fixture.session->queued_user_prompts;
		UAM_ASSERT(!uam::EditQueuedAcpPrompt(app, chat.id, original.front().id, original.front().revision, "Changed raw A", &error));
		UAM_ASSERT(!uam::RemoveQueuedAcpPrompt(app, chat.id, 0, &error, std::make_pair(original.front().id, original.front().revision)));
		UAM_ASSERT(!uam::ReorderQueuedAcpPrompts(app, chat.id,
		    {{original[0].id, original[0].revision}, {original[2].id, original[2].revision}}, {original[2].id, original[0].id}, &error));
		UAM_ASSERT(!uam::SteerQueuedAcpPrompt(app, chat.id, 0, &error, std::make_pair(original.front().id, original.front().revision)));
		UAM_ASSERT_EQ(fixture.session->queued_user_prompts, pending_queue);
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Raw FIFO D", &error));
		chat.messages.push_back(Message{.role = MessageRole::Assistant, .content = "Parent output while promotion saves"});
		uam::acp_detail::ScheduleChatSave(app, chat, 0.0);
		fixture.AwaitSave();
		const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(saved && saved->remote_pending_requests.size() == 1 && saved->remote_pending_requests.front() == envelope);
		UAM_ASSERT_EQ(saved->messages[row].content, selected.text);
		UAM_ASSERT_EQ(saved->messages.back().content, std::string("Parent output while promotion saves"));
		UAM_ASSERT_EQ(saved->acp_queued_prompts.size(), std::size_t{3});
		UAM_ASSERT(saved->acp_queued_prompts[0] == original[0] && saved->acp_queued_prompts[1] == original[2]);
		UAM_ASSERT_EQ(saved->acp_queued_prompts[2].text, std::string("Raw FIFO D"));
		if (!failed_write)
		{
			fixture.AwaitInput();
			UAM_ASSERT_EQ(fixture.InputPayload(), envelope.payload);
		}
		else UAM_ASSERT(fixture.input.Bytes().empty());
		UAM_ASSERT(!chat.messages[row].acp_prompt_not_sent && !chat.messages[row].input_write_completed);
		const auto known = uam::KnownUnsentAcpMessageIndices(app, chat);
		UAM_ASSERT(std::ranges::find(known, row) == known.end());
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 17);
		UAM_ASSERT(fixture.session->pending_local_steer_abandon.empty());
	}
#endif
}

UAM_TEST(AcpRemoteQueuedSteerFailedOrStaleSaveRestoresRawFifoWithoutTruncatingOutput)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI && UAM_ENABLE_RUNTIME_COPILOT_CLI
	for (bool copilot : {false, true})
	for (const std::string mutation : {"storage", "native", "cancel", "stop", "root", "agent"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareRawRemoteSteerQueue(fixture, copilot);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		const auto original = fixture.session->queued_user_prompts;
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto before = ReadFile(primary);
		const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
		UAM_ASSERT(prepared);
		std::promise<void> entered;
		auto locked = entered.get_future();
		std::jthread publication([&entered, prepared]()
		{
			(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
			{
				entered.set_value();
				std::this_thread::sleep_for(std::chrono::milliseconds(350));
				return false;
			});
		});
		UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
		std::string error;
		UAM_ASSERT(uam::SteerQueuedAcpPrompt(app, chat.id, 1, &error, std::make_pair(original[1].id, original[1].revision)));
		const auto envelope = chat.remote_pending_requests.back();
		const auto row = envelope.user_message_index;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Raw FIFO D", &error));
		chat.messages.push_back(Message{.role = MessageRole::Assistant, .content = "Later parent output must survive refusal"});
		uam::acp_detail::ScheduleChatSave(app, chat, 0.0);
		if (mutation == "storage")
		{
			fs::rename(app.data_root, fixture.temp.root / "retained-raw-queue-primary");
			UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked raw promotion"));
		}
		if (mutation == "native") fixture.session->session_id = "replacement-native-session";
		if (mutation == "agent") fixture.session->active_uam_agent_definition_hash = "replacement-agent";
		if (mutation == "cancel") UAM_ASSERT(uam::CancelAcpTurn(app, chat.id, &error, true, true));
		if (mutation == "stop") fixture.session->remote_stop_pending = true; // Existing injected Stop state; no remote stop worker or SSH.
		if (mutation == "root") app.data_root = fixture.temp.root / "replacement-root";
		publication.join();
		const auto results = std::make_shared<std::vector<bool>>();
		if (uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }))
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (results->empty() && std::chrono::steady_clock::now() < deadline)
			{
				uam::FlushPendingChatSaves(app);
				std::this_thread::yield();
			}
			UAM_ASSERT_EQ(results->size(), std::size_t{1});
		}
		UAM_ASSERT_EQ(chat.messages.back().content, std::string("Later parent output must survive refusal"));
		UAM_ASSERT(chat.messages[row].acp_prompt_not_sent && chat.messages[row].interrupted);
		UAM_ASSERT(chat.remote_pending_requests.empty());
		UAM_ASSERT(chat.acp_queue_held && fixture.session->queue_held);
		UAM_ASSERT_EQ(chat.acp_queued_prompts.size(), std::size_t{4});
		UAM_ASSERT(chat.acp_queued_prompts[0] == original[0] && chat.acp_queued_prompts[2] == original[2]);
		auto restored = chat.acp_queued_prompts[1];
		UAM_ASSERT(!restored.append_user_message && restored.existing_user_message_index == row);
		UAM_ASSERT_EQ(restored.existing_user_message_created_at, chat.messages[row].created_at);
		restored.append_user_message = original[1].append_user_message;
		restored.existing_user_message_index = original[1].existing_user_message_index;
		restored.existing_user_message_created_at = original[1].existing_user_message_created_at;
		UAM_ASSERT(restored == original[1]); // Complete raw identity/policy survives; only its row linkage changes.
		UAM_ASSERT_EQ(chat.acp_queued_prompts.back().text, std::string("Raw FIFO D"));
		UAM_ASSERT(uam::prompt_recovery::BindingsMatch(chat));
		UAM_ASSERT_EQ(std::ranges::count_if(chat.messages, [](const auto& message) { return message.role == MessageRole::User && message.content == "Raw FIFO B"; }), 1);
		UAM_ASSERT(fixture.input.Bytes().find(envelope.delivery_id) == std::string::npos);
		if (mutation == "storage")
			UAM_ASSERT_EQ(ReadFile(AppPaths::UamChatFilePath(fixture.temp.root / "retained-raw-queue-primary", chat.id)), before);
		if (mutation == "root")
		{
			UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(app.data_root, chat.id)));
			UAM_ASSERT(!app.pending_chat_save_at_by_chat_id.contains(chat.id));
			uam::acp_detail::ScheduleChatSave(app, chat, 0.0); // Explicit new-root owner after the old receipt is retired.
			fixture.AwaitSave();
			const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
			UAM_ASSERT(saved && saved->acp_queue_held && saved->remote_pending_requests.empty());
			UAM_ASSERT_EQ(saved->acp_queued_prompts, chat.acp_queued_prompts);
			UAM_ASSERT(saved->messages[row].acp_prompt_not_sent);
		}
	}
#endif
}

UAM_TEST(AcpRemoteQueuedSteerFullRecoveryCarrierPreservesOriginalQueue)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	InjectedRemoteAdmissionFixture fixture;
	PrepareRawRemoteSteerQueue(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	for (std::size_t i = 0; i < uam::prompt_recovery::kMaxRecords; ++i)
	{
		Message row;
		row.role = MessageRole::User;
		row.content = "Retained prior policy " + std::to_string(i);
		row.created_at = "2026-10-23T00:00:00Z";
		row.provider = chat.provider_id;
		row.acp_prompt_not_sent = true;
		chat.messages.push_back(std::move(row));
		auto prompt = fixture.session->queued_user_prompts.front();
		prompt.id = "prior-policy-" + std::to_string(i);
		chat.acp_unsent_prompt_recoveries.push_back(uam::prompt_recovery::Capture(chat, static_cast<int>(chat.messages.size()) - 1, prompt));
	}
	UAM_ASSERT(uam::prompt_recovery::BindingsMatch(chat));
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const auto messages = chat.messages;
	const auto queue = fixture.session->queued_user_prompts;
	const auto policies = chat.acp_unsent_prompt_recoveries;
	const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const auto before = ReadFile(primary);
	std::string error;
	UAM_ASSERT(!uam::SteerQueuedAcpPrompt(app, chat.id, 1, &error, std::make_pair(queue[1].id, queue[1].revision)));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT_EQ(chat.messages, messages);
	UAM_ASSERT_EQ(fixture.session->queued_user_prompts, queue);
	UAM_ASSERT_EQ(chat.acp_queued_prompts, std::vector<uam::AcpQueuedUserPromptState>(queue.begin(), queue.end()));
	UAM_ASSERT_EQ(chat.acp_unsent_prompt_recoveries, policies);
	UAM_ASSERT_EQ(ReadFile(primary), before);
	UAM_ASSERT(fixture.input.Bytes().empty() && chat.remote_pending_requests.empty() && fixture.session->pending_local_steer_abandon.empty());
#endif
}

UAM_TEST(AcpRemoteCopilotSteerRetainsNativeCorrelationThroughOwnedSaveAndRefusal)
{
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
	for (bool small_model : {false, true})
	for (const std::string mutation : {"none", "native", "writer", "goal"})
	{
		if (!small_model && mutation == "goal") continue;
		InjectedRemoteAdmissionFixture fixture;
		PrepareRemoteDirectSteer(fixture, true);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		chat.small_model_mode = small_model;
		if (small_model)
		{
			Goal goal;
			goal.id = chat.active_goal_id = "copilot-steer-goal";
			goal.objective = "Keep the exact goal-owned Copilot steer";
			chat.goals.push_back(goal);
		}
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto before = ReadFile(primary);
		const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
		UAM_ASSERT(prepared);
		std::promise<void> entered;
		auto locked = entered.get_future();
		std::jthread publication([&entered, prepared]()
		{
			(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
			{
				entered.set_value();
				std::this_thread::sleep_for(std::chrono::milliseconds(350));
				return false;
			});
		});
		UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
		std::string error;
		const auto started = std::chrono::steady_clock::now();
		const bool accepted = uam::SteerAcpPrompt(app, chat.id, "One correlated Copilot steer", {}, {}, false, &error);
		const auto elapsed = std::chrono::steady_clock::now() - started;
		publication.join();
		UAM_ASSERT(accepted && elapsed <= std::chrono::milliseconds(100));
		UAM_ASSERT_EQ(ReadFile(primary), before);
		UAM_ASSERT_EQ(chat.remote_pending_requests.size(), std::size_t{1});
		const auto envelope = chat.remote_pending_requests.front();
		UAM_ASSERT_EQ(envelope.method, std::string("copilot/steer"));
		const auto frame = uam::structured_framing::Read(envelope.payload);
		UAM_ASSERT(frame.status == uam::structured_framing::Status::Complete && frame.consumed_bytes == envelope.payload.size());
		const auto request = nlohmann::json::parse(std::string_view(envelope.payload).substr(frame.body_offset, frame.body_bytes));
		UAM_ASSERT_EQ(request["method"], nlohmann::json("session.send"));
		UAM_ASSERT_EQ(request["params"]["mode"], nlohmann::json("immediate"));
		UAM_ASSERT(fixture.input.Bytes().empty());
		if (mutation == "native") fixture.session->session_id = "replacement-native-session";
		if (mutation == "writer") fixture.input.writer->Stop();
		if (mutation == "goal") chat.goals.front().objective = "Replacement goal";
		fixture.AwaitSave();
		if (mutation == "native" || mutation == "goal")
		{
			UAM_ASSERT(fixture.input.Bytes().empty());
			UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
			UAM_ASSERT(chat.remote_pending_requests.empty());
		}
		else
		{
			UAM_ASSERT(std::ranges::find(chat.remote_pending_requests, envelope) != chat.remote_pending_requests.end());
			if (mutation == "none")
			{
				fixture.AwaitInput();
				UAM_ASSERT_EQ(fixture.InputPayload(), envelope.payload);
				UAM_ASSERT_EQ(fixture.session->pending_request_methods.at(envelope.request_id), std::string("copilot/steer"));
			}
			else UAM_ASSERT(fixture.input.Bytes().empty());
			fixture.AssertInputRemainsUnconfirmed();
		}
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 17);
		UAM_ASSERT(fixture.session->pending_local_steer_abandon.empty());
	}
#endif
}

UAM_TEST(AcpRemoteSmallModelGoalSharesTheInitialFullInputReceipt)
{
	InjectedRemoteAdmissionFixture fixture;
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	chat.small_model_mode = true;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const auto before = ReadFile(AppPaths::UamChatFilePath(app.data_root, chat.id));
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Remote small-model retained objective", &error));
	UAM_ASSERT_EQ(ReadFile(AppPaths::UamChatFilePath(app.data_root, chat.id)), before);
	UAM_ASSERT(!chat.active_goal_id.empty());
	UAM_ASSERT(fixture.input.Bytes().empty());
	fixture.AwaitSave();
	const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved && saved->active_goal_id == chat.active_goal_id);
	UAM_ASSERT_EQ(saved->messages.back().content, std::string("Remote small-model retained objective"));
	UAM_ASSERT(saved->messages.back().acp_prompt_not_sent);
	UAM_ASSERT(fixture.input.Bytes().empty());
	// The later small-model remote marker retains its existing barrier; this receipt grants no transport authority.
}

namespace
{
	void PrepareInjectedSmallModelPrompt(InjectedRemoteAdmissionFixture& fixture)
	{
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		chat.small_model_mode = true;
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Goal-owned remote input", &error));
		fixture.AwaitSave();
		UAM_ASSERT(!chat.active_goal_id.empty() && chat.messages.back().acp_prompt_not_sent);
		UAM_ASSERT(!uam::acp_detail::CanDeferRemotePromptAdmission(app, *fixture.session, chat));
		UAM_ASSERT(uam::acp_detail::CanStageRemoteGoalPromptAdmission(app, *fixture.session, chat));
	}
}

UAM_TEST(AcpLocalSmallModelDeliveryKeepsItsExistingOwnedMarkerRoute)
{
	InjectedRemoteAdmissionFixture fixture;
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	chat.execution_host_id = fixture.session->process_execution_host_id = "local";
	app.settings.execution_hosts.push_back(uam::execution_hosts::LocalHost());
	chat.small_model_mode = true;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Existing local small-model input", &error));
	fixture.AwaitSave();
	(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
	UAM_ASSERT(fixture.session->pending_prompt_delivery && fixture.input.Bytes().empty());
	fixture.AwaitSave();
	fixture.AwaitInput();
	UAM_ASSERT(fixture.input.writer->Flush(std::chrono::seconds(5)));
	const auto wire = fixture.input.Bytes();
	UAM_ASSERT(wire.find("Existing local small-model input") != std::string::npos);
	UAM_ASSERT(!wire.starts_with(uam::remote::kRemoteInputDeliveryPrefix));
	UAM_ASSERT(!chat.messages.back().acp_prompt_not_sent);
	UAM_ASSERT(fixture.session->prompt_request_id != 0);
}

UAM_TEST(AcpRemoteSmallModelMarkerWaitsForOwnedFullReceiptBeforeOneAttempt)
{
	InjectedRemoteAdmissionFixture fixture;
	PrepareInjectedSmallModelPrompt(fixture);
	auto& app = fixture.app;
	auto& chat = app.chats.front();
	const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const auto before = ReadFile(primary);
	const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
	std::promise<void> entered;
	auto locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	const auto started = std::chrono::steady_clock::now();
	(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
	const auto elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(ReadFile(primary), before);
	UAM_ASSERT(fixture.session->pending_prompt_delivery && fixture.input.Bytes().empty());
	const auto delivery = chat.remote_prompt_delivery_id;
	const auto payload = chat.remote_prompt_delivery_payload;
	UAM_ASSERT(!delivery.empty() && !payload.empty());
	fixture.AwaitSave();
	const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved && saved->remote_prompt_delivery_id == delivery && saved->remote_prompt_delivery_payload == payload);
	UAM_ASSERT(!saved->messages.back().acp_prompt_not_sent && fixture.input.Bytes().empty());
	fixture.AwaitInput();
	UAM_ASSERT_EQ(fixture.InputPayload(), payload);
	fixture.AssertInputRemainsUnconfirmed();
	for (int poll = 0; poll < 5; ++poll) (void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
	UAM_ASSERT_EQ(fixture.InputPayload(), payload);
	fixture.AssertInputRemainsUnconfirmed();
	UAM_ASSERT_EQ(chat.remote_prompt_delivery_id, delivery); // Attempted bytes are not a native delivery ACK.
}

UAM_TEST(AcpRemoteSmallModelMarkerUsesAuthoritativeGoalMetadataWithoutHydratingOwnerHistory)
{
	InjectedRemoteAdmissionFixture fixture;
	PrepareInjectedSmallModelPrompt(fixture);
	auto& app = fixture.app;
	ChatSession owner = app.chats.front();
	owner.id = "metadata-only-goal-owner";
	owner.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
	owner.goal_command_revision = "metadata-owner-command";
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, owner));
	const auto metadata = ChatRepository::LoadLocalChatSummaryReadOnly(app.data_root, owner.id);
	UAM_ASSERT(metadata && !metadata->messages_loaded && metadata->messages.empty());
	UAM_ASSERT_EQ(metadata->active_goal_id, owner.active_goal_id);
	UAM_ASSERT_EQ(metadata->goals.size(), owner.goals.size());
	UAM_ASSERT_EQ(metadata->goals.front().objective, owner.goals.front().objective);
	app.chats.push_back(*metadata);
	auto& chat = app.chats.front();
	chat.goal_owner_chat_id = owner.id;
	chat.goal_iteration_goal_id = metadata->active_goal_id;
	chat.goal_iteration_turn_kind = fixture.session->goal_turn_kind = "worker_continuation";
	fixture.session->goal_command_revision = metadata->goal_command_revision;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
	const auto before = ReadFile(primary);
	const auto prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	auto locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	const auto started = std::chrono::steady_clock::now();
	(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
	const auto elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(ReadFile(primary), before);
	UAM_ASSERT(fixture.session->pending_prompt_delivery && fixture.input.Bytes().empty());
	const auto payload = chat.remote_prompt_delivery_payload;
	fixture.AwaitSave();
	UAM_ASSERT(fixture.input.Bytes().empty());
	fixture.AwaitInput();
	UAM_ASSERT_EQ(fixture.InputPayload(), payload);
	fixture.AssertInputRemainsUnconfirmed();
	UAM_ASSERT(!app.chats.back().messages_loaded && app.chats.back().messages.empty());
	const auto persisted_owner = ChatRepository::LoadLocalChat(app.data_root, owner.id);
	UAM_ASSERT(persisted_owner && persisted_owner->messages == owner.messages);
}

UAM_TEST(AcpRemoteSmallModelMarkerRejectsChangedExternalGoalBeforeOrAfterReceipt)
{
	for (bool after_receipt : {false, true})
	for (const std::string mutation : {"revision", "incarnation", "iteration", "paused", "objective", "cancel", "stop", "token", "authority-token", "authority-exists", "row", "chat-incarnation", "writer", "storage", "native-goal", "budget", "model", "transport", "shutdown", "owner-model", "owner-mode", "owner-agent", "owner-approval", "owner-safety", "owner-reasoning", "owner-tier"})
	{
		if (after_receipt && mutation == "storage") continue; // A committed receipt is not revoked by later unrelated I/O failure.
		InjectedRemoteAdmissionFixture fixture;
		PrepareInjectedSmallModelPrompt(fixture);
		auto& app = fixture.app;
		ChatSession owner = app.chats.front();
		owner.id = "external-goal-owner";
		owner.goal_command_revision = "external-command";
		app.chats.push_back(std::move(owner));
		auto& chat = app.chats.front();
		auto& external = app.chats.back();
		chat.goal_owner_chat_id = external.id;
		chat.goal_iteration_goal_id = external.active_goal_id;
		chat.goal_iteration_turn_kind = fixture.session->goal_turn_kind = "worker_continuation";
		fixture.session->goal_command_revision = external.goal_command_revision;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
		UAM_ASSERT(fixture.session->pending_prompt_delivery);
		if (after_receipt) fixture.AwaitSave();
		if (mutation == "revision") external.goal_command_revision = "replacement-command";
		if (mutation == "incarnation") external.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mutation == "iteration") chat.goal_iteration_goal_id = "replacement-iteration";
		if (mutation == "paused") external.goals.front().status = GoalStatus::Paused;
		if (mutation == "objective") external.goals.front().objective = "Replacement objective";
		if (mutation == "native-goal") external.goals.front().native_binding = NativeGoalBinding{.provider_id = "codex-cli", .thread_id = "replacement-native-goal"};
		if (mutation == "budget") external.goals.front().token_budget = 12345;
		if (mutation == "model") external.goals.front().worker_model_id = "replacement-model";
		if (mutation == "owner-model") external.model_id = "replacement-owner-default";
		if (mutation == "owner-mode") external.small_model_mode = !external.small_model_mode;
		if (mutation == "owner-agent") external.uam_agent_id = "plan";
		if (mutation == "owner-approval") external.approval_mode = "plan";
		if (mutation == "owner-safety") external.command_safety_tier = "strict";
		if (mutation == "owner-reasoning") external.reasoning_effort = "high";
		if (mutation == "owner-tier") external.service_tier = "priority";
		if (mutation == "cancel") fixture.session->cancel_requested = true;
		if (mutation == "stop") fixture.session->remote_stop_pending = true;
		if (mutation == "token") fixture.session->remote_output_delivery_token = "replacement-token";
		if (mutation == "authority-token") chat.remote_process_control_token = "replacement-saved-token";
		if (mutation == "authority-exists") chat.remote_process_exists = false;
		if (mutation == "transport") fixture.session->transport_ownership_error = "Retained rejected goal transport";
		if (mutation == "shutdown") (void)uam::AgentRunScheduler::QuiesceInitialForShutdown(app);
		if (mutation == "row") chat.messages.back().attachments.push_back(MessageAttachment{.kind = "file", .path = "replacement-attachment"});
		if (mutation == "chat-incarnation") chat.metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mutation == "writer") fixture.session->stdin_writer.reset();
		if (mutation == "storage")
		{
			fs::rename(app.data_root, fixture.temp.root / "retained-small-model-primary");
			UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "blocked marker publication"));
		}
		if (mutation == "storage")
		{
			const auto results = std::make_shared<std::vector<bool>>();
			UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [results](bool saved) { results->push_back(saved); }));
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (results->empty() && std::chrono::steady_clock::now() < deadline)
			{
				uam::FlushPendingChatSaves(app);
				std::this_thread::yield();
			}
			UAM_ASSERT_EQ(results->size(), std::size_t{1});
			UAM_ASSERT(!results->front()); // Failed full receipt; recovery may retain pending save work.
		}
		else fixture.AwaitSave();
		(void)uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, chat);
		UAM_ASSERT(fixture.input.Bytes().empty());
		UAM_ASSERT(!fixture.session->pending_prompt_delivery && fixture.session->queued_prompt.empty());
		// A changed goal sends nothing and the goal loop must not resend it; the prompt returns as unsent.
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
		UAM_ASSERT(chat.acp_queued_prompts.empty() && !chat.acp_queue_held && fixture.session->goal_resume_suppressed);
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	}
}

UAM_TEST(AcpRemoteSmallModelDirectSteerOwnsGoalAndRetainsUncertainEnvelope)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	for (const std::string mutation : {"none", "goal", "writer"})
	{
		InjectedRemoteAdmissionFixture fixture;
		PrepareRemoteDirectSteer(fixture);
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		chat.small_model_mode = true;
		Goal goal;
		goal.id = chat.active_goal_id = "steer-goal";
		goal.objective = "Goal-owned steering";
		chat.goals.push_back(goal);
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		std::string error;
		UAM_ASSERT(uam::SteerAcpPrompt(app, chat.id, "Goal-owned remote steer", {}, {}, false, &error));
		const auto envelope = chat.remote_pending_requests.front();
		UAM_ASSERT(fixture.input.Bytes().empty());
		if (mutation == "goal") chat.goals.front().objective = "Changed goal";
		if (mutation == "writer") fixture.input.writer->Stop();
		fixture.AwaitSave();
		if (mutation == "none")
		{
			fixture.AwaitInput();
			UAM_ASSERT_EQ(fixture.InputPayload(), envelope.payload);
		}
		else UAM_ASSERT(fixture.input.Bytes().empty());
		if (mutation == "goal") UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.remote_pending_requests.empty());
		else UAM_ASSERT(!chat.messages.back().acp_prompt_not_sent && std::ranges::find(chat.remote_pending_requests, envelope) != chat.remote_pending_requests.end());
		if (mutation != "goal") fixture.AssertInputRemainsUnconfirmed();
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 17);
	}
#endif
}

UAM_TEST(AcpRemoteDeliveryMarkerReturnsWithinInputBudgetBeforeRunnerInput)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, app.chats.front().id, "Remote prompt after both receipts", &error));
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	UAM_ASSERT(!fs::exists(fixture.input_log));
	fixture.AwaitSave();
	const std::optional<ChatSession> first_receipt = ChatRepository::LoadLocalChat(app.data_root, app.chats.front().id);
	UAM_ASSERT(first_receipt && first_receipt->messages.size() == 2);
	UAM_ASSERT(first_receipt->messages.back().acp_prompt_not_sent);
	UAM_ASSERT(first_receipt->remote_prompt_delivery_id.empty());
	const std::shared_ptr<PreparedChatSave> prepared = ChatRepository::PrepareChatSave(app.data_root, app.chats.front());
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const bool staged = uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, app.chats.front());
	const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(staged);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	UAM_ASSERT(!fs::exists(fixture.input_log));
	const std::string delivery_id = app.chats.front().remote_prompt_delivery_id;
	UAM_ASSERT(!delivery_id.empty());
	fixture.AwaitSave();
	const std::optional<ChatSession> second_receipt = ChatRepository::LoadLocalChat(app.data_root, app.chats.front().id);
	UAM_ASSERT(second_receipt && second_receipt->remote_turn_reconnect_pending);
	UAM_ASSERT_EQ(second_receipt->remote_prompt_delivery_id, delivery_id);
	UAM_ASSERT(!second_receipt->remote_prompt_delivery_payload.empty());
	fixture.AwaitInput();
	const std::string input = ReadFile(fixture.input_log);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
	UAM_ASSERT(input.find("Remote prompt after both receipts") != std::string::npos);
	UAM_ASSERT_EQ(app.chats.front().remote_prompt_delivery_id, delivery_id);
}

UAM_TEST(AcpRemoteSetupReplyPreservesOwnedPromptReceiptAcrossProviders)
{
	for (const bool codex : {true, false})
	{
		RemoteAdmissionFixture fixture;
		uam::AppState& app = fixture.app;
		uam::AcpSessionState& session = *fixture.session;
		ChatSession& chat = app.chats.front();
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		chat.provider_id = session.provider_id = codex ? "codex-cli" : "opencode-cli";
		chat.native_session_id = session.session_id = "01a13bf6-87d5-7691-889f-79a8bf5a7b25";
		chat.model_id = codex ? "gpt-6.1-sol" : "example-provider/normal";
		session.current_model_id = chat.model_id;
		session.available_models.push_back({.id = chat.model_id});
		chat.reasoning_effort = "medium";
		chat.service_tier = "priority";
		chat.service_tier_explicit = true;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		session.protocol_kind = codex ? "codex-app-server" : "acp";
		session.codex_thread_id = session.session_id;
		session.session_ready = false;
		session.initialized = true;
		session.session_setup_request_id = 11;
		session.next_request_id = 12;
		session.pending_request_methods[11] = codex ? "thread/resume" : "session/load";
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "New authored input after the completed thread resumes.", &error));
		UAM_ASSERT(session.processing && session.prompt_request_id == 0 && !session.session_ready);
		fixture.AwaitSave();
		UAM_ASSERT(!fs::exists(fixture.input_log));
		const nlohmann::json resumed = {{"jsonrpc", "2.0"}, {"id", 11}, {"result", {
		    {"thread", {{"id", chat.native_session_id}, {"cwd", chat.workspace_directory},
		        {"path", R"(\\?\C:\Users\private\.codex\sessions\rollout.jsonl)"}, {"turns", nlohmann::json::array()},
		        {"historyMode", "paginated"}, {"itemsCursor", "192"}}},
		    {"model", chat.model_id}, {"approvalPolicy", "on-request"}, {"approvalsReviewer", "auto_review"}}}};
		UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, chat, (codex ? resumed : nlohmann::json{{"jsonrpc", "2.0"}, {"id", 11}, {"result", nlohmann::json::object()}}).dump()));
		UAM_ASSERT(session.session_ready && session.processing && session.pending_prompt_delivery && session.prompt_request_id == 0);
		UAM_ASSERT_EQ(chat.remote_pending_requests.size(), std::size_t{1});
		UAM_ASSERT_EQ(chat.remote_pending_requests.front().request_id, 12);
		UAM_ASSERT(!chat.remote_pending_requests.front().response_consumed);
		UAM_ASSERT(!session.pending_request_methods.contains(12));
		UAM_ASSERT(!fs::exists(fixture.input_log));
		fixture.AwaitSave();
		fixture.AwaitInput();
		const std::string input = ReadFile(fixture.input_log);
		UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
		const nlohmann::json wire = nlohmann::json::parse(input);
		UAM_ASSERT_EQ(wire.at("method"), nlohmann::json(codex ? "turn/start" : "session/prompt"));
		UAM_ASSERT_EQ(wire.at("params").at(codex ? "threadId" : "sessionId"), nlohmann::json(chat.native_session_id));
		UAM_ASSERT(wire.at("params").at(codex ? "input" : "prompt").at(0).at("text").get<std::string>().find("New authored input after the completed thread resumes.") != std::string::npos);
		UAM_ASSERT_EQ(session.prompt_request_id, 12);
		UAM_ASSERT(session.last_error.empty());
		UAM_ASSERT(!chat.messages.back().acp_prompt_not_sent);
	}
}

UAM_TEST(AcpRemoteRequestRetirementPreservesOnlyOwnedStagedInput)
{
	for (const int revoke : {0, 1, 2, 3})
	{
		RemoteAdmissionFixture fixture;
		uam::AppState& app = fixture.app;
		uam::AcpSessionState& session = *fixture.session;
		ChatSession& chat = app.chats.front();
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Keep this original input behind its receipt.", &error));
		fixture.AwaitSave();
		UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
		UAM_ASSERT(session.pending_prompt_delivery && chat.remote_pending_requests.size() == 1);
		const int staged_id = chat.remote_pending_requests.front().request_id;
		chat.remote_pending_requests.push_back({.request_id = 999, .method = "model/list", .turn_serial = session.turn_serial});
		uam::acp_detail::RetireRemoteAcpRequests(app, session, chat);
		UAM_ASSERT(!chat.remote_pending_requests.front().response_consumed);
		UAM_ASSERT(chat.remote_pending_requests.back().response_consumed);
		UAM_ASSERT(!session.pending_request_methods.contains(staged_id));
		UAM_ASSERT(!fs::exists(fixture.input_log));
		if (revoke == 0) session.remote_output_delivery_token = "foreign-proxy";
		if (revoke == 1) ++session.turn_serial;
		if (revoke == 2) session.cancel_requested = true;
		if (revoke == 3) chat.model_id = "changed-selected-model";
		uam::acp_detail::RetireRemoteAcpRequests(app, session, chat);
		UAM_ASSERT(chat.remote_pending_requests.front().response_consumed);
		(void)uam::acp_detail::SendQueuedPromptIfReady(app, session, chat);
		UAM_ASSERT(!session.pending_prompt_delivery && session.prompt_request_id == 0);
		UAM_ASSERT(!fs::exists(fixture.input_log));
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
	}
}

UAM_TEST(AcpRecoveredPreparedPrefixResumesAsOneFreshReadOnlyNativeInput)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	chat.provider_id = session.provider_id = "codex-cli";
	chat.native_session_id = session.session_id = session.codex_thread_id = "01a13bf6-87d5-7691-889f-79a8bf5a7b25";
	chat.uam_agent_id = "plan";
	chat.created_at = chat.updated_at = "2026-10-14T20:17:11.000Z";
	chat.remote_process_exists = true;
	chat.remote_process_control_token = fixture.token; // Restart ownership requires the remote process authority.
	chat.messages.push_back({.role = MessageRole::User, .content = "Original raw input.", .created_at = "2026-10-14T20:17:08.000Z", .interrupted = true, .acp_prompt_not_sent = true});
	uam::AcpQueuedUserPromptState old;
	old.text = "Old injected agent context.\n\nOriginal raw input.";
	old.id = "old-prepared";
	old.append_user_message = false;
	old.prepared_for_delivery = true;
	old.prepared_user_message_count = 1;
	chat.acp_queued_prompts = {old, {.text = "Keep future input held until its own turn.", .id = "future"}};
	chat.acp_dispatched_queued_prompt_count = 1;
	chat.acp_queue_held = session.queue_held = true;
	session.queued_user_prompts.push_back(chat.acp_queued_prompts.back());
	session.lifecycle_state = "error";
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	std::string error;
	UAM_ASSERT(uam::RetryFailedAcpMessage(app, chat.id, 1, &error));
	UAM_ASSERT(!fs::exists(fixture.input_log));
	UAM_ASSERT(chat.acp_queue_held && session.queue_held && chat.messages.size() == 2);
	UAM_ASSERT_EQ(session.queued_user_prompts.front().uam_agent_workspace_access, std::string("read"));
	const std::string fresh_id = session.queued_user_prompts.front().id;
	UAM_ASSERT(uam::EditQueuedAcpPrompt(app, chat.id, fresh_id, 1, "Edited raw input.", &error));
	UAM_ASSERT_EQ(chat.messages.back().content, std::string("Edited raw input."));
	std::vector<std::pair<std::string, int>> expected;
	for (const uam::AcpQueuedUserPromptState& queued : session.queued_user_prompts) expected.emplace_back(queued.id, queued.revision);
	if (!uam::ResumeQueuedAcpPrompts(app, chat.id, expected, &error)) throw std::runtime_error("Recovered Resume rejected: " + error);
	fixture.AwaitSave();
	(void)uam::DrainNextQueuedAcpUserPrompt(app, session, chat);
	fixture.AwaitInput();
	const std::string input = ReadFile(fixture.input_log);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
	const nlohmann::json wire = nlohmann::json::parse(input);
	UAM_ASSERT_EQ(wire.at("method"), nlohmann::json("turn/start"));
	UAM_ASSERT_EQ(wire.at("params").at("sandboxPolicy").at("type"), nlohmann::json("readOnly"));
	const std::string delivered = wire.at("params").at("input").at(0).at("text").get<std::string>();
	UAM_ASSERT(delivered.find("Edited raw input.") != std::string::npos);
	UAM_ASSERT(delivered.find("Original raw input.") == std::string::npos);
	UAM_ASSERT(delivered.find("Old injected agent context.") == std::string::npos);
	UAM_ASSERT(delivered.find("Keep future input held until its own turn.") == std::string::npos);
	UAM_ASSERT_EQ(chat.messages.size(), std::size_t{2});
	UAM_ASSERT(!chat.messages.back().acp_prompt_not_sent && !chat.messages.back().interrupted);
	UAM_ASSERT_EQ(session.queued_user_prompts.size(), std::size_t{1});
}

UAM_TEST(AcpRemoteBusyQueueAdmissionReturnsWithinInputBudget)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	fixture.session->processing = true;
	fixture.session->prompt_request_id = 17;
	fixture.session->queued_prompt = "Already delivered remote turn";
	const std::shared_ptr<PreparedChatSave> prepared = ChatRepository::PrepareChatSave(app.data_root, app.chats.front());
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	std::string error;
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const bool queued = uam::SendAcpPrompt(app, app.chats.front().id, "Remote queued input", &error);
	const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(queued);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 17);
	UAM_ASSERT(!fs::exists(fixture.input_log));
	fixture.AwaitSave();
	const std::optional<ChatSession> receipt = ChatRepository::LoadLocalChat(app.data_root, app.chats.front().id);
	UAM_ASSERT(receipt && receipt->acp_queued_prompts.size() == 1);
	UAM_ASSERT_EQ(receipt->acp_queued_prompts.front().text, std::string("Remote queued input"));
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 17);
	UAM_ASSERT(!fs::exists(fixture.input_log));
}
UAM_TEST(AcpRemoteCanceledMarkerNeverReleasesRunnerInput)
{
	RemoteAdmissionFixture fixture;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Cancel staged remote input", &error));
	fixture.AwaitSave();
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front()));
	UAM_ASSERT(fixture.session->pending_prompt_delivery != nullptr);
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	UAM_ASSERT(uam::CancelAcpTurn(fixture.app, fixture.app.chats.front().id, &error));
	fixture.AwaitSave();
	(void)uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front());
	UAM_ASSERT(fixture.session->pending_prompt_delivery == nullptr);
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	UAM_ASSERT(fixture.app.chats.front().messages.back().acp_prompt_not_sent);
	UAM_ASSERT(fixture.app.chats.front().remote_prompt_delivery_id.empty());
	UAM_ASSERT(!fs::exists(fixture.input_log));
}

UAM_TEST(AcpRemoteMarkerFailureReturnsUnsentUserWithoutPreparedHead)
{
	RemoteAdmissionFixture fixture;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Remote marker cannot save", &error));
	fixture.AwaitSave();
	const fs::path primary = AppPaths::UamChatFilePath(fixture.app.data_root, fixture.app.chats.front().id);
	const std::string first_receipt = ReadFile(primary);
	fixture.app.data_root = fixture.temp.root / "blocked-storage";
	UAM_ASSERT(uam::io::WriteTextFile(fixture.app.data_root, "Not a directory"));
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front()));
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (fixture.session->pending_prompt_delivery && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(fixture.app);
		(void)uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front());
		std::this_thread::yield();
	}
	UAM_ASSERT(fixture.session->pending_prompt_delivery == nullptr);
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	UAM_ASSERT(fixture.app.chats.front().messages.back().acp_prompt_not_sent && fixture.app.chats.front().messages.back().interrupted);
	UAM_ASSERT(fixture.app.chats.front().acp_queued_prompts.empty() && fixture.app.chats.front().acp_dispatched_queued_prompt_count == 0);
	UAM_ASSERT(!fixture.app.chats.front().acp_queue_held && !fixture.session->queue_held);
	UAM_ASSERT(fixture.app.chats.front().remote_prompt_delivery_id.empty());
	UAM_ASSERT_EQ(ReadFile(primary), first_receipt);
	UAM_ASSERT(!fs::exists(fixture.input_log));
}

UAM_TEST(AcpRemoteMarkerRejectsChangedHostRootAndProxyIdentity)
{
	for (const int mutation : {0, 1, 2, 3, 4})
	{
		RemoteAdmissionFixture fixture;
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Must retain owned remote input", &error));
		fixture.AwaitSave();
		UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front()));
		UAM_ASSERT(fixture.session->pending_prompt_delivery != nullptr);
		if (mutation == 0) fixture.app.settings.execution_hosts.back().ssh_alias = "changed-private-alias";
		if (mutation == 1) fixture.app.data_root = fixture.temp.root / "changed-data-root";
		if (mutation == 2) fixture.session->remote_output_delivery_token = "changed-authority";
		if (mutation == 3) fixture.session->remote_runner_protocol_version = 2;
		if (mutation == 4) fixture.app.chats.front().native_session_id = "changed-native-session";
		(void)uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front());
		UAM_ASSERT(fixture.session->pending_prompt_delivery == nullptr);
		UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
		UAM_ASSERT(fixture.app.chats.front().messages.back().acp_prompt_not_sent);
		UAM_ASSERT(fixture.app.chats.front().remote_prompt_delivery_id.empty());
		fixture.AwaitSave();
		UAM_ASSERT(!fs::exists(fixture.input_log));
	}
}

UAM_TEST(AcpRemoteRecoveryCannotReplayBeforeMarkerCommit)
{
	RemoteAdmissionFixture fixture;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Never replay pending marker", &error));
	fixture.AwaitSave();
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front()));
	UAM_ASSERT(fixture.session->pending_prompt_delivery != nullptr);
	UAM_ASSERT(!uam::acp_detail::WriteCommittedRemotePrompt(fixture.app, *fixture.session, fixture.app.chats.front()));
	fixture.session->recovering_remote_turn = true;
	UAM_ASSERT(!uam::acp_detail::StartAcpProcessForChat(fixture.app, *fixture.session, fixture.app.chats.front(), &error));
	UAM_ASSERT_EQ(fixture.session->prompt_request_id, 0);
	UAM_ASSERT(!fs::exists(fixture.input_log));
	UAM_ASSERT(uam::CancelAcpTurn(fixture.app, fixture.app.chats.front().id, &error));
	fixture.AwaitSave();
	UAM_ASSERT(!fs::exists(fixture.input_log));
}

UAM_TEST(AcpRemoteUncertainWriteKeepsOneCommittedDeliveryIdentity)
{
	RemoteAdmissionFixture fixture;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Retain uncertain delivery", &error));
	fixture.AwaitSave();
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front()));
	fixture.AwaitSave();
	const std::string id = fixture.app.chats.front().remote_prompt_delivery_id;
	const std::string payload = fixture.app.chats.front().remote_prompt_delivery_payload;
	UAM_ASSERT(!id.empty());
	PlatformServicesFactory::Instance().process_service.CloseStdioProcessInput(*fixture.session);
	(void)uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front());
	UAM_ASSERT_EQ(fixture.app.chats.front().remote_prompt_delivery_id, id);
	UAM_ASSERT_EQ(fixture.app.chats.front().remote_prompt_delivery_payload, payload);
	UAM_ASSERT(fixture.app.chats.front().remote_turn_reconnect_pending);
	const std::optional<ChatSession> receipt = ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.app.chats.front().id);
	UAM_ASSERT(receipt && receipt->remote_prompt_delivery_id == id && receipt->remote_prompt_delivery_payload == payload);
	UAM_ASSERT(!fs::exists(fixture.input_log));
}

UAM_TEST(AcpRemoteReconnectReplaysOneCommittedDeliveryId)
{
	RemoteAdmissionFixture fixture;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "One deduplicated remote input", &error));
	fixture.AwaitSave();
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(fixture.app, *fixture.session, fixture.app.chats.front()));
	fixture.AwaitSave();
	fixture.AwaitInput();
	const std::string id = fixture.app.chats.front().remote_prompt_delivery_id;
	const std::string payload = fixture.app.chats.front().remote_prompt_delivery_payload;
	fixture.AwaitSave();
	fixture.RestartProxyAttached();
	UAM_ASSERT(uam::acp_detail::WriteCommittedRemotePrompt(fixture.app, *fixture.session, fixture.app.chats.front()));
	fixture.AwaitDeliveryReceipt(id);
	UAM_ASSERT_EQ(fixture.app.chats.front().remote_prompt_delivery_id, id);
	UAM_ASSERT_EQ(fixture.app.chats.front().remote_prompt_delivery_payload, payload);
	const std::string input = ReadFile(fixture.input_log);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
}

namespace
{
	/// <summary>Routes a relaunched proxy through the fixture's stand-in ssh, never a real connection.</summary>
	struct RemoteRelaunchEnvironment
	{
		ScopedEnvVar path, runner, socket;
		explicit RemoteRelaunchEnvironment(const RemoteAdmissionFixture& fixture)
		    : path("PATH", fixture.temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin")),
		      runner("UAM_TEST_RUNNER", fixture.runner.string()), socket("UAM_TEST_SOCKET", fixture.socket.string())
		{
		}
	};

	/// <summary>Polls until the turn settles. With spend_budget, the minute a never-written prompt keeps reconnecting is treated as elapsed.
	/// Chat saves are deliberately not flushed: a pending save keeps the prompt from being released and written to a relaunched
	/// proxy, which would make it a possibly delivered turn that correctly reconnects without end.</summary>
	void PollUntilRemoteTurnSettles(uam::AppState& app, uam::AcpSessionState& session, bool spend_budget, int seconds = 10)
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		while ((session.running || session.processing || session.reconnect_pending) && std::chrono::steady_clock::now() < deadline)
		{
			if (spend_budget && session.reconnect_attempts > 0) session.reconnect_first_failure_time_s = -1.0e6;
			(void)uam::PollAllAcpSessions(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}

	/// <summary>Stages one remote prompt, then closes the bridge under it so the proxy exits 70 before transport.</summary>
	void StageRemotePromptThenCloseBridge(RemoteAdmissionFixture& fixture, int earlier_startup_restarts)
	{
		uam::AppState& app = fixture.app;
		uam::AcpSessionState& session = *fixture.session;
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		// A launched session records its process; the fixture starts the proxy directly.
		session.last_process_id = uam::acp_detail::AcpProcessHandleLabel(session);
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, app.chats.front().id, "Staged when the bridge closed", &error));
		fixture.AwaitSave();
		UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, app.chats.front()));
		UAM_ASSERT(session.pending_prompt_delivery && session.processing && session.prompt_request_id == 0);
		UAM_ASSERT(!app.chats.front().remote_prompt_delivery_id.empty() && app.chats.front().remote_turn_reconnect_pending);
		session.crash_restart_attempts = earlier_startup_restarts; // A new Send resets it, so set it once the turn exists.
		service.StopStdioProcess(fixture.runner_service.process, true);
		int code = -1;
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!service.PollStdioProcessExited(session, &code) && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		UAM_ASSERT_EQ(code, 70);
		// The marker save is still pending, so this poll observes the exit with the prompt staged and unwritten.
		(void)uam::PollAllAcpSessions(app);
		UAM_ASSERT(session.prompt_request_id == 0 && std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.event == "process_exit"; }));
	}
}

UAM_TEST(AcpRemoteStagedPromptReturnsUnsentWhenItsBridgeCloses)
{
	// 1: the first immediate exit already used the startup restart, as on the affected install. 0: a single exit.
	for (const int earlier_startup_restarts : {1, 0})
	{
		RemoteAdmissionFixture fixture;
		uam::AppState& app = fixture.app;
		uam::AcpSessionState& session = *fixture.session;
		ChatSession& chat = app.chats.front();
		RemoteRelaunchEnvironment relaunch(fixture);
		// The chat is in the background with an active goal, so both entry paths must flag it and block the goal.
		Goal goal;
		goal.id = "private-goal";
		goal.objective = "Private objective";
		goal.status = GoalStatus::Active;
		chat.goals.push_back(goal);
		chat.active_goal_id = goal.id;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		StageRemotePromptThenCloseBridge(fixture, earlier_startup_restarts);
		const std::size_t rows = chat.messages.size();
		// Inside the budget the prompt is re-queued and the turn keeps reconnecting.
		for (int poll = 0; poll < 150 && session.reconnect_attempts < 2; ++poll)
		{
			(void)uam::PollAllAcpSessions(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(session.processing && !chat.messages.back().interrupted && session.lifecycle_state != "error");
		UAM_ASSERT(std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == "staged_prompt_requeued"; }));
		PollUntilRemoteTurnSettles(app, session, true);
		UAM_ASSERT(std::ranges::none_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry)
		    { return entry.reason == "retry_scheduled" && entry.message == "The remote prompt is waiting to be saved."; }));
		UAM_ASSERT(!session.running && !session.processing && !session.reconnect_pending && !session.pending_prompt_delivery);
		UAM_ASSERT_EQ(session.lifecycle_state, std::string("error"));
		UAM_ASSERT(!session.last_error.empty());
		// Both entry paths leave the same row and chat state: one interrupted Not sent row and nothing else to send.
		UAM_ASSERT_EQ(chat.messages.size(), rows);
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
		UAM_ASSERT(chat.acp_queued_prompts.empty() && chat.acp_dispatched_queued_prompt_count == 0);
		UAM_ASSERT(!chat.acp_queue_held && !session.queue_held && session.queued_user_prompts.empty() && session.queued_prompt.empty());
		UAM_ASSERT(chat.remote_prompt_delivery_id.empty() && chat.remote_prompt_delivery_payload.empty() && !chat.remote_turn_reconnect_pending);
		UAM_ASSERT(chat.remote_pending_requests.empty());
		UAM_ASSERT(chat.goals.front().status == GoalStatus::Blocked);
		UAM_ASSERT(std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == "goal_blocked_process_exit"; }));
		// Nothing is left that a queue drain or a reconnect could send by itself.
		UAM_ASSERT(!uam::DrainNextQueuedAcpUserPrompt(app, session, chat));
		for (int poll = 0; poll < 40; ++poll)
		{
			uam::FlushPendingChatSaves(app);
			(void)uam::PollAllAcpSessions(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(!session.running && !session.processing && !session.reconnect_pending && !session.pending_prompt_delivery);
		fixture.AwaitSave();
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(saved && saved->messages.back().acp_prompt_not_sent && saved->messages.back().interrupted);
		UAM_ASSERT(saved->acp_queued_prompts.empty() && saved->remote_prompt_delivery_id.empty() && !saved->remote_turn_reconnect_pending);
		UAM_ASSERT(!fs::exists(fixture.input_log));
	}
}

UAM_TEST(AcpRemoteStagedPromptBounceKeepsOneCopyAndHoldsInputQueuedBehindIt)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	RemoteRelaunchEnvironment relaunch(fixture);
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	session.last_process_id = uam::acp_detail::AcpProcessHandleLabel(session);
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Staged head", &error));
	fixture.AwaitSave();
	UAM_ASSERT(chat.acp_queued_prompts.size() == 1 && chat.acp_queued_prompts.front().prepared_for_delivery && chat.acp_dispatched_queued_prompt_count == 1);
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
	// The staged packet took the prepared queue head with it; a second input waits behind the turn.
	UAM_ASSERT(session.pending_prompt_delivery && chat.acp_queued_prompts.empty());
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Queued behind it", &error));
	UAM_ASSERT_EQ(session.queued_user_prompts.size(), std::size_t{1});
	UAM_ASSERT(session.pending_prompt_delivery && session.prompt_request_id == 0);
	service.StopStdioProcess(fixture.runner_service.process, true);
	int code = -1;
	std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!service.PollStdioProcessExited(session, &code) && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	UAM_ASSERT_EQ(code, 70);
	(void)uam::PollAllAcpSessions(app);
	PollUntilRemoteTurnSettles(app, session, true);
	UAM_ASSERT(!session.running && !session.processing && !session.reconnect_pending && !session.pending_prompt_delivery);
	// One copy of the bounced prompt (its Not sent row); the later input is the only queue entry and is held.
	UAM_ASSERT_EQ(std::ranges::count_if(chat.messages, [](const Message& row) { return row.role == MessageRole::User && row.acp_prompt_not_sent; }), 1);
	UAM_ASSERT_EQ(chat.acp_queued_prompts.size(), std::size_t{1});
	UAM_ASSERT_EQ(chat.acp_queued_prompts.front().text, std::string("Queued behind it"));
	UAM_ASSERT(!chat.acp_queued_prompts.front().prepared_for_delivery && chat.acp_dispatched_queued_prompt_count == 0);
	UAM_ASSERT(chat.acp_queue_held && session.queue_held && session.queued_user_prompts.size() == 1);
	UAM_ASSERT(chat.remote_prompt_delivery_id.empty() && !chat.remote_turn_reconnect_pending);
	for (int poll = 0; poll < 40; ++poll)
	{
		uam::FlushPendingChatSaves(app);
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(!session.running && !session.processing && !session.reconnect_pending && session.queued_user_prompts.size() == 1);
	UAM_ASSERT(!fs::exists(fixture.input_log));
}

UAM_TEST(AcpRemoteStopWhileStagedPromptAwaitsReconnectLeavesChatIdleAndUnsent)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	RemoteRelaunchEnvironment relaunch(fixture);
	StageRemotePromptThenCloseBridge(fixture, 1);
	UAM_ASSERT(session.processing && session.reconnect_pending && session.pending_prompt_delivery);
	std::string error;
	UAM_ASSERT(uam::CancelAcpTurn(app, chat.id, &error));
	UAM_ASSERT(!session.processing && !session.reconnect_pending && !session.pending_prompt_delivery && !session.remote_stop_unconfirmed);
	UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
	UAM_ASSERT(chat.remote_prompt_delivery_id.empty() && !chat.remote_turn_reconnect_pending && !chat.remote_stop_cleanup_pending);
	for (int poll = 0; poll < 80; ++poll)
	{
		uam::FlushPendingChatSaves(app);
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(!session.running && !session.processing && !session.reconnect_pending);
	UAM_ASSERT(!fs::exists(fixture.input_log));
}

UAM_TEST(AcpRemotePersistedUntransportedMarkerDeliversOnceAfterRestart)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const std::string chat_id = app.chats.front().id;
	app.chats.front().remote_process_control_token = fixture.token;
	app.chats.front().remote_process_exists = true;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat_id, "Saved but never transported", &error));
	fixture.AwaitSave();
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, app.chats.front()));
	fixture.AwaitSave();
	UAM_ASSERT(fixture.session->pending_prompt_delivery && !fs::exists(fixture.input_log));
	// The app stops here: the proxy detaches, the helper keeps its process, and only the saved chat survives.
	service.CloseStdioProcessInput(*fixture.session);
	int code = -1;
	std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (!service.PollStdioProcessExited(*fixture.session, &code) && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	service.StopStdioProcess(*fixture.session, true);
	service.CloseStdioProcessHandles(*fixture.session);
	fixture.session = nullptr;
	app.acp_sessions.clear();
	std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, chat_id);
	UAM_ASSERT(persisted && persisted->remote_turn_reconnect_pending && persisted->remote_process_exists);
	UAM_ASSERT(!persisted->remote_prompt_delivery_id.empty() && !persisted->remote_prompt_delivery_payload.empty());
	UAM_ASSERT(!persisted->remote_prompt_delivery_session_id.empty() && persisted->acp_queued_prompts.empty());
	UAM_ASSERT(!persisted->remote_stop_cleanup_pending && !persisted->remote_restart_pending && !persisted->messages.back().acp_prompt_not_sent);
	// The marker carries the input row's ID, so the helper's receipt can confirm that row after this restart.
	UAM_ASSERT(persisted->messages.back().native_input_id && !persisted->messages.back().input_write_completed);
	UAM_ASSERT(persisted->remote_prompt_delivery_input_ids == std::vector<std::string>{*persisted->messages.back().native_input_id});
	const std::string payload = persisted->remote_prompt_delivery_payload;
	app.chats.front() = std::move(*persisted);

	RemoteRelaunchEnvironment relaunch(fixture);
	UAM_ASSERT_EQ(uam::RestoreRemoteAcpSessionsAfterRestart(app), std::size_t{1});
	deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while ((!fs::exists(fixture.input_log) || ReadFile(fixture.input_log).empty()) && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(app);
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	for (int poll = 0; poll < 40; ++poll)
	{
		uam::FlushPendingChatSaves(app);
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	uam::AcpSessionState* restored = uam::FindAcpSessionForChat(app, chat_id);
	const std::string input = fs::exists(fixture.input_log) ? ReadFile(fixture.input_log) : std::string{};
	const bool delivered_once = std::count(input.begin(), input.end(), '\n') == 1 && uam::strings::Trim(input) == uam::strings::Trim(payload);
	const bool still_active = restored != nullptr && restored->running && restored->processing;
	// The receipt arrived in a runtime that never held the input IDs; the saved ones confirmed the exact row.
	const bool receipt_confirmed_row = app.chats.front().messages.back().input_write_completed &&
	    app.chats.front().remote_prompt_delivery_id.empty() && app.chats.front().remote_prompt_delivery_input_ids.empty();
	if (restored != nullptr)
	{
		service.StopStdioProcess(*restored, true);
		service.CloseStdioProcessHandles(*restored);
	}
	UAM_ASSERT(delivered_once);
	UAM_ASSERT(still_active);
	UAM_ASSERT(receipt_confirmed_row);
}

UAM_TEST(AcpRemoteReattachOnlyToStopNeverReplaysTheSavedPrompt)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const std::string chat_id = app.chats.front().id;
	app.chats.front().remote_process_control_token = fixture.token;
	app.chats.front().remote_process_exists = true;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	const std::string prompt = "Saved but never confirmed";
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat_id, prompt, &error));
	fixture.AwaitSave();
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, *fixture.session, app.chats.front()));
	fixture.AwaitSave();
	UAM_ASSERT(fixture.session->pending_prompt_delivery && !fs::exists(fixture.input_log));
	// The connection drops with the prompt unconfirmed and the app stops the turn before it is back.
	service.CloseStdioProcessInput(*fixture.session);
	int code = -1;
	std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (!service.PollStdioProcessExited(*fixture.session, &code) && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	service.StopStdioProcess(*fixture.session, true);
	service.CloseStdioProcessHandles(*fixture.session);
	fixture.session = nullptr;
	app.acp_sessions.clear();
	std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, chat_id);
	UAM_ASSERT(persisted && !persisted->remote_prompt_delivery_id.empty() && !persisted->remote_prompt_delivery_payload.empty());
	persisted->remote_stop_cleanup_pending = true;
	// No delivery line can carry this, so an attach that tries to replay it fails and its stop is never sent.
	persisted->remote_prompt_delivery_payload.assign(uam::remote::kMaxRemoteInputDeliveryBytes + 1, 'x');
	app.chats.front() = std::move(*persisted);
	ChatSession& chat = app.chats.front();

	RemoteRelaunchEnvironment relaunch(fixture);
	UAM_ASSERT_EQ(uam::RestoreRemoteAcpSessionsAfterRestart(app), std::size_t{1});
	UAM_ASSERT_EQ(app.pending_acp_remote_stops.size(), std::size_t{1});
	deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (chat.remote_stop_cleanup_pending && std::chrono::steady_clock::now() < deadline)
	{
		uam::FlushPendingChatSaves(app);
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(!chat.remote_stop_cleanup_pending && !chat.remote_process_exists);
	UAM_ASSERT(!fs::exists(fixture.input_log) || ReadFile(fixture.input_log).empty());
	// The prompt stays in the chat, still marked as one the host never confirmed.
	UAM_ASSERT_EQ(chat.messages.back().content, prompt);
	UAM_ASSERT(!chat.messages.back().input_write_completed);
}

UAM_TEST(AcpRemoteUntransportedPromptStopsReconnectingAfterElapsedBudget)
{
	// written: the delivery marker exists, so the prompt may have reached the provider and recovery stays unbounded.
	// reattaching: the prompt was sent while an idle chat was still reattaching, which gives it no longer wait.
	for (const auto& [written, reattaching] : std::to_array<std::pair<bool, bool>>({{false, false}, {false, true}, {true, false}}))
	{
		TempDir temp("uam-remote-untransported");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
		ChatSession chat;
		chat.id = "private-untransported";
		chat.provider_id = "gemini-cli";
		chat.execution_host_id = "private-host";
		chat.workspace_directory = temp.root.string();
		chat.messages.push_back({.role = MessageRole::User, .content = "Never reached the connection"});
		// A row of the same turn the user already removed, and input queued behind the turn.
		chat.messages.push_back({.role = MessageRole::User, .content = "Removed before the turn ended", .acp_prompt_discarded = true});
		chat.acp_queued_prompts.push_back(uam::AcpQueuedUserPromptState{"Queued behind the turn"});
		if (written)
		{
			chat.remote_turn_reconnect_pending = true;
			chat.remote_prompt_delivery_id = "private-delivery";
			chat.remote_prompt_delivery_payload = "private-payload";
		}
		app.chats.push_back(std::move(chat));
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
		std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
		uam::AcpSessionState& session = *owned;
		session.chat_id = app.chats.front().id;
		session.provider_id = "gemini-cli";
		session.process_execution_host_id = "private-host";
		session.processing = true;
		session.recovering_remote_turn = true;
		session.recovering_remote_process = reattaching;
		session.queued_prompt = written ? std::string{} : std::string("Never reached the connection");
		session.turn_serial = 1;
		session.turn_first_user_message_index = 0;
		session.turn_user_message_index = 1;
		session.queued_user_prompts.push_back(uam::AcpQueuedUserPromptState{"Queued behind the turn"});
		app.acp_sessions.push_back(std::move(owned));
		// Six failures inside the first minute keep reconnecting with growing delays; the budget is elapsed time.
		for (int attempt = 0; attempt < 6; ++attempt)
		{
			uam::RecordAcpReconnectFailureForTests(app, session, app.chats.front(), 100.0 + attempt * 10.0, "The remote runner bridge closed.");
			UAM_ASSERT(session.processing && session.reconnect_pending);
		}
		UAM_ASSERT(session.reconnect_not_before_time_s - 150.0 >= 16.0);
		// A saved stop marker without the runtime flag (after a restart) still owes cleanup: never given up.
		app.chats.front().remote_stop_cleanup_pending = !written;
		uam::RecordAcpReconnectFailureForTests(app, session, app.chats.front(), 161.0, "The remote runner bridge closed.");
		UAM_ASSERT(session.processing && session.reconnect_pending);
		app.chats.front().remote_stop_cleanup_pending = false;
		uam::RecordAcpReconnectFailureForTests(app, session, app.chats.front(), 162.0, "The remote runner bridge closed.");
		if (written)
		{
			UAM_ASSERT(session.processing && session.reconnect_pending && session.recovering_remote_turn);
			UAM_ASSERT_EQ(app.chats.front().remote_prompt_delivery_id, std::string("private-delivery"));
			continue;
		}
		UAM_ASSERT(!session.processing && !session.reconnect_pending && !session.recovering_remote_turn);
		UAM_ASSERT_EQ(session.lifecycle_state, std::string("error"));
		UAM_ASSERT_EQ(session.last_error, std::string("The remote runner bridge closed."));
		UAM_ASSERT_EQ(std::ranges::count_if(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == "retry_scheduled"; }), 7);
		UAM_ASSERT(std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == "exhausted"; }));
		// The same end state as a prompt returned while staged: one interrupted unsent row, a removed row left
		// removed, and the input queued behind held rather than turned into an interrupted message.
		const ChatSession& ended = app.chats.front();
		UAM_ASSERT_EQ(ended.messages.size(), std::size_t{2});
		UAM_ASSERT(ended.messages[0].acp_prompt_not_sent && ended.messages[0].interrupted);
		UAM_ASSERT(!ended.messages[1].acp_prompt_not_sent && ended.messages[1].acp_prompt_discarded);
		UAM_ASSERT(ended.acp_queue_held && session.queue_held && session.queued_user_prompts.size() == 1);
		UAM_ASSERT(ended.acp_queued_prompts.size() == 1 && ended.acp_queued_prompts.front().text == "Queued behind the turn");
	}
}

UAM_TEST(AcpRemoteUnwrittenGoalTurnWithNoRowKeepsNoCopy)
{
	TempDir temp("uam-remote-goal-no-row");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
	ChatSession chat;
	chat.id = "private-goal-no-row";
	chat.provider_id = "gemini-cli";
	chat.execution_host_id = "private-host";
	chat.workspace_directory = temp.root.string();
	chat.messages.push_back({.role = MessageRole::User, .content = "Earlier answered request"});
	// A goal turn's prompt exists only as prepared wire text: no message row of its own.
	uam::AcpQueuedUserPromptState head{"Private goal wire text"};
	head.prepared_for_delivery = true;
	chat.acp_queued_prompts.push_back(head);
	chat.acp_dispatched_queued_prompt_count = 1;
	app.chats.push_back(std::move(chat));
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
	uam::AcpSessionState& session = *owned;
	session.chat_id = app.chats.front().id;
	session.provider_id = "gemini-cli";
	session.processing = true;
	session.queued_prompt = "Private goal wire text";
	session.turn_serial = 1;
	app.acp_sessions.push_back(std::move(owned));
	uam::acp_detail::ReturnUnwrittenPromptAsUnsent(app, session, app.chats.front(), "The remote runner bridge closed.");
	const ChatSession& ended = app.chats.front();
	// No copy of the prompt remains and no row was invented or marked; the error is what the goal is blocked with.
	UAM_ASSERT(ended.acp_queued_prompts.empty() && ended.acp_dispatched_queued_prompt_count == 0 && !ended.acp_queue_held);
	UAM_ASSERT(ended.messages.size() == 1 && !ended.messages.front().acp_prompt_not_sent && !ended.messages.front().interrupted);
	UAM_ASSERT(!session.processing && session.queued_prompt.empty() && !session.queue_held);
	UAM_ASSERT_EQ(session.last_error, std::string("The remote runner bridge closed."));
}

UAM_TEST(AcpRemoteReconnectBudgetRestartsAfterAReattachWhateverElseCountsAttempts)
{
	TempDir temp("uam-remote-budget-restamp");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
	ChatSession chat;
	chat.id = "private-budget-restamp";
	chat.provider_id = "gemini-cli";
	chat.execution_host_id = "private-host";
	chat.workspace_directory = temp.root.string();
	chat.messages.push_back({.role = MessageRole::User, .content = "Never reached the connection"});
	app.chats.push_back(std::move(chat));
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
	uam::AcpSessionState& session = *owned;
	session.chat_id = app.chats.front().id;
	session.provider_id = "gemini-cli";
	session.process_execution_host_id = "private-host";
	session.processing = true;
	session.recovering_remote_turn = true;
	session.queued_prompt = "Never reached the connection";
	session.turn_serial = 1;
	session.turn_user_message_index = session.turn_first_user_message_index = 0;
	app.acp_sessions.push_back(std::move(owned));
	uam::RecordAcpReconnectFailureForTests(app, session, app.chats.front(), 100.0, "The remote runner bridge closed.");
	UAM_ASSERT_EQ(session.reconnect_first_failure_time_s, 100.0);
	// The helper process is reached again, in the same turn.
	session.running = true;
	UAM_ASSERT(uam::ProcessAcpLineForTests(app, session, app.chats.front(), R"({"jsonrpc":"2.0","method":"uam/remoteAttached"})"));
	UAM_ASSERT_EQ(session.reconnect_attempts, 0);
	session.running = false;
	session.recovering_remote_turn = true;
	// Another counter of attempts (a failed stop retry) raises the count before the next recorded failure.
	++session.reconnect_attempts;
	uam::RecordAcpReconnectFailureForTests(app, session, app.chats.front(), 200.0, "The remote runner bridge closed.");
	// The minute is measured from this new failure, not from the one before the reattach.
	UAM_ASSERT_EQ(session.reconnect_first_failure_time_s, 200.0);
	UAM_ASSERT(session.processing && session.reconnect_pending);
	UAM_ASSERT(!app.chats.front().messages.front().acp_prompt_not_sent);
}

UAM_TEST(AcpRemoteUntransportedPromptExitsCountBackOffAndEndThroughTheExitHandler)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	// Every relaunch meets a stand-in ssh that cannot connect, so its proxy exits without reaching any helper.
	TempDir unreachable("uam-remote-unreachable");
	UAM_ASSERT(uam::io::WriteTextFile(unreachable.root / "ssh", "#!/bin/sh\nexit 255\n"));
	fs::permissions(unreachable.root / "ssh", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	ScopedEnvVar path("PATH", unreachable.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	session.last_process_id = uam::acp_detail::AcpProcessHandleLabel(session);
	// The session is still setting up, so the prompt is queued for this turn and never staged or written.
	session.session_ready = false;
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Never reached the connection", &error));
	fixture.AwaitSave();
	UAM_ASSERT(session.processing && !session.queued_prompt.empty() && !session.pending_prompt_delivery && chat.remote_prompt_delivery_id.empty());
	// A turn checkpoint preflight holds prompt delivery, so no relaunched process stages the prompt: each exit meets
	// a prompt that was never staged and the exit handler alone decides what happens.
	session.turn_checkpoint_preflight_pending = true;
	session.crash_restart_attempts = 1;
	service.StopStdioProcess(fixture.runner_service.process, true);
	int code = -1;
	std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!service.PollStdioProcessExited(session, &code) && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	UAM_ASSERT_EQ(code, 70);
	(void)uam::PollAllAcpSessions(app);
	// The exit itself counts as a failed attempt and schedules a backed-off retry; the turn is still alive.
	UAM_ASSERT_EQ(session.reconnect_attempts, 1);
	UAM_ASSERT(session.processing && session.reconnect_pending && session.recovering_remote_turn);
	UAM_ASSERT(std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == "retry_scheduled"; }));
	UAM_ASSERT(session.reconnect_not_before_time_s > 0.0);
	// Each relaunch reaches no helper and exits again. Further exits back off further; none gives the turn up.
	// The scheduled delay is asserted, then skipped, instead of being waited out.
	double previous_delay = 0.0;
	deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (session.reconnect_attempts < 4 && std::chrono::steady_clock::now() < deadline)
	{
		if (session.reconnect_pending && session.reconnect_not_before_time_s > 0.0)
		{
			const double delay = uam::RemoteTurnReconnectDelaySecondsForTests(session.reconnect_attempts);
			UAM_ASSERT(delay >= previous_delay);
			previous_delay = delay;
			session.reconnect_not_before_time_s = 0.0;
		}
		session.turn_checkpoint_preflight_pending = true;
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT_EQ(session.reconnect_attempts, 4);
	UAM_ASSERT(previous_delay >= 2.0);
	UAM_ASSERT(session.processing && !session.pending_prompt_delivery && !chat.messages.back().interrupted && session.lifecycle_state != "error");
	// Once the minute has passed, the next exit returns the prompt: through the exit handler, never the launch gate.
	deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (session.processing && std::chrono::steady_clock::now() < deadline)
	{
		session.reconnect_first_failure_time_s = -1.0e6;
		if (session.reconnect_pending) session.reconnect_not_before_time_s = 0.0;
		session.turn_checkpoint_preflight_pending = true;
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(!session.running && !session.processing && !session.pending_prompt_delivery);
	// The chat is idle now, and its process may still be on the host, so it keeps looking for that as every idle chat does.
	UAM_ASSERT(session.reconnect_pending && session.recovering_remote_process && !session.recovering_remote_turn);
	UAM_ASSERT_EQ(session.lifecycle_state, std::string("error"));
	UAM_ASSERT(!session.last_error.empty());
	UAM_ASSERT(std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == "exhausted"; }));
	UAM_ASSERT(std::ranges::none_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry)
	    { return entry.reason == "staged_prompt_returned_unsent" || entry.reason == "staged_prompt_requeued"; }));
	UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && chat.messages.back().interrupted);
	UAM_ASSERT(chat.acp_queued_prompts.empty() && chat.remote_prompt_delivery_id.empty() && !chat.remote_turn_reconnect_pending);
	UAM_ASSERT(!fs::exists(fixture.input_log));
}

UAM_TEST(AcpRemoteStagedPromptIsDeliveredOnceAfterItsProxyDiesAndTheHelperSurvives)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	RemoteRelaunchEnvironment relaunch(fixture);
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	chat.remote_process_control_token = fixture.token;
	chat.remote_process_exists = true;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	session.last_process_id = uam::acp_detail::AcpProcessHandleLabel(session);
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Staged across a dropped connection", &error));
	fixture.AwaitSave();
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
	UAM_ASSERT(session.pending_prompt_delivery && session.prompt_request_id == 0);
	const std::string first_delivery_id = chat.remote_prompt_delivery_id;
	UAM_ASSERT(!first_delivery_id.empty());
	// Only the controller's proxy goes away; the helper keeps its provider process.
	service.CloseStdioProcessInput(session);
	int code = -1;
	std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!service.PollStdioProcessExited(session, &code) && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while ((!fs::exists(fixture.input_log) || ReadFile(fixture.input_log).empty()) && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::PollAllAcpSessions(app);
		uam::FlushPendingChatSaves(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	for (int poll = 0; poll < 60; ++poll)
	{
		uam::FlushPendingChatSaves(app);
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	const std::string input = fs::exists(fixture.input_log) ? ReadFile(fixture.input_log) : std::string{};
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
	UAM_ASSERT(input.find("Staged across a dropped connection") != std::string::npos);
	UAM_ASSERT(std::ranges::any_of(session.diagnostics, [](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == "staged_prompt_requeued"; }));
	UAM_ASSERT(session.running && session.processing && !session.pending_prompt_delivery && session.queued_prompt.empty());
	UAM_ASSERT(std::ranges::none_of(chat.messages, [](const Message& row) { return row.acp_prompt_not_sent; }));
	UAM_ASSERT(chat.acp_queued_prompts.empty());
}

namespace
{
	/// <summary>An answering stand-in for the provider, first on PATH so that the helper never starts a real one.</summary>
	struct AnsweringProvider
	{
		TempDir bin{"uam-answering-provider"};
		ScopedEnvVar path{"PATH", bin.root.string() + ":/usr/bin:/bin"};
		AnsweringProvider()
		{
			UAM_ASSERT(uam::io::WriteTextFile(bin.root / "gemini", R"(#!/bin/sh
[ "$1" = --version ] && { echo 0.41.0; exit 0; }
while IFS= read -r line; do
	printf '%s\n' "$line" >> "${0%/*}/received"
	id=${line#*'"id":'}
	id=${id%%[!0-9]*}
	case "$line" in
	*'"method":"initialize"'*) printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":1,"agentInfo":{"name":"stand-in","title":"Stand-in","version":"1"},"agentCapabilities":{"loadSession":true}}}\n' "$id" ;;
	*'"method":"session/new"'*) printf '{"jsonrpc":"2.0","id":%s,"result":{"sessionId":"private-native-session"}}\n' "$id" ;;
	*'"method":"session/prompt"'*)
		printf '%s\n' '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"private-native-session","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Answer to the message."}}}}'
		printf '{"jsonrpc":"2.0","id":%s,"result":{"stopReason":"end_turn"}}\n' "$id" ;;
	*'"id":'*) printf '{"jsonrpc":"2.0","id":%s,"result":{}}\n' "$id" ;;
	esac
done
)"));
			fs::permissions(bin.root / "gemini", fs::perms::owner_all);
		}
	};

	struct RemoteDropFixture
	{
		AnsweringProvider provider;
		RemoteAdmissionFixture remote;
		RemoteRelaunchEnvironment relaunch{remote};
		uam::AppState& app = remote.app;
		uam::AcpSessionState& session = *remote.session;
		ChatSession& chat = remote.app.chats.front();
		std::string process_check{uam::remote::kRemoteHelperNotRunningToken};

		/// <param name="before_reading">Shell the helper's process runs before the stand-in takes over in it.</param>
		explicit RemoteDropFixture(const std::string& before_reading = {}) : remote(before_reading + "exec gemini --acp; ")
		{
			chat.remote_process_control_token = remote.token;
			chat.remote_process_exists = true;
			UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
			session.last_process_id = uam::acp_detail::AcpProcessHandleLabel(session);
			session.launch_uam_agent_id = "build";
			session.initialized = true;
			session.lifecycle_state = "ready";
			SetHostAway(false);
		}
		/// <summary>While the host is there, it also answers whether a process of the chat survived its helper: none did, unless a test says otherwise.</summary>
		void SetHostAway(bool away)
		{
			UAM_ASSERT(uam::io::WriteTextFile(remote.temp.root / "ssh", away ? std::string("#!/bin/sh\nexit 255\n")
			    : "#!/bin/sh\ncase \"$*\" in *" + std::string(uam::remote::kRemoteHelperNotRunningToken) + "*) echo " + process_check + "; exit 0 ;; esac\n"
			        "exec \"$UAM_TEST_RUNNER\" bridge --socket \"$UAM_TEST_SOCKET\"\n"));
			fs::permissions(remote.temp.root / "ssh", fs::perms::owner_all);
		}
		/// Ends only this computer's proxy, as a dropped connection does. The helper keeps the provider.
		void DropConnection()
		{
			IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
			service.CloseStdioProcessInput(session);
			int code = -1;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (!service.PollStdioProcessExited(session, &code) && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			// The process may already be reaped here, so hand its exit to the poll.
			session.process_exit_observed = true;
			session.observed_process_exit_code = 70;
		}
		/// The helper starts again without its processes, as after a restart of the host.
		void RestartHelper()
		{
			IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(remote.runner_service.process, true);
			service.CloseStdioProcessHandles(remote.runner_service.process);
			std::error_code ignored;
			fs::remove(remote.socket, ignored);
			std::string error;
			UAM_ASSERT(service.StartStdioProcess(remote.runner_service.process, remote.temp.root,
			    {remote.runner.string(), "serve", "--socket", remote.socket.string()}, &error));
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (!fs::exists(remote.socket) && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			UAM_ASSERT(fs::exists(remote.socket));
		}
		void Tick()
		{
			// The waits between reconnects are not under test.
			if (session.reconnect_pending) session.reconnect_not_before_time_s = 0.0;
			(void)uam::PollAllAcpSessions(app);
			(void)uam::FlushPendingChatSaves(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		bool PollUntil(const std::function<bool()>& done, int seconds = 20)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
			while (!done() && std::chrono::steady_clock::now() < deadline) Tick();
			return done();
		}
		int TimesReceived(const std::string& text) const
		{
			const fs::path received = provider.bin.root / "received";
			std::istringstream lines(fs::exists(received) ? ReadFile(received) : std::string{});
			int count = 0;
			for (std::string line; std::getline(lines, line);) count += line.find("session/prompt") != std::string::npos && line.find(text) != std::string::npos;
			return count;
		}
		/// Providers the helper started for this chat after the one the test began with.
		int Launches() const
		{
			const fs::path received = provider.bin.root / "received";
			const std::string text = fs::exists(received) ? ReadFile(received) : std::string{};
			int count = 0;
			for (std::size_t at = 0; (at = text.find(R"("method":"initialize")", at)) != std::string::npos; ++at) ++count;
			return count;
		}
		/// The minute that a message never written is kept waiting is treated as spent, so it comes back unsent.
		void SpendTheReconnectMinute()
		{
			UAM_ASSERT(PollUntil([&]
			{
				if (session.reconnect_attempts > 0) session.reconnect_first_failure_time_s = -1.0e6;
				// The preflight holds delivery, so no relaunched proxy is given the message.
				session.turn_checkpoint_preflight_pending = session.processing;
				return !session.processing;
			}));
			UAM_ASSERT(chat.messages.back().acp_prompt_not_sent && !session.queue_held);
		}
		/// The message reached the provider exactly once, and its own answer follows it.
		void AssertAnswered(const std::string& text)
		{
			const auto answered = [&]
			{
				return !session.processing && !session.reconnect_pending && session.running && chat.messages.size() >= 2 &&
				    chat.messages.back().role == MessageRole::Assistant && chat.messages[chat.messages.size() - 2].content == text;
			};
			if (!PollUntil(answered))
			{
				std::string state = "Not answered: " + text + "; error=" + session.last_error + "; state=" + session.lifecycle_state +
				    "; held=" + std::to_string(session.queue_held) + "; received=" + std::to_string(TimesReceived(text));
				for (const uam::AcpDiagnosticEntryState& entry : session.diagnostics) state += "\n  " + entry.event + "/" + entry.reason + " " + entry.message + " " + entry.detail;
				throw std::runtime_error(state);
			}
			if (chat.messages.back().content != "Answer to the message.") throw std::runtime_error("Wrong answer to " + text + ": " + chat.messages.back().content);
			UAM_ASSERT_EQ(TimesReceived(text), 1);
			UAM_ASSERT(!session.queue_held && !chat.acp_queue_held);
			// A setup request left from a dead process never gets an answer, and Claude Code and Codex refuse every message while one is waiting.
			UAM_ASSERT(!uam::AcpSessionHasPendingRuntimeRequest(session) && session.pending_request_methods.empty());
			UAM_ASSERT(std::ranges::none_of(chat.messages, [](const Message& row) { return row.acp_prompt_not_sent; }));
		}
		/// The message that came back unsent offers Retry, and that delivers it.
		void RetryAndAssertAnswered(const std::string& text)
		{
			const int index = static_cast<int>(chat.messages.size()) - 1;
			const Message& row = chat.messages.back();
			if (row.content != text || !row.acp_prompt_not_sent || !row.interrupted)
				throw std::runtime_error("Not returned as unsent: " + text + "; last=" + row.content + "; unsent=" + std::to_string(row.acp_prompt_not_sent) + "; interrupted=" + std::to_string(row.interrupted) + "; error=" + session.last_error);
			// While the host's process may still be there, Retry waits for the chat to be attached to it again.
			const auto offered = [&] { return uam::RecoverableUnsentAcpMessageIndices(app, chat) == std::vector<int>{index}; };
			const std::vector<int> known = uam::KnownUnsentAcpMessageIndices(app, chat);
			if (!PollUntil(offered))
				throw std::runtime_error("Retry not offered: " + text + "; known=" + std::to_string(known.size()) + "; recovering=" + std::to_string(session.recovering_remote_process) +
				    std::to_string(session.recovering_remote_turn) + "; pending=" + std::to_string(uam::AcpSessionHasPendingRuntimeRequest(session)) + "; error=" + session.last_error);
			std::string error;
			if (!uam::RetryFailedAcpMessage(app, chat.id, index, &error)) throw std::runtime_error("Retry refused: " + text + "; " + error);
			AssertAnswered(text);
		}
		void SendAndAssertAnswered(const std::string& text)
		{
			std::string error;
			const bool accepted = uam::SendAcpPrompt(app, chat.id, text, &error);
			if (!accepted) throw std::runtime_error("Refused: " + text + "; " + error);
			AssertAnswered(text);
		}
	};
}

UAM_TEST(AcpIdleRemoteWorktreeChatReattachesAfterTheHostWasAwayAtTheFirstReconnect)
{
	// The helper keeps the provider, or was started again without it on a host whose other processes cannot be checked.
	for (const bool provider_survives : {true, false})
	{
		RemoteDropFixture fixture;
		if (!provider_survives) fixture.process_check = "unreadable";
		// The chat's own worktree was prepared in this UAM session, so nothing is left that could answer for it without the host.
		fixture.chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		fixture.chat.workspace_source_directory = fixture.chat.workspace_directory;
		fixture.chat.workspace_worktree_directory = fixture.chat.workspace_directory;
		fixture.chat.workspace_branch_name = "private-branch";
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.chat));
		fixture.SetHostAway(true);
		fixture.DropConnection();
		UAM_ASSERT(fixture.PollUntil([&] { return fixture.session.reconnect_attempts >= 3 || fixture.session.queue_held; }));
		UAM_ASSERT(!fixture.session.queue_held && !fixture.chat.acp_queue_held);
		UAM_ASSERT(!fixture.session.processing);
		if (!provider_survives)
		{
			fixture.RestartHelper();
			// A new process needs its worktree checked on the host, which this stand-in cannot answer.
			fixture.chat.workspace_isolation_kind.clear();
		}
		fixture.SetHostAway(false);
		UAM_ASSERT(fixture.PollUntil([&] { return fixture.session.running && fixture.session.session_ready && !fixture.session.recovering_remote_process; }));
		fixture.SendAndAssertAnswered("Sent after the host returned");
		fixture.SendAndAssertAnswered("Sent as the next message");
	}
}

UAM_TEST(AcpSendRightAfterAnIdleRemoteDropIsDeliveredByItsOwnReattach)
{
	// An idle provider that still owns background work was already reattached before; every idle provider is now.
	for (const bool background_work : {true, false})
	{
		RemoteDropFixture fixture;
		if (background_work) fixture.session.claude_live_background_task_ids.insert("background-task");
		fixture.DropConnection();
		(void)uam::PollAllAcpSessions(fixture.app);
		UAM_ASSERT(!fixture.session.running && fixture.session.reconnect_pending); // Noticed, and the reattach is not due yet.
		fixture.SendAndAssertAnswered("Sent before the reattach was due");
		fixture.SendAndAssertAnswered("Sent as the next message");
	}
}

UAM_TEST(AcpRemoteDropDuringProviderSetupStillDeliversTheFirstMessage)
{
	// The half-started provider either survives in the helper, or went away with it. The host returns while the message
	// still waits, or after the minute that a message never written is kept waiting.
	struct Case { bool provider_survives; bool returns_in_time; bool recovery_ended = false; };
	for (const Case& test : {Case{true, true}, Case{false, true}, Case{true, false}, Case{false, false}, Case{true, false, true}})
	for (const bool new_chat : {true, false})
	{
		const auto [provider_survives, returns_in_time, recovery_ended] = test;
		RemoteDropFixture fixture;
		if (new_chat)
		{
			fixture.session.session_id.clear();
			fixture.chat.native_session_id.clear();
			fixture.chat.messages.clear();
			UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.chat));
		}
		fixture.session.initialized = fixture.session.session_ready = false;
		fixture.session.lifecycle_state = "starting";
		fixture.session.initialize_request_id = 1;
		fixture.session.next_request_id = 2;
		fixture.session.pending_request_methods[1] = "initialize";
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.chat.id, "First message", &error));
		fixture.remote.AwaitSave();
		UAM_ASSERT(fixture.session.processing && fixture.session.prompt_request_id == 0 && fixture.chat.remote_prompt_delivery_id.empty());
		if (!provider_survives) fixture.RestartHelper();
		if (!returns_in_time) fixture.SetHostAway(true);
		fixture.DropConnection();
		if (!returns_in_time)
		{
			fixture.SpendTheReconnectMinute();
			fixture.SetHostAway(false);
		}
		if (recovery_ended)
		{
			// Without a reattach of its own, the next message's start has to find the half-started process.
			fixture.session.recovering_remote_process = fixture.session.reconnect_pending = false;
			fixture.chat.messages.pop_back();
			fixture.SendAndAssertAnswered("Sent after the recovery ended");
		}
		else if (returns_in_time) fixture.AssertAnswered("First message");
		else fixture.RetryAndAssertAnswered("First message");
		// The process that took the message was set up first; the half-started one never was.
		UAM_ASSERT_EQ(fixture.Launches(), 1);
		fixture.SendAndAssertAnswered("Sent as the next message");
	}
}

UAM_TEST(AcpRemoteMessageSentWhileTheHostIsAwayLeavesTheChatUsable)
{
	// The host returns while the message still waits, or after the minute that a message never written is kept waiting.
	for (const bool returns_in_time : {true, false})
	{
		RemoteDropFixture fixture;
		fixture.SetHostAway(true);
		fixture.DropConnection();
		UAM_ASSERT(fixture.PollUntil([&] { return fixture.session.reconnect_attempts >= 1; }));
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.chat.id, "Sent while the host was away", &error));
		const int attempts = fixture.session.reconnect_attempts;
		if (returns_in_time) UAM_ASSERT(fixture.PollUntil([&] { return fixture.session.reconnect_attempts >= attempts + 2; }));
		else fixture.SpendTheReconnectMinute();
		UAM_ASSERT_EQ(fixture.TimesReceived("Sent while the host was away"), 0);
		fixture.SetHostAway(false);
		if (returns_in_time) fixture.AssertAnswered("Sent while the host was away");
		else fixture.RetryAndAssertAnswered("Sent while the host was away");
		fixture.SendAndAssertAnswered("Sent as the next message");
	}
}

UAM_TEST(AcpRemoteMessageSentWhileTheHostRestartsLeavesTheChatUsable)
{
	RemoteDropFixture fixture;
	fixture.SetHostAway(true);
	fixture.DropConnection();
	UAM_ASSERT(fixture.PollUntil([&] { return fixture.session.reconnect_attempts >= 1; }));
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.chat.id, "Sent while the host restarted", &error));
	const int attempts = fixture.session.reconnect_attempts;
	UAM_ASSERT(fixture.PollUntil([&] { return fixture.session.reconnect_attempts >= attempts + 2; }));
	fixture.RestartHelper();
	fixture.SetHostAway(false);
	fixture.AssertAnswered("Sent while the host restarted");
	UAM_ASSERT_EQ(fixture.Launches(), 1);
	fixture.SendAndAssertAnswered("Sent as the next message");
	fixture.SendAndAssertAnswered("Sent as the last message");
}

UAM_TEST(AcpRemoteTurnLostWithItsHostLeavesTheChatUsable)
{
	RemoteDropFixture fixture;
	uam::AcpSessionState& session = fixture.session;
	fixture.chat.messages.push_back({.role = MessageRole::User, .content = "Message of the lost turn"});
	session.processing = true;
	session.lifecycle_state = "processing";
	session.turn_serial = 1;
	session.turn_first_user_message_index = session.turn_user_message_index = static_cast<int>(fixture.chat.messages.size()) - 1;
	session.prompt_request_id = 7;
	session.next_request_id = 8;
	session.pending_request_methods[7] = "session/prompt";
	session.recovering_remote_process = true;
	fixture.chat.remote_turn_reconnect_pending = true;
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.chat));
	fixture.RestartHelper();
	fixture.DropConnection();
	UAM_ASSERT(fixture.PollUntil([&] { return !session.processing; }));
	UAM_ASSERT_EQ(session.last_error, std::string("The remote turn no longer exists on the selected runner."));
	// Nothing is left to attach to. The provider had that message, so it is not sent again by itself.
	UAM_ASSERT(!session.recovering_remote_process && !session.recovering_remote_turn && !session.reconnect_pending);
	fixture.SendAndAssertAnswered("Sent after the turn was lost");
	fixture.SendAndAssertAnswered("Sent as the next message");
	UAM_ASSERT_EQ(fixture.TimesReceived("Message of the lost turn"), 0);
}

UAM_TEST(AcpRemoteProcessStillInTheChatFolderKeepsASecondProviderFromStarting)
{
	// The helper was restarted and forgot the provider, but the host still reports a process in the chat's folder.
	for (const bool message_waits : {false, true})
	{
		RemoteDropFixture fixture;
		fixture.process_check = "UAM_SESSION_PROCESS_RUNNING";
		fixture.SetHostAway(true);
		fixture.DropConnection();
		UAM_ASSERT(fixture.PollUntil([&] { return fixture.session.reconnect_attempts >= 2; }));
		std::string error;
		if (message_waits) UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.chat.id, "Sent beside the old process", &error));
		fixture.RestartHelper();
		fixture.SetHostAway(false);
		const int attempts = fixture.session.reconnect_attempts;
		UAM_ASSERT(fixture.PollUntil([&] { return fixture.Launches() > 0 || fixture.session.reconnect_attempts >= attempts + 3; }));
		UAM_ASSERT_EQ(fixture.Launches(), 0);
		UAM_ASSERT(fixture.chat.remote_process_exists);
		if (message_waits) continue;
		// Once that process has ended, the chat gets its new provider.
		fixture.process_check = std::string(uam::remote::kRemoteHelperNotRunningToken);
		fixture.SetHostAway(false);
		UAM_ASSERT(fixture.PollUntil([&] { return fixture.session.running && fixture.session.session_ready && !fixture.session.recovering_remote_process; }));
		UAM_ASSERT_EQ(fixture.Launches(), 1);
		fixture.SendAndAssertAnswered("Sent after the old process ended");
	}
}

UAM_TEST(AcpRemoteDropAsATurnEndsDoesNotReplayItsAnswerIntoTheNextTurn)
{
	const std::string answer = R"({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"private-native-session","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Previous answer."}}}})";
	const std::string result = R"({"jsonrpc":"2.0","id":7,"result":{"stopReason":"end_turn"}})";
	RemoteDropFixture fixture("while [ ! -e \"$UAM_TEST_HELPER_STARTED.go\" ]; do sleep 0.02; done; printf '%s\\n' '" + answer + "' '" + result +
	    "'; : > \"$UAM_TEST_HELPER_STARTED.done\"; ");
	uam::AcpSessionState& session = fixture.session;
	fixture.chat.messages.push_back({.role = MessageRole::User, .content = "Previous message"});
	session.processing = true;
	session.lifecycle_state = "processing";
	session.turn_serial = 1;
	session.turn_first_user_message_index = session.turn_user_message_index = static_cast<int>(fixture.chat.messages.size()) - 1;
	session.prompt_request_id = 7;
	session.next_request_id = 8;
	session.pending_request_methods[7] = "session/prompt";
	fixture.chat.remote_turn_reconnect_pending = true;
	UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, fixture.chat));
	// The finished turn's output arrived, and the connection dropped before the marker that confirms it.
	fixture.DropConnection();
	UAM_ASSERT(uam::io::WriteTextFile(fixture.remote.temp.root / "helper-started.go", ""));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!fs::exists(fixture.remote.temp.root / "helper-started.done") && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	session.stdout_buffer = answer + "\n" + result + "\n";
	for (int poll = 0; session.running && poll < 100; ++poll) (void)uam::PollAllAcpSessions(fixture.app);
	UAM_ASSERT(!session.processing && !session.running);
	UAM_ASSERT_EQ(fixture.chat.messages.back().content, std::string("Previous answer."));
	UAM_ASSERT_EQ(fixture.chat.remote_delivered_stdout_cursor, answer.size() + result.size() + 2);
	fixture.SendAndAssertAnswered("Sent after the turn ended");
	UAM_ASSERT_EQ(std::ranges::count(fixture.chat.messages, std::string("Previous answer."), &Message::content), 1);
	fixture.SendAndAssertAnswered("Sent as the next message");
}

UAM_TEST(AcpModelDiscoveryRefusesKnownIncompatibleVersionWithoutStartingASession)
{
	TempDir temp("uam-discovery-known-incompatible");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
	uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", "local")];
	version.provider_id = "opencode-cli";
	version.execution_host = app.settings.execution_hosts.front();
	version.checked = true;
	version.installed_version = "2.9.9";
	for (int request = 0; request < 3; ++request)
	{
		std::string error;
		UAM_ASSERT(!uam::StartEphemeralAcpModelDiscovery(app, "opencode-cli", temp.root.string(), "local", &error));
		UAM_ASSERT(error.find("has not been verified") != std::string::npos);
		UAM_ASSERT(app.model_discovery_chats.empty() && app.acp_sessions.empty());
	}
	// A failed check says nothing about the installation, so it does not refuse here.
	version.check_error = "The version check timed out.";
	version.installed_version.clear();
	std::string error;
	(void)uam::StartEphemeralAcpModelDiscovery(app, "opencode-cli", temp.root.string(), "local", &error);
	UAM_ASSERT(error.find("has not been verified") == std::string::npos);
	for (const std::unique_ptr<uam::AcpSessionState>& session : app.acp_sessions)
	{
		PlatformServicesFactory::Instance().process_service.StopStdioProcess(*session, true);
		PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(*session);
	}
}

UAM_TEST(AcpRemoteDiscoveryCleanupGivesUpAfterBoundedAttempts)
{
	TempDir temp("uam-remote-discovery-cleanup");
	const fs::path fake_ssh = temp.root / "ssh";
	UAM_ASSERT(uam::io::WriteTextFile(fake_ssh, "#!/bin/sh\nexit 255\n"));
	fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	ScopedEnvVar path("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
	ExecutionHost host;
	host.id = "private-host";
	host.transport = "ssh";
	host.ssh_alias = "private-test-host";
	host.platform = "linux";
	host.runner_status = "ready";
	host.runner_version = std::string(uam::constants::kAppVersion).substr(1);
	host.runner_protocol_version = 3;
	app.settings.execution_hosts.push_back(host);
	// A discovery whose proxy exited while the helper may still own its process: UAM reattaches only to stop it.
	ChatSession chat;
	chat.id = "model-discovery-private";
	chat.provider_id = "gemini-cli";
	chat.execution_host_id = host.id;
	chat.workspace_directory = temp.root.string();
	chat.memory_enabled = false; chat.memory_level = "off";
	chat.remote_process_exists = true;
	chat.remote_process_control_token = "private-discovery-authority";
	app.model_discovery_chats.push_back(std::move(chat));
	std::unique_ptr<uam::AcpSessionState> owned = std::make_unique<uam::AcpSessionState>();
	owned->chat_id = app.model_discovery_chats.front().id;
	owned->provider_id = "gemini-cli";
	owned->process_execution_host_id = host.id;
	owned->ephemeral_model_discovery = true;
	app.acp_sessions.push_back(std::move(owned));
	std::size_t launches = 0;
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	while (!app.model_discovery_chats.empty() && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::PollAllAcpSessions(app);
		if (!app.acp_sessions.empty())
			launches = std::max(launches, static_cast<std::size_t>(std::ranges::count_if(app.acp_sessions.front()->diagnostics,
			    [](const uam::AcpDiagnosticEntryState& entry) { return entry.event == "process_launch" && entry.reason == "started"; })));
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	for (const std::unique_ptr<uam::AcpSessionState>& session : app.acp_sessions)
	{
		PlatformServicesFactory::Instance().process_service.StopStdioProcess(*session, true);
		PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(*session);
	}
	UAM_ASSERT(app.model_discovery_chats.empty() && app.acp_sessions.empty());
	UAM_ASSERT_EQ(launches, std::size_t{3});
}

UAM_TEST(AcpUnreadyRemoteQueueAdmissionKeepsInputBudgetAndIntent)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	// The real private v3 proxy is connected while ACP session setup has not completed.
	session.session_ready = false;
	session.processing = true;
	session.prompt_request_id = 0;
	session.turn_serial = 7;
	session.queued_prompt = "First remote input awaits native readiness";
	chat.messages.push_back({.role = MessageRole::User, .content = session.queued_prompt, .acp_prompt_not_sent = true});
	session.turn_user_message_index = session.turn_first_user_message_index = 1;
	// The first raw input is deliberately unsaved: a queue journal cannot acknowledge it.
	UAM_ASSERT_EQ(session.remote_runner_protocol_version, 3);
	UAM_ASSERT(!uam::acp_detail::CanDeferRemotePromptAdmission(app, session, chat));
	const std::shared_ptr<PreparedChatSave> prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	std::string error;
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const bool accepted = uam::SendAcpPrompt(app, chat.id, "Future input while the remote native session is unready", &error);
	const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - started;
	publication.join();
	UAM_ASSERT(accepted);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT(!session.session_ready && session.processing && session.prompt_request_id == 0 && session.turn_serial == 7);
	UAM_ASSERT_EQ(session.queued_prompt, std::string("First remote input awaits native readiness"));
	UAM_ASSERT_EQ(session.queued_user_prompts.size(), std::size_t{1});
	UAM_ASSERT(!fs::exists(fixture.input_log));
	std::optional<bool> acknowledgement;
	UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [&acknowledgement](bool saved) { acknowledgement = saved; }));
	UAM_ASSERT(!acknowledgement.has_value());
	fixture.AwaitSave();
	UAM_ASSERT(acknowledgement.has_value() && *acknowledgement);
	const std::optional<ChatSession> receipt = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(receipt && receipt->messages.size() == 2 && receipt->acp_queued_prompts.size() == 1);
	UAM_ASSERT_EQ(receipt->messages[0].content, std::string("Previously saved remote history"));
	UAM_ASSERT_EQ(receipt->messages[1].content, session.queued_prompt);
	UAM_ASSERT(receipt->messages[1].acp_prompt_not_sent);
	UAM_ASSERT_EQ(receipt->acp_queued_prompts.front().text, std::string("Future input while the remote native session is unready"));
	UAM_ASSERT(!uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
	UAM_ASSERT(!fs::exists(fixture.input_log));
}

UAM_TEST(AcpUnreadyRemoteQueueReadyTransitionWaitsForFullReceipt)
{
	RemoteAdmissionFixture fixture;
	uam::AppState& app = fixture.app;
	uam::AcpSessionState& session = *fixture.session;
	ChatSession& chat = app.chats.front();
	// The real private v3 proxy is connected while ACP session setup has not completed.
	session.session_ready = false;
	session.processing = true;
	session.prompt_request_id = 0;
	session.turn_serial = 7;
	session.queued_prompt = "First remote input awaits native readiness";
	chat.messages.push_back({.role = MessageRole::User, .content = session.queued_prompt, .acp_prompt_not_sent = true});
	session.turn_user_message_index = session.turn_first_user_message_index = 1;
	// The first raw input is deliberately unsaved: a queue journal cannot acknowledge it.
	UAM_ASSERT_EQ(session.remote_runner_protocol_version, 3);
	UAM_ASSERT(!uam::acp_detail::CanDeferRemotePromptAdmission(app, session, chat));
	const std::shared_ptr<PreparedChatSave> prepared = ChatRepository::PrepareChatSave(app.data_root, chat);
	UAM_ASSERT(prepared);
	std::promise<void> entered;
	std::future<void> locked = entered.get_future();
	std::jthread publication([&entered, prepared]()
	{
		(void)ChatRepository::PublishPreparedChatSave(prepared, true, nullptr, [&entered]()
		{
			entered.set_value();
			std::this_thread::sleep_for(std::chrono::milliseconds(350));
			return false;
		});
	});
	UAM_ASSERT(locked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
	std::string error;
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const bool accepted = uam::SendAcpPrompt(app, chat.id, "Future input while the remote native session is unready", &error);
	const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - started;
	session.session_ready = true;
	UAM_ASSERT(!uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
	UAM_ASSERT(!uam::DrainNextQueuedAcpUserPrompt(app, session, chat));
	UAM_ASSERT(!fs::exists(fixture.input_log));
	publication.join();
	UAM_ASSERT(accepted);
	UAM_ASSERT(elapsed <= std::chrono::milliseconds(100));
	UAM_ASSERT(session.session_ready && session.processing && session.prompt_request_id == 0 && session.turn_serial == 7);
	UAM_ASSERT_EQ(session.queued_prompt, std::string("First remote input awaits native readiness"));
	UAM_ASSERT_EQ(session.queued_user_prompts.size(), std::size_t{1});
	UAM_ASSERT(!fs::exists(fixture.input_log));
	std::optional<bool> acknowledgement;
	UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [&acknowledgement](bool saved) { acknowledgement = saved; }));
	UAM_ASSERT(!acknowledgement.has_value());
	fixture.AwaitSave();
	UAM_ASSERT(acknowledgement.has_value() && *acknowledgement);
	const std::optional<ChatSession> receipt = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(receipt && receipt->messages.size() == 2 && receipt->acp_queued_prompts.size() == 1);
	UAM_ASSERT_EQ(receipt->messages[0].content, std::string("Previously saved remote history"));
	UAM_ASSERT_EQ(receipt->messages[1].content, session.queued_prompt);
	UAM_ASSERT(receipt->messages[1].acp_prompt_not_sent);
	UAM_ASSERT_EQ(receipt->acp_queued_prompts.front().text, std::string("Future input while the remote native session is unready"));
	UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
	fixture.AwaitSave();
	fixture.AwaitInput();
	const std::string input = ReadFile(fixture.input_log);
	UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
	UAM_ASSERT(input.find("First remote input awaits native readiness") != std::string::npos);
	UAM_ASSERT(input.find("Future input while the remote native session is unready") == std::string::npos);
	UAM_ASSERT_EQ(session.queued_user_prompts.size(), std::size_t{1});
}

namespace
{
	void CheckUnreadyRemoteQueueRevocation(int mutation)
	{
		RemoteAdmissionFixture fixture;
		uam::AppState& app = fixture.app;
		uam::AcpSessionState& session = *fixture.session;
		ChatSession& chat = app.chats.front();
		session.session_ready = false;
		session.processing = true;
		session.prompt_request_id = 0;
		session.turn_serial = 7;
		session.queued_prompt = "Uncommitted initial remote input";
		chat.messages.push_back({.role = MessageRole::User, .content = session.queued_prompt, .acp_prompt_not_sent = true});
		session.turn_user_message_index = session.turn_first_user_message_index = 1;
		std::string error;
		const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Retained future remote input", &error));
		UAM_ASSERT(std::chrono::steady_clock::now() - started <= std::chrono::milliseconds(100));
		UAM_ASSERT_EQ(session.queued_user_prompts.size(), std::size_t{1});
		const std::string id = session.queued_user_prompts.front().id;
		const int revision = session.queued_user_prompts.front().revision;
		std::optional<bool> acknowledgement;
		int callback_count = 0;
		UAM_ASSERT(uam::DeferChatSaveResult(app, chat.id, [&acknowledgement, &callback_count](bool saved) { ++callback_count; acknowledgement = saved; }));
		const fs::path retained_root = fixture.temp.root / "retained-data";
		if (mutation == 0)
		{
			fs::rename(app.data_root, retained_root);
			UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "Private unavailable remote storage"));
		}
		if (mutation == 1) app.settings.execution_hosts.back().ssh_alias = "changed-private-connection";
		if (mutation == 2) UAM_ASSERT(uam::CancelAcpTurn(app, chat.id, &error, true, true));
		if (mutation == 3) fixture.RestartProxyAttached();
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!acknowledgement.has_value() && std::chrono::steady_clock::now() < deadline)
		{
			const std::chrono::steady_clock::time_point tick = std::chrono::steady_clock::now();
			(void)uam::FlushPendingChatSaves(app);
			UAM_ASSERT(std::chrono::steady_clock::now() - tick <= std::chrono::milliseconds(100));
			std::this_thread::yield();
		}
		UAM_ASSERT(acknowledgement.has_value());
		UAM_ASSERT_EQ(*acknowledgement, mutation != 0);
		UAM_ASSERT_EQ(callback_count, 1);
		UAM_ASSERT_EQ(session.queued_user_prompts.size(), std::size_t{1});
		UAM_ASSERT_EQ(session.queued_user_prompts.front().id, id);
		UAM_ASSERT_EQ(session.queued_user_prompts.front().revision, revision);
		UAM_ASSERT(session.queue_held);
		UAM_ASSERT(chat.messages[1].acp_prompt_not_sent);
		if (mutation == 3)
		{
			UAM_ASSERT(session.processing && session.queued_prompt == "Uncommitted initial remote input" && session.turn_serial == 7);
			UAM_ASSERT(!chat.messages[1].interrupted);
		}
		else UAM_ASSERT(!session.processing && session.queued_prompt.empty());
		if (mutation == 0)
		{
			fs::remove(app.data_root);
			fs::rename(retained_root, app.data_root);
		}
		fixture.AwaitSave();
		session.session_ready = true;
		if (mutation != 3) UAM_ASSERT(!uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
		const std::string provider_input = fs::exists(fixture.input_log) ? ReadFile(fixture.input_log) : "";
		UAM_ASSERT(provider_input.find("session/prompt") == std::string::npos);
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(saved && saved->messages.size() == 2 && saved->acp_queued_prompts.size() == 1);
		UAM_ASSERT(saved->messages[1].acp_prompt_not_sent);
		UAM_ASSERT_EQ(saved->messages[1].interrupted, mutation == 0 || mutation == 1);
		UAM_ASSERT_EQ(callback_count, 1);
		UAM_ASSERT_EQ(saved->messages[1].content, std::string("Uncommitted initial remote input"));
		UAM_ASSERT_EQ(saved->acp_queued_prompts.front().id, id);
		UAM_ASSERT_EQ(saved->acp_queued_prompts.front().revision, revision);
	}
}

UAM_TEST(AcpUnreadyRemoteQueueFailureRetainsFirstAndFutureIntent)
{
	CheckUnreadyRemoteQueueRevocation(0);
}
UAM_TEST(AcpUnreadyRemoteQueueRejectsChangedHostWithoutReplay)
{
	CheckUnreadyRemoteQueueRevocation(1);
}
UAM_TEST(AcpUnreadyRemoteQueueCancelPreservesFutureIntent)
{
	CheckUnreadyRemoteQueueRevocation(2);
}

UAM_TEST(AcpUnreadyRemoteQueueReplacementProcessKeepsCurrentTurn)
{
	CheckUnreadyRemoteQueueRevocation(3);
}

#endif

UAM_TEST(OpenCodeAdvertisedModelResolutionPreservesExactIdsAndRejectsAmbiguousAliases)
{
	uam::AcpSessionState session;
	session.provider_id = uam::provider_ids::kOpenCodeCli;
	session.available_config_options.push_back({.id = "model", .category = "model", .choices = {{"example-provider/normal", "Normal", ""}}});
	std::string error;
	UAM_ASSERT_EQ(uam::acp_models::ResolveAdvertisedModelId(session, "example-provider/Normal", error).value_or(""), "example-provider/normal");
	UAM_ASSERT(error.empty());
	session.current_model_id = "example-provider/Normal"; // Optimistic state is not proof that this native ID exists.
	UAM_ASSERT_EQ(uam::acp_models::ResolveAdvertisedModelId(session, "example-provider/Normal", error).value_or(""), "example-provider/normal");
	session.available_config_options.front().choices.push_back({"example-provider/NORMAL", "Other native ID", ""});
	UAM_ASSERT(!uam::acp_models::ResolveAdvertisedModelId(session, "example-provider/Normal", error));
	UAM_ASSERT(error.find("multiple provider models") != std::string::npos);
	UAM_ASSERT_EQ(uam::acp_models::ResolveAdvertisedModelId(session, "example-provider/NORMAL", error).value_or(""), "example-provider/NORMAL");
	UAM_ASSERT(error.empty());
	UAM_ASSERT(!uam::acp_models::ResolveAdvertisedModelId(session, "example-provider/Pro", error));
	UAM_ASSERT(error.find("no longer offers") != std::string::npos);
	session.provider_id = uam::provider_ids::kGeminiCli;
	session.current_model_id.clear();
	UAM_ASSERT(!uam::acp_models::ResolveAdvertisedModelId(session, "example-provider/Normal", error));
	session.available_config_options.clear();
	session.provider_id = uam::provider_ids::kOpenCodeCli;
	session.available_models.push_back({.id = "example-provider/normal", .name = "Normal"});
	UAM_ASSERT_EQ(uam::acp_models::ResolveAdvertisedModelId(session, "example-provider/Normal", error).value_or(""), "example-provider/normal");
	session.provider_id = uam::provider_ids::kGeminiCli;
	UAM_ASSERT_EQ(uam::acp_models::ResolveAdvertisedModelId(session, "custom-native-model", error).value_or(""), "custom-native-model");
}

UAM_TEST(OpenCodeStartupRepairsUniqueAdvertisedModelCasingBeforeFirstPrompt)
{
	ChatSession chat;
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.model_id = "example-provider/Normal";
	uam::AcpSessionState session;
	session.provider_id = chat.provider_id;
	session.running = true;
	session.session_ready = true;
	session.session_id = "native-model-casing";
	session.current_model_id = "example-provider/normal";
	session.goal_turn_model_id = chat.model_id;
	session.available_config_options.push_back({.id = "model", .category = "model", .choices = {{"example-provider/normal", "Normal", ""}}});
	UAM_ASSERT(!uam::acp_detail::SendStartupModelIfNeeded(session, chat));
	UAM_ASSERT_EQ(chat.model_id, "example-provider/normal");
	UAM_ASSERT(session.last_error.empty());
	UAM_ASSERT_EQ(session.next_request_id, 1);
	UAM_ASSERT_EQ(session.goal_turn_model_id, "example-provider/normal");
	chat.model_id = "ordinary-chat-model";
	session.goal_turn_model_id = "example-provider/Normal";
	session.goal_turn_kind = "review";
	session.goal_review_turn = true;
	UAM_ASSERT(!uam::acp_detail::SendStartupModelIfNeeded(session, chat));
	UAM_ASSERT_EQ(session.goal_turn_model_id, "example-provider/normal");
	UAM_ASSERT_EQ(chat.model_id, "ordinary-chat-model");
}

UAM_TEST(OptInRealRemoteOpenCodeFirstMessageUsesFullSetupAndRepairsSavedModel)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_OPENCODE_CLI
	const std::optional<std::string> alias = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_OPENCODE_FIRST_MESSAGE_ALIAS");
	const std::optional<std::string> workspace = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_OPENCODE_FIRST_MESSAGE_WORKSPACE");
	const std::optional<std::string> executable = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_OPENCODE_FIRST_MESSAGE_EXECUTABLE");
	const std::optional<std::string> resources = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_OPENCODE_FIRST_MESSAGE_RESOURCES");
	const std::optional<std::string> saved_model = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_OPENCODE_SAVED_MODEL");
	const std::optional<std::string> expected_model = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_OPENCODE_EXPECTED_MODEL");
	if (!alias || !workspace || !executable || !resources || !saved_model || !expected_model) return;
	TempDir temp("uam-real-remote-first-message");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ProviderProfile* profile = ProviderProfileStore::FindById(app.provider_profiles, uam::provider_ids::kOpenCodeCli);
	UAM_ASSERT(profile != nullptr);
	profile->interactive_command = *executable;
	app.settings.central_provider_configuration.enabled = true;
	app.settings.central_provider_configuration.instructions = uam::io::ReadTextFile(fs::path(*resources) / "AGENTS.md");
	app.settings.central_provider_configuration.skill_directories = {(fs::path(*resources) / "skills").string()};
	UAM_ASSERT(!app.settings.central_provider_configuration.instructions.empty());
	ExecutionHost host;
	host.id = "private-real-first-message-host";
	host.transport = "ssh";
	host.ssh_alias = *alias;
	host.platform = "linux";
	host.runner_directory = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_OPENCODE_RUNNER_DIRECTORY").value_or("");
	host.runner_status = "ready";
	host.runner_version = std::string(uam::constants::kAppVersion).substr(1);
	host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
	app.settings.execution_hosts = {host};
	uam::execution_hosts::Normalize(app.settings.execution_hosts);
	ChatSession chat;
	chat.id = "real-first-message-" + temp.root.filename().string();
	chat.provider_id = uam::provider_ids::kOpenCodeCli;
	chat.execution_host_id = host.id;
	chat.workspace_directory = *workspace;
	chat.model_id = *saved_model;
	chat.approval_mode = "default";
	chat.command_safety_tier = "yolo";
	chat.uam_agent_id = "build";
	app.chats.push_back(chat);
	struct Cleanup
	{
		uam::AppState& app;
		std::string chat_id;
		~Cleanup()
		{
			(void)uam::StopAcpSession(app, chat_id);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (!app.pending_acp_remote_stops.empty() && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::FlushPendingChatSaves(app);
				(void)uam::PollAllAcpSessions(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
		}
	} cleanup{app, chat.id};
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Respond with the single word OK. Do not use any tools.", {}, {}, false, &error));
	uam::AcpSessionState* session = nullptr;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
	while (std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::FlushPendingChatSaves(app);
		(void)uam::PollAllAcpSessions(app);
		if (!app.acp_sessions.empty())
		{
			session = app.acp_sessions.front().get();
			if (!session->last_error.empty() || (session->session_ready && !session->processing && session->prompt_request_id == 0)) break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(session != nullptr);
	UAM_ASSERT(session->last_error.empty());
	UAM_ASSERT(session->session_ready && !session->processing && session->prompt_request_id == 0);
	UAM_ASSERT_EQ(app.chats.front().model_id, *expected_model);
	int users = 0, assistants = 0;
	for (const Message& message : app.chats.front().messages)
	{
		users += message.role == MessageRole::User;
		assistants += message.role == MessageRole::Assistant;
		UAM_ASSERT(!message.acp_prompt_not_sent && !message.interrupted);
	}
	UAM_ASSERT_EQ(users, 1);
	UAM_ASSERT_EQ(assistants, 1);
	UAM_ASSERT(!app.chats.front().messages.back().content.empty());
	UAM_ASSERT(app.chats.front().acp_queued_prompts.empty());
	UAM_ASSERT(session->provider_configuration_directory.filename() != "");
	const nlohmann::json manifest = nlohmann::json::parse(uam::io::ReadTextFile(session->provider_configuration_directory / "owner.json"));
	UAM_ASSERT(!manifest.value("mcpOnly", true));
	UAM_ASSERT(manifest["files"].size() >= 12);
#endif
}


UAM_TEST(OptInRealRemoteWindowsCodexCompletesPromptAfterIdleResume)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_CODEX_CLI
	const std::optional<std::string> alias = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_CODEX_RESUME_ALIAS");
	const std::optional<std::string> workspace = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_CODEX_RESUME_WORKSPACE");
	const std::optional<std::string> resources = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_CODEX_RESUME_RESOURCES");
	if (!alias || !workspace || !resources) return;
	TempDir temp("uam-real-windows-codex-resume");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ProviderProfile* profile = ProviderProfileStore::FindById(app.provider_profiles, uam::provider_ids::kCodexCli);
	UAM_ASSERT(profile != nullptr);
	// Codex uses its configured home; this read-only private-workspace test leaves new synthetic provider history.
	app.settings.central_provider_configuration.enabled = true;
	app.settings.central_provider_configuration.instructions = uam::io::ReadTextFile(fs::path(*resources) / "AGENTS.md");
	app.settings.central_provider_configuration.skill_directories = {(fs::path(*resources) / "skills").string()};
	UAM_ASSERT(!app.settings.central_provider_configuration.instructions.empty());
	ExecutionHost host;
	host.id = "private-real-windows-codex-resume-host";
	host.transport = "ssh";
	host.ssh_alias = *alias;
	host.platform = "windows";
	host.runner_directory = uam::env::GetNonEmptyString("UAM_REAL_REMOTE_CODEX_RESUME_RUNNER_DIRECTORY").value_or("");
	host.runner_status = "ready";
	host.runner_version = std::string(uam::constants::kAppVersion).substr(1);
	host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
	app.settings.execution_hosts = {host};
	uam::execution_hosts::Normalize(app.settings.execution_hosts);
	ChatSession chat;
	chat.id = "chat-real-windows-codex-resume-" + temp.root.filename().string();
	chat.provider_id = uam::provider_ids::kCodexCli;
	chat.execution_host_id = host.id;
	chat.workspace_directory = *workspace;
	chat.model_id = "gpt-6.1-sol";
	chat.reasoning_effort = "medium";
	chat.service_tier = "priority";
	chat.service_tier_explicit = true;
	chat.approval_mode = "default";
	chat.command_safety_tier = "safe";
	chat.uam_agent_id = "plan";
	app.chats.push_back(chat);
	struct Cleanup
	{
		uam::AppState& app;
		std::string chat_id;
		~Cleanup()
		{
			(void)uam::StopAcpSession(app, chat_id);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
			while (!app.pending_acp_remote_stops.empty() && std::chrono::steady_clock::now() < deadline)
			{
				(void)uam::FlushPendingChatSaves(app);
				(void)uam::PollAllAcpSessions(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
		}
	} cleanup{app, chat.id};
	const auto wait_for_turn = [&]()
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
		while (std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::FlushPendingChatSaves(app);
			(void)uam::PollAllAcpSessions(app);
			uam::AcpSessionState* current = uam::FindAcpSessionForChat(app, chat.id);
			if (current != nullptr)
			{
				UAM_ASSERT(!current->waiting_for_permission && !current->waiting_for_user_input);
				UAM_ASSERT(current->last_error.empty());
				if (current->session_ready && !current->processing && current->prompt_request_id == 0)
				{
					UAM_ASSERT_EQ(current->active_uam_agent_workspace_access, std::string("read"));
					return;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		UAM_ASSERT(false);
	};
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Respond with the single word OK. Do not use any tools.", {}, {}, false, &error));
	wait_for_turn();
	const std::string native_id = app.chats.front().native_session_id;
	UAM_ASSERT(!native_id.empty());
	(void)uam::StopAcpSession(app, chat.id, uam::AcpStopPurpose::Timeout);
	const auto stop_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (std::chrono::steady_clock::now() < stop_deadline)
	{
		(void)uam::FlushPendingChatSaves(app);
		(void)uam::PollAllAcpSessions(app);
		const uam::AcpSessionState* current = uam::FindAcpSessionForChat(app, chat.id);
		if (app.pending_acp_remote_stops.empty() && (current == nullptr || !current->running)) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(app.pending_acp_remote_stops.empty());
	const uam::AcpSessionState* stopped = uam::FindAcpSessionForChat(app, chat.id);
	UAM_ASSERT(stopped == nullptr || !stopped->running);
	UAM_ASSERT_EQ(app.chats.front().native_session_id, native_id);
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Respond with the single word READY. Do not use any tools.", {}, {}, false, &error));
	wait_for_turn();
	UAM_ASSERT_EQ(app.chats.front().native_session_id, native_id);
	int users = 0, assistants = 0;
	for (const Message& message : app.chats.front().messages)
	{
		users += message.role == MessageRole::User;
		assistants += message.role == MessageRole::Assistant;
		UAM_ASSERT(!message.acp_prompt_not_sent && !message.interrupted);
		if (message.role == MessageRole::Assistant) UAM_ASSERT(!message.content.empty());
	}
	UAM_ASSERT_EQ(users, 2);
	UAM_ASSERT_EQ(assistants, 2);
	UAM_ASSERT(app.chats.front().acp_queued_prompts.empty());
#endif
}

UAM_TEST(RemoteMemoryDetailReferencesAreReadableScopedAndEvidenceFree)
{
	TempDir temp("uam-remote-memory-details");
	const fs::path workspace = fs::canonical(temp.root);
	const fs::path entry = workspace / ".UAM/Lessons/User_Lessons/lesson.md";
	UAM_ASSERT(uam::io::WriteTextFile(entry, "## Memory\nKeep tests.\n\n## Evidence\nREMOTE_DETAIL_é"));
	uam::remote::RunnerState state;
	const auto call = [&](const nlohmann::json& request) { return uam::remote::HandleRunnerRequest(request, "4.11.0", &state); };
	const nlohmann::json response = call({{"id", "details"}, {"type", "context.memory"}, {"workspace", uam::paths::Utf8PathString(workspace)}, {"budget", 512}, {"detailReferences", true}});
	UAM_ASSERT(response.value("ok", false));
	const std::string text = response["result"].value("text", "");
	UAM_ASSERT(text.find("Keep tests.") != std::string::npos);
	UAM_ASSERT(text.find("REMOTE_DETAIL") == std::string::npos);
	UAM_ASSERT(text.find("## Evidence") == std::string::npos);
	UAM_ASSERT(text.size() <= 512);
	const std::size_t start = text.find(" [details: ");
	UAM_ASSERT(start != std::string::npos);
	const std::string path = text.substr(start + 11, text.find(']', start) - start - 11);
	const nlohmann::json read = call({{"id", "read-detail"}, {"type", "workspace.file.read"}, {"workspace", uam::paths::Utf8PathString(workspace)}, {"path", path}});
	UAM_ASSERT(read.value("ok", false));
	std::string detail;
	UAM_ASSERT(uam::base64::Decode(read["result"].value("dataBase64", ""), detail));
	UAM_ASSERT(detail.find("REMOTE_DETAIL_é") != std::string::npos);
	UAM_ASSERT(!call({{"id", "foreign"}, {"type", "workspace.file.read"}, {"workspace", uam::paths::Utf8PathString(workspace)}, {"path", "../foreign.md"}}).value("ok", true));
	UAM_ASSERT(!call({{"id", "invalid"}, {"type", "context.memory"}, {"workspace", uam::paths::Utf8PathString(workspace)}, {"budget", 512}, {"detailReferences", "yes"}}).value("ok", true));
#if !defined(_WIN32)
	fs::create_symlink(entry, entry.parent_path() / "linked.md");
	UAM_ASSERT(!call({{"id", "linked"}, {"type", "context.memory"}, {"workspace", uam::paths::Utf8PathString(workspace)}, {"budget", 512}, {"detailReferences", true}}).value("ok", true));
#endif
}

UAM_TEST(RemoteMemoryOptionalReferencesNeverDisplaceFactsOrOverflowTheBudget)
{
	TempDir temp("uam-remote-memory-facts-first");
	fs::path workspace = fs::canonical(temp.root);
	for (int index = 0; index < 5; ++index) workspace /= std::string(95, 'w');
	const fs::path directory = workspace / ".UAM/Lessons/User_Lessons";
	for (int index = 0; index < 2; ++index)
		UAM_ASSERT(uam::io::WriteTextFile(directory / (std::to_string(index) + ".md"), "## Memory\nFact" + std::to_string(index) + std::string(195, 'f') + "\n## Evidence\nNOT_INLINE"));
	uam::remote::RunnerState state;
	const auto read = [&](bool references)
	{
		return uam::remote::HandleRunnerRequest({{"id", "facts"}, {"type", "context.memory"},
		    {"workspace", uam::paths::Utf8PathString(workspace)}, {"budget", 512}, {"detailReferences", references}}, "4.11.0", &state);
	};
	const nlohmann::json fallback = read(false);
	const nlohmann::json progressive = read(true);
	UAM_ASSERT(fallback.value("ok", false) && progressive.value("ok", false));
	const std::string facts = progressive["result"].value("text", "");
	UAM_ASSERT_EQ(facts, fallback["result"].value("text", ""));
	UAM_ASSERT(facts.find("Fact0") != std::string::npos && facts.find("Fact1") != std::string::npos);
	UAM_ASSERT(facts.find("NOT_INLINE") == std::string::npos);
	UAM_ASSERT(facts.size() <= 512);
}

#if !defined(_WIN32)
UAM_TEST(RemoteMemoryDetailReferenceRejectsLineBreakFilenameWithoutDroppingFact)
{
	TempDir temp("uam-remote-memory-reference-injection");
	const fs::path workspace = fs::canonical(temp.root);
	UAM_ASSERT(uam::io::WriteTextFile(workspace / ".UAM/Lessons/User_Lessons/unsafe\nname.md", "## Memory\nFirst fact.\nSecond fact.\n## Evidence\nNOT_INLINE"));
	uam::remote::RunnerState state;
	const nlohmann::json response = uam::remote::HandleRunnerRequest({{"id", "unsafe-reference"}, {"type", "context.memory"},
	    {"workspace", uam::paths::Utf8PathString(workspace)}, {"budget", 512}, {"detailReferences", true}}, "4.11.0", &state);
	UAM_ASSERT(response.value("ok", false));
	UAM_ASSERT_EQ(response["result"].value("text", ""), "- First fact. Second fact.\n");
}
#endif


UAM_TEST(RemoteConfigurationRequiredThinkingAndFastRejectOlderSameProtocolHelpers)
{
	TempDir temp("uam-required-native-options");
	auto& service = PlatformServicesFactory::Instance().process_service;
	for (const std::string provider : {"gemini-cli", "claude-cli"})
	for (const bool available : {false, true})
	{
		const auto log = temp.root / (provider + (available ? "-new.jsonl" : "-old.jsonl"));
		ScopedEnvVar log_env("UAM_TEST_CREATE_LOG", log.string());
		ScopedEnvVar mode_env("UAM_TEST_CREATE_MODE", available ? "healthy" : provider == "gemini-cli" ? "old-gemini-options" : "old-claude-options");
		nlohmann::json manifest{{"format", 1}, {"mcpOnly", true}, {"files", nlohmann::json::object()}};
		if (provider == "gemini-cli") manifest["geminiThinking"] = {{"model", "gemini-3.1-pro-preview"}, {"effort", "high"}, {"cliVersion", "0.64.0"}};
		else manifest["claudeTerminalFastMode"] = false; // An explicit Standard override is required too.
		const auto source = temp.root / uam::provider_setup::Digest(manifest.dump());
		std::vector<std::string> missing; std::string error;
		UAM_ASSERT(uam::provider_setup::Prepare(source, manifest, missing, error));
		uam::remote::RunnerClient client(service, {service.ResolveCurrentExecutablePath().string(), "--uam-test-remote-opencode-create"}, "development", uam::remote::kRunnerProtocolVersion);
		UAM_ASSERT_EQ(client.InstallProviderConfiguration(source, temp.root / "target", &error), available);
		if (!available) UAM_ASSERT(error.find("Update the SSH helper") != std::string::npos);
		client.Disconnect();
		std::istringstream requests(ReadFile(log)); std::string line; int prepares = 0;
		while (std::getline(requests, line)) if (nlohmann::json::parse(line).value("type", "") == "configuration.prepare") ++prepares;
		UAM_ASSERT_EQ(prepares, available ? 1 : 0);
	}
}

UAM_TEST(RemoteHostOnlyConfigurationRequiresACapableHelper)
{
	auto& service = PlatformServicesFactory::Instance().process_service;
	for (const bool available : {true, false})
	{
		TempDir temp("uam-host-only-old-helper");
		ScopedEnvVar log_env("UAM_TEST_CREATE_LOG", (temp.root / "requests.jsonl").string());
		ScopedEnvVar mode_env("UAM_TEST_CREATE_MODE", available ? "healthy" : "old-host-instructions");
		nlohmann::json manifest{{"format", 1}, {"mcpOnly", false}, {"hostInstructionsOnly", true}, {"files", nlohmann::json::object()}};
		const auto source = temp.root / uam::provider_setup::Digest(manifest.dump());
		std::vector<std::string> missing; std::string error;
		UAM_ASSERT(uam::provider_setup::Prepare(source, manifest, missing, error));
		uam::remote::RunnerClient client(service, {service.ResolveCurrentExecutablePath().string(), "--uam-test-remote-opencode-create"}, "development", uam::remote::kRunnerProtocolVersion);
		UAM_ASSERT_EQ(client.InstallProviderConfiguration(source, temp.root / "target", &error), available);
		if (!available) UAM_ASSERT(error.find("Update the SSH helper") != std::string::npos);
	}
}

UAM_TEST(RemoteConfigurationDefaultStillWorksWithoutOptionalThinkingCapability)
{
	TempDir temp("uam-default-native-options-old-helper");
	auto& service = PlatformServicesFactory::Instance().process_service;
	ScopedEnvVar log_env("UAM_TEST_CREATE_LOG", (temp.root / "requests.jsonl").string());
	ScopedEnvVar mode_env("UAM_TEST_CREATE_MODE", "old-gemini-options");
	nlohmann::json manifest{{"format", 1}, {"mcpOnly", true}, {"files", nlohmann::json::object()}};
	const auto source = temp.root / uam::provider_setup::Digest(manifest.dump());
	std::vector<std::string> missing; std::string error;
	UAM_ASSERT(uam::provider_setup::Prepare(source, manifest, missing, error));
	uam::remote::RunnerClient client(service, {service.ResolveCurrentExecutablePath().string(), "--uam-test-remote-opencode-create"}, "development", uam::remote::kRunnerProtocolVersion);
	UAM_ASSERT(client.InstallProviderConfiguration(source, temp.root / "target", &error));
}


#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && (defined(__APPLE__) || defined(__linux__))
UAM_TEST(AcpRemoteNativeMarkerFailurePreservesUnrelatedRpcRequest)
{
	{
		// Constructed admission-policy fixture with an actual private runner/proxy.
		// Native startup/UUID/image/ACK proof belongs to the separate joined Send test.
		RemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& session = *fixture.session;
		auto& chat = app.chats.front();
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		chat.provider_id = session.provider_id = "claude-cli";
		session.protocol_kind = "claude-code-stream-json";
		UAM_ASSERT(!chat.small_model_mode); // Exercise only the ordinary deferred marker boundary.
		// An owned remote launch: matching process authority and known Default launch options.
		chat.remote_process_exists = true;
		chat.remote_process_control_token = fixture.token;
		session.launch_model_options_captured = true;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Native input must retain unrelated RPC state on save failure.", &error));
		fixture.AwaitSave();
		UAM_ASSERT(error.empty() && uam::acp_detail::AcpSessionCanSendQueuedPrompt(session));
		UAM_ASSERT(uam::acp_detail::CanDeferRemotePromptAdmission(app, session, chat));
		UAM_ASSERT(!session.pending_prompt_delivery && session.prompt_request_id == 0);
		UAM_ASSERT(!fs::exists(fixture.input_log));
		// A valid, distinct constructed response-correlation record; it grants no
		// process/native/delivery authority and is not a fabricated native method.
		uam::AcpRemotePendingRequestState unrelated;
		unrelated.request_id = 100001;
		unrelated.method = "model/list";
		unrelated.turn_serial = session.turn_serial;
		chat.remote_pending_requests.push_back(unrelated);
		session.pending_request_methods[unrelated.request_id] = unrelated.method;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		const auto prior_requests = chat.remote_pending_requests;
		const auto primary = AppPaths::UamChatFilePath(app.data_root, chat.id);
		const auto prior_primary = ReadFile(primary);
		const auto prior_messages = chat.messages;
		const auto prior_native = chat.native_session_id;
		const auto real_root = app.data_root;
		app.data_root = fixture.temp.root / "blocked-native-marker-storage";
		UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "This private storage root is a regular file."));
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty());
		UAM_ASSERT(uam::acp_detail::AcpSessionCanSendQueuedPrompt(session));
		UAM_ASSERT(uam::acp_detail::CanDeferRemotePromptAdmission(app, session, chat));
		UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
		{
			UAM_ASSERT(session.pending_prompt_delivery);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (session.pending_prompt_delivery && std::chrono::steady_clock::now() < deadline)
			{
				uam::FlushPendingChatSaves(app);
				(void)uam::acp_detail::SendQueuedPromptIfReady(app, session, chat);
				std::this_thread::yield();
			}
			UAM_ASSERT(!session.pending_prompt_delivery);
			UAM_ASSERT_EQ(session.last_error, std::string("The remote prompt was not sent because UAM could not confirm it was saved."));
			UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
		}
		UAM_ASSERT_EQ(chat.remote_pending_requests, prior_requests);
		UAM_ASSERT_EQ(session.pending_request_methods.at(unrelated.request_id), unrelated.method);
		UAM_ASSERT_EQ(session.prompt_request_id, 0);
		UAM_ASSERT(chat.remote_prompt_delivery_id.empty() && chat.remote_prompt_delivery_payload.empty());
		UAM_ASSERT(!fs::exists(fixture.input_log));
		UAM_ASSERT_EQ(ReadFile(primary), prior_primary);
		UAM_ASSERT_EQ(chat.native_session_id, prior_native);
		UAM_ASSERT_EQ(chat.messages.size(), prior_messages.size());
		for (std::size_t index = 0; index < prior_messages.size(); ++index)
		{
			UAM_ASSERT_EQ(chat.messages[index].role, prior_messages[index].role);
			UAM_ASSERT_EQ(chat.messages[index].content, prior_messages[index].content);
			UAM_ASSERT_EQ(chat.messages[index].attachments, prior_messages[index].attachments);
		}
		// The unwritten prompt returns as unsent; no hidden prepared head keeps the queue held.
		UAM_ASSERT(chat.acp_queued_prompts.empty() && chat.acp_dispatched_queued_prompt_count == 0);
		UAM_ASSERT(chat.messages.back().interrupted && !chat.acp_queue_held && !session.queue_held);
		// Drain the real failed publication before returning the private root to
		// normal storage. No Send/dispatch is repeated to manufacture success.
		app.data_root = real_root;
		(void)uam::FlushPendingChatSaves(app, true);
		UAM_ASSERT(app.pending_chat_save_at_by_chat_id.empty() && app.pending_chat_save_tasks.empty());
		UAM_ASSERT_EQ(chat.remote_pending_requests, prior_requests);
		UAM_ASSERT(!fs::exists(fixture.input_log));
	}
}
#endif

#if UAM_ENABLE_RUNTIME_CODEX_CLI && (defined(__APPLE__) || defined(__linux__))
UAM_TEST(AcpRemoteMessageAfterAStoppedGoalReviewLeavesThePrivateSessionBeforeTheRelaunch)
{
	// The relaunch must take the launch checks of the chat's own thread, so the private mark ends with the old process (#1334).
	RemoteAdmissionFixture fixture;
	auto& app = fixture.app;
	auto& session = *fixture.session;
	auto& chat = app.chats.front();
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	chat.provider_id = session.provider_id = "codex-cli";
	session.protocol_kind = "codex-app-server";
	chat.native_session_id = "11111111-1111-4111-8111-111111111111";
	session.session_id = session.codex_thread_id = "22222222-2222-4222-8222-222222222222";
	session.goal_internal_session = true;
	chat.remote_process_exists = true;
	chat.remote_process_control_token = fixture.token;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "What did we agree on earlier?", &error));
	UAM_ASSERT(chat.remote_restart_pending && session.remote_stop_pending);
	UAM_ASSERT_EQ(chat.acp_queued_prompts.size(), std::size_t{1});
	for (int i = 0; i < 1000 && session.remote_stop_pending; ++i)
	{
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(!session.remote_stop_pending && !session.remote_stop_unconfirmed);
	UAM_ASSERT(!session.goal_internal_session);
	UAM_ASSERT_EQ(chat.native_session_id, std::string("11111111-1111-4111-8111-111111111111"));
	UAM_ASSERT_EQ(chat.acp_queued_prompts.size(), std::size_t{1});
}
#endif

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && (defined(__APPLE__) || defined(__linux__))
UAM_TEST(AcpRemoteClaudeResolvedModelReportDoesNotRestartAliasLaunch)
{
	// Issue #682: Claude reports the resolved model, so it never equals the launched alias.
	for (const std::string launched : {"opus", "sonnet"})
	{
		RemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& session = *fixture.session;
		auto& chat = app.chats.front();
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		chat.provider_id = session.provider_id = "claude-cli";
		session.protocol_kind = "claude-code-stream-json";
		chat.remote_process_exists = true;
		chat.remote_process_control_token = fixture.token;
		chat.model_id = "opus";
		session.launch_model_options_id = launched;
		session.launch_model_options_captured = true;
		session.current_model_id = "claude-" + launched + "-5-5";
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Deliver the queued prompt.", &error));
		const bool restarted = std::ranges::any_of(session.diagnostics, [&](const uam::AcpDiagnosticEntryState& entry)
		{
			return entry.event == "restart" && entry.reason == "model_changed" &&
			       entry.detail == "running_model=" + launched + " turn_model=opus";
		});
		// Only a real alias change restarts, and its diagnostic names the reason.
		UAM_ASSERT_EQ(restarted, launched != "opus");
		UAM_ASSERT_EQ(chat.remote_restart_pending, launched != "opus");
		if (!restarted) fixture.AwaitSave();
	}
}
#endif

#if UAM_ENABLE_RUNTIME_GEMINI_CLI && UAM_ENABLE_RUNTIME_CLAUDE_CLI && (defined(__APPLE__) || defined(__linux__))
static void VerifyProviderSwitchStopsTheOldHelper(const bool automatic, const bool mapped = true)
{
	// The provider the runner starts after the switch; it records exactly what it is given.
	TempDir provider_bin("uam-switch-new-provider");
	const fs::path new_provider_input = provider_bin.root / "new-provider-input.jsonl";
	UAM_ASSERT(uam::io::WriteTextFile(provider_bin.root / "claude",
	    "#!/bin/sh\n"
	    "printf '%s\\n' '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"new-provider-session\"}'\n"
	    "while IFS= read -r line; do\n"
	    "  printf '%s\\n' \"$line\" >> \"" + new_provider_input.string() + "\"\n"
	    "  case \"$line\" in *'\"initialize\"'*)\n"
	    "    id=$(printf '%s' \"$line\" | sed -E -n 's/.*\"request_id\":(\"[^\"]*\"|[0-9]+).*/\\1/p')\n"
	    "    printf '{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\",\"request_id\":%s,\"response\":{}}}\\n' \"$id\" ;;\n"
	    "  esac\n"
	    "done\n"));
	fs::permissions(provider_bin.root / "claude", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	const std::string inherited_path = uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar runner_path("PATH", provider_bin.root.string() + ":" + inherited_path);
	// The old helper leaves output for replay and ignores TERM. Its first stop goes unconfirmed because the host is away (below).
	RemoteAdmissionFixture fixture("trap '' TERM; printf '%s\\n' '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Stale old helper output.\"}]}}'; ");
	auto& app = fixture.app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession& chat = app.chats.front();
	const std::size_t rows_before = chat.messages.size();
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	ScopedEnvVar ssh_path("PATH", fixture.temp.root.string() + ":" + provider_bin.root.string() + ":" + inherited_path);
	ScopedEnvVar test_runner("UAM_TEST_RUNNER", fixture.runner.string());
	ScopedEnvVar test_socket("UAM_TEST_SOCKET", fixture.socket.string());

	// Routing compares the provider's identity, so an automatic chat must not be admitted just to stop its old helper.
	if (automatic)
	{
		const ExecutionHost& host = app.settings.execution_hosts.front();
		const ProviderProfile* claude = ProviderProfileStore::FindById(app.provider_profiles, "claude-cli");
		const ProviderProfile* gemini = ProviderProfileStore::FindById(app.provider_profiles, "gemini-cli");
		UAM_ASSERT(claude != nullptr && gemini != nullptr);
		app.folders.push_back({"routed", "Routed", chat.workspace_directory, false, host.id});
		chat.folder_id = "routed";
		chat.routing_mode = "automatic";
		chat.routing_assigned_connection_identity = uam::ExecutionRoutingConnectionIdentity(host);
		chat.routing_assigned_provider_configuration_identity = uam::ExecutionRoutingProviderIdentity(app, *gemini, host.id);
		uam::CliProviderVersionState version;
		version.provider_id = claude->id;
		version.execution_host = host;
		version.checked = version.supported = true;
		version.installed_version = "2.0.0";
		app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(claude->id, host.id)] = version;
		app.settings.execution_routing.enabled = true;
		ExecutionRoutingHostPolicy policy;
		policy.host_id = host.id;
		policy.enabled = true;
		policy.max_active_turns = 1;
		policy.provider_confirmations.push_back({claude->id, uam::ExecutionRoutingConnectionIdentity(host), uam::ExecutionRoutingProviderIdentity(app, *claude, host.id)});
		if (mapped)
		{
			app.folders.push_back({"source", "Source", "/source/repo", false, "local"});
			chat.routing_source_folder_id = "source";
			chat.routing_source_directory = "/source/repo";
			policy.workspace_mappings.push_back({"source", "/source/repo", "routed"});
		}
		app.settings.execution_routing.hosts.push_back(policy);
	}
	// Lose the transport while the old helper keeps running: this is a host going away mid-turn.
	chat.remote_process_exists = true;
	chat.remote_process_control_token = fixture.token;
	chat.remote_turn_reconnect_pending = true;
	chat.remote_active_turn_id = "old-provider-turn";
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	service.CloseStdioProcessInput(*fixture.session);
	int exit_code = -1;
	const auto proxy_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (!service.PollStdioProcessExited(*fixture.session, &exit_code) && std::chrono::steady_clock::now() < proxy_deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	service.StopStdioProcess(*fixture.session, true);
	service.CloseStdioProcessHandles(*fixture.session);
	fixture.session->running = fixture.session->session_ready = false;
	fixture.session->processing = fixture.session->recovering_remote_turn = true;
	fixture.session = nullptr; // The switch erases it.

	// The host stays away for the first reattach. Its bridge cannot reach the helper, so that stop can never be
	// confirmed, however long this thread is kept off the CPU. A reachable helper finishes a stop within
	// milliseconds, which used to race the deadline forced below: a finished stop left nothing to retry, and one
	// finished but not yet seen left a removed process this fixture's host cannot vouch for (#869).
	std::optional<ScopedEnvVar> host_away(std::in_place, "UAM_TEST_SOCKET", (fixture.temp.root / "host-away.sock").string());

	UAM_ASSERT_EQ(uam::SwitchChatProvider(app, chat.id, "claude-cli"), uam::ChatProviderSwitchResult::UncertainDelivery);
	UAM_ASSERT_EQ(uam::SwitchChatProvider(app, chat.id, "claude-cli", true), uam::ChatProviderSwitchResult::Changed);
	UAM_ASSERT(chat.remote_stop_cleanup_pending && chat.remote_process_exists);

	// A prompt cannot launch or deliver until the old helper is confirmed gone.
	std::string error;
	UAM_ASSERT(!uam::SendAcpPrompt(app, chat.id, "Too early for the new provider.", &error));
	UAM_ASSERT(error.find("UAM stops the previous process") != std::string::npos);
	error.clear();
	// The target being disabled on this host must not stop the old helper being attached and stopped.
	const auto settings_availability = app.settings.provider_availability;
	UAM_ASSERT(uam::provider_availability::Parse(nlohmann::json::array({{{"providerId", "claude-cli"}, {"executionHostId", chat.execution_host_id}, {"enabled", false}}}), app.settings.provider_availability));
	UAM_ASSERT(!uam::provider_availability::IsEnabled(app.settings, "claude-cli", chat.execution_host_id));
	const auto until = [&](const std::function<bool()>& done, int seconds)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		while (!done() && std::chrono::steady_clock::now() < deadline)
		{
			(void)uam::PollAllAcpSessions(app);
			uam::FlushPendingChatSaves(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return done();
	};
	// The stop is written, then its confirmation never arrives: the host is unreachable, and the deadline only bounds the wait.
	UAM_ASSERT(until([&] { return !app.pending_acp_remote_stops.empty(); }, 15));
	app.pending_acp_remote_stops.front()->deadline_time_s = 0.0;
	UAM_ASSERT(until([&] { return app.pending_acp_remote_stops.empty(); }, 5));
	const uam::AcpSessionState* retrying = uam::FindAcpSessionForChat(app, chat.id);
	UAM_ASSERT(retrying != nullptr && retrying->remote_stop_unconfirmed);
	UAM_ASSERT(chat.remote_stop_cleanup_pending);
	UAM_ASSERT(retrying->reconnect_pending && retrying->recovering_remote_process); // It retries by itself; Send cannot stay refused.
	host_away.reset(); // The host is back before the retry, which only this thread's polling can start.
	UAM_ASSERT(until([&] { return !chat.remote_stop_cleanup_pending; }, 30));
	app.settings.provider_availability = settings_availability;
	UAM_ASSERT_EQ(chat.messages.size(), rows_before); // Replayed old-helper output produced no row.
	// A confirmed retry leaves no stale banner from the first unconfirmed stop.
	if (const uam::AcpSessionState* settled = uam::FindAcpSessionForChat(app, chat.id)) UAM_ASSERT(settled->last_error.find("Remote stop could not be confirmed") == std::string::npos);
	UAM_ASSERT(!chat.remote_process_exists && chat.remote_process_control_token.empty() && chat.remote_delivered_stdout_cursor == 0 && chat.remote_structured_protocol.empty());
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "First prompt for the new provider.", &error));
	if (automatic && !mapped)
	{
		// A pending repository route re-arms its own retry, so the dispatched prompt reaches a verdict instead of being stranded.
		UAM_ASSERT(until([&]
		{
			const uam::AcpSessionState* routed = uam::FindAcpSessionForChat(app, chat.id);
			return routed != nullptr && routed->last_error.find("no longer matches the source repository") != std::string::npos;
		}, 20));
		return;
	}
	UAM_ASSERT(until([&] { return fs::exists(new_provider_input) && ReadFile(new_provider_input).find("First prompt for the new provider.") != std::string::npos; }, 20));
	// Delivery reached the new process, and the old helper never saw it.
	const std::string old_input = fs::exists(fixture.input_log) ? ReadFile(fixture.input_log) : std::string{};
	UAM_ASSERT(old_input.find("First prompt for the new provider.") == std::string::npos);
	UAM_ASSERT(old_input.find("Too early for the new provider.") == std::string::npos);
	for (const Message& row : chat.messages) UAM_ASSERT(row.content.find("Stale old helper output.") == std::string::npos);
	(void)uam::StopAcpSession(app, chat.id);
	(void)until([&] { return !uam::AcpStopInProgress(app, chat.id); }, 5);
}

UAM_TEST(ProviderSwitchStopsTheOldHelperBeforeTheNewProviderReceivesInput)
{
	VerifyProviderSwitchStopsTheOldHelper(false);
}

UAM_TEST(RemovingTheLastHeldPromptKeepsRetiringTheHelperUntilTheHostReturns)
{
	TempDir provider_bin("uam-switch-remove-provider");
	const fs::path provider_input = provider_bin.root / "provider-input.jsonl";
	UAM_ASSERT(uam::io::WriteTextFile(provider_bin.root / "claude",
	    "#!/bin/sh\n"
	    "printf '%s\\n' '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"new-provider-session\"}'\n"
	    "while IFS= read -r line; do\n"
	    "  printf '%s\\n' \"$line\" >> \"" + provider_input.string() + "\"\n"
	    "  case \"$line\" in *'\"initialize\"'*)\n"
	    "    id=$(printf '%s' \"$line\" | sed -E -n 's/.*\"request_id\":(\"[^\"]*\"|[0-9]+).*/\\1/p')\n"
	    "    printf '{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\",\"request_id\":%s,\"response\":{}}}\\n' \"$id\" ;;\n"
	    "  esac\n"
	    "done\n"));
	fs::permissions(provider_bin.root / "claude", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	const std::string inherited_path = uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar runner_path("PATH", provider_bin.root.string() + ":" + inherited_path);
	RemoteAdmissionFixture fixture;
	auto& app = fixture.app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession& chat = app.chats.front();
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	ScopedEnvVar ssh_path("PATH", fixture.temp.root.string() + ":" + provider_bin.root.string() + ":" + inherited_path);
	ScopedEnvVar test_runner("UAM_TEST_RUNNER", fixture.runner.string());
	ScopedEnvVar test_socket("UAM_TEST_SOCKET", fixture.socket.string());
	service.CloseStdioProcessInput(*fixture.session);
	int exit_code = -1;
	const auto proxy_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (!service.PollStdioProcessExited(*fixture.session, &exit_code) && std::chrono::steady_clock::now() < proxy_deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	service.StopStdioProcess(*fixture.session, true);
	service.CloseStdioProcessHandles(*fixture.session);
	fixture.session->running = fixture.session->session_ready = false;
	fixture.session = nullptr;
	std::erase_if(app.acp_sessions, [](const auto&) { return true; });
	uam::AcpQueuedUserPromptState visible;
	visible.id = "visible";
	visible.revision = 1;
	visible.text = "Queued, then removed.";
	chat.acp_queued_prompts = {visible};
	chat.remote_process_exists = true;
	chat.remote_process_control_token = fixture.token;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	const auto poll = [&]
	{
		(void)uam::PollAllAcpSessions(app);
		uam::FlushPendingChatSaves(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	};
	// The host is down: every attach to stop the old helper fails.
	const fs::path fake_ssh = fixture.temp.root / "ssh";
	const std::string working_ssh = ReadFile(fake_ssh);
	UAM_ASSERT(uam::io::WriteTextFile(fake_ssh, "#!/bin/sh\nexit 255\n"));
	fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	UAM_ASSERT_EQ(uam::SwitchChatProvider(app, chat.id, "claude-cli"), uam::ChatProviderSwitchResult::Changed);
	UAM_ASSERT(chat.remote_stop_cleanup_pending && chat.acp_queue_held);
	for (int i = 0; i < 100; ++i) poll();
	UAM_ASSERT(chat.remote_stop_cleanup_pending);
	// Resume could only turn the prompt into an interrupted row now, so it refuses and keeps it.
	std::string error;
	UAM_ASSERT(!uam::ResumeQueuedAcpPrompts(app, chat.id, {{visible.id, visible.revision}}, &error));
	UAM_ASSERT(error.find("UAM stops the previous process") != std::string::npos);
	UAM_ASSERT_EQ(chat.acp_queued_prompts.size(), std::size_t{1});
	UAM_ASSERT(chat.acp_queue_held);
	error.clear();
	UAM_ASSERT(uam::RemoveQueuedAcpPrompt(app, chat.id, 0, &error));
	UAM_ASSERT(chat.acp_queued_prompts.empty());
	// The host returns; the stop must still finish by itself, or Send stays refused forever.
	UAM_ASSERT(uam::io::WriteTextFile(fake_ssh, working_ssh));
	fs::permissions(fake_ssh, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	const auto until = [&](const std::function<bool()>& done, int seconds)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		while (!done() && std::chrono::steady_clock::now() < deadline) poll();
		return done();
	};
	UAM_ASSERT(until([&] { return !chat.remote_stop_cleanup_pending; }, 30));
	UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "First prompt after the host returned.", &error));
	UAM_ASSERT(until([&] { return fs::exists(provider_input) && ReadFile(provider_input).find("First prompt after the host returned.") != std::string::npos; }, 20));
	(void)uam::StopAcpSession(app, chat.id);
	(void)until([&] { return !uam::AcpStopInProgress(app, chat.id); }, 5);
}

UAM_TEST(UnheldQueuedPromptBesideAStrandedDispatchSurvivesTheHelperStop)
{
	RemoteAdmissionFixture fixture;
	auto& app = fixture.app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession& chat = app.chats.front();
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const std::string inherited_path = uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar ssh_path("PATH", fixture.temp.root.string() + ":" + inherited_path);
	ScopedEnvVar test_runner("UAM_TEST_RUNNER", fixture.runner.string());
	ScopedEnvVar test_socket("UAM_TEST_SOCKET", fixture.socket.string());
	// The old helper keeps running with no attached session, as after an app restart has not yet restored it.
	service.CloseStdioProcessInput(*fixture.session);
	int exit_code = -1;
	const auto proxy_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (!service.PollStdioProcessExited(*fixture.session, &exit_code) && std::chrono::steady_clock::now() < proxy_deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	service.StopStdioProcess(*fixture.session, true);
	service.CloseStdioProcessHandles(*fixture.session);
	fixture.session->running = fixture.session->session_ready = false;
	fixture.session = nullptr;
	std::erase_if(app.acp_sessions, [](const auto&) { return true; });
	uam::AcpQueuedUserPromptState dispatched;
	dispatched.id = "dispatched";
	dispatched.text = "Already dispatched.";
	dispatched.prepared_for_delivery = true;
	dispatched.prepared_user_message_count = 1;
	chat.messages.push_back(Message{MessageRole::User, "Already dispatched."});
	uam::AcpQueuedUserPromptState visible;
	visible.id = "visible";
	visible.text = "Queued behind it and never sent.";
	chat.acp_queued_prompts = {dispatched, visible};
	chat.acp_dispatched_queued_prompt_count = 1;
	chat.remote_process_exists = true;
	chat.remote_process_control_token = fixture.token;
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
	UAM_ASSERT_EQ(uam::SwitchChatProvider(app, chat.id, "claude-cli", true), uam::ChatProviderSwitchResult::Changed);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	while (chat.remote_stop_cleanup_pending && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::PollAllAcpSessions(app);
		uam::FlushPendingChatSaves(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(!chat.remote_stop_cleanup_pending);
	const auto has_text = [&visible](const ChatSession& value)
	{
		return std::ranges::any_of(value.acp_queued_prompts, [&visible](const auto& prompt) { return prompt.text == visible.text; }) ||
		    std::ranges::any_of(value.messages, [&visible](const Message& row) { return row.content == visible.text; });
	};
	UAM_ASSERT(has_text(chat));
	UAM_ASSERT(chat.acp_queue_held); // Never sent automatically under the new provider; Resume or Remove decides.
	UAM_ASSERT_EQ(chat.acp_dispatched_queued_prompt_count, std::size_t{0});
	const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(saved.has_value() && has_text(*saved));
}

UAM_TEST(AutomaticRoutedProviderSwitchStillStopsTheOldHelper)
{
	VerifyProviderSwitchStopsTheOldHelper(true);
}

UAM_TEST(AutomaticRoutedSendDoesNotStrandOnAPendingRepositoryRoute)
{
	VerifyProviderSwitchStopsTheOldHelper(true, false);
}

enum class AutomaticSendInterruption { None, HoldRaised, QueueChanged };

static void VerifyAutomaticRoutedRemoteSend(const AutomaticSendInterruption interruption)
{
	const bool lose_launch_ownership = interruption != AutomaticSendInterruption::None;
	// The provider the runner starts; it records exactly what it is given.
	TempDir provider_bin("uam-automatic-send-provider");
	const fs::path provider_input = provider_bin.root / "provider-input.jsonl";
	UAM_ASSERT(uam::io::WriteTextFile(provider_bin.root / "claude",
	    "#!/bin/sh\n"
	    "printf '%s\\n' '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"automatic-session\"}'\n"
	    "while IFS= read -r line; do\n"
	    "  printf '%s\\n' \"$line\" >> \"" + provider_input.string() + "\"\n"
	    "  case \"$line\" in *'\"initialize\"'*)\n"
	    "    id=$(printf '%s' \"$line\" | sed -E -n 's/.*\"request_id\":(\"[^\"]*\"|[0-9]+).*/\\1/p')\n"
	    "    printf '{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\",\"request_id\":%s,\"response\":{}}}\\n' \"$id\" ;;\n" +
	    std::string(interruption != AutomaticSendInterruption::QueueChanged ? "" :
	        "  *'Prompt on an automatic-routed chat.'*)\n"
	        "    printf '%s\\n' '{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"result\":\"Done.\",\"session_id\":\"automatic-session\"}' ;;\n") +
	    "  esac\n"
	    "done\n"));
	fs::permissions(provider_bin.root / "claude", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	const std::string inherited_path = uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin");
	ScopedEnvVar runner_path("PATH", provider_bin.root.string() + ":" + inherited_path);
	RemoteAdmissionFixture fixture;
	auto& app = fixture.app;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ChatSession& chat = app.chats.front();
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	ScopedEnvVar ssh_path("PATH", fixture.temp.root.string() + ":" + provider_bin.root.string() + ":" + inherited_path);
	ScopedEnvVar test_runner("UAM_TEST_RUNNER", fixture.runner.string());
	ScopedEnvVar test_socket("UAM_TEST_SOCKET", fixture.socket.string());

	// Retire the fixture's own process so the send below is a plain first launch: no switch, no helper, no reset.
	std::string error;
	UAM_ASSERT(service.WriteToStdioProcess(*fixture.session, uam::remote::kRemoteStopControlLine.data(), uam::remote::kRemoteStopControlLine.size(), &error));
	int exit_code = -1;
	const auto proxy_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!service.PollStdioProcessExited(*fixture.session, &exit_code) && std::chrono::steady_clock::now() < proxy_deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	service.StopStdioProcess(*fixture.session, true);
	service.CloseStdioProcessHandles(*fixture.session);
	fixture.session->running = fixture.session->session_ready = false;
	fixture.session = nullptr;
	std::erase_if(app.acp_sessions, [](const auto&) { return true; });

	const ExecutionHost& host = app.settings.execution_hosts.front();
	const ProviderProfile* claude = ProviderProfileStore::FindById(app.provider_profiles, "claude-cli");
	UAM_ASSERT(claude != nullptr);
	app.folders.push_back({"routed", "Routed", chat.workspace_directory, false, host.id});
	app.folders.push_back({"source", "Source", "/source/repo", false, "local"});
	chat.provider_id = claude->id;
	chat.native_session_id.clear();
	chat.folder_id = "routed";
	chat.routing_mode = "automatic";
	chat.routing_source_folder_id = "source";
	chat.routing_source_directory = "/source/repo";
	chat.routing_assigned_connection_identity = uam::ExecutionRoutingConnectionIdentity(host);
	chat.routing_assigned_provider_configuration_identity = uam::ExecutionRoutingProviderIdentity(app, *claude, host.id);
	uam::CliProviderVersionState version;
	version.provider_id = claude->id;
	version.execution_host = host;
	version.checked = version.supported = true;
	version.installed_version = "2.0.0";
	app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(claude->id, host.id)] = version;
	app.settings.execution_routing.enabled = true;
	ExecutionRoutingHostPolicy policy;
	policy.host_id = host.id;
	policy.enabled = true;
	policy.max_active_turns = 1;
	policy.provider_confirmations.push_back({claude->id, uam::ExecutionRoutingConnectionIdentity(host), uam::ExecutionRoutingProviderIdentity(app, *claude, host.id)});
	policy.workspace_mappings.push_back({"source", "/source/repo", "routed"});
	app.settings.execution_routing.hosts.push_back(policy);
	chat.messages.clear(); // A first Send: no earlier rows.
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));

	const bool admitted = uam::SendAcpPrompt(app, chat.id, "Prompt on an automatic-routed chat.", &error);
	UAM_ASSERT(admitted);
	if (lose_launch_ownership)
	{
		const auto poll_until = [&](const std::function<bool()>& done)
		{
			const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (!done() && std::chrono::steady_clock::now() < limit)
			{
				(void)uam::PollAllAcpSessions(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			return done();
		};
		const auto launch_pending = [&]
		{
			const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat.id);
			return session != nullptr && uam::acp_detail::HasPendingAcpColdLaunch(*session);
		};
		UAM_ASSERT(poll_until(launch_pending));
		if (interruption == AutomaticSendInterruption::QueueChanged)
		{
			// A message sent behind the starting one leaves the launch alone; both are delivered in order.
			const std::string first = "Prompt on an automatic-routed chat.", second = "Second prompt queued during the launch.";
			UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, second, &error));
			const auto received = [&] { return fs::exists(provider_input) ? ReadFile(provider_input) : std::string{}; };
			const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (received().find(second) == std::string::npos && std::chrono::steady_clock::now() < limit)
			{
				(void)uam::PollAllAcpSessions(app);
				uam::FlushPendingChatSaves(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			const std::string log = received();
			UAM_ASSERT(log.find(first) != std::string::npos && log.find(second) != std::string::npos);
			UAM_ASSERT(log.find(first) < log.find(second));
			UAM_ASSERT_EQ(log.find(first), log.rfind(first));
			UAM_ASSERT_EQ(log.find(second), log.rfind(second));
			UAM_ASSERT(!chat.acp_queue_held && uam::RecoverableUnsentAcpMessageIndices(app, chat).empty());
			(void)uam::StopAcpSession(app, chat.id);
			UAM_ASSERT(poll_until([&] { return !uam::AcpStopInProgress(app, chat.id); }));
			return;
		}
		// Holding the queue before the launch starts takes its ownership away, including after the drain's own removal.
		chat.acp_queue_held = true;
		UAM_ASSERT(poll_until([&] { return !launch_pending(); }));
		uam::FlushPendingChatSaves(app);
		const uam::AcpSessionState* given_up = uam::FindAcpSessionForChat(app, chat.id);
		UAM_ASSERT(given_up != nullptr && given_up->last_error.find("abandoned before it started") != std::string::npos);
		UAM_ASSERT(!fs::exists(provider_input));
		UAM_ASSERT(chat.acp_queued_prompts.empty() && chat.acp_dispatched_queued_prompt_count == 0 && !chat.acp_queue_held);
		UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
		UAM_ASSERT(uam::RecoverableUnsentAcpMessageIndices(app, chat) == std::vector<int>{0});
		UAM_ASSERT(uam::RetryFailedAcpMessage(app, chat.id, 0, &error));
	}
	bool delivered = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!delivered && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::PollAllAcpSessions(app);
		uam::FlushPendingChatSaves(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		delivered = fs::exists(provider_input) && ReadFile(provider_input).find("Prompt on an automatic-routed chat.") != std::string::npos;
	}
	UAM_ASSERT(delivered);
	// Delivered exactly once, with nothing left held or offered for Retry.
	const auto settle_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!chat.acp_queued_prompts.empty() && std::chrono::steady_clock::now() < settle_deadline)
	{
		(void)uam::PollAllAcpSessions(app);
		uam::FlushPendingChatSaves(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	const std::string received = ReadFile(provider_input);
	const std::string prompt_text = "Prompt on an automatic-routed chat.";
	UAM_ASSERT_EQ(received.find(prompt_text), received.rfind(prompt_text));
	UAM_ASSERT(!chat.acp_queue_held && chat.acp_queued_prompts.empty());
	UAM_ASSERT(uam::RecoverableUnsentAcpMessageIndices(app, chat).empty());
	(void)uam::StopAcpSession(app, chat.id);
	const auto stop_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (uam::AcpStopInProgress(app, chat.id) && std::chrono::steady_clock::now() < stop_deadline)
	{
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
}

UAM_TEST(AutomaticRoutedRemoteSendDeliversWithoutAProviderSwitch)
{
	VerifyAutomaticRoutedRemoteSend(AutomaticSendInterruption::None);
}

UAM_TEST(RetryDeliversARemoteSendHeldBecauseItsLaunchNeverStarted)
{
	VerifyAutomaticRoutedRemoteSend(AutomaticSendInterruption::HoldRaised);
}

UAM_TEST(MessageSentDuringARemoteLaunchIsDeliveredAfterTheFirst)
{
	VerifyAutomaticRoutedRemoteSend(AutomaticSendInterruption::QueueChanged);
}

UAM_TEST(RestartOffersRetryForARemoteSendSavedAsHeldBeforeItsLaunchStarted)
{
	for (const bool never_started : {true, false})
	{
		decltype(uam::AppState::acp_sessions) restarted_without; // Outlives the fixture, whose teardown still closes this session.
		InjectedRemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& chat = app.chats.front();
		restarted_without.swap(app.acp_sessions);
		chat.native_session_id.clear();
		chat.remote_process_exists = !never_started; // Without this proof the marker stays, because delivery may be uncertain.
		chat.messages.clear();
		chat.messages.push_back({.role = MessageRole::User, .content = "Held before its launch started."});
		chat.messages.back().acp_prompt_not_sent = chat.messages.back().interrupted = true;
		uam::AcpQueuedUserPromptState marker;
		marker.text = chat.messages.back().content;
		marker.append_user_message = false;
		marker.direct_admission = marker.prepared_for_delivery = true;
		marker.prepared_user_message_count = 1;
		chat.acp_queued_prompts = {marker};
		chat.acp_dispatched_queued_prompt_count = 1;
		chat.acp_queue_held = true;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		(void)uam::RestoreRemoteAcpSessionsAfterRestart(app);
		UAM_ASSERT_EQ(chat.acp_queued_prompts.empty(), never_started);
		UAM_ASSERT_EQ(chat.acp_queue_held, !never_started);
		if (never_started) UAM_ASSERT(uam::RecoverableUnsentAcpMessageIndices(app, chat) == std::vector<int>{0});
		fixture.AwaitSave();
		const std::optional<ChatSession> saved = ChatRepository::LoadLocalChat(app.data_root, chat.id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT_EQ(saved->acp_queued_prompts.empty(), never_started);
	}
}
#endif

#if UAM_ENABLE_RUNTIME_GEMINI_CLI && (defined(__APPLE__) || defined(__linux__))
UAM_TEST(AcpRemoteRpcMarkerRequiresActualPendingRequestWitness)
{
	for (const bool remove_witness : {false, true})
	{
		RemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& session = *fixture.session;
		auto& chat = app.chats.front();
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(app, chat.id, "Require the actual ACP response-correlation witness.", &error));
		fixture.AwaitSave();
		UAM_ASSERT(error.empty() && uam::acp_detail::AcpSessionCanSendQueuedPrompt(session));
		UAM_ASSERT(uam::acp_detail::CanDeferRemotePromptAdmission(app, session, chat));
		UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
		UAM_ASSERT(session.pending_prompt_delivery && session.prompt_request_id == 0);
		UAM_ASSERT_EQ(chat.remote_pending_requests.size(), std::size_t{1});
		const auto actual_request = chat.remote_pending_requests.front();
		UAM_ASSERT(actual_request.request_id > 0 && actual_request.turn_serial == session.turn_serial && !actual_request.response_consumed);
		UAM_ASSERT_EQ(actual_request.method, std::string("session/prompt"));
		UAM_ASSERT(!session.pending_request_methods.contains(actual_request.request_id));
		UAM_ASSERT(!fs::exists(fixture.input_log));
		if (remove_witness)
		{
			// Revoke the actual runtime-generated request, not its host/native/ACK
			// identity. The real nonempty method must still require this witness.
			chat.remote_pending_requests.erase(chat.remote_pending_requests.begin());
			UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
			UAM_ASSERT(!session.pending_prompt_delivery && session.prompt_request_id == 0);
			UAM_ASSERT(chat.messages.back().acp_prompt_not_sent);
			UAM_ASSERT(chat.remote_pending_requests.empty() && chat.remote_prompt_delivery_id.empty());
			fixture.AwaitSave();
			UAM_ASSERT(!fs::exists(fixture.input_log));
			const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id, true);
			UAM_ASSERT(saved && saved->messages.back().acp_prompt_not_sent && saved->remote_pending_requests.empty());
		}
		else
		{
			fixture.AwaitSave();
			const auto saved = ChatRepository::LoadLocalChat(app.data_root, chat.id, true);
			UAM_ASSERT(saved && saved->remote_pending_requests.size() == 1);
			UAM_ASSERT_EQ(saved->remote_pending_requests.front(), actual_request);
			fixture.AwaitInput();
			const auto input = ReadFile(fixture.input_log);
			UAM_ASSERT_EQ(std::count(input.begin(), input.end(), '\n'), 1);
			const auto wire = nlohmann::json::parse(input);
			UAM_ASSERT_EQ(wire.at("method"), nlohmann::json(actual_request.method));
			UAM_ASSERT_EQ(wire.at("id"), nlohmann::json(actual_request.request_id));
			UAM_ASSERT_EQ(wire.at("params").at("sessionId"), nlohmann::json(chat.native_session_id));
			UAM_ASSERT_EQ(session.prompt_request_id, actual_request.request_id);
		}
	}
}
#endif


#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && UAM_ENABLE_RUNTIME_GEMINI_CLI && (defined(__APPLE__) || defined(__linux__))
namespace
{
	void CheckRemoteSynchronousInternalMarkerRollback(bool native_input)
	{
		// Constructed policy scope only: use the existing real private runner/proxy,
		// and the real internal continuation queue API, not ordinary public Send.
		RemoteAdmissionFixture fixture;
		auto& app = fixture.app;
		auto& session = *fixture.session;
		auto& chat = app.chats.front();
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		if (native_input)
		{
			chat.provider_id = session.provider_id = "claude-cli";
			session.protocol_kind = "claude-code-stream-json";
		}
		chat.small_model_mode = true; // Supported synchronous fallback; never fake readiness/sent state.
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		UAM_ASSERT(uam::acp_detail::CanQueueGoalInternalPrompt(session));
		UAM_ASSERT(!uam::acp_detail::CanDeferRemotePromptAdmission(app, session, chat));
		const auto root = app.data_root;
		const auto id = chat.id;
		const auto incarnation = chat.metadata_incarnation;
		const auto native = chat.native_session_id;
		const auto process = session.last_process_id;
		const auto* actual_session = &session;
		struct Completion
		{
			int calls = 0;
			bool accepted = false;
			std::string error;
		};
		const auto completion = std::make_shared<Completion>();
		const std::string prompt = "Keep the internal synchronous marker rollback scoped.";
		UAM_ASSERT(uam::acp_detail::QueueGoalInternalPrompt(app, session, chat, prompt, false, "", false,
		    [&app, root, id, incarnation, native, process, actual_session]()
		    {
			    const auto* current = ChatDomainService().FindChatById(app, id);
			    const auto* runtime = uam::FindAcpSessionForChat(app, id);
			    return app.data_root == root && current && current->metadata_incarnation == incarnation &&
			        current->native_session_id == native && runtime == actual_session && runtime->last_process_id == process;
		    },
		    [completion](bool accepted, std::string error)
		    {
			    ++completion->calls;
			    completion->accepted = accepted;
			    completion->error = std::move(error);
		    }));
		// Only actual save polling completes the queue admission and its scheduled save.
		// The production completion schedules before dispatch, so input remains gated.
		fixture.AwaitSave();
		UAM_ASSERT_EQ(completion->calls, 1);
		UAM_ASSERT(completion->accepted && completion->error.empty());
		UAM_ASSERT(session.processing && session.queued_prompt == prompt);
		UAM_ASSERT_EQ(session.turn_first_user_message_index, -1);
		UAM_ASSERT_EQ(session.turn_user_message_index, -1);
		UAM_ASSERT_EQ(chat.messages.size(), std::size_t{1});
		UAM_ASSERT(!session.pending_prompt_delivery && session.prompt_request_id == 0);
		UAM_ASSERT(app.pending_chat_save_tasks.empty() && app.pending_chat_save_at_by_chat_id.empty());
		UAM_ASSERT(uam::acp_detail::AcpSessionCanSendQueuedPrompt(session));
		UAM_ASSERT(!fs::exists(fixture.input_log));

		// Distinct valid existing tail: the native path appends nothing, while the
		// actual ACP encoder appends one request that must alone roll back.
		uam::AcpRemotePendingRequestState unrelated;
		unrelated.request_id = 100001;
		unrelated.method = "model/list";
		unrelated.turn_serial = session.turn_serial;
		chat.remote_pending_requests.push_back(unrelated);
		session.pending_request_methods[unrelated.request_id] = unrelated.method;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		const auto requests = chat.remote_pending_requests;
		const auto methods = session.pending_request_methods;
		const auto messages = chat.messages;
		const auto primary = AppPaths::UamChatFilePath(root, id);
		const auto primary_bytes = ReadFile(primary);
		const int next_request = session.next_request_id;
		app.data_root = fixture.temp.root / "blocked-internal-marker-root";
		UAM_ASSERT(uam::io::WriteTextFile(app.data_root, "Private synchronous marker storage is unavailable."));
		UAM_ASSERT(!uam::acp_detail::CanDeferRemotePromptAdmission(app, session, chat));
		UAM_ASSERT(uam::acp_detail::AcpSessionCanSendQueuedPrompt(session));
		UAM_ASSERT(uam::acp_detail::SendQueuedPromptIfReady(app, session, chat));
		// Unique target-branch error: no authored unsent-row pre-save is involved
		// because the real internal queue gave this continuation indices -1.
		UAM_ASSERT_EQ(session.last_error, std::string("The prompt is waiting to be saved before it is sent."));
		UAM_ASSERT_EQ(session.next_request_id, next_request + 1);
		UAM_ASSERT(!session.pending_prompt_delivery && session.prompt_request_id == 0);
		UAM_ASSERT_EQ(chat.remote_pending_requests, requests);
		UAM_ASSERT_EQ(session.pending_request_methods, methods);
		UAM_ASSERT(!session.pending_request_methods.contains(next_request));
		UAM_ASSERT(!chat.remote_turn_reconnect_pending);
		UAM_ASSERT(chat.remote_prompt_delivery_session_id.empty() && chat.remote_prompt_delivery_id.empty() && chat.remote_prompt_delivery_payload.empty());
		UAM_ASSERT_EQ(chat.native_session_id, native);
		UAM_ASSERT_EQ(chat.messages, messages);
		UAM_ASSERT(chat.acp_queued_prompts.empty() && session.queued_user_prompts.empty());
		UAM_ASSERT_EQ(ReadFile(primary), primary_bytes);
		UAM_ASSERT(!fs::exists(fixture.input_log));
		// Settle only the actual failed-save task; never repeat dispatch or Send.
		app.data_root = root;
		(void)uam::FlushPendingChatSaves(app, true);
		UAM_ASSERT(app.pending_chat_save_tasks.empty() && app.pending_chat_save_at_by_chat_id.empty());
		UAM_ASSERT_EQ(completion->calls, 1);
		const auto saved = ChatRepository::LoadLocalChat(root, id, true);
		UAM_ASSERT(saved && saved->messages == messages && saved->remote_pending_requests == requests);
		UAM_ASSERT_EQ(saved->native_session_id, native);
		UAM_ASSERT(saved->remote_prompt_delivery_id.empty() && saved->remote_prompt_delivery_payload.empty());
		UAM_ASSERT_EQ(session.pending_request_methods, methods);
		UAM_ASSERT(!fs::exists(fixture.input_log));
	}
}

UAM_TEST(AcpRemoteSynchronousNativeInternalMarkerFailureKeepsUnrelatedRpcTail)
{
	CheckRemoteSynchronousInternalMarkerRollback(true);
}

UAM_TEST(AcpRemoteSynchronousRpcInternalMarkerFailureRemovesOnlyOwnRequest)
{
	CheckRemoteSynchronousInternalMarkerRollback(false);
}
#endif
#if UAM_ENABLE_SSH

namespace
{
	void CheckOpenCodeNativeResultFrame(const nlohmann::json& operation,
	    const nlohmann::json& emitted, bool accepted, bool generic = false, bool missing_result = false)
	{
		TempDir temp("uam-native-result-shape");
		fs::create_directories(temp.root / "tmp");
		const fs::path result_path = temp.root / "result.json";
		UAM_ASSERT(uam::io::WriteTextFile(result_path, emitted.dump()));
		ScopedEnvVar mode("UAM_TEST_CREATE_MODE", generic ? "generic-result-shape" : missing_result ? "native-result-missing" : "native-result-shape");
		ScopedEnvVar path("UAM_TEST_NATIVE_RESULT_PATH", result_path.string());
		ScopedEnvVar log("UAM_TEST_CREATE_LOG", (temp.root / "requests.jsonl").string());
		ScopedEnvVar private_tmp("TMPDIR", (temp.root / "tmp").string());
		auto& service = PlatformServicesFactory::Instance().process_service;
		const auto executable = service.ResolveCurrentExecutablePath();
		uam::remote::RunnerClient client(service, {executable.string(), "--uam-test-remote-opencode-create"}, "development");
		client.SetProcessControlToken("typed-native-session", "typed-native-control");
		std::string error;
		UAM_ASSERT(client.Connect(&error));
		if (generic)
		{
			uam::remote::ProcessPollResult result;
			result.running = true; result.stdout_cursor = 77;
			UAM_ASSERT(!client.PollProcess("typed-native-session", result, &error));
			UAM_ASSERT(result.running && result.stdout_cursor == 77);
		}
		else
		{
			nlohmann::json result = "Caller sentinel";
			UAM_ASSERT_EQ(client.QueryOpenCodeNative("typed-native-session", operation, result, &error), accepted);
			if (accepted) { UAM_ASSERT_EQ(result, emitted); UAM_ASSERT(error.empty()); }
			else UAM_ASSERT(result.is_null());
		}
		if (!accepted || generic)
		{
			UAM_ASSERT_EQ(error, std::string("The remote runner returned malformed result fields."));
			UAM_ASSERT(!client.IsConnected());
		}
		// RunnerClient destruction performs owned bridge stop before private env/files unwind.
	}

	nlohmann::json NativeResultOperation(const std::string& name)
	{
		nlohmann::json operation{{"operation", name}};
		if (name == "session" || name == "messages" || name == "enableTask" || name == "disableTask") operation["nativeSessionId"] = "ses_typed_native";
		if (name == "enableTask" || name == "disableTask") operation["readOnly"] = name == "disableTask";
		if (name == "reply") { operation["requestId"] = "per_typed_native"; operation["reply"] = "once"; }
		return operation;
	}
}

UAM_TEST(RemoteOpenCodeNativeResultShapesStayTypedAcrossOperations)
{
	using Json = nlohmann::json;
	for (const std::string& name : {"health", "configProviders", "session", "status", "enableTask", "disableTask"})
		CheckOpenCodeNativeResultFrame(NativeResultOperation(name), Json{{"native", "opaque native object"}}, true);
	for (const std::string& name : {"permissions", "messages"})
	{
		CheckOpenCodeNativeResultFrame(NativeResultOperation(name), Json::array(), true);
		CheckOpenCodeNativeResultFrame(NativeResultOperation(name), Json::array({Json{{"id", "native-item"}}}), true);
	}
	// False is valid native data; the permission owner still separately requires actual true before retirement.
	for (const bool value : {false, true}) CheckOpenCodeNativeResultFrame(NativeResultOperation("reply"), Json(value), true);
	Json boundary{{"data", ""}};
	boundary["data"] = std::string(262144 - boundary.dump().size(), 'x');
	UAM_ASSERT_EQ(boundary.dump().size(), std::size_t{262144});
	CheckOpenCodeNativeResultFrame(NativeResultOperation("session"), boundary, true);
}

UAM_TEST(RemoteOpenCodeNativeMalformedShapesAndUnknownOperationsRefuse)
{
	using Json = nlohmann::json;
	for (const std::string& name : {"health", "configProviders", "session", "status", "enableTask", "disableTask"})
		CheckOpenCodeNativeResultFrame(NativeResultOperation(name), Json::array(), false);
	for (const std::string& name : {"permissions", "messages"})
	{
		CheckOpenCodeNativeResultFrame(NativeResultOperation(name), Json::object(), false);
		CheckOpenCodeNativeResultFrame(NativeResultOperation(name), Json(true), false);
	}
	for (const Json& wrong : {Json::object(), Json::array(), Json(), Json("true"), Json(1)})
		CheckOpenCodeNativeResultFrame(NativeResultOperation("reply"), wrong, false);
	CheckOpenCodeNativeResultFrame(NativeResultOperation("unknown-operation"), Json::object(), false);
	CheckOpenCodeNativeResultFrame(Json::object(), Json::object(), false);
	CheckOpenCodeNativeResultFrame(Json{{"operation", 7}}, Json::object(), false);
	CheckOpenCodeNativeResultFrame(Json("session"), Json::object(), false);
	CheckOpenCodeNativeResultFrame(NativeResultOperation("permissions"), Json(), false);
	CheckOpenCodeNativeResultFrame(NativeResultOperation("session"), Json::object(), false, false, true);
	Json oversized{{"data", ""}};
	oversized["data"] = std::string(262145 - oversized.dump().size(), 'x');
	UAM_ASSERT_EQ(oversized.dump().size(), std::size_t{262145});
	CheckOpenCodeNativeResultFrame(NativeResultOperation("session"), oversized, false);
}

UAM_TEST(RemoteRunnerGenericResultsStillRejectNativeArraysAndBooleans)
{
	using Json = nlohmann::json;
	for (const Json& emitted : {Json::array(), Json(true), Json(false), Json(), Json{{"stdoutCursor", "1"}}, Json{{"running", 1}}})
		CheckOpenCodeNativeResultFrame(Json::object(), emitted, false, true);
}

#endif

UAM_TEST(RemoteRunnerOpenCodeNativeSurfacesRespectBuildExclusion)
{
	using Json = nlohmann::json;
	TempDir temp("uam-runner-opencode-build-boundary");
	uam::remote::RunnerState state;
	const Json hello = uam::remote::HandleRunnerRequest(
	    {{"id", "hello-build-boundary"}, {"type", "hello"},
	     {"protocolVersion", uam::remote::kRunnerProtocolVersion}, {"nonce", "build-boundary"}},
	    "test-version", &state);
	UAM_ASSERT(hello.value("ok", false));
	const auto& capabilities = hello.at("capabilities");
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	UAM_ASSERT(capabilities.value("openCodeNativeControl", false));
	UAM_ASSERT(capabilities.value("openCodeTerminalObservation", false));
#else
	UAM_ASSERT(!capabilities.contains("openCodeNativeControl"));
	UAM_ASSERT(!capabilities.contains("openCodeTerminalObservation"));
#endif
	// Invalid endpoint/missing process authority keep the baseline fixture offline.
	// The excluded build must reject at its feature boundary before either route's validation.
	const Json observation{{"id", "observe-build-boundary"}, {"type", "opencode.terminal.observe"},
	    {"port", 80}, {"token", "private"}, {"workspace", temp.root.string()},
	    {"operation", {{"operation", "status"}}}};
	const Json native{{"id", "native-build-boundary"}, {"type", "opencode.native"},
	    {"sessionId", "owned-but-absent"}, {"controlToken", "test-token"},
	    {"operation", {{"operation", "status"}}}};
	for (const auto& request : {observation, native})
	{
		const Json response = uam::remote::HandleRunnerRequest(request, "test-version", &state);
		UAM_ASSERT(!response.value("ok", true));
		UAM_ASSERT_EQ(response.at("id"), request.at("id"));
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
		UAM_ASSERT_EQ(response.at("error").value("code", ""),
		    request.at("type") == "opencode.terminal.observe" ? std::string("invalid_request") : std::string("session_not_found"));
#else
		UAM_ASSERT_EQ(response.at("error").value("code", ""), std::string("unsupported_request"));
		const Json direct = state.HandleProcessRequest(request);
		UAM_ASSERT(!direct.value("ok", true));
		UAM_ASSERT_EQ(direct.at("error").value("code", ""), std::string("unsupported_request"));
#endif
	}
	UAM_ASSERT(!state.HasManagedProcesses());
}

namespace
{
	struct RunnerShutdownReset
	{
		RunnerShutdownReset() { uam::remote::ResetRunnerShutdownForTesting(); }
		~RunnerShutdownReset() { uam::remote::ResetRunnerShutdownForTesting(); }
	};

	std::vector<std::string> TestBridge(const fs::path& launches, std::string behaviours, std::string stderr_text = "-")
	{
		return {uam::paths::Utf8PathString(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()),
		    "--uam-test-bridge", uam::paths::Utf8PathString(launches), std::move(stderr_text), std::move(behaviours)};
	}

	// Launches of the stand-in bridge, and the most that were inside a handshake at once.
	std::pair<int, int> BridgeLaunches(const fs::path& launches)
	{
		// Event files are named <log>.<time>.<unique>.<s|e>; an end sorts before a start of the same instant.
		std::vector<std::pair<long long, bool>> events;
		const std::string prefix = launches.filename().string() + ".";
		for (const fs::directory_entry& entry : fs::directory_iterator(launches.parent_path()))
		{
			const std::string name = entry.path().filename().string();
			if (name.starts_with(prefix)) events.emplace_back(std::atoll(name.c_str() + prefix.size()), entry.path().extension() == ".s");
		}
		std::ranges::sort(events);
		int started = 0, open = 0, most = 0;
		for (const auto& [time, start] : events)
		{
			if (start) { ++started; most = std::max(most, ++open); }
			else --open;
		}
		return {started, most};
	}

	std::chrono::milliseconds ElapsedSince(std::chrono::steady_clock::time_point started)
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
	}

	std::jthread StopAfter(std::stop_source& stop, std::chrono::milliseconds delay)
	{
		return std::jthread([&stop, delay](std::stop_token)
		{
			std::this_thread::sleep_for(delay);
			stop.request_stop();
		});
	}

	const fs::path kBridgeWorkspace = fs::temp_directory_path();
	constexpr const char* kTimeout = "The remote runner did not respond within 1 seconds.";
	constexpr const char* kClosed = "The remote runner bridge closed.";
	constexpr const char* kClosing = "The remote runner request stopped because UAM is closing.";
}

UAM_TEST(RemoteRunnerHandshakeDeadlineIsSeparateFromRequestDeadline)
{
	TempDir temp("uam-runner-deadlines");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	std::string error;
	{
		// A silent bridge fails the handshake at the handshake deadline, however long a request may take.
		uam::remote::RunnerClient client(service, TestBridge(temp.root / "silent", "silent"));
		client.SetDeadlines(std::chrono::milliseconds(200), std::chrono::seconds(30));
		const auto started = std::chrono::steady_clock::now();
		UAM_ASSERT(!client.Connect(&error));
		UAM_ASSERT(ElapsedSince(started) >= std::chrono::milliseconds(200) && ElapsedSince(started) < std::chrono::seconds(3));
		UAM_ASSERT_EQ(error, kTimeout);
	}
	{
		// A slow start is not a failure: the handshake may outlast the request deadline.
		uam::remote::RunnerClient client(service, TestBridge(temp.root / "slow", "slowhello"));
		client.SetDeadlines(std::chrono::seconds(20), std::chrono::milliseconds(200));
		UAM_ASSERT(client.Connect(&error));
	}
	uam::remote::RunnerClient client(service, TestBridge(temp.root / "stall", "stall"));
	client.SetDeadlines(std::chrono::seconds(20), std::chrono::milliseconds(200));
	UAM_ASSERT(client.Connect(&error));
	const auto started = std::chrono::steady_clock::now();
	UAM_ASSERT(!client.RemoveFile("stalled", kBridgeWorkspace / "never-removed", &error));
	UAM_ASSERT(ElapsedSince(started) < std::chrono::seconds(3));
	UAM_ASSERT_EQ(error, kTimeout);
	UAM_ASSERT(!client.IsConnected());
}

UAM_TEST(RemoteHistoryAndUsageReadsMayOutlastTheOrdinaryRequestDeadline)
{
	TempDir temp("uam-runner-slow-read");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	uam::remote::RunnerClient client(service, TestBridge(temp.root / "slow", "slowread"));
	client.SetDeadlines(std::chrono::seconds(20), std::chrono::milliseconds(200));
	std::string error;
	UAM_ASSERT(client.Connect(&error));
	// The helper answers each of these after the ordinary deadline; its own answer arrives and the connection stays open.
	const std::string session = "11111111-1111-4111-8111-111111111111", workspace = uam::paths::Utf8PathString(kBridgeWorkspace);
	const auto answered = [&](bool succeeded)
	{
		UAM_ASSERT(!succeeded);
		UAM_ASSERT_EQ(error, std::string("The slow read finished."));
		UAM_ASSERT(client.IsConnected());
	};
	nlohmann::json value;
	answered(client.ListNativeHistorySessions("claude-cli", workspace, value, nullptr, &error));
	answered(client.ReadNativeHistory("claude-cli", session, workspace, value, &error));
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	answered(client.ListGeminiChildren(session, workspace, value, &error));
#endif
	answered(client.ReadUsageAccounting(value, &error));
	answered(client.ReadUsageAccountingFile(temp.root / "usage" / "host.jsonl", value, &error));
	// Cancelling still ends such a wait at once.
	std::stop_source stop;
	const std::jthread cancel = StopAfter(stop, std::chrono::milliseconds(100));
	const auto started = std::chrono::steady_clock::now();
	UAM_ASSERT(!client.ListNativeHistorySessions("claude-cli", workspace, value, nullptr, &error, stop.get_token()));
	UAM_ASSERT(ElapsedSince(started) < std::chrono::milliseconds(500));
}

UAM_TEST(RemoteCommandCancelInterruptsConnectAndInFlightRequests)
{
	TempDir temp("uam-runner-cancel");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	// First a bridge that never answers the handshake, then one that accepts it and never answers the start.
	for (const char* behaviour : {"silent", "stall"})
	{
		uam::remote::RunnerClient client(service, TestBridge(temp.root / behaviour, behaviour));
		client.SetDeadlines(std::chrono::seconds(30), std::chrono::milliseconds(300), std::chrono::milliseconds(300));
		std::stop_source stop;
		const std::jthread cancel = StopAfter(stop, std::chrono::milliseconds(150));
		const auto started = std::chrono::steady_clock::now();
		const ProcessExecutionResult result = client.ExecuteCommand("cancel-" + service.GenerateUuid(), kBridgeWorkspace, {"fixture"}, 60000, stop.get_token());
		UAM_ASSERT(ElapsedSince(started) < std::chrono::seconds(3));
		UAM_ASSERT(result.canceled && !result.ok && !result.timed_out);
		UAM_ASSERT(result.error.starts_with("Remote command canceled."));
	}
	// The command's own deadline interrupts a silent connection and a stalled start the same way, and says so.
	for (const char* behaviour : {"silent", "stall"})
	{
		uam::remote::RunnerClient client(service, TestBridge(temp.root / (std::string("deadline-") + behaviour), behaviour));
		client.SetDeadlines(std::chrono::seconds(30), std::chrono::milliseconds(300), std::chrono::milliseconds(300));
		const auto started = std::chrono::steady_clock::now();
		const ProcessExecutionResult result = client.ExecuteCommand("deadline-" + service.GenerateUuid(), kBridgeWorkspace, {"fixture"}, 150);
		UAM_ASSERT(ElapsedSince(started) < std::chrono::seconds(3));
		UAM_ASSERT(result.timed_out && !result.canceled && !result.ok);
		UAM_ASSERT(result.error.starts_with("Remote command timed out."));
	}
	// A stop token reaches a directory listing's connection too.
	std::stop_source stop;
	const std::jthread cancel = StopAfter(stop, std::chrono::milliseconds(150));
	uam::remote::RunnerClient silent(service, TestBridge(temp.root / "listing", "silent"));
	uam::remote::DirectoryListing listing;
	std::string error;
	const auto started = std::chrono::steady_clock::now();
	UAM_ASSERT(!silent.ListDirectories(kBridgeWorkspace, listing, &error, stop.get_token()));
	UAM_ASSERT(ElapsedSince(started) < std::chrono::seconds(3));
}

UAM_TEST(RemoteCommandReportsWhatIsKnownAboutAnUnfinishedStart)
{
	TempDir temp("uam-runner-start-fate");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const std::string uncertain = " Its start was not confirmed and the host could not be reached to stop it, so the command may still be running there.";
	{
		// The start request was sent, the deadline fired before its reply, and the host cannot be reached again:
		// the command may be running, and the bounded cleanup must say so instead of reporting a clean timeout.
		uam::remote::RunnerClient client(service, TestBridge(temp.root / "unknown", "stall,silent"));
		client.SetDeadlines(std::chrono::seconds(30), std::chrono::seconds(30), std::chrono::milliseconds(300));
		std::string error;
		UAM_ASSERT(client.Connect(&error));
		const auto started = std::chrono::steady_clock::now();
		const ProcessExecutionResult result = client.ExecuteCommand("unknown-" + service.GenerateUuid(), kBridgeWorkspace, {"fixture"}, 150);
		UAM_ASSERT(ElapsedSince(started) < std::chrono::seconds(3));
		UAM_ASSERT(result.timed_out && !result.ok);
		UAM_ASSERT_EQ(result.error, "Remote command timed out." + uncertain);
		UAM_ASSERT_EQ(BridgeLaunches(temp.root / "unknown").first, 2);
	}
	{
		// The helper answered the start with an error: nothing was started, so its error stands alone.
		uam::remote::RunnerClient client(service, TestBridge(temp.root / "refused", "rejectstart"));
		const ProcessExecutionResult result = client.ExecuteCommand("refused-" + service.GenerateUuid(), kBridgeWorkspace, {"fixture"}, 5000);
		UAM_ASSERT(!result.ok && !result.timed_out && !result.canceled);
		UAM_ASSERT_EQ(result.error, "The working directory does not exist.");
	}
	{
		// The start's reply was lost, but the host then answered that no such process exists: nothing is left running.
		uam::remote::RunnerClient client(service, TestBridge(temp.root / "lost", "dropstart,rejectstart"));
		const ProcessExecutionResult result = client.ExecuteCommand("lost-" + service.GenerateUuid(), kBridgeWorkspace, {"fixture"}, 5000);
		UAM_ASSERT(!result.ok);
		UAM_ASSERT_EQ(result.error, "The remote process does not exist.");
	}
	// A command that finished keeps its real result when the deadline lands on the final acknowledgement.
	uam::remote::RunnerClient client(service, TestBridge(temp.root / "finish", "finish"));
	std::string error;
	UAM_ASSERT(client.Connect(&error));
	const ProcessExecutionResult result = client.ExecuteCommand("finish-" + service.GenerateUuid(), kBridgeWorkspace, {"fixture"}, 1000);
	UAM_ASSERT(result.ok && !result.timed_out && !result.canceled);
	UAM_ASSERT_EQ(result.exit_code, 0);
	UAM_ASSERT_EQ(result.output, "done\n");
}

UAM_TEST(RemoteRunnerFailuresCarryABoundedSanitisedBridgeLine)
{
	TempDir temp("uam-runner-stderr");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	int index = 0;
	const auto closed_with = [&](const std::string& text)
	{
		uam::remote::RunnerClient client(service, TestBridge(temp.root / ("closed-" + std::to_string(++index)), "exit", text));
		std::string error;
		UAM_ASSERT(!client.Connect(&error));
		return error;
	};
	const std::string reported = std::string(kClosed) + " Bridge reported: ";
	UAM_ASSERT_EQ(closed_with("-"), kClosed);
	// The last line only, without control bytes.
	UAM_ASSERT_EQ(closed_with("Warning: first line|Permission denied^ (publickey).|"), reported + "Permission denied (publickey).");
	UAM_ASSERT_EQ(closed_with(std::string(1000, 'x')), reported + std::string(300, 'x'));
	// The reason stays; accounts, host names, addresses and paths do not.
	UAM_ASSERT_EQ(closed_with("Load key \"/Users/alice/.ssh/id_ed25519\": bad permissions"), reported + "Load key \"<path>\": bad permissions");
	UAM_ASSERT_EQ(closed_with("alice@10.0.0.5: Permission denied (publickey)."), reported + "<account>: Permission denied (publickey).");
	UAM_ASSERT_EQ(closed_with("ssh: connect to host lab.internal port 22: Connection refused"), reported + "ssh: connect to host <host> port 22: Connection refused");
	UAM_ASSERT_EQ(closed_with("Connection closed by 192.168.1.20 port 22"), reported + "Connection closed by <address> port 22");
	UAM_ASSERT_EQ(closed_with("Bad owner or permissions on C:\\Users\\alice\\.ssh\\config"), reported + "Bad owner or permissions on <path>");
	std::string error;
	{
		// A bridge that is still open did not cause the timeout, whatever it printed.
		uam::remote::RunnerClient client(service, TestBridge(temp.root / "open", "silent", "uam-runner: starting"));
		client.SetDeadlines(std::chrono::milliseconds(200), std::chrono::seconds(30));
		UAM_ASSERT(!client.Connect(&error));
		UAM_ASSERT_EQ(error, kTimeout);
	}
	{
		// A line from the start of a connection that then worked is not the cause of a later failure.
		const std::string notice = "Warning: Permanently added 'lab' (ED25519) to the list of known hosts.";
		uam::remote::RunnerClient stalled(service, TestBridge(temp.root / "stale-timeout", "stall", notice));
		stalled.SetDeadlines(std::chrono::seconds(20), std::chrono::milliseconds(200));
		UAM_ASSERT(stalled.Connect(&error));
		UAM_ASSERT(!stalled.RemoveFile("stalled", kBridgeWorkspace / "never-removed", &error));
		UAM_ASSERT_EQ(error, kTimeout);
		uam::remote::RunnerClient dropped(service, TestBridge(temp.root / "stale-closed", "dropstart", notice));
		UAM_ASSERT(dropped.Connect(&error));
		UAM_ASSERT(!dropped.StartProcess("dropped", kBridgeWorkspace, {"fixture"}, {}, &error, false, {}, false));
		UAM_ASSERT_EQ(error, kClosed);
	}
	// More diagnostics than a pipe holds must not stall the bridge before it answers.
	uam::remote::RunnerClient client(service, TestBridge(temp.root / "flood", "flood"));
	client.SetDeadlines(std::chrono::seconds(10), std::chrono::seconds(10));
	UAM_ASSERT(client.Connect(&error));
}

UAM_TEST(RemoteRunnerStopTokenEndsEveryWaitSoAUiThreadJoinStaysInsideTheTickBudget)
{
	// The UI thread stops a control relay and joins it inside one poll tick. An unanswered helper once held that join
	// for the whole 45-second handshake, and the app with it.
	TempDir temp("uam-runner-stop-token");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	constexpr auto kJoinBudget = std::chrono::seconds(2);
	// First a bridge that never answers the handshake, then one that accepts it and never answers the request.
	for (const char* behaviour : {"silent", "stall"})
	{
		std::string error;
		std::atomic<bool> waiting{false};
		std::jthread worker([&](std::stop_token stop)
		{
			uam::remote::RunnerClient client(service, TestBridge(temp.root / behaviour, behaviour));
			client.SetDeadlines(std::chrono::seconds(45), std::chrono::seconds(15));
			client.SetStopToken(stop);
			waiting = true;
			// No token of its own, like the relay's polls, writes and acknowledgements.
			(void)client.OpenChannel("relay", &error, true);
		});
		while (!waiting.load()) std::this_thread::yield();
		// The bridge records its start, and the end of its handshake, as files: wait for the wait this case is about.
		const std::string event = std::string(behaviour) == "stall" ? ".e" : ".s";
		const auto in_wait = [&]
		{
			std::error_code ignored;
			for (const fs::directory_entry& entry : fs::directory_iterator(temp.root, ignored))
				if (entry.path().filename().string().starts_with(std::string(behaviour) + ".") && entry.path().extension() == event) return true;
			return false;
		};
		const auto ready_by = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!in_wait() && std::chrono::steady_clock::now() < ready_by) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		UAM_ASSERT(in_wait());
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		const auto started = std::chrono::steady_clock::now();
		worker.request_stop();
		worker.join();
		UAM_ASSERT(ElapsedSince(started) < kJoinBudget);
		UAM_ASSERT_EQ(error, std::string("The remote runner request was interrupted."));
	}
#if defined(__APPLE__)
	// The relay itself, as the app owns it: its SSH connection reaches a host that never answers.
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh", "#!/bin/sh\n: > \"$0.started\"\nexec /bin/sleep 60\n"));
	fs::permissions(temp.root / "ssh", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	ScopedEnvVar path("PATH", temp.root.string() + ":/usr/bin:/bin");
	const std::string spec = uam::remote::BuildProcessProxySpec("control-relay", temp.root, {"/bin/sleep", "60"}, {});
	UAM_ASSERT(!spec.empty());
	auto relay = std::make_unique<std::jthread>([spec](std::stop_token stop)
	{
		uam::remote::RunLocalMcpRelayFromSpec(stop, "lab", "linux", std::string(uam::constants::kAppVersion).substr(1), "", uam::remote::kRunnerProtocolVersion, spec);
	});
	// Without this the case could pass on a relay that returned before it ever reached the host.
	const auto connecting_by = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (!fs::exists(temp.root / "ssh.started") && std::chrono::steady_clock::now() < connecting_by) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(fs::exists(temp.root / "ssh.started"));
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	const auto started = std::chrono::steady_clock::now();
	relay.reset();
	UAM_ASSERT(ElapsedSince(started) < kJoinBudget);
#endif
}

UAM_TEST(RemoteRunnerShutdownEndsEveryWaitAtOneInstantAndRefusesNewConnections)
{
	const RunnerShutdownReset reset;
	TempDir temp("uam-runner-shutdown");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	std::string error;
	{
		uam::remote::RunnerClient connected(service, TestBridge(temp.root / "connected", "serve"));
		UAM_ASSERT(connected.Connect(&error));
		uam::remote::BeginRunnerShutdown(std::chrono::seconds(60));
		// A connection that is already open is still served until the shared instant.
		UAM_ASSERT(connected.RemoveFile("served", kBridgeWorkspace / "never-removed", &error));
		// A new one is refused from the first moment, without starting a bridge.
		uam::remote::RunnerClient late(service, TestBridge(temp.root / "late", "serve"));
		const auto started = std::chrono::steady_clock::now();
		UAM_ASSERT(!late.Connect(&error));
		UAM_ASSERT(ElapsedSince(started) < std::chrono::milliseconds(500));
		UAM_ASSERT_EQ(error, kClosing);
		UAM_ASSERT_EQ(BridgeLaunches(temp.root / "late").first, 0);
		uam::remote::ResetRunnerShutdownForTesting();
	}
	std::atomic<int> waiting{0};
	std::vector<std::string> errors(8);
	std::vector<std::thread> workers;
	// Neither a stop token nor an interrupt: these waits would each last the full handshake deadline.
	for (std::size_t index = 0; index < errors.size(); ++index)
		workers.emplace_back([&, index]
		{
			uam::remote::RunnerClient client(service, TestBridge(temp.root / ("waiter-" + std::to_string(index)), "silent"));
			++waiting;
			(void)client.Connect(&errors[index]);
		});
	while (waiting.load() != static_cast<int>(errors.size())) std::this_thread::yield();
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	const auto started = std::chrono::steady_clock::now();
	uam::remote::BeginRunnerShutdown(std::chrono::milliseconds(500));
	// A second call cannot move the instant.
	uam::remote::BeginRunnerShutdown(std::chrono::seconds(60));
	for (std::thread& worker : workers) worker.join();
	// One wall-clock instant for all of them: eight waiters neither shorten the wait eightfold nor queue behind each other.
	UAM_ASSERT(ElapsedSince(started) >= std::chrono::milliseconds(450));
	UAM_ASSERT(ElapsedSince(started) < std::chrono::seconds(3));
	for (const std::string& worker_error : errors) UAM_ASSERT_EQ(worker_error, kClosing);
}

UAM_TEST(RemoteRunnerRetriesOnlyAHandshakeThatSshDropped)
{
	TempDir temp("uam-runner-handshake-retry");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const std::string dropped = "kex_exchange_identification: Connection closed by remote host";
	std::string error;
	// sshd past MaxStartups closes the first two connections; the third reaches the helper.
	uam::remote::RunnerClient client(service, TestBridge(temp.root / "dropped", "exit,exit,serve", dropped));
	UAM_ASSERT(client.Connect(&error));
	UAM_ASSERT_EQ(BridgeLaunches(temp.root / "dropped").first, 3);
	// Not retried: a refused login (more attempts can lock the account), a dead jump host, a drop during
	// authentication, and a timeout, which would only repeat its wait.
	int index = 0;
	for (const char* text : {"Permission denied (publickey).", "Connection closed by UNKNOWN port 65535", "Connection reset by 192.168.1.20 port 22",
	         "kex_exchange_identification: read: Connection reset by peer|alice@lab: Permission denied (publickey).",
	         "ssh_exchange_identification: Connection closed by remote host|Too many authentication failures"})
	{
		const fs::path launches = temp.root / ("once-" + std::to_string(++index));
		UAM_ASSERT(!uam::remote::RunnerClient(service, TestBridge(launches, "exit", text)).Connect(&error));
		UAM_ASSERT_EQ(BridgeLaunches(launches).first, 1);
	}
	{
		uam::remote::RunnerClient silent(service, TestBridge(temp.root / "timeout", "silent", dropped));
		silent.SetDeadlines(std::chrono::milliseconds(200), std::chrono::seconds(30));
		UAM_ASSERT(!silent.Connect(&error));
		UAM_ASSERT_EQ(BridgeLaunches(temp.root / "timeout").first, 1);
	}
	// A host that keeps dropping connections fails after three attempts, all inside the one handshake deadline.
	const fs::path always = temp.root / "always";
	const auto started = std::chrono::steady_clock::now();
	UAM_ASSERT(!uam::remote::RunnerClient(service, TestBridge(always, "exit", dropped)).Connect(&error));
	UAM_ASSERT(ElapsedSince(started) < std::chrono::seconds(10));
	UAM_ASSERT_EQ(error, std::string(kClosed) + " Bridge reported: " + dropped);
	UAM_ASSERT_EQ(BridgeLaunches(always).first, 3);
	// The pauses count against the handshake deadline: with no time left for one, there is no retry.
	uam::remote::RunnerClient brief(service, TestBridge(temp.root / "brief", "exit", dropped));
	brief.SetDeadlines(std::chrono::milliseconds(200), std::chrono::seconds(30));
	UAM_ASSERT(!brief.Connect(&error));
	UAM_ASSERT_EQ(BridgeLaunches(temp.root / "brief").first, 1);
	// A cancel ends the pause before a retry.
	std::stop_source stop;
	const std::jthread cancel = StopAfter(stop, std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::remote::RunnerClient(service, TestBridge(always, "exit", dropped)).Connect(&error, stop.get_token()));
	UAM_ASSERT_EQ(BridgeLaunches(always).first, 4);
}

UAM_TEST(RemoteQueuedWorkFailsAtOnceAfterItsHostStoppedAnswering)
{
	TempDir temp("uam-runner-queued-work");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path attempts = temp.root / "attempts";
	const std::vector<std::string> bridge = TestBridge(attempts, "exit", "ssh: connect to host lab port 22: Operation timed out");
	const std::string expected = std::string(kClosed) + " Bridge reported: ssh: connect to host <host> port 22: Operation timed out";
	const auto queued_at = std::chrono::steady_clock::now();
	std::string error;
	UAM_ASSERT(!uam::remote::RunnerClient(service, bridge).Connect(&error));
	UAM_ASSERT_EQ(error, expected);
	UAM_ASSERT_EQ(BridgeLaunches(attempts).first, 1);
	{
		// Queued before the failure: the same answer, without another connection attempt.
		const uam::remote::ScopedRunnerQueuedWork queued(queued_at);
		error.clear();
		UAM_ASSERT(!uam::remote::RunnerClient(service, bridge).Connect(&error));
		UAM_ASSERT_EQ(error, expected);
		UAM_ASSERT_EQ(BridgeLaunches(attempts).first, 1);
	}
	{
		// Queued after it, such as a retry: the host is tried again.
		const uam::remote::ScopedRunnerQueuedWork queued(std::chrono::steady_clock::now());
		UAM_ASSERT(!uam::remote::RunnerClient(service, bridge).Connect(&error));
		UAM_ASSERT_EQ(BridgeLaunches(attempts).first, 2);
	}
	// Work outside a queue is never refused on another request's failure.
	UAM_ASSERT(!uam::remote::RunnerClient(service, bridge).Connect(&error));
	UAM_ASSERT_EQ(BridgeLaunches(attempts).first, 3);
	{
		// The host answered again after failing: work queued before the failure must reach it, not the old error.
		const fs::path recovered = temp.root / "recovered";
		const std::vector<std::string> recovering = TestBridge(recovered, "exit,serve", "ssh: connect to host lab port 22: Operation timed out");
		const auto before_failure = std::chrono::steady_clock::now();
		UAM_ASSERT(!uam::remote::RunnerClient(service, recovering).Connect(&error));
		UAM_ASSERT(uam::remote::RunnerClient(service, recovering).Connect(&error));
		const uam::remote::ScopedRunnerQueuedWork queued(before_failure);
		UAM_ASSERT(uam::remote::RunnerClient(service, recovering).Connect(&error));
		UAM_ASSERT_EQ(BridgeLaunches(recovered).first, 3);
	}
	{
		// A reconnect in the middle of a piece of work must really try: it is how a started command is found again.
		const fs::path midway = temp.root / "midway";
		const std::vector<std::string> flapping = TestBridge(midway, "serve,exit,serve", "ssh: connect to host lab port 22: Operation timed out");
		const uam::remote::ScopedRunnerQueuedWork queued(std::chrono::steady_clock::now());
		uam::remote::RunnerClient working(service, flapping);
		UAM_ASSERT(working.Connect(&error));
		{
			const uam::remote::ScopedRunnerQueuedWork later(std::chrono::steady_clock::now());
			UAM_ASSERT(!uam::remote::RunnerClient(service, flapping).Connect(&error));
		}
		working.Disconnect();
		UAM_ASSERT(working.Connect(&error));
		UAM_ASSERT_EQ(BridgeLaunches(midway).first, 3);
	}
	// A cancel says nothing about the host, so it must not fail other queued work.
	const fs::path canceled_attempts = temp.root / "canceled-attempts";
	const std::vector<std::string> silent = TestBridge(canceled_attempts, "silent");
	const auto silent_queued_at = std::chrono::steady_clock::now();
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		const uam::remote::ScopedRunnerQueuedWork queued(silent_queued_at);
		std::stop_source stop;
		const std::jthread cancel = StopAfter(stop, std::chrono::milliseconds(150));
		UAM_ASSERT(!uam::remote::RunnerClient(service, silent).Connect(&error, stop.get_token()));
	}
	UAM_ASSERT_EQ(BridgeLaunches(canceled_attempts).first, 2);
}

UAM_TEST(RemoteCliVersionWorkerStopsWithoutWaitingOnASilentHost)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-cli-check-silent-host");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh", "#!/bin/sh\nexec /bin/sleep 30\n"));
	fs::permissions(temp.root / "ssh", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	ScopedEnvVar path("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	ExecutionHost host{"lab", "Lab", "ssh", "lab", "ready",
	    std::string(uam::constants::kAppVersion).substr(1), "macos", "arm64", "", "runner", uam::remote::kRunnerProtocolVersion};
	app.settings.execution_hosts = {host};
	std::string error;
	UAM_ASSERT(ProviderCliCompatibilityService().StartProviderVersionCheck(app, uam::provider_ids::kCodexCli, true, host.id, &error));
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	// Quit joins this worker on the UI thread while its host has not answered the handshake.
	const auto started = std::chrono::steady_clock::now();
	uam::ResetAsyncCommandTask(app.runtime_cli_version_check_task);
	UAM_ASSERT(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
#endif
}
