#include "common/config/voice_input_settings.h"
#include "common/config/compute_pools.h"
#include "common/config/host_admission_config.h"
#include "common/config/central_provider_configuration.h"
#include "common/config/settings_store.h"

#include "common/config/editor_file_associations.h"
#include "common/config/svn_git_mirror_workspaces.h"
#include "common/config/vcs_workspace_choices.h"
#include "common/config/svn_repository_layout.h"
#include "common/config/execution_host_config.h"
#include "common/config/approval_modes.h"
#include "common/config/line_value_codec.h"
#include "common/config/mcp_server_config.h"
#include "common/config/permission_command_rules_json.h"
#include "common/config/provider_chat_defaults.h"
#include "common/config/host_scoped_settings.h"
#include "common/config/provider_availability.h"
#include "common/config/settings_normalization.h"
#include "common/memory/memory_levels.h"
#include "common/platform/powershell_selection.h"
#include "common/paths/path_utils.h"
#include "common/provider/codex/codex_options.h"
#include "common/provider/provider_ids.h"
#include "common/provider/runtime/provider_build_config.h"
#include "common/utils/io_utils.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/parse_utils.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>
#include <unordered_set>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace
{
	constexpr char kSettingsEntryDelimiter = ';';
	constexpr char kSettingsFieldDelimiter = ',';
	constexpr std::string_view kSettingsEntryDelimiterText = ";";
	constexpr std::string_view kSettingsFieldDelimiterText = ",";
	constexpr std::string_view kSettingsFormatVersionKey = "settings_format_version";
	constexpr std::string_view kSettingsCompleteKey = "settings_complete";

constexpr std::string_view kActiveProviderIdKey = "active_provider_id";
	constexpr std::string_view kProviderYoloModeKey = "provider_yolo_mode";
	constexpr std::string_view kProviderExtraFlagsKey = "provider_extra_flags";
	constexpr std::string_view kCliIdleTimeoutSecondsKey = "cli_idle_timeout_seconds";
	constexpr std::string_view kActiveTurnInactivityTimeoutSecondsKey = "active_turn_inactivity_timeout_seconds";
	constexpr std::string_view kToolCallTimeoutSecondsKey = "tool_call_timeout_seconds";
	constexpr std::string_view kStreamLoopRepeatLimitKey = "stream_loop_repeat_limit";
	constexpr std::string_view kAcpSetupInactivityTimeoutSecondsKey = "acp_setup_inactivity_timeout_seconds";
	constexpr std::string_view kUiThemeKey = "ui_theme";
	constexpr std::string_view kShowProviderIconsInSidebarKey = "show_provider_icons_in_sidebar";
	constexpr std::string_view kShowWorktreePathInSidebarKey = "show_worktree_path_in_sidebar";
	constexpr std::string_view kSidebarPinnedChatOrderKey = "sidebar_pinned_chat_order";
	constexpr std::string_view kSidebarActiveChatOrderKey = "sidebar_active_chat_order";
	constexpr std::string_view kSteerActiveTurnOnSendKey = "steer_active_turn_on_send";
	constexpr std::string_view kGitEnabledKey = "git_enabled";
	constexpr std::string_view kGitAutoWorktreeKey = "git_auto_worktree";
	constexpr std::string_view kGitSnapshotSvnKey = "git_snapshot_svn";
	constexpr std::string_view kGitSnapshotPlainFoldersKey = "git_snapshot_plain_folders";
	constexpr std::string_view kGitRollbackUndoCommitsKey = "git_rollback_undo_commits";
	constexpr std::string_view kGitPortMethodKey = "git_port_method";
	constexpr std::string_view kGitPullBeforeChatKey = "git_pull_before_chat";
	constexpr std::string_view kGitDefaultBaseBranchKey = "git_default_base_branch";
	constexpr std::string_view kWorktreeCleanupEnabledKey = "worktree_cleanup_enabled";
	constexpr std::string_view kWorktreeRetentionDaysKey = "worktree_retention_days";
	constexpr std::string_view kSvnEnabledKey = "svn_enabled";
	constexpr std::string_view kSvnUpdateBeforeChatKey = "svn_update_before_chat";
	constexpr std::string_view kSvnRepositoryLayoutsKey = "svn_repository_layouts";
	constexpr std::string_view kSvnGitMirrorWorkspacesKey = "svn_git_mirror_workspaces";
	constexpr std::string_view kVcsWorkspaceChoicesKey = "vcs_workspace_choices";
	constexpr std::string_view kConfirmDeleteChatKey = "confirm_delete_chat";
	constexpr std::string_view kConfirmDeleteFolderKey = "confirm_delete_folder";
	constexpr std::string_view kRememberLastChatKey = "remember_last_chat";
	constexpr std::string_view kLastSelectedChatIdKey = "last_selected_chat_id";
	constexpr std::string_view kUiScaleMultiplierKey = "ui_scale_multiplier";
	constexpr std::string_view kSidebarWidthKey = "sidebar_width";
	constexpr std::string_view kWindowWidthKey = "window_width";
	constexpr std::string_view kWindowHeightKey = "window_height";
	constexpr std::string_view kWindowMaximizedKey = "window_maximized";
	constexpr std::string_view kVoiceInputModeKey = "voice_input_mode";
	constexpr std::string_view kVoiceInputServerBaseUrlKey = "voice_input_server_base_url";
	constexpr std::string_view kVoiceInputServerEndpointKey = "voice_input_server_endpoint";
	constexpr std::string_view kVoiceInputServerModelKey = "voice_input_server_model";
	constexpr std::string_view kVoiceInputApiKeyEnvKey = "voice_input_api_key_env";
	constexpr std::string_view kMemoryEnabledDefaultKey = "memory_enabled_default";
	constexpr std::string_view kMemoryLevelDefaultKey = "memory_level_default";
	constexpr std::string_view kMemoryIdleDelaySecondsKey = "memory_idle_delay_seconds";
	constexpr std::string_view kMemoryRecallBudgetBytesKey = "memory_recall_budget_bytes";
	constexpr std::string_view kGoalMaxLoopIterationsKey = "goal_max_loop_iterations";
	constexpr std::string_view kGoalTokenBudgetKey = "goal_token_budget";
	constexpr std::string_view kAcpTurnOutputLimitMiBKey = "acp_turn_output_limit_mib";
	constexpr std::string_view kGettingStartedPendingKey = "getting_started_pending";
	constexpr std::string_view kUpdateChecksEnabledKey = "update_checks_enabled";
	constexpr std::string_view kUpdateLastCheckedAtKey = "update_last_checked_at";
	constexpr std::string_view kDismissedUpdateVersionsKey = "dismissed_update_versions";
	constexpr std::string_view kMemoryWorkerBindingsKey = "memory_worker_bindings";
	constexpr std::string_view kPermissionReviewerProviderIdKey = "permission_reviewer_provider_id";
	constexpr std::string_view kPermissionReviewerModelIdKey = "permission_reviewer_model_id";
	constexpr std::string_view kPermissionCommandRulesKey = "permission_command_rules";
	constexpr std::string_view kPermissionAiReviewEnabledKey = "permission_ai_review_enabled";
	constexpr std::string_view kPermissionAiReviewOutsideReadsKey = "permission_ai_review_outside_reads";
	constexpr std::string_view kPermissionRemoteCommitsWithoutApprovalKey = "permission_remote_commits_without_approval";
	constexpr std::string_view kDefaultNewChatProviderIdKey = "default_new_chat_provider_id";
	constexpr std::string_view kProviderChatDefaultsKey = "provider_chat_defaults";
	constexpr std::string_view kMarkdownStoreDirectoryKey = "markdown_store_directory";
	constexpr std::string_view kFileExplorerApplicationKey = "file_explorer_application";
	constexpr std::string_view kWindowsPowerShellKey = "windows_powershell";
	constexpr std::string_view kDefaultEditorPresetIdKey = "default_editor_preset_id";
	constexpr std::string_view kEditorDefaultGroupsVersionKey = "editor_default_groups_version";
	constexpr std::string_view kEditorFileAssociationsKey = "editor_file_associations";
	constexpr std::string_view kMcpServersKey = "mcp_servers";
	constexpr std::string_view kExecutionHostsKey = "execution_hosts";
	constexpr std::string_view kComputePoolsKey = "compute_pools";
	constexpr std::string_view kHostAdmissionKey = "host_admission";
	constexpr std::string_view kProviderAvailabilityKey = "provider_availability";
	constexpr std::string_view kExecutionRoutingKey = "execution_routing";
	constexpr std::string_view kFavoriteUamAgentIdsKey = "favorite_uam_agent_ids";
	constexpr std::string_view kNativeImportExcludedTitlePrefixesKey = "native_import_excluded_title_prefixes";
	constexpr std::string_view kNativeImportExcludedDirectoriesKey = "native_import_excluded_directories";
	constexpr std::string_view kNativeImportStartupAgeLimitDaysKey = "native_import_startup_age_limit_days";
	constexpr std::string_view kUamAgentCycleShortcutKey = "uam_agent_cycle_shortcut";
	constexpr std::string_view kComputerUseGloballyEnabledKey = "computer_use_globally_enabled";
	constexpr std::string_view kComputerUseAllowlistEnabledKey = "computer_use_allowlist_enabled";
	constexpr std::string_view kComputerUseAllowedApplicationsKey = "computer_use_allowed_applications";

	constexpr std::string_view kLegacyGeminiYoloModeKey = "gemini_yolo_mode";
	constexpr std::string_view kLegacyGeminiExtraFlagsKey = "gemini_extra_flags";
	// Written on every save while the limit shipped off, so a saved 0 under this key does not record a choice.
	constexpr std::string_view kLegacyNativeImportStartupMaxAgeDaysKey = "native_import_startup_max_age_days";

	std::string NormalizeProviderId(std::string_view value);

	/// <summary>Per-provider saved entries keep an excluded provider's id as inert data instead of dropping the entry;
	/// lookups only ever use included ids. Selections such as the active provider keep using NormalizeProviderId.</summary>
	std::string NormalizeStoredProviderId(std::string_view value)
	{
		const std::string normalized = uam::provider_ids::NormalizeCliProviderAlias(value);
		if (!normalized.empty()) return normalized;
		const std::string lowered = uam::strings::TrimAndLowerAscii(value);
		return uam::provider_ids::IsRetainedExcludedProviderId(lowered) ? lowered : "";
	}

	bool IsValidSettingsText(std::string_view text)
	{
		bool saw_setting = false;
		bool saw_active_provider = false;
		bool saw_format_version = false;
		bool saw_complete = false;
		std::istringstream lines{std::string(text)};
		std::string line;
		while (std::getline(lines, line))
		{
			const std::string_view trimmed = uam::strings::TrimAsciiView(line);
			if (trimmed.empty())
			{
				continue;
			}
			const std::size_t equals_at = trimmed.find('=');
			if (equals_at == std::string_view::npos)
			{
				return false;
			}
			const std::string_view key = trimmed.substr(0, equals_at);
			const std::string_view value = trimmed.substr(equals_at + 1);
			saw_setting = true;
			if (key == kSettingsFormatVersionKey)
			{
				saw_format_version = value == "1";
				if (!saw_format_version)
				{
					return false;
				}
			}
			else if (key == kSettingsCompleteKey)
			{
				saw_complete = value == "1";
			}
			else if (key == kActiveProviderIdKey)
			{
				saw_active_provider = !uam::strings::IsBlank(uam::DecodeLineValue(value));
			}
			else if (key == kExecutionRoutingKey)
			{
				ExecutionRoutingSettings routing;
				std::string error;
				if (!SettingsStore::ParseExecutionRoutingSettings(nlohmann::json::parse(uam::DecodeLineValue(value), nullptr, false), routing, error)) return false;
			}
			else if (key == kProviderAvailabilityKey)
			{
				std::vector<ProviderAvailabilityOverride> policy;
				if (!uam::provider_availability::Parse(nlohmann::json::parse(uam::DecodeLineValue(value), nullptr, false), policy)) return false;
			}
			else if (key == kExecutionHostsKey)
			{
				const nlohmann::json hosts = nlohmann::json::parse(uam::DecodeLineValue(value), nullptr, false);
				if (!hosts.is_array()) return false;
				for (const nlohmann::json& host : hosts)
				{
					const nlohmann::json* protocol = uam::nlohmann_json::FindField(host, "runnerProtocolVersion");
					if (protocol == nullptr) continue;
					const std::optional<int> version = uam::nlohmann_json::IntValueStrict(*protocol);
					if (!version || *version < 0) return false;
				}
				try
				{
					(void)uam::execution_hosts::Parse(hosts);
				}
				catch (const nlohmann::json::exception&)
				{
					return false;
				}
			}
		}
		return saw_setting && (!saw_format_version || (saw_active_provider && saw_complete));
	}

	void WriteRawSetting(std::ostringstream& lines, std::string_view key, std::string_view value)
	{
		lines << key << '=' << value << '\n';
	}

	template <typename Value> void WriteSettingValue(std::ostringstream& lines, std::string_view key, const Value& value)
	{
		lines << key << '=' << value << '\n';
	}

	void WriteEncodedSetting(std::ostringstream& lines, std::string_view key, std::string_view value)
	{
		WriteRawSetting(lines, key, uam::EncodeLineValue(value));
	}

	void WriteBoolSetting(std::ostringstream& lines, std::string_view key, bool value)
	{
		WriteRawSetting(lines, key, value ? "1" : "0");
	}

	bool TryNormalizeMemoryWorkerBinding(std::string_view chat_provider_id,
	                                     const MemoryWorkerBinding& binding,
	                                     std::string& normalized_chat_provider_id,
	                                     MemoryWorkerBinding& normalized_binding)
	{
		normalized_chat_provider_id = NormalizeStoredProviderId(chat_provider_id);
		normalized_binding.worker_provider_id = NormalizeStoredProviderId(binding.worker_provider_id);
		normalized_binding.worker_model_id = uam::strings::Trim(binding.worker_model_id);
		return !normalized_chat_provider_id.empty() && !normalized_binding.worker_provider_id.empty();
	}

	bool BoolFieldOr(const std::vector<std::string_view>& fields, std::size_t index, bool fallback)
	{
		return index < fields.size() ? uam::parse::BoolOr(fields[index], fallback) : fallback;
	}

	std::string EncodeMemoryWorkerBindings(const std::map<std::string, MemoryWorkerBinding>& bindings)
	{
		std::vector<std::string> encoded_entries;
		encoded_entries.reserve(bindings.size());
		for (const auto& entry : bindings)
		{
			std::string chat_provider_id;
			MemoryWorkerBinding binding;
			if (!TryNormalizeMemoryWorkerBinding(entry.first, entry.second, chat_provider_id, binding))
			{
				continue;
			}
			encoded_entries.push_back(uam::EncodeLineValueFields({
			    chat_provider_id,
			    binding.worker_provider_id,
			    binding.worker_model_id,
			}, kSettingsFieldDelimiterText));
		}
		return uam::strings::JoinNonEmpty(encoded_entries, kSettingsEntryDelimiterText);
	}

	void DecodeMemoryWorkerBindings(std::string_view value, std::map<std::string, MemoryWorkerBinding>& bindings)
	{
		bindings.clear();
		for (const std::string_view encoded_entry : uam::SplitLineValueFields(value, kSettingsEntryDelimiter))
		{
			const std::vector<std::string_view> fields = uam::SplitLineValueFields(encoded_entry, kSettingsFieldDelimiter);
			if (fields.size() < 2)
			{
				continue;
			}

			std::string chat_provider_id;
			MemoryWorkerBinding binding;
			binding.worker_provider_id = uam::DecodedLineFieldOr(fields, 1, "");
			binding.worker_model_id = uam::DecodedLineFieldOr(fields, 2, "");
			if (!TryNormalizeMemoryWorkerBinding(uam::DecodedLineFieldOr(fields, 0, ""), binding, chat_provider_id, binding))
			{
				continue;
			}

			bindings[chat_provider_id] = std::move(binding);
		}
	}

	std::string EncodeDismissedUpdateVersions(const std::map<std::string, std::string>& versions)
	{
		nlohmann::json encoded = nlohmann::json::object();
		for (const auto& [id, version] : versions)
		{
			const std::string safe_id = uam::strings::SafeLine(id, 128, true);
			const std::string safe_version = uam::strings::SafeLine(version, 128, true);
			if (!safe_id.empty() && !safe_version.empty())
			{
				encoded[safe_id] = safe_version;
			}
		}
		return encoded.dump();
	}

	void DecodeDismissedUpdateVersions(std::string_view value, std::map<std::string, std::string>& versions)
	{
		versions.clear();
		const nlohmann::json parsed = nlohmann::json::parse(value, nullptr, false);
		if (!parsed.is_object())
		{
			return;
		}
		for (auto it = parsed.begin(); it != parsed.end(); ++it)
		{
			if (!it.value().is_string())
			{
				continue;
			}
			const std::string safe_id = uam::strings::SafeLine(it.key(), 128, true);
			const std::string safe_version = uam::strings::SafeLine(it.value().get<std::string>(), 128, true);
			if (!safe_id.empty() && !safe_version.empty())
			{
				versions[safe_id] = safe_version;
			}
		}
	}

	void NormalizeMemoryWorkerBindings(std::map<std::string, MemoryWorkerBinding>& bindings)
	{
		std::map<std::string, MemoryWorkerBinding> normalized;
		for (const auto& entry : bindings)
		{
			std::string chat_provider_id;
			MemoryWorkerBinding binding;
			if (!TryNormalizeMemoryWorkerBinding(entry.first, entry.second, chat_provider_id, binding))
			{
				continue;
			}
			normalized[chat_provider_id] = std::move(binding);
		}
		bindings = std::move(normalized);
	}

	ProviderChatDefaults NormalizeProviderChatDefaults(ProviderChatDefaults defaults, std::string_view provider_id)
	{
		defaults.model_id = uam::strings::Trim(defaults.model_id);
		defaults.reviewer_model_id = uam::strings::Trim(defaults.reviewer_model_id);
		if (!uam::provider_chat_defaults::IsAllowedModelId(defaults.reviewer_model_id)) defaults.reviewer_model_id.clear();
		defaults.feature_preference = defaults.feature_preference == "provider" ? "provider" : "uam";
		defaults.approval_mode = uam::approval_modes::NormalizePersistedProviderDefaultApprovalMode(defaults.approval_mode);
		defaults.command_safety_tier = uam::command_safety::NormalizeTier(defaults.command_safety_tier);
		defaults.reasoning_effort = uam::provider_chat_defaults::NormalizeReasoningEffort(provider_id, defaults.reasoning_effort);
		defaults.service_tier = uam::codex::NormalizeServiceTier(defaults.service_tier);
		defaults.memory_level = uam::memory_levels::NormalizeSelection(defaults.memory_level, defaults.memory_enabled);
		defaults.memory_enabled = uam::memory_levels::IsEnabled(defaults.memory_level);
		return defaults;
	}

	bool TryNormalizeProviderChatDefaults(std::string_view provider_id,
	                                      const ProviderChatDefaults& defaults,
	                                      std::string& normalized_provider_id,
	                                      ProviderChatDefaults& normalized_defaults)
	{
		normalized_provider_id = NormalizeStoredProviderId(provider_id);
		if (normalized_provider_id.empty())
		{
			return false;
		}

		normalized_defaults = NormalizeProviderChatDefaults(defaults, normalized_provider_id);
		return true;
	}

	void NormalizeProviderChatDefaultsByProvider(std::map<std::string, ProviderChatDefaults>& defaults_by_provider)
	{
		std::map<std::string, ProviderChatDefaults> normalized;
		for (const auto& entry : defaults_by_provider)
		{
			std::string provider_id;
			ProviderChatDefaults defaults;
			if (!TryNormalizeProviderChatDefaults(entry.first, entry.second, provider_id, defaults))
			{
				continue;
			}
			normalized[provider_id] = std::move(defaults);
		}
		defaults_by_provider = std::move(normalized);
	}

	std::string EncodeProviderChatDefaults(const std::map<std::string, ProviderChatDefaults>& defaults_by_provider)
	{
		std::vector<std::string> encoded_entries;
		encoded_entries.reserve(defaults_by_provider.size());
		for (const auto& entry : defaults_by_provider)
		{
			std::string provider_id;
			ProviderChatDefaults defaults;
			if (!TryNormalizeProviderChatDefaults(entry.first, entry.second, provider_id, defaults))
			{
				continue;
			}
			encoded_entries.push_back(uam::EncodeLineValueFields({
			    provider_id,
			    defaults.model_id,
			    defaults.approval_mode,
			    defaults.command_safety_tier,
			    defaults.memory_enabled ? "1" : "0",
			    defaults.reasoning_effort,
			    defaults.service_tier,
			    defaults.memory_level,
			    defaults.small_model_mode ? "1" : "0",
			    defaults.reviewer_model_id,
			    defaults.feature_preference,
			    nlohmann::json(defaults.hidden_model_ids).dump(),
			    nlohmann::json(defaults.hidden_provider_ids).dump(),
			}, kSettingsFieldDelimiterText));
		}
		return uam::strings::JoinNonEmpty(encoded_entries, kSettingsEntryDelimiterText);
	}

	void DecodeProviderChatDefaults(std::string_view value, std::map<std::string, ProviderChatDefaults>& defaults_by_provider)
	{
		defaults_by_provider.clear();
		for (const std::string_view encoded_entry : uam::SplitLineValueFields(value, kSettingsEntryDelimiter))
		{
			const std::vector<std::string_view> fields = uam::SplitLineValueFields(encoded_entry, kSettingsFieldDelimiter);
			if (fields.empty())
			{
				continue;
			}

			ProviderChatDefaults defaults;
			defaults.model_id = uam::DecodedLineFieldOr(fields, 1, "");
			defaults.approval_mode = uam::DecodedLineFieldOr(fields, 2, uam::approval_modes::kDefaultApprovalMode);
			const std::string legacy_or_tier = uam::DecodedLineFieldOr(fields, 3, "off");
			defaults.command_safety_tier = legacy_or_tier == "1" ? "yolo" : legacy_or_tier == "0" ? "aiReview" : legacy_or_tier;
			defaults.memory_enabled = BoolFieldOr(fields, 4, true);
			defaults.reasoning_effort = uam::DecodedLineFieldOr(fields, 5, "");
			defaults.service_tier = uam::DecodedLineFieldOr(fields, 6, "");
			defaults.memory_level = uam::memory_levels::NormalizeSelection(uam::DecodedLineFieldOr(fields, 7, ""), defaults.memory_enabled);
			defaults.small_model_mode = BoolFieldOr(fields, 8, false);
			defaults.reviewer_model_id = uam::DecodedLineFieldOr(fields, 9, "");
			defaults.feature_preference = uam::DecodedLineFieldOr(fields, 10, "uam");
			const auto hidden_models = nlohmann::json::parse(uam::DecodedLineFieldOr(fields, 11, "[]"), nullptr, false);
			const auto hidden_providers = nlohmann::json::parse(uam::DecodedLineFieldOr(fields, 12, "[]"), nullptr, false);
			if (hidden_models.is_array()) for (const auto& id : hidden_models) if (id.is_string()) defaults.hidden_model_ids.push_back(id.get<std::string>());
			if (hidden_providers.is_array()) for (const auto& id : hidden_providers) if (id.is_string()) defaults.hidden_provider_ids.push_back(id.get<std::string>());

			std::string provider_id;
			if (!TryNormalizeProviderChatDefaults(uam::DecodedLineFieldOr(fields, 0, ""), defaults, provider_id, defaults))
			{
				continue;
			}

			defaults_by_provider[provider_id] = std::move(defaults);
		}
	}

	std::string EncodeEditorFileAssociations(const std::vector<EditorFileAssociation>& associations)
	{
		nlohmann::json value = nlohmann::json::array();
		for (const EditorFileAssociation& association : associations)
		{
			if (association.id.empty() || association.name.empty() || association.editor_preset_id.empty() || association.extensions.empty())
			{
				continue;
			}
			value.push_back({
			    {"id", association.id},
			    {"name", association.name},
			    {"extensions", association.extensions},
			    {"editorPresetId", association.editor_preset_id},
			});
		}
		return value.dump();
	}

	void DecodeEditorFileAssociations(const std::string& value, std::vector<EditorFileAssociation>& associations)
	{
		associations.clear();
		try
		{
			const nlohmann::json parsed = nlohmann::json::parse(value);
			if (!parsed.is_array())
			{
				return;
			}

			associations.reserve(parsed.size());
			for (const nlohmann::json& item : parsed)
			{
				if (!item.is_object())
				{
					continue;
				}

				EditorFileAssociation association;
				association.id = uam::nlohmann_json::TrimmedStringValue(item, {"id"});
				association.name = uam::nlohmann_json::TrimmedStringValue(item, {"name"});
				association.editor_preset_id = uam::nlohmann_json::TrimmedStringValue(item, {"editorPresetId"});
				association.extensions = uam::nlohmann_json::StringArrayField(item, "extensions");
				std::optional<EditorFileAssociation> normalized_association = uam::editor_file_associations::NormalizeEditorFileAssociation(std::move(association));
				if (!normalized_association)
				{
					continue;
				}
				associations.push_back(std::move(*normalized_association));
			}
		}
		catch (const nlohmann::json::exception&)
		{
			associations.clear();
		}
	}

	std::string EncodeFavoriteUamAgentIds(const std::vector<std::string>& ids)
	{
		return nlohmann::json(ids).dump();
	}

	void DecodeFavoriteUamAgentIds(std::string_view value, std::vector<std::string>& ids)
	{
		ids.clear();
		const nlohmann::json parsed = nlohmann::json::parse(value, nullptr, false);
		if (!parsed.is_array()) return;
		for (const nlohmann::json& item : parsed)
		{
			if (item.is_string()) ids.push_back(item.get_ref<const std::string&>());
		}
	}

	std::string NormalizeProviderId(std::string_view value)
	{
		return uam::provider_ids::NormalizeCliProviderAlias(value);
	}

	/// <summary>A single provider choice must name an included provider at runtime. A saved choice of an excluded provider
	/// is remembered (see AppSettings::excluded_provider_selections) and the fallback is used instead.</summary>
	std::string SelectIncludedProvider(AppSettings& settings, std::string_view key, std::string_view value, std::string_view fallback)
	{
		const std::string stored = NormalizeStoredProviderId(value);
		if (uam::provider_ids::IsRetainedExcludedProviderId(stored))
		{
			settings.excluded_provider_selections[std::string(key)] = {stored, std::string(fallback)};
			return std::string(fallback);
		}
		return uam::strings::NonEmptyOrFallback(NormalizeProviderId(value), fallback);
	}

	/// <summary>The value to save for a provider choice: the remembered excluded provider while its fallback is still selected.</summary>
	// ponytail: re-selecting the fallback by hand also restores the excluded choice; track an explicit edit if that matters.
	std::string SavedProviderSelection(const AppSettings& settings, std::string_view key, const std::string& value)
	{
		const auto found = settings.excluded_provider_selections.find(std::string(key));
		return found != settings.excluded_provider_selections.end() && found->second.second == value ? found->second.first : value;
	}

	void EnsureMemoryWorkerBinding(AppSettings& settings, std::string_view provider_id)
	{
		const std::string provider_key(provider_id);
		if (!settings.memory_worker_bindings.contains(provider_key))
		{
			settings.memory_worker_bindings[provider_key] = MemoryWorkerBinding{NormalizeProviderId(provider_key), ""};
		}
	}

	void EnsureProviderChatDefaults(AppSettings& settings, std::string_view provider_id)
	{
		const std::string provider_key(provider_id);
		if (!settings.provider_chat_defaults.contains(provider_key))
		{
			settings.provider_chat_defaults[provider_key] = ProviderChatDefaults{"", uam::approval_modes::kDefaultApprovalMode, "off", true, "", "", uam::memory_levels::kDefault};
			return;
		}

		settings.provider_chat_defaults[provider_key] = NormalizeProviderChatDefaults(settings.provider_chat_defaults[provider_key], provider_key);
	}

	/// <param name="removed_mcp_servers">Load only: receives the reason for each invalid MCP entry it drops.</param>
	void ClampSettings(AppSettings& settings, std::vector<std::string>* removed_mcp_servers = nullptr)
	{
		settings.voice_input_mode = uam::voice_input::NormalizeMode(settings.voice_input_mode);
		settings.voice_input_server_base_url = uam::strings::Trim(settings.voice_input_server_base_url);
		settings.voice_input_server_endpoint = uam::strings::Trim(settings.voice_input_server_endpoint);
		settings.voice_input_server_model = uam::strings::Trim(settings.voice_input_server_model);
		settings.voice_input_api_key_env = uam::strings::Trim(settings.voice_input_api_key_env);

		settings.active_provider_id = SelectIncludedProvider(settings, kActiveProviderIdKey, settings.active_provider_id, provider_build_config::FirstEnabledProviderId());
		settings.default_new_chat_provider_id = SelectIncludedProvider(settings, kDefaultNewChatProviderIdKey, settings.default_new_chat_provider_id, settings.active_provider_id);
		uam::settings::ClampRuntimeTimeoutSettings(settings);
		settings.git_default_base_branch = uam::strings::Trim(settings.git_default_base_branch);
		settings.worktree_retention_days = uam::settings::CleanupRetentionDays(settings.worktree_retention_days);
		settings.ui_theme = uam::settings::NormalizeThemeId(settings.ui_theme);
		uam::settings::ClampWindowSettings(settings);
		uam::settings::ClampMemorySettings(settings);
		settings.memory_level_default = uam::memory_levels::Normalize(settings.memory_level_default, settings.memory_enabled_default);
		settings.memory_enabled_default = uam::memory_levels::IsEnabled(settings.memory_level_default);
		uam::settings::ClampGoalSettings(settings);
		uam::settings::ClampAcpOutputSettings(settings);
		settings.default_editor_preset_id = uam::editor_file_associations::NormalizeEditorPresetId(settings.default_editor_preset_id);
		uam::editor_file_associations::NormalizeEditorFileAssociations(settings.editor_file_associations);
		uam::execution_hosts::Normalize(settings.execution_hosts);
		uam::compute_pools::Normalize(settings.compute_pools);
		uam::host_admission_config::Normalize(settings.host_admission);
		std::erase_if(settings.host_scoped_settings, [&](const std::pair<const std::string, HostScopedSettings>& entry) { const ExecutionHost* host = uam::execution_hosts::Find(settings.execution_hosts, entry.first); return host == nullptr || host->transport != "ssh"; });
		// Per entry, after hosts: one bad server must not clear the rest, and each path is checked on its own computer.
		uam::mcp_server_config::NormalizeEach(settings.mcp_servers, &settings.execution_hosts, {}, removed_mcp_servers);
		for (auto& [host_id, scoped] : settings.host_scoped_settings)
			if (scoped.mcp_servers) uam::mcp_server_config::NormalizeEach(*scoped.mcp_servers, &settings.execution_hosts, host_id, removed_mcp_servers);
		uam::provider_availability::Normalize(settings.provider_availability);
		std::string routing_error;
		ExecutionRoutingSettings validated_routing;
		if (SettingsStore::ParseExecutionRoutingSettings(SettingsStore::SerializeExecutionRoutingSettings(settings.execution_routing), validated_routing, routing_error)) settings.execution_routing = std::move(validated_routing);
		else settings.execution_routing = {};
		uam::settings::NormalizeUamAgentPreferences(settings);
		std::vector<ComputerUseApplicationRule> allowed;
		for (const ComputerUseApplicationRule& rule : settings.computer_use_allowed_applications)
		{
			const std::string kind = uam::strings::ToLowerAscii(uam::strings::Trim(rule.identity_kind));
			std::string identity = uam::strings::Trim(rule.identity);
			// Rules saved with a leading "pid:<number>|" named one run of the application; keep only the application.
			if (const std::size_t separator = identity.find('|'); identity.starts_with("pid:") && separator != std::string::npos && separator > 4 && identity.find_first_not_of("0123456789", 4) == separator)
				identity.erase(0, separator + 1);
			const ComputerUseApplicationRule normalized{kind, identity};
			if ((kind == "bundleid" || kind == "executablepath") && !identity.empty() && std::ranges::find(allowed, normalized) == allowed.end())
				allowed.push_back(normalized);
		}
		settings.computer_use_allowed_applications = std::move(allowed);
		uam::editor_file_associations::AppendMissingDefaultEditorGroups(settings);
		NormalizeMemoryWorkerBindings(settings.memory_worker_bindings);
		settings.permission_reviewer_provider_id = SelectIncludedProvider(settings, kPermissionReviewerProviderIdKey, settings.permission_reviewer_provider_id, "");
		settings.permission_reviewer_model_id = uam::strings::Trim(settings.permission_reviewer_model_id);
		NormalizeProviderChatDefaultsByProvider(settings.provider_chat_defaults);

		for (const char* provider_id : uam::provider_ids::kAllCliProviderIds)
		{
			EnsureMemoryWorkerBinding(settings, provider_id);
			EnsureProviderChatDefaults(settings, provider_id);
		}
		if (!settings.remember_last_chat)
		{
			settings.last_selected_chat_id.clear();
		}
		else
		{
			settings.last_selected_chat_id = uam::strings::Trim(settings.last_selected_chat_id);
		}
	}

} // namespace

bool SettingsStore::Save(const std::filesystem::path& settings_file, const AppSettings& settings)
{
	return Save(settings_file, settings, nullptr);
}

bool SettingsStore::Save(const std::filesystem::path& settings_file, const AppSettings& settings,
    SettingsMemoryWriteReceipt* memory_receipt,
    const std::function<bool(uam::io::AtomicWriteStage)>& stage_gate)
{
	return SaveInternal(settings_file, settings, memory_receipt, nullptr, stage_gate);
}

bool SettingsStore::SaveObserved(const std::filesystem::path& settings_file, const AppSettings& settings,
    SettingsWriteObservation& observation,
    const std::function<bool(uam::io::AtomicWriteStage)>& stage_gate)
{
	observation = SettingsWriteObservation{};
	return SaveInternal(settings_file, settings, nullptr, &observation, stage_gate);
}

bool SettingsStore::SaveInternal(const std::filesystem::path& settings_file, const AppSettings& settings,
    SettingsMemoryWriteReceipt* memory_receipt, SettingsWriteObservation* observation,
    const std::function<bool(uam::io::AtomicWriteStage)>& stage_gate)
{
	if (memory_receipt != nullptr) *memory_receipt = SettingsMemoryWriteReceipt{};
	const auto save_settings = [&]() -> bool
	{
		uam::paths::CreateDirectoriesNoThrow(settings_file.parent_path());

		AppSettings normalized = settings;
		ClampSettings(normalized);

		std::ostringstream lines;
		WriteRawSetting(lines, kSettingsFormatVersionKey, "1");
		WriteEncodedSetting(lines, kActiveProviderIdKey, SavedProviderSelection(normalized, kActiveProviderIdKey, normalized.active_provider_id));
		WriteEncodedSetting(lines, kProviderExtraFlagsKey, normalized.provider_extra_flags);
		WriteSettingValue(lines, kCliIdleTimeoutSecondsKey, normalized.cli_idle_timeout_seconds);
		WriteSettingValue(lines, kActiveTurnInactivityTimeoutSecondsKey, normalized.active_turn_inactivity_timeout_seconds);
		WriteSettingValue(lines, kToolCallTimeoutSecondsKey, normalized.tool_call_timeout_seconds);
		WriteSettingValue(lines, kStreamLoopRepeatLimitKey, normalized.stream_loop_repeat_limit);
		WriteSettingValue(lines, kAcpSetupInactivityTimeoutSecondsKey, normalized.acp_setup_inactivity_timeout_seconds);
		WriteEncodedSetting(lines, kUiThemeKey, normalized.ui_theme);
		WriteBoolSetting(lines, kShowProviderIconsInSidebarKey, normalized.show_provider_icons_in_sidebar);
		WriteBoolSetting(lines, kShowWorktreePathInSidebarKey, normalized.show_worktree_path_in_sidebar);
		WriteEncodedSetting(lines, kSidebarPinnedChatOrderKey, EncodeFavoriteUamAgentIds(normalized.sidebar_pinned_chat_order));
		WriteEncodedSetting(lines, kSidebarActiveChatOrderKey, EncodeFavoriteUamAgentIds(normalized.sidebar_active_chat_order));
		WriteBoolSetting(lines, kSteerActiveTurnOnSendKey, normalized.steer_active_turn_on_send);
		WriteBoolSetting(lines, kGitEnabledKey, normalized.git_enabled);
		WriteBoolSetting(lines, kGitAutoWorktreeKey, normalized.git_auto_worktree);
		WriteBoolSetting(lines, kGitSnapshotSvnKey, normalized.git_snapshot_svn);
		WriteBoolSetting(lines, kGitSnapshotPlainFoldersKey, normalized.git_snapshot_plain_folders);
		WriteBoolSetting(lines, kGitRollbackUndoCommitsKey, normalized.git_rollback_undo_commits);
		WriteBoolSetting(lines, kGitPullBeforeChatKey, normalized.git_pull_before_chat);
		WriteRawSetting(lines, kGitPortMethodKey, normalized.git_port_method == GitPortMethod::Merge ? "merge" : normalized.git_port_method == GitPortMethod::Squash ? "squash" : "patch");
		WriteEncodedSetting(lines, kGitDefaultBaseBranchKey, normalized.git_default_base_branch);
		WriteBoolSetting(lines, kWorktreeCleanupEnabledKey, normalized.worktree_cleanup_enabled);
		WriteSettingValue(lines, kWorktreeRetentionDaysKey, normalized.worktree_retention_days);
		WriteBoolSetting(lines, kSvnEnabledKey, normalized.svn_enabled);
		WriteBoolSetting(lines, kSvnUpdateBeforeChatKey, normalized.svn_update_before_chat);
		if (!normalized.svn_repository_layouts.empty()) WriteEncodedSetting(lines, kSvnRepositoryLayoutsKey, uam::svn_layout::ToJson(normalized.svn_repository_layouts).dump());
		if (!normalized.svn_git_mirror_workspaces.empty()) WriteEncodedSetting(lines, kSvnGitMirrorWorkspacesKey, uam::svn_git_mirror::ToJson(normalized.svn_git_mirror_workspaces).dump());
		if (!normalized.vcs_workspace_choices.empty()) WriteEncodedSetting(lines, kVcsWorkspaceChoicesKey, uam::vcs_choice::ToJson(normalized.vcs_workspace_choices).dump());
		WriteBoolSetting(lines, kConfirmDeleteChatKey, normalized.confirm_delete_chat);
		WriteBoolSetting(lines, kConfirmDeleteFolderKey, normalized.confirm_delete_folder);
		WriteBoolSetting(lines, kRememberLastChatKey, normalized.remember_last_chat);
		WriteEncodedSetting(lines, kLastSelectedChatIdKey, normalized.last_selected_chat_id);
		WriteSettingValue(lines, kUiScaleMultiplierKey, normalized.ui_scale_multiplier);
		WriteSettingValue(lines, kSidebarWidthKey, normalized.sidebar_width);
		WriteSettingValue(lines, kWindowWidthKey, normalized.window_width);
		WriteSettingValue(lines, kWindowHeightKey, normalized.window_height);
		WriteBoolSetting(lines, kWindowMaximizedKey, normalized.window_maximized);
		WriteEncodedSetting(lines, kVoiceInputModeKey, normalized.voice_input_mode);
		WriteEncodedSetting(lines, kVoiceInputServerBaseUrlKey, normalized.voice_input_server_base_url);
		WriteEncodedSetting(lines, kVoiceInputServerEndpointKey, normalized.voice_input_server_endpoint);
		WriteEncodedSetting(lines, kVoiceInputServerModelKey, normalized.voice_input_server_model);
		WriteEncodedSetting(lines, kVoiceInputApiKeyEnvKey, normalized.voice_input_api_key_env);
		WriteBoolSetting(lines, kMemoryEnabledDefaultKey, normalized.memory_enabled_default);
		WriteEncodedSetting(lines, kMemoryLevelDefaultKey, normalized.memory_level_default);
		WriteSettingValue(lines, kMemoryIdleDelaySecondsKey, normalized.memory_idle_delay_seconds);
		WriteSettingValue(lines, kMemoryRecallBudgetBytesKey, normalized.memory_recall_budget_bytes);
		WriteSettingValue(lines, kGoalMaxLoopIterationsKey, normalized.goal_max_loop_iterations);
		WriteSettingValue(lines, kGoalTokenBudgetKey, normalized.goal_token_budget);
		WriteSettingValue(lines, kAcpTurnOutputLimitMiBKey, normalized.acp_turn_output_limit_mib);
		WriteBoolSetting(lines, kGettingStartedPendingKey, normalized.getting_started_pending);
		WriteBoolSetting(lines, kUpdateChecksEnabledKey, normalized.update_checks_enabled);
		WriteBoolSetting(lines, "automatic_provider_updates", normalized.automatic_provider_updates);
		WriteEncodedSetting(lines, kUpdateLastCheckedAtKey, normalized.update_last_checked_at);
		WriteEncodedSetting(lines, kDismissedUpdateVersionsKey, EncodeDismissedUpdateVersions(normalized.dismissed_update_versions));
		WriteRawSetting(lines, kMemoryWorkerBindingsKey, EncodeMemoryWorkerBindings(normalized.memory_worker_bindings));
		WriteEncodedSetting(lines, kPermissionReviewerProviderIdKey, SavedProviderSelection(normalized, kPermissionReviewerProviderIdKey, normalized.permission_reviewer_provider_id));
		WriteEncodedSetting(lines, kPermissionReviewerModelIdKey, normalized.permission_reviewer_model_id);
		WriteEncodedSetting(lines, kPermissionCommandRulesKey, uam::permission_command_rules::Serialize(uam::command_rules::Normalize(normalized.permission_command_rules)).dump());
		WriteBoolSetting(lines, kPermissionAiReviewEnabledKey, normalized.permission_ai_review_enabled);
		WriteBoolSetting(lines, kPermissionAiReviewOutsideReadsKey, normalized.permission_ai_review_outside_reads);
		// Hidden advanced override: written only once someone sets it, so ordinary files never show it.
		if (normalized.permission_remote_commits_without_approval) WriteBoolSetting(lines, kPermissionRemoteCommitsWithoutApprovalKey, true);
		WriteEncodedSetting(lines, kDefaultNewChatProviderIdKey, SavedProviderSelection(normalized, kDefaultNewChatProviderIdKey, normalized.default_new_chat_provider_id));
		WriteRawSetting(lines, kProviderChatDefaultsKey, EncodeProviderChatDefaults(normalized.provider_chat_defaults));
		nlohmann::json host_settings = nlohmann::json::object();
		for (const std::pair<const std::string, HostScopedSettings>& entry : normalized.host_scoped_settings)
		{
			const ExecutionHost* host = uam::execution_hosts::Find(normalized.execution_hosts, entry.first);
			if (host == nullptr || host->transport != "ssh") continue;
			nlohmann::json scoped = {{"defaults", EncodeProviderChatDefaults(entry.second.provider_chat_defaults)}};
			if (entry.second.default_new_chat_provider_id) scoped["defaultProviderId"] = *entry.second.default_new_chat_provider_id;
			else if (const std::string remembered = SavedProviderSelection(normalized, "host:" + entry.first, ""); !remembered.empty()) scoped["defaultProviderId"] = remembered;
			if (entry.second.mcp_servers) scoped["servers"] = uam::mcp_server_config::Serialize(*entry.second.mcp_servers);
			host_settings[entry.first] = std::move(scoped);
		}
		WriteEncodedSetting(lines, "host_scoped_settings", host_settings.dump());
		WriteEncodedSetting(lines, kMarkdownStoreDirectoryKey, normalized.markdown_store_directory);
		WriteEncodedSetting(lines, kFileExplorerApplicationKey, normalized.file_explorer_application);
		WriteEncodedSetting(lines, kWindowsPowerShellKey, normalized.windows_powershell);
		WriteEncodedSetting(lines, kDefaultEditorPresetIdKey, normalized.default_editor_preset_id);
		WriteSettingValue(lines, kEditorDefaultGroupsVersionKey, normalized.editor_default_groups_version);
		WriteRawSetting(lines, kEditorFileAssociationsKey, EncodeEditorFileAssociations(normalized.editor_file_associations));
		WriteEncodedSetting(lines, "central_provider_configuration", uam::central_configuration::Serialize(settings.central_provider_configuration).dump());
		WriteEncodedSetting(lines, kMcpServersKey, uam::mcp_server_config::Serialize(normalized.mcp_servers).dump());
		WriteEncodedSetting(lines, kExecutionHostsKey, uam::execution_hosts::Serialize(normalized.execution_hosts).dump());
		WriteEncodedSetting(lines, kComputePoolsKey, uam::compute_pools::Serialize(normalized.compute_pools).dump());
		WriteEncodedSetting(lines, kHostAdmissionKey, uam::host_admission_config::Serialize(normalized.host_admission).dump());
		WriteEncodedSetting(lines, kProviderAvailabilityKey, uam::provider_availability::Serialize(normalized.provider_availability).dump());
		WriteEncodedSetting(lines, kExecutionRoutingKey, SettingsStore::SerializeExecutionRoutingSettings(normalized.execution_routing).dump());
		WriteEncodedSetting(lines, kFavoriteUamAgentIdsKey, EncodeFavoriteUamAgentIds(normalized.favorite_uam_agent_ids));
		WriteEncodedSetting(lines, kNativeImportExcludedTitlePrefixesKey, EncodeFavoriteUamAgentIds(normalized.native_import_excluded_title_prefixes));
		WriteEncodedSetting(lines, kNativeImportExcludedDirectoriesKey, EncodeFavoriteUamAgentIds(normalized.native_import_excluded_directories));
		WriteSettingValue(lines, kNativeImportStartupAgeLimitDaysKey, normalized.native_import_startup_max_age_days);
		WriteEncodedSetting(lines, kUamAgentCycleShortcutKey, normalized.uam_agent_cycle_shortcut);
		WriteBoolSetting(lines, kComputerUseGloballyEnabledKey, normalized.computer_use_globally_enabled);
		WriteBoolSetting(lines, kComputerUseAllowlistEnabledKey, normalized.computer_use_allowlist_enabled);
		nlohmann::json allowed = nlohmann::json::array();
		for (const auto& rule : normalized.computer_use_allowed_applications)
			allowed.push_back({{"identityKind", rule.identity_kind}, {"identity", rule.identity}});
		WriteEncodedSetting(lines, kComputerUseAllowedApplicationsKey, allowed.dump());
		WriteRawSetting(lines, kSettingsCompleteKey, "1");
		if (memory_receipt == nullptr)
		{
			if (observation == nullptr)
				return uam::io::WriteTextFileWithBackup(settings_file, lines.str());
			// Same detailed backup/sync operation as WriteTextFileWithBackup. Observe
			// only after a supplied gate permits the stage, including BeforeReplace.
			const auto observe_stage = [&](uam::io::AtomicWriteStage stage)
			{
				if (stage_gate && !stage_gate(stage)) return false;
				if (stage == uam::io::AtomicWriteStage::BeforeReplace)
					observation->before_replace_permitted = true;
				return true;
			};
			const uam::io::AtomicWriteResult result = uam::io::AtomicWriteFileDetailed(
			    settings_file, lines.str(), observe_stage, true);
			observation->atomic_write_returned = true;
			observation->write_success = result.success;
			observation->primary_committed = result.primary_committed;
			observation->backup_degraded = result.backup_degraded;
			observation->outcome = result.success && result.primary_committed
			    ? SettingsMemoryWriteOutcome::Committed
			    : observation->before_replace_permitted
			    ? SettingsMemoryWriteOutcome::UnknownAfterReplacePermission
			    : SettingsMemoryWriteOutcome::RejectedBeforeReplace;
			return result.success;
		}

		const std::string content = lines.str();
		memory_receipt->canonical = SettingsMemoryCanonicalValues{
		    normalized.memory_enabled_default,
		    normalized.memory_level_default,
		    normalized.memory_idle_delay_seconds,
		    normalized.memory_recall_budget_bytes,
		    normalized.goal_max_loop_iterations,
		    normalized.goal_token_budget,
		    normalized.acp_setup_inactivity_timeout_seconds,
		    normalized.acp_turn_output_limit_mib,
		    normalized.memory_worker_bindings,
		    normalized.permission_reviewer_provider_id,
		    normalized.permission_reviewer_model_id,
		    normalized.active_turn_inactivity_timeout_seconds,
		    normalized.stream_loop_repeat_limit,
		    normalized.tool_call_timeout_seconds};
		memory_receipt->canonical_values_ready = true;
		const auto observe_stage = [&](uam::io::AtomicWriteStage stage)
		{
			// Reaching the hook is not permission: a rejecting or throwing gate comes first.
			if (stage_gate && !stage_gate(stage)) return false;
			if (stage == uam::io::AtomicWriteStage::BeforeReplace)
			{
				memory_receipt->before_replace_permitted = true;
			}
			return true;
		};
		const uam::io::AtomicWriteResult result = uam::io::AtomicWriteFileDetailed(
		    settings_file, content, observe_stage, true);
		memory_receipt->atomic_write_returned = true;
		memory_receipt->write_success = result.success;
		memory_receipt->primary_committed = result.primary_committed;
		memory_receipt->backup_degraded = result.backup_degraded;
		memory_receipt->outcome = result.success && result.primary_committed
		    ? SettingsMemoryWriteOutcome::Committed
		    : memory_receipt->before_replace_permitted
		    ? SettingsMemoryWriteOutcome::UnknownAfterReplacePermission
		    : SettingsMemoryWriteOutcome::RejectedBeforeReplace;
		return result.success;
	};
	if (observation != nullptr)
	{
		try
		{
			return save_settings();
		}
		catch (...)
		{
			observation->exception_observed = true;
			observation->outcome = observation->before_replace_permitted
			    ? SettingsMemoryWriteOutcome::UnknownAfterReplacePermission
			    : SettingsMemoryWriteOutcome::RejectedBeforeReplace;
			throw;
		}
	}
	// Preserve legacy bool callers, including exception propagation and generic I/O behavior.
	if (memory_receipt == nullptr) return save_settings();
	try
	{
		return save_settings();
	}
	catch (...)
	{
		memory_receipt->exception_observed = true;
		if (memory_receipt->outcome != SettingsMemoryWriteOutcome::Committed)
		{
			memory_receipt->outcome = memory_receipt->before_replace_permitted
			    ? SettingsMemoryWriteOutcome::UnknownAfterReplacePermission
			    : SettingsMemoryWriteOutcome::RejectedBeforeReplace;
		}
		return false;
	}
}

SettingsLoadResult SettingsStore::Load(const std::filesystem::path& settings_file, AppSettings& settings)
{
	return LoadInternal(settings_file, settings, true);
}

SettingsLoadResult SettingsStore::LoadPrimary(const std::filesystem::path& settings_file, AppSettings& settings)
{
	return LoadInternal(settings_file, settings, false);
}

SettingsLoadResult SettingsStore::LoadInternal(const std::filesystem::path& settings_file,
    AppSettings& settings, bool allow_backup)
{
	SettingsLoadResult result;
	bool legacy_yolo = false;
	std::string legacy_extra_flags;
	std::string text;
	const bool primary_exists = uam::paths::PathExistsNoThrow(settings_file);
	const bool primary_valid = uam::io::TryReadTextFile(settings_file, text) && IsValidSettingsText(text);
	if (!primary_valid)
	{
		if (!allow_backup)
		{
			result.unrecovered_error = primary_exists;
			result.warning = primary_exists ? "The settings file is invalid or unreadable, and no backup was loaded."
			                                : "The settings file is missing, and no backup was loaded.";
			return result;
		}
		const std::filesystem::path backup = uam::io::MakeBackupPath(settings_file);
		const bool backup_exists = uam::paths::PathExistsNoThrow(backup);
		std::string backup_text;
		if (uam::io::TryReadTextFile(backup, backup_text) && IsValidSettingsText(backup_text))
		{
			text = std::move(backup_text);
			result.recovered_from_backup = true;
			result.warning = "Recovered settings from the validated backup because the primary settings file was missing or invalid.";
		}
		else
		{
			// A first run starts with the safe default rules and the getting started guide; unreadable files are not
			// overwritten here.
			if (!primary_exists && !backup_exists)
			{
				settings.permission_command_rules = uam::command_rules::DefaultRules();
				settings.getting_started_pending = true;
			}
			ClampSettings(settings);
			result.unrecovered_error = primary_exists || backup_exists;
			if (result.unrecovered_error)
			{
				result.warning = "The settings file and its backup are both invalid, so UAM left them unchanged.";
			}
			return result;
		}
	}
	result.loaded = true;
	settings.excluded_provider_selections.clear(); // Only this file's choices may be remembered.
	bool saw_permission_command_rules = false;

	std::istringstream lines(text);
	std::string line;
	while (std::getline(lines, line))
	{
		const auto equals_at = line.find('=');
		if (equals_at == std::string::npos)
		{
			continue;
		}

		const std::string_view key(line.data(), equals_at);
		const std::string_view value(line.data() + equals_at + 1, line.size() - equals_at - 1);
		const std::string decoded_value = uam::DecodeLineValue(value);

		if (key == kActiveProviderIdKey)
		{
			settings.active_provider_id = decoded_value;
		}
		else if (key == kProviderYoloModeKey)
		{
			legacy_yolo = uam::parse::BoolOr(value, legacy_yolo);
		}
		else if (key == kProviderExtraFlagsKey)
		{
			settings.provider_extra_flags = decoded_value;
		}
		else if (key == kLegacyGeminiYoloModeKey)
		{
			legacy_yolo = uam::parse::BoolOr(value, legacy_yolo);
		}
		else if (key == kLegacyGeminiExtraFlagsKey)
		{
			legacy_extra_flags = decoded_value;
		}
		else if (key == kCliIdleTimeoutSecondsKey)
		{
			settings.cli_idle_timeout_seconds = uam::parse::IntOr(value, settings.cli_idle_timeout_seconds);
		}
		else if (key == kStreamLoopRepeatLimitKey)
		{
			settings.stream_loop_repeat_limit = uam::parse::IntOr(value, settings.stream_loop_repeat_limit);
		}
		else if (key == kToolCallTimeoutSecondsKey)
		{
			settings.tool_call_timeout_seconds = uam::parse::IntOr(value, settings.tool_call_timeout_seconds);
		}
		else if (key == kActiveTurnInactivityTimeoutSecondsKey)
		{
			settings.active_turn_inactivity_timeout_seconds = uam::parse::IntOr(value, settings.active_turn_inactivity_timeout_seconds);
		}
		else if (key == kAcpSetupInactivityTimeoutSecondsKey)
		{
			settings.acp_setup_inactivity_timeout_seconds = uam::parse::IntOr(value, settings.acp_setup_inactivity_timeout_seconds);
		}
		else if (key == kUiThemeKey)
		{
			settings.ui_theme = uam::settings::NormalizeThemeId(decoded_value);
		}
		else if (key == kShowProviderIconsInSidebarKey)
		{
			settings.show_provider_icons_in_sidebar = uam::parse::BoolOr(value, settings.show_provider_icons_in_sidebar);
		}
		else if (key == kShowWorktreePathInSidebarKey)
		{
			settings.show_worktree_path_in_sidebar = uam::parse::BoolOr(value, settings.show_worktree_path_in_sidebar);
		}
		else if (key == kSteerActiveTurnOnSendKey)
		{
			settings.steer_active_turn_on_send = uam::parse::BoolOr(value, settings.steer_active_turn_on_send);
		}
		else if (key == kGitEnabledKey)
		{
			settings.git_enabled = uam::parse::BoolOr(value, settings.git_enabled);
		}
		else if (key == kGitAutoWorktreeKey)
		{
			settings.git_auto_worktree = uam::parse::BoolOr(value, settings.git_auto_worktree);
		}
		else if (key == kGitSnapshotSvnKey)
		{
			settings.git_snapshot_svn = uam::parse::BoolOr(value, settings.git_snapshot_svn);
		}
		else if (key == kGitSnapshotPlainFoldersKey)
		{
			settings.git_snapshot_plain_folders = uam::parse::BoolOr(value, settings.git_snapshot_plain_folders);
		}
		else if (key == kGitRollbackUndoCommitsKey)
		{
			settings.git_rollback_undo_commits = uam::parse::BoolOr(value, settings.git_rollback_undo_commits);
		}
		else if (key == kGitPortMethodKey)
		{
			settings.git_port_method = value == "merge" ? GitPortMethod::Merge : value == "squash" ? GitPortMethod::Squash : GitPortMethod::Patch;
		}
		else if (key == kGitPullBeforeChatKey)
		{
			settings.git_pull_before_chat = uam::parse::BoolOr(value, settings.git_pull_before_chat);
		}
		else if (key == kGitDefaultBaseBranchKey)
		{
			settings.git_default_base_branch = uam::DecodeLineValue(value);
		}
		else if (key == kWorktreeCleanupEnabledKey)
		{
			settings.worktree_cleanup_enabled = uam::parse::BoolOr(value, settings.worktree_cleanup_enabled);
		}
		else if (key == kWorktreeRetentionDaysKey)
		{
			settings.worktree_retention_days = uam::parse::IntOr(value, settings.worktree_retention_days);
		}
		else if (key == kSvnEnabledKey)
		{
			settings.svn_enabled = uam::parse::BoolOr(value, settings.svn_enabled);
		}
		else if (key == kSvnUpdateBeforeChatKey)
		{
			settings.svn_update_before_chat = uam::parse::BoolOr(value, settings.svn_update_before_chat);
		}
		else if (key == kSvnRepositoryLayoutsKey)
		{
			// A damaged entry list keeps the standard layout for every repository rather than failing the load.
			(void)uam::svn_layout::Parse(nlohmann::json::parse(decoded_value, nullptr, false), settings.svn_repository_layouts);
		}
		else if (key == kSvnGitMirrorWorkspacesKey)
		{
			// A damaged list leaves every workspace on the managed snapshot rather than failing the load.
			(void)uam::svn_git_mirror::ParseWorkspaces(nlohmann::json::parse(decoded_value, nullptr, false), settings.svn_git_mirror_workspaces);
		}
		else if (key == kVcsWorkspaceChoicesKey)
		{
			// A damaged list asks again rather than failing the load.
			(void)uam::vcs_choice::ParseChoices(nlohmann::json::parse(decoded_value, nullptr, false), settings.vcs_workspace_choices);
		}
		else if (key == kConfirmDeleteChatKey)
		{
			settings.confirm_delete_chat = uam::parse::BoolOr(value, settings.confirm_delete_chat);
		}
		else if (key == kConfirmDeleteFolderKey)
		{
			settings.confirm_delete_folder = uam::parse::BoolOr(value, settings.confirm_delete_folder);
		}
		else if (key == kRememberLastChatKey)
		{
			settings.remember_last_chat = uam::parse::BoolOr(value, settings.remember_last_chat);
		}
		else if (key == kLastSelectedChatIdKey)
		{
			settings.last_selected_chat_id = decoded_value;
		}
		else if (key == kUiScaleMultiplierKey)
		{
			settings.ui_scale_multiplier = uam::parse::FloatOr(value, settings.ui_scale_multiplier);
		}
		else if (key == kSidebarWidthKey)
		{
			settings.sidebar_width = uam::parse::FloatOr(value, settings.sidebar_width);
		}
		else if (key == kWindowWidthKey)
		{
			settings.window_width = uam::parse::IntOr(value, settings.window_width);
		}
		else if (key == kWindowHeightKey)
		{
			settings.window_height = uam::parse::IntOr(value, settings.window_height);
		}
		else if (key == kWindowMaximizedKey)
		{
			settings.window_maximized = uam::parse::BoolOr(value, settings.window_maximized);
		}
		else if (key == kVoiceInputModeKey)
		{
			settings.voice_input_mode = uam::DecodeLineValue(value);
		}
		else if (key == kVoiceInputServerBaseUrlKey)
		{
			settings.voice_input_server_base_url = uam::DecodeLineValue(value);
		}
		else if (key == kVoiceInputServerEndpointKey)
		{
			settings.voice_input_server_endpoint = uam::DecodeLineValue(value);
		}
		else if (key == kVoiceInputServerModelKey)
		{
			settings.voice_input_server_model = uam::DecodeLineValue(value);
		}
		else if (key == kVoiceInputApiKeyEnvKey)
		{
			settings.voice_input_api_key_env = uam::DecodeLineValue(value);
		}
		else if (key == kMemoryEnabledDefaultKey)
		{
			settings.memory_enabled_default = uam::parse::BoolOr(value, settings.memory_enabled_default);
		}
		else if (key == kMemoryLevelDefaultKey)
		{
			settings.memory_level_default = uam::memory_levels::Normalize(uam::DecodeLineValue(value), settings.memory_enabled_default);
		}
		else if (key == kMemoryIdleDelaySecondsKey)
		{
			settings.memory_idle_delay_seconds = uam::parse::IntOr(value, settings.memory_idle_delay_seconds);
		}
		else if (key == kMemoryRecallBudgetBytesKey)
		{
			settings.memory_recall_budget_bytes = uam::parse::IntOr(value, settings.memory_recall_budget_bytes);
		}
		else if (key == kGoalMaxLoopIterationsKey)
		{
			settings.goal_max_loop_iterations = uam::parse::IntOr(value, settings.goal_max_loop_iterations);
		}
		else if (key == kGoalTokenBudgetKey)
		{
			settings.goal_token_budget = uam::parse::IntOr(value, settings.goal_token_budget);
		}
		else if (key == kAcpTurnOutputLimitMiBKey)
		{
			settings.acp_turn_output_limit_mib = uam::parse::IntOr(value, settings.acp_turn_output_limit_mib);
		}
		else if (key == kGettingStartedPendingKey)
		{
			settings.getting_started_pending = uam::parse::BoolOr(value, false);
		}
		else if (key == kUpdateChecksEnabledKey)
		{
			settings.update_checks_enabled = uam::parse::BoolOr(value, settings.update_checks_enabled);
		}
		else if (key == "automatic_provider_updates")
		{
			settings.automatic_provider_updates = uam::parse::BoolOr(value, false);
		}
		else if (key == kUpdateLastCheckedAtKey)
		{
			settings.update_last_checked_at = decoded_value;
		}
		else if (key == kDismissedUpdateVersionsKey)
		{
			DecodeDismissedUpdateVersions(decoded_value, settings.dismissed_update_versions);
		}
		else if (key == kMemoryWorkerBindingsKey)
		{
			DecodeMemoryWorkerBindings(decoded_value, settings.memory_worker_bindings);
		}
		else if (key == kPermissionReviewerProviderIdKey)
		{
			settings.permission_reviewer_provider_id = decoded_value;
		}
		else if (key == kPermissionReviewerModelIdKey)
		{
			settings.permission_reviewer_model_id = decoded_value;
		}
		else if (key == kPermissionCommandRulesKey)
		{
			// Validated at load: invalid or excess rules are dropped, never widened. An unreadable list falls back to
			// the safe defaults rather than to no rules, and either case is reported.
			const nlohmann::json parsed = nlohmann::json::parse(decoded_value, nullptr, false);
			const auto append_warning = [&](std::string_view text)
			{
				if (!result.warning.empty()) result.warning += ' ';
				result.warning += text;
			};
			if (!parsed.is_array())
			{
				settings.permission_command_rules = uam::command_rules::DefaultRules();
				append_warning("The saved permission rules could not be read; the default rules apply until you save new ones.");
			}
			else
			{
				settings.permission_command_rules = uam::permission_command_rules::ParseLenient(parsed);
				uam::command_rules::UpdateDefaultPatterns(settings.permission_command_rules);
				if (settings.permission_command_rules.size() != parsed.size())
					append_warning("Some saved permission rules were invalid, duplicated or over the 200-rule limit and were ignored.");
			}
			saw_permission_command_rules = true;
		}
		else if (key == kPermissionRemoteCommitsWithoutApprovalKey)
		{
			settings.permission_remote_commits_without_approval = uam::parse::BoolOr(value, false);
		}
		else if (key == kPermissionAiReviewEnabledKey)
		{
			settings.permission_ai_review_enabled = uam::parse::BoolOr(value, settings.permission_ai_review_enabled);
		}
		else if (key == kPermissionAiReviewOutsideReadsKey)
		{
			settings.permission_ai_review_outside_reads = uam::parse::BoolOr(value, false);
		}
		else if (key == kDefaultNewChatProviderIdKey)
		{
			settings.default_new_chat_provider_id = decoded_value;
		}
		else if (key == kProviderChatDefaultsKey)
		{
			DecodeProviderChatDefaults(decoded_value, settings.provider_chat_defaults);
		}
		else if (key == kMarkdownStoreDirectoryKey)
		{
			settings.markdown_store_directory = decoded_value;
		}
		else if (key == kFileExplorerApplicationKey)
		{
			settings.file_explorer_application = decoded_value;
		}
		else if (key == kWindowsPowerShellKey)
		{
			if (uam::powershell::IsPreference(decoded_value)) settings.windows_powershell = decoded_value;
		}
		else if (key == kDefaultEditorPresetIdKey)
		{
			settings.default_editor_preset_id = decoded_value;
		}
		else if (key == kEditorDefaultGroupsVersionKey)
		{
			settings.editor_default_groups_version = uam::parse::IntOr(value, settings.editor_default_groups_version);
		}
		else if (key == kEditorFileAssociationsKey)
		{
			DecodeEditorFileAssociations(decoded_value, settings.editor_file_associations);
		}
		else if (key == "central_provider_configuration")
		{
			std::string error;
			(void)uam::central_configuration::Parse(nlohmann::json::parse(decoded_value, nullptr, false), settings.central_provider_configuration, error);
		}
		else if (key == "host_scoped_settings")
		{
			const nlohmann::json scoped = nlohmann::json::parse(decoded_value, nullptr, false);
			if (scoped.is_object() && scoped.size() <= 256)
			{
				for (nlohmann::json::const_iterator entry = scoped.begin(); entry != scoped.end(); ++entry)
				{
					if (!entry.value().is_object()) continue;
					HostScopedSettings next;
					if (entry.value().contains("defaults") && entry.value()["defaults"].is_string()) DecodeProviderChatDefaults(entry.value()["defaults"].get<std::string>(), next.provider_chat_defaults);
					if (entry.value().contains("defaultProviderId") && entry.value()["defaultProviderId"].is_string())
					{
						// A host default of an excluded provider is remembered and the host falls back to the global default.
						const std::string saved = entry.value()["defaultProviderId"].get<std::string>();
						if (uam::provider_ids::IsRetainedExcludedProviderId(NormalizeStoredProviderId(saved))) (void)SelectIncludedProvider(settings, "host:" + entry.key(), saved, "");
						else next.default_new_chat_provider_id = NormalizeProviderId(saved);
					}
					// Validated per entry once hosts are loaded (ClampSettings), since they are saved after this key.
					if (entry.value().contains("servers") && entry.value()["servers"].is_array())
						next.mcp_servers = uam::mcp_server_config::Parse(entry.value()["servers"]);
					settings.host_scoped_settings[entry.key()] = std::move(next);
				}
			}
		}
		else if (key == kMcpServersKey)
		{
			const nlohmann::json parsed = nlohmann::json::parse(decoded_value, nullptr, false);
			settings.mcp_servers = uam::mcp_server_config::Parse(parsed);
		}
		else if (key == kProviderAvailabilityKey)
		{
			(void)uam::provider_availability::Parse(nlohmann::json::parse(decoded_value, nullptr, false), settings.provider_availability);
		}
		else if (key == kExecutionHostsKey)
		{
			const nlohmann::json parsed = nlohmann::json::parse(decoded_value, nullptr, false);
			settings.execution_hosts = uam::execution_hosts::Parse(parsed);
		}
		else if (key == kComputePoolsKey)
		{
			settings.compute_pools = uam::compute_pools::Parse(nlohmann::json::parse(decoded_value, nullptr, false));
			uam::compute_pools::Normalize(settings.compute_pools);
		}
		else if (key == kHostAdmissionKey)
		{
			settings.host_admission = uam::host_admission_config::Parse(nlohmann::json::parse(decoded_value, nullptr, false));
			uam::host_admission_config::Normalize(settings.host_admission);
		}
		else if (key == kExecutionRoutingKey)
		{
			std::string error;
			(void)SettingsStore::ParseExecutionRoutingSettings(nlohmann::json::parse(decoded_value, nullptr, false), settings.execution_routing, error);
		}
		else if (key == kFavoriteUamAgentIdsKey)
		{
			DecodeFavoriteUamAgentIds(decoded_value, settings.favorite_uam_agent_ids);
		}
		else if (key == kNativeImportExcludedTitlePrefixesKey)
		{
			DecodeFavoriteUamAgentIds(decoded_value, settings.native_import_excluded_title_prefixes);
		}
		else if (key == kSidebarPinnedChatOrderKey)
		{
			DecodeFavoriteUamAgentIds(decoded_value, settings.sidebar_pinned_chat_order);
		}
		else if (key == kSidebarActiveChatOrderKey)
		{
			DecodeFavoriteUamAgentIds(decoded_value, settings.sidebar_active_chat_order);
		}
		else if (key == kNativeImportExcludedDirectoriesKey)
		{
			DecodeFavoriteUamAgentIds(decoded_value, settings.native_import_excluded_directories);
		}
		else if (key == kNativeImportStartupAgeLimitDaysKey)
		{
			settings.native_import_startup_max_age_days = uam::parse::IntOr(value, settings.native_import_startup_max_age_days);
		}
		else if (key == kLegacyNativeImportStartupMaxAgeDaysKey)
		{
			if (const int legacy_days = uam::parse::IntOr(value, 0); legacy_days > 0) settings.native_import_startup_max_age_days = legacy_days;
		}
		else if (key == kUamAgentCycleShortcutKey)
		{
			settings.uam_agent_cycle_shortcut = decoded_value;
		}
		else if (key == kComputerUseGloballyEnabledKey)
		{
			settings.computer_use_globally_enabled = uam::parse::BoolOr(value, false);
		}
		else if (key == kComputerUseAllowlistEnabledKey)
		{
			settings.computer_use_allowlist_enabled = uam::parse::BoolOr(value, settings.computer_use_allowlist_enabled);
		}
		else if (key == kComputerUseAllowedApplicationsKey)
		{
			settings.computer_use_allowed_applications.clear();
			const nlohmann::json parsed = nlohmann::json::parse(decoded_value, nullptr, false);
			if (parsed.is_array())
				for (const auto& item : parsed)
					if (item.is_object())
						settings.computer_use_allowed_applications.push_back({item.value("identityKind", ""), item.value("identity", "")});
		}
	}

	if (settings.provider_extra_flags.empty() && !legacy_extra_flags.empty())
	{
		settings.provider_extra_flags = legacy_extra_flags;
	}
	// Files written before command rules existed start with the safe defaults; a saved empty list stays empty.
	if (!saw_permission_command_rules) settings.permission_command_rules = uam::command_rules::DefaultRules();
	ClampSettings(settings, &result.removed_mcp_servers);
	if (legacy_yolo)
	{
		for (auto& [provider_id, defaults] : settings.provider_chat_defaults)
		{
			(void)provider_id;
			defaults.command_safety_tier = "yolo";
		}
	}
	return result;
}

nlohmann::json SettingsStore::SerializeExecutionRoutingSettings(const ExecutionRoutingSettings& settings)
{
	nlohmann::json hosts = nlohmann::json::array();
	for (const ExecutionRoutingHostPolicy& host : settings.hosts)
	{
		nlohmann::json providers = nlohmann::json::array();
		for (const ExecutionRoutingProviderConfirmation& provider : host.provider_confirmations)
			providers.push_back({{"providerId", provider.provider_id}, {"connectionIdentity", provider.connection_identity},
			    {"providerConfigurationIdentity", provider.provider_configuration_identity}});
		nlohmann::json mappings = nlohmann::json::array();
		for (const ExecutionRoutingWorkspaceMapping& mapping : host.workspace_mappings)
			mappings.push_back({{"sourceFolderId", mapping.source_folder_id}, {"sourceDirectory", mapping.source_directory},
			    {"destinationFolderId", mapping.destination_folder_id}});
		hosts.push_back({{"hostId", host.host_id}, {"enabled", host.enabled}, {"maxActiveTurns", host.max_active_turns},
		    {"providers", providers}, {"workspaceMappings", mappings}});
	}
	return {{"enabled", settings.enabled}, {"hosts", hosts}, {"repositoryMatching", true}};
}

bool SettingsStore::ParseExecutionRoutingSettings(const nlohmann::json& value, ExecutionRoutingSettings& settings, std::string& error)
{
	ExecutionRoutingSettings parsed;
	try
	{
		if (!value.is_object() || !value.contains("enabled") || !value["enabled"].is_boolean() ||
		    !value.contains("hosts") || !value["hosts"].is_array() || value["hosts"].size() > 128)
			throw std::runtime_error("Routing requires enabled and a bounded host list.");
		parsed.enabled = value["enabled"].get<bool>();
		std::unordered_set<std::string> host_ids;
		for (const nlohmann::json& entry : value["hosts"])
		{
			ExecutionRoutingHostPolicy host;
			host.host_id = entry.at("hostId").get<std::string>();
			if (!uam::execution_hosts::IsPortableId(host.host_id) || host.host_id == "local" || !host_ids.insert(host.host_id).second)
				throw std::runtime_error("Routing host IDs must be unique remote hosts.");
			if (!entry.at("enabled").is_boolean() || !entry.at("maxActiveTurns").is_number_integer())
				throw std::runtime_error("Routing host slots must be an integer.");
			host.enabled = entry["enabled"].get<bool>();
			const std::int64_t slots = entry["maxActiveTurns"].get<std::int64_t>();
			if (slots < 0 || slots > 1024 || (host.enabled && slots == 0)) throw std::runtime_error("Enabled routing hosts need 1 to 1024 slots.");
			host.max_active_turns = static_cast<std::size_t>(slots);
			const nlohmann::json& providers = entry.at("providers");
			const nlohmann::json& mappings = entry.at("workspaceMappings");
			if (!providers.is_array() || !mappings.is_array() || providers.size() > 64 || mappings.size() > 256)
				throw std::runtime_error("Routing providers and workspace mappings must be bounded lists.");
			std::unordered_set<std::string> provider_ids;
			for (const nlohmann::json& confirmation : providers)
			{
				ExecutionRoutingProviderConfirmation provider{confirmation.at("providerId").get<std::string>(),
				    confirmation.at("connectionIdentity").get<std::string>(), confirmation.at("providerConfigurationIdentity").get<std::string>()};
				if (!uam::execution_hosts::IsPortableId(provider.provider_id) || !provider_ids.insert(provider.provider_id).second ||
				    provider.connection_identity.empty() || provider.connection_identity.size() > 128 ||
				    provider.provider_configuration_identity.empty() || provider.provider_configuration_identity.size() > 128)
					throw std::runtime_error("Routing confirmations must identify a unique provider and current configuration.");
				host.provider_confirmations.push_back(std::move(provider));
			}
			std::unordered_set<std::string> workspace_ids;
			for (const nlohmann::json& entry_mapping : mappings)
			{
				ExecutionRoutingWorkspaceMapping mapping{entry_mapping.at("sourceFolderId").get<std::string>(),
				    entry_mapping.at("sourceDirectory").get<std::string>(), entry_mapping.at("destinationFolderId").get<std::string>()};
				if (mapping.source_folder_id.empty() || mapping.source_folder_id.size() > 256 || (!entry_mapping.value("useAutomaticMatch", false) && mapping.destination_folder_id.empty()) ||
				    mapping.destination_folder_id.size() > 256 || mapping.source_directory.empty() || mapping.source_directory.size() > 4096 ||
				    !workspace_ids.insert(mapping.source_folder_id + "\n" + mapping.source_directory).second)
					throw std::runtime_error("Routing workspace mappings must be exact and unique.");
				if (!entry_mapping.value("useAutomaticMatch", false)) host.workspace_mappings.push_back(std::move(mapping));
			}
			parsed.hosts.push_back(std::move(host));
		}
	}
	catch (const std::exception& exception)
	{
		error = exception.what();
		return false;
	}
	settings = std::move(parsed);
	error.clear();
	return true;
}
