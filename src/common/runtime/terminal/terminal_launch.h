#include "app/vcs_commit_service.h"
#pragma once

#include "app/execution_routing_integration.h"
#include "app/host_admission_integration.h"
#include "app/repository_route_match_service.h"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "app/chat_domain_service.h"
#include "app/git_worktree_service.h"
#include "app/vcs_provider.h"
#include "app/worktree_launch_preparation_service.h"
#include "app/persistence_coordinator.h"
#include "app/provider_resolution_service.h"
#include "app/runtime_orchestration_services.h"
#include "common/chat/chat_repository.h"
#include "common/config/execution_host_config.h"
#include "common/paths/workspace_root.h"
#include "common/provider/claude_named_session.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/app_time.h"
#include "common/runtime/terminal/terminal_debug_diagnostics.h"
#include "common/runtime/terminal/terminal_dimensions.h"
#include "common/runtime/terminal/terminal_lifecycle.h"
#include "common/runtime/terminal/terminal_native_identity.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/runtime/terminal/terminal_provider_cli.h"
#include "common/utils/string_utils.h"
#include "remote/runner_proxy.h"
#include "remote/runner_client.h"

namespace uam
{

	inline bool FailCliTerminalStart(CliTerminalState& terminal, CliTerminalLifecycleState failure_state, std::string error_message)
	{
		if (terminal.context_preparation != nullptr)
		{
			terminal.context_preparation->cancellation.request_stop();
			terminal.context_preparation.reset();
		}
		if (failure_state == CliTerminalLifecycleState::Disabled)
		{
			MarkCliTerminalDisabled(terminal);
		}
		else
		{
			MarkCliTerminalStopped(terminal);
		}

		terminal.last_error = std::move(error_message);
		return false;
	}

	/// <summary>Choose the session a new Claude terminal creates, or open the native picker for a legacy chat.</summary>
	/// The chat is not linked here: BindFreshClaudeTerminalSession does that once the launch is ready.
	inline bool PrepareFreshClaudeTerminalArgv(CliTerminalState& terminal, const ChatSession& chat, const std::string& owner,
	    std::vector<std::string>& argv, std::string& error)
	{
		if (!chat.native_session_id.empty() || (!chat.remote_claude_session_unstarted && !chat.native_session_reset_pending))
		{
			terminal.pending_claude_session_id.clear();
			// Older chats may have launched before UAM recorded remote Claude IDs.
			if (chat.native_session_id.empty()) argv.push_back("--resume");
			return true;
		}

		// Claude has no empty-session creation command, so UAM names the session. Preparation re-enters the launch and
		// compares its arguments, so the same ID is kept until the launch succeeds or the chat moves elsewhere.
		if (terminal.pending_claude_session_id.empty() || terminal.pending_claude_session_owner != owner)
		{
			terminal.pending_claude_session_id = PlatformServicesFactory::Instance().process_service.GenerateUuid();
			terminal.pending_claude_session_owner = owner;
		}
		if (terminal.pending_claude_session_id.empty())
		{
			error = "Could not create a Claude session ID.";
			return false;
		}
		argv.push_back("--session-id");
		argv.push_back(terminal.pending_claude_session_id);
		return true;
	}

	/// <summary>Link and save the pending Claude session just before its process starts, so every later launch resumes it.</summary>
	inline bool BindFreshClaudeTerminalSession(AppState& app, CliTerminalState& terminal, ChatSession& chat, std::string& error)
	{
		const std::string session_id = std::exchange(terminal.pending_claude_session_id, {});
		const bool previous_reset_pending = chat.native_session_reset_pending;
		const bool previous_unstarted = chat.remote_claude_session_unstarted;
		chat.LinkNativeSessionId(session_id);
		chat.claude_named_session = uam::paths::IsControllerLocalWorkspace(chat) ? ClaudeNamedSessionKey(session_id) : std::string{};
		chat.remote_claude_session_unstarted = false;
		if (!ChatRepository::SaveChat(app.data_root, chat))
		{
			chat.native_session_id.clear();
			chat.native_session_reset_pending = previous_reset_pending;
			chat.remote_claude_session_unstarted = previous_unstarted;
			error = "Could not save the Claude session ID; retry when storage is available.";
			return false;
		}
		terminal.attached_session_id = session_id;
		return true;
	}

	/// <summary>Undo BindFreshClaudeTerminalSession when its process never started, so the next launch creates a session.</summary>
	inline void UnbindFreshClaudeTerminalSession(AppState& app, CliTerminalState& terminal, ChatSession& chat, bool reset_pending)
	{
		chat.native_session_id.clear();
		chat.native_session_reset_pending = reset_pending;
		chat.remote_claude_session_unstarted = true;
		terminal.attached_session_id.clear();
		if (!ChatRepository::SaveChat(app.data_root, chat)) app.pending_chat_save_at_by_chat_id[chat.id] = GetAppTimeSeconds() + 1.0;
	}

	inline bool StartCliTerminalForChat(AppState& app, CliTerminalState& terminal, ChatSession& chat, int rows, int cols)
	{
		if (const char* refusal = chat.AutomationLaunchRefusal())
		{
			terminal.last_error = refusal;
			return false;
		}
		const bool awaiting_baseline = terminal.repository_baseline_pending;
		if (!awaiting_baseline && terminal.context_preparation == nullptr && !terminal.worktree_launch_pending) StopCliTerminal(terminal);
		if (terminal.running)
		{
			terminal.last_error = "The previous terminal is still stopping.";
			return false;
		}
		if (terminal.native_history_generation) terminal.native_history_generation->revoked.store(true, std::memory_order_release);
		terminal.native_history_generation = std::make_shared<CliTerminalHistoryGeneration>();
		ChatHistorySyncService().CancelTerminalNativeMediaForChat(app, chat.id);
		if (chat.side_cleanup_requested)
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Disabled,
			                            "This side chat is closing.");
		if (chat.imported_read_only)
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Disabled,
			                            "Imported transcripts are read-only; create a new chat in a workspace to continue.");
		}
		if (chat.routing_mode == "automatic")
		{
			const ExecutionRoutingDecision routing = AdmitExecutionRouting(app, chat, true);
			if (routing.status == ExecutionRoutingStatus::Waiting || routing.status == ExecutionRoutingStatus::Invalid)
			{
				terminal.host_admission_wait = RepositoryCheckHeldForRouting(app, chat.id);
				terminal.repository_check_held = !terminal.host_admission_wait.empty();
				terminal.host_admission_run_anyway_offered = terminal.repository_check_held &&
				    HostAdmissionClassForChat(nullptr, chat) == host_admission::WorkClass::Interactive;
				terminal.last_error.clear();
				terminal.should_launch = true;
				return true;
			}
		}
		else if (app.settings.execution_routing.enabled)
		{
			(void)AdmitExecutionRouting(app, chat, true);
		}
		// Host admission: a CLI View is a live provider process for as long as it is open, so it takes a slot on its
		// computer like a running turn. At the limit it waits with one line and Run anyway.
		if (app.host_admission)
		{
			const double now = GetAppTimeSeconds();
			RefreshHostAdmission(app, now);
			host_admission::Request request;
			request.key = "cli:" + chat.id;
			request.host_id = HostAdmissionHostId(chat.execution_host_id);
			request.work_class = HostAdmissionClassForChat(nullptr, chat);
			request.run_anyway = terminal.host_admission_run_anyway;
			request.now_s = now;
			const host_admission::Decision admission = app.host_admission->Admit(request);
			if (!admission.admitted)
			{
				terminal.host_admission_wait = admission.message;
				terminal.host_admission_run_anyway_offered = admission.run_anyway_offered;
				terminal.repository_check_held = false;
				terminal.last_error.clear();
				terminal.should_launch = true;
				return true;
			}
		}
		std::string repository_error;
		const RepositoryRouteLaunchState repository = PrepareRepositoryRouteLaunch(app, chat, repository_error);
		if (repository == RepositoryRouteLaunchState::Pending || repository == RepositoryRouteLaunchState::Held)
		{
			terminal.host_admission_wait = repository_error;
			terminal.repository_check_held = repository == RepositoryRouteLaunchState::Held;
			terminal.host_admission_run_anyway_offered = terminal.repository_check_held &&
			    HostAdmissionClassForChat(nullptr, chat) == host_admission::WorkClass::Interactive;
			terminal.last_error.clear();
			terminal.should_launch = true;
			return true;
		}
		terminal.host_admission_wait.clear();
		terminal.host_admission_run_anyway_offered = false;
		terminal.host_admission_run_anyway = false;
		if (repository == RepositoryRouteLaunchState::Failed)
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, repository_error);
		const ExecutionHost* execution_host =
		    uam::execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id);
		const bool remote = execution_host != nullptr &&
		                    execution_host->id != uam::execution_hosts::kLocalHostId;
		if (execution_host == nullptr || (remote && !uam::remote::CanAttemptRunnerConnection(*execution_host)))
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped,
			                            remote ? "The selected remote runner is not ready; recheck it in Settings."
			                                   : "The selected execution host no longer exists.");
		}
		const ProviderProfile& provider = ProviderResolutionService().ProviderForChatOrDefault(app, chat);
		const IProviderRuntime& runtime = ProviderRuntimeRegistry::Resolve(provider);
		LogCliDiagnosticEvent(app, "start_cli_terminal_for_chat", "begin", &terminal, "chat_id=" + chat.id + ", provider_id=" + provider.id);

		if (!ProviderRuntime::IsRuntimeEnabled(provider))
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Disabled, uam::strings::NonEmptyOrFallback(ProviderRuntime::DisabledReason(provider), "Selected provider runtime is disabled in this build."));
		}

		if (!ProviderRuntime::UsesCliOutput(provider))
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Disabled, "Selected provider is fixed to structured output.");
		}

		if (!provider.supports_interactive)
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Disabled, "Active provider does not expose an interactive runtime command.");
		}
		if (const std::string permission_flag_error = runtime.InteractiveConfigurationError(provider, app.settings); !permission_flag_error.empty())
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, permission_flag_error);
		}
		if (const std::string ceiling_error = ProviderInteractiveCeilingError(app, chat); !ceiling_error.empty())
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, ceiling_error);
		}
		// A custom agent's instructions must reach the provider; refuse before worktree, baseline or SSH work when they cannot.
		// A re-entry while that work is pending already passed this check, so the agent sources are not rescanned each poll.
		const bool agent_checked = terminal.worktree_launch_pending || terminal.repository_baseline_pending || terminal.context_preparation != nullptr;
		if (const std::string agent_error = agent_checked ? std::string{} : ProviderInteractiveAgentError(app, chat, *execution_host); !agent_error.empty())
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, agent_error);
		}
		// Without its created native session this launch is refused anyway; refuse before worktree,
		// baseline or SSH work. HandleStartCli creates the session (after the baseline) before calling here.
		if (std::string session_error; runtime.RequiresNativeSessionCreation() &&
		    ResolveProviderInteractiveResumeId(app, chat, provider).empty() &&
		    !runtime.PrepareInteractiveSession(app, chat, provider, {}, *execution_host, &session_error))
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, session_error);
		}

		if (runtime.ModelOptionsRequireRestart() && !chat.reasoning_effort.empty())
		{
			ProviderCliCompatibilityService versions;
			versions.Poll(app);
			const std::string provider_id = provider_ids::CanonicalCliProviderLookupId(provider.id);
			auto& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(provider_id, execution_host->id)];
			const bool checked = version.checked && execution_hosts::SameConnection(version.execution_host, *execution_host);
			// A local failed check proceeds with the version unknown and named thinking stays Default; a CLI View open does not retry it.
			const bool local_check_failed = !version.check_error.empty() && execution_host->id == uam::execution_hosts::kLocalHostId;
			if (checked && !local_check_failed && (!version.check_error.empty() || !version.supported))
				return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, version.check_error.empty()
				    ? "The installed CLI does not satisfy the native version manager's compatibility policy." : version.check_error);
			if (!checked)
			{
				const std::pair<std::string, std::string> target{provider_id, execution_host->id};
				const bool checking = app.runtime_cli_version_check_task.running && app.runtime_cli_version_provider_id == provider_id &&
				    execution_hosts::SameConnection(app.runtime_cli_version_check_task.execution_host, *execution_host);
				if (!checking)
				{
					std::erase(app.runtime_cli_version_check_queue, target);
					if (app.runtime_cli_version_check_task.running) app.runtime_cli_version_check_queue.push_front(target);
					else
					{
						std::string error;
						if (!versions.StartProviderVersionCheck(app, provider_id, true, execution_host->id, &error))
							return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, error);
					}
				}
				terminal.last_error.clear(); terminal.should_launch = true;
				return true;
			}
		}

		const WorktreeLaunchPreparationResult workspace = PrepareWorktreeForLaunch(app, chat);
		if (workspace.state == WorktreeLaunchPreparationState::Pending)
		{
			terminal.native_session_setup_cancel = workspace.cancellation ? workspace.cancellation : std::make_shared<std::stop_source>();
			terminal.worktree_launch_pending = true;
			terminal.worktree_launch_cancellation = terminal.native_session_setup_cancel;
			terminal.should_launch = true;
			return true;
		}
		if (workspace.state == WorktreeLaunchPreparationState::Failed)
		{
			terminal.should_launch = false;
			terminal.worktree_launch_pending = false;
			terminal.worktree_launch_cancellation.reset();
			terminal.native_session_setup_cancel.reset();
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, workspace.error);
		}
		if (terminal.worktree_launch_pending) terminal.native_session_setup_cancel.reset();
		terminal.worktree_launch_pending = false;
		terminal.worktree_launch_cancellation.reset();
		std::string runtime_handoff_error;
		if (!PrepareAcpSessionForCliTerminalLaunch(app, chat, &runtime_handoff_error))
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, runtime_handoff_error);
		}
		if (!IsolationProviderFor(app, chat).PrepareIsolationForFirstLaunch(app, chat, &runtime_handoff_error))
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, runtime_handoff_error);
		}
		// Preparation can clear a pending worktree and still succeed.
		if (const char* refusal = chat.AutomationLaunchRefusal())
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, refusal);
		}

		const bool chat_uses_native_history = !remote &&
		    ProviderResolutionService().ChatUsesNativeOverlayHistory(app, chat);
		std::filesystem::path native_history_chats_dir;

		if (chat_uses_native_history)
		{
			native_history_chats_dir = ChatHistorySyncService().ResolveNativeHistoryChatsDirForChat(app, chat);
			app.native_history_chats_dir = native_history_chats_dir;
		}

		std::string baseline_error;
		const ChatBaselineReadiness baseline = PrepareChatRepositoryBaseline(app, chat, &baseline_error, &terminal.repository_baseline_cancel, !awaiting_baseline);
		if (baseline == ChatBaselineReadiness::Pending)
		{
			terminal.repository_baseline_pending = true;
			terminal.rows = rows;
			terminal.cols = cols;
			terminal.input_ready = false;
			return true;
		}
		terminal.repository_baseline_pending = false;
		terminal.repository_baseline_cancel.reset();
		if (baseline == ChatBaselineReadiness::Failed) return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, baseline_error);
		std::string session_id_error;
		if (!runtime.PrepareInteractiveSession(app, chat, provider,
		    ResolveProviderInteractiveResumeId(app, chat, provider), *execution_host, &session_id_error))
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, session_id_error);
		}

		// The earlier agent check is skipped on re-entry, so the limits are confirmed again for the agent this launch carries.
		if (const std::string limits_error = ProviderInteractiveAgentLimitsError(app, chat, *execution_host); !limits_error.empty())
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, limits_error);
		}
		std::vector<std::string> provider_argv = BuildProviderInteractiveArgv(app, chat);
		if (provider_argv.empty())
		{
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, "Active provider does not expose an interactive CLI command.");
		}
		const std::string resume_session_id = ResolveProviderInteractiveResumeId(app, chat, provider);
		if (provider.id == uam::provider_ids::kClaudeCli && resume_session_id.empty())
		{
			std::string error;
			const std::string owner = nlohmann::json::array({provider.id, execution_host->id, execution_host->ssh_alias, uam::paths::Utf8PathString(uam::paths::ResolveWorkspaceRootPath(app, chat))}).dump();
			if (!PrepareFreshClaudeTerminalArgv(terminal, chat, owner, provider_argv, error))
				return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, error);
		}
		else terminal.pending_claude_session_id.clear();
		const bool creates_claude_session = !terminal.pending_claude_session_id.empty();
		// The session this launch will own. The terminal itself is attached to a new one only once it is saved.
		const std::string launch_session_id = creates_claude_session ? terminal.pending_claude_session_id : resume_session_id;
		terminal.rows = ClampCliTerminalLaunchRows(rows);
		terminal.cols = ClampCliTerminalLaunchCols(cols);
		terminal.attached_chat_id = chat.id;
		terminal.attached_session_id = resume_session_id;
		terminal.linked_files_snapshot = chat.linked_files;

		// Capture the provider baseline before an unbound native CLI starts.
		if (chat_uses_native_history)
		{
			ChatHistorySyncService().ExportChatToNative(app, chat);
			terminal.session_ids_before = ChatHistorySyncService().SessionIdsFromChats(ChatHistorySyncService().LoadNativeSessionChats(native_history_chats_dir, provider));
		}
		else if (!remote && launch_session_id.empty())
		{
			terminal.session_ids_before = runtime.SnapshotInteractiveSessionIds();
		}
		else
		{
			terminal.session_ids_before.clear();
		}

		const double launch_time_s = GetAppTimeSeconds();
		terminal.last_error.clear();
		terminal.last_sync_time_s = launch_time_s;
		terminal.last_output_time_s = 0.0;
		terminal.last_activity_time_s = launch_time_s;
		terminal.last_user_input_time_s = 0.0;
		terminal.last_ai_output_time_s = 0.0;
		terminal.last_polled_time_s = 0.0;
		terminal.input_ready = false;
		terminal.startup_time_s = launch_time_s;
		terminal.native_identity_requires_owned_reply = launch_session_id.empty() &&
		    (provider.id == provider_ids::kCodexCli || provider.id == provider_ids::kGeminiCli);
		terminal.native_identity_command.clear();
		terminal.native_identity_output.clear();
		terminal.native_identity_deferred_input.clear();
		terminal.native_identity_query_phase = 0;
		terminal.native_identity_query_time_s = launch_time_s;
		terminal.composer_may_hold_draft = false;
		terminal.composer_last_input_byte = 0;
		const std::string version_key = CliProviderVersionStateKey(provider.id, execution_host->id);
		if (launch_session_id.empty())
		{
			const std::unordered_map<std::string, CliProviderVersionState>::const_iterator version = app.runtime_cli_versions_by_provider_id.find(version_key);
			if (version != app.runtime_cli_versions_by_provider_id.end() && version->second.checked)
				terminal.native_identity_command = NativeSessionStatusCommand(provider.id, version->second.installed_version);
		}
		if (!terminal.native_identity_command.empty()) terminal.native_identity_query_phase = 1;
		MarkCliTerminalStopped(terminal);

		const std::filesystem::path workspace_root = uam::paths::ResolveWorkspaceRootPath(app, chat);
		std::filesystem::path process_working_directory = workspace_root;
		std::vector<std::string> launch_argv = provider_argv;
		std::string startup_error;

		std::vector<std::pair<std::string, std::string>> launch_environment = remote
		    ? std::vector<std::pair<std::string, std::string>>{}
		    : runtime.BuildInteractiveEnvironment(provider);
		if (!runtime.PrepareInteractiveLaunch(app, terminal, chat, *execution_host, provider_argv, launch_environment, &startup_error))
			return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, startup_error);
		std::string context_launch_channel;
		if (!PrepareCliProviderHandoffAsync(app, terminal, chat, *execution_host, provider_argv, launch_environment, context_launch_channel, startup_error))
		{
			if (!startup_error.empty()) return FailCliTerminalStart(terminal, CliTerminalLifecycleState::Stopped, startup_error);
			terminal.should_launch = true;
			return true;
		}
		const bool reset_pending_before_bind = chat.native_session_reset_pending;
		if (creates_claude_session && !BindFreshClaudeTerminalSession(app, terminal, chat, startup_error))
		{
			StopCliTerminal(terminal, false);
			terminal.should_launch = false;
			terminal.last_error = startup_error;
			return false;
		}
		launch_argv = provider_argv;
		if (remote && provider.id == provider_ids::kCodexCli && !context_launch_channel.empty() && !chat.provider_handoff_context.empty() && (chat.native_session_id.empty() || chat.provider_handoff_session_id != chat.native_session_id))
		{
			terminal.attached_session_id.clear();
			terminal.native_identity_requires_owned_reply = true;
		}
		if (remote)
		{
			process_working_directory = uam::remote::PackagedRunnerPath().parent_path();
			launch_argv = uam::remote::BuildRemoteTerminalSshArgv(
			    execution_host->ssh_alias, execution_host->platform,
			    execution_host->runner_version, workspace_root, provider_argv,
			    execution_host->runner_directory, context_launch_channel);
			if (launch_argv.empty()) startup_error = "The remote terminal launch request is invalid.";
		}
		if (!startup_error.empty() ||
		    !PlatformServicesFactory::Instance().terminal_runtime.StartCliTerminalProcess(
		        terminal, process_working_directory, launch_argv, &startup_error,
		        launch_environment))
		{
			if (terminal.last_error.empty())
			{
				terminal.last_error = uam::strings::NonEmptyOrFallback(startup_error, "Failed to start provider terminal.");
			}
			LogCliDiagnosticEvent(app, "start_cli_terminal_for_chat", "process_launch_failed", &terminal, terminal.last_error);
			if (creates_claude_session) UnbindFreshClaudeTerminalSession(app, terminal, chat, reset_pending_before_bind);
			StopCliTerminal(terminal, false);
			return false;
		}

		terminal.running = true;
		terminal.should_launch = false;
		terminal.uses_prompt_activity_tracking = runtime.SupportsInteractivePromptTracking();
		MarkCliTerminalTurnBusy(terminal, false);
		LogCliDiagnosticEvent(app, "start_cli_terminal_for_chat", "process_launched", &terminal,
		                      "host=" + execution_host->id + ", argv0=" + launch_argv.front());

		return true;
	}

} // namespace uam
