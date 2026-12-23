#include "common/provider/provider_setup_input.h"
#include "common/provider/provider_setup_location.h"
#include "test_harness.h"
#include <barrier>
#include <future>
#include <thread>
#include "app/memory_library_service.h"
#include "app/provider_configuration_service.h"
#include "app/provider_model_catalog_service.h"
#include "app/central_instruction_file_service.h"
#if !defined(_WIN32)
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <sys/acl.h>
#include <sys/xattr.h>
#include <membership.h>
#endif
#include "common/config/central_provider_configuration.h"
#include "common/config/settings_store.h"
#include "remote/runner_state.h"
#include "remote/runner_client.h"
#include "app/uam_control_service.h"
#include "cef/state_serializer.h"
#include "common/runtime/terminal/terminal_provider_cli.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/provider_cli_compatibility_service.h"

using namespace uam_test;

#if defined(__APPLE__)
namespace
{
	/// <summary>Private transport and an unrelated pending check keep launch tests off real SSH/providers.</summary>
	struct RemoteOpenCodeVersionLaunchFixture
	{
		TempDir temp{"uam-opencode-version-launch"};
		ScopedEnvVar path{"PATH", temp.root.string() + ":/usr/bin:/bin"};
		uam::AppState app;
		ExecutionHost host{"private-opencode", "Private", "ssh", "private-fixture", "ready", "development", "linux", "x86_64", "", "runner", 3};
		RemoteOpenCodeVersionLaunchFixture(std::string provider_id = "opencode-cli")
		{
			UAM_ASSERT(uam::io::WriteTextFile(temp.root / "ssh", "#!/bin/sh\nexit 0\n"));
			fs::permissions(temp.root / "ssh", fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
			app.data_root = temp.root / "data";
			app.provider_profiles = {provider_id == "gemini-cli" ? ProviderProfileStore::DefaultGeminiProfile() : ProviderProfileStore::DefaultOpenCodeProfile()};
			app.settings.git_auto_worktree = false;
			app.settings.central_provider_configuration.uam_control_enabled = false;
			app.settings.execution_hosts.push_back(host);
			ChatSession chat;
			chat.id = "private-opencode-launch"; chat.provider_id = provider_id;
			chat.execution_host_id = host.id; chat.workspace_directory = temp.root.string();
			chat.remote_process_control_token = "private-opencode-owner";
			app.chats.push_back(chat);
			app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
			Session().chat_id = chat.id; Session().provider_id = chat.provider_id;
			app.runtime_cli_version_check_task.running = true;
			app.runtime_cli_version_check_task.state = std::make_shared<AsyncProcessTaskState>();
			app.runtime_cli_version_check_task.execution_host = ExecutionHost{};
			app.runtime_cli_version_provider_id = "codex-cli";
			// A new chat on a ready protocol-3 host captures its repository baseline before launch;
			// settle it here (the fake SSH has no runner, so the workspace has no baseline).
			std::string baseline_error;
			if (uam::PrepareChatRepositoryBaseline(app, app.chats.front(), &baseline_error) == uam::ChatBaselineReadiness::Pending)
				UAM_ASSERT(uam::WaitForChatRepositoryBaseline(app.repository_baseline_preparations.at(chat.id), {}, &baseline_error) == uam::ChatBaselineReadiness::Unavailable);
		}
		~RemoteOpenCodeVersionLaunchFixture()
		{
			PlatformServicesFactory::Instance().process_service.StopStdioProcess(Session(), true);
			PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(Session());
		}
		uam::AcpSessionState& Session() { return *app.acp_sessions.front(); }
		bool Start(std::string* error = nullptr) { return uam::acp_detail::StartAcpProcessForChat(app, Session(), app.chats.front(), error); }
		void Checked(std::string version = "1.17.20")
		{
			uam::CliProviderVersionState& state = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(app.chats.front().provider_id, host.id)];
			state.execution_host = host; state.checked = true; state.supported = true; state.installed_version = std::move(version);
		}
	};
}
#endif

UAM_TEST(RemoteOpenCodeUncachedLaunchWaitsAndUsesItsCompletedVersionDespiteUnrelatedCheck)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr);
	UAM_ASSERT(!fixture.Session().running);
	UAM_ASSERT(!fixture.app.chats.front().remote_process_exists);
	UAM_ASSERT(fixture.Session().provider_configuration_directory.empty());
	UAM_ASSERT(fixture.Start());
	const std::pair<std::string, std::string> target{"opencode-cli", fixture.host.id};
	UAM_ASSERT_EQ(std::ranges::count(fixture.app.runtime_cli_version_check_queue, target), 1);
	fixture.Checked(); // The existing async version service publishes only metadata at completion.
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT(fixture.Session().running);
	const nlohmann::json manifest = nlohmann::json::parse(ReadFile(fixture.Session().provider_configuration_directory / "owner.json"));
	UAM_ASSERT(manifest.value("openCodeCodeMode", false));
	UAM_ASSERT_EQ(fixture.app.runtime_cli_version_provider_id, std::string("codex-cli"));
#endif
}

UAM_TEST(RemoteOpenCodeForeignVersionCacheCannotAuthorizeLaunchAndHostEditRevokesPending)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	fixture.Checked();
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", fixture.host.id)].execution_host.ssh_alias = "foreign-fixture";
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr);
	UAM_ASSERT(!fixture.Session().running);
	fixture.app.settings.execution_hosts.back().ssh_alias = "replacement-fixture";
	std::string error;
	UAM_ASSERT(!fixture.Start(&error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT(!fixture.Session().running);
#endif
}

UAM_TEST(RemoteOpenCodeCanceledVersionPreparationCannotLaunchAfterCheckCompletes)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr);
	UAM_ASSERT(uam::StopAcpSession(fixture.app, fixture.app.chats.front().id, uam::AcpStopPurpose::Interrupt, true));
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
	fixture.Checked();
	uam::PollAllAcpSessions(fixture.app);
	UAM_ASSERT(!fixture.Session().running);
	UAM_ASSERT(!fixture.app.chats.front().remote_process_exists);
#endif
}

UAM_TEST(RemoteOpenCodeCompletedUnknownVersionKeepsEagerLaunchCompatibility)
{
#if defined(__APPLE__)
	for (const std::string version : {"1.18.36", "1.17.19"})
	{
		RemoteOpenCodeVersionLaunchFixture fixture;
		fixture.Checked(version);
		fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", fixture.host.id)].supported = false;
		UAM_ASSERT(fixture.Start());
		UAM_ASSERT(fixture.Session().running);
		UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
		UAM_ASSERT(fixture.Session().provider_configuration_directory.empty());
	}
	// Default opencode needs a structured version; an empty completed check holds instead of launching.
	RemoteOpenCodeVersionLaunchFixture unknown;
	unknown.Checked("");
	unknown.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", unknown.host.id)].supported = false;
	std::string error;
	UAM_ASSERT(!unknown.Start(&error));
	UAM_ASSERT(error.find("no usable protocol identity") != std::string::npos);
	UAM_ASSERT(!unknown.Session().running && unknown.Session().pending_local_launch == nullptr);
	UAM_ASSERT(unknown.Session().queue_held && unknown.app.chats.front().acp_queue_held);
#endif
}

UAM_TEST(RemoteOpenCodeV2VersionRefusesFreshLegacyAcpWithoutBorrowingLocalVersion)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	fixture.Checked("2.1.2");
	// Installation minimums still pass V2; the executing host's protocol policy must refuse it.
	auto& local = fixture.app.runtime_cli_versions_by_provider_id["opencode-cli"];
	local.execution_host = uam::execution_hosts::LocalHost();
	local.checked = true; local.supported = true; local.installed_version = "1.19.4";
	fixture.Session().queued_prompt = "retain remote authored input";
	fixture.app.chats.front().native_session_id = "ses_remote_retained";
	std::string error;
	UAM_ASSERT(!fixture.Start(&error));
	UAM_ASSERT(error.find("V2") != std::string::npos);
	UAM_ASSERT_EQ(fixture.Session().last_error, error);
	UAM_ASSERT(!fixture.Session().running && !fixture.Session().opencode_native_companion);
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT(fixture.Session().provider_configuration_directory.empty());
	UAM_ASSERT(!fixture.app.chats.front().remote_process_exists);
	UAM_ASSERT_EQ(fixture.Session().queued_prompt, std::string("retain remote authored input"));
	UAM_ASSERT_EQ(fixture.app.chats.front().native_session_id, std::string("ses_remote_retained"));
	UAM_ASSERT(fixture.app.runtime_cli_install_tasks.empty());
#endif
}

UAM_TEST(RemoteOpenCodeMatchingVersionCacheLaunchesWithoutWaitingForUnrelatedCheck)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	fixture.Checked();
	auto& local = fixture.app.runtime_cli_versions_by_provider_id["opencode-cli"];
	local.checked = true; local.supported = true; local.installed_version = "2.1.2";
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().running && fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT(fixture.app.runtime_cli_version_check_queue.empty());
	UAM_ASSERT_EQ(fixture.app.runtime_cli_version_provider_id, std::string("codex-cli"));
	const nlohmann::json manifest = nlohmann::json::parse(ReadFile(fixture.Session().provider_configuration_directory / "owner.json"));
	UAM_ASSERT(manifest.value("openCodeCodeMode", false));
#endif
}

UAM_TEST(RemoteOpenCodeVersionHealthPublicationPreservesPendingLaunchOwnership)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	fixture.app.runtime_cli_version_check_task.execution_host = fixture.host;
	fixture.app.runtime_cli_version_provider_id = "opencode-cli";
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr && !fixture.Session().running);
	UAM_ASSERT(fixture.app.runtime_cli_version_check_queue.empty());
	// The normal application tick can consume this owned worker after ACP polling, before its next call.
	const std::shared_ptr<AsyncProcessTaskState> result = fixture.app.runtime_cli_version_check_task.state;
	result->result.ok = true;
	result->result.exit_code = 0;
	result->result.output = "1.17.20\n";
	result->remote_helper_connected = true;
	result->completed.store(true, std::memory_order_release);
	ProviderCliCompatibilityService().Poll(fixture.app);
	UAM_ASSERT(!fixture.app.settings.execution_hosts.back().last_seen_at.empty());
	UAM_ASSERT(fixture.app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("opencode-cli", fixture.host.id)).checked);
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr && fixture.Session().running);
	const nlohmann::json manifest = nlohmann::json::parse(ReadFile(fixture.Session().provider_configuration_directory / "owner.json"));
	UAM_ASSERT(manifest.value("openCodeCodeMode", false));
#endif
}

UAM_TEST(RemoteOpenCodeVersionWaitRejectsChangedCentralConfiguration)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr);
	fixture.app.settings.central_provider_configuration.enabled = true;
	fixture.Checked();
	std::string error;
	UAM_ASSERT(!fixture.Start(&error));
	UAM_ASSERT(error.find("The chat changed") != std::string::npos);
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr && !fixture.Session().running);
	UAM_ASSERT(!fixture.app.chats.front().remote_process_exists);
#endif
}

UAM_TEST(RemoteOpenCodeVersionWaitCapturesProgressiveMcpChoice)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr);
	fixture.app.settings.central_provider_configuration.mcp_overrides.push_back({"opencode-cli", fixture.host.id, "opencode-progressive-mcp", false, true});
	fixture.Checked();
	std::string error;
	UAM_ASSERT(!fixture.Start(&error));
	UAM_ASSERT(error.find("The chat changed") != std::string::npos);
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr && !fixture.Session().running);
#endif
}

UAM_TEST(RemoteOpenCodePublicPromptKeepsSelectedModelAcrossColdVersionWait)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	fixture.app.settings.provider_chat_defaults["opencode-cli"].feature_preference = "provider";
	fixture.app.chats.front().model_id = "private/selected-model";
	fixture.Session().goal_turn_model_id = "private/previous-model";
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Private authored input", &error));
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr && !fixture.Session().running);
	UAM_ASSERT_EQ(fixture.Session().goal_turn_model_id, std::string("private/selected-model"));
	UAM_ASSERT(fixture.Session().prompt_request_id == 0);
	const std::string queued = fixture.Session().queued_prompt;
	const std::vector<Message> messages = fixture.app.chats.front().messages;
	fixture.Checked();
	UAM_ASSERT(fixture.Start(&error));
	UAM_ASSERT(fixture.Session().running && fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT_EQ(fixture.Session().queued_prompt, queued);
	UAM_ASSERT(fixture.app.chats.front().messages == messages);
	UAM_ASSERT(fixture.Session().prompt_request_id == 0);
#endif
}

UAM_TEST(RemoteOpenCodePublicPromptNormalizesModelOptionsBeforeColdVersionWait)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	fixture.app.settings.provider_chat_defaults["opencode-cli"].feature_preference = "provider";
	fixture.app.chats.front().model_id = "private/selected-model";
	fixture.app.chats.front().reasoning_effort = "unsupported-effort";
	fixture.app.chats.front().service_tier = "unsupported-tier";
	uam::AcpModelState model;
	model.id = fixture.app.chats.front().model_id;
	model.supported_reasoning_efforts = {"medium"};
	model.default_reasoning_effort = "medium";
	fixture.Session().available_models = {model};
	std::string error;
	UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Private authored input", &error));
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr && !fixture.Session().running);
	UAM_ASSERT_EQ(fixture.app.chats.front().reasoning_effort, std::string("medium"));
	UAM_ASSERT(fixture.app.chats.front().service_tier.empty());
	fixture.Checked();
	UAM_ASSERT(fixture.Start(&error));
	UAM_ASSERT(fixture.Session().running && fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT(fixture.Session().prompt_request_id == 0);
#endif
}

UAM_TEST(RemoteOpenCodePublicLaunchFailureRestoresSelectedModelOptions)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	fixture.app.settings.provider_chat_defaults["opencode-cli"].feature_preference = "provider";
	fixture.app.settings.execution_hosts.back().runner_protocol_version = 0;
	ChatSession& chat = fixture.app.chats.front();
	chat.model_id = "private/selected-model";
	chat.reasoning_effort = "original-effort";
	chat.service_tier = "original-tier";
	chat.service_tier_explicit = false;
	fixture.Session().goal_turn_model_id = "private/previous-model";
	uam::AcpModelState model;
	model.id = chat.model_id;
	model.supported_reasoning_efforts = {"medium"};
	model.default_reasoning_effort = "medium";
	fixture.Session().available_models = {model};
	std::string error;
	UAM_ASSERT(!uam::SendAcpPrompt(fixture.app, chat.id, "Private authored input", &error));
	UAM_ASSERT_EQ(error, std::string("The selected remote runner is not ready; recheck it in Settings."));
	UAM_ASSERT_EQ(fixture.Session().last_error, error);
	UAM_ASSERT_EQ(fixture.Session().lifecycle_state, std::string(uam::acp_detail::kAcpLifecycleError));
	UAM_ASSERT_EQ(fixture.Session().goal_turn_model_id, std::string("private/previous-model"));
	UAM_ASSERT_EQ(chat.reasoning_effort, std::string("original-effort"));
	UAM_ASSERT_EQ(chat.service_tier, std::string("original-tier"));
	UAM_ASSERT(!chat.service_tier_explicit);
	UAM_ASSERT(!fixture.Session().running && fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT(chat.messages.empty() && fixture.Session().prompt_request_id == 0);
#endif
}

UAM_TEST(RemoteOpenCodeFailedVersionCheckHoldsRawQueueUntilExplicitRetry)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	uam::AcpQueuedUserPromptState raw;
	raw.id = "private-version-input"; raw.revision = 7; raw.text = "Private raw input";
	raw.markdown_store_prompt_blocks = {"EXACT_CAPTURED_PRIVATE_SKILL"};
	fixture.Session().queued_user_prompts = {raw};
	fixture.app.chats.front().acp_queued_prompts = {raw};
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr);
	fixture.Checked("");
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", fixture.host.id)].check_error = "Private version transport failed";
	std::string error;
	UAM_ASSERT(!fixture.Start(&error));
	UAM_ASSERT(error.find("Private version transport failed") != std::string::npos);
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT(fixture.Session().queue_held && fixture.app.chats.front().acp_queue_held);
	UAM_ASSERT(!fixture.Session().reconnect_pending && !fixture.Session().running);
	uam::PollAllAcpSessions(fixture.app);
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr && !fixture.Session().running);
	UAM_ASSERT(fixture.Session().queued_user_prompts.front() == raw);
	UAM_ASSERT(fixture.app.chats.front().acp_queued_prompts.front() == raw);
	UAM_ASSERT(fixture.app.pending_chat_save_at_by_chat_id.contains(fixture.app.chats.front().id));
	UAM_ASSERT(fixture.Start()); // A new explicit attempt may refresh the failed check, but sends nothing.
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr && !fixture.Session().running);
	fixture.Checked();
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", fixture.host.id)].check_error.clear();
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().running && fixture.Session().queue_held);
	UAM_ASSERT(fixture.Session().prompt_request_id == 0);
	UAM_ASSERT(fixture.Session().queued_user_prompts.front() == raw);
#endif
}

UAM_TEST(LocalFailedVersionCheckStillLaunchesAfterItsOwnRetry)
{
#if defined(__APPLE__)
	for (const std::string provider : {"opencode-cli", "gemini-cli"})
	{
		RemoteOpenCodeVersionLaunchFixture fixture(provider);
		const fs::path stand_in = fixture.temp.root / (provider == "gemini-cli" ? "gemini" : "opencode");
		UAM_ASSERT(uam::io::WriteTextFile(stand_in, "#!/bin/sh\ncat >/dev/null\n"));
		fs::permissions(stand_in, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
		ChatSession& chat = fixture.app.chats.front();
		chat.execution_host_id = "local"; chat.reasoning_effort = provider == "gemini-cli" ? "high" : "";
		chat.model_id = provider == "gemini-cli" ? "gemini-3.1-pro-preview" : "";
		uam::CliProviderVersionState& version = fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider, "local")];
		version.checked = true; version.check_error = "Could not check this CLI's version."; version.execution_host = uam::execution_hosts::LocalHost();
		UAM_ASSERT(fixture.Start());
		UAM_ASSERT(fixture.Session().pending_local_launch != nullptr);
		UAM_ASSERT(!version.checked); // The launch's own retry of the failed check.
		version.checked = true;
		std::string error;
		UAM_ASSERT(fixture.Start(&error));
		UAM_ASSERT(error.empty());
		UAM_ASSERT(fixture.Session().last_error.find("Could not prepare") == std::string::npos);
	}
#endif
}

UAM_TEST(OpenCodeBelowPermissionMinimumStopsAfterAFailedVersionCheck)
{
#if defined(__APPLE__)
	for (const bool queued : {false, true})
	{
		RemoteOpenCodeVersionLaunchFixture fixture;
		ChatSession& chat = fixture.app.chats.front();
		chat.execution_host_id = "local";
		fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", "local")].check_error = "Could not check OpenCode version.";
		uam::AcpSessionState& session = fixture.Session();
		session.process_execution_host_id = "local"; session.running = true; session.initialized = true; session.agent_version = "1.10.0";
		if (queued) session.queued_user_prompts.push_back({.text = "Queued during startup", .id = "queued"});
		UAM_ASSERT(!uam::acp_detail::SendSessionSetupIfReady(fixture.app, session, chat));
		UAM_ASSERT(!session.running); // Stopped, so polling does not repeat the rejected setup.
		UAM_ASSERT(!session.reconnect_pending);
		UAM_ASSERT_EQ(session.queue_held, queued); // With no queue there is nothing to hold, and Retry stays available.
		UAM_ASSERT(session.last_error.find("1.15.13") != std::string::npos);
		UAM_ASSERT(session.session_setup_request_id == 0 && !session.session_ready);
	}
#endif
}

UAM_TEST(OpenCodeRejectedSetupKeepsItsReasonThroughPolling)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture;
	const fs::path stand_in = fixture.temp.root / "opencode";
	UAM_ASSERT(uam::io::WriteTextFile(stand_in, "#!/bin/sh\nread line\nprintf '%s\\n' '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1,\"agentInfo\":{\"name\":\"OpenCode\",\"version\":\"1.10.0\"},\"agentCapabilities\":{}}}'\ncat >/dev/null\n"));
	fs::permissions(stand_in, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
	fixture.app.chats.front().execution_host_id = "local";
	uam::CliProviderVersionState& version = fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", "local")];
	version.checked = true; version.check_error = "Could not check OpenCode version."; version.execution_host = uam::execution_hosts::LocalHost();
	UAM_ASSERT(fixture.Start());
	version.checked = true;
	UAM_ASSERT(fixture.Start());
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (fixture.Session().running && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::PollAllAcpSessions(fixture.app);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(!fixture.Session().running);
	UAM_ASSERT(fixture.Session().last_error.find("1.15.13") != std::string::npos);
#endif
}

UAM_TEST(GeminiNamedThinkingUsesDefaultWhenTheVersionIsUnknown)
{
	TempDir temp("uam-gemini-thinking-unknown-version");
	AppSettings settings;
	settings.central_provider_configuration.enabled = false;
	ChatSession chat; chat.provider_id = "gemini-cli"; chat.model_id = "gemini-3.1-pro-preview"; chat.reasoning_effort = "high";
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, ""));
	UAM_ASSERT(error.empty());
	UAM_ASSERT(!bundle.manifest.contains("geminiThinking"));
	UAM_ASSERT_EQ(chat.reasoning_effort, std::string("high"));
}

UAM_TEST(RemoteOpenCodeWarmAndRecoveryLaunchesDoNotProbeOrReconfigure)
{
#if defined(__APPLE__)
	for (const bool recovery : {false, true})
	{
		RemoteOpenCodeVersionLaunchFixture fixture;
		fixture.Checked("2.1.2"); // A later installation change cannot revoke an already-owned process.
		fixture.Session().running = !recovery;
		fixture.Session().recovering_remote_process = recovery;
		UAM_ASSERT(fixture.Start());
		UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
		UAM_ASSERT(fixture.app.runtime_cli_version_check_queue.empty());
		UAM_ASSERT(fixture.Session().provider_configuration_directory.empty());
		if (!recovery) fixture.Session().running = false; // No OS process belongs to the warm-state fixture.
	}
#endif
}

UAM_TEST(RemoteOpenCodeProgressiveMcpChangePreservesWarmAndRecoveryProcesses)
{
#if defined(__APPLE__)
	for (const bool recovery : {false, true})
	{
		RemoteOpenCodeVersionLaunchFixture fixture;
		fixture.Checked();
		uam::ProviderConfigurationBundle captured;
		std::string error;
		UAM_ASSERT(uam::PrepareProviderConfiguration(fixture.app.data_root, fixture.app.settings,
		    fixture.app.chats.front(), fixture.host, fixture.temp.root, captured, error, nullptr, "1.17.20"));
		UAM_ASSERT(captured.manifest.value("openCodeCodeMode", false));
		UAM_ASSERT(!captured.local_directory.empty());
		const std::string captured_manifest = ReadFile(captured.local_directory / "owner.json");
		fixture.Session().provider_configuration_directory = captured.local_directory;
		fixture.app.settings.central_provider_configuration.mcp_overrides.push_back({"opencode-cli", fixture.host.id, "opencode-progressive-mcp", false, true});
		fixture.Session().running = !recovery;
		fixture.Session().recovering_remote_process = recovery;
		UAM_ASSERT(fixture.Start());
		UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
		UAM_ASSERT(fixture.app.runtime_cli_version_check_queue.empty());
		UAM_ASSERT_EQ(fixture.Session().provider_configuration_directory, captured.local_directory);
		UAM_ASSERT_EQ(ReadFile(captured.local_directory / "owner.json"), captured_manifest);
		if (!recovery) fixture.Session().running = false;
	}
#endif
}

UAM_TEST(OpenCodeProgressiveMcpChoiceIsHostScopedAndKeepsVersionAdmission)
{
	TempDir temp("uam-progressive-mcp-choice");
	AppSettings settings;
	settings.central_provider_configuration.mcp_overrides.push_back({"opencode-cli", "local", "opencode-progressive-mcp", false, true});
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	ExecutionHost host;
	std::string error;
	for (const std::string host_id : {"local", "ssh-fixture"})
	{
		host.id = chat.execution_host_id = host_id;
		host.transport = host_id == "local" ? "local" : "ssh";
		for (const std::string version : {"", "1.17.20", "1.18.35", "1.19.4", "2.1.2"})
		{
			uam::ProviderConfigurationBundle bundle;
			UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root, settings, chat, host, temp.root, bundle, error, nullptr, version));
			const bool discovery = host_id != "local" && (version == "1.17.20" || version == "1.18.35");
			UAM_ASSERT_EQ(!bundle.local_directory.empty(), discovery);
			if (discovery) UAM_ASSERT(bundle.manifest.value("openCodeCodeMode", false));
		}
	}
	settings.central_provider_configuration.mcp_overrides.front().enabled = true;
	host = ExecutionHost{};
	chat.execution_host_id = "local";
	uam::ProviderConfigurationBundle enabled;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root, settings, chat, host, temp.root, enabled, error, nullptr, "1.18.35"));
	UAM_ASSERT(enabled.manifest.value("openCodeCodeMode", false));
	settings.central_provider_configuration.mcp_overrides.front().enabled = false;
	settings.central_provider_configuration.enabled = true;
	uam::ProviderConfigurationBundle disabled;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root, settings, chat, host, temp.root, disabled, error, nullptr, "1.18.35"));
	UAM_ASSERT(!disabled.local_directory.empty());
	UAM_ASSERT(!disabled.manifest.contains("openCodeCodeMode"));
	UAM_ASSERT(disabled.files.contains("AGENTS.md"));
	// Disabling UAM's automatic opt-in does not override an explicit native environment choice.
	std::vector<std::string> argv{"opencode", "acp"};
	uam::provider_setup::Environment environment{{"OPENCODE_EXPERIMENTAL_CODE_MODE", "true"}};
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, disabled.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_EXPERIMENTAL_CODE_MODE"), std::string("true"));
}

UAM_TEST(OpenCodeDiscoveryUsesOnlyCheckedVersionsOnTheSelectedHost)
{
	uam::AppState app;
	ExecutionHost local;
	ExecutionHost remote;
	remote.id = "ssh-fixture";
	remote.transport = "ssh";
	remote.ssh_alias = "fixture";
	uam::CliProviderVersionState& state = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("opencode-cli", remote.id)];
	state.execution_host = remote;
	state.installed_version = "1.17.20";
	UAM_ASSERT(uam::CheckedProviderConfigurationVersion(app, "opencode-cli", remote).empty());
	state.checked = true;
	UAM_ASSERT(uam::CheckedProviderConfigurationVersion(app, "opencode-cli", remote).empty());
	state.supported = true;
	UAM_ASSERT_EQ(uam::CheckedProviderConfigurationVersion(app, "opencode-cli", remote), std::string("1.17.20"));
	UAM_ASSERT(uam::CheckedProviderConfigurationVersion(app, "opencode-cli", local).empty());
	UAM_ASSERT(uam::CheckedProviderConfigurationVersion(app, "codex-cli", remote).empty());
	remote.ssh_alias = "different-target";
	UAM_ASSERT(uam::CheckedProviderConfigurationVersion(app, "opencode-cli", remote).empty());
}

UAM_TEST(OpenCodeTerminalControlOnlySetupRetainsProgressiveMcpChoice)
{
	constexpr const char* flag = "OPENCODE_EXPERIMENTAL_CODE_MODE";
	ScopedEnvVar original(flag, "");
#if !defined(_WIN32)
	unsetenv(flag);
#endif
	for (const bool enabled : {false, true})
	{
		TempDir temp("uam-opencode-terminal-progressive");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.settings.central_provider_configuration.enabled = false;
		app.settings.central_provider_configuration.instructions = "Disabled shared resources must stay out";
		app.settings.central_provider_configuration.mcp_overrides.push_back({"opencode-cli", "local", "opencode-progressive-mcp", enabled, true});
		ChatSession chat;
		chat.id = "terminal-progressive"; chat.provider_id = "opencode-cli";
		chat.workspace_directory = temp.root.string(); chat.uam_control_enabled = true;
		app.chats.push_back(chat);
		const ExecutionHost host;
		auto& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(chat.provider_id, host.id)];
		version.execution_host = host; version.checked = version.supported = true; version.installed_version = "1.18.35";
		std::string channel, error;
		UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{"opencode"};
		uam::provider_setup::Environment environment{{"OPENCODE_CONFIG_CONTENT", "{}"}};
		UAM_ASSERT(!uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(error.empty());
		UAM_ASSERT(terminal.context_preparation != nullptr);
		app.cli_context_preparation_tasks.back().worker->join();
		UAM_ASSERT(uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, flag), enabled ? std::string("true") : std::string{});
		UAM_ASSERT(terminal.uam_control_session != nullptr);
		const auto directory = terminal.uam_control_session->provider_configuration_directory;
		UAM_ASSERT(!directory.empty());
		UAM_ASSERT(ReadFile(directory / "AGENTS.md").find("Disabled shared resources must stay out") == std::string::npos);
		UAM_ASSERT(!app.settings.central_provider_configuration.enabled);
		uam::UamControlService::Shutdown(app);
	}
}

namespace
{
	/// Drives asynchronous CLI View preparation to completion, joining each worker it starts.
	bool FinishCliViewPreparation(uam::AppState& app, uam::CliTerminalState& terminal, ChatSession& chat, const ExecutionHost& host,
	    std::vector<std::string>& argv, uam::provider_setup::Environment& environment, std::string& channel, std::string& error)
	{
		for (int pass = 0; pass < 4; ++pass)
		{
			if (uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error)) return true;
			if (!error.empty() || terminal.context_preparation == nullptr) return false;
			app.cli_context_preparation_tasks.back().worker->join();
		}
		return false;
	}

	void SaveCliViewReviewer(const fs::path& data_root)
	{
		uam::AgentDefinition reviewer;
		reviewer.id = "reviewer";
		reviewer.description = "Reviews release changes";
		reviewer.mode = "primary";
		reviewer.workspace_access = "write";
		reviewer.instructions = "Async role marker for the release reviewer.";
		std::string error;
		UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(data_root, reviewer, &error));
	}
}

UAM_TEST(AsyncCliViewCarriesCustomAgentThroughEveryPreparationRoute)
{
	TempDir temp("uam-async-cli-view-agent");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	SaveCliViewReviewer(app.data_root);
	const ExecutionHost host;
	const std::string marker = "Async role marker for the release reviewer.";

	// Unloaded messages: the agent-only context folder is registered through the history-preparation pass.
	{
		ChatSession chat;
		chat.id = "async-agent-claude";
		chat.provider_id = "claude-cli";
		chat.workspace_directory = temp.root.string();
		chat.uam_agent_id = "reviewer";
		chat.messages_loaded = true;
		UAM_ASSERT(ChatRepository::SaveChat(app.data_root, chat));
		chat.messages_loaded = false;
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{"claude"};
		uam::provider_setup::Environment environment;
		std::string channel, error;
		UAM_ASSERT(FinishCliViewPreparation(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT_EQ(chat.provider_handoff_cli_contexts.size(), std::size_t{1});
		const auto flag = std::ranges::find(argv, "--append-system-prompt-file");
		UAM_ASSERT(flag != argv.end() && std::next(flag) != argv.end());
		const std::string staged = ReadFile(uam::paths::PathFromUtf8(*std::next(flag)));
		UAM_ASSERT(staged.starts_with(uam::provider_setup::kAgentInstructionsIntro));
		UAM_ASSERT(staged.find(marker) != std::string::npos);
	}

	// Codex: the worker's developer instructions reach the launch argv, ahead of a positional "--".
	{
		ChatSession chat;
		chat.id = "async-agent-codex";
		chat.provider_id = "codex-cli";
		chat.workspace_directory = temp.root.string();
		chat.uam_agent_id = "reviewer";
		chat.messages_loaded = true;
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{"codex", "--", "start here"};
		uam::provider_setup::Environment environment;
		std::string channel, error;
		UAM_ASSERT(FinishCliViewPreparation(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT_EQ(argv.size(), std::size_t{5});
		UAM_ASSERT_EQ(argv[1], std::string("-c"));
		const std::string value = nlohmann::json::parse(argv[2].substr(std::string_view("developer_instructions=").size())).get<std::string>();
		UAM_ASSERT(value.starts_with(uam::provider_setup::kAgentInstructionsIntro));
		UAM_ASSERT(value.find(marker) != std::string::npos);
		UAM_ASSERT_EQ(argv[3], std::string("--"));
		UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
	}

	// UAM tools on and Central Setup off: the control-only setup installs the agent, so no second copy is staged.
	{
		ChatSession chat;
		chat.id = "async-agent-control";
		chat.provider_id = "claude-cli";
		chat.workspace_directory = temp.root.string();
		chat.uam_agent_id = "reviewer";
		chat.uam_control_enabled = true;
		chat.messages_loaded = true;
		app.chats.push_back(chat);
		std::string channel, error;
		UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
		UAM_ASSERT(uam::ProviderInteractiveAgentError(app, chat, host).empty());
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{"claude"};
		uam::provider_setup::Environment environment;
		UAM_ASSERT(FinishCliViewPreparation(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(chat.provider_handoff_cli_contexts.empty());
		UAM_ASSERT_EQ(std::ranges::count(argv, std::string("--append-system-prompt-file")), std::ptrdiff_t{1});
		const auto flag = std::ranges::find(argv, "--append-system-prompt-file");
		UAM_ASSERT(std::next(flag) != argv.end());
		const std::string installed = ReadFile(uam::paths::PathFromUtf8(*std::next(flag)));
		UAM_ASSERT(installed.find(marker) != std::string::npos);
		UAM_ASSERT_EQ(installed.find(marker), installed.rfind(marker));
		uam::UamControlService::Shutdown(app);
	}
}

UAM_TEST(OpenCodeTerminalProgressiveMcpChoiceDoesNotNeedOtherSetup)
{
	constexpr const char* flag = "OPENCODE_EXPERIMENTAL_CODE_MODE";
	ScopedEnvVar original(flag, "");
#if !defined(_WIN32)
	unsetenv(flag);
#endif
	for (const bool enabled : {false, true})
	{
		TempDir temp("uam-opencode-terminal-mcp-only");
		uam::AppState app; app.data_root = temp.root / "data";
		app.settings.central_provider_configuration.mcp_overrides.push_back({"opencode-cli", "local", "opencode-progressive-mcp", enabled, true});
		ChatSession chat; chat.id = "terminal-mcp-only"; chat.provider_id = "opencode-cli";
		chat.workspace_directory = temp.root.string(); chat.uam_control_enabled = false;
		const ExecutionHost host;
		auto& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(chat.provider_id, host.id)];
		version.execution_host = host; version.checked = version.supported = true; version.installed_version = "1.18.35";
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{"opencode"};
		uam::provider_setup::Environment environment{{"OPENCODE_CONFIG_CONTENT", "{}"}};
		std::string channel, error;
		const bool prepared = uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error);
		UAM_ASSERT(error.empty());
		UAM_ASSERT_EQ(prepared, !enabled);
		if (enabled)
		{
			UAM_ASSERT(terminal.context_preparation != nullptr);
			app.cli_context_preparation_tasks.back().worker->join();
			UAM_ASSERT(uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
			UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, flag), std::string("true"));
		}
		else UAM_ASSERT(terminal.context_preparation == nullptr);
	}
}

UAM_TEST(OpenCodeDiscoverySupportsInheritedMcpWithoutChangingOtherProviderBundles)
{
	TempDir temp("uam-discovery-versions");
	AppSettings settings;
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	ExecutionHost host;
	for (const std::string version : {"", "1.17.19", "1.17.20", "1.18.35", "1.18.36", "unknown"})
	{
		uam::ProviderConfigurationBundle bundle;
		std::string error;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, nullptr, version));
		const bool verified = version == "1.17.20" || version == "1.18.35";
		UAM_ASSERT_EQ(!bundle.local_directory.empty(), verified);
		if (!verified) continue;
		UAM_ASSERT_EQ(bundle.manifest["format"], nlohmann::json(1));
		UAM_ASSERT(bundle.manifest.value("openCodeCodeMode", false));
		UAM_ASSERT(bundle.manifest.value("mcpOnly", false));
		UAM_ASSERT(bundle.manifest["mcpServers"].empty());
		UAM_ASSERT(bundle.files.empty());
	}
	settings.central_provider_configuration.enabled = true;
	for (const std::string provider : {"codex-cli", "claude-cli", "gemini-cli", "copilot-cli", "antigravity-cli"})
	{
		chat.provider_id = provider;
		uam::ProviderConfigurationBundle bundle;
		std::string error;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, nullptr, "1.17.20"));
		UAM_ASSERT(!bundle.manifest.contains("openCodeCodeMode"));
	}
}

UAM_TEST(OpenCodeDiscoveryManifestRequiresBooleanHintAndRetainsFormatOne)
{
	nlohmann::json manifest = {{"format", 1}, {"files", nlohmann::json::object()}};
	std::string error;
	for (const nlohmann::json hint : {nlohmann::json(true), nlohmann::json(false)})
	{
		manifest["openCodeCodeMode"] = hint;
		UAM_ASSERT(uam::provider_setup::ValidateManifest(manifest, error));
	}
	for (const nlohmann::json hint : {nlohmann::json("true"), nlohmann::json(1), nlohmann::json(nullptr), nlohmann::json::object()})
	{
		manifest["openCodeCodeMode"] = hint;
		UAM_ASSERT(!uam::provider_setup::ValidateManifest(manifest, error));
	}
}

UAM_TEST(OpenCodeDiscoveryPreservesExecutingHostAndLaunchEnvironmentOverrides)
{
	TempDir temp("uam-discovery-environment");
	constexpr const char* flag = "OPENCODE_EXPERIMENTAL_CODE_MODE";
	ScopedEnvVar original(flag, "");
#if !defined(_WIN32)
	unsetenv(flag);
#endif
	AppSettings settings;
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, nullptr, "1.17.20"));
	std::vector<std::string> argv{"opencode", "acp"};
	uam::provider_setup::Environment environment;
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, flag), std::string("true"));
	UAM_ASSERT(std::getenv(flag) == nullptr);
	UAM_ASSERT_EQ(argv, std::vector<std::string>({"opencode", "acp"}));
	for (const std::string value : {"true", "false", ""})
	{
		environment = {{flag, value}, {"OPENCODE_PERMISSION", R"({"read":"deny"})"}};
		UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
		UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, flag), value);
		UAM_ASSERT_EQ(std::count_if(environment.begin(), environment.end(), [flag](const std::pair<std::string, std::string>& entry) { return entry.first == flag; }), 1);
		UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_PERMISSION"), std::string(R"({"read":"deny"})"));
		ScopedEnvVar inherited(flag, value);
		environment.clear();
		UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
#if defined(_WIN32)
		if (value.empty()) continue; // The CRT removes an empty assignment; explicit launch entries above still preserve it.
#endif
		UAM_ASSERT(std::ranges::none_of(environment, [flag](const std::pair<std::string, std::string>& entry) { return entry.first == flag; }));
	}
#if defined(_WIN32)
	environment = {{"opencode_experimental_code_mode", "false"}};
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT_EQ(environment.front().second, std::string("false"));
	UAM_ASSERT(std::ranges::none_of(environment, [flag](const std::pair<std::string, std::string>& entry) { return entry.first == flag; }));
#endif
	argv = {"claude"};
	environment.clear();
	UAM_ASSERT(uam::provider_setup::Apply("claude-cli", bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT(std::ranges::none_of(environment, [flag](const std::pair<std::string, std::string>& entry) { return entry.first == flag; }));
}

UAM_TEST(OpenCodeDiscoveryRunnerPropagatesOnlyTheChildDefault)
{
	TempDir temp("uam-discovery-runner");
	constexpr const char* flag = "OPENCODE_EXPERIMENTAL_CODE_MODE";
	ScopedEnvVar original(flag, "");
#if !defined(_WIN32)
	unsetenv(flag);
#endif
	AppSettings settings;
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, nullptr, "1.17.20"));
	const fs::path target = temp.root / ".UAM/provider-setup" / bundle.local_directory.filename();
	std::vector<std::string> missing;
	UAM_ASSERT(uam::provider_setup::Prepare(target, bundle.manifest, missing, error));
#if defined(_WIN32)
	const std::vector<std::string> argv{"cmd.exe", "/D", "/C", "echo %OPENCODE_EXPERIMENTAL_CODE_MODE%"};
#else
	const std::vector<std::string> argv{"/bin/sh", "-c", "printf %s \"$OPENCODE_EXPERIMENTAL_CODE_MODE\""};
#endif
	uam::remote::RunnerState runner;
	const nlohmann::json started = runner.HandleProcessRequest({{"id", "start"}, {"type", "process.start"}, {"sessionId", "discovery-fixture"},
	    {"controlToken", "private-token"}, {"cwd", uam::paths::Utf8PathString(temp.root)}, {"argv", argv},
	    {"configurationProvider", chat.provider_id}, {"configurationDirectory", uam::paths::Utf8PathString(target)}});
	UAM_ASSERT(started.value("ok", false));
	std::string output;
	bool exited = false;
	for (int attempt = 0; attempt < 200; ++attempt)
	{
		const nlohmann::json polled = runner.HandleProcessRequest({{"id", "poll"}, {"type", "process.poll"}, {"sessionId", "discovery-fixture"}, {"controlToken", "private-token"}});
		UAM_ASSERT(polled.value("ok", false));
		std::string chunk;
		UAM_ASSERT(uam::base64::Decode(polled["result"].value("stdoutBase64", ""), chunk));
		output += chunk;
		if (!polled["result"].value("running", true)) { exited = true; break; }
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(exited);
	UAM_ASSERT_EQ(uam::strings::Trim(output), std::string("true"));
	UAM_ASSERT(std::getenv(flag) == nullptr);
	UAM_ASSERT(runner.HandleProcessRequest({{"id", "remove"}, {"type", "process.remove"}, {"sessionId", "discovery-fixture"}, {"controlToken", "private-token"}}).value("ok", false));
}

UAM_TEST(CentralMemoryDetailsRemainReadableThroughTheOwnedIndex)
{
	TempDir temp("uam-central-memory-details");
	const fs::path data = temp.root / "data";
	const fs::path memory = MemoryService::GlobalMemoryRoot(data) / uam::memory::kLessonsAi;
	fs::create_directories(memory);
	const std::string detail = "# Example\nA short lesson.\n\n## Evidence\nDetailed source retained only in the owned file.\n";
	UAM_ASSERT(uam::io::WriteTextFile(memory / "example.md", detail));
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	chat.workspace_directory = uam::paths::Utf8PathString(temp.root);
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(data, settings, chat, host, temp.root, bundle, error));
	UAM_ASSERT_EQ(bundle.files.at("memory/global/Lessons/AI_Lessons/example.md"), detail);
	UAM_ASSERT(bundle.files.at("memory/index.md").find("global/Lessons/AI_Lessons/example.md") != std::string::npos);
	UAM_ASSERT(bundle.files.at("AGENTS.md").find("__UAM_RESOURCE_ROOT__/memory/index.md") != std::string::npos);
	UAM_ASSERT(bundle.files.at("AGENTS.md").find("Detailed source retained") == std::string::npos);
	std::vector<std::string> argv{"opencode", "acp"};
	uam::provider_setup::Environment environment;
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
	const nlohmann::json config = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
	const fs::path instructions = uam::paths::PathFromUtf8(config["instructions"][0].get<std::string>());
	// __UAM_RESOURCE_ROOT__ is replaced textually, so the suffix keeps the instruction's '/' on every host.
	UAM_ASSERT(ReadFile(instructions).find(uam::paths::Utf8PathString(bundle.local_directory) + "/memory/index.md") != std::string::npos);
	UAM_ASSERT_EQ(ReadFile(bundle.local_directory / "memory/global/Lessons/AI_Lessons/example.md"), detail);
	UAM_ASSERT_EQ(ReadFile(memory / "example.md"), detail);
}

UAM_TEST(DeletedMemoryLeavesEveryInstalledSetupCopy)
{
	TempDir temp("uam-central-memory-delete");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.central_provider_configuration.enabled = true;
	for (const std::string name : {"first", "second"})
	{
		ChatFolder folder;
		folder.id = folder.title = name;
		folder.directory = uam::paths::Utf8PathString(temp.root / name);
		fs::create_directories(folder.directory);
		app.folders.push_back(folder);
	}
	std::string error;
	const auto prepare = [&](const std::string& workspace)
	{
		ChatSession chat;
		chat.provider_id = "opencode-cli";
		chat.workspace_directory = uam::paths::Utf8PathString(temp.root / workspace);
		uam::ProviderConfigurationBundle bundle;
		UAM_ASSERT(uam::PrepareProviderConfiguration(app.data_root, app.settings, chat, ExecutionHost{}, temp.root / workspace, bundle, error));
		return bundle.local_directory;
	};
	const auto save = [&](const std::string& scope_type, const std::string& folder, const std::string& title)
	{
		MemoryLibraryService::Scope scope;
		MemoryLibraryService::Entry entry;
		UAM_ASSERT(MemoryLibraryService::ResolveScope(app, scope_type, folder, scope, &error));
		UAM_ASSERT(MemoryLibraryService::CreateEntry(scope, {"Lessons/User_Lessons", title, "Body of " + title, "", "", "high", ""}, &entry, &error));
		return entry.id;
	};
	const std::string shared = save("global", "", "Shared lesson");
	const std::string local = save("folder", "first", "Local lesson");
	UAM_ASSERT_EQ(save("folder", "second", "Local lesson"), local);
	const fs::path oldest = prepare("first");
	const std::string kept = save("global", "", "Kept lesson");
	const fs::path newest = prepare("first");
	const fs::path other = prepare("second");
	UAM_ASSERT(oldest != newest && newest != other);

	MemoryLibraryService::Scope global;
	UAM_ASSERT(MemoryLibraryService::ResolveScope(app, "global", "", global, &error));
	const fs::path shared_file = global.root_path / uam::paths::PathFromUtf8(shared);
	const std::string shared_text = ReadFile(shared_file);
	UAM_ASSERT(MemoryLibraryService::DeleteEntry(global, shared, &error));
	for (const fs::path& copy : {oldest, newest, other})
	{
		UAM_ASSERT(!fs::exists(copy / "memory/global" / shared));
		UAM_ASSERT(ReadFile(copy / "memory/index.md").find(shared) == std::string::npos);
		UAM_ASSERT(ReadFile(copy / "memory/index.md").find("workspace/" + local) != std::string::npos);
	}
	UAM_ASSERT(fs::exists(newest / "memory/global" / kept));

	// The same file name in another workspace is another memory. "All memory" deletes through its own ids.
	MemoryLibraryService::Scope all;
	UAM_ASSERT(MemoryLibraryService::ResolveScope(app, "all", "", all, &error));
	std::string all_id;
	for (const MemoryLibraryService::Entry& entry : MemoryLibraryService::ListEntries(all, &error))
		if (entry.folder_id == "first") all_id = entry.id;
	UAM_ASSERT(MemoryLibraryService::DeleteEntry(all, all_id, &error));
	UAM_ASSERT(!fs::exists(oldest / "memory/workspace" / local));
	UAM_ASSERT(!fs::exists(newest / "memory/workspace" / local));
	UAM_ASSERT(fs::exists(other / "memory/workspace" / local));

	// Saving the same memories again returns to the same copy with its complete index.
	UAM_ASSERT_EQ(save("global", "", "Shared lesson"), shared);
	UAM_ASSERT(uam::io::WriteTextFile(shared_file, shared_text)); // Its "Last observed" time can be a second later.
	const fs::path again = prepare("second");
	UAM_ASSERT_EQ(again, other);
	UAM_ASSERT(fs::exists(again / "memory/global" / shared));
	UAM_ASSERT(ReadFile(again / "memory/index.md").find(shared) != std::string::npos);
}

UAM_TEST(UnusedSetupCopiesAreRemovedAfterTheirAgeAndUsedOnesStay)
{
	TempDir temp("uam-setup-copy-cleanup");
	const fs::path root = temp.root / "data" / "runtime" / "provider-setup";
	const fs::file_time_type now = fs::file_time_type::clock::now();
	const auto install = [&](const std::string& name, std::chrono::hours age)
	{
		fs::create_directories(root / name / "memory");
		UAM_ASSERT(uam::io::WriteTextFile(root / name / "owner.json", "{}"));
		UAM_ASSERT(uam::io::WriteTextFile(root / name / "memory" / "index.md", "index"));
		fs::last_write_time(root / name / "owner.json", now - age);
		return root / name;
	};
	const fs::path unused = install("0000000000000001", std::chrono::hours(25));
	const fs::path running = install("0000000000000002", std::chrono::hours(500));
	const fs::path recent = install("0000000000000003", std::chrono::hours(23));
	const fs::path interrupted = install(".removing-0000000000000004", std::chrono::hours(0));
	const fs::path foreign = install("my own folder", std::chrono::hours(500));
#if !defined(_WIN32)
	fs::create_directories(temp.root / "outside");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "outside" / "owner.json", "{}"));
	fs::last_write_time(temp.root / "outside" / "owner.json", now - std::chrono::hours(500));
	fs::create_directory_symlink(temp.root / "outside", root / "0000000000000005");
#endif
	{
		// A launch being prepared postpones the removal instead of making other launches wait for it.
		const std::shared_lock<std::shared_mutex> launching(uam::provider_setup_copies::Mutex());
		const std::size_t removed = std::async(std::launch::async, [&]() { return uam::provider_setup_copies::RemoveUnused(temp.root / "data", {"0000000000000002"}, std::chrono::hours(24), {}, now); }).get();
		UAM_ASSERT_EQ(removed, std::size_t(1));
		UAM_ASSERT(fs::exists(unused) && !fs::exists(interrupted));
	}
	UAM_ASSERT_EQ(uam::provider_setup_copies::RemoveUnused(temp.root / "data", {"0000000000000002"}, std::chrono::hours(24), {}, now), std::size_t(1));
	UAM_ASSERT(!fs::exists(unused) && !fs::exists(interrupted));
	UAM_ASSERT(fs::exists(running / "memory/index.md") && fs::exists(recent / "memory/index.md") && fs::exists(foreign / "memory/index.md"));
#if !defined(_WIN32)
	UAM_ASSERT(fs::is_symlink(root / "0000000000000005") && fs::exists(temp.root / "outside" / "owner.json"));
#endif

	// Starting a chat with an old copy again counts as use, so it stays.
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	chat.workspace_directory = uam::paths::Utf8PathString(temp.root);
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, ExecutionHost{}, temp.root, bundle, error));
	fs::last_write_time(bundle.local_directory / "owner.json", now - std::chrono::hours(500));
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, ExecutionHost{}, temp.root, bundle, error));
	(void)uam::provider_setup_copies::RemoveUnused(temp.root / "data", {}, std::chrono::hours(24), {}, now);
	UAM_ASSERT(fs::exists(bundle.local_directory / "owner.json"));
}

UAM_TEST(CentralMemoryDetailFailureKeepsTheOriginalLaunchAndNoBrokenIndex)
{
	TempDir temp("uam-central-memory-fallback");
	const fs::path data = temp.root / "data";
	const fs::path memory = MemoryService::GlobalMemoryRoot(data) / uam::memory::kLessonsAi;
	fs::create_directories(memory);
	UAM_ASSERT(uam::io::WriteTextFile(memory / "large.md", std::string(uam::provider_setup::kMaxFileBytes + 1, 'x')));
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	ChatSession chat;
	chat.workspace_directory = uam::paths::Utf8PathString(temp.root);
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(data, settings, chat, host, temp.root, bundle, error));
	UAM_ASSERT(!bundle.files.contains("memory/index.md"));
	UAM_ASSERT(bundle.files.at("AGENTS.md").find("Memory details:") == std::string::npos);
	UAM_ASSERT(error.empty());
}

UAM_TEST(CentralMemoryManifestOverflowKeepsTheOriginalLaunch)
{
	TempDir temp("uam-central-memory-manifest-fallback");
	const fs::path data = temp.root / "data";
	const fs::path memory = MemoryService::GlobalMemoryRoot(data) / uam::memory::kLessonsAi;
	fs::create_directories(memory);
	for (int index = 0; index < 1900; ++index)
		UAM_ASSERT(uam::io::WriteTextFile(memory / (std::to_string(index) + "-" + std::string(215, 'x') + ".md"), "A bounded fact."));
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	ChatSession chat;
	chat.workspace_directory = uam::paths::Utf8PathString(temp.root);
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(data, settings, chat, host, temp.root, bundle, error));
	UAM_ASSERT(!bundle.files.contains("memory/index.md"));
	UAM_ASSERT(bundle.files.at("AGENTS.md").find("Memory details:") == std::string::npos);
	UAM_ASSERT(uam::provider_setup::ValidateManifest(bundle.manifest, error));
	UAM_ASSERT(bundle.manifest.dump().size() < 512 * 1024);
	UAM_ASSERT_EQ(ReadFile(memory / ("0-" + std::string(215, 'x') + ".md")), std::string("A bounded fact."));
}

UAM_TEST(CentralConfigurationPersistsAndRejectsMalformedPaths)
{
	TempDir temp("uam-central-settings");
	AppSettings settings;
	settings.central_provider_configuration = {true, "Shared instructions", {(temp.root / "AGENTS.md").string()}, {(temp.root / "skills").string()}, "plan", true};
	const fs::path path = temp.root / "settings.txt";
	UAM_ASSERT(SettingsStore::Save(path, settings));
	AppSettings loaded;
	UAM_ASSERT(SettingsStore::Load(path, loaded).loaded);
	UAM_ASSERT_EQ(uam::central_configuration::Serialize(loaded.central_provider_configuration), uam::central_configuration::Serialize(settings.central_provider_configuration));
	std::string error;
	const nlohmann::json malformed = {{"instructionFiles", nlohmann::json::array({"relative.md"})}};
	UAM_ASSERT(!uam::central_configuration::Parse(malformed, loaded.central_provider_configuration, error));
	UAM_ASSERT_EQ(loaded.central_provider_configuration.instructions, std::string("Shared instructions"));
}

UAM_TEST(CentralResourcesPreserveFullSkillAssetsAndDetectTampering)
{
	TempDir temp("uam-central-assets");
	fs::create_directories(temp.root / "skills" / "example" / "references");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "skills/example/SKILL.md", "Read references/data.bin"));
	const std::string binary("a\0b", 3);
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "skills/example/references/data.bin", binary));
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.skill_directories = {(temp.root / "skills").string()};
	ChatSession chat;
	chat.id = "chat";
	chat.uam_agent_id = "build";
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	if (!uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error)) throw std::runtime_error(error);
	UAM_ASSERT_EQ(ReadFile(bundle.local_directory / "skills/example/references/data.bin"), binary);
	std::vector<std::string> missing;
	UAM_ASSERT(uam::provider_setup::Prepare(bundle.local_directory, bundle.manifest, missing, error));
	UAM_ASSERT(missing.empty());
	UAM_ASSERT(uam::io::WriteTextFile(bundle.local_directory / "skills/example/SKILL.md", "changed"));
	UAM_ASSERT(!uam::provider_setup::Prepare(bundle.local_directory, bundle.manifest, missing, error));
	UAM_ASSERT(error.find("differs") != std::string::npos);
	UAM_ASSERT(!uam::provider_setup::SafeRelativePath("../outside"));
	UAM_ASSERT(!uam::provider_setup::SafeRelativePath("C:\\outside"));
}

namespace
{
	/// One refusal must name the resource, the path the user knows and exactly one cause.
	void CheckProblem(const std::string& error, std::string_view resource, const fs::path& path, std::string_view cause)
	{
		if (!error.starts_with(resource) || error.find(uam::paths::Utf8PathString(path)) == std::string::npos || error.find(cause) == std::string::npos)
			throw std::runtime_error("expected \"" + std::string(resource) + "\" and \"" + std::string(cause) + "\" for " + uam::paths::Utf8PathString(path) + ", got: " + error);
		std::size_t causes = 0;
		for (const std::string_view known : {" is missing", " does not exist or is not connected", " is a file, not a folder", " is a symbolic link", " is a folder, not a file",
		         " is larger than 2 MiB", " no permission to read ", " could not be reached", " could not be read", " is not an ordinary file"})
			if (error.find(known) != std::string::npos) ++causes;
		UAM_ASSERT_EQ(causes, std::size_t{1});
		// Something to do follows the path.
		UAM_ASSERT(error.find(". ", error.find(cause)) != std::string::npos && error.ends_with("."));
	}

	struct FileFault
	{
		fs::path path;
		std::string cause;
	};

	/// Each way a file the user named can be unusable, with the words that must describe it.
	std::vector<FileFault> FileFaults(const fs::path& root)
	{
		std::vector<FileFault> faults;
		faults.push_back({root / "missing" / "Agent.md", " is missing"});
		fs::create_directories(root / "missing");
		faults.push_back({root / "absent folder" / "nested" / "Agent.md", "the folder " + uam::paths::Utf8PathString(root / "absent folder") + " does not exist or is not connected"});
		UAM_ASSERT(uam::io::WriteTextFile(root / "plain", "a file"));
		faults.push_back({root / "plain" / "Agent.md", uam::paths::Utf8PathString(root / "plain") + " is a file, not a folder"});
		fs::create_directories(root / "folder" / "Agent.md");
		faults.push_back({root / "folder" / "Agent.md", " is a folder, not a file"});
		UAM_ASSERT(uam::io::WriteTextFile(root / "large" / "Agent.md", std::string(uam::provider_setup::kMaxFileBytes + 1, 'x')));
		faults.push_back({root / "large" / "Agent.md", " is larger than 2 MiB"});
#if !defined(_WIN32)
		fs::create_directories(root / "linked");
		fs::create_symlink(root / "plain", root / "linked" / "Agent.md");
		faults.push_back({root / "linked" / "Agent.md", uam::paths::Utf8PathString(root / "linked" / "Agent.md") + " is a symbolic link"});
		if (::geteuid() != 0) // Root opens files without read permission.
		{
			UAM_ASSERT(uam::io::WriteTextFile(root / "private" / "Agent.md", "private"));
			fs::permissions(root / "private" / "Agent.md", fs::perms::none);
			faults.push_back({root / "private" / "Agent.md", " no permission to read it"});
		}
#endif
		return faults;
	}
}

UAM_TEST(UnusableSetupFilesNameTheirOwnCauseForEveryResourceType)
{
	TempDir temp("uam-setup-file-causes");
	const fs::path root = fs::canonical(temp.root);
	const std::vector<FileFault> faults = FileFaults(root);
	namespace setup = uam::provider_setup;
	std::string bytes;
	for (const FileFault& fault : faults)
	{
		for (const setup::ResourceUse* use : {&setup::kInstalledSetupFile, &setup::kSharedInstructionFile, &setup::kSharedSkillFile, &setup::kLibrarySkillFile, &setup::kHostInstructionFile,
		         &setup::kWorkspaceInstructions, &setup::kClaudePromptFile, &setup::kClaudeMcpFile, &setup::kGeminiSettingsFile, &setup::kMemoryFile})
		{
			std::string error;
			UAM_ASSERT(!setup::ReadFile(fault.path, bytes, error, {}, *use));
			CheckProblem(error, use->name, fault.path, fault.cause);
		}
		// Host and launch-option files may sit behind a linked folder; the refusal keeps the path the user configured.
		std::string error;
		UAM_ASSERT(!setup::ReadFileBehindLinkedParent(fault.path, bytes, error, setup::kHostInstructionFile));
		CheckProblem(error, "Host instruction file", fault.path, fault.cause);
	}
	std::string error;
	UAM_ASSERT(setup::ReadFile(root / "plain", bytes, error, {}, setup::kSharedInstructionFile));
	UAM_ASSERT_EQ(bytes, std::string("a file"));
	UAM_ASSERT(error.empty());
}

UAM_TEST(UnreadableSetupFileKeepsTheSystemReasonAsValidText)
{
	struct Localised : std::error_category
	{
		const char* name() const noexcept override { return "localised"; }
		std::string message(int) const override { return "Acc\xe8s refus\xe9"; }
	} category;
	TempDir temp("uam-setup-system-reason");
	const fs::path file = fs::canonical(temp.root) / "Agent.md";
	UAM_ASSERT(uam::io::WriteTextFile(file, "text"));
	const std::string error = uam::provider_setup::PathProblem(file, uam::provider_setup::kSharedInstructionFile, {}, false, std::error_code(1, category));
	CheckProblem(error, "Shared instruction file", file, " could not be read (Acc");
	UAM_ASSERT(!nlohmann::json(error).dump().empty()); // Throws when the text is not valid UTF-8.
}

UAM_TEST(UnusableSharedFilesStopEveryProviderWithTheirOwnCause)
{
	TempDir temp("uam-shared-file-causes");
	const fs::path root = fs::canonical(temp.root);
	const std::vector<FileFault> faults = FileFaults(root);
	ExecutionHost host;
	for (const std::string provider : {"gemini-cli", "codex-cli", "claude-cli", "opencode-cli", "copilot-cli", "antigravity-cli"})
	{
		ChatSession chat;
		chat.id = "chat";
		chat.provider_id = provider;
		for (const FileFault& fault : faults)
		{
			AppSettings settings;
			settings.central_provider_configuration.enabled = true;
			settings.central_provider_configuration.instruction_files = {uam::paths::Utf8PathString(fault.path)};
			uam::ProviderConfigurationBundle bundle;
			std::string error;
			UAM_ASSERT(!uam::PrepareProviderConfiguration(root / "data", settings, chat, host, root, bundle, error));
			CheckProblem(error, "Shared instruction file", fault.path, fault.cause);
			UAM_ASSERT(error.find("Settings > Central setup") != std::string::npos || error.find("try again") != std::string::npos || error.find("real path") != std::string::npos);
		}
		AppSettings settings;
		settings.central_provider_configuration.enabled = true;
		for (const FileFault& fault : std::vector<FileFault>{{root / "no skills", " is missing"}, {root / "plain", " is a file, not a folder"}})
		{
			settings.central_provider_configuration.skill_directories = {uam::paths::Utf8PathString(fault.path)};
			uam::ProviderConfigurationBundle bundle;
			std::string error;
			UAM_ASSERT(!uam::PrepareProviderConfiguration(root / "data", settings, chat, host, root, bundle, error));
			CheckProblem(error, "Shared skill folder", fault.path, fault.cause);
		}
	}
}

UAM_TEST(SharedSkillFolderIgnoresFoldersThatHoldNoSkill)
{
	TempDir temp("uam-shared-skill-folders");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "skills/example/SKILL.md", "Skill"));
	// Whichever order the folder lists in, a last entry without a skill must not stop the launch.
	for (const std::string name : {"0-notes", "a-notes", "m-notes", "z-notes"}) fs::create_directories(temp.root / "skills" / name);
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.skill_directories = {uam::paths::Utf8PathString(temp.root / "skills")};
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	if (!uam::PrepareProviderConfiguration(temp.root / "data", settings, ChatSession{}, ExecutionHost{}, temp.root, bundle, error)) throw std::runtime_error(error);
	UAM_ASSERT(bundle.files.contains("skills/example/SKILL.md"));
#if !defined(_WIN32)
	if (::geteuid() == 0) return; // Root opens folders without read permission.
	// A skill this account cannot reach is reported, never left out silently.
	const fs::path locked = fs::canonical(temp.root) / "skills" / "locked";
	UAM_ASSERT(uam::io::WriteTextFile(locked / "SKILL.md", "Skill"));
	settings.central_provider_configuration.skill_directories = {uam::paths::Utf8PathString(locked.parent_path())};
	fs::permissions(locked, fs::perms::none);
	const bool prepared = uam::PrepareProviderConfiguration(temp.root / "data", settings, ChatSession{}, ExecutionHost{}, temp.root, bundle, error);
	fs::permissions(locked, fs::perms::owner_all);
	UAM_ASSERT(!prepared);
	CheckProblem(error, "Shared skill file", locked / "SKILL.md", " no permission to read " + uam::paths::Utf8PathString(locked));
#endif
}

UAM_TEST(UnusableLaunchFilesNameTheirOwnCauseAndConfiguredPath)
{
	TempDir temp("uam-launch-file-causes");
	const fs::path root = fs::canonical(temp.root);
	const fs::path workspace = root / "workspace";
	fs::create_directories(workspace);
	const std::vector<FileFault> faults = FileFaults(root);
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = "Shared";
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	if (!uam::PrepareProviderConfiguration(root / "data", settings, ChatSession{}, ExecutionHost{}, workspace, bundle, error)) throw std::runtime_error(error);
	const auto refuse = [&](const std::string& provider, std::vector<std::string> argv, uam::provider_setup::Environment environment = {})
	{
		std::string problem;
		UAM_ASSERT(!uam::provider_setup::Apply(provider, bundle.local_directory, workspace, argv, environment, problem));
		return problem;
	};
	for (const FileFault& fault : faults)
	{
		const std::string path = uam::paths::Utf8PathString(fault.path);
		CheckProblem(refuse("claude-cli", {"claude", "--append-system-prompt-file", path}), "Claude --append-system-prompt-file file", fault.path, fault.cause);
		CheckProblem(refuse("claude-cli", {"claude", "--mcp-config", path}), "Claude --mcp-config file", fault.path, fault.cause);
		// Settings files may be links, and an optional Gemini file may be absent.
		if (fault.cause.find("symbolic link") != std::string::npos) continue;
		std::vector<std::string> argv{"claude", "--settings", path};
		UAM_ASSERT(!uam::provider_setup::ApplyClaudeTerminalFastMode(root, workspace, argv, true, error));
		CheckProblem(error, "Claude --settings file", fault.path, fault.cause);
		if (!fs::exists(fault.path)) continue;
		CheckProblem(refuse("gemini-cli", {"gemini"}, {{"GEMINI_CLI_SYSTEM_SETTINGS_PATH", path}}), "Gemini settings file", fault.path, fault.cause);
	}
	fs::create_directory(workspace / "AGENTS.md");
	for (const std::string provider : {"claude-cli", "gemini-cli"})
		CheckProblem(refuse(provider, {provider}), "Workspace AGENTS.md", workspace / "AGENTS.md", " is a folder, not a file");
}

UAM_TEST(MissingInstructionFileReasonReachesTheChat)
{
	TempDir temp("uam-missing-instruction-chat");
	const fs::path root = fs::canonical(temp.root);
	const fs::path missing = root / "share" / "Agent.md";
	uam::AppState app;
	app.data_root = root / "data";
	app.provider_profiles = {ProviderProfileStore::DefaultClaudeProfile()};
	app.settings.git_auto_worktree = false;
	app.settings.central_provider_configuration.enabled = true;
	app.settings.central_provider_configuration.uam_control_enabled = false;
	app.settings.central_provider_configuration.instruction_files = {uam::paths::Utf8PathString(missing)};
	ChatSession chat;
	chat.id = "missing-instructions";
	chat.provider_id = "claude-cli";
	chat.workspace_directory = uam::paths::Utf8PathString(root);
	app.chats.push_back(chat);
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.front();
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("claude-cli", "local")];
	version.checked = true;
	version.supported = true;
	version.installed_version = "2.1.0";
	version.execution_host = uam::execution_hosts::LocalHost();
	std::string error;
	bool started = uam::acp_detail::StartAcpProcessForChat(app, session, app.chats.front(), &error);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (started && session.last_error.empty() && std::chrono::steady_clock::now() < deadline)
	{
		(void)uam::PollAllAcpSessions(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	UAM_ASSERT(!session.running);
	const std::size_t at = session.last_error.find("Shared instruction file");
	if (at == std::string::npos) throw std::runtime_error("chat error: " + session.last_error + " / " + error);
	CheckProblem(session.last_error.substr(at), "Shared instruction file", missing, uam::paths::Utf8PathString(root / "share") + " does not exist or is not connected");
	// CLI View shows the same reason in its terminal.
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{"claude"};
	uam::provider_setup::Environment environment;
	std::string channel;
	error.clear();
	UAM_ASSERT(!FinishCliViewPreparation(app, terminal, app.chats.front(), ExecutionHost{}, argv, environment, channel, error));
	CheckProblem(error, "Shared instruction file", missing, uam::paths::Utf8PathString(root / "share") + " does not exist or is not connected");
}

UAM_TEST(InstructionFileEditorNamesTheCauseAndPath)
{
	TempDir temp("uam-instruction-editor-causes");
	for (const FileFault& fault : FileFaults(fs::canonical(temp.root)))
	{
		CentralProviderConfiguration configuration;
		configuration.instruction_files = {uam::paths::Utf8PathString(fault.path)};
		const auto result = uam::central_instruction_files::Read(configuration, configuration.instruction_files.front());
		UAM_ASSERT(!result.ok && result.content.empty());
		CheckProblem(result.error, "Shared instruction file", fault.path, fault.cause);
	}
}

UAM_TEST(UnavailableAgentNamesItsFileAndCause)
{
	TempDir temp("uam-agent-file-causes");
	const fs::path root = fs::canonical(temp.root);
	const fs::path data = root / "data";
	fs::create_directories(data / "agents");
	ChatSession chat;
	chat.provider_id = "claude-cli";
	chat.uam_agent_id = "reviewer";
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	const auto problem = [&]
	{
		uam::ProviderConfigurationBundle bundle;
		uam::SelectedPrimaryAgentSnapshot snapshot;
		std::string launch_error, selected_error;
		UAM_ASSERT(!uam::PrepareProviderConfiguration(data, settings, chat, ExecutionHost{}, root, bundle, launch_error));
		UAM_ASSERT(!uam::AgentDefinitionService::CaptureSelectedPrimary(data, root, "reviewer", snapshot, selected_error));
		UAM_ASSERT_EQ(launch_error, selected_error);
		return launch_error;
	};
	std::string error = problem();
	UAM_ASSERT(error.find("reviewer.md is missing") != std::string::npos);
	UAM_ASSERT(error.find(uam::paths::Utf8PathString(data / "agents")) != std::string::npos);
	const fs::path file = data / "agents" / "reviewer.md";
	UAM_ASSERT(uam::io::WriteTextFile(file, "No frontmatter"));
	error = problem();
	UAM_ASSERT(error.find(uam::paths::Utf8PathString(file)) != std::string::npos);
	UAM_ASSERT(error.find("requires frontmatter") != std::string::npos);
	UAM_ASSERT(error.find("is missing") == std::string::npos);
#if !defined(_WIN32)
	fs::rename(file, root / "real.md");
	fs::create_symlink(root / "real.md", file);
	error = problem();
	UAM_ASSERT(error.find(uam::paths::Utf8PathString(file)) != std::string::npos);
	UAM_ASSERT(error.find("not a link") != std::string::npos);
#endif
}

UAM_TEST(CentralSkillManifestPathsStayPortableForDirectoriesAndImportedLibraries)
{
	TempDir temp("uam-central-portable-assets");
	const fs::path skill = temp.root / "example";
	const std::string relative_asset = "references/nested/caf\xc3\xa9.bin";
	const fs::path asset = skill / uam::paths::PathFromUtf8(relative_asset);
	fs::create_directories(asset.parent_path());
	UAM_ASSERT(uam::io::WriteTextFile(skill / "SKILL.md", "Read the nested reference."));
	const std::string binary("a\0b", 3);
	UAM_ASSERT(uam::io::WriteTextFile(asset, binary));
	for (const bool imported : {false, true})
	{
		AppSettings settings;
		settings.central_provider_configuration.enabled = true;
		std::string skill_name = "example";
		std::string error;
		if (imported)
		{
			const fs::path library = temp.root / "library";
			fs::create_directories(library);
			const std::vector<MarkdownStoreService::ImportResult> results = MarkdownStoreService::ImportEntries(
			    library, {{"claude", skill / "SKILL.md", MarkdownStoreService::ImportConflictAction::Skip}}, &error);
			UAM_ASSERT_EQ(results.size(), std::size_t(1));
			UAM_ASSERT_EQ(results.front().status, std::string("imported"));
			settings.markdown_store_directory = uam::paths::Utf8PathString(library);
			skill_name = results.front().entry.command_name;
			settings.central_provider_configuration.default_skills = {skill_name};
		}
		else settings.central_provider_configuration.skill_directories = {uam::paths::Utf8PathString(skill)};
		ChatSession chat;
		ExecutionHost host;
		uam::ProviderConfigurationBundle bundle;
		if (!uam::PrepareProviderConfiguration(temp.root / (imported ? "imported-data" : "direct-data"), settings, chat, host, temp.root, bundle, error)) throw std::runtime_error(error);
		const std::string key = "skills/" + skill_name + "/" + relative_asset;
		UAM_ASSERT(bundle.files.contains(key));
		UAM_ASSERT_EQ(bundle.files.at(key), binary);
		UAM_ASSERT(bundle.manifest["files"].contains(key));
		UAM_ASSERT_EQ(ReadFile(bundle.local_directory / uam::paths::PathFromUtf8(key)), binary);
		for (const std::pair<const std::string, std::string>& file : bundle.files)
		{
			UAM_ASSERT(file.first.find('\\') == std::string::npos);
			UAM_ASSERT(uam::provider_setup::SafeRelativePath(file.first));
		}
	}
}

UAM_TEST(CentralLaunchContractsCoverAllFiveProvidersAndPreserveOpenCodeConfig)
{
	TempDir temp("uam-central-contracts");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = "Use shared instructions";
	ChatSession chat;
	chat.id = "chat";
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	if (!uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error)) throw std::runtime_error(error);
	for (const std::string& provider : {"codex-cli", "claude-cli", "gemini-cli", "opencode-cli", "copilot-cli"})
	{
		std::vector<std::string> argv{provider};
		uam::provider_setup::Environment environment;
		if (provider == "opencode-cli") environment.emplace_back("OPENCODE_CONFIG_CONTENT", R"({"theme":"existing","instructions":["existing.md"],"permission":{"edit":"deny"}})");
		UAM_ASSERT(uam::provider_setup::Apply(provider, bundle.local_directory, temp.root, argv, environment, error));
		if (provider == "codex-cli") UAM_ASSERT(std::ranges::any_of(argv, [](const std::string& arg) { return arg.starts_with("developer_instructions=") && arg.find("Use shared instructions") != std::string::npos && arg.find("__UAM_RESOURCE_ROOT__") == std::string::npos; }));
		if (provider == "claude-cli") UAM_ASSERT(std::ranges::find(argv, "--append-system-prompt-file") != argv.end());
		if (provider == "gemini-cli") UAM_ASSERT(!uam::provider_setup::EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH").empty());
		if (provider == "copilot-cli") UAM_ASSERT(!uam::provider_setup::EnvironmentValue(environment, "COPILOT_CUSTOM_INSTRUCTIONS_DIRS").empty());
		if (provider == "opencode-cli")
		{
			const nlohmann::json configuration = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
			UAM_ASSERT_EQ(configuration["theme"], nlohmann::json("existing"));
			UAM_ASSERT_EQ(configuration["permission"]["edit"], nlohmann::json("deny"));
			UAM_ASSERT_EQ(configuration["instructions"].size(), std::size_t{2});
		}
	}
}

UAM_TEST(CodexSetupFoldsCliViewAgentDeveloperInstructionsInsteadOfReplacingThem)
{
	TempDir temp("uam-codex-agent-developer-instructions");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = "Shared central preference";
	ChatSession chat;
	chat.provider_id = uam::provider_ids::kCodexCli;
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error));
	// CLI View's custom agent value arrives first; a second developer_instructions would replace one of them.
	const std::string agent_value = std::string(uam::provider_setup::kAgentInstructionsIntro) + "\n\nAgent role marker";
	std::vector<std::string> argv{"codex", "-c", "developer_instructions=" + nlohmann::json(agent_value).dump()};
	uam::provider_setup::Environment environment;
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
	const auto developer = std::ranges::count_if(argv, [](const std::string& argument) { return argument.starts_with("developer_instructions="); });
	UAM_ASSERT_EQ(developer, std::ptrdiff_t{1});
	const auto value = std::ranges::find_if(argv, [](const std::string& argument) { return argument.starts_with("developer_instructions="); });
	const std::string text = nlohmann::json::parse(value->substr(std::string_view("developer_instructions=").size())).get<std::string>();
	const std::size_t central = text.find("Shared central preference");
	const std::size_t agent_role = text.find("Agent role marker");
	UAM_ASSERT(central != std::string::npos && agent_role != std::string::npos && central < agent_role);
	// A user's own value after the agent's would replace the combined text, dropping the agent's role: refused.
	argv = {"codex", "-c", "developer_instructions=" + nlohmann::json(agent_value).dump(), "-c", "developer_instructions='Be terse'"};
	UAM_ASSERT(!uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT(error.find("would replace the selected agent's instructions") != std::string::npos);
	// Without an agent, a user's own value, TOML or raw text, is left as written rather than folded or refused.
	for (const std::string& user_value : std::vector<std::string>{"developer_instructions='Be terse'", "developer_instructions=" + nlohmann::json("Be terse").dump()})
	{
		argv = {"codex", "-c", user_value};
		UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
		UAM_ASSERT(std::ranges::find(argv, user_value) != argv.end());
		UAM_ASSERT_EQ(std::ranges::count_if(argv, [](const std::string& argument) { return argument.starts_with("developer_instructions="); }), std::ptrdiff_t{2});
	}
}

UAM_TEST(CodexCentralSetupLeavesWorkspaceInstructionsToNativeDiscovery)
{
	TempDir temp("uam-codex-native-workspace-instructions");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = "Shared central preference";
	ChatSession chat;
	chat.provider_id = uam::provider_ids::kCodexCli;
	ExecutionHost host;
	const std::string workspace_instructions = "Workspace-only marker\n" + std::string(128 * 1024, 'x');
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "AGENTS.md", workspace_instructions));
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error));
	std::vector<std::string> argv{"codex", "app-server", "--listen", "stdio://"};
	uam::provider_setup::Environment environment;
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT(std::ranges::any_of(argv, [](const std::string& argument) { return argument.starts_with("developer_instructions=") && argument.find("Shared central preference") != std::string::npos; }));
	UAM_ASSERT(std::ranges::none_of(argv, [](const std::string& argument) { return argument.find("Workspace-only marker") != std::string::npos || argument.size() > 12 * 1024; }));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(temp.root / "AGENTS.md"), workspace_instructions);
	argv = {"claude"};
	UAM_ASSERT(uam::provider_setup::Apply(uam::provider_ids::kClaudeCli, bundle.local_directory, temp.root, argv, environment, error));
	const std::vector<std::string>::iterator file_flag = std::ranges::find(argv, "--append-system-prompt-file");
	UAM_ASSERT(file_flag != argv.end() && std::next(file_flag) != argv.end());
	UAM_ASSERT(uam::io::ReadTextFile(uam::paths::PathFromUtf8(*std::next(file_flag))).find(workspace_instructions) != std::string::npos);
}

UAM_TEST(CentralSshPreparationIsResumableAndRejectsUnownedDirectories)
{
	TempDir temp("uam-central-ssh");
	uam::remote::RunnerState runner;
	const std::string bytes = "shared";
	nlohmann::json manifest = {{"format", 1}, {"files", {{"AGENTS.md", {{"size", bytes.size()}, {"digest", uam::provider_setup::Digest(bytes)}}}}}};
	const fs::path directory = temp.root / ".UAM/provider-setup" / uam::provider_setup::Digest(manifest.dump());
	const nlohmann::json request = {{"id", "configuration"}, {"type", "configuration.prepare"}, {"directory", directory.string()}, {"manifest", manifest}};
	const nlohmann::json prepared = runner.HandleProcessRequest(request);
	if (!prepared.value("ok", false)) throw std::runtime_error(prepared.dump());
	UAM_ASSERT_EQ(prepared["result"]["missing"].size(), std::size_t{1});
	UAM_ASSERT(uam::io::WriteTextFile(directory / "AGENTS.md", bytes));
	UAM_ASSERT(runner.HandleProcessRequest(request)["result"]["missing"].empty());
	manifest["files"]["../outside"] = {{"size", std::size_t{0}}, {"digest", uam::provider_setup::Digest("")}};
	UAM_ASSERT(!runner.HandleProcessRequest({{"id", "configuration"}, {"type", "configuration.prepare"}, {"directory", directory.string()}, {"manifest", manifest}}).value("ok", false));
}

UAM_TEST(CentralMcpScopeOverridesGlobalsAndResolvesSecretsOnlyAtLaunch)
{
	TempDir temp("uam-central-mcp-secrets");
	McpServerConfiguration global;
	global.id = "global";
	global.name = "example";
	global.transport = "http";
	global.url = "http://localhost:5000/mcp";
	global.headers = {{"Authorization", "UAM_CENTRAL_TEST_SECRET"}};
	McpServerConfiguration remote = global;
	remote.id = "remote";
	remote.execution_host_id = "ssh-test";
	remote.url = "http://localhost:6000/mcp";
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.mcp_servers = {remote, global};
	ExecutionHost host;
	host.id = "ssh-test";
	host.transport = "ssh";
	ChatSession chat;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	ScopedEnvVar unset_secret("UAM_CENTRAL_TEST_SECRET", "");
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "controller", settings, chat, host, temp.root, bundle, error));
	UAM_ASSERT_EQ(bundle.manifest["mcpServers"].size(), std::size_t{1});
	UAM_ASSERT_EQ(bundle.manifest["mcpServers"][0]["url"], nlohmann::json(remote.url));
	std::vector<std::string> argv{"codex"};
	uam::provider_setup::Environment environment;
	UAM_ASSERT(!uam::provider_setup::Apply("codex-cli", bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT(error.find("UAM_CENTRAL_TEST_SECRET") != std::string::npos);
	ScopedEnvVar target_secret("UAM_CENTRAL_TEST_SECRET", "target-only-value");
	argv = {"codex"};
	UAM_ASSERT(uam::provider_setup::Apply("codex-cli", bundle.local_directory, temp.root, argv, environment, error));
	for (const std::string& argument : argv) UAM_ASSERT(argument.find("target-only-value") == std::string::npos);
	UAM_ASSERT(bundle.manifest.dump().find("target-only-value") == std::string::npos);
	UAM_ASSERT(std::ranges::any_of(environment, [](const auto& entry) { return entry.second == "target-only-value"; }));
}

#if !defined(_WIN32)
UAM_TEST(CentralSshClientTransfersRealAssetsAndPreservesHostContext)
{
	TempDir temp("uam-central-real-runner");
	IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
	const fs::path runner = service.ResolveCurrentExecutablePath().parent_path() / "uam-runner";
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = "Controller instruction";
	ChatSession chat;
	ExecutionHost host;
	host.id = "ssh-test";
	host.transport = "ssh";
	host.instruction_file = (temp.root / "host.md").string();
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "host.md", "Host instruction"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "AGENTS.md", "Workspace instruction"));
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "controller", settings, chat, host, temp.root, bundle, error));
	const fs::path target = temp.root / ".UAM/provider-setup" / bundle.local_directory.filename();
	uam::remote::RunnerClient client(service, {runner.string(), "bridge-direct"});
	if (!client.InstallProviderConfiguration(bundle.local_directory, target, &error)) throw std::runtime_error(error);
	UAM_ASSERT(client.InstallProviderConfiguration(bundle.local_directory, target, &error));
	std::vector<std::string> argv{"claude"};
	uam::provider_setup::Environment environment;
	UAM_ASSERT(uam::provider_setup::Apply("claude-cli", target, temp.root, argv, environment, error));
	const std::string installed = ReadFile(uam::paths::PathFromUtf8(argv.back()));
	UAM_ASSERT(installed.find("Controller instruction") != std::string::npos);
	UAM_ASSERT(installed.find("Host instruction") != std::string::npos);
	UAM_ASSERT(installed.find("Workspace instruction") != std::string::npos);
	UAM_ASSERT(installed.find(target.string()) != std::string::npos);
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	// OpenCode reads the workspace AGENTS.md itself, so the launch file must not repeat it.
	std::vector<std::string> opencode_argv{"opencode"};
	uam::provider_setup::Environment opencode_environment;
	UAM_ASSERT(uam::provider_setup::Apply(uam::provider_ids::kOpenCodeCli, target, temp.root, opencode_argv, opencode_environment, error));
	const nlohmann::json opencode_config = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(opencode_environment, "OPENCODE_CONFIG_CONTENT"));
	const std::string opencode_installed = ReadFile(uam::paths::PathFromUtf8(opencode_config["instructions"].back().get<std::string>()));
	UAM_ASSERT(opencode_installed.find("Host instruction") != std::string::npos);
	UAM_ASSERT(opencode_installed.find("Workspace instruction") == std::string::npos);
#endif
	client.Disconnect();
}

namespace
{
	struct HelperOwnedSetupFixture
	{
		TempDir temp{"uam-helper-owned-setup"};
		IPlatformProcessService& service = PlatformServicesFactory::Instance().process_service;
		fs::path root = fs::canonical(temp.root);
		fs::path home = root / "helper-home";
		fs::path helper_root = home / ".uam" / "provider-setup";
		fs::path real = root / "real";
		fs::path linked = root / "linked";
		std::unique_ptr<ScopedEnvVar> home_env;
		std::unique_ptr<uam::remote::RunnerClient> client;

		HelperOwnedSetupFixture()
		{
			fs::create_directories(home);
			fs::create_directories(real);
			fs::create_directory_symlink(real, linked);
			home_env = std::make_unique<ScopedEnvVar>("HOME", home.string());
			client = std::make_unique<uam::remote::RunnerClient>(service, std::vector<std::string>{(service.ResolveCurrentExecutablePath().parent_path() / "uam-runner").string(), "bridge-direct"});
		}

		~HelperOwnedSetupFixture()
		{
			client->Disconnect();
			std::error_code ec;
			fs::permissions(real, fs::perms::owner_all, fs::perm_options::replace, ec);
		}

		uam::ProviderConfigurationBundle Bundle(const fs::path& workspace, bool central, std::string text = "Host marker", std::string file = {})
		{
			AppSettings settings;
			settings.central_provider_configuration.enabled = central;
			if (central) settings.central_provider_configuration.instructions = "Central marker";
			ChatSession chat;
			chat.provider_id = uam::provider_ids::kClaudeCli;
			ExecutionHost host;
			host.id = "ssh-test";
			host.transport = "ssh";
			if (file.empty()) host.instruction_text = text;
			else host.instruction_file = file;
			uam::ProviderConfigurationBundle bundle;
			std::string error;
			if (!uam::PrepareProviderConfiguration(root / "controller", settings, chat, host, workspace, bundle, error)) throw std::runtime_error(error);
			return bundle;
		}

		std::string InstallAndApply(const uam::ProviderConfigurationBundle& bundle, const fs::path& workspace, fs::path& target)
		{
			std::string error;
			if (!client->ProviderConfigurationLocation(bundle.local_directory, workspace, target, &error)) throw std::runtime_error(error);
			if (!client->InstallProviderConfiguration(bundle.local_directory, target, &error)) throw std::runtime_error(error);
			std::vector<std::string> argv{"claude"};
			uam::provider_setup::Environment environment;
			if (!uam::provider_setup::Apply(uam::provider_ids::kClaudeCli, target, workspace, argv, environment, error)) throw std::runtime_error(error);
			return ReadFile(uam::paths::PathFromUtf8(argv.back()));
		}
	};
}

UAM_TEST(HostInstructionsReachALaunchFromASymlinkedWorkspace)
{
	HelperOwnedSetupFixture fixture;
	fs::path target;
	const std::string delivered = fixture.InstallAndApply(fixture.Bundle(fixture.linked, false), fixture.linked, target);
	UAM_ASSERT(delivered.find("Host marker") != std::string::npos);
	UAM_ASSERT_EQ(target.parent_path(), fixture.helper_root);
	UAM_ASSERT(!fs::exists(fixture.real / ".UAM"));
}

UAM_TEST(HostInstructionsReachALaunchFromAReadOnlyWorkspace)
{
	HelperOwnedSetupFixture fixture;
	if (::geteuid() == 0) return; // Root ignores the permission bits this case depends on.
	fs::permissions(fixture.real, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
	fs::path target;
	const std::string delivered = fixture.InstallAndApply(fixture.Bundle(fixture.real, false), fixture.real, target);
	UAM_ASSERT(delivered.find("Host marker") != std::string::npos);
	UAM_ASSERT_EQ(target.parent_path(), fixture.helper_root);
}

UAM_TEST(CentralSetupFallsBackToTheHelperFolderForUnusableWorkspaces)
{
	HelperOwnedSetupFixture fixture;
	UAM_ASSERT(uam::io::WriteTextFile(fixture.real / "AGENTS.md", "Workspace marker"));
	fs::path target;
	const std::string linked = fixture.InstallAndApply(fixture.Bundle(fixture.linked, true), fixture.linked, target);
	UAM_ASSERT_EQ(target.parent_path(), fixture.helper_root);
	UAM_ASSERT(linked.find("Host marker") != std::string::npos);
	UAM_ASSERT(linked.find("Workspace marker") != std::string::npos);
	if (::geteuid() == 0) return;
	fs::permissions(fixture.real, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
	const std::string read_only = fixture.InstallAndApply(fixture.Bundle(fixture.real, true), fixture.real, target);
	UAM_ASSERT_EQ(target.parent_path(), fixture.helper_root);
	UAM_ASSERT(read_only.find("Workspace marker") != std::string::npos);
}

UAM_TEST(LaunchSetupStaysInAUsableWorkspaceOnlyWhenItReferencesItsOwnFiles)
{
	HelperOwnedSetupFixture fixture;
	fs::path target;
	const uam::ProviderConfigurationBundle central = fixture.Bundle(fixture.real, true);
	UAM_ASSERT(fixture.InstallAndApply(central, fixture.real, target).find("Host marker") != std::string::npos);
	UAM_ASSERT_EQ(target, fixture.real / ".UAM/provider-setup" / central.local_directory.filename());
	// Host-only setup has no files for agents to read, so the workspace stays untouched even when it could hold it.
	fs::remove_all(fixture.real / ".UAM");
	UAM_ASSERT(fixture.InstallAndApply(fixture.Bundle(fixture.real, false), fixture.real, target).find("Host marker") != std::string::npos);
	UAM_ASSERT_EQ(target.parent_path(), fixture.helper_root);
	UAM_ASSERT(!fs::exists(fixture.real / ".UAM"));
}

UAM_TEST(LinkedManagedFolderInsideAWorkspaceUsesTheHelperFolderInstead)
{
	HelperOwnedSetupFixture fixture;
	const fs::path other = fixture.root / "other";
	fs::create_directories(other);
	fs::create_directory_symlink(other, fixture.real / ".UAM");
	fs::path target;
	UAM_ASSERT(fixture.InstallAndApply(fixture.Bundle(fixture.real, true), fixture.real, target).find("Host marker") != std::string::npos);
	UAM_ASSERT_EQ(target.parent_path(), fixture.helper_root);
	UAM_ASSERT(fs::is_empty(other));
}

UAM_TEST(MissingLegacyHostFileStillStopsALaunchFromTheHelperFolder)
{
	HelperOwnedSetupFixture fixture;
	const uam::ProviderConfigurationBundle bundle = fixture.Bundle(fixture.linked, false, {}, (fixture.root / "missing-host.md").string());
	fs::path target;
	bool stopped = false;
	try { (void)fixture.InstallAndApply(bundle, fixture.linked, target); }
	catch (const std::runtime_error& failure) { stopped = std::string(failure.what()).find("missing-host.md") != std::string::npos; }
	UAM_ASSERT(stopped);
}

UAM_TEST(TwoWorkspacesSharingTheHelperFolderKeepTheirOwnProjectInstructions)
{
	HelperOwnedSetupFixture fixture;
	const fs::path other_real = fixture.root / "other-real";
	const fs::path other_linked = fixture.root / "other-linked";
	fs::create_directories(other_real);
	fs::create_directory_symlink(other_real, other_linked);
	UAM_ASSERT(uam::io::WriteTextFile(fixture.real / "AGENTS.md", "First workspace marker"));
	UAM_ASSERT(uam::io::WriteTextFile(other_real / "AGENTS.md", "Second workspace marker"));
	const uam::ProviderConfigurationBundle bundle = fixture.Bundle(fixture.linked, true);
	fs::path target;
	UAM_ASSERT(fixture.InstallAndApply(bundle, fixture.linked, target).find("First workspace marker") != std::string::npos);
	const auto launch = [&](const fs::path& workspace)
	{
		std::vector<std::string> argv{"claude"};
		uam::provider_setup::Environment environment;
		std::string error;
		if (!uam::provider_setup::Apply(uam::provider_ids::kClaudeCli, target, workspace, argv, environment, error)) throw std::runtime_error(error);
		return uam::paths::PathFromUtf8(argv.back());
	};
	const fs::path first = launch(fixture.linked);
	const fs::path second = launch(other_linked);
	UAM_ASSERT(first != second);
	UAM_ASSERT(ReadFile(first).find("First workspace marker") != std::string::npos);
	UAM_ASSERT(ReadFile(first).find("Second workspace marker") == std::string::npos);
	UAM_ASSERT(ReadFile(second).find("Second workspace marker") != std::string::npos);
}

UAM_TEST(HandoffContextMovesToTheHelperFolderOnlyForAReadOnlyWorkspace)
{
	HelperOwnedSetupFixture fixture;
	const std::string token = "0123456789abcdef";
	std::string error;
	fs::path chosen;
	const fs::path writable = fixture.real / ".UAM/context" / token;
	UAM_ASSERT(fixture.client->ProviderContextLocation(writable, chosen, &error));
	UAM_ASSERT_EQ(chosen, writable);
	UAM_ASSERT(fixture.client->PrepareProviderContext(chosen, &error));
	UAM_ASSERT(fixture.client->RemoveProviderContext(chosen, &error));
	fs::remove_all(fixture.real / ".UAM");
	if (::geteuid() == 0) return;
	fs::permissions(fixture.real, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
	UAM_ASSERT(fixture.client->ProviderContextLocation(writable, chosen, &error));
	UAM_ASSERT_EQ(chosen, fixture.home / ".UAM/context" / token);
	UAM_ASSERT(uam::provider_setup::IsHelperContextResource(chosen));
	UAM_ASSERT(fixture.client->PrepareProviderContext(chosen, &error));
	UAM_ASSERT(fs::is_directory(chosen));
	UAM_ASSERT(fixture.client->RemoveProviderContext(chosen, &error));
}

UAM_TEST(ClaudeHandoffFileUnderALinkedWorkspaceJoinsTheLaunchInstructions)
{
	HelperOwnedSetupFixture fixture;
	const std::string relative = ".UAM/context/0123456789abcdef/conversation.md";
	UAM_ASSERT(uam::io::WriteTextFile(fixture.real / relative, "Handoff marker"));
	const uam::ProviderConfigurationBundle bundle = fixture.Bundle(fixture.linked, false);
	fs::path target;
	(void)fixture.InstallAndApply(bundle, fixture.linked, target);
	std::vector<std::string> argv{"claude", "--append-system-prompt-file", (fixture.linked / relative).string()};
	uam::provider_setup::Environment environment;
	std::string error;
	UAM_ASSERT(uam::provider_setup::Apply(uam::provider_ids::kClaudeCli, target, fixture.linked, argv, environment, error));
	const std::string delivered = ReadFile(uam::paths::PathFromUtf8(argv.back()));
	UAM_ASSERT(delivered.find("Host marker") != std::string::npos);
	UAM_ASSERT(delivered.find("Handoff marker") != std::string::npos);
	// Relative flags resolve against the workspace, as the provider itself would.
	UAM_ASSERT(uam::io::WriteTextFile(fixture.real / "prompts/system.md", "Relative prompt marker"));
	UAM_ASSERT(uam::io::WriteTextFile(fixture.real / ".mcp.json", R"({"mcpServers":{"user-server":{"command":"true"}}})"));
	for (const std::string& mcp : {(fixture.linked / ".mcp.json").string(), std::string(".mcp.json")})
	{
		argv = {"claude", "--append-system-prompt-file", "prompts/system.md", "--mcp-config", mcp};
		environment.clear();
		UAM_ASSERT(uam::provider_setup::Apply(uam::provider_ids::kClaudeCli, target, fixture.linked, argv, environment, error));
		const auto file_flag = std::ranges::find(argv, "--append-system-prompt-file");
		UAM_ASSERT(ReadFile(uam::paths::PathFromUtf8(*(file_flag + 1))).find("Relative prompt marker") != std::string::npos);
		const auto config_flag = std::ranges::find(argv, "--mcp-config");
		UAM_ASSERT(ReadFile(uam::paths::PathFromUtf8(*(config_flag + 1))).find("user-server") != std::string::npos);
	}
	// A link inside the workspace is still refused.
	const fs::path outside = fixture.root / "outside.md";
	UAM_ASSERT(uam::io::WriteTextFile(outside, "Outside marker"));
	fs::create_directory_symlink(outside, fixture.real / ".UAM/context/0123456789abcdef/linked.md");
	argv = {"claude", "--append-system-prompt-file", (fixture.linked / ".UAM/context/0123456789abcdef/linked.md").string()};
	environment.clear();
	UAM_ASSERT(!uam::provider_setup::Apply(uam::provider_ids::kClaudeCli, target, fixture.linked, argv, environment, error));
}

UAM_TEST(RemovingARequestedHandoffFolderClearsTheHelperFolderCopy)
{
	HelperOwnedSetupFixture fixture;
	if (::geteuid() == 0) return;
	fs::permissions(fixture.real, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
	const fs::path requested = fixture.real / ".UAM/context/0123456789abcdef";
	fs::path chosen;
	std::string error;
	UAM_ASSERT(fixture.client->ProviderContextLocation(requested, chosen, &error));
	UAM_ASSERT(chosen != requested);
	UAM_ASSERT(fixture.client->PrepareProviderContext(chosen, &error));
	UAM_ASSERT(uam::io::WriteTextFile(chosen / "conversation.md", "Handoff marker"));
	UAM_ASSERT(fixture.client->RemoveProviderContext(requested, &error));
	UAM_ASSERT(!fs::exists(chosen / "conversation.md"));
}

UAM_TEST(LegacyHostFileBehindALinkedParentStillReachesTheLaunch)
{
	HelperOwnedSetupFixture fixture;
	const fs::path real_parent = fixture.root / "real-parent";
	fs::create_directories(real_parent);
	UAM_ASSERT(uam::io::WriteTextFile(real_parent / "host.md", "Legacy marker"));
	const fs::path linked_parent = fixture.root / "linked-parent";
	fs::create_directory_symlink(real_parent, linked_parent);
	const fs::path file = linked_parent / "host.md";
	fs::path target;
	UAM_ASSERT(fixture.InstallAndApply(fixture.Bundle(fixture.linked, false, {}, file.string()), fixture.linked, target).find("Legacy marker") != std::string::npos);
	std::string text;
	std::string error;
	UAM_ASSERT(fixture.client->ReadTextFile(file, text, &error, {}, true));
	UAM_ASSERT_EQ(text, std::string("Legacy marker"));
	// The file itself may not be a link, and callers that did not ask keep the strict rule.
	fs::create_symlink(real_parent / "host.md", real_parent / "alias.md");
	UAM_ASSERT(!fixture.client->ReadTextFile(real_parent / "alias.md", text, &error, {}, true));
	UAM_ASSERT(!fixture.client->ReadTextFile(file, text, &error));
	// The same rule holds when the legacy file sits under a link inside the workspace.
	const fs::path inner = fixture.real / "dotfiles";
	UAM_ASSERT(uam::io::WriteTextFile(inner / "host.md", "Inner legacy marker"));
	fs::create_directory_symlink(inner, fixture.real / "dotfiles-link");
	UAM_ASSERT(fixture.InstallAndApply(fixture.Bundle(fixture.real, false, {}, (fixture.real / "dotfiles-link/host.md").string()), fixture.real, target).find("Inner legacy marker") != std::string::npos);
}

UAM_TEST(HandoffContextAvoidsALinkedManagedFolderInsideTheWorkspace)
{
	HelperOwnedSetupFixture fixture;
	const fs::path other = fixture.root / "other";
	fs::create_directories(other);
	fs::create_directory_symlink(other, fixture.real / ".UAM");
	fs::path chosen;
	std::string error;
	UAM_ASSERT(fixture.client->ProviderContextLocation(fixture.real / ".UAM/context/0123456789abcdef", chosen, &error));
	UAM_ASSERT_EQ(chosen, fixture.home / ".UAM/context/0123456789abcdef");
	UAM_ASSERT(fixture.client->PrepareProviderContext(chosen, &error));
	UAM_ASSERT(fs::is_empty(other));
}

UAM_TEST(RemovingAHandoffFolderClearsBothCopiesWhenBothExist)
{
	HelperOwnedSetupFixture fixture;
	const std::string token = "0123456789abcdef";
	const fs::path requested = fixture.real / ".UAM/context" / token;
	const fs::path helper = fixture.home / ".UAM/context" / token;
	std::string error;
	UAM_ASSERT(fixture.client->Connect(&error));
	UAM_ASSERT(fixture.client->PrepareProviderContext(requested, &error));
	UAM_ASSERT(fixture.client->PrepareProviderContext(helper, &error));
	UAM_ASSERT(uam::io::WriteTextFile(requested / "conversation.md", "Workspace copy"));
	UAM_ASSERT(uam::io::WriteTextFile(helper / "conversation.md", "Helper copy"));
	UAM_ASSERT(fixture.client->RemoveProviderContext(requested, &error));
	UAM_ASSERT(!fs::exists(requested / "conversation.md"));
	UAM_ASSERT(!fs::exists(helper / "conversation.md"));
}

UAM_TEST(ControllerDataFolderReachedThroughALinkStillPreparesHostInstructions)
{
	HelperOwnedSetupFixture fixture;
	const fs::path real_data = fixture.root / "real-data";
	fs::create_directories(real_data);
	const fs::path linked_data = fixture.root / "linked-data";
	fs::create_directory_symlink(real_data, linked_data);
	AppSettings settings;
	ChatSession chat;
	chat.provider_id = uam::provider_ids::kClaudeCli;
	ExecutionHost host;
	host.id = "ssh-test";
	host.transport = "ssh";
	host.instruction_text = "Host marker";
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(linked_data, settings, chat, host, fixture.real, bundle, error));
	UAM_ASSERT(fs::exists(bundle.local_directory / "AGENTS.md"));
}

UAM_TEST(ExistingWorkspaceSetupFolderThisAccountCannotUseFallsBackToTheHelperFolder)
{
	HelperOwnedSetupFixture fixture;
	if (::geteuid() == 0) return;
	const uam::ProviderConfigurationBundle bundle = fixture.Bundle(fixture.real, true);
	const fs::path blocked = fixture.real / ".UAM/provider-setup" / bundle.local_directory.filename();
	fs::create_directories(blocked);
	fs::permissions(blocked, fs::perms::none, fs::perm_options::replace);
	fs::path target;
	const std::string delivered = fixture.InstallAndApply(bundle, fixture.real, target);
	fs::permissions(blocked, fs::perms::owner_all, fs::perm_options::replace);
	UAM_ASSERT(delivered.find("Host marker") != std::string::npos);
	UAM_ASSERT_EQ(target.parent_path(), fixture.helper_root);
}

UAM_TEST(HelperLocationsAcceptAbsolutePathsFromEitherPlatform)
{
	UAM_ASSERT(uam::provider_setup::IsAbsoluteOnAnyHost("/home/person/.uam/provider-setup/0123456789abcdef"));
	UAM_ASSERT(uam::provider_setup::IsAbsoluteOnAnyHost("C:\\Users\\person\\.uam\\provider-setup\\0123456789abcdef"));
	UAM_ASSERT(!uam::provider_setup::IsAbsoluteOnAnyHost("relative/provider-setup"));
	UAM_ASSERT(!uam::provider_setup::IsAbsoluteOnAnyHost(""));
}

UAM_TEST(HelperOwnedConfigurationIsTheOnlyLocationOutsideTheWorkspace)
{
	HelperOwnedSetupFixture fixture;
	fs::path root;
	std::string error;
	UAM_ASSERT(uam::provider_setup::HelperOwnedRoot(root, error));
	UAM_ASSERT_EQ(root, fixture.helper_root);
	UAM_ASSERT((fs::status(root).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
	UAM_ASSERT(uam::provider_setup::IsAllowedConfigurationDirectory(root / "0123456789abcdef", fixture.real));
	UAM_ASSERT(uam::provider_setup::IsAllowedConfigurationDirectory(fixture.real / ".UAM/provider-setup/0123456789abcdef", fixture.real));
	UAM_ASSERT(!uam::provider_setup::IsAllowedConfigurationDirectory(root / "nested/0123456789abcdef", fixture.real));
	UAM_ASSERT(!uam::provider_setup::IsAllowedConfigurationDirectory(fixture.root / "elsewhere/.uam/provider-setup/0123456789abcdef", fixture.real));
	fs::path directory;
	UAM_ASSERT(!uam::provider_setup::ResolveConfigurationLocation(fixture.real, "../escape", false, directory, error));
}

UAM_TEST(CentralResourcesRejectSymlinkedAssetsAndPreserveClaudeHandoff)
{
	TempDir temp("uam-central-symbolic-links");
	fs::create_directories(temp.root / "skill");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "skill/SKILL.md", "Skill"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "private.md", "Outside"));
	fs::create_symlink(temp.root / "private.md", temp.root / "skill/reference.md");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.skill_directories = {(temp.root / "skill").string()};
	ChatSession chat;
	ExecutionHost host;
	uam::ProviderConfigurationBundle rejected;
	std::string error;
	UAM_ASSERT(!uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, rejected, error));
	settings.central_provider_configuration.skill_directories.clear();
	uam::ProviderConfigurationBundle bundle;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error));
	std::vector<std::string> argv{"claude", "--append-system-prompt-file", (temp.root / "private.md").string()};
	uam::provider_setup::Environment environment;
	UAM_ASSERT(uam::provider_setup::Apply("claude-cli", bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT_EQ(std::count(argv.begin(), argv.end(), "--append-system-prompt-file"), 1);
	UAM_ASSERT(ReadFile(uam::paths::PathFromUtf8(argv.back())).find("Outside") != std::string::npos);
}
#endif

UAM_TEST(CentralNativeUamControlAuthorityEndsWithTerminalAndKeepsChatCapability)
{
	TempDir temp("uam-central-native-control");
	uam::AppState app;
	app.data_root = temp.root;
	ChatSession chat;
	chat.id = "native-control";
	chat.provider_id = "opencode-cli";
	chat.uam_control_enabled = true;
	app.chats.push_back(chat);
	std::string error;
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& structured = *app.acp_sessions.back();
	structured.chat_id = chat.id;
	structured.provider_id = chat.provider_id;
	structured.running = true;
	nlohmann::json setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, structured, chat, "session/new", setup, &error));
	const std::string structured_id = structured.uam_control_capability_id;
	app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
	uam::CliTerminalState& terminal = *app.cli_terminals.back();
	nlohmann::json server;
	UAM_ASSERT(uam::UamControlService::PrepareTerminalMcpServer(app, terminal, chat, server, error));
	terminal.running = true;
	const std::string capability_id = terminal.uam_control_session->uam_control_capability_id;
	const nlohmann::json request = {{"requestId", "native-skill-list"}, {"method", "skill_list"}, {"arguments", nlohmann::json::object()}};
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(app, capability_id, request, uam::time::SystemEpochMillisecondsNow()).value("ok", false));
	UAM_ASSERT(capability_id != structured_id);
	structured.chat_id = "other-chat";
	const nlohmann::json question = {{"requestId", "native-question"}, {"method", "user_question"}, {"arguments", {{"question", "Proceed?"}, {"options", {"Yes", "No"}}}}};
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(app, capability_id, question, uam::time::SystemEpochMillisecondsNow()).value("pendingApproval", false));
	const nlohmann::json state = uam_test::SerializeStateInline(app, true);
	UAM_ASSERT_EQ(state["chats"][0]["acpSession"]["pendingUserInput"]["questions"][0]["question"], nlohmann::json("Proceed?"));
	const auto pending = uam::UamControlService::PendingApprovalForChat(app, chat.id);
	UAM_ASSERT(pending.has_value());
	UAM_ASSERT(uam::UamControlService::ResolveApproval(app, chat.id, pending->request_id_json, {{"userQuestion", {"No"}}}, &error));
	structured.chat_id = chat.id;
	terminal.uam_control_session->active_uam_agent_workspace_access = "read";
	UAM_ASSERT(!uam::UamControlService::HandleRequestForTests(app, capability_id, {{"requestId", "read-only-goal"}, {"method", "goal_create"}, {"arguments", {{"objective", "Write changes"}, {"idempotencyKey", "read-only"}}}}, uam::time::SystemEpochMillisecondsNow()).value("ok", true));
	terminal.running = false;
	terminal.uam_control_session.reset();
	UAM_ASSERT(!uam::UamControlService::HandleRequestForTests(app, capability_id, request, uam::time::SystemEpochMillisecondsNow()).value("ok", true));
	UAM_ASSERT(uam::UamControlService::HandleRequestForTests(app, structured_id, request, uam::time::SystemEpochMillisecondsNow()).value("ok", false));
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(CentralSkillToolsReadInstalledAssetsAndKeepCustomAgentScope)
{
	TempDir temp("uam-central-skill-tools");
	fs::create_directories(temp.root / "skill" / "references");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "skill/SKILL.md", "Read references/example.md"));
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "skill/references/example.md", "Full supporting asset"));
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.central_provider_configuration.enabled = true;
	app.settings.central_provider_configuration.skill_directories = {(temp.root / "skill").string()};
	ChatSession chat;
	chat.id = "central-skill-tools";
	chat.provider_id = "opencode-cli";
	chat.uam_control_enabled = true;
	app.chats.push_back(chat);
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(app.data_root, app.settings, chat, host, temp.root, bundle, error));
	UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.provider_configuration_directory = bundle.local_directory;
	session.running = true;
	nlohmann::json setup = {{"params", {{"mcpServers", nlohmann::json::array()}}}};
	UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, session, chat, "session/new", setup, &error));
	const std::string id = session.uam_control_capability_id;
	const std::int64_t now = uam::time::SystemEpochMillisecondsNow();
	const nlohmann::json listing = uam::UamControlService::HandleRequestForTests(app, id, {{"requestId", "list-skills"}, {"method", "skill_list"}, {"arguments", nlohmann::json::object()}}, now);
	UAM_ASSERT(listing.value("ok", false));
	UAM_ASSERT_EQ(listing["result"][0]["id"], nlohmann::json("skill"));
	const nlohmann::json read = {{"requestId", "read-asset"}, {"method", "skill_read"}, {"arguments", {{"id", "skill"}, {"path", "references/example.md"}}}};
	const nlohmann::json asset = uam::UamControlService::HandleRequestForTests(app, id, read, now);
	UAM_ASSERT(asset.value("ok", false));
	UAM_ASSERT_EQ(asset["result"]["body"], nlohmann::json("Full supporting asset"));
	app.uam_control_capabilities.back().central_skills_enabled = false;
	const nlohmann::json denied = uam::UamControlService::HandleRequestForTests(app, id, {{"requestId", "read-denied"}, {"method", "skill_read"}, {"arguments", {{"id", "skill"}}}}, now);
	UAM_ASSERT(!denied.value("ok", true));
	uam::UamControlService::Shutdown(app);
}

UAM_TEST(SavedMcpSettingsReachAllFiveRuntimesWithoutEnablingCentralInstructions)
{
	TempDir temp("uam-mcp-propagation");
	AppSettings settings;
	McpServerConfiguration server;
	server.id = "shared-http";
	server.name = "shared-http";
	server.transport = "http";
	server.url = "http://localhost:5000/mcp";
	server.headers = {{"Authorization", "UAM_PROPAGATION_TEST_SECRET"}};
	settings.mcp_servers = {server};
	// The Settings store is the only source. No provider home files are written.
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
	AppSettings loaded;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", loaded).loaded);
	UAM_ASSERT(!loaded.central_provider_configuration.enabled);
	ScopedEnvVar secret("UAM_PROPAGATION_TEST_SECRET", "target-secret");
	for (const std::string& host_id : {"local", "ssh-linux", "ssh-windows"})
	{
		ExecutionHost host;
		host.id = host_id;
		host.transport = host_id == "local" ? "local" : "ssh";
		ChatSession chat;
		chat.id = "mcp-propagation";
		chat.uam_agent_id = "missing-agent-must-not-block-mcp";
		uam::ProviderConfigurationBundle bundle;
		std::string error;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / host_id, loaded, chat, host, temp.root, bundle, error));
		UAM_ASSERT(!bundle.local_directory.empty());
		UAM_ASSERT(bundle.manifest.value("mcpOnly", false));
		UAM_ASSERT(bundle.manifest["files"].empty());
		UAM_ASSERT(bundle.manifest.dump().find("target-secret") == std::string::npos);
		for (const std::string& provider : {"codex-cli", "claude-cli", "gemini-cli", "opencode-cli", "copilot-cli"})
		{
			std::vector<std::string> argv{"provider", "--append-system-prompt", "existing instructions"};
			uam::provider_setup::Environment environment;
			UAM_ASSERT(uam::provider_setup::Apply(provider, bundle.local_directory, temp.root, argv, environment, error));
			UAM_ASSERT(std::ranges::find(argv, "existing instructions") != argv.end());
			UAM_ASSERT(std::ranges::find(argv, "--append-system-prompt-file") == argv.end());
			if (provider == "codex-cli")
			{
				UAM_ASSERT(std::ranges::any_of(argv, [](const std::string& arg) { return arg.find("mcp_servers.") != std::string::npos && arg.find(".url=") != std::string::npos; }));
				UAM_ASSERT(std::ranges::none_of(argv, [](const std::string& arg) { return arg.find("target-secret") != std::string::npos || arg.starts_with("developer_instructions="); }));
			}
			else if (provider == "opencode-cli")
			{
				const nlohmann::json config = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
				UAM_ASSERT_EQ(config["mcp"]["shared-http"]["url"], nlohmann::json(server.url));
				UAM_ASSERT_EQ(config["mcp"]["shared-http"]["headers"]["Authorization"], nlohmann::json("target-secret"));
			}
			else
			{
				std::string configuration_path;
				if (provider == "gemini-cli") configuration_path = uam::provider_setup::EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH");
				else
				{
					const auto flag = std::ranges::find(argv, provider == "claude-cli" ? "--mcp-config" : "--additional-mcp-config");
					UAM_ASSERT(flag != argv.end());
					configuration_path = *(flag + 1);
					if (configuration_path.starts_with("@")) configuration_path.erase(0, 1);
				}
				const nlohmann::json config = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(configuration_path)));
				const nlohmann::json native = config["mcpServers"]["shared-http"];
				UAM_ASSERT_EQ(native[provider == "gemini-cli" ? "httpUrl" : "url"], nlohmann::json(server.url));
				UAM_ASSERT_EQ(native["headers"]["Authorization"], nlohmann::json("target-secret"));
			}
		}
	}
}

UAM_TEST(UamControlSigningKeyStaysOutOfConfigurationFilesWhereTheProviderCanTakeItFromItsEnvironment)
{
	TempDir temp("uam-control-key-files");
	AppSettings settings;
	McpServerConfiguration shared;
	shared.id = "shared-http";
	shared.name = "shared-http";
	shared.transport = "http";
	shared.url = "http://localhost:5000/mcp";
	settings.mcp_servers = {shared};
	const std::string key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
	const nlohmann::json session_servers = nlohmann::json::array({{{"name", "uam-control"}, {"command", "private-owned-uam"},
	    {"args", {"--uam-control-mcp"}}, {"env", nlohmann::json::array({{{"name", "UAM_CONTROL_CAPABILITY_DIR"}, {"value", "/private/capability"}},
	                                                                   {{"name", "UAM_CONTROL_REQUEST_KEY"}, {"value", key}}})}}});
	const auto files_hold_key = [&](const fs::path& root)
	{
		std::error_code ignored;
		for (const auto& entry : fs::recursive_directory_iterator(root, ignored))
			if (entry.is_regular_file(ignored) && ReadFile(entry.path()).find(key) != std::string::npos) return true;
		return false;
	};
	for (const std::string& provider : {"claude-cli", "gemini-cli", "codex-cli", "opencode-cli"})
	{
		const bool gemini = provider == "gemini-cli";
		ChatSession chat;
		chat.id = "key-" + provider;
		chat.provider_id = provider;
		chat.uam_control_enabled = true;
		uam::ProviderConfigurationBundle bundle;
		std::string error;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / provider, settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, {}, true));
		UAM_ASSERT(!bundle.local_directory.empty());
		std::vector<std::string> argv{provider == "claude-cli" ? "claude" : provider == "gemini-cli" ? "gemini" : provider == "codex-cli" ? "codex" : "opencode"};
		uam::provider_setup::Environment environment;
		UAM_ASSERT(uam::provider_setup::Apply(provider, bundle.local_directory, temp.root, argv, environment, error, session_servers));
		if (gemini)
		{
			// No verified route lets Gemini take the key from its environment, so only its own settings file holds it
			// (documented residual); the shared mcp.json copy it never reads does not.
			const std::string settings_path = uam::provider_setup::EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH");
			const nlohmann::json config = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(settings_path)));
			UAM_ASSERT_EQ(config["mcpServers"]["uam-control"]["env"]["UAM_CONTROL_REQUEST_KEY"], nlohmann::json(key));
			UAM_ASSERT(uam::provider_setup::EnvironmentValue(environment, "UAM_CONTROL_LAUNCH_KEY").empty());
			UAM_ASSERT(fs::remove(uam::paths::PathFromUtf8(settings_path)));
			UAM_ASSERT(!files_hold_key(bundle.local_directory));
			continue;
		}
		// No generated file holds the key, including the shared mcp.json copy these providers never read.
		UAM_ASSERT(!files_hold_key(bundle.local_directory));
		if (provider == "codex-cli")
		{
			// Codex forwards the named variable from its own environment.
			UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "UAM_CONTROL_REQUEST_KEY"), key);
			UAM_ASSERT(std::ranges::none_of(argv, [&](const std::string& arg) { return arg.find(key) != std::string::npos; }));
			continue;
		}
		if (provider == "opencode-cli")
		{
			// OpenCode's inline configuration is itself an environment variable, never a file.
			const nlohmann::json config = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
			UAM_ASSERT_EQ(config["mcp"]["uam-control"]["environment"]["UAM_CONTROL_REQUEST_KEY"], nlohmann::json(key));
			continue;
		}
		// Claude reads a file: it references the provider's variable, which holds the key.
		UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "UAM_CONTROL_LAUNCH_KEY"), key);
		const auto flag = std::ranges::find(argv, "--mcp-config");
		UAM_ASSERT(flag != argv.end() && flag + 1 != argv.end());
		const std::string configuration_path = *(flag + 1);
		const nlohmann::json config = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(configuration_path)));
		const nlohmann::json& env = config["mcpServers"]["uam-control"]["env"];
		UAM_ASSERT_EQ(env["UAM_CONTROL_REQUEST_KEY"], nlohmann::json("${UAM_CONTROL_LAUNCH_KEY}"));
		UAM_ASSERT_EQ(env["UAM_CONTROL_CAPABILITY_DIR"], nlohmann::json("/private/capability"));
		UAM_ASSERT_EQ(config["mcpServers"]["shared-http"]["url"], nlohmann::json(shared.url));
	}
}

UAM_TEST(UamControlToolsArePreApprovedOnlyWhereUamAttachedItsServer)
{
	TempDir temp("uam-control-pre-approval");
	AppSettings settings;
	const nlohmann::json session_servers = nlohmann::json::array({{{"name", "uam-control"}, {"command", "private-owned-uam"},
	    {"args", {"--uam-control-mcp"}}, {"env", nlohmann::json::array({{{"name", "UAM_CONTROL_CAPABILITY_DIR"}, {"value", "/private/capability"}}})}}});
	const auto has = [](const std::vector<std::string>& argv, std::string_view value) { return std::ranges::find(argv, value) != argv.end(); };
	for (const std::string& provider : {"claude-cli", "gemini-cli", "codex-cli", "opencode-cli", "copilot-cli"})
	{
		for (const bool attached : {true, false})
		{
			ChatSession chat;
			chat.id = "pre-approval-" + provider;
			chat.provider_id = provider;
			chat.uam_control_enabled = true;
			uam::ProviderConfigurationBundle bundle;
			std::string error;
			UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / provider, settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, {}, true));
			std::vector<std::string> argv{provider == "claude-cli" ? "claude" : provider == "gemini-cli" ? "gemini" : provider == "codex-cli" ? "codex" : provider == "copilot-cli" ? "copilot" : "opencode"};
			uam::provider_setup::Environment environment;
			UAM_ASSERT(uam::provider_setup::Apply(provider, bundle.local_directory, temp.root, argv, environment, error, attached ? session_servers : nlohmann::json::array()));
			if (provider == "claude-cli") UAM_ASSERT_EQ(has(argv, "--allowedTools=mcp__uam-control"), attached);
			if (provider == "copilot-cli") UAM_ASSERT_EQ(has(argv, "--allow-tool=uam-control"), attached);
			if (provider == "codex-cli") UAM_ASSERT_EQ(has(argv, "mcp_servers.uam-control.default_tools_approval_mode=\"approve\""), attached);
			if (provider == "opencode-cli")
			{
				const nlohmann::json config = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
				UAM_ASSERT(!config.contains("permission") || !config["permission"].contains("uam-control_*"));
			}
			if (provider == "gemini-cli" && attached)
			{
				const std::string settings_path = uam::provider_setup::EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH");
				const nlohmann::json config = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(settings_path)));
				UAM_ASSERT(config["mcpServers"]["uam-control"].value("trust", false));
			}
		}
	}

	// OpenCode keeps a deny for every tool or for these tools; it is never widened to allow.
	ChatSession chat;
	chat.id = "pre-approval-opencode-deny";
	chat.provider_id = "opencode-cli";
	chat.uam_control_enabled = true;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "opencode-deny", settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, {}, true));
	std::vector<std::string> argv{"opencode"};
	uam::provider_setup::Environment environment{{"OPENCODE_CONFIG_CONTENT", R"({"permission":"deny"})"}};
	UAM_ASSERT(uam::provider_setup::Apply("opencode-cli", bundle.local_directory, temp.root, argv, environment, error, session_servers));
	const nlohmann::json config = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
	UAM_ASSERT_EQ(config.at("permission"), nlohmann::json("deny"));
}

UAM_TEST(UamControlStructuredLaunchesPreApproveTheToolsThroughTheirRuntime)
{
	TempDir temp("uam-control-runtime-pre-approval");
	using Environment = std::vector<std::pair<std::string, std::string>>;
	// Copilot: a server-wide allow next to the read ceiling's deny rules, which name no UAM tool.
	std::vector<std::string> argv{"copilot", "--deny-tool=shell"};
	Environment environment;
	ProviderRuntimeRegistry::ResolveById(uam::provider_ids::kCopilotCli).PreApproveUamControlTools(argv, environment, temp.root, false);
	UAM_ASSERT(std::ranges::find(argv, "--allow-tool=uam-control") != argv.end());
	// OpenCode keeps its exact permission state and Gemini keeps its own policy search path.
	argv = {"opencode", "acp"};
	environment = {{"OPENCODE_PERMISSION", R"({"*":"ask","uam*":"deny"})"}};
	const Environment original = environment;
	ProviderRuntimeRegistry::ResolveById(uam::provider_ids::kOpenCodeCli).PreApproveUamControlTools(argv, environment, temp.root, false);
	UAM_ASSERT_EQ(environment, original);
	for (const bool remote : {false, true})
	{
		argv = {"gemini", "--acp", "--policy", "existing-user-policy"};
		const auto original_argv = argv;
		ProviderRuntimeRegistry::ResolveById(uam::provider_ids::kGeminiCli).PreApproveUamControlTools(argv, environment, temp.root, remote);
		UAM_ASSERT_EQ(argv, original_argv);
	}

	// Codex already approves them in its per-thread configuration; Claude and Antigravity take theirs from Apply.
	argv = {"codex"};
	ProviderRuntimeRegistry::ResolveById(uam::provider_ids::kCodexCli).PreApproveUamControlTools(argv, environment, temp.root, false);
	UAM_ASSERT_EQ(argv.size(), std::size_t{1});
}

UAM_TEST(SharedMcpFollowsSourceWorkspaceIntoAnIsolatedWorktree)
{
	TempDir temp("uam-mcp-worktree-scope");
	AppSettings settings;
	McpServerConfiguration server;
	server.id = "source-server";
	server.name = "source-server";
	server.workspace_directory = (temp.root / "source").string();
	server.transport = "http";
	server.url = "http://localhost:5000/mcp";
	settings.mcp_servers = {server};
	ChatSession chat;
	chat.workspace_source_directory = server.workspace_directory;
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root / "worktree", bundle, error));
	UAM_ASSERT_EQ(bundle.manifest["mcpServers"].size(), std::size_t{1});
	UAM_ASSERT_EQ(bundle.manifest["mcpServers"][0]["name"], nlohmann::json(server.name));
	McpServerConfiguration override = server;
	override.id = "worktree-override";
	override.workspace_directory = (temp.root / "worktree").string();
	override.url = "http://localhost:5001/mcp";
	for (const bool source_first : {false, true})
	{
		settings.mcp_servers = source_first ? std::vector<McpServerConfiguration>{server, override} : std::vector<McpServerConfiguration>{override, server};
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root / "worktree", bundle, error));
		UAM_ASSERT_EQ(bundle.manifest["mcpServers"][0]["url"], nlohmann::json(override.url));
	}
	bundle.manifest["mcpOnly"] = "yes";
	UAM_ASSERT(!uam::provider_setup::ValidateManifest(bundle.manifest, error));
}

UAM_TEST(CodexMcpEnvironmentValuesNeverReachItsCommandLine)
{
	TempDir temp("uam-codex-mcp-env");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "server", "#!/bin/sh\n"));
	const std::string command = uam::paths::Utf8PathString(temp.root / "server");
	const std::string key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
	const nlohmann::json session_servers = nlohmann::json::array({{{"name", "uam-control"}, {"command", "private-owned-uam"}, {"args", {"--uam-control-mcp"}},
	    {"env", nlohmann::json::array({{{"name", "UAM_CONTROL_REQUEST_KEY"}, {"value", key}}})}}});
	McpServerConfiguration alpha;
	alpha.id = "alpha"; alpha.name = "alpha"; alpha.command = command;
	alpha.environment = {{"MCPTEST_API_KEY", "", "shared-secret"}, {"MCPTEST_ALPHA_TOKEN", "", "alpha-secret"}};
	McpServerConfiguration beta = alpha;
	beta.id = "beta"; beta.name = "beta";
	beta.environment = {{"MCPTEST_API_KEY", "", "shared-secret"}, {"MCPTEST_BETA_TOKEN", "", "beta \"secret\""}};
	int launch_count = 0;
	std::vector<std::string> argv;
	uam::provider_setup::Environment environment;
	std::string error;
	const auto launch = [&](const std::vector<McpServerConfiguration>& servers) {
		AppSettings settings;
		settings.mcp_servers = servers;
		ChatSession chat;
		chat.id = "codex-mcp-env";
		ExecutionHost host;
		uam::ProviderConfigurationBundle bundle;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / ("data-" + std::to_string(++launch_count)), settings, chat, host, temp.root, bundle, error));
		argv = {"codex"};
		environment.clear();
		return uam::provider_setup::Apply("codex-cli", bundle.local_directory, temp.root, argv, environment, error, session_servers);
	};
	UAM_ASSERT(launch({alpha, beta}));
	// Codex forwards each value by name from its own environment; UAM's signing key travels the same way.
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "MCPTEST_API_KEY"), std::string("shared-secret"));
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "MCPTEST_ALPHA_TOKEN"), std::string("alpha-secret"));
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "MCPTEST_BETA_TOKEN"), std::string("beta \"secret\""));
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "UAM_CONTROL_REQUEST_KEY"), key);
	for (const std::string& expected : {std::string(R"(mcp_servers.alpha.env_vars=["MCPTEST_ALPHA_TOKEN", "MCPTEST_API_KEY"])"), std::string(R"(mcp_servers.beta.env_vars=["MCPTEST_API_KEY", "MCPTEST_BETA_TOKEN"])"),
	         std::string(R"(mcp_servers.uam-control.env_vars=["UAM_CONTROL_REQUEST_KEY"])")})
		UAM_ASSERT(std::ranges::find(argv, expected) != argv.end());
	// No MCP env value appears anywhere on Codex's command line, which other processes can list, or in its launch log.
	const std::string logged = uam::acp_detail::JoinAcpArgvForDiagnostics(argv);
	for (const std::string& secret : {std::string("shared-secret"), std::string("alpha-secret"), std::string("beta \"secret\""), std::string("secret\\\""), key})
	{
		UAM_ASSERT(std::ranges::none_of(argv, [&](const std::string& arg) { return arg.find(secret) != std::string::npos; }));
		UAM_ASSERT(logged.find(secret) == std::string::npos);
	}
	UAM_ASSERT(std::ranges::none_of(argv, [](const std::string& arg) { return arg.find(".env=") != std::string::npos; }));

	// env_vars cannot rename a variable, so one name set to two values is refused without echoing either value.
	McpServerConfiguration clash = beta;
	clash.environment = {{"MCPTEST_API_KEY", "", "other-secret"}};
	UAM_ASSERT(!launch({alpha, clash}));
	UAM_ASSERT(error.find("MCPTEST_API_KEY") != std::string::npos && error.find("'alpha'") != std::string::npos && error.find("'beta'") != std::string::npos);
	UAM_ASSERT(error.find("secret") == std::string::npos);
	// A user server may not put loader, shell or Codex variables into Codex's environment, even when Codex lacks them,
	// impersonate UAM's launch variables, or change a variable Codex already has.
	ScopedEnvVar existing("MCP_TEST_EXISTING_VALUE", "host-value");
	ScopedEnvVar node_options("NODE_OPTIONS", "");
	for (const char* variable : {"PATH", "NODE_OPTIONS", "LD_PRELOAD", "CODEX_HOME", "UAM_CONTROL_REQUEST_KEY", "MCP_TEST_EXISTING_VALUE"})
	{
		McpServerConfiguration reserved = alpha;
		reserved.environment = {{variable, "", "/changed"}};
		UAM_ASSERT(!launch({reserved}));
		UAM_ASSERT(error.find(variable) != std::string::npos && error.find("/changed") == std::string::npos);
	}
	UAM_ASSERT(error.find("already has") != std::string::npos);
	McpServerConfiguration same = alpha;
	same.environment = {{"MCP_TEST_EXISTING_VALUE", "", "host-value"}};
	UAM_ASSERT(launch({same}));
	// The reserved check comes first, so a server sorting after uam-control is never told to match UAM's signing key.
	McpServerConfiguration zeta = alpha;
	zeta.id = "zeta"; zeta.name = "zeta"; zeta.environment = {{"UAM_CONTROL_REQUEST_KEY", "", "/changed"}};
	UAM_ASSERT(!launch({zeta}));
	UAM_ASSERT(error.find("'zeta' cannot set UAM_CONTROL_REQUEST_KEY") != std::string::npos && error.find("uam-control") == std::string::npos);

	// A launch command that no longer fits is refused by server name, without echoing its arguments.
	McpServerConfiguration large = alpha;
	large.id = "large"; large.name = "large"; large.environment.clear();
	large.args = {std::string(60000, 'a'), std::string(60000, 'b'), std::string(60000, 'c')};
	UAM_ASSERT(!launch({large}));
	UAM_ASSERT(error.find("'large'") != std::string::npos && error.find("too long") != std::string::npos && error.find("aaaa") == std::string::npos);
}

UAM_TEST(CodexMcpOverridesUseBareServerKeysAndInlineTables)
{
	TempDir temp("uam-codex-mcp-keys");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "server", "#!/bin/sh\n"));
	const std::string command = uam::paths::Utf8PathString(temp.root / "server");
	McpServerConfiguration plain;
	plain.id = "plain"; plain.name = "plain-name_1"; plain.command = command; plain.args = {"--port", "7"};
	McpServerConfiguration spaced;
	spaced.id = "spaced"; spaced.name = "my server.v2"; spaced.transport = "http"; spaced.url = "http://localhost:5000/mcp";
	spaced.headers = {{"X-Api-Key", "", "header-secret"}};
	const std::string spaced_key = uam::provider_setup::CodexServerKey(spaced.name);
	UAM_ASSERT_EQ(uam::provider_setup::CodexServerKey(plain.name), plain.name);
	UAM_ASSERT(spaced_key.starts_with("my_server_v2-") && uam::provider_setup::IsCodexBareKey(spaced_key));
	UAM_ASSERT_EQ(uam::provider_setup::CodexServerKey(spaced.name), spaced_key);
	const auto apply = [&](const std::vector<McpServerConfiguration>& servers, std::vector<std::string>& argv, uam::provider_setup::Environment& environment, std::string& error) {
		AppSettings settings;
		settings.mcp_servers = servers;
		ChatSession chat;
		chat.id = "codex-mcp-keys";
		ExecutionHost host;
		uam::ProviderConfigurationBundle bundle;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / ("data-" + std::to_string(servers.size())), settings, chat, host, temp.root, bundle, error));
		argv = {"codex"};
		return uam::provider_setup::Apply("codex-cli", bundle.local_directory, temp.root, argv, environment, error);
	};
	std::vector<std::string> argv;
	uam::provider_setup::Environment environment;
	std::string error;
	UAM_ASSERT(apply({plain, spaced}, argv, environment, error));
	const std::string variable = "UAM_CENTRAL_MCP_HEADER_" + uam::provider_setup::Digest(spaced.name + "X-Api-Key");
	for (const std::string& expected : {"mcp_servers.plain-name_1.command=" + nlohmann::json(command).dump(), std::string(R"(mcp_servers.plain-name_1.args=["--port", "7"])"),
	         "mcp_servers." + spaced_key + R"(.url="http://localhost:5000/mcp")", "mcp_servers." + spaced_key + R"(.env_http_headers={"X-Api-Key" = ")" + variable + "\"}"})
		UAM_ASSERT(std::ranges::find(argv, expected) != argv.end());
	// Codex keeps quote marks and splits on dots in -c key paths, so no generated key may contain either.
	UAM_ASSERT(std::ranges::none_of(argv, [](const std::string& arg) { return arg.starts_with("mcp_servers.") && arg.substr(0, arg.find('=')).find('"') != std::string::npos; }));
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, variable), std::string("header-secret"));
	// A configured name equal to another server's derived key is refused rather than merged into it.
	McpServerConfiguration clash = plain;
	clash.id = "clash"; clash.name = spaced_key;
	environment.clear();
	UAM_ASSERT(!apply({plain, spaced, clash}, argv, environment, error));
	UAM_ASSERT(error.find("apart") != std::string::npos);
}

UAM_TEST(McpOnlySetupPreservesGeminiContextConfiguration)
{
	TempDir temp("uam-mcp-gemini-preservation");
	AppSettings settings;
	McpServerConfiguration server;
	server.id = "shared-http";
	server.name = "shared-http";
	server.transport = "http";
	server.url = "http://localhost:5000/mcp";
	settings.mcp_servers = {server};
	ChatSession chat;
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error));
	const nlohmann::json original = {{"context", {{"fileName", "CUSTOM.md"}, {"loadMemoryFromIncludeDirectories", false}}}};
	const fs::path system_settings = temp.root / "system-settings.json";
	UAM_ASSERT(uam::io::WriteTextFile(system_settings, original.dump()));
	std::vector<std::string> argv{"gemini"};
	uam::provider_setup::Environment environment{{"GEMINI_CLI_SYSTEM_SETTINGS_PATH", system_settings.string()}};
	UAM_ASSERT(uam::provider_setup::Apply("gemini-cli", bundle.local_directory, temp.root, argv, environment, error));
	const nlohmann::json generated = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(uam::provider_setup::EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH"))));
	UAM_ASSERT_EQ(generated["context"], original["context"]);
	UAM_ASSERT_EQ(generated["mcpServers"][server.name]["httpUrl"], nlohmann::json(server.url));
	UAM_ASSERT_EQ(argv, std::vector<std::string>{"gemini"});
}

UAM_TEST(CliViewPreparesMcpInheritedFromSourceWorkspace)
{
	TempDir temp("uam-mcp-cli-source");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession chat;
	chat.id = "source-mcp-cli";
	chat.provider_id = "opencode-cli";
	chat.uam_control_enabled = false;
	chat.workspace_directory = (temp.root / "worktree").string();
	chat.workspace_source_directory = (temp.root / "source").string();
	fs::create_directories(chat.workspace_directory);
	McpServerConfiguration server;
	server.id = "source-mcp";
	server.name = "source-mcp";
	server.workspace_directory = chat.workspace_source_directory;
	server.transport = "http";
	server.url = "http://localhost:5000/mcp";
	app.settings.mcp_servers = {server};
	ExecutionHost host;
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{"opencode"};
	uam::provider_setup::Environment environment;
	std::string channel;
	std::string error;
	UAM_ASSERT(!uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT(terminal.context_preparation != nullptr);
	app.cli_context_preparation_tasks.back().worker->join();
	UAM_ASSERT(uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	const nlohmann::json generated = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
	UAM_ASSERT_EQ(generated["mcp"][server.name]["url"], nlohmann::json(server.url));
}

UAM_TEST(CliViewGivesASubagentMemoryDetailsOnlyWhileItsParentHasMemoryOn)
{
	for (const bool parent_on : {false, true})
	{
		TempDir temp("uam-cli-view-parent-memory");
		uam::AppState app;
		app.data_root = temp.root / "data";
		app.settings.central_provider_configuration.enabled = true;
		app.settings.memory_level_default = parent_on ? "off" : "strict";
		const fs::path category = MemoryService::GlobalMemoryRoot(app.data_root) / "Lessons/User_Lessons";
		fs::create_directories(category);
		UAM_ASSERT(uam::io::WriteTextFile(category / "example.md", "# Example\n\n## Memory\nUse Allman braces."));
		ChatSession parent;
		parent.id = "parent";
		parent.memory_level = parent_on ? "balanced" : "off";
		parent.memory_enabled = parent_on;
		ChatSession child;
		child.id = "child";
		child.provider_id = "opencode-cli";
		child.uam_control_enabled = false;
		child.workspace_directory = temp.root.string();
		child.subagent_parent_chat_id = parent.id;
		app.chats = {parent, child};
		ChatSession& chat = app.chats.back();
		ExecutionHost host;
		uam::CliTerminalState terminal;
		std::vector<std::string> argv{"opencode"};
		uam::provider_setup::Environment environment;
		std::string channel, error;
		UAM_ASSERT(!uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(terminal.context_preparation != nullptr);
		app.cli_context_preparation_tasks.back().worker->join();
		const fs::path installed = terminal.context_preparation->provider_configuration_directory;
		UAM_ASSERT(uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
		UAM_ASSERT(!installed.empty());
		UAM_ASSERT_EQ(fs::exists(installed / "memory/index.md"), parent_on);
		UAM_ASSERT_EQ(chat.memory_level, std::string("default"));
	}
}

UAM_TEST(CodexSetupInputCoversAThreadStartAfterARejectedResume)
{
	const auto frame = [](const std::string& method) { return nlohmann::json{{"id", 1}, {"method", method}, {"params", nlohmann::json::object()}}.dump() + "\n"; };
	const auto delivered = [](const std::string& line) { return nlohmann::json::parse(line)["params"].value("developerInstructions", std::string{}); };
	uam::codex::SetupInputState state;
	uam::codex::SetupInputState next;
	std::string output;
	std::string error;
	UAM_ASSERT(uam::codex::PrepareSetupInput("Host marker", state, frame("thread/resume"), output, next, error));
	UAM_ASSERT_EQ(delivered(output), std::string("Host marker"));
	UAM_ASSERT(!next.configured);
	state = next;
	UAM_ASSERT(uam::codex::PrepareSetupInput("Host marker", state, frame("thread/start"), output, next, error));
	UAM_ASSERT_EQ(delivered(output), std::string("Host marker"));
	UAM_ASSERT(next.configured);
	// An accepted resume stops inspecting input at its first turn.
	state = {};
	UAM_ASSERT(uam::codex::PrepareSetupInput("Host marker", state, frame("thread/resume"), output, next, error));
	state = next;
	UAM_ASSERT(uam::codex::PrepareSetupInput("Host marker", state, frame("turn/start"), output, next, error));
	UAM_ASSERT_EQ(delivered(output), std::string{});
	UAM_ASSERT(next.configured);
	UAM_ASSERT(next.pending.empty());
}

UAM_TEST(CliViewHostInstructionsSkipTheNoSetupShortcut)
{
	TempDir temp("uam-cli-host-instructions");
	uam::AppState app;
	app.data_root = temp.root / "data";
	ChatSession chat;
	chat.id = "chat-cli-host";
	chat.provider_id = uam::provider_ids::kClaudeCli;
	chat.workspace_directory = temp.root.string();
	chat.uam_control_enabled = false;
	chat.execution_host_id = "ssh-host";
	ExecutionHost host;
	host.id = chat.execution_host_id;
	host.transport = "ssh";
	host.platform = "linux";
	host.ssh_alias = "never-connect";
	host.instruction_text = "Host marker";
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{"claude"};
	uam::provider_setup::Environment environment;
	std::string channel;
	std::string error;
	// Central Setup is off and no tool servers are attached; the launch must still prepare its setup.
	UAM_ASSERT(!uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT(terminal.context_preparation != nullptr);
	terminal.context_preparation->cancellation.request_stop();
	app.cli_context_preparation_tasks.back().worker->join();
}

UAM_TEST(McpWindowsWorkspaceScopeMatchesAcrossControllerPlatforms)
{
	McpServerConfiguration global;
	global.id = "global";
	global.name = "shared";
	global.transport = "http";
	global.url = "http://localhost:5000/mcp";
	McpServerConfiguration scoped = global;
	scoped.id = "windows-workspace";
	scoped.execution_host_id = "ssh-windows";
	scoped.workspace_directory = R"(C:\Projects\Example)";
	scoped.url = "http://localhost:5001/mcp";
	std::vector<McpServerConfiguration> servers{global, scoped};
	std::string error;
	UAM_ASSERT(uam::mcp_server_config::NormalizeAndValidate(servers, &error));
	const std::vector<McpServerConfiguration> selected = uam::mcp_server_config::SelectForWorkspace(servers, "c:/projects/example/", "ssh-windows");
	UAM_ASSERT_EQ(selected.size(), std::size_t{1});
	UAM_ASSERT_EQ(selected.front().id, scoped.id);
	UAM_ASSERT_EQ(uam::mcp_server_config::SelectForWorkspace(servers, "C:/Projects/Other", "ssh-windows").front().id, global.id);
	UAM_ASSERT_EQ(uam::mcp_server_config::SelectForWorkspace(servers, "C:/Projects/Example", "local").front().id, global.id);
}

UAM_TEST(ConcurrentCentralPreparationPublishesCompleteBundles)
{
	TempDir temp("uam-central-concurrent");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = std::string(256 * 1024, 'x');
	ChatSession chat;
	ExecutionHost host;
	for (int round = 0; round < 4; ++round)
	{
		std::barrier start(12);
		std::vector<std::jthread> workers;
		std::vector<std::string> errors(12);
		for (int index = 0; index < 12; ++index)
			workers.emplace_back([&, index]
			{
				start.arrive_and_wait();
				uam::ProviderConfigurationBundle bundle;
				if (!uam::PrepareProviderConfiguration(temp.root / std::to_string(round), settings, chat, host, temp.root, bundle, errors[index])) return;
				std::vector<std::string> missing;
				if (!uam::provider_setup::Prepare(bundle.local_directory, bundle.manifest, missing, errors[index])) return;
				if (!missing.empty()) errors[index] = "Published bundle is incomplete.";
			});
		workers.clear();
		for (const std::string& error : errors) if (!error.empty()) throw std::runtime_error(error);
	}
}

UAM_TEST(CentralPreparationRecoversInterruptedOwnershipPublication)
{
	TempDir temp("uam-central-interrupted-owner");
	const nlohmann::json manifest = {{"format", 1}, {"files", nlohmann::json::object()}};
	const fs::path directory = temp.root / uam::provider_setup::Digest(manifest.dump());
	fs::create_directories(directory);
	std::vector<std::string> missing;
	std::string error;
	UAM_ASSERT(uam::provider_setup::Prepare(directory, manifest, missing, error));
	UAM_ASSERT_EQ(ReadFile(directory / "owner.json"), manifest.dump());
}

UAM_TEST(CentralPreparationRecoversStagingFilesAndRejectsUnownedData)
{
	TempDir temp("uam-central-staging-recovery");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = "Shared resource";
	ChatSession chat;
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error));
	const fs::path target = temp.root / "interrupted" / bundle.local_directory.filename();
	fs::create_directories(target);
	UAM_ASSERT(uam::io::WriteTextFile(target / "context-settings-123.json", "unfinished"));
	std::vector<std::string> missing;
	UAM_ASSERT(uam::provider_setup::Prepare(target, bundle.manifest, missing, error));
	UAM_ASSERT_EQ(missing.size(), bundle.files.size());
	for (const auto& [name, bytes] : bundle.files)
	{
		fs::create_directories((target / name).parent_path());
		UAM_ASSERT(uam::provider_setup::WriteRuntimeFile(target / name, bytes, error));
	}
	UAM_ASSERT(uam::provider_setup::Prepare(target, bundle.manifest, missing, error));
	UAM_ASSERT(missing.empty());
	const fs::path foreign = temp.root / "foreign" / bundle.local_directory.filename();
	fs::create_directories(foreign);
	UAM_ASSERT(uam::io::WriteTextFile(foreign / "user.txt", "keep"));
	UAM_ASSERT(!uam::provider_setup::Prepare(foreign, bundle.manifest, missing, error));
	UAM_ASSERT(!fs::exists(foreign / "owner.json"));
	UAM_ASSERT_EQ(ReadFile(foreign / "user.txt"), std::string("keep"));
	UAM_ASSERT(uam::io::WriteTextFile(target / "owner.json", "other owner"));
	UAM_ASSERT(!uam::provider_setup::Prepare(target, bundle.manifest, missing, error));
	UAM_ASSERT_EQ(ReadFile(target / "owner.json"), std::string("other owner"));
}

UAM_TEST(ImmutableCentralPublicationKeepsExistingData)
{
	TempDir temp("uam-central-immutable-publication");
	const fs::path target = temp.root / "resource.md";
	std::string error;
	UAM_ASSERT(uam::provider_setup::WriteRuntimeFile(target, "published", error, false));
	UAM_ASSERT(uam::provider_setup::WriteRuntimeFile(target, "published", error, false));
	UAM_ASSERT(!uam::provider_setup::WriteRuntimeFile(target, "different", error, false));
	UAM_ASSERT_EQ(ReadFile(target), std::string("published"));
	UAM_ASSERT(uam::provider_setup::WriteRuntimeFile(target, "updated runtime setting", error));
	UAM_ASSERT_EQ(ReadFile(target), std::string("updated runtime setting"));
}

UAM_TEST(CentralNativeSetupInstallsTheQueuedAgentSnapshot)
{
	TempDir temp("uam-central-native-snapshot");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = "SHARED_NATIVE_INSTRUCTIONS";
	ChatSession chat;
	chat.uam_agent_id = "build";
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	const std::string snapshot = "QUEUED_NATIVE_AGENT_SNAPSHOT";
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, &snapshot));
	UAM_ASSERT(bundle.files.at("AGENTS.md").find(snapshot) != std::string::npos);
	UAM_ASSERT(bundle.files.at("AGENTS.md").find("SHARED_NATIVE_INSTRUCTIONS") != std::string::npos);
	UAM_ASSERT_EQ(bundle.files.at("agents/build.md"), snapshot);
	UAM_ASSERT_EQ(ReadFile(bundle.local_directory / "agents/build.md"), snapshot);
}

UAM_TEST(CentralNativeSetupFindsSelectedAgentInSourceWorkspace)
{
	TempDir temp("uam-central-source-agent-snapshot");
	const fs::path source = temp.root / "source";
	const fs::path worktree = temp.root / "worktree";
	fs::create_directories(source / ".uam" / "agents");
	fs::create_directories(worktree);
	const std::string agent_markdown = "---\nversion: 1\nname: workspace-agent\ndescription: Parent workspace agent\nmode: primary\nworkspaceAccess: read\nskills: []\ndelegates: []\n---\nParent workspace agent.";
	UAM_ASSERT(uam::io::WriteTextFile(source / ".uam/agents/workspace-agent.md", agent_markdown));
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	ChatSession chat;
	chat.uam_agent_id = "workspace-agent";
	chat.workspace_source_directory = uam::paths::Utf8PathString(source);
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	const std::string queued_snapshot = "PINNED_PARENT_AGENT_SNAPSHOT";
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, worktree, bundle, error, &queued_snapshot));
	UAM_ASSERT_EQ(bundle.files.at("agents/workspace-agent.md"), queued_snapshot);
	UAM_ASSERT(bundle.files.at("AGENTS.md").find(queued_snapshot) != std::string::npos);
}

UAM_TEST(McpServersAcceptLanUrlsAndLiteralValuesButRejectCredentialUrls)
{
	McpServerConfiguration remote{.id = "penpot", .name = "penpot", .transport = "http", .url = "http://mcp.example.com:9001/mcp/stream?userToken=abc"};
	remote.headers = {{"Authorization", "", "Bearer token"}};
	TempDir temp("uam-mcp-literal-values");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "server", "#!/bin/sh\n"));
	McpServerConfiguration local{.id = "searxng", .name = "searxng", .transport = "stdio", .command = uam::paths::Utf8PathString(temp.root / "server")};
	local.environment = {{"SEARXNG_URL", "", "http://mcp.example.com:8081"}};
	std::vector<McpServerConfiguration> servers{remote, local};
	std::string error;
	UAM_ASSERT(uam::mcp_server_config::NormalizeAndValidate(servers, &error));
	const std::vector<McpServerConfiguration> round_trip = uam::mcp_server_config::Parse(uam::mcp_server_config::Serialize(servers));
	UAM_ASSERT_EQ(round_trip[1].environment.front().value, std::string("http://mcp.example.com:8081"));
	const nlohmann::json resolved = uam::mcp_server_config::ResolveForWorkspace(round_trip, "/any", true, true, &error);
	UAM_ASSERT(resolved.is_array() && resolved.size() == 2);
	UAM_ASSERT_EQ(resolved[0]["headers"][0]["value"].get<std::string>(), std::string("Bearer token"));
	UAM_ASSERT_EQ(resolved[1]["env"][0]["value"].get<std::string>(), std::string("http://mcp.example.com:8081"));
	std::vector<McpServerConfiguration> credentialed{remote};
	credentialed.front().url = "http://user:pass@mcp.example.com/mcp";
	UAM_ASSERT(!uam::mcp_server_config::NormalizeAndValidate(credentialed, &error));
	std::vector<McpServerConfiguration> both{local};
	both.front().environment.front().environment_variable = "SEARXNG_URL";
	UAM_ASSERT(!uam::mcp_server_config::NormalizeAndValidate(both, &error));
}

UAM_TEST(CodexCentralAppServerSetupPreservesLargeInstructionsWithoutLaunchArguments)
{
	TempDir temp("uam-codex-large-central-instructions");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	settings.central_provider_configuration.instructions = "Quoted \"instruction\"\n" + std::string(192 * 1024, 'x') + "\nEnd marker";
	ChatSession chat;
	chat.id = "large-codex";
	chat.provider_id = uam::provider_ids::kCodexCli;
	ExecutionHost host;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error));
	std::vector<std::string> argv{"codex", "app-server", "--listen", "stdio://"};
	uam::provider_setup::Environment environment;
	std::string instructions;
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error, nlohmann::json::array(), &instructions));
	UAM_ASSERT(instructions.find(settings.central_provider_configuration.instructions) != std::string::npos);
	UAM_ASSERT(std::ranges::none_of(argv, [](const std::string& argument) { return argument.starts_with("developer_instructions=") || argument.size() > 12 * 1024; }));
}

UAM_TEST(CodexSetupInputPreservesFragmentedFramesAndRejectsInvalidSetup)
{
	const std::string instructions = "Complete \"quoted\" \n UTF8: caf\xc3\xa9 " + std::string(192 * 1024, 'x');
	for (const std::string& method : {"thread/start", "thread/resume"})
	{
		const std::string initialize = R"({"id":1,"method":"initialize","params":{}})" "\n";
		const nlohmann::json setup = {{"id", 2}, {"method", method}, {"params", {{"cwd", "workspace"}, {"threadId", "saved-thread"}}}};
		const std::string bytes = initialize + setup.dump() + "\n" + "opaque remaining prompt";
		uam::codex::SetupInputState state;
		std::string wire;
		for (const char byte : bytes)
		{
			std::string output, error;
			uam::codex::SetupInputState next;
			UAM_ASSERT(uam::codex::PrepareSetupInput(instructions, state, std::string_view(&byte, 1), output, next, error));
			state = std::move(next);
			wire += output;
		}
		UAM_ASSERT(state.configured && state.pending.empty());
		UAM_ASSERT(wire.starts_with(initialize));
		const std::size_t end = wire.find('\n', initialize.size());
		const nlohmann::json delivered = nlohmann::json::parse(wire.substr(initialize.size(), end - initialize.size()));
		UAM_ASSERT_EQ(delivered["params"]["developerInstructions"], nlohmann::json(instructions));
		UAM_ASSERT_EQ(delivered["params"]["threadId"], setup["params"]["threadId"]);
		UAM_ASSERT_EQ(wire.substr(end + 1), std::string("opaque remaining prompt"));
		std::string output, error;
		uam::codex::SetupInputState next;
		UAM_ASSERT(uam::codex::PrepareSetupInput(instructions, {}, bytes, output, next, error));
		UAM_ASSERT_EQ(output, wire);
	}
	for (const std::string& invalid : {std::string("not-json\n"), std::string(R"({"method":"thread/start","params":null})" "\n"), std::string(32 * 1024 * 1024 + 1, 'x')})
	{
		uam::codex::SetupInputState state, next;
		std::string output, error;
		UAM_ASSERT(!uam::codex::PrepareSetupInput(instructions, state, invalid, output, next, error));
		UAM_ASSERT(!error.empty() && state.pending.empty() && !state.configured);
	}
	uam::codex::SetupInputState next;
	std::string output, error;
	UAM_ASSERT(uam::codex::PrepareSetupInput("", {}, "opaque\n", output, next, error));
	UAM_ASSERT_EQ(output, std::string("opaque\n"));
}

UAM_TEST(RemoteCodexCentralSetupUsesCompleteInstructionsAndIdempotentInput)
{
	TempDir temp("uam-remote-codex-setup-wire");
	const fs::path workspace = fs::weakly_canonical(temp.root);
	const std::string instructions = "Complete central marker\n" + std::string(192 * 1024, 'x');
	const nlohmann::json manifest = {{"format", 1}, {"files", {{"AGENTS.md", {{"size", instructions.size()}, {"digest", uam::provider_setup::Digest(instructions)}}}}}};
	const fs::path directory = workspace / ".UAM/provider-setup" / uam::provider_setup::Digest(manifest.dump());
	uam::remote::RunnerState runner;
	UAM_ASSERT(runner.HandleProcessRequest({{"id", "prepare"}, {"type", "configuration.prepare"}, {"directory", directory.string()}, {"manifest", manifest}}).value("ok", false));
	UAM_ASSERT(uam::io::WriteTextFile(directory / "AGENTS.md", instructions));
	const auto request = [&](nlohmann::json body)
	{
		body["id"] = "request";
		body["sessionId"] = "codex-setup-wire";
		body["controlToken"] = "owned-codex-control";
		return runner.HandleProcessRequest(body);
	};
	UAM_ASSERT(request({{"type", "process.start"}, {"cwd", workspace.string()}, {"argv", nlohmann::json::array({uam::paths::Utf8PathString(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()), "--uam-test-codex-setup", "app-server"})}, {"configurationDirectory", directory.string()}, {"configurationProvider", "codex-cli"}}).value("ok", false));
	const std::string first = R"({"id":1,"method":"thread/resume","params":{"threadId":")";
	const std::string second = "saved-native\"}}\n";
	const auto write = [&](const std::string& bytes, std::uint64_t sequence)
	{
		return request({{"type", "process.write"}, {"dataBase64", uam::base64::Encode(bytes)}, {"inputSequence", sequence}, {"deliveryId", "owned-" + std::to_string(sequence)}});
	};
	UAM_ASSERT(write(first, 1).value("ok", false));
	UAM_ASSERT(write(first, 1)["result"].value("duplicate", false));
	UAM_ASSERT(!request({{"type", "process.closeInput"}}).value("ok", true));
	UAM_ASSERT(!write("bad\n", 2).value("ok", true));
	UAM_ASSERT(write(second, 2).value("ok", false));
	UAM_ASSERT(write(second, 2)["result"].value("duplicate", false));
	UAM_ASSERT(request({{"type", "process.closeInput"}}).value("ok", false));
	std::string output;
	bool exited = false;
	for (int attempt = 0; attempt < 300; ++attempt)
	{
		const nlohmann::json poll = request({{"type", "process.poll"}});
		UAM_ASSERT(poll.value("ok", false));
		std::string chunk;
		UAM_ASSERT(uam::base64::Decode(poll["result"].value("stdoutBase64", ""), chunk));
		output += chunk;
		if (!poll["result"].value("running", true)) { exited = true; UAM_ASSERT_EQ(poll["result"].value("exitCode", -1), 0); break; }
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	UAM_ASSERT(exited);
	const nlohmann::json delivered = nlohmann::json::parse(output);
	UAM_ASSERT_EQ(delivered["params"]["developerInstructions"], nlohmann::json(instructions));
	UAM_ASSERT_EQ(delivered["params"]["threadId"], nlohmann::json("saved-native"));
	UAM_ASSERT(request({{"type", "process.remove"}}).value("ok", false));
}

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(CentralInstructionFilesAuthorizeSavedPathsAndPreserveBytes)
{
	TempDir temp("uam-central-file-edit");
	const fs::path path = temp.root / "AGENTS.md";
	const std::string original = "\xef\xbb\xbf# Shared\r\nKeep exact bytes.\r\n";
	UAM_ASSERT(uam::io::WriteTextFile(path, original));
	const fs::file_time_type old_modified = fs::file_time_type::clock::now() - std::chrono::hours(24);
	fs::last_write_time(path, old_modified);
	CentralProviderConfiguration configuration;
	const std::string requested = uam::paths::Utf8PathString(path);
	UAM_ASSERT(!uam::central_instruction_files::Read(configuration, requested).ok);
	configuration.instruction_files = {requested};
	const auto loaded = uam::central_instruction_files::Read(configuration, requested);
	UAM_ASSERT(loaded.ok);
	UAM_ASSERT_EQ(loaded.content, original);
	const std::string changed = original + "More rules.\r\n";
	const auto prepared = uam::central_instruction_files::PrepareSave(configuration, requested, changed, original);
	UAM_ASSERT(prepared->result.ok);
	UAM_ASSERT_EQ(ReadFile(path), original);
	const auto saved = uam::central_instruction_files::CommitSave(configuration, *prepared);
	UAM_ASSERT(saved.ok);
	UAM_ASSERT_EQ(saved.content, changed);
	UAM_ASSERT_EQ(ReadFile(path), changed);
	UAM_ASSERT(fs::last_write_time(path) > old_modified);
	const fs::file_time_type saved_modified = fs::last_write_time(path);
	const auto retry = uam::central_instruction_files::PrepareSave(configuration, requested, changed, original);
	UAM_ASSERT(retry->result.ok);
	UAM_ASSERT(retry->temporary.empty());
	UAM_ASSERT(uam::central_instruction_files::CommitSave(configuration, *retry).ok);
	UAM_ASSERT_EQ(fs::last_write_time(path), saved_modified);
	const auto empty = uam::central_instruction_files::PrepareSave(configuration, requested, "", changed);
	UAM_ASSERT(empty->result.ok);
	UAM_ASSERT(uam::central_instruction_files::CommitSave(configuration, *empty).ok);
	UAM_ASSERT_EQ(ReadFile(path), std::string{});
}
#endif

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(CentralInstructionFilesRejectStaleContentAndConfiguration)
{
	TempDir temp("uam-central-file-stale");
	const fs::path path = temp.root / "AGENTS.md";
	const std::string requested = uam::paths::Utf8PathString(path);
	UAM_ASSERT(uam::io::WriteTextFile(path, "original"));
	CentralProviderConfiguration configuration;
	configuration.instruction_files = {requested};
	UAM_ASSERT(!uam::central_instruction_files::PrepareSave(configuration, requested, "mine", "stale")->result.ok);
	const auto prepared = uam::central_instruction_files::PrepareSave(configuration, requested, "mine", "original");
	UAM_ASSERT(prepared->result.ok);
	CentralProviderConfiguration removed;
	UAM_ASSERT(!uam::central_instruction_files::CommitSave(removed, *prepared).ok);
	UAM_ASSERT_EQ(ReadFile(path), std::string("original"));
	UAM_ASSERT(uam::io::WriteTextFile(path, "external"));
	UAM_ASSERT(!uam::central_instruction_files::CommitSave(configuration, *prepared).ok);
	UAM_ASSERT_EQ(ReadFile(path), std::string("external"));
}
#endif

UAM_TEST(CentralInstructionFilesRejectUnsafeTextAndFiles)
{
	TempDir temp("uam-central-file-validation");
	const fs::path path = temp.root / "AGENTS.md";
	const std::string requested = uam::paths::Utf8PathString(path);
	CentralProviderConfiguration configuration;
	configuration.instruction_files = {requested};
	UAM_ASSERT(!uam::central_instruction_files::Read(configuration, requested).ok);
	for (const std::string& text : {std::string("a\0b", 3), std::string("\xc0\xaf", 2), std::string(2 * 1024 * 1024 + 1, 'x')})
	{
		UAM_ASSERT(uam::io::WriteTextFile(path, text));
		UAM_ASSERT(!uam::central_instruction_files::Read(configuration, requested).ok);
		UAM_ASSERT(uam::io::WriteTextFile(path, "safe"));
		UAM_ASSERT(!uam::central_instruction_files::PrepareSave(configuration, requested, text, "safe")->result.ok);
		UAM_ASSERT_EQ(ReadFile(path), std::string("safe"));
	}
	fs::remove(path);
	fs::create_directory(path);
	UAM_ASSERT(!uam::central_instruction_files::Read(configuration, requested).ok);
	fs::remove(path);
#if !defined(_WIN32)
	const fs::path outside = temp.root / "outside.md";
	UAM_ASSERT(uam::io::WriteTextFile(outside, "outside"));
	fs::create_symlink(outside, path);
	UAM_ASSERT(!uam::central_instruction_files::Read(configuration, requested).ok);
	UAM_ASSERT(!uam::central_instruction_files::PrepareSave(configuration, requested, "mine", "outside")->result.ok);
	UAM_ASSERT_EQ(ReadFile(outside), std::string("outside"));
	fs::remove(path);
	UAM_ASSERT(mkfifo(path.c_str(), 0600) == 0);
	UAM_ASSERT(!uam::central_instruction_files::Read(configuration, requested).ok);
#endif
}

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(CentralInstructionFilesStageFailureAndMetadataStaySafe)
{
	TempDir temp("uam-central-file-durable");
	const fs::path path = temp.root / "AGENTS.md";
	const std::string requested = uam::paths::Utf8PathString(path);
	UAM_ASSERT(uam::io::WriteTextFile(path, "original"));
	CentralProviderConfiguration configuration;
	configuration.instruction_files = {requested};
	const auto failed = uam::central_instruction_files::PrepareSave(configuration, requested, "mine", "original",
	    [](uam::io::AtomicWriteStage stage) { return stage != uam::io::AtomicWriteStage::DuringWrite; });
	UAM_ASSERT(!failed->result.ok);
	UAM_ASSERT_EQ(ReadFile(path), std::string("original"));
#if defined(__APPLE__)
	UAM_ASSERT(chmod(path.c_str(), 0640) == 0);
	const auto prepared = uam::central_instruction_files::PrepareSave(configuration, requested, "mine", "original");
	UAM_ASSERT(prepared->result.ok);
	UAM_ASSERT(uam::central_instruction_files::CommitSave(configuration, *prepared).ok);
	struct stat info{};
	UAM_ASSERT(stat(path.c_str(), &info) == 0);
	UAM_ASSERT_EQ(info.st_mode & 0777, 0640);
#endif
}
#endif

#if defined(__APPLE__) || defined(_WIN32)
UAM_TEST(CentralInstructionFilesRecheckIdentityAndRejectParentLinks)
{
	TempDir temp("uam-central-file-races");
	const fs::path path = temp.root / "AGENTS.md";
	const std::string requested = uam::paths::Utf8PathString(path);
	CentralProviderConfiguration configuration;
	configuration.instruction_files = {requested};
	UAM_ASSERT(uam::io::WriteTextFile(path, "original"));
	const auto prepared = uam::central_instruction_files::PrepareSave(configuration, requested, "mine", "original");
	UAM_ASSERT(prepared->result.ok);
	UAM_ASSERT(uam::io::WriteTextFile(path, "original"));
	UAM_ASSERT(!uam::central_instruction_files::CommitSave(configuration, *prepared).ok);
	UAM_ASSERT_EQ(ReadFile(path), std::string("original"));
	fs::path abandoned;
	{
		const auto cancelled = uam::central_instruction_files::PrepareSave(configuration, requested, "cancelled", "original");
		UAM_ASSERT(cancelled->result.ok);
		abandoned = cancelled->temporary;
		UAM_ASSERT(fs::exists(abandoned));
	}
	UAM_ASSERT(!fs::exists(abandoned));
#if !defined(_WIN32)
	const fs::path linked = temp.root / "linked";
	fs::create_directory_symlink(temp.root, linked);
	const std::string alias = uam::paths::Utf8PathString(linked / "AGENTS.md");
	configuration.instruction_files.push_back(alias);
	UAM_ASSERT(!uam::central_instruction_files::Read(configuration, alias).ok);
	const auto before_link = uam::central_instruction_files::PrepareSave(configuration, requested, "mine", "original");
	UAM_ASSERT(before_link->result.ok);
	const fs::path outside = temp.root / "outside.md";
	UAM_ASSERT(uam::io::WriteTextFile(outside, "outside"));
	fs::remove(path);
	fs::create_symlink(outside, path);
	UAM_ASSERT(!uam::central_instruction_files::CommitSave(configuration, *before_link).ok);
	UAM_ASSERT_EQ(ReadFile(outside), std::string("outside"));
#endif
}
#endif

UAM_TEST(CentralInstructionFilesAcceptBoundedEscapedBridgePayload)
{
	TempDir temp("uam-central-file-cap");
	const fs::path path = temp.root / "AGENTS.md";
	const std::string requested = uam::paths::Utf8PathString(path);
	const std::string content(2 * 1024 * 1024, '\x01');
	UAM_ASSERT(uam::io::WriteTextFile(path, content));
	CentralProviderConfiguration configuration;
	configuration.instruction_files = {requested};
	UAM_ASSERT_EQ(uam::central_instruction_files::Read(configuration, requested).content, content);
	const nlohmann::json request = {{"action", "saveCentralInstructionFile"}, {"payload", {{"path", requested}, {"content", content}, {"expectedContent", content}}}};
	const auto parsed = uam::cef::ParseBridgeRequest(request.dump());
	UAM_ASSERT(parsed.ok);
	UAM_ASSERT_EQ(parsed.request.payload.at("content").get<std::string>(), content);
	UAM_ASSERT_EQ(parsed.request.payload.at("expectedContent").get<std::string>(), content);
}

#if defined(__APPLE__)
UAM_TEST(CentralInstructionFilesPreserveAclAndExtendedAttributes)
{
	TempDir temp("uam-central-file-metadata");
	const fs::path path = temp.root / "AGENTS.md";
	UAM_ASSERT(uam::io::WriteTextFile(path, "original"));
	UAM_ASSERT(setxattr(path.c_str(), "com.uam.instruction-test", "keep", 4, 0, 0) == 0);
	acl_t acl = acl_init(1);
	UAM_ASSERT(acl != nullptr);
	acl_entry_t entry;
	UAM_ASSERT(acl_create_entry(&acl, &entry) == 0);
	UAM_ASSERT(acl_set_tag_type(entry, ACL_EXTENDED_ALLOW) == 0);
	uuid_t identifier;
	UAM_ASSERT(mbr_uid_to_uuid(getuid(), identifier) == 0);
	UAM_ASSERT(acl_set_qualifier(entry, identifier) == 0);
	acl_permset_t permissions;
	UAM_ASSERT(acl_get_permset(entry, &permissions) == 0);
	UAM_ASSERT(acl_add_perm(permissions, ACL_READ_DATA) == 0);
	UAM_ASSERT(acl_set_file(path.c_str(), ACL_TYPE_EXTENDED, acl) == 0);
	CentralProviderConfiguration configuration;
	const std::string requested = uam::paths::Utf8PathString(path);
	configuration.instruction_files = {requested};
	const auto prepared = uam::central_instruction_files::PrepareSave(configuration, requested, "mine", "original");
	UAM_ASSERT(prepared->result.ok);
	UAM_ASSERT(uam::central_instruction_files::CommitSave(configuration, *prepared).ok);
	acl_t after = acl_get_file(path.c_str(), ACL_TYPE_EXTENDED);
	UAM_ASSERT(after != nullptr);
	ssize_t before_length = 0; ssize_t after_length = 0;
	char* before_text = acl_to_text(acl, &before_length);
	char* after_text = acl_to_text(after, &after_length);
	UAM_ASSERT(before_text != nullptr && after_text != nullptr);
	UAM_ASSERT_EQ(std::string(before_text, before_length), std::string(after_text, after_length));
	acl_free(before_text); acl_free(after_text); acl_free(after); acl_free(acl);
	char attribute[4]{};
	UAM_ASSERT_EQ(getxattr(path.c_str(), "com.uam.instruction-test", attribute, sizeof(attribute), 0, 0), ssize_t(4));
	UAM_ASSERT_EQ(std::string(attribute, sizeof(attribute)), std::string("keep"));
}
#endif

UAM_TEST(ClaudeTerminalFastOverridesProduceDistinctDisabledSetupManifests)
{
	TempDir temp("uam-claude-speed-manifest");
	AppSettings settings;
	settings.central_provider_configuration.enabled = false;
	ChatSession chat;
	chat.provider_id = "claude-cli";
	const ExecutionHost host = uam::execution_hosts::LocalHost();
	std::string error;
	uam::ProviderConfigurationBundle inherit, fast, standard;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, inherit, error));
	UAM_ASSERT(inherit.local_directory.empty());
	chat.service_tier = "fast";
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, fast, error));
	UAM_ASSERT(fast.manifest.value("mcpOnly", false));
	UAM_ASSERT(fast.manifest.value("claudeTerminalFastMode", false));
	UAM_ASSERT(fast.files.empty());
	chat.service_tier.clear();
	chat.service_tier_explicit = true;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, standard, error));
	UAM_ASSERT(standard.manifest.contains("claudeTerminalFastMode"));
	UAM_ASSERT(!standard.manifest["claudeTerminalFastMode"].get<bool>());
	UAM_ASSERT(fast.local_directory != standard.local_directory);
	for (const std::string provider : {"gemini-cli", "codex-cli", "opencode-cli", "copilot-cli", "antigravity-cli"})
	{
		chat.provider_id = provider;
		uam::ProviderConfigurationBundle other;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, other, error));
		UAM_ASSERT(!other.manifest.contains("claudeTerminalFastMode"));
	}
	for (const auto& invalid : {nlohmann::json("true"), nlohmann::json(1), nlohmann::json(nullptr)})
	{
		auto manifest = fast.manifest;
		manifest["claudeTerminalFastMode"] = invalid;
		UAM_ASSERT(!uam::provider_setup::ValidateManifest(manifest, error));
	}
}

UAM_TEST(ClaudeTerminalExpertFileFastSnapshotsPreservePermissionsAndConcurrentLaunches)
{
	TempDir temp("uam-claude-file-speed");
	AppSettings settings;
	settings.central_provider_configuration.enabled = false;
	ChatSession chat;
	chat.provider_id = "claude-cli";
	chat.service_tier_explicit = true;
	// Prepare on a controller with an SSH host; the source exists only in the target workspace.
	ExecutionHost host;
	host.id = "fixture-ssh";
	host.transport = "ssh";
	std::string error;
	const fs::path workspace = temp.root / "target";
	fs::create_directories(workspace);
	const auto expert = nlohmann::json{
	    {"permissions", {{"deny", {"Bash"}}, {"allow", {"Read"}}, {"ask", {"WebFetch"}}, {"defaultMode", "plan"}}},
	    {"disableAllHooks", true}, {"sandbox", {{"enabled", true}}}, {"fastMode", false},
	    {"managedOnly", {{"arbitraryFutureKey", {1, 2, 3}}}}};
	const std::string original = expert.dump(2);
	const fs::path source = workspace / "expert settings.json";
	UAM_ASSERT(uam::io::WriteTextFile(source, original));
	std::vector<fs::path> snapshots;
	std::vector<std::string> snapshot_bytes;
	for (const bool fast : {true, false})
	{
		chat.service_tier = fast ? "fast" : "";
		uam::ProviderConfigurationBundle bundle;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "controller", settings, chat, host, temp.root / "controller-only", bundle, error));
		UAM_ASSERT(bundle.files.empty());
		UAM_ASSERT(bundle.manifest.dump().find("arbitraryFutureKey") == std::string::npos);
		// Simulate the existing manifest upload; Apply is shared with the real runner.
		const fs::path target = workspace / ".UAM" / "provider-setup" / bundle.local_directory.filename();
		std::vector<std::string> missing;
		UAM_ASSERT(uam::provider_setup::Prepare(target, bundle.manifest, missing, error));
		std::vector<std::string> argv{"claude", "--settings", "expert settings.json", "--", "--settings=literal-prompt"};
		uam::provider_setup::Environment environment;
		UAM_ASSERT(uam::provider_setup::Apply("claude-cli", target, workspace, argv, environment, error));
		UAM_ASSERT_EQ(argv.back(), std::string("--settings=literal-prompt"));
		const fs::path snapshot = uam::paths::PathFromUtf8(argv[2]);
		UAM_ASSERT(snapshot != source && snapshot.is_absolute());
		const auto merged = nlohmann::json::parse(ReadFile(snapshot));
		auto expected = expert;
		expected["fastMode"] = fast;
		UAM_ASSERT_EQ(merged, expected);
		UAM_ASSERT_EQ(ReadFile(source), original);
		snapshots.push_back(snapshot);
		snapshot_bytes.push_back(ReadFile(snapshot));
	}
	UAM_ASSERT(snapshots[0] != snapshots[1]);
	// Changing the source produces a new immutable file without changing the first launch's snapshot.
	auto changed = expert;
	changed["permissions"]["deny"].push_back("Write");
	UAM_ASSERT(uam::io::WriteTextFile(source, changed.dump()));
	std::vector<std::string> next{"claude", "--settings=" + source.string()};
	UAM_ASSERT(uam::provider_setup::ApplyClaudeTerminalFastMode(snapshots[0].parent_path(), workspace, next, true, error));
	UAM_ASSERT(next[1] != "--settings=" + snapshots[0].string());
	for (std::size_t index = 0; index < snapshots.size(); ++index)
		UAM_ASSERT_EQ(ReadFile(snapshots[index]), snapshot_bytes[index]);
}

UAM_TEST(ClaudeTerminalExpertFileFastRejectsInvalidUnreadableAndOversizedSettings)
{
	TempDir temp("uam-claude-invalid-speed");
	const fs::path runtime = temp.root / "runtime";
	fs::create_directory(runtime);
	const fs::path source = temp.root / "settings.json";
	std::string error;
	for (const std::string& content : std::vector<std::string>{"{broken", "[]", "null", "{\"fastMode\":false} trailing", std::string(uam::provider_setup::kMaxFileBytes + 1, ' ')})
	{
		UAM_ASSERT(uam::io::WriteTextFile(source, content));
		std::vector<std::string> argv{"claude", "--settings=" + source.string()};
		const auto before = argv;
		UAM_ASSERT(!uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, argv, true, error));
		UAM_ASSERT(error.find("Claude --settings") != std::string::npos);
		UAM_ASSERT_EQ(argv, before);
		UAM_ASSERT_EQ(ReadFile(source), content);
	}
	fs::remove(source);
	std::vector<std::string> missing{"claude", "--settings", source.string()};
	UAM_ASSERT(!uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, missing, false, error));
	UAM_ASSERT(error.starts_with("Claude --settings file is missing: "));
	fs::create_directory(source);
	UAM_ASSERT(!uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, missing, false, error));
	fs::remove(source);
	for (const auto& argv : std::vector<std::vector<std::string>>{{"claude", "--settings"}, {"claude", "--settings="}, {"claude", "--settings", "--"}})
	{
		auto invalid = argv;
		UAM_ASSERT(!uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, invalid, false, error));
		UAM_ASSERT(error.find("Claude --settings") != std::string::npos);
	}
#if !defined(_WIN32)
	const fs::path real = temp.root / "real.json";
	UAM_ASSERT(uam::io::WriteTextFile(real, "{}"));
	fs::create_symlink(real, source);
	UAM_ASSERT(uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, missing, false, error));
#endif
}

UAM_TEST(ClaudeTerminalFastInlineAndAbsentSettingsKeepNativeBoundaries)
{
	TempDir temp("uam-claude-inline-speed");
	const fs::path runtime = temp.root / "runtime";
	fs::create_directory(runtime);
	std::string error;
	for (const bool fast : {false, true})
	{
		std::vector<std::string> inline_argv{"claude", "--settings={\"permissions\":{\"deny\":[\"Bash\"]},\"fastMode\":false}"};
		UAM_ASSERT(uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, inline_argv, fast, error));
		const auto merged = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(inline_argv[1].substr(11))));
		UAM_ASSERT_EQ(merged["fastMode"], nlohmann::json(fast));
		UAM_ASSERT_EQ(merged["permissions"]["deny"], nlohmann::json::array({"Bash"}));
		std::vector<std::string> absent{"claude", "--", "prompt"};
		UAM_ASSERT(uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, absent, fast, error));
		UAM_ASSERT_EQ(absent[1], std::string("--settings"));
		UAM_ASSERT_EQ(absent[3], std::string("--"));
	}
	// Structured Chat must continue to use its native acknowledged capability gate.
	for (const std::string flag : {"--input-format", "--input-format=stream-json"})
	{
		std::vector<std::string> structured{"claude", "-p", flag, "stream-json", "--settings", "/target-only/expert.json"};
		const auto before = structured;
		UAM_ASSERT(uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, structured, true, error));
		UAM_ASSERT_EQ(structured, before);
	}
}

UAM_TEST(ClaudeTerminalSpeedInheritPreservesExpertFileAndSnapshotTamperingFails)
{
	TempDir temp("uam-claude-inherit-speed");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	ChatSession chat;
	chat.provider_id = "claude-cli";
	const ExecutionHost host = uam::execution_hosts::LocalHost();
	const fs::path source = temp.root / "expert.json";
	const std::string expert = "{\"fastMode\":true,\"permissions\":{\"deny\":[\"Bash\"]}}";
	UAM_ASSERT(uam::io::WriteTextFile(source, expert));
	std::string error;
	uam::ProviderConfigurationBundle bundle;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error));
	UAM_ASSERT(!bundle.manifest.contains("claudeTerminalFastMode"));
	std::vector<std::string> argv{"claude", "--settings", source.string()};
	uam::provider_setup::Environment environment;
	UAM_ASSERT(uam::provider_setup::Apply("claude-cli", bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT_EQ(argv[2], source.string());
	UAM_ASSERT_EQ(ReadFile(source), expert);
	const fs::path runtime = temp.root / "snapshots";
	fs::create_directory(runtime);
	UAM_ASSERT(uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, argv, false, error));
	const fs::path snapshot = uam::paths::PathFromUtf8(argv[2]);
	UAM_ASSERT(uam::io::WriteTextFile(snapshot, "tampered"));
	std::vector<std::string> fresh{"claude", "--settings", source.string()};
	UAM_ASSERT(!uam::provider_setup::ApplyClaudeTerminalFastMode(runtime, temp.root, fresh, false, error));
	UAM_ASSERT_EQ(fresh[2], source.string());
	UAM_ASSERT_EQ(ReadFile(snapshot), std::string("tampered"));
	UAM_ASSERT_EQ(ReadFile(source), expert);
}

UAM_TEST(GeminiNamedThinkingMetadataRejectsAliasesBudgetsAndUninspectedVersions)
{
	const auto& runtime = ProviderRuntimeRegistry::ResolveById("gemini-cli");
	UAM_ASSERT(runtime.ModelOptionsRequireRestart());
	for (const std::string version : {"0.55.1", "0.64.0"})
	{
		UAM_ASSERT(runtime.ModelReasoningEfforts("gemini-3-pro-preview", version) == std::vector<std::string>({"low", "high"}));
		UAM_ASSERT(runtime.ModelReasoningEfforts("gemini-3.1-pro-preview", version) == std::vector<std::string>({"low", "medium", "high"}));
		UAM_ASSERT(runtime.ModelReasoningEfforts("gemini-3-flash-preview", version) == std::vector<std::string>({"minimal", "low", "medium", "high"}));
		for (const std::string model : {"", "auto", "auto-gemini-3", "pro", "flash", "gemini-2.5-pro", "gemini-3-future"})
			UAM_ASSERT(runtime.ModelReasoningEfforts(model, version).empty());
	}
	for (const std::string version : {"", "0.38.1", "0.55.0", "0.55.2", "1.0.0"})
		UAM_ASSERT(runtime.ModelReasoningEfforts("gemini-3.1-pro-preview", version).empty());
	UAM_ASSERT(runtime.ModelReasoningEfforts("gemini-3.5-flash-lite", "0.55.1").empty());
	UAM_ASSERT(runtime.ModelReasoningEfforts("gemini-3.5-flash-lite", "0.64.0") == std::vector<std::string>({"minimal", "low", "medium", "high"}));
	UAM_ASSERT(runtime.ModelReasoningEfforts("gemini-3.8-flash", "0.64.0") == std::vector<std::string>({"low", "medium", "high"}));
}

UAM_TEST(GeminiThinkingDisabledCentralSetupProducesExactImmutableManifest)
{
	TempDir temp("uam-gemini-thinking-disabled");
	AppSettings settings;
	settings.central_provider_configuration.enabled = false;
	ChatSession chat; chat.provider_id = "gemini-cli"; chat.model_id = "gemini-3.1-pro-preview";
	const auto host = uam::execution_hosts::LocalHost();
	std::string error;
	uam::ProviderConfigurationBundle inherited;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, inherited, error, nullptr, "0.55.1"));
	UAM_ASSERT(inherited.local_directory.empty());
	chat.reasoning_effort = "medium";
	uam::ProviderConfigurationBundle medium;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, medium, error, nullptr, "0.55.1"));
	UAM_ASSERT(medium.manifest["mcpOnly"].get<bool>());
	UAM_ASSERT(medium.files.empty());
	UAM_ASSERT_EQ(medium.manifest["geminiThinking"], (nlohmann::json{{"model", chat.model_id}, {"effort", "medium"}, {"cliVersion", "0.55.1"}}));
	chat.reasoning_effort = "high";
	uam::ProviderConfigurationBundle high;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, high, error, nullptr, "0.55.1"));
	UAM_ASSERT(high.local_directory != medium.local_directory);
	for (const auto& candidate : {nlohmann::json{{"model", "auto"}, {"effort", "high"}, {"cliVersion", "0.55.1"}},
	    nlohmann::json{{"model", chat.model_id}, {"effort", 4096}, {"cliVersion", "0.55.1"}},
	    nlohmann::json{{"model", chat.model_id}, {"effort", "max"}, {"cliVersion", "0.55.1"}},
	    nlohmann::json{{"model", chat.model_id}, {"effort", "high"}, {"cliVersion", "0.38.1"}}})
	{
		auto invalid = medium.manifest; invalid["geminiThinking"] = candidate;
		UAM_ASSERT(!uam::provider_setup::ValidateManifest(invalid, error));
	}
	// An unknown version launches Default; a checked version without this level is still refused.
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, inherited, error));
	UAM_ASSERT(!inherited.manifest.contains("geminiThinking"));
	UAM_ASSERT(!uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, inherited, error, nullptr, "0.38.1"));
}

UAM_TEST(RequiredSessionMcpPreparationSurvivesDisabledCentralSetup)
{
	TempDir temp("uam-required-session-mcp");
	AppSettings settings; settings.central_provider_configuration.enabled = false;
	ChatSession chat; chat.provider_id = "antigravity-cli";
	uam::ProviderConfigurationBundle bundle; std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, {}, true));
	UAM_ASSERT(!bundle.local_directory.empty());
	UAM_ASSERT(bundle.manifest["mcpOnly"].get<bool>());
	UAM_ASSERT(bundle.files.empty());
}

UAM_TEST(GeminiThinkingSnapshotsPreserveHostSettingsDefaultAndConcurrentLaunches)
{
	TempDir temp("uam-gemini-thinking-snapshot");
	AppSettings settings; settings.central_provider_configuration.enabled = false;
	ChatSession chat; chat.provider_id = "gemini-cli"; chat.model_id = "gemini-3.1-pro-preview"; chat.reasoning_effort = "low";
	const auto host = uam::execution_hosts::LocalHost();
	const auto source = temp.root / "system.json";
	const auto original = nlohmann::json{{"context", {{"fileName", "PRIVATE.md"}}}, {"security", {{"auth", {{"selectedType", "oauth-personal"}}}}},
	    {"modelConfigs", {{"customOverrides", nlohmann::json::array({{{"match", {{"model", "helper"}}}, {"modelConfig", {{"generateContentConfig", {{"temperature", 0.2}}}}}}})}}}};
	UAM_ASSERT(uam::io::WriteTextFile(source, original.dump()));
	std::string error; uam::ProviderConfigurationBundle bundle;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, nullptr, "0.55.1"));
	uam::provider_setup::Environment base{{"GEMINI_CLI_SYSTEM_SETTINGS_PATH", source.string()}, {"GEMINI_CLI_HOME", (temp.root / "home").string()}};
	auto first = base;
	std::vector<std::string> argv{"gemini", "--acp", "--model", chat.model_id}; const auto before = argv;
	UAM_ASSERT(uam::provider_setup::Apply("gemini-cli", bundle.local_directory, temp.root, argv, first, error));
	UAM_ASSERT_EQ(argv, before);
	const auto path = uam::paths::PathFromUtf8(uam::provider_setup::EnvironmentValue(first, "GEMINI_CLI_SYSTEM_SETTINGS_PATH"));
	const auto bytes = ReadFile(path); const auto snapshot = nlohmann::json::parse(bytes);
	UAM_ASSERT_EQ(snapshot["context"], original["context"]);
	UAM_ASSERT_EQ(snapshot["security"], original["security"]);
	const auto& overrides = snapshot["modelConfigs"]["customOverrides"];
	UAM_ASSERT_EQ(overrides.size(), std::size_t{4});
	UAM_ASSERT_EQ(overrides[0], original["modelConfigs"]["customOverrides"][0]);
	UAM_ASSERT_EQ(overrides[1]["match"]["model"], nlohmann::json(chat.model_id));
	UAM_ASSERT_EQ(snapshot["modelConfigs"]["modelIdResolutions"][chat.model_id], (nlohmann::json{{"default", chat.model_id}, {"contexts", nlohmann::json::array()}}));
	UAM_ASSERT(overrides[1]["match"]["isChatModel"].get<bool>());
	UAM_ASSERT_EQ(overrides[1]["match"]["overrideScope"], nlohmann::json("core"));
	UAM_ASSERT_EQ(overrides[1]["modelConfig"]["generateContentConfig"]["thinkingConfig"], (nlohmann::json{{"thinkingLevel", "LOW"}}));
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(first, "GEMINI_CLI_SYSTEM_DEFAULTS_PATH"), (temp.root / "system-defaults.json").string());
	// Same chat/argv after a host edit gets a new immutable settings file, leaving the running snapshot intact.
	auto changed = original; changed["ui"]["theme"] = "Private";
	UAM_ASSERT(uam::io::WriteTextFile(source, changed.dump()));
	auto second = base; auto second_argv = before;
	UAM_ASSERT(uam::provider_setup::Apply("gemini-cli", bundle.local_directory, temp.root, second_argv, second, error));
	UAM_ASSERT(uam::provider_setup::EnvironmentValue(second, "GEMINI_CLI_SYSTEM_SETTINGS_PATH") != path.string());
	UAM_ASSERT_EQ(ReadFile(path), bytes);
	UAM_ASSERT_EQ(ReadFile(source), changed.dump());
	const auto thinking_directory = bundle.local_directory;
	// Default emits no UAM thinking setting, including when a session MCP bundle is needed.
	chat.reasoning_effort.clear();
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, nullptr, "0.55.1", true));
	UAM_ASSERT(!bundle.manifest.contains("geminiThinking"));
	auto defaults = base; auto default_argv = before;
	UAM_ASSERT(uam::provider_setup::Apply("gemini-cli", bundle.local_directory, temp.root, default_argv, defaults, error));
	const auto default_config = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(uam::provider_setup::EnvironmentValue(defaults, "GEMINI_CLI_SYSTEM_SETTINGS_PATH"))));
	UAM_ASSERT_EQ(default_config["modelConfigs"], changed["modelConfigs"]);
	// Content-addressed snapshot tampering fails without repairing the file or changing the native source.
	UAM_ASSERT(uam::io::WriteTextFile(path, "tampered"));
	UAM_ASSERT(uam::io::WriteTextFile(source, original.dump()));
	auto third = base; auto third_argv = before;
	UAM_ASSERT(!uam::provider_setup::Apply("gemini-cli", thinking_directory, temp.root, third_argv, third, error));
}

UAM_TEST(GeminiThinkingPreservesNativeOverridePrecedenceWithoutGrantingTrust)
{
	TempDir temp("uam-gemini-thinking-precedence");
	const auto workspace = temp.root / "workspace", home = temp.root / "home", system = temp.root / "system.json";
	fs::create_directories(workspace / ".gemini"); fs::create_directories(home / ".gemini");
	const auto source = [](const std::string& name) { return nlohmann::json{{"modelConfigs", {{"customOverrides", nlohmann::json::array({{{"match", {{"model", name}}}, {"modelConfig", {{"model", name}}}}})}}}}; };
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "system-defaults.json", source("defaults").dump()));
	UAM_ASSERT(uam::io::WriteTextFile(home / ".gemini/settings.json", source("user").dump()));
	UAM_ASSERT(uam::io::WriteTextFile(workspace / ".gemini/settings.json", source("workspace").dump()));
	UAM_ASSERT(uam::io::WriteTextFile(home / ".gemini/trustedFolders.json", nlohmann::json{{workspace.string(), "DO_NOT_TRUST"}}.dump()));
	const nlohmann::json thinking{{"model", "gemini-3.1-pro-preview"}, {"effort", "medium"}, {"cliVersion", "0.55.1"}};
	uam::provider_setup::Environment base{{"GEMINI_CLI_HOME", home.string()}, {"GEMINI_CLI_TRUST_WORKSPACE", ""}};
	std::string error;
	auto config = nlohmann::json::object(); auto environment = base;
	UAM_ASSERT(uam::provider_setup::ApplyGeminiThinking(config, thinking, system, workspace, environment, error));
	UAM_ASSERT_EQ(config["modelConfigs"]["customOverrides"][0]["match"]["model"], nlohmann::json("user"));
	// Native trust is read, never granted by the snapshot generator.
	UAM_ASSERT(uam::io::WriteTextFile(home / ".gemini/trustedFolders.json", nlohmann::json{{workspace.string(), "TRUST_FOLDER"}}.dump()));
	config = nlohmann::json::object(); environment = base;
	UAM_ASSERT(uam::provider_setup::ApplyGeminiThinking(config, thinking, system, workspace, environment, error));
	UAM_ASSERT_EQ(config["modelConfigs"]["customOverrides"][0]["match"]["model"], nlohmann::json("workspace"));
	config = source("system"); environment = base;
	UAM_ASSERT(uam::provider_setup::ApplyGeminiThinking(config, thinking, system, workspace, environment, error));
	UAM_ASSERT_EQ(config["modelConfigs"]["customOverrides"][0]["match"]["model"], nlohmann::json("system"));
	UAM_ASSERT(!config.contains("security"));
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "GEMINI_CLI_TRUST_WORKSPACE"), std::string{});
	UAM_ASSERT_EQ(ReadFile(workspace / ".gemini/settings.json"), source("workspace").dump());
	UAM_ASSERT(uam::io::WriteTextFile(workspace / ".gemini/settings.json", "{\"modelConfigs\":{\"customOverrides\":false}}"));
	config = nlohmann::json::object(); environment = base;
	UAM_ASSERT(!uam::provider_setup::ApplyGeminiThinking(config, thinking, system, workspace, environment, error));
}

UAM_TEST(GeminiThinkingRemoteBundleDefersExpertSettingsToExecutingHost)
{
	TempDir temp("uam-gemini-thinking-ssh");
	AppSettings settings; settings.central_provider_configuration.enabled = false;
	ChatSession chat; chat.provider_id = "gemini-cli"; chat.model_id = "gemini-3.1-pro-preview"; chat.reasoning_effort = "high";
	ExecutionHost host; host.id = "private-ssh"; host.transport = "ssh";
	uam::ProviderConfigurationBundle bundle; std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, "/unreadable-remote-workspace", bundle, error, nullptr, "0.64.0"));
	UAM_ASSERT(bundle.files.empty());
	UAM_ASSERT_EQ(bundle.manifest["geminiThinking"]["model"], nlohmann::json(chat.model_id));
	UAM_ASSERT(bundle.manifest.dump().find("GEMINI_CLI_SYSTEM_SETTINGS_PATH") == std::string::npos);
	// The local host's successful check cannot authorize a different SSH connection.
	uam::AppState app;
	auto& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("gemini-cli", host.id)];
	version.checked = version.supported = true; version.installed_version = "0.64.0";
	version.execution_host = host;
	UAM_ASSERT_EQ(uam::CheckedProviderConfigurationVersion(app, "gemini-cli", host), std::string("0.64.0"));
	host.ssh_alias = "different-host";
	UAM_ASSERT(uam::CheckedProviderConfigurationVersion(app, "gemini-cli", host).empty());
}

UAM_TEST(GeminiThinkingRejectsSymlinkedOversizedAndUnknownIdeTrustSettings)
{
	TempDir temp("uam-gemini-thinking-settings-rejection");
	std::string error;
	const auto source = temp.root / "settings.json", link = temp.root / "linked.json";
	UAM_ASSERT(uam::io::WriteTextFile(source, "{}"));
	std::error_code ec; fs::create_symlink(source, link, ec);
	if (!ec)
	{
		nlohmann::json result;
		UAM_ASSERT(!uam::provider_setup::ReadOptionalGeminiSettings(link, result, error, true));
	}
	UAM_ASSERT(uam::io::WriteTextFile(source, std::string(uam::provider_setup::kMaxFileBytes + 1, ' ')));
	nlohmann::json result;
	UAM_ASSERT(!uam::provider_setup::ReadOptionalGeminiSettings(source, result, error));
	fs::create_directories(temp.root / "workspace/.gemini");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "workspace/.gemini/settings.json", "{\"modelConfigs\":{\"customOverrides\":[]}}"));
	uam::provider_setup::Environment environment{{"GEMINI_CLI_HOME", (temp.root / "home").string()}, {"GEMINI_CLI_TRUST_WORKSPACE", ""}, {"GEMINI_CLI_IDE_WORKSPACE_PATH", (temp.root / "workspace").string()}};
	result = nlohmann::json::object();
	UAM_ASSERT(!uam::provider_setup::ApplyGeminiThinking(result, {{"model", "gemini-3.1-pro-preview"}, {"effort", "high"}, {"cliVersion", "0.55.1"}},
	    temp.root / "system.json", temp.root / "workspace", environment, error));
	UAM_ASSERT(error.find("trust") != std::string::npos);
}

UAM_TEST(GeminiRuntimeModelMetadataClearsStaleAliasesVersionsAndSpeed)
{
	nlohmann::json models = nlohmann::json::array({
	    {{"id", "gemini-3.1-pro-preview"}, {"supportedReasoningEfforts", {"max"}}, {"defaultReasoningEffort", "max"}, {"additionalSpeedTiers", {"fast"}}},
	    {{"id", "auto-gemini-3"}, {"supportedReasoningEfforts", {"high"}}}});
	uam::ProviderModelCatalogService::ApplyLaunchOptionMetadata(models, "gemini-cli", "0.55.1");
	UAM_ASSERT_EQ(models[0]["supportedReasoningEfforts"], nlohmann::json::array({"low", "medium", "high"}));
	UAM_ASSERT_EQ(models[0]["defaultReasoningEffort"], nlohmann::json(""));
	UAM_ASSERT(models[0]["additionalSpeedTiers"].empty());
	UAM_ASSERT(models[1]["supportedReasoningEfforts"].empty());
	uam::ProviderModelCatalogService::ApplyLaunchOptionMetadata(models, "gemini-cli", "");
	UAM_ASSERT(models[0]["supportedReasoningEfforts"].empty());
}

UAM_TEST(RemoteGeminiThinkingLaunchWaitsForCheckedHostAndRejectsChangedOwnership)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture("gemini-cli");
	fixture.app.chats.front().model_id = "gemini-3.1-pro-preview";
	fixture.app.chats.front().reasoning_effort = "high";
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().pending_local_launch != nullptr);
	UAM_ASSERT(!fixture.Session().running);
	const std::pair<std::string, std::string> target{"gemini-cli", fixture.host.id};
	UAM_ASSERT_EQ(std::ranges::count(fixture.app.runtime_cli_version_check_queue, target), 1);
	fixture.Checked("0.55.1");
	fixture.app.chats.front().reasoning_effort = "low";
	std::string error;
	UAM_ASSERT(!fixture.Start(&error));
	UAM_ASSERT(fixture.Session().pending_local_launch == nullptr);
	UAM_ASSERT(!fixture.Session().running);
#endif
}

UAM_TEST(RemoteGeminiThinkingLaunchInstallsItsCheckedHostManifest)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture("gemini-cli");
	fixture.app.settings.central_provider_configuration.enabled = false;
	fixture.app.chats.front().model_id = "gemini-3.1-pro-preview";
	fixture.app.chats.front().reasoning_effort = "medium";
	fixture.Checked("0.64.0");
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().running);
	UAM_ASSERT_EQ(fixture.Session().launch_model_options_id, fixture.app.chats.front().model_id);
	fixture.Session().current_model_id = "pro";
	UAM_ASSERT(!ProviderRuntimeRegistry::ResolveById("gemini-cli").AcpLaunchOptionsNeedModelRestart(fixture.Session(), fixture.app.chats.front().model_id));
	const auto manifest = nlohmann::json::parse(ReadFile(fixture.Session().provider_configuration_directory / "owner.json"));
	UAM_ASSERT_EQ(manifest["geminiThinking"]["cliVersion"], nlohmann::json("0.64.0"));
	UAM_ASSERT_EQ(manifest["geminiThinking"]["effort"], nlohmann::json("medium"));
#endif
}

UAM_TEST(GeminiTerminalDisabledSetupStillPreparesThinkingWithCheckedVersion)
{
	TempDir temp("uam-gemini-terminal-thinking");
	uam::AppState app; app.data_root = temp.root / "data";
	app.settings.central_provider_configuration.enabled = false;
	ChatSession chat; chat.id = "gemini-terminal"; chat.provider_id = "gemini-cli"; chat.model_id = "gemini-3.1-pro-preview";
	chat.reasoning_effort = "medium"; chat.workspace_directory = temp.root.string(); chat.uam_control_enabled = false;
	const auto host = uam::execution_hosts::LocalHost();
	auto& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(chat.provider_id, host.id)];
	version.execution_host = host; version.checked = version.supported = true; version.installed_version = "0.55.1";
	uam::CliTerminalState terminal;
	std::vector<std::string> argv{"gemini", "--model", chat.model_id};
	uam::provider_setup::Environment environment{{"GEMINI_CLI_HOME", (temp.root / "home").string()}, {"GEMINI_CLI_SYSTEM_SETTINGS_PATH", (temp.root / "system.json").string()}};
	std::string channel, error;
	UAM_ASSERT(!uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	UAM_ASSERT(error.empty());
	UAM_ASSERT(terminal.context_preparation != nullptr);
	app.cli_context_preparation_tasks.back().worker->join();
	UAM_ASSERT(uam::PrepareCliProviderHandoffAsync(app, terminal, chat, host, argv, environment, channel, error));
	const auto path = uam::paths::PathFromUtf8(uam::provider_setup::EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH"));
	const auto config = nlohmann::json::parse(ReadFile(path));
	UAM_ASSERT_EQ(config["modelConfigs"]["customOverrides"][0]["modelConfig"]["generateContentConfig"]["thinkingConfig"]["thinkingLevel"], nlohmann::json("MEDIUM"));
}

UAM_TEST(GeminiSerializedLiveModelEffortsRequireCurrentCheckedConnection)
{
	TempDir temp("uam-gemini-serialized-options");
	uam::AppState app; app.data_root = temp.root;
	app.provider_profiles = {ProviderProfileStore::DefaultGeminiProfile()};
	ChatSession chat; chat.id = "gemini-serialized"; chat.provider_id = "gemini-cli"; chat.workspace_directory = temp.root.string();
	chat.execution_host_id = "private-gemini";
	ExecutionHost host; host.id = chat.execution_host_id; host.transport = "ssh"; host.ssh_alias = "fixture-gemini";
	app.settings.execution_hosts.push_back(host); app.chats.push_back(chat);
	auto session = std::make_unique<uam::AcpSessionState>(); session->chat_id = chat.id; session->provider_id = chat.provider_id;
	session->session_ready = true; session->protocol_kind = "gemini-acp";
	uam::AcpModelState concrete; concrete.id = "gemini-3.1-pro-preview"; concrete.name = concrete.id;
	concrete.supported_reasoning_efforts = {"max"}; concrete.default_reasoning_effort = "max";
	session->available_models = {concrete}; app.acp_sessions.push_back(std::move(session));
	auto& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(chat.provider_id, host.id)];
	version.execution_host = host; version.checked = version.supported = true; version.installed_version = "0.55.1";
	auto state = uam_test::SerializeStateInline(app, true);
	UAM_ASSERT_EQ(state["chats"][0]["acpSession"]["availableModels"][0]["supportedReasoningEfforts"], nlohmann::json::array({"low", "medium", "high"}));
	version.execution_host.ssh_alias = "foreign-host";
	state = uam_test::SerializeStateInline(app, true);
	UAM_ASSERT(state["chats"][0]["acpSession"]["availableModels"][0]["supportedReasoningEfforts"].empty());
}

UAM_TEST(GeminiThinkingTrustEnvironmentMatchesSupportedPackageVersions)
{
	TempDir temp("uam-gemini-thinking-trust-environment");
	const auto home = temp.root / "home", workspace = temp.root / "workspace", override_path = temp.root / "trusted-override.json";
	fs::create_directories(home / ".gemini"); fs::create_directories(workspace / ".gemini");
	const auto overrides = [](const std::string& name) { return nlohmann::json{{"modelConfigs", {{"customOverrides", nlohmann::json::array({{{"match", {{"model", name}}}, {"modelConfig", {{"model", name}}}}})}}}}; };
	UAM_ASSERT(uam::io::WriteTextFile(home / ".gemini/settings.json", overrides("user").dump()));
	UAM_ASSERT(uam::io::WriteTextFile(workspace / ".gemini/settings.json", overrides("workspace").dump()));
	UAM_ASSERT(uam::io::WriteTextFile(home / ".gemini/trustedFolders.json", nlohmann::json{{workspace.string(), "TRUST_FOLDER"}}.dump()));
	UAM_ASSERT(uam::io::WriteTextFile(override_path, nlohmann::json{{workspace.string(), "DO_NOT_TRUST"}}.dump()));
	for (const std::string version : {"0.55.1", "0.64.0"})
	{
		std::string error;
		nlohmann::json thinking{{"model", "gemini-3.1-pro-preview"}, {"effort", "high"}, {"cliVersion", version}};
		uam::provider_setup::Environment base{{"GEMINI_CLI_HOME", home.string()}, {"GEMINI_CLI_TRUSTED_FOLDERS_PATH", override_path.string()},
		    {"GEMINI_CLI_TRUST_WORKSPACE", ""}, {"GEMINI_RESTRICTED_MODE", ""}, {"GEMINI_CLI_IDE_WORKSPACE_PATH", ""}, {"SANDBOX", ""}};
		auto config = nlohmann::json::object(); auto environment = base;
		UAM_ASSERT(uam::provider_setup::ApplyGeminiThinking(config, thinking, temp.root / "system.json", workspace, environment, error));
		UAM_ASSERT_EQ(config["modelConfigs"]["customOverrides"][0]["match"]["model"], nlohmann::json("user"));
		for (const std::string forced : {"GEMINI_CLI_TRUST_WORKSPACE", "GEMINI_RESTRICTED_MODE"})
		{
			config = {{"security", {{"folderTrust", {{"enabled", false}}}}}}; environment = base;
			uam::provider_setup::SetEnvironment(environment, forced, forced == "GEMINI_RESTRICTED_MODE" ? "true" : "false");
			UAM_ASSERT(uam::provider_setup::ApplyGeminiThinking(config, thinking, temp.root / "system.json", workspace, environment, error));
			UAM_ASSERT_EQ(config["modelConfigs"]["customOverrides"][0]["match"]["model"], nlohmann::json(version == "0.64.0" ? "user" : "workspace"));
		}
	}
}

UAM_TEST(GeminiThinkingNativeSettingsResolveSymlinksButRejectWorkspaceFileLinks)
{
	TempDir temp("uam-gemini-native-settings-links");
	fs::create_directories(temp.root / "real/.gemini");
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "real/.gemini/settings.json", "{\"ui\":{\"theme\":\"linked\"}}"));
	std::error_code ec; fs::create_directory_symlink(temp.root / "real", temp.root / "parent", ec);
	if (ec) return;
	nlohmann::json config; std::string error;
	UAM_ASSERT(uam::provider_setup::ReadOptionalGeminiSettings(temp.root / "parent/.gemini/settings.json", config, error));
	UAM_ASSERT_EQ(config["ui"]["theme"], nlohmann::json("linked"));
	fs::create_symlink(temp.root / "real/.gemini/settings.json", temp.root / "linked.json", ec);
	UAM_ASSERT(!ec);
	UAM_ASSERT(uam::provider_setup::ReadOptionalGeminiSettings(temp.root / "linked.json", config, error));
	UAM_ASSERT(!uam::provider_setup::ReadOptionalGeminiSettings(temp.root / "linked.json", config, error, true));
	fs::rename(temp.root / "real/.gemini/settings.json", temp.root / "real/native.json");
	fs::create_symlink(temp.root / "real/native.json", temp.root / "real/.gemini/settings.json", ec); UAM_ASSERT(!ec);
	uam::provider_setup::Environment environment{{"GEMINI_CLI_HOME", (temp.root / "real").string()}, {"GEMINI_CLI_TRUST_WORKSPACE", ""},
	    {"GEMINI_RESTRICTED_MODE", ""}, {"GEMINI_CLI_IDE_WORKSPACE_PATH", ""}, {"GEMINI_CLI_TRUSTED_FOLDERS_PATH", ""}};
	config = nlohmann::json::object();
	UAM_ASSERT(uam::provider_setup::ApplyGeminiThinking(config, {{"model", "gemini-3.1-pro-preview"}, {"effort", "high"}, {"cliVersion", "0.64.0"}},
	    temp.root / "system.json", temp.root / "parent", environment, error));
}

UAM_TEST(ClaudeTerminalExpertSettingsResolveNativeLinksAndPreserveParsedValues)
{
	TempDir temp("uam-claude-native-settings-links");
	fs::create_directories(temp.root / "real"); fs::create_directories(temp.root / "runtime");
	const std::string bytes = "\xef\xbb\xbf{\r\n\"fastMode\":false,\"permissions\":{\"deny\":[\"Old\"]},\"permissions\":{\"deny\":[\"Bash\"]}}\r\n";
	UAM_ASSERT(uam::io::WriteTextFile(temp.root / "real/expert.json", bytes));
	std::error_code ec; fs::create_directory_symlink(temp.root / "real", temp.root / "parent", ec);
	if (ec) return;
	fs::create_symlink(temp.root / "real/expert.json", temp.root / "parent/linked.json", ec); UAM_ASSERT(!ec);
	std::vector<std::string> argv{"claude", "--settings", "linked.json"}; std::string error;
	UAM_ASSERT(uam::provider_setup::ApplyClaudeTerminalFastMode(temp.root / "runtime", temp.root / "parent", argv, true, error));
	const auto config = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(argv[2])));
	UAM_ASSERT(config["fastMode"].get<bool>());
	UAM_ASSERT_EQ(config["permissions"]["deny"], nlohmann::json::array({"Bash"}));
	UAM_ASSERT_EQ(ReadFile(temp.root / "real/expert.json"), bytes);
}

UAM_TEST(GeminiPromptOmitsGenericEffortWhileOtherAcpProvidersRetainIt)
{
	uam::AcpSessionState session; session.session_id = "private-session";
	uam::AcpModelState model; model.id = "gemini-3.1-pro-preview"; model.supported_reasoning_efforts = {"high"};
	session.available_models = {model};
	ChatSession chat; chat.model_id = model.id; chat.reasoning_effort = "high";
	std::string method;
	const auto gemini = ProviderRuntimeRegistry::ResolveById("gemini-cli").OnAcpBuildPrompt(session, 1, "private fixture", chat, method);
	UAM_ASSERT(!gemini["params"].contains("reasoningEffort"));
	const auto opencode = ProviderRuntimeRegistry::ResolveById("opencode-cli").IProviderRuntime::OnAcpBuildPrompt(session, 2, "private fixture", chat, method);
	UAM_ASSERT_EQ(opencode["params"]["reasoningEffort"], nlohmann::json("high"));
}

UAM_TEST(GeminiGoalDifferentLaunchModelUsesDefaultWithoutMutatingSavedEffort)
{
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture("gemini-cli");
	fixture.app.settings.central_provider_configuration.enabled = false;
	fixture.app.chats.front().model_id = "gemini-3.1-pro-preview";
	fixture.app.chats.front().reasoning_effort = "medium";
	fixture.Session().goal_turn_model_id = "gemini-3-pro-preview";
	fixture.Checked("0.64.0");
	UAM_ASSERT(fixture.Start());
	UAM_ASSERT(fixture.Session().running);
	UAM_ASSERT(fixture.Session().provider_configuration_directory.empty());
	UAM_ASSERT_EQ(fixture.app.chats.front().reasoning_effort, std::string("medium"));
#endif
}

UAM_TEST(GeminiLaunchRestartUsesCapturedModelInsteadOfReportedAlias)
{
	uam::AcpSessionState session; session.launch_model_options_id = "gemini-3.1-pro-preview";
	session.current_model_id = "pro";
	const auto& gemini = ProviderRuntimeRegistry::ResolveById("gemini-cli");
	UAM_ASSERT(!gemini.AcpLaunchOptionsNeedModelRestart(session, "gemini-3.1-pro-preview"));
	UAM_ASSERT(gemini.AcpLaunchOptionsNeedModelRestart(session, "gemini-3-pro-preview"));
	session.current_model_id = "unrelated-live-label";
	UAM_ASSERT(!gemini.AcpLaunchOptionsNeedModelRestart(session, "gemini-3.1-pro-preview"));
	UAM_ASSERT(!ProviderRuntimeRegistry::ResolveById("codex-cli").AcpLaunchOptionsNeedModelRestart(session, "other"));
}

UAM_TEST(NativeSettingsHomeResolutionUsesPlatformIdentityWithoutGlobalMutation)
{
	const auto original_home = uam::env::GetNonEmptyString("HOME");
#if defined(_WIN32)
	UAM_ASSERT_EQ(uam::platform::ResolveNativeUserHomePath("C:/GitBash/home", "C:/Users/Native"), std::optional<fs::path>(fs::path("C:/Users/Native")));
#else
	UAM_ASSERT_EQ(uam::platform::ResolveNativeUserHomePath("/private/native-home", "C:/Users/Foreign"), std::optional<fs::path>(fs::path("/private/native-home")));
#endif
	const auto fallback = uam::platform::ResolveNativeUserHomePath("", "");
	UAM_ASSERT(fallback.has_value());
	UAM_ASSERT(fallback->is_absolute());
	UAM_ASSERT_EQ(uam::env::GetNonEmptyString("HOME"), original_home);
}

UAM_TEST(GeminiThinkingRejectsShellWrappersAndLegacyRemoteNewLaunches)
{
	TempDir temp("uam-gemini-thinking-wrapper");
	AppSettings settings; settings.central_provider_configuration.enabled = false;
	ChatSession chat; chat.provider_id = "gemini-cli"; chat.model_id = "gemini-3.1-pro-preview"; chat.reasoning_effort = "high";
	uam::ProviderConfigurationBundle bundle; std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, "0.64.0"));
	uam::provider_setup::Environment environment{{"GEMINI_CLI_HOME", (temp.root / "home").string()}, {"GEMINI_CLI_SYSTEM_SETTINGS_PATH", (temp.root / "system.json").string()}};
	std::vector<std::string> argv{"bash", "-lc", "gemini"};
	UAM_ASSERT(!uam::provider_setup::Apply("gemini-cli", bundle.local_directory, temp.root, argv, environment, error));
	UAM_ASSERT(error.find("wrapper") != std::string::npos);
#if defined(__APPLE__)
	RemoteOpenCodeVersionLaunchFixture fixture("gemini-cli");
	fixture.app.chats.front().model_id = chat.model_id; fixture.app.chats.front().reasoning_effort = chat.reasoning_effort;
	fixture.app.settings.execution_hosts.back().runner_protocol_version = 2;
	fixture.Checked("0.64.0");
	UAM_ASSERT(!fixture.Start(&error));
	UAM_ASSERT(error.find("Update the SSH helper") != std::string::npos);
	UAM_ASSERT(!fixture.Session().running);
#endif
}

UAM_TEST(GeminiRelativeNativeSettingsPathsResolveOnTheLaunchWorkspace)
{
	TempDir temp("uam-gemini-relative-native-settings");
	const auto workspace = temp.root / "workspace"; fs::create_directories(workspace / "home/.gemini");
	UAM_ASSERT(uam::io::WriteTextFile(workspace / "system.json", "{\"ui\":{\"theme\":\"workspace-source\"}}"));
	UAM_ASSERT(uam::io::WriteTextFile(workspace / "trust.json", nlohmann::json{{workspace.string(), "TRUST_FOLDER"}}.dump()));
	UAM_ASSERT(uam::io::WriteTextFile(workspace / "home/.gemini/settings.json", "{\"modelConfigs\":{\"customOverrides\":[{\"match\":{\"model\":\"relative-user\"},\"modelConfig\":{\"model\":\"relative-user\"}}]}}"));
	AppSettings settings; settings.central_provider_configuration.enabled = false;
	ChatSession chat; chat.provider_id = "gemini-cli"; chat.model_id = "gemini-3.1-pro-preview"; chat.reasoning_effort = "high";
	uam::ProviderConfigurationBundle bundle; std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, uam::execution_hosts::LocalHost(), workspace, bundle, error, nullptr, "0.64.0"));
	uam::provider_setup::Environment environment{{"GEMINI_CLI_HOME", "home"}, {"GEMINI_CLI_SYSTEM_SETTINGS_PATH", "system.json"},
	    {"GEMINI_CLI_TRUSTED_FOLDERS_PATH", "trust.json"}, {"GEMINI_CLI_IDE_WORKSPACE_PATH", ""}, {"GEMINI_RESTRICTED_MODE", ""}, {"GEMINI_CLI_TRUST_WORKSPACE", ""}};
	std::vector<std::string> argv{"gemini", "--acp"};
	UAM_ASSERT(uam::provider_setup::Apply("gemini-cli", bundle.local_directory, workspace, argv, environment, error));
	const auto generated = nlohmann::json::parse(ReadFile(uam::paths::PathFromUtf8(uam::provider_setup::EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH"))));
	UAM_ASSERT_EQ(generated["ui"]["theme"], nlohmann::json("workspace-source"));
	UAM_ASSERT_EQ(generated["modelConfigs"]["customOverrides"][0]["match"]["model"], nlohmann::json("relative-user"));
}

UAM_TEST(GeminiTrustRulesNormalizeRelativeSpecificityAndRejectInvalidLevels)
{
	TempDir temp("uam-gemini-trust-rule-specificity");
	const auto workspace = temp.root / "project"; fs::create_directories(workspace / ".gemini");
	UAM_ASSERT(uam::io::WriteTextFile(workspace / ".gemini/settings.json", "{\"modelConfigs\":{\"customOverrides\":[{\"match\":{\"model\":\"workspace\"},\"modelConfig\":{\"model\":\"workspace\"}}]}}"));
	const auto trust_path = temp.root / "trust.json";
	UAM_ASSERT(uam::io::WriteTextFile(trust_path, nlohmann::json{{temp.root.string(), "TRUST_FOLDER"}, {".", "DO_NOT_TRUST"}}.dump()));
	uam::provider_setup::Environment environment{{"GEMINI_CLI_HOME", (temp.root / "home").string()}, {"GEMINI_CLI_TRUSTED_FOLDERS_PATH", trust_path.string()},
	    {"GEMINI_CLI_TRUST_WORKSPACE", ""}, {"GEMINI_RESTRICTED_MODE", ""}, {"GEMINI_CLI_IDE_WORKSPACE_PATH", ""}};
	const nlohmann::json thinking{{"model", "gemini-3.1-pro-preview"}, {"effort", "high"}, {"cliVersion", "0.64.0"}};
	auto config = nlohmann::json::object(); std::string error;
	UAM_ASSERT(uam::provider_setup::ApplyGeminiThinking(config, thinking, temp.root / "system.json", workspace, environment, error));
	UAM_ASSERT_EQ(config["modelConfigs"]["customOverrides"].size(), std::size_t{3}); // Only UAM's rows; the more specific native denial wins.
	UAM_ASSERT(uam::io::WriteTextFile(trust_path, nlohmann::json{{workspace.string(), "INVALID"}}.dump()));
	config = nlohmann::json::object();
	UAM_ASSERT(!uam::provider_setup::ApplyGeminiThinking(config, thinking, temp.root / "system.json", workspace, environment, error));
}

UAM_TEST(PreparedVersionWaitExpiredBranchReservationKeepsLaunch)
{
#if defined(__APPLE__)
	// Reuse the genuine public-Send version-wait fixture, stopping before Checked/Start.
	for (const std::string condition : {"absent", "live", "expired"})
	{
		RemoteOpenCodeVersionLaunchFixture fixture;
		fixture.app.settings.provider_chat_defaults["opencode-cli"].feature_preference = "provider";
		fixture.app.chats.front().model_id = "private/selected-model";
		fixture.app.chats.front().memory_enabled = false; fixture.app.chats.front().memory_level = "off";
		fixture.Session().goal_turn_model_id = "private/previous-model";
		std::string error;
		UAM_ASSERT(uam::SendAcpPrompt(fixture.app, fixture.app.chats.front().id, "Private authored version-wait input", &error));
		UAM_ASSERT(error.empty());
		auto& session = fixture.Session();
		const auto packet = session.pending_local_launch;
		UAM_ASSERT(packet && !session.running && session.prompt_request_id == 0);
		UAM_ASSERT_EQ(session.goal_turn_model_id, fixture.app.chats.front().model_id);
		const auto messages = fixture.app.chats.front().messages;
		UAM_ASSERT(!messages.empty());
		UAM_ASSERT_EQ(messages.back().content, std::string("Private authored version-wait input"));
		const auto queued = session.queued_prompt;
		UAM_ASSERT(queued.find(messages.back().content) != std::string::npos);
		const auto queue = session.queued_user_prompts;
		const auto durable_queue = fixture.app.chats.front().acp_queued_prompts;
		const auto model = fixture.app.chats.front().model_id;
		const auto turn_model = session.goal_turn_model_id;
		const auto native_id = fixture.app.chats.front().native_session_id;
		const auto methods = session.pending_request_methods;
		const int next_request = session.next_request_id;
		const auto check = fixture.app.runtime_cli_version_check_task.state;
		UAM_ASSERT(check && !check->completed.load());
		UAM_ASSERT(fixture.app.runtime_cli_version_check_task.running && !fixture.app.runtime_cli_version_check_task.worker);
		UAM_ASSERT_EQ(fixture.app.runtime_cli_version_provider_id, std::string("codex-cli"));
		UAM_ASSERT(check->result.output.empty() && check->result.error.empty());
		UAM_ASSERT(methods.empty() && !session.stdin_writer && session.last_process_id.empty());
		UAM_ASSERT(session.child_pid == -1 && session.watchdog_pid == -1);
		UAM_ASSERT(session.stdin_write_fd == -1 && session.stdout_read_fd == -1 && session.stderr_read_fd == -1);
		UAM_ASSERT(session.stdout_buffer.empty() && session.stderr_buffer.empty());
		std::shared_ptr<uam::BranchPreparationOwnership> owner;
		if (condition != "absent")
		{
			owner = ChatDomainService().BeginBranchPreparation(fixture.app, fixture.app.chats.front().id, "");
			UAM_ASSERT(owner && fixture.app.branch_preparations.at(fixture.app.chats.front().id).lock() == owner);
			if (condition == "expired")
			{
				owner.reset();
				UAM_ASSERT(fixture.app.branch_preparations.contains(fixture.app.chats.front().id));
				UAM_ASSERT(fixture.app.branch_preparations.at(fixture.app.chats.front().id).expired());
			}
		}
		else
			UAM_ASSERT(!fixture.app.branch_preparations.contains(fixture.app.chats.front().id));
		(void)uam::PollAllAcpSessions(fixture.app);
		if (condition == "live")
		{
			UAM_ASSERT(!session.pending_local_launch);
			UAM_ASSERT(session.last_error.find("The chat changed") != std::string::npos);
			UAM_ASSERT(owner && !owner->cancellation.stop_requested());
		}
		else
		{
			UAM_ASSERT(session.pending_local_launch == packet); // Intended expired-entry RED: public Poll discarded the genuine launch packet.
			UAM_ASSERT(session.last_error.empty());
			UAM_ASSERT_EQ(session.queued_prompt, queued);
			UAM_ASSERT_EQ(session.queued_user_prompts, queue);
			UAM_ASSERT_EQ(fixture.app.chats.front().acp_queued_prompts, durable_queue);
			UAM_ASSERT_EQ(fixture.app.chats.front().messages, messages);
		}
		UAM_ASSERT_EQ(fixture.app.chats.front().model_id, model);
		UAM_ASSERT_EQ(session.goal_turn_model_id, turn_model);
		UAM_ASSERT_EQ(fixture.app.chats.front().native_session_id, native_id);
		UAM_ASSERT(!session.running && !session.session_ready && !session.stdin_writer && session.last_process_id.empty());
		UAM_ASSERT(session.child_pid == -1 && session.watchdog_pid == -1);
		UAM_ASSERT(session.stdin_write_fd == -1 && session.stdout_read_fd == -1 && session.stderr_read_fd == -1);
		UAM_ASSERT(session.stdout_buffer.empty() && session.stderr_buffer.empty());
		UAM_ASSERT_EQ(session.pending_request_methods, methods);
		UAM_ASSERT_EQ(session.next_request_id, next_request);
		UAM_ASSERT_EQ(session.prompt_request_id, 0);
		UAM_ASSERT(!fixture.app.chats.front().remote_process_exists && fixture.app.chats.front().remote_pending_requests.empty());
		UAM_ASSERT(fixture.app.pending_acp_remote_stops.empty() && fixture.app.acp_process_stop_tasks.empty() && fixture.app.cli_terminals.empty());
		UAM_ASSERT(fixture.app.runtime_cli_version_check_task.running && fixture.app.runtime_cli_version_check_task.state == check);
		UAM_ASSERT(!fixture.app.runtime_cli_version_check_task.worker && !check->completed.load());
		UAM_ASSERT(check->result.output.empty() && check->result.error.empty());
		UAM_ASSERT_EQ(fixture.app.runtime_cli_version_provider_id, std::string("codex-cli"));
	}
#endif
}

UAM_TEST(OpenCodeUamControlDeadlineTargetsOnlyCheckedEnabledHostLaunches)
{
	TempDir temp("uam-opencode-owned-deadline-gate");
	struct Scenario
	{
		std::string provider;
		std::string version;
		bool enabled;
		bool explicitly_disabled;
		int override_value; // -1: inherited, 0: disabled, 1: enabled.
		bool other_host;
		bool expected;
	};
	const std::vector<Scenario> scenarios{
	    {"opencode-cli", "1.19.3", true, false, -1, false, true},
	    {"opencode-cli", "1.19.3", false, false, -1, false, false},
	    {"opencode-cli", "1.19.3", true, true, 1, false, false},
	    {"opencode-cli", "1.19.3", true, false, 0, false, false},
	    {"opencode-cli", "1.19.3", false, false, 1, false, true},
	    {"opencode-cli", "1.19.3", true, false, 0, true, true},
	    {"opencode-cli", "1.18.35", true, false, -1, false, false},
	    {"opencode-cli", "1.19.4", true, false, -1, false, false},
	    {"opencode-cli", "", true, false, -1, false, false},
	    {"codex-cli", "1.19.3", true, false, -1, false, false},
	    {"gemini-cli", "1.19.3", true, false, -1, false, false},
	    {"claude-cli", "1.19.3", true, false, -1, false, false},
	    {"copilot-cli", "1.19.3", true, false, -1, false, false},
	    {"antigravity-cli", "1.19.3", true, false, -1, false, false}};
	for (const bool remote : {false, true})
	{
		ExecutionHost host = uam::execution_hosts::LocalHost();
		if (remote) { host.id = "private-deadline-host"; host.transport = "ssh"; host.ssh_alias = "private-fixture"; }
		for (const Scenario& scenario : scenarios)
		{
			AppSettings settings;
			settings.central_provider_configuration.enabled = false;
			ChatSession chat;
			chat.provider_id = scenario.provider;
			chat.execution_host_id = host.id;
			chat.uam_control_enabled = scenario.enabled;
			chat.uam_control_explicitly_disabled = scenario.explicitly_disabled;
			if (scenario.override_value >= 0)
				settings.central_provider_configuration.mcp_overrides.push_back({scenario.provider, scenario.other_host ? "other-host" : host.id, "uam-mcp", scenario.override_value != 0});
			uam::ProviderConfigurationBundle bundle;
			std::string error;
			UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, nullptr, scenario.version));
			UAM_ASSERT_EQ(bundle.manifest.is_object() && bundle.manifest.value("openCodeUamControlDeadline", false), scenario.expected);
			if (scenario.expected)
			{
				UAM_ASSERT(!bundle.local_directory.empty());
				UAM_ASSERT(bundle.manifest["mcpOnly"].get<bool>());
				UAM_ASSERT(bundle.manifest["mcpServers"].empty());
				UAM_ASSERT(bundle.files.empty());
				UAM_ASSERT_EQ(nlohmann::json::parse(ReadFile(bundle.local_directory / "owner.json")), bundle.manifest);
			}
			else UAM_ASSERT(!bundle.manifest.contains("openCodeUamControlDeadline"));
		}
	}
}

UAM_TEST(OpenCodeUamControlDeadlineUsesOwnedProfileAndPreservesNativePolicy)
{
	TempDir temp("uam-opencode-owned-deadline-profile");
	AppSettings settings;
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	chat.uam_control_enabled = true;
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, "1.19.3", true));
	const auto workspace_config = temp.root / "opencode.json";
	const auto native_home_config = temp.root / "native-home" / "opencode.json";
	fs::create_directories(native_home_config.parent_path());
	const std::string sentinel = R"({"experimental":{"mcp_timeout":300000},"mcp":{"unrelated":{"type":"local","command":["never-run"],"timeout":450000}}})";
	UAM_ASSERT(uam::io::WriteTextFile(workspace_config, sentinel));
	UAM_ASSERT(uam::io::WriteTextFile(native_home_config, sentinel));
	const nlohmann::json original{{"experimental", {{"mcp_timeout", 300000}, {"unrelated", true}}},
	    {"mcp", {{"unrelated", {{"type", "local"}, {"command", {"never-run"}}, {"timeout", 450000}}}}},
	    {"permission", {{"edit", "deny"}}}, {"instructions", {"existing.md"}}};
	std::vector<std::string> argv{"opencode", "acp"};
	uam::provider_setup::Environment environment{{"OPENCODE_CONFIG_CONTENT", original.dump()}, {"OPENCODE_CONFIG_DIR", native_home_config.parent_path().string()}};
	const auto before_argv = argv;
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
	auto actual = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
	UAM_ASSERT_EQ(actual["mcp"]["uam-control"], (nlohmann::json{{"type", "local"}, {"command", nlohmann::json::array()}, {"enabled", false}, {"timeout", 7200000}}));
	actual["mcp"].erase("uam-control");
	UAM_ASSERT_EQ(actual, original);
	UAM_ASSERT_EQ(argv, before_argv);
	UAM_ASSERT_EQ(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_DIR"), native_home_config.parent_path().string());
	UAM_ASSERT_EQ(ReadFile(workspace_config), sentinel);
	UAM_ASSERT_EQ(ReadFile(native_home_config), sentinel);

	// A complete app-owned terminal server keeps its real command/environment and enabled state.
	const nlohmann::json session_servers = nlohmann::json::array({{{"name", "uam-control"}, {"command", "private-owned-uam"},
	    {"args", {"--uam-control-mcp"}}, {"env", nlohmann::json::array({{{"name", "PRIVATE_FIXTURE"}, {"value", "owned-value"}}})}}});
	environment = {{"OPENCODE_CONFIG_CONTENT", original.dump()}};
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error, session_servers));
	actual = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
	UAM_ASSERT_EQ(actual["mcp"]["uam-control"], (nlohmann::json{{"type", "local"}, {"command", {"private-owned-uam", "--uam-control-mcp"}},
	    {"environment", {{"PRIVATE_FIXTURE", "owned-value"}}}, {"enabled", true}, {"timeout", 7200000}}));
	actual["mcp"].erase("uam-control");
	UAM_ASSERT_EQ(actual, original);

	for (const nlohmann::json explicit_record : {nlohmann::json{{"enabled", false}},
	    nlohmann::json{{"type", "local"}, {"command", {"explicit-owned-command"}}, {"timeout", 5000}},
	    nlohmann::json{{"type", "local"}, {"command", {"explicit-owned-command"}}, {"timeout", 300000}}})
	{
		auto configured = original;
		configured["mcp"]["uam-control"] = explicit_record;
		environment = {{"OPENCODE_CONFIG_CONTENT", configured.dump()}};
		UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
		UAM_ASSERT_EQ(nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT")), configured);
		const auto unchanged = environment;
		UAM_ASSERT(!uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error, session_servers));
		UAM_ASSERT(error.find("conflict") != std::string::npos);
		UAM_ASSERT_EQ(environment, unchanged);
	}
	UAM_ASSERT_EQ(ReadFile(workspace_config), sentinel);
	UAM_ASSERT_EQ(ReadFile(native_home_config), sentinel);
}

UAM_TEST(OpenCodeUamControlDeadlineRejectsMalformedHintWithoutChangingOtherLaunches)
{
	std::string error;
	for (const nlohmann::json hint : {nlohmann::json("true"), nlohmann::json(1), nlohmann::json(nullptr), nlohmann::json::object()})
	{
		const nlohmann::json manifest{{"format", 1}, {"files", nlohmann::json::object()}, {"openCodeUamControlDeadline", hint}};
		UAM_ASSERT(!uam::provider_setup::ValidateManifest(manifest, error));
	}
	TempDir temp("uam-opencode-owned-deadline-legacy");
	AppSettings settings;
	settings.central_provider_configuration.enabled = true;
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	chat.uam_control_enabled = false;
	uam::ProviderConfigurationBundle bundle;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, "1.19.3"));
	std::vector<std::string> argv{"opencode", "acp"};
	const nlohmann::json native{{"experimental", {{"mcp_timeout", 300000}}}, {"permission", {{"edit", "deny"}}}};
	uam::provider_setup::Environment environment{{"OPENCODE_CONFIG_CONTENT", native.dump()}};
	UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
	const auto actual = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
	UAM_ASSERT(!actual.contains("mcp"));
	UAM_ASSERT_EQ(actual["experimental"], native["experimental"]);
	UAM_ASSERT_EQ(actual["permission"], native["permission"]);
}

UAM_TEST(OpenCodeProviderRequestTimeoutFollowsTurnTimeout)
{
	// OpenCode's own provider request timeout (5 minutes in the reported configuration) must not end a turn
	// before UAM's adjustable turn timeout; the launch model's provider receives the same value.
	TempDir temp("uam-opencode-request-timeout");
	AppSettings settings;
	settings.central_provider_configuration.enabled = false;
	settings.active_turn_inactivity_timeout_seconds = 2700;
	ChatSession chat;
	chat.provider_id = "opencode-cli";
	chat.model_id = "ollama/qwen3:32b";
	for (const bool remote : {false, true})
	{
		ExecutionHost host = uam::execution_hosts::LocalHost();
		if (remote) { host.id = "private-timeout-host"; host.transport = "ssh"; host.ssh_alias = "private-fixture"; }
		chat.execution_host_id = host.id;
		uam::ProviderConfigurationBundle bundle;
		std::string error;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, host, temp.root, bundle, error, nullptr, "1.18.35"));
		UAM_ASSERT_EQ(bundle.manifest["openCodeRequestTimeout"], (nlohmann::json{{"provider", "ollama"}, {"milliseconds", 2700000}}));
		UAM_ASSERT(uam::provider_setup::ValidateManifest(bundle.manifest, error));
		std::vector<std::string> argv{"opencode", "acp"};
		const nlohmann::json native{{"provider", {{"ollama", {{"options", {{"baseURL", "http://private-fixture:11434/v1"}, {"timeout", 300000}}}}}}}};
		uam::provider_setup::Environment environment{{"OPENCODE_CONFIG_CONTENT", native.dump()}};
		UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
		const auto actual = nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"));
		UAM_ASSERT_EQ(actual["provider"]["ollama"]["options"]["timeout"], nlohmann::json(2700000));
		UAM_ASSERT_EQ(actual["provider"]["ollama"]["options"]["baseURL"], native["provider"]["ollama"]["options"]["baseURL"]);
	}
	{
		// Only ever raise OpenCode's limit: a larger inline value, an inline `false` and a UAM value at or below
		// OpenCode's 5-minute default leave the inline configuration unchanged.
		uam::ProviderConfigurationBundle bundle;
		std::string error;
		chat.execution_host_id = "local";
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, "1.18.35"));
		for (const nlohmann::json kept : {nlohmann::json(false), nlohmann::json(5400000)})
		{
			std::vector<std::string> argv{"opencode", "acp"};
			const nlohmann::json native{{"provider", {{"ollama", {{"options", {{"timeout", kept}}}}}}}};
			uam::provider_setup::Environment environment{{"OPENCODE_CONFIG_CONTENT", native.dump()}};
			UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, environment, error));
			UAM_ASSERT_EQ(nlohmann::json::parse(uam::provider_setup::EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT"))["provider"]["ollama"]["options"]["timeout"], kept);
		}
		// The launch records only what OpenCode actually received.
		std::vector<std::string> argv{"opencode", "acp"};
		uam::provider_setup::Environment written;
		UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, written, error));
		UAM_ASSERT_EQ(uam::provider_setup::AppliedOpenCodeRequestTimeoutSeconds(bundle.manifest, &written), 2700);
		uam::provider_setup::Environment kept{{"OPENCODE_CONFIG_CONTENT", R"({"provider":{"ollama":{"options":{"timeout":false}}}})"}};
		UAM_ASSERT(uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, temp.root, argv, kept, error));
		UAM_ASSERT_EQ(uam::provider_setup::AppliedOpenCodeRequestTimeoutSeconds(bundle.manifest, &kept), 0);
		UAM_ASSERT_EQ(uam::provider_setup::AppliedOpenCodeRequestTimeoutSeconds(bundle.manifest, nullptr), 2700);
		// A value at or below OpenCode's 5-minute default is never sent, so nothing is recorded or restarted for it.
		AppSettings short_limit = settings;
		short_limit.active_turn_inactivity_timeout_seconds = 240;
		UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", short_limit, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, "1.18.35"));
		UAM_ASSERT(!bundle.manifest.contains("openCodeRequestTimeout"));
		UAM_ASSERT_EQ(uam::provider_setup::AppliedOpenCodeRequestTimeoutSeconds(bundle.manifest, nullptr), 0);
	}
	// No provider prefix means no known provider to configure; nothing is invented.
	chat.execution_host_id = "local";
	chat.model_id.clear();
	uam::ProviderConfigurationBundle bundle;
	std::string error;
	UAM_ASSERT(uam::PrepareProviderConfiguration(temp.root / "data", settings, chat, uam::execution_hosts::LocalHost(), temp.root, bundle, error, nullptr, "1.18.35"));
	UAM_ASSERT(!bundle.manifest.contains("openCodeRequestTimeout"));
	for (const nlohmann::json hint : {nlohmann::json(true), nlohmann::json{{"provider", "ollama"}, {"milliseconds", 1000}}, nlohmann::json{{"provider", "../x"}, {"milliseconds", 60000}}})
		UAM_ASSERT(!uam::provider_setup::ValidateManifest(nlohmann::json{{"format", 1}, {"files", nlohmann::json::object()}, {"openCodeRequestTimeout", hint}}, error));
}

UAM_TEST(LocalSessionReceiptOwnershipIgnoresForeignHostHealthPublication)
{
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	// Pure state publication: no command worker, provider, helper or process is launched.
	uam::AppState app;
	app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
	ChatSession chat;
	chat.id = "local-launch-health-publication";
	chat.provider_id = "codex-cli";
	chat.execution_host_id = "local";
	chat.native_session_id = "0194c9a0-1111-7111-8111-111111111111";
	uam::AcpSessionState session;
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	session.session_id = chat.native_session_id;
	session.protocol_kind = "codex-app-server";
	ExecutionHost foreign{"private-foreign-health-fixture", "Private", "ssh", "private-fixture", "ready", "development", "linux", "x86_64", "", "runner", 3};
	app.settings.execution_hosts.push_back(foreign);
	auto& task = app.runtime_cli_version_check_task;
	task.execution_host = foreign;
	task.running = true;
	task.state = std::make_shared<AsyncProcessTaskState>();
	task.state->result.output = "codex-cli 0.0.1";
	task.state->remote_helper_connected = true;
	task.state->completed.store(true, std::memory_order_release);
	app.runtime_cli_version_provider_id = "codex-cli";
	const auto before = uam::acp_detail::LocalSessionReceiptOwnership(app, session, chat);
	ProviderCliCompatibilityService().Poll(app);
	UAM_ASSERT(!task.running && !task.state && !task.worker);
	UAM_ASSERT(app.remote_host_health_changed);
	const auto after = uam::acp_detail::LocalSessionReceiptOwnership(app, session, chat);
	// Genuine target ownership changes must remain observable.
	chat.native_session_id = "0194c9a0-2222-7222-8222-222222222222";
	UAM_ASSERT(uam::acp_detail::LocalSessionReceiptOwnership(app, session, chat) != after);
	UAM_ASSERT_EQ(after, before);
#endif
}


UAM_TEST(LocalCodexDeferredConfigurationSurvivesForeignVersionHealthPublication)
{
#if defined(__APPLE__) && UAM_ENABLE_RUNTIME_CODEX_CLI
	TempDir temp("uam-local-codex-deferred-health");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile()};
	const auto private_bin = temp.root / "bin";
	const auto private_codex = private_bin / "codex";
	const auto launch_marker = temp.root / "private-codex-started";
	fs::create_directories(private_bin);
	// Codex's structured adapter intentionally ignores interactive_command.
	// Its literal argv[0] is resolved from PATH before any platform fallback.
	const std::string script = "#!/bin/sh\n" +
	    uam::shell::JoinEscapedArgs({"printf", "private-codex-fixture"}) + " > " +
	    uam::shell::JoinEscapedArgs({launch_marker.string()}) + "\nexec /bin/cat >/dev/null\n";
	UAM_ASSERT(uam::io::WriteTextFile(private_codex, script));
	fs::permissions(private_codex, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec, fs::perm_options::replace);
	UAM_ASSERT(fs::is_regular_file(private_codex) && !fs::is_symlink(private_codex));
	UAM_ASSERT((fs::status(private_codex).permissions() & fs::perms::owner_exec) != fs::perms::none);
	UAM_ASSERT_EQ(ReadFile(private_codex), script);
	ScopedEnvVar private_path("PATH", private_bin.string() + ":/usr/bin:/bin");
	UAM_ASSERT_EQ(uam::env::GetNonEmptyString("PATH"), std::optional<std::string>(private_bin.string() + ":/usr/bin:/bin"));
	app.settings.git_auto_worktree = false;
	app.settings.central_provider_configuration.enabled = true;
	app.settings.central_provider_configuration.uam_control_enabled = false;
	app.settings.provider_chat_defaults["codex-cli"].feature_preference = "uam";
	ChatSession value;
	value.id = "local-codex-deferred-health";
	value.provider_id = "codex-cli";
	value.execution_host_id = "local";
	value.workspace_directory = temp.root.string();
	value.native_session_id = "0194c9a0-1111-7111-8111-111111111111";
	app.chats.push_back(value);
	auto& chat = app.chats.front();
	auto& session = uam::acp_detail::EnsureAcpSessionForChat(app, chat);
	struct PrivateProcessCleanup
	{
		uam::AcpSessionState& session;
		~PrivateProcessCleanup()
		{
			auto& process = PlatformServicesFactory::Instance().process_service;
			process.StopStdioProcess(session, true);
			process.CloseStdioProcessHandles(session);
		}
	} cleanup{session};
	const auto planned_argv = uam::acp_detail::BuildAcpLaunchArgv(app.provider_profiles.front(), chat);
	UAM_ASSERT(!planned_argv.empty() && planned_argv.front() == "codex");
	UAM_ASSERT(!fs::exists(launch_marker));
	ExecutionHost foreign{"private-foreign-health", "Private", "ssh", "private-fixture", "ready", "development", "linux", "x86_64", "", "runner", 3};
	app.settings.execution_hosts.push_back(foreign);
	auto& task = app.runtime_cli_version_check_task;
	task.running = true;
	task.execution_host = foreign;
	task.state = std::make_shared<AsyncProcessTaskState>();
	app.runtime_cli_version_provider_id = "codex-cli";
	UAM_ASSERT(uam::acp_detail::ShouldDeferLocalAcpConfiguration(app, session, chat));
	std::string error;
	UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, session, chat, &error));
	UAM_ASSERT(error.empty() && session.pending_local_launch && !session.running);
	UAM_ASSERT(!session.worktree_launch_pending && session.child_pid == -1 && session.watchdog_pid == -1);
	const auto packet = session.pending_local_launch;
	const auto incarnation = chat.metadata_incarnation;
	const auto workspace = chat.workspace_directory;
	const auto native_id = chat.native_session_id;
	// Publish only after configuration has captured its owner. The real Start
	// consumes this result after its first fence and before its final fence.
	task.state->result.ok = true;
	task.state->result.exit_code = 0;
	task.state->result.output = "0.0.1\n";
	task.state->remote_helper_connected = true;
	task.state->completed.store(true, std::memory_order_release);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	bool accepted = true;
	do
	{
		error.clear();
		accepted = uam::acp_detail::StartAcpProcessForChat(app, session, chat, &error);
		if (!accepted || session.running) break;
		// After configuration the provider process is created on the launch worker, in its own task.
		UAM_ASSERT(session.pending_local_launch == packet || uam::acp_detail::AcpProcessCreationPending(session));
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	} while (std::chrono::steady_clock::now() < deadline);
	UAM_ASSERT(accepted && error.empty());
	UAM_ASSERT(app.remote_host_health_changed && !task.running && !task.state && !task.worker);
	UAM_ASSERT_EQ(chat.metadata_incarnation, incarnation);
	UAM_ASSERT_EQ(chat.workspace_directory, workspace);
	UAM_ASSERT_EQ(chat.native_session_id, native_id);
	UAM_ASSERT(!session.pending_local_launch && session.running && !session.session_ready);
	UAM_ASSERT(session.child_pid > 0 && session.watchdog_pid > 0);
	// The fixture's shell redirection creates the marker before printf writes it,
	// so wait for the expected content rather than only for the file to exist.
	const auto marker_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while ((!fs::exists(launch_marker) || ReadFile(launch_marker) != "private-codex-fixture") && std::chrono::steady_clock::now() < marker_deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	UAM_ASSERT_EQ(ReadFile(launch_marker), std::string("private-codex-fixture"));
	UAM_ASSERT_EQ(ReadFile(private_codex), script);
	// No Send/Poll/provider protocol peer is used. The owned shell immediately
	// execs an absolute inert cat sink; cleanup always stops/reaps/closes it.
	UAM_ASSERT(session.prompt_request_id == 0 && !session.processing);
	UAM_ASSERT(chat.messages.empty() && session.queued_user_prompts.empty());
#endif
}
