// Focused tests for the opt-in Custom ACP agents (#523): their Settings configuration (a list of agents, each with
// its own approval), the chat-to-agent choice, launch checks and a real
// stdio session with the scripted ACP agent in tests/fixtures/custom_acp_agent.py. Built without CEF or any
// provider, so it also runs where the desktop app cannot be built.
//
// Usage: uam_custom_acp_agent_tests <python3> <tests/fixtures/custom_acp_agent.py>
#include "common/paths/path_utils.h"
#include "common/provider/custom_acp_chat.h"
#include "common/provider/custom_acp_config.h"
#include "common/runtime/acp/acp_json_rpc.h"
#include "common/runtime/acp/acp_permissions.h"
#include "common/runtime/acp/acp_protocol_methods.h"
#include "common/runtime/acp/acp_request_defaults.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace
{
	using uam::custom_acp::AgentConfig;

	void Check(bool condition, const std::string& message)
	{
		if (!condition) throw std::runtime_error(message);
	}

	void CheckOneLine(const std::string& message, const std::string& context)
	{
		Check(!message.empty(), context + ": expected an error message");
		Check(message.find('\n') == std::string::npos && message.find('\r') == std::string::npos, context + ": error must be one line: " + message);
	}

	struct TempDirectory
	{
		std::filesystem::path path;
		TempDirectory()
		{
			const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
			path = std::filesystem::temp_directory_path() / ("uam-custom-acp-" + std::to_string(stamp));
			std::filesystem::create_directories(path);
		}
		~TempDirectory()
		{
			std::error_code ignored;
			std::filesystem::remove_all(path, ignored);
		}
	};

	void WriteFile(const std::filesystem::path& path, const std::string& text, bool executable)
	{
		std::ofstream(path, std::ios::binary) << text;
#if !defined(_WIN32)
		::chmod(path.c_str(), executable ? 0755 : 0644);
#else
		(void)executable;
#endif
	}

	AgentConfig SampleConfig()
	{
		AgentConfig config;
		config.id = "agent-sample";
		config.display_name = "  My agent  ";
		config.command = "  my-agent  ";
		config.arguments = {"--acp", "two words", "semi;colon $HOME `id`"};
		config.environment = {{"AGENT_TOKEN", "secret value"}, {"_DEBUG", "1"}};
		return config;
	}

	void ValidationCases()
	{
		AgentConfig config = uam::custom_acp::Normalized(SampleConfig());
		Check(config.display_name == "My agent" && config.command == "my-agent", "name and command are trimmed");
		Check(config.arguments[1] == "two words", "arguments are kept exactly as typed");
		Check(uam::custom_acp::ValidationError(config).empty(), "a normal configuration is valid");
		Check(uam::custom_acp::DisplayName(AgentConfig{}) == "Custom ACP agent", "an unnamed agent has the default name");
		Check(!uam::custom_acp::IsConfigured(AgentConfig{}), "an empty command is not configured");

		const auto invalid = [&](const std::function<void(AgentConfig&)>& change, const std::string& context)
		{
			AgentConfig changed = config;
			change(changed);
			CheckOneLine(uam::custom_acp::ValidationError(changed), context);
		};
		invalid([](AgentConfig& c) { c.environment.push_back({"1BAD", "x"}); }, "environment names start with a letter or underscore");
		invalid([](AgentConfig& c) { c.environment.push_back({"agent_token", "x"}); }, "environment names that differ only in case are duplicates");
		invalid([](AgentConfig& c) { c.environment[0].value = "a\nb"; }, "environment values are one line");
		invalid([](AgentConfig& c) { c.arguments.push_back("a\nb"); }, "each argument is one line");
		invalid([](AgentConfig& c) { c.arguments.push_back(std::string("a\0b", 3)); }, "arguments cannot hold NUL");
		invalid([](AgentConfig& c) { c.display_name = std::string(321, 'n'); }, "names are short");
		invalid([](AgentConfig& c) { c.arguments.push_back("a\tb"); }, "arguments cannot hold tabs or control characters");
		invalid([](AgentConfig& c) { c.arguments.push_back("safe\xE2\x80\xAEtxt.exe"); }, "arguments cannot hold direction-changing characters");
		invalid([](AgentConfig& c) { c.arguments.push_back("two\xC2\xA0words"); }, "arguments cannot hold a no-break space that looks like a separator");
		invalid([](AgentConfig& c) { c.command = "agent\xE2\x80\x8B"; }, "commands cannot hold zero-width characters");
		invalid([](AgentConfig& c) { c.arguments.push_back("a\xE2\x80\xA8" "b"); }, "arguments cannot hold a line separator");
		invalid([](AgentConfig& c) { c.arguments.push_back("a\xC2\x85" "b"); }, "arguments cannot hold C1 controls");
		invalid([](AgentConfig& c) { c.approved_fingerprint = "0123456789abcdef"; }, "an approval names the program it allowed");
		invalid([](AgentConfig& c) { c.command = "agent\n--flag"; }, "commands are one line");
		invalid([](AgentConfig& c) { c.arguments.assign(65, "x"); }, "argument count is bounded");
		invalid([](AgentConfig& c) { c.id.clear(); }, "every agent has an id");
		invalid([](AgentConfig& c) { c.id = "../other"; }, "ids are plain");
		invalid([](AgentConfig& c) { c.icon = "https://example.invalid/icon.png"; }, "icons come only from the built-in set");
		invalid([](AgentConfig& c) { c.icon = "/tmp/icon.png"; }, "icons are never files");
		for (const std::string_view icon : uam::custom_acp::kBuiltInIcons)
		{
			AgentConfig with_icon = config;
			with_icon.icon = std::string(icon);
			Check(uam::custom_acp::ValidationError(with_icon).empty(), "every built-in icon is accepted: " + std::string(icon));
		}

		const std::vector<AgentConfig> list{config};
		std::vector<AgentConfig> parsed;
		std::string error;
		Check(uam::custom_acp::FromJson(uam::custom_acp::ToJson(list), parsed, &error) && parsed == list, "the saved form round-trips");
		nlohmann::json wrong_version = uam::custom_acp::ToJson(list);
		wrong_version["version"] = 3;
		Check(!uam::custom_acp::FromJson(wrong_version, parsed, &error), "an unknown saved version is refused");
		CheckOneLine(error, "unknown version");
		nlohmann::json wrong_type = uam::custom_acp::ToJson(list);
		wrong_type["agents"][0]["arguments"] = "--acp";
		Check(!uam::custom_acp::FromJson(wrong_type, parsed, &error), "arguments must be a list");
		CheckOneLine(error, "argument list type");
		nlohmann::json duplicate = uam::custom_acp::ToJson(std::vector<AgentConfig>{config, config});
		Check(!uam::custom_acp::FromJson(duplicate, parsed, &error), "two agents cannot share an id");
		CheckOneLine(error, "duplicate id");
		nlohmann::json half_approval = uam::custom_acp::ToJson(list);
		half_approval["agents"][0]["approvedFingerprint"] = uam::custom_acp::LaunchFingerprint(config);
		half_approval["agents"][0].erase("approvedExecutable");
		Check(uam::custom_acp::FromJson(half_approval, parsed, &error) && parsed.size() == 1 && parsed[0].command == config.command && parsed[0].approved_fingerprint.empty(),
		    "a half-saved approval is dropped without losing the agent");
	}

	void ApprovalCases()
	{
		const AgentConfig config = uam::custom_acp::Normalized(SampleConfig());
		const std::string fingerprint = uam::custom_acp::LaunchFingerprint(config);
		Check(fingerprint.size() == 16, "fingerprints are 16 hex digits");
		const auto differs = [&](const std::function<void(AgentConfig&)>& change, const std::string& context)
		{
			AgentConfig changed = config;
			change(changed);
			Check(uam::custom_acp::LaunchFingerprint(changed) != fingerprint, context);
		};
		differs([](AgentConfig& c) { c.command = "other-agent"; }, "a new command needs a new approval");
		differs([](AgentConfig& c) { c.arguments.push_back("--yolo"); }, "a new argument needs a new approval");
		differs([](AgentConfig& c) { c.arguments = {"--acp two words", "semi;colon $HOME `id`"}; }, "argument boundaries are part of the approval");
		differs([](AgentConfig& c) { c.environment[0].value = "other"; }, "a new environment value needs a new approval");
		differs([](AgentConfig& c) { c.environment[1].name = "_TRACE"; }, "a new environment name needs a new approval");
		AgentConfig renamed = config;
		renamed.display_name = "Renamed";
		Check(uam::custom_acp::LaunchFingerprint(renamed) == fingerprint, "renaming does not change what launches");

		AgentConfig approved = config;
		Check(!uam::custom_acp::IsApproved(approved), "a new configuration is not allowed yet");
		approved.approved_fingerprint = fingerprint;
		approved.approved_executable = "/usr/bin/my-agent";
		Check(uam::custom_acp::IsApproved(approved), "the shown launch is allowed");
		Check(uam::custom_acp::IsApproved(uam::custom_acp::WithApprovalCarriedOver(renamed, approved)), "renaming keeps the approval");
		AgentConfig changed = config;
		changed.arguments.push_back("--extra");
		Check(!uam::custom_acp::IsApproved(uam::custom_acp::WithApprovalCarriedOver(changed, approved)), "changing the launch drops the approval");
		Check(uam::custom_acp::WithApprovalCarriedOver(changed, approved).approved_fingerprint.empty() &&
		    uam::custom_acp::WithApprovalCarriedOver(changed, approved).approved_executable.empty(), "a dropped approval is cleared");
		Check(uam::custom_acp::WithApprovalCarriedOver(renamed, approved).approved_executable == "/usr/bin/my-agent", "a kept approval keeps its program");

		Check(uam::custom_acp::DisplayCommand(config) == "my-agent --acp \"two words\" \"semi;colon \\$HOME \\`id\\`\"",
		    "the displayed command shows each argument's boundaries: " + uam::custom_acp::DisplayCommand(config));
	}

	void StorageCases()
	{
		TempDirectory root;
		std::vector<AgentConfig> loaded{SampleConfig()};
		std::string error;
		Check(uam::custom_acp::Load(root.path, loaded, &error) && loaded.empty(), "a missing file is an empty list");
		AgentConfig config = uam::custom_acp::Normalized(SampleConfig());
		config.approved_fingerprint = uam::custom_acp::LaunchFingerprint(config);
		config.approved_executable = "/usr/local/bin/my-agent";
		Check(uam::custom_acp::Save(root.path, {config}, &error), "the configuration saves: " + error);
		Check(uam::custom_acp::Load(root.path, loaded, &error) && loaded == std::vector<AgentConfig>{config} && uam::custom_acp::IsApproved(loaded[0]),
		    "the saved configuration and approval load back");
		WriteFile(uam::custom_acp::ConfigPath(root.path), "{not json", false);
		Check(!uam::custom_acp::Load(root.path, loaded, &error), "a damaged file is reported");
		CheckOneLine(error, "damaged file");
		AgentConfig invalid = config;
		invalid.environment.push_back({"BAD NAME", "x"});
		Check(!uam::custom_acp::Save(root.path, {invalid}, &error), "an invalid configuration is not saved");
		CheckOneLine(error, "invalid save");
	}

	void ResolutionCases()
	{
		TempDirectory root;
		const std::filesystem::path bin = root.path / "bin";
		std::filesystem::create_directories(bin);
		WriteFile(bin / "agent", "#!/bin/sh\nexit 0\n", true);
		WriteFile(bin / "plain", "not a program\n", false);
		uam::custom_acp::ExecutableSearch search{{std::filesystem::path("relative/bin"), bin}, false};
		std::string error;
#if !defined(_WIN32)
		Check(uam::custom_acp::ResolveExecutable("agent", search, error) == bin / "agent", "a program name is found on the search path: " + error);
		Check(uam::custom_acp::ResolveExecutable(uam::paths::Utf8PathString(bin / "agent"), search, error) == bin / "agent", "a full path is used as given");
		Check(uam::custom_acp::ResolveExecutable("plain", search, error).empty(), "a file that is not executable is refused");
		CheckOneLine(error, "not executable");
		Check(error.find("not executable") != std::string::npos, "the error says the file is not executable: " + error);
#endif
		Check(uam::custom_acp::ResolveExecutable("missing-agent", search, error).empty(), "an unknown program is refused");
		CheckOneLine(error, "not found");
		Check(error.rfind("Custom ACP agent command not found: missing-agent.", 0) == 0, "the not-found error names the command: " + error);
		Check(uam::custom_acp::ResolveExecutable("npx some-agent --acp", search, error).empty(), "a command line typed into the command field is refused");
		Check(error.find("Arguments") != std::string::npos, "the error points at the Arguments list: " + error);
		Check(uam::custom_acp::ResolveExecutable("bin/agent", search, error).empty(), "a relative path is refused, since it would depend on the chat folder");
		CheckOneLine(error, "relative path");
		Check(uam::custom_acp::ResolveExecutable("", search, error).empty(), "an empty command is refused");
		CheckOneLine(error, "empty command");

		// Windows rules: batch scripts would run through cmd.exe, so they are refused rather than wrapped.
		const std::filesystem::path win = root.path / "win";
		std::filesystem::create_directories(win);
		WriteFile(win / "shim.cmd", "@echo off\n", false);
		WriteFile(win / "tool.exe", "MZ", false);
		uam::custom_acp::ExecutableSearch windows{{win}, true};
		Check(uam::custom_acp::ResolveExecutable("shim", windows, error).empty(), "a name that only resolves to a batch script is refused");
		Check(error.find("batch script") != std::string::npos, "the error explains batch scripts: " + error);
		Check(uam::custom_acp::ResolveExecutable("shim.cmd", windows, error).empty(), "an explicit batch script is refused");
		CheckOneLine(error, "explicit batch script");
		Check(uam::custom_acp::ResolveExecutable("tool", windows, error) == win / "tool.exe", "a program name finds its .exe: " + error);
		Check(uam::custom_acp::ResolveExecutable("agent.ps1", windows, error).empty(), "a script that needs another program is refused");
		CheckOneLine(error, "powershell script");
		// An extensionless full path (an npm shim) would make Windows try name.cmd next to it, so it is refused.
		WriteFile(win / "npm-agent", "#!/bin/sh\n", false);
		WriteFile(win / "npm-agent.cmd", "@echo off\n", false);
		Check(uam::custom_acp::ResolveExecutable(uam::paths::Utf8PathString(win / "npm-agent"), windows, error).empty(), "an extensionless full path is refused on Windows");
		Check(error.find(".exe") != std::string::npos, "the error asks for the .exe file: " + error);
		Check(uam::custom_acp::ResolveExecutable(uam::paths::Utf8PathString(win / "tool.exe"), windows, error) == win / "tool.exe", "a full .exe path is used as given");
	}

	void LaunchCheckCases(const std::filesystem::path& python)
	{
		uam::custom_acp::ExecutableSearch search{{python.parent_path()}, false};
		AgentConfig config;
		config.id = "agent-launch";
		std::vector<std::string> argv;
		std::vector<std::pair<std::string, std::string>> environment;
		CheckOneLine(uam::custom_acp::PrepareLaunch(config, search, false, argv, environment), "unconfigured launch");
		config.command = uam::paths::Utf8PathString(python);
		config.arguments = {"-I", "fixture.py"};
		config.environment = {{"UAM_FIXTURE_ECHO", "x"}};
		const std::string unapproved = uam::custom_acp::PrepareLaunch(config, search, false, argv, environment);
		CheckOneLine(unapproved, "unapproved launch");
		Check(unapproved.find("allow") != std::string::npos && argv.empty(), "an unapproved command never starts: " + unapproved);
		config.approved_fingerprint = uam::custom_acp::LaunchFingerprint(config);
		config.approved_executable = uam::paths::Utf8PathString(python);
		const std::string remote = uam::custom_acp::PrepareLaunch(config, search, true, argv, environment);
		CheckOneLine(remote, "remote launch");
		Check(argv.empty(), "SSH launches are refused in this slice");
		Check(uam::custom_acp::PrepareLaunch(config, search, false, argv, environment).empty(), "an approved local launch is prepared");
		Check(argv == std::vector<std::string>{uam::paths::Utf8PathString(python), "-I", "fixture.py"}, "the launch is the configured argument array");
		Check(environment.size() == 1 && environment[0].first == "UAM_FIXTURE_ECHO", "configured environment pairs are added");

		// The approval covers the program the command resolved to: another file on the search path needs a new one.
		AgentConfig moved = config;
		moved.command = "agent-copy";
		moved.approved_fingerprint = uam::custom_acp::LaunchFingerprint(moved);
		TempDirectory first, second;
		WriteFile(first.path / "agent-copy", "#!/bin/sh\n", true);
		WriteFile(second.path / "agent-copy", "#!/bin/sh\n", true);
		moved.approved_executable = uam::paths::Utf8PathString(second.path / "agent-copy");
		argv.clear();
		const std::string shadowed = uam::custom_acp::PrepareLaunch(moved, {{first.path, second.path}, false}, false, argv, environment);
		CheckOneLine(shadowed, "shadowed program");
		Check(shadowed.find("different program") != std::string::npos && argv.empty(), "a different program on the search path needs a new approval: " + shadowed);

		AgentConfig bad = config;
		TempDirectory missing_root;
		const std::string missing_path = uam::paths::Utf8PathString(missing_root.path / "uam-custom-acp-agent");
		bad.command = missing_path;
		bad.approved_fingerprint = uam::custom_acp::LaunchFingerprint(bad);
		bad.approved_executable = missing_path;
		argv.clear();
		const std::string missing = uam::custom_acp::PrepareLaunch(bad, search, false, argv, environment);
		CheckOneLine(missing, "bad command");
		Check(missing.rfind("Custom ACP agent command not found: ", 0) == 0 && missing.find("uam-custom-acp-agent") != std::string::npos && argv.empty(),
		    "a bad command gives one clear launch error: " + missing);
	}

	AgentConfig Approved(AgentConfig agent, std::string program)
	{
		agent = uam::custom_acp::Normalized(std::move(agent));
		agent.approved_fingerprint = uam::custom_acp::LaunchFingerprint(agent);
		agent.approved_executable = std::move(program);
		return agent;
	}

	void TwoCustomAgentsKeepSeparateApprovals()
	{
		// Two agents with the same launch: allowing one must not allow the other.
		AgentConfig first = uam::custom_acp::Normalized(SampleConfig());
		first.id = "agent-first";
		AgentConfig second = first;
		second.id = "agent-second";
		second.display_name = "Second";
		std::vector<AgentConfig> agents{first, second};
		Check(uam::custom_acp::ListValidationError(agents).empty(), "two agents with their own ids are a valid list");
		const std::string fingerprint = uam::custom_acp::LaunchFingerprint(first);
		Check(uam::custom_acp::Allow(agents, "agent-first", fingerprint, "/usr/bin/my-agent").empty(), "the first agent is allowed");
		Check(uam::custom_acp::IsApproved(agents[0]) && !uam::custom_acp::IsApproved(agents[1]), "allowing one agent never allows another with the same command");
		Check(agents[1].approved_executable.empty(), "the other agent records no program");
		const std::string unknown = uam::custom_acp::Allow(agents, "agent-gone", fingerprint, "/usr/bin/my-agent");
		CheckOneLine(unknown, "allow removed agent");
		const std::string stale = uam::custom_acp::Allow(agents, "agent-second", "0000000000000000", "/usr/bin/my-agent");
		CheckOneLine(stale, "allow stale command");
		Check(stale.find("Second") != std::string::npos && !uam::custom_acp::IsApproved(agents[1]), "a command the user was not shown is not allowed, and the error names the agent: " + stale);

		// The approvals survive a save and load each on their own agent.
		TempDirectory root;
		std::string error;
		Check(uam::custom_acp::Save(root.path, agents, &error), "two agents save: " + error);
		std::vector<AgentConfig> loaded;
		Check(uam::custom_acp::Load(root.path, loaded, &error) && loaded.size() == 2 && uam::custom_acp::IsApproved(loaded[0]) && !uam::custom_acp::IsApproved(loaded[1]),
		    "each agent keeps its own approval across a restart");
		const std::string fresh = uam::custom_acp::NewAgentId(loaded);
		Check(uam::custom_acp::FindAgent(loaded, fresh) == nullptr && fresh != uam::custom_acp::kMigratedAgentId, "a new id is not in use: " + fresh);
	}

	void ChangingOneAgentInvalidatesOnlyItsApproval()
	{
		AgentConfig first = SampleConfig();
		first.id = "agent-first";
		AgentConfig second = SampleConfig();
		second.id = "agent-second";
		second.command = "other-agent";
		const std::vector<AgentConfig> previous{Approved(first, "/usr/bin/my-agent"), Approved(second, "/usr/bin/other-agent")};
		std::vector<AgentConfig> next = previous;
		next[0].arguments.push_back("--yolo");
		next[1].display_name = "Renamed";
		for (AgentConfig& agent : next)
		{
			agent.approved_fingerprint.clear();
			agent.approved_executable.clear();
		}
		next = uam::custom_acp::WithApprovalsCarriedOver(std::move(next), previous);
		Check(!uam::custom_acp::IsApproved(next[0]) && next[0].approved_executable.empty(), "the changed agent needs a new approval");
		Check(uam::custom_acp::IsApproved(next[1]) && next[1].approved_executable == "/usr/bin/other-agent", "the other agent keeps its approval");

		// An approval belongs to an id: a new agent copying an approved launch starts unapproved.
		AgentConfig copy = previous[1];
		copy.id = "agent-copy";
		const std::vector<AgentConfig> added = uam::custom_acp::WithApprovalsCarriedOver({previous[1], copy}, previous);
		Check(uam::custom_acp::IsApproved(added[0]) && !uam::custom_acp::IsApproved(added[1]), "a new agent never inherits another agent's approval");
	}

	void SingleAgentMigratesIntoList()
	{
		// The form an earlier build saved: one agent at the top level, version 1.
		AgentConfig legacy = uam::custom_acp::Normalized(SampleConfig());
		const nlohmann::json approved = {
		    {"version", 1}, {"displayName", legacy.display_name}, {"command", legacy.command}, {"arguments", legacy.arguments},
		    {"environment", nlohmann::json::array({{{"name", "AGENT_TOKEN"}, {"value", "secret value"}}, {{"name", "_DEBUG"}, {"value", "1"}}})},
		    {"approvedFingerprint", uam::custom_acp::LaunchFingerprint(legacy)}, {"approvedExecutable", "/usr/bin/my-agent"}};
		TempDirectory root;
		WriteFile(uam::custom_acp::ConfigPath(root.path), approved.dump(2), false);
		std::vector<AgentConfig> loaded;
		std::string error;
		Check(uam::custom_acp::Load(root.path, loaded, &error), "an earlier single-agent file loads: " + error);
		Check(loaded.size() == 1 && loaded[0].id == uam::custom_acp::kMigratedAgentId && loaded[0].icon == uam::custom_acp::kDefaultIcon,
		    "the single agent becomes the only agent of the list with a stable id");
		Check(loaded[0].display_name == "My agent" && loaded[0].command == "my-agent" && loaded[0].arguments == legacy.arguments, "its launch is kept");
		Check(uam::custom_acp::IsApproved(loaded[0]) && loaded[0].approved_executable == "/usr/bin/my-agent", "an unchanged launch keeps its approval");
		AgentConfig chat_agent;
		Check(uam::custom_acp::ResolveChatAgent(loaded, "", true, chat_agent).empty() && chat_agent.id == uam::custom_acp::kMigratedAgentId,
		    "existing chats, which name no agent, keep using it");

		nlohmann::json stale = approved;
		stale["approvedFingerprint"] = "0123456789abcdef";
		Check(uam::custom_acp::FromJson(stale, loaded, &error) && loaded.size() == 1 && !uam::custom_acp::IsApproved(loaded[0]) &&
		    loaded[0].approved_fingerprint.empty(), "an approval whose launch hash no longer matches is not carried into the list");
		Check(uam::custom_acp::FromJson(nlohmann::json{{"version", 1}}, loaded, &error) && loaded.empty(), "an empty earlier agent is not kept");
		// Saved again, it is in the list form.
		Check(uam::custom_acp::Load(root.path, loaded, &error) && uam::custom_acp::Save(root.path, loaded, &error), "the migrated list saves");
		const nlohmann::json saved = nlohmann::json::parse(std::ifstream(uam::custom_acp::ConfigPath(root.path)));
		Check(saved.value("version", 0) == 2 && saved["agents"].size() == 1 && saved["agents"][0].value("id", "") == "agent-1", "the saved form is the list");
	}

	void ChatWithDeletedAgentFailsClearly()
	{
		AgentConfig first = SampleConfig();
		first.id = "agent-first";
		AgentConfig second = SampleConfig();
		second.id = "agent-second";
		second.display_name = "Second";
		std::vector<AgentConfig> agents{uam::custom_acp::Normalized(first), uam::custom_acp::Normalized(second)};
		AgentConfig chosen;
		Check(uam::custom_acp::ResolveChatAgent(agents, "agent-second", true, chosen).empty() && chosen.id == "agent-second", "a chat uses the agent it chose");
		Check(uam::custom_acp::ResolveChatAgent(agents, "", false, chosen).empty() && chosen.id == "agent-first", "a new chat that has not chosen takes the first agent");
		std::erase_if(agents, [](const AgentConfig& agent) { return agent.id == "agent-second"; });
		chosen = {};
		const std::string removed = uam::custom_acp::ResolveChatAgent(agents, "agent-second", true, chosen);
		CheckOneLine(removed, "removed agent");
		Check(removed.find("removed") != std::string::npos && chosen.id.empty(), "a chat whose agent was removed fails clearly and never falls back to another agent: " + removed);
		const std::string none = uam::custom_acp::ResolveChatAgent({}, "", false, chosen);
		CheckOneLine(none, "no agents");
		Check(uam::custom_acp::ResolveChatAgent({}, "", true, chosen) == none, "a chat that names no agent is told to set one up, not that its agent was removed");
	}

	void StartedChatWithoutAgentUsesOnlyMigratedAgent()
	{
		// A chat with no recorded agent that already ran (a chat from the single-agent build) continues only with the
		// migrated agent; it never floats to whichever agent is first now, which would resume agent-1's session with it.
		AgentConfig migrated = uam::custom_acp::Normalized(SampleConfig());
		migrated.id = std::string(uam::custom_acp::kMigratedAgentId);
		AgentConfig other = uam::custom_acp::Normalized(SampleConfig());
		other.id = "agent-other";
		AgentConfig chosen;
		Check(uam::custom_acp::ResolveChatAgent({other, migrated}, "", true, chosen).empty() && chosen.id == uam::custom_acp::kMigratedAgentId,
		    "a started chat without an id uses the migrated agent even when it is not first");
		chosen = {};
		const std::string gone = uam::custom_acp::ResolveChatAgent({other}, "", true, chosen);
		CheckOneLine(gone, "migrated agent removed");
		Check(gone.find("removed") != std::string::npos && chosen.id.empty(), "with the migrated agent removed it fails plainly instead of using another agent: " + gone);
		// A new chat takes the first agent; the launch then records that id, so later list changes cannot move it.
		Check(uam::custom_acp::ResolveChatAgent({other, migrated}, "", false, chosen).empty() && chosen.id == "agent-other", "a new chat takes the first agent");
		Check(!uam::custom_acp::ResolveChatAgent({migrated}, chosen.id, true, chosen).empty(), "once recorded, removing that agent fails the chat rather than moving it");
	}

	void RelatedChatsKeepTheAgent()
	{
		const auto message = [](MessageRole role, const std::string& provider)
		{
			Message value;
			value.role = role;
			value.provider = provider;
			return value;
		};
		ChatSession source;
		source.provider_id = "custom-acp";
		source.messages = {message(MessageRole::User, ""), message(MessageRole::Assistant, "codex-cli"), message(MessageRole::System, "")};
		Check(!uam::custom_acp::ChatStarted(source), "replies from the provider a chat used before a switch do not count as a Custom ACP run");
		ChatSession related;
		related.provider_id = "custom-acp";
		uam::custom_acp::InheritChatAgent(related, source, source);
		Check(related.custom_acp_agent_id.empty(), "a source that has not run with an agent leaves the choice to the launch");
		source.messages.push_back(message(MessageRole::Assistant, "custom-acp"));
		Check(uam::custom_acp::ChatStarted(source), "a Custom ACP reply counts");
		source.messages.back().provider.clear();
		Check(uam::custom_acp::ChatStarted(source), "a reply saved before replies named their provider counts");
		uam::custom_acp::InheritChatAgent(related, source, source);
		Check(related.custom_acp_agent_id == uam::custom_acp::kMigratedAgentId, "a source from before chats recorded their agent passes on the migrated agent");
		source.custom_acp_agent_id = "agent-2";
		uam::custom_acp::InheritChatAgent(related, source, source);
		Check(related.custom_acp_agent_id == "agent-2", "a related chat keeps the recorded agent");
		ChatSession other;
		other.provider_id = "codex-cli";
		uam::custom_acp::InheritChatAgent(other, source, source);
		Check(other.custom_acp_agent_id.empty(), "a related chat with another provider has no Custom ACP agent");
		ChatSession unloaded;
		unloaded.messages_loaded = false;
		unloaded.persisted_message_count = 1;
		Check(uam::custom_acp::ChatStarted(unloaded), "saved messages that are not loaded count as a run");
	}

	void SettingsEditsAndChatChoice()
	{
		// The logic behind setCustomAcpAgent, removeCustomAcpAgent and setChatCustomAcpAgent.
		AgentConfig first = Approved(SampleConfig(), "/usr/bin/my-agent");
		first.id = "agent-first";
		first = Approved(first, "/usr/bin/my-agent");
		AgentConfig second = first;
		second.id = "agent-second";
		const std::vector<AgentConfig> previous{first, second};
		std::vector<AgentConfig> next;
		std::string id;
		Check(uam::custom_acp::ApplyAgentEdit(previous, {{"id", ""}, {"displayName", "New"}, {"icon", "zap"}, {"command", "new-agent"}}, next, id).empty(), "an agent is added");
		Check(next.size() == 3 && next[2].id == id && id.rfind("agent-", 0) == 0 && next[2].icon == "zap" && !uam::custom_acp::IsApproved(next[2]),
		    "the new agent has a new id, its icon and no approval");
		Check(uam::custom_acp::IsApproved(next[0]) && uam::custom_acp::IsApproved(next[1]), "adding an agent keeps the others' approvals");
		nlohmann::json edit = uam::custom_acp::AgentToJson(second);
		edit["arguments"].push_back("--yolo");
		Check(uam::custom_acp::ApplyAgentEdit(previous, edit, next, id).empty() && id == "agent-second" && next.size() == 2, "an agent is edited in place by id");
		Check(uam::custom_acp::IsApproved(next[0]) && !uam::custom_acp::IsApproved(next[1]), "editing one agent's launch drops only its approval");
		nlohmann::json renamed = uam::custom_acp::AgentToJson(second);
		renamed["displayName"] = "Renamed";
		renamed["icon"] = "globe";
		Check(uam::custom_acp::ApplyAgentEdit(previous, renamed, next, id).empty() && uam::custom_acp::IsApproved(next[1]), "renaming or a new icon keeps the approval");
		CheckOneLine(uam::custom_acp::ApplyAgentEdit(previous, {{"id", "agent-gone"}, {"command", "x"}}, next, id), "edit removed agent");
		CheckOneLine(uam::custom_acp::ApplyAgentEdit(previous, {{"id", ""}, {"command", "x"}, {"icon", "https://example.invalid/a.png"}}, next, id), "edit with outside icon");

		std::vector<AgentConfig> agents = previous;
		Check(uam::custom_acp::RemoveAgent(agents, "agent-first") && agents.size() == 1 && agents[0].id == "agent-second", "an agent is removed by id");
		Check(uam::custom_acp::IsApproved(agents[0]), "removing one agent leaves the other's approval");
		Check(!uam::custom_acp::RemoveAgent(agents, "agent-first"), "removing it again changes nothing");

		Check(uam::custom_acp::ChatAgentChangeRefusal(previous, "agent-second", false).empty(), "a chat that has not started may choose an agent");
		const std::string started = uam::custom_acp::ChatAgentChangeRefusal(previous, "agent-second", true);
		CheckOneLine(started, "started chat");
		CheckOneLine(uam::custom_acp::ChatAgentChangeRefusal(previous, "agent-gone", false), "choose removed agent");
	}

	void RemoteLaunchRefusedNamesAgent()
	{
		AgentConfig agent = Approved(SampleConfig(), "/usr/bin/my-agent");
		agent.display_name = "Goose helper";
		agent = Approved(agent, "/usr/bin/my-agent");
		std::vector<std::string> argv;
		std::vector<std::pair<std::string, std::string>> environment;
		const std::string remote = uam::custom_acp::PrepareLaunch(agent, {{}, false}, true, argv, environment);
		CheckOneLine(remote, "remote launch");
		Check(remote.find("Goose helper") != std::string::npos && remote.find("only on this computer") != std::string::npos,
		    "the SSH refusal names the agent and says it runs only on this computer: " + remote);
		Check(argv.empty() && environment.empty(), "nothing is prepared for an SSH launch");
	}

#if !defined(_WIN32)
	/// A minimal stdio client: the fixture is a real process started from an argument array with posix_spawn (no shell).
	class StdioAgent
	{
	  public:
		StdioAgent(const std::vector<std::string>& argv, const std::vector<std::pair<std::string, std::string>>& overrides)
		{
			int in[2], out[2], err[2];
			Check(::pipe(in) == 0 && ::pipe(out) == 0 && ::pipe(err) == 0, "pipes");
			posix_spawn_file_actions_t actions;
			posix_spawn_file_actions_init(&actions);
			posix_spawn_file_actions_adddup2(&actions, in[0], 0);
			posix_spawn_file_actions_adddup2(&actions, out[1], 1);
			posix_spawn_file_actions_adddup2(&actions, err[1], 2);
			for (int fd : {in[0], in[1], out[0], out[1], err[0], err[1]}) posix_spawn_file_actions_addclose(&actions, fd);
			std::vector<std::string> environment;
			for (char** entry = environ; *entry != nullptr; ++entry) environment.emplace_back(*entry);
			for (const auto& [name, value] : overrides) environment.push_back(name + "=" + value);
			std::vector<char*> env_ptrs;
			for (std::string& entry : environment) env_ptrs.push_back(entry.data());
			env_ptrs.push_back(nullptr);
			std::vector<std::string> args = argv;
			std::vector<char*> arg_ptrs;
			for (std::string& arg : args) arg_ptrs.push_back(arg.data());
			arg_ptrs.push_back(nullptr);
			const int spawned = ::posix_spawn(&m_pid, args.front().c_str(), &actions, nullptr, arg_ptrs.data(), env_ptrs.data());
			posix_spawn_file_actions_destroy(&actions);
			::close(in[0]);
			::close(out[1]);
			::close(err[1]);
			m_stdin = in[1];
			m_stdout = out[0];
			m_stderr = err[0];
			Check(spawned == 0, "posix_spawn failed: " + std::to_string(spawned));
		}

		~StdioAgent()
		{
			if (m_stdin >= 0) ::close(m_stdin);
			if (m_pid > 0 && !m_reaped)
			{
				::kill(m_pid, SIGTERM);
				int status = 0;
				::waitpid(m_pid, &status, 0);
			}
			::close(m_stdout);
			::close(m_stderr);
		}

		void Send(const nlohmann::json& message)
		{
			const std::string line = message.dump() + "\n";
			Check(::write(m_stdin, line.data(), line.size()) == static_cast<ssize_t>(line.size()), "write to agent");
		}

		/// The next JSON-RPC message, or null at end of output.
		nlohmann::json Next()
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			for (;;)
			{
				if (const std::size_t end = m_buffer.find('\n'); end != std::string::npos)
				{
					const std::string line = m_buffer.substr(0, end);
					m_buffer.erase(0, end + 1);
					const nlohmann::json parsed = nlohmann::json::parse(line, nullptr, false);
					Check(!parsed.is_discarded(), "agent wrote a line that is not JSON: " + line);
					return parsed;
				}
				const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
				Check(left > 0, "timed out waiting for the agent");
				pollfd poll_fd{m_stdout, POLLIN, 0};
				const int ready = ::poll(&poll_fd, 1, static_cast<int>(left));
				if (ready < 0 && errno == EINTR) continue;
				Check(ready > 0, "timed out waiting for the agent");
				char chunk[4096];
				const ssize_t read = ::read(m_stdout, chunk, sizeof(chunk));
				if (read <= 0) return nullptr;
				m_buffer.append(chunk, static_cast<std::size_t>(read));
			}
		}

		std::string Stderr()
		{
			std::string text;
			char chunk[1024];
			ssize_t read = 0;
			while ((read = ::read(m_stderr, chunk, sizeof(chunk))) > 0) text.append(chunk, static_cast<std::size_t>(read));
			return text;
		}

		int Wait()
		{
			int status = 0;
			::waitpid(m_pid, &status, 0);
			m_reaped = true;
			return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		}

	  private:
		pid_t m_pid = -1;
		bool m_reaped = false;
		int m_stdin = -1;
		int m_stdout = -1;
		int m_stderr = -1;
		std::string m_buffer;
	};

	nlohmann::json Result(StdioAgent& agent, int id)
	{
		const nlohmann::json message = agent.Next();
		Check(message.is_object() && message.value("id", -1) == id && message.contains("result"), "expected the result of request " + std::to_string(id) + ", got " + message.dump());
		return message["result"];
	}

	nlohmann::json Update(StdioAgent& agent, const std::string& session_id)
	{
		const nlohmann::json message = agent.Next();
		Check(message.is_object() && message.value("method", "") == uam::acp_methods::kSessionUpdate, "expected session/update, got " + message.dump());
		Check(message["params"].value("sessionId", "") == session_id, "updates name the session");
		return message["params"]["update"];
	}

	nlohmann::json Prompt(int id, const std::string& session_id, const std::string& text)
	{
		return uam::acp_json_rpc::Request(id, uam::acp_methods::kSessionPrompt,
		    {{"sessionId", session_id}, {"prompt", nlohmann::json::array({{{"type", "text"}, {"text", text}}})}});
	}

	nlohmann::json PermissionAnswer(const nlohmann::json& request, const std::string& option_id)
	{
		return uam::acp_json_rpc::SuccessResponse(request["id"],
		    {{uam::acp_permissions::kOutcomeField, {{uam::acp_permissions::kOutcomeField, uam::acp_permissions::kSelectedOutcome}, {uam::acp_permissions::kOptionIdField, option_id}}}});
	}

	void PermissionRoundTrip(StdioAgent& agent, int id, const std::string& session_id, const std::string& option_id, const std::string& expected_text, const std::string& expected_status)
	{
		agent.Send(Prompt(id, session_id, "permission"));
		const nlohmann::json tool_call = Update(agent, session_id);
		Check(tool_call.value("sessionUpdate", "") == "tool_call" && tool_call.value("status", "") == "pending", "the tool call is reported before asking");
		const nlohmann::json request = agent.Next();
		Check(request.value("method", "") == uam::acp_methods::kSessionRequestPermission && request.contains("id"), "the agent asks for permission");
		Check(request["params"]["options"].size() == 2 && request["params"]["toolCall"].value("toolCallId", "") == tool_call.value("toolCallId", ""), "the request names the tool call and its options");
		agent.Send(PermissionAnswer(request, option_id));
		const nlohmann::json tool_update = Update(agent, session_id);
		Check(tool_update.value("sessionUpdate", "") == "tool_call_update" && tool_update.value("status", "") == expected_status, "the tool call reports the decision");
		const nlohmann::json chunk = Update(agent, session_id);
		Check(chunk["content"].value("text", "") == expected_text, "the agent reports the outcome: " + chunk.dump());
		Check(Result(agent, id).value("stopReason", "") == "end_turn", "the permission turn ends");
	}

	void StdioSessionCase(const std::filesystem::path& python, const std::filesystem::path& fixture)
	{
		TempDirectory workspace;
		AgentConfig config;
		config.id = "agent-fixture";
		config.display_name = "Scripted fixture";
		config.command = python.filename().string(); // Found on the search path, then launched by full path.
		const std::string tricky_name = "Fixture; echo pwned $HOME `id` \"quoted\"";
		config.arguments = {"-I", uam::paths::Utf8PathString(fixture), "--name", tricky_name, "--models"};
		config.environment = {{"UAM_FIXTURE_ECHO", "value with spaces; $NOT_EXPANDED"}};
		config.approved_fingerprint = uam::custom_acp::LaunchFingerprint(config);
		config.approved_executable = uam::paths::Utf8PathString(python.parent_path() / python.filename());
		std::vector<std::string> argv;
		std::vector<std::pair<std::string, std::string>> environment;
		const std::string error = uam::custom_acp::PrepareLaunch(config, {{python.parent_path()}, false}, false, argv, environment);
		Check(error.empty(), "the fixture launch is prepared: " + error);
		Check(std::filesystem::path(argv.front()).is_absolute(), "the launch uses the resolved program");
		StdioAgent agent(argv, environment);

		// initialize, as UAM's shared ACP defaults send it.
		agent.Send(uam::acp_json_rpc::Request(1, uam::acp_methods::kInitialize,
		    {{"protocolVersion", 1}, {"clientCapabilities", {{"session", {{"compaction", nlohmann::json::object()}}}}}, {"clientInfo", uam::acp_request_defaults::ClientInfo()}}));
		const nlohmann::json initialized = Result(agent, 1);
		Check(initialized.value("protocolVersion", 0) == 1, "the agent answers initialize");
		Check(initialized["agentInfo"].value("title", "") == tricky_name, "arguments reach the agent unchanged, with no shell: " + initialized["agentInfo"].dump());
		Check(initialized["agentCapabilities"]["promptCapabilities"].value("image", true) == false, "unreported features stay off");

		agent.Send(uam::acp_json_rpc::Request(2, uam::acp_methods::kSessionNew, {{"cwd", uam::paths::Utf8PathString(workspace.path)}, {"mcpServers", nlohmann::json::array()}}));
		const nlohmann::json session = Result(agent, 2);
		const std::string session_id = session.value("sessionId", "");
		Check(!session_id.empty(), "session/new returns a session");
		Check(session["models"]["availableModels"].size() == 2 && session["modes"]["availableModes"].size() == 2, "reported models and modes arrive with the session");

		// A streamed prompt.
		agent.Send(Prompt(3, session_id, "hello"));
		std::string streamed;
		for (int index = 0; index < 3; ++index)
		{
			const nlohmann::json update = Update(agent, session_id);
			Check(update.value("sessionUpdate", "") == "agent_message_chunk", "text streams as message chunks");
			streamed += update["content"].value("text", "");
		}
		Check(streamed == "Hello from the scripted agent.", "the streamed text arrives in order: " + streamed);
		Check(Result(agent, 3).value("stopReason", "") == "end_turn", "the streamed turn ends");

		// Exact argument and environment delivery.
		agent.Send(Prompt(4, session_id, "argv"));
		const nlohmann::json echoed = nlohmann::json::parse(Update(agent, session_id)["content"].value("text", ""));
		Check(echoed["argv"] == nlohmann::json(std::vector<std::string>{"--name", tricky_name, "--models"}), "every argument arrives as one element: " + echoed.dump());
		Check(echoed["echo"] == "value with spaces; $NOT_EXPANDED", "environment values arrive unexpanded");
		Check(Result(agent, 4).value("stopReason", "") == "end_turn", "the argv turn ends");

		// Permission round-trips, allowed and rejected.
		PermissionRoundTrip(agent, 5, session_id, "allow", "Permission granted.", "completed");
		PermissionRoundTrip(agent, 6, session_id, "reject", "Permission denied.", "failed");

		// Cancel.
		agent.Send(Prompt(7, session_id, "wait"));
		Check(Update(agent, session_id)["content"].value("text", "") == "Working", "the long turn starts");
		agent.Send(uam::acp_json_rpc::Notification(uam::acp_methods::kSessionCancel, {{"sessionId", session_id}}));
		Check(Result(agent, 7).value("stopReason", "") == "cancelled", "session/cancel ends the turn as cancelled");
	}

	void EarlyExitCase(const std::filesystem::path& python, const std::filesystem::path& fixture)
	{
		StdioAgent agent({uam::paths::Utf8PathString(python), "-I", uam::paths::Utf8PathString(fixture), "--exit-code", "3"}, {});
		Check(agent.Next().is_null(), "an agent that exits early closes its output");
		Check(agent.Wait() == 3, "its exit code is observable");
		Check(agent.Stderr().find("exiting before the handshake") != std::string::npos, "its error output is observable");
	}
#endif
} // namespace

int main(int argc, char** argv)
{
	if (argc != 3)
	{
		std::cerr << "usage: uam_custom_acp_agent_tests <python3> <custom_acp_agent.py>\n";
		return 2;
	}
	const std::filesystem::path python = std::filesystem::absolute(uam::paths::PathFromUtf8(argv[1]));
	const std::filesystem::path fixture = std::filesystem::absolute(uam::paths::PathFromUtf8(argv[2]));
	try
	{
		ValidationCases();
		ApprovalCases();
		StorageCases();
		ResolutionCases();
		LaunchCheckCases(python);
		TwoCustomAgentsKeepSeparateApprovals();
		ChangingOneAgentInvalidatesOnlyItsApproval();
		SingleAgentMigratesIntoList();
		ChatWithDeletedAgentFailsClearly();
		RemoteLaunchRefusedNamesAgent();
		StartedChatWithoutAgentUsesOnlyMigratedAgent();
		RelatedChatsKeepTheAgent();
		SettingsEditsAndChatChoice();
#if !defined(_WIN32)
		StdioSessionCase(python, fixture);
		EarlyExitCase(python, fixture);
		std::cout << "Custom ACP agent tests passed, including the stdio session with the scripted agent.\n";
#else
		(void)fixture;
		std::cout << "Custom ACP agent configuration tests passed; the stdio session case runs on macOS and Linux only.\n";
#endif
	}
	catch (const std::exception& error)
	{
		std::cerr << "FAIL: " << error.what() << '\n';
		return 1;
	}
	return 0;
}
