#include "cef/uam_query_handler.h"
#include "cef/uam_query_handler_async.h"
#include "cef/remote_host_install_guard.h"

#include "app/persistence_coordinator.h"
#include "cef/cef_push.h"
#include "common/config/execution_host_config.h"
#include "common/constants/app_constants.h"
#include "common/paths/path_utils.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/platform/platform_services.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"
#include "remote/runner_bootstrap.h"
#include "remote/runner_client.h"
#include "remote/runner_protocol.h"
#include "remote/runner_proxy.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Set per source by CMake from UAM_LOCAL_BUILD_VERSION; empty for release builds.
#ifndef UAM_LOCAL_BUILD_LABEL
#define UAM_LOCAL_BUILD_LABEL ""
#endif

namespace
{
	std::unordered_map<std::string, std::string> g_remote_install_tokens;
	// Hosts reserved only while busy work stops before an install; nothing touches the host yet.
	std::unordered_set<std::string> g_remote_install_waits;
	// Reattaches each host's busy-work wait has retried once, kept across the wait's re-entry until the install starts.
	std::unordered_map<std::string, uam::remote_install::ReattachProbes> g_remote_install_reattach_probes;
	// What each host's forced install (the user's Stop and update) stopped, restarted once that install request settles.
	std::unordered_map<std::string, uam::remote_install::ForcedStops> g_remote_install_forced_stops;
	// CLIs checked before an install, kept until they can be checked again: an install that needs setup to run again leaves none known.
	std::unordered_map<std::string, std::vector<std::string>> g_remote_install_known_clis;
	// Forced install requests per host whose callback is still held; the restart waits for the last one.
	std::unordered_map<std::string, int> g_remote_install_forced_requests;
	// Remote reconnects wait while this process holds a host's install or startup-save token, until commit or rollback (#771).
	// A reservation for the busy-work wait holds only plain relaunches, so a reattach or stop retry there can still confirm.
	[[maybe_unused]] const bool g_remote_install_probe_registered = []
	{
		uam::SetRemoteHelperInstallProbe([](std::string_view host_id, bool recovery)
		    { const std::string id(host_id); return g_remote_install_tokens.contains(id) && (!recovery || !g_remote_install_waits.contains(id)); });
		return true;
	}();

	/// <summary>Hold host scan admission across recursive installation and every asynchronous completion.</summary>
	class RemoteInstallScanPauseCallback final : public CefMessageRouterBrowserSide::Callback
	{
	  public:
		RemoteInstallScanPauseCallback(CefRefPtr<Callback> callback, std::shared_ptr<void> pause)
		    : m_callback(std::move(callback)), m_pause(std::move(pause)) {}
		void Success(const CefString& response) override { m_callback->Success(response); }
		void Success(const void* data, size_t size) override { m_callback->Success(data, size); }
		void Failure(int code, const CefString& message) override { m_callback->Failure(code, message); }
	  private:
		CefRefPtr<Callback> m_callback;
		std::shared_ptr<void> m_pause;
		IMPLEMENT_REFCOUNTING(RemoteInstallScanPauseCallback);
	};

	// Outlasts the confirmed remote stop timeout, so an idle process stopped for the update is reported as stopping rather than as work.
	constexpr std::chrono::seconds kRemoteInstallWaitLimit{45};
	static_assert(kRemoteInstallWaitLimit.count() > static_cast<long long>(uam::acp_detail::kRemoteStopConfirmationTimeoutSeconds));
	// How long a forced update's restart waits for another install on the host before restarting anyway.
	constexpr std::chrono::minutes kRemoteInstallRestartLimit{30};

	/// <summary>Observe existing cleanup on the UI poller before retrying the original installation.</summary>
	class PendingRemoteInstallTask final : public CefTask
	{
	  public:
		PendingRemoteInstallTask(std::weak_ptr<void> lifetime, std::function<bool(bool)> resume, std::chrono::steady_clock::duration limit = kRemoteInstallWaitLimit)
		    : m_lifetime(std::move(lifetime)), m_resume(std::move(resume)), m_deadline(std::chrono::steady_clock::now() + limit) {}
		void Execute() override
		{
			if (m_lifetime.expired() || !m_resume) return;
			CEF_REQUIRE_UI_THREAD();
			try
			{
				if (m_resume(std::chrono::steady_clock::now() >= m_deadline)) m_resume = {};
				else if (!CefPostDelayedTask(TID_UI, this, 50)) { (void)m_resume(true); m_resume = {}; }
			}
			catch (...)
			{
				(void)m_resume(true);
				m_resume = {};
			}
		}
	  private:
		std::weak_ptr<void> m_lifetime;
		std::function<bool(bool)> m_resume;
		std::chrono::steady_clock::time_point m_deadline;
		IMPLEMENT_REFCOUNTING(PendingRemoteInstallTask);
	};

	bool RemoteHostFromPayload(const nlohmann::json& payload, ExecutionHost& host,
	                           std::string& error)
	{
		host.id = payload.value("id", "");
		host.label = payload.value("label", "");
		host.ssh_alias = payload.value("sshAlias", "");
		host.runner_directory = payload.value("runnerDirectory", "");
		host.runner_status = "uninstalled";
		return uam::execution_hosts::NormalizeRemote(host, &error);
	}

	bool BuildPlan(const ExecutionHost& host, uam::remote::BootstrapPlan& plan,
	               std::string& error)
	{
		const std::filesystem::path artifact_root =
		    uam::remote::PackagedRunnerPath().parent_path();
		std::vector<uam::remote::RunnerArtifact> artifacts;
		for (const auto& [platform, architecture, executable] :
		     std::vector<std::tuple<std::string, std::string, std::string>>{
		         {"linux", "arm64", "uam-runner"},
		         {"linux", "x86_64", "uam-runner"},
		         {"windows", "x86_64", "uam-runner.exe"}})
		{
			const std::filesystem::path directory = artifact_root /
			    (platform + "-" + architecture);
			const std::filesystem::path runner = directory / executable;
			const std::string checksum = uam::remote::PackagedRunnerSha256(platform, architecture);
			std::error_code status_error;
			const bool has_runner = std::filesystem::is_regular_file(runner, status_error) &&
			                        !status_error;
			if (!has_runner && checksum.empty()) continue;
			if (!has_runner || checksum.empty())
			{
				error = "A packaged UAM remote runner or checksum is missing.";
				return false;
			}
			artifacts.push_back({platform, architecture, runner, checksum});
		}
		std::string version = uam::constants::kAppVersion;
		if (!version.empty() && (version.front() == 'V' || version.front() == 'v'))
			version.erase(version.begin());
		std::string nonce =
		    PlatformServicesFactory::Instance().process_service.GenerateUuid();
		if (nonce.empty()) nonce = uam::time::SteadyEpochNanosecondsTokenNow();
		return uam::remote::BuildBootstrapPlan(host.ssh_alias, version, nonce,
		                                         std::move(artifacts), plan, &error,
		                                         host.runner_directory);
	}

	auto FindMutableHost(std::vector<ExecutionHost>& hosts, const std::string& id)
	{
		return std::ranges::find_if(hosts, [&id](const ExecutionHost& value)
		                           { return value.id == id; });
	}

	using uam::remote_install::HostHasActiveRuntimeWork;

}

void UamQueryHandler::HandlePreviewRemoteHost(CefRefPtr<CefBrowser>,
	                                           const nlohmann::json& payload,
	                                           CefRefPtr<Callback> cb)
{
	ExecutionHost host;
	std::string error;
	uam::remote::BootstrapPlan plan;
	if (!RemoteHostFromPayload(payload, host, error) || !BuildPlan(host, plan, error))
	{
		cb->Failure(400, error);
		return;
	}
	cb->Success(nlohmann::json{{"host", uam::execution_hosts::Serialize({host})[1]},
	                           {"preview", uam::remote::BootstrapPlanPreview(plan)}}.dump());
}

void UamQueryHandler::HandleInstallRemoteHost(CefRefPtr<CefBrowser> browser,
	                                           const nlohmann::json& payload,
	                                           CefRefPtr<Callback> cb)
{
	ExecutionHost host;
	std::string error;
	if (!RemoteHostFromPayload(payload, host, error))
	{
		cb->Failure(400, error);
		return;
	}
	const auto collision = FindMutableHost(m_app.settings.execution_hosts, host.id);
	if (collision != m_app.settings.execution_hosts.end() &&
	    collision->ssh_alias != host.ssh_alias)
	{
		cb->Failure(409, "Another remote host already uses this id.");
		return;
	}
	if (g_remote_install_tokens.contains(host.id))
	{
		cb->Failure(409, "This remote helper is already being installed.");
		return;
	}
	// CEF cancellation names the query, not the callback, so capture it before any wrapper.
	const auto query_entry = m_remoteInstallQueryIdentities.find(cb.get());
	const ChatIconQueryIdentity query = query_entry == m_remoteInstallQueryIdentities.end()
	    ? ChatIconQueryIdentity{-1, "", -1} : query_entry->second;
	// Registered before any wait, so a cancel while background work stops is not lost.
	const auto stop = std::make_shared<std::stop_source>();
	std::erase_if(m_remoteInstallStops, [](const auto& install) { return install.second.expired(); });
	m_remoteInstallStops.emplace_back(query, stop);
	// Fence before counting: a queued Git read that starts from here on is refused instead of launching the helper
	// this request replaces. The fence lasts as long as the request's callback, so it ends with the install.
	cb = new RemoteInstallScanPauseCallback(cb, m_app.remote_vcs_operation_leases_by_host_id[host.id].Fence());
	// Git operations and input still being saved are never interrupted, so they refuse before anything is stopped and
	// without the busy status: Stop and update could not clear them.
	std::string refusal_code;
	if (const std::string refusal = uam::remote_install::ForceRefusal(m_app, host.id, &refusal_code); !refusal.empty())
	{
		g_remote_install_reattach_probes.erase(host.id);
		uam::diagnostics::Write("[remote-install] refused host_id=" + host.id + " reason=" + refusal_code);
		cb->Failure(409, refusal);
		return;
	}
	// Only the user's explicit Stop and update sets force; without it busy work refuses the install and nothing is stopped.
	const bool force = payload.value("force", false);
	if (force)
	{
		const bool first = !g_remote_install_forced_stops.contains(host.id);
		uam::remote_install::ForcedStops& forced = g_remote_install_forced_stops[host.id];
		uam::remote_install::ForceStopHostWork(m_app, host.id, forced);
		if (first)
			uam::diagnostics::Write("[remote-install] forced host_id=" + host.id + " chats=" + std::to_string(forced.chats.size()) +
			    " cli=" + std::to_string(forced.recheck_provider_ids.size()));
		// Each forced request (re-entries included) holds the restart until its callback, after every wait and stage, is released.
		++g_remote_install_forced_requests[host.id];
		const std::weak_ptr<void> lifetime = m_asyncLifetime;
		cb = new RemoteInstallScanPauseCallback(cb, std::shared_ptr<void>(nullptr, [this, lifetime, browser, host_id = host.id](void*)
		{
			if (lifetime.expired()) return;
			if (const auto live = g_remote_install_forced_requests.find(host_id); live != g_remote_install_forced_requests.end() && --live->second > 0) return;
			g_remote_install_forced_requests.erase(host_id);
			CefRefPtr<PendingRemoteInstallTask> restart = new PendingRemoteInstallTask(lifetime, [this, browser, host_id, stops = std::optional<uam::remote_install::ForcedStops>(),
			    settle = std::optional<std::chrono::steady_clock::time_point>()](bool expired) mutable
			{
				// A newer Stop and update on this host owns the restart; hand it what this one stopped.
				if (g_remote_install_forced_requests.contains(host_id))
				{
					if (stops) uam::remote_install::MergeForcedStops(g_remote_install_forced_stops[host_id], *stops);
					return true;
				}
				// Another install holds the host; nothing relaunches against a helper being replaced.
				if (g_remote_install_tokens.contains(host_id) && !expired) return false;
				if (!stops)
				{
					auto node = g_remote_install_forced_stops.extract(host_id);
					if (node.empty()) return true;
					stops = std::move(node.mapped());
				}
				const auto now = std::chrono::steady_clock::now();
				if (!settle) settle = now + kRemoteInstallWaitLimit;
				if (!uam::remote_install::RestartForcedStops(m_app, host_id, *stops, expired || now >= *settle)) return false;
				RefreshUsageTargets();
				uam::PushStateUpdateIfChanged(browser, m_app);
				return true;
			}, kRemoteInstallRestartLimit);
			(void)CefPostTask(TID_UI, restart);
		}));
	}
	uam::remote_install::HostRuntimeBlockReason block_reason = uam::remote_install::HostRuntimeBlockReason::None;
	std::string block_chat_id;
	if (HostHasActiveRuntimeWork(m_app, host.id, true, &block_reason, &block_chat_id) && !force)
	{
		g_remote_install_reattach_probes.erase(host.id);
		uam::diagnostics::Write(std::string("[remote-install] refused host_id=") + host.id + " reason=" + uam::remote_install::HostRuntimeBlockReasonCode(block_reason) +
		    " chat_id=" + block_chat_id);
		// A distinct status lets the app offer Stop and update instead of only reporting the refusal.
		cb->Failure(uam::remote_install::kHostBusyStatus, uam::remote_install::HostRuntimeBlockMessage(m_app, block_reason, block_chat_id));
		return;
	}
	std::optional<ExecutionHost> previous_host;
	if (collision != m_app.settings.execution_hosts.end())
	{
		previous_host = *collision;
		uam::execution_hosts::CarryUserOwnedHostFields(host, *collision);
	}
	uam::remote::BootstrapPlan plan;
	if (!BuildPlan(host, plan, error))
	{
		g_remote_install_reattach_probes.erase(host.id);
		cb->Failure(400, error);
		return;
	}
	// Refresh reads against the old helper would be refused at completion; stop them now.
	StopNativeHistoryReadsOnHost(host.id);
	if (previous_host.has_value())
	{
		plan.previous_platform = previous_host->platform;
		plan.previous_version = previous_host->runner_version;
		plan.previous_runner_directory = previous_host->runner_directory;
		plan.previous_protocol_version = previous_host->runner_protocol_version > 0
		    ? previous_host->runner_protocol_version
		    : 2;
	}
	// Pausing cancels a running background scan, so pause only after the busy-work and plan checks that can refuse this request.
	if (m_app.startup_native_import_service)
	{
		std::shared_ptr<void> pause = m_app.startup_native_import_service->PauseBackgroundScanOnHost(host.id);
		if (pause) cb = new RemoteInstallScanPauseCallback(cb, std::move(pause));
	}
	// A saved stop is set aside unanswered only when this install asks the same helper to stop, which refuses while it owns a process.
	const bool same_helper = previous_host.has_value() &&
	    uam::remote_install::InstallKeepsHelperEndpoint(*previous_host, plan.version, host.runner_directory, uam::remote::kRunnerProtocolVersion);
	// Idle kept-alive provider processes stop through the confirmed remote stop; unreachable saved authority does not block (#771).
	const std::size_t stopping_idle = uam::remote_install::QuiesceRetainedProcessesOnHost(m_app, host.id, &g_remote_install_reattach_probes[host.id]);
	if (stopping_idle != 0)
		uam::diagnostics::Write("[remote-install] stopping idle chat processes host_id=" + host.id + " count=" + std::to_string(stopping_idle));
	if (uam::remote_install::HostHasRuntimeWork(m_app, host.id, uam::remote_install::HostWorkScope::InstallWait, nullptr, nullptr, &g_remote_install_reattach_probes[host.id], same_helper))
	{
		ExecutionHost reserved = previous_host.value_or(host);
		reserved.runner_status = "installing";
		if (collision != m_app.settings.execution_hosts.end()) *collision = reserved;
		else m_app.settings.execution_hosts.push_back(reserved);
		const std::string nonce = plan.nonce;
		g_remote_install_tokens[host.id] = nonce;
		g_remote_install_waits.insert(host.id);
		const auto restore = [this, browser, reserved, previous_host, nonce]()
		{
			const auto operation = g_remote_install_tokens.find(reserved.id);
			if (operation == g_remote_install_tokens.end() || operation->second != nonce) return false;
			g_remote_install_waits.erase(reserved.id);
			const bool restored = uam::remote_install::RestoreReservedHost(m_app.settings.execution_hosts, reserved, previous_host);
			g_remote_install_tokens.erase(operation);
			RefreshUsageTargets();
			uam::PushStateUpdateIfChanged(browser, m_app);
			return restored;
		};
		try
		{
			std::vector<std::string> discoveries;
			for (const auto& session : m_app.acp_sessions)
				if (session && uam::remote_install::IsQuiesceableDiscovery(m_app, *session, host.id)) discoveries.push_back(session->chat_id);
			for (const std::string& chat_id : discoveries)
				(void)uam::StopAcpSession(m_app, chat_id, uam::AcpStopPurpose::ProviderUpdate);
			m_app.status_line = !discoveries.empty() ? "Stopping model discovery on this host before installing its helper."
			    : stopping_idle != 0 ? "Stopping idle chat processes on this host before installing its helper."
			    : "Waiting for work on this host to stop before installing its helper.";
			RefreshUsageTargets();
			uam::PushStateUpdateIfChanged(browser, m_app);
			CefRefPtr<PendingRemoteInstallTask> task = new PendingRemoteInstallTask(m_asyncLifetime,
			    [this, browser, payload, cb, query, stop, reserved, nonce, restore, same_helper, force](bool expired)
			    {
				const auto operation = g_remote_install_tokens.find(reserved.id);
				const auto current = FindMutableHost(m_app.settings.execution_hosts, reserved.id);
				if (operation == g_remote_install_tokens.end() || operation->second != nonce ||
				    current == m_app.settings.execution_hosts.end() || *current != reserved)
				{
					(void)restore();
					g_remote_install_reattach_probes.erase(reserved.id);
					cb->Failure(409, "The remote host changed while its background work was stopping; install the helper again.");
					return true;
				}
				if (stop->stop_requested())
				{
					(void)restore();
					g_remote_install_reattach_probes.erase(reserved.id);
					cb->Failure(409, "Remote setup was canceled.");
					return true;
				}
				if (expired)
				{
					// Observe only: a terminal wait can also follow a repost failure or exception.
					uam::remote_install::HostRuntimeBlockReason wait_block_reason = uam::remote_install::HostRuntimeBlockReason::None;
					std::string wait_block_chat_id;
					(void)uam::remote_install::HostHasRuntimeWork(m_app, reserved.id, uam::remote_install::HostWorkScope::InstallWait, &wait_block_reason, &wait_block_chat_id,
					    &g_remote_install_reattach_probes[reserved.id], same_helper);
					(void)restore();
					g_remote_install_reattach_probes.erase(reserved.id);
					uam::diagnostics::Write(std::string("[remote-install] wait expired host_id=") + reserved.id + " reason=" + uam::remote_install::HostRuntimeBlockReasonCode(wait_block_reason) +
					    " chat_id=" + wait_block_chat_id);
					const std::string named = uam::remote_install::HostRuntimeBlockMessage(m_app, wait_block_reason, wait_block_chat_id);
					// After Stop and update the choice has been made, so a wait that still runs out is a plain failure.
					cb->Failure(force ? 409 : uam::remote_install::kHostBusyStatus,
					    named.empty() ? std::string("Work on this host has not finished stopping; try the update again in a moment.") : named);
					return true;
				}
				// A turn that reconnected during a forced wait is stopped (and continued afterwards) like the rest.
				if (force) uam::remote_install::ForceStopHostWork(m_app, reserved.id, g_remote_install_forced_stops[reserved.id]);
				// A reattach that became idle during the wait is stopped too.
				(void)uam::remote_install::QuiesceRetainedProcessesOnHost(m_app, reserved.id, &g_remote_install_reattach_probes[reserved.id]);
				if (uam::remote_install::HostHasRuntimeWork(m_app, reserved.id, uam::remote_install::HostWorkScope::InstallWait, nullptr, nullptr,
				        &g_remote_install_reattach_probes[reserved.id], same_helper)) return false;
				if (!restore())
				{
					g_remote_install_reattach_probes.erase(reserved.id);
					cb->Failure(409, "The remote host changed; install the helper again.");
					return true;
				}
				// Revalidate and reserve synchronously, before another UI poll can admit discovery.
				m_remoteInstallQueryIdentities[cb.get()] = query;
				struct ForgetQuery
				{
					std::unordered_map<Callback*, ChatIconQueryIdentity>& identities;
					Callback* callback;
					~ForgetQuery() { identities.erase(callback); }
				} forget{m_remoteInstallQueryIdentities, cb.get()};
				HandleInstallRemoteHost(browser, payload, cb);
				return true;
			    });
			if (!CefPostDelayedTask(TID_UI, task, 50))
			{
				(void)restore();
				g_remote_install_reattach_probes.erase(reserved.id);
				cb->Failure(503, "The helper installation queue is unavailable; try again after background work stops.");
			}
		}
		catch (...)
		{
			(void)restore();
			g_remote_install_reattach_probes.erase(reserved.id);
			cb->Failure(500, "The helper installation could not pause background work; try again after it stops.");
		}
		return;
	}

	host.runner_status = "installing";
	if (auto existing = FindMutableHost(m_app.settings.execution_hosts, host.id);
	    existing != m_app.settings.execution_hosts.end())
	{
		host.platform = existing->platform;
		host.architecture = existing->architecture;
		host.runner_version = existing->runner_version;
		host.runner_protocol_version = existing->runner_protocol_version;
		host.runner_sha256 = existing->runner_sha256;
		host.runner_build_label = existing->runner_build_label;
		host.last_seen_at = existing->last_seen_at;
		*existing = host;
	}
	else
		m_app.settings.execution_hosts.push_back(host);
	// Install progress is transient. A competing controller must not change
	// durable host metadata before the target-side transaction lock succeeds.
	RefreshUsageTargets();
	uam::PushStateUpdateIfChanged(browser, m_app);
	const std::string install_nonce = plan.nonce;
	g_remote_install_tokens[host.id] = install_nonce;
	g_remote_install_waits.erase(host.id); // the real install holds reconnects
	{
		// Each saved process record the install sets aside, so a later lost process can be traced (#771).
		const auto probes = g_remote_install_reattach_probes.find(host.id);
		const uam::remote_install::ReattachProbes* retried = probes == g_remote_install_reattach_probes.end() ? nullptr : &probes->second;
		for (const ChatSession& chat : m_app.chats)
			if (uam::remote_install::ClassifyRetainedProcess(m_app, chat, host.id, retried, same_helper) == uam::remote_install::RetainedProcess::Unreachable)
				uam::diagnostics::Write("[remote-install] set aside unreachable process host_id=" + host.id + " chat_id=" + chat.id +
				    " retried=" + std::to_string(retried != nullptr && retried->contains(chat.id)) +
				    " runtime=" + std::to_string(uam::FindAcpSessionForChat(m_app, chat.id) != nullptr));
	}
	g_remote_install_reattach_probes.erase(host.id);

	auto result = std::make_shared<uam::remote::BootstrapResult>();
	auto install_plan = std::make_shared<uam::remote::BootstrapPlan>(std::move(plan));
	if (std::vector<std::string> known = ProviderCliCompatibilityService().CheckedProvidersOnHost(m_app, host.id); !known.empty()) g_remote_install_known_clis[host.id] = std::move(known);
	// Every stage holds the stop source; it expires when the last stage settles.
	const auto run_install = [this, browser, cb, host, install_nonce, previous_host, install_plan, result, stop](std::string saved_nonce, std::string saved_identity)
	{
	return DispatchRemoteInstallStage(cb,
	    [install_plan, result, stop, saved_nonce = std::move(saved_nonce), saved_identity = std::move(saved_identity)]()
	    {
		    const uam::remote::BootstrapPlan& plan = *install_plan;
		    *result = uam::remote::ExecuteBootstrapPlan(plan, std::move(*result), saved_nonce, saved_identity, stop->get_token());
		    if (result->ok)
		    {
			    uam::remote::RunnerClient client(
			        PlatformServicesFactory::Instance().process_service,
			        uam::remote::SshBridgeArgv(plan.ssh_alias, result->platform,
			                                   plan.version, plan.runner_directory,
			                                   uam::remote::kRunnerProtocolVersion),
			        plan.version, uam::remote::kRunnerProtocolVersion);
			    if (!client.Connect(&result->error))
			    {
				    std::string rollback_error;
				    result->ok = false;
				    uam::diagnostics::Write("[remote-install] New helper did not answer: " + result->error);
				    result->error = "The new helper did not answer after installation.";
				    const bool rolled_back = uam::remote::FinalizeBootstrapPlan(
				        plan, *result, false, &rollback_error);
				    result->rollback_confirmed = rolled_back;
				    if (!rolled_back && !rollback_error.empty())
				    {
					    uam::diagnostics::Write("[remote-install] Rollback failed: " + rollback_error);
					    result->error = "The new helper did not answer and could not be rolled back.";
				    }
				    else if (!plan.previous_version.empty())
				    {
					    uam::remote::RunnerClient previous_client(
					        PlatformServicesFactory::Instance().process_service,
					        uam::remote::SshBridgeArgv(
					            plan.ssh_alias, plan.previous_platform,
					            plan.previous_version, plan.previous_runner_directory,
					            plan.previous_protocol_version),
					        plan.previous_version, plan.previous_protocol_version);
					    if (!previous_client.Connect(&rollback_error))
					    {
						    uam::diagnostics::Write("[remote-install] Previous helper verification failed: " + rollback_error);
						    result->error = "The new helper did not answer, and the previous helper did not answer either.";
					    }
				    }
			    }
		    }
		    return result->ok
		        ? uam::query_handler_async::AsyncSuccess(nlohmann::json{{"ok", true}})
		        : uam::query_handler_async::AsyncFailure(500, result->error);
	    },
	    [this, browser, cb, host_id = host.id, install_nonce,
	     ssh_alias = host.ssh_alias, runner_directory = host.runner_directory,
	     previous_host, install_plan, result, stop](
	        uam::query_handler_async::AsyncCefResult& response)
	    {
		    const auto release_install = [this, host_id, install_nonce]()
		    {
			    const auto operation = g_remote_install_tokens.find(host_id);
			    if (operation == g_remote_install_tokens.end() || operation->second != install_nonce) return;
			    g_remote_install_tokens.erase(operation);
			    // The install changed this computer's identity, which dropped its known CLI versions and hid their updates.
			    if (ProviderCliCompatibilityService().RecheckProvidersOnHost(m_app, g_remote_install_known_clis[host_id], host_id)) g_remote_install_known_clis.erase(host_id);
		    };
		    const auto restore_host = [this, host_id, previous_host, result]()
		    {
			    auto current = FindMutableHost(m_app.settings.execution_hosts, host_id);
			    if (!result->PreviousInstallationConfirmed())
			    {
				    if (current != m_app.settings.execution_hosts.end()) uam::execution_hosts::RequireInstallReconciliation(*current);
				    return; // Retain the pending target identity and nonce as well as the fence.
			    }
			    if (previous_host.has_value())
			    {
				    // Recovery under the owned lock settled any earlier interrupted install.
				    ExecutionHost restored = uam::execution_hosts::RestoredPreviousInstallation(*previous_host);
				    if (current != m_app.settings.execution_hosts.end()) *current = std::move(restored);
				    else m_app.settings.execution_hosts.push_back(std::move(restored));
			    }
			    else if (result->PreviousInstallationConfirmed() && current != m_app.settings.execution_hosts.end())
				    m_app.settings.execution_hosts.erase(current);
		    };
		    const auto finalize_remote = [&](bool keep_new_runner, bool restore_previous)
		    {
			    if (!result->ok)
			    {
				    release_install();
				    RefreshUsageTargets();
				    uam::PushStateUpdateIfChanged(browser, m_app);
				    return;
			    }
			    RefreshUsageTargets();
			    uam::PushStateUpdateIfChanged(browser, m_app);
			    uam::query_handler_async::AsyncCefResult outcome = response;
			    const auto finalized = std::make_shared<bool>(false);
			    const auto committed = std::make_shared<bool>(false);
			    const bool startup_needed = keep_new_runner && previous_host && previous_host->startup_enabled;
			    const auto startup_confirmed = std::make_shared<std::optional<bool>>();
			    const bool finalization_queued = DispatchRemoteInstallStage(cb,
				[install_plan, result, keep_new_runner, outcome, finalized, committed, startup_needed, startup_confirmed, stop]() mutable
			        {
				        std::string error;
				        *finalized = uam::remote::FinalizeBootstrapPlan(
				            *install_plan, *result, keep_new_runner, &error,
				            keep_new_runner ? stop->get_token() : std::stop_token{}, committed.get()); // Rollback ignores cancel.
				        if (!keep_new_runner) result->rollback_confirmed = *finalized;
				        if (!*finalized)
				        {
					        if (!error.empty()) uam::diagnostics::Write("[remote-install] Helper finalization failed: " + error);
					        if (keep_new_runner && *committed)
						        return uam::query_handler_async::AsyncSuccess({
						            {"ok", true}, {"warning", "The old remote helper backup could not be removed."}});
					        if (keep_new_runner)
						        return uam::query_handler_async::AsyncFailure(500,
						            "The helper installation could not be confirmed; run setup again to fix it.");
					        if (!outcome.error.empty()) uam::diagnostics::Write("[remote-install] Setup failed before rollback: " + outcome.error);
					        outcome.error = "Setup failed and the remote helper could not be rolled back.";
				        }
				        if (*finalized && startup_needed)
				        {
					        uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
					            uam::remote::SshBridgeArgv(install_plan->ssh_alias, result->platform, install_plan->version,
					                install_plan->runner_directory, uam::remote::kRunnerProtocolVersion), install_plan->version, uam::remote::kRunnerProtocolVersion);
					        *startup_confirmed = client.ConfigureStartup(true, &error);
					        if (!**startup_confirmed)
					        {
						        uam::diagnostics::Write("[remote-install] Runner startup could not be confirmed: " + error);
						        return uam::query_handler_async::AsyncSuccess({{"ok", true}, {"warning", "The helper was installed; save this host's options to confirm runner startup."}});
					        }
				        }
				        return outcome;
			        },
				 [this, browser, host_id, install_nonce, restore_previous, keep_new_runner,
			         restore_host, release_install, finalized, committed, startup_confirmed](
			            uam::query_handler_async::AsyncCefResult& final_response)
			        {
				        const auto operation = g_remote_install_tokens.find(host_id);
				        if (keep_new_runner && operation != g_remote_install_tokens.end() && operation->second == install_nonce)
				        {
					        const auto current = FindMutableHost(m_app.settings.execution_hosts, host_id);
					        if (current != m_app.settings.execution_hosts.end())
					        {
						        uam::execution_hosts::ApplyInstallCommit(*current, *committed);
					        }
					        if (!PersistenceCoordinator().SaveSettings(m_app))
					        {
						        if (current != m_app.settings.execution_hosts.end()) uam::execution_hosts::RequireInstallReconciliation(*current);
						        final_response = uam::query_handler_async::AsyncFailure(500, "Remote setup could not save its final status; run setup again to fix it.");
					        }
				        }
				        if (restore_previous && operation != g_remote_install_tokens.end() &&
				            operation->second == install_nonce)
				        {
					        restore_host();
					        if (!*finalized)
					        {
						        const auto current = FindMutableHost(m_app.settings.execution_hosts, host_id);
						        if (current != m_app.settings.execution_hosts.end()) current->runner_status = "error";
					        }
					        if (!PersistenceCoordinator().SaveSettings(m_app))
					        {
						        uam::diagnostics::Write("[remote-install] The previous host status could not be saved after: " + final_response.error);
						        final_response.error = "Setup failed and the previous host status could not be saved.";
					        }
				        }
				        if (!restore_previous && startup_confirmed->has_value())
				        {
					        const auto current = FindMutableHost(m_app.settings.execution_hosts, host_id);
					        if (current != m_app.settings.execution_hosts.end())
					        {
						        current->startup_status = **startup_confirmed ? "enabled" : "error";
						        current->runner_startup_applied = **startup_confirmed ? "enabled" : "failed";
						        current->runner_startup_error = **startup_confirmed ? "" : "Runner startup could not be confirmed after installation.";
					        }
					        if (!PersistenceCoordinator().SaveSettings(m_app))
					        {
						        if (current != m_app.settings.execution_hosts.end())
						        {
							        current->startup_status = "pending";
							        current->runner_startup_applied.reset();
							        current->runner_startup_error.clear();
						        }
						        final_response = uam::query_handler_async::AsyncFailure(500, "The helper was installed, but save this host's options again to confirm startup.");
					        }
				        }
				        release_install();
				        RefreshUsageTargets();
				        uam::PushStateUpdateIfChanged(browser, m_app);
			        });
			    response.callback_deferred = true;
			    if (!finalization_queued)
			    {
				    // No rollback ran. Keep the host unavailable until setup is retried.
				    if (restore_previous || keep_new_runner)
				    {
					    const auto current = FindMutableHost(m_app.settings.execution_hosts, host_id);
					    if (current != m_app.settings.execution_hosts.end()) uam::execution_hosts::RequireInstallReconciliation(*current);
					    PersistenceCoordinator().SaveSettings(m_app);
				    }
				    release_install();
				    RefreshUsageTargets();
				    uam::PushStateUpdateIfChanged(browser, m_app);
			    }
		    };
		    const auto operation = g_remote_install_tokens.find(host_id);
		    if (operation == g_remote_install_tokens.end() || operation->second != install_nonce)
		    {
			    response = uam::query_handler_async::AsyncFailure(
			        409, "A stale remote helper install result was ignored.");
			    finalize_remote(false, false);
			    return;
		    }
		    auto found = FindMutableHost(m_app.settings.execution_hosts, host_id);
		    if (found == m_app.settings.execution_hosts.end())
		    {
			    response = uam::query_handler_async::AsyncFailure(
			        409, "The remote host was removed before setup finished.");
			    finalize_remote(false, false);
			    return;
		    }
		    if (found->runner_status != "installing" || found->ssh_alias != ssh_alias ||
		        found->runner_directory != runner_directory || found->runner_install_nonce != install_nonce ||
		        found->runner_install_identity != uam::remote::BootstrapInstallIdentity(*install_plan, *result))
		    {
			    response = uam::query_handler_async::AsyncFailure(
			        409, "A stale remote helper install result was ignored.");
			    finalize_remote(false, false);
			    return;
		    }
		    if (!result->ok)
			    restore_host();
		    else
		    {
			    // A handshake verifies the process, not the transaction's commit.
			    found->runner_status = "installing";
			    found->runner_install_unresolved = true;
			    if (found->startup_enabled) found->startup_status = "pending";
			    found->runner_startup_applied.reset();
			    found->runner_startup_error.clear();
			    std::string version = uam::constants::kAppVersion;
			    if (!version.empty() && (version.front() == 'V' || version.front() == 'v'))
				    version.erase(version.begin());
			    found->runner_version = std::move(version);
			    found->platform = result->platform;
			    found->architecture = result->architecture;
			    found->last_seen_at = uam::time::IsoUtcTimestampNow();
			    found->runner_protocol_version = uam::remote::kRunnerProtocolVersion;
			    // The checksum the bootstrap verified before publishing the remote manifest; it identifies a rebuild with an unchanged version.
			    found->runner_sha256 = uam::remote::InstalledArtifactSha256(*install_plan, *result);
			    // Display only: names the local build that packaged this helper; release builds record none.
			    found->runner_build_label = UAM_LOCAL_BUILD_LABEL;
		    }
		    if (!PersistenceCoordinator().SaveSettings(m_app))
		    {
			    response = uam::query_handler_async::AsyncFailure(
			        500, "Remote setup could not save its status.");
			    if (result->ok)
			    {
				    found->runner_status = "installing";
				    finalize_remote(false, true);
			    }
			    else
			    {
				    if (!PersistenceCoordinator().SaveSettings(m_app))
					    response.error = "Remote setup could not save its status or the previous host status.";
				    finalize_remote(false, false);
			    }
			    return;
		    }
		    finalize_remote(true, false);
	    });
	};
	const bool queued = DispatchRemoteInstallStage(cb,
	    [install_plan, result, stop]()
	    {
		    *result = uam::remote::AcquireBootstrapPlan(*install_plan, stop->get_token());
		    // 502 marks a failed first SSH contact, the only failure the UI pairs with an SSH connection hint.
		    return result->ok ? uam::query_handler_async::AsyncSuccess({})
		        : uam::query_handler_async::AsyncFailure(result->transport_failed ? 502 : 500, result->error);
	    },
	    [this, browser, host, install_nonce, previous_host, install_plan, result, run_install](uam::query_handler_async::AsyncCefResult& response)
	    {
		    const auto operation = g_remote_install_tokens.find(host.id);
		    auto current = FindMutableHost(m_app.settings.execution_hosts, host.id);
		    const bool owns = operation != g_remote_install_tokens.end() && operation->second == install_nonce &&
		        current != m_app.settings.execution_hosts.end() && current->runner_status == "installing" &&
		        current->ssh_alias == host.ssh_alias && current->runner_directory == host.runner_directory;
		    if (!owns)
		    {
			    // A token left behind would keep this host's reconnects waiting for an install that no longer runs.
			    if (operation != g_remote_install_tokens.end() && operation->second == install_nonce) g_remote_install_tokens.erase(operation);
			    response = uam::query_handler_async::AsyncFailure(409, "The SSH host changed before setup acquired its lock.");
			    return;
		    }
		    if (!result->ok)
		    {
			    // A losing target-lock contender has not recovered or mutated anything.
			    (void)uam::remote_install::RestoreReservedHost(m_app.settings.execution_hosts, host, previous_host);
			    g_remote_install_tokens.erase(operation);
			    RefreshUsageTargets(); uam::PushStateUpdateIfChanged(browser, m_app);
			    return;
		    }
		    const ExecutionHost reservation = *current;
		    uam::execution_hosts::BeginInstallFence(*current, install_nonce, uam::remote::BootstrapInstallIdentity(*install_plan, *result));
		    if (!PersistenceCoordinator().SaveSettings(m_app))
		    {
			    *current = reservation;
			    (void)uam::remote_install::RestoreReservedHost(m_app.settings.execution_hosts, host, previous_host);
			    g_remote_install_tokens.erase(operation);
			    response = uam::query_handler_async::AsyncFailure(500, "Remote setup could not save its pending installation fence.");
			    RefreshUsageTargets(); uam::PushStateUpdateIfChanged(browser, m_app);
			    return;
		    }
		    // No target recovery or activation is authorised before this durable save.
		    response.callback_deferred = true;
		    if (!run_install(current->runner_install_nonce, current->runner_install_identity))
		    {
			    // The saved fence remains authoritative even if callback delivery is lost.
			    uam::execution_hosts::RequireInstallReconciliation(*current);
			    g_remote_install_tokens.erase(operation);
		    }
		    RefreshUsageTargets(); uam::PushStateUpdateIfChanged(browser, m_app);
	    });
	if (!queued)
	{
		g_remote_install_tokens.erase(host.id);
		(void)uam::remote_install::RestoreReservedHost(m_app.settings.execution_hosts, host, previous_host);
		RefreshUsageTargets();
		uam::PushStateUpdateIfChanged(browser, m_app);
	}
}

bool UamQueryHandler::DispatchRemoteInstallStage(CefRefPtr<Callback> cb, ManagedSubagentWorker worker, ManagedSubagentCompletion completion)
{
	// SSH setup can take minutes; its own thread keeps the shared user-blocking queue free.
	if (!m_remoteInstallQueries) m_remoteInstallQueries = CefThread::CreateThread("uam-remote-install");
	if (m_remoteInstallQueries && m_remoteInstallQueries->GetTaskRunner()->PostTask(
	        new uam::query_handler_async::CefQueryWorkerTask(m_asyncLifetime, cb, std::move(worker), std::move(completion))))
		return true;
	if (cb) cb->Failure(503, "The helper installation worker is unavailable.");
	return false;
}

void UamQueryHandler::HandleCheckRemoteHostInstruction(CefRefPtr<CefBrowser>, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const ExecutionHost* host = uam::execution_hosts::Find(m_app.settings.execution_hosts, payload.value("id", ""));
	const std::string path = uam::strings::Trim(payload.value("instructionFile", ""));
	if (host == nullptr || host->id == "local" || !uam::execution_hosts::IsAbsoluteRemotePath(host->platform, path))
	{ cb->Failure(400, "Use an absolute instruction file path on this SSH host."); return; }
	if (host->runner_install_unresolved)
	{ cb->Failure(409, "Run helper setup again to finish the unfinished helper installation."); return; }
	uam::query_handler_async::RunAsyncCefQuery(SlowQueryRunner(host->id), m_asyncLifetime, cb, [host = *host, path]()
	{
		uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
		    host);
		std::string text;
		std::string error;
		return client.ReadTextFile(uam::paths::PathFromUtf8(path), text, &error, {}, true)
		    ? uam::query_handler_async::AsyncSuccess({{"bytes", text.size()}})
		    : uam::query_handler_async::AsyncFailure(502, error);
	});
}

void UamQueryHandler::HandleSaveRemoteHostOptions(CefRefPtr<CefBrowser> browser,
    const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string id = payload.value("id", "");
	const auto host = FindMutableHost(m_app.settings.execution_hosts, id);
	if (host == m_app.settings.execution_hosts.end() || id == "local")
	{
		cb->Failure(404, "The SSH host no longer exists.");
		return;
	}
	ExecutionHost updated = *host;
	if (payload.contains("instructionText"))
	{
		const nlohmann::json& text = payload["instructionText"];
		if (!text.is_null() && (!text.is_string() || text.get_ref<const std::string&>().size() > uam::execution_hosts::kMaxInstructionTextBytes))
		{ cb->Failure(400, "Host instruction text must be text of at most 256 KiB, or null for the legacy file."); return; }
		updated.instruction_text = text.is_null() ? std::nullopt : std::optional<std::string>(text.get<std::string>());
	}
	updated.instruction_file = uam::strings::Trim(payload.value("instructionFile", host->instruction_file));
	updated.startup_enabled = payload.value("startupEnabled", host->startup_enabled);
	updated.cli_updates_as_admin = payload.value("cliUpdatesAsAdmin", host->cli_updates_as_admin);
	if (updated.cli_updates_as_admin && updated.platform != "linux")
	{
		cb->Failure(400, "CLI update elevation is supported only on Linux SSH hosts.");
		return;
	}
	if (updated.cli_updates_as_admin != host->cli_updates_as_admin)
	{
		for (const auto& [key, task] : m_app.runtime_cli_install_tasks)
		{
			if (task.running && task.execution_host.id == id)
			{ cb->Failure(409, "Wait for this host's CLI update to finish before changing elevation."); return; }
		}
		for (const auto& [key, pending] : m_app.pending_cli_updates)
		{
			if (pending.execution_host.id == id)
			{ cb->Failure(409, "Wait for this host's pending CLI update before changing elevation."); return; }
		}
	}
	if (g_remote_install_tokens.contains(id) ||
	    ((updated.instruction_file != host->instruction_file || updated.instruction_text != host->instruction_text) && HostHasActiveRuntimeWork(m_app, id)))
	{
		cb->Failure(409, "Stop or finish this host's sessions before changing its instructions.");
		return;
	}
	std::string error;
	if (!uam::execution_hosts::NormalizeRemote(updated, &error))
	{
		cb->Failure(400, error);
		return;
	}
	const ExecutionHost observed = *host;
	const bool configure_startup = uam::execution_hosts::NeedsStartupConfiguration(updated, observed);
	if (configure_startup && observed.runner_install_unresolved)
	{ cb->Failure(409, "Run helper setup again to finish the unfinished helper installation."); return; }
	updated.startup_status = configure_startup ? "pending" : observed.startup_status;
	if (configure_startup)
	{
		updated.runner_startup_applied = "pending";
		updated.runner_startup_error.clear();
	}
	const AppSettings previous = m_app.settings;
	*host = updated;
	if (!PersistenceCoordinator().SaveSettings(m_app))
	{
		m_app.settings = previous;
		cb->Failure(500, "Host options could not be saved.");
		return;
	}
	RefreshUsageTargets();
	uam::PushStateUpdateIfChanged(browser, m_app);
	if (!configure_startup) { cb->Success("{}"); return; }
	const std::string token = PlatformServicesFactory::Instance().process_service.GenerateUuid();
	g_remote_install_tokens[id] = token;
	g_remote_install_waits.erase(id);
	// Persist pending intent before changing the target. A lost UI callback remains recoverable by Save.
	const bool queued = uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb,
	    [updated]()
	    {
		    uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service,
		        updated);
		    std::string error;
		    return client.ConfigureStartup(updated.startup_enabled, &error)
		        ? uam::query_handler_async::AsyncSuccess({}) : uam::query_handler_async::AsyncFailure(502, error);
	    },
	    [this, browser, observed, updated, token](uam::query_handler_async::AsyncCefResult& response)
	    {
		    const auto operation = g_remote_install_tokens.find(updated.id);
		    if (operation == g_remote_install_tokens.end() || operation->second != token) return;
		    g_remote_install_tokens.erase(operation);
		    const auto current = FindMutableHost(m_app.settings.execution_hosts, updated.id);
		    if (current == m_app.settings.execution_hosts.end() || *current != updated)
		        { response = uam::query_handler_async::AsyncFailure(409, "The SSH host changed while saving its options; save them again to confirm startup."); return; }
		    uam::execution_hosts::ApplyStartupConfigurationResult(*current, observed, response.ok, response.error);
		    if (!PersistenceCoordinator().SaveSettings(m_app))
		    {
			    current->startup_status = "pending";
			    current->runner_startup_applied.reset();
			    current->runner_startup_error.clear();
			    response = uam::query_handler_async::AsyncFailure(500, "Startup changed on the host but could not be recorded; save host options again to confirm it.");
		    }
		    RefreshUsageTargets();
		    uam::PushStateUpdateIfChanged(browser, m_app);
	    });
	if (!queued)
	{
		g_remote_install_tokens.erase(id);
		const auto current = FindMutableHost(m_app.settings.execution_hosts, id);
		if (current != m_app.settings.execution_hosts.end())
		{
			uam::execution_hosts::ApplyStartupConfigurationResult(*current, observed, false, "Startup configuration could not be queued.");
		}
		(void)PersistenceCoordinator().SaveSettings(m_app);
	}

}

void UamQueryHandler::HandleRemoveRemoteHost(CefRefPtr<CefBrowser> browser,
	                                          const nlohmann::json& payload,
	                                          CefRefPtr<Callback> cb)
{
	const std::string id = uam::strings::Trim(payload.value("id", ""));
	if (id.empty() || id == uam::execution_hosts::kLocalHostId)
	{
		cb->Failure(400, "Select a remote host to remove.");
		return;
	}
	if (g_remote_install_tokens.contains(id))
	{
		cb->Failure(409, "Wait for the remote helper install to finish before removing it.");
		return;
	}
	if (HostHasActiveRuntimeWork(m_app, id))
	{
		cb->Failure(409, "Wait for active remote work to finish before removing this host.");
		return;
	}
	if (std::ranges::any_of(m_app.chats, [&id](const ChatSession& chat)
	                       { return chat.execution_host_id == id; }))
	{
		cb->Failure(409, "Move or delete chats assigned to this host before removing it.");
		return;
	}
	if (std::ranges::any_of(m_app.folders, [&id](const ChatFolder& folder)
	                       { return folder.execution_host_id == id; }))
	{
		cb->Failure(409, "Delete workspaces assigned to this host before removing it.");
		return;
	}
	const AppSettings previous = m_app.settings;
	std::erase_if(m_app.settings.execution_hosts,
	              [&id](const ExecutionHost& host) { return host.id == id; });
	if (m_app.settings.execution_hosts.size() == previous.execution_hosts.size())
	{
		cb->Failure(404, "Remote host not found.");
		return;
	}
	if (!PersistenceCoordinator().SaveSettings(m_app))
	{
		m_app.settings = previous;
		cb->Failure(500, "Failed to remove the remote host.");
		return;
	}
	RefreshUsageTargets();
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success("{}");
}

void UamQueryHandler::HandleListRemoteDirectories(CefRefPtr<CefBrowser> browser,
	                                               const nlohmann::json& payload,
	                                               CefRefPtr<Callback> cb)
{
	const std::string host_id = uam::strings::Trim(payload.value("executionHostId", ""));
	const std::string directory = uam::strings::Trim(payload.value("directory", ""));
	const ExecutionHost* configured = uam::execution_hosts::Find(
	    m_app.settings.execution_hosts, host_id);
	if (configured == nullptr || configured->id == uam::execution_hosts::kLocalHostId)
	{
		cb->Failure(404, "Select a configured remote host.");
		return;
	}
	if (!uam::execution_hosts::CanBrowseRemoteDirectories(*configured))
	{
		cb->Failure(409, "The selected remote helper is not ready.");
		return;
	}
	if (!uam::execution_hosts::IsAbsoluteRemotePath(configured->platform, directory))
	{
		cb->Failure(400, "Enter an absolute path for the selected remote system.");
		return;
	}

	const ExecutionHost host = *configured;
	struct DirectoryResult
	{
		uam::remote::DirectoryListing listing;
		std::string error;
		bool connected = false;
		std::string startup_status;
		std::string startup_error;
	};
	auto result = std::make_shared<DirectoryResult>();
	uam::query_handler_async::RunAsyncCefQuery(SlowQueryRunner(host.id), m_asyncLifetime,
	    cb, [host, directory, result]()
	    {
		uam::remote::RunnerClient client(
		    PlatformServicesFactory::Instance().process_service,
		    host);
		if (!client.Connect(&result->error))
		{
			if (!result->error.empty()) uam::diagnostics::Write("[browseRemoteDirectories] Remote helper connection failed: " + result->error);
			return uam::query_handler_async::AsyncFailure(502, uam::remote::RunnerConnectErrorForUser(result->error, "The remote helper could not be reached."));
		}
		result->connected = true;
		(void)client.ObserveStartup(result->startup_status, &result->startup_error);
		if (!client.ListDirectories(uam::paths::PathFromUtf8(directory), result->listing, &result->error))
			return uam::query_handler_async::AsyncFailure(
			    502, result->error.empty() ? "The remote directory could not be listed." : result->error);
		nlohmann::json directories = nlohmann::json::array();
		for (const auto& [name, path] : result->listing.directories)
			directories.push_back({{"name", name}, {"path", path}});
		return uam::query_handler_async::AsyncSuccess({
		    {"directory", result->listing.directory},
		    {"parentDirectory", result->listing.parent_directory},
		    {"directories", std::move(directories)},
		    {"truncated", result->listing.truncated},
		});
	    },
	    [this, browser, host, result](
	        uam::query_handler_async::AsyncCefResult& response)
	    {
		    auto found = FindMutableHost(m_app.settings.execution_hosts, host.id);
		    if (found == m_app.settings.execution_hosts.end() ||
		        !uam::execution_hosts::ApplyHealthObservation(*found, host, result->connected,
		                                                      uam::time::IsoUtcTimestampNow()))
		    {
			    response = uam::query_handler_async::AsyncFailure(
			        409, "The remote helper changed while browsing; try again.");
			    return;
		    }
		    if (!result->startup_status.empty())
		    {
			    found->runner_startup_applied = result->startup_status;
			    found->runner_startup_error.clear();
		    }
		    else if (!found->runner_startup_applied)
		    {
			    found->runner_startup_error = uam::strings::Utf8Prefix(result->startup_error, 300);
		    }
		    if (!PersistenceCoordinator().SaveSettings(m_app) && response.ok)
			    response = uam::query_handler_async::AsyncFailure(
			        500, "Remote helper health changed, but its status could not be saved.");
		    RefreshUsageTargets();
		    uam::PushStateUpdateIfChanged(browser, m_app);
	    });
}
