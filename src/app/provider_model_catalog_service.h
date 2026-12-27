#pragma once

#include "common/runtime/host_admission.h"
#include "common/models/app_models.h"
#include "common/provider/provider_account_refusal.h"
#include "common/provider/provider_profile.h"

#include <string>
#include <string_view>
#include <vector>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <atomic>

#include <nlohmann/json.hpp>

namespace uam
{

struct AsyncCommandTask;
struct CliProviderVersionState;

class ProviderModelCatalogService
{
  public:
	ProviderModelCatalogService();

	/// Initialize with data root path. Must be called before any other methods.
	void Initialize(const std::filesystem::path& data_root, const std::vector<ProviderProfile>& profiles = {}, std::string_view configuration_context = {});

	/// Bind remote catalogs to configured connection ownership; labels and health do not invalidate caches.
	void SetExecutionHostContext(const std::vector<ExecutionHost>& hosts);
	/// Capture the immutable catalog scope before launching a provider process.
	std::string CaptureScopeKey(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local") const;

	/// Start an async refresh of OpenCode Zen free models if needed (respects 10-min throttle).
	/// Returns true if a refresh was started, false if skipped (throttled/disabled/fixture).
	bool MaybeStartRefresh();

	/// Start an explicit background read of local OpenCode configuration, retaining the current cache.
	bool StartConfiguredOpenCodeRefresh();
	static bool CanListModelsWithOpenCodeV2(std::string_view provider_id, const ExecutionHost& host, const CliProviderVersionState& version);
	/// <summary>Lists OpenCode models with its standalone catalogue command, independent of chat protocol compatibility.</summary>
	bool StartOpenCodeModelDiscovery(const ProviderProfile& profile, const ExecutionHost& host, const std::string& workspace, std::string* error_out = nullptr, uam::host_admission::HeldLease admission = {});
	/// <summary>Lists the native Antigravity catalogue without opening a conversation on the selected host.</summary>
	/// <summary>admission is the host admission place the caller took for this background work; the worker holds it until it ends.</summary>
	bool StartAntigravityModelDiscovery(const ProviderProfile& profile, const ExecutionHost& host, const std::string& workspace, std::string* error_out = nullptr, uam::host_admission::HeldLease admission = {});
	bool StartAntigravityEffortDiscovery(const ProviderProfile& profile, const ExecutionHost& host, const std::string& workspace, const std::string& model_id, std::string* error_out = nullptr, uam::host_admission::HeldLease admission = {});
	static std::optional<nlohmann::json> ParseAntigravityEffort(std::string_view output, const std::string& model_id);
	std::size_t ActiveNativeModelDiscoveries() const;
	/// <summary>Accepts only the bounded native ID-tab-name catalogue; no model-specific effort support is inferred.</summary>
	static std::optional<nlohmann::json> ParseAntigravityModels(std::string_view output);

	/// Poll completed refresh tasks without reading local configuration files.
	/// Returns true when a refresh result was consumed.
	bool Poll();

	/// Get the current OpenCode Zen free models for the frontend (cached, no network).
	nlohmann::json GetOpenCodeZenFreeModels() const;

	/// Get the current configured OpenCode models from ~/.config/opencode/opencode.json (cached, no disk I/O on repeated calls).
	nlohmann::json GetConfiguredOpenCodeModels() const;

	/// Get the current default OpenCode model from ~/.config/opencode/opencode.json (cached, no disk I/O on repeated calls).
	std::string GetConfiguredOpenCodeDefaultModel() const;

	/// Persist a provider's latest successful runtime model discovery without replacing a valid cache on empty results.
	bool RememberSuccessfulModels(const std::string& provider_id, const nlohmann::json& models, std::string_view workspace_directory = {}, const nlohmann::json& config_options = nlohmann::json::array(), std::string_view execution_host_id = "local", std::optional<std::string_view> expected_scope_key = std::nullopt);

	/// Record a refresh failure while retaining the last successful provider cache.
	void RememberRefreshFailure(const std::string& provider_id, std::string error, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local", std::optional<std::string_view> expected_scope_key = std::nullopt);

	/// <summary>
	/// Records a refusal that applies to the provider's account on one computer, not to a workspace, and persists it
	/// with the catalogue so a restart does not relaunch the provider for every workspace. recorded_at_sec 0 is now.
	/// </summary>
	bool RememberAccountRefusal(const std::string& provider_id, std::string_view execution_host_id, account_refusal::Kind kind, std::string notice, std::int64_t recorded_at_sec = 0);
	/// <summary>The recorded notice, active or expired, until a retry succeeds or the user retries; empty when none.</summary>
	std::string GetAccountRefusalNotice(const std::string& provider_id, std::string_view execution_host_id = "local") const;
	/// <summary>
	/// True while a recorded refusal's TTL has not expired; automatic discovery skips the provider on that computer.
	/// for_chat_launch asks whether a chat launch is also held, which an authentication refusal never does.
	/// </summary>
	bool IsAccountRefusalActive(const std::string& provider_id, std::string_view execution_host_id = "local", bool for_chat_launch = false) const;
	/// <summary>The notice of an active refusal that holds chat launches, read under one lock; empty when launches may proceed.</summary>
	std::string GetChatLaunchRefusalNotice(const std::string& provider_id, std::string_view execution_host_id = "local") const;
	/// <summary>A manual retry forgets the refusal so the next request asks the provider again. Returns whether one was recorded.</summary>
	bool ClearAccountRefusal(const std::string& provider_id, std::string_view execution_host_id = "local");

	/// Return the isolated persistent cache for the provider's current configuration.
	nlohmann::json GetCachedProviderModels(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local") const;
	/// Return at most 32 exact same-scope advertised IDs, native model-config choices take precedence, without local/global fallbacks.
	nlohmann::json GetCachedProviderModelChoices(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local") const;
	nlohmann::json GetCachedProviderConfigOptions(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local") const;
	std::string GetProviderRefreshError(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local") const;
	/// Read models, config and discovery state together, resolving the scope once. Omitted choices are empty arrays;
	/// discovery state is always included. Callers may omit choices only when replacing them with runtime authority.
	nlohmann::json GetCatalogSnapshot(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local", bool include_models = true, bool include_config_options = true) const;

	nlohmann::json GetCatalogScopes(bool recent_workspace = false) const;

	/// <summary>
	/// Advances whenever the service state may have changed. Equal values read before and after mean every
	/// catalogue snapshot, scope, error and pending flag it would return is unchanged (workspace paths are still
	/// resolved on disk per call).
	/// </summary>
	std::uint64_t Generation() const { return m_mutex.Generation(); }

	/// <summary>Distinguishes this service from every other one in the process, including one later built at the same address.</summary>
	std::uint64_t InstanceId() const { return m_instance_id; }
	/// Start discovery only when no usable cache exists or its last successful refresh is stale.
	bool BeginDiscoveryIfStale(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local");
	/// Start a user-requested discovery even when the cache is fresh.
	bool BeginDiscovery(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local");
	bool BeginDiscoveryIfMissing(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local");
	/// <summary>Records the CLI version last checked on a computer; later successful discoveries there store it with their models.</summary>
	void NoteCheckedCliVersion(const std::string& provider_id, std::string_view execution_host_id, std::string_view version);
	/// <summary>True when the scope holds models under seven days old that the given, known CLI version fetched.</summary>
	bool IsCacheFreshForCliVersion(const std::string& provider_id, std::string_view workspace_directory, std::string_view execution_host_id, std::string_view cli_version) const;
	/// <summary>The scope's stored catalogue entry, or null; startup compares it to tell whether a discovery stored a new result.</summary>
	nlohmann::json GetPersistentCatalogEntry(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local") const;
	/// <summary>
	/// Copies one workspace's stored models, options, refresh time and CLI version to other workspaces of the same provider
	/// and computer, for providers whose model list does not depend on the workspace. Nothing is copied when the source has
	/// no models, a refresh error, or still equals unchanged_source (its refresh stored nothing new). A target with a pending
	/// discovery, or its own result at least as new from the same CLI version, keeps it. Returns the number of workspaces updated; one cache write covers all.
	/// </summary>
	std::size_t ShareAccountWideCatalog(const std::string& provider_id, std::string_view execution_host_id, std::string_view source_workspace, const std::vector<std::string>& target_workspaces, const nlohmann::json& unchanged_source = nullptr);
	bool IsDiscoveryPending(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local") const;
	void MarkDiscoveryLaunchStarted(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local");
	void RememberDiscoveryCompatibilityBlocked(const std::string& provider_id, std::string error, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local");

	/// Append unseen runtime models to the fallback list.
	/// Live metadata can replace matching fallbacks without changing selector order.
	/// Decorate launch-configured models only from the same host's checked installation, clearing stale choices.
	static void ApplyLaunchOptionMetadata(nlohmann::json& models, std::string_view provider_id, std::string_view checked_version);

	static nlohmann::json MergeAcpModelArrays(nlohmann::json fallback_models, nlohmann::json runtime_models, bool prefer_runtime = false);

	/// Parse OpenCode Zen's model-list response into free model options (pure; for tests and refresh).
	static nlohmann::json ParseOpenCodeZenFreeModels(const nlohmann::json& root);

	/// Get fallback models for a chat (OpenCode Zen + configured, or Codex cache).
	nlohmann::json FallbackAcpModelsForChat(const std::string& provider_id, std::string_view workspace_directory = {}) const;

	/// Get fallback current model for a chat.
	std::string FallbackAcpCurrentModelForChat(const std::string& provider_id, const std::string& chat_model_id) const;

	/// Check if OpenCode Zen refresh is disabled via env var.
	static bool OpenCodeZenRefreshDisabled();

	/// Check if OpenCode Zen fixture is set via env var (for tests).
	static bool HasOpenCodeZenModelsFixture();

  private:
	// Caller holds m_mutex so cached models and local fallbacks share one snapshot.
	nlohmann::json MergeLocalModelFallbacksLocked(const std::string& provider_id, nlohmann::json cached) const;

	/// <summary>
	/// The service mutex. Locking it for writing advances a generation, so a reader can tell that nothing a
	/// catalogue snapshot depends on changed since it last looked. The lock types make that hold without care at
	/// each site: a const member function sees the mutex as const and can only take Read; any other code (a
	/// non-const member function, a worker lambda) sees it as non-const, where Read is deleted, and must take Write.
	/// Const member functions cannot modify the members snapshots read, so every change to them happens under a Write
	/// (a const function can still act through a held pointer or write a file, which no snapshot reads, and resolves
	/// workspace paths through the process-wide RecentPathProbe memo, which snapshots do read: the verifying push covers that).
	/// </summary>
	class GenerationMutex
	{
	  public:
		class Read
		{
		  public:
			explicit Read(const GenerationMutex& mutex) : m_lock(mutex.m_mutex) {}
			explicit Read(GenerationMutex&) = delete;

		  private:
			std::lock_guard<std::mutex> m_lock;
		};
		class Write
		{
		  public:
			explicit Write(GenerationMutex& mutex) : m_lock(mutex.m_mutex) { mutex.m_generation.fetch_add(1, std::memory_order_release); }

		  private:
			std::lock_guard<std::mutex> m_lock;
		};
		/// <summary>For Poll only: a write lock whose holder may declare, before releasing it, that it changed nothing.</summary>
		class WriteUnlessUnchanged
		{
		  public:
			explicit WriteUnlessUnchanged(GenerationMutex& mutex) : m_mutex(mutex), m_lock(mutex.m_mutex) {}
			~WriteUnlessUnchanged() { if (m_changed) m_mutex.m_generation.fetch_add(1, std::memory_order_release); }
			void NothingChanged() const { m_changed = false; }

		  private:
			GenerationMutex& m_mutex;
			mutable bool m_changed = true;
			std::lock_guard<std::mutex> m_lock;
		};
		std::uint64_t Generation() const { return m_generation.load(std::memory_order_acquire); }

	  private:
		mutable std::mutex m_mutex;
		std::atomic<std::uint64_t> m_generation{1};
	};
	GenerationMutex m_mutex;
	static std::uint64_t NextInstanceId()
	{
		static std::atomic<std::uint64_t> next{0};
		return ++next;
	}
	const std::uint64_t m_instance_id = NextInstanceId();

	// Data root for cache files.
	std::filesystem::path m_data_root;

	// Cached model data (protected by mutex).
	nlohmann::json m_open_code_zen_free_models;
	nlohmann::json m_configured_open_code_models;
	std::string m_configured_open_code_default_model;
	nlohmann::json m_cached_codex_models;
	nlohmann::json m_persistent_catalogs;
	// Account-level refusals by provider configuration and computer (a catalogue key without a workspace).
	nlohmann::json m_account_refusals = nlohmann::json::object();
	std::map<std::string, std::string> m_catalog_key_by_provider_id;
	std::map<std::string, std::string> m_connection_key_by_host_id;
	std::map<std::string, std::string> m_refresh_error_by_provider_id;
	std::map<std::string, nlohmann::json> m_scope_by_catalog_key;
	std::set<std::string> m_pending_discovery_provider_ids;
	std::set<std::string> m_refresh_attempted_provider_ids;
	// Last checked CLI version per provider and computer ("provider\nhost"); kept across Initialize like the installation it describes.
	std::map<std::string, std::string> m_checked_cli_version_by_provider_host;

	struct ConfiguredOpenCodeSnapshot
	{
		nlohmann::json models = nlohmann::json::array();
		std::string default_model;
	};
	struct ConfiguredOpenCodeRefresh
	{
		std::optional<ConfiguredOpenCodeSnapshot> snapshot;
		std::atomic<bool> completed{false};
	};
	std::shared_ptr<ConfiguredOpenCodeRefresh> m_configuration_refresh;
	std::unique_ptr<std::jthread> m_configuration_worker;
	struct NativeModelDiscoveryState
	{
		std::optional<nlohmann::json> models;
		std::string error;
		std::atomic<bool> completed{false};
	};
	struct NativeModelDiscovery
	{
		std::string provider_id;
		std::string scope_key;
		bool metadata_only = false;
		std::string workspace;
		std::string host_id;
		std::shared_ptr<NativeModelDiscoveryState> state;
		// Last member joins the worker before its output fields can be destroyed.
		std::unique_ptr<std::jthread> worker;
	};
	std::map<std::string, std::unique_ptr<NativeModelDiscovery>> m_native_model_discoveries;

	// Async refresh state (heap-allocated to avoid complete type issues in header).
	std::unique_ptr<AsyncCommandTask> m_refresh_task;

	// Throttling.
	std::chrono::steady_clock::time_point m_last_refresh_attempt;
	static constexpr auto kOpenCodeZenRefreshInterval = std::chrono::minutes(10);

	// Fixture/env constants.
	static constexpr const char* kOpenCodeZenModelsUrl = "https://opencode.ai/zen/v1/models";
	static constexpr const char* kOpenCodeZenFreeModelsCacheFile = "opencode_zen_free_models_cache.json";
	static constexpr const char* kOpenCodeZenModelsFixtureEnv = "UAM_OPENCODE_ZEN_MODELS_PATH";
	static constexpr const char* kOpenCodeZenRefreshDisabledEnv = "UAM_DISABLE_OPENCODE_ZEN_REFRESH";
	static constexpr const char* kProviderModelsCacheFile = "provider_model_catalog_cache.json";
	static constexpr std::int64_t kProviderModelCacheFreshnessSeconds = 7 * 24 * 60 * 60;

	// Internal helpers.
	std::filesystem::path OpenCodeZenFreeModelsCachePath() const;
	std::vector<std::filesystem::path> OpenCodeConfigPaths() const;
	static std::optional<ConfiguredOpenCodeSnapshot> ReadConfiguredOpenCodeModels(const std::vector<std::filesystem::path>& paths, std::stop_token stop_token = {});
	nlohmann::json ReadOpenCodeZenFreeModelsCache() const;
	void WriteOpenCodeZenFreeModelsCache(const nlohmann::json& models) const;
	std::optional<nlohmann::json> FetchOpenCodeZenModels(std::stop_token stop_token);
	void RefreshConfiguredOpenCodeModels();
	/// recent_workspace reuses a remembered canonical workspace (RecentPathProbe); only the per-push display readers pass it.
	std::string CatalogKey(const std::string& provider_id, std::string_view workspace_directory = {}, std::string_view execution_host_id = "local", bool recent_workspace = false) const;
	void LoadPersistentCatalogs();
	// Caller holds m_mutex.
	const nlohmann::json* AccountRefusalLocked(const std::string& provider_id, std::string_view execution_host_id) const;
	// Caller holds m_mutex for writing. A new attempt or failure replaces an expired refusal's notice; a failure also
	// replaces an authentication refusal, which never holds the chat launch that produced it.
	void EraseExpiredAccountRefusalLocked(const std::string& provider_id, std::string_view execution_host_id);
	bool WritePersistentCatalogs() const;

	void StartRefreshTask();
	bool TryConsumeRefreshOutput();
};

} // namespace uam
