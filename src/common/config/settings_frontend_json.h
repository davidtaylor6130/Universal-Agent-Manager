#pragma once

#include "common/config/build_features.h"
#include "common/config/voice_input_settings.h"
#include "common/config/compute_pools.h"
#include "common/config/host_admission_config.h"

#include "common/config/central_provider_configuration.h"

#include "common/memory/memory_levels.h"

#include "common/config/approval_modes.h"
#include "common/config/editor_file_associations.h"
#include "common/config/execution_host_config.h"
#include "common/config/mcp_server_config.h"
#include "common/config/permission_command_rules_json.h"
#include "common/config/provider_chat_defaults.h"
#include "common/config/host_scoped_settings.h"
#include "common/config/provider_availability.h"
#include "common/config/settings_normalization.h"
#include "common/config/settings_store.h"
#include "common/config/svn_git_mirror_workspaces.h"
#include "common/config/vcs_workspace_choices.h"
#include "common/config/svn_repository_layout.h"
#include "common/models/app_models.h"
#include "common/provider/codex/codex_options.h"
#include "common/provider/excluded_provider_data.h"
#include "common/provider/provider_ids.h"
#include "common/utils/string_utils.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace uam::settings_frontend_json
{
	inline nlohmann::json SerializeMemoryWorkerBindings(const std::map<std::string, MemoryWorkerBinding>& bindings)
	{
		nlohmann::json bindings_json = nlohmann::json::object();
		for (const auto& entry : bindings)
		{
			const std::string chat_provider_id = uam::provider_ids::NormalizeCliProviderAliasOrSelf(entry.first);
			const std::string worker_provider_id = uam::provider_ids::NormalizeCliProviderAliasOrSelf(entry.second.worker_provider_id);
			// A binding that names an excluded provider is saved data only; the interface shows the default (the chat's own provider).
			if (chat_provider_id.empty() || worker_provider_id.empty() || excluded_provider_data::IsExcluded(chat_provider_id) || excluded_provider_data::IsExcluded(worker_provider_id))
			{
				continue;
			}

			bindings_json[chat_provider_id] = {
			    {"workerProviderId", worker_provider_id},
			    {"workerModelId", uam::strings::Trim(entry.second.worker_model_id)},
			};
		}
		return bindings_json;
	}

	inline nlohmann::json SerializeProviderChatDefaults(const std::map<std::string, ProviderChatDefaults>& defaults_by_provider)
	{
		nlohmann::json defaults_json = nlohmann::json::object();
		for (const auto& entry : defaults_by_provider)
		{
			const std::string provider_id = uam::provider_ids::NormalizeCliProviderAliasOrSelf(entry.first);
			if (provider_id.empty())
			{
				continue;
			}

			defaults_json[provider_id] = {
			    {"modelId", uam::strings::Trim(entry.second.model_id)},
			    {"approvalMode", uam::approval_modes::NormalizePersistedProviderDefaultApprovalMode(entry.second.approval_mode)},
			    {"commandSafetyTier", uam::command_safety::NormalizeTier(entry.second.command_safety_tier)},
			    {"memoryEnabled", entry.second.memory_enabled},
			    {"memoryLevel", uam::memory_levels::NormalizeSelection(entry.second.memory_level, entry.second.memory_enabled)},
			    {"reasoningEffort", uam::provider_chat_defaults::NormalizeReasoningEffort(provider_id, entry.second.reasoning_effort)},
			    {"serviceTier", uam::codex::NormalizeServiceTier(entry.second.service_tier)},
			    {"smallModelMode", entry.second.small_model_mode},
			    {"reviewerModelId", uam::strings::Trim(entry.second.reviewer_model_id)},
			    {"featurePreference", entry.second.feature_preference == "provider" ? "provider" : "uam"},
			    {"hiddenModelIds", entry.second.hidden_model_ids},
			    {"hiddenProviderIds", entry.second.hidden_provider_ids},
			};
		}
		return defaults_json;
	}

	inline std::string SerializeMarkdownStoreDirectory(const AppSettings& settings)
	{
		return uam::strings::Trim(settings.markdown_store_directory);
	}

	inline nlohmann::json SerializeEditorFileAssociations(const std::vector<EditorFileAssociation>& associations)
	{
		std::vector<EditorFileAssociation> normalized_associations = associations;
		uam::editor_file_associations::NormalizeEditorFileAssociations(normalized_associations);

		nlohmann::json associations_json = nlohmann::json::array();
		for (const EditorFileAssociation& association : normalized_associations)
		{
			associations_json.push_back({
			    {"id", association.id},
			    {"name", association.name},
			    {"extensions", association.extensions},
			    {"editorPresetId", association.editor_preset_id},
			});
		}
		return associations_json;
	}

	inline nlohmann::json SerializeCommonSettingsFields(const AppSettings& settings)
	{
		nlohmann::json settings_json;
		settings_json["activeProviderId"] = uam::provider_ids::NormalizeCliProviderAliasOrSelf(settings.active_provider_id);
		settings_json["theme"] = uam::settings::NormalizeThemeId(settings.ui_theme);
		settings_json["showProviderIconsInSidebar"] = settings.show_provider_icons_in_sidebar;
		settings_json["showWorktreePathInSidebar"] = settings.show_worktree_path_in_sidebar;
		settings_json["sidebarPinnedChatOrder"] = settings.sidebar_pinned_chat_order;
		settings_json["sidebarActiveChatOrder"] = settings.sidebar_active_chat_order;
		settings_json["steerActiveTurnOnSend"] = settings.steer_active_turn_on_send;
		settings_json["permissionCommandRules"] = uam::permission_command_rules::Serialize(settings.permission_command_rules);
		settings_json["permissionAiReviewEnabled"] = settings.permission_ai_review_enabled;
		settings_json["permissionAiReviewOutsideReads"] = settings.permission_ai_review_outside_reads;
		settings_json["gitEnabled"] = settings.git_enabled;
		settings_json["gitAutoWorktree"] = settings.git_auto_worktree;
		settings_json["gitSnapshotSvn"] = settings.git_snapshot_svn;
		settings_json["gitSnapshotPlainFolders"] = settings.git_snapshot_plain_folders;
		settings_json["gitRollbackUndoCommits"] = settings.git_rollback_undo_commits;
		settings_json["gitPullBeforeChat"] = settings.git_pull_before_chat;
		settings_json["gitPortMethod"] = settings.git_port_method == GitPortMethod::Merge ? "merge" : settings.git_port_method == GitPortMethod::Squash ? "squash" : "patch";
		settings_json["gitDefaultBaseBranch"] = settings.git_default_base_branch;
		settings_json["worktreeCleanupEnabled"] = settings.worktree_cleanup_enabled;
		settings_json["worktreeRetentionDays"] = settings.worktree_retention_days;
		settings_json["backupLogRetentionDays"] = settings.backup_log_retention_days;
		settings_json["httpCacheClearIntervalDays"] = settings.http_cache_clear_interval_days;
		settings_json["svnEnabled"] = settings.svn_enabled;
		settings_json["svnUpdateBeforeChat"] = settings.svn_update_before_chat;
		settings_json["svnRepositoryLayouts"] = uam::svn_layout::ToJson(settings.svn_repository_layouts);
		settings_json["svnGitMirrorWorkspaces"] = uam::svn_git_mirror::ToJson(settings.svn_git_mirror_workspaces);
		settings_json["vcsWorkspaceChoices"] = uam::vcs_choice::ToJson(settings.vcs_workspace_choices);
		settings_json["voiceInputMode"] = uam::voice_input::NormalizeMode(settings.voice_input_mode);
		settings_json["voiceInputServerBaseUrl"] = uam::strings::Trim(settings.voice_input_server_base_url);
		settings_json["voiceInputServerEndpoint"] = uam::strings::Trim(settings.voice_input_server_endpoint);
		settings_json["voiceInputServerModel"] = uam::strings::Trim(settings.voice_input_server_model);
		settings_json["voiceInputApiKeyEnv"] = uam::strings::Trim(settings.voice_input_api_key_env);
		settings_json["voiceInputCapabilities"] = {
		    {"system", {{"supported", true}, {"reason", ""}}},
		    {"local", {{"supported", false}, {"reason", "Local AI transcription is coming soon."}}},
#if defined(__APPLE__)
		    {"server", {{"supported", true}, {"reason", ""}}},
#else
		    {"server", {{"supported", false}, {"reason", "Server transcription audio capture is not available on this platform yet."}}},
#endif
		};
		settings_json["memoryEnabledDefault"] = settings.memory_enabled_default;
		settings_json["memoryLevelDefault"] = uam::memory_levels::Normalize(settings.memory_level_default, settings.memory_enabled_default);
		settings_json["memoryIdleDelaySeconds"] = std::clamp(settings.memory_idle_delay_seconds, uam::settings::kMinMemoryIdleDelaySeconds, uam::settings::kMaxMemoryIdleDelaySeconds);
		settings_json["memoryRecallBudgetBytes"] = std::clamp(settings.memory_recall_budget_bytes, uam::settings::kMinMemoryRecallBudgetBytes, uam::settings::kMaxMemoryRecallBudgetBytes);
		settings_json["goalMaxLoopIterations"] = uam::settings::NormalizedGoalMaxLoopIterations(settings.goal_max_loop_iterations);
		settings_json["goalTokenBudget"] = std::max(0, settings.goal_token_budget);
		settings_json["acpTurnOutputLimitMiB"] = uam::settings::NormalizedAcpTurnOutputLimitMiB(settings.acp_turn_output_limit_mib);
		settings_json["streamLoopRepeatLimit"] = uam::stream_watch::NormalizeLoopRepeatLimit(settings.stream_loop_repeat_limit);
		settings_json["activeTurnInactivityTimeoutSeconds"] = std::clamp(settings.active_turn_inactivity_timeout_seconds, uam::settings::kMinActiveTurnInactivityTimeoutSeconds, uam::settings::kMaxActiveTurnInactivityTimeoutSeconds);
		settings_json["toolCallTimeoutSeconds"] = std::clamp(settings.tool_call_timeout_seconds, uam::settings::kMinActiveTurnInactivityTimeoutSeconds, uam::settings::kMaxActiveTurnInactivityTimeoutSeconds);
		settings_json["acpSetupInactivityTimeoutSeconds"] = uam::settings::NormalizedAcpSetupInactivityTimeoutSeconds(settings.acp_setup_inactivity_timeout_seconds);
		settings_json["gettingStartedPending"] = settings.getting_started_pending;
		settings_json["updateChecksEnabled"] = settings.update_checks_enabled;
		settings_json["automaticProviderUpdates"] = settings.automatic_provider_updates;
		settings_json["updateLastCheckedAt"] = settings.update_last_checked_at;
		settings_json["dismissedUpdateVersions"] = settings.dismissed_update_versions;
		settings_json["defaultNewChatProviderId"] = uam::provider_ids::NormalizeCliProviderAliasOrSelf(settings.default_new_chat_provider_id);
		settings_json["providerChatDefaults"] = SerializeProviderChatDefaults(settings.provider_chat_defaults);
		settings_json["hostScopedSettings"] = true;
		settings_json["hostScopedSettingsValues"] = nlohmann::json::object();
		for (const ExecutionHost& host : settings.execution_hosts)
		{
			if (host.transport != "ssh") continue;
			std::map<std::string, ProviderChatDefaults> defaults = settings.provider_chat_defaults;
			const std::map<std::string, HostScopedSettings>::const_iterator scoped = settings.host_scoped_settings.find(host.id);
			if (scoped != settings.host_scoped_settings.end()) for (const std::pair<const std::string, ProviderChatDefaults>& entry : scoped->second.provider_chat_defaults) defaults[entry.first] = entry.second;
			settings_json["hostScopedSettingsValues"][host.id] = {{"defaultNewChatProviderId", uam::host_scoped_settings::DefaultProvider(settings, host.id)}, {"providerChatDefaults", SerializeProviderChatDefaults(defaults)}, {"mcpServers", uam::mcp_server_config::Serialize(uam::host_scoped_settings::VisibleMcpServers(settings, host.id))}};
		}
		settings_json["providerAvailability"] = provider_availability::Serialize(settings.provider_availability);
		settings_json["fileExplorerApplication"] = settings.file_explorer_application;
		settings_json["windowsPowerShell"] = settings.windows_powershell;
		settings_json["defaultEditorPresetId"] = uam::editor_file_associations::NormalizeEditorPresetId(settings.default_editor_preset_id);
		settings_json["editorFileAssociations"] = SerializeEditorFileAssociations(settings.editor_file_associations);
		settings_json["centralProviderConfiguration"] = uam::central_configuration::Serialize(settings.central_provider_configuration);
		settings_json["mcpServers"] = uam::mcp_server_config::Serialize(settings.mcp_servers);
		settings_json["executionHosts"] = uam::execution_hosts::Serialize(settings.execution_hosts);
		settings_json["computePools"] = uam::compute_pools::Serialize(settings.compute_pools);
		settings_json["hostAdmission"] = uam::host_admission_config::Serialize(settings.host_admission);
#if UAM_ENABLE_SSH
		// Builds without SSH send no routing state; the stored routing settings stay unchanged on disk.
		settings_json["executionRouting"] = SettingsStore::SerializeExecutionRoutingSettings(settings.execution_routing);
#endif
		settings_json["favoriteUamAgentIds"] = settings.favorite_uam_agent_ids;
		settings_json["nativeImportExcludedTitlePrefixes"] = settings.native_import_excluded_title_prefixes;
		settings_json["nativeImportExcludedDirectories"] = settings.native_import_excluded_directories;
		settings_json["nativeImportStartupMaxAgeDays"] = settings.native_import_startup_max_age_days;
		settings_json["uamAgentCycleShortcut"] = settings.uam_agent_cycle_shortcut;
		settings_json["computerUseGloballyEnabled"] = settings.computer_use_globally_enabled;
		settings_json["computerUseAllowlistEnabled"] = settings.computer_use_allowlist_enabled;
		settings_json["computerUseAllowedApplications"] = nlohmann::json::array();
		for (const auto& rule : settings.computer_use_allowed_applications)
			settings_json["computerUseAllowedApplications"].push_back({{"identityKind", rule.identity_kind}, {"identity", rule.identity}});
		return settings_json;
	}

	inline nlohmann::json SerializeLiveSettingsFields(const AppSettings& settings, const std::string& memory_last_status)
	{
		nlohmann::json settings_json = SerializeCommonSettingsFields(settings);
		settings_json["memoryLastStatus"] = memory_last_status;
		settings_json["markdownStoreDirectory"] = SerializeMarkdownStoreDirectory(settings);
		settings_json["memoryWorkerBindings"] = SerializeMemoryWorkerBindings(settings.memory_worker_bindings);
		settings_json["permissionReviewerProviderId"] = uam::provider_ids::NormalizeCliProviderAliasOrSelf(settings.permission_reviewer_provider_id);
		settings_json["permissionReviewerModelId"] = uam::strings::Trim(settings.permission_reviewer_model_id);
		return settings_json;
	}

	inline nlohmann::json SerializeFingerprintSettingsFields(const AppSettings& settings)
	{
		nlohmann::json settings_json = SerializeCommonSettingsFields(settings);
		settings_json["markdownStoreDirectory"] = SerializeMarkdownStoreDirectory(settings);
		settings_json["memoryWorkerBindings"] = SerializeMemoryWorkerBindings(settings.memory_worker_bindings);
		settings_json["permissionReviewerProviderId"] = uam::provider_ids::NormalizeCliProviderAliasOrSelf(settings.permission_reviewer_provider_id);
		settings_json["permissionReviewerModelId"] = uam::strings::Trim(settings.permission_reviewer_model_id);
		return settings_json;
	}

	/// <summary>Settings a start of this provider on this host can depend on. Saving any other setting never takes a starting provider's message away.</summary>
	inline nlohmann::json SerializeLaunchSettingsFields(const AppSettings& settings, const std::string& provider_id, const std::string& host_id)
	{
		nlohmann::json settings_json = SerializeFingerprintSettingsFields(settings);
		// Nothing reads these while a provider starts; preparing a workspace checks its own Git or SVN choice. A setting missing from this list counts as a launch setting.
		for (const char* unrelated : {"activeProviderId", "acpTurnOutputLimitMiB", "automaticProviderUpdates", "backupLogRetentionDays",
		    "defaultEditorPresetId", "defaultNewChatProviderId", "dismissedUpdateVersions", "editorFileAssociations", "favoriteUamAgentIds",
		    "fileExplorerApplication", "gettingStartedPending", "gitPortMethod", "gitRollbackUndoCommits", "goalMaxLoopIterations", "goalTokenBudget", "httpCacheClearIntervalDays",
		    "memoryIdleDelaySeconds", "nativeImportExcludedDirectories", "nativeImportExcludedTitlePrefixes", "nativeImportStartupMaxAgeDays",
		    "showProviderIconsInSidebar", "showWorktreePathInSidebar", "sidebarActiveChatOrder", "sidebarPinnedChatOrder",
		    "steerActiveTurnOnSend", "streamLoopRepeatLimit", "theme", "uamAgentCycleShortcut", "updateChecksEnabled", "updateLastCheckedAt",
		    "vcsWorkspaceChoices", "voiceInputApiKeyEnv", "voiceInputMode", "voiceInputServerBaseUrl", "voiceInputServerEndpoint", "voiceInputServerModel",
		    "worktreeCleanupEnabled", "worktreeRetentionDays"})
			settings_json.erase(unrelated);
		// Defaults for another provider or host do not matter either. A chat keeps its own model, effort and approval.
		settings_json.erase("providerChatDefaults");
		settings_json["featurePreference"] = uam::provider_chat_defaults::ForProvider(settings, provider_id, host_id).feature_preference;
		settings_json["hostScopedSettingsValues"] = uam::mcp_server_config::Serialize(uam::host_scoped_settings::VisibleMcpServers(settings, host_id));
		return settings_json;
	}
} // namespace uam::settings_frontend_json
