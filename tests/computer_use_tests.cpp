#include "test_harness.h"
#include "app/uam_control_service.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "computer_use/computer_use_cursor_timer.h"
#include "computer_use/computer_use_input.h"
#include "computer_use/computer_use_install_staging.h"

#include <atomic>
#include <stdexcept>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace uam_test;

UAM_TEST(ComputerUseMcpUsesNestedCompanionWhenPackaged)
{
	TempDir temp("uam-computer-use-mcp");
	const fs::path current = temp.root / "UAM.app/Contents/MacOS/Universal Agent Manager";
	const fs::path companion = temp.root / "UAM.app/Contents/Frameworks/UAM Computer Use.app/Contents/MacOS/UAM Computer Use";
	UAM_ASSERT(fs::create_directories(companion.parent_path()));
	std::ofstream(companion).put('\n');
#if defined(__APPLE__)
	UAM_ASSERT_EQ(uam::computer_use::ResolveMcpExecutablePath(current), uam::paths::Utf8PathString(companion));
	fs::remove(companion);
#endif
	UAM_ASSERT_EQ(uam::computer_use::ResolveMcpExecutablePath(current), uam::paths::Utf8PathString(current));

	const fs::path accented = temp.root / uam::paths::PathFromUtf8("Jos\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC/uam.exe");
	const std::string resolved = uam::computer_use::ResolveMcpExecutablePath(accented);
	UAM_ASSERT(resolved.ends_with("Jos\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC/uam.exe") || resolved.ends_with("Jos\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC\\uam.exe"));
	UAM_ASSERT_EQ(nlohmann::json::parse(nlohmann::json{{"command", resolved}}.dump())["command"], nlohmann::json(resolved));
	// Narrow path text is not UTF-8 on Windows, so neither launch path may use it.
	const std::string source = ReadFile(fs::path(__FILE__).parent_path().parent_path() / "src/computer_use/computer_use_mcp_config.cpp");
	UAM_ASSERT(!source.empty() && source.find(".string()") == std::string::npos);
}

UAM_TEST(SessionSetupThatCannotBeWrittenAsJsonEndsTheStartInsteadOfRepeating)
{
	TempDir temp("uam-setup-exception");
	uam::AppState app;
	app.data_root = temp.root;
	app.settings.computer_use_globally_enabled = true;
	uam::execution_hosts::Normalize(app.settings.execution_hosts);
	ChatSession chat;
	chat.id = "unwritable-setup";
	chat.provider_id = "gemini-cli";
	chat.title = "bad\xF6";
	chat.computer_use_enabled = true;
	chat.workspace_directory = uam::paths::Utf8PathString(temp.root);
	app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.protocol_kind = "gemini-acp";
	session.process_execution_host_id = "local";
	session.running = true;
	session.initialized = true;
	session.queued_user_prompts.push_back({.text = "Keep this", .id = "queued"});
	UAM_ASSERT(!uam::acp_detail::SendSessionSetupIfReady(app, session, app.chats.front()));
	UAM_ASSERT_EQ(session.last_error, std::string("UAM could not prepare the provider session, so no task input was sent."));
	UAM_ASSERT(!session.running); // Polling does not repeat it.
	UAM_ASSERT(session.queue_held && session.queued_user_prompts.size() == 1);
}

UAM_TEST(ComputerUseBackendPreferenceAndEffectiveRoutingAreConservative)
{
	UAM_ASSERT_EQ(uam::computer_use::BackendPreference("auto"), std::string("auto"));
	UAM_ASSERT_EQ(uam::computer_use::BackendPreference("provider"), std::string("provider"));
	UAM_ASSERT_EQ(uam::computer_use::BackendPreference("uam"), std::string("uam"));
	UAM_ASSERT_EQ(uam::computer_use::BackendPreference("native"), std::string("auto"));
	UAM_ASSERT_EQ(uam::computer_use::BackendPreference(" provider "), std::string("auto"));
	UAM_ASSERT(uam::computer_use::ProviderBackendAvailable("codex-cli"));
	UAM_ASSERT(!uam::computer_use::ProviderBackendAvailable("claude-cli"));

	const auto effective_backend = [](std::string provider_id, std::string preference)
	{
		ChatSession chat;
		chat.provider_id = std::move(provider_id);
		chat.computer_use_backend = std::move(preference);
		return uam::computer_use::EffectiveBackend(chat);
	};
	for (const std::string provider : {
	         "codex-cli", "claude-cli", "gemini-cli", "opencode-cli", "copilot-cli"})
		UAM_ASSERT_EQ(effective_backend(provider, "auto"), std::string("uam"));
	UAM_ASSERT_EQ(effective_backend("claude-cli", "provider"), std::string("uam"));
	UAM_ASSERT_EQ(effective_backend("codex-cli", "provider"), std::string("provider"));
}

UAM_TEST(ComputerUseArmedStateSurvivesPollBeforeTargetApproval)
{
	TempDir temp("uam-computer-use-armed");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "armed-chat";
	chat.provider_id = "claude-cli";
	chat.computer_use_backend = "uam";
	app.chats.push_back(chat);

	const fs::path directory = temp.root / "computer-use" / chat.id;
	UAM_ASSERT(fs::create_directories(directory));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "control.json", "{\"state\":\"armed\"}\n"));

	UAM_ASSERT(uam::ComputerUseService::Poll(app));
	UAM_ASSERT(app.chats.front().computer_use_enabled);
	UAM_ASSERT(app.chats.front().computer_use_target_id.empty());
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at(chat.id).state, std::string("armed"));
}

UAM_TEST(ComputerUsePollSkipsUnbackedChatsAndTracksExternalSessionChanges)
{
	TempDir temp("uam-computer-use-poll-discovery");
	uam::AppState app;
	app.data_root = temp.root;
	for (int index = 0; index < 600; ++index)
	{
		ChatSession chat;
		chat.id = "unrelated-chat-" + std::to_string(index);
		chat.provider_id = "claude-cli";
		chat.computer_use_backend = "uam";
		app.chats.push_back(std::move(chat));
	}
	ChatSession tracked;
	tracked.id = "tracked-chat";
	tracked.provider_id = "claude-cli";
	tracked.computer_use_backend = "uam";
	app.chats.push_back(tracked);

	UAM_ASSERT(!uam::ComputerUseService::Poll(app));
	UAM_ASSERT(app.computer_use_by_chat_id.empty());

	const fs::path directory = temp.root / "computer-use" / tracked.id;
	UAM_ASSERT(fs::create_directories(directory));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "control.json",
	    R"({"state":"running","targetId":"42","targetProcessId":"7"})" "\n"));
	UAM_ASSERT(uam::ComputerUseService::Poll(app));
	UAM_ASSERT(app.chats.back().computer_use_enabled);
	UAM_ASSERT_EQ(app.chats.back().computer_use_target_id, std::string("42"));
	const fs::file_time_type first_modified = fs::last_write_time(directory / "control.json");
	UAM_ASSERT(uam::io::WriteTextFile(directory / "control.json",
	    R"({"state":"running","targetId":"43","targetProcessId":"7"})" "\n"));
	fs::last_write_time(directory / "control.json", first_modified + std::chrono::seconds(2));
	UAM_ASSERT(uam::ComputerUseService::Poll(app));
	UAM_ASSERT_EQ(app.chats.back().computer_use_target_id, std::string("43"));

	UAM_ASSERT(fs::remove_all(directory) > 0);
	UAM_ASSERT(uam::ComputerUseService::Poll(app));
	UAM_ASSERT(!app.chats.back().computer_use_enabled);
	UAM_ASSERT(app.chats.back().computer_use_target_id.empty());
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at(tracked.id).state, std::string("stopped"));
}

UAM_TEST(ComputerUseTrustedTaskPersistsAndNamesApplicationsSafely)
{
	TempDir temp("uam-computer-use-task");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "task-chat";
	chat.computer_use_enabled = true;
	app.chats.push_back(chat);
	const fs::path task_path = temp.root / "computer-use" / chat.id / "task.json";
	std::string error;

	UAM_ASSERT(uam::ComputerUseService::PersistTrustedTask(app, chat.id, "Open Safari", &error));
	const nlohmann::json first = nlohmann::json::parse(ReadFile(task_path));
	UAM_ASSERT(!first.value("id", "").empty());
	UAM_ASSERT_EQ(first.value("prompt", ""), std::string("Open Safari"));
	const std::string first_id = first.value("id", "");
	UAM_ASSERT(uam::ComputerUseService::PersistTrustedTask(app, chat.id, "Open Safari", &error));
	const nlohmann::json repeated = nlohmann::json::parse(ReadFile(task_path));
	UAM_ASSERT_EQ(repeated.value("id", ""), first_id);

	UAM_ASSERT(uam::ComputerUseService::PersistTrustedTask(app, chat.id, "Open Firefox", &error));
	const nlohmann::json changed = nlohmann::json::parse(ReadFile(task_path));
	UAM_ASSERT(changed.value("id", "") != first_id);
	UAM_ASSERT_EQ(changed.value("prompt", ""), std::string("Open Firefox"));

	const std::string before_oversize = ReadFile(task_path);
	UAM_ASSERT(!uam::ComputerUseService::PersistTrustedTask(app, chat.id, std::string(1024 * 1024 + 1, 'x'), &error));
	UAM_ASSERT_EQ(ReadFile(task_path), before_oversize);

	ChatSession remote = chat;
	remote.id = "remote-task-chat";
	remote.execution_host_id = "remote";
	app.chats.push_back(remote);
	UAM_ASSERT(!uam::ComputerUseService::PersistTrustedTask(app, remote.id, "Open Safari", &error));
	UAM_ASSERT(!fs::exists(temp.root / "computer-use" / remote.id / "task.json"));

	UAM_ASSERT(uam::computer_use::ApplicationNamedInTask("Open SAFARI now", "Safari"));
	UAM_ASSERT(!uam::computer_use::ApplicationNamedInTask("Open Safariland", "Safari"));
	UAM_ASSERT(uam::computer_use::ApplicationNamedInTask("Use Google Chrome browser", "Google Chrome"));
}

UAM_TEST(RemoteComputerUseFailsClosedBeforeProviderLaunchOrInput)
{
	ChatSession chat;
	chat.id = "remote-chat";
	chat.execution_host_id = "lab";
	chat.provider_id = "codex-cli";
	chat.computer_use_backend = "provider";
	chat.computer_use_enabled = true;
	UAM_ASSERT(!uam::computer_use::AvailableForChat(chat));

	const auto arguments = uam::BuildAcpLaunchArgvForTests(chat);
	const auto has_pair = [&arguments](std::string_view first, std::string_view second)
	{
		for (std::size_t index = 0; index + 1 < arguments.size(); ++index)
			if (arguments[index] == first && arguments[index + 1] == second) return true;
		return false;
	};
	UAM_ASSERT(has_pair("--disable", "computer_use"));
	UAM_ASSERT(!std::ranges::any_of(arguments, [](const std::string& argument)
	    { return argument.find("mcp_servers.uam-computer.") != std::string::npos; }));
	UAM_ASSERT(uam::computer_use::AcpMcpServers(chat).empty());

	TempDir temp("uam-remote-computer-use-disabled");
	uam::AppState app;
	app.data_root = temp.root;
	app.chats.push_back(chat);
	std::string error;
	UAM_ASSERT(!uam::ComputerUseService::SetControlState(app, chat.id, "running", &error));
	UAM_ASSERT(error.find("remote") != std::string::npos);
	UAM_ASSERT(!fs::exists(temp.root / "computer-use" / chat.id));
}

UAM_TEST(ExecutionHostsNormalizeAndPersistWithoutCredentials)
{
	UAM_ASSERT_EQ(uam::execution_hosts::Find({}, "local")->id, std::string("local"));
	UAM_ASSERT_EQ(uam::execution_hosts::Find({}, "")->id, std::string("local"));
	UAM_ASSERT(uam::execution_hosts::Find({}, "missing-remote") == nullptr);
	std::vector<ExecutionHost> hosts = {
	    {.id = "local", .label = "spoof", .transport = "ssh", .ssh_alias = "bad"},
	    {.id = "lab", .label = "Home lab", .transport = "wrong", .ssh_alias = "uam-lab",
	     .runner_directory = "helpers/uam"},
	    {.id = "bad id", .label = "Dropped", .transport = "ssh", .ssh_alias = "bad"},
	    {.id = "lab", .label = "Duplicate", .transport = "ssh", .ssh_alias = "other"},
	};
	uam::execution_hosts::Normalize(hosts);
	UAM_ASSERT_EQ(hosts.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(hosts[0].id, std::string("local"));
	UAM_ASSERT_EQ(hosts[0].transport, std::string("local"));
	UAM_ASSERT_EQ(hosts[1].id, std::string("lab"));
	UAM_ASSERT_EQ(hosts[1].transport, std::string("ssh"));
	UAM_ASSERT_EQ(hosts[1].runner_directory, std::string("helpers/uam"));

	TempDir temp("uam-execution-host-settings");
	AppSettings settings;
	settings.execution_hosts = hosts;
	const fs::path path = temp.root / "settings.txt";
	UAM_ASSERT(SettingsStore::Save(path, settings));
	const std::string persisted = ReadFile(path);
	UAM_ASSERT(persisted.find("uam-lab") != std::string::npos);
	UAM_ASSERT(persisted.find("private") == std::string::npos);

	AppSettings loaded;
	UAM_ASSERT(SettingsStore::Load(path, loaded).loaded);
	UAM_ASSERT_EQ(loaded.execution_hosts.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(loaded.execution_hosts[1].ssh_alias, std::string("uam-lab"));
	UAM_ASSERT_EQ(loaded.execution_hosts[1].runner_directory, std::string("helpers/uam"));
}

UAM_TEST(ComputerUseSettingsRoundTripPreservesStableApplicationPolicy)
{
	TempDir temp("uam-computer-use-settings");
	AppSettings settings;
	settings.computer_use_allowlist_enabled = true;
	settings.computer_use_allowed_applications = {{"bundleId", "com.apple.TextEdit"}, {"executablePath", "/usr/bin/Calculator"}};
	const fs::path path = temp.root / "settings.txt";
	UAM_ASSERT(SettingsStore::Save(path, settings));
	AppSettings loaded;
	UAM_ASSERT(SettingsStore::Load(path, loaded).loaded);
	UAM_ASSERT(loaded.computer_use_allowlist_enabled);
	UAM_ASSERT_EQ(loaded.computer_use_allowed_applications.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(loaded.computer_use_allowed_applications[0].identity, std::string("com.apple.TextEdit"));
	UAM_ASSERT_EQ(loaded.computer_use_allowed_applications[1].identity_kind, std::string("executablepath"));
}

UAM_TEST(ComputerUseSettingsKeepRulesSavedWithAProcessNumber)
{
	TempDir temp("uam-computer-use-process-rules");
	AppSettings settings;
	settings.computer_use_allowed_applications = {
	    {"bundleId", "pid:812|com.apple.TextEdit"}, {"bundleId", "com.apple.TextEdit"},
	    {"executablePath", R"(pid:44|C:\Windows\notepad.exe)"}, {"executablePath", "/opt/pid:7|tool"}, {"bundleId", "pid:9|"}};
	const fs::path path = temp.root / "settings.txt";
	UAM_ASSERT(SettingsStore::Save(path, settings));
	AppSettings loaded;
	UAM_ASSERT(SettingsStore::Load(path, loaded).loaded);
	const std::vector<ComputerUseApplicationRule> expected = {
	    {"bundleid", "com.apple.TextEdit"}, {"executablepath", R"(C:\Windows\notepad.exe)"}, {"executablepath", "/opt/pid:7|tool"}};
	UAM_ASSERT_EQ(loaded.computer_use_allowed_applications, expected);
}

UAM_TEST(ComputerUseCodexLaunchSelectsExactlyOneController)
{
	const auto has_pair = [](const std::vector<std::string>& arguments,
	                          std::string_view first, std::string_view second)
	{
		for (std::size_t index = 0; index + 1 < arguments.size(); ++index)
			if (arguments[index] == first && arguments[index + 1] == second) return true;
		return false;
	};
	const auto injects_uam = [](const std::vector<std::string>& arguments)
	{
		return std::ranges::any_of(arguments, [](const std::string& argument)
		    { return argument.find("mcp_servers.uam-computer.") != std::string::npos; });
	};
	const auto auto_approves_uam = [](const std::vector<std::string>& arguments)
	{
		return std::ranges::find(arguments,
		    "mcp_servers.uam-computer.default_tools_approval_mode=\"approve\"") !=
		    arguments.end();
	};
	const auto waits_for_uam_approval = [](const std::vector<std::string>& arguments)
	{
		return std::ranges::find(arguments,
		    "mcp_servers.uam-computer.tool_timeout_sec=300") != arguments.end();
	};

	ChatSession chat;
	chat.id = "computer-chat";
	chat.provider_id = "codex-cli";
	chat.computer_use_enabled = true;
	chat.computer_use_target_id = "42";
	chat.computer_use_target_process_id = "7";

	chat.computer_use_backend = "auto";
	const auto automatic = uam::BuildAcpLaunchArgvForTests(chat);
	UAM_ASSERT(has_pair(automatic, "--disable", "computer_use"));
	UAM_ASSERT(!has_pair(automatic, "--enable", "computer_use"));
	UAM_ASSERT(injects_uam(automatic));
	UAM_ASSERT(auto_approves_uam(automatic));
	UAM_ASSERT(waits_for_uam_approval(automatic));

	chat.computer_use_backend = "provider";
	const auto provider = uam::BuildAcpLaunchArgvForTests(chat);
	UAM_ASSERT(has_pair(provider, "--enable", "computer_use"));
	UAM_ASSERT(!has_pair(provider, "--disable", "computer_use"));
	UAM_ASSERT(!injects_uam(provider));

	chat.computer_use_backend = "uam";
	const auto uam = uam::BuildAcpLaunchArgvForTests(chat);
	UAM_ASSERT(has_pair(uam, "--disable", "computer_use"));
	UAM_ASSERT(injects_uam(uam));
	UAM_ASSERT(auto_approves_uam(uam));
	UAM_ASSERT(waits_for_uam_approval(uam));

	chat.computer_use_enabled = false;
	const auto disabled = uam::BuildAcpLaunchArgvForTests(chat);
	UAM_ASSERT(has_pair(disabled, "--disable", "computer_use"));
	UAM_ASSERT(injects_uam(disabled));

	chat.computer_use_backend = "provider";
	const auto provider_disabled = uam::BuildAcpLaunchArgvForTests(chat);
	UAM_ASSERT(has_pair(provider_disabled, "--disable", "computer_use"));
	UAM_ASSERT(!injects_uam(provider_disabled));
}

UAM_TEST(ComputerUseStructuredFallbackProvidersInjectUam)
{
	ChatSession chat;
	chat.id = "computer-chat";
	chat.computer_use_enabled = true;
	chat.computer_use_target_id = "42";
	chat.computer_use_target_process_id = "7";

	chat.provider_id = "claude-cli";
	for (const std::string backend : {"auto", "uam"})
	{
		chat.computer_use_backend = backend;
		const auto arguments = uam::BuildAcpLaunchArgvForTests(chat);
		const auto mcp_flag = std::ranges::find(arguments, std::string("--mcp-config"));
		UAM_ASSERT(mcp_flag != arguments.end() && mcp_flag + 1 != arguments.end());
		const nlohmann::json config = nlohmann::json::parse(*(mcp_flag + 1));
		UAM_ASSERT(config["mcpServers"].contains(uam::computer_use::kMcpServerName));
		const auto allowed_tools = std::ranges::find(arguments, std::string("--allowedTools"));
		UAM_ASSERT(allowed_tools != arguments.end() && allowed_tools + 1 != arguments.end());
		UAM_ASSERT_EQ(*(allowed_tools + 1), std::string("mcp__uam-computer__computer_observe,mcp__uam-computer__computer_action"));
	}

	chat.computer_use_backend = "auto";
	for (const std::string provider_id : {"gemini-cli", "opencode-cli", "copilot-cli"})
	{
		chat.provider_id = provider_id;
		std::string method;
		const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById(provider_id);
		nlohmann::json setup = runtime.OnAcpBuildSetupRequest(41, chat, "/tmp/project", true, method);
		runtime.PrepareStructuredMessage(uam::AcpSessionState{}, setup);
		const nlohmann::json& servers = setup["params"]["mcpServers"];
		UAM_ASSERT_EQ(servers.size(), static_cast<std::size_t>(1));
		if (provider_id == "copilot-cli")
		{
			UAM_ASSERT_EQ(method, std::string("session.create"));
			UAM_ASSERT(servers.is_object() && servers.contains(uam::computer_use::kMcpServerName));
			const auto& server = servers[uam::computer_use::kMcpServerName];
			UAM_ASSERT_EQ(server["command"], nlohmann::json(uam::computer_use::McpExecutablePath()));
			UAM_ASSERT_EQ(server["args"], nlohmann::json(uam::computer_use::McpServerArguments(chat)));
			UAM_ASSERT_EQ(server["env"], nlohmann::json::object());
			UAM_ASSERT_EQ(server["tools"], nlohmann::json::array({"*"}));
			UAM_ASSERT(!server.contains("name"));
			const auto arguments = uam::BuildAcpLaunchArgvForTests(chat);
			UAM_ASSERT(uam::ranges::Contains(arguments,
			    "--allow-tool=uam-computer(computer_observe),uam-computer(computer_action)"));
		}
		else
		{
			UAM_ASSERT(servers.is_array());
			UAM_ASSERT_EQ(servers[0].value("name", ""), std::string(uam::computer_use::kMcpServerName));
		}
		if (provider_id == "gemini-cli")
		{
			const auto arguments = uam::BuildAcpLaunchArgvForTests(chat);
			const auto policy = std::ranges::find(arguments, std::string("--policy"));
			UAM_ASSERT(policy != arguments.end() && policy + 1 != arguments.end());
			UAM_ASSERT_EQ(std::filesystem::path(*(policy + 1)).filename().string(),
			    std::string("gemini-policy.toml"));
		}
	}
}

UAM_TEST(ComputerUseToolSurfaceIsSmallBoundedAndAnnotated)
{
	const nlohmann::json tools = uam::computer_use::ToolDefinitionsForTests();
	UAM_ASSERT_EQ(tools.size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(tools[0].value("name", ""), std::string("computer_observe"));
	UAM_ASSERT_EQ(tools[1].value("name", ""), std::string("computer_action"));
	UAM_ASSERT(tools[0]["annotations"].value("readOnlyHint", false));
	UAM_ASSERT(!tools[1]["annotations"].value("readOnlyHint", true));
	UAM_ASSERT(!tools[0]["annotations"].value("idempotentHint", true));
	UAM_ASSERT(!tools[1]["annotations"].value("idempotentHint", true));
	UAM_ASSERT(tools[1]["annotations"].value("destructiveHint", false));
	UAM_ASSERT(tools[0]["inputSchema"]["additionalProperties"] == false);
	UAM_ASSERT(tools[0]["inputSchema"]["properties"].contains("target"));
	UAM_ASSERT_EQ(tools[0]["inputSchema"]["properties"]["target"].value("maxLength", 0), 160);
#if defined(__APPLE__)
	constexpr bool opens_applications = true;
#else
	constexpr bool opens_applications = false;
#endif
	for (const std::string& text : {tools[0].value("description", ""), tools[0]["inputSchema"]["properties"]["target"].value("description", "")})
		UAM_ASSERT_EQ(text.find("opened automatically") != std::string::npos, opens_applications);
	UAM_ASSERT(tools[0].value("description", "").find("asked in UAM to allow each app") != std::string::npos);
	UAM_ASSERT_EQ(tools[1]["inputSchema"]["properties"]["durationMs"].value("maximum", 0), 2000);
	UAM_ASSERT(tools[1]["inputSchema"]["properties"].contains("elementId"));
	UAM_ASSERT(tools[1]["inputSchema"]["properties"].contains("clickCount"));
	UAM_ASSERT(tools[1]["inputSchema"]["properties"]["coordinateSpace"]["enum"] ==
	           nlohmann::json::array({"normalized_1000", "image_pixels"}));
	UAM_ASSERT(tools[1]["inputSchema"]["properties"]["action"]["enum"] ==
	    nlohmann::json::array({"move", "click", "drag", "scroll", "type", "hotkey", "wait"}));
}

UAM_TEST(ComputerUsePointerCoordinatesConvertOnlyTrustedNormalizedInput)
{
	uam::computer_use::Capture capture;
	capture.ok = true;
	capture.width = 800;
	capture.height = 600;

	uam::computer_use::Action action;
	action.kind = "click";
	action.x = 12;
	action.y = 34;
	UAM_ASSERT(!uam::computer_use::ConvertPointerCoordinates(action, capture, {}).has_value());
	UAM_ASSERT_EQ(action.x, 12.0);
	UAM_ASSERT_EQ(action.y, 34.0);

	UAM_ASSERT(!uam::computer_use::ConvertPointerCoordinates(
	                 action, capture, {{"coordinateSpace", "image_pixels"}})
	                 .has_value());
	UAM_ASSERT_EQ(action.x, 12.0);
	UAM_ASSERT_EQ(action.y, 34.0);

	action.x = 0;
	action.y = 0;
	UAM_ASSERT(!uam::computer_use::ConvertPointerCoordinates(
	                 action, capture,
	                 {{"coordinateSpace", "normalized_1000"}, {"x", 125}, {"y", 250}})
	                 .has_value());
	UAM_ASSERT_EQ(action.x, 100.0);
	UAM_ASSERT_EQ(action.y, 150.0);

	action.kind = "drag";
	UAM_ASSERT(!uam::computer_use::ConvertPointerCoordinates(
	                 action, capture,
	                 {{"coordinateSpace", "normalized_1000"}, {"x", 125}, {"y", 250},
	                  {"endX", 750}, {"endY", 500}})
	                 .has_value());
	UAM_ASSERT_EQ(action.end_x, 600.0);
	UAM_ASSERT_EQ(action.end_y, 300.0);

	const auto rejects = [&](uam::computer_use::Action candidate, const nlohmann::json& arguments)
	{
		return uam::computer_use::ConvertPointerCoordinates(candidate, capture, arguments).has_value();
	};
	uam::computer_use::Action click;
	click.kind = "click";
	UAM_ASSERT(rejects(click, {{"coordinateSpace", 1}, {"x", 1}, {"y", 1}}));
	UAM_ASSERT(rejects(click, {{"coordinateSpace", "unknown"}, {"x", 1}, {"y", 1}}));
	UAM_ASSERT(rejects(click, {{"coordinateSpace", "normalized_1000"}, {"x", -1}, {"y", 1}}));
	UAM_ASSERT(rejects(click, {{"coordinateSpace", "normalized_1000"}, {"x", 1000}, {"y", 1}}));
	UAM_ASSERT(rejects(click, {{"coordinateSpace", "normalized_1000"}, {"x", true}, {"y", 1}}));
	UAM_ASSERT(rejects(click, {{"coordinateSpace", "normalized_1000"},
	                           {"x", std::numeric_limits<double>::quiet_NaN()}, {"y", 1}}));

	uam::computer_use::Action move;
	move.kind = "move";
	UAM_ASSERT(rejects(move, {{"coordinateSpace", "normalized_1000"}, {"x", 1}, {"y", 1},
	                           {"elementId", 1}}));
	move.kind = "type";
	UAM_ASSERT(rejects(move, {{"coordinateSpace", "normalized_1000"}, {"x", 1}, {"y", 1}}));

	uam::computer_use::Capture stale = capture;
	stale.ok = false;
	UAM_ASSERT(uam::computer_use::ConvertPointerCoordinates(
	               click, stale, {{"coordinateSpace", "normalized_1000"}, {"x", 1}, {"y", 1}})
	               .has_value());
	stale.ok = true;
	stale.width = 0;
	UAM_ASSERT(uam::computer_use::ConvertPointerCoordinates(
	               click, stale, {{"coordinateSpace", "normalized_1000"}, {"x", 1}, {"y", 1}})
	               .has_value());

	UAM_ASSERT(rejects(action, {{"coordinateSpace", "normalized_1000"}, {"x", 1}, {"y", 1},
	                           {"endX", 1}}));
}

UAM_TEST(ComputerUseElementReferencesRejectStaleIdentityState)
{
	uam::computer_use::Capture reference;
	reference.elements.push_back({7, "button", "Save", 10, 20, 80, 30, true});
	uam::computer_use::Capture current = reference;
	UAM_ASSERT(uam::computer_use::ElementReferenceIsCurrentForTests(reference, current, 7));
	current.elements[0].label = "Delete";
	UAM_ASSERT(!uam::computer_use::ElementReferenceIsCurrentForTests(reference, current, 7));
	current = reference;
	current.elements[0].enabled = false;
	UAM_ASSERT(!uam::computer_use::ElementReferenceIsCurrentForTests(reference, current, 7));
	current = reference;
	current.elements[0].x += 1;
	UAM_ASSERT(!uam::computer_use::ElementReferenceIsCurrentForTests(reference, current, 7));
	current = reference;
	current.elements.clear();
	UAM_ASSERT(!uam::computer_use::ElementReferenceIsCurrentForTests(reference, current, 7));
}

UAM_TEST(ComputerUseMcpRejectsStorageUnsafeChatIds)
{
	TempDir temp("uam-computer-use-unsafe-id");
	ScopedEnvVar data_root("UAM_DATA_DIR", temp.root.string());

	UAM_ASSERT(uam::computer_use::IsPortableMcpChatId("chat_123-ABC"));
	UAM_ASSERT(!uam::computer_use::IsPortableMcpChatId(std::string(129, 'a')));
	for (const std::string chat_id : {"..", "a..b", "D:payload", "a?b", "CON", "com1", "LPT9"})
	{
		UAM_ASSERT(!uam::computer_use::IsPortableMcpChatId(chat_id));
		std::ostringstream error_output;
		std::streambuf* previous_error = std::cerr.rdbuf(error_output.rdbuf());
		const int exit_code = uam::computer_use::RunMcpServer({
		    uam::computer_use::kMcpServerFlag, "--chat-id", chat_id,
		    "--target-id", "1", "--target-pid", "1"});
		std::cerr.rdbuf(previous_error);
		UAM_ASSERT_EQ(exit_code, 2);
	}
	UAM_ASSERT(!fs::exists(temp.root / "computer-use"));
}

UAM_TEST(ComputerUseMcpNegotiatesAndListsOnlyItsSmallToolSurface)
{
	TempDir temp("uam-computer-use-mcp");
	ScopedEnvVar data_root("UAM_DATA_DIR", temp.root.string());
	std::string requests((1024 * 1024) + 1, 'x');
	requests += "\n"
	            R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{}})"
	            "\n"
	            R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})"
	            "\n"
	            R"({"jsonrpc":"2.0","id":3,"method":"initialize","params":{"protocolVersion":"2099-01-01"}})"
	            "\n";
	std::istringstream input(std::move(requests));
	std::ostringstream output;
	std::streambuf* previous_input = std::cin.rdbuf(input.rdbuf());
	std::streambuf* previous_output = std::cout.rdbuf(output.rdbuf());
	const int exit_code = uam::computer_use::RunMcpServer({
	    uam::computer_use::kMcpServerFlag, "--chat-id", "test-chat"});
	std::cin.rdbuf(previous_input);
	std::cin.clear();
	std::cout.rdbuf(previous_output);

	UAM_ASSERT_EQ(exit_code, 0);
	std::vector<nlohmann::json> responses;
	std::istringstream response_stream(output.str());
	std::string line;
	while (std::getline(response_stream, line)) responses.push_back(nlohmann::json::parse(line));
	UAM_ASSERT_EQ(responses.size(), static_cast<std::size_t>(4));
	UAM_ASSERT_EQ(responses[0]["error"].value("code", 0), -32700);
	UAM_ASSERT(responses[1]["result"].is_object());
	UAM_ASSERT_EQ(responses[2]["result"]["tools"].size(), static_cast<std::size_t>(2));
	UAM_ASSERT_EQ(responses[3]["result"].value("protocolVersion", ""),
	    std::string("2025-06-18"));
}

UAM_TEST(ComputerUseSecondChatServerCanRunWhileControllerLockIsHeld)
{
	TempDir temp("uam-computer-use-multiple-chats");
	ScopedEnvVar data_root("UAM_DATA_DIR", temp.root.string());
	std::string lock_error;
	UAM_ASSERT(uam::computer_use::AcquireControllerLock(&lock_error));

	std::istringstream input;
	std::streambuf* previous_input = std::cin.rdbuf(input.rdbuf());
	const int exit_code = uam::computer_use::RunMcpServer({
	    uam::computer_use::kMcpServerFlag, "--chat-id", "second-chat",
	    "--target-id", "42", "--target-pid", "7"});
	std::cin.rdbuf(previous_input);
	std::cin.clear();
	uam::computer_use::ReleaseControllerLock();

	UAM_ASSERT_EQ(exit_code, 0);
}

UAM_TEST(ComputerUseControlStateIsIsolatedPerChat)
{
	TempDir temp("uam-computer-use-chat-isolation");
	uam::AppState app;
	app.data_root = temp.root;
	for (const std::string id : {"first-chat", "second-chat"})
	{
		ChatSession chat;
		chat.id = id;
		app.chats.push_back(chat);
		fs::create_directories(temp.root / "computer-use" / id);
	}
	UAM_ASSERT(uam::io::WriteTextFile(
	    temp.root / "computer-use" / "first-chat" / "control.json",
	    R"({"state":"running","targetKind":"window","targetId":"11","targetProcessId":"101","targetTitle":"First target","targetInputMode":"foreground"})" "\n"));
	UAM_ASSERT(uam::io::WriteTextFile(
	    temp.root / "computer-use" / "second-chat" / "control.json",
	    R"({"state":"running","targetKind":"window","targetId":"22","targetProcessId":"202","targetTitle":"Second target","targetInputMode":"foreground"})" "\n"));

	UAM_ASSERT(uam::ComputerUseService::Poll(app));
	UAM_ASSERT(app.chats[0].computer_use_enabled);
	UAM_ASSERT(app.chats[1].computer_use_enabled);
	UAM_ASSERT_EQ(app.chats[0].computer_use_target_id, std::string("11"));
	UAM_ASSERT_EQ(app.chats[1].computer_use_target_id, std::string("22"));

	std::string error;
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "paused", &error));
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at("first-chat").state, std::string("paused"));
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at("second-chat").state, std::string("running"));
	UAM_ASSERT(app.chats[1].computer_use_enabled);

	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "running", &error));
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at("first-chat").state, std::string("running"));
	const auto pause_count = [&temp]() {
		return nlohmann::json::parse(ReadFile(temp.root / "computer-use" / "first-chat" / "control.json")).value(uam::computer_use::kPauseCountField, 0);
	};
	UAM_ASSERT_EQ(pause_count(), 1);
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "paused", &error));
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "running", &error));
	UAM_ASSERT_EQ(pause_count(), 2);
	UAM_ASSERT_EQ(app.chats[0].computer_use_target_id, std::string("11"));

	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "stopped", &error));
	UAM_ASSERT(!app.chats[0].computer_use_enabled);
	UAM_ASSERT(app.chats[1].computer_use_enabled);

	// Neither button turns control on again after it ended.
	for (const char* state : {"paused", "running"})
	{
		UAM_ASSERT(!uam::ComputerUseService::SetControlState(app, "first-chat", state, &error));
		UAM_ASSERT(error.find("Turn it on again") != std::string::npos);
		UAM_ASSERT(!app.chats[0].computer_use_enabled);
	}

	// Control can be paused before the agent has selected a window, and goes back to waiting for one.
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "armed", &error));
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "paused", &error));
	UAM_ASSERT(app.chats[0].computer_use_enabled);
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at("first-chat").state, std::string("paused"));
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "running", &error));
	UAM_ASSERT(app.chats[0].computer_use_enabled);
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at("first-chat").state, std::string("armed"));
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "first-chat", "stopped", &error));
	UAM_ASSERT_EQ(app.chats[1].computer_use_target_id, std::string("22"));
}

UAM_TEST(ComputerUseScrollsTheSameWayOnEveryComputer)
{
	using namespace uam::computer_use;
	// Down and right are positive for the agent; the macOS wheels count up and left, the Windows ones up and right.
	UAM_ASSERT_EQ(MacScrollDelta(300), -300);
	UAM_ASSERT_EQ(MacScrollDelta(-12.6), 13);
	UAM_ASSERT_EQ(WindowsVerticalWheel(300), -360);
	UAM_ASSERT_EQ(WindowsVerticalWheel(-300), 360);
	UAM_ASSERT_EQ(WindowsHorizontalWheel(300), 360);
	UAM_ASSERT_EQ(WindowsHorizontalWheel(-2000), -2400);
	// A small scroll still moves, because many Windows applications ignore less than one wheel step.
	UAM_ASSERT_EQ(WindowsVerticalWheel(5), -120);
	UAM_ASSERT_EQ(WindowsVerticalWheel(0), 0);
	for (const nlohmann::json& tool : ToolDefinitionsForTests())
	{
		if (tool["name"] != "computer_action") continue;
		const nlohmann::json& properties = tool["inputSchema"]["properties"];
		UAM_ASSERT(properties["deltaY"]["description"].get<std::string>().find("positive moves down") != std::string::npos);
		UAM_ASSERT(properties["deltaX"]["description"].get<std::string>().find("positive moves right") != std::string::npos);
		UAM_ASSERT(properties["keys"]["description"].get<std::string>().find("Supported keys:") != std::string::npos);
	}
}

UAM_TEST(ComputerUseWindowsChordsPressTheRealKeys)
{
	using namespace uam::computer_use;
	const auto pressed = [](const std::vector<std::uint16_t>& keys) {
		std::string result;
		for (const WindowsChordKey& key : WindowsChord(keys).value_or(std::vector<WindowsChordKey>{}))
			result += std::to_string(key.virtual_key) + (key.extended ? "e " : " ");
		return result;
	};
	constexpr std::uint16_t shift = 0x10, control = 0x11, plus = 0x1BB, letter_a = 0x41, left = 0x25, delete_key = 0x2E;
	UAM_ASSERT_EQ(pressed({control, letter_a}), std::string("17 65 "));
	UAM_ASSERT_EQ(pressed({control, plus}), std::string("17 16 187 "));
	UAM_ASSERT_EQ(pressed({control, shift, plus}), std::string("17 16 187 "));
	UAM_ASSERT_EQ(pressed({shift, left}), std::string("16 37e "));
	UAM_ASSERT_EQ(pressed({delete_key}), std::string("46e "));
	// Ctrl+1 is the digit's own key on a layout that types 1 with Shift; 1 alone still needs that Shift.
	std::vector<std::uint16_t> shortcut = {control, std::uint16_t{0x131}};
	PressShortcutDigitsWithoutShift({"ctrl", "1"}, shortcut);
	UAM_ASSERT_EQ(pressed(shortcut), std::string("17 49 "));
	std::vector<std::uint16_t> digit = {std::uint16_t{0x131}};
	PressShortcutDigitsWithoutShift({"1"}, digit);
	UAM_ASSERT_EQ(pressed(digit), std::string("16 49 "));
	// AltGr characters need Ctrl and Alt; other modifiers cannot be sent.
	UAM_ASSERT_EQ(pressed({std::uint16_t{0x651}}), std::string("17 18 81 "));
	UAM_ASSERT(!WindowsChord({std::uint16_t{0x841}}));
}

UAM_TEST(ComputerUseCursorHidesWhenIdleOrStopped)
{
	using namespace std::chrono_literals;
	std::atomic<bool> running = true;
	std::atomic<int> hidden = 0;
	const auto hidden_reaches = [&hidden](int count) {
		for (int attempt = 0; attempt < 500 && hidden < count; ++attempt) std::this_thread::sleep_for(10ms);
		return hidden == count;
	};
	{
		uam::computer_use::CursorTimer cursor(50ms, [&running]() { return running.load(); }, [&hidden]() { ++hidden; }, 10ms);
		cursor.HideNow();
		UAM_ASSERT_EQ(hidden.load(), 0);
		// An action may take longer than the idle time without losing its cursor.
		cursor.ActionStarted();
		std::this_thread::sleep_for(150ms);
		UAM_ASSERT_EQ(hidden.load(), 0);
		cursor.ActionFinished();
		UAM_ASSERT(hidden_reaches(1));
		cursor.ActionStarted();
		running = false;
		UAM_ASSERT(hidden_reaches(2));
		running = true;
		cursor.ActionStarted();
		cursor.HideNow();
		UAM_ASSERT_EQ(hidden.load(), 3);
		cursor.ActionStarted();
	}
	UAM_ASSERT_EQ(hidden.load(), 4);
}

UAM_TEST(ComputerUseActionResultsPreventDuplicateInput)
{
	const nlohmann::json failure = uam::computer_use::ActionAppliedFailureForTests(
	    "Action completed, but capture failed.", "8");
	UAM_ASSERT(failure.value("isError", false));
	UAM_ASSERT(failure["structuredContent"].value("actionApplied", false));
	UAM_ASSERT_EQ(failure["structuredContent"].value("frameId", ""), std::string("8"));
	UAM_ASSERT(failure["content"][0].value("text", "").find("frameId: 8") != std::string::npos);
	UAM_ASSERT(failure["content"][0].value("text", "").find("actionApplied: true") != std::string::npos);
	UAM_ASSERT(failure["content"][0].value("text", "").find("does not verify the intended outcome") != std::string::npos);

	const nlohmann::json stale = uam::computer_use::StaleFrameFailureForTests("The supplied frameId '21' is stale; the current frameId is '22'. No input was applied.", "22");
	UAM_ASSERT(!stale.value("isError", true));
	UAM_ASSERT(stale["structuredContent"].value("staleFrame", false));
	UAM_ASSERT(stale["structuredContent"].value("actionRejected", false));
	UAM_ASSERT(!stale["structuredContent"].value("actionApplied", true));
	UAM_ASSERT_EQ(stale["structuredContent"].value("frameId", ""), std::string("22"));
	UAM_ASSERT(stale["content"][0].value("text", "").find("Screenshot: 1024x642 pixels") != std::string::npos);
	UAM_ASSERT(stale["content"][0].value("text", "").find("actionApplied: false") != std::string::npos);
	UAM_ASSERT(std::ranges::any_of(stale["content"], [](const nlohmann::json& item) { return item.value("type", "") == "image"; }));

	const nlohmann::json observation =
	    uam::computer_use::ObservationSuccessForTests("12");
	UAM_ASSERT(observation["content"][0].value("text", "").find("Screenshot: 1024x661 pixels") != std::string::npos);
	UAM_ASSERT_EQ(observation["structuredContent"].value("frameId", ""),
	    std::string("12"));
	UAM_ASSERT(!observation["structuredContent"].value("elementsTruncated", true));
	UAM_ASSERT(observation["content"][0].value("text", "").find("frameId: 12") !=
	    std::string::npos);
	UAM_ASSERT(observation["content"][0].value("text", "").find("actionApplied: false") !=
	    std::string::npos);
	const nlohmann::json truncated = uam::computer_use::ObservationSuccessForTests("13", true);
	UAM_ASSERT(truncated["structuredContent"].value("elementsTruncated", false));
	UAM_ASSERT(truncated["content"][0].value("text", "").find("element list is incomplete") != std::string::npos);

	const nlohmann::json wait = uam::computer_use::WaitSuccessForTests("9");
	UAM_ASSERT(!wait.value("isError", true));
	UAM_ASSERT(!wait["structuredContent"].value("actionApplied", true));
	UAM_ASSERT(wait["content"][0].value("text", "").find("computer_observe") != std::string::npos);
}

UAM_TEST(ComputerUseModelMustNameItsTargetBeforeSelection)
{
	TempDir temp("uam-computer-use-request");
	ScopedEnvVar data_root("UAM_DATA_DIR", temp.root.string());
	AppSettings settings;
	settings.computer_use_globally_enabled = true;
	UAM_ASSERT(SettingsStore::Save(AppPaths::SettingsFilePath(temp.root), settings));
	const fs::path directory = temp.root / "computer-use" / "request-chat";
	UAM_ASSERT(fs::create_directories(directory));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "control.json", R"({"state":"armed"})" "\n"));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "task.json", R"({"id":"task-1","prompt":"Open Firefox"})" "\n"));
	std::istringstream input(
	    R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"computer_observe","arguments":{}}})"
	    "\n");
	std::ostringstream output;
	std::streambuf* previous_input = std::cin.rdbuf(input.rdbuf());
	std::streambuf* previous_output = std::cout.rdbuf(output.rdbuf());
	const int exit_code = uam::computer_use::RunMcpServer({
	    uam::computer_use::kMcpServerFlag, "--chat-id", "request-chat"});
	std::cin.rdbuf(previous_input);
	std::cin.clear();
	std::cout.rdbuf(previous_output);

	UAM_ASSERT_EQ(exit_code, 0);
	const nlohmann::json response = nlohmann::json::parse(output.str());
	UAM_ASSERT(response["result"].value("isError", false));
	const std::string response_text = response["result"]["content"][0].value("text", "");
	UAM_ASSERT(response_text.find("Call computer_observe with target") != std::string::npos);
	UAM_ASSERT(response["result"]["content"][0].value("text", "").find(
	               "UAM will ask") == std::string::npos);
	const fs::path request_path =
	    temp.root / "computer-use" / "request-chat" / "request.json";
	UAM_ASSERT(!fs::exists(request_path));
}

UAM_TEST(ComputerUseMcpCannotReenableStoppedControl)
{
	TempDir temp("uam-computer-use-stopped");
	ScopedEnvVar data_root("UAM_DATA_DIR", temp.root.string());
	const fs::path directory = temp.root / "computer-use" / "stopped-chat";
	UAM_ASSERT(fs::create_directories(directory));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "control.json", R"({"state":"stopped"})" "\n"));
	AppSettings settings;
	settings.computer_use_globally_enabled = true;
	UAM_ASSERT(SettingsStore::Save(AppPaths::SettingsFilePath(temp.root), settings));
	std::istringstream input(
	    R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"computer_observe","arguments":{"target":"anything"}}})"
	    "\n");
	std::ostringstream output;
	std::streambuf* previous_input = std::cin.rdbuf(input.rdbuf());
	std::streambuf* previous_output = std::cout.rdbuf(output.rdbuf());
	const int exit_code = uam::computer_use::RunMcpServer({
	    uam::computer_use::kMcpServerFlag, "--chat-id", "stopped-chat"});
	std::cin.rdbuf(previous_input);
	std::cin.clear();
	std::cout.rdbuf(previous_output);

	UAM_ASSERT_EQ(exit_code, 0);
	const nlohmann::json response = nlohmann::json::parse(output.str());
	UAM_ASSERT(response["result"].value("isError", false));
	UAM_ASSERT(response["result"]["content"][0].value("text", "").starts_with("Computer Use is off for this chat."));
	UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(directory / "control.json")).value("state", ""),
	    std::string("stopped"));
}

UAM_TEST(ComputerUseControlStateAndRedactedHistoryAreBounded)
{
	TempDir temp("uam-computer-use");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "chat-computer";
	app.chats.push_back(chat);

	std::string error;
	fs::create_directories(temp.root / "computer-use" / chat.id);
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "computer-use" / chat.id / "control.json",
	    R"({"state":"running","targetKind":"window","targetId":"42","targetProcessId":"7","targetTitle":"TextEdit — Fixture","targetInputMode":"foreground"})" "\n"));
	UAM_ASSERT(uam::ComputerUseService::Poll(app));
	UAM_ASSERT(app.chats[0].computer_use_enabled);
	UAM_ASSERT_EQ(app.chats[0].computer_use_target_id, std::string("42"));
	UAM_ASSERT_EQ(app.chats[0].computer_use_target_process_id, std::string("7"));
	UAM_ASSERT_EQ(app.chats[0].computer_use_target_title, std::string("TextEdit — Fixture"));
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, chat.id, "paused", &error));
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at(chat.id).state, std::string("paused"));
	UAM_ASSERT(app.chats[0].computer_use_enabled);
	UAM_ASSERT(!uam::ComputerUseService::SetControlState(app, chat.id, "invalid", &error));
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, chat.id, "stopped", &error));
	UAM_ASSERT(!app.chats[0].computer_use_enabled);
	const nlohmann::json stopped_control = nlohmann::json::parse(
	    ReadFile(temp.root / "computer-use" / chat.id / "control.json"));
	UAM_ASSERT_EQ(stopped_control.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(stopped_control.value("state", ""), std::string("stopped"));

	// A reason the companion saved when it ended control belongs to that stop only.
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "computer-use" / chat.id / "control.json",
	    R"({"state":"stopped","reason":"The approved window closed or now belongs to another application."})" "\n"));
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, chat.id, "armed", &error));
	UAM_ASSERT_EQ(ReadFile(temp.root / "computer-use" / chat.id / "control.json"), std::string("{\"state\":\"armed\"}\n"));
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, chat.id, "stopped", &error));

	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "computer-use" / chat.id / "history.jsonl",
	    R"({"time":"now","action":"type","status":"completed","detail":"Typed text (content redacted)."})" "\n"));
	UAM_ASSERT(uam::ComputerUseService::Poll(app));
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at(chat.id).history[0].detail,
	    std::string("Typed text (content redacted)."));

	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "computer-use" / chat.id / "control.json",
	    std::string(4097, 'x')));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "computer-use" / chat.id / "history.jsonl",
	    std::string((512 * 1024) + 1, 'x')));
	UAM_ASSERT(uam::ComputerUseService::Poll(app));
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at(chat.id).state, std::string("stopped"));
	UAM_ASSERT(app.computer_use_by_chat_id.at(chat.id).history.empty());
	UAM_ASSERT(!app.chats[0].computer_use_enabled);

	UAM_ASSERT(uam::ComputerUseService::ResetControlsForStartup(app));
	UAM_ASSERT(!app.chats[0].computer_use_enabled);
	UAM_ASSERT(app.computer_use_by_chat_id.empty());
}

UAM_TEST(ChatRepositoryPersistsOnlyComputerUseBackendAndDropsRuntimeGrant)
{
	TempDir temp("uam-computer-use-persistence");
	ChatSession chat;
	chat.id = "chat-computer";
	chat.provider_id = "codex-cli";
	chat.computer_use_backend = "uam";
	chat.computer_use_enabled = true;
	chat.computer_use_target_kind = "screen";
	chat.computer_use_target_id = "123";
	chat.computer_use_target_process_id = "456";
	chat.computer_use_target_title = "Full display 1";
	chat.computer_use_target_input_mode = "foreground";
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));

	const nlohmann::json persisted = nlohmann::json::parse(
	    ReadFile(AppPaths::UamChatFilePath(temp.root, chat.id)));
	UAM_ASSERT_EQ(persisted.value("computer_use_backend", ""), std::string("uam"));
	for (const std::string field : {
	         "computer_use_enabled", "computer_use_target_kind", "computer_use_target_id",
	         "computer_use_target_process_id", "computer_use_target_title",
	         "computer_use_target_input_mode"})
		UAM_ASSERT(!persisted.contains(field));

	const auto loaded = ChatRepository::LoadLocalChats(temp.root);
	UAM_ASSERT_EQ(loaded.size(), static_cast<std::size_t>(1));
	UAM_ASSERT_EQ(loaded[0].computer_use_backend, std::string("uam"));
	UAM_ASSERT(!loaded[0].computer_use_enabled);
	UAM_ASSERT(loaded[0].computer_use_target_id.empty());
}

UAM_TEST(ComputerUseBackgroundPollPreservesTranscriptAndHonorsStopAndDeletion)
{
	TempDir temp("uam-computer-use-background-poll");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "background-chat";
	chat.provider_id = "claude-cli";
	chat.computer_use_backend = "uam";
	Message message;
	message.content = std::string(8 * 1024 * 1024, 'x');
	chat.messages.push_back(std::move(message));
	app.chats.push_back(std::move(chat));
	ChatSession other;
	other.id = "other-chat";
	other.provider_id = "claude-cli";
	other.computer_use_backend = "uam";
	app.chats.push_back(std::move(other));
	for (int index = 0; index < 256; ++index)
	{
		ChatSession idle;
		idle.id = "idle-background-" + std::to_string(index);
		idle.provider_id = "claude-cli";
		idle.computer_use_backend = "uam";
		app.chats.push_back(std::move(idle));
	}
	const Message* body = app.chats.front().messages.data();
	const fs::path directory = temp.root / "computer-use/background-chat";
	UAM_ASSERT(fs::create_directories(directory));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "control.json", "{\"state\":\"armed\"}\n"));
	uam::ComputerUseService service;
	UAM_ASSERT(!service.PollInBackground(app));
	std::swap(app.chats.front(), app.chats.back());
	const double deadline = uam::GetAppTimeSeconds() + 5.0;
	while (!app.chats.back().computer_use_enabled && uam::GetAppTimeSeconds() < deadline)
	{
		(void)service.PollInBackground(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(app.chats.back().computer_use_enabled);
	UAM_ASSERT(!app.chats.front().computer_use_enabled);
	UAM_ASSERT_EQ(app.chats.back().messages.data(), body);
	std::string error;
	UAM_ASSERT(uam::ComputerUseService::SetControlState(app, "background-chat", "stopped", &error));
	(void)service.PollInBackground(app);
	UAM_ASSERT(!app.chats.back().computer_use_enabled);
	app.chats.clear();
	const double finish = uam::GetAppTimeSeconds() + 0.3;
	while (uam::GetAppTimeSeconds() < finish)
	{
		(void)service.PollInBackground(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(app.chats.empty());
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at("background-chat").state, std::string("stopped"));
}


UAM_TEST(ComputerUseBackgroundPollPublishesSignatureOnlyChangesAndRemovesRemoteState)
{
	TempDir temp("uam-computer-use-background-delta");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "delta-chat";
	chat.provider_id = "claude-cli";
	chat.computer_use_backend = "uam";
	app.chats.push_back(std::move(chat));
	const fs::path control = temp.root / "computer-use/delta-chat/control.json";
	UAM_ASSERT(fs::create_directories(control.parent_path()));
	UAM_ASSERT(uam::io::WriteTextFile(control, "{\"state\":\"armed\"}\n"));
	uam::ComputerUseService service;
	const double load_deadline = uam::GetAppTimeSeconds() + 5.0;
	while (!app.computer_use_by_chat_id.contains("delta-chat") && uam::GetAppTimeSeconds() < load_deadline)
	{
		(void)service.PollInBackground(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(app.computer_use_by_chat_id.contains("delta-chat"));
	const std::string signature = app.computer_use_by_chat_id.at("delta-chat").source_signature;
	const std::string fingerprint = app.computer_use_by_chat_id.at("delta-chat").fingerprint;
	fs::last_write_time(control, fs::last_write_time(control) + std::chrono::seconds(1));
	const double signature_deadline = uam::GetAppTimeSeconds() + 5.0;
	while (app.computer_use_by_chat_id.at("delta-chat").source_signature == signature && uam::GetAppTimeSeconds() < signature_deadline)
	{
		(void)service.PollInBackground(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(app.computer_use_by_chat_id.at("delta-chat").source_signature != signature);
	UAM_ASSERT_EQ(app.computer_use_by_chat_id.at("delta-chat").fingerprint, fingerprint);
	UAM_ASSERT(app.chats.front().computer_use_enabled);
	app.chats.front().execution_host_id = "remote-host";
	const double removal_deadline = uam::GetAppTimeSeconds() + 5.0;
	while (app.computer_use_by_chat_id.contains("delta-chat") && uam::GetAppTimeSeconds() < removal_deadline)
	{
		(void)service.PollInBackground(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	UAM_ASSERT(!app.computer_use_by_chat_id.contains("delta-chat"));
	UAM_ASSERT(!app.chats.front().computer_use_enabled);
}


namespace
{
	struct ComputerApprovalFixture
	{
		TempDir temp{"uam-computer-approval-origin"};
		uam::AppState app;
		ComputerApprovalFixture()
		{
			app.data_root = temp.root;
			app.settings.computer_use_globally_enabled = true;
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			ChatSession chat;
			chat.id = "owned-computer-task";
			chat.provider_id = "opencode-cli";
			chat.uam_control_enabled = true;
			chat.messages.push_back(Message{MessageRole::User, "Open Safari and inspect my original task."});
			chat.messages.back().created_at = "original-user-identity";
			// A later queued user turn must never become this running turn's trusted task.
			chat.messages.push_back(Message{MessageRole::User, "Unrelated queued task mentioning Calculator."});
			chat.messages.back().acp_prompt_not_sent = true;
			app.chats.push_back(std::move(chat));
			app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
			auto& session = Session();
			session.chat_id = Chat().id;
			session.provider_id = Chat().provider_id;
			session.running = session.processing = true;
			session.turn_first_user_message_index = session.turn_user_message_index = 0;
			session.turn_serial = 1;
			UAM_ASSERT(uam::UamControlService::Initialize(app));
			nlohmann::json setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
			UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, Chat(), "session/new", setup));
		}
		~ComputerApprovalFixture() { uam::UamControlService::Shutdown(app); }
		ChatSession& Chat() { return app.chats.front(); }
		uam::AcpSessionState& Session() { return *app.acp_sessions.front(); }
		fs::path TaskPath() const { return temp.root / "computer-use/owned-computer-task/task.json"; }
		nlohmann::json Request()
		{
			return uam::UamControlService::HandleRequestForTests(app, Session().uam_control_capability_id,
			    {{"requestId", "computer-approval"}, {"method", "computer_use_request"},
			     {"arguments", {{"reason", "Model-provided reason mentioning Terminal must not be trusted."}}}},
			    uam::time::SystemEpochMillisecondsNow());
		}
		std::string Queue()
		{
			UAM_ASSERT(Request().value("pendingApproval", false));
			const auto pending = uam::UamControlService::PendingApprovalForChat(app, Chat().id);
			UAM_ASSERT(pending.has_value());
			return pending->request_id_json;
		}
		bool Allow(const std::string& request)
		{
			return uam::UamControlService::ResolveApproval(app, Chat().id, request, {{"computerUse", {"Allow"}}});
		}
	};
}

UAM_TEST(ComputerUseApprovalPersistsExactOwnedOriginalTaskAndReplacesStaleTask)
{
	ComputerApprovalFixture fixture;
	fs::create_directories(fixture.TaskPath().parent_path());
	UAM_ASSERT(uam::io::WriteTextFile(fixture.TaskPath(), R"({"id":"stale-task","prompt":"Use Terminal from a previous turn"})"));
	const std::string request = fixture.Queue();
	UAM_ASSERT(!fixture.Chat().computer_use_enabled);
	UAM_ASSERT(fixture.Allow(request));
	const auto task = nlohmann::json::parse(ReadFile(fixture.TaskPath()));
	UAM_ASSERT_EQ(task.value("prompt", ""), fixture.Chat().messages[0].content);
	UAM_ASSERT(task.value("id", "") != "stale-task");
	UAM_ASSERT(fixture.Chat().computer_use_enabled);
	UAM_ASSERT_EQ(fixture.app.computer_use_by_chat_id.at(fixture.Chat().id).state, std::string("armed"));
}

UAM_TEST(ComputerUseApprovalRejectsMissingOwnedTurnInsteadOfLatestUserOrReason)
{
	for (const int invalid : {0, 1, 2, 3})
	{
		ComputerApprovalFixture fixture;
		if (invalid == 0) fixture.Session().turn_first_user_message_index = -1;
		if (invalid == 1) fixture.Session().processing = false;
		if (invalid == 2) fixture.Chat().messages[0].acp_prompt_not_sent = true;
		if (invalid == 3) fixture.Chat().messages[0].role = MessageRole::Assistant;
		UAM_ASSERT(!fixture.Request().value("pendingApproval", false));
		UAM_ASSERT(!fixture.Chat().computer_use_enabled);
		UAM_ASSERT(!fs::exists(fixture.TaskPath()));
	}
}

UAM_TEST(ComputerUseApprovalRevokesChangedTurnChatProviderHostAndPermission)
{
	for (int mutation = 0; mutation < 14; ++mutation)
	{
		ComputerApprovalFixture fixture;
		const std::string request = fixture.Queue();
		if (mutation == 0) ++fixture.Session().turn_serial;
		if (mutation == 1) fixture.Chat().messages[0].content = "Changed original task";
		if (mutation == 2) fixture.Chat().metadata_incarnation = std::make_shared<const std::uint8_t>(0);
		if (mutation == 3) fixture.Chat().provider_id = "antigravity-cli";
		if (mutation == 4) fixture.Chat().execution_host_id = "remote";
		if (mutation == 5) fixture.app.settings.execution_hosts.front().runner_directory = "different-host-configuration";
		if (mutation == 6) fixture.Session().processing = false;
		if (mutation == 7) fixture.Chat().approval_mode = "plan";
		if (mutation == 8) fixture.app.settings.computer_use_globally_enabled = false;
		if (mutation == 9) fixture.Session().active_uam_agent_workspace_access = "read";
		if (mutation == 10) fixture.Session().provider_id = "antigravity-cli";
		if (mutation == 11) fixture.Session().cancel_requested = true;
		if (mutation == 12) fixture.Session().turn_first_user_message_index = 1;
		if (mutation == 13) fixture.Session().last_process_id = "different-owned-process";
		UAM_ASSERT(!uam::UamControlService::PendingApprovalForChat(fixture.app, fixture.Chat().id).has_value());
		UAM_ASSERT(!fixture.Allow(request));
		UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval.has_value());
		UAM_ASSERT(!fixture.Chat().computer_use_enabled);
		UAM_ASSERT(!fs::exists(fixture.TaskPath()));
	}
}

namespace
{
	/// A chat with Computer Use on, whose running turn is waiting to use an application.
	struct ApplicationRequestFixture : ComputerApprovalFixture
	{
		ApplicationRequestFixture()
		{
			UAM_ASSERT(Allow(Queue()));
			Ask("Safari", "com.apple.Safari");
		}
		fs::path RequestPath() const { return TaskPath().parent_path() / uam::computer_use::kApplicationRequestFile; }
		nlohmann::json Control() const { return nlohmann::json::parse(ReadFile(TaskPath().parent_path() / "control.json")); }
		void Ask(const std::string& name, const std::string& identity, std::int64_t lifetime_ms = 60'000)
		{
			const nlohmann::json request = {{"id", "request-" + name}, {"applicationId", identity}, {"applicationTitle", name},
			    {"expiresAt", uam::time::SystemEpochMillisecondsNow() + lifetime_ms}};
			UAM_ASSERT(uam::io::WriteTextFile(RequestPath(), request.dump()));
			(void)uam::ComputerUseService::Poll(app, Chat().id);
		}
		std::optional<uam::AcpPendingUserInputState> Card() { return uam::UamControlService::PendingApprovalForChat(app, Chat().id); }
		bool Answer(const std::string& answer, std::string* error = nullptr)
		{
			const auto card = Card();
			UAM_ASSERT(card.has_value());
			return uam::UamControlService::ResolveApproval(app, Chat().id, card->request_id_json, {{"computerUse", {answer}}}, error);
		}
	};
}

UAM_TEST(ComputerUseEachApplicationNeedsItsOwnAnswerInEveryPermissionMode)
{
	for (const char* mode : {"", "default", "acceptEdits", "yolo"})
	{
		ApplicationRequestFixture fixture;
		fixture.Chat().approval_mode = mode;
		const auto card = fixture.Card();
		UAM_ASSERT(card.has_value());
		UAM_ASSERT_EQ(card->questions.front().id, std::string("computerUse"));
		UAM_ASSERT(card->questions.front().question.find("Safari") != std::string::npos);
		UAM_ASSERT(card->questions.front().question.find("com.apple.Safari") != std::string::npos);
		UAM_ASSERT(!uam::UamControlService::ResolveApproval(fixture.app, fixture.Chat().id, card->request_id_json, {{"computerUse", {"Maybe"}}}));
		UAM_ASSERT(!uam::UamControlService::ResolveApproval(fixture.app, fixture.Chat().id, card->request_id_json + "0", {{"computerUse", {"Allow"}}}));
		UAM_ASSERT(!fixture.Control().contains(uam::computer_use::kApprovedApplicationsField));
		UAM_ASSERT(fixture.Answer("Allow"));
		UAM_ASSERT_EQ(fixture.Control()[uam::computer_use::kApprovedApplicationsField], nlohmann::json::array({"com.apple.Safari"}));
		UAM_ASSERT(!fs::exists(fixture.RequestPath()) && !fixture.Card().has_value());
		// The first answer covers one application only.
		fixture.Ask("Terminal", "com.apple.Terminal");
		UAM_ASSERT(fixture.Card().has_value());
		UAM_ASSERT(fixture.Answer("Deny"));
		UAM_ASSERT_EQ(fixture.Control()[uam::computer_use::kApprovedApplicationsField], nlohmann::json::array({"com.apple.Safari"}));
		UAM_ASSERT_EQ(fixture.Control()[uam::computer_use::kDeniedApplicationsField], nlohmann::json::array({"com.apple.Terminal"}));
	}
}

UAM_TEST(ComputerUseApplicationAnswersLastUntilStopAndDeniesUntilTheNextMessage)
{
	ApplicationRequestFixture fixture;
	UAM_ASSERT(fixture.Answer("Allow"));
	fixture.Ask("Terminal", "com.apple.Terminal");
	UAM_ASSERT(fixture.Answer("Deny"));
	std::string error;
	// An automatic turn on the same message is not the user changing their mind.
	UAM_ASSERT(uam::ComputerUseService::PersistTrustedTask(fixture.app, fixture.Chat().id, "Open Safari and inspect my original task.", &error, false));
	UAM_ASSERT(fixture.Control().contains(uam::computer_use::kDeniedApplicationsField));
	fixture.Ask("Mail", "com.apple.mail");
	UAM_ASSERT(uam::ComputerUseService::PersistTrustedTask(fixture.app, fixture.Chat().id, "Now use Terminal", &error));
	UAM_ASSERT(!fixture.Control().contains(uam::computer_use::kDeniedApplicationsField));
	UAM_ASSERT_EQ(fixture.Control()[uam::computer_use::kApprovedApplicationsField], nlohmann::json::array({"com.apple.Safari"}));
	// A new message closes the previous message's card.
	UAM_ASSERT(!fs::exists(fixture.RequestPath()) && !fixture.Card().has_value());
	fixture.Ask("Mail", "com.apple.mail");
	UAM_ASSERT(uam::ComputerUseService::SetControlState(fixture.app, fixture.Chat().id, "stopped", &error));
	UAM_ASSERT(!fixture.Control().contains(uam::computer_use::kApprovedApplicationsField));
	UAM_ASSERT(!fs::exists(fixture.RequestPath()) && !fixture.Card().has_value());
}

UAM_TEST(ComputerUseApplicationRequestEndsWithItsTurn)
{
	{
		ApplicationRequestFixture fixture;
		(void)uam::UamControlService::DeclinePendingApprovalForSession(fixture.app, fixture.Session(), "The turn was cancelled.");
		UAM_ASSERT(!fs::exists(fixture.RequestPath()) && !fixture.Card().has_value());
	}
	{
		ApplicationRequestFixture fixture;
		uam::UamControlService::RevokeForSession(fixture.app, fixture.Session());
		UAM_ASSERT(!fs::exists(fixture.RequestPath()) && !fixture.Card().has_value());
	}
	{
		ApplicationRequestFixture fixture;
		fixture.Session().processing = false;
		// A finished turn leaves no card behind.
		UAM_ASSERT(!fixture.Card().has_value());
		fixture.app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
		fixture.app.cli_terminals.back()->attached_chat_id = fixture.app.cli_terminals.back()->frontend_chat_id = fixture.Chat().id;
		fixture.app.cli_terminals.back()->running = true;
		fixture.app.cli_terminals.back()->turn_state = uam::CliTerminalTurnState::Idle;
		UAM_ASSERT(!fixture.Card().has_value());
		fixture.app.cli_terminals.back()->turn_state = uam::CliTerminalTurnState::Busy;
		// CLI View shows the same card.
		UAM_ASSERT(fixture.Card().has_value());
		fixture.app.cli_terminals.clear();
	}
	{
		// Nobody answered and the agent stopped asking.
		ApplicationRequestFixture fixture;
		const auto card = fixture.Card();
		UAM_ASSERT(card.has_value());
		fixture.app.computer_use_by_chat_id.at(fixture.Chat().id).application_request_expires_at_ms = 1;
		fixture.Ask("Safari", "com.apple.Safari", -1);
		UAM_ASSERT(!fixture.Card().has_value());
		UAM_ASSERT(!uam::UamControlService::ResolveApproval(fixture.app, fixture.Chat().id, card->request_id_json, {{"computerUse", {"Allow"}}}));
		UAM_ASSERT(!fixture.Control().contains(uam::computer_use::kApprovedApplicationsField));
	}
	{
		ApplicationRequestFixture fixture;
		fixture.Chat().approval_mode = "plan";
		std::string error;
		UAM_ASSERT(!fixture.Answer("Allow", &error));
		UAM_ASSERT(error.find("Plan mode") != std::string::npos);
		UAM_ASSERT(fixture.Answer("Deny"));
	}
}

UAM_TEST(ComputerUseApprovalTaskSaveFailureNeverArmsOrReturnsSuccess)
{
	ComputerApprovalFixture fixture;
	const std::string request = fixture.Queue();
	fs::create_directories(fixture.TaskPath());
	UAM_ASSERT(fixture.Allow(request)); // The denial response itself was delivered successfully.
	UAM_ASSERT(!fixture.Chat().computer_use_enabled);
	const auto response = nlohmann::json::parse(ReadFile(fixture.app.uam_control_capabilities.front().directory / "responses/computer-approval.json"));
	UAM_ASSERT(!response.value("ok", true));
	const auto control = fixture.app.computer_use_by_chat_id.find(fixture.Chat().id);
	UAM_ASSERT(control == fixture.app.computer_use_by_chat_id.end() || control->second.state == "stopped");
}

UAM_TEST(ComputerUseApprovalPollingClearsStaleTurnBeforeAnotherRequest)
{
	ComputerApprovalFixture fixture;
	(void)fixture.Queue();
	++fixture.Session().turn_serial;
	UAM_ASSERT(uam::UamControlService::ProcessPendingRequests(fixture.app));
	UAM_ASSERT(!fixture.app.uam_control_capabilities.front().pending_approval.has_value());
	const auto response = nlohmann::json::parse(ReadFile(fixture.app.uam_control_capabilities.front().directory / "responses/computer-approval.json"));
	UAM_ASSERT(!response.value("ok", true));
	UAM_ASSERT(!fixture.Chat().computer_use_enabled);
}

UAM_TEST(ComputerUseBackgroundScanIsNotScheduledWhileGloballyDisabled)
{
	TempDir temp("uam-computer-use-disabled-scan");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "idle-chat";
	chat.provider_id = "claude-cli";
	app.chats.push_back(chat);
	uam::ComputerUseService service;

	app.settings.computer_use_globally_enabled = false;
	UAM_ASSERT(!service.PollInBackground(app));
	UAM_ASSERT(!service.ScanPendingForTests());

	app.settings.computer_use_globally_enabled = true;
	(void)service.PollInBackground(app);
	UAM_ASSERT(service.ScanPendingForTests());

	// Disabling adopts no result and schedules nothing further; drain the running scan before the fixture is removed.
	app.settings.computer_use_globally_enabled = false;
	for (int attempt = 0; attempt < 5000 && service.ScanPendingForTests(); ++attempt)
	{
		(void)service.PollInBackground(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	UAM_ASSERT(!service.ScanPendingForTests());
	UAM_ASSERT(!service.PollInBackground(app));
	UAM_ASSERT(!service.ScanPendingForTests());
}

#if UAM_ENABLE_COMPUTER_USE && (defined(_WIN32) || defined(__APPLE__))
namespace
{
	long CurrentPidForComputerUseTests()
	{
#if defined(_WIN32)
		return static_cast<long>(_getpid());
#else
		return static_cast<long>(getpid());
#endif
	}
}

UAM_TEST(ComputerUseInstallSweepRemovesOnlyAbandonedStagingCopies)
{
	TempDir temp("uam-computer-use-sweep");
	const fs::path root = temp.root / "Computer Use";
	const auto make_copy = [](const fs::path& path)
	{
		fs::create_directories(path / "Contents" / "MacOS");
		std::ofstream(path / "Contents" / "MacOS" / "UAM Computer Use") << "binary";
	};
	UAM_ASSERT(!uam::computer_use::HasInstallStaging(temp.root / "missing"));
	make_copy(root / "UAM Computer Use.app");
	std::ofstream(root / ".receipt") << "a\nb\n";
	std::ofstream(root / ".install.lock");
	fs::create_directories(root / ".staging-not-a-pid");
	fs::create_directories(root / ".staging-");
	std::ofstream(root / ".staging-12345678") << "not a directory";
	UAM_ASSERT(!uam::computer_use::HasInstallStaging(root));
	// Copies are made only under the install lock, so a copy whose PID was reused by a live process is still abandoned.
	make_copy(uam::computer_use::InstallStagingPath(root, 1));
	make_copy(uam::computer_use::InstallStagingPath(root, 999999999));
	make_copy(uam::computer_use::InstallStagingPath(root, CurrentPidForComputerUseTests()));
	UAM_ASSERT(uam::computer_use::HasInstallStaging(root));
#if !defined(_WIN32)
	// A link named like a copy is never followed into its target or removed.
	const fs::path outside = temp.root / "outside";
	fs::create_directories(outside);
	std::ofstream(outside / "keep.txt") << "keep";
	fs::create_directory_symlink(outside, root / ".staging-424242");
	// A link inside a copy is removed without deleting what it points at.
	fs::create_directory_symlink(outside, uam::computer_use::InstallStagingPath(root, 1) / "Contents" / "Frameworks");
#endif

	UAM_ASSERT_EQ(uam::computer_use::SweepInstallStaging(root), std::size_t{3});

	UAM_ASSERT(!fs::exists(uam::computer_use::InstallStagingPath(root, 1)));
	UAM_ASSERT(!fs::exists(uam::computer_use::InstallStagingPath(root, 999999999)));
	UAM_ASSERT(!fs::exists(uam::computer_use::InstallStagingPath(root, CurrentPidForComputerUseTests())));
	UAM_ASSERT(fs::is_regular_file(root / "UAM Computer Use.app" / "Contents" / "MacOS" / "UAM Computer Use"));
	UAM_ASSERT(fs::is_directory(root / ".staging-not-a-pid"));
	UAM_ASSERT(fs::is_directory(root / ".staging-"));
	UAM_ASSERT(fs::is_regular_file(root / ".staging-12345678"));
	UAM_ASSERT(fs::is_regular_file(root / ".receipt"));
	UAM_ASSERT(fs::exists(root / ".install.lock"));
#if !defined(_WIN32)
	UAM_ASSERT(fs::is_symlink(root / ".staging-424242"));
	UAM_ASSERT(fs::is_regular_file(outside / "keep.txt"));
#endif
	UAM_ASSERT(!uam::computer_use::HasInstallStaging(root));
	UAM_ASSERT_EQ(uam::computer_use::SweepInstallStaging(root), std::size_t{0});
	UAM_ASSERT_EQ(uam::computer_use::SweepInstallStaging(temp.root / "missing"), std::size_t{0});
}

UAM_TEST(ComputerUseInstallStagingGuardRemovesCopyOnEveryExit)
{
	TempDir temp("uam-computer-use-guard");
	const fs::path staging = uam::computer_use::InstallStagingPath(temp.root, CurrentPidForComputerUseTests());
	const auto failed_install = [&]() -> bool
	{
		uam::computer_use::InstallStagingGuard guard(staging);
		fs::create_directories(staging / "Contents" / "Frameworks");
		std::ofstream(staging / "Contents" / "Info.plist") << "plist";
		return false; // early return or failure after copying
	};
	UAM_ASSERT(!failed_install());
	UAM_ASSERT(!fs::exists(staging));

	bool thrown = false;
	try
	{
		uam::computer_use::InstallStagingGuard guard(staging);
		fs::create_directories(staging / "Contents");
		throw std::runtime_error("copy failed");
	}
	catch (const std::runtime_error&) { thrown = true; }
	UAM_ASSERT(thrown);
	UAM_ASSERT(!fs::exists(staging));

	// A successful swap renames the copy away, so the guard leaves the installed helper alone.
	const fs::path installed = temp.root / "UAM Computer Use.app";
	{
		uam::computer_use::InstallStagingGuard guard(staging);
		fs::create_directories(staging / "Contents");
		fs::rename(staging, installed);
	}
	UAM_ASSERT(fs::is_directory(installed / "Contents"));
	UAM_ASSERT(!fs::exists(staging));
}

UAM_TEST(ComputerUseInstallReceiptMatchSkipsReinstall)
{
	TempDir temp("uam-computer-use-receipt");
	const fs::path root = temp.root;
	UAM_ASSERT(!uam::computer_use::InstallReceiptMatches(root, "bin", "plist"));
	std::ofstream(root / ".receipt") << "bin\nplist\n";
	UAM_ASSERT(!uam::computer_use::InstallReceiptMatches(root, "bin", "plist")); // no installed app
	fs::create_directories(root / "UAM Computer Use.app");
	UAM_ASSERT(uam::computer_use::InstallReceiptMatches(root, "bin", "plist"));
	UAM_ASSERT(!uam::computer_use::InstallReceiptMatches(root, "other", "plist"));
	UAM_ASSERT(!uam::computer_use::InstallReceiptMatches(root, "bin", "other"));
	UAM_ASSERT(!uam::computer_use::InstallReceiptMatches(root, "", ""));
}
#endif
