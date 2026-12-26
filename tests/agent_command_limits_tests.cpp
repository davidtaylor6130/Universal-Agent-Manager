#include "test_harness.h"

#include "app/agent_run_ledger.h"
#include "app/agent_run_scheduler.h"
#include "app/provider_agent_import.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/security/agent_command_limits.h"

using namespace uam_test;

namespace
{
	namespace limits = uam::agent_command_limits;

	fs::path WriteAgentSource(const fs::path& path, const std::string& text)
	{
		fs::create_directories(path.parent_path());
		UAM_ASSERT(uam::io::WriteTextFile(path, text));
		return path;
	}

	std::string AgentFile(const std::string& id, const std::string& extra, const std::string& access = "write")
	{
		return "---\nversion: 1\nname: " + id + "\ndescription: \"Limited\"\nmode: both\nworkspaceAccess: " + access +
		       "\nskills: []\ndelegates: []\n" + extra + "---\nDo the work.\n";
	}

	std::optional<uam::AgentDefinition> LoadAgent(const fs::path& data, const std::string& id, std::string* errors = nullptr)
	{
		const uam::AgentDefinitionCatalog catalog = uam::AgentDefinitionService::Load(data, {});
		if (errors != nullptr)
			for (const std::string& error : catalog.errors) *errors += error + "\n";
		const auto found = std::ranges::find(catalog.definitions, id, &uam::AgentDefinition::id);
		return found == catalog.definitions.end() ? std::nullopt : std::optional<uam::AgentDefinition>(*found);
	}

	uam::ProviderAgentImportRequest ImportRequest(const std::string& provider, const fs::path& source, const std::string& access)
	{
		uam::ProviderAgentImportRequest request;
		request.provider_id = provider;
		request.source_path = source;
		request.workspace_access = access;
		request.acknowledge_ignored_fields = true;
		return request;
	}

	std::string ImportFrontmatter(const std::string& fields)
	{
		return "---\n" + fields + "---\nDo the work and report.\n";
	}
} // namespace

UAM_TEST(AgentCommandLimitsDenyDefiniteAndPossibleMatchesAndUnresolvedCommands)
{
	const std::vector<limits::Limits> deny{{{}, {"rm", "git push"}}};
	UAM_ASSERT(limits::Check(deny, "git status").allowed);
	UAM_ASSERT(limits::Check(deny, "ls -la").allowed);
	UAM_ASSERT(!limits::Check(deny, "rm -rf build").allowed);
	UAM_ASSERT(!limits::Check(deny, "git push origin main").allowed);
	// Chained, wrapped and shell -c commands are seen through, as user deny rules are.
	UAM_ASSERT(!limits::Check(deny, "npm test && rm -rf build").allowed);
	UAM_ASSERT(!limits::Check(deny, "sudo rm x").allowed);
	UAM_ASSERT(!limits::Check(deny, "bash -c 'rm x'").allowed);
	// A word the shell expands that could become a denied word is a possible match, which refuses.
	UAM_ASSERT(!limits::Check(deny, "git pu* origin").allowed);
	// A program computed at run time cannot be checked, so any limit refuses it.
	UAM_ASSERT(!limits::Check(deny, "$TOOL status").allowed);
	UAM_ASSERT(!limits::Check(deny, "").allowed);
	UAM_ASSERT(limits::Check({}, "$TOOL anything").allowed);
	UAM_ASSERT(limits::Check({limits::Limits{}}, "rm -rf /").allowed);

	const std::vector<limits::Limits> none{{{}, {"**"}}};
	UAM_ASSERT(limits::DeniesEveryCommand(none.front()));
	for (const std::string_view command : {"ls", "pwd", "X=1", "git status"})
		UAM_ASSERT(!limits::Check(none, command).allowed);
}

UAM_TEST(AgentCommandLimitsAllowOnlyDefiniteMatchesOfListedPatterns)
{
	const std::vector<limits::Limits> allow{{{"git status", "git log **", "npm test"}, {}}};
	UAM_ASSERT(limits::Check(allow, "git status").allowed);
	UAM_ASSERT(limits::Check(allow, "git log --oneline -5").allowed);
	UAM_ASSERT(limits::Check(allow, "npm test").allowed);
	UAM_ASSERT(!limits::Check(allow, "git push").allowed);
	UAM_ASSERT(!limits::Check(allow, "rm -rf build").allowed);
	// Only one plain command can be a definite allow match.
	UAM_ASSERT(!limits::Check(allow, "git status && rm -rf build").allowed);
	UAM_ASSERT(!limits::Check(allow, "git log > out.txt").allowed);
	UAM_ASSERT(!limits::Check(allow, "git log $(rm x)").allowed);
	UAM_ASSERT(!limits::Check(allow, "git log *").allowed);

	// Every layer applies: a caller's deny holds even when the agent's own allow list matches.
	const std::vector<limits::Limits> layered{{{"git **"}, {}}, {{}, {"git push"}}};
	UAM_ASSERT(limits::Check(layered, "git status").allowed);
	UAM_ASSERT(!limits::Check(layered, "git push").allowed);
}

UAM_TEST(AgentCommandLimitsCommandGroupsSeparateReadsFromWrites)
{
	const auto check = [](std::string group, bool allow, std::string_view command)
	{
		const std::vector<limits::Limits> layers{allow ? limits::Limits{{group}, {}} : limits::Limits{{}, {group}}};
		return limits::Check(layers, command).allowed;
	};
	struct Case { std::string_view command; std::string_view read; std::string_view write; };
	const Case plain[] = {
	    {"git status", "@git-read", "@git-write"}, {"git -C sub diff --stat", "@git-read", "@git-write"}, {"git --no-pager log -5", "@git-read", "@git-write"},
	    {"git branch -a", "@git-read", "@git-write"}, {"git branch --contains v1 rel", "@git-read", "@git-write"}, {"git tag -n5", "@git-read", "@git-write"}, {"git branch -avv", "@git-read", "@git-write"},
	    {"git remote -v", "@git-read", "@git-write"}, {"git stash list", "@git-read", "@git-write"}, {"git config --get user.name", "@git-read", "@git-write"},
	    {"svn st", "@svn-read", "@svn-write"}, {"svn log -r 1:HEAD", "@svn-read", "@svn-write"}, {"svn.exe info", "@svn-read", "@svn-write"},
	    {"git push origin main", "@git-write", "@git-read"}, {"git branch topic", "@git-write", "@git-read"}, {"git tag v1", "@git-write", "@git-read"},
	    // The value of an option can look like a listing option; the command still creates the branch or tag.
	    {"git branch new-name --format -l", "@git-write", "@git-read"}, {"git branch --sort --list new-name", "@git-write", "@git-read"}, {"git branch new-name --sort --merged", "@git-write", "@git-read"},
	    {"git tag v2 --format --contains", "@git-write", "@git-read"}, {"git tag --format -n1 v2", "@git-write", "@git-read"}, {"git tag v2 --format=-l", "@git-write", "@git-read"},
	    {"git branch --format -l", "@git-read", "@git-write"}, {"git branch --sort -committerdate --list rel", "@git-read", "@git-write"}, {"git branch --merged HEAD --format -l rel", "@git-read", "@git-write"},
	    {"git tag --format -l -l v1", "@git-read", "@git-write"}, {"git tag -n1 --sort -v:refname v1", "@git-read", "@git-write"},
	    {"git remote add up url", "@git-write", "@git-read"}, {"git stash", "@git-write", "@git-read"}, {"git fetch", "@git-write", "@git-read"},
	    {"svn ci -m done", "@svn-write", "@svn-read"}, {"svn up", "@svn-write", "@svn-read"}};
	for (const Case& entry : plain)
	{
		UAM_ASSERT(check(std::string(entry.read), true, entry.command));
		UAM_ASSERT(!check(std::string(entry.write), true, entry.command));
		UAM_ASSERT(!check(std::string(entry.read), false, entry.command));
		UAM_ASSERT(check(std::string(entry.write), false, entry.command));
	}
	// A read that writes a file or starts a program is not a read; an allow list takes neither.
	for (const std::string_view command : {"git log --output=notes", "git log --outp notes", "git grep -nO word", "git grep -e -- -O/tmp/x", "git ls-remote -o -- --upload-pack=/tmp/x repo", "git -c core.pager=x log", "svn diff --diff-cmd x",
	         "git co main", "/tmp/git status", "GIT status", "gh pr merge 1", "ls"})
		for (const std::string_view group : {"@git-read", "@svn-read"})
			UAM_ASSERT(!check(std::string(group), true, command));
	// Write commands that start another program stay out of the allow list and in the deny list.
	for (const std::string_view command : {"git rebase -x make main", "git clone -c a.b=c url", "git submodule foreach ls", "git fetch --upload-pack=x", "git config a.b c", "git bisect run x",
	         "git rebase -s -- -x make main", "git push -o -- --receive-pack=/tmp/x", "git clone -b -- -u /tmp/x url", "git grep -e -- -O/tmp/x"})
	{
		UAM_ASSERT(!check("@git-write", true, command));
		UAM_ASSERT(!check("@git-write", false, command));
	}
	// The deny side sees through wrappers, quotes and full paths, and refuses what could be a write.
	for (const std::string_view command : {"make && git commit -m x", "bash -c 'git push'", "\"git\" push", "/usr/bin/git add .", "\"C:\\Git\\bin\\git.exe\" commit", "git-push", "git $VERB",
	         "git log $RANGE", "git lg", "git STATUS", "git log HEAD$X", "git log --grep -- $X", "xargs git", "git -c alias.x=y log"})
		UAM_ASSERT(!check("@git-write", false, command));
	for (const std::string_view command : {"ls", "git", "git --version", "echo git push", "git log -- *.cpp", "git log -- $FILE", "svn ci"})
		UAM_ASSERT(check("@git-write", false, command));

	UAM_ASSERT(limits::ListError({"@git-read", "@git-write", "npm test"}, true).empty());
	UAM_ASSERT(limits::ListError({"@svn-write"}, false).empty());
	for (const std::string pattern : {"@git", "@git-read status", "@Git-Read"})
	{
		UAM_ASSERT(!limits::PatternError(pattern, true).empty());
		UAM_ASSERT(!limits::PatternError(pattern, false).empty());
	}
	UAM_ASSERT_EQ(limits::Check({{{}, {"@git-write"}}}, "git push").reason, std::string("This agent's command limits deny Git write commands."));
}

UAM_TEST(AgentFileCommandLimitsParseValidateAndSurviveSettingsEdits)
{
	TempDir temp("uam-agent-command-limits-parse");
	const fs::path data = temp.root / "data";
	const fs::path agents = data / "agents";
	WriteAgentSource(agents / "limited.md", AgentFile("limited", "allowCommands: [\"git status\", \"git log **\"]\ndenyCommands: [\"git push\"]\n"));
	std::string errors;
	const std::optional<uam::AgentDefinition> limited = LoadAgent(data, "limited", &errors);
	UAM_ASSERT(limited.has_value());
	UAM_ASSERT_EQ(limited->command_limits.allow, (std::vector<std::string>{"git status", "git log **"}));
	UAM_ASSERT_EQ(limited->command_limits.deny, std::vector<std::string>{"git push"});

	// Invalid lists refuse the whole definition rather than loading it without its limits.
	for (const std::string& bad : {std::string("allowCommands: []\n"), std::string("denyCommands: git push\n"), std::string("allowCommands: [\"* status\"]\n"),
	                               std::string("denyCommands: [\"rm\", \"rm\"]\n"), std::string("denyCommands: [\"rm && ls\"]\n"), std::string("allowCommands: [1]\n")})
	{
		WriteAgentSource(agents / "broken.md", AgentFile("broken", bad));
		errors.clear();
		UAM_ASSERT(!LoadAgent(data, "broken", &errors).has_value());
		UAM_ASSERT(errors.find("Commands") != std::string::npos);
	}
	fs::remove(agents / "broken.md");

	// A Settings edit (which carries no limits) keeps the file's own.
	uam::AgentDefinition edited = *limited;
	edited.command_limits = {};
	edited.description = "Edited";
	std::string error;
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(data, edited, &error));
	const std::optional<uam::AgentDefinition> reloaded = LoadAgent(data, "limited");
	UAM_ASSERT(reloaded.has_value());
	UAM_ASSERT_EQ(reloaded->description, std::string("Edited"));
	UAM_ASSERT(reloaded->command_limits == limited->command_limits);

	// An editor that shows the limits replaces them, clearing included, and an invalid list changes nothing.
	edited.command_limits = {{"@git-read"}, {"git push"}};
	edited.outside_reads = "review";
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(data, edited, &error, true));
	const std::optional<uam::AgentDefinition> replaced = LoadAgent(data, "limited");
	UAM_ASSERT(replaced.has_value());
	UAM_ASSERT(replaced->command_limits == edited.command_limits);
	UAM_ASSERT_EQ(replaced->outside_reads, std::string("review"));
	UAM_ASSERT_EQ(uam::AgentDefinitionService::CapturedOutsideReads("limited", replaced->markdown_snapshot), std::string("review"));
	UAM_ASSERT_EQ(uam::AgentDefinitionService::CapturedOutsideReads("limited", "---\nbroken"), std::string("ask"));
	UAM_ASSERT(uam::AgentDefinitionService::CapturedOutsideReads("build", "builtin:build:v2").empty());
	UAM_ASSERT(!uam::AgentDefinitionService::SaveGlobalAgent(data, edited, &error, true, true)); // Creating never replaces a saved agent.
	UAM_ASSERT(error.find("already exists") != std::string::npos);
	uam::AgentDefinition invalid = edited;
	invalid.command_limits = {{"* status"}, {}};
	UAM_ASSERT(!uam::AgentDefinitionService::SaveGlobalAgent(data, invalid, &error, true));
	invalid.command_limits = {};
	invalid.outside_reads = "always";
	UAM_ASSERT(!uam::AgentDefinitionService::SaveGlobalAgent(data, invalid, &error, true));
	UAM_ASSERT(LoadAgent(data, "limited")->command_limits == edited.command_limits);
	// Imported OpenCode tool rules and command limits run on different providers, so one agent cannot have both.
	WriteAgentSource(agents / "imported.md", AgentFile("imported", "openCodePermission: {\"bash\":\"ask\"}\n"));
	uam::AgentDefinition imported = *LoadAgent(data, "imported");
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(data, imported, &error, true));
	imported.command_limits = {{"@git-read"}, {}};
	UAM_ASSERT(!uam::AgentDefinitionService::SaveGlobalAgent(data, imported, &error, true));
	fs::remove(agents / "imported.md");
	edited.command_limits = {};
	edited.outside_reads.clear();
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(data, edited, &error)); // Without the flag the file keeps both.
	UAM_ASSERT_EQ(LoadAgent(data, "limited")->outside_reads, std::string("review"));
	UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(data, edited, &error, true));
	UAM_ASSERT(LoadAgent(data, "limited")->command_limits.Empty());
	UAM_ASSERT(LoadAgent(data, "limited")->outside_reads.empty());

	// The captured snapshot carries them; an unreadable one counts as refusing every command.
	limits::Limits captured;
	UAM_ASSERT(uam::AgentDefinitionService::CapturedCommandLimits("limited", reloaded->markdown_snapshot, captured));
	UAM_ASSERT(captured == limited->command_limits);
	UAM_ASSERT(!uam::AgentDefinitionService::CapturedCommandLimits("limited", "---\nbroken", captured));
	UAM_ASSERT(limits::DeniesEveryCommand(captured));
	UAM_ASSERT(uam::AgentDefinitionService::CapturedCommandLimits("build", "builtin:build:v2", captured));
	UAM_ASSERT(captured.Empty());
}

// CentralProviderSettings.test.tsx checks the same names against the agent editor.
UAM_TEST(SavedAgentNamesFollowTheRuleTheAgentEditorShows)
{
	TempDir temp("uam-agent-names");
	uam::AgentDefinition agent;
	agent.description = "Named";
	agent.mode = "primary";
	agent.workspace_access = "write";
	agent.instructions = "Help.";
	std::string error;
	for (const std::string& name : {std::string("a"), std::string("7"), std::string("a-b"), std::string("a--b"), std::string(64, 'a')})
	{
		agent.id = name;
		UAM_ASSERT(uam::AgentDefinitionService::SaveGlobalAgent(temp.root, agent, &error));
	}
	for (const std::string& name : {std::string("a_b"), std::string("a-"), std::string("-a"), std::string("a b"), std::string(65, 'a'), std::string("build"), std::string("plan")})
	{
		agent.id = name;
		UAM_ASSERT(!uam::AgentDefinitionService::SaveGlobalAgent(temp.root, agent, &error));
		UAM_ASSERT(error.starts_with("Use up to 64 lowercase letters, numbers or dashes for the agent name, with no dash at either end."));
	}
}

UAM_TEST(AgentCommandLimitsRefuseProviderRoutesThatRunCommandsWithoutAskingUam)
{
	using uam::AgentDefinitionService;
	const std::string snapshot = AgentFile("limited", "denyCommands: [\"rm\"]\n");
	const std::string reader = AgentFile("reader", "denyCommands: [\"rm\"]\n", "read");
	std::string error;
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kClaudeCli, "uam-prompt-injected", &error));
	UAM_ASSERT(error.find("Claude Code") != std::string::npos);
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("reader", reader, uam::provider_ids::kClaudeCli, "uam-prompt-injected", &error));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kClaudeCli, "terminal", &error));
	UAM_ASSERT(error.starts_with("CLI View"));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kClaudeCli, "provider-native", &error));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kOpenCodeCli, "opencode-native-agent-config", &error));
	UAM_ASSERT(error.starts_with("OpenCode"));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kOpenCodeCli, "uam-prompt-injected", &error));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("reader", reader, uam::provider_ids::kGeminiCli, "uam-prompt-injected", &error));
	UAM_ASSERT(error.starts_with("Gemini CLI"));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kCopilotCli, "copilot-native-agent-plugin", &error));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("reader", reader, uam::provider_ids::kCopilotCli, "copilot-native-agent-plugin", &error));
	UAM_ASSERT(error.starts_with("Copilot command limits"));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("reader", reader, uam::provider_ids::kCopilotCli,
	    "copilot-native-agent-plugin", &error, false, true));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kCopilotCli,
	    "uam-central-native-setup", &error, false, true));
	const bool permitted = AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kCopilotCli,
	    "copilot-native-agent-plugin", &error, false, true);
#if defined(__APPLE__) && defined(__aarch64__)
	UAM_ASSERT(permitted);
#else
	UAM_ASSERT(!permitted);
#endif
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kCodexCli, "uam-prompt-injected", &error));
	UAM_ASSERT(error.starts_with("Codex"));
#endif
#if UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("limited", snapshot, uam::provider_ids::kAntigravityCli, "uam-prompt-injected", &error));
#endif
	// Build has no limits of its own, but a run's inherited ones need the same route.
#if UAM_ENABLE_RUNTIME_CODEX_CLI
	UAM_ASSERT(AgentDefinitionService::ValidateCapturedRuntimePolicy("build", "builtin:build:v2", uam::provider_ids::kCodexCli, "uam-prompt-injected", &error));
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("build", "builtin:build:v2", uam::provider_ids::kCodexCli, "uam-prompt-injected", &error, true));
#endif
	UAM_ASSERT(!AgentDefinitionService::ValidateCapturedRuntimePolicy("build", "builtin:build:v2", uam::provider_ids::kClaudeCli, "terminal", &error, true));
}

UAM_TEST(AgentLaunchCapabilityFollowsTheSettingsThatReplaceUamAgentSetup)
{
	using uam::AgentDefinitionService;
	const std::string copilot = uam::provider_ids::kCopilotCli;
	const std::string native = AgentDefinitionService::ExecutionCapabilityForProvider(copilot);
	const auto launches_with = [&](const AppSettings& settings, const std::string& host = "local")
	{
		return AgentDefinitionService::LaunchExecutionCapability(settings, copilot, host, native);
	};
	AppSettings settings;
	UAM_ASSERT_EQ(launches_with(settings), native);
	UAM_ASSERT_EQ(launches_with(settings, "devbox"), std::string("uam-prompt-injected"));
	// Another provider's Shared setup changes nothing for Copilot; its own does, with Central Setup off.
	settings.central_provider_configuration.mcp_overrides = {{uam::provider_ids::kClaudeCli, "local", "shared-setup", true}};
	UAM_ASSERT_EQ(launches_with(settings), native);
	settings.central_provider_configuration.mcp_overrides.push_back({copilot, "local", "shared-setup", true});
	UAM_ASSERT_EQ(launches_with(settings), std::string("uam-central-native-setup"));
	settings.central_provider_configuration = {};
	settings.central_provider_configuration.enabled = true;
	UAM_ASSERT_EQ(launches_with(settings), std::string("uam-central-native-setup"));
	settings.provider_chat_defaults[copilot].feature_preference = "provider";
	UAM_ASSERT_EQ(launches_with(settings), std::string("provider-native"));
	settings.central_provider_configuration.enabled = false;
	UAM_ASSERT_EQ(launches_with(settings), std::string("provider-native"));
	// Provider features cannot hold command limits on any computer.
	UAM_ASSERT(!AgentDefinitionService::CommandLimitsRouteRefusal(copilot, launches_with(settings), true).empty());
}

UAM_TEST(AgentCommandLimitsAdapterRefusesOwnAndInheritedLimitsWithoutAVerifiedRoute)
{
	TempDir temp("uam-agent-limit-adapter");
	const std::string snapshot = AgentFile("limited", "denyCommands: [\"rm\"]\n");
	uam::ProviderAgentRuntimeAdapter adapter;
	std::string error;
	UAM_ASSERT(!uam::AgentDefinitionService::PrepareRuntimeAdapter(temp.root, "chat", uam::provider_ids::kCopilotCli,
	    "limited", "Review this.", &adapter, &error, &snapshot));
	const std::string ordinary = AgentFile("limited", "");
	UAM_ASSERT(!uam::AgentDefinitionService::PrepareRuntimeAdapter(temp.root, "chat", uam::provider_ids::kCopilotCli,
	    "limited", "Review this.", &adapter, &error, &ordinary, true));
	UAM_ASSERT(error.starts_with("Copilot command limits"));
	UAM_ASSERT(!uam::AgentDefinitionService::PrepareRuntimeAdapter(temp.root, "chat", uam::provider_ids::kClaudeCli,
	    "limited", "Review this.", &adapter, &error, &ordinary, true));
}

UAM_TEST(ImportedToolListsCarryShellLimitsOrRefuseTheImport)
{
	TempDir temp("uam-agent-import-command-limits");
	ScopedEnvVar isolated_config("XDG_CONFIG_HOME", (temp.root / "xdg").string());
	const fs::path data = temp.root / "data";
	std::string error;
	using uam::AgentDefinitionService;

	// disallowedTools: [Bash] used to import an agent that could run shell; it now refuses every command.
	const fs::path no_bash = WriteAgentSource(temp.root / "claude" / "no-bash.md", ImportFrontmatter("name: no-bash\ndescription: No shell\ndisallowedTools: [Bash]\n"));
	auto preview = AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kClaudeCli, no_bash);
	UAM_ASSERT(preview.supported);
	UAM_ASSERT(limits::DeniesEveryCommand(preview.command_limits));
	UAM_ASSERT(!preview.notes.empty() && preview.notes.front().find("requires writable local Chat on Apple silicon with Copilot CLI 1.0.112") != std::string::npos);
	uam::AgentDefinition imported;
	UAM_ASSERT(AgentDefinitionService::ImportProviderAgent(data, {}, ImportRequest(uam::provider_ids::kClaudeCli, no_bash, "write"), &imported, &error));
	UAM_ASSERT_EQ(imported.command_limits.deny, std::vector<std::string>{"**"});
	UAM_ASSERT(uam::io::ReadTextFile(data / "agents" / "no-bash.md").find("denyCommands: [\"**\"]") != std::string::npos);

	// A tool list without the shell tool refuses every command too.
	const fs::path reader = WriteAgentSource(temp.root / "claude" / "reader.md", ImportFrontmatter("name: reader\ndescription: Reads\ntools: Read, Grep\n"));
	UAM_ASSERT(limits::DeniesEveryCommand(AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kClaudeCli, reader).command_limits));

	// Bash(prefix:*) entries become allow patterns; disallowed Bash(...) entries become deny patterns.
	const fs::path git = WriteAgentSource(temp.root / "claude" / "git.md", ImportFrontmatter(
	    "name: git\ndescription: Git only\ntools:\n  - Read\n  - Edit\n  - Bash(git log:*)\n  - Bash(git status:*)\ndisallowedTools:\n  - Bash(git push)\n  - Bash(rm:*)\n"));
	preview = AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kClaudeCli, git);
	UAM_ASSERT(preview.supported);
	UAM_ASSERT_EQ(preview.command_limits.allow, (std::vector<std::string>{"git log **", "git status **"}));
	UAM_ASSERT_EQ(preview.command_limits.deny, (std::vector<std::string>{"git push", "rm"}));
	UAM_ASSERT(AgentDefinitionService::ImportProviderAgent(data, {}, ImportRequest(uam::provider_ids::kClaudeCli, git, "write"), &imported, &error));
	UAM_ASSERT(limits::Check({imported.command_limits}, "git log --oneline").allowed);
	UAM_ASSERT(!limits::Check({imported.command_limits}, "git push origin").allowed);
	UAM_ASSERT(!limits::Check({imported.command_limits}, "npm test").allowed);

	// Gemini matches commands by their start, so a denied prefix also covers longer program names.
	const fs::path gemini = WriteAgentSource(temp.root / "gemini" / "builder.md", ImportFrontmatter(
	    "name: builder\ndescription: Builds\nkind: local\ntools:\n  - read_file\n  - run_shell_command(npm)\n"));
	preview = AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kGeminiCli, gemini);
	UAM_ASSERT(preview.supported);
	UAM_ASSERT_EQ(preview.command_limits.allow, std::vector<std::string>{"npm **"});

	// A bare shell tool keeps commands open to the chat's own permission flow.
	const fs::path open = WriteAgentSource(temp.root / "copilot" / "open.agent.md", ImportFrontmatter("name: open\ndescription: Open\ntools: ['read', 'shell']\n"));
	UAM_ASSERT(AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kCopilotCli, open).command_limits.Empty());

	// Restrictions UAM cannot keep exactly refuse the import, naming the entry.
	for (const auto& [name, fields] : {std::pair{std::string("exact"), std::string("tools: Read, Bash(npm test)\n")},
	                                   std::pair{std::string("wild"), std::string("tools: Read, Bash(git * main:*)\n")},
	                                   std::pair{std::string("wilddeny"), std::string("disallowedTools: Bash(curl *example.com*)\n")},
	                                   std::pair{std::string("split"), std::string("tools: Bash(git:*)\nallowed-tools: Bash(npm:*)\n")}})
	{
		const fs::path source = WriteAgentSource(temp.root / "claude" / (name + ".md"), ImportFrontmatter("name: " + name + "\ndescription: Refused\n" + fields));
		preview = AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kClaudeCli, source);
		UAM_ASSERT(!preview.supported);
		UAM_ASSERT(preview.error.find("Bash(") != std::string::npos || preview.error.find("allowed-tools") != std::string::npos);
		UAM_ASSERT(!AgentDefinitionService::ImportProviderAgent(data, {}, ImportRequest(uam::provider_ids::kClaudeCli, source, "read"), nullptr, &error));
	}

	for (const std::string_view tool : {"PowerShell", "Monitor"})
	{
		const std::string shell(tool);
		const fs::path source = temp.root / "claude" / "alternate-shell.md";
		const std::string frontmatter = "name: alternate-shell\ndescription: Restricted shell\ndisallowedTools: ";
		WriteAgentSource(source, ImportFrontmatter(frontmatter + shell + "\n"));
		preview = AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kClaudeCli, source);
		UAM_ASSERT(preview.supported);
		UAM_ASSERT(limits::DeniesEveryCommand(preview.command_limits));
		WriteAgentSource(source, ImportFrontmatter(frontmatter + shell + "(pwd)\n"));
		preview = AgentDefinitionService::PreviewProviderAgentImport(uam::provider_ids::kClaudeCli, source);
		UAM_ASSERT(!preview.supported);
		UAM_ASSERT(preview.error.find(shell + "(pwd)") != std::string::npos);
	}

	// A replacement cannot drop an imported agent's command limits.
	WriteAgentSource(no_bash, ImportFrontmatter("name: no-bash\ndescription: Now with shell\n"));
	auto replace = ImportRequest(uam::provider_ids::kClaudeCli, no_bash, "write");
	replace.replace_existing = true;
	UAM_ASSERT(!AgentDefinitionService::ImportProviderAgent(data, {}, replace, nullptr, &error));
	UAM_ASSERT(error.starts_with("allowCommands/denyCommands:"));
}

#if UAM_ENABLE_RUNTIME_COPILOT_CLI
UAM_TEST(AgentCommandLimitsUserMentionUsesTheSelectedAgentAfterAnIdleSwitch)
{
	TempDir temp("uam-selected-agent-mention-limits");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const fs::path workspace = temp.root / "workspace";
	WriteAgentSource(workspace / ".uam" / "agents" / "limited.md", AgentFile("limited", "denyCommands: [\"git push\"]\n"));
	WriteAgentSource(workspace / ".uam" / "agents" / "reader.md", AgentFile("reader", "", "read"));

	ChatSession chat = ChatDomainService().CreateNewChat({}, uam::provider_ids::kCopilotCli);
	chat.execution_host_id = "local";
	chat.routing_mode = "explicit";
	chat.workspace_directory = workspace.string();
	chat.uam_agent_id = "limited";
	app.chats.push_back(chat);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));

	auto previous = std::make_unique<uam::AcpSessionState>();
	previous->chat_id = chat.id;
	previous->provider_id = chat.provider_id;
	previous->active_uam_agent_id = "build";
	previous->active_uam_agent_workspace_access = "write";
	app.acp_sessions.push_back(std::move(previous));

	const auto completion = [](const uam::ManagedInitialMentionResult&) { return true; };
	std::string error;
	const auto limited = uam::AgentRunScheduler::TryBeginInitialMention(app, chat.id, "@reader Check the fixture.", completion, &error);
	if (limited == uam::ManagedInitialMentionAdmission::Pending)
		(void)uam::AgentRunScheduler::QuiesceInitialForShutdown(app);
	UAM_ASSERT_EQ(limited, uam::ManagedInitialMentionAdmission::Rejected);
	UAM_ASSERT(error.starts_with("Copilot command limits"));
	UAM_ASSERT(app.agent_runs.empty() && app.managed_initial_mentions.empty());
	UAM_ASSERT_EQ(app.chats.size(), std::size_t{1});

	app.chats.front().uam_agent_id = "build";
	auto& idle = *app.acp_sessions.front();
	idle.active_uam_agent_id = "limited";
	idle.active_uam_agent_command_limits = {{{}, {"git push"}}};
	error.clear();
	const auto unrestricted = uam::AgentRunScheduler::TryBeginInitialMention(app, chat.id, "@reader Check the fixture.", completion, &error);
	(void)uam::AgentRunScheduler::QuiesceInitialForShutdown(app);
	UAM_ASSERT_EQ(unrestricted, uam::ManagedInitialMentionAdmission::Pending);
}

UAM_TEST(AgentCommandLimitsSideChatMentionUsesSelectionOnlyWhenIdle)
{
	TempDir temp("uam-side-chat-mention-limits");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.execution_hosts = {uam::execution_hosts::LocalHost()};
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const fs::path workspace = temp.root / "workspace";
	WriteAgentSource(workspace / ".uam" / "agents" / "limited.md", AgentFile("limited", "denyCommands: [\"git push\"]\n"));
	WriteAgentSource(workspace / ".uam" / "agents" / "reader.md", AgentFile("reader", "", "read"));
	ChatSession chat = ChatDomainService().CreateNewChat({}, uam::provider_ids::kCopilotCli);
	chat.execution_host_id = "local";
	chat.routing_mode = "explicit";
	chat.workspace_directory = workspace.string();
	chat.temporary_parent_chat_id = "visible-owner";
	chat.uam_agent_id = "limited";
	app.chats.push_back(chat);
	UAM_ASSERT(ChatRepository::SaveChat(app.data_root, app.chats.front()));
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->provider_id = chat.provider_id;
	session->active_uam_agent_id = "build";
	session->active_uam_agent_workspace_access = "write";
	app.acp_sessions.push_back(std::move(session));

	bool handled = false;
	std::string error;
	UAM_ASSERT(!uam::AgentRunScheduler::TryEnqueueMention(app, chat.id, "@reader Inspect the fixture.", &handled, nullptr, &error));
	UAM_ASSERT(handled && error.starts_with("Copilot command limits"));
	UAM_ASSERT(app.agent_runs.empty() && app.chats.front().messages.empty());

	app.chats.front().uam_agent_id = "build";
	auto& bound = *app.acp_sessions.front();
	bound.active_uam_agent_id = "limited";
	bound.active_uam_agent_command_limits = {{{}, {"git push"}}};
	bound.processing = true;
	error.clear();
	UAM_ASSERT(!uam::AgentRunScheduler::TryEnqueueMention(app, chat.id, "@reader Inspect the fixture.", &handled, nullptr, &error));
	UAM_ASSERT(handled && error.starts_with("Copilot command limits"));
	UAM_ASSERT(app.agent_runs.empty());

	bound.processing = false;
	UAM_ASSERT(uam::AgentRunScheduler::TryEnqueueMention(app, chat.id, "@reader Inspect the fixture.", &handled, nullptr, &error));
	UAM_ASSERT(handled);
	UAM_ASSERT_EQ(app.agent_runs.size(), std::size_t{1});
	UAM_ASSERT(app.agent_runs.front().caller_command_limits.empty());
}

UAM_TEST(AgentCommandLimitsRefuseDelegationAndSurviveLedgerAndResume)
{
	TempDir temp("uam-agent-inherited-command-limits");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	const fs::path workspace = temp.root / "workspace";
	const fs::path agents = workspace / ".uam" / "agents";
	const limits::Limits root_limit{{}, {"git push"}};
	const limits::Limits parent_limit{{}, {"git commit"}};
	const limits::Limits child_limit{{{"git **"}}, {}};
	WriteAgentSource(agents / "reviewer.md", AgentFile("reviewer", "denyCommands: [\"git push\"]\n"));
	WriteAgentSource(agents / "child.md", AgentFile("child", "allowCommands: [\"git **\"]\n", "read"));
	const auto catalog = uam::AgentDefinitionService::Load(app.data_root, workspace);
	const auto child = std::ranges::find(catalog.definitions, std::string("child"), &uam::AgentDefinition::id);
	UAM_ASSERT(child != catalog.definitions.end());

	ChatSession root;
	root.id = "root";
	root.provider_id = uam::provider_ids::kCopilotCli;
	root.workspace_directory = workspace.string();
	root.created_at = uam::time::TimestampNow();
	root.uam_agent_id = "build";
	app.chats.push_back(root);

	std::string error;
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(app, root.id, "", "child", "Review.", nullptr, &error));
	UAM_ASSERT(error.starts_with("Copilot command limits"));
	app.chats.front().uam_agent_id = "reviewer";
	UAM_ASSERT(!uam::AgentRunScheduler::Enqueue(app, root.id, "", "plan", "Review.", nullptr, &error));
	UAM_ASSERT(error.starts_with("Copilot command limits"));
	UAM_ASSERT(app.agent_runs.empty() && app.queued_agent_run_ids.empty());
	UAM_ASSERT_EQ(app.chats.size(), std::size_t{1});

	// Simulate a run retained by a previous build. Launch refusal must preserve its inherited policy.
	const std::vector<limits::Limits> inherited{root_limit, parent_limit};
	AgentRun retained;
	retained.id = uam::AgentRunLedger::NewRunId();
	retained.root_chat_id = root.id;
	retained.transcript_chat_id = "retained-transcript";
	retained.agent_id = child->id;
	retained.provider_id = root.provider_id;
	retained.definition_hash = child->definition_hash;
	retained.definition_snapshot = child->markdown_snapshot;
	retained.definition_instructions = child->instructions;
	retained.caller_command_limits = inherited;
	retained.execution_capability = "copilot-native-agent-plugin";
	retained.task = "Review.";
	retained.effective_workspace_access = "read";
	retained.status = "interrupted";
	retained.created_at = retained.updated_at = root.created_at;
	UAM_ASSERT(uam::AgentRunLedger::Save(app.data_root, retained, &error));
	ChatSession child_chat = root;
	child_chat.id = retained.transcript_chat_id;
	child_chat.agent_run_id = retained.id;
	child_chat.uam_agent_id = retained.agent_id;
	app.chats.push_back(child_chat);

	const fs::path ledger = app.data_root / "agent-runs" / (retained.id + ".json");
	const std::string saved = ReadFile(ledger);
	const auto reloaded = uam::AgentRunLedger::LoadAllReadOnly(app.data_root);
	UAM_ASSERT_EQ(reloaded.runs.size(), std::size_t{1});
	UAM_ASSERT_EQ(reloaded.runs.front().caller_command_limits, inherited);
	app.agent_runs = reloaded.runs;
	const auto captured = uam::acp_detail::CapturedAgentCommandLimits(app, child_chat, child->id, child->markdown_snapshot);
	UAM_ASSERT_EQ(captured, (std::vector<limits::Limits>{child_limit, root_limit, parent_limit}));

	nlohmann::json malformed = nlohmann::json::parse(saved);
	malformed["callerCommandLimits"][0]["deny"] = "git push";
	UAM_ASSERT(uam::io::WriteTextFile(ledger, malformed.dump()));
	const auto rejected = uam::AgentRunLedger::LoadAllReadOnly(app.data_root);
	UAM_ASSERT(std::ranges::find(rejected.runs, retained.id, &AgentRun::id) == rejected.runs.end());
	UAM_ASSERT(uam::io::WriteTextFile(ledger, saved));

	std::string resumed_id;
	UAM_ASSERT(uam::AgentRunScheduler::ResumeInterrupted(app, retained.id, &resumed_id, &error));
	UAM_ASSERT_EQ(app.agent_runs.back().resumed_from_run_id, retained.id);
	UAM_ASSERT_EQ(app.agent_runs.back().caller_command_limits, inherited);
	UAM_ASSERT(!uam::acp_detail::ValidateCapturedAcpAgentPolicy(app, app.chats.back(), child->id,
	    child->markdown_snapshot, retained.execution_capability, &error));
	UAM_ASSERT(error.starts_with("Copilot command limits"));
}
#endif

#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
namespace
{
	/// <summary>A simulated permission callback for the shared command guard; responses go to a file sink.</summary>
	struct CommandLimitFixture
	{
		TempDir temp{"uam-agent-command-limit-acp"};
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;

		CommandLimitFixture(std::string tier, std::vector<limits::Limits> layers, std::vector<uam::command_rules::Rule> rules = {},
		    const std::string& provider = uam::provider_ids::kOpenCodeCli)
		{
			app.data_root = temp.root / "data";
			app.settings.permission_command_rules = std::move(rules);
			ChatSession chat;
			chat.id = "command-limits";
			chat.provider_id = provider;
			chat.execution_host_id = "local";
			chat.workspace_directory = temp.root.string();
			chat.approval_mode = "default";
			chat.command_safety_tier = std::move(tier);
			chat.messages.push_back({MessageRole::User, "Run the fixture"});
			chat.messages.push_back({MessageRole::Assistant, ""});
			app.chats.push_back(std::move(chat));
			auto owned = std::make_unique<uam::AcpSessionState>();
			session = owned.get();
			session->chat_id = app.chats.front().id;
			session->provider_id = app.chats.front().provider_id;
			session->protocol_kind = ProviderRuntimeRegistry::ResolveById(provider).AcpProtocolKind();
			session->session_id = "command-limits-native";
			session->running = session->processing = true;
			session->active_uam_agent_command_limits = std::move(layers);
			app.acp_sessions.push_back(std::move(owned));
			std::string error;
			UAM_ASSERT(PlatformServicesFactory::Instance().process_service.StartStdioProcess(*session, temp.root, StdioCatArgv(temp.root / "responses.bin"), &error));
		}

		~CommandLimitFixture()
		{
			auto& process = PlatformServicesFactory::Instance().process_service;
			process.StopStdioProcess(*session, true);
			process.CloseStdioProcessHandles(*session);
		}

		void Request(int id, const std::string& kind, const std::string& command)
		{
			const nlohmann::json frame = {
			    {"jsonrpc", "2.0"}, {"id", id}, {"method", "session/request_permission"},
			    {"params", {{"sessionId", session->session_id},
			        {"toolCall", {{"toolCallId", "tool-" + std::to_string(id)}, {"title", "Run a command"}, {"kind", kind}, {"rawInput", {{"command", command}}}}},
			        {"options", nlohmann::json::array({{{"optionId", "allow-once"}, {"name", "Allow once"}, {"kind", "allow_once"}},
			                                           {{"optionId", "reject-once"}, {"name", "Reject"}, {"kind", "reject_once"}}})}}}};
			uam::acp_detail::HandlePermissionRequest(app, *session, app.chats.front(), frame);
		}

		bool Waiting(int id) const { return session->waiting_for_permission && session->pending_permission.request_id_json == std::to_string(id); }

		bool Diagnostic(std::string_view reason) const
		{
			return std::ranges::any_of(session->diagnostics, [&](const uam::AcpDiagnosticEntryState& entry) { return entry.reason == reason; });
		}
	};
}

UAM_TEST(AgentCommandLimitsRefuseCommandsUnderEveryPermissionLevelIncludingYolo)
{
	const std::vector<limits::Limits> layers{{{"git **"}, {"git push"}}};
	for (const std::string tier : {"off", "acceptEdits", "aiReview", "yolo"})
	{
		CommandLimitFixture fixture(tier, layers);
		fixture.Request(1, "execute", "rm -rf build");
		UAM_ASSERT(!fixture.Waiting(1));
		UAM_ASSERT(fixture.Diagnostic("rejected_by_agent_command_limits"));
		UAM_ASSERT_EQ(uam::acp_detail::UpsertToolCall(*fixture.session, "tool-1").status, std::string(uam::acp_statuses::kFailed));
		fixture.Request(2, "execute", "git push origin main");
		UAM_ASSERT(!fixture.Waiting(2));
		// A command inside the limits follows the chat's own level: YOLO approves it, the others wait or review.
		fixture.Request(3, "execute", "git status");
		UAM_ASSERT_EQ(fixture.Waiting(3), tier != "yolo");
		UAM_ASSERT_EQ(fixture.Diagnostic(uam::acp_statuses::kAutoApproved), tier == "yolo");
		// Non-command requests are outside command limits.
		CommandLimitFixture edits(tier, layers);
		edits.Request(4, "edit", "");
		UAM_ASSERT(!edits.Diagnostic("rejected_by_agent_command_limits"));
	}
}

UAM_TEST(AgentCommandLimitsRunBeforeUserAllowRulesAndBlockManualApproval)
{
	uam::command_rules::Rule allow_rm;
	allow_rm.id = "allow-rm";
	allow_rm.action = uam::command_rules::Action::Allow;
	allow_rm.tool = uam::command_rules::Tool::Command;
	allow_rm.pattern = "rm";
	CommandLimitFixture fixture("aiReview", {{{}, {"rm"}}}, {allow_rm});
	fixture.Request(1, "execute", "rm build/output.txt");
	UAM_ASSERT(!fixture.Waiting(1));
	UAM_ASSERT(fixture.Diagnostic("rejected_by_agent_command_limits"));
	UAM_ASSERT(!fixture.Diagnostic("approved_by_rule"));

	// A request held for the user (here because the provider requires a decision) cannot be approved by hand either.
	uam::AcpPendingPermissionState pending;
	pending.request_id_json = "9";
	pending.kind = "execute";
	pending.execution_command = "rm -rf build";
	pending.options = {{"allow-once", "Allow once", "allow_once"}, {"reject-once", "Reject", "reject_once"}};
	std::string error;
	UAM_ASSERT(!uam::acp_detail::CapturedReadCeilingAllowsPermissionResponse(*fixture.session, pending, "allow-once", false, &error));
	UAM_ASSERT(error.find("command limits") != std::string::npos);
	UAM_ASSERT(uam::acp_detail::CapturedReadCeilingAllowsPermissionResponse(*fixture.session, pending, "reject-once", false, &error));
	UAM_ASSERT(uam::acp_detail::CapturedReadCeilingAllowsPermissionResponse(*fixture.session, pending, "", true, &error));
	pending.execution_command = "ls";
	pending.options.push_back({"allow-always", "Always allow", "allow_always"});
	UAM_ASSERT(uam::acp_detail::CapturedReadCeilingAllowsPermissionResponse(*fixture.session, pending, "allow-once", false, &error));
	UAM_ASSERT(!uam::acp_detail::CapturedReadCeilingAllowsPermissionResponse(*fixture.session, pending, "allow-always", false, &error));
	UAM_ASSERT(error.find("one-time approvals") != std::string::npos);
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById(fixture.session->provider_id);
	UAM_ASSERT(uam::acp_detail::CapturedReadCeilingAllowsSavedPermissionResponse(*fixture.session, pending,
	    runtime.OnAcpBuildPermissionResponse(*fixture.session, pending, "allow-once", false)));
	UAM_ASSERT(!uam::acp_detail::CapturedReadCeilingAllowsSavedPermissionResponse(*fixture.session, pending,
	    runtime.OnAcpBuildPermissionResponse(*fixture.session, pending, "allow-always", false)));
}

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
UAM_TEST(AgentCommandLimitsClassifyClaudeShellRequests)
{
	for (const std::string tool : {"Bash", "PowerShell", "Monitor"})
	{
		CommandLimitFixture fixture("yolo", {{{}, {"**"}}}, {}, uam::provider_ids::kClaudeCli);
		const nlohmann::json frame{{"type", "control_request"}, {"request_id", "command-1"},
		    {"request", {{"subtype", "can_use_tool"}, {"tool_name", tool}, {"tool_use_id", "tool-1"},
		                 {"input", {{"command", "pwd"}}}}}};
		UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, *fixture.session, fixture.app.chats.front(), frame.dump()));
		UAM_ASSERT(!fixture.session->waiting_for_permission);
		UAM_ASSERT(fixture.Diagnostic("rejected_by_agent_command_limits"));
	}
}

UAM_TEST(AgentCommandLimitsKeepClaudeMonitorWebSocketsUnderFetchRules)
{
	const std::string frame = R"({"type":"control_request","request_id":"monitor","request":{"subtype":"can_use_tool","tool_name":"Monitor","tool_use_id":"fixture","input":{"ws":{"url":"wss://example.invalid/events"}}}})";
	uam::command_rules::Rule fetch_deny;
	fetch_deny.id = "deny-fetch";
	fetch_deny.action = uam::command_rules::Action::Deny;
	fetch_deny.tool = uam::command_rules::Tool::Fetch;
	{
		CommandLimitFixture fixture("off", {}, {fetch_deny}, uam::provider_ids::kClaudeCli);
		UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, *fixture.session, fixture.app.chats.front(), frame));
		UAM_ASSERT(!fixture.session->waiting_for_permission);
		UAM_ASSERT(fixture.Diagnostic("denied_by_rule"));
	}
	{
		CommandLimitFixture fixture("off", {}, {}, uam::provider_ids::kClaudeCli);
		UAM_ASSERT(uam::ProcessAcpLineForTests(fixture.app, *fixture.session, fixture.app.chats.front(), frame));
		UAM_ASSERT(fixture.session->waiting_for_permission);
		const auto& permission = fixture.session->pending_permission;
		UAM_ASSERT_EQ(permission.kind, std::string("fetch"));
		UAM_ASSERT(permission.execution_command.empty());
		UAM_ASSERT(permission.content.find("wss://example.invalid/events") != std::string::npos);
	}
}
#endif
#endif
