#pragma once

#include "common/config/approval_modes.h"
#include "common/models/app_models.h"
#include "common/memory/memory_levels.h"
#include "common/provider/codex/codex_options.h"
#include "common/provider/provider_ids.h"
#include "common/security/command_safety.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace uam::provider_chat_defaults
{
	inline bool IsAllowedModelId(std::string_view value)
	{
		if (value.empty())
		{
			return true;
		}
		if (value.size() > 160 || value.front() == '-')
		{
			return false;
		}
		return std::ranges::all_of(value, [](char ch) {
			return uam::strings::IsAsciiAlnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '_' || ch == '-' || ch == ':' || ch == '/';
		});
	}

	inline std::string NormalizeReasoningEffort(std::string_view provider_id, std::string_view value)
	{
		const std::string normalized = uam::codex::NormalizeReasoningEffort(value);
		if (!uam::provider_ids::IsCliProviderAliasOf(provider_id, uam::provider_ids::kCopilotCli))
		{
			return normalized;
		}
		// Copilot CLI takes only these levels.
		constexpr auto efforts = std::to_array<std::string_view>({"none", "minimal", "low", "medium", "high", "xhigh", "max"});
		return std::ranges::find(efforts, normalized) != efforts.end() ? normalized : std::string{};
	}

	/// <summary>Codex keeps working and sleeps between checks in this mode, so only the chat it was chosen for uses it.</summary>
	inline constexpr std::string_view kPersistentReasoningEffort = "persistent";

	/// <summary>The effort a side chat, delegated sub-agent or separately created chat takes from the chat that started it.</summary>
	inline std::string ReasoningEffortForStartedChat(const std::string& effort)
	{
		return effort == kPersistentReasoningEffort ? std::string{} : effort;
	}

	/// <summary>Claude's Ultracode switch, saved "on" or "off" beside the reasoning level. A chat that never used it saves nothing.</summary>
	inline constexpr const char* kUltracodeOption = "ultracode";

	inline bool UltracodeOn(const ProviderOptionChoices& choices)
	{
		const auto saved = choices.find(kUltracodeOption);
		return saved != choices.end() && saved->second == "on";
	}

	/// <summary>The saved options such a chat takes. Ultracode starts agents of its own, so it stays with the chat it was chosen for.</summary>
	inline ProviderOptionChoices OptionChoicesForStartedChat(ProviderOptionChoices choices)
	{
		choices.erase(kUltracodeOption);
		return choices;
	}

	inline ProviderChatDefaults Normalize(ProviderChatDefaults defaults, std::string_view provider_id)
	{
		defaults.model_id = uam::strings::Trim(defaults.model_id);
		defaults.reviewer_model_id = uam::strings::Trim(defaults.reviewer_model_id);
		if (!IsAllowedModelId(defaults.model_id))
		{
			defaults.model_id.clear();
		}
		if (!IsAllowedModelId(defaults.reviewer_model_id))
		{
			defaults.reviewer_model_id.clear();
		}
		defaults.feature_preference = defaults.feature_preference == "provider" ? "provider" : "uam";
		defaults.approval_mode = uam::approval_modes::NormalizeIncomingApprovalModeId(defaults.approval_mode);
		if (!uam::approval_modes::IsAppApprovalMode(defaults.approval_mode))
		{
			defaults.approval_mode = uam::approval_modes::kDefaultApprovalMode;
		}
		if (defaults.approval_mode == uam::approval_modes::kAcceptEditsApprovalMode)
		{
			defaults.approval_mode = uam::approval_modes::kDefaultApprovalMode;
			defaults.command_safety_tier = uam::approval_modes::kAcceptEditsApprovalMode;
		}
		defaults.command_safety_tier = uam::command_safety::NormalizeTier(defaults.command_safety_tier);
		defaults.reasoning_effort = NormalizeReasoningEffort(provider_id, defaults.reasoning_effort);
		defaults.service_tier = uam::codex::NormalizeServiceTier(defaults.service_tier);
		if (uam::provider_ids::IsCliProviderAliasOf(provider_id, uam::provider_ids::kClaudeCli) && defaults.service_tier != "fast") defaults.service_tier.clear();
		defaults.memory_level = uam::memory_levels::NormalizeSelection(defaults.memory_level, defaults.memory_enabled);
		defaults.memory_enabled = uam::memory_levels::IsEnabled(defaults.memory_level);
		return defaults;
	}

	inline ProviderChatDefaults ForProvider(const AppSettings& settings, std::string_view provider_id, std::string_view host_id = "")
	{
		const std::string normalized_provider_id = uam::provider_ids::NormalizeCliProviderAliasOrSelf(provider_id);
		const std::map<std::string, HostScopedSettings>::const_iterator scoped = settings.host_scoped_settings.find(std::string(host_id));
		if (scoped != settings.host_scoped_settings.end())
		{
			const std::map<std::string, ProviderChatDefaults>::const_iterator override = scoped->second.provider_chat_defaults.find(normalized_provider_id);
			if (override != scoped->second.provider_chat_defaults.end()) return Normalize(override->second, normalized_provider_id);
		}
		const auto found = settings.provider_chat_defaults.find(normalized_provider_id);
		if (found != settings.provider_chat_defaults.end())
		{
			return Normalize(found->second, normalized_provider_id);
		}
		return ProviderChatDefaults{"", uam::approval_modes::kDefaultApprovalMode, "off", true, "", "", uam::memory_levels::kDefault};
	}

	inline void ApplyToChat(ChatSession& chat, ProviderChatDefaults defaults)
	{
		defaults = Normalize(defaults, chat.provider_id);
		if (!uam::provider_ids::IsCliProviderAliasOf(chat.provider_id, uam::provider_ids::kCodexCli) &&
		    !uam::provider_ids::IsCliProviderAliasOf(chat.provider_id, uam::provider_ids::kClaudeCli))
		{
			defaults.service_tier.clear();
		}
		chat.model_id = defaults.model_id;
		chat.reviewer_model_id = defaults.reviewer_model_id;
		chat.approval_mode = defaults.approval_mode;
		chat.command_safety_tier = defaults.command_safety_tier;
		chat.memory_level = uam::memory_levels::kDefault;
		chat.memory_enabled = true;
		chat.reasoning_effort = defaults.reasoning_effort;
		chat.service_tier = defaults.service_tier;
		chat.service_tier_explicit = !defaults.service_tier.empty();
		chat.small_model_mode = defaults.small_model_mode;
	}

	inline void ApplyToChat(const AppSettings& settings, ChatSession& chat)
	{
		ApplyToChat(chat, ForProvider(settings, chat.provider_id, chat.execution_host_id));
	}

	/// <summary>True when the provider answers its own permission prompts, so UAM's command safety tiers do not apply (matches the serialized structuredPermissionControl).</summary>
	inline bool ProviderManagesOwnPermissions(std::string_view provider_id)
	{
		return uam::provider_ids::IsCliProviderAliasOf(provider_id, uam::provider_ids::kAntigravityCli);
	}

	/// <summary>
	/// Gives the chat the permission level it had before a provider switch. A provider that answers its own
	/// prompts cannot show or change UAM's levels, so any level above Default becomes Default (off) when that
	/// provider is the target, or the source, whose chat may hold a level its user could not see.
	/// </summary>
	inline void KeepPermissionLevel(ChatSession& chat, const ChatSession& previous)
	{
		const std::string mode = uam::approval_modes::NormalizeIncomingApprovalModeId(previous.approval_mode);
		chat.approval_mode = uam::approval_modes::IsAgentMode(mode) ? mode : std::string(uam::approval_modes::kDefaultApprovalMode);
		chat.command_safety_tier = ProviderManagesOwnPermissions(chat.provider_id) || ProviderManagesOwnPermissions(previous.provider_id) ? "off" : uam::command_safety::NormalizeTier(previous.command_safety_tier);
	}
} // namespace uam::provider_chat_defaults
