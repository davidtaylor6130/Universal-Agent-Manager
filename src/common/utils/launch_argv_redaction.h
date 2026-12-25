#pragma once

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace uam::launch_argv
{
	inline constexpr std::string_view kRedacted = "[private configuration]";

	/// <summary>One provider launch argument as diagnostics and error text may show it: unchanged, or with the private
	/// part replaced by a fixed marker.</summary>
	/// <remarks>Codex -c overrides carry instructions, header variable maps and MCP server commands, arguments and URLs; the
	/// server and field stay visible, and env_vars lists names only because MCP env values reach Codex through its
	/// environment. Claude --settings can carry auth keys (env, apiKeyHelper) copied from the user's settings, and inline
	/// MCP JSON the same server details. A multi-line argument is a prompt, and a remote terminal's spec holds a whole
	/// launch.</remarks>
	inline std::string RedactedArgument(const std::vector<std::string>& argv, std::size_t index)
	{
		const std::string_view argument = argv[index];
		const std::string_view option = index > 0 ? std::string_view(argv[index - 1]) : std::string_view{};
		for (const std::string_view name : std::initializer_list<std::string_view>{"--settings", "--append-system-prompt", "--append-subagent-system-prompt", "--system-prompt", "--prompt", "--prompt-interactive"})
			if (option == name || (argument.starts_with(name) && argument.substr(name.size()).starts_with('='))) return std::string(kRedacted);
		// -p is also a profile or a port, neither of which holds a space.
		if (argument.find("instructions=") != std::string_view::npos || argument.find('\n') != std::string_view::npos ||
		    (option == "-p" && argument.find(' ') != std::string_view::npos) ||
		    ((option == "--mcp-config" || option == "--additional-mcp-config") && argument.starts_with('{')))
			return std::string(kRedacted);
		constexpr std::string_view servers = "mcp_servers.";
		if (const std::size_t server = argument.find(servers); server != std::string_view::npos)
		{
			const std::size_t field = argument.find('.', server + servers.size());
			const std::size_t value = argument.find('=', server);
			if (field == std::string_view::npos || value == std::string_view::npos || field > value || argument.rfind(servers) != server) return std::string(kRedacted);
			const std::string_view setting = argument.substr(field + 1, value - field - 1);
			if (setting == "enabled" || setting == "env_vars" || setting == "default_tools_approval_mode") return std::string(argument);
			return std::string(argument.substr(0, value + 1)) + std::string(kRedacted);
		}
		if (argument.find(".env.") != std::string_view::npos || argument.find(".env=") != std::string_view::npos ||
		    argument.find("http_headers") != std::string_view::npos)
			return std::string(kRedacted);
		constexpr std::string_view terminal = " terminal ";
		if (const std::size_t runner = argument.find("/uam-runner"); runner != std::string_view::npos)
			if (const std::size_t spec = argument.find(terminal, runner); spec != std::string_view::npos && !argument.substr(spec + terminal.size()).starts_with("--"))
				return std::string(argument.substr(0, spec + terminal.size())) + std::string(kRedacted);
		return std::string(argument);
	}

	/// <summary>A copy of argv with the private part of each argument replaced by a fixed marker.</summary>
	inline std::vector<std::string> Redacted(const std::vector<std::string>& argv)
	{
		std::vector<std::string> redacted;
		redacted.reserve(argv.size());
		for (std::size_t index = 0; index < argv.size(); ++index) redacted.push_back(RedactedArgument(argv, index));
		return redacted;
	}
}
