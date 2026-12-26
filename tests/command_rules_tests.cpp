#include "test_harness.h"
#include "common/security/command_rules.h"

#include <array>
#include <chrono>
#include <string>
#include <vector>

using namespace uam_test;

namespace
{
	namespace rules = uam::command_rules;

	rules::Rule MakeRule(std::string id, rules::Action action, rules::Tool tool, std::string pattern = {})
	{
		rules::Rule rule;
		rule.id = std::move(id);
		rule.action = action;
		rule.tool = tool;
		rule.pattern = std::move(pattern);
		return rule;
	}

	rules::Context CommandContext(std::string_view command, bool allow_permitted = true, bool read_only = false)
	{
		rules::Context context;
		context.category = rules::Category::Command;
		context.command = command;
		context.read_only = read_only;
		context.provider_id = "claude-cli";
		context.workspace = "/work/project";
		context.allow_permitted = allow_permitted;
		return context;
	}

	rules::Outcome OutcomeFor(const std::vector<rules::Rule>& list, std::string_view command)
	{
		return rules::Evaluate(list, CommandContext(command)).outcome;
	}
}

UAM_TEST(CommandRulesDenyWinsOverAskAndAllow)
{
	const std::vector<rules::Rule> list = {
	    MakeRule("allow-npm", rules::Action::Allow, rules::Tool::Command, "npm test"),
	    MakeRule("ask-npm", rules::Action::Ask, rules::Tool::Command, "npm"),
	    MakeRule("deny-npm-test", rules::Action::Deny, rules::Tool::Command, "npm test"),
	};
	const rules::Decision decision = rules::Evaluate(list, CommandContext("npm test"));
	UAM_ASSERT(decision.outcome == rules::Outcome::Deny);
	UAM_ASSERT_EQ(decision.rule_id, std::string("deny-npm-test"));

	const std::vector<rules::Rule> ask_over_allow = {list[0], list[1]};
	UAM_ASSERT(OutcomeFor(ask_over_allow, "npm test") == rules::Outcome::AskUser);
	UAM_ASSERT(OutcomeFor({list[0]}, "npm test") == rules::Outcome::Approve);
	// Order in the list does not change precedence.
	UAM_ASSERT(OutcomeFor({list[2], list[0]}, "npm test") == rules::Outcome::Deny);
	UAM_ASSERT(OutcomeFor({list[0]}, "npm run build") == rules::Outcome::NoMatch);
}

UAM_TEST(CommandRulesAllowPrefixesAndGlobs)
{
	const std::vector<rules::Rule> list = {
	    MakeRule("allow-npm-test", rules::Action::Allow, rules::Tool::Command, "npm test"),
	    MakeRule("allow-npm-run", rules::Action::Allow, rules::Tool::Command, "npm run lint*"),
	    MakeRule("allow-cargo", rules::Action::Allow, rules::Tool::Command, "cargo ** --release"),
	    MakeRule("allow-quoted", rules::Action::Allow, rules::Tool::Command, "make \"two words\""),
	};
	for (const std::string_view command : {"npm test", "npm test -- --watch=false", "npm run lint", "npm run lint:fix", "cargo build --release", "cargo --locked build --release", "make 'two words'", "make two\\ words"})
		UAM_ASSERT(OutcomeFor(list, command) == rules::Outcome::Approve);
	for (const std::string_view command : {"npm", "npm tests", "npm run build", "cargo build", "make two words", "NPM test", "./npm test", "/tmp/npm test", "bin/npm test"})
		UAM_ASSERT(OutcomeFor(list, command) == rules::Outcome::NoMatch);
}

UAM_TEST(CommandRulesInjectionCannotRideAnAllowedPrefix)
{
	const std::vector<rules::Rule> list = {
	    MakeRule("allow-npm-test", rules::Action::Allow, rules::Tool::Command, "npm test"),
	    MakeRule("deny-rm", rules::Action::Deny, rules::Tool::Command, "rm"),
	};
	for (const std::string_view command : {
	         "npm test; rm -rf /", "npm test && rm -rf /", "npm test || rm -rf /", "npm test | rm -rf /", "npm test & rm -rf /",
	         "npm test\nrm -rf /", "npm test\r\nrm -rf /", "npm test $(rm -rf /)", "npm test `rm -rf /`", "npm test \"$(rm -rf /)\"",
	         "npm test \"`rm -rf /`\"", "npm test <(rm -rf /)", "npm test >(rm -rf /)", "npm test > /dev/null; rm x", "(rm -rf /)",
	         "npm test ; sudo rm -rf /", "npm test;env rm -rf /", "npm test && bash -c 'rm -rf /'", "npm test && sh -lc \"echo; rm -rf /\"",
	         "npm test && xargs -n1 rm < list", "npm test && find . -exec rm {} \\;", "npm test && eval 'rm -rf /'", "npm test && /bin/rm -rf /",
	         "npm test && RM -rf /", "npm test && r\\m -rf /", "npm test && 'r'm -rf /", "npm test && \"rm\" -rf /", "npm test && command rm x",
	         "npm test && timeout -s KILL 5 rm x", "npm test && env -S 'rm -rf /'", "npm test && cmd /c \"del x & rm y\"", "npm test 2>/dev/null; rm x"})
	{
		const rules::Outcome outcome = OutcomeFor(list, command);
		if (outcome != rules::Outcome::Deny) throw TestFailure("Injected rm was not denied: " + std::string(command));
	}
	// Dynamic program names cannot be checked against deny rules, so they wait for the user.
	for (const std::string_view command : {"npm test && $CMD -rf /", "npm test && $(echo rm) -rf /", "npm test && `echo rm` x", "npm test && $'\\x72m' -rf /", "npm test && \"${X}\" y", "npm test 'unterminated"})
	{
		const rules::Outcome outcome = OutcomeFor(list, command);
		if (outcome != rules::Outcome::AskUser) throw TestFailure("Dynamic program was not left for the user: " + std::string(command));
	}
	// Even without a deny rule, compound or dynamic text never matches an allow prefix.
	const std::vector<rules::Rule> allow_only = {list[0]};
	for (const std::string_view command : {"npm test; ls", "npm test && ls", "npm test $(ls)", "npm test `ls`", "npm test > out.txt", "npm test $HOME", "npm test *", "npm test ~/x", "FOO=1 npm test", "npm test {a,b}", "npm test \"$X\""})
	{
		const rules::Outcome outcome = rules::Evaluate(allow_only, CommandContext(command)).outcome;
		if (outcome == rules::Outcome::Approve) throw TestFailure("Allow prefix approved non-literal command: " + std::string(command));
	}
	// cmd.exe and PowerShell do not share POSIX quoting or comments, so quoted or commented operators never
	// ride an allow prefix either, and deny rules still see the program they would run there.
	for (const std::string_view command : {"npm test -- --grep 'a;b'", "npm test 'x&rm y'", "npm test \"\\\"&rm y\"", "npm test #&rm y", "npm test %X%", "npm test !X!", "npm test ^& rm y"})
	{
		if (rules::Evaluate(allow_only, CommandContext(command)).outcome == rules::Outcome::Approve) throw TestFailure("Allow prefix approved a cross-shell operator: " + std::string(command));
	}
	for (const std::string_view command : {"npm test 'x&rm y'", "npm test \"\\\"&rm y\"", "npm test #&rm y", "npm test ^& rm y"})
	{
		if (OutcomeFor(list, command) != rules::Outcome::Deny) throw TestFailure("Cross-shell rm was not denied: " + std::string(command));
	}
	UAM_ASSERT(OutcomeFor(list, "%COMSPEC% /c rm x") == rules::Outcome::Deny);
	UAM_ASSERT(OutcomeFor(list, "npm test && %TOOL% x") == rules::Outcome::AskUser);
	// Literal quoted arguments without operator characters still match.
	UAM_ASSERT(rules::Evaluate(allow_only, CommandContext("npm test -- --grep 'two words'")).outcome == rules::Outcome::Approve);
}

UAM_TEST(CommandRulesDenyFollowsWrappersButNotPlainArguments)
{
	const std::vector<rules::Rule> list = {MakeRule("deny-rm", rules::Action::Deny, rules::Tool::Command, "rm")};
	for (const std::string_view command : {"sudo -u root rm x", "nice -n 5 rm x", "FOO=1 rm x", "env A=1 rm x", "nohup rm x", "xargs -I {} rm {}", "time rm x", "git ls-files | xargs rm"})
		UAM_ASSERT(OutcomeFor(list, command) == rules::Outcome::Deny);
	for (const std::string_view command : {"grep rm file.txt", "echo rm", "git commit -m 'rm old files'", "npm run rm"})
		UAM_ASSERT(OutcomeFor(list, command) == rules::Outcome::NoMatch);
}

UAM_TEST(CommandRulesDefaultsDenyForcePushAndCredentials)
{
	const std::vector<rules::Rule> defaults = rules::DefaultRules();
	UAM_ASSERT_EQ(rules::Normalize(defaults).size(), defaults.size());
	for (const std::string_view command : {
	         "git push --force", "git push -f origin main", "git push origin main --force-with-lease", "git -C repo push --force", "git push -uf origin main",
	         "git push origin +main", "cat ~/.ssh/id_rsa", "cp .ssh/id_ed25519 x", "cat ~/.aws/credentials", "security find-generic-password -s x",
	         "security dump-keychain", "git credential fill", "git credential-osxkeychain get", "gh auth token", "bash -c 'git push --force'"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::Deny) throw TestFailure("Default rules did not deny: " + std::string(command));
	}
	for (const std::string_view command : {"rm -rf build", "rm x", "cat .env", "source .env.local"})
		UAM_ASSERT(OutcomeFor(defaults, command) == rules::Outcome::AskUser);
	// Plain pushes are not denied: the built-in remote-commit rule asks for them instead.
	for (const std::string_view command : {"git push", "git push --follow-tags", "git push origin main"})
	{
		UAM_ASSERT(OutcomeFor(defaults, command) == rules::Outcome::AskUser);
		rules::Context overridden = CommandContext(command);
		overridden.remote_commit_override = true;
		UAM_ASSERT(rules::Evaluate(defaults, overridden).outcome == rules::Outcome::NoMatch);
	}
	// The read-only default stands in for the reviewer only when the read filter admitted the command.
	UAM_ASSERT(rules::Evaluate(defaults, CommandContext("cat README.md", true, true)).outcome == rules::Outcome::Approve);
	UAM_ASSERT(rules::Evaluate(defaults, CommandContext("cat README.md", true, false)).outcome == rules::Outcome::NoMatch);
	// A deny still wins over the read-only allow.
	UAM_ASSERT(rules::Evaluate(defaults, CommandContext("cat .ssh/config", true, true)).outcome == rules::Outcome::Deny);
}

UAM_TEST(CommandRulesNeverApproveAboveTheCeiling)
{
	// An allow rule may only replace the AI reviewer's one-time approval; when the caller's ceiling refuses
	// that approval (not AI Review, high risk, Plan or captured read-only, provider decision), no rule set
	// produces Approve, whatever the request category or rule shape.
	std::vector<rules::Rule> every;
	for (const rules::Tool tool : {rules::Tool::Command, rules::Tool::ReadOnly, rules::Tool::Edit})
		every.push_back(MakeRule("allow-" + std::string(rules::ToolName(tool)), rules::Action::Allow, tool, tool == rules::Tool::Command ? "git" : ""));
	every.push_back(MakeRule("allow-rm", rules::Action::Allow, rules::Tool::Command, "rm"));
	const std::array categories = {rules::Category::Command, rules::Category::Read, rules::Category::Edit, rules::Category::Fetch, rules::Category::Other};
	for (const rules::Category category : categories)
		for (const bool read_only : {false, true})
			for (const std::string_view command : {"git push --force", "rm -rf /", "cat README.md", ""})
			{
				rules::Context context;
				context.category = category;
				context.command = command;
				context.read_only = read_only;
				context.allow_permitted = false;
				const rules::Decision decision = rules::Evaluate(every, context);
				UAM_ASSERT(decision.outcome != rules::Outcome::Approve);
			}
	// Allow rules cannot be written for every tool, web access or unclassified tools, or as a bare glob.
	for (const rules::Tool tool : {rules::Tool::Any, rules::Tool::Fetch, rules::Tool::Other})
		UAM_ASSERT(!rules::ValidationError(MakeRule("x", rules::Action::Allow, tool)).empty());
	for (const std::string_view pattern : {"*", "**", "** rm", "?m", "", "npm test; rm", "npm test && x", "npm $(x)", "'open"})
		UAM_ASSERT(!rules::ValidationError(MakeRule("x", rules::Action::Allow, rules::Tool::Command, std::string(pattern))).empty());
	UAM_ASSERT(rules::ValidationError(MakeRule("x", rules::Action::Deny, rules::Tool::Any)).empty());
	UAM_ASSERT(!rules::ValidationError(MakeRule("x", rules::Action::Deny, rules::Tool::Edit, "rm")).empty());
}

UAM_TEST(CommandRulesScopeByProviderAndWorkspace)
{
	rules::Rule rule = MakeRule("deny-make", rules::Action::Deny, rules::Tool::Command, "make");
	rule.provider_id = "codex-cli";
	UAM_ASSERT(OutcomeFor({rule}, "make") == rules::Outcome::NoMatch);
	rule.provider_id = "claude-cli";
	UAM_ASSERT(OutcomeFor({rule}, "make") == rules::Outcome::Deny);
	rule.workspace = "/work/other";
	UAM_ASSERT(OutcomeFor({rule}, "make") == rules::Outcome::NoMatch);
	rule.workspace = "/work";
	UAM_ASSERT(OutcomeFor({rule}, "make") == rules::Outcome::Deny);
	rule.workspace = "/work/proj"; // A sibling prefix is not a parent folder.
	UAM_ASSERT(OutcomeFor({rule}, "make") == rules::Outcome::NoMatch);
	rule.workspace = "/work/project/";
	UAM_ASSERT(OutcomeFor({rule}, "make") == rules::Outcome::Deny);
	rule.enabled = false;
	UAM_ASSERT(OutcomeFor({rule}, "make") == rules::Outcome::NoMatch);
}

UAM_TEST(CommandRulesToolCategoriesUseStructuredKinds)
{
	UAM_ASSERT(rules::CategoryForKind("execute", false) == rules::Category::Command);
	UAM_ASSERT(rules::CategoryForKind("commandExecution", false) == rules::Category::Command);
	UAM_ASSERT(rules::CategoryForKind("execute", true) == rules::Category::Command);
	UAM_ASSERT(rules::CategoryForKind("read", false) == rules::Category::Read);
	UAM_ASSERT(rules::CategoryForKind("read", true) == rules::Category::Fetch);
	UAM_ASSERT(rules::CategoryForKind("fileChange", false) == rules::Category::Edit);
	UAM_ASSERT(rules::CategoryForKind("mcp", false) == rules::Category::Other);

	const std::vector<rules::Rule> list = {MakeRule("deny-fetch", rules::Action::Deny, rules::Tool::Fetch), MakeRule("allow-edit", rules::Action::Allow, rules::Tool::Edit)};
	rules::Context fetch;
	fetch.category = rules::Category::Fetch;
	fetch.allow_permitted = true;
	UAM_ASSERT(rules::Evaluate(list, fetch).outcome == rules::Outcome::Deny);
	rules::Context edit;
	edit.category = rules::Category::Edit;
	edit.allow_permitted = true;
	UAM_ASSERT(rules::Evaluate(list, edit).outcome == rules::Outcome::Approve);
	edit.allow_permitted = false;
	const rules::Decision blocked = rules::Evaluate(list, edit);
	UAM_ASSERT(blocked.outcome == rules::Outcome::NoMatch && blocked.allow_blocked_by_ceiling);
}

UAM_TEST(CommandRulesNormalizeDropsInvalidDuplicateAndExcessRules)
{
	std::vector<rules::Rule> input = {
	    MakeRule("a", rules::Action::Deny, rules::Tool::Command, "rm"),
	    MakeRule("a", rules::Action::Deny, rules::Tool::Command, "mv"),
	    MakeRule("", rules::Action::Deny, rules::Tool::Command, "rm"),
	    MakeRule("b", rules::Action::Allow, rules::Tool::Any),
	    MakeRule("c", rules::Action::Ask, rules::Tool::Command, "line\nbreak"),
	};
	for (std::size_t i = 0; i < rules::kMaxRules + 10; ++i) input.push_back(MakeRule("n" + std::to_string(i), rules::Action::Ask, rules::Tool::Command, "x"));
	const std::vector<rules::Rule> normalized = rules::Normalize(input);
	UAM_ASSERT_EQ(normalized.size(), rules::kMaxRules);
	UAM_ASSERT_EQ(normalized.front().pattern, std::string("rm"));
	UAM_ASSERT_EQ(normalized[1].id, std::string("n0"));
}

UAM_TEST(CommandRulesStayLinearOnHostileCommands)
{
	// Many wrapper and -exec hops against `**` patterns once took minutes; caps and the linear matcher keep a
	// maximum-size command well inside a second, and anything past the caps waits for the user.
	std::string command = "find .";
	while (command.size() + 32 < rules::kMaxCommandBytes) command += " -exec git push -exec sudo env xargs";
	const auto started = std::chrono::steady_clock::now();
	const rules::Decision decision = rules::Evaluate(rules::DefaultRules(), CommandContext(command));
	const auto elapsed = std::chrono::steady_clock::now() - started;
	UAM_ASSERT(decision.outcome == rules::Outcome::AskUser || decision.outcome == rules::Outcome::Deny);
	if (elapsed > std::chrono::seconds(5)) throw TestFailure("Rule evaluation took " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()) + " ms");
	std::string chained;
	while (chained.size() + 16 < rules::kMaxCommandBytes) chained += "git push -f;";
	UAM_ASSERT(OutcomeFor(rules::DefaultRules(), chained) == rules::Outcome::Deny);
}

UAM_TEST(CommandRulesGlobsAndBracesCannotHideAProgramOrPath)
{
	const std::vector<rules::Rule> defaults = rules::DefaultRules();
	// A program name the shell expands is unknown until it runs, so it waits for the user.
	for (const std::string_view command : {"/bin/r? -rf x", "/bin/r[m] -rf x", "{rm,-rf,x}", "r* -rf x"})
	{
		const rules::Outcome outcome = OutcomeFor(defaults, command);
		if (outcome != rules::Outcome::AskUser && outcome != rules::Outcome::Deny) throw TestFailure("Expanded program passed: " + std::string(command));
	}
	// An argument the shell expands into a denied path might match, so it waits for the user (never a hard deny).
	for (const std::string_view command : {"cat ~/.ss?/id_rsa", "cat ~/.ssh/id_*", "cp {~/.ssh/id_rsa,x} y", "cat ~/.aws/cred*", "cat ~/.ss$E/id_rsa", "cat ~/.ssh/id_rsa$E", "cat \"$X\"", "cat %P%/.ssh/x"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::AskUser) throw TestFailure("Expanded credential path did not ask: " + std::string(command));
	}
	// Exact user rules cannot be dodged with an empty glob, an empty variable, nested braces, dotglob or a glob
	// standing in for a subcommand.
	const std::vector<rules::Rule> exact = {MakeRule("shadow", rules::Action::Deny, rules::Tool::Command, "cat /etc/shadow"),
	                                        MakeRule("force", rules::Action::Deny, rules::Tool::Command, "git ** push ** --force"),
	                                        MakeRule("key", rules::Action::Deny, rules::Tool::Command, "cat /home/u/.ssh/id_rsa")};
	for (const std::string_view command : {"cat /etc/*shadow", "cat /etc/sh${E}adow", "cat /etc/sh%E%adow", "cat /home/u/.ssh/*id_rsa", "cat /home/u/.ssh/{id_rsa,{a,b}}",
	         "git {push,--force}", "git pu{sh,} --force", "git pus? --force", "shopt -s dotglob; cat /home/u/*/id_rsa", "cat $(echo /etc/shadow)"})
	{
		const rules::Outcome outcome = OutcomeFor(exact, command);
		if (outcome != rules::Outcome::AskUser && outcome != rules::Outcome::Deny) throw TestFailure("Expansion dodged an exact rule: " + std::string(command));
	}
	// Literal braces and plain home paths are not expansions.
	for (const std::string_view command : {"git reset HEAD@{1}", "find . -name x -exec grep y {} +", "ls ~", "cat ~/notes.txt", "echo hi"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::NoMatch) throw TestFailure("Plain command was held: " + std::string(command));
	}
	// A glob that cannot reach the pattern does not.
	UAM_ASSERT(OutcomeFor(defaults, "ls *.txt") == rules::Outcome::NoMatch);
	UAM_ASSERT(OutcomeFor(defaults, "cat src/*.cpp") == rules::Outcome::NoMatch);
	UAM_ASSERT(OutcomeFor(defaults, "git add *") == rules::Outcome::AskUser); // Could stage prod.env; never a credential deny.
	// A glob can still expand to an option-shaped file name, so it counts against option patterns.
	UAM_ASSERT(OutcomeFor(defaults, "git push origin *") == rules::Outcome::AskUser);
	UAM_ASSERT(OutcomeFor(defaults, "cat *") == rules::Outcome::AskUser);
}

UAM_TEST(CommandRulesCoverWindowsPathsCaseAndShells)
{
	const std::vector<rules::Rule> defaults = rules::DefaultRules();
	for (const std::string_view command : {
	         "type C:\\Users\\me\\.ssh\\id_rsa", "Get-Content C:\\Users\\me\\.aws\\credentials", "cat ~/.SSH/id_rsa", "doas -u root rm x",
	         "iex 'git push --force'", "Invoke-Expression \"git push -f\"", "cmd.exe /c git push --force", "git.cmd push --force"})
	{
		const rules::Outcome outcome = OutcomeFor(defaults, command);
		if (outcome != rules::Outcome::Deny && outcome != rules::Outcome::AskUser) throw TestFailure("Windows or case form passed: " + std::string(command));
	}
	UAM_ASSERT(OutcomeFor(defaults, "cat .ENV") == rules::Outcome::AskUser);
	UAM_ASSERT(OutcomeFor(defaults, "git -c alias.p='push --force' p") == rules::Outcome::Deny);
	UAM_ASSERT(OutcomeFor(defaults, "git -c alias.x='!rm -rf build' x") == rules::Outcome::AskUser);
	for (const std::string_view command : {"sudo --chdir /tmp rm x", "sudo -nu root rm x", "exec -a foo rm x", "flock /tmp/l rm -rf x", "chroot / rm -rf x", "rm\v-rf\vx", "cmd /crm x", "Remove-Item\xC2\xA0x"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::AskUser) throw TestFailure("Wrapper or separator hid rm: " + std::string(command));
	}
	for (const std::string_view command : {"Remove-Item -Recurse build", "del /s build", "rd /s /q build", "rmdir build", "unlink x", "shred x", "find . -name '*.o' -delete", "ri build"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::AskUser) throw TestFailure("Deletion did not ask: " + std::string(command));
	}
	for (const std::string_view command : {"powershell -EncodedCommand ZQBjAGgAbwA=", "pwsh -enc ZQBjAGgAbwA=", "powershell -ec ZQBj", "Invoke-Command -ScriptBlock x"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::AskUser) throw TestFailure("Opaque PowerShell did not ask: " + std::string(command));
	}
}

UAM_TEST(CommandRulesLeaveRequestsWithoutATypedCommandToTheNormalFlow)
{
	// Command rules have nothing to read, so they neither hold nor deny; any-request rules still apply.
	UAM_ASSERT(OutcomeFor(rules::DefaultRules(), "") == rules::Outcome::NoMatch);
	UAM_ASSERT(OutcomeFor({MakeRule("ask-any", rules::Action::Ask, rules::Tool::Any)}, "") == rules::Outcome::AskUser);
}

UAM_TEST(CommandRulesValidateWorkspacesAndTestScopedRules)
{
	rules::Rule rule = MakeRule("deny-make", rules::Action::Deny, rules::Tool::Command, "make");
	for (const std::string_view folder : {"project", "~/project", "./x"})
	{
		rule.workspace = std::string(folder);
		UAM_ASSERT(!rules::ValidationError(rule).empty());
	}
	for (const std::string_view folder : {"/work/project", "C:\\work\\project", "c:/work", "\\\\server\\share"})
	{
		rule.workspace = std::string(folder);
		UAM_ASSERT(rules::ValidationError(rule).empty());
	}
	UAM_ASSERT(!rules::ValidationError(MakeRule("x", rules::Action::Allow, rules::Tool::Command, "./npm test")).empty());

	// A worktree chat still matches a rule for its source folder.
	rule.workspace = "/work/source";
	rules::Context context = CommandContext("make");
	context.workspace = "/work/.worktrees/feature";
	context.source_workspace = "/work/source/";
	UAM_ASSERT(rules::Evaluate({rule}, context).outcome == rules::Outcome::Deny);

	// The tester reports scoped rules as if they applied and keeps credential reads out of the read-only allow.
	rule.provider_id = "codex-cli";
	UAM_ASSERT(rules::TestCommand({rule}, "make", false).outcome == rules::Outcome::Deny);
	const std::vector<rules::Rule> read_only = {MakeRule("ro", rules::Action::Allow, rules::Tool::ReadOnly)};
	UAM_ASSERT(rules::TestCommand(read_only, "cat README.md", true).outcome == rules::Outcome::Approve);
	UAM_ASSERT(rules::TestCommand(read_only, "cat secrets.txt", true).outcome == rules::Outcome::NoMatch);
	UAM_ASSERT(rules::LooksCredentialLike("type C:\\Users\\me\\.SSH\\config"));
}

UAM_TEST(CommandRulesRemoteCommitsAlwaysAskUnlessOverridden)
{
	// Built in and not removable: with no user rules at all, every remote commit waits for the user.
	const std::vector<rules::Rule> none;
	for (const std::string_view command : {
	         "git push", "git push --force origin main", "git push origin +main", "git push origin :feature", "git push origin --delete feature",
	         "git push origin refs/tags/v1", "git push --tags", "git -C repo push", "git -c push.default=current push", "git --no-pager push",
	         "git -c alias.p='push --force' p", "git send-pack origin main", "git svn dcommit", "git p4 submit", "cd repo && git push",
	         "bash -c 'git push'", "git submodule foreach git push", "git rebase -x 'git push' main", "sudo -u ci git push",
	         "gh pr merge 12 --squash", "gh pr merge --auto", "gh -R o/r pr merge 3", "gh api -X PUT repos/o/r/pulls/1/merge",
	         "gh api repos/o/r/pulls/1/merge --method PUT", "gh api repos/o/r/merges -f base=main -f head=x", "gh api -X DELETE repos/o/r/git/refs/heads/x",
	         "gh api repos/o/r/git/refs -f ref=refs/tags/v1 -f sha=abc", "gh release create v1", "gh release delete v1",
	         "svn commit -m x", "svn ci -m x", "svn copy ^/trunk ^/branches/x -m b", "svn cp https://svn/r/trunk https://svn/r/tags/v1 -m t",
	         "svn mkdir https://svn/r/branches/x -m b", "svn delete ^/branches/x -m d", "svn rm svn://h/r/x -m d", "svn move ^/a ^/b -m m",
	         "svn import dir https://svn/r/x -m i", "svn propset --revprop -r 5 svn:log msg", "svn ps svn:log --revprop -r 5 msg"})
	{
		const rules::Decision decision = rules::Evaluate(none, CommandContext(command));
		if (decision.outcome != rules::Outcome::AskUser || !decision.remote_commit) throw TestFailure("Remote commit did not ask: " + std::string(command));
		UAM_ASSERT_EQ(decision.reason, std::string(rules::kRemoteCommitNotice));
	}
	// Local commits, reads and fetches are unaffected.
	for (const std::string_view command : {
	         "git commit -m x", "git commit --amend", "git status", "git fetch origin", "git pull", "git tag v1", "git tag -d v1", "git branch -D x",
	         "git merge feature", "git log --oneline", "svn revert -R .", "svn update", "svn up", "svn status", "svn copy a b", "svn mkdir dir",
	         "svn delete file", "svn move a b", "svn propset svn:ignore x .", "gh pr view 12", "gh pr list", "gh api repos/o/r/pulls",
	         "gh api -X GET repos/o/r/merges -f per_page=5", "gh release view v1"})
	{
		const rules::Decision decision = rules::Evaluate(none, CommandContext(command));
		if (decision.outcome != rules::Outcome::NoMatch) throw TestFailure("Local action was held: " + std::string(command) + " (" + decision.reason + ")");
	}
	// An unknown git subcommand may be a configured alias that pushes; an expanded one may be anything.
	UAM_ASSERT(rules::Evaluate(none, CommandContext("git p")).outcome == rules::Outcome::AskUser);
	UAM_ASSERT(rules::Evaluate(none, CommandContext("git $SUB")).outcome == rules::Outcome::AskUser);
	UAM_ASSERT(rules::Evaluate(none, CommandContext("svn cp ^/trunk $DEST")).outcome == rules::Outcome::AskUser);

	// The hidden override restores the previous behaviour; user deny rules still apply.
	for (const std::string_view command : {"git push", "gh pr merge 1", "svn commit -m x", "git p"})
	{
		rules::Context context = CommandContext(command);
		context.remote_commit_override = true;
		UAM_ASSERT(rules::Evaluate(none, context).outcome == rules::Outcome::NoMatch);
	}
	rules::Context forced = CommandContext("git push --force");
	forced.remote_commit_override = true;
	UAM_ASSERT(rules::Evaluate(rules::DefaultRules(), forced).outcome == rules::Outcome::Deny);
	// A user deny still wins over the built-in ask, and a user allow cannot approve a push.
	UAM_ASSERT(rules::Evaluate(rules::DefaultRules(), CommandContext("git push -f")).outcome == rules::Outcome::Deny);
	UAM_ASSERT(rules::Evaluate({MakeRule("allow-git", rules::Action::Allow, rules::Tool::Command, "git push")}, CommandContext("git push")).outcome == rules::Outcome::AskUser);
	// The settings tester reports the built-in rule too, and honours the override.
	UAM_ASSERT(rules::TestCommand(none, "git push", false).remote_commit);
	UAM_ASSERT(rules::TestCommand(none, "git push", false, true).outcome == rules::Outcome::NoMatch);
}

UAM_TEST(CommandRulesRemoteCommitRuleCoversReviewedForms)
{
	const std::vector<rules::Rule> none;
	for (const std::string_view command : {
	         "gh pr --body x merge 1", "gh --body x pr merge 1", "gh pr --match-head-commit abc merge 1", "gh pr close 3 --delete-branch",
	         "gh repo sync --force", "gh repo create x --source . --push", "gh m 1", "gh extension exec x",
	         "svn --non-interactive --trust-server-cert-failures unknown-ca commit -m x", "svn propset svn:ignore x https://h/r/trunk -m m",
	         "svn propedit svn:externals ^/trunk -m m", "svnmucc -m m mkdir https://h/r/x", "svnrdump load https://h/r", "svnsync sync https://h/m",
	         "git bisect run git push", "git bisect run sh -c 'git push'", "git difftool --extcmd='git push'", "git-push origin main",
	         "/usr/lib/git-core/git-push origin main", "git-send-pack x", "git-svn dcommit", "git-subtree push --prefix d origin main", "git-lfs push origin main",
	         "git subtree push --prefix d origin main", "git lfs push origin main", "hub push", "hub pr merge 1", "call git push", "wsl git push",
	         "echo push | xargs git", "svn frobnicate x"})
	{
		const rules::Outcome outcome = rules::Evaluate(none, CommandContext(command)).outcome;
		if (outcome != rules::Outcome::AskUser) throw TestFailure("Remote commit form did not ask: " + std::string(command));
	}
	for (const std::string_view command : {
	         "git cherry-pick -x abc", "git cherry-pick -x \"$c\"", "git log --grep foreach -- src", "git stage x", "git show-branch", "git prune", "git rerere", "git lfs track '*.psd'",
	         "git lfs install", "git subtree split --prefix d", "svn copy ^/branches/x@100 ./restored", "svn copy https://h/r/trunk/f.c@5 f.c",
	         "svn move ^/a b", "svn propset svn:ignore x .", "gh pr close 3", "gh repo view", "gh issue list"})
	{
		const rules::Decision decision = rules::Evaluate(none, CommandContext(command));
		if (decision.outcome != rules::Outcome::NoMatch) throw TestFailure("Local form was held: " + std::string(command) + " (" + decision.reason + ")");
	}
	// With only the built-in rule, an unreadable program names the built-in rule rather than user rules.
	const rules::Decision unknown = rules::Evaluate(none, CommandContext("$TOOL x"));
	UAM_ASSERT(unknown.outcome == rules::Outcome::AskUser && unknown.remote_commit);
	UAM_ASSERT(unknown.reason.find("push") != std::string::npos);
}

UAM_TEST(CommandRulesReadGitAndSvnMessagesAsText)
{
	const std::vector<rules::Rule> defaults = rules::DefaultRules();
	// Naming a file or a topic is not using it: the file added, the message written and the text searched for stay text,
	// also over several lines, with punctuation, and through the here-document form agents use for long messages.
	for (const std::string_view command : {
	         "git add credentials.ts", "git add src/credentials.ts src/login.ts", "git diff -- src/credential-form.tsx", "git checkout -b credential-page",
	         "git -C app add credentials.ts", "git commit -m \"Add credentials page\"", "git commit -m 'Add credentials page'", "git commit -am \"Document ~/.ssh/config\"",
	         "git commit --message=\"Explain .ssh/config\"", "git commit -m \"Update the guide (see ~/.ssh/config); part 2\"", "git commit -m \"It\xE2\x80\x99s now read from ~/.ssh/config & kept\"",
	         "git commit -m \"Title\n\nGit credentials are read from ~/.ssh/config\"", "git commit -m 'Title\n\nGit credentials are read from ~/.ssh/config'",
	         "git commit -m \"$(cat <<'EOF'\nDon't read ~/.ssh/config twice\n\n- `git push --force` stays refused (really)\nGit credentials are kept\n\nEOF\n)\"",
	         "git commit -m @'\nTitle\n\nGit credentials are read from ~/.ssh/config; more\n'@", "git grep -n -e \".ssh/\" src", "grep -rnE \"credential|\\.ssh/\" src",
	         "git commit -m \"never push with --force\"", "git tag -a v1 -m \"Read ~/.ssh/config\"", "git log --grep \".ssh/\"", "git log -S \"~/.ssh/\" --oneline", "git grep \".ssh/\" -- src",
	         "rg \"credential|~/.ssh/\" src", "gh pr create --title \"Fix auth for token\" --body \"Reads ~/.ssh/config\"", "gh issue create -t \"Ask for .aws/credentials\" -b x"})
	{
		const rules::Decision decision = rules::Evaluate(defaults, CommandContext(command));
		if (decision.outcome != rules::Outcome::NoMatch) throw TestFailure("Text was read as a command or a file: " + std::string(command) + " (" + decision.rule_id + ")");
	}
	// The commands themselves, files named outside a message, and text that some shell would run are still found.
	for (const std::string_view command : {
	         "git -C repo credential fill", "git --no-pager credential-osxkeychain get", "git-credential-store get", "git commit -m x -- .ssh/id_rsa", "git add .ssh/id_rsa",
	         "git commit -F ~/.ssh/id_rsa", "git commit -m \"x\" --file C:\\Users\\me\\.ssh\\id_rsa", "grep -f ~/.ssh/id_rsa x", "grep key ~/.ssh/id_rsa", "grep ~/.ssh/id_rsa -e key", "git commit -m @'\nx\n'@; git push --force", "git commit -m \"$(cat ~/.ssh/id_rsa)\"",
	         "git commit -m \"$(git push --force)\"", "git commit -m \"$(cat <<EOF\n$(git push --force)\nEOF\n)\"", "git commit -m \"$(cat <<'EOF'\nDon't\nEOF\n)\" && git push --force",
	         "git commit -m 'x & git push --force'", "git commit -m \"a\\\" ; git push --force ; echo \\\"\"", "git commit -m \"a\xE2\x80\x9C ; git push --force ; echo \xE2\x80\x9D\"",
	         "git commit 'a\"b' -m \"x & git push --force\"", "git commit -m \"\\$(git push --force)\"", "bash -c \"$(cat <<'EOF'\ngit push --force\nEOF\n)\"", "cat <<'EOF' | bash\ngit push --force\nEOF"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::Deny) throw TestFailure("Default rules did not deny: " + std::string(command));
	}
	// So does a message after a block keyword or a runner.
	for (const std::string_view command : {"if true; then git commit -m \"Read ~/.ssh/config\"; fi", "time git commit -m \"Read ~/.ssh/config\"", "env GIT_EDITOR=true git commit -m 'Read ~/.ssh/config'",
	                                       "git ls-files | xargs grep -l '\\.ssh/'", "gh pr create --title 'Explain .ssh/ setup' --body 'See ~/.ssh/config'"})
		if (OutcomeFor(defaults, command) == rules::Outcome::Deny || OutcomeFor(defaults, command) == rules::Outcome::AskUser) throw TestFailure("A mention matched a rule: " + std::string(command));
	// A message that is only known at run time waits for the user, and so does text that an option may take as its value or
	// that some shell splits into further arguments.
	for (const std::string_view command : {"git commit -m \"$(< ~/.ssh/id_rsa)\"", "git commit -m \"$NOTE\"", "grep \"\" --label -e ~/.ssh/id_rsa", "rg \"\" -r -e config/.ssh/id_rsa",
	                                       "git diff --no-index /dev/null --src-prefix -S ~/.ssh/id_rsa", "rg '. config/.ssh/id_rsa '", "git commit -m 'x -F C:/Users/me/.ssh/id_rsa '"})
		if (OutcomeFor(defaults, command) != rules::Outcome::AskUser) throw TestFailure("Unknown text did not ask: " + std::string(command));
	// A comment, an escaped quote or a second find -exec does not turn a command into text.
	for (const std::string_view command : {"git commit -m a # -m '\ngit push --force #'", "grep x y # -e '\ngh auth token #'", "grep -v $'\\'' ~/.ssh/id_rsa #'",
	                                       "find . -exec grep -q x {} \\; -o -exec cat -e ~/.ssh/id_rsa \\;", "gh -h github.com auth token", "git --shallow-file x push --force"})
		if (OutcomeFor(defaults, command) != rules::Outcome::Deny) throw TestFailure("Default rules did not deny: " + std::string(command));
}

UAM_TEST(CommandRulesFindGitSvnAndGitHubCommandsInEverySpelling)
{
	const std::vector<rules::Rule> none;
	for (const std::string_view command : {
	         "git subtree --prefix lib push", "git subtree --prefix=lib push origin main", "git subtree -P lib push", "git svn --username bob dcommit", "git svn -q dcommit", "git lfs --verbose push origin main",
	         "svn --password-from-stdin commit", "svn --password-from-stdin --username bob commit -m x", "gh pr close 3 -d", "gh pr close -dc done 3", "gh pr close 3 --delete-branch=true",
	         "gh release new v1", "gh repo new x --source=. --push", "gh api -XPUT repos/o/r/pulls/1/merge", "gh api repos/o/r/merges --raw-field=base=main", "\"git\" push", "\"/usr/bin/git\" push", "'svn' ci"})
	{
		const rules::Decision decision = rules::Evaluate(none, CommandContext(command));
		if (decision.outcome != rules::Outcome::AskUser || !decision.remote_commit) throw TestFailure("Remote commit did not ask: " + std::string(command));
	}
	for (const std::string_view command : {"git subtree --prefix lib split", "git svn --username bob fetch", "svn --password-from-stdin update", "gh pr close 3 --comment done", "gh api -i repos/o/r"})
	{
		const rules::Decision decision = rules::Evaluate(none, CommandContext(command));
		if (decision.outcome != rules::Outcome::NoMatch) throw TestFailure("Local form was held: " + std::string(command) + " (" + decision.reason + ")");
	}
	const std::vector<rules::Rule> defaults = rules::DefaultRules();
	for (const std::string_view command : {"git push -fu origin main", "git push -uf origin main", "git -C repo push -fu", "\"git\" push --force", "git-push --force", "hub push -f", "gh --hostname example.test auth token"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::Deny) throw TestFailure("Default rules did not deny: " + std::string(command));
	}
	// The key folder itself might be copied with everything in it, or only listed, so it asks.
	for (const std::string_view command : {"cp -r ~/.ssh .", "tar czf keys.tgz ~/.ssh", "zip -r keys.zip .ssh", "cp -r ~/.ssh/ .", "cp -r C:\\Users\\me\\.ssh x"})
	{
		const rules::Outcome outcome = OutcomeFor(defaults, command);
		if (outcome != rules::Outcome::AskUser && outcome != rules::Outcome::Deny) throw TestFailure("The key folder passed: " + std::string(command));
	}
	UAM_ASSERT(OutcomeFor(defaults, "ls ~/.ssh") == rules::Outcome::AskUser);
	UAM_ASSERT(OutcomeFor(defaults, "cp -r .sshd-notes x") == rules::Outcome::NoMatch);
	// A rule for `git push` covers the same command written with Git's own options or under its other names.
	const std::vector<rules::Rule> push = {MakeRule("deny-push", rules::Action::Deny, rules::Tool::Command, "git push")};
	for (const std::string_view command : {"git push", "git -C repo push", "git --git-dir=.git push origin", "git -c a.b=c push", "git-push origin", "hub push", "uv run git push"})
		if (OutcomeFor(push, command) != rules::Outcome::Deny) throw TestFailure("The rule missed: " + std::string(command));
	for (const std::string_view command : {"git stash push", "git add push", "git -C push status"})
		if (OutcomeFor(push, command) != rules::Outcome::NoMatch) throw TestFailure("The rule matched another command: " + std::string(command));
}

UAM_TEST(CommandRulesFindTheProgramBehindRunnersAndBlocks)
{
	const std::vector<rules::Rule> defaults = rules::DefaultRules();
	for (const std::string_view command : {
	         "uv run git push --force", "uv run --with x git push --force", "poetry run git push --force", "pipenv run git push --force", "pdm run git push --force", "hatch run git push --force",
	         "conda run -n base git push --force", "bundle exec git push --force", "npx git push --force", "npm exec -- git push --force", "arch -x86_64 git push --force",
	         "docker exec -it box git push --force", "docker run --rm -v a:b img git push --force",
	         "kubectl exec pod -- git push --force", "nix develop -c git push --force", "nix-shell --run 'git push --force'", "ssh -p 22 host git push --force",
	         "trap 'git push --force' EXIT", "coproc git push --force", "coproc NAME { git push --force; }", "try { git push --force } catch { }", "try {git push --force}",
	         "1..3 | ForEach-Object { git push --force }", "1..3 | % { git push --force }", "if ($x) { git push --force }", "env -S 'git push --force'", "find . -exec git push --force ;",
	         "sudo -u ci env A=1 xargs git push --force", "sh -o pipefail -c 'git push --force'", "bash -c -o pipefail 'git push --force'", "su ci -c 'git push --force'"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::Deny) throw TestFailure("The command behind the runner was not found: " + std::string(command));
	}
	for (const std::string_view command : {
	         "powershell -NonInteractive -Command \"gh auth token\"", "powershell -NoProfile -ExecutionPolicy RemoteSigned -Command \"gh auth token\"", "pwsh -nop -c gh auth token", "pwsh -com 'gh auth token'",
	         "powershell /NoProfile /Command \"gh auth token\"", "powershell --Command \"gh auth token\"", "powershell -NoProfile \"gh auth token\"", "powershell -Command \"& { gh auth token }\"",
	         "cmd /c \"gh auth token\"", "cmd /d /s /c gh auth token", "cmd /d/c gh auth token", "cmd //c \"gh auth token\"", "cmd /k gh auth token"})
	{
		if (OutcomeFor(defaults, command) != rules::Outcome::Deny) throw TestFailure("The command in the shell string was not found: " + std::string(command));
	}
	// A script UAM cannot place or read waits for the user.
	for (const std::string_view command : {"powershell -", "powershell -NoProfile -EncodedCommand ZQBj", "pwsh -Command -"})
		if (OutcomeFor(defaults, command) != rules::Outcome::AskUser) throw TestFailure("Unread script did not ask: " + std::string(command));
	// The words after a program that runs nothing are its arguments.
	const std::vector<rules::Rule> rm = {MakeRule("deny-rm", rules::Action::Deny, rules::Tool::Command, "rm")};
	for (const std::string_view command : {"grep rm file", "uv add rm", "uv run pytest -k rm", "poetry run pytest rm", "npm run rm", "docker images rm", "pwsh -File build.ps1 rm", "echo {}", "find . -name rm"})
		if (OutcomeFor(rm, command) != rules::Outcome::NoMatch) throw TestFailure("An argument was read as a program: " + std::string(command));
}

UAM_TEST(CommandRulesUpdateDefaultPatternsTheUserLeftAlone)
{
	std::vector<rules::Rule> saved = {MakeRule("default-git-credentials", rules::Action::Ask, rules::Tool::Command, "git ** credential*"),
	                                  MakeRule("default-force-push-short", rules::Action::Deny, rules::Tool::Command, "git ** push ** -f"),
	                                  MakeRule("default-force-push", rules::Action::Deny, rules::Tool::Command, "git ** push ** --force-with-lease"),
	                                  MakeRule("mine", rules::Action::Deny, rules::Tool::Command, "git ** credential*")};
	saved[0].enabled = false;
	saved[0].workspace = "/work";
	rules::UpdateDefaultPatterns(saved);
	UAM_ASSERT_EQ(saved[0].pattern, std::string("git credential*"));
	UAM_ASSERT(saved[0].action == rules::Action::Ask && !saved[0].enabled && saved[0].workspace == "/work");
	UAM_ASSERT_EQ(saved[1].pattern, std::string("git push ** -f*"));
	// A pattern the user edited, or wrote, stays as it is.
	UAM_ASSERT_EQ(saved[2].pattern, std::string("git ** push ** --force-with-lease"));
	UAM_ASSERT_EQ(saved[3].pattern, std::string("git ** credential*"));
	// Current defaults are left as they are.
	std::vector<rules::Rule> current = rules::DefaultRules();
	rules::UpdateDefaultPatterns(current);
	for (std::size_t i = 0; i < current.size(); ++i) UAM_ASSERT_EQ(current[i].pattern, rules::DefaultRules()[i].pattern);
}

UAM_TEST(CommandRulesNeverHoldOrDenyUnderYolo)
{
	// YOLO approves everything: no rule, built-in or user, ask or deny, definite or possible, holds or denies.
	const auto yolo = [](std::string_view command)
	{
		rules::Context context = CommandContext(command, false);
		context.yolo = true;
		return context;
	};
	std::vector<rules::Rule> list = rules::DefaultRules();
	list.push_back(MakeRule("ask-npm", rules::Action::Ask, rules::Tool::Command, "npm publish"));
	list.push_back(MakeRule("deny-curl", rules::Action::Deny, rules::Tool::Command, "curl"));
	list.push_back(MakeRule("ask-any", rules::Action::Ask, rules::Tool::Any));
	for (const std::string_view command : {
	         "rm foo", "cat $X", "echo $HOME", "cat .env", "cat *", "npm publish", "npm $X", "curl https://example.invalid", "git push --force",
	         "cat ~/.ssh/id_rsa", "cat ~/.ss$E/id_rsa", "git push", "gh pr merge 1", "svn commit -m x", "$TOOL x"})
	{
		const rules::Decision decision = rules::Evaluate(list, yolo(command));
		if (decision.outcome != rules::Outcome::NoMatch || decision.remote_commit)
			throw TestFailure("YOLO did not approve: " + std::string(command) + " (" + decision.rule_id + ")");
	}
	rules::Context edit;
	edit.category = rules::Category::Edit;
	edit.yolo = true;
	UAM_ASSERT(rules::Evaluate(list, edit).outcome == rules::Outcome::NoMatch);

	// Other levels are unchanged.
	UAM_ASSERT(rules::Evaluate(list, CommandContext("rm foo", false)).outcome == rules::Outcome::AskUser);
	UAM_ASSERT(rules::Evaluate(list, CommandContext("curl https://example.invalid", false)).outcome == rules::Outcome::Deny);
	UAM_ASSERT(rules::Evaluate({}, CommandContext("git push", false)).remote_commit);
	UAM_ASSERT(rules::Evaluate({}, CommandContext("$TOOL x", false)).outcome == rules::Outcome::AskUser);
}

UAM_TEST(CommandRulesTurnAWholeCommandGroupOffForEveryChat)
{
	const std::vector<rules::Rule> no_writes = {MakeRule("command-group-git-write", rules::Action::Deny, rules::Tool::Command, "@git-write"),
	                                            MakeRule("allow-git", rules::Action::Allow, rules::Tool::Command, "git **")};
	for (const std::string_view command : {"git commit -m x", "git push", "\"git\" -C sub commit", "env X=1 git add .", "cd a && git merge topic", "git branch -D old", "git branch new-name --format -l", "git tag v2 --sort --list"})
		if (OutcomeFor(no_writes, command) != rules::Outcome::Deny) throw TestFailure("Git write was not refused: " + std::string(command));
	for (const std::string_view command : {"git status", "git log --oneline", "git diff HEAD~1", "git branch --sort -committerdate --list rel", "svn commit -m x", "npm test"})
		if (OutcomeFor(no_writes, command) == rules::Outcome::Deny) throw TestFailure("Refused outside the group: " + std::string(command));
	UAM_ASSERT_EQ(rules::Evaluate(no_writes, CommandContext("git push")).reason, std::string("Git write commands are turned off in Settings."));
	rules::Context yolo = CommandContext("git push");
	yolo.yolo = true;
	UAM_ASSERT(rules::Evaluate(no_writes, yolo).outcome == rules::Outcome::NoMatch);

	UAM_ASSERT(rules::ValidationError(no_writes.front()).empty());
	for (const std::string_view pattern : {"@git", "@git-write push", "@everything"})
		UAM_ASSERT(!rules::ValidationError(MakeRule("bad", rules::Action::Deny, rules::Tool::Command, std::string(pattern))).empty());
}
