#include "common/config/approval_modes.h"
#include "common/chat/staged_attachment_discard.h"
#include "common/chat/staged_attachment_folder.h"
#include "common/config/host_scoped_settings.h"
#include "common/config/provider_availability.h"
#include "common/memory/memory_policy.h"
#include "app/uam_control_service.h"
#include "app/provider_configuration_service.h"
#include "app/managed_agent_model_options.h"
#include "common/config/central_provider_configuration.h"
#include "common/runtime/terminal/terminal_provider_cli.h"

#include "app/chat_domain_service.h"
#include "app/agent_run_scheduler.h"
#include "common/chat/chat_repository.h"
#include "common/chat/conversation_handoff.h"
#include "app/provider_resolution_service.h"
#include "common/platform/platform_services.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/runtime/terminal/terminal_chat_sync.h"
#include "common/runtime/terminal/terminal_debug_diagnostics.h"
#include "common/runtime/terminal/terminal_identity.h"
#include "common/runtime/terminal/terminal_lifecycle.h"
#include "common/utils/range_utils.h"
#include "common/utils/string_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/env_utils.h"
#include "common/utils/hash_utils.h"
#include "common/paths/workspace_root.h"
#include "common/paths/path_utils.h"
#include "common/config/execution_host_config.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_native_context.h"
#include "remote/runner_client.h"
#include "remote/runner_proxy.h"
#include <nlohmann/json.hpp>


#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace uam
{

std::string CliTerminalIdForChat(std::string_view chat_id)
{
	std::string terminal_id;
	terminal_id.reserve(kCliTerminalIdPrefix.size() + chat_id.size());
	terminal_id.append(kCliTerminalIdPrefix);
	terminal_id.append(chat_id);
	return terminal_id;
}

bool ProviderSupportsInteractiveTerminal(const ProviderProfile& provider)
{
	return ProviderRuntime::IsRuntimeEnabled(provider) &&
	       ProviderRuntime::UsesCliOutput(provider) &&
	       provider.supports_interactive;
}

std::string ProviderInteractiveTerminalUnavailableReason(const ProviderProfile& provider)
{
	if (!ProviderRuntime::IsRuntimeEnabled(provider))
	{
		return uam::strings::NonEmptyOrFallback(ProviderRuntime::DisabledReason(provider), "Selected provider runtime is disabled in this build.");
	}

	if (!ProviderRuntime::UsesCliOutput(provider))
	{
		return "CLI output is unavailable for the selected provider.";
	}

	if (!provider.supports_interactive)
	{
		return "Provider does not expose an interactive CLI runtime.";
	}

	return "";
}

std::string ResolveProviderInteractiveResumeId(const AppState& app, const ChatSession& chat, const ProviderProfile& provider)
{
	if (const AcpSessionState* acp_session = FindAcpSessionForChat(app, chat.id); acp_session != nullptr && acp_session->running && !uam::strings::Trim(acp_session->session_id).empty())
	{
		return uam::strings::Trim(acp_session->session_id);
	}

	return ProviderRuntimeRegistry::Resolve(provider).ResolveInteractiveResumeId(app, chat);
}

/// Codex already imported this handoff into the bound native thread, so the snapshot is not replayed again.
static bool ReusesCodexHandoffSession(const ChatSession& chat)
{
	return chat.provider_id == uam::provider_ids::kCodexCli && !chat.native_session_id.empty() && chat.provider_handoff_session_id == chat.native_session_id;
}

/// <summary>False with an empty error means a runtime stop is pending; retry after confirmation.</summary>
bool PrepareAcpSessionForCliTerminalLaunch(AppState& app, ChatSession& chat, std::string* error_out)
{
	if (error_out != nullptr)
	{
		error_out->clear();
	}
	// Not a stop that confirms shortly: say why, rather than the silent retry an empty error means.
	if (AcpStopExitUnobserved(app, chat.id))
	{
		if (error_out != nullptr) *error_out = kAcpProcessExitUnobservedMessage;
		return false;
	}

	if (AgentRunScheduler::HasUnconfirmedInitialRootPublication(app, chat))
	{
		if (error_out)
			*error_out = "Wait for the saved request to be confirmed before opening CLI View.";
		return false;
	}
	const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
	const std::string agent_id = uam::strings::NonEmptyOrFallback(uam::strings::Trim(chat.uam_agent_id), "build");
	if (agent_id != "build" && agent_id != "plan")
	{
		SelectedPrimaryAgentSnapshot snapshot;
		std::string error;
		if (!AgentDefinitionService::CaptureSelectedPrimary(app.data_root,
		        uam::paths::ResolveControllerWorkspaceRootPath(app, chat), agent_id, snapshot, error))
		{
			if (error_out) *error_out = error;
			return false;
		}
		if (!AgentDefinitionService::ValidateCapturedRuntimePolicy(agent_id, snapshot.definition.markdown_snapshot,
		        provider.id, "terminal", error_out)) return false;
	}
	if (!chat.agent_run_id.empty())
	{
		const auto run = std::ranges::find(app.agent_runs, chat.agent_run_id, &AgentRun::id);
		if (run == app.agent_runs.end())
		{
			if (error_out) *error_out = "Managed agent definition snapshot is unavailable.";
			return false;
		}
		if (!AgentDefinitionService::ValidateCapturedRuntimePolicy(run->agent_id, run->definition_snapshot,
		        provider.id, "terminal", error_out, !run->caller_command_limits.empty())) return false;
	}
	if (!provider_availability::IsEnabled(app.settings, provider.id, chat.execution_host_id))
	{
		if (error_out != nullptr) *error_out = provider_availability::DisabledReason();
		return false;
	}
	if (const std::string update_error = ProviderCliLaunchBlockReason(app, provider.id, chat.execution_host_id); !update_error.empty())
	{
		if (error_out != nullptr) *error_out = update_error;
		return false;
	}
	if (!chat.provider_handoff_context.empty() &&
	    !ReusesCodexHandoffSession(chat) &&
	    !ValidateProviderHandoffContext(chat, chat.messages.size(), error_out)) return false;
	if (!PrepareCodexThreadForRuntimeLaunch(app, chat, error_out)) return false;
	AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
	if (session != nullptr && AcpSessionHasBlockingRuntimeWork(*session))
	{
		if (error_out != nullptr)
		{
			*error_out = "Cannot start terminal fallback while the structured runtime is busy.";
		}
		return false;
	}

	if (!StopAcpSession(app, chat.id))
	{
		if (AcpStopInProgress(app, chat.id) && (session == nullptr || !session->remote_stop_unconfirmed))
		{
			if (error_out != nullptr && AcpStopExitUnobserved(app, chat.id)) *error_out = kAcpProcessExitUnobservedMessage;
			return false;
		}
		if (error_out != nullptr)
		{
			*error_out = session != nullptr && session->remote_stop_unconfirmed
			    ? "The remote stop was not confirmed; reconnect structured chat before retrying the terminal."
			    : "Failed to stop the idle structured runtime before starting terminal fallback.";
		}
		return false;
	}
	if (AcpStopInProgress(app, chat.id))
	{
		if (error_out != nullptr && AcpStopExitUnobserved(app, chat.id)) *error_out = kAcpProcessExitUnobservedMessage;
		return false;
	}
	return true;
}

namespace
{
	/// A read-only agent always opens CLI View in Plan, whatever central configuration or UAM control says.
	bool InteractiveChatHasReadCeiling(const AppState& app, const ChatSession& chat)
	{
		if (uam::approval_modes::AppApprovalModeOrEmpty(chat.approval_mode) == uam::approval_modes::kPlanApprovalMode) return true;
		if (chat.uam_agent_id.empty()) return false;
		const AgentDefinitionCatalog catalog = AgentDefinitionService::Load(app.data_root, uam::paths::ResolveControllerWorkspaceRootPath(app, chat));
		const auto selected = std::ranges::find_if(catalog.definitions, [&](const AgentDefinition& agent) { return agent.id == chat.uam_agent_id; });
		// Anything other than write access (read, or a missing or unknown value) is capped, as in structured launches.
		return selected != catalog.definitions.end() && selected->workspace_access != "write";
	}
}

std::string ProviderInteractiveCeilingError(const AppState& app, const ChatSession& chat)
{
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
	if (!uam::provider_ids::IsCliProviderAliasOf(provider.id, uam::provider_ids::kOpenCodeCli) || !InteractiveChatHasReadCeiling(app, chat)) return {};
	return "OpenCode CLI View cannot enforce Plan or read-only access; use Chat or switch this chat to Default.";
#else
	(void)app;
	(void)chat;
	return {};
#endif
}

namespace
{
	/// A managed run's captured agent takes precedence over the chat's selection, as in structured launches.
	std::string CliViewAgentId(const AppState& app, const ChatSession& chat)
	{
		if (chat.agent_run_id.empty()) return uam::strings::Trim(chat.uam_agent_id);
		const auto run = std::ranges::find(app.agent_runs, chat.agent_run_id, &AgentRun::id);
		return run == app.agent_runs.end() ? std::string{} : run->agent_id;
	}

	/// Central Setup's instruction file already includes the selected agent; a control-only launch installs an enabled empty setup.
	bool CentralSetupCarriesAgent(const AppSettings& settings, const ChatSession& chat, const std::string& host_id, bool control_only_launch)
	{
		const CentralProviderConfiguration& central = settings.central_provider_configuration;
		if (control_only_launch && !central.enabled) return true;
		return uam::central_configuration::McpEnabled(central, chat.provider_id, host_id, "shared-setup", central.enabled);
	}

	/// Asks the provider how CLI View carries the agent; `staged_context` is text for the shared context file route.
	bool StageCliViewAgent(const AppSettings& settings, const ChatSession& chat, const ExecutionHost& host, bool control_only_launch,
	    const CliViewAgent& agent, std::vector<std::string>& argv, std::string& staged_context, std::string& error)
	{
		staged_context.clear();
		if (agent.instructions.empty() || CentralSetupCarriesAgent(settings, chat, host.id, control_only_launch)) return true;
		return ProviderRuntimeRegistry::ResolveById(chat.provider_id).StageInteractiveAgentInstructions(host, agent.instructions, argv, staged_context, error);
	}
}

bool ResolveCliViewAgent(const AppState& app, const ChatSession& chat, CliViewAgent& agent, std::string& error)
{
	agent = {};
	error.clear();
	const std::string id = CliViewAgentId(app, chat);
	if (!chat.agent_run_id.empty())
	{
		const auto run = std::ranges::find(app.agent_runs, chat.agent_run_id, &AgentRun::id);
		if (run == app.agent_runs.end() || (AgentDefinitionService::IsCustomAgentId(id) && run->definition_instructions.empty()))
		{
			error = "Managed agent definition snapshot is unavailable.";
			return false;
		}
		if (!AgentDefinitionService::IsCustomAgentId(id)) return true;
		agent = {id, run->definition_instructions};
		return true;
	}
	if (!AgentDefinitionService::IsCustomAgentId(id)) return true;
	SelectedPrimaryAgentSnapshot snapshot;
	if (!AgentDefinitionService::CaptureSelectedPrimary(app.data_root, uam::paths::ResolveControllerWorkspaceRootPath(app, chat), id, snapshot, error))
		return false;
	if (snapshot.definition.instructions.empty())
	{
		error = "The selected agent has no instructions to carry into CLI View.";
		return false;
	}
	agent = {id, snapshot.definition.instructions};
	return true;
}

std::string ProviderInteractiveAgentLimitsError(const AppState& app, const ChatSession& chat, const ExecutionHost& host)
{
	if (!AgentDefinitionService::IsCustomAgentId(CliViewAgentId(app, chat))) return {};
	const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
	const CustomAgentNativeLimits limits = ProviderRuntimeRegistry::ResolveById(chat.provider_id).CustomAgentNativeLimitsFor(
	    {.cli_view = true, .remote = host.id != uam::execution_hosts::kLocalHostId, .execution_capability = {},
	     .command_line = ProviderRuntime::BuildInteractiveArgv(provider, chat, app.settings)});
	if (limits.supported) return {};
	return limits.refusal.empty() ? CustomAgentNativeLimitRefusal(provider.title, true) : limits.refusal;
}

std::string ProviderInteractiveAgentError(const AppState& app, const ChatSession& chat, const ExecutionHost& host)
{
	CliViewAgent agent;
	std::string error;
	if (!ResolveCliViewAgent(app, chat, agent, error)) return error;
	if (error = ProviderInteractiveAgentLimitsError(app, chat, host); !error.empty()) return error;
	std::vector<std::string> argv{"provider"};
	std::string staged_context;
	if (!StageCliViewAgent(app.settings, chat, host, chat.uam_control_enabled, agent, argv, staged_context, error)) return error;
	return {};
}

std::vector<std::string> BuildProviderInteractiveArgv(const AppState& app, const ChatSession& chat)
{
	const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
	ChatSession effective_chat = chat;
	effective_chat.native_session_id = ResolveProviderInteractiveResumeId(app, chat, provider);
	if (InteractiveChatHasReadCeiling(app, chat)) effective_chat.approval_mode = uam::approval_modes::kPlanApprovalMode;
	effective_chat.launch_effort_advertised = SavedReasoningEffortAdvertised(app, chat);
	if (UltracodeNeedsNewerCli(app, chat)) effective_chat.provider_option_choices.erase(provider_chat_defaults::kUltracodeOption);

	std::vector<std::string> argv = ProviderRuntime::BuildInteractiveArgv(provider, effective_chat, app.settings);
	// A custom agent's skills and delegates lists switch off the provider's own skill and subagent tools; a route
	// that cannot do so was refused by ProviderInteractiveAgentLimitsError before launch.
	if (!argv.empty() && AgentDefinitionService::IsCustomAgentId(CliViewAgentId(app, chat)))
	{
		uam::provider_setup::InsertLaunchOptions(argv, ProviderRuntimeRegistry::Resolve(provider).CustomAgentNativeLimitsFor({.cli_view = true}).launch_arguments);
	}
	return argv;
}

std::string BuildProviderHandoffContext(const ChatSession& chat, std::stop_token stop_token, std::string* error)
{
	return BuildProviderHandoffContext(std::span<const Message>(chat.messages), stop_token, error);
}

std::string BuildProviderHandoffContext(std::span<const Message> messages, std::stop_token stop_token, std::string* error, std::size_t budget)
{
	if (error != nullptr) error->clear();
	for (const Message& message : messages)
	{
		if (stop_token.stop_requested()) return {};
		if (!message.acp_prompt_discarded && uam::chat::HandoffHasQuarantinedSummary(message) && !uam::chat::HandoffUsesBlockOrder(message))
		{
			if (error != nullptr) *error = uam::chat::kAmbiguousCompactionHistory;
			return {};
		}
	}
	constexpr std::string_view kOmissionNotice = "[Earlier conversation omitted to fit the handoff budget. Full history remains in the saved chat.]\n\n";
	constexpr std::string_view kTruncatedEntryNotice = "[Earlier text in this entry omitted]\n";
	std::deque<std::string> entries;
	if (budget <= kOmissionNotice.size()) return {};
	std::size_t remaining = budget - kOmissionNotice.size();
	bool omitted = false;
	const auto append = [&](std::string_view label, const std::string& content)
	{
		if (uam::strings::IsBlank(content)) return;
		if (label.size() + content.size() + 2 <= remaining)
		{
			entries.push_front(std::string(label) + content + "\n\n");
			remaining -= entries.front().size();
			return;
		}
		omitted = true;
		// Keep a UTF-8 aligned suffix of the newest oversized entry, never an unlabeled fragment.
		if (entries.empty() && remaining > label.size() + kTruncatedEntryNotice.size() + 2)
		{
			std::size_t start = content.size() - (remaining - label.size() - kTruncatedEntryNotice.size() - 2);
			while (start < content.size() && (static_cast<unsigned char>(content[start]) & 0xc0) == 0x80) ++start;
			entries.push_front(std::string(label) + std::string(kTruncatedEntryNotice) + content.substr(start) + "\n\n");
		}
		remaining = 0;
	};
	for (auto message = messages.rbegin(); message != messages.rend(); ++message)
	{
		if (stop_token.stop_requested()) return {};
		if (message->acp_prompt_discarded) continue;
		if (uam::chat::HandoffUsesBlockOrder(*message))
		{
			for (std::vector<MessageBlock>::const_reverse_iterator block = message->blocks.crbegin(); block != message->blocks.crend(); ++block)
			{
				if (block->type == "context_compaction" || block->type == "context_compaction_interrupted")
					append(block->type == "context_compaction_interrupted" ? "Interrupted conversation summary: " : "Conversation summary: ", block->text);
				else if (block->type == "assistant_text") append("Assistant: ", block->text);
			}
		}
		else
		{
			if (message->role == MessageRole::User || message->role == MessageRole::Assistant)
				append(message->role == MessageRole::User ? "User: " : "Assistant: ", message->content);
			for (std::vector<MessageBlock>::const_reverse_iterator block = message->blocks.crbegin(); block != message->blocks.crend(); ++block)
				if (block->type == "context_compaction" || block->type == "context_compaction_interrupted")
					append(block->type == "context_compaction_interrupted" ? "Interrupted conversation summary: " : "Conversation summary: ", block->text);
		}
	}
	std::string context;
	if (omitted) context = kOmissionNotice;
	for (const std::string& entry : entries) context += entry;
	return context;
}

bool ValidateProviderHandoffContext(const ChatSession& chat, std::size_t history_count, std::string* error, std::stop_token stop_token)
{
	if (error) error->clear();
	if (chat.provider_handoff_context.empty()) return true;
	if (!chat.messages_loaded)
	{
		if (error) *error = "Load the full saved history before replaying provider context; your input and context are kept.";
		return false;
	}
	const auto messages = std::span<const Message>(chat.messages);
	if (std::ranges::none_of(messages, [](const Message& message)
	    { return !message.acp_prompt_discarded && uam::chat::HandoffHasQuarantinedSummary(message); })) return true;
	std::string projection_error;
	const std::size_t prefix_count = std::min(history_count, messages.size());
	const std::string projection = BuildProviderHandoffContext(messages.first(prefix_count), stop_token, &projection_error);
	if (!stop_token.stop_requested() && projection_error.empty() && projection == chat.provider_handoff_context) return true;
	// A provider switch may have captured the selected unsent row as reference context.
	// Accept only an exact safe projection, never a substring or unproved legacy cache.
	if (prefix_count < messages.size())
	{
		const std::string full_projection = BuildProviderHandoffContext(messages, stop_token, &projection_error);
		if (!stop_token.stop_requested() && projection_error.empty() && full_projection == chat.provider_handoff_context) return true;
	}
	if (error) *error = projection_error.empty()
	    ? "Saved provider context does not match the interrupted compaction; your input and context are kept."
	    : projection_error;
	return false;
}

static bool NeedsUnboundCodexHistory(const ChatSession& chat, const std::vector<std::string>& argv)
{
	return chat.provider_id == uam::provider_ids::kCodexCli && chat.provider_handoff_context.empty() && chat.native_session_id.empty() &&
	    std::find(argv.begin(), argv.end(), "resume") == argv.end() && (!chat.messages_loaded || !chat.messages.empty());
}

/// <summary>Reads a detached, identity-validated transcript before constructing native context.</summary>
static bool PrepareUnboundCodexHistory(AppState& app, ChatSession& chat, const std::vector<std::string>& argv, std::string& error, std::stop_token stop_token = {})
{
	const bool build_history = NeedsUnboundCodexHistory(chat, argv);
	const bool replay_context = !chat.provider_handoff_context.empty() &&
	    !ReusesCodexHandoffSession(chat);
	if (!build_history && !replay_context) return true;
	if (stop_token.stop_requested()) { error = "Provider context preparation was cancelled."; return false; }
	if (!chat.messages_loaded)
	{
		const ChatDomainService domain;
		const ChatDomainService::BranchHistoryIdentity identity = domain.CaptureBranchHistoryIdentity(chat);
		ChatSession loaded = chat;
		if (!ChatRepository::HydrateChatMessages(app.data_root, loaded, &error) || !domain.MatchesBranchHistoryIdentity(loaded, identity))
		{
			error = chat.provider_id == uam::provider_ids::kCodexCli
			    ? "Could not load the unchanged complete Codex conversation before opening its terminal."
			    : "Could not load the unchanged complete conversation before opening its terminal.";
			return false;
		}
		chat.messages = std::move(loaded.messages);
		chat.messages_loaded = true;
	}
	if (!ValidateProviderHandoffContext(chat, chat.messages.size(), &error, stop_token)) return false;
	if (!build_history) return true;
	const std::string context = BuildProviderHandoffContext(chat, stop_token, &error);
	if (!error.empty()) return false;
	if (stop_token.stop_requested()) { error = "Provider context preparation was cancelled."; return false; }
	chat.provider_handoff_context = context;
	return true;
}

static std::string ContextConnectionIdentity(const ExecutionHost& host)
{
	return uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(nlohmann::json::array({host.id, host.transport, host.ssh_alias, host.platform, host.architecture, host.runner_directory}).dump()));
}

static std::filesystem::path CliProviderContextDirectory(const AppState& app, const ChatSession& chat, const ExecutionHost& host)
{
	const std::string token = uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(uam::paths::Utf8PathString(std::filesystem::absolute(app.data_root)) + ":" + chat.id));
	if (host.id == uam::execution_hosts::kLocalHostId) return std::filesystem::absolute(app.data_root / "runtime-context" / token);
	return uam::paths::PathFromUtf8(uam::execution_hosts::JoinRemotePath(host.platform,
	    uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, chat)), ".UAM/context/" + token));
}

bool RemoveCliProviderHandoff(AppState& app, const ChatSession& chat, std::string& error, std::stop_token stop_token)
{
	if (chat.provider_handoff_cli_contexts.empty()) return true;
	if (AcpStopInProgress(app, chat.id)) return false;
	if (const CliTerminalState* terminal = FindCliTerminalForChat(app, chat.id); terminal != nullptr && terminal->running) return false;
	const std::string token = uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(uam::paths::Utf8PathString(std::filesystem::absolute(app.data_root)) + ":" + chat.id));
	for (const ProviderHandoffCliContext& location : chat.provider_handoff_cli_contexts)
	{
		if (stop_token.stop_requested()) return false;
		const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, location.execution_host_id);
		if (host == nullptr || location.connection_identity != ContextConnectionIdentity(*host))
		{
			error = "Provider context cleanup is waiting for its original execution host configuration.";
			return false;
		}
		const std::filesystem::path directory = uam::paths::PathFromUtf8(location.directory);
		if (uam::paths::Utf8PathString(directory.filename()) != token) return false;
		if (host->id == uam::execution_hosts::kLocalHostId)
		{
			if (directory != std::filesystem::absolute(app.data_root / "runtime-context" / token)) return false;
			if (!uam::provider_native_context::RemoveOwnedContext(directory, false, error)) return false;
			continue;
		}
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
		    *host);
		if (!client.Connect(&error, stop_token) || !client.SupportsProviderNativeContext()) return false;
		if (!client.RemoveProviderContext(directory, &error, stop_token)) return false;
	}
	return true;
}

static bool IsLocalHostId(const std::string& host_id)
{
	return host_id.empty() || host_id == uam::execution_hosts::kLocalHostId;
}

StagedAttachmentReferences CollectStagedAttachmentReferences(const AppState& app, const std::vector<ChatSession>& survivors)
{
	namespace discard = uam::staged_attachment_discard;
	constexpr std::string_view root = ".UAM/attachments/";
	StagedAttachmentReferences references;
	const auto note = [&](const std::string& path, const std::string& referring_chat_id)
	{
		const std::string portable = discard::Portable(path);
		if (!portable.starts_with(root)) return;
		const std::string owner = portable.substr(root.size(), portable.find('/', root.size()) - root.size());
		if (owner != referring_chat_id && discard::IsStagedCopyPath(portable, owner)) references.names_by_chat_id[owner].insert(portable.substr(root.size() + owner.size() + 1));
	};
	const auto note_prompts = [&](const auto& prompts, const std::string& chat_id)
	{
		for (const auto& prompt : prompts)
			for (const MessageAttachment& attachment : prompt.attachments) note(attachment.path, chat_id);
	};
	for (const std::vector<ChatSession>* chats : {&survivors, &app.excluded_provider_chats})
		for (const ChatSession& chat : *chats)
		{
			for (const std::string& linked : chat.linked_files)
			{
				references.linked_files.insert(linked);
				note(linked, chat.id);
			}
			for (const Message& message : std::as_const(chat.messages))
				for (const MessageAttachment& attachment : message.attachments) note(attachment.path, chat.id);
			note_prompts(chat.acp_queued_prompts, chat.id);
		}
	// Input still queued in another running session counts, as it does when a chip is removed.
	for (const auto& session : app.acp_sessions)
		if (session != nullptr) note_prompts(session->queued_user_prompts, session->chat_id);
	return references;
}

// Staged copies live at <workspace>/.UAM/attachments/<chat id>/<file>. A branch inherits its
// parent's paths, so any such copy stays while a surviving chat still references it.
static std::vector<std::string> AttachmentCopiesToRemove(const AppState& app, const ChatSession& chat, const StagedAttachmentReferences& kept)
{
	std::vector<std::string> copies;
	const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id);
	if (!IsLocalHostId(chat.execution_host_id) && host == nullptr) return copies;
	constexpr std::string_view root = ".UAM/attachments/";
	const std::string workspace = uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, chat));
	if (workspace.empty()) return copies;
	for (const std::string& linked : chat.linked_files)
	{
		std::string portable = linked;
		std::ranges::replace(portable, '\\', '/');
		const std::size_t folder_end = portable.find('/', root.size());
		if (!portable.starts_with(root) || folder_end == std::string::npos || portable.find('/', folder_end + 1) != std::string::npos ||
		    portable.find("/../") != std::string::npos || portable.ends_with("/..")) continue;
		if (kept.linked_files.contains(linked)) continue;
		// An image attached before the first send also has its original copy in the source checkout.
		for (const std::string& root : {workspace, uam::paths::PreIsolationWorkspaceDirectory(app, chat)})
			if (!root.empty())
				copies.push_back(IsLocalHostId(chat.execution_host_id)
				    ? uam::paths::Utf8PathString(uam::paths::PathFromUtf8(root) / uam::paths::PathFromUtf8(portable))
				    : uam::execution_hosts::JoinRemotePath(host->platform, root, portable));
	}
	return copies;
}

// The chat's own staging folder is swept whole, unsent copies included, except names a surviving chat still references.
// A sweep is one intent entry, {"sweep": absolute folder, "keep": [names]}, beside the listed copies.
static void AppendAttachmentFolderSweeps(const AppState& app, const ChatSession& chat, const StagedAttachmentReferences& kept, std::vector<std::string>& entries)
{
	namespace discard = uam::staged_attachment_discard;
	const bool local = IsLocalHostId(chat.execution_host_id);
	const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id);
	if (chat.id.empty() || (!local && host == nullptr)) return;
	const std::string prefix = ".UAM/attachments/" + chat.id + "/";
	const auto names = kept.names_by_chat_id.find(chat.id);
	const std::set<std::string> keep = names == kept.names_by_chat_id.end() ? std::set<std::string>{} : names->second;
	bool named = discard::ExchangeUnsent(chat.id, discard::Unsent::AnyForChat);
	const auto note = [&](const std::string& path) { named = named || discard::IsStagedCopyPath(discard::Portable(path), chat.id); };
	for (const std::string& linked : chat.linked_files) note(linked);
	for (const Message& message : std::as_const(chat.messages))
		for (const MessageAttachment& attachment : message.attachments) note(attachment.path);
	for (const auto& prompt : chat.acp_queued_prompts)
		for (const MessageAttachment& attachment : prompt.attachments) note(attachment.path);
	for (const std::string& root : {uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, chat)), uam::paths::PreIsolationWorkspaceDirectory(app, chat)})
	{
		if (root.empty()) continue;
		const std::string folder = local ? uam::paths::Utf8PathString(uam::paths::PathFromUtf8(root) / ".UAM" / "attachments" / uam::paths::PathFromUtf8(chat.id))
		                                 : uam::execution_hosts::JoinRemotePath(host->platform, root, prefix.substr(0, prefix.size() - 1));
		std::error_code ignored;
		// ponytail: an SSH host is reached only for a chat that staged a copy this run or named one; a copy staged in an
		// earlier run and never sent stays on that host. Contacting every deleted SSH chat's host is the upgrade.
		if (local ? !std::filesystem::is_directory(uam::paths::PathFromUtf8(folder), ignored) : !named) continue;
		entries.push_back(nlohmann::json{{"sweep", folder}, {"keep", keep}}.dump());
	}
}

static std::optional<std::pair<std::string, std::set<std::string>>> FolderSweep(const std::string& entry)
{
	if (!entry.starts_with('{')) return std::nullopt;
	const nlohmann::json sweep = nlohmann::json::parse(entry, nullptr, false);
	if (!sweep.is_object() || !sweep.contains("sweep") || !sweep["sweep"].is_string() || !sweep.contains("keep") || !sweep["keep"].is_array()) return std::nullopt;
	std::set<std::string> keep;
	for (const nlohmann::json& name : sweep["keep"]) if (name.is_string()) keep.insert(name.get<std::string>());
	return std::pair{sweep["sweep"].get<std::string>(), std::move(keep)};
}

bool CliProviderContextInUse(AppState& app, const ChatSession& chat)
{
	if (chat.provider_handoff_cli_contexts.empty()) return false;
	if (AcpStopInProgress(app, chat.id)) return true;
	const CliTerminalState* terminal = FindCliTerminalForChat(app, chat.id);
	return terminal != nullptr && terminal->running;
}

bool StageCliProviderContextCleanup(AppState& app, const ChatSession& chat, const std::vector<ChatSession>& survivors)
{
	return !CliProviderContextInUse(app, chat) && StageDeletedChatContextCleanup(app, chat, CollectStagedAttachmentReferences(app, survivors));
}

bool StageDeletedChatContextCleanup(const AppState& app, const ChatSession& chat, const StagedAttachmentReferences& kept)
{
	std::vector<std::string> copies = AttachmentCopiesToRemove(app, chat, kept);
	AppendAttachmentFolderSweeps(app, chat, kept, copies);
	if (chat.provider_handoff_cli_contexts.empty() && copies.empty()) return true;
	ChatSession intent;
	intent.id = chat.id;
	intent.provider_id = chat.provider_id;
	intent.provider_handoff_cli_contexts = chat.provider_handoff_cli_contexts;
	intent.execution_host_id = chat.execution_host_id;
	intent.linked_files = std::move(copies);
	return ChatRepository::SaveChat(app.data_root / "runtime-context-cleanup", intent);
}

static bool RemoveAttachmentCopies(const AppState& app, const ChatSession& intent, std::string& error, std::stop_token stop_token)
{
	if (intent.linked_files.empty()) return true;
	if (IsLocalHostId(intent.execution_host_id))
	{
		for (const std::string& copy : intent.linked_files)
		{
			if (const auto sweep = FolderSweep(copy))
			{
				std::size_t left = 0;
				if (!uam::staged_attachment_folder::Sweep(uam::paths::PathFromUtf8(sweep->first), sweep->second, left) || left != 0)
					LogCliDiagnosticEvent(app, "provider_context_cleanup", "attachment_copy_left", nullptr, "chat_id=" + intent.id);
				continue;
			}
			const std::filesystem::path path = uam::paths::PathFromUtf8(copy);
			std::error_code remove_error;
			(void)uam::paths::RemoveFileNoThrow(path, &remove_error);
			if (remove_error)
				LogCliDiagnosticEvent(app, "provider_context_cleanup", "attachment_copy_left", nullptr, "chat_id=" + intent.id);
			std::error_code ignored;
			std::filesystem::remove(path.parent_path(), ignored); // Fails while other files remain.
		}
		return true;
	}
	// ponytail: a removed host, or a removal the reached host refuses, leaves the copy without a retry.
	const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, intent.execution_host_id);
	if (host == nullptr) return true;
	uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, *host);
	if (!client.Connect(&error, stop_token)) return false;
	for (std::size_t index = 0; index < intent.linked_files.size(); ++index)
	{
		std::string remove_error;
		if (const auto sweep = FolderSweep(intent.linked_files[index]))
		{
			std::size_t left = 0;
			// A helper from before the sweep refuses the request; its listed copies above are still removed.
			if (client.SweepChatAttachments("chat-delete-" + std::to_string(index), uam::paths::PathFromUtf8(sweep->first), sweep->second, left, &remove_error) && left == 0) continue;
			if (!client.IsConnected()) { error = remove_error; return false; }
			LogCliDiagnosticEvent(app, "provider_context_cleanup", "attachment_copy_left", nullptr, "chat_id=" + intent.id + ", " + (remove_error.empty() ? "entries left: " + std::to_string(left) : remove_error));
			continue;
		}
		if (client.RemoveFile("chat-delete-" + std::to_string(index), uam::paths::PathFromUtf8(intent.linked_files[index]), &remove_error)) continue;
		if (!client.IsConnected()) { error = remove_error; return false; }
		LogCliDiagnosticEvent(app, "provider_context_cleanup", "attachment_copy_left", nullptr, "chat_id=" + intent.id + ", " + remove_error);
	}
	return true;
}

void RetryCliProviderContextCleanup(AppState& app, double now_s)
{
	if (app.provider_context_cleanup_worker != nullptr)
	{
		if (app.provider_context_cleanup_finished == nullptr || !app.provider_context_cleanup_finished->load()) return;
		app.provider_context_cleanup_worker.reset();
		app.provider_context_cleanup_finished.reset();
	}
	if (now_s < app.provider_context_cleanup_not_before_s) return;
	app.provider_context_cleanup_not_before_s = now_s + 30.0;
	std::error_code existence_error;
	if (!std::filesystem::exists(app.data_root / "runtime-context-cleanup" / "chats", existence_error) || existence_error) return;
	app.provider_context_cleanup_finished = std::make_shared<std::atomic<bool>>(false);
	const std::shared_ptr<std::atomic<bool>> finished = app.provider_context_cleanup_finished;
	app.provider_context_cleanup_worker = std::make_unique<std::jthread>(
	    [data_root = app.data_root, settings = app.settings, finished](std::stop_token stop)
	    {
		    AppState cleanup;
		    cleanup.data_root = data_root;
		    cleanup.settings = settings;
		    const std::filesystem::path pending_root = data_root / "runtime-context-cleanup";
		    try
		    {
		    for (const ChatSession& intent : ChatRepository::LoadLocalChats(pending_root))
		    {
			    if (stop.stop_requested()) break;
			    std::string error;
			    if (RemoveCliProviderHandoff(cleanup, intent, error, stop) && RemoveAttachmentCopies(cleanup, intent, error, stop))
			    {
				    // The repository logs the delete outcome, including failure.
				    (void)ChatRepository::DeleteChatStorageFiles(pending_root, intent.id, "context_cleanup_intent");
			    }
			    else LogCliDiagnosticEvent(cleanup, "provider_context_cleanup", "pending", nullptr, "chat_id=" + intent.id + ", " + error);
		    }
		    }
		    catch (...)
		    {
			    LogCliDiagnosticEvent(cleanup, "provider_context_cleanup", "pending", nullptr, "Context cleanup failed; its durable intent is retained.");
		    }
		    finished->store(true);
	    });
}

/// <summary>`agent_context` is a custom agent's instructions for the provider's context file route, written ahead of any handoff.</summary>
bool PrepareCliProviderConversation(AppState& app, ChatSession& chat, const ExecutionHost& host,
    std::vector<std::string>& argv, std::vector<std::pair<std::string, std::string>>& environment,
    std::string& launch_channel, std::string& error, std::stop_token stop_token, const std::string& configuration_directory, const nlohmann::json& native_servers,
    std::string_view agent_context = {})
{
	launch_channel.clear();
	if (!PrepareUnboundCodexHistory(app, chat, argv, error, stop_token)) return false;
	if (stop_token.stop_requested()) { error = "Provider context preparation was cancelled."; return false; }
	const bool replay_handoff = !chat.provider_handoff_context.empty() && !ReusesCodexHandoffSession(chat);
	if (!replay_handoff && agent_context.empty()) return true;
	const bool remote = host.id != uam::execution_hosts::kLocalHostId;
	const std::filesystem::path workspace = uam::paths::ResolveWorkspaceRootPath(app, chat);
	const std::string requested_directory = uam::paths::Utf8PathString(CliProviderContextDirectory(app, chat, host));
	std::string directory = requested_directory;
	std::string snapshot;
	if (!agent_context.empty())
		snapshot = std::string(uam::provider_setup::kAgentInstructionsIntro) + "\n\n" + std::string(agent_context) + "\n\n";
	if (replay_handoff) snapshot += "Use the saved conversation below as context. Do not repeat its tool actions.\n\n" + chat.provider_handoff_context;
	std::unique_ptr<uam::remote::RunnerClient> client;
	if (remote)
	{
		client = std::make_unique<uam::remote::RunnerClient>(PlatformServicesFactory::Instance().process_service,
		    host);
		if (!client->Connect(&error, stop_token)) return false;
		if (!client->SupportsProviderNativeContext())
		{
			error = "Update the remote runner before carrying provider context into CLI View.";
			return false;
		}
		std::filesystem::path chosen;
		if (!client->ProviderContextLocation(uam::paths::PathFromUtf8(directory), chosen, &error, stop_token)) return false;
		directory = uam::paths::Utf8PathString(chosen);
	}
	const std::string context_path = uam::execution_hosts::JoinRemotePath(host.platform, directory, "conversation.md");
	const auto stage = [&](const std::string& path, const std::string& content)
	{
		if (stop_token.stop_requested()) { error = "Provider context preparation was cancelled."; return false; }
		if (client != nullptr) return client->UploadFile("context-" + PlatformServicesFactory::Instance().process_service.GenerateUuid(), uam::paths::PathFromUtf8(path), content, &error, stop_token);
		if (uam::io::WriteTextFile(uam::paths::PathFromUtf8(path), content)) return true;
		error = "Could not save provider conversation context; retry when storage is available.";
		return false;
	};
	// Cleanup records the requested folder, which the helper maps to where the context actually went.
	const ProviderHandoffCliContext location{host.id, requested_directory, ContextConnectionIdentity(host)};
	if (!uam::ranges::Contains(chat.provider_handoff_cli_contexts, location))
	{
		chat.provider_handoff_cli_contexts.push_back(location);
		if (!ChatRepository::SaveChat(app.data_root, chat))
		{
			chat.provider_handoff_cli_contexts.pop_back();
			error = "Could not save provider context cleanup information.";
			return false;
		}
	}
	if (client != nullptr)
	{
		if (!client->PrepareProviderContext(uam::paths::PathFromUtf8(directory), &error, stop_token)) return false;
	}
	else if (!uam::provider_native_context::PrepareOwnedContext(uam::paths::PathFromUtf8(directory), error)) return false;
	if (!stage(context_path, snapshot)) return false;
	// Only an exact included provider id stages context; an alias or unknown id keeps this refusal.
	// Codex imports the snapshot into owned native thread history on the executing host, and OpenCode
	// reads it through its configuration environment, so both keep the runtime's empty default.
	if (!uam::provider_ids::IsKnownCliProviderId(chat.provider_id)) { error = "The selected provider does not support conversation context files."; return false; }
	const ProviderCliHandoffStaging staging{host.platform, directory, context_path, snapshot, stage};
	if (!ProviderRuntimeRegistry::ResolveById(chat.provider_id).StageCliHandoffContext(staging, argv, error)) return false;
	if (!remote) return uam::provider_native_context::ConfigureEnvironment(chat.provider_id, uam::paths::PathFromUtf8(directory), environment, error, workspace, false, &PlatformServicesFactory::Instance().process_service, &argv, stop_token);
	// Preserve the terminal proxy's environment trust gate: only its private leased handoff carries overrides.
	launch_channel = "terminal-context-" + PlatformServicesFactory::Instance().process_service.GenerateUuid();
	if (!client->OpenChannel(launch_channel, &error, false, 60000, stop_token)) return false;
	if (!client->WriteChannel(launch_channel, "desktopToRemote", uam::remote::BuildProcessProxySpec("terminal", workspace, argv, environment, false, {}, 0, 0, chat.provider_id, directory, configuration_directory.empty() ? "" : chat.provider_id, configuration_directory, native_servers), &error, stop_token))
	{
		if (!stop_token.stop_requested()) (void)client->CloseChannel(launch_channel, nullptr, stop_token);
		launch_channel.clear();
		return false;
	}
	return true;
}

/// <summary>Terminal handoff remains unavailable; managed configuration uses private additional directories.</summary>
static bool ValidateAntigravityTerminalConfiguration(const ChatSession& chat, std::string& error)
{
	if (!uam::provider_ids::IsCliProviderAliasOf(chat.provider_id, uam::provider_ids::kAntigravityCli)) return true;
	if (!chat.provider_handoff_context.empty())
	{
		error = "Antigravity's terminal cannot import another provider's chat; start or resume an Antigravity chat.";
		return false;
	}
	return true;
}

bool PrepareConfiguredCliProviderHandoff(AppState& app, ChatSession& chat, const ExecutionHost& host,
    std::vector<std::string>& argv, std::vector<std::pair<std::string, std::string>>& environment,
    std::string& launch_channel, std::string& error, std::stop_token stop_token, const nlohmann::json& native_servers,
    const CliViewAgent& agent, const std::string& memory_level, std::filesystem::path* installed_directory = nullptr)
{
	if (!ValidateAntigravityTerminalConfiguration(chat, error)) return false;
	if (!PrepareUnboundCodexHistory(app, chat, argv, error, stop_token)) return false;
	const std::filesystem::path workspace = uam::paths::ResolveWorkspaceRootPath(app, chat);
	ProviderConfigurationBundle bundle;
	AppSettings settings = app.settings;
	if (!native_servers.empty() && !settings.central_provider_configuration.enabled)
	{
		settings.central_provider_configuration = {};
		settings.central_provider_configuration.enabled = true;
		// A control-only launch still honours the saved discovery choice; do not copy shared resources.
		for (const ProviderMcpOverride& entry : app.settings.central_provider_configuration.mcp_overrides)
			if (entry.is_preference && entry.server_id == uam::central_configuration::kOpenCodeProgressiveMcpSetting)
				settings.central_provider_configuration.mcp_overrides.push_back(entry);
	}
	// Without Central Setup, which already installs the selected agent's instructions, the provider carries them
	// itself or CLI View is refused; they are never dropped. Codex's argv route precedes setup's fold below.
	std::string agent_context;
	if (!StageCliViewAgent(settings, chat, host, false, agent, argv, agent_context, error)) return false;
	// Setup sees this chat alone, so a copy carries the level in force; the chat itself is saved and keeps its choice.
	ChatSession launch_chat = chat;
	launch_chat.memory_level = memory_level;
	launch_chat.memory_enabled = uam::memory_levels::IsEnabled(memory_level);
	std::shared_lock<std::shared_mutex> setup_copy;
	if (!PrepareProviderConfiguration(app.data_root, settings, launch_chat, host, workspace, bundle, error, agent.instructions.empty() ? nullptr : &agent.instructions,
	                                 CheckedProviderConfigurationVersion(app, chat.provider_id, host), false, false, &setup_copy)) return false;
	// Installing on an SSH host can take minutes; its copy was just used, so upkeep leaves it alone without the lock.
	if (host.id != uam::execution_hosts::kLocalHostId) setup_copy = {};
	if (installed_directory) *installed_directory = bundle.local_directory;
	std::filesystem::path target;
	std::unique_ptr<uam::remote::RunnerClient> client;
	if (!bundle.local_directory.empty() && host.id != uam::execution_hosts::kLocalHostId)
	{
		client = std::make_unique<uam::remote::RunnerClient>(PlatformServicesFactory::Instance().process_service,
		    host);
		if (!client->ProviderConfigurationLocation(bundle.local_directory, workspace, target, &error, stop_token)) return false;
		if (!client->InstallProviderConfiguration(bundle.local_directory, target, &error, stop_token)) return false;
	}
	if (!PrepareCliProviderConversation(app, chat, host, argv, environment, launch_channel, error, stop_token, uam::paths::Utf8PathString(target), native_servers, agent_context)) return false;
	if (bundle.local_directory.empty() && (host.id == uam::execution_hosts::kLocalHostId || environment.empty() || !launch_channel.empty()))
		return true;
	if (host.id == uam::execution_hosts::kLocalHostId)
		return uam::provider_setup::Apply(chat.provider_id, bundle.local_directory, workspace, argv, environment, error, native_servers);
	if (launch_channel.empty())
	{
		if (!client)
			client = std::make_unique<uam::remote::RunnerClient>(PlatformServicesFactory::Instance().process_service, host);
		launch_channel = "terminal-configuration-" + PlatformServicesFactory::Instance().process_service.GenerateUuid();
		if (!client->OpenChannel(launch_channel, &error, false, 60000, stop_token)) return false;
		if (!client->WriteChannel(launch_channel, "desktopToRemote", uam::remote::BuildProcessProxySpec("terminal", workspace, argv, environment, false, {}, 0, 0, {}, {}, target.empty() ? "" : chat.provider_id, uam::paths::Utf8PathString(target), native_servers), &error, stop_token))
		{
			if (!stop_token.stop_requested()) (void)client->CloseChannel(launch_channel, nullptr, stop_token);
			launch_channel.clear();
			return false;
		}
	}
	return true;
}

bool PrepareCliProviderHandoff(AppState& app, ChatSession& chat, const ExecutionHost& host,
    std::vector<std::string>& argv, std::vector<std::pair<std::string, std::string>>& environment,
    std::string& launch_channel, std::string& error, std::stop_token stop_token)
{
	CliViewAgent agent;
	if (!ResolveCliViewAgent(app, chat, agent, error)) return false;
	return PrepareConfiguredCliProviderHandoff(app, chat, host, argv, environment, launch_channel, error, stop_token, nlohmann::json::array(), agent, uam::memory_policy::Resolve(app, chat));
}

// The worker uses a private snapshot. Only the UI owner registers durable cleanup metadata.
static bool PrepareCliProviderHandoffAsyncImpl(AppState& app, CliTerminalState& terminal, ChatSession& chat, const ExecutionHost& host,
    std::vector<std::string>& argv, std::vector<std::pair<std::string, std::string>>& environment,
    std::string& launch_channel, std::string& error, bool history_prepared = false)
{
	if (!ValidateAntigravityTerminalConfiguration(chat, error)) return false;
	if (terminal.context_preparation == nullptr)
	{
		for (const CliContextPreparationTask& task : app.cli_context_preparation_tasks)
		{
			if (task.state->chat_id == chat.id && !task.state->finished.load())
			{
				error = "Previous provider context preparation is stopping; retry opening the terminal.";
				return false;
			}
		}
	}
	// A custom agent is captured when preparation starts; its provider route decides whether a context folder is staged.
	CliViewAgent agent;
	bool stages_agent_context = false;
	if (terminal.context_preparation == nullptr)
	{
		if (!ResolveCliViewAgent(app, chat, agent, error)) return false;
		std::vector<std::string> probe_argv = argv;
		std::string agent_context;
		if (!StageCliViewAgent(app.settings, chat, host, chat.uam_control_enabled, agent, probe_argv, agent_context, error)) return false;
		stages_agent_context = !agent_context.empty();
	}
	const bool launch_option_override = (ProviderRuntimeRegistry::ResolveById(chat.provider_id).ModelOptionsRequireRestart() && !chat.reasoning_effort.empty()) || (uam::provider_ids::IsCliProviderAliasOf(chat.provider_id, uam::provider_ids::kClaudeCli) && (chat.service_tier == "fast" || chat.service_tier_explicit)) ||
	    ShouldEnableOpenCodeV1ProgressiveMcp(app.settings.central_provider_configuration, chat.provider_id, host.id, CheckedProviderConfigurationVersion(app, chat.provider_id, host));
	const bool prepare_history = NeedsUnboundCodexHistory(chat, argv) || (!chat.messages_loaded && !chat.provider_handoff_context.empty());
	if (chat.messages_loaded && !chat.provider_handoff_context.empty() &&
	    !ReusesCodexHandoffSession(chat) &&
	    !ValidateProviderHandoffContext(chat, chat.messages.size(), &error)) return false;
	const ProviderHandoffCliContext location{host.id,
	    uam::paths::Utf8PathString(CliProviderContextDirectory(app, chat, host)), ContextConnectionIdentity(host)};
	const bool prepare_cleanup = !chat.messages_loaded && (!chat.provider_handoff_context.empty() || stages_agent_context) &&
	    !uam::ranges::Contains(chat.provider_handoff_cli_contexts, location);
	if (!launch_option_override && !uam::execution_hosts::HasInstructions(host) && terminal.context_preparation == nullptr && (host.id == uam::execution_hosts::kLocalHostId || environment.empty()) && (!prepare_history || history_prepared) && !uam::central_configuration::McpEnabled(app.settings.central_provider_configuration, chat.provider_id, host.id, "shared-setup", app.settings.central_provider_configuration.enabled) && uam::mcp_server_config::SelectForWorkspace(uam::host_scoped_settings::McpServers(app.settings, host.id), uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, chat)), host.id).empty() && (chat.workspace_source_directory.empty() || uam::mcp_server_config::SelectForWorkspace(uam::host_scoped_settings::McpServers(app.settings, host.id), chat.workspace_source_directory, host.id).empty()) && !chat.uam_control_enabled && agent.instructions.empty() && (chat.provider_handoff_context.empty() || ReusesCodexHandoffSession(chat)))
		return true;
	const std::function<std::string()> capture_baseline = [&]() { return nlohmann::json::array({chat.id, chat.provider_id, uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, chat)), ContextConnectionIdentity(host), host.instruction_file, host.instruction_text ? nlohmann::json(*host.instruction_text) : nlohmann::json(nullptr), chat.uam_control_enabled, chat.uam_agent_id, chat.provider_handoff_context, chat.native_session_id, chat.provider_handoff_session_id, ChatRepository::ChatMetadataFingerprint(app.data_root, chat), uam::memory_policy::Resolve(app, chat), chat.model_id, chat.reasoning_effort, chat.service_tier, chat.service_tier_explicit, CheckedProviderConfigurationVersion(app, chat.provider_id, host), argv, environment, uam::central_configuration::Serialize(app.settings.central_provider_configuration), uam::mcp_server_config::Serialize(uam::host_scoped_settings::McpServers(app.settings, host.id))}).dump(); };
	const std::string baseline = capture_baseline();
	if (terminal.context_preparation != nullptr)
	{
		const std::shared_ptr<CliContextPreparation> state = terminal.context_preparation;
		const bool finished = state->finished.load();
		if (state->baseline != baseline || state->cancellation.stop_requested() ||
		    (finished && ((chat.messages_loaded && chat.messages != state->baseline_messages) ||
		                  ChatRepository::ChatStorageRevision(app.data_root, chat.id) != state->storage_revision)))
		{
			state->cancellation.request_stop();
			terminal.context_preparation.reset();
			error = "The chat changed while provider context was preparing; retry opening the terminal.";
			return false;
		}
		if (!finished) return false;
		terminal.context_preparation.reset();
		error = state->error;
		if (!state->succeeded)
		{
			if (terminal.uam_control_session != nullptr) UamControlService::RevokeForSession(app, *terminal.uam_control_session);
			terminal.uam_control_session.reset();
			terminal.uam_control_relay.reset();
			if (error.empty()) error = "Provider context preparation failed; retry opening the terminal.";
			return false;
		}
		// Admit prepared cleanup metadata before any native files or remote channels can be staged.
		if (state->history_preparation)
		{
			if (state->prepared_chat_save && !ChatRepository::PublishPreparedChatSave(state->prepared_chat_save, true, &chat))
			{
				error = "Could not save provider context cleanup information.";
				return false;
			}
			chat.provider_handoff_context = state->prepared_context;
			if (state->prepared_chat_save)
			{
				const ProviderHandoffCliContext location{host.id,
				    uam::paths::Utf8PathString(CliProviderContextDirectory(app, chat, host)), ContextConnectionIdentity(host)};
				if (!uam::ranges::Contains(chat.provider_handoff_cli_contexts, location)) chat.provider_handoff_cli_contexts.push_back(location);
			}
			return PrepareCliProviderHandoffAsyncImpl(app, terminal, chat, host, argv, environment, launch_channel, error, true);
		}
		terminal.provider_configuration_directory = state->provider_configuration_directory;
		if (terminal.uam_control_session != nullptr)
		{
			terminal.uam_control_session->provider_configuration_directory = state->provider_configuration_directory;
			for (UamControlCapability& capability : app.uam_control_capabilities)
				if (capability.id == terminal.uam_control_session->uam_control_capability_id) capability.provider_configuration_directory = state->provider_configuration_directory;
		}
		argv = state->argv;
		if (chat.provider_id == uam::provider_ids::kCodexCli && host.id == uam::execution_hosts::kLocalHostId && !chat.provider_handoff_context.empty() && !ReusesCodexHandoffSession(chat))
		{
			const std::vector<std::string>::const_iterator resume = std::find(argv.cbegin() + 1, argv.cend(), "resume");
			if (resume == argv.cend() || resume + 1 == argv.cend() || !uam::uuid::IsCanonicalUuid(*(resume + 1))) return false;
			const std::string previous_identity = chat.native_session_id;
			const std::string previous_handoff = chat.provider_handoff_session_id;
			const bool previous_reset_pending = chat.native_session_reset_pending;
			chat.LinkNativeSessionId(*(resume + 1));
			chat.provider_handoff_session_id = chat.native_session_id;
			if (!state->prepared_chat_save || !ChatRepository::PublishPreparedChatSave(state->prepared_chat_save, true, &chat))
			{
				chat.native_session_id = previous_identity;
				chat.provider_handoff_session_id = previous_handoff;
				chat.native_session_reset_pending = previous_reset_pending;
				error = "Could not save the imported Codex session; retry opening the terminal.";
				return false;
			}
			terminal.attached_session_id = chat.native_session_id;
			app.resolved_native_sessions_by_chat_id[chat.id] = chat.native_session_id;
		}
		environment = state->environment;
		launch_channel = state->channel;
		return true;
	}
	if (!prepare_history && !prepare_cleanup && (!chat.provider_handoff_context.empty() || stages_agent_context) && !uam::ranges::Contains(chat.provider_handoff_cli_contexts, location))
	{
		chat.provider_handoff_cli_contexts.push_back(location);
		if (!ChatRepository::SaveChat(app.data_root, chat))
		{
			chat.provider_handoff_cli_contexts.pop_back();
			error = "Could not save provider context cleanup information.";
			return false;
		}
	}
	const std::optional<std::string> storage_revision = ChatRepository::ChatStorageRevision(app.data_root, chat.id);
	if (!storage_revision)
	{
		error = "Could not validate saved provider conversation history.";
		return false;
	}
	const std::shared_ptr<CliContextPreparation> state = std::make_shared<CliContextPreparation>();
	state->storage_revision = *storage_revision;
	state->baseline = capture_baseline();
	state->history_preparation = (prepare_history || prepare_cleanup) && !history_prepared;
	if (chat.messages_loaded) state->baseline_messages = chat.messages;
	state->chat_id = chat.id;
	state->argv = argv;
	state->environment = environment;
	terminal.context_preparation = state;
	nlohmann::json native_servers = nlohmann::json::array();
	if (!state->history_preparation && chat.uam_control_enabled)
	{
		nlohmann::json server;
		if (!UamControlService::PrepareTerminalMcpServer(app, terminal, chat, server, error))
		{ terminal.context_preparation.reset(); return false; }
		if (host.id != uam::execution_hosts::kLocalHostId)
		{
			const std::string channel = "terminal-control-" + PlatformServicesFactory::Instance().process_service.GenerateUuid();
			std::vector<std::string> control_argv{server["command"].get<std::string>()};
			for (const nlohmann::json& argument : server["args"]) control_argv.push_back(argument.get<std::string>());
			uam::provider_setup::Environment control_environment;
			for (const nlohmann::json& entry : server["env"]) control_environment.emplace_back(entry["name"].get<std::string>(), entry["value"].get<std::string>());
			const std::string spec = uam::remote::BuildProcessProxySpec(channel, uam::paths::PathFromUtf8(control_argv.front()).parent_path(), control_argv, control_environment);
			terminal.uam_control_relay = std::make_unique<std::jthread>([host, spec](std::stop_token stop) {
				uam::remote::RunLocalMcpRelayFromSpec(stop, host.ssh_alias, host.platform, host.runner_version, host.runner_directory, host.runner_protocol_version, spec);
			});
			server = uam::remote::BuildRemoteMcpServer(channel, host.platform, host.runner_version, host.runner_directory, host.runner_protocol_version);
		}
		native_servers.push_back(std::move(server));
	}
	CliContextPreparationTask task;
	task.state = state;
	task.worker = std::make_unique<std::jthread>(
		[state, data_root = app.data_root, settings = app.settings, folders = app.folders, snapshot = chat, host, native_servers, agent, memory_level = uam::memory_policy::Resolve(app, chat), stages_agent_context, checked_versions = app.runtime_cli_versions_by_provider_id](std::stop_token stop) mutable
		{
			std::stop_callback cancel(stop, [state]() { state->cancellation.request_stop(); });
			AppState isolated;
			isolated.data_root = data_root;
			isolated.settings = settings;
			isolated.folders = folders;
			isolated.runtime_cli_versions_by_provider_id = std::move(checked_versions);
			try
			{
				if (state->history_preparation)
				{
					state->succeeded = PrepareUnboundCodexHistory(isolated, snapshot, state->argv, state->error, state->cancellation.get_token());
					if (state->succeeded)
					{
						state->prepared_context = snapshot.provider_handoff_context;
						if (!snapshot.provider_handoff_context.empty() || stages_agent_context)
						{
							const ProviderHandoffCliContext location{host.id, uam::paths::Utf8PathString(CliProviderContextDirectory(isolated, snapshot, host)), ContextConnectionIdentity(host)};
							if (!uam::ranges::Contains(snapshot.provider_handoff_cli_contexts, location))
								snapshot.provider_handoff_cli_contexts.push_back(location);
							state->prepared_chat_save = ChatRepository::PrepareChatSave(data_root, snapshot, state->storage_revision);
							state->succeeded = state->prepared_chat_save != nullptr;
						}
					}
				}
				else
					state->succeeded = PrepareConfiguredCliProviderHandoff(isolated, snapshot, host, state->argv, state->environment, state->channel, state->error, state->cancellation.get_token(), native_servers, agent, memory_level, &state->provider_configuration_directory);
				if (state->succeeded && !state->history_preparation && snapshot.provider_id == uam::provider_ids::kCodexCli && host.id == uam::execution_hosts::kLocalHostId && !snapshot.provider_handoff_context.empty() && !ReusesCodexHandoffSession(snapshot))
				{
					const std::vector<std::string>::const_iterator resume = std::find(state->argv.cbegin() + 1, state->argv.cend(), "resume");
					if (resume == state->argv.cend() || resume + 1 == state->argv.cend() || !uam::uuid::IsCanonicalUuid(*(resume + 1)))
						state->succeeded = false;
					else
					{
						snapshot.LinkNativeSessionId(*(resume + 1));
						snapshot.provider_handoff_session_id = snapshot.native_session_id;
						state->prepared_chat_save = ChatRepository::PrepareChatSave(data_root, snapshot, state->storage_revision);
						state->succeeded = state->prepared_chat_save != nullptr;
					}
				}
				if (state->cancellation.stop_requested())
					state->succeeded = false;
			}
			catch (const std::exception& exception)
			{
				state->error = std::string("Provider context preparation failed; retry opening the terminal. ") + uam::provider_setup::ValidText(exception.what());
			}
			catch (...)
			{
				state->error = "Provider context preparation failed; retry opening the terminal.";
			}
			state->finished.store(true);
		});
	app.cli_context_preparation_tasks.push_back(std::move(task));
	return false;
}

bool PrepareCliProviderHandoffAsync(AppState& app, CliTerminalState& terminal, ChatSession& chat, const ExecutionHost& host,
    std::vector<std::string>& argv, std::vector<std::pair<std::string, std::string>>& environment,
    std::string& launch_channel, std::string& error)
{
	return PrepareCliProviderHandoffAsyncImpl(app, terminal, chat, host, argv, environment, launch_channel, error);
}

void RepairCliTerminalIdentityForChat(AppState& app, CliTerminalState& terminal, const ChatSession& chat, const ProviderProfile& provider)
{
	const std::string resume_id = ResolveProviderInteractiveResumeId(app, chat, provider);

	if (terminal.frontend_chat_id != chat.id)
	{
		terminal.frontend_chat_id = chat.id;
	}

	if (CliTerminalAttachedChatId(terminal) != chat.id)
	{
		terminal.attached_chat_id = chat.id;
	}

	const std::string expected_terminal_id = CliTerminalIdForChat(chat.id);
	if (terminal.terminal_id != expected_terminal_id)
	{
		terminal.terminal_id = expected_terminal_id;
	}

	if (CliTerminalAttachedSessionId(terminal) != resume_id)
	{
		terminal.attached_session_id = resume_id;
	}
}

CliTerminalState& EnsureCliTerminalForChat(AppState& app, const ChatSession& chat)
{
	const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
	const std::string resume_id = ResolveProviderInteractiveResumeId(app, chat, provider);
	const bool can_launch_terminal = ProviderSupportsInteractiveTerminal(provider);

	if (CliTerminalState* existing = FindCliTerminalForChat(app, chat.id))
	{
		RepairCliTerminalIdentityForChat(app, *existing, chat, provider);

		if (!can_launch_terminal)
		{
			existing->should_launch = false;
			if (!existing->running)
			{
				MarkCliTerminalDisabled(*existing);
			}
		}

		return *existing;
	}

	auto terminal = std::make_unique<CliTerminalState>();
	terminal->terminal_id = CliTerminalIdForChat(chat.id);
	terminal->frontend_chat_id = chat.id;
	terminal->attached_chat_id = chat.id;
	terminal->attached_session_id = resume_id;
	terminal->should_launch = can_launch_terminal;
	if (!can_launch_terminal)
	{
		MarkCliTerminalDisabled(*terminal);
	}
	app.cli_terminals.push_back(std::move(terminal));
	return *app.cli_terminals.back();
}

void MarkSelectedCliTerminalForLaunch(AppState& app)
{
	ChatSession* selected = ChatDomainService().SelectedChat(app);

	if (selected == nullptr)
	{
		return;
	}

	const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, *selected);
	const std::string unavailable_reason = ProviderInteractiveTerminalUnavailableReason(provider);
	if (!unavailable_reason.empty())
	{
		app.status_line = unavailable_reason;
		return;
	}

	CliTerminalState& terminal = EnsureCliTerminalForChat(app, *selected);

	if (!terminal.last_error.empty())
	{
		return;
	}

	terminal.should_launch = true;
}

} // namespace uam
