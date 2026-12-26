#include "app/managed_parent_continuation_service.h"
#include "common/provider/codex/cli/codex_cli_provider_runtime.h"
#include "common/provider/codex/cli/codex_mcp_elicitation.h"
#include "app/agent_run_scheduler.h"
#include "common/utils/uuid.h"

#include "computer_use/computer_use_mcp_config.h"
#include "common/config/approval_modes.h"
#include "common/security/command_safety.h"
#include "common/paths/workspace_root.h"
#include "common/provider/codex/cli/codex_session_index.h"
#include "common/provider/codex/cli/codex_terminal_activity.h"
#include "common/runtime/terminal/terminal_identity.h"
#include "common/runtime/terminal/terminal_lifecycle.h"
#include "common/provider/codex/cli/codex_thread_id.h"
#include "common/provider/codex/cli/codex_native_children.h"
#include "common/config/provider_chat_defaults.h"
#include "common/provider/codex/codex_options.h"
#include "common/provider/provider_ids.h"
#include "common/provider/runtime/provider_runtime_internal.h"
#include "common/provider/provider_setup.h"
#include "common/config/execution_host_config.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/acp/acp_json_rpc.h"
#include "common/provider/codex/cli/codex_acp_message_handlers.h"
#include "common/runtime/acp/acp_model_json.h"
#include "common/runtime/acp/acp_permissions.h"
#include "common/runtime/acp/acp_protocol_methods.h"
#include "common/runtime/acp/acp_request_defaults.h"
#include "common/runtime/acp/acp_tool_items.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/io_utils.h"

#include <unordered_set>
#include "common/utils/string_utils.h"
#include "common/runtime/terminal/terminal_idle_classifier.h"

namespace
{
	std::string_view ManagedSetupText(const nlohmann::json& value, const char* key, std::size_t maximum)
	{
		const auto field = value.find(key);
		if (field == value.end() || !field->is_string()) return {};
		const auto& text = field->get_ref<const std::string&>();
		return text.empty() || text.size() > maximum || text.find('\0') != std::string::npos ? std::string_view{} : std::string_view(text);
	}

	bool ObserveManagedCodexSetup(uam::AppState& app, uam::AcpSessionState& session, const ChatSession& chat, const std::string& request_id, const nlohmann::json& result, bool resume = false)
	{
		if (!session.managed_initial_owner) return true;
		try
		{
			const auto thread = result.find("thread");
			const bool object = result.is_object() && thread != result.end() && thread->is_object();
			const auto native = object ? ManagedSetupText(*thread, "id", 160) : std::string_view{};
			const auto model = ManagedSetupText(result, "model", 160);
			const auto cwd = ManagedSetupText(result, "cwd", 4096);
			const bool policy = object && ManagedSetupText(result, "modelProvider", 160) == "openai" && ManagedSetupText(*thread, "modelProvider", 160) == "openai" && !cwd.empty() && ManagedSetupText(*thread, "cwd", 4096) == cwd && uam::uuid::IsCanonicalUuid(native) && result.contains("approvalPolicy") && result["approvalPolicy"] == "on-request" && result.contains("approvalsReviewer") && result["approvalsReviewer"] == "user" && result.contains("sandbox") && result["sandbox"] == nlohmann::json({{"type", "readOnly"}, {"networkAccess", false}});
			if (resume)
			{
				const auto collaboration = result.find("collaborationMode");
				const bool supplied = collaboration != result.end();
				const auto mode = supplied && collaboration->is_object() ? ManagedSetupText(*collaboration, "mode", 64) : std::string_view{};
				const auto settings = supplied && collaboration->is_object() ? collaboration->find("settings") : result.end();
				const auto collaboration_model = supplied && collaboration->is_object() && settings != collaboration->end() && settings->is_object() ? ManagedSetupText(*settings, "model", 160) : std::string_view{};
				return uam::AgentRunScheduler::InitialResumeSetupExecutionObserved(app, session, chat, request_id, native, model, cwd, policy, mode, collaboration_model, supplied);
			}
			uam::AgentRunScheduler::InitialSetupExecutionObserved(app, session, chat, request_id, native, model, cwd, policy);
			return true;
		}
		catch (...)
		{
			uam::AgentRunScheduler::InitialExecutionProofObserved(session, {}, {}, {}, false); // Optional proof failure cannot change one-shot behavior.
			return !resume;
		}
	}

	std::string RequestedCodexApprovalsReviewer(const ChatSession& chat, bool read_only)
	{
		return !read_only && uam::command_safety::ParseTier(chat.command_safety_tier) == uam::command_safety::Tier::AiReview ? "auto_review" : "user";
	}

	void FinishCodexSteer(uam::AppState& app, uam::AcpSessionState& session,
	    ChatSession& chat, const std::string& request_id, const std::string& error)
	{
		const std::unordered_map<std::string, uam::AcpPendingSteerState>::iterator pending = session.pending_steer_requests.find(request_id);
		if (pending == session.pending_steer_requests.end()) return;
		const int index = pending->second.user_message_index;
		if (!error.empty())
		{
			if (index >= 0 && index < static_cast<int>(chat.messages.size()) && chat.messages[static_cast<std::size_t>(index)].role == MessageRole::User)
			{
				chat.messages[static_cast<std::size_t>(index)].interrupted = true;
				(void)uam::acp_detail::SaveChatQuietly(app, chat);
			}
			if (pending->second.turn_serial == session.turn_serial) session.last_error = error;
		}
		session.pending_steer_requests.erase(pending);
	}

	struct CodexModelParseOptions
	{
		bool skip_hidden_field = true;
		bool allow_default_non_list_visibility = false;
	};

	struct ParsedCodexModelEntry
	{
		uam::AcpModelState model;
		bool is_default = false;
	};

	std::optional<ParsedCodexModelEntry> ParseCodexModelEntry(const nlohmann::json& model, const CodexModelParseOptions& options = {})
	{
		if (!model.is_object())
		{
			return std::nullopt;
		}
		const nlohmann::json* hidden = uam::nlohmann_json::FindField(model, "hidden");
		if (options.skip_hidden_field && hidden != nullptr && hidden->is_boolean() && hidden->get<bool>())
		{
			return std::nullopt;
		}

		ParsedCodexModelEntry parsed;
		const nlohmann::json* is_default = uam::nlohmann_json::FindField(model, "isDefault");
		parsed.is_default = is_default != nullptr && is_default->is_boolean() && is_default->get<bool>();
		parsed.model.id = uam::nlohmann_json::TrimmedStringValue(model, {"id", "model", "slug", "modelId"});
		if (parsed.model.id.empty())
		{
			return std::nullopt;
		}

		const std::string visibility = uam::nlohmann_json::TrimmedStringValue(model, {"visibility"});
		if (!visibility.empty() && visibility != "list" && !(options.allow_default_non_list_visibility && parsed.is_default))
		{
			return std::nullopt;
		}

		parsed.model.name = uam::nlohmann_json::TrimmedStringValue(model, {"displayName", "display_name", "name"});
		if (parsed.model.name.empty())
		{
			parsed.model.name = parsed.model.id;
		}
		parsed.model.description = uam::nlohmann_json::TrimmedStringValue(model, {"description"});
		parsed.model.default_reasoning_effort = uam::codex::NormalizeReasoningEffort(uam::nlohmann_json::TrimmedStringValue(model, {"defaultReasoningEffort", "default_reasoning_effort", "defaultReasoningLevel", "default_reasoning_level"}));
		parsed.model.supported_reasoning_efforts = uam::acp_models::UniqueStringArrayValue(model, {"supportedReasoningEfforts", "supported_reasoning_levels"}, uam::codex::NormalizeReasoningEffort);
		parsed.model.additional_speed_tiers = uam::acp_models::UniqueStringArrayValue(model, {"additionalSpeedTiers", "additional_speed_tiers", "serviceTiers", "service_tiers"}, uam::acp_models::NormalizeModelServiceTier);
		parsed.model.context_window_tokens = uam::acp_models::ModelTokenLimit(model, {"contextWindowTokens", "context_window"});
		parsed.model.max_output_tokens = uam::acp_models::ModelTokenLimit(model, {"maxOutputTokens"});
		return parsed;
	}
nlohmann::json BuildModelListRequest(int request_id, const std::string& cursor = {})
{
	nlohmann::json params = nlohmann::json::object();
	if (!cursor.empty()) params["cursor"] = cursor;
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kModelList, std::move(params));
}

constexpr auto kCodexPromptMarkers = std::to_array<std::string_view>({"\xE2\x80\xBA", "> "});
constexpr auto kCodexPromptCueTexts = std::to_array<std::string_view>({"Send", "message", "for shortcuts", "Ask Codex to do anything"});
}

namespace uam::acp_detail
{

bool SendDeferredCodexInterruptIfReady(AppState& app, AcpSessionState& session, ChatSession& chat)
{
	if (!session.cancel_requested || session.cancel_request_id != 0 || session.session_id.empty() || session.codex_turn_id.empty())
	{
		return false;
	}

	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById(session.provider_id);
	const int request_id = session.next_request_id++;
	std::string method;
	const nlohmann::json message = runtime.OnAcpBuildCancel(session, request_id, method);
	if (message.is_null() || message.empty() || method != uam::acp_methods::kTurnInterrupt)
	{
		return false;
	}

	session.pending_request_methods[request_id] = method;
	session.cancel_request_id = request_id;
	if (!WriteAcpMessage(session, message))
	{
		session.pending_request_methods.erase(request_id);
		session.cancel_request_id = 0;
		InvalidateAcpTransport(app, session, chat, session.last_error);
		return false;
	}
	return true;
}

} // namespace uam::acp_detail

ProviderTerminalActivity CodexCliProviderRuntime::PollInteractiveActivity(uam::CliTerminalState& terminal,
    std::string_view session_id, const std::filesystem::path& cwd, bool ambiguous) const
{
	const bool expired_before = terminal.native_turn_receipt_expired;
	const ProviderTerminalActivity activity = uam::PollCodexTerminalActivity(terminal, session_id, cwd, ambiguous);
	if (expired_before || !terminal.native_turn_receipt_expired || activity == ProviderTerminalActivity::Busy) return activity;
	// No turn start was recorded in time. Ready also needs the idle composer drawn since the submission; without it the
	// turn's end cannot be proven, so the terminal shows Unknown rather than staying busy.
	if (RecentOutputIndicatesInputPrompt(terminal.current_turn_output_bytes))
	{
		terminal.codex_activity_completed = true;
		return ProviderTerminalActivity::Complete;
	}
	uam::MarkCliTerminalTurnUnknown(terminal);
	return activity;
}

void CodexCliProviderRuntime::CheckpointInteractiveSubmission(uam::CliTerminalState& terminal) const
{
	if (!terminal.codex_activity_cwd.empty() && terminal.codex_activity_rollout.empty())
		(void)PollInteractiveActivity(terminal, uam::CliTerminalAttachedSessionId(terminal), terminal.codex_activity_cwd, terminal.native_session_discovery_ambiguous);
	uam::CheckpointCodexTerminalSubmission(terminal);
}

bool CodexCliProviderRuntime::RecentOutputIndicatesInputPrompt(std::string_view recent_output) const
{
	const std::string stripped = uam::RecentTerminalPromptScanText(recent_output);
	if (stripped.empty())
	{
		return false;
	}

	// Codex keeps its empty composer visible while a turn is running.
	return !uam::strings::Contains(stripped, "esc to interrupt") &&
	    uam::strings::ContainsAny(stripped, kCodexPromptMarkers) && uam::strings::ContainsAny(stripped, kCodexPromptCueTexts);
}

const ProviderCliPolicy* CodexCliProviderRuntime::CliVersionPolicy() const
{
	static constexpr ProviderCliPolicy policy
	{
		.provider_id = uam::provider_ids::kCodexCli,
		.npm_package = "@openai/codex",
		.fallback_title = "Codex CLI",
		.executable_name = "codex",
		.version_probe_command = "codex --version",
		.homebrew_package = "codex",
		.self_update_command = "codex update",
		.homebrew_cask = true,
		.preferred_version = "latest",
		.fallback_version = "0.148.0",
		.verified_at = "2026-08-27",
	};
	return &policy;
}

const char* CodexCliProviderRuntime::RuntimeId() const
{
	return uam::provider_ids::kCodexCli;
}


nlohmann::json CodexCliProviderRuntime::ReadLocalModelCatalog() const
{
	nlohmann::json models_json = nlohmann::json::array();
	const nlohmann::json cache = nlohmann::json::parse(uam::io::ReadTextFile(uam::codex::CodexHomePath() / "models_cache.json"), nullptr, false);
	if (!cache.is_object())
	{
		return models_json;
	}

	const nlohmann::json* models = uam::nlohmann_json::FindArrayField(cache, "models");
	if (models == nullptr)
	{
		return models_json;
	}

	std::unordered_set<std::string> seen_model_ids;
	CodexModelParseOptions parse_options;
	parse_options.skip_hidden_field = false;
	parse_options.allow_default_non_list_visibility = false;
	for (const nlohmann::json& model : *models)
	{
		const std::optional<ParsedCodexModelEntry> parsed = ParseCodexModelEntry(model, parse_options);
		if (!parsed || parsed->model.id.empty() || !seen_model_ids.insert(parsed->model.id).second)
		{
			continue;
		}

		models_json.push_back({
		    {"id", parsed->model.id},
		    {"name", parsed->model.name},
		    {"description", parsed->model.description},
		    {"defaultReasoningEffort", parsed->model.default_reasoning_effort},
		    {"supportedReasoningEfforts", parsed->model.supported_reasoning_efforts},
		    {"additionalSpeedTiers", parsed->model.additional_speed_tiers},
		});
	}

	return models_json;
}

std::string CodexCliProviderRuntime::ResolveInteractiveResumeId(const uam::AppState& app, const ChatSession& chat) const
{
	const std::string resolved_session_id = uam::ResolvedNativeSessionIdForChat(app, chat);
	return uam::codex::ValidThreadIdOrEmpty(resolved_session_id.empty() ? chat.native_session_id : resolved_session_id);
}

std::unordered_map<std::string, std::string> CodexCliProviderRuntime::ReadNativeSessionNames() const
{
	return uam::codex::ReadSessionIndexNames();
}

std::vector<std::string> CodexCliProviderRuntime::SnapshotInteractiveSessionIds() const
{
	return uam::codex::ReadSessionIndexIds();
}

std::string CodexCliProviderRuntime::DiscoverInteractiveSessionId(const std::vector<std::string>& before, const std::filesystem::path& workspace, bool* ambiguous_out) const
{
	return uam::codex::PickNewSessionId(before, workspace, uam::codex::CodexHomePath(), ambiguous_out);
}


std::vector<std::string> CodexCliProviderRuntime::BuildInteractiveArgv(const ProviderProfile& profile, const ChatSession& chat, const AppSettings& settings) const
{
	if (!profile.supports_interactive)
	{
		return {};
	}

	const AppSettings provider_settings = uam::provider_runtime_internal::MergeProviderSettings(profile, settings);
	std::vector<std::string> argv;
	const std::string resume_id = uam::codex::ValidThreadIdOrEmpty(chat.native_session_id);
	if (profile.supports_resume && !resume_id.empty())
	{
		uam::provider_runtime_internal::AppendLiteralArgs(argv, {"codex", "resume", "--no-alt-screen"});
		argv.push_back(resume_id);
	}
	else
	{
		argv = uam::provider_runtime_internal::SplitInteractiveCommandOrDefault(profile, "codex --no-alt-screen");
	}

	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "-m", chat.model_id);
	const std::string reasoning_effort = uam::codex::NormalizeReasoningEffort(chat.reasoning_effort);
	const std::string service_tier = uam::codex::NormalizeServiceTier(chat.service_tier);
	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "-c", reasoning_effort.empty() ? "" : "model_reasoning_effort=\"" + reasoning_effort + "\"");
	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "-c", !chat.service_tier_explicit ? "" : service_tier.empty() ? "service_tier=null" : "service_tier=\"" + service_tier + "\"");

	const bool read_ceiling = uam::provider_runtime_internal::LaunchHasReadCeiling(chat);
	std::vector<std::string> flags = uam::provider_runtime_internal::BuildProviderFlagsArgv(provider_settings, read_ceiling);
	if (read_ceiling)
	{
		// Codex refuses a repeated --sandbox or --ask-for-approval, so UAM's own values replace any kept ones.
		for (std::size_t index = 0; index < flags.size() && flags[index] != "--";)
		{
			const std::string& flag = flags[index];
			const bool split = flag == "-s" || flag == "--sandbox" || flag == "-a" || flag == "--ask-for-approval";
			const bool joined = flag.starts_with("--sandbox=") || flag.starts_with("--ask-for-approval=") ||
			    ((flag.starts_with("-s") || flag.starts_with("-a")) && flag.size() > 2 && flag[1] != '-');
			if (!split && !joined) { ++index; continue; }
			const std::size_t count = split && index + 1 < flags.size() && !flags[index + 1].starts_with('-') ? 2 : 1;
			flags.erase(flags.begin() + static_cast<std::ptrdiff_t>(index), flags.begin() + static_cast<std::ptrdiff_t>(index + count));
		}
	}
	uam::provider_runtime_internal::AppendArgs(argv, flags);
	// Codex CLI has no Plan flag; its read-only sandbox with on-request approval is the native read ceiling.
	if (read_ceiling) uam::provider_runtime_internal::InsertBeforePositional(argv, {"--sandbox", "read-only", "--ask-for-approval", "on-request"});
	if (!settings.computer_use_globally_enabled || !uam::computer_use::AttachableForLaunch(chat))
		uam::provider_runtime_internal::InsertBeforePositional(argv, {"--disable", "computer_use"});
	return argv;
}

bool CodexCliProviderRuntime::StageInteractiveAgentInstructions(const ExecutionHost& host, std::string_view instructions, std::vector<std::string>& argv, std::string& staged_context, std::string& error) const
{
	staged_context.clear();
	// Codex has no extra instruction directory, so the agent's role goes in as developer instructions. The marker
	// lets setup fold this value, and only this one, into its own. An SSH launch without a context channel carries
	// argv on the controller's own ssh command line, so both the controller's and the executing host's limits apply.
#if defined(_WIN32)
	constexpr bool controller_windows = true;
#else
	constexpr bool controller_windows = false;
#endif
	const bool windows = controller_windows || host.platform == "windows" || host.platform == "Windows";
	const std::string argument = "developer_instructions=" + uam::provider_setup::TomlString(std::string(uam::provider_setup::kAgentInstructionsIntro) + "\n\n" + std::string(instructions));
	if (argument.size() > (windows ? 12U : 64U) * 1024U)
	{
		error = "This agent's instructions are too long for Codex CLI View's launch arguments. Use Chat for this agent.";
		return false;
	}
	uam::provider_setup::InsertLaunchOptions(argv, {"-c", argument});
	error.clear();
	return true;
}

CustomAgentNativeLimits CodexCliProviderRuntime::CustomAgentNativeLimitsFor(const CustomAgentNativeLimitRoute&) const
{
	// Checked against Codex 0.171.0 source. Codex cannot narrow skills to a list, so all of its own go: no skill list in
	// the prompt, no bundled or cloud skills (and with them the skill tools), and no background skill matching.
	// Subagents are switched on per model as well as by feature flag, so `agents.enabled=false` (honoured while
	// multi_agent_v2 is off) is the switch that removes spawn_agent and its siblings. `-c features.*` rather than
	// `--disable` keeps an older Codex that does not know a feature from refusing to start. The same arguments
	// apply to app-server Chat and to CLI View, locally and over SSH.
	return {.supported = true, .launch_arguments = {
	    "-c", "skills.include_instructions=false", "-c", "skills.bundled.enabled=false", "-c", "cloud.skills.enabled=false",
	    "-c", "features.skill_search=false", "-c", "features.multi_agent=false", "-c", "features.multi_agent_v2=false",
	    "-c", "agents.enabled=false"}};
}

MessageRole CodexCliProviderRuntime::RoleFromNativeType(const ProviderProfile& profile, std::string_view native_type) const
{
	return uam::provider_runtime_internal::RoleFromNativeType(profile, native_type);
}

void CodexCliProviderRuntime::ApplyNativeToolMetadata(ToolCall& tool, const nlohmann::json& item) const
{
	if (uam::nlohmann_json::StringViewOrEmpty(item, "type") == uam::acp_tool_items::kCollabAgentToolCall)
	{
		tool.is_sub_agent = true;
		tool.sub_agent_id.clear();
		tool.sub_agent_title.clear();
		tool.sub_agent_children = uam::codex::CollaborationChildren(item);
		tool.sub_agent_children_authoritative = true;
		if (!tool.sub_agent_children.empty()) tool.sub_agent_id = tool.sub_agent_children.front().id;
		return;
	}
	if (tool.name != "spawn_agent" && tool.name != "multi_agent_v1.spawn_agent" && tool.name != "functions.spawn_agent") return;
	tool.is_sub_agent = true;
	const nlohmann::json result = nlohmann::json::parse(tool.result_text, nullptr, false);
	const std::string child_id = uam::codex::ValidThreadIdOrEmpty(uam::nlohmann_json::StringViewOrEmpty(result, "agent_id"));
	if (child_id.empty()) return;
	if (tool.sub_agent_id != child_id) tool.sub_agent_title.clear();
	tool.sub_agent_id = child_id;
	const std::string_view nickname = uam::nlohmann_json::StringViewOrEmpty(result, "nickname");
	if (!nickname.empty()) tool.sub_agent_title = nickname;
}

void CodexCliProviderRuntime::ApplyAcpToolMetadata(uam::AcpToolCallState& tool, const nlohmann::json& item) const
{
	// Live and history share validation; common ACP aliases cannot override native receivers.
	ToolCall metadata;
	metadata.name = tool.title;
	metadata.result_text = tool.content;
	metadata.is_sub_agent = tool.is_sub_agent;
	metadata.sub_agent_id = tool.sub_agent_id;
	metadata.sub_agent_title = tool.sub_agent_title;
	metadata.sub_agent_children = std::move(tool.sub_agent_children);
	metadata.sub_agent_children_authoritative = tool.sub_agent_children_authoritative;
	ApplyNativeToolMetadata(metadata, item);
	tool.is_sub_agent = metadata.is_sub_agent;
	tool.sub_agent_id = std::move(metadata.sub_agent_id);
	tool.sub_agent_title = std::move(metadata.sub_agent_title);
	tool.sub_agent_children = std::move(metadata.sub_agent_children);
	tool.sub_agent_children_authoritative = metadata.sub_agent_children_authoritative;
}

std::vector<ChatSession> CodexCliProviderRuntime::LoadHistory(const ProviderProfile& profile, const std::filesystem::path& data_root, const std::filesystem::path&, const ProviderRuntimeHistoryLoadOptions&) const
{
	(void)profile;
	return uam::provider_runtime_internal::LoadLocalChats(data_root);
}

void CodexCliProviderRuntime::NormalizeLoadedNativeSessionId(ChatSession& chat) const
{
	chat.native_session_id = uam::codex::ValidThreadIdOrEmpty(chat.native_session_id);
}

bool CodexCliProviderRuntime::SaveHistory(const ProviderProfile&, const std::filesystem::path& data_root, const ChatSession& chat) const
{
	return uam::provider_runtime_internal::SaveLocalChat(data_root, chat);
}


std::vector<std::string> CodexCliProviderRuntime::BuildWorkerArgv(const ProviderProfile& profile, const AppSettings& settings, std::string_view prompt, std::string_view model_id) const
{
	std::vector<std::string> argv = {"codex", "exec"};
	const std::vector<std::string> flags = uam::provider_runtime_internal::ProviderWorkerFlags(profile, settings);
	uam::provider_runtime_internal::AppendArgs(argv, flags);
	
	// Add read-only args for worker mode
	constexpr const char* kCodexReadOnlyWorkerArgs[] = {
	    "--ignore-user-config", "--ignore-rules", "--json", "--color", "never",
	    "--ephemeral", "--skip-git-repo-check", "--sandbox", "read-only",
	    "-c", "model_reasoning_effort=\"low\"",
	    "-c", "features.shell_tool=false",
	    "-c", "web_search=\"disabled\"",
	};
	for (const char* arg : kCodexReadOnlyWorkerArgs)
	{
		argv.push_back(arg);
	}
	
	uam::provider_runtime_internal::AppendTrimmedOptionValue(argv, "-m", model_id);

	argv.push_back(std::string(prompt));
	return argv;
}

std::vector<std::string> CodexCliProviderRuntime::BuildStructuredLaunchArgv(const ProviderProfile&, const ChatSession& chat) const
{
	std::vector<std::string> argv = {"codex"};
	uam::computer_use::AppendCodexMcpLaunchArguments(argv, chat);
	uam::provider_runtime_internal::AppendLiteralArgs(argv, {"app-server", "--listen", "stdio://"});
	return argv;
}

nlohmann::json CodexCliProviderRuntime::OnAcpBuildInitialize(uam::AcpSessionState& session, int request_id) const
{
	// Account limits belong to this process's login; retained transcript tokens do not.
	session.provider_usage.rate_limits = {};
	session.codex_approvals_reviewer.clear();
	for (const std::pair<const std::string, uam::AcpSessionState::CodexGoalOwner>& pending : session.codex_goal_pending_requests)
	{
		try { session.pending_request_methods.erase(std::stoi(pending.first)); }
		catch (...) {}
	}
	session.codex_goal_capability = uam::AcpSessionState::CodexGoalCapability::Unknown;
	session.codex_goal_owner = {};
	session.codex_goal_pending_requests.clear();
	session.codex_goal_queued_user_action.reset();
	session.codex_goal_initial_turn_pending.reset();
	session.codex_goal_initial_turn_request_id = 0;
	session.codex_goal_initial_turn_id.clear();
	session.codex_goal_native_active = false;
	session.codex_goal_auto_continuation_observed = false;
	session.codex_goal_created_at = 0;
	session.codex_goal_updated_at = 0;
	if ((!session.recovering_remote_process && !session.recovering_remote_turn) || session.remote_source_exit_reported)
	{
		session.codex_known_child_thread_ids.clear();
		session.codex_live_background_thread_ids.clear();
	}
	return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kInitialize,
	                                  {
	                                      {"clientInfo", uam::acp_request_defaults::ClientInfo()},
	                                      {"capabilities",
	                                       {
	                                           {"experimentalApi", true},
	                                       }},
	                                  });
}

bool CodexCliProviderRuntime::OnAcpHandleMessage(uam::AppState& app, uam::AcpSessionState& session, ChatSession& chat,
    const nlohmann::json& message, const CefRefPtr<CefBrowser>& browser) const
{
	using namespace uam::acp_detail;
	if (uam::nlohmann_json::FindField(message, "method") == nullptr) return false;
	const std::string method = JsonDiagnosticStringValue(message, "method");
	try
	{
		HandleCodexMessage(app, session, chat, message, browser);
		MarkAcpRuntimeActivity(session);
	}
	catch (const std::exception& ex)
	{
		const std::string error_message = std::string("Codex app-server message handling failed: ") + ex.what();
		AppendAcpDiagnostic(session, "parse", "codex_message_parse_error", method, "", false, 0,
		                    error_message, CapDiagnosticString(message.dump(), kMaxAcpDiagnosticDetailBytes));
		InvalidateAcpTransport(app, session, chat, "Codex sent a message UAM could not read.");
	}
	return true;
}

void CodexCliProviderRuntime::OnAcpInitializeResult(uam::AcpSessionState& session, const nlohmann::json& result) const
{
	using namespace uam::acp_detail;
	session.codex_model_discovery = {};
	session.agent_name = "codex";
	session.agent_title = "Codex";
	if (result.is_object())
	{
		session.agent_version = JsonDiagnosticStringValue(result, "userAgent");
	}
	session.load_session_supported = true;
	if (!WriteAcpMessage(session, uam::acp_json_rpc::Notification(uam::acp_methods::kInitialized, nullptr))) return;
	const int model_list_id = NextAcpRequestId(session, uam::acp_methods::kModelList);
	if (!WriteAcpMessage(session, BuildModelListRequest(model_list_id)))
	{
		session.pending_request_methods.erase(model_list_id);
		return;
	}
	const int rate_limits_id = NextAcpRequestId(session, uam::acp_methods::kAccountRateLimitsRead);
	if (!WriteAcpMessage(session, nlohmann::json{{"jsonrpc", uam::acp_json_rpc::kVersion}, {"id", rate_limits_id}, {"method", uam::acp_methods::kAccountRateLimitsRead}}))
	{
		session.pending_request_methods.erase(rate_limits_id);
	}
}

nlohmann::json CodexCliProviderRuntime::OnAcpBuildCompact(const uam::AcpSessionState& session,
    int request_id, std::string& method) const
{
	if (session.codex_thread_id.empty()) return nullptr;
	method = uam::acp_methods::kThreadCompactStart;
	return {{"jsonrpc", "2.0"}, {"id", request_id}, {"method", method}, {"params", {{"threadId", session.codex_thread_id}}}};
}

bool CodexCliProviderRuntime::OnAcpHandleError(uam::AppState& app, uam::AcpSessionState& session, ChatSession& chat,
    const uam::acp_detail::AcpResponseFailureDetails& details) const
{
	using namespace uam::acp_detail;
	const AcpFailureDetails& failure = details.failure;
	const std::string& detail_text = details.detail_text;
	const std::string& formatted_error = details.formatted_error;
	if (failure.method == uam::acp_methods::kTurnStart &&
	    uam::ManagedParentContinuationService::ObserveNativeStartFailure(app, session, chat, failure.request_id)) return true;
	if (HandleCodexGoalError(app, session, chat, failure))
	{
		DrainQueuedCodexNativeGoal(app, session, chat);
		return true;
	}
	if (failure.method == uam::acp_methods::kThreadCompactStart)
	{
		session.manual_compaction_pending = false;
		session.context_compaction_in_progress = false;
		session.processing = false;
		session.lifecycle_state = kAcpLifecycleReady;
		session.last_error = formatted_error;
		session.inactivity_timeout_pending = false;
		session.cancel_requested_time_s = 0.0;
		session.cancel_requested = false;
		session.pending_request_methods.erase(session.cancel_request_id);
		session.cancel_request_id = 0;
		session.codex_turn_id.clear();
		(void)uam::DrainNextQueuedAcpUserPrompt(app, session, chat);
		return true;
	}
	if (failure.method == "turn/steer")
	{
		FinishCodexSteer(app, session, chat, failure.request_id, formatted_error);
		return true;
	}
	if (failure.method == uam::acp_methods::kModelList)
	{
		if (app.provider_model_catalog != nullptr)
		{
			app.provider_model_catalog->RememberRefreshFailure(session.provider_id,
			    formatted_error, DiscoveryWorkspace(app, chat), chat.execution_host_id, session.model_catalog_scope_key);
		}
		// Catalog failures must not terminate an independent chat turn.
		session.codex_model_discovery = {};
		StopBackgroundModelDiscovery(app, session);
		return true;
	}
	if (failure.method == uam::acp_methods::kAccountRateLimitsRead)
	{
		return true;
	}
	if (failure.method == uam::acp_methods::kThreadResume && session.managed_initial_owner &&
	    !uam::AgentRunScheduler::InitialResumeSetupExecutionObserved(app, session, chat, failure.request_id, {}, {}, {}, false, {}, {}, false))
	{
		// Keep the original lease for the managed scheduler's tagged Stop/save/reap path.
		// Generic restart invalidation would reset that lease before terminal publication.
		session.last_error = formatted_error;
		session.lifecycle_state = kAcpLifecycleError;
		return true;
	}
	if (failure.method == uam::acp_methods::kThreadResume && failure.has_code && failure.code == -32600 && uam::codex::ErrorLooksLikeInvalidThreadId(failure.message) && !session.codex_resume_fallback_attempted)
	{
		if (!ClearSavedAcpResumeId(app, session, chat)) return true;
		session.codex_resume_fallback_attempted = true;
		session.session_setup_request_id = 0;
		session.session_id.clear();
		session.codex_thread_id.clear();
		session.codex_approvals_reviewer.clear();
		session.codex_known_child_thread_ids.clear();
		session.codex_live_background_thread_ids.clear();
		session.provider_usage.token_usage = uam::AcpTokenUsageState{};
		SyncResolvedNativeSessionIdForChat(app, chat, {});
		AppendAcpDiagnostic(session, "response", "codex_invalid_resume_id_retry_start", failure.method, failure.request_id, failure.has_code, failure.code, "Codex rejected the stored thread id. Starting a new thread instead.", detail_text);

		const std::filesystem::path workspace_root = uam::paths::ResolveWorkspaceRootPath(app, chat);
		const std::string cwd = AcpWorkingDirectoryString(workspace_root);
		const int retry_id = session.next_request_id++;
		std::string retry_method;
		ChatSession retry_chat = chat;
		if (session.goal_review_turn || session.active_uam_agent_workspace_access != "write") retry_chat.approval_mode = uam::approval_modes::kPlanApprovalMode;
		nlohmann::json retry_request = OnAcpBuildSetupRequest(retry_id, retry_chat, cwd, false, retry_method);
		if (!DecorateAcpSessionSetupRequest(app, session, retry_method, cwd, retry_request))
		{
			(void)FailAcpSessionSetupWrite(app, session, chat, "Failed to configure replacement session setup.");
			return true;
		}
		session.pending_request_methods[retry_id] = retry_method;
		session.session_setup_request_id = retry_id;
		session.lifecycle_state = kAcpLifecycleStarting;
		if (!WriteAcpMessage(session, retry_request))
		{
			session.pending_request_methods.erase(retry_id);
			session.session_setup_request_id = 0;
			RecoverDisconnectedRemoteAcpTransport(
			    app, session, chat,
			    uam::strings::NonEmptyOrFallback(session.last_error, formatted_error));
		}
		return true;
	}
	return false;
}

bool CodexCliProviderRuntime::OnAcpHandleResult(uam::AppState& app, uam::AcpSessionState& session, ChatSession& chat,
    const std::string& method, const std::string& request_id, const nlohmann::json& result) const
{
	using namespace uam;
	using namespace uam::acp_detail;
	if (HandleCodexGoalResult(app, session, chat, method, request_id, result))
	{
		DrainQueuedCodexNativeGoal(app, session, chat);
		return true;
	}
	if (method == uam::acp_methods::kThreadCompactStart)
	{
		// Acceptance is not completion: standard turn notifications settle compaction.
		return true;
	}
	if (method == "turn/steer")
	{
		const std::unordered_map<std::string, AcpPendingSteerState>::const_iterator pending = session.pending_steer_requests.find(request_id);
		if (pending != session.pending_steer_requests.end())
		{
			const bool confirmed = uam::nlohmann_json::TrimmedStringValue(result, {"turnId"}) == pending->second.provider_turn_id;
			FinishCodexSteer(app, session, chat, request_id, confirmed ? "" : "Codex did not confirm the steered message; send it again after this turn finishes.");
		}
		return true;
	}
	if (method == uam::acp_methods::kTurnInterrupt)
	{
		session.cancel_request_id = 0;
		return true;
	}
	if (uam::acp_methods::IsCodexThreadSetupMethod(method))
	{
		if (method == uam::acp_methods::kThreadResume && !ObserveManagedCodexSetup(app, session, chat, request_id, result, true)) return true; // Validate before generic identity/default mutation.
		if (method == uam::acp_methods::kThreadStart) (void)ObserveManagedCodexSetup(app, session, chat, request_id, result);
		session.session_setup_request_id = 0;
		if (method == uam::acp_methods::kThreadStart)
		{
			session.provider_usage.token_usage = AcpTokenUsageState{};
		}
		std::string returned_thread_id;
		if (result.is_object())
		{
			const nlohmann::json thread = JsonObjectValue(result, "thread");
			if (thread.is_object())
			{
				returned_thread_id = JsonDiagnosticStringValue(thread, "id");
			}
			session.current_model_id = uam::nlohmann_json::TrimmedStringValueOr(result, "model", session.current_model_id);
		}
		if (method == uam::acp_methods::kThreadStart) session.codex_kept_effort.clear();
		else if (session.codex_kept_effort.empty()) session.codex_kept_effort = chat.reasoning_effort;
		// A resumed thread can still be in Persistent mode from an earlier run of UAM.
		if (JsonDiagnosticStringValue(result, "reasoningEffort") == uam::provider_chat_defaults::kPersistentReasoningEffort) session.codex_kept_effort = uam::provider_chat_defaults::kPersistentReasoningEffort;
		if (uam::codex::IsValidThreadId(returned_thread_id))
		{
			if (session.codex_thread_id != returned_thread_id)
			{
				session.codex_known_child_thread_ids.clear();
				session.codex_live_background_thread_ids.clear();
			}
			session.codex_thread_id = returned_thread_id;
			session.session_id = session.codex_thread_id;
			session.codex_approvals_reviewer = uam::codex::NormalizeApprovalsReviewer(JsonDiagnosticStringValue(result, "approvalsReviewer"));
		}
		else
		{
			session.codex_thread_id.clear();
			session.codex_known_child_thread_ids.clear();
			session.codex_live_background_thread_ids.clear();
			session.session_id.clear();
			session.codex_approvals_reviewer.clear();
		}
		if (!session.goal_internal_session)
		{
			const std::string previous_native_session_id = chat.native_session_id;
			SetChatNativeSessionIdIfChanged(chat, session.session_id);
			SyncResolvedNativeSessionIdForChat(app, chat, session.session_id, previous_native_session_id);
		}
		session.available_modes = {
		    AcpModeState{uam::approval_modes::kDefaultApprovalMode, "Default", "Use Codex default collaboration mode."},
		    AcpModeState{uam::approval_modes::kPlanApprovalMode, "Plan", "Ask Codex to plan before implementing."},
		};
		session.current_mode_id = uam::approval_modes::EffectiveProviderMode(chat.approval_mode, chat.command_safety_tier);
		session.session_ready = !session.session_id.empty();
		session.lifecycle_state = session.session_ready ? kAcpLifecycleReady : kAcpLifecycleError;
		if (!session.session_ready)
		{
			const std::string detail = "result=" + CapDiagnosticString(result.dump(), kMaxAcpDiagnosticDetailBytes) + (session.recent_stderr.empty() ? "" : "\nstderr_tail=" + RecentStderrTail(session));
			AcpFailureDetails failure;
			failure.method = method;
			failure.request_id = request_id;
			failure.message = "Codex app-server did not return a valid thread id.";
			failure.has_detail = true;
			session.last_error = FormatAcpFailureMessage(session, failure);
			AppendAcpDiagnostic(session, "response", "missing_thread_id", method, request_id, false, 0, session.last_error, detail);
		}
		SaveChatQuietly(app, chat);
		(void)ResumeQueuedUserPromptsAfterSessionSetup(app, session, chat);
		return true;
	}

	if (method == uam::acp_methods::kTurnStart)
	{
		const auto observed = JsonObjectValue(result, "turn");
		const auto observed_id = observed.find("id");
		const std::string typed_turn = observed_id != observed.end() && observed_id->is_string() ? observed_id->get<std::string>() : std::string{};
		if (ManagedParentContinuationService::ObserveNativeStartResult(app, session, chat, request_id, typed_turn)) return true;
		if (request_id == std::to_string(session.prompt_request_id) && !typed_turn.empty() && typed_turn.size() <= 256 &&
		    std::ranges::none_of(typed_turn, [](unsigned char c) { return c <= 32 || c == 127; }))
		{
			session.codex_origin_rpc_turn_id = typed_turn;
			session.codex_origin_rpc_turn_serial = session.turn_serial;
		}
		session.prompt_request_id = 0;
		if (result.is_object())
		{
			const nlohmann::json turn = JsonObjectValue(result, "turn");
			if (turn.is_object())
			{
				session.codex_turn_id = JsonDiagnosticStringValueOr(turn, "id", session.codex_turn_id);
			}
		}
		session.lifecycle_state = kAcpLifecycleProcessing;
		(void)SendDeferredCodexInterruptIfReady(app, session, chat);
		return true;
	}

	if (method == uam::acp_methods::kAccountRateLimitsRead)
	{
		if (const nlohmann::json* rate_limits = uam::nlohmann_json::FindObjectField(result, "rateLimits"))
		{
			MergeCodexRateLimitSnapshot(session, *rate_limits);
		}
		return true;
	}

	if (method == uam::acp_methods::kModelList)
	{
		const auto fail_discovery = [&](const std::string& error)
		{
			AppendAcpDiagnostic(session, "response", "model_discovery_failed", method, request_id, false, 0, error);
			if (app.provider_model_catalog != nullptr)
			{
				app.provider_model_catalog->RememberRefreshFailure(session.provider_id, error,
				    DiscoveryWorkspace(app, chat), chat.execution_host_id, session.model_catalog_scope_key);
			}
			session.codex_model_discovery = {};
			StopBackgroundModelDiscovery(app, session);
		};
		const nlohmann::json* data = uam::nlohmann_json::FindArrayField(result, "data");
		const nlohmann::json* cursor = uam::nlohmann_json::FindField(result, "nextCursor");
		if (data == nullptr || (cursor != nullptr && !cursor->is_null() && !cursor->is_string()))
		{
			fail_discovery("Codex returned an invalid model catalog page.");
			return true;
		}
		auto& discovery = session.codex_model_discovery;
		CodexModelParseOptions parse_options;
		parse_options.skip_hidden_field = true;
		parse_options.allow_default_non_list_visibility = true;
		for (const nlohmann::json& model : *data)
		{
			std::optional<ParsedCodexModelEntry> parsed = ParseCodexModelEntry(model, parse_options);
			if (!parsed || !discovery.model_ids.insert(parsed->model.id).second) continue;
			if (parsed->is_default) discovery.current_model_id = parsed->model.id;
			discovery.models.push_back(std::move(parsed->model));
		}
		const std::string explicit_current_model = uam::nlohmann_json::TrimmedStringValue(result, {"currentModelId", "model"});
		if (!explicit_current_model.empty()) discovery.current_model_id = explicit_current_model;
		const std::string next_cursor = cursor != nullptr && cursor->is_string() ? cursor->get<std::string>() : std::string();
		if (!next_cursor.empty())
		{
			if (!discovery.cursors.insert(next_cursor).second)
			{
				fail_discovery("Codex repeated a model catalog cursor.");
				return true;
			}
			const int next_id = NextAcpRequestId(session, uam::acp_methods::kModelList);
			std::string error;
			if (!WriteAcpMessage(session, BuildModelListRequest(next_id, next_cursor), &error))
			{
				session.pending_request_methods.erase(next_id);
				fail_discovery(error);
			}
			return true;
		}
		if (discovery.models.empty())
		{
			fail_discovery("Codex model discovery completed without reporting any models.");
			return true;
		}
		session.available_models = std::move(discovery.models);
		if (!discovery.current_model_id.empty() && !session.session_ready)
		{
			session.current_model_id = std::move(discovery.current_model_id);
		}
		discovery = {};
		RememberDiscoveredModels(app, session, chat);
		StopBackgroundModelDiscovery(app, session);
		return true;
	}

	return false;
}

nlohmann::json CodexCliProviderRuntime::OnAcpBuildSetupRequest(int request_id, const ChatSession& chat,
    const std::string& cwd, bool can_load, std::string& out_method) const
{
	(void)can_load;
	const std::string resume_id = uam::codex::ValidThreadIdOrEmpty(chat.native_session_id);
	const bool read_only = uam::strings::TrimAsciiView(chat.approval_mode) == uam::approval_modes::kPlanApprovalMode;
	nlohmann::json params = {
	    {"cwd", cwd}, {"approvalPolicy", "on-request"}, {"approvalsReviewer", RequestedCodexApprovalsReviewer(chat, read_only)},
	    {"sandbox", read_only ? "read-only" : "workspace-write"}, {"persistExtendedHistory", true},
	};
	if (resume_id.empty())
	{
		out_method = uam::acp_methods::kThreadStart;
		params["serviceName"] = uam::acp_request_defaults::kClientName;
		params["experimentalRawEvents"] = false;
	}
	else
	{
		out_method = uam::acp_methods::kThreadResume;
		params["threadId"] = resume_id;
	}
	const std::string model_id = uam::strings::Trim(chat.model_id);
	if (!model_id.empty()) params["model"] = model_id;
	return uam::acp_json_rpc::Request(request_id, out_method, std::move(params));
}

std::string CodexCliProviderRuntime::OnAcpValidateResumeId(const ChatSession& chat) const
{
	return uam::codex::ValidThreadIdOrEmpty(chat.native_session_id);
}

namespace
{
	/// <summary>The effort for a turn whose chat is on Default. Codex keeps the last effort it was sent, so leaving it out
	/// would keep Persistent, or any other earlier choice, running; the model's own default is sent instead.</summary>
	std::string CodexDefaultTurnEffort(const uam::AcpSessionState& session, const std::string& model_id)
	{
		if (session.codex_kept_effort.empty()) return {};
		const auto model = std::ranges::find(session.available_models, model_id, &uam::AcpModelState::id);
		return model == session.available_models.end() || model->default_reasoning_effort.empty() ||
		        model->default_reasoning_effort == uam::provider_chat_defaults::kPersistentReasoningEffort ? "medium" : model->default_reasoning_effort;
	}

	nlohmann::json BuildCodexPrompt(const uam::AcpSessionState& session, int request_id, const std::string& prompt, const ChatSession& chat)
	{
		const bool read_only = uam::strings::TrimAsciiView(chat.approval_mode) == uam::approval_modes::kPlanApprovalMode || session.goal_review_turn || session.active_uam_agent_workspace_access != "write";
		nlohmann::json sandbox_policy = {{"type", read_only ? "readOnly" : "workspaceWrite"}, {"networkAccess", false}};
		if (!read_only && !chat.workspace_directory.empty())
			sandbox_policy["writableRoots"] = nlohmann::json::array({chat.workspace_directory});
		nlohmann::json params = {
		    {"threadId", session.session_id}, {"approvalPolicy", "on-request"}, {"approvalsReviewer", RequestedCodexApprovalsReviewer(chat, read_only)}, {"sandboxPolicy", std::move(sandbox_policy)}, {"input", nlohmann::json::array({{{"type", "text"}, {"text", prompt}, {"text_elements", nlohmann::json::array()}}})},
		};

		const std::string model_id = uam::strings::Trim(chat.model_id);
		const std::string collaboration_model_id = model_id.empty() ? uam::strings::Trim(session.current_model_id) : model_id;
		std::string reasoning_effort = uam::codex::NormalizeReasoningEffort(chat.reasoning_effort);
		// A goal review answers once, so it never runs in Persistent mode.
		if (session.goal_review_turn || session.goal_internal_session) reasoning_effort = uam::provider_chat_defaults::ReasoningEffortForStartedChat(reasoning_effort);
		// A goal's reviewer or worker can be another model than the chat's, with other levels.
		const auto model = std::ranges::find(session.available_models, collaboration_model_id, &uam::AcpModelState::id);
		if (model != session.available_models.end() && !model->supported_reasoning_efforts.empty() && !uam::ranges::Contains(model->supported_reasoning_efforts, reasoning_effort)) reasoning_effort.clear();
		if (reasoning_effort.empty()) reasoning_effort = CodexDefaultTurnEffort(session, collaboration_model_id);
		const std::string service_tier = uam::codex::NormalizeServiceTier(chat.service_tier);
		if (!model_id.empty())
		{
			params["model"] = model_id;
		}
		if (!reasoning_effort.empty())
		{
			params["effort"] = reasoning_effort;
		}
		if (chat.service_tier_explicit)
			params["serviceTier"] = uam::nlohmann_json::StringOrNull(service_tier);

		const std::string requested_mode_id = read_only ? uam::approval_modes::kPlanApprovalMode : uam::approval_modes::kDefaultApprovalMode;
		if (!collaboration_model_id.empty())
		{
			nlohmann::json settings = {
			    {"model", collaboration_model_id},
			    {"reasoning_effort", uam::nlohmann_json::StringOrNull(reasoning_effort)},
			    {"developer_instructions", nullptr},
			};
			params["collaborationMode"] = {
			    {"mode", requested_mode_id},
			    {"settings", std::move(settings)},
			};
		}

		return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kTurnStart, std::move(params));
	}

} // namespace

nlohmann::json CodexCliProviderRuntime::OnAcpBuildPrompt(uam::AcpSessionState& session, int request_id, const std::string& prompt, const ChatSession& chat, std::string& out_method) const
{
	out_method = uam::acp_methods::kTurnStart;
	nlohmann::json request = BuildCodexPrompt(session, request_id, prompt, chat);
	session.codex_kept_effort = request["params"].value("effort", session.codex_kept_effort);
	return request;
}

bool CodexCliProviderRuntime::SupportsSavedImageRetry(const uam::AcpSessionState& session) const
{
	return session.protocol_kind == "codex-app-server";
}

bool CodexCliProviderRuntime::SupportsRemoteOwnedImageRetry(const uam::AcpSessionState& session) const
{
	return SupportsSavedImageRetry(session);
}

nlohmann::json CodexCliProviderRuntime::SavedImageRetryMetadata(const uam::AcpSessionState& session, const ChatSession& chat) const
{
	// The same pure builder binds effective native settings without reserving a request ID.
	return {{"request", BuildCodexPrompt(session, 0, "", chat)}, {"savedNativeSessionId", chat.native_session_id}};
}

bool CodexCliProviderRuntime::EncodePreparedSavedImageRetry(nlohmann::json& request, const nlohmann::json& prepared, std::string& error, const std::vector<MessageAttachment>&, const nlohmann::json&) const
{
	const auto fail = [&error]()
	{
		error = "Codex saved-image Retry has no complete native image input.";
		return false;
	};
	if (!request.is_object() || request.value("method", "") != uam::acp_methods::kTurnStart || !request.contains("params") || !request["params"].is_object() || !request["params"].contains("input") || !request["params"]["input"].is_array() || request["params"]["input"].size() != 1 || !request["params"]["input"][0].is_object() || request["params"]["input"][0].value("type", "") != "text" || !request["params"]["input"][0]["text"].is_string() || !prepared.is_object() || !prepared.contains("message") || !prepared["message"].is_object() || !prepared["message"].contains("content") || !prepared["message"]["content"].is_array())
		return fail();
	const auto& content = prepared["message"]["content"];
	if (content.size() < 2 || content.size() > 33 || !content[0].is_object() || content[0].value("type", "") != "text" || !content[0]["text"].is_string())
		return fail();
	const std::string& labeled_prompt = content[0]["text"].get_ref<const std::string&>();
	if (!labeled_prompt.starts_with(request["params"]["input"][0]["text"].get_ref<const std::string&>()))
		return fail();
	auto input = request["params"]["input"];
	input[0]["text"] = labeled_prompt;
	for (std::size_t index = 1; index < content.size(); ++index)
	{
		const auto& part = content[index];
		if (!part.is_object() || part.value("type", "") != "image" || !part.contains("source") || !part["source"].is_object())
			return fail();
		const auto& source = part["source"];
		if (source.value("type", "") != "base64" || !source.contains("data") || !source["data"].is_string() || source["data"].get_ref<const std::string&>().empty())
			return fail();
		const std::string mime = source.value("media_type", "");
		if (mime != "image/png" && mime != "image/jpeg" && mime != "image/gif" && mime != "image/webp")
			return fail();
		input.push_back({{"type", "image"}, {"url", "data:" + mime + ";base64," + source["data"].get_ref<const std::string&>()}});
	}
	request["params"]["input"] = std::move(input);
	return true;
}

std::string CodexCliProviderRuntime::AcpTurnIdentity(const uam::AcpSessionState& session) const
{
	return session.codex_turn_id;
}

void CodexCliProviderRuntime::RestoreAcpTurnIdentity(uam::AcpSessionState& session, const std::string& identity) const
{
	if (session.codex_turn_id.empty())
		session.codex_turn_id = identity;
}

nlohmann::json CodexCliProviderRuntime::OnAcpBuildSteer(uam::AcpSessionState& session, int request_id, const std::string& prompt, std::string& out_method) const
{
	if (session.session_id.empty() || session.codex_turn_id.empty())
		return nullptr;
	out_method = "turn/steer";
	session.pending_steer_requests[std::to_string(request_id)].provider_turn_id = session.codex_turn_id;
	return uam::acp_json_rpc::Request(request_id, out_method,
	                                  {
	                                      {"threadId", session.session_id},
	                                      {"expectedTurnId", session.codex_turn_id},
	                                      {"input", nlohmann::json::array({{{"type", "text"}, {"text", prompt}, {"text_elements", nlohmann::json::array()}}})},
	                                  });
}

nlohmann::json CodexCliProviderRuntime::OnAcpBuildCancel(const uam::AcpSessionState& session,
    int request_id, std::string& out_method) const
{
	if (!session.session_id.empty() && !session.codex_turn_id.empty())
	{
		out_method = uam::acp_methods::kTurnInterrupt;
		return uam::acp_json_rpc::Request(request_id, uam::acp_methods::kTurnInterrupt,
		                                  {
		                                      {"threadId", session.session_id},
		                                      {"turnId", session.codex_turn_id},
		                                  });
	}
	out_method.clear();
	return nullptr;
}

ProviderPermissionChoice CodexCliProviderRuntime::AcpPermissionChoice(const uam::AcpPendingPermissionState& pending, const uam::AcpPermissionOptionState& option) const
{
	if (uam::acp_permissions::IsCodexDecisionPermissionKind(pending.provider_request_kind) ||
	    pending.provider_request_kind == uam::acp_permissions::kCodexPermissionsRequestKind ||
	    pending.provider_request_kind == uam::acp_permissions::kCodexMcpToolRequestKind)
	{
		if (option.kind == uam::acp_permissions::kCancelOptionKind && option.id == uam::acp_permissions::kCancelledOptionId) return ProviderPermissionChoice::Denied;
		if (option.kind == uam::acp_permissions::kDecisionOptionKind)
		{
			if (uam::acp_permissions::IsDenyDecision(option.id, false) || option.id == uam::acp_permissions::kCancelDecision) return ProviderPermissionChoice::Denied;
			if (option.id == uam::acp_permissions::kAcceptDecision) return ProviderPermissionChoice::AllowedOnce;
			return ProviderPermissionChoice::Other;
		}
	}
	return IProviderRuntime::AcpPermissionChoice(pending, option);
}

nlohmann::json CodexCliProviderRuntime::OnAcpBuildPermissionResponse(const uam::AcpSessionState& session,
    const uam::AcpPendingPermissionState& pending, const std::string& option_id, bool cancelled) const
{
	(void)session;
	const std::string kind = pending.provider_request_kind;
	const bool deny = uam::acp_permissions::IsDenyDecision(option_id, cancelled);
	nlohmann::json response = uam::acp_json_rpc::SuccessResponse(
	    uam::acp_detail::StableStringToJsonRpcId(pending.request_id_json),
	    nlohmann::json::object());

	if (uam::acp_permissions::IsCodexDecisionPermissionKind(kind))
	{
		response["result"] = {{"decision", uam::acp_permissions::CodexDecisionForOption(option_id, cancelled)}};
	}
	else if (kind == uam::acp_permissions::kCodexPermissionsRequestKind)
	{
		nlohmann::json permissions = nlohmann::json::object();
		if (!deny && !pending.codex_approval_payload_json.empty())
		{
			try
			{
				const nlohmann::json payload = nlohmann::json::parse(pending.codex_approval_payload_json);
				const nlohmann::json* parsed_permissions = uam::nlohmann_json::FindField(payload, "permissions");
				if (parsed_permissions != nullptr)
				{
					permissions = *parsed_permissions;
				}
			}
			catch (const nlohmann::json::exception&)
			{
				permissions = nlohmann::json::object();
			}
		}
		response["result"] = {
		    {uam::acp_permissions::kPermissionsField, permissions},
		    {uam::acp_permissions::kScopeField, option_id == uam::acp_permissions::kAcceptForSessionDecision ? uam::acp_permissions::kSessionScope : "turn"},
		};
	}
	else if (kind == uam::acp_permissions::kCodexMcpToolRequestKind)
	{
		const bool for_session = !deny && option_id == uam::acp_permissions::kAcceptForSessionDecision;
		response["result"] = uam::codex::elicitation::Result(cancelled || option_id == uam::acp_permissions::kCancelledOptionId ? uam::acp_permissions::kCancelDecision
		        : deny ? uam::acp_permissions::kDeclineDecision : uam::acp_permissions::kAcceptDecision,
		    deny ? nlohmann::json(nullptr) : nlohmann::json::object(),
		    for_session ? nlohmann::json{{"persist", uam::acp_permissions::kSessionScope}} : nlohmann::json(nullptr));
	}
	else
	{
		response["result"] = nlohmann::json::object();
	}
	return response;
}

bool CodexCliProviderRuntime::AcpPermissionIsUnderstood(const uam::AcpPendingPermissionState& pending) const
{
	return !AcpPermissionRequiresUserDecision(pending);
}

bool CodexCliProviderRuntime::AcpPermissionRequiresUserDecision(const uam::AcpPendingPermissionState& pending) const
{
	return pending.desktop_only;
}

nlohmann::json CodexCliProviderRuntime::OnAcpBuildUserInputResponse(const uam::AcpSessionState& session, const std::map<std::string, std::vector<std::string>>& answers) const
{
	const uam::AcpPendingUserInputState& pending = session.pending_user_input;
	if (pending.provider_input_json.empty()) return IProviderRuntime::OnAcpBuildUserInputResponse(session, answers);
	std::string error;
	return uam::acp_json_rpc::SuccessResponse(uam::acp_detail::StableStringToJsonRpcId(pending.request_id_json),
	    uam::codex::elicitation::Answer(nlohmann::json::parse(pending.provider_input_json, nullptr, false), answers, error)
	        .value_or(uam::codex::elicitation::Result(uam::acp_permissions::kCancelDecision)));
}

bool CodexCliProviderRuntime::PrepareAcpUserInputResponse(uam::AppState&, uam::AcpSessionState& session, ChatSession&,
    const std::map<std::string, std::vector<std::string>>& answers, nlohmann::json&, std::string* error_out) const
{
	const uam::AcpPendingUserInputState& pending = session.pending_user_input;
	if (pending.provider_input_json.empty()) return true;
	std::string error;
	if (uam::codex::elicitation::Answer(nlohmann::json::parse(pending.provider_input_json, nullptr, false), answers, error)) return true;
	if (error_out != nullptr) *error_out = error;
	return false;
}

bool CodexCliProviderRuntime::OnAcpTryAutoApprove(uam::AcpSessionState& session, const ChatSession& chat,
    std::string* error_out) const
{
	(void)session;
	(void)chat;
	(void)error_out;
	return false;
}

std::string CodexCliProviderRuntime::OnAcpMapApprovalModeId(const std::string& mode_id) const
{
	return mode_id;
}

const IProviderRuntime& GetCodexCliProviderRuntime()
{
	static const CodexCliProviderRuntime runtime;
	return runtime;
}
