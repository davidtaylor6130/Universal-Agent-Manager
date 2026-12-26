#include "test_harness.h"
#include "injected_acp_input.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/config/provider_chat_defaults.h"
#include "app/managed_agent_model_options.h"

using namespace uam_test;

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
namespace
{
	struct ClaudeMaintenanceFixture
	{
		TempDir temp{"uam-claude-maintenance"};
		uam::AppState app;
		uam::AcpSessionState session;
		const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
		ClaudeMaintenanceFixture()
		{
			app.data_root = temp.root;
			ChatSession chat;
			chat.id = "maintenance-chat";
			chat.provider_id = "claude-cli";
			chat.native_session_id = "11111111-2222-4333-8444-555555555555";
			chat.active_goal_id = "existing-goal";
			chat.messages = {{MessageRole::User, "Existing request", "before"}, {MessageRole::Assistant, "Existing answer", "before"}};
			app.chats.push_back(chat);
			session.chat_id = chat.id;
			session.provider_id = chat.provider_id;
			session.session_id = chat.native_session_id;
			session.protocol_kind = "claude-code-stream-json";
			session.running = true;
			session.session_ready = true;
			session.processing = true;
			session.manual_compaction_pending = true;
			session.pending_request_methods[42] = "claude/compact";
			session.turn_serial = 7;
		}
		void Send(nlohmann::json message)
		{
			if (!message.contains("session_id")) message["session_id"] = session.session_id;
			UAM_ASSERT(runtime.OnAcpHandleMessage(app, session, app.chats.front(), message, nullptr));
		}
		nlohmann::json Boundary() const
		{
			return {{"type", "system"}, {"subtype", "compact_boundary"}, {"uuid", "22222222-3333-4444-8555-666666666666"},
			    {"compact_metadata", {{"trigger", "manual"}, {"pre_tokens", 80000}, {"post_tokens", 10000}}}};
		}
	};
}

UAM_TEST(ClaudeManualCompactionRequiresAdvertisedNativeCommand)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
	uam::AcpSessionState session;
	session.session_id = "11111111-2222-4333-8444-555555555555";
	std::string method;
	UAM_ASSERT(runtime.SupportsAcpCompaction());
	UAM_ASSERT(runtime.OnAcpBuildCompact(session, 42, method).is_null());
	runtime.OnAcpInitializeResult(session, {{"commands", {{{"name", "compact"}, {"builtin", false}}}}});
	UAM_ASSERT(runtime.OnAcpBuildCompact(session, 42, method).is_null());
	runtime.OnAcpInitializeResult(session, {{"commands", {{{"name", "compact"}, {"builtin", true}}}}});
	const auto request = runtime.OnAcpBuildCompact(session, 42, method);
	UAM_ASSERT_EQ(method, std::string("claude/compact"));
	UAM_ASSERT_EQ(request["type"], nlohmann::json("user"));
	UAM_ASSERT_EQ(request["message"]["role"], nlohmann::json("user"));
	UAM_ASSERT_EQ(request["message"]["content"], nlohmann::json("/compact"));
	UAM_ASSERT_EQ(request["session_id"], nlohmann::json(session.session_id));
}

UAM_TEST(ClaudeManualCompactionPassesTypedInstructionsToNativeCommand)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
	UAM_ASSERT(runtime.SupportsAcpCompactionInstructions());
	uam::AcpSessionState session;
	session.session_id = "11111111-2222-4333-8444-555555555555";
	runtime.OnAcpInitializeResult(session, {{"commands", {{{"name", "compact"}, {"builtin", true}}}}});
	std::string method;
	session.manual_compaction_instructions = "keep the API schema notes";
	UAM_ASSERT_EQ(runtime.OnAcpBuildCompact(session, 42, method)["message"]["content"], nlohmann::json("/compact keep the API schema notes"));
	session.manual_compaction_instructions.clear();
	UAM_ASSERT_EQ(runtime.OnAcpBuildCompact(session, 42, method)["message"]["content"], nlohmann::json("/compact"));
}

UAM_TEST(ClaudeManualCompactionRequiresOwnedBoundaryAndAvoidsNormalTurnCompletion)
{
	ClaudeMaintenanceFixture fixture;
	fixture.Send({{"type", "user"}, {"message", {{"role", "user"}, {"content", "/compact"}}}});
	fixture.Send({{"type", "assistant"}, {"message", {{"content", {{{"type", "text"}, {"text", "maintenance chatter"}}}}}}});
	UAM_ASSERT_EQ(fixture.app.chats.front().messages.size(), std::size_t{2});
	fixture.Send(fixture.Boundary());
	UAM_ASSERT_EQ(fixture.app.chats.front().messages.size(), std::size_t{2});
	fixture.Send({{"type", "result"}, {"subtype", "success"}, {"result", "Compacted"}});
	UAM_ASSERT(!fixture.session.manual_compaction_pending);
	UAM_ASSERT(!fixture.session.processing);
	UAM_ASSERT(!fixture.session.context_compaction_in_progress);
	UAM_ASSERT(fixture.session.pending_request_methods.empty());
	UAM_ASSERT_EQ(fixture.session.turn_serial, 7);
	UAM_ASSERT_EQ(fixture.app.chats.front().active_goal_id, std::string("existing-goal"));
	UAM_ASSERT_EQ(fixture.app.chats.front().messages.size(), std::size_t{3});
	const auto& blocks = fixture.app.chats.front().messages.back().blocks;
	UAM_ASSERT_EQ(blocks.size(), std::size_t{1});
	UAM_ASSERT_EQ(blocks.front().type, std::string("context_compaction"));
	UAM_ASSERT_EQ(blocks.front().compaction_tokens_before, std::int64_t{80000});
	UAM_ASSERT(fixture.app.chats.front().messages.back().content.find("Compacted") == std::string::npos);
}

UAM_TEST(ClaudeManualCompactionNoOpFailureCancellationAndForeignEventsDoNotComplete)
{
	for (const std::string outcome : {"noop", "error", "cancelled"})
	{
		ClaudeMaintenanceFixture fixture;
		auto foreign = fixture.Boundary(); foreign["session_id"] = "another-session";
		fixture.Send(foreign);
		fixture.Send({{"type", "result"}, {"subtype", "success"}, {"session_id", "another-session"}});
		UAM_ASSERT(fixture.session.manual_compaction_pending);
		UAM_ASSERT(!fixture.session.claude_manual_compaction_boundary_seen);
		if (outcome != "noop") fixture.Send(fixture.Boundary());
		if (outcome == "cancelled") fixture.session.cancel_requested = true;
		fixture.Send({{"type", "result"}, {"subtype", outcome == "error" ? "error_during_execution" : "success"}, {"is_error", outcome == "error"}});
		UAM_ASSERT(!fixture.session.manual_compaction_pending);
		UAM_ASSERT(!fixture.session.last_error.empty());
		UAM_ASSERT_EQ(fixture.app.chats.front().messages.size(), std::size_t{2});
		UAM_ASSERT_EQ(fixture.app.chats.front().active_goal_id, std::string("existing-goal"));
	}
}

UAM_TEST(ClaudeRemoteCompactionBoundaryIsDurableBeforeFinalResult)
{
	ClaudeMaintenanceFixture fixture;
	ChatSession& chat = fixture.app.chats.front();
	chat.execution_host_id = "remote-fixture";
	chat.remote_process_exists = true;
	chat.remote_manual_compaction_pending = true;
	fixture.Send(fixture.Boundary());
	const auto before = ChatRepository::LoadLocalChat(fixture.temp.root, chat.id);
	UAM_ASSERT(before.has_value());
	UAM_ASSERT(before->remote_manual_compaction_pending);
	const auto evidence = nlohmann::json::parse(before->remote_manual_compaction_boundary_json);
	UAM_ASSERT_EQ(evidence["sessionId"], nlohmann::json(chat.native_session_id));
	UAM_ASSERT_EQ(evidence["tokensBefore"], nlohmann::json(80000));
	fixture.Send({{"type", "result"}, {"subtype", "success"}});
	const auto after = ChatRepository::LoadLocalChat(fixture.temp.root, chat.id);
	UAM_ASSERT(after.has_value());
	UAM_ASSERT(!after->remote_manual_compaction_pending);
	UAM_ASSERT(after->remote_manual_compaction_boundary_json.empty());
	UAM_ASSERT_EQ(after->messages.back().blocks.front().type, std::string("context_compaction"));
}

UAM_TEST(ClaudeDiscoveryKeepsEveryAdvertisedReasoningLevelName)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
	uam::AcpSessionState session;
	runtime.OnAcpInitializeResult(session, {{"models", {
	    {{"value", "supported"}, {"supportsEffort", true}, {"supportedEffortLevels", {"low", "high", "high", "Future", "--flag", "a b"}}},
	    {{"value", "unsupported"}, {"supportsEffort", false}, {"supportedEffortLevels", {"high"}}},
	    {{"value", "unknown"}}}}});
	UAM_ASSERT_EQ(session.available_models[0].supported_reasoning_efforts, (std::vector<std::string>{"low", "high", "future"}));
	UAM_ASSERT(session.available_models[0].default_reasoning_effort.empty());
	UAM_ASSERT(session.available_models[1].supported_reasoning_efforts.empty());
	UAM_ASSERT(session.available_models[2].supported_reasoning_efforts.empty());
}

UAM_TEST(ClaudeSavedEffortReachesBothNativeLaunchPaths)
{
	TempDir temp("uam-claude-effort-defaults");
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
	const auto profile = ProviderProfileStore::DefaultClaudeProfile();
	for (const std::string effort : {"low", "medium", "high", "xhigh", "max"})
	{
		UAM_ASSERT_EQ(uam::provider_chat_defaults::NormalizeReasoningEffort("claude-cli", " " + effort + " "), effort);
		AppSettings settings;
		settings.provider_chat_defaults["claude-cli"].reasoning_effort = effort;
		UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
		AppSettings restored;
		UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", restored).loaded);
		ChatSession chat; chat.provider_id = "claude-cli";
		uam::provider_chat_defaults::ApplyToChat(restored, chat);
		UAM_ASSERT_EQ(chat.reasoning_effort, effort);
		for (const auto& argv : {runtime.BuildInteractiveArgv(profile, chat, {}), runtime.BuildStructuredLaunchArgv(profile, chat)})
		{
			const auto flag = std::ranges::find(argv, "--effort");
			UAM_ASSERT(flag != argv.end() && std::next(flag) != argv.end());
			UAM_ASSERT_EQ(*std::next(flag), effort);
		}
	}
}

UAM_TEST(ClaudeEffortFlagTakesAnUnlistedLevelOnlyWhenTheCliAdvertisedIt)
{
	TempDir temp("uam-claude-advertised-effort");
	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = {ProviderProfileStore::DefaultClaudeProfile()};
	app.provider_model_catalog = std::make_unique<uam::ProviderModelCatalogService>();
	app.provider_model_catalog->Initialize(temp.root, app.provider_profiles);
	ChatSession chat;
	chat.id = "future-effort"; chat.provider_id = "claude-cli"; chat.model_id = "opus"; chat.reasoning_effort = "future";
	chat.workspace_directory = temp.root.string();
	const auto launch_args = [&]
	{
		ChatSession structured = chat;
		structured.launch_effort_advertised = uam::SavedReasoningEffortAdvertised(app, chat);
		return std::vector{uam::BuildProviderInteractiveArgv(app, chat),
		    ProviderRuntimeRegistry::ResolveById("claude-cli").BuildStructuredLaunchArgv(app.provider_profiles.front(), structured)};
	};
	for (const auto& argv : launch_args()) UAM_ASSERT(!uam::ranges::Contains(argv, "--effort"));
	UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("claude-cli",
	    nlohmann::json::array({{{"id", "opus"}, {"supportedReasoningEfforts", {"high", "future"}}}, {{"id", "haiku"}, {"supportedReasoningEfforts", {"high"}}}}),
	    chat.workspace_directory));
	for (const auto& argv : launch_args())
	{
		const auto flag = std::ranges::find(argv, "--effort");
		UAM_ASSERT(flag != argv.end() && std::next(flag) != argv.end());
		UAM_ASSERT_EQ(*std::next(flag), std::string("future"));
	}
	chat.model_id = "haiku";
	for (const auto& argv : launch_args()) UAM_ASSERT(!uam::ranges::Contains(argv, "--effort"));
}

UAM_TEST(ClaudeFastModeWaitsForNativeSettingsAndAdvertisedModel)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
	for (const bool supported : {false, true})
	{
		uam::AppState app;
		ChatSession chat;
		chat.provider_id = "claude-cli";
		chat.model_id = "fixture-model";
		chat.service_tier = "fast";
		chat.service_tier_explicit = true;
		uam::AcpSessionState session;
		session.initialized = true;
		runtime.OnAcpInitializeResult(session, {{"models", {{{"value", chat.model_id}, {"supportsFastMode", supported}}}}});
		UAM_ASSERT_EQ(session.available_models[0].additional_speed_tiers.empty(), !supported);
		std::string method;
		const auto setup = runtime.OnAcpBuildSetupRequest(8, chat, "/tmp", false, method);
		UAM_ASSERT_EQ(method, std::string("claude/apply_flag_settings"));
		UAM_ASSERT_EQ(setup["request"]["settings"], (nlohmann::json{{"fastMode", true}}));
		UAM_ASSERT(!session.session_ready);
		session.session_setup_request_id = 8;
		UAM_ASSERT(runtime.OnAcpHandleResult(app, session, chat, method, "8", nlohmann::json::object()));
		UAM_ASSERT_EQ(session.session_ready, supported);
		UAM_ASSERT_EQ(session.last_error.empty(), supported);
	}
	ChatSession disabled;
	disabled.service_tier_explicit = true;
	std::string method;
	const auto setup = runtime.OnAcpBuildSetupRequest(9, disabled, "/tmp", false, method);
	UAM_ASSERT_EQ(setup["request"]["settings"], (nlohmann::json{{"fastMode", false}}));
}

UAM_TEST(ClaudeFastTerminalSettingsPreservePermissionsAndFileOverrides)
{
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
	const auto profile = ProviderProfileStore::DefaultClaudeProfile();
	for (const bool fast : {false, true})
	{
		ChatSession chat;
		chat.service_tier = fast ? "fast" : "";
		chat.service_tier_explicit = true;
		AppSettings settings;
		// Double quotes with escaped inner quotes split identically under POSIX rules and Windows CommandLineToArgvW.
		settings.provider_extra_flags = R"(--settings "{\"permissions\":{\"deny\":[\"Bash\"]},\"disableAllHooks\":true}")";
		const auto argv = runtime.BuildInteractiveArgv(profile, chat, settings);
		const auto flag = std::ranges::find(argv, "--settings");
		UAM_ASSERT(flag != argv.end() && std::next(flag) != argv.end());
		const auto merged = nlohmann::json::parse(*std::next(flag));
		UAM_ASSERT_EQ(merged["permissions"]["deny"][0], nlohmann::json("Bash"));
		UAM_ASSERT_EQ(merged["disableAllHooks"], nlohmann::json(true));
		UAM_ASSERT_EQ(merged["fastMode"], nlohmann::json(fast));
		settings.provider_extra_flags = "--settings /remote/settings.json";
		const auto with_file = runtime.BuildInteractiveArgv(profile, chat, settings);
		const auto file_flag = std::ranges::find(with_file, "--settings");
		UAM_ASSERT_EQ(std::ranges::count(with_file, "--settings"), 1);
		UAM_ASSERT_EQ(*std::next(file_flag), std::string("/remote/settings.json"));
	}
}

namespace
{
	/// One Claude chat whose requests are captured; the test answers as the CLI would.
	struct ClaudeUltracodeFixture
	{
		TempDir temp{"uam-claude-ultracode"};
		uam::AppState app;
		uam::AcpSessionState session;
		InjectedAcpInput input;
		const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById("claude-cli");
		explicit ClaudeUltracodeFixture(const std::string& saved, std::vector<std::string> levels = {"medium", "high", "xhigh"})
		{
			app.data_root = temp.root;
			ChatSession chat;
			chat.id = "ultracode-chat"; chat.provider_id = "claude-cli"; chat.model_id = "opus"; chat.reasoning_effort = "high";
			chat.native_session_id = "11111111-2222-4333-8444-555555555555"; chat.workspace_directory = temp.root.string();
			if (!saved.empty()) chat.provider_option_choices["ultracode"] = saved;
			app.chats.push_back(chat);
			session.chat_id = chat.id; session.provider_id = chat.provider_id; session.protocol_kind = "claude-code-stream-json";
			input.Attach(session);
			session.session_ready = false;
			uam::AcpModelState model;
			model.id = "opus"; model.supported_reasoning_efforts = std::move(levels);
			session.available_models = {model};
		}
		ChatSession& Chat() { return app.chats.front(); }
		std::string Saved()
		{
			const auto chat = ChatRepository::LoadLocalChat(temp.root, Chat().id);
			return chat && !chat->provider_option_choices.empty() ? chat->provider_option_choices.at("ultracode") : std::string{};
		}
		/// The request sent last, once the writer has passed on everything queued.
		nlohmann::json Request(std::size_t count)
		{
			std::vector<nlohmann::json> sent;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			do
			{
				sent.clear();
				std::istringstream lines(input.Bytes());
				for (std::string line; std::getline(lines, line);)
					if (auto message = nlohmann::json::parse(line, nullptr, false); message.is_object()) sent.push_back(std::move(message));
				if (sent.size() < count) std::this_thread::sleep_for(std::chrono::milliseconds(2));
			} while (sent.size() < count && std::chrono::steady_clock::now() < deadline);
			UAM_ASSERT_EQ(sent.size(), count);
			return sent.empty() ? nlohmann::json() : sent.back();
		}
		void Send(const nlohmann::json& message) { UAM_ASSERT(runtime.OnAcpHandleMessage(app, session, Chat(), message, nullptr)); }
		void Answer(const nlohmann::json& request, const nlohmann::json& applied)
		{
			Send({{"type", "control_response"}, {"response", {{"subtype", "success"}, {"request_id", request["request_id"]}, {"response", {{"applied", applied}}}}}});
		}
		/// Runs one user turn that the CLI reports as handled by its own command.
		void Type(const std::string& text, const std::string& local_command)
		{
			session.session_ready = session.processing = true;
			session.session_id = Chat().native_session_id;
			Chat().messages.push_back({MessageRole::User, text, "now"});
			session.turn_user_message_index = static_cast<int>(Chat().messages.size()) - 1;
			nlohmann::json result = {{"type", "result"}, {"subtype", "success"}, {"session_id", session.session_id}, {"result", "Done."}};
			if (!local_command.empty()) result["local_command"] = local_command;
			Send(result);
		}
	};
}

UAM_TEST(ClaudeUltracodeIsSentWithTheLevelAndNeverHoldsUpTheChat)
{
	ClaudeUltracodeFixture fixture("on");
	UAM_ASSERT(uam::acp_detail::SendSessionSetupIfReady(fixture.app, fixture.session, fixture.Chat()));
	const nlohmann::json set = fixture.Request(1);
	UAM_ASSERT_EQ(set["request"], (nlohmann::json{{"subtype", "apply_flag_settings"}, {"settings", {{"effortLevel", "high"}, {"ultracode", true}}}}));
	// Ready before any answer, with nothing left that counts as an open request.
	UAM_ASSERT(fixture.session.session_ready && fixture.session.pending_request_methods.empty());
	UAM_ASSERT(!uam::AcpSessionHasPendingRuntimeRequest(fixture.session));
	fixture.Answer(set, nlohmann::json::object());
	const nlohmann::json check = fixture.Request(2);
	UAM_ASSERT_EQ(check["request"]["subtype"], nlohmann::json("get_settings"));
	fixture.Answer(check, {{"effort", "high"}, {"ultracode", true}, {"ultracodeAvailable", true}});
	UAM_ASSERT_EQ(fixture.Chat().provider_option_choices.at("ultracode"), std::string("on"));
	UAM_ASSERT(fixture.session.last_error.empty());
	(void)fixture.Request(2);

	// Nothing is sent for a chat that never used it, a model without Extra High, or a CLI known to be too old.
	ClaudeUltracodeFixture untouched(""), unsupported("on", {"high"}), old("on");
	auto& version = old.app.runtime_cli_versions_by_provider_id["claude-cli"];
	version.checked = version.supported = true;
	version.installed_version = "2.1.283";
	version.execution_host = uam::execution_hosts::LocalHost();
	for (ClaudeUltracodeFixture* quiet : {&untouched, &unsupported, &old})
	{
		UAM_ASSERT(uam::acp_detail::SendSessionSetupIfReady(quiet->app, quiet->session, quiet->Chat()));
		UAM_ASSERT(quiet->session.session_ready);
		UAM_ASSERT_EQ(quiet->session.claude_settings_request_id, 0);
		(void)quiet->Request(0);
	}
}

UAM_TEST(ClaudeUltracodeThatCannotTakeEffectIsShownAsOffWithTheReason)
{
	for (const std::string outcome : {"unavailable", "unreported", "refused"})
	{
		ClaudeUltracodeFixture fixture("on");
		UAM_ASSERT(uam::acp_detail::SendSessionSetupIfReady(fixture.app, fixture.session, fixture.Chat()));
		const nlohmann::json set = fixture.Request(1);
		if (outcome == "refused")
			fixture.Send({{"type", "control_response"}, {"response", {{"subtype", "error"}, {"request_id", set["request_id"]}, {"error", "Unsupported control request"}}}});
		else
		{
			fixture.Answer(set, nlohmann::json::object());
			nlohmann::json applied = {{"effort", "high"}, {"ultracode", false}};
			if (outcome == "unavailable") applied["ultracodeAvailable"] = false;
			fixture.Answer(fixture.Request(2), applied);
		}
		UAM_ASSERT_EQ(fixture.Saved(), std::string("off"));
		UAM_ASSERT(fixture.session.last_error.find(outcome == "unavailable" ? "dynamic workflows" : outcome == "refused" ? "did not accept" : "2.1.284") != std::string::npos);
		UAM_ASSERT(fixture.session.session_ready && fixture.session.lifecycle_state == uam::acp_detail::kAcpLifecycleReady);
		const nlohmann::json withdrawn = fixture.Request(outcome == "refused" ? 2 : 3);
		UAM_ASSERT_EQ(withdrawn["request"]["settings"], (nlohmann::json{{"ultracode", false}}));
		fixture.Send({{"type", "control_response"}, {"response", {{"subtype", "error"}, {"request_id", withdrawn["request_id"]}, {"error", "Unsupported"}}}});
		(void)fixture.Request(outcome == "refused" ? 2 : 3);
	}
}

UAM_TEST(ClaudeTypedEffortCommandUpdatesTheSavedLevelAndUltracode)
{
	struct Case { std::string typed; nlohmann::json applied; std::string level, ultracode; };
	for (const Case& test : std::vector<Case>{
	         {"/effort ultracode", {{"effort", "xhigh"}, {"ultracode", true}}, "high", "on"},
	         {"/effort ultracode off", {{"effort", "high"}, {"ultracode", false}}, "high", "off"},
	         // A level says nothing about the switch, which Claude also reports as off on a model that cannot use it.
	         {"/effort xhigh", {{"effort", "xhigh"}, {"ultracode", false}}, "xhigh", "kept"},
	         {" /effort Med", {{"effort", "medium"}, {"ultracode", false}}, "medium", "kept"},
	         {"/effort auto", {{"effort", "medium"}, {"ultracode", true}}, "", "kept"},
	         {"/effort nonsense", {{"effort", "medium"}, {"ultracode", false}}, "high", "kept"}})
	{
		ClaudeUltracodeFixture fixture("");
		if (test.ultracode == "kept") fixture.app.chats.front().provider_option_choices["ultracode"] = "kept";
		fixture.Type(test.typed, "effort");
		UAM_ASSERT(!fixture.session.processing);
		const nlohmann::json read = fixture.Request(1);
		UAM_ASSERT_EQ(read["request"], (nlohmann::json{{"subtype", "get_settings"}}));
		UAM_ASSERT_EQ(fixture.Chat().reasoning_effort, std::string("high"));
		fixture.Answer(read, test.applied);
		UAM_ASSERT_EQ(fixture.Chat().reasoning_effort, test.level);
		UAM_ASSERT_EQ(ChatRepository::LoadLocalChat(fixture.temp.root, fixture.Chat().id)->reasoning_effort, test.level);
		UAM_ASSERT_EQ(fixture.Saved(), test.ultracode);
		UAM_ASSERT(fixture.session.running && fixture.session.last_error.empty());
	}
	// A CLI that does not name the command, another command, and a question about the level change nothing.
	for (const auto& [typed, command] : std::vector<std::pair<std::string, std::string>>{{"/effort max", ""}, {"/cost", "cost"}, {"/effort", "effort"}, {"/effort status", "effort"}})
	{
		ClaudeUltracodeFixture fixture("");
		fixture.Type(typed, command);
		UAM_ASSERT_EQ(fixture.session.claude_settings_request_id, 0);
		(void)fixture.Request(0);
		UAM_ASSERT_EQ(fixture.Chat().reasoning_effort, std::string("high"));
	}
}

UAM_TEST(ClaudeUltracodeReachesCliViewBesideTheEffortFlag)
{
	uam::AppState app;
	app.provider_profiles = {ProviderProfileStore::DefaultClaudeProfile()};
	ChatSession chat;
	chat.id = "ultracode-cli"; chat.provider_id = "claude-cli"; chat.reasoning_effort = "high";
	for (const std::string saved : {"", "on", "off"})
	{
		chat.provider_option_choices.clear();
		if (!saved.empty()) chat.provider_option_choices["ultracode"] = saved;
		const auto argv = uam::BuildProviderInteractiveArgv(app, chat);
		UAM_ASSERT_EQ(*std::next(std::ranges::find(argv, "--effort")), std::string("high"));
		const auto flag = std::ranges::find(argv, "--settings");
		UAM_ASSERT_EQ(flag == argv.end(), saved.empty());
		if (!saved.empty()) UAM_ASSERT_EQ(nlohmann::json::parse(*std::next(flag)), (nlohmann::json{{"ultracode", saved == "on"}}));
	}
}

UAM_TEST(ClaudeProviderDefaultsRetainOnlyNativeFastTier)
{
	for (const std::string provider : {"claude-cli", "codex-cli", "gemini-cli"})
	{
		ProviderChatDefaults defaults;
		defaults.service_tier = "fast";
		ChatSession chat; chat.provider_id = provider;
		uam::provider_chat_defaults::ApplyToChat(chat, defaults);
		UAM_ASSERT_EQ(chat.service_tier, provider == "gemini-cli" ? std::string{} : std::string("fast"));
		defaults.service_tier = "flex";
		uam::provider_chat_defaults::ApplyToChat(chat, defaults);
		UAM_ASSERT_EQ(chat.service_tier, provider == "codex-cli" ? std::string("flex") : std::string{});
	}
}
#endif

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
UAM_TEST(ClaudeRecoveredManualCompactionRetiresDurableMaintenanceAndCancel)
{
	for (const bool cancelled : {false, true})
	{
		ClaudeMaintenanceFixture fixture;
		auto& chat = fixture.app.chats.front();
		chat.execution_host_id = fixture.session.process_execution_host_id = "remote-host";
		chat.remote_process_exists = chat.remote_manual_compaction_pending = chat.remote_turn_reconnect_pending = true;
		chat.remote_process_control_token = fixture.session.remote_output_delivery_token = "private-claude-maintenance-token";
		fixture.session.recovering_remote_turn = true;
		chat.remote_pending_requests.push_back({.request_id = 42, .method = "claude/compact", .delivery_id = "compact", .payload = "native maintenance"});
		if (cancelled)
		{
			fixture.session.cancel_requested = true;
			fixture.session.cancel_request_id = 43;
			fixture.session.pending_request_methods[43] = "claude/interrupt";
			chat.remote_pending_requests.push_back({.request_id = 43, .method = "claude/interrupt", .delivery_id = "cancel", .payload = "native interrupt"});
		}
		fixture.Send(fixture.Boundary());
		fixture.Send({{"type", "result"}, {"subtype", "success"}, {"result", "Compacted"}});
		UAM_ASSERT(!fixture.session.recovering_remote_turn && !fixture.session.manual_compaction_pending && !fixture.session.processing);
		UAM_ASSERT(!chat.remote_manual_compaction_pending && !chat.remote_turn_reconnect_pending);
		UAM_ASSERT(chat.remote_manual_compaction_boundary_json.empty());
		UAM_ASSERT_EQ(chat.remote_pending_requests.size(), cancelled ? std::size_t{2} : std::size_t{1});
		for (const auto& request : chat.remote_pending_requests) UAM_ASSERT(request.response_consumed && request.payload.empty());
		UAM_ASSERT(chat.remote_pending_requests.front().response_consumed && chat.remote_pending_requests.front().payload.empty());
		const auto saved = ChatRepository::LoadLocalChat(fixture.temp.root, chat.id);
		UAM_ASSERT(saved.has_value());
		UAM_ASSERT(!saved->remote_manual_compaction_pending && !saved->remote_turn_reconnect_pending);
		uam::AcpSessionState recovered;
		recovered.provider_id = "claude-cli";
		recovered.protocol_kind = "claude-code-stream-json";
		recovered.process_execution_host_id = chat.execution_host_id;
		recovered.remote_output_delivery_token = chat.remote_process_control_token;
		uam::acp_detail::RestoreRemoteAcpRequests(recovered, *saved);
		UAM_ASSERT(!recovered.manual_compaction_pending && !recovered.processing && recovered.pending_request_methods.empty());
	}
}
#endif
