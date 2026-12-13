#pragma once

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// The user-configured Custom ACP agents (#523): best-effort agents that UAM starts from a command, an argument list
/// and environment pairs saved in Settings. Any number can be configured; each has a stable id, a name, an icon from
/// a fixed built-in set and its own launch approval. The configuration is read only from UAM's own data folder,
/// never from a repository or chat, and each agent is launched with an argument array, never through a shell. A
/// changed launch must be allowed again in Settings, where the exact command is shown, before it can start; allowing
/// or changing one agent never affects another. Each chat records which agent it uses.
namespace uam::custom_acp
{
	inline constexpr std::string_view kDefaultDisplayName = "Custom ACP agent";
	inline constexpr std::string_view kConfigFileName = "custom-acp-agent.json";
	inline constexpr std::size_t kMaxDisplayNameBytes = 320; // 80 characters of up to four UTF-8 bytes each.
	inline constexpr std::size_t kMaxCommandBytes = 4096;
	inline constexpr std::size_t kMaxArgumentCount = 64;
	inline constexpr std::size_t kMaxArgumentBytes = 4096;
	inline constexpr std::size_t kMaxEnvironmentCount = 64;
	inline constexpr std::size_t kMaxEnvironmentNameBytes = 128;
	inline constexpr std::size_t kMaxEnvironmentValueBytes = 8192;
	inline constexpr std::size_t kMaxAgentIdBytes = 64;
	/// The id the single agent saved by earlier builds receives when it moves into the list.
	inline constexpr std::string_view kMigratedAgentId = "agent-1";
	/// Icons are chosen from this fixed set, which the Settings and chat pickers draw from their own icon library;
	/// no file or URL icon is ever loaded.
	inline constexpr std::array<std::string_view, 8> kBuiltInIcons = {"bot", "terminal", "sparkles", "zap", "box", "flask", "code", "globe"};
	inline constexpr std::string_view kDefaultIcon = "bot";

	struct EnvironmentVariable
	{
		std::string name;
		std::string value;
		bool operator==(const EnvironmentVariable&) const = default;
	};

	struct AgentConfig
	{
		/// Stable for the agent's lifetime and never reused, so a chat that names a removed agent fails clearly.
		std::string id;
		std::string display_name;
		/// One of kBuiltInIcons.
		std::string icon = std::string(kDefaultIcon);
		std::string command;
		std::vector<std::string> arguments;
		std::vector<EnvironmentVariable> environment;
		/// The launch fingerprint the user allowed in Settings after seeing the exact command; empty until then.
		std::string approved_fingerprint;
		/// The full path the command resolved to when it was allowed. A launch that would start another program,
		/// for example after PATH changed, needs a new approval.
		std::string approved_executable;
		bool operator==(const AgentConfig&) const = default;
	};

	/// <summary>True when `icon` is one of the built-in icons.</summary>
	bool IsBuiltInIcon(std::string_view icon);
	/// <summary>The trimmed display name, or the default name when none is set.</summary>
	std::string DisplayName(const AgentConfig& config);
	/// <summary>True when a command is set.</summary>
	bool IsConfigured(const AgentConfig& config);
	/// <summary>One plain line describing why the configuration cannot be saved, or empty when it can.</summary>
	std::string ValidationError(const AgentConfig& config);
	/// <summary>Trims the name and command; arguments and environment values are kept exactly as typed.</summary>
	AgentConfig Normalized(AgentConfig config);

	/// <summary>The argument array UAM launches: the command followed by each argument, one element each.</summary>
	std::vector<std::string> LaunchArgv(const AgentConfig& config);
	/// <summary>The environment pairs UAM adds to the agent process.</summary>
	std::vector<std::pair<std::string, std::string>> LaunchEnvironment(const AgentConfig& config);
	/// <summary>The exact command for people to read before the first launch. Quoting here is for display only; the
	/// agent is never started from this text.</summary>
	std::string DisplayCommand(const AgentConfig& config);
	/// <summary>Identifies the command, arguments and environment, so any change needs a new approval.</summary>
	std::string LaunchFingerprint(const AgentConfig& config);
	/// <summary>True when the current command, arguments and environment are the ones the user allowed. The program
	/// they resolve to is checked again at launch against `approved_executable`.</summary>
	bool IsApproved(const AgentConfig& config);
	/// <summary>Keeps an earlier approval only when the launch it covered is unchanged.</summary>
	AgentConfig WithApprovalCarriedOver(AgentConfig next, const AgentConfig& previous);
	/// <summary>Carries each agent's approval over from the agent with the same id in `previous`, and only from it.</summary>
	std::vector<AgentConfig> WithApprovalsCarriedOver(std::vector<AgentConfig> next, const std::vector<AgentConfig>& previous);
	/// <summary>Records that the user allowed agent `id` after seeing the command with `shown_fingerprint` and the
	/// program `program`. Only that agent changes. Returns one plain line when it cannot be allowed.</summary>
	std::string Allow(std::vector<AgentConfig>& agents, std::string_view id, std::string_view shown_fingerprint, std::string_view program);

	/// <summary>Adds (empty or missing `id`) or replaces the agent a Settings form payload describes, carrying over only
	/// that agent's approval when its launch is unchanged; the other agents are untouched. Returns one plain line when the
	/// edit cannot be applied.</summary>
	std::string ApplyAgentEdit(const std::vector<AgentConfig>& previous, const nlohmann::json& payload, std::vector<AgentConfig>& next, std::string& saved_id);
	/// <summary>Removes agent `id`; returns false when there is none. Chats naming it keep the id and fail plainly.</summary>
	bool RemoveAgent(std::vector<AgentConfig>& agents, std::string_view id);
	/// <summary>Why a chat cannot switch to agent `agent_id`, or empty. A chat that has started (or whose saved history is
	/// not loaded) keeps its agent, since another agent cannot continue its session.</summary>
	std::string ChatAgentChangeRefusal(const std::vector<AgentConfig>& agents, std::string_view agent_id, bool chat_started);

	/// <summary>The agent with `id`, or null.</summary>
	const AgentConfig* FindAgent(const std::vector<AgentConfig>& agents, std::string_view id);
	/// <summary>A new random id not used by any of `agents`.</summary>
	std::string NewAgentId(const std::vector<AgentConfig>& agents);
	/// <summary>One plain line describing why the list cannot be saved, or empty when it can.</summary>
	std::string ListValidationError(const std::vector<AgentConfig>& agents);
	/// <summary>The agent a chat uses: the one it names. A chat that names none and has not started yet takes the first
	/// agent (the caller records that id on the chat before launching). A chat that names none but has already run is
	/// one from before several agents existed and uses only kMigratedAgentId, never another agent. Returns one plain
	/// line, naming the problem, when there is no such agent (for example it was removed).</summary>
	std::string ResolveChatAgent(const std::vector<AgentConfig>& agents, std::string_view chat_agent_id, bool chat_started, AgentConfig& out);

	nlohmann::json AgentToJson(const AgentConfig& config);
	nlohmann::json ToJson(const std::vector<AgentConfig>& agents);
	/// <summary>Parses the saved form; returns false with a one-line error for a malformed or invalid file. The single
	/// agent an earlier build saved becomes the only agent of the list, with id kMigratedAgentId; its approval is kept
	/// only when the launch it covered is unchanged.</summary>
	bool FromJson(const nlohmann::json& value, std::vector<AgentConfig>& out, std::string* error);

	std::filesystem::path ConfigPath(const std::filesystem::path& data_root);
	/// <summary>Reads the saved configuration. A missing file is an empty list.</summary>
	bool Load(const std::filesystem::path& data_root, std::vector<AgentConfig>& out, std::string* error);
	/// <summary>Atomically replaces the saved configuration.</summary>
	bool Save(const std::filesystem::path& data_root, const std::vector<AgentConfig>& agents, std::string* error);

	struct ExecutableSearch
	{
		std::vector<std::filesystem::path> directories;
		bool windows = false;
	};

	/// <summary>PATH from this process's environment. The app adds the platform's own extra folders (see the runtime).</summary>
	ExecutableSearch DefaultExecutableSearch();
	/// <summary>Resolves the command to an executable file. On failure returns an empty path and one plain line.
	/// Windows batch scripts (.cmd, .bat) are refused, because starting them runs a shell.</summary>
	std::filesystem::path ResolveExecutable(std::string_view command, const ExecutableSearch& search, std::string& error);
	/// <summary>Checks a launch before the process starts and fills the argument array with the resolved executable.
	/// Returns one plain line when the agent cannot start.</summary>
	std::string PrepareLaunch(const AgentConfig& config, const ExecutableSearch& search, bool remote, std::vector<std::string>& argv,
	    std::vector<std::pair<std::string, std::string>>& environment);

	/// <summary>The agents the app last loaded or saved, shared with the provider runtime.</summary>
	std::vector<AgentConfig> ActiveAgents();
	void SetActiveAgents(std::vector<AgentConfig> agents);
	/// <summary>Why the saved file could not be loaded at startup, until a save replaces it; empty otherwise.</summary>
	std::string ActiveLoadError();
	void SetActiveLoadError(std::string error);
} // namespace uam::custom_acp
