#pragma once

#include "common/provider/provider_runtime.h"
#include "common/paths/path_utils.h"
#include "common/utils/env_utils.h"
#include <stop_token>

/// The Claude folder this process and the local Claude CLI use, or none when the home folder is unknown.
inline std::optional<std::filesystem::path> LocalClaudeFolder()
{
	if (const std::optional<std::filesystem::path> configured = uam::env::GetTrimmedPath("CLAUDE_CONFIG_DIR")) return configured;
	const std::optional<std::filesystem::path> home = uam::env::GetUserHomePath();
	return home ? std::optional(*home / ".claude") : std::nullopt;
}

/// Ties a session UAM named to the folder that would hold its transcript, so a later start with another folder proves nothing.
inline std::string ClaudeNamedSessionKey(const std::string& session_id)
{
	const std::optional<std::filesystem::path> folder = LocalClaudeFolder();
	return folder ? session_id + " " + uam::paths::Utf8PathString(*folder) : std::string{};
}

class ClaudeCliProviderRuntime final : public IProviderRuntime
{
  public:
	const char* RuntimeId() const override;
	const ProviderCliPolicy* CliVersionPolicy() const override;
	// The initialize control request carries no workspace; discovery reads its models before any turn.
	bool ModelListIsAccountWide() const override { return true; }
	std::vector<std::string> BuildInteractiveArgv(const ProviderProfile& profile, const ChatSession& chat, const AppSettings& settings) const override;
	bool StageInteractiveAgentInstructions(const ExecutionHost& host, std::string_view instructions, std::vector<std::string>& argv, std::string& staged_context, std::string& error) const override;
	CustomAgentNativeLimits CustomAgentNativeLimitsFor(const CustomAgentNativeLimitRoute& route) const override;
	bool StageCliHandoffContext(const ProviderCliHandoffStaging& staging, std::vector<std::string>& argv, std::string& error) const override;
	MessageRole RoleFromNativeType(const ProviderProfile& profile, std::string_view native_type) const override;
	std::vector<ChatSession> LoadHistory(const ProviderProfile& profile, const std::filesystem::path& data_root, const std::filesystem::path& native_history_chats_dir, const ProviderRuntimeHistoryLoadOptions& options) const override;
	bool SaveHistory(const ProviderProfile& profile, const std::filesystem::path& data_root, const ChatSession& chat) const override;
	std::string_view DefaultTextWorkerModel() const override { return "haiku"; }
	std::vector<std::string> BuildWorkerArgv(const ProviderProfile& profile, const AppSettings& settings, std::string_view prompt, std::string_view model_id) const override;
	bool PrepareLocalWorkerLaunch(const uam::AppState&, const ProviderProfile&, std::vector<std::string>& argv, std::string&, bool* private_isolation = nullptr,
	    std::vector<std::pair<std::string, std::string>>* environment = nullptr) const override;
	std::vector<std::string> BuildStructuredLaunchArgv(const ProviderProfile& profile, const ChatSession& chat) const override;
	bool PrepareStructuredLaunch(uam::AcpSessionState&, const ProviderProfile&, std::string_view, bool remote,
	    std::vector<std::string>& argv, std::vector<std::pair<std::string, std::string>>& environment, std::string&) const override;

	const char* AcpProtocolKind() const override { return "claude-code-stream-json"; }
	const char* GetAcpDisplayName() const override { return "Claude stream-json"; }
	nlohmann::json OnAcpBuildInitialize(uam::AcpSessionState& session, int request_id) const override;
	bool OnAcpPreDispatch(uam::AppState& app, uam::AcpSessionState& session, const ChatSession& chat,
	    const nlohmann::json* decoded_frame) const noexcept override;
	bool OnAcpHandleMessage(uam::AppState& app, uam::AcpSessionState& session, ChatSession& chat,
	    const nlohmann::json& message, const CefRefPtr<CefBrowser>& browser) const override;
	void OnAcpInitializeResult(uam::AcpSessionState& session, const nlohmann::json& result) const override;
	bool OnAcpHandleResult(uam::AppState&, uam::AcpSessionState&, ChatSession&, const std::string&, const std::string&, const nlohmann::json&) const override;
	nlohmann::json OnAcpBuildSetupRequest(int request_id, const ChatSession& chat,
	    const std::string& cwd, bool can_load, std::string& out_method) const override;
	nlohmann::json OnAcpBuildPrompt(uam::AcpSessionState& session, int request_id,
	    const std::string& prompt, const ChatSession& chat, std::string& out_method) const override;
	nlohmann::json OnAcpBuildCompact(const uam::AcpSessionState& session, int request_id, std::string& out_method) const override;
	bool SupportsAcpCompaction() const override
	{
		return true;
	}
	bool SupportsAcpCompactionInstructions() const override { return true; }
	/// A stdin user message with priority "next" reaches the running turn at its next tool boundary.
	bool SupportsAcpSteering() const override { return true; }
	/// The steer frame carries text only, so a steer with attachments keeps stop-then-send.
	bool SupportsAcpSteeringAttachments() const override { return false; }
	nlohmann::json OnAcpBuildSteer(uam::AcpSessionState& session, int request_id, const std::string& prompt, std::string& out_method) const override;
	bool SupportsSavedImageRetry(const uam::AcpSessionState& session) const override;
	bool SupportsRemoteOwnedImageRetry(const uam::AcpSessionState& session) const override;
	nlohmann::json OnAcpBuildCancel(const uam::AcpSessionState& session, int request_id, std::string& out_method) const override;
	using IProviderRuntime::OnAcpBuildPermissionResponse;
	nlohmann::json OnAcpBuildPermissionResponse(const uam::AcpSessionState& session, const uam::AcpPendingPermissionState& pending, const std::string& option_id, bool cancelled) const override;
	nlohmann::json OnAcpBuildUserInputResponse(const uam::AcpSessionState& session, const std::map<std::string, std::vector<std::string>>& answers) const override;
	ProviderAcpSettingChangeAction AcpModeChangeAction(const uam::AcpSessionState&) const override { return ProviderAcpSettingChangeAction::RestartSession; }
	ProviderAcpSettingChangeAction AcpModelChangeAction() const override { return ProviderAcpSettingChangeAction::RestartSession; }
	bool OnAcpCanSendPromptWithoutSessionId() const override { return true; }
	/// The Bash tool's optional `timeout` input is in milliseconds.
	double AcpToolDeclaredTimeoutSeconds(std::string_view tool_kind, const nlohmann::json& tool_input) const override { return ShellToolMillisecondsAsSeconds(tool_kind, tool_input, "timeout"); }
};

const IProviderRuntime& GetClaudeCliProviderRuntime();
