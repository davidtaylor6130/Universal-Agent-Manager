#include "app/host_admission_integration.h"
#include "common/utils/diagnostic_log.h"
#include "app/agent_run_scheduler.h"
#include "execution_routing_integration.h"
#include "app/repository_route_match_service.h"
#include "common/config/provider_availability.h"
#include "common/config/host_scoped_settings.h"
#include "common/config/settings_frontend_json.h"

#include "app/chat_domain_service.h"
#include "app/provider_resolution_service.h"
#include "common/chat/chat_repository.h"
#include "common/config/execution_host_config.h"
#include "common/config/central_provider_configuration.h"
#include "common/config/mcp_server_config.h"
#include "common/paths/workspace_root.h"
#include "common/paths/path_utils.h"
#include "common/provider/provider_profile.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/app_time.h"
#include "common/runtime/acp/acp_session_state_helpers.h"
#include "common/runtime/terminal/terminal_chat_sync.h"
#include "common/utils/hash_utils.h"
#include "common/platform/background_thread_priority.h"
#include "common/platform/platform_services.h"
#include "common/utils/time_utils.h"
#include "remote/runner_client.h"
#include "remote/runner_protocol.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <optional>
#include <array>
#include <sstream>

namespace uam
{
	namespace
	{
		std::string ConfigurationIdentity(const std::string& serialized)
		{
			std::uint64_t digest = hashing::kFnv1a64OffsetBasis;
			hashing::UpdateFnv1a64(digest, reinterpret_cast<const unsigned char*>(serialized.data()), serialized.size());
			std::ostringstream output;
			output << std::hex << digest;
			return output.str();
		}

		std::string WorkspaceIdentity(const AppState& app, const std::string& folder_id, const std::string& directory)
		{
			const ChatFolder* folder = ChatDomainService().FindFolderById(app, folder_id);
			if (folder == nullptr) return {};
			const ExecutionHost* host = execution_hosts::Find(app.settings.execution_hosts, folder->execution_host_id);
			if (host == nullptr) return {};
			const std::string normalized = host->id == "local"
			    ? paths::Utf8PathString(paths::PathFromUtf8(directory).lexically_normal())
			    : execution_hosts::NormalizeRemotePath(host->platform, directory);
			return nlohmann::json::array({host->id, folder_id, normalized}).dump();
		}

		ExecutionRoutingAssignment AssignmentForChat(const ChatSession& chat)
		{
			return {chat.id, chat.execution_host_id, chat.routing_assigned_connection_identity,
			    chat.routing_assigned_provider_configuration_identity, chat.folder_id,
			    chat.workspace_worktree_directory.empty() ? chat.workspace_directory : chat.workspace_worktree_directory,
			    chat.routing_mode == "automatic"};
		}

		ExecutionRoutingService& RoutingService(AppState& app)
		{
			if (!app.execution_routing_service) app.execution_routing_service = std::make_shared<ExecutionRoutingService>();
			return *app.execution_routing_service;
		}

		const char* SkipLabel(ExecutionRoutingHostSkip skip)
		{
			switch (skip)
			{
			case ExecutionRoutingHostSkip::Off: return "off";
			case ExecutionRoutingHostSkip::Unreachable: return "unreachable";
			case ExecutionRoutingHostSkip::ProviderUnavailable: return "provider unavailable";
			case ExecutionRoutingHostSkip::Unconfirmed: return "not confirmed";
			case ExecutionRoutingHostSkip::NoMapping: return "no folder";
			case ExecutionRoutingHostSkip::Full: return "full";
			}
			return "unavailable";
		}

		/// One plain line without computer names; the per-computer reasons travel beside it for the interface to name.
		std::string WaitReason(const ExecutionRoutingDecision& decision)
		{
			const ExecutionRoutingHostSkip assigned_skip = decision.skipped.size() == 1 ? decision.skipped.front().reason : ExecutionRoutingHostSkip::Unreachable;
			switch (decision.reason)
			{
			case ExecutionRoutingReason::HostUnavailable:
				return assigned_skip == ExecutionRoutingHostSkip::ProviderUnavailable ? "The provider is not available on this chat's computer." : "This chat's computer is unreachable.";
			case ExecutionRoutingReason::OwnershipChanged: return "The assigned host or provider changed; confirm the provider for this computer in Routing settings to continue.";
			case ExecutionRoutingReason::InconsistentSnapshot: return "This chat's routing is inconsistent; review the chat before retrying.";
			default: break;
			}
			if (!decision.assignment.host_id.empty())
			{
				switch (assigned_skip)
				{
				case ExecutionRoutingHostSkip::Full: return "Waiting for a free slot on this chat's computer.";
				case ExecutionRoutingHostSkip::Off: return "Automatic routing or this chat's computer is turned off.";
				case ExecutionRoutingHostSkip::Unconfirmed: return "Confirm the provider for this chat's computer in Routing settings.";
				case ExecutionRoutingHostSkip::ProviderUnavailable: return "The provider is not available on this chat's computer.";
				default: return "This chat's computer is unreachable.";
				}
			}
			if (decision.skipped.empty()) return "No computer is set up for automatic routing.";
			std::array<std::size_t, 6> counts{};
			for (const ExecutionRoutingSkippedHost& skipped : decision.skipped) ++counts[static_cast<std::size_t>(skipped.reason)];
			std::string summary = "No computer can take this chat yet:";
			const char* separator = " ";
			// Reasons that clear by themselves first, then the ones that need the user.
			for (const ExecutionRoutingHostSkip skip : {ExecutionRoutingHostSkip::Full, ExecutionRoutingHostSkip::Unreachable, ExecutionRoutingHostSkip::Unconfirmed,
			         ExecutionRoutingHostSkip::NoMapping, ExecutionRoutingHostSkip::ProviderUnavailable, ExecutionRoutingHostSkip::Off})
			{
				const std::size_t count = counts[static_cast<std::size_t>(skip)];
				if (count == 0) continue;
				summary += separator + std::to_string(count) + " " + SkipLabel(skip);
				separator = ", ";
			}
			return summary + ".";
		}

		/// Version state is runtime-only, so routing starts the check it waits on. Only a check that never ran or
		/// could not finish is repeated, with a doubling delay up to five minutes: a finished check that found no
		/// usable CLI stands until the user updates or rechecks it.
		void RetryRoutingVersionCheck(AppState& app, const ProviderProfile& provider, const ExecutionHost& host, double now)
		{
			const std::string key = CliProviderVersionStateKey(provider.id, host.id);
			const std::unordered_map<std::string, CliProviderVersionState>::const_iterator known = app.runtime_cli_versions_by_provider_id.find(key);
			const bool known_here = known != app.runtime_cli_versions_by_provider_id.end() && execution_hosts::SameConnection(host, known->second.execution_host);
			if (known_here && known->second.checked && known->second.check_error.empty())
			{
				app.execution_routing_version_check_retry.erase(key);
				return;
			}
			if (app.runtime_cli_version_check_task.running) return;
			std::pair<double, double>& retry = app.execution_routing_version_check_retry[key];
			if (now < retry.first) return;
			// A background check shows no "Checking..." status; its result still replaces the message.
			const std::string message = known_here ? known->second.message : std::string();
			if (!AdmitBackgroundStart(app, "version-check:" + provider.id + "@" + host.id, host.id, false).admitted) return;
			if (!ProviderCliCompatibilityService().StartProviderVersionCheck(app, provider.id, true, host.id)) return;
			app.runtime_cli_version_check_background = true;
			app.runtime_cli_versions_by_provider_id[key].message = message;
			retry.second = retry.second <= 0.0 ? 15.0 : std::min(retry.second * 2.0, 300.0);
			retry.first = now + retry.second;
		}

		RemoteHostProbeOutcome ContactRemoteHost(const ExecutionHost& host, const std::string& session_id, std::stop_token stop)
		{
			remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, host);
			if (!client.Connect(nullptr, stop)) return RemoteHostProbeOutcome::Unreachable;
			if (session_id.empty()) return RemoteHostProbeOutcome::Reachable;
			// The helper looks a session up before it checks the token, so a placeholder token
			// reads existence without renewing, reading or controlling the process.
			client.SetProcessControlToken(session_id, "ownership-probe");
			remote::ProcessPollResult ignored;
			bool missing = false;
			(void)client.PollProcess(session_id, ignored, nullptr, {}, nullptr, nullptr, &missing);
			return missing ? RemoteHostProbeOutcome::SessionMissing : RemoteHostProbeOutcome::Reachable;
		}

		/// Returns a finished contact once, otherwise Pending. A contact that is due starts on its own thread;
		/// each finished one doubles the wait before the next, from 15 seconds up to five minutes.
		RemoteHostProbeOutcome PollRemoteHostProbe(AppState& app, const std::string& key, const ExecutionHost& host, const std::string& session_id, double now)
		{
			std::shared_ptr<RemoteHostProbeTask>& task = app.remote_host_probes[key];
			if (!task) task = std::make_shared<RemoteHostProbeTask>();
			if (task->worker)
			{
				const RemoteHostProbeOutcome outcome = task->outcome.load(std::memory_order_acquire);
				if (outcome == RemoteHostProbeOutcome::Pending) return outcome;
				task->worker.reset();
				// An answer about an earlier host configuration is discarded and asked again.
				if (task->host != host || task->session_id != session_id) { task->retry_at_s = now; return RemoteHostProbeOutcome::Pending; }
				task->delay_s = task->delay_s <= 0.0 ? 15.0 : std::min(task->delay_s * 2.0, 300.0);
				task->retry_at_s = now + task->delay_s;
				return outcome;
			}
			if (now < task->retry_at_s) return RemoteHostProbeOutcome::Pending;
			// One contact per host at a time: a burst of SSH handshakes is dropped by sshd's MaxStartups.
			if (std::ranges::any_of(app.remote_host_probes, [&host](const std::pair<const std::string, std::shared_ptr<RemoteHostProbeTask>>& other)
			    { return other.second && other.second->worker && other.second->host.id == host.id; })) return RemoteHostProbeOutcome::Pending;
			task->host = host;
			task->session_id = session_id;
			task->outcome.store(RemoteHostProbeOutcome::Pending, std::memory_order_release);
			task->worker = std::make_unique<std::jthread>([state = task.get(), probe = app.remote_host_probe](std::stop_token stop)
			{
				uam::platform::LowerCurrentThreadToBackgroundPriority();
				RemoteHostProbeOutcome outcome = RemoteHostProbeOutcome::Unreachable;
				try { outcome = probe ? probe(state->host, state->session_id, stop) : ContactRemoteHost(state->host, state->session_id, stop); }
				catch (...) {}
				state->outcome.store(outcome == RemoteHostProbeOutcome::Pending ? RemoteHostProbeOutcome::Unreachable : outcome, std::memory_order_release);
			});
			return RemoteHostProbeOutcome::Pending;
		}

		/// The one place a helper contact outside a health check restores Ready. Install fences and installs stay as they are.
		bool MarkRemoteHostReachable(AppState& app, const ExecutionHost& observed)
		{
			const std::vector<ExecutionHost>::iterator current = std::ranges::find_if(app.settings.execution_hosts,
			    [&observed](const ExecutionHost& host) { return host.id == observed.id; });
			if (current == app.settings.execution_hosts.end() || current->runner_status != "error" ||
			    !execution_hosts::ApplyHealthObservation(*current, observed, true, uam::time::IsoUtcTimestampNow())) return false;
			app.remote_host_health_changed = true;
			return true;
		}
	}

	namespace
	{
		nlohmann::json ProviderConfigurationFields(const AppState& app, const ProviderProfile& provider, std::string_view host_id)
		{
			return nlohmann::json::array({provider.id, provider.execution_mode, provider.output_mode, provider.interactive_command, provider.structured_protocol, provider.runtime_flags, provider.resume_argument, provider.supports_cli, provider.supports_structured, provider.supports_interactive, provider.supports_resume, provider.history_adapter, provider.prompt_bootstrap, provider.prompt_bootstrap_path, app.settings.provider_extra_flags, central_configuration::Serialize(app.settings.central_provider_configuration), mcp_server_config::Serialize(host_scoped_settings::McpServers(app.settings, host_id)), settings_frontend_json::SerializeProviderChatDefaults({{provider.id, provider_chat_defaults::ForProvider(app.settings, provider.id, host_id)}})});
		}

		nlohmann::json HostInstructionText(const ExecutionHost& host)
		{
			return host.instruction_text ? nlohmann::json(*host.instruction_text) : nlohmann::json(nullptr);
		}

		/// The identities saved before the helper version left the connection and host instructions moved to the
		/// provider half. A saved value equal to one of these proves the configuration it names is unchanged.
		std::string LegacyConnectionIdentity(const ExecutionHost& host)
		{
			return ConfigurationIdentity(nlohmann::json::array({host.id, host.transport, host.ssh_alias, host.platform, host.architecture, host.runner_version, host.runner_protocol_version, host.runner_directory, host.instruction_file, HostInstructionText(host)}).dump());
		}

		std::string LegacyProviderIdentity(const AppState& app, const ProviderProfile& provider, std::string_view host_id)
		{
			return ConfigurationIdentity(ProviderConfigurationFields(app, provider, host_id).dump());
		}

		/// Rewrites a saved pair of identities into the current format when nothing they cover changed. The legacy
		/// connection identity covers the instructions that now sit in the provider half, so the provider half is
		/// carried forward only together with it. Anything else is a real change and still asks the user.
		bool AdoptCurrentIdentityFormat(const AppState& app, const ExecutionHost& host, const ProviderProfile& provider, std::string& connection, std::string& provider_configuration)
		{
			if (connection.empty() || connection != LegacyConnectionIdentity(host)) return false;
			connection = ExecutionRoutingConnectionIdentity(host);
			if (provider_configuration == LegacyProviderIdentity(app, provider, host.id))
				provider_configuration = ExecutionRoutingProviderIdentity(app, provider, host.id);
			return true;
		}

		bool AdoptCurrentIdentityFormat(AppState& app, ChatSession& chat)
		{
			const ExecutionHost* host = execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id);
			const ProviderProfile* provider = ProviderResolutionService().ProviderForChat(app, chat);
			if (chat.routing_identity_current_format || host == nullptr || provider == nullptr) return false;
			// An identity that already matches the current configuration is in the current format, whoever wrote it.
			const bool rewritten = AdoptCurrentIdentityFormat(app, *host, *provider, chat.routing_assigned_connection_identity, chat.routing_assigned_provider_configuration_identity);
			if (!rewritten && chat.routing_assigned_connection_identity != ExecutionRoutingConnectionIdentity(*host)) return false;
			chat.routing_identity_current_format = true;
			return rewritten;
		}
	}

	/// Where the work runs: nothing here changes without the chat possibly being on another machine.
	std::string ExecutionRoutingConnectionConfiguration(const ExecutionHost& host)
	{
		return nlohmann::json::array({host.id, host.transport, host.ssh_alias, host.platform, host.architecture, host.runner_directory}).dump();
	}

	/// What a launch on that host is given, including the host's instructions; it applies at the next launch.
	std::string ExecutionRoutingProviderConfiguration(const AppState& app, const ProviderProfile& provider, std::string_view host_id)
	{
		nlohmann::json fields = ProviderConfigurationFields(app, provider, host_id);
		const ExecutionHost* host = execution_hosts::Find(app.settings.execution_hosts, host_id);
		fields.push_back(host != nullptr ? nlohmann::json(host->instruction_file) : nlohmann::json(nullptr));
		fields.push_back(host != nullptr ? HostInstructionText(*host) : nlohmann::json(nullptr));
		return fields.dump();
	}

	bool MigrateExecutionRoutingIdentities(AppState& app)
	{
		bool settings_changed = false;
		for (ExecutionRoutingHostPolicy& policy : app.settings.execution_routing.hosts)
		{
			const ExecutionHost* host = execution_hosts::Find(app.settings.execution_hosts, policy.host_id);
			if (host == nullptr) continue;
			for (ExecutionRoutingProviderConfirmation& confirmation : policy.provider_confirmations)
				if (const ProviderProfile* provider = ProviderProfileStore::FindById(app.provider_profiles, confirmation.provider_id); provider != nullptr)
					settings_changed = AdoptCurrentIdentityFormat(app, *host, *provider, confirmation.connection_identity, confirmation.provider_configuration_identity) || settings_changed;
		}
		// Saved now, because a later helper update would make the earlier-format identity unprovable. The saves go
		// through the scheduled background path, a few each second, so a large chat list does not hold up startup.
		double delay = 0.0;
		for (ChatSession& chat : app.chats.EditAll())
			if (AdoptCurrentIdentityFormat(app, chat)) acp_detail::ScheduleChatSave(app, chat, delay += 0.05);
		return settings_changed;
	}

	std::string ExecutionRoutingConnectionIdentity(const ExecutionHost& host)
	{
		return ConfigurationIdentity(ExecutionRoutingConnectionConfiguration(host));
	}

	std::string ExecutionRoutingProviderIdentity(const AppState& app, const ProviderProfile& provider, std::string_view host_id)
	{
		return ConfigurationIdentity(ExecutionRoutingProviderConfiguration(app, provider, host_id));
	}

	bool ExecutionRoutingOwnsWork(const AppState& app, const ChatSession& chat)
	{
		if (AgentRunScheduler::OwnsInitialRoutingPreparation(app, chat))
			return true;
		if (chat.remote_turn_reconnect_pending || !chat.remote_prompt_delivery_id.empty() ||
		    !chat.remote_pending_requests.empty() || !chat.remote_interaction_responses.empty() ||
		    !chat.remote_active_turn_id.empty() || chat.remote_stop_cleanup_pending || chat.remote_restart_pending)
			return true;
		const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
		if (session != nullptr && (session->processing || session->turn_checkpoint_commit_pending || session->turn_checkpoint_preflight_pending || AcpSessionIsWaitingForInput(*session) || session->prompt_request_id != 0 || !session->queued_prompt.empty() || AcpSessionHasPendingCancel(*session))) return true;
		for (const std::unique_ptr<CliTerminalState>& terminal : app.cli_terminals)
			if (terminal && (terminal->attached_chat_id == chat.id || terminal->frontend_chat_id == chat.id) &&
			    (terminal->running || terminal->context_preparation || terminal->lifecycle_state == CliTerminalLifecycleState::ShuttingDown)) return true;
		for (const AgentRun& run : app.agent_runs)
			if (run.transcript_chat_id == chat.id && run.status == "running") return true;
		return false;
	}

	std::string RepositoryCheckHeldForRouting(const AppState& app, const std::string& chat_id)
	{
		const std::unordered_map<std::string, std::string>::const_iterator wait = app.execution_routing_waits.find(chat_id);
		const std::unordered_map<std::string, ExecutionRoutingWaitHosts>::const_iterator detail = app.execution_routing_wait_hosts.find(chat_id);
		const bool held = wait != app.execution_routing_waits.end() && detail != app.execution_routing_wait_hosts.end() &&
		    detail->second.repository_check_held && detail->second.text == wait->second;
		return held ? wait->second : std::string{};
	}

	bool ExecutionRoutingStartHeld(const AppState& app, const ChatSession& chat)
	{
		const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
		return session != nullptr && !session->running && !session->recovering_remote_turn && !session->recovering_remote_process &&
		    !session->remote_stop_unconfirmed && session->prompt_request_id == 0 && !session->compute_pool_wait_message.empty() &&
		    chat.remote_prompt_delivery_id.empty() && chat.remote_active_turn_id.empty() && !chat.remote_turn_reconnect_pending &&
		    chat.remote_pending_requests.empty() && chat.remote_interaction_responses.empty();
	}

	bool ExecutionRoutingWorkUnstarted(const AppState& app, const ChatSession& chat)
	{
		if (chat.routing_mode != "automatic" || chat.routing_assigned_connection_identity.empty()) return false;
		// Anything the provider may have seen or still holds pins the chat: a provider session, a remote process, a
		// delivery in flight, work this app owns, or a reservation restored without its work. A turn staged for a
		// provider start that host admission holds owns nothing yet: no process exists to have seen it.
		if (!chat.native_session_id.empty() || chat.remote_process_exists || (ExecutionRoutingOwnsWork(app, chat) && !ExecutionRoutingStartHeld(app, chat)) ||
		    app.execution_routing_restored_unresolved_chat_ids.contains(chat.id)) return false;
		if (std::ranges::any_of(app.acp_sessions, [&chat](const std::unique_ptr<AcpSessionState>& session)
		    { return session && session->chat_id == chat.id && (session->running || session->remote_stop_unconfirmed || !session->session_id.empty()); })) return false;
		return std::ranges::none_of(app.cli_terminals, [&chat](const std::unique_ptr<CliTerminalState>& terminal)
		    { return terminal && (terminal->attached_chat_id == chat.id || terminal->frontend_chat_id == chat.id) && (terminal->running || terminal->context_preparation); });
	}

	ExecutionRoutingDecision AdmitExecutionRouting(AppState& app, ChatSession& chat, bool terminal)
	{
		const bool automatic = chat.routing_mode == "automatic";
		if (!automatic && !app.settings.execution_routing.enabled && !app.execution_routing_service)
			return {ExecutionRoutingStatus::Disabled, ExecutionRoutingReason::None, {}};
		// A chat loaded after startup may still carry identities in the earlier format.
		if (AdoptCurrentIdentityFormat(app, chat) && app.execution_routing_service) (void)app.execution_routing_service->Release(chat.id, true);
		if (automatic && app.execution_routing_restored_unresolved_chat_ids.contains(chat.id) && !ExecutionRoutingOwnsWork(app, chat))
		{
			app.execution_routing_waits[chat.id] = "A previous run may still be active on its host; review and release its reservation before starting again.";
			return {ExecutionRoutingStatus::Waiting, ExecutionRoutingReason::OwnershipChanged, AssignmentForChat(chat)};
		}
		const double now = GetAppTimeSeconds();
		const std::unordered_map<std::string, double>::const_iterator retry = app.execution_routing_retry_at_by_chat_id.find(chat.id);
		if (automatic && retry != app.execution_routing_retry_at_by_chat_id.end() && now < retry->second)
			return {ExecutionRoutingStatus::Waiting, ExecutionRoutingReason::NoEligibleHost, {}};
		const ProviderProfile* provider = ProviderResolutionService().ProviderForChat(app, chat);
		if (provider == nullptr) return {ExecutionRoutingStatus::Invalid, ExecutionRoutingReason::InconsistentSnapshot, {}};
		std::string repository_check_held;
		const bool repository_matches_current = automatic ? RefreshRepositoryRoutes(app, false, &repository_check_held) : false;
		// Unstarted work is not running anywhere: it may move instead of retrying a computer that failed its health
		// check, and its own pending reservation is bookkeeping, not occupancy, or it could never leave a full,
		// down or overloaded computer.
		const bool movable = automatic && ExecutionRoutingWorkUnstarted(app, chat);
		std::vector<ExecutionRoutingCandidate> candidates;
		// Unstarted work first looks for another computer; with none, it may still try its own after a failed check.
		bool own_host_retry_possible = false;
		for (const ExecutionHost& host : app.settings.execution_hosts)
		{
			ExecutionRoutingCandidate candidate;
			candidate.host_id = host.id;
			candidate.connection_identity = ExecutionRoutingConnectionIdentity(host);
			candidate.provider_configuration_identity = ExecutionRoutingProviderIdentity(app, *provider, host.id);
			// New work goes only to a host last seen Ready. A chat already assigned to this host may try it
			// after a failed health check, exactly as an explicit SSH chat does.
			const bool assigned_host = automatic && !chat.routing_assigned_connection_identity.empty() && chat.execution_host_id == host.id;
			const bool assigned_here = assigned_host && !movable;
			candidate.runner_ready = host.id == "local" || host.runner_status == "ready" || (assigned_here && execution_hosts::CanConnectRunner(host));
			if (movable && assigned_host && !candidate.runner_ready && execution_hosts::CanConnectRunner(host)) own_host_retry_possible = true;
			candidate.runner_compatible = host.id == "local" || (!host.runner_version.empty() && host.runner_protocol_version == remote::kRunnerProtocolVersion);
			const std::unordered_map<std::string, CliProviderVersionState>::const_iterator version = app.runtime_cli_versions_by_provider_id.find(CliProviderVersionStateKey(provider->id, host.id));
			const bool version_usable = version != app.runtime_cli_versions_by_provider_id.end() && version->second.checked && version->second.supported &&
			    !version->second.installed_version.empty() && version->second.check_error.empty() && execution_hosts::SameConnection(host, version->second.execution_host);
			const bool provider_enabled = ProviderRuntime::IsRuntimeEnabled(*provider) && provider_availability::IsEnabled(app.settings, provider->id, host.id);
			candidate.provider_supported = provider_enabled && (terminal ? provider->supports_interactive : provider->supports_structured) &&
			    version_usable && ProviderCliLaunchBlockReason(app, provider->id, host.id).empty();
			for (const ExecutionRoutingHostPolicy& policy : app.settings.execution_routing.hosts)
			{
				if (policy.host_id != host.id) continue;
				if (version_usable) app.execution_routing_version_check_retry.erase(CliProviderVersionStateKey(provider->id, host.id));
				else if (automatic && host.id != "local" && policy.enabled && provider_enabled) RetryRoutingVersionCheck(app, *provider, host, now);
				candidate.pool_enabled = policy.enabled;
				candidate.max_active_turns = policy.max_active_turns;
				// Over its hard load limit, or with every slot taken by any work (explicit chats, CLI Views, Run anyway),
				// a computer takes no new automatic work and unstarted work may leave it.
				if (app.host_admission && host.id != execution_hosts::kLocalHostId)
				{
					candidate.overloaded = app.host_admission->HealthOf(host.id) == host_admission::Health::Overloaded;
					host_admission::Request probe;
					probe.key = (terminal ? "cli:" : "turn:") + chat.id; // Its own place in line, if any, is its own.
					probe.host_id = host.id;
					probe.work_class = HostAdmissionClassForChat(FindAcpSessionForChat(app, chat.id), chat);
					probe.now_s = now;
					candidate.full = app.host_admission->Peek(probe).reason == host_admission::Reason::SlotsFull;
				}
				for (const ExecutionRoutingProviderConfirmation& confirmation : policy.provider_confirmations)
					if (confirmation.provider_id == provider->id)
					{
						candidate.provider_confirmed = true;
						candidate.confirmed_connection_identity = confirmation.connection_identity;
						candidate.confirmed_provider_configuration_identity = confirmation.provider_configuration_identity;
					}
				for (const ExecutionRoutingWorkspaceMapping& mapping : policy.workspace_mappings)
				{
					const ChatFolder* destination = ChatDomainService().FindFolderById(app, mapping.destination_folder_id);
					const std::string source = WorkspaceIdentity(app, mapping.source_folder_id, mapping.source_directory);
					if (destination == nullptr || destination->execution_host_id != host.id || source.empty() ||
					    !execution_hosts::IsAbsoluteRemotePath(host.platform, destination->directory)) continue;
					candidate.mappings.push_back({source, destination->id, destination->directory});
				}
			}
			if (repository_matches_current)
				for (const RepositoryRouteWorkspace& source : app.repository_route_workspaces)
				{
					if (source.host_id != "local") continue;
					for (const RepositoryRouteMatch& match : MatchRepositoryRoutes(source, app.repository_route_workspaces, app.settings.execution_routing))
					{
						if (match.manual || match.host_id != host.id || !execution_hosts::IsAbsoluteRemotePath(host.platform, match.directory)) continue;
						const std::string source_identity = WorkspaceIdentity(app, source.folder_id, source.directory);
						if (!source_identity.empty()) candidate.mappings.push_back({source_identity, match.destination_folder_id, match.directory});
					}
				}
			candidates.push_back(std::move(candidate));
		}
		if (std::ranges::none_of(candidates, [](const ExecutionRoutingCandidate& candidate) { return candidate.host_id == "local"; }))
		{
			ExecutionRoutingCandidate local;
			local.host_id = "local";
			local.runner_ready = local.runner_compatible = true;
			local.provider_supported = provider_availability::IsEnabled(app.settings, provider->id, "local");
			local.connection_identity = ExecutionRoutingConnectionIdentity(execution_hosts::LocalHost());
			local.provider_configuration_identity = ExecutionRoutingProviderIdentity(app, *provider, "local");
			candidates.push_back(std::move(local));
		}
		std::vector<ExecutionRoutingOccupancy> occupancy;
		for (const ChatSession& other : app.chats)
			if ((ExecutionRoutingOwnsWork(app, other) || other.routing_reservation_pending) && !(movable && other.id == chat.id))
				occupancy.push_back({other.id, other.execution_host_id});
		ExecutionRoutingRequest request;
		request.chat_id = chat.id;
		request.now_seconds = now;
		request.automatic_enabled = app.settings.execution_routing.enabled;
		request.recovery_of_owned_work = ExecutionRoutingOwnsWork(app, chat) && !ExecutionRoutingStartHeld(app, chat);
		if (!chat.routing_assigned_connection_identity.empty()) request.assigned = AssignmentForChat(chat);
		request.movable = movable;
		if (!request.assigned.host_id.empty())
		{
			const ChatFolder* destination = ChatDomainService().FindFolderById(app, request.assigned.destination_folder_id);
			if (destination == nullptr || destination->execution_host_id != request.assigned.host_id ||
			    destination->directory != chat.workspace_directory)
			{
				app.execution_routing_waits[chat.id] = "The assigned workspace changed; review the assignment before retrying.";
				app.execution_routing_retry_at_by_chat_id[chat.id] = now + 1.0;
				return {ExecutionRoutingStatus::Waiting, ExecutionRoutingReason::OwnershipChanged, request.assigned};
			}
		}

		bool connection_held = false;
		bool saved_before_format_change = false;
		if (automatic && !request.assigned.host_id.empty())
		{
			const std::vector<ExecutionRoutingCandidate>::const_iterator owner = std::ranges::find(candidates, request.assigned.host_id, &ExecutionRoutingCandidate::host_id);
			if (owner != candidates.end() && (request.assigned.connection_identity != owner->connection_identity ||
			    request.assigned.provider_configuration_identity != owner->provider_configuration_identity))
			{
				// The assignment pins the chat to its host, so a newer configuration never moves it. The chat adopts
				// only a configuration the user confirmed; a chat merely reattaching to its running turn launches
				// nothing, so it may follow provider settings unconfirmed. A changed connection may be another
				// machine: it is adopted only when nothing of the chat is left on the old one, kept process included.
				const bool confirmed = owner->provider_confirmed && owner->connection_identity == owner->confirmed_connection_identity &&
				    owner->provider_configuration_identity == owner->confirmed_provider_configuration_identity;
				const bool same_connection = request.assigned.connection_identity == owner->connection_identity;
				const bool reattaching = chat.remote_turn_reconnect_pending || !chat.remote_active_turn_id.empty();
				const bool process_kept = chat.remote_process_exists || std::ranges::any_of(app.acp_sessions, [&chat](const std::unique_ptr<AcpSessionState>& session)
				    { return session && session->chat_id == chat.id && (session->running || session->remote_stop_unconfirmed); });
				// An identity saved by an earlier version that could not be carried forward (its helper was updated
				// since) cannot say whether the connection changed. Its kept process belonged to the replaced helper
				// and is out of reach either way, so only a turn still running holds such a chat.
				saved_before_format_change = !chat.routing_identity_current_format && !same_connection;
				connection_held = !same_connection && (request.recovery_of_owned_work || (process_kept && !saved_before_format_change));
				if (request.recovery_of_owned_work ? same_connection && (reattaching || confirmed) : confirmed && !connection_held)
				{
					// The launch check remembered the checkouts under the old connection; it must look again.
					if (!same_connection) app.repository_route_assignments.erase(chat.id);
					(void)RoutingService(app).Release(chat.id, true);
					request.assigned.connection_identity = owner->connection_identity;
					request.assigned.provider_configuration_identity = owner->provider_configuration_identity;
				}
			}
		}

		if (automatic)
		{
			if (request.assigned.host_id.empty())
				chat.routing_source_directory = paths::Utf8PathString(paths::ResolveWorkspaceRootPath(app, chat));
			request.source_workspace_identity = WorkspaceIdentity(app, chat.routing_source_folder_id, chat.routing_source_directory);
			if (request.assigned.host_id.empty() && (!chat.native_session_id.empty() || chat.remote_process_exists))
			{
				app.execution_routing_waits[chat.id] = "This chat has a provider session from before routing assigned a computer; review it before retrying.";
				return {ExecutionRoutingStatus::Waiting, ExecutionRoutingReason::OwnershipChanged, {}};
			}
		}
		else
		{
			if (chat.folder_id.empty()) return {ExecutionRoutingStatus::Disabled, ExecutionRoutingReason::None, {}};
			request.explicit_host_id = chat.execution_host_id;
			request.explicit_folder_id = chat.folder_id;
			request.explicit_directory = paths::Utf8PathString(paths::ResolveWorkspaceRootPath(app, chat));
			// Explicit already-owned turns require no automatic admission or remapping.
			if (request.recovery_of_owned_work) return {ExecutionRoutingStatus::Disabled, ExecutionRoutingReason::None, {}};
		}
		ExecutionRoutingDecision decision = RoutingService(app).Admit(request, candidates, occupancy);
		if (own_host_retry_possible && !decision.moved && decision.status == ExecutionRoutingStatus::Waiting &&
		    decision.reason == ExecutionRoutingReason::HostUnavailable)
		{
			for (ExecutionRoutingCandidate& candidate : candidates)
				if (candidate.host_id == chat.execution_host_id) candidate.runner_ready = true;
			decision = RoutingService(app).Admit(request, candidates, occupancy);
		}
		if (decision.status == ExecutionRoutingStatus::Waiting || decision.status == ExecutionRoutingStatus::Invalid)
		{
			// A computer without a mapped folder may still match once the held repository check has run.
			const bool check_held = !repository_check_held.empty() && decision.assignment.host_id.empty() && decision.reason == ExecutionRoutingReason::NoEligibleHost &&
			    std::ranges::any_of(decision.skipped, [](const ExecutionRoutingSkippedHost& skipped) { return skipped.reason == ExecutionRoutingHostSkip::NoMapping; });
			const std::string& text = app.execution_routing_waits[chat.id] = check_held ? repository_check_held
			    : decision.reason != ExecutionRoutingReason::OwnershipChanged || !connection_held ? WaitReason(decision)
			    : saved_before_format_change ? "Stop the turn from before this chat's computer changed, then confirm the provider in Routing settings."
			    : "Stop the turn and let its kept provider process close on the host's previous connection, or restore the old SSH settings.";
			app.execution_routing_wait_hosts[chat.id] = {text, decision.skipped, check_held};
			app.execution_routing_retry_at_by_chat_id[chat.id] = now + 1.0;
			return decision;
		}
		app.execution_routing_waits.erase(chat.id);
		app.execution_routing_wait_hosts.erase(chat.id);
		app.execution_routing_retry_at_by_chat_id.erase(chat.id);
		if (decision.status == ExecutionRoutingStatus::Assigned) app.execution_routing_reserved_chat_ids.insert(chat.id);
		if (!automatic || decision.status != ExecutionRoutingStatus::Assigned) return decision;
		// A new assignment and a move of unstarted work both take the destination's workspace; a pinned chat keeps its own.
		const bool placing = request.assigned.host_id.empty() || decision.moved;
		// The launch check remembered the checkouts of the old computer; a moved chat looks them up again once saved.
		std::optional<std::vector<RepositoryRouteWorkspace>> previous_route_assignment;
		if (decision.moved)
		{
			if (const auto found = app.repository_route_assignments.find(chat.id); found != app.repository_route_assignments.end())
				previous_route_assignment = found->second;
			app.repository_route_assignments.erase(chat.id);
		}
		const std::string previous_model_id = chat.model_id;
		const std::string previous_reviewer_model_id = chat.reviewer_model_id;
		const std::string previous_reasoning_effort = chat.reasoning_effort;
		const std::string previous_service_tier = chat.service_tier;
		const bool previous_service_tier_explicit = chat.service_tier_explicit;
		const std::vector<std::string> previous_inherited_fields = chat.routing_inherited_default_fields;
		const ExecutionRoutingAssignment previous = AssignmentForChat(chat);
		const std::string previous_directory = chat.workspace_directory;
		const std::string previous_worktree = chat.workspace_worktree_directory;
		const bool previous_pending = chat.routing_reservation_pending;
		const std::string previous_reservation_runner_version = chat.routing_reservation_runner_version;
		const bool previous_identity_format = chat.routing_identity_current_format;
		chat.execution_host_id = decision.assignment.host_id;
		chat.folder_id = decision.assignment.destination_folder_id;
		if (request.assigned.host_id.empty() && !chat.routing_inherited_default_fields.empty())
		{
			host_scoped_settings::ApplyInheritedRoutingDefaults(app.settings, chat);
			chat.routing_inherited_default_fields.clear();
		}
		if (placing)
		{
			chat.workspace_directory = decision.assignment.destination_directory;
			if (!chat.workspace_worktree_directory.empty()) chat.workspace_worktree_directory = decision.assignment.destination_directory;
		}
		chat.routing_assigned_connection_identity = decision.assignment.connection_identity;
		chat.routing_assigned_provider_configuration_identity = decision.assignment.provider_configuration_identity;
		chat.routing_reservation_pending = true;
		chat.routing_identity_current_format = true;
		// Each helper version runs its own service; only this one can later say whether the reserved process exists.
		const ExecutionHost* reserved_host = execution_hosts::Find(app.settings.execution_hosts, decision.assignment.host_id);
		chat.routing_reservation_runner_version = reserved_host != nullptr ? reserved_host->runner_version : std::string();
		if (!ChatRepository::SaveChat(app.data_root, chat))
		{
			chat.model_id = previous_model_id;
			chat.reviewer_model_id = previous_reviewer_model_id;
			chat.reasoning_effort = previous_reasoning_effort;
			chat.service_tier = previous_service_tier;
			chat.service_tier_explicit = previous_service_tier_explicit;
			chat.routing_inherited_default_fields = previous_inherited_fields;
			chat.execution_host_id = previous.host_id;
			chat.folder_id = previous.destination_folder_id;
			chat.workspace_directory = previous_directory;
			chat.workspace_worktree_directory = previous_worktree;
			chat.routing_assigned_connection_identity = previous.connection_identity;
			chat.routing_assigned_provider_configuration_identity = previous.provider_configuration_identity;
			chat.routing_reservation_pending = previous_pending;
			chat.routing_reservation_runner_version = previous_reservation_runner_version;
			chat.routing_identity_current_format = previous_identity_format;
			if (!request.recovery_of_owned_work)
			{
				(void)RoutingService(app).Release(chat.id, true);
				app.execution_routing_reserved_chat_ids.erase(chat.id);
			}
			if (previous_route_assignment) app.repository_route_assignments[chat.id] = std::move(*previous_route_assignment);
			app.execution_routing_waits[chat.id] = "The routing assignment could not be saved, so the provider was not started.";
			app.execution_routing_retry_at_by_chat_id[chat.id] = now + 1.0;
			return {ExecutionRoutingStatus::Waiting, ExecutionRoutingReason::InconsistentSnapshot, {}};
		}
		if (placing) RememberRepositoryRouteAssignment(app, chat);
		if (decision.moved) diagnostics::Write("Routing moved an unstarted chat to another remote computer because its own was full, down or overloaded.");
		return decision;
	}

	bool RestoreExecutionRoutingReservations(AppState& app)
	{
		std::vector<ExecutionRoutingAssignment> reservations;
		for (const ChatSession& chat : app.chats)
			if (!chat.routing_assigned_connection_identity.empty() && (chat.routing_reservation_pending || ExecutionRoutingOwnsWork(app, chat)))
			{
				reservations.push_back(AssignmentForChat(chat));
				app.execution_routing_reserved_chat_ids.insert(chat.id);
				if (chat.routing_reservation_pending && !ExecutionRoutingOwnsWork(app, chat)) app.execution_routing_restored_unresolved_chat_ids.insert(chat.id);
			}
		return RoutingService(app).RestoreReservations(reservations);
	}

	bool PollExecutionRouting(AppState& app)
	{
		if (!app.execution_routing_service) return false;
		const double now = GetAppTimeSeconds();
		if (now < app.execution_routing_next_poll_s) return false;
		app.execution_routing_next_poll_s = now + 1.0;
		bool changed = false;
		std::vector<std::string> retry_ids;
		for (const ChatSession& chat : app.chats)
		{
			const AcpSessionState* attached = FindAcpSessionForChat(app, chat.id);
			const ExecutionHost* owning_host = execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id);
			// Readiness follows the authenticated existing-process reconnect, not a durable intent alone.
			if (attached != nullptr && attached->running && attached->session_ready && !attached->remote_stop_unconfirmed &&
			    attached->process_execution_host_id == chat.execution_host_id && attached->provider_id == chat.provider_id &&
			    owning_host != nullptr && ExecutionRoutingConnectionIdentity(*owning_host) == chat.routing_assigned_connection_identity && !attached->recovering_remote_turn && !attached->recovering_remote_process)
			{
				changed = app.execution_routing_restored_unresolved_chat_ids.erase(chat.id) != 0 || changed;
			}
			if (ExecutionRoutingOwnsWork(app, chat)) continue;
			if (app.execution_routing_restored_unresolved_chat_ids.contains(chat.id))
			{
				app.execution_routing_waits[chat.id] = "A previous run may still be active on its host; review it before releasing the reservation.";
				continue;
			}
			const AcpSessionState* session = FindAcpSessionForChat(app, chat.id);
			if (!chat.acp_queued_prompts.empty() || (session != nullptr && !session->queued_user_prompts.empty()))
			{
				if (chat.routing_mode == "automatic" && session != nullptr && session->running && session->session_ready) retry_ids.push_back(chat.id);
				continue;
			}
			bool terminal_pending = false;
			for (const std::unique_ptr<CliTerminalState>& terminal : app.cli_terminals)
				if (terminal && (terminal->attached_chat_id == chat.id || terminal->frontend_chat_id == chat.id) && terminal->should_launch) terminal_pending = true;
			if (terminal_pending) continue;
			if (chat.routing_reservation_pending)
			{
				ChatSession& settled = app.chats.Edit(chat);
				settled.routing_reservation_pending = false;
				if (!ChatRepository::SaveChat(app.data_root, settled))
				{
					settled.routing_reservation_pending = true;
					continue;
				}
				changed = true;
			}
			(void)app.execution_routing_service->Release(chat.id, true);
			app.execution_routing_reserved_chat_ids.erase(chat.id);
		}
		for (const std::string& id : retry_ids)
			if (ChatSession* chat = ChatDomainService().FindChatById(app, id); chat != nullptr)
				if (AcpSessionState* session = FindAcpSessionForChat(app, id); session != nullptr)
					changed = DrainNextQueuedAcpUserPrompt(app, *session, *chat) || changed;
		// A deleted chat gives up its place in the admission queue now rather than after it ages out.
		for (const std::string& id : app.execution_routing_service->QueuedChatIds())
			if (ChatDomainService().FindChatById(app, id) == nullptr) (void)app.execution_routing_service->Withdraw(id);
		const std::unordered_set<std::string> reserved_ids = app.execution_routing_reserved_chat_ids;
		for (const std::string& id : reserved_ids)
		{
			if (ChatDomainService().FindChatById(app, id) != nullptr || app.execution_routing_restored_unresolved_chat_ids.contains(id)) continue;
			bool owned = false;
			for (const std::unique_ptr<AcpSessionState>& session : app.acp_sessions)
				if (session && session->chat_id == id && (session->running || session->remote_stop_unconfirmed)) owned = true;
			for (const std::unique_ptr<CliTerminalState>& terminal : app.cli_terminals)
				if (terminal && (terminal->attached_chat_id == id || terminal->frontend_chat_id == id) &&
				    (terminal->running || terminal->context_preparation)) owned = true;
			if (!owned)
			{
				(void)app.execution_routing_service->Release(id, true);
				app.execution_routing_reserved_chat_ids.erase(id);
				app.execution_routing_waits.erase(id);
				app.execution_routing_wait_hosts.erase(id);
				app.execution_routing_retry_at_by_chat_id.erase(id);
			}
		}
		return changed;
	}

	bool PollRemoteHostRecovery(AppState& app)
	{
		const double now = GetAppTimeSeconds();
		bool changed = false;
		std::unordered_set<std::string> wanted;
		for (std::size_t index = 0; index < app.settings.execution_hosts.size(); ++index)
		{
			const ExecutionHost& host = app.settings.execution_hosts[index];
			if (host.id == execution_hosts::kLocalHostId || host.runner_status != "error" || !remote::CanAttemptRunnerConnection(host)) continue;
			const std::string key = "health:" + host.id;
			wanted.insert(key);
			// Only a contact made now restores Ready. Session flags can be stale and must not override a check that just failed.
			if (PollRemoteHostProbe(app, key, host, {}, now) == RemoteHostProbeOutcome::Reachable) changed = MarkRemoteHostReachable(app, ExecutionHost(host)) || changed;
		}
		for (const std::string& chat_id : std::vector<std::string>(app.execution_routing_restored_unresolved_chat_ids.begin(), app.execution_routing_restored_unresolved_chat_ids.end()))
		{
			const ChatSession* chat = ChatDomainService().FindChatById(app, chat_id);
			if (chat == nullptr || ExecutionRoutingOwnsWork(app, *chat)) continue;
			const ExecutionHost* found = execution_hosts::Find(app.settings.execution_hosts, chat->execution_host_id);
			if (found == nullptr || found->id == execution_hosts::kLocalHostId || !remote::CanAttemptRunnerConnection(*found)) continue;
			// Each helper version has its own service, and an edited connection may be another machine. Only the helper
			// the reservation was made on can speak for its process: its version was saved with the reservation, so an
			// update at any time since, even across restarts, leaves the manual release. Older data has no version saved.
			if (chat->routing_reservation_runner_version.empty() || chat->routing_reservation_runner_version != found->runner_version ||
			    ExecutionRoutingConnectionIdentity(*found) != chat->routing_assigned_connection_identity) continue;
			const ExecutionHost host = *found;
			const std::string key = "owner:" + chat_id;
			wanted.insert(key);
			const RemoteHostProbeOutcome outcome = PollRemoteHostProbe(app, key, host, "acp-" + chat_id, now);
			if (outcome == RemoteHostProbeOutcome::Reachable || outcome == RemoteHostProbeOutcome::SessionMissing) changed = MarkRemoteHostReachable(app, host) || changed;
			// Only the helper's own "no such process" releases. An unreachable host or a process that still exists keeps the manual release.
			std::string error;
			if (outcome == RemoteHostProbeOutcome::SessionMissing) changed = ReleaseUnresolvedExecutionRouting(app, AssignmentForChat(*chat), true, error) || changed;
		}
		// A contact still in flight is kept so this thread never waits for it.
		std::erase_if(app.remote_host_probes, [&wanted](const std::pair<const std::string, std::shared_ptr<RemoteHostProbeTask>>& probe)
		{ return !wanted.contains(probe.first) && !(probe.second->worker && probe.second->outcome.load(std::memory_order_acquire) == RemoteHostProbeOutcome::Pending); });
		return changed;
	}

	bool ReleaseUnresolvedExecutionRouting(AppState& app, const ExecutionRoutingAssignment& expected, bool acknowledged, std::string& error)
	{
		ChatSession* chat = ChatDomainService().FindChatById(app, expected.chat_id);
		if (!acknowledged || chat == nullptr || !app.execution_routing_restored_unresolved_chat_ids.contains(expected.chat_id) ||
		    !chat->routing_reservation_pending || AssignmentForChat(*chat) != expected)
		{
			error = "The reservation changed or was not acknowledged; refresh the chat before releasing it.";
			return false;
		}
		if (ExecutionRoutingOwnsWork(app, *chat))
		{
			error = "Stop or finish this chat's active work before releasing its reservation.";
			return false;
		}
		for (const std::unique_ptr<AcpSessionState>& session : app.acp_sessions)
			if (session && session->chat_id == chat->id && (session->running || session->remote_stop_unconfirmed))
			{
				error = "The provider session is still running or its stop is unconfirmed.";
				return false;
			}
		chat->routing_reservation_pending = false;
		if (!ChatRepository::SaveChat(app.data_root, *chat))
		{
			chat->routing_reservation_pending = true;
			error = "The reservation release could not be saved.";
			return false;
		}
		(void)RoutingService(app).Release(chat->id, true);
		app.execution_routing_restored_unresolved_chat_ids.erase(chat->id);
		app.execution_routing_reserved_chat_ids.erase(chat->id);
		app.execution_routing_waits.erase(chat->id);
		app.execution_routing_wait_hosts.erase(chat->id);
		app.execution_routing_retry_at_by_chat_id.erase(chat->id);
		error.clear();
		return true;
	}
}
