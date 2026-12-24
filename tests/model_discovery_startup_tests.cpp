#include "app/model_discovery_service.h"
#include "app/persistence_coordinator.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/paths/app_paths.h"
#include "common/config/settings_store.h"
#include "common/config/provider_availability.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/paths/workspace_root.h"
#include "test_harness.h"

#include <set>
#include <system_error>

using namespace uam_test;

namespace
{
	struct StartupDiscoveryFixture
	{
		TempDir temp{"uam-startup-discovery"};
		ScopedEnvVar codex{"CODEX_HOME", (temp.root / "codex").string()};
		ScopedEnvVar claude{"CLAUDE_CONFIG_DIR", (temp.root / "claude").string()};
		ScopedEnvVar opencode{"XDG_CONFIG_HOME", (temp.root / "config").string()};
		ScopedEnvVar opencode_config{"OPENCODE_CONFIG", (temp.root / "config" / "opencode.json").string()};
		ScopedEnvVar gemini{"GEMINI_CLI_HOME", (temp.root / "gemini").string()};
		ScopedEnvVar copilot{"COPILOT_HOME", (temp.root / "copilot").string()};
		uam::AppState app;
		std::vector<uam::ModelDiscoveryScope> launched;

		StartupDiscoveryFixture()
		{
			app.data_root = temp.root / "data";
			app.provider_profiles = {ProviderProfileStore::DefaultCodexProfile(), ProviderProfileStore::DefaultClaudeProfile(), ProviderProfileStore::DefaultAntigravityProfile()};
			app.settings.default_new_chat_provider_id = "codex";
			app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
			for (int index = 0; index < 3; ++index)
			{
				const fs::path workspace = temp.root / ("workspace-" + std::to_string(index));
				fs::create_directories(workspace);
				app.folders.push_back(ChatFolder{"folder-" + std::to_string(index), "Workspace", workspace.string(), false});
			}
			app.runtime_cli_versions_by_provider_id["codex-cli"].checked = true;
			app.runtime_cli_versions_by_provider_id["codex-cli"].supported = true;
			app.runtime_cli_versions_by_provider_id["claude-cli"].checked = true;
			app.runtime_cli_versions_by_provider_id["claude-cli"].supported = false;
			// Generic startup fixtures must not probe a developer's installed CLI.
			// Native Antigravity discovery opts in with an explicitly compatible state.
			app.runtime_cli_versions_by_provider_id["antigravity-cli"].checked = true;
			app.runtime_cli_versions_by_provider_id["antigravity-cli"].supported = false;
			app.provider_model_catalog = std::make_unique<uam::ProviderModelCatalogService>();
			app.provider_model_catalog->Initialize(app.data_root, app.provider_profiles);
		}

		uam::StartupModelDiscoveryService::LaunchFunction Launcher()
		{
			return [this](uam::AppState& state, const std::string& provider, const std::string& workspace, const std::string& host, std::string*)
			{
				launched.push_back({provider, workspace, host});
				std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
				session->chat_id = "discovery-" + std::to_string(launched.size());
				session->provider_id = provider;
				session->ephemeral_model_discovery = true;
				session->model_discovery_only = true;
				session->running = true;
				state.acp_sessions.push_back(std::move(session));
				return true;
			};
		}
	};
}

UAM_TEST(StartupModelDiscoveryKeepsFreshCacheFromTheSameCliVersionAcrossRestarts)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	const std::string workspace = fixture.app.folders.front().directory;
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].installed_version = "1.0.0";
	fixture.app.provider_model_catalog->SetExecutionHostContext(fixture.app.settings.execution_hosts);
	// The first run has no stamped cache, so it asks once and records the version that answered.
	uam::StartupModelDiscoveryService first(fixture.Launcher());
	first.Initialize(fixture.app);
	UAM_ASSERT(first.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	const nlohmann::json cached = nlohmann::json::array({{{"id", "cached-before-restart"}}});
	UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels("codex-cli", cached, workspace));
	fixture.app.acp_sessions.clear();
	// Restart with the same CLI: a cache under seven days old starts no process.
	fixture.app.provider_model_catalog->Initialize(fixture.app.data_root, fixture.app.provider_profiles);
	fixture.app.provider_model_catalog->SetExecutionHostContext(fixture.app.settings.execution_hosts);
	uam::StartupModelDiscoveryService same_version(fixture.Launcher());
	same_version.Initialize(fixture.app);
	UAM_ASSERT(!same_version.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT(!fixture.app.provider_model_catalog->IsDiscoveryPending("codex-cli", workspace));
	UAM_ASSERT_EQ(fixture.app.provider_model_catalog->GetCachedProviderModels("codex-cli", workspace), cached);
	// A settings-requested refresh still asks the provider while the cache is fresh.
	UAM_ASSERT(fixture.app.provider_model_catalog->BeginDiscovery("codex-cli", workspace));
	fixture.app.provider_model_catalog->RememberRefreshFailure("codex-cli", "explicit refresh failed", workspace);
	// Restart after a CLI update: the same fresh cache is refreshed once, keeping its choices visible meanwhile.
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].installed_version = "1.1.0";
	fixture.app.provider_model_catalog->Initialize(fixture.app.data_root, fixture.app.provider_profiles);
	fixture.app.provider_model_catalog->SetExecutionHostContext(fixture.app.settings.execution_hosts);
	uam::StartupModelDiscoveryService updated(fixture.Launcher());
	updated.Initialize(fixture.app);
	UAM_ASSERT(updated.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{2});
	UAM_ASSERT_EQ(fixture.app.provider_model_catalog->GetCachedProviderModels("codex-cli", workspace), cached);
	UAM_ASSERT(fixture.app.provider_model_catalog->IsDiscoveryPending("codex-cli", workspace));
	UAM_ASSERT(!updated.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{2});
}

UAM_TEST(StartupModelDiscoveryRunsAfterAFailedLocalVersionCheck)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	auto& version = fixture.app.runtime_cli_versions_by_provider_id["codex-cli"];
	version.supported = false;
	version.check_error = "Could not check Codex CLI version.";
	uam::StartupModelDiscoveryService discovery(fixture.Launcher());
	discovery.Initialize(fixture.app);
	UAM_ASSERT(discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.launched.front().provider_id, std::string("codex-cli"));
}

UAM_TEST(StartupModelDiscoveryDoesNotDuplicateAnExplicitRefresh)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	const std::string workspace = fixture.app.folders.front().directory;
	UAM_ASSERT(fixture.app.provider_model_catalog->BeginDiscovery("codex-cli", workspace));
	uam::StartupModelDiscoveryService discovery(fixture.Launcher());
	discovery.Initialize(fixture.app);
	UAM_ASSERT(!discovery.Poll(fixture.app));
	UAM_ASSERT(fixture.launched.empty());
	fixture.app.provider_model_catalog->RememberRefreshFailure("codex-cli", "explicit refresh failed", workspace);
	UAM_ASSERT(!discovery.Poll(fixture.app));
	UAM_ASSERT(fixture.launched.empty());
}

UAM_TEST(StartupModelDiscoveryLaunchesCompatibleAntigravityOnlyOnce)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].supported = false;
	fixture.app.runtime_cli_versions_by_provider_id["antigravity-cli"].supported = true;
	uam::StartupModelDiscoveryService discovery(fixture.Launcher());
	discovery.Initialize(fixture.app);
	UAM_ASSERT(discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.launched.front().provider_id, std::string("antigravity-cli"));
	UAM_ASSERT_EQ(fixture.launched.front().workspace_directory, fs::weakly_canonical(fixture.app.folders.front().directory).generic_string());
	UAM_ASSERT_EQ(fixture.launched.front().execution_host_id, std::string("local"));
	UAM_ASSERT(fixture.app.provider_model_catalog->IsDiscoveryPending("antigravity-cli", fixture.app.folders.front().directory));
	UAM_ASSERT(!discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
}

UAM_TEST(StartupModelDiscoveryDeduplicatesRegisteredScopesWithoutProviderFolderProduct)
{
	StartupDiscoveryFixture fixture;
	ChatSession chat;
	chat.id = "existing";
	chat.provider_id = "codex-cli";
	chat.workspace_directory = fixture.app.folders.front().directory;
	fixture.app.chats.push_back(chat);
	UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "cached"}}}), chat.workspace_directory));
	UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels("claude-cli", nlohmann::json::array({{{"id", "claude"}}}), chat.workspace_directory));
	UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels("antigravity-cli", nlohmann::json::array({{{"id", "unsupported"}}}), chat.workspace_directory));
	const std::vector<uam::ModelDiscoveryScope> scopes = uam::StartupModelDiscoveryService::CollectScopes(fixture.app);
	UAM_ASSERT_EQ(scopes.size(), std::size_t{5});
	UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("claude-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
	UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("antigravity-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
}

UAM_TEST(StartupModelDiscoveryPrewarmsOnlyInitialNewChatWorkspaceAcrossProviders)
{
	StartupDiscoveryFixture fixture;
	ExecutionHost remote;
	remote.id = "remote";
	remote.transport = "ssh";
	remote.platform = "linux";
	remote.runner_status = "ready";
	fixture.app.settings.execution_hosts.push_back(remote);
	ChatFolder remote_folder{"remote-folder", "Remote", "/srv/private-fixture", false};
	remote_folder.execution_host_id = remote.id;
	fixture.app.folders.push_back(remote_folder);
	UAM_ASSERT(uam::provider_availability::Set(fixture.app.settings, "claude-cli", remote.id, false));
	ChatSession selected;
	selected.id = "selected-fixture-chat";
	selected.provider_id = "codex-cli";
	selected.folder_id = fixture.app.folders[2].id;
	selected.workspace_directory = fixture.app.folders[2].directory;
	fixture.app.chats.push_back(selected);
	fixture.app.selected_chat_index = 0;
	fixture.app.new_chat_folder_id = fixture.app.folders[1].id;
	UAM_ASSERT(fixture.app.provider_model_catalog->GetCachedProviderModels("claude-cli", fixture.app.folders[1].directory).empty());
	const std::function<void(const std::string&)> expect_preferred = [&](const std::string& workspace)
	{
		const std::vector<uam::ModelDiscoveryScope> scopes = uam::StartupModelDiscoveryService::CollectScopes(fixture.app);
		UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("codex-cli"), &uam::ModelDiscoveryScope::provider_id), 4);
		UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("claude-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
		UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("antigravity-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
		UAM_ASSERT_EQ(scopes.size(), std::size_t{6});
		const std::vector<uam::ModelDiscoveryScope>::const_iterator claude = std::ranges::find(scopes, std::string("claude-cli"), &uam::ModelDiscoveryScope::provider_id);
		UAM_ASSERT_EQ(claude->workspace_directory, fs::weakly_canonical(workspace).generic_string());
		UAM_ASSERT_EQ(claude->execution_host_id, std::string("local"));
	};
	expect_preferred(fixture.app.folders[1].directory);
	fixture.app.new_chat_folder_id = "removed-folder";
	expect_preferred(fixture.app.folders[2].directory);
	fixture.app.selected_chat_index = -1;
	expect_preferred(fixture.app.folders.front().directory);
	fixture.app.new_chat_folder_id = remote_folder.id;
	const std::vector<uam::ModelDiscoveryScope> disabled_remote = uam::StartupModelDiscoveryService::CollectScopes(fixture.app);
	UAM_ASSERT_EQ(disabled_remote.size(), std::size_t{5});
	UAM_ASSERT_EQ(std::ranges::count(disabled_remote, std::string("claude-cli"), &uam::ModelDiscoveryScope::provider_id), 0);
	UAM_ASSERT_EQ(std::ranges::count(disabled_remote, std::string("antigravity-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
	UAM_ASSERT(fixture.launched.empty());
	UAM_ASSERT(fixture.app.acp_sessions.empty());
}

UAM_TEST(StartupModelDiscoveryBoundsConcurrencyAndLeavesExistingTurnsUntouched)
{
	StartupDiscoveryFixture fixture;
	// Gemini's model request carries the workspace, so its three folders need three processes.
	fixture.app.provider_profiles.push_back(ProviderProfileStore::DefaultGeminiProfile());
	fixture.app.provider_model_catalog->Initialize(fixture.app.data_root, fixture.app.provider_profiles);
	fixture.app.settings.default_new_chat_provider_id = "gemini-cli";
	fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].checked = true;
	fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].supported = true;
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].supported = false;
	for (const bool processing : {false, true})
	{
		std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = processing ? "active-chat" : "idle-chat";
		session->running = true;
		session->processing = processing;
		session->session_id = "keep-existing-session";
		fixture.app.acp_sessions.push_back(std::move(session));
	}
	uam::StartupModelDiscoveryService service(fixture.Launcher());
	service.Initialize(fixture.app);
	service.Initialize(fixture.app);
	UAM_ASSERT(service.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{2});
	UAM_ASSERT(!service.Poll(fixture.app));
	fixture.app.acp_sessions[2]->running = false;
	UAM_ASSERT(service.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{3});
	UAM_ASSERT(!service.Poll(fixture.app));
	for (int index = 0; index < 2; ++index)
	{
		UAM_ASSERT(fixture.app.acp_sessions[index]->running);
		UAM_ASSERT_EQ(fixture.app.acp_sessions[index]->processing, index == 1);
		UAM_ASSERT_EQ(fixture.app.acp_sessions[index]->session_id, std::string("keep-existing-session"));
	}
}

UAM_TEST(StartupModelDiscoveryDefersOfflineAndVersionChecksWithoutBlockingReadyScopes)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	ExecutionHost remote;
	remote.id = "remote";
	remote.transport = "ssh";
	remote.platform = "linux";
	remote.runner_status = "offline";
	fixture.app.settings.execution_hosts.push_back(remote);
	fixture.app.provider_model_catalog->SetExecutionHostContext(fixture.app.settings.execution_hosts);
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("codex-cli", "remote")].checked = true;
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("codex-cli", "remote")].supported = true;
	ChatFolder remote_folder{"remote-folder", "Remote", "/srv/project", false};
	remote_folder.execution_host_id = "remote";
	fixture.app.folders.push_back(remote_folder);
	UAM_ASSERT(fixture.app.provider_model_catalog->BeginDiscoveryIfStale("codex-cli", "/srv/project", "remote"));
	fixture.app.provider_model_catalog->RememberRefreshFailure("codex-cli", "", "/srv/project", "remote");
	uam::StartupModelDiscoveryService service(fixture.Launcher());
	service.Initialize(fixture.app);
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].checked = false;
	UAM_ASSERT(!service.Poll(fixture.app));
	UAM_ASSERT(fixture.launched.empty());
	UAM_ASSERT(fixture.app.provider_model_catalog->GetProviderRefreshError("codex-cli", fixture.app.folders.front().directory).empty());
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].checked = true;
	UAM_ASSERT(service.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.launched.front().execution_host_id, std::string("local"));
	fixture.app.settings.execution_hosts.back().runner_status = "ready";
	UAM_ASSERT(service.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.back().execution_host_id, std::string("remote"));
	UAM_ASSERT(!service.Poll(fixture.app));
}

UAM_TEST(StartupModelDiscoveryKeepsFreshCacheAndAttemptsFailedLaunchOnlyOnce)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	const std::string workspace = fixture.app.folders.front().directory;
	UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "cached"}}}), workspace));
	uam::StartupModelDiscoveryService fresh(fixture.Launcher());
	fresh.Initialize(fixture.app);
	UAM_ASSERT(fresh.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT(!fresh.Poll(fixture.app));
	fixture.app.acp_sessions.clear();
	fixture.app.provider_model_catalog->RememberRefreshFailure("codex-cli", "Fixture launch failure.", workspace);
	fixture.app.folders.front().directory = fixture.temp.root.string();
	int attempts = 0;
	uam::StartupModelDiscoveryService failed([&](uam::AppState&, const std::string&, const std::string&, const std::string&, std::string* error) {
		++attempts;
		*error = "Fixture launch failure.";
		return false;
	});
	failed.Initialize(fixture.app);
	UAM_ASSERT(failed.Poll(fixture.app));
	UAM_ASSERT(!failed.Poll(fixture.app));
	UAM_ASSERT_EQ(attempts, 1);
	UAM_ASSERT_EQ(fixture.app.provider_model_catalog->GetCachedProviderModels("codex-cli", workspace)[0].value("id", ""), std::string("cached"));
	UAM_ASSERT(!fixture.app.provider_model_catalog->IsDiscoveryPending("codex-cli", fixture.temp.root.string()));
}

UAM_TEST(StartupModelDiscoveryDiscardsRemovedOrChangedHostOwnership)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	uam::StartupModelDiscoveryService service(fixture.Launcher());
	service.Initialize(fixture.app);
	fixture.app.settings.execution_hosts.front().runner_directory = "changed-connection";
	UAM_ASSERT(!service.Poll(fixture.app));
	UAM_ASSERT(fixture.launched.empty());
	fixture.app.settings.execution_hosts.clear();
	UAM_ASSERT(!service.Poll(fixture.app));
}

UAM_TEST(ModelDiscoveryCompatibilityRetriesNeverTakeOverExistingActiveOrIdleChats)
{
#if !defined(_WIN32) && UAM_ENABLE_RUNTIME_COPILOT_CLI
	for (const bool processing : {false, true})
	{
		StartupDiscoveryFixture fixture;
		const fs::path fake = fixture.temp.root / "copilot-cli-fixture";
		fs::create_directories(fake);
		const fs::path executable = fake / "copilot";
		UAM_ASSERT(uam::io::WriteTextFile(executable, "#!/bin/sh\ncat >/dev/null\n"));
		fs::permissions(executable, fs::perms::owner_exec, fs::perm_options::add);
		ScopedEnvVar search_path("PATH", fake.string() + ":" + uam::env::GetNonEmptyString("PATH").value_or(""));
		fixture.app.provider_profiles.push_back(ProviderProfileStore::DefaultCopilotProfile());
		ChatSession chat;
		chat.id = processing ? "active" : "idle";
		chat.provider_id = "copilot-cli";
		chat.workspace_directory = fixture.app.folders.front().directory;
		fixture.app.chats.push_back(chat);
		std::unique_ptr<uam::AcpSessionState> current = std::make_unique<uam::AcpSessionState>();
		current->chat_id = chat.id;
		current->provider_id = chat.provider_id;
		current->running = true;
		current->session_ready = true;
		current->processing = processing;
		current->session_id = "existing-session";
		uam::AcpSessionState* existing = current.get();
		fixture.app.acp_sessions.push_back(std::move(current));
		fixture.app.runtime_cli_versions_by_provider_id[chat.provider_id] = {};
		UAM_ASSERT(fixture.app.provider_model_catalog->BeginDiscovery(chat.provider_id, chat.workspace_directory));
		UAM_ASSERT(uam::QueueAcpModelDiscoveryCompatibilityRetry(fixture.app, chat.id, chat.provider_id, chat.workspace_directory, "local", "Checking compatibility."));
		UAM_ASSERT(fixture.app.pending_model_discovery_retries.back().chat_id.empty());
		UAM_ASSERT(fixture.app.provider_model_catalog->GetProviderRefreshError(chat.provider_id, chat.workspace_directory).empty());
		// Previously queued requests can still contain the caller's conversation ID.
		fixture.app.pending_model_discovery_retries.back().chat_id = chat.id;
		fixture.app.runtime_cli_versions_by_provider_id[chat.provider_id].checked = true;
		fixture.app.runtime_cli_versions_by_provider_id[chat.provider_id].supported = true;
		struct DiscoveryCleanup
		{
			uam::AppState& app;
			~DiscoveryCleanup()
			{
				for (const std::unique_ptr<uam::AcpSessionState>& session : app.acp_sessions)
					if (session->ephemeral_model_discovery)
					{
						PlatformServicesFactory::Instance().process_service.StopStdioProcess(*session, true);
						PlatformServicesFactory::Instance().process_service.CloseStdioProcessHandles(*session);
						session->running = false;
					}
			}
		} cleanup{fixture.app};
		UAM_ASSERT(uam::RetryCompatibilityBlockedAcpModelDiscoveries(fixture.app));
		UAM_ASSERT(existing->running);
		UAM_ASSERT_EQ(existing->processing, processing);
		UAM_ASSERT_EQ(existing->session_id, std::string("existing-session"));
		UAM_ASSERT(fixture.app.acp_sessions.back()->ephemeral_model_discovery);
		UAM_ASSERT(fixture.app.acp_sessions.back()->chat_id != chat.id);
		UAM_ASSERT(fixture.app.pending_model_discovery_retries.empty());
	}
#endif
}

UAM_TEST(StartupModelDiscoveryUsesWorktreeRootAndRejectsChangedWorkspaceOwnership)
{
	for (int change = 0; change < 4; ++change)
	{
		StartupDiscoveryFixture fixture;
		const fs::path base = fixture.app.folders.front().directory;
		const fs::path worktree = fixture.temp.root / "isolated-worktree";
		fs::create_directories(worktree);
		fixture.app.folders.clear();
		ChatSession chat;
		chat.id = "worktree-chat";
		chat.provider_id = "codex-cli";
		chat.workspace_directory = base.string();
		chat.workspace_worktree_directory = worktree.string();
		chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		fixture.app.chats.push_back(chat);
		const std::vector<uam::ModelDiscoveryScope> scopes = uam::StartupModelDiscoveryService::CollectScopes(fixture.app);
		UAM_ASSERT_EQ(scopes.size(), std::size_t{1});
		UAM_ASSERT_EQ(scopes.front().workspace_directory, fs::weakly_canonical(worktree).generic_string());
		uam::StartupModelDiscoveryService service(fixture.Launcher());
		service.Initialize(fixture.app);
		if (change == 1) fixture.app.chats.front().workspace_worktree_directory = base.string();
		if (change == 2) fixture.app.chats.clear();
		if (change == 3)
		{
			fixture.app.chats.front().workspace_isolation_kind.clear();
			fixture.app.chats.front().workspace_directory = fixture.temp.root.string();
		}
		UAM_ASSERT_EQ(service.Poll(fixture.app), change == 0);
		UAM_ASSERT_EQ(fixture.launched.size(), change == 0 ? std::size_t{1} : std::size_t{0});
	}
}

UAM_TEST(StartupModelDiscoveryDeduplicatesWindowsRemoteCaseWithoutFoldingLinuxPaths)
{
	for (const std::string& platform : {"windows", "linux"})
	{
		StartupDiscoveryFixture fixture;
		fixture.app.folders.clear();
		ExecutionHost remote;
		remote.id = "remote";
		remote.transport = "ssh";
		remote.platform = platform;
		fixture.app.settings.execution_hosts.push_back(remote);
		const std::vector<std::string> directories = platform == "windows" ? std::vector<std::string>{"C:/Project", "c:/project"} : std::vector<std::string>{"/srv/Project", "/srv/project"};
		for (const std::string& directory : directories)
		{
			ChatFolder folder{directory, "Remote", directory, false};
			folder.execution_host_id = "remote";
			fixture.app.folders.push_back(folder);
		}
		const std::vector<uam::ModelDiscoveryScope> scopes = uam::StartupModelDiscoveryService::CollectScopes(fixture.app);
		UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("codex-cli"), &uam::ModelDiscoveryScope::provider_id), platform == "windows" ? 1 : 2);
		UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("claude-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
		UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("antigravity-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
		UAM_ASSERT_EQ(scopes.size(), platform == "windows" ? std::size_t{3} : std::size_t{4});
	}
}

UAM_TEST(StartupModelDiscoverySkipsUnavailableCliAndNeverPreemptsVersionCheck)
{
	StartupDiscoveryFixture fixture;
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].supported = false;
	uam::StartupModelDiscoveryService unavailable(fixture.Launcher());
	unavailable.Initialize(fixture.app);
	UAM_ASSERT(!unavailable.Poll(fixture.app));
	UAM_ASSERT(fixture.launched.empty());
	UAM_ASSERT(fixture.app.provider_model_catalog->GetProviderRefreshError("codex-cli", fixture.app.folders.front().directory).empty());
	fixture.app.runtime_cli_versions_by_provider_id.clear();
	fixture.app.runtime_cli_version_check_task.running = true;
	uam::StartupModelDiscoveryService unknown(fixture.Launcher());
	unknown.Initialize(fixture.app);
	UAM_ASSERT(!unknown.Poll(fixture.app));
	UAM_ASSERT(fixture.launched.empty());
	UAM_ASSERT(fixture.app.runtime_cli_version_check_task.running);
	UAM_ASSERT(fixture.app.runtime_cli_versions_by_provider_id.empty());
	fixture.app.runtime_cli_version_check_task.running = false;
}

UAM_TEST(StartupModelDiscoveryPreservesRemoteLinuxLiteralBackslashesInScopeAndLaunch)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.clear();
	ExecutionHost host;
	host.id = "literal-path-host";
	host.transport = "ssh";
	host.platform = "linux";
	host.runner_status = "ready";
	fixture.app.settings.execution_hosts.push_back(host);
	fixture.app.provider_model_catalog->SetExecutionHostContext(fixture.app.settings.execution_hosts);
	const std::vector<std::string> paths = {"/srv/Project\\literal", "/srv/Project/literal"};
	for (std::size_t index = 0; index < paths.size(); ++index)
	{
		ChatFolder folder{"literal-" + std::to_string(index), "Remote", paths[index], false};
		folder.execution_host_id = host.id;
		fixture.app.folders.push_back(folder);
	}
	const std::vector<uam::ModelDiscoveryScope> scopes = uam::StartupModelDiscoveryService::CollectScopes(fixture.app);
	UAM_ASSERT_EQ(scopes.size(), std::size_t{4});
	UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("claude-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
	UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("antigravity-cli"), &uam::ModelDiscoveryScope::provider_id), 1);
	UAM_ASSERT_EQ(scopes[0].workspace_directory, paths[0]);
	UAM_ASSERT_EQ(scopes[1].workspace_directory, paths[1]);
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("codex-cli", host.id)].checked = true;
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("codex-cli", host.id)].supported = true;
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("claude-cli", host.id)].checked = true;
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("claude-cli", host.id)].supported = false;
	// With Codex grouped the poll reaches Antigravity too; a recorded check keeps the fixture from probing a real CLI.
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("antigravity-cli", host.id)].checked = true;
	fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("antigravity-cli", host.id)].supported = false;
	uam::StartupModelDiscoveryService service(fixture.Launcher());
	service.Initialize(fixture.app);
	UAM_ASSERT(service.Poll(fixture.app));
	// Codex's list is account-wide: one process on the host answers both literal paths, which stay separate scopes.
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.launched[0].workspace_directory, paths[0]);
	const nlohmann::json models = nlohmann::json::array({{{"id", "remote-model"}}});
	UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels("codex-cli", models, paths[0], nlohmann::json::array(), host.id));
	UAM_ASSERT(service.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.app.provider_model_catalog->GetCachedProviderModels("codex-cli", paths[1], host.id), models);
	UAM_ASSERT(fixture.app.provider_model_catalog->CaptureScopeKey("codex-cli", paths[0], host.id) != fixture.app.provider_model_catalog->CaptureScopeKey("codex-cli", paths[1], host.id));
	const nlohmann::json shared = fixture.app.provider_model_catalog->GetPersistentCatalogEntry("codex-cli", paths[1], host.id);
	UAM_ASSERT_EQ(shared.value("workspaceDirectory", std::string{}), paths[1]);
}

UAM_TEST(ModelCatalogSeparatesRemotePosixLiteralBackslashesAndPreservesWindowsAliases)
{
	StartupDiscoveryFixture fixture;
	uam::ProviderModelCatalogService& catalog = *fixture.app.provider_model_catalog;
	ExecutionHost remote;
	remote.id = "remote-a";
	remote.transport = "ssh";
	remote.ssh_alias = "fixture-remote";
	ExecutionHost windows = remote;
	windows.id = "windows-host";
	windows.platform = "windows";
	const std::vector<ExecutionHost> hosts{remote, windows};
	catalog.SetExecutionHostContext(hosts);
	const std::string literal = "/srv/Project\\literal";
	const std::string nested = "/srv/Project/literal";
	UAM_ASSERT(catalog.BeginDiscovery("codex-cli", literal, "remote-a"));
	UAM_ASSERT(!catalog.IsDiscoveryPending("codex-cli", nested, "remote-a"));
	UAM_ASSERT(catalog.BeginDiscovery("codex-cli", nested, "remote-a"));
	UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "literal-model"}}}), literal, nlohmann::json::array(), "remote-a"));
	UAM_ASSERT(catalog.IsDiscoveryPending("codex-cli", nested, "remote-a"));
	UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "nested-model"}}}), nested, nlohmann::json::array(), "remote-a"));
	UAM_ASSERT_EQ(catalog.GetCachedProviderModels("codex-cli", literal, "remote-a")[0].value("id", ""), std::string("literal-model"));
	UAM_ASSERT_EQ(catalog.GetCachedProviderModels("codex-cli", nested, "remote-a")[0].value("id", ""), std::string("nested-model"));
	UAM_ASSERT(catalog.GetCachedProviderModels("codex-cli", literal, "remote-b").empty());
	for (const std::pair<std::string, std::string>& paths : {
	    std::pair<std::string, std::string>{"C:\\Project\\", "C:/Project"},
	    std::pair<std::string, std::string>{"\\\\server\\share\\Project", "//server/share/Project"}})
	{
		UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "windows-model"}}}), paths.first, nlohmann::json::array(), "windows-host"));
		UAM_ASSERT_EQ(catalog.GetCachedProviderModels("codex-cli", paths.second, "windows-host")[0].value("id", ""), std::string("windows-model"));
	}
	// Reload persisted scope keys rather than relying only on the in-memory cache.
	uam::ProviderModelCatalogService reloaded;
	reloaded.Initialize(fixture.app.data_root, fixture.app.provider_profiles);
	reloaded.SetExecutionHostContext(hosts);
	UAM_ASSERT_EQ(reloaded.GetCachedProviderModels("codex-cli", literal, "remote-a")[0].value("id", ""), std::string("literal-model"));
	UAM_ASSERT_EQ(reloaded.GetCachedProviderModels("codex-cli", nested, "remote-a")[0].value("id", ""), std::string("nested-model"));
}

namespace
{
	ExecutionHost CatalogRemoteHost(const std::string& alias)
	{
		ExecutionHost host;
		host.id = "ssh-lab-a";
		host.transport = "ssh";
		host.ssh_alias = alias;
		host.platform = "linux";
		host.runner_status = "ready";
		return host;
	}
}

UAM_TEST(ModelCatalogSettingsSaveRebindsReusedRemoteHostIdentity)
{
	StartupDiscoveryFixture fixture;
	PersistenceCoordinator persistence;
	fixture.app.settings.execution_hosts.push_back(CatalogRemoteHost("lab.a"));
	UAM_ASSERT(persistence.SaveSettings(fixture.app));
	uam::ProviderModelCatalogService& catalog = *fixture.app.provider_model_catalog;
	const nlohmann::json models = nlohmann::json::array({{{"id", "old-server"}}});
	const nlohmann::json options = nlohmann::json::array({{{"id", "old-config"}}});
	UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", models, "/project", options, "ssh-lab-a"));
	fixture.app.settings.execution_hosts.back().label = "Renamed label";
	fixture.app.settings.execution_hosts.back().runner_status = "offline";
	UAM_ASSERT(persistence.SaveSettings(fixture.app));
	UAM_ASSERT_EQ(catalog.GetCachedProviderModels("codex-cli", "/project", "ssh-lab-a"), models);
	fixture.app.settings.execution_hosts.pop_back();
	UAM_ASSERT(persistence.SaveSettings(fixture.app));
	fixture.app.settings.execution_hosts.push_back(CatalogRemoteHost("lab-a"));
	UAM_ASSERT(persistence.SaveSettings(fixture.app));
	UAM_ASSERT(catalog.GetCachedProviderModels("codex-cli", "/project", "ssh-lab-a").empty());
	UAM_ASSERT(catalog.GetCachedProviderConfigOptions("codex-cli", "/project", "ssh-lab-a").empty());
	UAM_ASSERT(catalog.BeginDiscoveryIfStale("codex-cli", "/project", "ssh-lab-a"));
	const nlohmann::json replacement_models = nlohmann::json::array({{{"id", "new-server"}}});
	UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", replacement_models, "/project", options, "ssh-lab-a"));
	uam::ProviderModelCatalogService reloaded;
	reloaded.Initialize(fixture.app.data_root, fixture.app.provider_profiles);
	reloaded.SetExecutionHostContext(fixture.app.settings.execution_hosts);
	UAM_ASSERT_EQ(reloaded.GetCachedProviderModels("codex-cli", "/project", "ssh-lab-a"), replacement_models);
	UAM_ASSERT_EQ(reloaded.GetCachedProviderConfigOptions("codex-cli", "/project", "ssh-lab-a"), options);
	UAM_ASSERT(!reloaded.BeginDiscoveryIfStale("codex-cli", "/project", "ssh-lab-a"));
	UAM_ASSERT(reloaded.CaptureScopeKey("codex-cli", "/project", "unknown-host").empty());
	UAM_ASSERT(!reloaded.BeginDiscovery("codex-cli", "/project", "unknown-host"));
	UAM_ASSERT(!reloaded.RememberSuccessfulModels("codex-cli", models, "/project", options, "unknown-host"));

}

UAM_TEST(ModelCatalogSettingsLoadRejectsPersistedDifferentRemoteConnection)
{
	StartupDiscoveryFixture fixture;
	PersistenceCoordinator persistence;
	fixture.app.settings.execution_hosts.push_back(CatalogRemoteHost("lab.a"));
	UAM_ASSERT(persistence.SaveSettings(fixture.app));
	UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "old-server"}}}), "/project", nlohmann::json::array({{{"id", "old-config"}}}), "ssh-lab-a"));
	// Simulate the pre-fingerprint on-disk format, retaining valid model metadata.
	const fs::path cache_file = fixture.app.data_root / "provider_model_catalog_cache.json";
	nlohmann::json legacy = nlohmann::json::parse(uam::io::ReadTextFile(cache_file));
	const std::string owned_key = fixture.app.provider_model_catalog->CaptureScopeKey("codex-cli", "/project", "ssh-lab-a");
	const std::size_t connection_suffix = owned_key.find("-connection-");
	if (connection_suffix != std::string::npos)
	{
		legacy["catalogs"][owned_key.substr(0, connection_suffix)] = legacy["catalogs"][owned_key];
		legacy["catalogs"].erase(owned_key);
		legacy["catalogs"][""] = legacy["catalogs"][owned_key.substr(0, connection_suffix)];
		const fs::path legacy_root = fixture.temp.root / "legacy-data";
		fs::create_directories(legacy_root);
		UAM_ASSERT(uam::io::WriteTextFile(legacy_root / "provider_model_catalog_cache.json", legacy.dump()));
		uam::ProviderModelCatalogService legacy_catalog;
		legacy_catalog.Initialize(legacy_root, fixture.app.provider_profiles);
		legacy_catalog.SetExecutionHostContext(fixture.app.settings.execution_hosts);
		UAM_ASSERT(legacy_catalog.GetCachedProviderModels("codex-cli", "/project", "unknown-host").empty());
		UAM_ASSERT(legacy_catalog.GetCachedProviderConfigOptions("codex-cli", "/project", "unknown-host").empty());
		UAM_ASSERT(legacy_catalog.GetCatalogSnapshot("codex-cli", "/project", "unknown-host")["availableModels"].empty());
		UAM_ASSERT(legacy_catalog.GetCachedProviderModels("codex-cli", "/project", "ssh-lab-a").empty());
		UAM_ASSERT(legacy_catalog.GetCachedProviderConfigOptions("codex-cli", "/project", "ssh-lab-a").empty());
	}
	AppSettings replacement = fixture.app.settings;
	replacement.execution_hosts.back() = CatalogRemoteHost("lab-a");
	UAM_ASSERT(SettingsStore::Save(AppPaths::SettingsFilePath(fixture.app.data_root), replacement));
	fixture.app.provider_model_catalog = std::make_unique<uam::ProviderModelCatalogService>();
	fixture.app.provider_model_catalog->Initialize(fixture.app.data_root, fixture.app.provider_profiles);
	UAM_ASSERT(persistence.LoadSettings(fixture.app));
	UAM_ASSERT_EQ(fixture.app.settings.execution_hosts.back().ssh_alias, std::string("lab-a"));
	// A catalog without connection metadata belongs to neither configured server.
	UAM_ASSERT(fixture.app.provider_model_catalog->CaptureScopeKey("codex-cli", "/project", "ssh-lab-a") != std::string{});

	UAM_ASSERT(fixture.app.provider_model_catalog->GetCachedProviderModels("codex-cli", "/project", "ssh-lab-a").empty());
	UAM_ASSERT(fixture.app.provider_model_catalog->GetCachedProviderConfigOptions("codex-cli", "/project", "ssh-lab-a").empty());
}

UAM_TEST(ModelCatalogLateClaudeResponseCannotRepublishRemovedRemoteHost)
{
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	StartupDiscoveryFixture fixture;
	PersistenceCoordinator persistence;
	fixture.app.settings.execution_hosts.push_back(CatalogRemoteHost("lab.a"));
	UAM_ASSERT(persistence.SaveSettings(fixture.app));
	ChatSession chat;
	chat.id = "discovery-old-host";
	chat.provider_id = "claude-cli";
	chat.workspace_directory = "/project";
	chat.execution_host_id = "ssh-lab-a";
	fixture.app.chats.push_back(chat);
	uam::AcpSessionState session;
	session.provider_id = chat.provider_id;
	session.chat_id = chat.id;
	session.protocol_kind = "claude-code-stream-json";
	// Simulate launch metadata; responses still pass through the real Claude projection.
	session.model_catalog_scope_key = fixture.app.provider_model_catalog->CaptureScopeKey(chat.provider_id, chat.workspace_directory, chat.execution_host_id);
	session.initialize_request_id = 7;
	session.pending_request_methods[7] = "initialize";
	fixture.app.settings.execution_hosts.pop_back();
	UAM_ASSERT(persistence.SaveSettings(fixture.app));
	UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, session, fixture.app.chats.front(), R"({"type":"control_response","response":{"subtype":"success","request_id":"7","response":{"models":[{"value":"obsolete-server-model","displayName":"Old server"}]}}})"));
	UAM_ASSERT_EQ(session.available_models.size(), std::size_t{1});
	UAM_ASSERT(fixture.app.provider_model_catalog->GetCachedProviderModels("claude-cli", "/project", "ssh-lab-a").empty());
	fixture.app.settings.execution_hosts.push_back(CatalogRemoteHost("lab-a"));
	UAM_ASSERT(persistence.SaveSettings(fixture.app));
	uam::ProviderModelCatalogService& catalog = *fixture.app.provider_model_catalog;
	UAM_ASSERT(catalog.BeginDiscovery("claude-cli", "/project", "ssh-lab-a"));
	session.initialized = false;
	session.initialize_request_id = 8;
	session.pending_request_methods[8] = "initialize";
	UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, session, fixture.app.chats.front(), R"({"type":"control_response","response":{"subtype":"success","request_id":"8","response":{"models":[{"value":"obsolete-server-model","displayName":"Old server"}]}}})"));
	UAM_ASSERT(catalog.GetCachedProviderModels("claude-cli", "/project", "ssh-lab-a").empty());
	UAM_ASSERT(catalog.IsDiscoveryPending("claude-cli", "/project", "ssh-lab-a"));
	session.model_discovery_only = true;
	session.initialize_request_id = 9;
	session.pending_request_methods[9] = "initialize";
	UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, session, fixture.app.chats.front(), R"({"type":"control_response","response":{"subtype":"error","request_id":"9","error":"Old connection failed"}})"));
	UAM_ASSERT(catalog.IsDiscoveryPending("claude-cli", "/project", "ssh-lab-a"));
	UAM_ASSERT(catalog.GetProviderRefreshError("claude-cli", "/project", "ssh-lab-a").empty());
	UAM_ASSERT(!catalog.RememberSuccessfulModels("claude-cli", nlohmann::json::array({{{"id", "missing-owner"}}}), "/project", {}, "ssh-lab-a", std::string_view{}));
	std::unique_ptr<uam::AcpSessionState> running = std::make_unique<uam::AcpSessionState>();
	running->chat_id = chat.id;
	running->provider_id = chat.provider_id;
	running->running = true;
	running->session_ready = true;
	running->model_catalog_scope_key = session.model_catalog_scope_key;
	running->available_models = session.available_models;
	fixture.app.acp_sessions.push_back(std::move(running));
	std::string error;
	UAM_ASSERT(!uam::StartAcpModelDiscovery(fixture.app, chat.id, &error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT(fixture.app.acp_sessions.front()->running);
	UAM_ASSERT(catalog.IsDiscoveryPending("claude-cli", "/project", "ssh-lab-a"));
	// A current producer may settle that pending request; a later local/profile
	// reinitialization must still reject results owned by its previous scope.
	const std::string current = catalog.CaptureScopeKey("claude-cli", "/project", "ssh-lab-a");
	UAM_ASSERT(catalog.RememberSuccessfulModels("claude-cli", nlohmann::json::array({{{"id", "new-server"}}}), "/project", {}, "ssh-lab-a", current));
	UAM_ASSERT(!catalog.IsDiscoveryPending("claude-cli", "/project", "ssh-lab-a"));
	const std::string local_scope = catalog.CaptureScopeKey("claude-cli", fixture.app.folders.front().directory);
	catalog.Initialize(fixture.app.data_root, fixture.app.provider_profiles, "changed-provider-flags");
	UAM_ASSERT(catalog.BeginDiscovery("claude-cli", fixture.app.folders.front().directory));
	UAM_ASSERT(!catalog.RememberSuccessfulModels("claude-cli", nlohmann::json::array({{{"id", "old-local"}}}), fixture.app.folders.front().directory, {}, "local", local_scope));
	catalog.RememberRefreshFailure("claude-cli", "old-local-error", fixture.app.folders.front().directory, "local", local_scope);
	UAM_ASSERT(catalog.IsDiscoveryPending("claude-cli", fixture.app.folders.front().directory));
	UAM_ASSERT(catalog.GetProviderRefreshError("claude-cli", fixture.app.folders.front().directory).empty());

#endif
}

UAM_TEST(OpenCodeExplicitConfigurationRefreshRetainsCacheOnFailureAndRetries)
{
	TempDir temp("uam-config-refresh-retry");
	ScopedEnvVar config_home("XDG_CONFIG_HOME", temp.root.string());
	ScopedEnvVar config_override("OPENCODE_CONFIG", "");
	ScopedEnvVar disable_zen("UAM_DISABLE_OPENCODE_ZEN_REFRESH", "1");
	const fs::path config = temp.root / "opencode" / "opencode.json";
	UAM_ASSERT(uam::io::WriteTextFile(config, R"({"model":"cached/original"})"));
	uam::ProviderModelCatalogService catalog;
	catalog.Initialize(temp.root / "data");
	const auto consume = [&catalog]()
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (catalog.Poll()) return true;
			std::this_thread::yield();
		}
		return false;
	};
	UAM_ASSERT(uam::io::WriteTextFile(config, "malformed configuration"));
	UAM_ASSERT(catalog.StartConfiguredOpenCodeRefresh());
	UAM_ASSERT(consume());
	UAM_ASSERT_EQ(catalog.GetConfiguredOpenCodeDefaultModel(), std::string("cached/original"));
	UAM_ASSERT(fs::remove(config));
	UAM_ASSERT(fs::create_directory(config));
	UAM_ASSERT(catalog.StartConfiguredOpenCodeRefresh());
	UAM_ASSERT(consume());
	UAM_ASSERT_EQ(catalog.GetConfiguredOpenCodeDefaultModel(), std::string("cached/original"));
	UAM_ASSERT(fs::remove(config));
	UAM_ASSERT(uam::io::WriteTextFile(config, R"({"model":"explicit/reloaded"})"));
	UAM_ASSERT(catalog.StartConfiguredOpenCodeRefresh());
	UAM_ASSERT_EQ(catalog.GetConfiguredOpenCodeDefaultModel(), std::string("cached/original"));
	UAM_ASSERT(consume());
	UAM_ASSERT_EQ(catalog.GetConfiguredOpenCodeDefaultModel(), std::string("explicit/reloaded"));
	UAM_ASSERT(catalog.StartConfiguredOpenCodeRefresh());
	const fs::path second = temp.root / "second.json";
	UAM_ASSERT(uam::io::WriteTextFile(second, R"({"model":"restart/current"})"));
	ScopedEnvVar replacement("OPENCODE_CONFIG", second.string());
	catalog.Initialize(temp.root / "second-data");
	UAM_ASSERT_EQ(catalog.GetConfiguredOpenCodeDefaultModel(), std::string("restart/current"));
	UAM_ASSERT(!catalog.Poll());
	UAM_ASSERT(uam::io::WriteTextFile(second, "malformed new owner"));
	catalog.Initialize(temp.root / "third-data");
	UAM_ASSERT(catalog.GetConfiguredOpenCodeDefaultModel().empty());
}

// Startup resolves each workspace once and never for a provider turned off on that computer.
UAM_TEST(StartupModelDiscoverySkipsTurnedOffProvidersAndRepeatedWorkspaces)
{
	StartupDiscoveryFixture fixture;
	for (int index = 0; index < 50; ++index)
	{
		ChatSession chat;
		chat.id = "repeat-" + std::to_string(index);
		chat.provider_id = index % 2 == 0 ? "codex-cli" : "claude-cli";
		chat.workspace_directory = fixture.app.folders.front().directory;
		fixture.app.chats.push_back(chat);
	}
	const std::vector<uam::ModelDiscoveryScope> all = uam::StartupModelDiscoveryService::CollectScopes(fixture.app);
	UAM_ASSERT(std::ranges::count(all, std::string("codex-cli"), &uam::ModelDiscoveryScope::provider_id) >= 1);
	UAM_ASSERT(uam::provider_availability::Set(fixture.app.settings, "codex-cli", "local", false));
	const std::vector<uam::ModelDiscoveryScope> scopes = uam::StartupModelDiscoveryService::CollectScopes(fixture.app);
	UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("codex-cli"), &uam::ModelDiscoveryScope::provider_id), 0);
	UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("claude-cli"), &uam::ModelDiscoveryScope::provider_id),
	    std::ranges::count(all, std::string("claude-cli"), &uam::ModelDiscoveryScope::provider_id));
}

UAM_TEST(StartupModelDiscoveryPassesNonAsciiWorkspaceAsUtf8)
{
	// Issue #980: a code-page workspace string reached the UTF-8 launch path and aborted the app on Windows.
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	const fs::path workspace = fixture.temp.root / uam::paths::PathFromUtf8("Test Folder ü");
	fs::create_directories(workspace);
	fixture.app.folders.front().directory = uam::paths::Utf8PathString(workspace);
	ChatSession chat;
	chat.id = "chat-unicode-workspace";
	chat.provider_id = "codex-cli";
	chat.folder_id = fixture.app.folders.front().id;
	fixture.app.chats.push_back(chat);
	uam::StartupModelDiscoveryService discovery(fixture.Launcher());
	discovery.Initialize(fixture.app);
	UAM_ASSERT(discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.launched.front().workspace_directory, uam::paths::PortablePathString(fs::weakly_canonical(workspace)));
	UAM_ASSERT(fs::is_directory(uam::paths::PathFromUtf8(fixture.launched.front().workspace_directory)));
	UAM_ASSERT(fixture.app.provider_model_catalog->IsDiscoveryPending("codex-cli", fixture.launched.front().workspace_directory));
}

UAM_TEST(StartupModelDiscoveryContainsALaunchExceptionToItsScope)
{
	StartupDiscoveryFixture fixture;
	fixture.app.folders.resize(1);
	const std::string workspace = fixture.app.folders.front().directory;
	uam::StartupModelDiscoveryService discovery([](uam::AppState&, const std::string&, const std::string&, const std::string&, std::string*) -> bool
	{
		throw std::system_error(std::make_error_code(std::errc::illegal_byte_sequence));
	});
	discovery.Initialize(fixture.app);
	UAM_ASSERT(discovery.Poll(fixture.app));
	UAM_ASSERT(!fixture.app.provider_model_catalog->IsDiscoveryPending("codex-cli", workspace));
	const nlohmann::json snapshot = fixture.app.provider_model_catalog->GetCatalogSnapshot("codex-cli", workspace, "local");
	UAM_ASSERT(snapshot.value("modelRefreshError", std::string{}).starts_with("unexpected error: "));
	UAM_ASSERT(!discovery.Poll(fixture.app));
}

namespace
{
	struct ManyWorkspaceDiscovery
	{
		static constexpr int kLocalWorkspaces = 40;
		static constexpr int kRemoteWorkspaces = 20;
		StartupDiscoveryFixture fixture;
		ExecutionHost remote;

		ManyWorkspaceDiscovery()
		{
			fixture.app.provider_profiles.push_back(ProviderProfileStore::DefaultGeminiProfile());
			fixture.app.folders.clear();
			remote.id = "remote";
			remote.transport = "ssh";
			remote.platform = "linux";
			remote.runner_status = "ready";
			fixture.app.settings.execution_hosts.push_back(remote);
			for (const std::string host : {std::string("local"), remote.id})
				for (const std::string provider : {"codex-cli", "claude-cli", "gemini-cli"})
				{
					uam::CliProviderVersionState& version = fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider, host)];
					version.checked = true;
					version.supported = true;
					version.installed_version = "1.0.0";
					// As the compatibility service records it: the check belongs to that host's connection.
					version.provider_id = provider;
					version.execution_host = *uam::execution_hosts::Find(fixture.app.settings.execution_hosts, host);
				}
			for (int index = 0; index < kLocalWorkspaces + kRemoteWorkspaces; ++index)
			{
				const bool local = index < kLocalWorkspaces;
				std::string directory = "/srv/workspace-" + std::to_string(index);
				if (local)
				{
					const fs::path path = fixture.temp.root / ("many-" + std::to_string(index));
					fs::create_directories(path);
					directory = path.string();
				}
				ChatFolder folder{"many-folder-" + std::to_string(index), "Workspace", directory, false};
				folder.execution_host_id = local ? "local" : remote.id;
				fixture.app.folders.push_back(folder);
				for (const std::string provider : {"codex-cli", "claude-cli", "gemini-cli"})
				{
					ChatSession chat;
					chat.id = provider + "-" + std::to_string(index);
					chat.provider_id = provider;
					chat.folder_id = folder.id;
					chat.workspace_directory = directory;
					chat.execution_host_id = folder.execution_host_id;
					fixture.app.chats.push_back(chat);
				}
			}
			Restart();
		}

		void Restart()
		{
			fixture.app.acp_sessions.clear();
			fixture.app.provider_model_catalog->Initialize(fixture.app.data_root, fixture.app.provider_profiles);
			fixture.app.provider_model_catalog->SetExecutionHostContext(fixture.app.settings.execution_hosts);
		}

		/// <summary>
		/// Runs one app start to completion and returns the launches. Each discovery answers when it starts but its process
		/// keeps running through the next poll, so the two-process limit is exercised across polls.
		/// </summary>
		std::size_t RunStartup(const std::function<bool(const uam::ModelDiscoveryScope&)>& succeeds = {})
		{
			const std::size_t before = fixture.launched.size();
			uam::StartupModelDiscoveryService service(fixture.Launcher());
			service.Initialize(fixture.app);
			for (int poll = 0; poll < 1000; ++poll)
			{
				const std::size_t launched_before = fixture.launched.size();
				const std::size_t sessions_before = fixture.app.acp_sessions.size();
				const bool changed = service.Poll(fixture.app);
				const auto running = std::ranges::count_if(fixture.app.acp_sessions, [](const auto& session) { return session->running; });
				// The concurrency limit holds across polls: at most two discoveries run at once.
				UAM_ASSERT(running <= 2);
				for (std::size_t index = launched_before; index < fixture.launched.size(); ++index)
				{
					const uam::ModelDiscoveryScope& scope = fixture.launched[index];
					if (!succeeds || succeeds(scope))
						UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels(scope.provider_id, nlohmann::json::array({{{"id", scope.provider_id + "-model"}}}), scope.workspace_directory, nlohmann::json::array(), scope.execution_host_id));
					else
						fixture.app.provider_model_catalog->RememberRefreshFailure(scope.provider_id, "Fixture discovery failure.", scope.workspace_directory, scope.execution_host_id);
				}
				// Processes started before this poll end now; the ones it started run until the next poll.
				for (std::size_t index = 0; index < sessions_before; ++index) fixture.app.acp_sessions[index]->running = false;
				if (!changed && fixture.launched.size() == launched_before && running == 0) break;
			}
			return fixture.launched.size() - before;
		}

		std::size_t CachedScopes(const std::string& provider) const
		{
			std::size_t cached = 0;
			for (const ChatFolder& folder : fixture.app.folders)
				cached += fixture.app.provider_model_catalog->GetCachedProviderModels(provider, folder.directory, folder.execution_host_id).empty() ? 0 : 1;
			return cached;
		}
	};
}

// The process storm: 60 workspaces (40 local, 20 over SSH) with Codex, Claude and Gemini chats each.
UAM_TEST(StartupModelDiscoveryAsksAccountWideProvidersOncePerHostForManyWorkspaces)
{
	ManyWorkspaceDiscovery run;
	constexpr std::size_t workspaces = ManyWorkspaceDiscovery::kLocalWorkspaces + ManyWorkspaceDiscovery::kRemoteWorkspaces;
	// Before this change startup launched one discovery per collected scope of a compatible provider: 3 providers x 60
	// workspaces (the fixture's Antigravity scope is incompatible and was never launched).
	const std::vector<uam::ModelDiscoveryScope> scopes = uam::StartupModelDiscoveryService::CollectScopes(run.fixture.app);
	UAM_ASSERT_EQ(std::ranges::count_if(scopes, [](const uam::ModelDiscoveryScope& scope) { return scope.provider_id != "antigravity-cli"; }), static_cast<std::ptrdiff_t>(3 * workspaces));
	// First start with no cache: Codex and Claude once per computer (4), Gemini once per workspace (60).
	UAM_ASSERT_EQ(run.RunStartup(), std::size_t{4} + workspaces);
	UAM_ASSERT_EQ(std::ranges::count(run.fixture.launched, std::string("gemini-cli"), &uam::ModelDiscoveryScope::provider_id), static_cast<std::ptrdiff_t>(workspaces));
	UAM_ASSERT_EQ(std::ranges::count_if(run.fixture.launched, [](const uam::ModelDiscoveryScope& scope) { return scope.execution_host_id == "remote"; }), 2 + ManyWorkspaceDiscovery::kRemoteWorkspaces);
	for (const std::string provider : {"codex-cli", "claude-cli", "gemini-cli"}) UAM_ASSERT_EQ(run.CachedScopes(provider), workspaces);
	// Restart within seven days with the same CLI versions: nothing is launched.
	run.Restart();
	UAM_ASSERT_EQ(run.RunStartup(), std::size_t{0});
	// A new workspace for an account-wide provider takes a current list from another workspace without a process.
	const fs::path added = run.fixture.temp.root / "many-added";
	fs::create_directories(added);
	run.fixture.app.folders.push_back(ChatFolder{"many-added", "Workspace", added.string(), false});
	run.Restart();
	UAM_ASSERT_EQ(run.RunStartup(), std::size_t{0});
	UAM_ASSERT_EQ(run.fixture.app.provider_model_catalog->GetCachedProviderModels("codex-cli", added.string())[0].value("id", ""), std::string("codex-cli-model"));
	run.fixture.app.folders.pop_back();
	// A local Codex update refreshes Codex once on this computer, not in each of its 40 workspaces.
	run.fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].installed_version = "1.1.0";
	run.Restart();
	const std::size_t before_update = run.fixture.launched.size();
	UAM_ASSERT_EQ(run.RunStartup(), std::size_t{1});
	UAM_ASSERT_EQ(run.fixture.launched[before_update].provider_id, std::string("codex-cli"));
	UAM_ASSERT_EQ(run.fixture.launched[before_update].execution_host_id, std::string("local"));
	for (int index = 0; index < ManyWorkspaceDiscovery::kLocalWorkspaces; ++index)
		UAM_ASSERT(run.fixture.app.provider_model_catalog->IsCacheFreshForCliVersion("codex-cli", run.fixture.app.folders[index].directory, "local", "1.1.0"));
	UAM_ASSERT(run.fixture.app.provider_model_catalog->IsCacheFreshForCliVersion("codex-cli", run.fixture.app.folders.back().directory, "remote", "1.0.0"));
	run.Restart();
	UAM_ASSERT_EQ(run.RunStartup(), std::size_t{0});
}

UAM_TEST(StartupModelDiscoverySharesNothingWhenTheAccountWideDiscoveryFails)
{
	ManyWorkspaceDiscovery run;
	run.fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].supported = false;
	run.fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("gemini-cli", "remote")].supported = false;
	// Every discovery fails: each account-wide provider and computer tries at most three sources, not every workspace.
	UAM_ASSERT_EQ(run.RunStartup([](const uam::ModelDiscoveryScope&) { return false; }), std::size_t{12});
	UAM_ASSERT_EQ(run.CachedScopes("codex-cli"), std::size_t{0});
	UAM_ASSERT_EQ(run.CachedScopes("claude-cli"), std::size_t{0});
	// Only the attempted workspaces record the failure; the others are untouched and their own Refresh still asks the provider.
	std::size_t with_error = 0;
	for (int index = 0; index < ManyWorkspaceDiscovery::kLocalWorkspaces; ++index)
		with_error += run.fixture.app.provider_model_catalog->GetProviderRefreshError("codex-cli", run.fixture.app.folders[index].directory).empty() ? 0 : 1;
	UAM_ASSERT_EQ(with_error, std::size_t{3});
	const ChatFolder& last = run.fixture.app.folders[ManyWorkspaceDiscovery::kLocalWorkspaces - 1];
	UAM_ASSERT(run.fixture.app.provider_model_catalog->GetProviderRefreshError("codex-cli", last.directory).empty());
	UAM_ASSERT(run.fixture.app.provider_model_catalog->BeginDiscovery("codex-cli", last.directory));
}

UAM_TEST(StartupModelDiscoveryTriesAnotherSourceWhenOneWorkspaceFails)
{
	ManyWorkspaceDiscovery run;
	run.fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].supported = false;
	run.fixture.app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("gemini-cli", "remote")].supported = false;
	// The first source chosen for each account-wide group fails (for example a deleted worktree); the next answers for the rest.
	std::set<std::string> failed_groups;
	const std::size_t launches = run.RunStartup([&](const uam::ModelDiscoveryScope& scope) {
		return !failed_groups.insert(scope.provider_id + "\n" + scope.execution_host_id).second;
	});
	UAM_ASSERT_EQ(launches, std::size_t{8});
	constexpr std::size_t workspaces = ManyWorkspaceDiscovery::kLocalWorkspaces + ManyWorkspaceDiscovery::kRemoteWorkspaces;
	// Every workspace except the four failed sources holds a list.
	UAM_ASSERT_EQ(run.CachedScopes("codex-cli"), workspaces - 2);
	UAM_ASSERT_EQ(run.CachedScopes("claude-cli"), workspaces - 2);
}

UAM_TEST(ModelCatalogSharedListKeepsATargetsNewerOwnResult)
{
	StartupDiscoveryFixture fixture;
	const std::string source = fixture.app.folders[0].directory;
	const std::string target = fixture.app.folders[1].directory;
	const std::string pending = fixture.app.folders[2].directory;
	uam::ProviderModelCatalogService& catalog = *fixture.app.provider_model_catalog;
	// The target answered with the current CLI version; the source's list is no newer.
	catalog.NoteCheckedCliVersion("codex-cli", "local", "2.0.0");
	UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "source"}}}), source));
	UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "target-own"}}}), target));
	UAM_ASSERT(catalog.BeginDiscovery("codex-cli", pending));
	// A source still equal to its pre-discovery entry stored nothing new and shares nothing.
	UAM_ASSERT_EQ(catalog.ShareAccountWideCatalog("codex-cli", "local", source, {target, pending}, catalog.GetPersistentCatalogEntry("codex-cli", source)), std::size_t{0});
	// Same version and at least as new: the target keeps its own list; the pending one is left to its discovery.
	UAM_ASSERT_EQ(catalog.ShareAccountWideCatalog("codex-cli", "local", source, {target, pending}), std::size_t{0});
	UAM_ASSERT_EQ(catalog.GetCachedProviderModels("codex-cli", target)[0].value("id", ""), std::string("target-own"));
	UAM_ASSERT(catalog.GetCachedProviderModels("codex-cli", pending).empty());
	// A target fetched by another CLI version is replaced even when it is newer.
	catalog.NoteCheckedCliVersion("codex-cli", "local", "1.0.0");
	UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "target-old-cli"}}}), target));
	catalog.NoteCheckedCliVersion("codex-cli", "local", "2.0.0");
	UAM_ASSERT_EQ(catalog.ShareAccountWideCatalog("codex-cli", "local", source, {target}), std::size_t{1});
	UAM_ASSERT_EQ(catalog.GetCachedProviderModels("codex-cli", target)[0].value("id", ""), std::string("source"));
	UAM_ASSERT(catalog.IsCacheFreshForCliVersion("codex-cli", target, "local", "2.0.0"));
}

UAM_TEST(StartupModelDiscoveryPrefersTheNewestCacheAsTheSharedSource)
{
	StartupDiscoveryFixture fixture;
	uam::ProviderModelCatalogService& catalog = *fixture.app.provider_model_catalog;
	const std::string older = fixture.app.folders[0].directory;
	const std::string newer = fixture.app.folders[1].directory;
	const std::string empty = fixture.app.folders[2].directory;
	// Stores both caches with one CLI version, then dates them an hour and a minute ago in the saved file.
	const auto store = [&](const std::string& version)
	{
		fixture.app.provider_model_catalog->Initialize(fixture.app.data_root, fixture.app.provider_profiles);
		catalog.NoteCheckedCliVersion("codex-cli", "local", version);
		UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "older"}}}), older));
		UAM_ASSERT(catalog.RememberSuccessfulModels("codex-cli", nlohmann::json::array({{{"id", "newer"}}}), newer));
		const fs::path cache_file = fixture.app.data_root / "provider_model_catalog_cache.json";
		nlohmann::json root = nlohmann::json::parse(ReadFile(cache_file));
		const std::int64_t now = uam::time::TimestampNowSec();
		for (auto& [key, entry] : root["catalogs"].items())
			entry["updatedAtSec"] = now - (entry["models"][0]["id"] == "older" ? 3600 : 60);
		UAM_ASSERT(uam::io::WriteTextFile(cache_file, root.dump()));
		catalog.Initialize(fixture.app.data_root, fixture.app.provider_profiles);
		catalog.SetExecutionHostContext(fixture.app.settings.execution_hosts);
	};
	// Every cache is from an older CLI: the newest one is asked first.
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].installed_version = "2.0.0";
	store("1.0.0");
	uam::StartupModelDiscoveryService stale(fixture.Launcher());
	stale.Initialize(fixture.app);
	UAM_ASSERT(stale.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT_EQ(fixture.launched.front().workspace_directory, uam::paths::PortablePathString(fs::weakly_canonical(newer)));
	fixture.app.acp_sessions.clear();
	// Both caches current: the empty workspace takes the newer list without a process.
	store("2.0.0");
	uam::StartupModelDiscoveryService fresh(fixture.Launcher());
	fresh.Initialize(fixture.app);
	UAM_ASSERT(fresh.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	UAM_ASSERT_EQ(catalog.GetCachedProviderModels("codex-cli", empty)[0].value("id", ""), std::string("newer"));
}

UAM_TEST(StartupModelDiscoveryWaitsForTheBackgroundBudgetInOrder)
{
	StartupDiscoveryFixture fixture;
	// Gemini's model request carries the workspace, so its three folders need three processes.
	fixture.app.provider_profiles.push_back(ProviderProfileStore::DefaultGeminiProfile());
	fixture.app.provider_model_catalog->Initialize(fixture.app.data_root, fixture.app.provider_profiles);
	fixture.app.settings.default_new_chat_provider_id = "gemini-cli";
	fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].checked = true;
	fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].supported = true;
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].supported = false;
	fixture.app.settings.host_admission.background_budget = 1;
	fixture.app.host_admission = std::make_shared<uam::host_admission::HostAdmission>();
	uam::StartupModelDiscoveryService discovery(fixture.Launcher());
	discovery.Initialize(fixture.app);
	UAM_ASSERT(discovery.Poll(fixture.app));
	// One background process at a time on this computer: the other scopes keep their places.
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	const std::string first = fixture.launched.front().workspace_directory;
	UAM_ASSERT(!discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{1});
	fixture.app.acp_sessions.front()->running = false;
	UAM_ASSERT(discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{2});
	UAM_ASSERT(fixture.launched.back().workspace_directory != first);
	fixture.app.acp_sessions.back()->running = false;
	UAM_ASSERT(discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{3});
}

UAM_TEST(StartupModelDiscoveryWaitsWhileThisComputerIsOverTheSoftLimit)
{
	StartupDiscoveryFixture fixture;
	fixture.app.host_admission = std::make_shared<uam::host_admission::HostAdmission>();
	fixture.app.host_load_sample = [](const std::string&)
	{
		uam::host_admission::LoadSample load;
		load.known = true;
		load.cpu_percent = 85.0;
		load.free_memory_percent = 60.0;
		return load;
	};
	uam::StartupModelDiscoveryService discovery(fixture.Launcher());
	discovery.Initialize(fixture.app);
	UAM_ASSERT(!discovery.Poll(fixture.app));
	UAM_ASSERT(fixture.launched.empty());
	UAM_ASSERT_EQ(fixture.app.host_admission->HealthOf("local"), uam::host_admission::Health::Degraded);
	// Unknown load is not idle: the held state keeps its back-off rather than clearing at once.
	fixture.app.host_load_sample = {};
	UAM_ASSERT(!discovery.Poll(fixture.app));
	UAM_ASSERT(fixture.launched.empty());
}

// #961: startup checked each candidate scope against every chat, canonicalizing both paths on each comparison, so a
// large install with many worktree chats held the UI thread for tens of seconds while the chat list was applied.
UAM_TEST(PerformanceStartupModelDiscoveryOnLargeInstall)
{
	StartupDiscoveryFixture fixture;
	// Gemini's model request carries the workspace, so every registered workspace keeps its own scope and process.
	fixture.app.provider_profiles.push_back(ProviderProfileStore::DefaultGeminiProfile());
	fixture.app.provider_model_catalog->Initialize(fixture.app.data_root, fixture.app.provider_profiles);
	fixture.app.settings.default_new_chat_provider_id = "gemini-cli";
	fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].checked = false;
	fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].supported = true;
	// The fixture's Codex check has already finished, so its initial-folder scope would launch during the waiting polls.
	fixture.app.runtime_cli_versions_by_provider_id["codex-cli"].supported = false;
	constexpr int kChats = 2400;
	constexpr int kWorktrees = 300;
	for (int index = 0; index < kChats - kWorktrees; ++index)
	{
		ChatSession chat;
		chat.id = "chat-shared-" + std::to_string(index);
		chat.provider_id = "gemini-cli";
		const ChatFolder& folder = fixture.app.folders[static_cast<std::size_t>(index) % fixture.app.folders.size()];
		chat.folder_id = folder.id;
		chat.workspace_directory = folder.directory;
		fixture.app.chats.push_back(std::move(chat));
	}
	// Worktree chats come last, so each of their scopes is found only after the shared chats were compared.
	for (int index = 0; index < kWorktrees; ++index)
	{
		const fs::path worktree = fixture.temp.root / "worktrees" / ("worktree-" + std::to_string(index));
		fs::create_directories(worktree);
		ChatSession chat;
		chat.id = "chat-worktree-" + std::to_string(index);
		chat.provider_id = "gemini-cli";
		chat.folder_id = fixture.app.folders.front().id;
		chat.workspace_directory = fixture.app.folders.front().directory;
		chat.workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
		chat.workspace_worktree_directory = worktree.string();
		fixture.app.chats.push_back(std::move(chat));
	}
	// Cached scopes for removed workspaces match no folder or chat, so each was compared with every chat.
	for (int index = 0; index < 20; ++index)
		UAM_ASSERT(fixture.app.provider_model_catalog->RememberSuccessfulModels("gemini-cli", nlohmann::json::array({{{"id", "cached"}}}),
		    (fixture.temp.root / ("removed-" + std::to_string(index))).string()));
	fixture.app.selected_chat_index = 0;

	const auto median_ms = [](auto&& work)
	{
		std::vector<double> samples;
		for (int run = 0; run < 3; ++run)
		{
			const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
			work();
			samples.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
		}
		std::ranges::sort(samples);
		return samples[1];
	};
	std::vector<uam::ModelDiscoveryScope> scopes;
	const double collect_ms = median_ms([&] { scopes = uam::StartupModelDiscoveryService::CollectScopes(fixture.app); });
	// Every registered workspace still gets exactly one scope, and removed workspaces none.
	UAM_ASSERT_EQ(std::ranges::count(scopes, std::string("gemini-cli"), &uam::ModelDiscoveryScope::provider_id), static_cast<std::ptrdiff_t>(fixture.app.folders.size() + kWorktrees));
	for (int index = 0; index < kWorktrees; ++index)
	{
		const std::string worktree = uam::paths::PortablePathString(fs::weakly_canonical(fixture.temp.root / "worktrees" / ("worktree-" + std::to_string(index))));
		UAM_ASSERT_EQ(std::ranges::count(scopes, worktree, &uam::ModelDiscoveryScope::workspace_directory), 1);
	}
	UAM_ASSERT(std::ranges::none_of(scopes, [](const uam::ModelDiscoveryScope& scope) { return scope.workspace_directory.find("removed-") != std::string::npos; }));

	// Scopes waiting for a version check skip the registration test, so a worktree chat missing while its scope waits
	// does not drop the scope; the test runs again before launch.
	uam::StartupModelDiscoveryService discovery(fixture.Launcher());
	discovery.Initialize(fixture.app);
	std::vector<ChatSession> saved_chats = std::move(fixture.app.chats);
	fixture.app.chats.clear();
	(void)discovery.Poll(fixture.app);
	fixture.app.chats = std::move(saved_chats);
	const double poll_ms = median_ms([&] { (void)discovery.Poll(fixture.app); });
	UAM_ASSERT(fixture.launched.empty());
	std::cout << "[TIMING] startup model discovery, " << kChats << " chats, " << kWorktrees << " worktrees: collect p50=" << collect_ms << " ms, waiting poll p50=" << poll_ms << " ms\n";
	// Fixed limits. Collection runs once, inside the tick that applies the startup chat list; the waiting poll runs on
	// every tick, so it stays under the 50 ms slow-PollTick threshold. Comparing every scope with every chat took seconds here.
	constexpr double kCollectBudgetMs = 250.0;
	constexpr double kWaitingPollBudgetMs = 40.0;
	if (collect_ms > kCollectBudgetMs || poll_ms > kWaitingPollBudgetMs)
		throw TestFailure("startup model discovery on " + std::to_string(kChats) + " chats took collect=" + std::to_string(collect_ms) + " ms (limit " +
		    std::to_string(kCollectBudgetMs) + " ms), waiting poll=" + std::to_string(poll_ms) + " ms (limit " + std::to_string(kWaitingPollBudgetMs) + " ms)");

	// Once the version check finishes, registered scopes still launch, two at a time.
	fixture.app.runtime_cli_versions_by_provider_id["gemini-cli"].checked = true;
	UAM_ASSERT(discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{2});
	for (const uam::ModelDiscoveryScope& launched : fixture.launched)
		UAM_ASSERT_EQ(launched.provider_id, std::string("gemini-cli"));
	// The next pair after the three folder scopes reaches the first worktree scope, which the waiting polls kept.
	for (const std::unique_ptr<uam::AcpSessionState>& session : fixture.app.acp_sessions) session->running = false;
	UAM_ASSERT(discovery.Poll(fixture.app));
	UAM_ASSERT_EQ(fixture.launched.size(), std::size_t{4});
	UAM_ASSERT_EQ(fixture.launched[3].workspace_directory, uam::paths::PortablePathString(fs::weakly_canonical(fixture.temp.root / "worktrees" / "worktree-0")));
}

UAM_TEST(ModelDiscoveryLaunchFailureOfAnyKindIsCleanedUpBeforeReturning)
{
	// Checked in the source: a launch that gets far enough to throw could otherwise start an installed provider.
	const std::string source = ReadFile(fs::path(__FILE__).parent_path().parent_path() / "src/common/runtime/acp/acp_session_runtime.cpp");
	const std::size_t begin = source.find("session.ephemeral_model_discovery = true;");
	const std::size_t guarded = source.find("try", begin);
	const std::size_t launch = source.find("StartAcpProcessForChat(app, session, discovery_chat, error_out)", begin);
	const std::size_t caught = source.find("catch (const std::exception& exception)", launch);
	const std::size_t cleanup = source.find("app.model_discovery_chats.erase(", launch);
	UAM_ASSERT(begin != std::string::npos && launch != std::string::npos && cleanup != std::string::npos);
	UAM_ASSERT(guarded < launch && launch < caught && caught < cleanup);
}
