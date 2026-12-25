#include "test_harness.h"
#include "app/startup_native_import_service.h"
#include "common/runtime/cli_version_parser.h"
#include "common/provider/copilot_native_history.h"
#include "common/provider/native_agent_history.h"
#include "remote/native_history_snapshot.h"

using namespace uam_test;

// A private runner fixture: no provider CLI or real SSH connection is launched.
std::optional<int> RunEmptyNativeImportFixture(int argc, char** argv)
{
	if (argc != 3 || std::string_view(argv[1]) != "--uam-test-empty-import-runner") return std::nullopt;
	const nlohmann::json data = nlohmann::json::parse(ReadFile(argv[2]));
	uam::remote::RunnerState state;
	nlohmann::json request;
	std::string output;
	std::uint64_t cursor = 0;
	bool rpc_process = false;
	uam_test::UseBinaryFrameStdio();
	while (uam::remote::ReadFrame(std::cin, request) == uam::remote::FrameReadResult::Ok)
	{
		const std::string type = request.value("type", "");
		nlohmann::json result = nlohmann::json::object();
		if (type == "process.start")
		{
			cursor = 0;
			const auto arguments = request.at("argv").get<std::vector<std::string>>();
			rpc_process = std::ranges::find(arguments, "app-server") != arguments.end();
			if (data.contains("startLog")) { std::ofstream log(data.at("startLog").get<std::string>(), std::ios::app); log << nlohmann::json(arguments).dump() << '\n'; }
			if (std::ranges::find(arguments, "--version") != arguments.end()) output = data.value("openCodeVersion", std::string("1.19.4")) + "\n";
			else if (!rpc_process)
			{
				const bool exporting = std::ranges::find(arguments, "export") != arguments.end();
				output = (exporting ? data.at("openCodeExport") : data.at("openCodeList")).dump();
				// Optional per-session exports, for a parent and its sub-agent sessions.
				if (exporting && data.contains("openCodeExports"))
					for (const std::string& argument : arguments)
						if (data["openCodeExports"].contains(argument)) output = data["openCodeExports"][argument].dump();
			}
		}
		if (type == "process.write")
		{
			std::string decoded;
			if (!uam::base64::Decode(request.at("dataBase64").get<std::string>(), decoded)) return 2;
			std::istringstream lines(decoded);
			std::string line;
			while (std::getline(lines, line))
			{
				const auto rpc = nlohmann::json::parse(line);
				if (!rpc.contains("id")) continue;
				nlohmann::json value = nlohmann::json::object();
				const std::string method = rpc.value("method", "");
				if (method == "thread/read") value = data.contains("codexReads") ? data["codexReads"].at(rpc["params"].value("threadId", "")) : data.at("codexRead");
				// The spawned-thread listing asks for `sourceKinds`; a fixture without `codexSubagentList` lists none.
				const bool spawned = rpc.contains("params") && rpc["params"].contains("sourceKinds");
				if (method == "thread/list") value = {{"data", rpc["params"].value("archived", false) ? nlohmann::json::array() : spawned ? data.value("codexSubagentList", nlohmann::json::array()) : data.at("codexList")}};
				output += nlohmann::json({{"jsonrpc", "2.0"}, {"id", rpc["id"]}, {"result", value}}).dump() + "\n";
			}
			result["inputSequence"] = request.value("inputSequence", std::uint64_t{0});
		}
		if (type == "process.poll")
		{
			cursor += output.size();
			result = {{"running", rpc_process}, {"exitCode", 0}, {"stdoutBase64", uam::base64::Encode(output)}, {"stderrBase64", ""}, {"stdoutCursor", cursor}, {"stderrCursor", 0}};
			output.clear();
		}
		// Native journal requests run the real helper code against the fixture's provider folders.
		auto response = type == "hello" || type.starts_with("provider.history.") ? uam::remote::HandleRunnerRequest(request, "test", &state)
		    : nlohmann::json{{"id", request["id"]}, {"ok", true}, {"result", result}};
		// An older helper that cannot list journal sessions.
		if (type.starts_with("provider.history.") && data.contains("requestLog")) std::ofstream(data["requestLog"].get<std::string>(), std::ios::app | std::ios::binary) << type << "\n";
		// A helper from before session change times were reported.
		if (data.value("omitChangeTimes", false) && response.contains("result") && response["result"].is_object()) response["result"].erase("changedAt");
		if (type == "hello" && data.value("legacyHelper", false) && response.contains("capabilities")) response["capabilities"].erase("providerHistorySessions");
		if (!uam::remote::WriteFrame(std::cout, response)) return 3;
		std::cout.flush();
	}
	return 0;
}

namespace
{
	struct EmptyImportFixture
	{
		TempDir temp{"uam-empty-native-import"};
		uam::AppState app;
		EmptyImportFixture()
		{
			app.data_root = temp.root / "data";
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			app.folders.push_back({"workspace", "Workspace", (temp.root / "workspace").string(), false, "local"});
			fs::create_directories(temp.root / "workspace");
		}
		ChatSession Candidate(const std::string& provider, const std::string& id = "native-empty") const
		{
			ChatSession chat;
			chat.id = provider == "codex-cli" && id == "native-empty" ? "11111111-1111-4111-8111-111111111111" : id;
			chat.native_session_id = chat.id;
			chat.provider_id = provider;
			chat.folder_id = app.folders.front().id;
			chat.execution_host_id = app.folders.front().execution_host_id;
			chat.workspace_directory = app.folders.front().directory;
			return chat;
		}
		ChatHistorySyncService::ImportResult Batch(ChatSession chat)
		{
			ChatHistorySyncService::LocalHistoryDiscovery discovery;
			discovery.chats.push_back(std::move(chat));
			if (app.folders.front().execution_host_id != "local") discovery.expected_hosts.emplace(app.settings.execution_hosts.front().id, app.settings.execution_hosts.front());
			ChatHistorySyncService::ImportResult result;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (discovery.Pending())
			{
				UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
				result.Merge(ChatHistorySyncService().ImportDiscoveredProviderChatsBatch(app, {}, discovery, 8, ChatHistorySyncService::ImportPolicy::SelectedNewChatsOnly));
				std::this_thread::yield();
			}
			return result;
		}
	};

	struct RemoteEmptyImportFixture : EmptyImportFixture
	{
		const std::string codex_id = "11111111-1111-4111-8111-111111111111";
		fs::path response = temp.root / "response.json";
		std::unique_ptr<ScopedEnvVar> path;
		nlohmann::json data;
		RemoteEmptyImportFixture()
		{
			ExecutionHost host;
			// A per-fixture alias keeps the per-run OpenCode version cache from carrying one test's version into the next.
			host.id = "private-runner"; host.ssh_alias = "private-runner-" + temp.root.filename().string(); host.platform = "linux"; host.transport = "ssh";
			host.runner_status = "ready"; host.runner_version = "test"; host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
			app.settings.execution_hosts.push_back(host);
			app.folders.front().execution_host_id = host.id;
			app.folders.front().directory = "/srv/private-workspace";
			const auto executable = PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath();
#if defined(_WIN32)
			UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh.cmd", "@\"" + executable.string() + "\" --uam-test-empty-import-runner \"" + response.string() + "\"\r\n"));
			path = std::make_unique<ScopedEnvVar>("PATH", temp.root.string() + ";" + uam::env::GetNonEmptyString("PATH").value_or(""));
#else
			UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh", "#!/bin/sh\nexec " + ShellQuoteForTest(executable.string()) + " --uam-test-empty-import-runner " + ShellQuoteForTest(response.string()) + "\n"));
			fs::permissions(temp.root / "ssh", fs::perms::owner_all);
			path = std::make_unique<ScopedEnvVar>("PATH", temp.root.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or("/usr/bin:/bin"));
#endif
			data = {{"openCodeList", nlohmann::json::array({{{"id", "ses_empty"}, {"title", "Empty"}, {"directory", app.folders.front().directory}, {"created", 1}, {"updated", 2}}})},
			    {"openCodeExport", {{"info", {{"id", "ses_empty"}, {"directory", app.folders.front().directory}}}, {"messages", nlohmann::json::array()}}},
			    {"codexList", nlohmann::json::array({{{"id", codex_id}, {"preview", "Empty"}, {"cwd", app.folders.front().directory}, {"createdAt", 1}, {"updatedAt", 2}}})},
			    {"codexRead", {{"thread", {{"id", codex_id}, {"cwd", app.folders.front().directory}, {"turns", nlohmann::json::array()}}}}},
			    // The fixture's /srv workspace is not a path the real helper code accepts on every test platform, so
			    // these fixtures stand for a helper without the journal session listing; RemoteJournalFixture turns it on.
			    {"legacyHelper", true}};
			Write();
		}
		void Write() { UAM_ASSERT(uam::io::WriteTextFile(response, data.dump())); }
		void Populate()
		{
			data["openCodeExport"]["messages"] = nlohmann::json::array({{{"info", {{"role", "user"}}}, {"parts", nlohmann::json::array({{{"type", "text"}, {"text", "Private question"}}})}}});
			data["codexRead"]["thread"]["turns"] = nlohmann::json::array({{{"items", nlohmann::json::array({{{"type", "userMessage"}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Private question"}}})}}})}}});
			Write();
		}
	};
}

UAM_TEST(EmptyNativeImportsAreFilteredAndNeverPublishedAcrossProviders)
{
	for (const std::string provider : {"gemini-cli", "codex-cli", "opencode-cli", "claude-cli", "copilot-cli", "antigravity-cli"})
	for (int mode = 0; mode < 4; ++mode)
	{
		EmptyImportFixture fixture;
		ChatSession chat = fixture.Candidate(provider);
		if (mode == 1) chat.messages.push_back({MessageRole::User, " \n\t"});
		if (mode == 2) chat.messages.push_back({MessageRole::System, "Only setup instructions"});
		if (mode == 3) { Message marker; marker.role = MessageRole::Assistant; marker.interrupted = true; chat.messages.push_back(marker); }
		ChatHistorySyncService::LocalHistoryDiscovery discovery;
		discovery.chats.push_back(chat);
		UAM_ASSERT(ChatHistorySyncService().FilterStartupImportCandidates(fixture.app, discovery));
		UAM_ASSERT(discovery.chats.empty());
		const auto synchronous = ChatHistorySyncService().ImportDiscoveredProviderChatsForFolder(fixture.app, fixture.app.folders.front(), [&]() { ChatHistorySyncService::LocalHistoryDiscovery value; value.chats.push_back(chat); return value; }());
		UAM_ASSERT(synchronous.success && synchronous.imported_count == 0);
		const auto batch = fixture.Batch(chat);
		UAM_ASSERT(batch.success && batch.imported_count == 0);
		UAM_ASSERT(ChatRepository::LoadLocalChats(fixture.app.data_root).empty());
		UAM_ASSERT(!fs::exists(fixture.app.data_root / "native-import-tombstones.json"));
		chat.messages.push_back({MessageRole::User, "Question added later"});
		const auto retry = fixture.Batch(chat);
		UAM_ASSERT(retry.success && retry.imported_count == 1);
	}
}

UAM_TEST(NativeImportContentGuardPreservesAttachmentsToolsAndReasoning)
{
	for (int mode = 0; mode < 3; ++mode)
	{
		EmptyImportFixture fixture;
		ChatSession chat = fixture.Candidate("gemini-cli");
		Message message;
		message.role = mode == 0 ? MessageRole::User : MessageRole::Assistant;
		if (mode == 0) message.attachments.push_back({"attachment", "photo.png", "image", "image/png", "/private/photo.png"});
		if (mode == 1) { ToolCall tool; tool.id = "call"; tool.name = "bash"; message.tool_calls.push_back(tool); }
		if (mode == 2) message.thoughts = "Private reasoning";
		chat.messages.push_back(message);
		const auto result = fixture.Batch(chat);
		UAM_ASSERT(result.success && result.imported_count == 1);
		UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id)->messages, chat.messages);
	}
}

UAM_TEST(RemoteDiscoveryVerifiesEmptyHistoriesBeforeRecommendation)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_OPENCODE_CLI && UAM_ENABLE_RUNTIME_CODEX_CLI
	RemoteEmptyImportFixture fixture;
	const auto profile = ProviderProfileStore::DefaultOpenCodeProfile();
	const auto discover = [&]() { return ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(fixture.app.folders.front(), fixture.app.settings.execution_hosts.front(), &profile); };
	const auto empty = discover();
	UAM_ASSERT(empty.result.success);
	UAM_ASSERT(empty.chats.empty());
	fixture.Populate();
	const auto full = discover();
	UAM_ASSERT(full.result.success);
	UAM_ASSERT_EQ(full.chats.size(), std::size_t{2});
	for (const auto& chat : full.chats) UAM_ASSERT(!chat.messages_loaded && chat.messages.empty() && chat.persisted_message_count > 0);
	UAM_ASSERT(ChatRepository::LoadLocalChats(fixture.app.data_root).empty());
#endif
}

UAM_TEST(RemoteOpenCodeDiscoveryUsesTheHostsProbedVersion)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_OPENCODE_CLI && UAM_ENABLE_RUNTIME_CODEX_CLI
	RemoteEmptyImportFixture fixture;
	const fs::path log = fixture.temp.root / "starts.jsonl";
	fixture.data["startLog"] = log.string();
	fixture.data["openCodeVersion"] = "2.1.4";
	const std::string directory = fixture.app.folders.front().directory;
	fixture.data["openCodeList"] = nlohmann::json::array({{{"id", "ses_v2"}, {"location", {{"directory", directory}}}}});
	fixture.data["openCodeExport"] = {{"info", {{"id", "ses_v2"}, {"location", {{"directory", directory}}}}}, {"messages", nlohmann::json::array({{{"id", "msg_user"}, {"type", "user"}, {"text", "Private question"}}})}};
	fixture.Write();
	const auto profile = ProviderProfileStore::DefaultOpenCodeProfile();
	const auto found = ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(fixture.app.folders.front(), fixture.app.settings.execution_hosts.front(), &profile);
	UAM_ASSERT(found.result.success);
	const auto chat = std::ranges::find(found.chats, std::string("ses_v2"), &ChatSession::native_session_id);
	UAM_ASSERT(chat != found.chats.end());
	UAM_ASSERT_EQ(chat->title, std::string("Session ses_v2"));
	UAM_ASSERT(chat->opencode_v2_session_id == std::optional<std::string>{"ses_v2"});
	const std::string starts = uam::io::ReadTextFile(log);
	UAM_ASSERT(starts.find("--pure") == std::string::npos);
	UAM_ASSERT(starts.find("\"--standalone\"") != std::string::npos);
	UAM_ASSERT(starts.find("\"--version\"") != std::string::npos);
	// The probed version is reused by a later read of the same host folder.
	const auto again = ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(fixture.app.folders.front(), fixture.app.settings.execution_hosts.front(), &profile);
	UAM_ASSERT(again.result.success);
	const std::string repeated = uam::io::ReadTextFile(log);
	std::size_t probes = 0;
	for (std::size_t at = repeated.find("\"--version\""); at != std::string::npos; at = repeated.find("\"--version\"", at + 1)) ++probes;
	UAM_ASSERT_EQ(probes, std::size_t{1});
#endif
}

UAM_TEST(CliReportedVersionReadsOnlyTheCliOwnLastLine)
{
	using uam::cli_versions::ExtractCliReportedVersion;
	UAM_ASSERT(ExtractCliReportedVersion("bun 1.1.38\n2.1.4\n") == std::optional<std::string>{"2.1.4"});
	UAM_ASSERT(ExtractCliReportedVersion("node 20.11.0\r\nopencode v1.19.4 (Homebrew)\r\n\r\n  \n") == std::optional<std::string>{"1.19.4"});
	UAM_ASSERT(ExtractCliReportedVersion("\x1b[1;32m2.1.4\x1b[0m\r\n") == std::optional<std::string>{"2.1.4"});
	UAM_ASSERT(!ExtractCliReportedVersion("opencode 2.1.4 (bun 1.1.38)\n"));
	UAM_ASSERT(!ExtractCliReportedVersion("2.1.4\nerror: unexpected failure\n"));
	UAM_ASSERT(!ExtractCliReportedVersion("garbage 1.2\n"));
	UAM_ASSERT(!ExtractCliReportedVersion("\n \r\n"));
	UAM_ASSERT(!ExtractCliReportedVersion(""));
}

UAM_TEST(RemoteCodexImportLoadsHistoryAndSkipsEmptyWithoutTombstone)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_CODEX_CLI
	RemoteEmptyImportFixture fixture;
	const std::vector<ChatHistorySyncService::RemoteCodexSession> sessions = {{fixture.codex_id, "Unknown metadata", fixture.app.folders.front().directory, 1, 2}};
	const ChatHistorySyncService service;
	const auto empty = service.ImportRemoteCodexChatsForFolder(fixture.app, "workspace", sessions);
	UAM_ASSERT(empty.success && empty.imported_count == 0);
	UAM_ASSERT(fixture.Batch(fixture.Candidate("codex-cli", fixture.codex_id)).imported_count == 0);
	UAM_ASSERT(ChatRepository::LoadLocalChats(fixture.app.data_root).empty());
	UAM_ASSERT(!fs::exists(fixture.app.data_root / "native-import-tombstones.json"));
	fixture.Populate();
	const auto full = service.ImportRemoteCodexChatsForFolder(fixture.app, "workspace", sessions);
	UAM_ASSERT(full.success && full.imported_count == 1);
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.app.data_root, fixture.codex_id)->messages.front().content, std::string("Private question"));
#endif
}

UAM_TEST(RemoteSubchatsDiscoverStageAndPublishUnderTheirParentThroughTheRunner)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI && UAM_ENABLE_RUNTIME_CODEX_CLI
	RemoteEmptyImportFixture fixture;
	const std::string directory = fixture.app.folders.front().directory;
	const std::string child_thread = "22222222-2222-4222-8222-222222222222";
	const auto text = [](const char* role, const std::string& value)
	{
		return nlohmann::json{{"info", {{"role", role}}}, {"parts", nlohmann::json::array({{{"type", "text"}, {"text", value}}})}};
	};
	const auto exported = [&](const std::string& id, const std::string& parent, nlohmann::json messages)
	{
		nlohmann::json info{{"id", id}, {"directory", directory}};
		if (!parent.empty()) info["parentID"] = parent;
		return nlohmann::json{{"info", info}, {"messages", std::move(messages)}};
	};
	const auto turn = [](const std::string& value)
	{
		return nlohmann::json{{"items", nlohmann::json::array({{{"type", "userMessage"}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", value}}})}}})}};
	};
	// OpenCode lists the root only; its task call names the child session.
	const nlohmann::json task{{"info", {{"role", "assistant"}}}, {"parts", nlohmann::json::array({{{"type", "tool"}, {"callID", "call_child"}, {"tool", "task"},
	    {"state", {{"status", "completed"}, {"title", "Delegate"}, {"output", "Done"}, {"metadata", {{"sessionId", "ses_child"}}}}}}})}};
	fixture.data["openCodeList"] = nlohmann::json::array({{{"id", "ses_parent"}, {"title", "Parent"}, {"directory", directory}, {"created", 1}, {"updated", 2}}});
	fixture.data["openCodeExports"] = {
	    {"ses_parent", exported("ses_parent", "", nlohmann::json::array({text("user", "Parent request"), task}))},
	    {"ses_child", exported("ses_child", "ses_parent", nlohmann::json::array({text("user", "Child request")}))}};
	// Codex lists a spawned thread only through the `sourceKinds` listing, naming its parent thread.
	fixture.data["codexList"] = nlohmann::json::array({{{"id", fixture.codex_id}, {"preview", "Parent"}, {"cwd", directory}, {"createdAt", 1}, {"updatedAt", 2}}});
	fixture.data["codexSubagentList"] = nlohmann::json::array({{{"id", child_thread}, {"preview", "Child"}, {"cwd", directory}, {"createdAt", 1}, {"updatedAt", 2},
	    {"parentThreadId", fixture.codex_id}, {"source", {{"subAgent", {{"thread_spawn", {{"parent_thread_id", fixture.codex_id}, {"depth", 1}}}}}}}}});
	fixture.data["codexReads"] = {
	    {fixture.codex_id, {{"thread", {{"id", fixture.codex_id}, {"cwd", directory}, {"turns", nlohmann::json::array({turn("Parent question")})}}}}},
	    {child_thread, {{"thread", {{"id", child_thread}, {"cwd", directory}, {"turns", nlohmann::json::array({turn("Child question")})}}}}}};
	fixture.Write();
	const auto profile = ProviderProfileStore::DefaultOpenCodeProfile();
	auto discovery = ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(fixture.app.folders.front(), fixture.app.settings.execution_hosts.front(), &profile);
	UAM_ASSERT(discovery.result.success);
	const auto parent_of = [&](const std::string& id)
	{
		const auto found = std::ranges::find(discovery.chats, id, &ChatSession::native_session_id);
		UAM_ASSERT(found != discovery.chats.end());
		return found->native_parent_session_id;
	};
	UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{4});
	UAM_ASSERT_EQ(parent_of("ses_child"), std::string("ses_parent"));
	UAM_ASSERT_EQ(parent_of(child_thread), fixture.codex_id);
	UAM_ASSERT(parent_of("ses_parent").empty() && parent_of(fixture.codex_id).empty());

	// The import takes histories from the back, so roots go last and children first, as the startup queue orders them.
	std::ranges::stable_partition(discovery.chats, [](const ChatSession& chat) { return !chat.native_parent_session_id.empty(); });
	discovery.expected_hosts.emplace(fixture.app.settings.execution_hosts.front().id, fixture.app.settings.execution_hosts.front());
	ChatHistorySyncService::ImportResult result;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (discovery.Pending())
	{
		UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
		result.Merge(ChatHistorySyncService().ImportDiscoveredProviderChatsBatch(fixture.app, {}, discovery, 8, ChatHistorySyncService::ImportPolicy::SelectedNewChatsOnly));
		std::this_thread::yield();
	}
	UAM_ASSERT(result.success);
	UAM_ASSERT_EQ(result.imported_count, 4);
	const auto saved = ChatRepository::LoadLocalChats(fixture.app.data_root);
	UAM_ASSERT_EQ(saved.size(), std::size_t{4});
	const auto by_native = [&](const std::string& id) -> const ChatSession&
	{
		const auto found = std::ranges::find(saved, id, &ChatSession::native_session_id);
		UAM_ASSERT(found != saved.end());
		return *found;
	};
	for (const auto& [child, parent] : {std::pair<std::string, std::string>{"ses_child", "ses_parent"}, {child_thread, fixture.codex_id}})
	{
		UAM_ASSERT_EQ(by_native(child).subagent_parent_chat_id, by_native(parent).id);
		UAM_ASSERT_EQ(by_native(child).execution_host_id, fixture.app.settings.execution_hosts.front().id);
	}
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.app.data_root, by_native("ses_child").id)->messages.front().content, std::string("Child request"));
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.app.data_root, by_native(child_thread).id)->messages.front().content, std::string("Child question"));
#endif
}

UAM_TEST(OpenCodeKnownEmptyMessagesDoNotMakeConversationEligible)
{
	for (int mode = 0; mode < 5; ++mode)
	{
		nlohmann::json entry = {{"info", {{"role", "user"}}}, {"parts", nlohmann::json::array()}};
		if (mode == 1) entry["parts"].push_back({{"type", "text"}, {"text", " \n\t"}});
		if (mode == 2) entry["info"]["role"] = "system";
		if (mode == 3) { entry["info"]["role"] = "assistant"; entry["info"]["error"] = {{"name", "MessageAbortedError"}}; }
		if (mode == 4) { entry["info"]["role"] = "assistant"; entry["info"]["summary"] = true; entry["parts"].push_back({{"type", "text"}, {"text", "Only a compaction summary"}}); }
		const nlohmann::json document = {{"info", {{"id", "ses_empty"}, {"directory", "/private"}}}, {"messages", nlohmann::json::array({entry})}};
		const auto parsed = ChatHistorySyncService::ParseRemoteOpenCodeTranscript(document.dump());
		UAM_ASSERT(parsed.success && parsed.verified_empty);
	}
	const auto unknown = ChatHistorySyncService::ParseRemoteOpenCodeTranscript(R"({"info":{"id":"ses_empty","directory":"/private"},"messages":[{"info":{"role":"future-role"},"parts":[]}]})");
	UAM_ASSERT(!unknown.verified_empty);
}

UAM_TEST(RemoteOpenCodeSessionListAcceptsUntitledAndV2Entries)
{
	const std::string v1 = R"([{"id":"ses_v1","directory":"/srv/w","created":1,"updated":2},{"id":"ses_named","title":"Named","directory":"/srv/w","created":3,"updated":4}])";
	const auto untitled = ChatHistorySyncService::ParseRemoteOpenCodeSessionList(v1, false);
	UAM_ASSERT(untitled.error.empty());
	UAM_ASSERT_EQ(untitled.sessions.size(), std::size_t{2});
	UAM_ASSERT(untitled.sessions.front().title.empty());
	UAM_ASSERT(!untitled.sessions.front().open_code_v2);
	const auto v2 = ChatHistorySyncService::ParseRemoteOpenCodeSessionList(R"([{"id":"ses_v2","location":{"directory":"/srv/w"}}])", true);
	UAM_ASSERT(v2.error.empty());
	UAM_ASSERT_EQ(v2.sessions.size(), std::size_t{1});
	UAM_ASSERT_EQ(v2.sessions.front().directory, std::string("/srv/w"));
	UAM_ASSERT(v2.sessions.front().open_code_v2);
	UAM_ASSERT_EQ(v2.sessions.front().created_epoch_ms, std::int64_t{0});
	UAM_ASSERT(!ChatHistorySyncService::ParseRemoteOpenCodeSessionList(R"([{"title":"No id"}])", false).error.empty());
	UAM_ASSERT(!ChatHistorySyncService::ParseRemoteOpenCodeSessionList(R"([{"id":"ses_v2","location":{}}])", true).error.empty());
}

UAM_TEST(LocalOpenCodeDiscoverySkipsEmptyMarkersAndAllowsLaterContent)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_OPENCODE_CLI
	for (int mode = 0; mode < 4; ++mode)
	{
		EmptyImportFixture fixture;
		const ChatSession chat = fixture.Candidate("opencode-cli", "ses_empty");
		const fs::path exported = fixture.temp.root / "export.json";
		const fs::path listed = fixture.temp.root / "list.json";
		const fs::path executable = fixture.temp.root / "private-opencode";
		UAM_ASSERT(uam::io::WriteTextFile(executable, "#!/bin/sh\nif [ \"$1\" = export ]; then exec /bin/cat " + ShellQuoteForTest(exported.string()) + "; else exec /bin/cat " + ShellQuoteForTest(listed.string()) + "; fi\n"));
		fs::permissions(executable, fs::perms::owner_all);
		ProviderProfile profile = ProviderProfileStore::DefaultOpenCodeProfile();
		profile.interactive_command = uam::shell::JoinEscapedArgs({executable.string()});
		UAM_ASSERT(uam::io::WriteTextFile(listed, nlohmann::json::array({{{"id", chat.id}, {"title", "Empty"}, {"directory", chat.workspace_directory}}}).dump()));
		nlohmann::json entry = {{"info", {{"role", "assistant"}}}, {"parts", nlohmann::json::array()}};
		if (mode == 0) entry["parts"].push_back({{"type", "text"}, {"text", " \n\t"}});
		if (mode == 1) entry["info"]["error"] = {{"name", "MessageAbortedError"}};
		if (mode == 2) { entry["info"]["summary"] = true; entry["parts"].push_back({{"type", "text"}, {"text", "Only a compaction summary"}}); }
		if (mode == 3) { entry["info"]["role"] = "system"; entry["parts"].push_back({{"type", "text"}, {"text", "Only setup instructions"}}); }
		nlohmann::json document = {{"info", {{"id", chat.native_session_id}, {"directory", chat.workspace_directory}}}, {"messages", nlohmann::json::array({entry})}};
		UAM_ASSERT(uam::io::WriteTextFile(exported, document.dump()));
		const ChatHistorySyncService service;
		const auto empty = service.DiscoverProviderChatsForFolder(fixture.app.folders.front(), &profile, {}, 0, true);
		UAM_ASSERT(empty.result.success && empty.chats.empty());
		UAM_ASSERT(empty.open_code_exports.empty());
		document["messages"][0] = {{"info", {{"role", "user"}}}, {"parts", nlohmann::json::array({{{"type", "text"}, {"text", "Content added later"}}})}};
		UAM_ASSERT(uam::io::WriteTextFile(exported, document.dump()));
		auto full = service.DiscoverProviderChatsForFolder(fixture.app.folders.front(), &profile, {}, 0, true);
		UAM_ASSERT(full.result.success && full.chats.size() == 1);
		const auto imported = service.ImportDiscoveredProviderChatsForFolder(fixture.app, fixture.app.folders.front(), std::move(full));
		UAM_ASSERT(imported.success && imported.imported_count == 1);
		UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.app.data_root, chat.id)->messages.front().content, std::string("Content added later"));
		UAM_ASSERT_EQ(ReadFile(exported), document.dump());
	}
#endif
}

UAM_TEST(RemoteCodexInvalidHistoryRemainsRetryableAndUnpublished)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_CODEX_CLI
	for (int mode = 0; mode < 6; ++mode)
	{
		RemoteEmptyImportFixture fixture;
		if (mode == 0) fixture.data["codexRead"]["thread"].erase("turns");
		if (mode == 1) fixture.data["codexRead"]["thread"]["id"] = "22222222-2222-4222-8222-222222222222";
		if (mode == 2) fixture.data["codexRead"]["thread"]["cwd"] = "/different/workspace";
		if (mode == 3) fixture.data["codexRead"]["thread"]["turns"] = nlohmann::json::array({{{"items", nlohmann::json::array({{{"type", "future-item"}}})}}});
		if (mode == 4) fixture.data["codexRead"]["thread"]["nextCursor"] = "more-history";
		if (mode == 5) fixture.data["codexRead"]["thread"]["turns"] = nlohmann::json::array({{{"items", nlohmann::json::array({{{"type", "userMessage"}, {"content", nlohmann::json::array({{{"type", "future-attachment"}}})}}})}}});
		fixture.Write();
		const auto failed = fixture.Batch(fixture.Candidate("codex-cli", fixture.codex_id));
		UAM_ASSERT(!failed.success && failed.imported_count == 0);
		UAM_ASSERT(failed.confirmed_empty_native_keys.empty());
		UAM_ASSERT(ChatRepository::LoadLocalChats(fixture.app.data_root).empty());
		UAM_ASSERT(!fs::exists(fixture.app.data_root / "native-import-tombstones.json"));
		fixture.data["codexRead"]["thread"]["id"] = fixture.codex_id;
		fixture.data["codexRead"]["thread"]["cwd"] = fixture.app.folders.front().directory;
		fixture.data["codexRead"]["thread"].erase("nextCursor");
		fixture.Populate();
		const auto retry = fixture.Batch(fixture.Candidate("codex-cli", fixture.codex_id));
		UAM_ASSERT(retry.success && retry.imported_count == 1);
	}
#endif
}

UAM_TEST(OpenCodeUnmappedOrPartialEmptyStreamsAreNotConfirmedEmpty)
{
	for (int mode = 0; mode < 4; ++mode)
	{
		EmptyImportFixture fixture;
		const auto chat = fixture.Candidate("opencode-cli", "ses_unknown");
		nlohmann::json document = {{"info", {{"id", chat.id}, {"directory", chat.workspace_directory}}}, {"messages", nlohmann::json::array()}};
		if (mode == 0) document["messages"].push_back({{"info", {{"role", "future-role"}}}, {"parts", nlohmann::json::array()}});
		if (mode == 1) document["messages"].push_back({{"info", {{"role", "assistant"}}}, {"parts", nlohmann::json::array({{{"type", "future-part"}}})}});
		if (mode == 2) document["hasMore"] = true;
		if (mode == 3) document["nextCursor"] = "more-history";
		const auto file = fixture.temp.root / "source.json";
		UAM_ASSERT(uam::io::WriteTextFile(file, document.dump()));
		std::string error;
		UAM_ASSERT(!uam::opencode_import::Read(file, chat, [](const Message&) { return true; }, {}, error));
		UAM_ASSERT(!error.empty());
	}
}

UAM_TEST(ManualScanBackfillsRemoteSubchatsOfSavedParentsThroughTheRunner)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI && UAM_ENABLE_RUNTIME_CODEX_CLI
	RemoteEmptyImportFixture fixture;
	const ExecutionHost host = fixture.app.settings.execution_hosts.front();
	const std::string directory = fixture.app.folders.front().directory;
	const std::string child_thread = "22222222-2222-4222-8222-222222222222";
	const auto text = [](const char* role, const std::string& value)
	{
		return nlohmann::json{{"info", {{"role", role}}}, {"parts", nlohmann::json::array({{{"type", "text"}, {"text", value}}})}};
	};
	const auto exported = [&](const std::string& id, const std::string& parent, nlohmann::json messages)
	{
		nlohmann::json info{{"id", id}, {"directory", directory}};
		if (!parent.empty()) info["parentID"] = parent;
		return nlohmann::json{{"info", info}, {"messages", std::move(messages)}};
	};
	const auto turn = [](const std::string& value)
	{
		return nlohmann::json{{"items", nlohmann::json::array({{{"type", "userMessage"}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", value}}})}}})}};
	};
	const nlohmann::json task{{"info", {{"role", "assistant"}}}, {"parts", nlohmann::json::array({{{"type", "tool"}, {"callID", "call_child"}, {"tool", "task"},
	    {"state", {{"status", "completed"}, {"title", "Delegate"}, {"output", "Done"}, {"metadata", {{"sessionId", "ses_child"}}}}}}})}};
	fixture.data["openCodeList"] = nlohmann::json::array({{{"id", "ses_parent"}, {"title", "Parent"}, {"directory", directory}, {"created", 1}, {"updated", 2}}});
	fixture.data["openCodeExports"] = {
	    {"ses_parent", exported("ses_parent", "", nlohmann::json::array({text("user", "Parent request"), task}))},
	    {"ses_child", exported("ses_child", "ses_parent", nlohmann::json::array({text("user", "Child request")}))}};
	fixture.data["codexList"] = nlohmann::json::array({{{"id", fixture.codex_id}, {"preview", "Parent"}, {"cwd", directory}, {"createdAt", 1}, {"updatedAt", 2}}});
	fixture.data["codexSubagentList"] = nlohmann::json::array({{{"id", child_thread}, {"preview", "Child"}, {"cwd", directory}, {"createdAt", 1}, {"updatedAt", 2},
	    {"parentThreadId", fixture.codex_id}, {"source", {{"subAgent", {{"thread_spawn", {{"parent_thread_id", fixture.codex_id}, {"depth", 1}}}}}}}}});
	fixture.data["codexReads"] = {
	    {fixture.codex_id, {{"thread", {{"id", fixture.codex_id}, {"cwd", directory}, {"turns", nlohmann::json::array({turn("Parent question")})}}}}},
	    {child_thread, {{"thread", {{"id", child_thread}, {"cwd", directory}, {"turns", nlohmann::json::array({turn("Child question")})}}}}}};
	fixture.Write();

	// Both parents are already UAM chats on the SSH host, imported earlier or started in UAM.
	for (const auto& [id, native, provider] : {std::tuple<std::string, std::string, std::string>{"chat-remote-opencode", "ses_parent", "opencode-cli"}, {"chat-remote-codex", fixture.codex_id, "codex-cli"}})
	{
		ChatSession parent;
		parent.id = parent.branch_root_chat_id = id;
		parent.native_session_id = native;
		parent.provider_id = provider;
		parent.execution_host_id = host.id;
		parent.workspace_directory = directory;
		parent.folder_id = fixture.app.folders.front().id;
		parent.title = "Saved " + provider;
		parent.created_at = parent.updated_at = "2026-11-01T10:00:00Z";
		parent.messages.push_back(Message{MessageRole::User, "Saved request"});
		parent.messages.push_back(Message{MessageRole::Assistant, "Saved answer"});
		UAM_ASSERT(ChatRepository::SaveChat(fixture.app.data_root, parent));
	}
	ChatHistorySyncService().LoadSidebarChats(fixture.app);
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{2});

	// The scanner reads the host through the runner fixture only when asked for remote scopes; a manual scan asks for none.
	const ProviderProfile profile = ProviderProfileStore::DefaultOpenCodeProfile();
	uam::StartupNativeImportService service([profile](const uam::StartupNativeImportScanRequest& request, std::stop_token)
	{
		ChatHistorySyncService::LocalHistoryDiscovery discovery;
		for (const uam::StartupNativeImportRemoteScope& scope : request.remote_scopes)
		{
			auto found = ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(scope.folder, scope.host, &profile);
			for (ChatSession& chat : found.chats)
				if (!chat.native_parent_session_id.empty()) discovery.chats.push_back(std::move(chat));
		}
		return discovery;
	});
	const auto wait = [&]()
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (service.Snapshot().phase == "scanning" || service.ImportPending())
		{
			UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
			service.Poll(fixture.app);
			std::this_thread::yield();
		}
	};
	// The startup scan finds both children on the host but never adds them.
	service.Initialize(fixture.app);
	wait();
	UAM_ASSERT_EQ(service.Snapshot().total_count, std::size_t{0});
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{2});

	// A host whose connection changed since that scan is not read for its children.
	fixture.app.settings.execution_hosts.front().ssh_alias += "-changed";
	std::string error;
	UAM_ASSERT(service.DiscoverLocalHistory(fixture.app, &error));
	wait();
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{2});
	fixture.app.settings.execution_hosts.front() = host;

	// The same connection whose helper is no longer ready is not read either; runner status is not part of the connection.
	fixture.app.settings.execution_hosts.front().runner_status = "error";
	UAM_ASSERT(service.DiscoverLocalHistory(fixture.app, &error));
	wait();
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{2});
	fixture.app.settings.execution_hosts.front() = host;

	// A workspace folder whose directory changed since that scan still owns the parents (a trailing slash matches the
	// same remote path), but it is not the folder the scan read, so its children wait for a fresh scan of the host.
	fixture.app.folders.front().directory = directory + "/";
	UAM_ASSERT(service.DiscoverLocalHistory(fixture.app, &error));
	wait();
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{2});
	fixture.app.folders.front().directory = directory;

	for (int pass = 0; pass < 2; ++pass)
	{
		// A scan the user starts brings in the saved parents' missing children from that host; a second one changes nothing.
		UAM_ASSERT(service.DiscoverLocalHistory(fixture.app, &error));
		wait();
		const auto done = service.Snapshot();
		UAM_ASSERT_EQ(done.imported_count, 0);
		UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{4});
		const auto saved = ChatRepository::LoadLocalChats(fixture.app.data_root);
		UAM_ASSERT_EQ(saved.size(), std::size_t{4});
		const auto by_native = [&](const std::string& id) -> const ChatSession&
		{
			const auto found = std::ranges::find(saved, id, &ChatSession::native_session_id);
			UAM_ASSERT(found != saved.end());
			return *found;
		};
		for (const auto& [child, parent] : {std::pair<std::string, std::string>{"ses_child", "chat-remote-opencode"}, {child_thread, "chat-remote-codex"}})
		{
			UAM_ASSERT_EQ(by_native(child).subagent_parent_chat_id, parent);
			UAM_ASSERT_EQ(by_native(child).execution_host_id, host.id);
			UAM_ASSERT_EQ(by_native(child).folder_id, fixture.app.folders.front().id);
		}
		UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.app.data_root, by_native("ses_child").id)->messages.front().content, std::string("Child request"));
		UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.app.data_root, by_native(child_thread).id)->messages.front().content, std::string("Child question"));
	}
#endif
}

namespace
{
	const std::string kRemoteJournalParent = "44444444-4444-4444-8444-444444444444";
	const std::string kRemoteGeminiChild = "55555555-5555-4555-8555-555555555555";

	/// Claude Code, Gemini and Copilot journals the fixture helper reads with the real helper code. The helper runs on
	/// this machine, so the SSH workspace is a real folder here and the host reports this machine's platform.
	struct RemoteJournalFixture : RemoteEmptyImportFixture
	{
		std::string workspace = uam::paths::Utf8PathString(temp.root / "remote-workspace");
		ScopedEnvVar claude{"CLAUDE_CONFIG_DIR", (temp.root / "claude").string()};
		ScopedEnvVar gemini{"GEMINI_CLI_HOME", (temp.root / "gemini").string()};
		ScopedEnvVar copilot{"COPILOT_HOME", (temp.root / "copilot").string()};

		RemoteJournalFixture()
		{
			fs::create_directories(workspace);
			app.settings.execution_hosts.front().platform = uam::remote::native_history::Platform();
			app.folders.front().directory = workspace;
			data["openCodeList"] = nlohmann::json::array();
			data["codexList"] = nlohmann::json::array();
			data["legacyHelper"] = false;
			Write();
		}

		const ExecutionHost& Host() const { return app.settings.execution_hosts.front(); }

		static std::string Lines(const std::vector<nlohmann::json>& rows)
		{
			std::string text;
			for (const nlohmann::json& row : rows) text += row.dump() + "\n";
			return text;
		}

		ChatHistorySyncService::LocalHistoryDiscovery Discover(const ProviderProfile* open_code = nullptr, const std::unordered_set<std::string>* known = nullptr) const
		{
			return ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(app.folders.front(), Host(), open_code, {}, nullptr, known);
		}

		/// What a startup scan knows when it launches: saved chats plus deletion and decline records.
		std::unordered_set<std::string> Known() const
		{
			return ChatHistorySyncService().KnownNativeImportKeys(ChatHistorySyncService::SavedNativeImportKeys(app), app.data_root);
		}

		/// Imports a discovery as the startup queue orders it: children first in the list, so roots are admitted first.
		ChatHistorySyncService::ImportResult Import(ChatHistorySyncService::LocalHistoryDiscovery& discovery)
		{
			std::ranges::stable_partition(discovery.chats, [](const ChatSession& chat) { return !chat.native_parent_session_id.empty(); });
			discovery.expected_hosts.emplace(Host().id, Host());
			ChatHistorySyncService::ImportResult result;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (discovery.Pending())
			{
				UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
				result.Merge(ChatHistorySyncService().ImportDiscoveredProviderChatsBatch(app, {}, discovery, 8, ChatHistorySyncService::ImportPolicy::SelectedNewChatsOnly));
				std::this_thread::yield();
			}
			return result;
		}

		/// The imported parent and its read-only journal child, linked and saved on the SSH host.
		void AssertImportedUnder(const std::string& child_id, const std::string& answer) const
		{
			const auto saved = ChatRepository::LoadLocalChats(app.data_root);
			UAM_ASSERT_EQ(saved.size(), std::size_t{2});
			const auto parent = std::ranges::find(saved, kRemoteJournalParent, &ChatSession::native_session_id);
			UAM_ASSERT(parent != saved.end());
			UAM_ASSERT_EQ(parent->execution_host_id, Host().id);
			const auto child = ChatRepository::LoadLocalChat(app.data_root, child_id, true);
			UAM_ASSERT(child && child->imported_read_only && child->native_session_id.empty());
			UAM_ASSERT_EQ(child->subagent_parent_chat_id, parent->id);
			UAM_ASSERT_EQ(child->subagent_parent_created_at, parent->created_at);
			UAM_ASSERT_EQ(child->execution_host_id, Host().id);
			UAM_ASSERT_EQ(child->messages.back().content, answer);
			const auto loaded = ChatRepository::LoadLocalChat(app.data_root, parent->id, true);
			UAM_ASSERT(std::ranges::any_of(loaded->messages, [&](const Message& message)
			{
				return std::ranges::any_of(message.tool_calls, [&](const ToolCall& tool) { return tool.sub_agent_id == child_id; });
			}));
		}

		/// Waits for a scan, or the import that follows it, to settle.
		void Settle(uam::StartupNativeImportService& service)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (service.Snapshot().phase == "scanning" || service.ImportPending())
			{
				UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
				service.Poll(app);
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		}

		/// A service whose local scan finds nothing and whose SSH scans run as the app runs them.
		static uam::StartupNativeImportService::Scanner NoLocalHistory()
		{
			return [](const uam::StartupNativeImportScanRequest&, std::stop_token) { return ChatHistorySyncService::LocalHistoryDiscovery{}; };
		}

		/// `project` is the folder name Claude Code chose; empty derives it for a workspace path that is all ASCII.
		void WriteClaude(const std::string& agent, const std::string& project_name = {}) const
		{
			std::string encoded = project_name.empty() ? workspace : project_name;
			if (project_name.empty())
				for (char& value : encoded) if (!uam::strings::IsAsciiAlnum(static_cast<unsigned char>(value))) value = '-';
			const fs::path project = temp.root / "claude" / "projects" / encoded;
			const auto row = [&](const char* type, const char* uuid, const char* previous, nlohmann::json content, const std::string& sidechain_agent = {})
			{
				nlohmann::json record{{"type", type}, {"uuid", uuid}, {"parentUuid", previous == nullptr ? nlohmann::json(nullptr) : nlohmann::json(previous)},
				    {"sessionId", kRemoteJournalParent}, {"isSidechain", !sidechain_agent.empty()}, {"cwd", workspace}, {"timestamp", "2026-11-01T10:00:00Z"},
				    {"message", {{"role", type}, {"content", std::move(content)}}}};
				if (!sidechain_agent.empty()) record["agentId"] = sidechain_agent;
				return record;
			};
			const nlohmann::json spawn{{"type", "tool_use"}, {"id", "toolu_spawn"}, {"name", "Task"}, {"input", {{"description", "Inspect the tests"}, {"prompt", "Do the work"}, {"subagent_type", "general-purpose"}}}};
			auto result = row("user", "p3", "p2", nlohmann::json::array({{{"type", "tool_result"}, {"tool_use_id", "toolu_spawn"}, {"content", "Child finished"}}}));
			result["toolUseResult"] = {{"status", "completed"}, {"agentId", agent}};
			UAM_ASSERT(uam::io::WriteTextFile(project / (kRemoteJournalParent + ".jsonl"), Lines({row("user", "p1", nullptr, "Parent request"),
			    row("assistant", "p2", "p1", nlohmann::json::array({spawn})), result, row("assistant", "p4", "p3", "Parent answer")})));
			UAM_ASSERT(uam::io::WriteTextFile(project / kRemoteJournalParent / "subagents" / ("agent-" + agent + ".jsonl"), Lines({
			    row("user", "c1", nullptr, "Inspect the tests", agent), row("assistant", "c2", "c1", "Child answer", agent)})));
		}
	};
}

UAM_TEST(RemoteClaudeChildrenImportedUnderParent)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	RemoteJournalFixture fixture;
	const std::string agent = "a1b2c3d4e5f60718";
	fixture.WriteClaude(agent);
	// The helper lists the Claude Code session; its Task result names the child journal on this host.
	auto discovery = fixture.Discover();
	UAM_ASSERT(discovery.result.success);
	UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{2});
	const std::string child_id = uam::native_agents::BuildHistoryId("claude-cli", kRemoteJournalParent, agent, fixture.Host().id);
	const auto child = std::ranges::find(discovery.chats, child_id, &ChatSession::id);
	UAM_ASSERT(child != discovery.chats.end() && child->native_parent_session_id == kRemoteJournalParent && !child->messages_loaded);
	const auto result = fixture.Import(discovery);
	UAM_ASSERT(result.success);
	UAM_ASSERT_EQ(result.imported_count, 2);
	UAM_ASSERT_EQ(result.imported_subchat_count, 1);
	fixture.AssertImportedUnder(child_id, "Child answer");

	// A rescan does not read the saved session again and imports nothing new. A new session the helper lists but
	// cannot read (its rows name another session) is reported, and a startup scan reports it only once.
	std::string encoded = fixture.workspace;
	for (char& value : encoded) if (!uam::strings::IsAsciiAlnum(static_cast<unsigned char>(value))) value = '-';
	const std::string broken = "77777777-7777-4777-8777-777777777777";
	UAM_ASSERT(uam::io::WriteTextFile(fixture.temp.root / "claude" / "projects" / encoded / (broken + ".jsonl"), RemoteJournalFixture::Lines({
	    {{"type", "user"}, {"uuid", "b1"}, {"sessionId", broken}, {"cwd", fixture.workspace}, {"message", {{"role", "user"}, {"content", "Broken request"}}}},
	    {{"type", "assistant"}, {"uuid", "b2"}, {"sessionId", kRemoteJournalParent}, {"cwd", fixture.workspace}, {"message", {{"role", "assistant"}, {"content", "Other answer"}}}}})));
	const auto known = fixture.Known();
	auto again = fixture.Discover(nullptr, &known);
	UAM_ASSERT(again.chats.empty());
	UAM_ASSERT_EQ(again.result.errors.size(), std::size_t{1});
	UAM_ASSERT(again.result.errors.front().find(broken) != std::string::npos);
	UAM_ASSERT_EQ(again.result.format_refusals.size(), std::size_t{1});
	UAM_ASSERT(ChatHistorySyncService().RecordNativeFormatRefusals(fixture.app.data_root, again.result.format_refusals).empty());
	UAM_ASSERT(ChatHistorySyncService().RecordNativeFormatRefusals(fixture.app.data_root, fixture.Discover(nullptr, &known).result.format_refusals).contains(again.result.errors.front()));
	UAM_ASSERT_EQ(fixture.Import(again).imported_count, 0);
	UAM_ASSERT_EQ(ChatRepository::LoadLocalChats(fixture.app.data_root).size(), std::size_t{2});
#endif
}

UAM_TEST(RemoteCopilotChildrenImportedUnderParent)
{
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
	RemoteJournalFixture fixture;
	const std::string agent = "native-agent-1";
	// Copilot keeps a subagent's events in the parent's own journal, tagged with its agent ID and spawning tool call.
	UAM_ASSERT(uam::io::WriteTextFile(fixture.temp.root / "copilot" / "session-state" / kRemoteJournalParent / "events.jsonl", RemoteJournalFixture::Lines({
	    {{"id", "start"}, {"type", "session.start"}, {"timestamp", "2026-11-01T10:00:00Z"}, {"data", {{"sessionId", kRemoteJournalParent}, {"startTime", "2026-11-01T10:00:00Z"}, {"context", {{"cwd", fixture.workspace}}}}}},
	    {{"id", "root-user"}, {"type", "user.message"}, {"timestamp", "2026-11-01T10:00:01Z"}, {"data", {{"content", "Parent request"}}}},
	    {{"id", "root-tool"}, {"type", "tool.execution_start"}, {"timestamp", "2026-11-01T10:00:02Z"}, {"data", {{"toolCallId", "spawn"}, {"toolName", "task"}}}},
	    {{"id", "agent-start"}, {"type", "subagent.started"}, {"timestamp", "2026-11-01T10:00:03Z"}, {"agentId", agent}, {"data", {{"toolCallId", "spawn"}, {"agentName", "reviewer"}, {"agentDisplayName", "Reviewer"}}}},
	    {{"id", "agent-text"}, {"type", "assistant.message"}, {"timestamp", "2026-11-01T10:00:06Z"}, {"agentId", agent}, {"data", {{"messageId", "answer"}, {"parentToolCallId", "spawn"}, {"content", "Child answer"}}}},
	    {{"id", "agent-done"}, {"type", "subagent.completed"}, {"timestamp", "2026-11-01T10:00:07Z"}, {"agentId", agent}, {"data", {{"toolCallId", "spawn"}, {"agentName", "reviewer"}}}},
	    {{"id", "root-text"}, {"type", "assistant.message"}, {"timestamp", "2026-11-01T10:00:08Z"}, {"data", {{"messageId", "root-answer"}, {"content", "Parent answer"}}}}})));
	// A session of another workspace on the same host is not listed for this one.
	UAM_ASSERT(uam::io::WriteTextFile(fixture.temp.root / "copilot" / "session-state" / kRemoteGeminiChild / "events.jsonl", RemoteJournalFixture::Lines({
	    {{"id", "start"}, {"type", "session.start"}, {"timestamp", "2026-11-01T10:00:00Z"}, {"data", {{"sessionId", kRemoteGeminiChild}, {"context", {{"cwd", uam::paths::Utf8PathString(fixture.temp.root)}}}}}},
	    {{"id", "other-user"}, {"type", "user.message"}, {"timestamp", "2026-11-01T10:00:01Z"}, {"data", {{"content", "Other request"}}}}})));
	auto discovery = fixture.Discover();
	UAM_ASSERT(discovery.result.success);
	UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{2});
	const std::string child_id = BuildCopilotAgentHistoryId(kRemoteJournalParent, agent, fixture.Host().id);
	UAM_ASSERT(std::ranges::find(discovery.chats, child_id, &ChatSession::id) != discovery.chats.end());
	const auto result = fixture.Import(discovery);
	UAM_ASSERT(result.success);
	UAM_ASSERT_EQ(result.imported_count, 2);
	fixture.AssertImportedUnder(child_id, "Child answer");
#endif
}

UAM_TEST(RemoteGeminiRootsScanned)
{
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	RemoteJournalFixture fixture;
	const fs::path chats = fixture.temp.root / "gemini" / ".gemini" / "tmp" / "project" / "chats";
	UAM_ASSERT(uam::io::WriteTextFile(chats.parent_path() / ".project_root", fixture.workspace));
	UAM_ASSERT(uam::io::WriteTextFile(chats / (kRemoteJournalParent + ".json"), nlohmann::json{{"sessionId", kRemoteJournalParent}, {"startTime", "2026-11-01T10:00:00Z"}, {"lastUpdated", "2026-11-01T10:05:00Z"},
	    {"messages", nlohmann::json::array({{{"id", "m1"}, {"timestamp", "2026-11-01T10:00:00Z"}, {"type", "user"}, {"content", "Parent request"}},
	        {{"id", "m2"}, {"timestamp", "2026-11-01T10:05:00Z"}, {"type", "gemini"}, {"content", "Parent answer"},
	            {"toolCalls", nlohmann::json::array({{{"id", "call_spawn"}, {"name", "codebase_investigator"}, {"status", "success"}, {"args", {{"objective", "Inspect the tests"}}},
	                {"result", "Child finished"}, {"agentId", kRemoteGeminiChild}, {"resultDisplay", {{"agentName", "Codebase Investigator"}, {"state", "completed"}}}}})}}})}}.dump()));
	UAM_ASSERT(uam::io::WriteTextFile(chats / kRemoteJournalParent / (kRemoteGeminiChild + ".json"), nlohmann::json{{"sessionId", kRemoteGeminiChild}, {"kind", "subagent"}, {"startTime", "2026-11-01T10:01:00Z"},
	    {"lastUpdated", "2026-11-01T10:04:00Z"}, {"directories", nlohmann::json::array({fixture.workspace})},
	    {"messages", nlohmann::json::array({{{"id", "c1"}, {"timestamp", "2026-11-01T10:01:00Z"}, {"type", "user"}, {"content", "Inspect the tests"}},
	        {{"id", "c2"}, {"timestamp", "2026-11-01T10:04:00Z"}, {"type", "gemini"}, {"content", "Child answer"}}})}}.dump()));
	// A session that never got a message is not offered.
	UAM_ASSERT(uam::io::WriteTextFile(chats / "session-empty.json", nlohmann::json{{"sessionId", "66666666-6666-4666-8666-666666666666"}, {"messages", nlohmann::json::array()}}.dump()));
	auto discovery = fixture.Discover();
	UAM_ASSERT(discovery.result.success);
	UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{2});
	const std::string child_id = uam::native_agents::BuildHistoryId("gemini-cli", kRemoteJournalParent, kRemoteGeminiChild, fixture.Host().id);
	UAM_ASSERT(std::ranges::find(discovery.chats, child_id, &ChatSession::id) != discovery.chats.end());
	const auto result = fixture.Import(discovery);
	UAM_ASSERT(result.success);
	UAM_ASSERT_EQ(result.imported_count, 2);
	fixture.AssertImportedUnder(child_id, "Child answer");
#endif
}

#if UAM_ENABLE_RUNTIME_GEMINI_CLI && (defined(__APPLE__) || defined(_WIN32))
UAM_TEST(RemoteGeminiChildWithInlineImageImported)
{
	RemoteJournalFixture fixture;
	const fs::path chats = fixture.temp.root / "gemini" / ".gemini" / "tmp" / "project" / "chats";
	const std::string png = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==";
	UAM_ASSERT(uam::io::WriteTextFile(chats.parent_path() / ".project_root", fixture.workspace));
	UAM_ASSERT(uam::io::WriteTextFile(chats / (kRemoteJournalParent + ".json"), nlohmann::json{{"sessionId", kRemoteJournalParent}, {"startTime", "2026-11-01T10:00:00Z"}, {"lastUpdated", "2026-11-01T10:05:00Z"},
	    {"messages", nlohmann::json::array({{{"id", "m1"}, {"timestamp", "2026-11-01T10:00:00Z"}, {"type", "user"}, {"content", "Parent request"}},
	        {{"id", "m2"}, {"timestamp", "2026-11-01T10:05:00Z"}, {"type", "gemini"}, {"content", "Parent answer"},
	            {"toolCalls", nlohmann::json::array({{{"id", "call_spawn"}, {"name", "codebase_investigator"}, {"status", "success"}, {"args", {{"objective", "Inspect the screenshot"}}},
	                {"result", "Child finished"}, {"agentId", kRemoteGeminiChild}, {"resultDisplay", {{"agentName", "Codebase Investigator"}, {"state", "completed"}}}}})}}})}}.dump()));
	// The child's request carries an inline image; the passive media save keeps it, read from the parent's helper.
	UAM_ASSERT(uam::io::WriteTextFile(chats / kRemoteJournalParent / (kRemoteGeminiChild + ".json"), nlohmann::json{{"sessionId", kRemoteGeminiChild}, {"kind", "subagent"}, {"startTime", "2026-11-01T10:01:00Z"},
	    {"lastUpdated", "2026-11-01T10:04:00Z"}, {"directories", nlohmann::json::array({fixture.workspace})},
	    {"messages", nlohmann::json::array({{{"id", "c1"}, {"timestamp", "2026-11-01T10:01:00Z"}, {"type", "user"},
	            {"content", nlohmann::json::array({{{"text", "Inspect the screenshot"}}, {{"inlineData", {{"mimeType", "image/png"}, {"data", png}}}}})}},
	        {{"id", "c2"}, {"timestamp", "2026-11-01T10:04:00Z"}, {"type", "gemini"}, {"content", "Child answer"}}})}}.dump()));
	auto discovery = fixture.Discover();
	UAM_ASSERT(discovery.result.success);
	UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{2});
	const auto result = fixture.Import(discovery);
	UAM_ASSERT(result.success);
	UAM_ASSERT_EQ(result.imported_count, 2);
	const std::string child_id = uam::native_agents::BuildHistoryId("gemini-cli", kRemoteJournalParent, kRemoteGeminiChild, fixture.Host().id);
	fixture.AssertImportedUnder(child_id, "Child answer");
	const auto child = ChatRepository::LoadLocalChat(fixture.app.data_root, child_id, true);
	const auto& attachments = child->messages.front().attachments;
	UAM_ASSERT_EQ(attachments.size(), std::size_t{1});
	UAM_ASSERT_EQ(attachments.front().source, AttachmentSource::OwnedNativeAsset);
	UAM_ASSERT(attachments.front().native_inline_payload == nullptr && !attachments.front().native_asset_key.empty());
}
#endif

UAM_TEST(ClaudeHistoryIsFoundForAWorkspaceWithANonAsciiPathLocallyAndOverSsh)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	RemoteJournalFixture fixture;
	// Claude Code writes one dash for each UTF-16 unit outside A-Z, a-z and 0-9: one each for the accented and Chinese
	// letters, two for the emoji.
	std::string project = uam::paths::Utf8PathString(fixture.temp.root);
	for (char& value : project) if (!uam::strings::IsAsciiAlnum(static_cast<unsigned char>(value))) value = '-';
	project += "-Zo---------app";
	fixture.workspace = uam::paths::Utf8PathString(fixture.temp.root / uam::paths::PathFromUtf8("Zo\xC3\xAB-\xE9\xA1\xB9\xE7\x9B\xAE-\xF0\x9F\x98\x80--app"));
	fs::create_directories(uam::paths::PathFromUtf8(fixture.workspace));
	fixture.app.folders.front().directory = fixture.workspace;
	const std::string agent = "a1b2c3d4e5f60718";
	fixture.WriteClaude(agent, project);
	auto discovery = fixture.Discover();
	UAM_ASSERT(discovery.result.success);
	UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{2});
	const auto result = fixture.Import(discovery);
	UAM_ASSERT(result.success);
	UAM_ASSERT_EQ(result.imported_count, 2);
	fixture.AssertImportedUnder(uam::native_agents::BuildHistoryId("claude-cli", kRemoteJournalParent, agent, fixture.Host().id), "Child answer");
	// The same history found on this computer belongs to the same workspace.
	ChatFolder local;
	local.id = "local"; local.directory = fixture.workspace; local.execution_host_id = "local";
	const auto found = ChatHistorySyncService().DiscoverProviderChatsForFolder(local, nullptr, {}, 0, false, {}, {}, "claude-cli");
	UAM_ASSERT(found.result.success);
	UAM_ASSERT(std::ranges::find(found.chats, kRemoteJournalParent, &ChatSession::native_session_id) != found.chats.end());
#endif
}

UAM_TEST(RemoteStartupScanLeavesOldHistoriesUnreadUntilTheUserScans)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	RemoteJournalFixture fixture;
	const fs::path requests = fixture.temp.root / "requests.log";
	fixture.data["requestLog"] = requests.string();
	fixture.Write();
	fixture.WriteClaude("a1b2c3d4e5f60718");
	fs::path journal;
	for (const fs::directory_entry& entry : fs::recursive_directory_iterator(fixture.temp.root / "claude"))
		if (entry.path().filename() == kRemoteJournalParent + ".jsonl") journal = entry.path();
	UAM_ASSERT(!journal.empty());
	fs::last_write_time(journal, fs::file_time_type::clock::now() - std::chrono::hours(24 * 60));
	fixture.app.settings.native_import_startup_max_age_days = 30;
	const auto reads = [&]()
	{
		std::istringstream lines(uam::io::ReadTextFile(requests));
		int count = 0;
		for (std::string line; std::getline(lines, line);) count += line == "provider.history.read";
		return count;
	};
	uam::StartupNativeImportService service(RemoteJournalFixture::NoLocalHistory(), uam::StartupNativeImportService::ReadRemoteWorkspace);
	service.Initialize(fixture.app);
	fixture.Settle(service);
	// Listed, so its age is known, but never read or offered.
	UAM_ASSERT(uam::io::ReadTextFile(requests).find("provider.history.sessions") != std::string::npos);
	UAM_ASSERT_EQ(reads(), 0);
	UAM_ASSERT(service.Snapshot().errors.empty());
	UAM_ASSERT_EQ(service.Snapshot().total_count, std::size_t{0});
	// A scan that leaves it out for an import filter does not lose it for the scan after the filter is removed.
	std::string error;
	fixture.app.settings.native_import_excluded_directories = {fixture.workspace};
	UAM_ASSERT(service.DiscoverLocalHistory(fixture.app, &error));
	fixture.Settle(service);
	UAM_ASSERT_EQ(service.Snapshot().total_count, std::size_t{0});
	fixture.app.settings.native_import_excluded_directories.clear();
	// The scan the user starts reads it whatever its age, and a later one does not read it again.
	UAM_ASSERT(service.DiscoverLocalHistory(fixture.app, &error));
	fixture.Settle(service);
	const auto offered = service.Snapshot();
	UAM_ASSERT_EQ(offered.total_count, std::size_t{1});
	UAM_ASSERT_EQ(offered.candidates.front().native_session_id, kRemoteJournalParent);
	const int read_once = reads();
	UAM_ASSERT(read_once > 0);
	UAM_ASSERT(service.DiscoverLocalHistory(fixture.app, &error));
	fixture.Settle(service);
	UAM_ASSERT_EQ(service.Snapshot().total_count, std::size_t{1});
	UAM_ASSERT_EQ(reads(), read_once);
	// It imports with its sub-chat, like any other.
	UAM_ASSERT(service.Decide(fixture.app, service.Snapshot().generation, {}, {}, &error, {}, true));
	fixture.Settle(service);
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{2});

	// A session changed within the limit, and one whose helper reports no change time, are read at startup.
	RemoteJournalFixture recent;
	recent.WriteClaude("a1b2c3d4e5f60718");
	ChatHistorySyncService::RemoteHistoryReadPlan plan;
	plan.unread_before = std::time(nullptr) - 86400;
	const auto discover = [&]() { return ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(recent.app.folders.front(), recent.Host(), nullptr, {}, nullptr, nullptr, &plan); };
	UAM_ASSERT_EQ(discover().chats.size(), std::size_t{2});
	plan.unread_before = std::time(nullptr) + 86400;
	const auto old = discover();
	UAM_ASSERT(old.chats.empty());
	UAM_ASSERT_EQ(old.remote_unread.size(), std::size_t{1});
	recent.data["omitChangeTimes"] = true;
	recent.Write();
	UAM_ASSERT_EQ(discover().chats.size(), std::size_t{2});
#endif
}

UAM_TEST(RemoteNestedOpenCodeChildAddedBelowASavedChildIsImportedByTheScanTheUserStarts)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	// The sub-chat may have been imported in an earlier run of the app or in this one.
	for (const bool saved_before_start : {true, false})
	{
	RemoteJournalFixture fixture;
	const auto text = [](const char* role, const std::string& value)
	{
		return nlohmann::json{{"info", {{"role", role}, {"time", {{"created", 1793527200000}}}}}, {"parts", nlohmann::json::array({{{"type", "text"}, {"text", value}}})}};
	};
	const auto task = [](const std::string& child)
	{
		return nlohmann::json{{"info", {{"role", "assistant"}, {"time", {{"created", 1793527201000}}}}}, {"parts", nlohmann::json::array({{{"type", "tool"}, {"callID", "call_" + child}, {"tool", "task"},
		    {"state", {{"status", "completed"}, {"title", "Delegate"}, {"output", "Done"}, {"metadata", {{"sessionId", child}}}}}}})}};
	};
	const auto exported = [&](const std::string& id, const std::string& parent, nlohmann::json messages)
	{
		nlohmann::json info{{"id", id}, {"directory", fixture.workspace}};
		if (!parent.empty()) info["parentID"] = parent;
		return nlohmann::json{{"info", info}, {"messages", std::move(messages)}};
	};
	fixture.data["openCodeList"] = nlohmann::json::array({{{"id", "ses_parent"}, {"title", "Parent"}, {"directory", fixture.workspace}, {"created", 1793527200000}, {"updated", 1793527260000}}});
	fixture.data["openCodeExports"] = {
	    {"ses_parent", exported("ses_parent", "", nlohmann::json::array({text("user", "Parent request"), task("ses_child")}))},
	    {"ses_child", exported("ses_child", "ses_parent", nlohmann::json::array({text("user", "Child request")}))}};
	fixture.Write();
	const auto profile = ProviderProfileStore::DefaultOpenCodeProfile();
	uam::StartupNativeImportService service(RemoteJournalFixture::NoLocalHistory(), uam::StartupNativeImportService::ReadRemoteWorkspace);
	std::string error;
	fixture.app.settings.native_import_startup_max_age_days = 0;
	if (saved_before_start)
	{
		auto discovery = fixture.Discover(&profile);
		UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{2});
		UAM_ASSERT_EQ(fixture.Import(discovery).imported_count, 2);
		ChatHistorySyncService().LoadSidebarChats(fixture.app);
	}
	else
	{
		service.Initialize(fixture.app);
		fixture.Settle(service);
		UAM_ASSERT(service.Decide(fixture.app, service.Snapshot().generation, {}, {}, &error, {}, true));
		fixture.Settle(service);
	}
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{2});
	// The saved sub-chat goes on to start one of its own.
	fixture.data["openCodeExports"]["ses_child"] = exported("ses_child", "ses_parent", nlohmann::json::array({text("user", "Child request"), task("ses_grandchild")}));
	fixture.data["openCodeExports"]["ses_grandchild"] = exported("ses_grandchild", "ses_child", nlohmann::json::array({text("user", "Grandchild request")}));
	fixture.Write();
	if (saved_before_start)
	{
		service.Initialize(fixture.app);
		fixture.Settle(service);
		UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{2});
	}
	UAM_ASSERT(service.DiscoverLocalHistory(fixture.app, &error));
	fixture.Settle(service);
	UAM_ASSERT_EQ(fixture.app.chats.size(), std::size_t{3});
	const auto by_native = [&](const std::string& id) { return std::ranges::find(fixture.app.chats, id, &ChatSession::native_session_id); };
	UAM_ASSERT(by_native("ses_grandchild") != fixture.app.chats.end());
	UAM_ASSERT_EQ(by_native("ses_grandchild")->subagent_parent_chat_id, by_native("ses_child")->id);
	}
#endif
}

UAM_TEST(RemoteNestedOpenCodeChildImported)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	RemoteEmptyImportFixture fixture;
	const std::string directory = fixture.app.folders.front().directory;
	const auto text = [](const char* role, const std::string& value)
	{
		return nlohmann::json{{"info", {{"role", role}, {"time", {{"created", 1793527200000}}}}}, {"parts", nlohmann::json::array({{{"type", "text"}, {"text", value}}})}};
	};
	const auto task = [](const std::string& child)
	{
		return nlohmann::json{{"info", {{"role", "assistant"}, {"time", {{"created", 1793527201000}}}}}, {"parts", nlohmann::json::array({{{"type", "tool"}, {"callID", "call_" + child}, {"tool", "task"},
		    {"state", {{"status", "completed"}, {"title", "Delegate"}, {"output", "Done"}, {"metadata", {{"sessionId", child}}}}}}})}};
	};
	const auto exported = [&](const std::string& id, const std::string& parent, nlohmann::json messages)
	{
		nlohmann::json info{{"id", id}, {"directory", directory}};
		if (!parent.empty()) info["parentID"] = parent;
		return nlohmann::json{{"info", info}, {"messages", std::move(messages)}};
	};
	// Only the root is listed; the child's own task call names the grandchild.
	fixture.data["openCodeList"] = nlohmann::json::array({{{"id", "ses_parent"}, {"title", "Parent"}, {"directory", directory}, {"created", 1793527200000}, {"updated", 1793527260000}}});
	fixture.data["openCodeExports"] = {
	    {"ses_parent", exported("ses_parent", "", nlohmann::json::array({text("user", "Parent request"), task("ses_child")}))},
	    {"ses_child", exported("ses_child", "ses_parent", nlohmann::json::array({text("user", "Child request"), task("ses_grandchild")}))},
	    {"ses_grandchild", exported("ses_grandchild", "ses_child", nlohmann::json::array({text("user", "Grandchild request")}))}};
	fixture.data["codexList"] = nlohmann::json::array();
	fixture.Write();
	const auto profile = ProviderProfileStore::DefaultOpenCodeProfile();
	auto discovery = ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(fixture.app.folders.front(), fixture.app.settings.execution_hosts.front(), &profile);
	UAM_ASSERT(discovery.result.success);
	UAM_ASSERT_EQ(discovery.chats.size(), std::size_t{3});
	const auto grandchild = std::ranges::find(discovery.chats, "ses_grandchild", &ChatSession::native_session_id);
	UAM_ASSERT(grandchild != discovery.chats.end() && grandchild->native_parent_session_id == "ses_child");
	// The import takes histories from the back: root, then child, then grandchild, as the startup queue orders them.
	std::ranges::reverse(discovery.chats);
	UAM_ASSERT_EQ(discovery.chats.back().native_session_id, std::string("ses_parent"));
	UAM_ASSERT_EQ(discovery.chats.front().native_session_id, std::string("ses_grandchild"));
	discovery.expected_hosts.emplace(fixture.app.settings.execution_hosts.front().id, fixture.app.settings.execution_hosts.front());
	ChatHistorySyncService::ImportResult result;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (discovery.Pending())
	{
		UAM_ASSERT(std::chrono::steady_clock::now() < deadline);
		result.Merge(ChatHistorySyncService().ImportDiscoveredProviderChatsBatch(fixture.app, {}, discovery, 8, ChatHistorySyncService::ImportPolicy::SelectedNewChatsOnly));
		std::this_thread::yield();
	}
	UAM_ASSERT(result.success);
	UAM_ASSERT_EQ(result.imported_count, 3);
	const auto saved = ChatRepository::LoadLocalChats(fixture.app.data_root);
	const auto by_native = [&](const std::string& id) -> const ChatSession&
	{
		const auto found = std::ranges::find(saved, id, &ChatSession::native_session_id);
		UAM_ASSERT(found != saved.end());
		return *found;
	};
	UAM_ASSERT_EQ(by_native("ses_child").subagent_parent_chat_id, by_native("ses_parent").id);
	UAM_ASSERT_EQ(by_native("ses_grandchild").subagent_parent_chat_id, by_native("ses_child").id);
	UAM_ASSERT_EQ(by_native("ses_grandchild").subagent_parent_created_at, by_native("ses_child").created_at);
	// A rescan that knows the saved sessions does not read the saved child again, so the grandchild its export names
	// is not even discovered; the root and its direct child are still listed from the root's own export.
	fixture.app.chats = saved;
	const auto known = ChatHistorySyncService().KnownNativeImportKeys(ChatHistorySyncService::SavedNativeImportKeys(fixture.app), fixture.app.data_root);
	const auto again = ChatHistorySyncService().DiscoverRemoteProviderChatsForFolder(fixture.app.folders.front(), fixture.app.settings.execution_hosts.front(), &profile, {}, nullptr, &known);
	UAM_ASSERT(again.result.success);
	UAM_ASSERT_EQ(again.chats.size(), std::size_t{2});
	UAM_ASSERT(std::ranges::none_of(again.chats, [](const ChatSession& chat) { return chat.native_session_id == "ses_grandchild"; }));
#endif
}

UAM_TEST(OlderHelperWithoutChildListingStillImportsRoots)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI && UAM_ENABLE_RUNTIME_OPENCODE_CLI
	RemoteJournalFixture fixture;
	fixture.WriteClaude("a1b2c3d4e5f60718");
	const auto text = [](const char* role, const std::string& value)
	{
		return nlohmann::json{{"info", {{"role", role}}}, {"parts", nlohmann::json::array({{{"type", "text"}, {"text", value}}})}};
	};
	fixture.data["openCodeList"] = nlohmann::json::array({{{"id", "ses_parent"}, {"title", "Parent"}, {"directory", fixture.workspace}, {"created", 1}, {"updated", 2}}});
	fixture.data["openCodeExports"] = {{"ses_parent", {{"info", {{"id", "ses_parent"}, {"directory", fixture.workspace}}}, {"messages", nlohmann::json::array({text("user", "Parent request")})}}}};
	// A helper from before the session listing: Claude Code, Gemini and Copilot are simply not listed, and that is no error.
	fixture.data["legacyHelper"] = true;
	fixture.Write();
	const ProviderProfile profile = ProviderProfileStore::DefaultOpenCodeProfile();
	auto old_helper = fixture.Discover(&profile);
	UAM_ASSERT(old_helper.result.success);
	UAM_ASSERT(old_helper.result.errors.empty());
	UAM_ASSERT_EQ(old_helper.chats.size(), std::size_t{1});
	UAM_ASSERT_EQ(old_helper.chats.front().native_session_id, std::string("ses_parent"));
	const auto result = fixture.Import(old_helper);
	UAM_ASSERT(result.success);
	UAM_ASSERT_EQ(result.imported_count, 1);
	// The same host with an updated helper also lists the Claude Code session and its child.
	fixture.data["legacyHelper"] = false;
	fixture.Write();
	const auto updated = fixture.Discover(&profile);
	UAM_ASSERT(updated.result.success);
	UAM_ASSERT_EQ(updated.chats.size(), std::size_t{3});
	UAM_ASSERT(std::ranges::find(updated.chats, kRemoteJournalParent, &ChatSession::native_session_id) != updated.chats.end());
#endif
}

// Child fixture processes must not create their own synthetic home: a test that stops its child by killing it would
// leak that home into the temp directory. Once the child answers a frame it is past main()'s setup, so killing it
// then leaves behind whatever that setup created.
UAM_TEST(ChildFixtureProcessesCreateNoSyntheticHome)
{
	TempDir temp("uam-child-fixture-home");
	const fs::path child_temp = temp.root / "child-temp";
	const fs::path data = temp.root / "runner.json";
	fs::create_directories(child_temp);
	UAM_ASSERT(uam::io::WriteTextFile(data, "{}"));
	auto& process_service = PlatformServicesFactory::Instance().process_service;
	uam::platform::StdioProcessPlatformFields process;
	std::string error;
	const std::string child_temp_text = child_temp.string();
	UAM_ASSERT(process_service.StartStdioProcess(process, temp.root,
	    {process_service.ResolveCurrentExecutablePath().string(), "--uam-test-empty-import-runner", data.string()}, &error,
	    {{"TMPDIR", child_temp_text}, {"TMP", child_temp_text}, {"TEMP", child_temp_text}}));
	struct KillChild
	{
		uam::platform::StdioProcessPlatformFields& process;
		~KillChild()
		{
			auto& service = PlatformServicesFactory::Instance().process_service;
			service.StopStdioProcess(process, true);
			service.CloseStdioProcessHandles(process);
		}
	} kill_child{process};
	std::ostringstream frame;
	UAM_ASSERT(uam::remote::WriteFrame(frame, nlohmann::json{{"id", 1}, {"type", "fixture.ping"}}));
	const std::string request = frame.str();
	UAM_ASSERT(process_service.WriteToStdioProcess(process, request.data(), request.size(), &error));
	std::string output;
	nlohmann::json reply;
	char buffer[4096];
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (std::chrono::steady_clock::now() < deadline)
	{
		const auto read = process_service.ReadStdioProcessStdout(process, buffer, sizeof(buffer), &error);
		if (read > 0) output.append(buffer, static_cast<std::size_t>(read));
		std::istringstream input(output);
		if (uam::remote::ReadFrame(input, reply) == uam::remote::FrameReadResult::Ok) break;
		if (read <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT_EQ(reply.value("id", 0), 1);
	process_service.StopStdioProcess(process, true);
	const auto exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!process_service.PollStdioProcessExited(process) && std::chrono::steady_clock::now() < exit_deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	for (const fs::directory_entry& entry : fs::directory_iterator(child_temp))
		UAM_ASSERT(!entry.path().filename().string().starts_with("uam-native-history-test-home"));
}
