#pragma once
#include "common/config/host_scoped_settings.h"


#include "app/agent_definition_service.h"
#include "app/markdown_store_service.h"
#include "app/memory_service.h"
#include "common/provider/provider_setup.h"
#include "common/provider/provider_setup_copies.h"
#include "common/provider/gemini_options.h"
#include "common/config/central_provider_configuration.h"
#include "common/config/execution_host_config.h"
#include "common/models/app_models.h"
#include "common/state/app_state.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/utils/diagnostic_log.h"

namespace uam
{
	struct ProviderConfigurationBundle
	{
		nlohmann::json manifest;
		std::map<std::string, std::string> files;
		std::filesystem::path local_directory;
	};

	inline std::string CheckedProviderConfigurationVersion(const AppState& app, std::string_view provider, const ExecutionHost& host)
	{
		const std::unordered_map<std::string, CliProviderVersionState>::const_iterator version = app.runtime_cli_versions_by_provider_id.find(CliProviderVersionStateKey(provider, host.id));
		return version != app.runtime_cli_versions_by_provider_id.end() && version->second.checked && version->second.supported &&
		       execution_hosts::SameConnection(version->second.execution_host, host) ? version->second.installed_version : std::string{};
	}

	inline bool ShouldEnableOpenCodeV1ProgressiveMcp(const CentralProviderConfiguration& configuration, std::string_view provider, std::string_view host, std::string_view checked_version)
	{
		// Only fixture-verified versions; extend after discovery and permission checks pass.
		return provider_ids::IsCliProviderAliasOf(provider, provider_ids::kOpenCodeCli) &&
		    central_configuration::OpenCodeProgressiveMcpEnabled(configuration, host) &&
		    (checked_version == "1.17.20" || checked_version == "1.18.35");
	}

	inline bool CompileProviderConfiguration(const std::filesystem::path& data_root, const AppSettings& settings,
	    const ChatSession& chat, const ExecutionHost& host, const std::filesystem::path& workspace,
	    ProviderConfigurationBundle& bundle, std::string& error, const std::string* selected_agent_instructions,
	    std::string_view checked_provider_version, bool require_session_mcp_configuration, bool host_instructions_in_prompt)
	{
		bundle = {};
		// Source workspace settings follow isolated worktrees; the active workspace can override them.
		std::vector<McpServerConfiguration> candidates = host_scoped_settings::McpServers(settings, host.id);
		for (McpServerConfiguration& server : candidates) server.enabled = central_configuration::McpEnabled(settings.central_provider_configuration, chat.provider_id, host.id, server.id, server.enabled);
		if (!chat.workspace_source_directory.empty() && chat.workspace_source_directory != uam::paths::Utf8PathString(workspace))
		{
			std::stable_partition(candidates.begin(), candidates.end(), [&](const McpServerConfiguration& server)
			{
				return !server.workspace_directory.empty() && mcp_server_config::WorkspaceKey(server.workspace_directory) == mcp_server_config::WorkspaceKey(chat.workspace_source_directory);
			});
			for (McpServerConfiguration& server : candidates)
				if (!server.workspace_directory.empty() && mcp_server_config::WorkspaceKey(server.workspace_directory) == mcp_server_config::WorkspaceKey(chat.workspace_source_directory))
					server.workspace_directory = uam::paths::Utf8PathString(workspace);
		}
		const std::vector<McpServerConfiguration> selected_servers = mcp_server_config::SelectForWorkspace(
		    candidates, uam::paths::Utf8PathString(workspace), host.id);
		CentralProviderConfiguration configuration = settings.central_provider_configuration;
		configuration.enabled = central_configuration::McpEnabled(configuration, chat.provider_id, host.id, "shared-setup", configuration.enabled);
		const bool open_code_discovery = ShouldEnableOpenCodeV1ProgressiveMcp(configuration, chat.provider_id, host.id, checked_provider_version);
		// The disabled per-server deadline metadata shape is source-checked only for this native version.
		const bool open_code_uam_control_deadline = provider_ids::IsCliProviderAliasOf(chat.provider_id, provider_ids::kOpenCodeCli) &&
		    checked_provider_version == "1.19.3" && !chat.uam_control_explicitly_disabled &&
		    central_configuration::McpEnabled(configuration, chat.provider_id, host.id, "uam-mcp", chat.uam_control_enabled);
		const bool claude_fast_override = provider_ids::IsCliProviderAliasOf(chat.provider_id, provider_ids::kClaudeCli) &&
		    (chat.service_tier == "fast" || chat.service_tier_explicit);
		// Launch gates admit an empty version only after a failed local check; named levels are version-scoped, so that launch uses Default.
		const bool gemini_thinking_override = provider_ids::IsCliProviderAliasOf(chat.provider_id, provider_ids::kGeminiCli) && !chat.reasoning_effort.empty() && !checked_provider_version.empty();
		if (gemini_thinking_override && !gemini::SupportsReasoningEffort(chat.model_id, chat.reasoning_effort, checked_provider_version))
		{ error = "The selected Gemini model and checked executing-host CLI version do not support that thinking level; select Default or refresh the host CLI version."; return false; }
		// OpenCode's own provider request timeout follows UAM's turn timeout so it cannot end the turn first.
		// ponytail: only the launch model's provider; a mid-session switch to another provider keeps its own limit until relaunch.
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
		const std::string open_code_model_provider = provider_ids::IsCliProviderAliasOf(chat.provider_id, provider_ids::kOpenCodeCli)
		    ? provider_setup::OpenCodeModelProviderId(chat.model_id) : std::string{};
		// Only a value that raises OpenCode's built-in default is sent, so the launch records exactly what OpenCode received.
		const bool open_code_request_timeout = !open_code_model_provider.empty() &&
		    static_cast<std::int64_t>(settings.active_turn_inactivity_timeout_seconds) * 1000 > provider_setup::kOpenCodeDefaultRequestTimeoutMilliseconds;
#else
		constexpr bool open_code_request_timeout = false;
#endif
		// Launch configuration is the only channel for host instructions, so every route on this process has them.
		const bool host_instructions = execution_hosts::HasInstructions(host) && !host_instructions_in_prompt;
		if (!configuration.enabled && selected_servers.empty() && !open_code_discovery && !open_code_uam_control_deadline && !open_code_request_timeout && !claude_fast_override && !gemini_thinking_override && !require_session_mcp_configuration && !host_instructions) return true;
		if (host.instruction_text && host.instruction_text->size() > execution_hosts::kMaxInstructionTextBytes)
		{ error = "Host instruction text exceeds 256 KiB."; return false; }
		std::set<std::string> executable_files;
		bool memory_resources_added = false;
		std::size_t memory_instruction_size = 0;
		if (configuration.enabled)
		{
			std::size_t resource_bytes = configuration.instructions.size();
			std::string instructions = configuration.instructions;
			for (const std::string& source : configuration.instruction_files)
			{
				std::string bytes;
				if (!provider_setup::ReadFile(uam::paths::PathFromUtf8(source), bytes, error, {}, provider_setup::kSharedInstructionFile)) return false;
				resource_bytes += bytes.size();
				if (resource_bytes > provider_setup::kMaxFileBytes) { error = "Central instructions exceed 2 MiB."; return false; }
				instructions += "\n\n" + bytes;
			}
			AgentDefinitionCatalog catalog = AgentDefinitionService::Load(data_root, host.transport == "ssh" ? std::filesystem::path{} : workspace);
			std::vector<AgentDefinition>::const_iterator selected = std::find_if(catalog.definitions.begin(), catalog.definitions.end(), [&](const AgentDefinition& agent) { return agent.id == chat.uam_agent_id; });
			// Worktrees may not carry workspace agent files from their source workspace.
			// Reload from that source only when needed, so its normal definition validation still applies.
			if (selected == catalog.definitions.end() && host.transport != "ssh" &&
			    !chat.workspace_source_directory.empty() &&
			    mcp_server_config::WorkspaceKey(chat.workspace_source_directory) != mcp_server_config::WorkspaceKey(uam::paths::Utf8PathString(workspace)))
			{
				catalog = AgentDefinitionService::Load(data_root, uam::paths::PathFromUtf8(chat.workspace_source_directory));
				selected = std::find_if(catalog.definitions.begin(), catalog.definitions.end(), [&](const AgentDefinition& agent) { return agent.id == chat.uam_agent_id; });
			}
			if (selected == catalog.definitions.end()) { error = AgentDefinitionService::UnavailableMessage(catalog, data_root, chat.uam_agent_id); return false; }
			instructions += "\n\n" + (selected_agent_instructions ? *selected_agent_instructions : selected->instructions);
			instructions += "\n\nUAM agent definitions are available below. Delegate through UAM tools only when permitted by the selected agent.\n";
			for (const AgentDefinition& agent : catalog.definitions)
			{
				// Install built-ins, the chat's agent and the agents chosen in Central Setup.
				if (!agent.built_in && agent.id != selected->id &&
				    std::find(configuration.default_agents.begin(), configuration.default_agents.end(), agent.id) == configuration.default_agents.end()) continue;
				const std::string name = "agents/" + agent.id + ".md";
				if (!provider_setup::SafeRelativePath(name)) { error = "An agent id cannot be installed safely."; return false; }
				bundle.files[name] = selected_agent_instructions && agent.id == selected->id ? *selected_agent_instructions
				    : agent.built_in || agent.markdown_snapshot.empty() ? agent.instructions : agent.markdown_snapshot;
				instructions += "- " + agent.id + ": __UAM_RESOURCE_ROOT__/" + name + "\n";
			}
			instructions += "\nAvailable skills: read the skill's SKILL.md before using it. Relative script and reference paths resolve inside that skill directory.\n";
			std::set<std::string> skill_names;
			for (const std::string& source : configuration.skill_directories)
			{
				const std::filesystem::path root = uam::paths::PathFromUtf8(source);
				std::error_code ec;
				if (!provider_setup::NoSymlinks(root) || !std::filesystem::is_directory(root, ec) || ec)
				{ error = provider_setup::PathProblem(root, provider_setup::kSharedSkillFolder, {}, true); return false; }
				std::vector<std::filesystem::path> skills;
				// A folder without SKILL.md is skipped; one that cannot be inspected stops the launch instead of losing its skill.
				std::error_code entry_error;
				const auto holds_skill = [&](const std::filesystem::path& folder)
				{
					const bool found = std::filesystem::is_directory(folder, entry_error) && std::filesystem::is_regular_file(folder / "SKILL.md", entry_error);
					if (!entry_error || entry_error == std::errc::no_such_file_or_directory || entry_error == std::errc::not_a_directory) return found;
					error = provider_setup::PathProblem(folder / "SKILL.md", provider_setup::kSharedSkillFile, {}, false, entry_error);
					return false;
				};
				error.clear();
				if (holds_skill(root)) skills.push_back(root);
				else
				{
					for (std::filesystem::directory_iterator it(root, ec), end; error.empty() && !ec && it != end; it.increment(ec))
						if (holds_skill(it->path())) skills.push_back(it->path());
					if (!error.empty()) return false;
					if (ec) { error = provider_setup::PathProblem(root, provider_setup::kSharedSkillFolder, {}, true, ec); return false; }
				}
				for (const std::filesystem::path& skill : skills)
				{
					const std::string name = uam::paths::Utf8PathString(skill.filename());
					if (!skill_names.insert(name).second) { error = "Central skill folders contain the same skill name: " + name; return false; }
					instructions += "- " + name + ": __UAM_RESOURCE_ROOT__/skills/" + name + "/SKILL.md\n";
					for (std::filesystem::recursive_directory_iterator it(skill, ec), end; !ec && it != end; it.increment(ec))
					{
						const std::filesystem::directory_entry& entry = *it;
						if (entry.is_symlink(entry_error)) { error = provider_setup::PathProblem(entry.path(), provider_setup::kSharedSkillFile); return false; }
						if (entry.is_directory(entry_error)) continue;
						const std::string destination = "skills/" + name + "/" + uam::paths::PortablePathString(entry.path().lexically_relative(skill));
						if (!provider_setup::SafeRelativePath(destination) || bundle.files.size() >= provider_setup::kMaxFiles)
						{ error = "Central skill assets contain an invalid path or too many files."; return false; }
						std::string bytes;
						if (!provider_setup::ReadFile(entry.path(), bytes, error, {}, provider_setup::kSharedSkillFile)) return false;
						resource_bytes += bytes.size();
						if (resource_bytes > provider_setup::kMaxBundleBytes) { error = "Central resources exceed 32 MiB."; return false; }
						bundle.files[destination] = std::move(bytes);
						if ((entry.status(entry_error).permissions() & (std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec)) != std::filesystem::perms::none) executable_files.insert(destination);
					}
					if (ec) { error = provider_setup::PathProblem(skill, provider_setup::kSharedSkillFolder, {}, true, ec); return false; }
				}
			}
			if (!settings.markdown_store_directory.empty())
			{
				const std::vector<MarkdownStoreService::Entry> entries = MarkdownStoreService::ListEntries(MarkdownStoreService::NormalizeRoot(settings.markdown_store_directory), &error);
				if (!error.empty()) return false;
				for (const MarkdownStoreService::Entry& entry : entries)
				{
					const std::string name = entry.command_name;
					if (!provider_setup::SafeRelativePath(name) || name.find('/') != std::string::npos) { error = "A library skill name cannot be installed safely."; return false; }
					// Library skills install only when chosen as defaults or listed by the selected agent.
					if (std::find(configuration.default_skills.begin(), configuration.default_skills.end(), name) == configuration.default_skills.end() &&
					    std::find(selected->skills.begin(), selected->skills.end(), name) == selected->skills.end()) continue;
					if (!skill_names.insert(name).second) continue;
					instructions += "- " + name + ": __UAM_RESOURCE_ROOT__/skills/" + name + "/SKILL.md\n";
					resource_bytes += entry.body.size();
					if (resource_bytes > provider_setup::kMaxBundleBytes) { error = "Central resources exceed 32 MiB."; return false; }
					bundle.files["skills/" + name + "/SKILL.md"] = entry.body;
					const std::filesystem::path source = uam::paths::PathFromUtf8(entry.source_path);
					std::error_code ec;
					std::error_code entry_error;
					if (source.filename() != "SKILL.md") continue;
					if (!std::filesystem::is_regular_file(source, entry_error))
					{
						if (!entry_error || entry_error == std::errc::no_such_file_or_directory) continue;
						error = provider_setup::PathProblem(source, provider_setup::kLibrarySkillFile, {}, false, entry_error);
						return false;
					}
					for (std::filesystem::recursive_directory_iterator it(source.parent_path(), ec), end; !ec && it != end; it.increment(ec))
					{
						const std::filesystem::directory_entry& asset = *it;
						if (asset.is_symlink(entry_error)) { error = provider_setup::PathProblem(asset.path(), provider_setup::kLibrarySkillFile); return false; }
						if (asset.is_directory(entry_error) || asset.path() == source) continue;
						const std::string destination = "skills/" + name + "/" + uam::paths::PortablePathString(asset.path().lexically_relative(source.parent_path()));
						if (!provider_setup::SafeRelativePath(destination) || bundle.files.size() >= provider_setup::kMaxFiles) { error = "An imported skill contains invalid paths or too many assets."; return false; }
						std::string bytes;
						if (!provider_setup::ReadFile(asset.path(), bytes, error, {}, provider_setup::kLibrarySkillFile)) return false;
						resource_bytes += bytes.size();
						if (resource_bytes > provider_setup::kMaxBundleBytes) { error = "Central resources exceed 32 MiB."; return false; }
						bundle.files[destination] = std::move(bytes);
						if ((asset.status(entry_error).permissions() & (std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec)) != std::filesystem::perms::none) executable_files.insert(destination);
					}
					if (ec) { error = provider_setup::PathProblem(source.parent_path(), provider_setup::kLibrarySkillFolder, {}, true, ec); return false; }
				}
			}
			if (!host_instructions_in_prompt && host.instruction_text && !host.instruction_text->empty()) instructions += "\n\n" + *host.instruction_text;
			// Instruction files are the user's own; text that is not UTF-8 must still reach a provider that takes JSON.
			instructions = strings::ReplaceInvalidUtf8(std::move(instructions));
			if (instructions.size() > provider_setup::kMaxFileBytes)
			{ error = "Combined provider instructions exceed 2 MiB."; return false; }
			bundle.files["AGENTS.md"] = std::move(instructions);
			if (host.id == execution_hosts::kLocalHostId)
			{
				std::string& agent_instructions = bundle.files["AGENTS.md"];
				const std::string memory_reference = "\nMemory details: __UAM_RESOURCE_ROOT__/memory/index.md (paths are relative to the index).\n";
				if (agent_instructions.size() <= provider_setup::kMaxFileBytes - memory_reference.size())
				{
					agent_instructions += memory_reference;
					std::string memory_error;
					if (!MemoryService::BuildRecallResources(data_root, settings, chat, workspace, bundle.files, memory_error) || !bundle.files.contains("memory/index.md"))
						agent_instructions.resize(agent_instructions.size() - memory_reference.size());
					else
					{
						memory_resources_added = true;
						memory_instruction_size = agent_instructions.size() - memory_reference.size();
					}
					if (!memory_error.empty()) diagnostics::Write("[Memory] Detail resources unavailable; retaining bounded recall: " + memory_error);
				}
			}
		}
		// Central Setup off carries only the host's own text: no central resources, agents or workspace AGENTS.md.
		else if (host_instructions) bundle.files["AGENTS.md"] = host.instruction_text.value_or(std::string{});
		std::vector<McpServerConfiguration> servers;
		for (McpServerConfiguration server : selected_servers)
		{
			if (!server.enabled || (!server.execution_host_id.empty() && server.execution_host_id != host.id)) continue;
			if (!server.workspace_directory.empty() && mcp_server_config::WorkspaceKey(server.workspace_directory) != mcp_server_config::WorkspaceKey(uam::paths::Utf8PathString(workspace))) continue;
			server.execution_host_id.clear();
			server.workspace_directory.clear();
			servers.push_back(std::move(server));
		}
		bundle.manifest = {{"format", 1}, {"mcpOnly", !configuration.enabled && !host_instructions}, {"files", nlohmann::json::object()},
		    {"hostInstructionFile", ((configuration.enabled && !host_instructions_in_prompt) || host_instructions) && !host.instruction_text ? host.instruction_file : ""}, {"mcpServers", mcp_server_config::Serialize(servers)}};
		if (!configuration.enabled && host_instructions) bundle.manifest["hostInstructionsOnly"] = true;
		// Format 1 helpers predating this optional hint retain their ordinary eager MCP discovery.
		if (open_code_discovery) bundle.manifest["openCodeCodeMode"] = true;
		if (open_code_uam_control_deadline) bundle.manifest["openCodeUamControlDeadline"] = true;
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
		if (open_code_request_timeout)
			bundle.manifest["openCodeRequestTimeout"] = {{"provider", open_code_model_provider}, {"milliseconds", static_cast<std::int64_t>(settings.active_turn_inactivity_timeout_seconds) * 1000}};
#endif
		// The host resolves expert --settings paths; only the requested override crosses SSH.
		if (claude_fast_override) bundle.manifest["claudeTerminalFastMode"] = chat.service_tier == "fast";
		if (gemini_thinking_override) bundle.manifest["geminiThinking"] = {{"model", chat.model_id}, {"effort", chat.reasoning_effort}, {"cliVersion", checked_provider_version}};
		for (const auto& [name, bytes] : bundle.files)
			bundle.manifest["files"][name] = {{"size", bytes.size()}, {"digest", provider_setup::Digest(bytes)}, {"executable", executable_files.contains(name)}};
		// Memories of different workspaces can share a file name; deleting one removes only its own copies.
		if (std::ranges::any_of(bundle.files, [](const std::pair<const std::string, std::string>& file) { return file.first.starts_with("memory/workspace/"); }))
			bundle.manifest["memoryWorkspace"] = strings::ReplaceInvalidUtf8(uam::paths::Utf8PathString(uam::paths::NormalizeExistingPath(MemoryService::LocalMemoryRoot(workspace))));
		std::string memory_manifest_error;
		if (memory_resources_added && !provider_setup::ValidateManifest(bundle.manifest, memory_manifest_error))
		{
			// Optional memory must not turn an otherwise valid launch into a manifest-limit failure.
			bundle.manifest.erase("memoryWorkspace");
			for (std::map<std::string, std::string>::iterator file = bundle.files.begin(); file != bundle.files.end();)
			{
				if (!file->first.starts_with("memory/")) { ++file; continue; }
				bundle.manifest["files"].erase(file->first);
				file = bundle.files.erase(file);
			}
			std::string& agent_instructions = bundle.files["AGENTS.md"];
			agent_instructions.resize(memory_instruction_size);
			bundle.manifest["files"]["AGENTS.md"] = {{"size", agent_instructions.size()}, {"digest", provider_setup::Digest(agent_instructions)}, {"executable", false}};
			diagnostics::Write("[Memory] Detail resources unavailable; retaining bounded recall: " + memory_manifest_error);
		}
		if (provider_ids::IsCliProviderAliasOf(chat.provider_id, provider_ids::kOpenCodeCli))
		{
			// Compaction-headroom reports need UAM's own fixed setup overhead per launch; no URLs, headers or file bodies.
			std::string names;
			for (const McpServerConfiguration& server : servers) names += (names.empty() ? "" : ",") + server.id;
			const auto instructions = bundle.files.find("AGENTS.md");
			diagnostics::Write("[OpenCode setup] host=" + host.id + " version=" + (checked_provider_version.empty() ? std::string("unchecked") : std::string(checked_provider_version)) +
			    " progressiveMcp=" + (open_code_discovery ? "applied" : "not-applied") + " mcpServers=" + std::to_string(servers.size()) + " [" + names + "]" +
			    " instructionsBytes=" + std::to_string(instructions == bundle.files.end() ? 0 : instructions->second.size()));
		}
		bundle.local_directory = provider_setup_copies::Root(data_root) / provider_setup::Digest(bundle.manifest.dump());
		// Deleting a memory shortens the index in this copy; if the same memory is saved again, the full index is installed again.
		if (const auto index = bundle.files.find("memory/index.md"); index != bundle.files.end())
		{
			const std::filesystem::path installed = bundle.local_directory / "memory" / "index.md";
			std::string bytes;
			std::string read_error;
			std::error_code ec;
			if (uam::paths::PathExistsNoThrow(installed) && provider_setup::ReadFile(installed, bytes, read_error) && bytes != index->second) std::filesystem::remove(installed, ec);
		}
		std::vector<std::string> missing;
		if (!provider_setup::Prepare(bundle.local_directory, bundle.manifest, missing, error)) return false;
		// Marks the copy as used now, so upkeep never takes one that this launch is about to run with.
		std::error_code used_error;
		std::filesystem::last_write_time(bundle.local_directory / "owner.json", std::filesystem::file_time_type::clock::now(), used_error);
		// Prepare fully verified the existing bundle directory; each install still checks every component below it.
		for (const std::string& name : missing)
		{
			const std::filesystem::path target = bundle.local_directory / uam::paths::PathFromUtf8(name);
			std::error_code ec;
			std::filesystem::create_directories(target.parent_path(), ec);
			if (ec || !provider_setup::WriteRuntimeFile(target, bundle.files.at(name), error, false, bundle.local_directory))
			{
				if (ec) error = provider_setup::SetupWriteProblem(target.parent_path(), ec);
				uam::diagnostics::Write("[central-config] " + error);
				return false;
			}
		}
		return true;
	}

	/// <summary>Compile native launch resources; preserve the queued agent instructions when supplied. SSH receives bytes and unresolved secret references.</summary>
	/// <param name="setup_copy">Keeps upkeep out of the installed copy until the caller has applied it; pass it wherever the copy is applied on this computer.</param>
	inline bool PrepareProviderConfiguration(const std::filesystem::path& data_root, const AppSettings& settings,
	    const ChatSession& chat, const ExecutionHost& host, const std::filesystem::path& workspace,
	    ProviderConfigurationBundle& bundle, std::string& error, const std::string* selected_agent_instructions = nullptr,
	    std::string_view checked_provider_version = {}, bool require_session_mcp_configuration = false, bool host_instructions_in_prompt = false,
	    std::shared_lock<std::shared_mutex>* setup_copy = nullptr)
	{
		std::shared_lock<std::shared_mutex> lock(provider_setup_copies::Mutex());
		bool prepared = false;
		// One unusable resource stops this launch with its reason; an escaped exception would also hold up every other chat.
		try
		{
			prepared = CompileProviderConfiguration(data_root, settings, chat, host, workspace, bundle, error, selected_agent_instructions,
			    checked_provider_version, require_session_mcp_configuration, host_instructions_in_prompt);
		}
		catch (const std::exception& exception)
		{
			diagnostics::Write("[central-config] Setup preparation failed: " + provider_setup::ValidText(exception.what()));
			error = "The provider's setup could not be prepared because one of its files has a name or text UAM cannot use.";
		}
		if (prepared && setup_copy != nullptr) *setup_copy = std::move(lock);
		return prepared;
	}
}
