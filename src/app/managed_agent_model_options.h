#pragma once

#include "app/provider_configuration_service.h"
#include "app/provider_model_catalog_service.h"
#include "common/config/execution_host_config.h"
#include "common/paths/workspace_root.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/acp/acp_model_json.h"

namespace uam
{
	// Observed model metadata stays scoped to the child's actual workspace and host.
	inline AcpModelState ManagedAgentModelOptions(const AppState& app, const ChatSession& child,
	    const std::string& provider_id, const std::string& model_id)
	{
		AcpModelState result;
		result.id = model_id;
		if (app.provider_model_catalog)
		{
			for (const auto& entry : app.provider_model_catalog->GetCachedProviderModels(provider_id,
			         paths::PortablePathString(paths::ResolveWorkspaceRootPath(app, child)), child.execution_host_id))
			{
				const auto model = acp_models::ParseAcpModelState(entry);
				if (!model || (model_id.empty() ? !entry.value("isDefault", false) : model->id != model_id)) continue;
				result = *model;
				break;
			}
		}
		const auto& runtime = ProviderRuntimeRegistry::ResolveById(provider_id);
		if (runtime.ModelOptionsRequireRestart())
		{
			const auto* host = execution_hosts::Find(app.settings.execution_hosts,
			    child.execution_host_id.empty() ? "local" : child.execution_host_id);
			// An alias/default is not a concrete launch-configured model.
			result.supported_reasoning_efforts = runtime.ModelReasoningEfforts(model_id,
			    host ? CheckedProviderConfigurationVersion(app, provider_id, *host) : std::string{});
			result.default_reasoning_effort.clear();
		}
		return result;
	}

	/// <summary>Moves a launch or setup copy of the chat to its goal turn's model. A level that model does not list becomes the
	/// model's own default there; the chat keeps its level.</summary>
	inline void UseGoalTurnModel(const AcpSessionState& session, ChatSession& turn_chat)
	{
		if (session.goal_turn_model_id.empty() || session.goal_turn_model_id == turn_chat.model_id) return;
		turn_chat.model_id = session.goal_turn_model_id;
		const auto model = std::ranges::find(session.available_models, turn_chat.model_id, &AcpModelState::id);
		if (model == session.available_models.end() || model->supported_reasoning_efforts.empty() || turn_chat.reasoning_effort.empty() ||
		    ranges::Contains(model->supported_reasoning_efforts, turn_chat.reasoning_effort)) return;
		turn_chat.reasoning_effort = ranges::Contains(model->supported_reasoning_efforts, model->default_reasoning_effort) ? model->default_reasoning_effort : std::string{};
	}

	/// <summary>Gives a session that never asked its provider for models the last list for the chat's workspace and host.</summary>
	inline void SeedSessionModels(const AppState& app, const ChatSession& chat, AcpSessionState& session)
	{
		if (!session.available_models.empty() || !app.provider_model_catalog) return;
		for (const auto& entry : app.provider_model_catalog->GetCachedProviderModels(chat.provider_id,
		         paths::PortablePathString(paths::ResolveWorkspaceRootPath(app, chat)), chat.execution_host_id))
			if (auto model = acp_models::ParseAcpModelState(entry)) session.available_models.push_back(std::move(*model));
	}

	/// <summary>Whether the provider's last model list for this chat's workspace and host offers its saved reasoning level.</summary>
	inline bool SavedReasoningEffortAdvertised(const AppState& app, const ChatSession& chat)
	{
		const std::string effort = codex::NormalizeReasoningEffort(chat.reasoning_effort);
		// A provider that lists its default choice names it "default".
		return !effort.empty() && ranges::Contains(ManagedAgentModelOptions(app, chat, chat.provider_id,
		    strings::NonEmptyOrFallback(chat.model_id, "default")).supported_reasoning_efforts, effort);
	}

	/// <summary>Whether the checked Claude Code on this chat's computer predates Ultracode as a switch of its own; before that it
	/// forced Extra High. An unchecked version is not refused. Every build compiles this, so its name must not carry the provider's.</summary>
	inline bool UltracodeNeedsNewerCli(const AppState& app, const ChatSession& chat)
	{
		const auto* host = execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id.empty() ? "local" : chat.execution_host_id);
		const std::string version = host ? CheckedProviderConfigurationVersion(app, chat.provider_id, *host) : std::string{};
		return !version.empty() && !CliProviderVersionAtLeast(version, "2.1.284");
	}
}
