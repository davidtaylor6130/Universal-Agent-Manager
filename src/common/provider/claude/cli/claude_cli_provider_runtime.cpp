#include "common/provider/claude/cli/claude_cli_provider_runtime.h"
#include "common/provider/claude_preinput_observation.h"
#include "common/config/execution_host_config.h"
#include "common/paths/workspace_root.h"
#include "common/utils/uuid.h"

#include <chrono>
#include <limits>
#include <memory>

#include "computer_use/computer_use_mcp_config.h"
#include "common/config/approval_modes.h"
#include "common/config/provider_chat_defaults.h"
#include "common/security/command_safety.h"
#include "common/provider/codex/codex_options.h"
#include "common/provider/provider_ids.h"
#include "common/state/app_state.h"
#include "common/provider/runtime/provider_runtime_internal.h"
#include "common/provider/provider_setup.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_claude_stream.h"
#include "common/runtime/acp/acp_model_json.h"
#include "common/runtime/acp/acp_permissions.h"
#include "common/provider/claude/cli/claude_acp_message_handlers.h"
#include "common/utils/range_utils.h"
#include "common/utils/base64.h"
#include "common/paths/path_utils.h"
#include "common/platform/async_byte_writer.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/env_utils.h"
#include "common/utils/io_utils.h"
#include "app/attachment_preview_service.h"
#include "app/managed_agent_model_options.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace
{
	constexpr auto kClaudeProviderPermissionModes = std::to_array<std::string_view>({
	    uam::approval_modes::kDefaultApprovalMode,
	    uam::approval_modes::kPlanApprovalMode,
	});


	bool ShouldPassClaudePermissionMode(std::string_view approval_mode)
	{
		return uam::ranges::Contains(kClaudeProviderPermissionModes, approval_mode);
	}

	std::string ClaudeStructuredPermissionMode(const ChatSession& chat)
	{
		if (uam::strings::TrimAsciiView(chat.approval_mode) == uam::approval_modes::kPlanApprovalMode) return uam::approval_modes::kPlanApprovalMode;
		const uam::command_safety::Tier tier = uam::command_safety::ParseTier(chat.command_safety_tier);
		if (tier == uam::command_safety::Tier::AiReview) return uam::approval_modes::kProviderAutoApprovalMode;
		if (tier == uam::command_safety::Tier::AcceptEdits) return uam::approval_modes::kAcceptEditsApprovalMode;
		return uam::approval_modes::kDefaultApprovalMode;
	}

	/// <summary>Claude's --effort flag names five levels. Any other one, such as a level a newer CLI added, is passed only
	/// when that CLI advertised it for this model: an unknown value is ignored there with nothing but a stderr warning.</summary>
	std::string ClaudeEffortToSend(const ChatSession& chat)
	{
		constexpr auto flag_levels = std::to_array<std::string_view>({"low", "medium", "high", "xhigh", "max"});
		const std::string effort = uam::codex::NormalizeReasoningEffort(chat.reasoning_effort);
		return chat.launch_effort_advertised || uam::ranges::Contains(flag_levels, effort) ? effort : std::string{};
	}

	void AppendClaudeModeArgs(std::vector<std::string>& argv, const ChatSession& chat, const AppSettings& settings)
	{
		uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "--model", chat.model_id);
		uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "--effort", ClaudeEffortToSend(chat));

		const std::string approval_mode = uam::approval_modes::EffectiveProviderMode(chat.approval_mode, "off");
		if (ShouldPassClaudePermissionMode(approval_mode))
		{
			uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "--permission-mode", approval_mode);
		}
	}

	/// <summary>Preserves the effective inline settings object; remote file settings cannot be merged on the desktop.</summary>
	void AppendClaudeTerminalSettings(std::vector<std::string>& argv, const ChatSession& chat)
	{
		const bool speed_chosen = chat.service_tier == "fast" || chat.service_tier_explicit;
		const auto ultracode = chat.provider_option_choices.find(uam::provider_chat_defaults::kUltracodeOption);
		if (!speed_chosen && ultracode == chat.provider_option_choices.end()) return;
		nlohmann::json settings = nlohmann::json::object();
		std::optional<std::size_t> last;
		std::size_t count = 0;
		for (std::size_t index = 1; index < argv.size() && argv[index] != "--"; ++index)
		{
			if (argv[index] == "--settings" && index + 1 < argv.size())
			{
				last = index; count = 2; ++index;
			}
			else if (argv[index].starts_with("--settings=")) { last = index; count = 1; }
		}
		if (last)
		{
			const std::string value = count == 2 ? argv[*last + 1] : argv[*last].substr(std::string("--settings=").size());
			settings = nlohmann::json::parse(value, nullptr, false);
			if (!settings.is_object()) return;
		}
		if (speed_chosen) settings["fastMode"] = chat.service_tier == "fast";
		if (ultracode != chat.provider_option_choices.end()) settings["ultracode"] = ultracode->second == "on"; // The level is in --effort.
		if (last)
		{
			if (count == 2) argv[*last + 1] = settings.dump();
			else argv[*last] = "--settings=" + settings.dump();
		}
		else
		{
			const auto positional = std::find(argv.begin() + std::min(std::size_t{1}, argv.size()), argv.end(), "--");
			argv.insert(positional, {"--settings", settings.dump()});
		}
	}
} // namespace

const ProviderCliPolicy* ClaudeCliProviderRuntime::CliVersionPolicy() const
{
	static constexpr ProviderCliPolicy policy
	{
		.provider_id = uam::provider_ids::kClaudeCli,
		.npm_package = "@anthropic-ai/claude-code",
		.fallback_title = "Claude Code",
		.executable_name = "claude",
		.version_probe_command = "claude --version",
		.homebrew_package = "claude-code",
		.self_update_command = "claude update",
		.homebrew_cask = true,
		.preferred_version = "latest",
		.provider_managed = true,
	};
	return &policy;
}

const char* ClaudeCliProviderRuntime::RuntimeId() const
{
	return uam::provider_ids::kClaudeCli;
}


/// Claude reads the staged conversation as an appended system prompt file.
bool ClaudeCliProviderRuntime::StageCliHandoffContext(const ProviderCliHandoffStaging& staging, std::vector<std::string>& argv, std::string&) const
{
	// Ahead of any positional "--" that extra launch flags may carry.
	uam::provider_setup::InsertLaunchOptions(argv, {"--append-system-prompt-file", staging.context_path});
	return true;
}

namespace
{
	/// <summary>True only when a session saved by an earlier CLI View launch is known to have no Claude transcript.</summary>
	/// Claude writes none until the first message, and then refuses to resume it. A remote or unreadable folder, or one
	/// other than the session was started in, proves nothing, and a chat with replies did have a session. All keep resuming.
	bool SavedSessionWasNeverCreated(const ChatSession& chat)
	{
		if (chat.remote_claude_session_unstarted || !uam::uuid::IsCanonicalUuid(chat.native_session_id) ||
		    !uam::paths::IsControllerLocalWorkspace(chat)) return false;
		if (chat.messages_loaded ? std::ranges::any_of(chat.messages, [](const Message& message) { return message.role == MessageRole::Assistant; }) : chat.persisted_message_count != 0) return false;
		if (chat.claude_named_session.empty() || chat.claude_named_session != ClaudeNamedSessionKey(chat.native_session_id)) return false;
		const std::filesystem::path projects = *LocalClaudeFolder() / "projects";
		std::error_code error;
		for (std::filesystem::directory_iterator project(projects, error), end; !error && project != end; project.increment(error))
		{
			std::error_code entry_error;
			const std::filesystem::file_status status = std::filesystem::status(project->path() / (chat.native_session_id + ".jsonl"), entry_error);
			if (status.type() != std::filesystem::file_type::not_found) return false;
		}
		if (!error) return true;
		// Claude makes this folder with its first transcript, so its absence counts only inside an existing Claude folder.
		std::error_code parent_error;
		return error == std::errc::no_such_file_or_directory && std::filesystem::is_directory(projects.parent_path(), parent_error);
	}
}

std::vector<std::string> ClaudeCliProviderRuntime::BuildInteractiveArgv(const ProviderProfile& profile, const ChatSession& chat, const AppSettings& settings) const
{
	if (!profile.supports_interactive)
	{
		return {};
	}

	const AppSettings provider_settings = uam::provider_runtime_internal::MergeProviderSettings(profile, settings);
	std::vector<std::string> argv = uam::provider_runtime_internal::SplitInteractiveCommandOrDefault(profile, "claude");
	if (SavedSessionWasNeverCreated(chat)) uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "--session-id", chat.native_session_id);
	else uam::provider_runtime_internal::AppendResumeArgs(argv, profile, chat.native_session_id);

	AppendClaudeModeArgs(argv, chat, provider_settings);
	uam::provider_runtime_internal::AppendArgs(argv, uam::provider_runtime_internal::BuildProviderFlagsArgv(provider_settings, uam::provider_runtime_internal::LaunchHasReadCeiling(chat)));
	AppendClaudeTerminalSettings(argv, chat);
	return argv;
}

bool ClaudeCliProviderRuntime::StageInteractiveAgentInstructions(const ExecutionHost&, std::string_view instructions, std::vector<std::string>&, std::string& staged_context, std::string& error) const
{
	// Written ahead of any handoff text in the file passed to --append-system-prompt-file.
	staged_context.assign(instructions);
	error.clear();
	return true;
}

CustomAgentNativeLimits ClaudeCliProviderRuntime::CustomAgentNativeLimitsFor(const CustomAgentNativeLimitRoute&) const
{
	// Deny rules outrank allow rules in Claude, so native skills cannot be narrowed to the agent's allowlist;
	// remove the model's skill and slash-command tools instead. Approved skills reach it only through UAM's skill tools
	// or Central Setup's skill index, so with both off the agent has no skills at all, which is narrower, not wider.
	// Its subagent tool (Agent, formerly Task) goes too: delegation happens through UAM, which checks the delegates list.
	// So do Workflow, which starts subagents from a script, the agent-to-agent messaging tools, and RemoteTrigger, which
	// starts cloud agents. Claude Code 2.1.334 offered none of them with these arguments, even when --allowedTools named
	// them. The same arguments hold on every route, including SSH, Central Setup and CLI View.
	return {.supported = true, .launch_arguments = {"--disallowedTools", "Skill", "SlashCommand", "Agent", "Task", "Workflow",
	    "SendMessage", "ListAgents", "RemoteTrigger"}};
}

MessageRole ClaudeCliProviderRuntime::RoleFromNativeType(const ProviderProfile& profile, std::string_view native_type) const
{
	return uam::provider_runtime_internal::RoleFromNativeType(profile, native_type);
}

std::vector<ChatSession> ClaudeCliProviderRuntime::LoadHistory(const ProviderProfile&, const std::filesystem::path& data_root, const std::filesystem::path&, const ProviderRuntimeHistoryLoadOptions&) const
{
	return uam::provider_runtime_internal::LoadLocalChats(data_root);
}

bool ClaudeCliProviderRuntime::SaveHistory(const ProviderProfile&, const std::filesystem::path& data_root, const ChatSession& chat) const
{
	return uam::provider_runtime_internal::SaveLocalChat(data_root, chat);
}


std::vector<std::string> ClaudeCliProviderRuntime::BuildWorkerArgv(const ProviderProfile& profile, const AppSettings& settings, std::string_view prompt, std::string_view model_id) const
{
	std::vector<std::string> argv = {"claude", "-p"};
	const std::vector<std::string> flags = uam::provider_runtime_internal::ProviderWorkerFlags(profile, settings);
	uam::provider_runtime_internal::AppendArgs(argv, flags);
	
	// Add stateless args for worker mode
	argv.push_back("--no-session-persistence");
	argv.push_back("--tools");
	argv.push_back("");
	// No MCP servers, skills or hooks. User settings stay loaded so auth, proxy, Bedrock/Vertex and apiKeyHelper
	// keep working; a local launch replaces them with only those keys and their env (PrepareLocalWorkerLaunch).
	uam::provider_runtime_internal::AppendArgs(argv, {"--setting-sources", "user", "--settings", R"({"disableAllHooks":true})", "--strict-mcp-config", "--disable-slash-commands"});

	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "--model", model_id);

	argv.push_back("--");
	argv.push_back(std::string(prompt));
	return argv;
}

namespace
{
	/// <summary>The parts of the user's Claude settings.json a launch that loads no settings files may carry:
	/// auth/routing keys for --settings and `env` for the process environment, so secrets stay off the command
	/// line. Never allow rules, hooks, plugins, status lines or MCP.</summary>
	struct ClaudeUserLaunchSettings
	{
		nlohmann::json settings = nlohmann::json::object();
		std::vector<std::pair<std::string, std::string>> environment;
	};

	ClaudeUserLaunchSettings ReadClaudeUserLaunchSettings(bool keep_restrictive_permissions)
	{
		static constexpr std::array<std::string_view, 5> kAuthKeys = {"apiKeyHelper", "awsAuthRefresh", "awsCredentialExport", "forceLoginMethod", "forceLoginOrgUUID"};
		ClaudeUserLaunchSettings out;
		const std::filesystem::path root = uam::env::GetTrimmedPath("CLAUDE_CONFIG_DIR").value_or(uam::env::GetUserHomePath().value_or(std::filesystem::path{}) / ".claude");
		std::string text;
		// ponytail: missing, oversized or malformed user settings just mean no auth keys to carry.
		if (!uam::io::TryReadTextFile(root / "settings.json", text, 1024 * 1024)) return out;
		const nlohmann::json user = nlohmann::json::parse(text, nullptr, false);
		if (!user.is_object()) return out;
		for (const std::string_view key : kAuthKeys)
			if (const auto found = user.find(std::string(key)); found != user.end()) out.settings[std::string(key)] = *found;
		if (const auto permissions = user.find("permissions"); keep_restrictive_permissions && permissions != user.end() && permissions->is_object())
			for (const char* key : {"deny", "ask"})
				if (const auto rules = permissions->find(key); rules != permissions->end() && rules->is_array()) out.settings["permissions"][key] = *rules;
		if (const auto env = user.find("env"); env != user.end() && env->is_object())
			for (const auto& [name, value] : env->items())
				if (value.is_string()) out.environment.emplace_back(name, value.get<std::string>());
		return out;
	}
}

bool ClaudeCliProviderRuntime::PrepareLocalWorkerLaunch(const uam::AppState&, const ProviderProfile&, std::vector<std::string>& argv, std::string&, bool* private_isolation,
    std::vector<std::pair<std::string, std::string>>* environment) const
{
	if (private_isolation) *private_isolation = false;
	const auto sources = std::ranges::find(argv, "--setting-sources");
	const auto settings = std::ranges::find(argv, "--settings");
	if (sources == argv.end() || std::next(sources) == argv.end() || settings == argv.end() || std::next(settings) == argv.end()) return true;
	ClaudeUserLaunchSettings user = ReadClaudeUserLaunchSettings(false);
	user.settings["disableAllHooks"] = true;
	*std::next(sources) = ""; // no user/project settings files, so no global CLAUDE.md or plugins
	*std::next(settings) = user.settings.dump();
	if (environment != nullptr) environment->insert(environment->end(), user.environment.begin(), user.environment.end());
	return true;
}

std::vector<std::string> ClaudeCliProviderRuntime::BuildStructuredLaunchArgv(const ProviderProfile&, const ChatSession& chat) const
{
	std::vector<std::string> argv = {"claude", "-p", "--output-format", "stream-json", "--input-format", "stream-json", "--verbose", "--permission-prompt-tool", "stdio"};
	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "--permission-mode", ClaudeStructuredPermissionMode(chat));
	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "--model", chat.model_id);
	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "--effort", ClaudeEffortToSend(chat));
	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, SavedSessionWasNeverCreated(chat) ? "--session-id" : "--resume", chat.native_session_id);
	uam::computer_use::AppendClaudeMcpLaunchArguments(argv, chat);
	// User, project and local settings (allow rules, hooks, plugins) and unlisted MCP servers can pre-approve
	// tools without asking UAM; a read ceiling loads none of them. Local auth keys and restrictive deny/ask
	// rules return in PrepareStructuredLaunch.
	if (uam::provider_runtime_internal::LaunchHasReadCeiling(chat))
		uam::provider_runtime_internal::AppendLiteralArgs(argv, {"--setting-sources", "", "--strict-mcp-config"});
	return argv;
}

bool ClaudeCliProviderRuntime::PrepareStructuredLaunch(uam::AcpSessionState&, const ProviderProfile&, std::string_view, bool remote,
    std::vector<std::string>& argv, std::vector<std::pair<std::string, std::string>>& environment, std::string&) const
{
	const auto sources = std::ranges::find(argv, "--setting-sources");
	// ponytail: SSH cannot read the remote settings first, so a remote read ceiling keeps only standard sign-in.
	if (remote || sources == argv.end() || std::next(sources) == argv.end() || !std::next(sources)->empty()) return true;
	const ClaudeUserLaunchSettings user = ReadClaudeUserLaunchSettings(true);
	if (!user.settings.empty()) argv.insert(std::next(sources, 2), {"--settings", user.settings.dump()});
	environment.insert(environment.end(), user.environment.begin(), user.environment.end());
	return true;
}

nlohmann::json ClaudeCliProviderRuntime::OnAcpBuildInitialize(uam::AcpSessionState& session, int request_id) const
{
	session.initialized = false;
	session.claude_settings_request_id = 0;
	session.claude_reported_effort = nullptr;
	session.claude_manual_compaction_supported = false;
	session.claude_manual_compaction_boundary_seen = false;
	session.load_session_supported = true;
	session.available_modes = {
	    uam::AcpModeState{uam::approval_modes::kDefaultApprovalMode, "Default", "Use Claude's provider-managed permissions."},
	    uam::AcpModeState{uam::approval_modes::kPlanApprovalMode, "Plan", "Let Claude research and propose changes without editing files."},
	};
	if (session.current_mode_id.empty())
	{
		session.current_mode_id = uam::approval_modes::kDefaultApprovalMode;
	}
	return uam::acp_claude_stream::ControlRequest(request_id, {{"subtype", "initialize"}});
}

bool ClaudeCliProviderRuntime::OnAcpPreDispatch(uam::AppState& app, uam::AcpSessionState& session, const ChatSession& chat,
    const nlohmann::json* decoded_frame) const noexcept
{
	return uam::claude_preinput::BeforeSharedDispatch(app, session, chat, decoded_frame);
}

bool ClaudeCliProviderRuntime::OnAcpHandleMessage(uam::AppState& app, uam::AcpSessionState& session, ChatSession& chat,
    const nlohmann::json& message, const CefRefPtr<CefBrowser>& browser) const
{
	using namespace uam::acp_detail;
	try
	{
		HandleClaudeMessage(app, session, chat, message, browser);
		MarkAcpRuntimeActivity(session);
	}
	catch (const std::exception& ex)
	{
		const std::string error_message = std::string("Claude stream-json message handling failed: ") + ex.what();
		AppendAcpDiagnostic(session, "parse", "claude_message_parse_error", "", "", false, 0,
		                    error_message, CapDiagnosticString(message.dump(), kMaxAcpDiagnosticDetailBytes));
		InvalidateAcpTransport(app, session, chat, "Claude sent a message UAM could not read.");
	}
	return true;
}

void ClaudeCliProviderRuntime::OnAcpInitializeResult(uam::AcpSessionState& session, const nlohmann::json& result) const
{
	session.available_models.clear();
	for (const nlohmann::json& model : uam::acp_detail::JsonArrayValue(result, "models"))
	{
		if (!model.is_object())
			continue;
		const std::string id = uam::nlohmann_json::TrimmedStringValue(model, {"value"});
		if (id.empty())
			continue;
		uam::AcpModelState parsed{id, uam::acp_detail::JsonDiagnosticStringValueOr(model, "displayName", id), uam::acp_detail::JsonDiagnosticStringValue(model, "description")};
		parsed.context_window_tokens = uam::acp_models::ModelTokenLimit(model, {"contextWindowTokens", "contextWindow"});
		parsed.max_output_tokens = uam::acp_models::ModelTokenLimit(model, {"maxOutputTokens"});
		if (uam::acp_detail::JsonBooleanValueOr(model, "supportsFastMode", false)) parsed.additional_speed_tiers = {"fast"};
		if (!model.contains("supportsEffort") || uam::acp_detail::JsonBooleanValueOr(model, "supportsEffort", false))
		{
			parsed.supported_reasoning_efforts = uam::acp_models::UniqueStringArrayValue(model, "supportedEffortLevels", uam::codex::NormalizeReasoningEffort);
		}
		session.available_models.push_back(std::move(parsed));
	}
	session.claude_manual_compaction_supported = false;
	for (const auto& command : uam::acp_detail::JsonArrayValue(result, "commands"))
		if (command.is_object() && uam::acp_detail::JsonDiagnosticStringValue(command, "name") == "compact" &&
		    (!command.contains("builtin") || uam::acp_detail::JsonBooleanValueOr(command, "builtin", false)))
			session.claude_manual_compaction_supported = true;
	session.agent_name = "claude";
	session.agent_title = "Claude Code";
}

AcpRequestPreflight ClaudeCliProviderRuntime::OnAcpPrepareSetup(uam::AppState& app, uam::AcpSessionState& session, const ChatSession& chat,
    const std::string&, std::string&) const
{
	const auto ultracode = chat.provider_option_choices.find(uam::provider_chat_defaults::kUltracodeOption);
	if (ultracode == chat.provider_option_choices.end() || session.model_discovery_only || session.goal_internal_session || session.goal_review_turn ||
	    uam::UltracodeNeedsNewerCli(app, chat)) return AcpRequestPreflight::Ready;
	const uam::AcpModelState* model = uam::acp_detail::ClaudeModelState(session, uam::strings::NonEmptyOrFallback(session.goal_turn_model_id, chat.model_id));
	// Kept for a model that can use it.
	if (model != nullptr && !uam::ranges::Contains(model->supported_reasoning_efforts, "xhigh")) return AcpRequestPreflight::Ready;
	nlohmann::json settings = {{"ultracode", ultracode->second == "on"}};
	// A changed level sent on its own would switch Ultracode off, so the two always travel together.
	if (const std::string effort = ClaudeEffortToSend(chat); !effort.empty()) settings["effortLevel"] = effort;
	uam::acp_detail::SendClaudeSettingsRequest(session, uam::ClaudeSettingsStep::SetUltracode, {{"subtype", "apply_flag_settings"}, {"settings", std::move(settings)}});
	return AcpRequestPreflight::Ready;
}

bool ClaudeCliProviderRuntime::OnAcpPollNativeModelOptions(uam::AppState& app, uam::AcpSessionState& session, ChatSession& chat) const
{
	return uam::acp_detail::SaveTypedClaudeEffort(app, session, chat);
}

nlohmann::json ClaudeCliProviderRuntime::OnAcpBuildSetupRequest(int request_id, const ChatSession& chat,
    const std::string& cwd, bool can_load, std::string& out_method) const
{
	(void)cwd;
	(void)can_load;
	out_method.clear();
	if (chat.service_tier == "fast" || chat.service_tier_explicit)
	{
		out_method = "claude/apply_flag_settings";
		return uam::acp_claude_stream::ControlRequest(request_id,
		    {{"subtype", "apply_flag_settings"}, {"settings", {{"fastMode", chat.service_tier == "fast"}}}});
	}
	return nullptr;
}

bool ClaudeCliProviderRuntime::OnAcpHandleResult(uam::AppState& app, uam::AcpSessionState& session, ChatSession& chat,
	const std::string& method, const std::string& request_id, const nlohmann::json&) const
{
	if (method != "claude/apply_flag_settings") return false;
	if (request_id != std::to_string(session.session_setup_request_id)) return true;
	session.session_setup_request_id = 0;
	if (chat.service_tier == "fast")
	{
		const uam::AcpModelState* model = uam::acp_detail::ClaudeModelState(session, chat.model_id);
		if (model == nullptr || !uam::ranges::Contains(model->additional_speed_tiers, std::string("fast")))
		{
			session.initialized = false;
			session.session_ready = false;
			session.last_error = "The selected Claude model does not support fast mode; choose Default speed or another model.";
			session.lifecycle_state = uam::acp_detail::kAcpLifecycleError;
			return true;
		}
	}
	session.session_id = chat.native_session_id;
	session.session_ready = true;
	session.current_mode_id = uam::approval_modes::EffectiveProviderMode(chat.approval_mode, chat.command_safety_tier);
	session.lifecycle_state = session.processing ? uam::acp_detail::kAcpLifecycleProcessing : uam::acp_detail::kAcpLifecycleReady;
	(void)uam::acp_detail::ResumeQueuedUserPromptsAfterSessionSetup(app, session, chat);
	return true;
}

bool ClaudeCliProviderRuntime::ReportsMissingConversation(std::string_view error_text) const
{
	return error_text.find("No conversation found with session ID") != std::string_view::npos;
}

bool ClaudeCliProviderRuntime::SupportsSavedImageRetry(const uam::AcpSessionState& session) const
{
	return session.protocol_kind == "claude-code-stream-json";
}

bool ClaudeCliProviderRuntime::SupportsRemoteOwnedImageRetry(const uam::AcpSessionState& session) const
{
	return SupportsSavedImageRetry(session);
}

nlohmann::json ClaudeCliProviderRuntime::OnAcpBuildPrompt(uam::AcpSessionState& session, int request_id, const std::string& prompt, const ChatSession& chat, std::string& out_method) const
{
	(void)request_id;
	out_method.clear();
	// Remote paths belong to the runner; never open them on the desktop.
	const int first = session.turn_first_user_message_index >= 0 ? session.turn_first_user_message_index : session.turn_user_message_index;
	const std::vector<MessageAttachment> images = chat.execution_host_id == "local"
	    ? uam::claude_input::TurnImages(chat, first, session.turn_user_message_index) : std::vector<MessageAttachment>{};
	return uam::claude_input::Build(prompt, uam::paths::PathFromUtf8(chat.workspace_directory), images, session.last_error, false);
}

nlohmann::json ClaudeCliProviderRuntime::OnAcpBuildSteer(uam::AcpSessionState& session, int, const std::string& prompt, std::string& out_method) const
{
	out_method.clear();
	nlohmann::json message = uam::claude_input::Build(prompt, {}, {}, session.last_error, false);
	if (!message.is_object())
		return nullptr;
	// No response arrives for a stdin message; the running turn's result settles it.
	message["priority"] = "next";
	out_method = "claude/steer";
	return message;
}

nlohmann::json ClaudeCliProviderRuntime::OnAcpBuildCancel(const uam::AcpSessionState&, int request_id, std::string& out_method) const
{
	out_method = "claude/interrupt";
	return uam::acp_claude_stream::ControlRequest(request_id, {{"subtype", "interrupt"}});
}

nlohmann::json ClaudeCliProviderRuntime::OnAcpBuildCompact(const uam::AcpSessionState& session, int, std::string& out_method) const
{
	out_method.clear();
	if (!session.claude_manual_compaction_supported || session.session_id.empty()) return nullptr;
	out_method = "claude/compact";
	return {{"type", "user"}, {"session_id", session.session_id}, {"parent_tool_use_id", nullptr},
	    {"message", {{"role", "user"}, {"content", session.manual_compaction_instructions.empty() ? std::string("/compact") : "/compact " + session.manual_compaction_instructions}}}};
}

nlohmann::json ClaudeCliProviderRuntime::OnAcpBuildPermissionResponse(const uam::AcpSessionState& session, const uam::AcpPendingPermissionState& pending, const std::string& option_id, bool cancelled) const
{
	(void)session;
	const bool deny = cancelled || option_id != "allow";
	nlohmann::json input = nlohmann::json::parse(pending.provider_input_json, nullptr, false);
	nlohmann::json result = {{"behavior", "deny"}, {"message", "Permission denied by the user."}};
	if (!deny && input.is_object())
		result = {{"behavior", "allow"}, {"updatedInput", std::move(input)}};
	return uam::acp_claude_stream::ControlResponse(uam::acp_detail::StableStringToJsonRpcId(pending.request_id_json), std::move(result));
}

nlohmann::json ClaudeCliProviderRuntime::OnAcpBuildUserInputResponse(const uam::AcpSessionState& session, const std::map<std::string, std::vector<std::string>>& answers) const
{
	nlohmann::json input = nlohmann::json::parse(session.pending_user_input.provider_input_json, nullptr, false);
	nlohmann::json result = {{"behavior", "deny"}, {"message", "Question cancelled by the user."}};
	if (!answers.empty() && input.is_object())
	{
		nlohmann::json mapped = nlohmann::json::object();
		for (const uam::AcpUserInputQuestionState& question : session.pending_user_input.questions)
		{
			const auto found = answers.find(question.id);
			if (found != answers.end())
				mapped[question.question] = uam::strings::Join(found->second, ", ");
		}
		input["answers"] = std::move(mapped);
		result = {{"behavior", "allow"}, {"updatedInput", std::move(input)}};
	}
	return uam::acp_claude_stream::ControlResponse(uam::acp_detail::StableStringToJsonRpcId(session.pending_user_input.request_id_json), std::move(result));
}

const IProviderRuntime& GetClaudeCliProviderRuntime()
{
	static const ClaudeCliProviderRuntime runtime;
	return runtime;
}


namespace uam::claude_preinput
{
	class Observation
	{
	  public:
		Observation(const AppState& app, AcpSessionState& runtime, const ChatSession& chat, std::shared_ptr<const InjectedTransportForTests> transport = {})
		    : injected(std::move(transport)), owner(&runtime), root(app.data_root), incarnation(chat.metadata_incarnation), epoch(runtime.permission_review_incarnation),
		      writer(runtime.stdin_writer), chat_id(chat.id), birth(chat.created_at), native(chat.native_session_id), model(chat.model_id),
		      mode(ClaudeStructuredPermissionMode(chat)), workspace(chat.workspace_directory), process(injected ? injected->process() : acp_detail::AcpProcessHandleLabel(runtime)), token(runtime.remote_output_delivery_token),
		      runner_protocol(runtime.remote_runner_protocol_version), deadline(std::chrono::steady_clock::now() + std::chrono::seconds(25))
		{
			if (injected) injected_writer = injected->writer();
			if (const auto* selected = execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id)) host = *selected;
			else { Refuse(runtime); return; }
			initial = outstanding = runtime.initialize_request_id; method = "initialize";
			if (!Matches(app, runtime, chat) || initial <= 0 || runtime.pending_request_methods.size() != 1 ||
			    !runtime.pending_request_methods.contains(initial) || runtime.pending_request_methods.at(initial) != method ||
			    runtime.next_request_id <= initial || runtime.next_request_id > std::numeric_limits<int>::max() - 2) Refuse(runtime);
		}

		bool OriginalTransport(const AcpSessionState& runtime) const noexcept
		{
			try
			{
				return owner == &runtime && !epoch.expired() && epoch.lock() == runtime.permission_review_incarnation &&
				       (injected ? (!injected_writer.expired() && injected_writer.lock() == injected->writer()) : (!writer.expired() && writer.lock() == runtime.stdin_writer)) &&
				       process != "0" && !process.empty() && process == (injected ? injected->process() : acp_detail::AcpProcessHandleLabel(runtime)) &&
				       runtime.process_execution_host_id == host.id && token == runtime.remote_output_delivery_token && runner_protocol == runtime.remote_runner_protocol_version;
			}
			catch (...) { return false; }
		}

		bool CurrentTransport(const AcpSessionState& runtime) const
		{
			return runtime.provider_id == "claude-cli" && runtime.protocol_kind == "claude-code-stream-json" &&
			       runtime.running && runtime.transport_ownership_error.empty() && runtime.lifecycle_state != acp_detail::kAcpLifecycleError && !runtime.process_exit_observed && !runtime.remote_source_exit_reported && !runtime.cancel_requested &&
			       !runtime.local_stop_pending && !runtime.remote_stop_pending && !runtime.remote_stop_unconfirmed && OriginalTransport(runtime);
		}

		bool OwnedBy(const AcpSessionState& runtime) const
		{
			return owner == &runtime;
		}
		bool Injected() const { return static_cast<bool>(injected); }

		bool Current(const AppState& app, const AcpSessionState& runtime, const ChatSession& chat) const
		{
			return runtime.native_pre_dispatch_runtime == &GetClaudeCliProviderRuntime() && Matches(app, runtime, chat);
		}

		bool Matches(const AppState& app, const AcpSessionState& runtime, const ChatSession& chat) const
		{
			const auto* selected = execution_hosts::Find(app.settings.execution_hosts, chat.execution_host_id);
			const bool remote = host.id != execution_hosts::kLocalHostId;
			const bool startup = state != State::HandedOff;
			return state != State::Refused && state != State::InputAttempted && std::chrono::steady_clock::now() < deadline && CurrentTransport(runtime) &&
			       !root.empty() && root == app.data_root && !incarnation.expired() && incarnation.lock() == chat.metadata_incarnation && chat_id == chat.id && birth == chat.created_at &&
			       Bounded(chat_id, 128) && Bounded(birth, 64) && workspace == chat.workspace_directory && chat.provider_id == "claude-cli" && selected && execution_hosts::SameConnection(host, *selected) && host.id == chat.execution_host_id &&
			       uuid::IsCanonicalUuid(native) && native == chat.native_session_id && runtime.session_id == native &&
			       Bounded(model, 160) && model != "default" && model == chat.model_id && mode == ClaudeStructuredPermissionMode(chat) &&
			       chat.reasoning_effort.empty() && !chat.service_tier_explicit && (chat.service_tier.empty() || chat.service_tier == "default") &&
			       runtime.session_setup_request_id == 0 &&
			       (startup ? (!runtime.initialized && !runtime.session_ready && !runtime.processing && runtime.prompt_request_id == 0 && runtime.queued_prompt.empty() && !runtime.pending_prompt_delivery && runtime.queued_user_prompts.empty() && chat.acp_queued_prompts.empty()) :
			           (runtime.initialized && runtime.session_ready && runtime.current_model_id == model && runtime.current_mode_id == mode)) &&
			       !runtime.pending_local_launch && !runtime.pending_agent_input && !runtime.goal_internal_session && !runtime.model_discovery_only &&
			       (!remote || (chat.remote_process_exists && !token.empty() && token.size() <= 256 && token == chat.remote_process_control_token &&
			                    runner_protocol >= 3 && runner_protocol == host.runner_protocol_version && chat.remote_structured_protocol == runtime.protocol_kind));
		}

		void Refuse(AcpSessionState& runtime)
		{
			if (!OwnedBy(runtime) || state == State::Refused) return;
			state = State::Refused; tuple.reset();
			if (!OriginalTransport(runtime)) return; // Retire only the original generation, once. Never revive cleanup from restored metadata.
			const auto found = runtime.pending_request_methods.find(outstanding);
			if (outstanding > 0 && found != runtime.pending_request_methods.end() && found->second == method) runtime.pending_request_methods.erase(found);
			if (runtime.initialize_request_id == initial) runtime.initialize_request_id = 0;
			// Keep this observation installed, even after failure. No ordinary-handler
			// fallback, native ID/model projection, save, user input or auto-restage.
		}

		void Consume(const AppState& app, AcpSessionState& runtime, const ChatSession& chat, const nlohmann::json& message)
		{
			try
			{
				if (!Current(app, runtime, chat) || !message.is_object() || state == State::Observed ||
				    !Equals(message, "type", "control_response") || !RootScope(message)) { Refuse(runtime); return; }
				const auto response = message.find("response");
				if (response == message.end() || !response->is_object() || !Equals(*response, "subtype", "success") ||
				    !Equals(*response, "request_id", std::to_string(outstanding)) || runtime.pending_request_methods.size() != 1 ||
				    !runtime.pending_request_methods.contains(outstanding) || runtime.pending_request_methods.at(outstanding) != method)
				{ Refuse(runtime); return; }
				const auto payload = response->find("response");
				if (payload == response->end() || !payload->is_object()) { Refuse(runtime); return; }
				if (state == State::Initialize)
				{
					if (!Equals(*payload, "claude_code_version", "2.1.302") || !Equals(*payload, "current_permission_mode", mode) ||
					    !EmptyArray(*response, "pending_permission_requests") || !EmptyArray(*response, "pending_user_dialog_requests"))
					{ Refuse(runtime); return; }
					native_mode = payload->at("current_permission_mode").get<std::string>(); native_version = payload->at("claude_code_version").get<std::string>();
					Retire(runtime); runtime.initialize_request_id = 0;
					Send(runtime, State::Status, "claude/preinput_get_status", "get_status");
					return;
				}
				if (state == State::Status)
				{
					const auto sections = payload->find("sections");
					if (sections == payload->end() || !sections->is_array() || sections->empty() || sections->size() > 8) { Refuse(runtime); return; }
					std::string observed; std::size_t count = 0;
					for (const auto& section : *sections)
					{
						if (!section.is_object()) { Refuse(runtime); return; }
						if (!Equals(section, "title", "Session")) continue;
						const auto rows = section.find("rows");
						if (rows == section.end() || !rows->is_array() || rows->size() > 32) { Refuse(runtime); return; }
						for (const auto& row : *rows)
						{
							if (!row.is_object()) { Refuse(runtime); return; }
							if (!Equals(row, "label", "Session ID")) continue;
							if (++count != 1 || !Equals(row, "value", native)) { Refuse(runtime); return; }
							observed = row.at("value").get<std::string>();
						}
					}
					if (count != 1) { Refuse(runtime); return; }
					native_id = std::move(observed); Retire(runtime);
					Send(runtime, State::Settings, "claude/preinput_get_settings", "get_settings");
					return;
				}
				if (state == State::Settings)
				{
					const auto applied = payload->find("applied");
					if (applied == payload->end() || !applied->is_object() || !Equals(*applied, "model", model)) { Refuse(runtime); return; }
					const std::string native_model = applied->at("model").get<std::string>();
					Retire(runtime); tuple = NativeTuple(native_id, native_model, native_mode, native_version); state = State::Observed;
					return;
				}
				Refuse(runtime);
			}
			catch (...) { Refuse(runtime); } // Never log account/settings payloads or decoder exception text.
		}

		State state = State::Initialize;
		std::optional<NativeTuple> tuple;

	  private:
		static bool Bounded(const std::string& value, std::size_t limit)
		{
			return !value.empty() && value.size() <= limit && strings::TrimAsciiView(value) == value &&
			       std::ranges::none_of(value, [](unsigned char c) { return c < 32 || c == 127; });
		}
		static bool Equals(const nlohmann::json& object, const char* key, const std::string& expected)
		{
			const auto field = object.find(key);
			return field != object.end() && field->is_string() && field->get_ref<const std::string&>() == expected;
		}
		static bool EmptyArray(const nlohmann::json& object, const char* key)
		{
			const auto field = object.find(key); return field != object.end() && field->is_array() && field->empty();
		}
		bool RootScope(const nlohmann::json& message) const
		{
			const auto parent = message.find("parent_tool_use_id");
			if (parent != message.end() && !parent->is_null() && (!parent->is_string() || !parent->get_ref<const std::string&>().empty())) return false;
			const auto scope = message.find("session_id");
			return scope == message.end() || (scope->is_string() && scope->get_ref<const std::string&>() == native);
		}
		void Retire(AcpSessionState& runtime)
		{
			runtime.pending_request_methods.erase(outstanding); outstanding = 0; method.clear();
		}
		void Send(AcpSessionState& runtime, State next, const char* registered_method, const char* subtype)
		{
			if (runtime.next_request_id <= 0 || runtime.next_request_id == std::numeric_limits<int>::max()) { Refuse(runtime); return; }
			outstanding = runtime.next_request_id++; method = registered_method; state = next;
			runtime.pending_request_methods.emplace(outstanding, method);
			const auto request = acp_claude_stream::ControlRequest(outstanding, {{"subtype", subtype}});
			if (!(injected ? injected->write_control(request) : acp_detail::WriteAcpMessage(runtime, request))) Refuse(runtime);
		}
		const std::shared_ptr<const InjectedTransportForTests> injected;
		std::weak_ptr<const void> injected_writer;
		const AcpSessionState* const owner;
		const std::filesystem::path root;
		const std::weak_ptr<const std::uint8_t> incarnation;
		const std::weak_ptr<const char> epoch;
		const std::weak_ptr<platform::AsyncByteWriter> writer;
		const std::string chat_id, birth, native, model, mode, workspace, process, token;
		const int runner_protocol;
		ExecutionHost host;
		const std::chrono::steady_clock::time_point deadline;
		int initial = 0, outstanding = 0;
		std::string method, native_id, native_mode, native_version;
	};

	bool Arm(const AppState& app, AcpSessionState& session, const ChatSession& chat)
	{
		if (session.claude_preinput_observation || session.native_pre_dispatch_runtime) return false;
		session.claude_preinput_observation = std::make_shared<Observation>(app, session, chat);
		// Static adapter lifetime, bound at this actual process observation. Subsequent
		// metadata drift must not choose a different adapter before the guard sees it.
		session.native_pre_dispatch_runtime = &GetClaudeCliProviderRuntime();
		return session.claude_preinput_observation->state == State::Initialize;
	}
	bool ArmWithInjectedTransportForTests(const AppState& app, AcpSessionState& session, const ChatSession& chat,
	    std::shared_ptr<const InjectedTransportForTests> transport)
	{
		if (!transport || !transport->process || !transport->writer || !transport->write_control ||
		    session.claude_preinput_observation || session.native_pre_dispatch_runtime || session.next_request_id <= 0 ||
		    session.next_request_id > std::numeric_limits<int>::max() - 3) return false;
		const int id = session.next_request_id++;
		const auto request = ProviderRuntimeRegistry::ResolveById(session.provider_id).OnAcpBuildInitialize(session, id);
		session.pending_request_methods[id] = "initialize";
		session.initialize_request_id = id;
		if (!transport->write_control(request)) return false;
		session.claude_preinput_observation = std::make_shared<Observation>(app, session, chat, std::move(transport));
		session.native_pre_dispatch_runtime = &GetClaudeCliProviderRuntime();
		return session.claude_preinput_observation->state == State::Initialize;
	}
	State CurrentState(const AppState& app, AcpSessionState& session, const ChatSession& chat)
	{
		const auto& observation = session.claude_preinput_observation;
		if (!observation) return State::Absent;
		if (!observation->OwnedBy(session)) return State::Refused;
		if (observation->state == State::InputAttempted) return observation->OwnedBy(session) ? State::InputAttempted : State::Refused;
		if (!observation->Current(app, session, chat)) observation->Refuse(session);
		return observation->state;
	}
	std::optional<NativeTuple> CurrentTuple(const AppState& app, AcpSessionState& session, const ChatSession& chat)
	{
		if (CurrentState(app, session, chat) != State::Observed) return std::nullopt;
		return session.claude_preinput_observation->tuple;
	}
	std::shared_ptr<const NativeWitness> CurrentWitness(const AppState& app, AcpSessionState& session, const ChatSession& chat)
	{
		if (!session.claude_preinput_observation || !session.claude_preinput_observation->OwnedBy(session))
		{
			return {};
		}
		if (CurrentState(app, session, chat) != State::Observed)
		{
			return {};
		}
		const auto& observation = session.claude_preinput_observation;
		if (!observation->tuple)
		{
			return {};
		}
		return std::shared_ptr<const NativeWitness>(new NativeWitness(observation, session, *observation->tuple, observation->Injected()));
	}
	bool NativeWitness::Current(const AppState& app, AcpSessionState& session, const ChatSession& chat) const
	{
		const auto observation = m_observation.lock();
		// Do not run a different observer or retire another owner's pending control requests.
		// A retained tuple remains historical DATA even after this exact witness is refused.
		if (m_refused || &session != m_owner || !observation || session.claude_preinput_observation != observation)
		{
			m_refused = true;
			return false;
		}
		const auto state = CurrentState(app, session, chat);
		if (state != State::Observed && state != State::HandedOff)
		{
			m_refused = true;
			return false;
		}
		return true;
	}
	bool NativeWitness::Handoff(const AppState& app, AcpSessionState& session, const ChatSession& chat) const
	{
		if (!Current(app, session, chat) || session.claude_preinput_observation->state != State::Observed)
		{
			m_refused = true;
			return false;
		}
		session.current_model_id = m_tuple.Model();
		session.current_mode_id = m_tuple.Mode();
		session.initialized = true;
		session.session_ready = true;
		session.claude_preinput_observation->state = State::HandedOff;
		if (!Current(app, session, chat))
		{
			// A deadline/identity failure at the handoff cannot leave a ready projection.
			// Never rewrite a successor observer's projection while retiring this handle.
			const auto original = m_observation.lock();
			if (original && session.claude_preinput_observation == original && original->OwnedBy(session))
			{
				session.initialized = false;
				session.session_ready = false;
			}
			return false;
		}
		return true;
	}
	bool NativeWitness::InputAttempted(const AppState& app, AcpSessionState& session, const ChatSession& chat) const
	{
		if (!Current(app, session, chat) || session.claude_preinput_observation->state != State::HandedOff)
		{
			m_refused = true;
			return false;
		}
		session.claude_preinput_observation->state = State::InputAttempted;
		m_refused = true;
		return true;
	}
	bool BeforeSharedDispatch(const AppState& app, AcpSessionState& session, const ChatSession& chat, const nlohmann::json* decoded_frame) noexcept
	{
		if (!session.claude_preinput_observation) return false;
		if (!session.claude_preinput_observation->OwnedBy(session)) return true; // Consume without mutation or ordinary fallback.
		if (session.claude_preinput_observation->state == State::InputAttempted) return false;
		if (decoded_frame) session.claude_preinput_observation->Consume(app, session, chat, *decoded_frame);
		else session.claude_preinput_observation->Refuse(session);
		return true;
	}
	bool Consume(const AppState& app, AcpSessionState& session, const ChatSession& chat, const nlohmann::json& message)
	{
		if (!session.claude_preinput_observation) return false;
		if (!session.claude_preinput_observation->OwnedBy(session)) return true; // Consume without mutation or ordinary fallback.
		if (session.claude_preinput_observation->state == State::InputAttempted) return false;
		session.claude_preinput_observation->Consume(app, session, chat, message);
		return true;
	}
}
